// RPCS3-PS5 (PS5SX3 TB15): a PS3 game played from the disc in the drive (see ps5_disc_play.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/filesystem/ps5_disc_play.h"
#include "ps5/logging/ps5_log.h"

#include "Utilities/File.h"
#include "Utilities/StrFmt.h"
#include "util/shared_ptr.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace ps5::discplay
{
	namespace
	{
		using clock = std::chrono::steady_clock;

		constexpr u32 k_req_magic = 0x51443553; // "S5DQ"
		constexpr u32 k_rep_magic = 0x41443553; // "S5DA"
		constexpr u16 op_open = 1;
		constexpr u16 op_read = 2;
		constexpr u16 op_stats = 3;
		constexpr u16 op_tree = 4;
		constexpr u32 k_block_sectors = 512;
		constexpr usz k_block_bytes = usz{k_block_sectors} * 2048;
		constexpr u32 k_max_links = 4;
		constexpr u32 k_default_cache_blocks = 32;
		constexpr u32 k_default_timeout_ms = 30000;
		constexpr u32 k_connect_timeout_ms = 3000;
		constexpr int k_helper_version = 12; // the first helper with the disc read service

		struct request
		{
			u32 magic;
			u16 op;
			u16 flags;
			u32 handle;
			u32 len;
			u64 offset;
		};

		struct reply
		{
			u32 magic;
			s32 err;
			u32 handle;
			u32 len;
			u64 value;
		};

		static_assert(sizeof(request) == 24 && sizeof(reply) == 24);

		struct options
		{
			u16 port = 0;
			u32 cache_blocks = 0;
			u32 timeout_ms = 0;
		};

		options g_opt;

		u32 timeout_ms()
		{
			return g_opt.timeout_ms ? g_opt.timeout_ms : k_default_timeout_ms;
		}

		// One connection to the helper's disc read service. call() is -1 when the connection failed (it is closed then), else the reply's err.
		class link
		{
		public:
			link() = default;
			link(const link&) = delete;
			link& operator=(const link&) = delete;

			~link()
			{
				drop();
			}

			bool connect(u16 port, std::string& why)
			{
				drop();
				m_fd = ::socket(AF_INET, SOCK_STREAM, 0);

				if (m_fd < 0)
				{
					why = fmt::format("no socket (errno %d)", errno);
					return false;
				}

				set_timeout(k_connect_timeout_ms);
				const int one = 1;
#ifdef SO_NOSIGPIPE
				::setsockopt(m_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
				::setsockopt(m_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

				sockaddr_in address{};
				address.sin_family = AF_INET;
				address.sin_port = htons(port);
				address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

				if (::connect(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
				{
					why = fmt::format("nothing on 127.0.0.1:%u (errno %d)", port, errno);
					drop();
					return false;
				}

				set_timeout(timeout_ms());
				return true;
			}

			int call(u16 op, u16 flags, u32 handle, u64 offset, void* data, usz max, reply& r)
			{
				if (m_fd < 0)
				{
					return -1;
				}

				const request q{k_req_magic, op, flags, handle, 0, offset};

				if (!put(&q, sizeof(q)) || !get(&r, sizeof(r)) || r.magic != k_rep_magic || r.len > max || (r.len && !get(data, r.len)))
				{
					drop();
					return -1;
				}

				return r.err;
			}

			void drop()
			{
				if (m_fd >= 0)
				{
					::close(m_fd);
					m_fd = -1;
				}
			}

		private:
			void set_timeout(u32 ms)
			{
				timeval tv{};
				tv.tv_sec = static_cast<time_t>(ms / 1000);
				tv.tv_usec = static_cast<suseconds_t>((ms % 1000) * 1000);
				::setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
				::setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			}

			bool put(const void* p, usz n)
			{
				const char* c = static_cast<const char*>(p);

				while (n)
				{
#ifdef MSG_NOSIGNAL
					const ssize_t sent = ::send(m_fd, c, n, MSG_NOSIGNAL);
#else
					const ssize_t sent = ::send(m_fd, c, n, 0);
#endif
					if (sent < 0 && errno == EINTR)
					{
						continue;
					}

					if (sent <= 0)
					{
						return false;
					}

					c += sent;
					n -= static_cast<usz>(sent);
				}

				return true;
			}

			bool get(void* p, usz n)
			{
				char* c = static_cast<char*>(p);

				while (n)
				{
					const ssize_t got = ::recv(m_fd, c, n, 0);

					if (got < 0 && errno == EINTR)
					{
						continue;
					}

					if (got <= 0)
					{
						return false; // (the peer left, or SO_RCVTIMEO ran out: a bounded wait)
					}

					c += got;
					n -= static_cast<usz>(got);
				}

				return true;
			}

			int m_fd = -1;
		};

		// What a value of the helper's DP_OPEN text says ("key=value" lines).
		std::string value_of(std::string_view text, std::string_view key)
		{
			usz at = 0;

			while (at < text.size())
			{
				const usz end = std::min(text.find('\n', at), text.size());
				const std::string_view line = text.substr(at, end - at);
				at = end + 1;

				if (line.size() > key.size() && line.starts_with(key) && line[key.size()] == '=')
				{
					return std::string(line.substr(key.size() + 1));
				}
			}

			return {};
		}

		const char* failure_name(failure f)
		{
			switch (f)
			{
			case failure::disc_out: return "the disc is out";
			case failure::unreadable: return "the drive could not read it";
			case failure::other_disc: return "the helper serves another disc now (or none)";
			case failure::helper_gone: return "no answer from the PS5SX3 Helper";
			case failure::none: break;
			}

			return "none";
		}

		double mb(u64 bytes)
		{
			return static_cast<double>(bytes) / 1e6;
		}

		// The disc's UDF names for RPCS3's ISO reader (Loader/ISO.cpp reads ISO 9660 and Joliet only). A PS3 BD's ISO 9660 view has level-2
		// names (upper case, '-' made '_', cut at 31 characters) and on some discs leaves files out (Dragon Ball: Raging Blast 2, Dragon Age
		// II: the PS5SX3 Helper's TB10 copies), while the games ask for the names the PS5's mount shows: its UDF view's. So the helper gives
		// the UDF table (DP_TREE) and this lays a Joliet volume of it over the image, which RPCS3 takes over the disc's own (the last volume
		// descriptor before the set's terminator wins there): sector 17 its descriptor, 18 the terminator, and past the disc's end its
		// folders, the data of files kept in their UDF entry, and zeros for what the disc does not record. The files' extents are the disc's.
		class joliet_view
		{
		public:
			u64 files = 0;
			u64 folders = 0;
			u64 inline_files = 0;
			u64 empty_folders = 0; // (helper version 16's "D" lines)

			// The image's size with the view: the disc, then the view's sectors.
			u64 image_bytes() const
			{
				return (m_virt_start + m_zero_sectors + m_virt.size() / 2048) * 2048;
			}

			// Builds it from DP_TREE's text over a disc of `disc_sectors`. False (why) when the text is not one or a name does not fit Joliet.
			bool build(std::string_view text, u64 disc_sectors, std::string& why)
			{
				struct file_entry
				{
					std::string name;
					u64 size = 0;
					std::vector<std::pair<u32, u64>> ext; // (lba or k_hole, bytes)
					std::string data;                     // its data, when it is in its UDF entry
				};

				struct dir_entry
				{
					std::string name;
					std::map<std::string, usz> dirs; // name -> index
					std::vector<file_entry> files;
					usz parent = 0;
					u64 lba = 0;
					u64 bytes = 0;
				};

				constexpr std::string_view magic = "PS5SX3-DISC-TREE 1\n";
				constexpr u32 k_hole = 0xFFFFFFFE;

				if (!text.starts_with(magic))
				{
					why = "not a file table";
					return false;
				}

				std::vector<dir_entry> dirs(1);
				usz at = magic.size();
				const auto line = [&](std::string_view& out) -> bool
				{
					const usz end = text.find('\n', at);

					if (end == umax)
					{
						return false;
					}

					out = text.substr(at, end - at);
					at = end + 1;
					return true;
				};

				// The folders `path` names before its last '/' (made when they are new): the last one's index, and in `from` where the rest starts.
				const auto folders_of = [&](const std::string& path, usz& from) -> usz
				{
					usz d = 0;
					from = 0;

					while (true)
					{
						const usz slash = path.find('/', from);

						if (slash == umax)
						{
							break;
						}

						const std::string part = path.substr(from, slash - from);
						from = slash + 1;

						if (part.empty())
						{
							continue;
						}

						const auto it = dirs[d].dirs.find(part);

						if (it != dirs[d].dirs.end())
						{
							d = it->second;
						}
						else
						{
							dirs.push_back(dir_entry{});
							dirs.back().name = part;
							dirs.back().parent = d;
							dirs[d].dirs.emplace(part, dirs.size() - 1);
							d = dirs.size() - 1;
						}
					}

					return d;
				};

				u64 max_hole = 0;
				std::string_view l;

				while (true)
				{
					if (!line(l))
					{
						why = "the table ends early";
						return false;
					}

					if (l == "END")
					{
						break;
					}

					// PS5SX3 TB16.5 (helper version 16): a folder with nothing in it, which no file's path names. Prince of Persia stats its
					// PS3_GAME/USRDIR/POP0_ISO (an empty folder on the disc) and ends at once (exit status 1) when it is not there: the TB16.3
					// tester's "crashes right after the SPU caches" from the drive. A file's folder is not "empty": both may name it.
					if (l.starts_with("D "))
					{
						const std::string path(l.substr(2));

						if (path.empty() || path.find('/') == 0)
						{
							why = "an empty folder without a name";
							return false;
						}

						usz from = 0;
						folders_of(path + "/", from);
						empty_folders++;
						continue;
					}

					unsigned long long size = 0;
					unsigned next = 0;
					usz inl = 0;
					int name_at = 0;
					const std::string head(l);

					if (std::sscanf(head.c_str(), "F %llu %u %zu %n", &size, &next, &inl, &name_at) < 3 || name_at <= 0 || static_cast<usz>(name_at) >= head.size())
					{
						why = "a line of the table is not a file's: " + head.substr(0, 80);
						return false;
					}

					file_entry f;
					f.size = size;
					const std::string path = head.substr(static_cast<usz>(name_at));

					for (unsigned e = 0; e < next; e++)
					{
						unsigned long long lba = 0, bytes = 0;

						if (!line(l) || std::sscanf(std::string(l).c_str(), "%llu %llu", &lba, &bytes) != 2 || bytes > (1ull << 32) - 2048 ||
							(lba != k_hole && lba + (bytes + 2047) / 2048 > disc_sectors))
						{
							why = "an extent of " + path + " is not on the disc";
							return false;
						}

						f.ext.emplace_back(static_cast<u32>(lba), bytes);

						if (lba == k_hole)
						{
							max_hole = std::max<u64>(max_hole, bytes);
						}
					}

					if (inl)
					{
						if (at + inl + 1 > text.size() || inl != size)
						{
							why = "the data of " + path + " is cut short";
							return false;
						}

						f.data = std::string(text.substr(at, inl));
						at += inl + 1;
						inline_files++;
					}

					// its folders
					usz from = 0;
					const usz d = folders_of(path, from);
					f.name = path.substr(from);

					if (f.name.empty())
					{
						why = "a file without a name: " + path;
						return false;
					}

					dirs[d].files.push_back(std::move(f));
					files++;
				}

				folders = dirs.size();
				m_virt_start = disc_sectors;
				m_zero_sectors = std::max<u64>(1, (std::min<u64>(max_hole, 1ull << 30) + 2047) / 2048);
				const u64 zero_lba = m_virt_start;
				const u64 zero_bytes = m_zero_sectors * 2048;

				// UTF-8 to UCS-2 big endian (UTF-16: a name past the BMP takes two units)
				const auto ucs2 = [&](const std::string& name, std::string& out) -> bool
				{
					out.clear();

					for (usz i = 0; i < name.size();)
					{
						const u8 c = static_cast<u8>(name[i]);
						u32 cp = 0;
						usz n = 0;

						if (c < 0x80) { cp = c; n = 1; }
						else if ((c >> 5) == 6) { cp = c & 0x1f; n = 2; }
						else if ((c >> 4) == 14) { cp = c & 0x0f; n = 3; }
						else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
						else return false;

						if (i + n > name.size())
						{
							return false;
						}

						for (usz k = 1; k < n; k++)
						{
							cp = (cp << 6) | (static_cast<u8>(name[i + k]) & 0x3f);
						}

						i += n;
						const auto put = [&](u32 u) { out += static_cast<char>(u >> 8); out += static_cast<char>(u & 0xff); };

						if (cp >= 0x10000)
						{
							cp -= 0x10000;
							put(0xD800 + (cp >> 10));
							put(0xDC00 + (cp & 0x3ff));
						}
						else
						{
							put(cp);
						}
					}

					return out.size() <= 222; // (a record's name is at most 255 - 33 bytes)
				};

				struct record
				{
					std::string name; // UCS-2, or "\0" / "\1"
					u64 lba = 0;
					u64 bytes = 0;
					bool dir = false;
					bool more = false;
				};

				// Each folder's records (its folders' extents filled in once they are placed).
				std::vector<std::vector<record>> recs(dirs.size());
				std::vector<std::vector<std::pair<usz, usz>>> dir_refs(dirs.size()); // (record index, folder)
				std::string data_area; // the files' data that is in their UDF entries, sector by sector
				const u64 data_lba = m_virt_start + m_zero_sectors;

				for (usz d = 0; d < dirs.size(); d++)
				{
					recs[d].push_back(record{std::string(1, '\0'), 0, 0, true, false});
					recs[d].push_back(record{std::string(1, '\1'), 0, 0, true, false});
					dir_refs[d].emplace_back(0, d);
					dir_refs[d].emplace_back(1, dirs[d].parent);

					for (const auto& [name, sub] : dirs[d].dirs)
					{
						record r;

						if (!ucs2(name, r.name))
						{
							why = "the folder name " + name + " does not fit a Joliet record";
							return false;
						}

						r.dir = true;
						dir_refs[d].emplace_back(recs[d].size(), sub);
						recs[d].push_back(std::move(r));
					}

					for (const file_entry& f : dirs[d].files)
					{
						std::string n16;

						if (!ucs2(f.name, n16))
						{
							why = "the file name " + f.name + " does not fit a Joliet record";
							return false;
						}

						std::vector<record> pieces;

						if (!f.data.empty())
						{
							const u64 lba = data_lba + data_area.size() / 2048;
							data_area += f.data;
							data_area.resize((data_area.size() + 2047) / 2048 * 2048, '\0');
							pieces.push_back(record{n16, lba, f.size});
						}
						else
						{
							for (const auto& [lba, bytes] : f.ext)
							{
								if (lba == k_hole)
								{
									for (u64 left = bytes; left;)
									{
										const u64 take = std::min(left, zero_bytes);
										pieces.push_back(record{n16, zero_lba, take});
										left -= take;
									}
								}
								else if (bytes)
								{
									pieces.push_back(record{n16, lba, bytes});
								}
							}
						}

						if (pieces.empty())
						{
							pieces.push_back(record{n16, zero_lba, 0}); // (an empty file)
						}

						for (usz i = 0; i + 1 < pieces.size(); i++)
						{
							pieces[i].more = true;
						}

						for (record& r : pieces)
						{
							recs[d].push_back(std::move(r));
						}
					}
				}

				// Where each folder goes: its records, none across a sector's end.
				const auto rec_len = [](const record& r) -> usz
				{
					const usz n = 33 + r.name.size();
					return n + (n & 1);
				};

				u64 next_lba = data_lba + data_area.size() / 2048;

				for (usz d = 0; d < dirs.size(); d++)
				{
					u64 bytes = 0;

					for (const record& r : recs[d])
					{
						const usz n = rec_len(r);

						if (bytes % 2048 + n > 2048)
						{
							bytes = (bytes / 2048 + 1) * 2048;
						}

						bytes += n;
					}

					dirs[d].bytes = (bytes + 2047) / 2048 * 2048;
					dirs[d].lba = next_lba;
					next_lba += dirs[d].bytes / 2048;
				}

				for (usz d = 0; d < dirs.size(); d++)
				{
					for (const auto& [ri, sub] : dir_refs[d])
					{
						recs[d][ri].lba = dirs[sub].lba;
						recs[d][ri].bytes = dirs[sub].bytes;
					}
				}

				// The records.
				m_virt = std::vector<u8>(data_area.begin(), data_area.end());
				m_virt.resize((next_lba - data_lba) * 2048, 0);

				const auto both32 = [](u8* p, u64 v)
				{
					const u32 x = static_cast<u32>(v);
					p[0] = static_cast<u8>(x); p[1] = static_cast<u8>(x >> 8); p[2] = static_cast<u8>(x >> 16); p[3] = static_cast<u8>(x >> 24);
					p[4] = static_cast<u8>(x >> 24); p[5] = static_cast<u8>(x >> 16); p[6] = static_cast<u8>(x >> 8); p[7] = static_cast<u8>(x);
				};

				const auto write_rec = [&](u8* p, const record& r)
				{
					const usz n = rec_len(r);
					p[0] = static_cast<u8>(n);
					both32(p + 2, r.lba);
					both32(p + 10, r.bytes);
					p[18] = 126; p[19] = 1; p[20] = 1; // 2026-01-01 00:00:00 UTC
					p[25] = static_cast<u8>((r.dir ? 2 : 0) | (r.more ? 0x80 : 0));
					p[28] = 1; p[31] = 1;              // volume sequence number 1, both ways
					p[32] = static_cast<u8>(r.name.size());
					std::memcpy(p + 33, r.name.data(), r.name.size());
				};

				for (usz d = 0; d < dirs.size(); d++)
				{
					u8* base = m_virt.data() + (dirs[d].lba - data_lba) * 2048;
					u64 bytes = 0;

					for (const record& r : recs[d])
					{
						const usz n = rec_len(r);

						if (bytes % 2048 + n > 2048)
						{
							bytes = (bytes / 2048 + 1) * 2048;
						}

						write_rec(base + bytes, r);
						bytes += n;
					}
				}

				// Its volume descriptor (sector 17) and the set's terminator (18).
				m_svd.assign(2048, 0);
				m_svd[0] = 2;
				std::memcpy(m_svd.data() + 1, "CD001", 5);
				m_svd[6] = 1;
				const char vol[] = "PS3VOLUME";

				for (usz i = 0; i < sizeof(vol) - 1; i++)
				{
					m_svd[41 + i * 2] = static_cast<u8>(vol[i]);
				}

				both32(m_svd.data() + 80, image_bytes() / 2048);
				std::memcpy(m_svd.data() + 88, "%/E", 3);
				m_svd[120] = 1; m_svd[123] = 1; // volume set size
				m_svd[124] = 1; m_svd[127] = 1; // volume sequence number
				m_svd[128] = 0x00; m_svd[129] = 0x08; m_svd[130] = 0x08; m_svd[131] = 0x00; // 2048 both ways
				write_rec(m_svd.data() + 156, record{std::string(1, '\0'), dirs[0].lba, dirs[0].bytes, true, false});
				m_svd[881] = 1;
				m_term.assign(2048, 0);
				m_term[0] = 255;
				std::memcpy(m_term.data() + 1, "CD001", 5);
				m_term[6] = 1;
				return true;
			}

			// The view's bytes at `at` (sectors 17 and 18, or past the disc's end): how many it gave (0: `at` is the disc's own).
			u64 read(u64 at, u8* out, u64 n) const
			{
				if (at >= 17 * 2048 && at < 19 * 2048)
				{
					const u64 take = std::min<u64>(n, 19 * 2048 - at);
					const u8* src = at < 18 * 2048 ? m_svd.data() + (at - 17 * 2048) : m_term.data() + (at - 18 * 2048);
					const u64 first = std::min<u64>(take, at < 18 * 2048 ? 18 * 2048 - at : take);
					std::memcpy(out, src, first);

					if (take > first)
					{
						std::memcpy(out + first, m_term.data(), take - first);
					}

					return take;
				}

				const u64 virt = m_virt_start * 2048;

				if (at < virt)
				{
					return 0;
				}

				const u64 end = image_bytes();
				const u64 take = std::min<u64>(n, end - at);
				const u64 zero_end = virt + m_zero_sectors * 2048;

				for (u64 i = 0; i < take;)
				{
					const u64 p = at + i;

					if (p < zero_end)
					{
						const u64 z = std::min<u64>(take - i, zero_end - p);
						std::memset(out + i, 0, z);
						i += z;
					}
					else
					{
						const u64 c = take - i;
						std::memcpy(out + i, m_virt.data() + (p - zero_end), c);
						i += c;
					}
				}

				return take;
			}

			// Where the disc's own bytes stop before the view's next part, from `at` (the disc's own).
			u64 own_until(u64 at) const
			{
				if (at < 17 * 2048)
				{
					return 17 * 2048;
				}

				return m_virt_start * 2048;
			}

		private:
			u64 m_virt_start = 0;     // the first sector past the disc
			u64 m_zero_sectors = 0;   // zeros there (what the disc does not record points here)
			std::vector<u8> m_virt;   // then the entries' data and the folders
			std::vector<u8> m_svd;
			std::vector<u8> m_term;
		};

		// The disc as the helper serves it, and this side's cache of its blocks.
		class session
		{
		public:
			std::string id;
			std::string title;
			u64 sectors = 0;
			u32 gen = 0;
			u16 port = 0;
			bool encrypted = false;
			std::string helper_cache;
			std::atomic<bool> closed{false};
			std::atomic<int> failed{static_cast<int>(failure::none)};
			std::unique_ptr<joliet_view> view; // the disc's UDF names (null: the disc's own ISO 9660 view)

			u64 size() const
			{
				return view ? view->image_bytes() : sectors * 2048;
			}

			void start(std::unique_ptr<link> first, u32 cache_blocks)
			{
				m_cache.resize(cache_blocks);
				m_idle.push_back(std::move(first));
				m_links = 1;
				m_start = m_last_log = clock::now();
			}

			u64 read_at(u64 offset, void* buffer, u64 count)
			{
				if (closed || failed)
				{
					fs::g_tls_error = fs::error::unknown;
					return 0;
				}

				if (offset >= size())
				{
					return 0;
				}

				count = std::min(count, size() - offset);

				{
					std::lock_guard lock(m_mutex);
					m_reads++;

					if (offset != m_next)
					{
						m_seeks++;
					}

					m_next = offset + count;
				}

				u8* out = static_cast<u8*>(buffer);
				u64 done = 0;

				while (done < count)
				{
					const u64 at = offset + done;

					if (view)
					{
						if (const u64 given = view->read(at, out + done, count - done))
						{
							done += given;
							continue;
						}
					}

					const u32 block = static_cast<u32>(at / k_block_bytes);
					const usz from = static_cast<usz>(at % k_block_bytes);
					usz take = static_cast<usz>(std::min<u64>(count - done, k_block_bytes - from));

					if (view)
					{
						take = static_cast<usz>(std::min<u64>(take, view->own_until(at) - at));
					}

					if (!get_block(block, out + done, from, take))
					{
						fs::g_tls_error = fs::error::unknown;
						break;
					}

					done += take;
				}

				bool log_now = false;

				{
					std::lock_guard lock(m_mutex);
					m_bytes += done;

					if (clock::now() - m_last_log >= std::chrono::seconds(60))
					{
						m_last_log = clock::now();
						log_now = true;
					}
				}

				if (log_now)
				{
					ps5::log::info("DISCPLAY", "%s so far: %s", id.c_str(), summary().c_str());
				}

				return done;
			}

			std::string summary()
			{
				std::lock_guard lock(m_mutex);
				const double secs = std::chrono::duration<double>(clock::now() - m_start).count();
				const u64 blocks = m_hits + m_misses;
				return fmt::format("%llu read(s) by the game, %.1f MB in %.0f s; this side's cache (%u MiB): %llu of %llu block(s) found (%.0f%%); "
					"%llu block(s) asked of the helper: %.1f s waited (%.1f MB/s while waiting), slowest %llu ms; %llu seek(s); %llu error(s)%s%s",
					m_reads, mb(m_bytes), secs, static_cast<u32>(m_cache.size()), m_hits, blocks, blocks ? 100.0 * static_cast<double>(m_hits) / static_cast<double>(blocks) : 0.0,
					m_misses, static_cast<double>(m_wait_ms) / 1000.0, m_wait_ms ? mb(m_misses * k_block_bytes) / (static_cast<double>(m_wait_ms) / 1000.0) : 0.0,
					m_slowest_ms, m_seeks, m_errors, failed ? "; stopped: " : "", failed ? failure_name(static_cast<failure>(failed.load())) : "");
			}

			// The helper's own numbers (DP_STATS), for the log at the end.
			std::string helper_summary()
			{
				std::string why;
				std::unique_ptr<link> l = take_link(why);

				if (!l)
				{
					return "(no answer: " + why + ")";
				}

				std::string text(1024, '\0');
				reply r{};
				const int err = l->call(op_stats, 0, 0, 0, text.data(), text.size(), r);

				if (err != 0)
				{
					text = err < 0 ? "(no answer)" : fmt::format("(not served any more: error %d)", err);
				}
				else
				{
					text.resize(r.len);
				}

				give_link(std::move(l), err >= 0);
				return text;
			}

			void close_links()
			{
				std::lock_guard lock(m_mutex);
				m_idle.clear();
				m_cv.notify_all();
			}

		private:
			struct block
			{
				u32 index = umax;
				int state = 0; // 0 empty, 1 being read, 2 ready
				std::unique_ptr<u8[]> data;
				u64 used = 0;
			};

			std::unique_ptr<link> take_link(std::string& why)
			{
				std::unique_lock lock(m_mutex);
				const auto until = clock::now() + std::chrono::milliseconds(timeout_ms());

				while (m_idle.empty() && m_links >= k_max_links)
				{
					if (closed || m_cv.wait_until(lock, until) == std::cv_status::timeout)
					{
						why = "every connection busy";
						return nullptr;
					}
				}

				if (!m_idle.empty())
				{
					std::unique_ptr<link> l = std::move(m_idle.back());
					m_idle.pop_back();
					return l;
				}

				m_links++;
				lock.unlock();
				auto l = std::make_unique<link>();

				if (closed || !l->connect(port, why))
				{
					lock.lock();
					m_links--;
					m_cv.notify_all();
					return nullptr;
				}

				return l;
			}

			void give_link(std::unique_ptr<link> l, bool keep)
			{
				std::lock_guard lock(m_mutex);

				if (keep && !closed)
				{
					m_idle.push_back(std::move(l));
				}
				else
				{
					m_links--;
				}

				m_cv.notify_all();
			}

			// Block `index` from the helper into `dst` (k_block_bytes). 0, or why it did not come.
			failure fetch(u32 index, u8* dst)
			{
				const u64 lba = u64{index} * k_block_sectors;
				const u32 count = static_cast<u32>(std::min<u64>(k_block_sectors, sectors - lba));
				int err = -1;
				std::string why;

				for (int attempt = 0; attempt < 2; attempt++)
				{
					std::unique_ptr<link> l = take_link(why);

					if (!l)
					{
						continue;
					}

					reply r{};
					err = l->call(op_read, static_cast<u16>(gen & 0xFFFF), count, lba, dst, k_block_bytes, r);
					give_link(std::move(l), err >= 0);

					if (err == 0 && r.len == count * 2048u)
					{
						if (count < k_block_sectors)
						{
							std::memset(dst + usz{count} * 2048, 0, k_block_bytes - usz{count} * 2048);
						}

						return failure::none;
					}

					if (err == 0)
					{
						err = EIO; // (a short answer)
					}

					if (err == ENODEV || err == ESTALE)
					{
						break; // (no use asking again)
					}

					if (err > 0)
					{
						why = fmt::format("error %d", err);
					}
				}

				const failure f = err == ENODEV ? failure::disc_out : err == ESTALE ? failure::other_disc : err < 0 ? failure::helper_gone : failure::unreadable;
				ps5::log::error("DISCPLAY", "%s: sectors %llu..%llu (%.2f GB into the disc): %s (%s)", id.c_str(), static_cast<unsigned long long>(lba),
					static_cast<unsigned long long>(lba + count - 1),
					static_cast<double>(lba) * 2048.0 / 1e9, failure_name(f), err < 0 ? (why.empty() ? std::string("the connection failed or timed out") : why).c_str() : fmt::format("error %d", err).c_str());
				return f;
			}

			bool get_block(u32 index, u8* dst, usz from, usz take)
			{
				std::unique_lock lock(m_mutex);

				for (;;)
				{
					if (failed || closed)
					{
						return false;
					}

					block* hit = nullptr;
					block* loading = nullptr;

					for (block& b : m_cache)
					{
						if (b.index == index && b.state == 2) hit = &b;
						if (b.index == index && b.state == 1) loading = &b;
					}

					if (hit)
					{
						hit->used = ++m_tick;
						m_hits++;
						std::memcpy(dst, hit->data.get() + from, take);
						return true;
					}

					if (loading)
					{
						m_cv.wait_for(lock, std::chrono::seconds(1)); // (its reader's own wait is bounded)
						continue;
					}

					block* slot = nullptr;

					for (block& b : m_cache)
					{
						if (b.state == 0)
						{
							slot = &b;
							break;
						}

						if (b.state == 2 && (!slot || b.used < slot->used))
						{
							slot = &b;
						}
					}

					if (!slot)
					{
						m_cv.wait_for(lock, std::chrono::seconds(1)); // (every block is being read)
						continue;
					}

					if (!slot->data)
					{
						slot->data.reset(new (std::nothrow) u8[k_block_bytes]);

						if (!slot->data)
						{
							ps5::log::error("DISCPLAY", "%s: no memory for a block of the disc", id.c_str());
							failed = static_cast<int>(failure::unreadable);
							return false;
						}
					}

					slot->index = index;
					slot->state = 1;
					lock.unlock();

					const auto t0 = clock::now();
					const failure f = fetch(index, slot->data.get());
					const u64 ms = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count());

					lock.lock();
					m_misses++;
					m_wait_ms += ms;
					m_slowest_ms = std::max(m_slowest_ms, ms);

					if (f != failure::none)
					{
						slot->state = 0;
						slot->index = umax;
						m_errors++;
						int none = static_cast<int>(failure::none);
						failed.compare_exchange_strong(none, static_cast<int>(f));
						m_cv.notify_all();
						return false;
					}

					slot->state = 2;
					slot->used = ++m_tick;
					std::memcpy(dst, slot->data.get() + from, take);
					m_cv.notify_all();
					return true;
				}
			}

			std::mutex m_mutex;
			std::condition_variable m_cv;
			std::vector<std::unique_ptr<link>> m_idle;
			u32 m_links = 0;
			std::vector<block> m_cache;
			u64 m_tick = 0;
			u64 m_reads = 0, m_bytes = 0, m_hits = 0, m_misses = 0, m_wait_ms = 0, m_slowest_ms = 0, m_seeks = 0, m_errors = 0, m_next = 0;
			clock::time_point m_start{}, m_last_log{};
		};

		// The disc image, as a file.
		class image_file final : public fs::file_base
		{
			std::shared_ptr<session> m_s;
			u64 m_pos = 0;

		public:
			explicit image_file(std::shared_ptr<session> s)
				: m_s(std::move(s))
			{
			}

			fs::stat_t get_stat() override
			{
				fs::stat_t st{};
				st.size = m_s->size();
				return st;
			}

			bool trunc(u64) override
			{
				fs::g_tls_error = fs::error::readonly;
				return false;
			}

			u64 read(void* buffer, u64 count) override
			{
				const u64 n = m_s->read_at(m_pos, buffer, count);
				m_pos += n;
				return n;
			}

			u64 read_at(u64 offset, void* buffer, u64 count) override
			{
				return m_s->read_at(offset, buffer, count);
			}

			u64 write(const void*, u64) override
			{
				fs::g_tls_error = fs::error::readonly;
				return 0;
			}

			u64 seek(s64 offset, fs::seek_mode whence) override
			{
				const s64 base = whence == fs::seek_set ? 0 : whence == fs::seek_cur ? static_cast<s64>(m_pos) : static_cast<s64>(m_s->size());
				const s64 pos = base + offset;

				if (whence > fs::seek_end || pos < 0)
				{
					fs::g_tls_error = fs::error::inval;
					return umax;
				}

				m_pos = static_cast<u64>(pos);
				return m_pos;
			}

			u64 size() override
			{
				return m_s->size();
			}

			fs::file_id get_id() override
			{
				fs::file_id fid{"ps5_disc_play_image"};
				fid.data.resize(sizeof(u32));
				std::memcpy(fid.data.data(), &m_s->gen, sizeof(u32));
				return fid;
			}
		};

		class root_dir final : public fs::dir_base
		{
			fs::dir_entry m_entry;
			bool m_done = false;

		public:
			explicit root_dir(fs::dir_entry e)
				: m_entry(std::move(e))
			{
			}

			bool read(fs::dir_entry& entry) override
			{
				if (m_done)
				{
					return false;
				}

				m_done = true;
				entry = m_entry;
				return true;
			}

			void rewind() override
			{
				m_done = false;
			}
		};

		// The device: its root holds one file, "<ID>.iso".
		class image_device final : public fs::device_base
		{
			std::shared_ptr<session> m_s;
			std::string m_name;

			// 1: the root, 2: the image, 0: nothing of ours
			int what(const std::string& path) const
			{
				std::string_view p = path;

				if (!p.starts_with(fs_prefix))
				{
					return 0;
				}

				p.remove_prefix(fs_prefix.size());

				while (!p.empty() && p.front() == '/')
				{
					p.remove_prefix(1);
				}

				while (!p.empty() && p.back() == '/')
				{
					p.remove_suffix(1);
				}

				return p.empty() ? 1 : p == m_name ? 2 : 0;
			}

		public:
			image_device(std::shared_ptr<session> s, std::string name)
				: m_s(std::move(s))
				, m_name(std::move(name))
			{
				fs_prefix = std::string(k_device_prefix);
			}

			bool stat(const std::string& path, fs::stat_t& info) override
			{
				const int w = what(path);

				if (!w)
				{
					fs::g_tls_error = fs::error::noent;
					return false;
				}

				info = fs::stat_t{};
				info.is_directory = w == 1;
				info.size = w == 2 ? m_s->size() : 0;
				return true;
			}

			bool statfs(const std::string& path, fs::device_stat& info) override
			{
				if (!what(path))
				{
					fs::g_tls_error = fs::error::noent;
					return false;
				}

				info = fs::device_stat{2048, m_s->size(), 0, 0};
				return true;
			}

			std::unique_ptr<fs::file_base> open(const std::string& path, bs_t<fs::open_mode> mode) override
			{
				const int w = what(path);

				if (w != 2)
				{
					fs::g_tls_error = w == 1 ? fs::error::isdir : fs::error::noent;
					return nullptr;
				}

				if (mode & (fs::write + fs::create + fs::trunc + fs::append))
				{
					fs::g_tls_error = fs::error::readonly;
					return nullptr;
				}

				return std::make_unique<image_file>(m_s);
			}

			std::unique_ptr<fs::dir_base> open_dir(const std::string& path) override
			{
				const int w = what(path);

				if (w != 1)
				{
					fs::g_tls_error = w == 2 ? fs::error::notdir : fs::error::noent;
					return nullptr;
				}

				fs::dir_entry e{};
				e.name = m_name;
				e.size = m_s->size();
				return std::make_unique<root_dir>(std::move(e));
			}
		};

		std::mutex g_mutex;
		std::shared_ptr<session> g_session;
		std::atomic<int> g_last{static_cast<int>(failure::none)};

		std::string clean_id(std::string_view id)
		{
			std::string out;

			for (const char c : id)
			{
				if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
				{
					out += c;
				}
			}

			return out;
		}
	}

	std::string image_path(std::string_view title_id)
	{
		const std::string id = clean_id(title_id);
		return std::string(k_device_prefix) + "/" + (id.empty() ? std::string("DISC") : id) + ".iso";
	}

	bool is_image_path(std::string_view path)
	{
		return path.starts_with(k_device_prefix) && (path.size() == k_device_prefix.size() || path[k_device_prefix.size()] == '/');
	}

	void set_test_options(u16 port, u32 cache_blocks, u32 timeout)
	{
		g_opt.port = port;
		g_opt.cache_blocks = cache_blocks;
		g_opt.timeout_ms = timeout;
	}

	bool begin(std::string_view title_id, std::string& why, std::string& notice)
	{
		end();
		g_last = static_cast<int>(failure::none);
		const std::string want = clean_id(title_id);

		// The title's own view of the drive, for the log only (whether a title could ever read the disc itself): nothing is opened.
		struct stat dev_st{};
		const bool dev_seen = ::stat("/dev/cd0", &dev_st) == 0;
		const int dev_errno = dev_seen ? 0 : errno;

		auto first = std::make_unique<link>();
		u16 port = g_opt.port ? g_opt.port : k_port;
		std::string why_main;

		if (!first->connect(port, why_main))
		{
			std::string why_spare;

			if (g_opt.port || !first->connect(k_spare_port, why_spare))
			{
				why = "the PS5SX3 Helper's disc read service does not answer: " + why_main + (why_spare.empty() ? "" : "; " + why_spare) +
					" (a helper older than version 12, or none)";
				notice = "The PS5SX3 Helper does not answer: the disc cannot be played from the drive.";
				ps5::log::error("DISCPLAY", "%s", why.c_str());
				return false;
			}

			port = k_spare_port;
		}

		std::string text(2048, '\0');
		reply r{};
		const int err = first->call(op_open, 0, 0, 0, text.data(), text.size(), r);

		if (err != 0)
		{
			why = err < 0 ? std::string("no answer to DP_OPEN") : err == ENODEV ? std::string("no disc is served (the helper does not have it ready)") :
				fmt::format("DP_OPEN: error %d", err);
			notice = err == ENODEV ? "The disc in the drive is not ready to be played from the drive." :
				"The PS5SX3 Helper does not answer: the disc cannot be played from the drive.";
			ps5::log::error("DISCPLAY", "%s", why.c_str());
			return false;
		}

		text.resize(r.len);
		auto s = std::make_shared<session>();
		s->id = value_of(text, "id");
		s->title = value_of(text, "title");
		s->sectors = std::strtoull(value_of(text, "sectors").c_str(), nullptr, 10);
		s->encrypted = value_of(text, "encrypted") == "1";
		s->helper_cache = value_of(text, "cache_mib");
		s->gen = r.handle;
		s->port = port;
		const u64 tree_len = std::strtoull(value_of(text, "tree").c_str(), nullptr, 10);

		if (static_cast<int>(r.value) < k_helper_version || s->sectors < 32 || s->id.empty())
		{
			why = fmt::format("the helper's answer is not usable (version %llu, %llu sectors, \"%s\")", r.value, s->sectors, s->id);
			notice = "The PS5SX3 Helper does not answer: the disc cannot be played from the drive.";
			ps5::log::error("DISCPLAY", "%s", why.c_str());
			return false;
		}

		if (!want.empty() && s->id != want)
		{
			why = fmt::format("the drive's disc is %s now, not %s", s->id, want);
			notice = "Another disc is in the drive now.";
			ps5::log::error("DISCPLAY", "%s", why.c_str());
			return false;
		}

		// The disc's UDF table, as a Joliet view for RPCS3's ISO reader (the names the PS5's mount shows); without it, the disc's own view.
		std::string view_note = "the disc's own ISO 9660 view (the helper has no UDF table of it)";

		if (tree_len > 0 && tree_len <= (64u << 20))
		{
			std::string tree;
			tree.reserve(static_cast<usz>(tree_len));
			std::vector<char> piece(k_block_bytes);
			bool ok = true;

			while (ok && tree.size() < tree_len)
			{
				reply tr{};
				ok = first->call(op_tree, 0, static_cast<u32>(k_block_bytes), tree.size(), piece.data(), piece.size(), tr) == 0 && tr.len > 0;

				if (ok)
				{
					tree.append(piece.data(), tr.len);
				}
			}

			auto view = std::make_unique<joliet_view>();
			std::string why_view;

			if (!ok)
			{
				view_note = "the disc's own ISO 9660 view (its UDF table did not come)";
			}
			else if (!view->build(tree, s->sectors, why_view))
			{
				view_note = "the disc's own ISO 9660 view (its UDF table is not usable: " + why_view + ")";
			}
			else
			{
				view_note = fmt::format("the disc's UDF names (%llu files, %llu folders, %llu with their data in their entry, %llu empty folder(s)) as a Joliet view",
					view->files, view->folders, view->inline_files, view->empty_folders);
				s->view = std::move(view);
			}

		}

		s->start(std::move(first), g_opt.cache_blocks ? g_opt.cache_blocks : k_default_cache_blocks);

		fs::set_virtual_device(std::string(k_device_key), null_ptr); // (one left by a game that did not end: gone)

		if (!fs::set_virtual_device(std::string(k_device_key), stx::make_shared<image_device>(s, s->id + ".iso")))
		{
			why = fmt::format("the disc image's device could not be made (fs error %u)", static_cast<unsigned>(fs::g_tls_error));
			notice = "The disc cannot be played from the drive (see the log).";
			ps5::log::error("DISCPLAY", "%s", why.c_str());
			return false;
		}

		{
			std::lock_guard lock(g_mutex);
			g_session = s;
		}

		ps5::log::info("DISCPLAY", "playing \"%s\" (%s) from the drive: %llu sectors (%.2f GB), %s, through the PS5SX3 Helper (127.0.0.1:%u, version %llu, its "
			"cache %s MiB; this side's %u MiB), as %s with %s; /dev/cd0 %s", s->title.c_str(), s->id.c_str(), static_cast<unsigned long long>(s->sectors),
			static_cast<double>(s->size()) / 1e9, s->encrypted ? "encrypted (the helper decrypts it with its key)" : "not encrypted", port,
			static_cast<unsigned long long>(r.value), s->helper_cache.c_str(),
			g_opt.cache_blocks ? g_opt.cache_blocks : k_default_cache_blocks, image_path(s->id).c_str(), view_note.c_str(),
			dev_seen ? "is visible to the title (not used)" : fmt::format("is not visible to the title (errno %d)", dev_errno).c_str());
		return true;
	}

	void end()
	{
		std::shared_ptr<session> s;

		{
			std::lock_guard lock(g_mutex);
			s = std::move(g_session);
		}

		if (!s)
		{
			return;
		}

		fs::set_virtual_device(std::string(k_device_key), null_ptr);
		g_last = s->failed.load();
		ps5::log::info("DISCPLAY", "%s at the end: %s", s->id.c_str(), s->summary().c_str());
		ps5::log::info("DISCPLAY", "%s, the helper's side: %s", s->id.c_str(), s->helper_summary().c_str());
		s->closed = true;
		s->close_links();
	}

	bool should_stop()
	{
		std::lock_guard lock(g_mutex);
		return g_session && g_session->failed.load() != static_cast<int>(failure::none);
	}

	failure last_failure()
	{
		{
			std::lock_guard lock(g_mutex);

			if (g_session)
			{
				return static_cast<failure>(g_session->failed.load());
			}
		}

		return static_cast<failure>(g_last.load());
	}

	std::string failure_text()
	{
		switch (last_failure())
		{
		case failure::disc_out: return "The disc was taken out while the game read it: the game was stopped.";
		case failure::unreadable: return "A part of the disc could not be read (clean the disc): the game was stopped.";
		case failure::other_disc: return "The disc in the drive changed while the game read it: the game was stopped.";
		case failure::helper_gone: return "The PS5SX3 Helper stopped answering while the game read the disc: the game was stopped.";
		case failure::none: break;
		}

		return {};
	}
}
