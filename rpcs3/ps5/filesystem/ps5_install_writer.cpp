// RPCS3-PS5 (PS5SX3 TB9): the writer of an install's files (see ps5_install_writer.h).
//
// The local backend: a lane is a thread with a queue; a file is created on the lane that has the fewest files open (then the fewest bytes
// waiting), and its pieces and its close follow on that lane, in order, so that each of the install's reading threads has a lane of its own
// and its next piece is read and decrypted while the last one is written. The buffers are one allocation (of 32 MiB or more, a segment of
// its own in the title heap, which goes back to the console when it is freed), handed out by take() and back when written: when every one
// waits for the storage, take() waits, and the install goes at the storage's pace with a bounded amount in memory.
//
// The files are written with the console's calls themselves (open, pwrite, close): the same few operations a helper process would carry
// out for the title, and their errors are kept (the first one, for the log) and fail the install, where fs::file's write stops the whole
// title on one (its ensure(): a full disk, say). The bytes are counted with the title's other writes (ps5_fswrites.h). No sync per
// file: one sync(2) when the install has written everything, before the install's marker is written.
//
// PS5SX3 TB11: the helper backend. The same lanes, buffers and order, but each lane has a connection to the PS5SX3 Helper's write service
// (rpcs3/ps5/helper/write_service.h: 127.0.0.1:9070, or the spare 9071) and its files are opened, written and closed by the helper, a
// process the console does not slow down; one request at a time per lane, so at most a piece per lane is on its way (helper_terms::window).
// make_writer() uses it when use_helper() named the title's root and the helper answers its ping (version 3 or later) within
// helper_terms::answer_ms; otherwise the title's own writer, as before, and the helper is not asked again for helper_terms::retry_ms. The
// paths go to the helper relative to the title's root (the helper's root is the same folder, by the path it sees). Fallbacks, each to
// the title's own calls: a file the helper refuses to create (a path outside the root, a symbolic link on the way: its O_NOFOLLOW) is
// created by the title; a lane whose connection fails (the helper gone, or no answer for 120 s) drops it for the rest of the install,
// and its open files are opened again by the title (without cutting them) and their pieces written from the one that failed on, which
// the helper had not confirmed (every piece it confirmed is in the file). An error the helper reports for a write or a close (ENOSPC,
// EIO) fails the install as the title's own would. The final sync(2) covers the helper's writes (one kernel, one file system cache).
//
// PS5SX3 TB12: title_files(), the remote writer of Utilities/File.cpp (fs::remote_writer): the title's own files (a game's data install,
// the caches, its saves) are created, written (the big writes and the write buffer's flushes), synced, renamed and their folders made by
// the helper over one shared connection, each call the title's own again when the helper does not do it. See ps5_install_writer.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_entry.h"
#include "ps5/filesystem/ps5_fswrites.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/threading/ps5_thread.h"

#include "Utilities/File.h"
#include "Utilities/StrFmt.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <utility>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

namespace ps5::install
{
	namespace
	{
		double now_s()
		{
			return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		}

		u64 now_ns()
		{
			return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		// The room after a piece's data that a decrypter working in 16-byte blocks may write into (Crypto/unpkg.cpp's decrypt() asks for 32).
		constexpr usz k_piece_room = 64;

		// What the waiting loops and the 10-second lines read: the counters of the latest writer made, while it lives.
		struct shared_counters
		{
			std::atomic<u64> queued{0};
			std::atomic<u64> written{0};
			std::atomic<u64> files{0};
			std::atomic<u64> waiting{0};
			std::atomic<u64> write_calls{0};
			std::atomic<u64> write_ns{0};
			std::atomic<u64> create_calls{0};
			std::atomic<u64> create_ns{0};
		};

		std::mutex g_current_mutex;
		const shared_counters* g_current = nullptr;
		std::string g_current_backend;

		// The PS5SX3 Helper's write service: its protocol (must match rpcs3/ps5/helper/write_service.h, which documents it).
		namespace hw
		{
			constexpr u32 req_magic = 0x57483553; // "S5HW"
			constexpr u32 rep_magic = 0x52483553; // "S5HR"
			constexpr u32 min_version = 3;
			constexpr u32 roots_version = 6; // PS5SX3 TB14: op_roots and op_fsinfo (the game data folder on a drive)
			constexpr u32 io_timeout_ms = 120000; // an answer to a write (the storage stalling), after which the lane writes itself

			enum op : u16
			{
				op_ping = 1,
				op_open = 2,
				op_write = 3,
				op_truncate = 4,
				op_fsync = 5,
				op_close = 6,
				op_mkdir = 7,
				op_rename = 8,
				op_roots = 9,
				op_fsinfo = 10,
			};

			enum flag : u16
			{
				f_create = 1,
				f_trunc = 2,
				f_excl = 4,
				f_mkdirs = 8,
			};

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

			// One connection to the service. call() is -1 when the connection failed (it is closed then), else the reply's err (0, or an errno).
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

				bool connect(u16 port, u32 timeout_ms, std::string& why)
				{
					drop();
					m_fd = ::socket(AF_INET, SOCK_STREAM, 0);

					if (m_fd < 0)
					{
						why = fmt::format("no socket (errno %d)", errno);
						return false;
					}

					set_timeout(timeout_ms);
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

					return true;
				}

				// The helper's version and root, within the timeout given to connect().
				bool ping(u32& version, u32& max_data, std::string& root, std::string& why)
				{
					reply r{};
					std::string payload;

					if (call(op_ping, 0, 0, 0, nullptr, 0, r, &payload) != 0)
					{
						why = "no answer to the version request";
						return false;
					}

					version = static_cast<u32>(r.value);
					max_data = r.handle;
					root = std::move(payload);
					set_timeout(io_timeout_ms);
					return true;
				}

				int call(u16 op, u16 flags, u32 handle, u64 offset, const void* data, u32 len, reply& r, std::string* payload = nullptr)
				{
					if (m_fd < 0)
					{
						return -1;
					}

					const request q{req_magic, op, flags, handle, len, offset};

					if (!put(&q, sizeof(q)) || (len && !put(data, len)) || !get(&r, sizeof(r)) || r.magic != rep_magic || r.len > 4096)
					{
						drop();
						return -1;
					}

					if (r.len)
					{
						std::string text(r.len, '\0');

						if (!get(text.data(), r.len))
						{
							drop();
							return -1;
						}

						if (payload)
						{
							*payload = std::move(text);
						}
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

				void set_timeout(u32 ms)
				{
					timeval tv{};
					tv.tv_sec = static_cast<time_t>(ms / 1000);
					tv.tv_usec = static_cast<suseconds_t>((ms % 1000) * 1000);
					::setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
					::setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
				}

			private:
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
							return false;
						}

						c += got;
						n -= static_cast<usz>(got);
					}

					return true;
				}

				int m_fd = -1;
			};
		}

		// What use_helper() set, and when the helper may be asked again after it did not answer.
		struct helper_setup
		{
			std::mutex mutex;
			bool on = false;
			std::string title_root;
			std::vector<std::string> extra_roots; // PS5SX3 TB14: set_helper_roots()
			helper_terms terms;
			std::chrono::steady_clock::time_point retry_at{};
		};

		// PS5SX3 TB14: whether the helper took the extra folders (set_helper_roots()) the last time one was asked: 1 yes, 0 not asked yet, -1 no
		// (an older helper, or it refused them). The paths under them go to the helper as "@<n>/..." only while it is 1.
		std::atomic<int> g_extras{0};

		// The NUL-ended folders of op_roots.
		std::string roots_payload(const std::vector<std::string>& roots)
		{
			std::string data;

			for (const std::string& r : roots)
			{
				data += r;
				data += '\0';
			}

			return data;
		}

		// What the helper said of the extra folders, logged when it changes.
		void note_extras(bool taken, const std::vector<std::string>& roots, const std::string& why)
		{
			const int now = taken ? 1 : -1;

			if (g_extras.exchange(now) != now)
			{
				std::string list;

				for (const std::string& r : roots)
				{
					list += (list.empty() ? "" : ", ") + r;
				}

				if (taken)
				{
					ps5::log::info("HDD0", "the PS5SX3 Helper writes to the game data folder too (%s)", list.c_str());
				}
				else
				{
					ps5::log::warning("HDD0", "the PS5SX3 Helper does not write to the game data folder %s (%s): the title writes there itself", list.c_str(), why.c_str());
				}
			}
		}

		// The path as the helper takes it: relative to the title's root, or "@<n>/..." under the n-th extra folder (when the helper took them);
		// empty when it is under none.
		std::string relative_to(const std::string& root, const std::string& path);

		std::string helper_path(const std::string& title_root, const std::vector<std::string>& extras, bool extras_ok, const std::string& path)
		{
			if (std::string rel = relative_to(title_root, path); !rel.empty())
			{
				return rel;
			}

			if (extras_ok)
			{
				for (usz i = 0; i < extras.size(); i++)
				{
					if (std::string rel = relative_to(extras[i], path); !rel.empty())
					{
						return "@" + std::to_string(i + 1) + "/" + rel;
					}
				}
			}

			return {};
		}

		helper_setup& helper_config()
		{
			static helper_setup s;
			return s;
		}

		// PS5SX3 TB12: title_files() starts again (use_helper() named a helper): its connection dropped, the helper asked at the next call.
		void reset_title_files();

		// The helper that answered, for one writer.
		struct helper_target
		{
			u16 port = 0;
			u32 version = 0;
			u32 max_data = 0;
			u32 answer_ms = 3000;
			std::string title_root;
			std::string wanted_root; // PS5SX3: helper_terms::root; empty: a helper of any root will do
			std::string helper_root;
			std::vector<std::string> extra_roots; // PS5SX3 TB14: sent once the version is known (op_roots)
			bool extras_ok = false;               // ... and taken
		};

		// PS5SX3: whether the helper that answered on `port` works on the root the title wants (helper_terms::root); `why` says it when not. The
		// title used whichever helper answered first, and the paths go there without the root: with one of another folder the title's files were
		// made, renamed and written in that folder. In 1.0 the compiled modules a game had just written were then "not there" (DuckTales:
		// Remastered and Midnight Club: Los Angeles stood still, FIFA World Cup Brazil and DiRT 2 ended), and the other folder's files of the
		// same names were emptied. (AI-assisted)
		bool right_root(const std::string& wanted, const std::string& root, u16 port, std::string& why)
		{
			struct stat a{};
			struct stat b{};

			// (one that names no root is as before; the same folder by another name, a link's too, is the same)
			if (wanted.empty() || root.empty() || root == wanted ||
				(::stat(wanted.c_str(), &a) == 0 && ::stat(root.c_str(), &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino))
			{
				return true;
			}

			why = fmt::format("the helper on 127.0.0.1:%u works on %s, not on %s", port, root, wanted);
			return false;
		}

		// Connects and asks its version: true when it is one with the write service.
		bool reach_helper(u16 port, u32 timeout_ms, hw::link& l, helper_target& t, std::string& why)
		{
			if (!l.connect(port, timeout_ms, why))
			{
				return false;
			}

			if (!l.ping(t.version, t.max_data, t.helper_root, why))
			{
				return false;
			}

			if (t.version < hw::min_version || t.max_data == 0)
			{
				why = fmt::format("127.0.0.1:%u answers as version %u, without the write service", port, t.version);
				l.drop();
				return false;
			}

			if (!right_root(t.wanted_root, t.helper_root, port, why))
			{
				l.drop();
				return false;
			}

			t.port = port;
			t.extras_ok = false;

			// PS5SX3 TB14: the game data folder on a drive (and its parents made by the helper when they are not there).
			if (!t.extra_roots.empty())
			{
				if (t.version < hw::roots_version)
				{
					note_extras(false, t.extra_roots, fmt::format("its version %u is older than 6", t.version));
				}
				else
				{
					const std::string data = roots_payload(t.extra_roots);
					hw::reply r{};
					const int err = l.call(hw::op_roots, hw::f_mkdirs, 0, 0, data.data(), static_cast<u32>(data.size()), r);

					if (err < 0)
					{
						why = fmt::format("127.0.0.1:%u did not answer about the game data folder", port);
						return false;
					}

					t.extras_ok = err == 0;
					note_extras(t.extras_ok, t.extra_roots, err ? std::string(std::strerror(err)) : std::string());
				}
			}

			return true;
		}

		class local_writer final : public writer
		{
			struct file_state
			{
				u32 id = 0;
				std::string path;
				bool overwrite = false;
				u32 lane = 0;
				int fd = -1;         // its lane's thread only
				bool failed = false; // its lane's thread only
				u32 remote = 0;      // the helper's handle while the helper writes it (its lane's thread only)
			};

			struct op
			{
				enum class kind : u8
				{
					create,
					write,
					close,
				};

				kind what = kind::create;
				file_state* file = nullptr;
				u64 offset = 0;
				u32 slot = 0;
				usz size = 0;
			};

			struct lane
			{
				std::mutex mutex;
				std::condition_variable wake; // an operation, or the stop
				std::condition_variable idle; // nothing queued, nothing running
				std::deque<op> ops;
				bool busy = false;
				bool stop = false;
				std::atomic<u32> open{0};    // files created and not closed, as the callers see them
				std::atomic<u64> waiting{0}; // bytes queued and not written
				std::thread thread;
				std::string name;
				std::unique_ptr<hw::link> helper; // the connection to the helper (its thread only, after the constructor); gone when it failed
			};

		public:
			explicit local_writer(options opt, const helper_target* helper = nullptr)
				: m_opt(std::move(opt))
			{
				m_opt.lanes = std::clamp<u32>(m_opt.lanes, 1, 16);
				m_opt.piece = std::clamp<usz>(m_opt.piece, 64 * 1024, 64u << 20);
				m_stride = m_opt.piece + k_piece_room;

				// One allocation for all the buffers; fewer of them if the memory is not there, or if the install is small (an update of a few
				// MiB needs no 80 MiB).
				u32 buffers = std::max<u32>(m_opt.buffers ? m_opt.buffers : m_opt.lanes * 2 + 2, 2);

				if (m_opt.expected_bytes)
				{
					buffers = static_cast<u32>(std::clamp<u64>(m_opt.expected_bytes / m_opt.piece + 2, 2, buffers));
				}

				while (true)
				{
					m_memory.reset(new (std::nothrow) u8[m_stride * buffers]);

					if (m_memory || buffers <= 2)
					{
						break;
					}

					buffers = std::max<u32>(buffers / 2, 2);
				}

				if (!m_memory)
				{
					// Not even two pieces: one small buffer, and every operation done by the caller.
					m_stride = (1u << 20) + k_piece_room;
					m_opt.piece = 1u << 20;
					buffers = 1;
					m_memory.reset(new u8[m_stride]);
					m_inline = true;
				}

				m_buffers = buffers;

				for (u32 i = 0; i < buffers; i++)
				{
					m_free.push_back(buffers - 1 - i);
				}

				// Every lane first, then their threads (a thread is given its lane, and never looks at the list, which does not change after this).
				for (u32 i = 0; i < m_opt.lanes && !m_inline; i++)
				{
					m_lanes.emplace_back(std::make_unique<lane>())->name = fmt::format("PKG Writer %u", i + 1);
				}

				if (helper && !m_lanes.empty())
				{
					// A connection a lane, made now (on the loopback a connection is there at once or refused); a lane that gets none writes
					// itself.
					m_target = *helper;
					u32 linked = 0;
					std::string why;

					for (auto& l : m_lanes)
					{
						auto link = std::make_unique<hw::link>();
						helper_target t;
						t.extra_roots = m_target.extra_roots;
						t.wanted_root = m_target.wanted_root;

						if (reach_helper(m_target.port, m_target.answer_ms, *link, t, why) && t.extras_ok == m_target.extras_ok)
						{
							l->helper = std::move(link);
							linked++;
						}
					}

					m_helper_lanes = linked;

					if (linked)
					{
						ps5::log::info("PKG", "%s: the files are written by the PS5SX3 Helper (version %u, 127.0.0.1:%u, root %s): %u of %zu lane(s) connected",
							m_opt.label.c_str(), m_target.version, m_target.port, m_target.helper_root.c_str(), linked, m_lanes.size());
					}
					else
					{
						ps5::log::warning("PKG", "%s: the PS5SX3 Helper answered but no lane could connect (%s): the title writes the files", m_opt.label.c_str(), why.c_str());
					}
				}

				for (auto& l : m_lanes)
				{
					l->thread = std::thread([this, l = l.get()]() { run(*l); });
				}

				m_inline = m_lanes.empty();

				std::lock_guard lock(g_current_mutex);
				g_current = &m_counters;
				g_current_backend = std::string(name());
			}

			~local_writer() override
			{
				{
					std::lock_guard lock(g_current_mutex);

					if (g_current == &m_counters)
					{
						g_current = nullptr;
					}
				}

				if (!m_finished)
				{
					abort();
					finish();
				}

				for (auto& l : m_lanes)
				{
					{
						std::lock_guard lock(l->mutex);
						l->stop = true;
					}

					l->wake.notify_all();

					if (l->thread.joinable())
					{
						l->thread.join();
					}
				}
			}

			std::string_view name() const override
			{
				return m_helper_lanes ? "the helper" : "the title";
			}

			usz piece_size() const override
			{
				return m_opt.piece;
			}

			bool make_dir(const std::string& path) override
			{
				if (fs::create_path(path))
				{
					return true;
				}

				fail_text(fmt::format("cannot make the folder %s: %s", path, fs::g_tls_error));
				return false;
			}

			u32 create(const std::string& path, u64 /*size*/, bool overwrite) override
			{
				if (m_failed || m_aborted)
				{
					return 0;
				}

				// The lane with the fewest files open, then the fewest bytes waiting.
				u32 best = 0;

				for (u32 i = 1; i < m_lanes.size(); i++)
				{
					const u32 open_i = m_lanes[i]->open.load(), open_best = m_lanes[best]->open.load();

					if (open_i < open_best || (open_i == open_best && m_lanes[i]->waiting.load() < m_lanes[best]->waiting.load()))
					{
						best = i;
					}
				}

				file_state* f = nullptr;
				u32 id = 0;
				{
					std::lock_guard lock(m_files_mutex);
					id = ++m_next_id;
					auto state = std::make_unique<file_state>();
					state->id = id;
					state->path = path;
					state->overwrite = overwrite;
					state->lane = best;
					f = state.get();
					m_files.emplace(id, std::move(state));
				}

				if (!m_inline)
				{
					m_lanes[best]->open++;
				}

				m_counters.files++;
				push(best, {op::kind::create, f});
				return id;
			}

			piece take() override
			{
				std::unique_lock lock(m_pool_mutex);
				m_pool_cv.wait(lock, [&] { return !m_free.empty(); });
				const u32 slot = m_free.back();
				m_free.pop_back();
				return {m_memory.get() + usz{slot} * m_stride, 0, m_stride, slot};
			}

			void write(u32 file, u64 offset, piece&& p) override
			{
				file_state* f = find(file);

				if (!f || m_aborted || m_failed || !p.data)
				{
					release(std::move(p));
					return;
				}

				m_counters.queued += p.size;
				m_counters.waiting++;

				if (!m_inline)
				{
					m_lanes[f->lane]->waiting += p.size;
				}

				push(f->lane, {op::kind::write, f, offset, p.slot, p.size});
				p = {};
			}

			void release(piece&& p) override
			{
				if (p.data)
				{
					give_back(p.slot);
				}

				p = {};
			}

			void close(u32 file) override
			{
				file_state* f = find(file);

				if (!f)
				{
					return;
				}

				if (!m_inline)
				{
					m_lanes[f->lane]->open--;
				}

				push(f->lane, {op::kind::close, f});
			}

			bool finish() override
			{
				if (m_finished)
				{
					return m_result;
				}

				for (auto& l : m_lanes)
				{
					std::unique_lock lock(l->mutex);
					l->idle.wait(lock, [&] { return l->ops.empty() && !l->busy; });
				}

				bool ok = !m_failed && !m_aborted;

				if (ok && m_counters.files)
				{
					// One sync for the whole install (sync(2): what every file system holds is put on its way to the storage), before the
					// caller writes the install's marker.
					const u64 t0 = now_ns();
					fs::sync();
					m_sync_ns = now_ns() - t0;
				}

				m_finished = true;
				m_result = ok;
				return ok;
			}

			void abort() override
			{
				m_aborted = true;

				// Queued pieces are given back unwritten as the lanes reach them (they only skip); nothing else to do here.
				for (auto& l : m_lanes)
				{
					l->wake.notify_all();
				}
			}

			bool failed() const override
			{
				return m_failed;
			}

			std::string error() const override
			{
				std::lock_guard lock(m_error_mutex);
				return m_error;
			}

			bool no_room() const override
			{
				return m_no_room;
			}

			counters count() const override
			{
				return {m_counters.queued.load(), m_counters.written.load(), m_counters.files.load(), m_counters.waiting.load()};
			}

			std::string summary() const override
			{
				const u64 calls = m_counters.write_calls.load(), ns = m_counters.write_ns.load();
				const u64 creates = m_counters.create_calls.load(), cns = m_counters.create_ns.load();

				std::string helper;

				if (m_helper_lanes)
				{
					const u64 by_helper = m_helper_bytes.load(), all = m_counters.written.load();
					const u32 dropped = m_helper_dropped.load(), refused = m_helper_refused.load();
					helper = fmt::format(" (%u MiB by the helper, %u MiB by the title", by_helper >> 20, (all - std::min(all, by_helper)) >> 20);

					if (dropped)
					{
						helper += fmt::format("; the helper stopped answering on %u lane(s)", dropped);
					}

					if (refused)
					{
						helper += fmt::format("; %u file(s) it did not create", refused);
					}

					helper += ")";
				}

				return fmt::format("%u MiB in %u file(s) by %s%s: %u write(s) of up to %u MiB, %.1f s in them (%.1f ms each on average, the longest %.2f s), "
					"%u creation(s) (%.1f ms each), %u lane(s), %u buffer(s); sync %.2f s", m_counters.written.load() >> 20, m_counters.files.load(), name(), helper, calls,
					m_opt.piece >> 20, ns / 1e9, calls ? ns / 1e6 / calls : 0.0, m_longest_write_ns.load() / 1e9, creates, creates ? cns / 1e6 / creates : 0.0,
					std::max<usz>(m_lanes.size(), 1), m_buffers, m_sync_ns / 1e9);
			}

		private:
			file_state* find(u32 id)
			{
				std::lock_guard lock(m_files_mutex);
				const auto it = m_files.find(id);
				return it == m_files.end() ? nullptr : it->second.get();
			}

			void push(u32 index, op o)
			{
				if (m_inline)
				{
					// No lane threads: the caller does it, one caller at a time.
					std::lock_guard lock(m_inline_mutex);
					execute(o);
					return;
				}

				lane& l = *m_lanes[index];
				{
					std::lock_guard lock(l.mutex);
					l.ops.push_back(o);
				}

				l.wake.notify_one();
			}

			void run(lane& l)
			{
				ps5::thread::scoped_thread listed(l.name.c_str());

				while (true)
				{
					op o;
					{
						std::unique_lock lock(l.mutex);
						l.busy = false;

						if (l.ops.empty())
						{
							l.idle.notify_all();
						}

						l.wake.wait(lock, [&] { return !l.ops.empty() || l.stop; });

						if (l.ops.empty())
						{
							break;
						}

						o = l.ops.front();
						l.ops.pop_front();
						l.busy = true;
					}

					execute(o, &l);
				}
			}

			// The path as the helper takes it: relative to the title's root, or (PS5SX3 TB14) "@<n>/..." under the game data folder on a drive
			// when the helper took it (empty when it is under neither).
			std::string relative(const std::string& path) const
			{
				return helper_path(m_target.title_root, m_target.extra_roots, m_target.extras_ok, path);
			}

			// The lane's connection failed: the title writes the rest of its files (each opened again where the helper had it).
			void drop_helper(lane& l, const file_state& f, const char* during)
			{
				if (l.helper)
				{
					l.helper.reset();
					m_helper_dropped++;
					ps5::log::warning("PKG", "%s: the PS5SX3 Helper stopped answering on %s (%s %s): the title writes that lane's files from here",
						m_opt.label.c_str(), l.name.c_str(), during, f.path.c_str());
					auto& h = helper_config();
					std::lock_guard lock(h.mutex);
					h.retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(h.terms.retry_ms);
				}
			}

			// A file the helper had open, now written by the title: opened again as it is (nothing cut), the pieces from here on by the title.
			void take_back(file_state& f)
			{
				f.remote = 0;
				const int fd = ::open(f.path.c_str(), O_WRONLY | O_CLOEXEC);

				if (fd < 0)
				{
					fail(f, "cannot open again (the helper had it)", errno);
				}
				else
				{
					f.fd = fd;
				}
			}

			// Creates the file through the helper: true when the helper has it (or it failed for good), false when the title is to create it.
			bool create_on_helper(lane& l, file_state& f)
			{
				const std::string rel = relative(f.path);

				if (rel.empty())
				{
					note_refused(f, "not under the title's root nor a game data folder the helper took");
					return false;
				}

				hw::reply r{};
				const u64 t0 = now_ns();
				const int err = l.helper->call(hw::op_open, static_cast<u16>(hw::f_create | (f.overwrite ? hw::f_trunc : hw::f_excl)), 0, 0, rel.data(),
					static_cast<u32>(rel.size()), r);
				m_counters.create_ns += now_ns() - t0;
				m_counters.create_calls++;

				if (err == 0)
				{
					f.remote = r.handle;
					return true;
				}

				if (err == EEXIST && !f.overwrite)
				{
					fail(f, "cannot create", EEXIST);
					return true;
				}

				if (err < 0)
				{
					// (the helper may have made it before it went: the title's own creation empties it)
					drop_helper(l, f, "creating");
					f.overwrite = true;
					return false;
				}

				note_refused(f, std::strerror(err));
				return false;
			}

			void note_refused(const file_state& f, const char* why)
			{
				if (m_helper_refused++ == 0)
				{
					ps5::log::warning("PKG", "%s: the PS5SX3 Helper did not create %s (%s): the title creates the files it does not", m_opt.label.c_str(), f.path.c_str(), why);
				}
			}

			// A piece through the helper, in messages of max_data at most. 0 when written, an errno, or -1 when the connection failed.
			int write_on_helper(lane& l, const file_state& f, const u8* data, usz size, u64 offset)
			{
				while (size)
				{
					const u32 n = static_cast<u32>(std::min<usz>(size, m_target.max_data));
					hw::reply r{};
					const u64 t0 = now_ns();
					const int err = l.helper->call(hw::op_write, 0, f.remote, offset, data, n, r);
					const u64 took = now_ns() - t0;
					m_counters.write_ns += took;
					m_counters.write_calls++;

					for (u64 longest = m_longest_write_ns.load(); took > longest && !m_longest_write_ns.compare_exchange_weak(longest, took);)
					{
					}

					if (err != 0)
					{
						return err;
					}

					data += n;
					size -= n;
					offset += n;
				}

				return 0;
			}

			void execute(const op& o, lane* l = nullptr)
			{
				file_state& f = *o.file;
				const bool linked = l && l->helper;

				// A file of the helper's on a lane whose connection failed meanwhile: the title's from now on.
				if (f.remote && !linked && !f.failed)
				{
					take_back(f);
				}

				switch (o.what)
				{
				case op::kind::create:
				{
					if (m_aborted || m_failed)
					{
						f.failed = true;
						break;
					}

					if (linked && create_on_helper(*l, f))
					{
						break;
					}

					const u64 t0 = now_ns();
					const int fd = ::open(f.path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | (f.overwrite ? O_TRUNC : O_EXCL), S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
					m_counters.create_ns += now_ns() - t0;
					m_counters.create_calls++;

					if (fd < 0)
					{
						fail(f, "cannot create", errno);
					}
					else
					{
						f.fd = fd;
					}

					break;
				}
				case op::kind::write:
				{
					if (f.remote && !f.failed && !m_aborted && !m_failed)
					{
						const int err = write_on_helper(*l, f, m_memory.get() + usz{o.slot} * m_stride, o.size, o.offset);

						if (err == 0)
						{
							m_counters.written += o.size;
							m_helper_bytes += o.size;

							if (m_opt.on_written)
							{
								m_opt.on_written(o.size);
							}
						}
						else if (err > 0)
						{
							fail(f, "cannot write (the helper)", err);
						}
						else
						{
							// The helper did not confirm this piece: the title opens the file again and writes it, and the rest.
							drop_helper(*l, f, "writing");
							take_back(f);
						}
					}

					if (!f.remote && !f.failed && f.fd >= 0 && !m_aborted && !m_failed)
					{
						const u8* data = m_memory.get() + usz{o.slot} * m_stride;
						usz left = o.size;
						u64 at = o.offset;

						while (left)
						{
							// PS5SX3 TB13: once the console slows the title's writes down (a write call of half a second or more), a piece goes in
							// calls of 1 MiB, and a stop (abort()) is seen between them: at ~0.5 MiB/s one 8 MiB call held the stop of an install
							// for some 16 s on each lane (the tester's "crashes when trying to stop the install"). Before that, one call a piece.
							if (m_aborted)
							{
								break;
							}

							const usz call = m_slow_calls.load() ? std::min<usz>(left, 1u << 20) : left;
							const u64 t0 = now_ns();
							const auto r = ::pwrite(f.fd, data, call, static_cast<off_t>(at));
							const u64 took = now_ns() - t0;
							m_counters.write_ns += took;
							m_counters.write_calls++;

							if (took >= 500'000'000ull)
							{
								m_slow_calls = true;
							}

							for (u64 longest = m_longest_write_ns.load(); took > longest && !m_longest_write_ns.compare_exchange_weak(longest, took);)
							{
							}

							if (r > 0)
							{
								ps5::fswrites::count(static_cast<u64>(r));
								data += r;
								left -= static_cast<usz>(r);
								at += static_cast<u64>(r);
							}
							else if (r < 0 && errno == EINTR)
							{
								continue;
							}
							else
							{
								fail(f, "cannot write", r < 0 ? errno : ENOSPC);
								break;
							}
						}

						if (!left)
						{
							m_counters.written += o.size;

							if (m_opt.on_written)
							{
								m_opt.on_written(o.size);
							}
						}
					}

					if (!m_inline)
					{
						m_lanes[f.lane]->waiting -= o.size;
					}

					m_counters.waiting--;
					give_back(o.slot);
					break;
				}
				case op::kind::close:
				{
					if (f.remote && !(l && l->helper))
					{
						f.remote = 0; // (a failed file of a lane whose connection went since: the helper closed it with the connection)
					}

					if (f.remote)
					{
						hw::reply r{};
						const int err = l->helper->call(hw::op_close, 0, f.remote, 0, nullptr, 0, r);
						f.remote = 0;

						if (err > 0 && !f.failed)
						{
							fail(f, "cannot close (the helper)", err);
						}
						else if (err < 0)
						{
							// (every piece was confirmed written; the helper closes what a connection left open)
							drop_helper(*l, f, "closing");
						}
					}

					if (f.fd >= 0)
					{
						if (::close(f.fd) != 0 && !f.failed)
						{
							fail(f, "cannot close", errno);
						}

						f.fd = -1;
					}

					// Its last operation: the file's state goes.
					std::lock_guard lock(m_files_mutex);
					m_files.erase(f.id);
					break;
				}
				}
			}

			void give_back(u32 slot)
			{
				{
					std::lock_guard lock(m_pool_mutex);
					m_free.push_back(slot);
				}

				m_pool_cv.notify_one();
			}

			void fail(file_state& f, const char* what, int err)
			{
				f.failed = true;

				if (err == ENOSPC || err == EDQUOT)
				{
					m_no_room = true;
				}

				fail_text(fmt::format("%s %s: %s", what, f.path, std::strerror(err)));
			}

			void fail_text(std::string text)
			{
				{
					std::lock_guard lock(m_error_mutex);

					if (m_error.empty())
					{
						ps5::log::error("PKG", "%s: %s", m_opt.label.c_str(), text.c_str());
						m_error = std::move(text);
					}
				}

				m_failed = true;
			}

			options m_opt;
			usz m_stride = 0;
			u32 m_buffers = 0;
			std::unique_ptr<u8[]> m_memory;
			std::vector<u32> m_free;
			std::mutex m_pool_mutex;
			std::condition_variable m_pool_cv;

			std::vector<std::unique_ptr<lane>> m_lanes;
			bool m_inline = false;
			std::mutex m_inline_mutex;

			std::mutex m_files_mutex;
			std::unordered_map<u32, std::unique_ptr<file_state>> m_files;
			u32 m_next_id = 0;

			std::atomic<bool> m_failed{false};
			std::atomic<bool> m_no_room{false};
			std::atomic<bool> m_aborted{false};
			mutable std::mutex m_error_mutex;
			std::string m_error;

			shared_counters m_counters;
			helper_target m_target;
			u32 m_helper_lanes = 0;
			std::atomic<u64> m_helper_bytes{0};
			std::atomic<u32> m_helper_dropped{0};
			std::atomic<u32> m_helper_refused{0};
			std::atomic<u64> m_longest_write_ns{0};
			std::atomic<bool> m_slow_calls{false}; // PS5SX3 TB13: a title's write call took half a second or more: 1 MiB calls from then on
			u64 m_sync_ns = 0;
			bool m_finished = false;
			bool m_result = false;
		};
	}

	std::unique_ptr<writer> make_local_writer(options opt)
	{
		return std::make_unique<local_writer>(std::move(opt));
	}

	// PS5SX3 TB12.1: set_title_file_routing().
	static std::atomic<bool> g_title_routing{false};

	void use_helper(std::string title_root, helper_terms terms)
	{
		while (title_root.size() > 1 && title_root.back() == '/')
		{
			title_root.pop_back();
		}

		auto& h = helper_config();
		bool on = false;
		{
			std::lock_guard lock(h.mutex);
			h.on = on = !title_root.empty();
			h.title_root = std::move(title_root);
			h.terms = std::move(terms);

			if (h.terms.root.empty())
			{
				h.terms.root = h.title_root;
			}

			h.terms.root = ps5::entry::trimmed(h.terms.root);
			h.retry_at = {};
		}

		// PS5SX3 TB12: the title's own files through the helper too (title_files(); a new connection to the helper named now). TB12.1: only
		// when set_title_file_routing() allows it.
		reset_title_files();
		fs::set_remote_writer(on && g_title_routing.load() ? &title_files() : nullptr);
	}

	void set_helper_roots(std::vector<std::string> folders)
	{
		for (std::string& f : folders)
		{
			while (f.size() > 1 && f.back() == '/')
			{
				f.pop_back();
			}
		}

		auto& h = helper_config();
		{
			std::lock_guard lock(h.mutex);

			if (h.extra_roots == folders)
			{
				return;
			}

			h.extra_roots = std::move(folders);
		}

		g_extras = 0;
		reset_title_files(); // (their next connections tell the helper)
	}

	int helper_roots_state()
	{
		return g_extras.load();
	}

	long long console_free_bytes()
	{
		std::string why;
		const ps5::hdd0::helper_fs h = helper_fs_info("/data", why);
		return h.answered ? h.free_bytes : -1;
	}

	namespace
	{
		// A connection of its own to the helper that answers (its port, then the spare one), for one question about a drive.
		bool reach_for_drive(hw::link& l, helper_target& t, std::string& why)
		{
			why.clear();
			auto& h = helper_config();
			helper_terms terms;
			{
				std::lock_guard lock(h.mutex);

				if (!h.on)
				{
					why = "the PS5SX3 Helper is not used";
					return false;
				}

				terms = h.terms;
			}

			for (const u16 port : {terms.port, terms.spare_port})
			{
				std::string why_here;

				if (!port || !reach_helper(port, std::min<u32>(terms.answer_ms, 1500), l, t, why_here))
				{
					why += port ? (why.empty() ? "" : "; ") + why_here : std::string();
					continue;
				}

				if (t.version < hw::roots_version)
				{
					why = fmt::format("the PS5SX3 Helper that runs is version %u (drives need 6)", t.version);
					return false;
				}

				return true;
			}

			if (why.empty())
			{
				why = "the PS5SX3 Helper does not answer";
			}

			return false;
		}
	}

	ps5::hdd0::helper_fs helper_fs_info(const std::string& path, std::string& why)
	{
		hw::link l;
		helper_target t;

		if (!reach_for_drive(l, t, why))
		{
			return {};
		}

		hw::reply r{};
		std::string text;
		const int err = l.call(hw::op_fsinfo, 0, 0, 0, path.data(), static_cast<u32>(path.size()), r, &text);

		if (err != 0)
		{
			why = err < 0 ? std::string("no answer") : std::string(std::strerror(err));
			return {};
		}

		return ps5::hdd0::parse_helper_fs(text, r.value, t.version);
	}

	bool helper_makes_folders(const std::vector<std::string>& folders, std::string& why)
	{
		hw::link l;
		helper_target t;

		if (!reach_for_drive(l, t, why))
		{
			return false;
		}

		hw::reply r{};
		const std::string data = roots_payload(folders);
		const int err = l.call(hw::op_roots, hw::f_mkdirs, 0, 0, data.data(), static_cast<u32>(data.size()), r);

		if (err != 0)
		{
			why = err < 0 ? std::string("no answer") : std::string(std::strerror(err));
		}

		return err == 0;
	}

	namespace
	{
		// The free bytes the helper counts on the storage `path` is on (-1: it does not say), and that storage: a drive, or the console's.
		long long free_where(const std::string& path, std::string& place)
		{
			place = ps5::hdd0::drive_of(path);

			if (place.empty())
			{
				place = "/data";
			}

			std::string why;
			const ps5::hdd0::helper_fs h = helper_fs_info(place, why);
			return h.answered ? h.free_bytes : -1;
		}

		std::mutex g_kept_mutex;
		std::map<std::string, u64> g_kept; // a storage -> the free bytes the PS5 did not give there any more
	}

	bool no_room_for(const std::string& path, u64 bytes, std::string& words)
	{
		std::string place;
		const long long free = free_where(path, place);

		if (free < 0)
		{
			return false;
		}

		u64 kept = 0;
		{
			std::lock_guard lock(g_kept_mutex);

			if (const auto it = g_kept.find(place); it != g_kept.end())
			{
				kept = it->second;
			}
		}

		words = fmt::format("%llu MiB needed, %llu MiB free on %s%s", static_cast<unsigned long long>(bytes >> 20), static_cast<unsigned long long>(free >> 20), place,
			kept ? fmt::format(", %llu MiB of them kept by the PS5", static_cast<unsigned long long>(kept >> 20)) : std::string());
		return bytes + kept > static_cast<u64>(free);
	}

	void note_no_room(const std::string& path)
	{
		std::string place;
		const long long free = free_where(path, place);

		if (free < 0)
		{
			ps5::log::warning("PKG", "the PS5 refused a write on %s for want of room (the PS5SX3 Helper does not say how much is free)", place.c_str());
			return;
		}

		ps5::log::warning("PKG", "the PS5 refused a write on %s for want of room, with %llu MiB free by the PS5SX3 Helper's count", place.c_str(),
			static_cast<unsigned long long>(free >> 20));

		// (A few consoles refused with 50 GB and more left by this count, why is not known: that is not what the PS5 keeps, and taken for it, it would
		// turn away every package after this one.)
		if (free > 8ll << 30)
		{
			return;
		}

		std::lock_guard lock(g_kept_mutex);
		g_kept[place] = static_cast<u64>(free);
	}

	std::string helper_fs_type(const std::string& path, u64* free_bytes, std::string& why)
	{
		const ps5::hdd0::helper_fs a = helper_fs_info(path, why);

		if (free_bytes && a.answered)
		{
			*free_bytes = static_cast<u64>(std::max<long long>(0, a.free_bytes));
		}

		return a.type;
	}

	void set_title_file_routing(bool on)
	{
		if (g_title_routing.exchange(on) == on)
		{
			return;
		}

		auto& h = helper_config();
		bool helper_on = false;
		{
			std::lock_guard lock(h.mutex);
			helper_on = h.on;
		}

		ps5::log::info("FS", "the title's own files are %s (ps5.yml Helper File Writes)", on ? "written by the PS5SX3 Helper when it runs" : "written by the title");
		fs::set_remote_writer(on && helper_on ? &title_files() : nullptr);
	}

	std::unique_ptr<writer> make_writer(options opt)
	{
		// The helper's writer when it answers its version request within answer_ms (its port, then the spare one); else the title's own,
		// and the helper is not asked again before retry_ms.
		auto& h = helper_config();
		helper_target target;
		std::string why;
		bool found = false;
		{
			std::lock_guard lock(h.mutex);

			if (!h.on || std::chrono::steady_clock::now() < h.retry_at)
			{
				return make_local_writer(std::move(opt));
			}

			target.extra_roots = h.extra_roots;
			target.wanted_root = h.terms.root;

			for (const u16 port : {h.terms.port, h.terms.spare_port})
			{
				hw::link l;
				std::string why_here;

				if (port && reach_helper(port, h.terms.answer_ms, l, target, why_here))
				{
					found = true;
					break;
				}

				if (port)
				{
					why += (why.empty() ? "" : "; ") + why_here;
				}
			}

			if (found)
			{
				target.title_root = h.title_root;
				target.answer_ms = h.terms.answer_ms;
				target.max_data = static_cast<u32>(std::min<u64>({u64{target.max_data}, u64{h.terms.max_piece}, u64{64u << 20}}));
			}
			else
			{
				h.retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(h.terms.retry_ms);
			}
		}

		if (!found)
		{
			ps5::log::info("PKG", "%s: the PS5SX3 Helper does not answer (%s): the title writes the files", opt.label.c_str(), why.c_str());
			return make_local_writer(std::move(opt));
		}

		return std::make_unique<local_writer>(std::move(opt), &target);
	}

	bool helper_answers(u32 wait_ms, const std::function<bool()>& stop, std::string* why)
	{
		auto& h = helper_config();
		helper_terms terms;
		{
			std::lock_guard lock(h.mutex);

			if (!h.on)
			{
				if (why)
				{
					*why = "the PS5SX3 Helper is not used";
				}

				return false;
			}

			terms = h.terms;
		}

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
		std::string last;

		while (true)
		{
			for (const u16 port : {terms.port, terms.spare_port})
			{
				if (!port)
				{
					continue;
				}

				hw::link l;
				helper_target target;
				target.wanted_root = terms.root;
				std::string why_here;

				// (a helper that runs answers within milliseconds; one that is still starting refuses the connection at once)
				if (reach_helper(port, std::min<u32>(terms.answer_ms, 1000), l, target, why_here))
				{
					std::lock_guard lock(h.mutex);
					h.retry_at = {};
					return true;
				}

				last = why_here;
			}

			if ((stop && stop()) || std::chrono::steady_clock::now() >= deadline)
			{
				break;
			}

			for (int i = 0; i < 10 && std::chrono::steady_clock::now() < deadline && !(stop && stop()); i++)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(50));
			}
		}

		if (why)
		{
			*why = last.empty() ? std::string("no answer") : last;
		}

		return false;
	}

	activity current()
	{
		std::lock_guard lock(g_current_mutex);

		if (!g_current)
		{
			return {};
		}

		return {true, g_current_backend, g_current->written.load(), g_current->queued.load(), g_current->waiting.load(), g_current->write_calls.load(),
			g_current->write_ns.load(), g_current->files.load(), g_current->create_calls.load(), g_current->create_ns.load()};
	}

	monitor::monitor(std::string label, std::string log_area)
		: m_label(std::move(label))
		, m_area(std::move(log_area))
		, m_start(now_s())
	{
	}

	double monitor::seconds() const
	{
		return now_s() - m_start;
	}

	namespace
	{
		std::atomic<disc_install_notices*> g_disc_notices{nullptr};
	}

	disc_install_notices::disc_install_notices(std::string label, std::vector<u64> sizes)
		: m_label(std::move(label))
		, m_sizes(std::move(sizes))
		, m_made(now_s())
	{
		for (const u64 s : m_sizes)
		{
			m_total += s;
		}
	}

	std::string disc_install_notices::start() const
	{
		const std::string how_much = m_total ? fmt::format("%.1f GB", m_total / 1e9) : std::string("its data");
		return fmt::format("RPCS3: %s's first start installs the disc's own data first (%s%s): the screen stays black until it is done, "
			"which can take several minutes. Do not close RPCS3", m_label, how_much,
			m_sizes.size() > 1 ? fmt::format(", %u packages", static_cast<u32>(m_sizes.size())) : std::string());
	}

	u32 disc_install_notices::overall(usz index, u32 percent) const
	{
		percent = std::min<u32>(percent, 100);

		if (!m_total || index >= m_sizes.size())
		{
			// Sizes unknown: the packages count alike.
			const usz n = std::max<usz>(m_sizes.size(), 1);
			return static_cast<u32>(std::min<u64>((std::min<usz>(index, n) * 100 + percent) / n, 100));
		}

		u64 before = 0;

		for (usz i = 0; i < index; i++)
		{
			before += m_sizes[i];
		}

		const double done = before + m_sizes[index] * (percent / 100.0);
		return static_cast<u32>(std::min(100.0, done * 100.0 / m_total));
	}

	std::string disc_install_notices::tick(double seconds, usz index, u32 percent)
	{
		if (seconds < m_next)
		{
			return {};
		}

		// The next one a minute from now (a long stall does not make a burst of them).
		m_next = seconds + 60.0;
		return fmt::format("RPCS3: %s: the disc's data is %u%% installed after %u min (the screen stays black until it is done)", m_label,
			overall(index, percent), static_cast<u32>(seconds / 60.0));
	}

	std::string disc_install_notices::done() const
	{
		return fmt::format("RPCS3: %s: the disc's data is installed, the game starts now", m_label);
	}

	disc_install_notices* disc_install_notices::active()
	{
		return g_disc_notices.load();
	}

	double disc_install_notices::seconds() const
	{
		return now_s() - m_made;
	}

	disc_install_notices::scope::scope(disc_install_notices& n, usz index)
	{
		n.m_index = index;
		g_disc_notices.store(&n);
	}

	disc_install_notices::scope::~scope()
	{
		g_disc_notices.store(nullptr);
	}

	double monitor::rate_so_far() const
	{
		// The bytes of the last sample over the time of that sample.
		return m_written_t > 0.0 ? static_cast<double>(m_written) / m_written_t / 1048576.0 : 0.0;
	}

	bool monitor::tick()
	{
		const double t = seconds();

		if (t < m_next_sample)
		{
			return false;
		}

		m_next_sample = std::floor(t) + 1.0;
		const activity a = current();

		if (!a.active)
		{
			return false; // no writer yet, or no more: the last numbers stay
		}

		if (!m_samples.empty() && (a.written < m_samples.back().written || a.write_calls < m_samples.back().write_calls))
		{
			m_samples.clear(); // another writer (the next package of the same install): its own counters
		}

		m_written = a.written;
		m_written_t = t;
		m_samples.push_back({t, a.written, a.waiting > 0, a.write_calls, a.write_ns, a.files, a.create_calls, a.create_ns});

		if (m_samples.size() > 11)
		{
			m_samples.erase(m_samples.begin());
		}

		const sample& first = m_samples.front();
		const sample& last = m_samples.back();
		const double span = last.t - first.t;
		m_rate = span >= 9.0 ? static_cast<double>(last.written - first.written) / span / 1048576.0 : 0.0;

		bool now_slowed = false;

		if (!slowed() && t >= 10.0 && span >= 9.0)
		{
			// Pieces waited for the storage most of the time, and the storage's calls (writes and creations) were slow: when the console slows a
			// title down, a piece takes seconds and even a small file about a second (the TB6 and TB7 reports' installs: a file every 0.96 s
			// on each thread), where a piece of 8 MiB otherwise takes some 35 ms and a small file's calls a few ms (a package of many small
			// files is slow for its files' sake, not the console's). No call completed at all while pieces waited counts as slow too.
			const auto waited = std::count_if(m_samples.begin() + 1, m_samples.end(), [](const sample& s) { return s.waiting; });
			const u64 calls = (last.write_calls - first.write_calls) + (last.create_calls - first.create_calls);
			const u64 calls_ns = (last.write_ns - first.write_ns) + (last.create_ns - first.create_ns);
			const bool slow_calls = calls == 0 || static_cast<double>(calls_ns) / static_cast<double>(calls) >= 250e6;

			if (m_rate < 10.0 && waited >= 8 && slow_calls)
			{
				m_slowed_at_mib = a.written >> 20;
				now_slowed = true;
				ps5::log::warning(m_area.c_str(), "%s: the console slows the install's writes down: %.1f MiB/s over the last 10 s, with pieces waiting for the storage, "
					"after %llu MiB in %.0f s (%s writes)", m_label.c_str(), m_rate, static_cast<unsigned long long>(m_slowed_at_mib), t, a.backend.c_str());
			}
		}

		if (t >= m_next_line)
		{
			m_next_line = std::floor(t / 10.0) * 10.0 + 10.0;
			const u64 calls = last.write_calls - first.write_calls;
			const u64 ns = last.write_ns - first.write_ns;
			ps5::log::info(m_area.c_str(), "%s: %llu MiB written, %.1f MiB/s over the last 10 s (%llu write(s), %.0f ms each; %llu file(s))", m_label.c_str(),
				static_cast<unsigned long long>(a.written >> 20), span >= 9.0 ? m_rate : rate_so_far(), static_cast<unsigned long long>(calls),
				calls ? static_cast<double>(ns) / 1e6 / static_cast<double>(calls) : 0.0, static_cast<unsigned long long>(last.files - first.files));
		}

		return now_slowed;
	}

	namespace
	{
		// The path as the helper takes it: relative to the title's root, with no empty part ("rpcs3//savestates/..." is how the config folder
		// and a name are joined); empty when it is not under the root.
		std::string relative_to(const std::string& root, const std::string& path)
		{
			if (root.empty() || path.size() <= root.size() + 1 || path.compare(0, root.size(), root) != 0 || path[root.size()] != '/')
			{
				return {};
			}

			std::string rel;

			for (usz at = root.size(); at < path.size(); at++)
			{
				if (path[at] == '/' && (rel.empty() || rel.back() == '/'))
				{
					continue;
				}

				rel += path[at];
			}

			while (!rel.empty() && rel.back() == '/')
			{
				rel.pop_back();
			}

			return rel;
		}

		// One file written through the helper (open_helper_file()). One writing thread at a time, as fs::file's users do; size() may be read
		// from another (a progress display).
		class helper_file final : public fs::file_base
		{
		public:
			helper_file(std::unique_ptr<hw::link> link, u32 handle, u32 max_data, std::string path, std::shared_ptr<helper_file_status> status)
				: m_link(std::move(link))
				, m_handle(handle)
				, m_max(std::max<u32>(max_data, 4096))
				, m_path(std::move(path))
				, m_status(std::move(status))
			{
				struct stat st{};

				if (::stat(m_path.c_str(), &st) == 0)
				{
					m_size = static_cast<u64>(st.st_size);
				}
			}

			~helper_file() override
			{
				if (m_link)
				{
					hw::reply r{};

					if (const int err = m_link->call(hw::op_close, 0, m_handle, 0, nullptr, 0, r); err > 0)
					{
						m_status->fail(fmt::format("the helper's close of %s failed (errno %d)", m_path, err));
					}
				}

				if (m_fd >= 0)
				{
					::close(m_fd);
				}

				if (m_rfd >= 0)
				{
					::close(m_rfd);
				}
			}

			fs::stat_t get_stat() override
			{
				fs::stat_t info{};
				ensure(fs::get_stat(m_path, info));
				return info;
			}

			void sync() override
			{
				if (m_link)
				{
					hw::reply r{};
					const int err = m_link->call(hw::op_fsync, 0, m_handle, 0, nullptr, 0, r);

					if (err > 0)
					{
						m_status->fail(fmt::format("the helper's sync of %s failed (errno %d)", m_path, err));
					}

					if (err >= 0)
					{
						return;
					}

					to_title("a sync");
				}

				if (m_fd >= 0 && ::fsync(m_fd) != 0)
				{
					m_status->fail(fmt::format("the sync of %s failed (errno %d)", m_path, errno));
				}
			}

			bool trunc(u64 length) override
			{
				if (m_link)
				{
					hw::reply r{};
					const int err = m_link->call(hw::op_truncate, 0, m_handle, length, nullptr, 0, r);

					if (err == 0)
					{
						m_size = length;
						return true;
					}

					if (err > 0)
					{
						m_status->fail(fmt::format("the helper could not truncate %s (errno %d)", m_path, err));
						return false;
					}

					to_title("a truncation");
				}

				if (m_fd < 0 || ::ftruncate(m_fd, static_cast<off_t>(length)) != 0)
				{
					return false;
				}

				m_size = length;
				return true;
			}

			u64 read(void* buffer, u64 size) override
			{
				const u64 n = read_at(m_pos, buffer, size);
				m_pos += n;
				return n;
			}

			u64 read_at(u64 offset, void* buffer, u64 size) override
			{
				if (m_rfd < 0)
				{
					m_rfd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC);
				}

				u64 done = 0;

				while (m_rfd >= 0 && done < size)
				{
					const ssize_t r = ::pread(m_rfd, static_cast<u8*>(buffer) + done, size - done, static_cast<off_t>(offset + done));

					if (r < 0 && errno == EINTR)
					{
						continue;
					}

					if (r <= 0)
					{
						break;
					}

					done += static_cast<u64>(r);
				}

				return done;
			}

			u64 write(const void* buffer, u64 size) override
			{
				const u8* data = static_cast<const u8*>(buffer);
				u64 done = 0;

				while (done < size && !m_status->failed)
				{
					const u64 n = std::min<u64>(size - done, m_max);

					if (m_link)
					{
						hw::reply r{};
						const int err = m_link->call(hw::op_write, 0, m_handle, m_pos, data + done, static_cast<u32>(n), r);

						if (err < 0)
						{
							// Every piece the helper confirmed is in the file: the title writes from this one on.
							to_title("a write");
							continue;
						}

						if (err > 0 || r.value != n)
						{
							m_status->fail(fmt::format("the helper's write of %llu bytes at %llu of %s failed (errno %d)", static_cast<unsigned long long>(n),
								static_cast<unsigned long long>(m_pos), m_path, err));
							break;
						}

						m_status->by_helper += n;
						advance(n);
						done += n;
						continue;
					}

					if (m_fd < 0)
					{
						break;
					}

					const ssize_t w = ::pwrite(m_fd, data + done, n, static_cast<off_t>(m_pos));

					if (w < 0 && errno == EINTR)
					{
						continue;
					}

					if (w <= 0)
					{
						m_status->fail(fmt::format("the title's write at %llu of %s failed (errno %d)", static_cast<unsigned long long>(m_pos), m_path,
							w < 0 ? errno : ENOSPC));
						break;
					}

					ps5::fswrites::count(static_cast<u64>(w));
					m_status->by_title += static_cast<u64>(w);
					advance(static_cast<u64>(w));
					done += static_cast<u64>(w);
				}

				return done;
			}

			u64 seek(s64 offset, fs::seek_mode whence) override
			{
				const s64 base = whence == fs::seek_set ? 0 : whence == fs::seek_cur ? static_cast<s64>(m_pos) : static_cast<s64>(m_size.load());

				if (whence > fs::seek_end || base + offset < 0)
				{
					fs::g_tls_error = fs::error::inval;
					return -1;
				}

				m_pos = static_cast<u64>(base + offset);
				return m_pos;
			}

			u64 size() override
			{
				return m_size;
			}

		private:
			void advance(u64 n)
			{
				m_pos += n;

				if (m_pos > m_size)
				{
					m_size = m_pos;
				}
			}

			// The connection failed: the title opens the file again (nothing cut) and does the rest; the helper is not asked again for a while.
			void to_title(const char* during)
			{
				m_link.reset();
				m_handle = 0;
				m_status->dropped = true;
				m_fd = ::open(m_path.c_str(), O_WRONLY | O_CLOEXEC);
				ps5::log::warning("SAVE", "the PS5SX3 Helper stopped answering during %s of %s at %llu MiB: the title writes the rest", during, m_path.c_str(),
					static_cast<unsigned long long>(m_pos >> 20));

				if (m_fd < 0)
				{
					m_status->fail(fmt::format("%s cannot be opened again by the title (errno %d)", m_path, errno));
				}

				auto& h = helper_config();
				std::lock_guard lock(h.mutex);
				h.retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(h.terms.retry_ms);
			}

			std::unique_ptr<hw::link> m_link;
			u32 m_handle = 0;
			u32 m_max = 0;
			std::string m_path;
			std::shared_ptr<helper_file_status> m_status;
			int m_fd = -1;  // the title's own descriptor, once the helper is gone
			int m_rfd = -1; // for reads
			u64 m_pos = 0;
			std::atomic<u64> m_size{0};
		};
	}

	fs::file open_helper_file(const std::string& path, std::shared_ptr<helper_file_status>& status, std::string& why)
	{
		status = std::make_shared<helper_file_status>();
		why.clear();
		auto& h = helper_config();
		auto link = std::make_unique<hw::link>();
		helper_target target;
		std::string rel;
		{
			std::lock_guard lock(h.mutex);

			if (!h.on)
			{
				why = "the PS5SX3 Helper is not used";
				return {};
			}

			if (std::chrono::steady_clock::now() < h.retry_at)
			{
				why = "the PS5SX3 Helper did not answer a moment ago";
				return {};
			}

			rel = helper_path(h.title_root, h.extra_roots, g_extras.load() == 1, path);

			if (rel.empty())
			{
				why = fmt::format("%s is not under the title's root %s", path, h.title_root);
				return {};
			}

			target.extra_roots = h.extra_roots;
			target.wanted_root = h.terms.root;
			bool found = false;

			for (const u16 port : {h.terms.port, h.terms.spare_port})
			{
				std::string why_here;

				if (port && reach_helper(port, h.terms.answer_ms, *link, target, why_here))
				{
					found = true;
					break;
				}

				if (port)
				{
					why += (why.empty() ? "" : "; ") + why_here;
				}
			}

			if (!found)
			{
				h.retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(h.terms.retry_ms);
				why = "the PS5SX3 Helper does not answer (" + why + ")";
				return {};
			}

			target.max_data = static_cast<u32>(std::min<u64>({u64{target.max_data}, u64{h.terms.max_piece}, u64{64u << 20}}));
		}

		if (rel.starts_with('@') && !target.extras_ok)
		{
			why = "the PS5SX3 Helper does not write to the game data folder";
			return {};
		}

		hw::reply r{};
		const int err = link->call(hw::op_open, 0, 0, 0, rel.data(), static_cast<u32>(rel.size()), r);

		if (err != 0)
		{
			why = err < 0 ? "the PS5SX3 Helper did not answer the open" : fmt::format("the PS5SX3 Helper cannot open %s (errno %d)", rel, err);

			if (err < 0)
			{
				std::lock_guard lock(h.mutex);
				h.retry_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(h.terms.retry_ms);
			}

			return {};
		}

		return fs::file(std::make_unique<helper_file>(std::move(link), r.handle, target.max_data, path, status));
	}

	namespace
	{
		// PS5SX3 TB12: the title's own files through the helper (title_files(), ps5_install_writer.h; fs::remote_writer, Utilities/File.h).
		//
		// PS5SX3 TB13: TB12 had one connection under a mutex held through every call, answered within 10 s: a thread waited behind another's
		// slow call, and a thread in a call could not be stopped (3 of TB12's first 17 reports ended in "Stopping the emulator took too
		// long"). Now: up to k_max_conns connections, the mutex never held while one is in a call; a file's handle is on the connection that
		// opened it (its writes wait for that one, title_wait_ms at most, while another thread's call on it ends), any other call takes an
		// idle one or makes one; every call is answered within title_call_ms or its connection is dropped; title_files_stop() cuts the calls
		// in progress (their sockets shut down) and makes the title's own calls until the next game. A call cut or not answered may have been
		// made there all the same: what follows checks the file system (open(), create_dir(), rename()) or makes the call again (a write: the
		// same bytes at the same place).
		class title_file_writer final : public fs::remote_writer
		{
			using clock = std::chrono::steady_clock;

			static constexpr usz k_max_conns = 6;        // (the helper serves 16 connections: an install's 4 lanes and a savestate's besides)
			static constexpr u32 k_files_per_conn = 48;  // (it keeps 64 files open on one: WS_MAX_FILES)
			static constexpr u32 k_chunk = 1u << 20;     // a write request's data at most: each one answered well within title_call_ms

			// One connection to the write service. Its socket is made, shut down and closed under m_mutex only; the thread that holds it
			// (busy) sends and receives on it without the mutex.
			struct conn
			{
				int fd = -1;
				u64 id = 0;
				bool busy = false;
				bool dead = false;          // failed, or cut by a stop: closed when its holder gives it back
				u32 waiting = 0;            // threads waiting for it (a file of theirs is open over it)
				u32 files = 0;              // files open over it, and closed ones whose close was not sent yet
				std::vector<u32> to_close;  // handles of files closed since its last call: sent by its next holder
				clock::time_point last_call{};
			};

			struct entry
			{
				std::string path; // the title's path (renames through this writer follow it)
				std::string rel;  // relative to the root, as the helper takes it
				u64 conn = 0;     // the connection its handle is on (0: none now; opened again over another at its next write)
				u32 remote = 0;
				u64 dev = 0;      // the title's descriptor of it (fstat): a file opened again must still be at its path (ino 0: not known)
				u64 ino = 0;
			};

			// A connection held for calls (given back when it ends).
			class lease
			{
			public:
				lease() = default;

				lease(title_file_writer* w, conn* c)
					: m_w(w)
					, m_c(c)
					, m_fd(c->fd)
					, m_closes(std::move(c->to_close))
				{
					c->to_close.clear();
				}

				lease(const lease&) = delete;
				lease& operator=(const lease&) = delete;

				lease(lease&& o) noexcept
					: m_w(o.m_w)
					, m_c(std::exchange(o.m_c, nullptr))
					, m_fd(o.m_fd)
					, m_failed(o.m_failed)
					, m_cut(std::move(o.m_cut))
					, m_closes(std::move(o.m_closes))
				{
				}

				lease& operator=(lease&& o) noexcept
				{
					if (this != &o)
					{
						give_back();
						m_w = o.m_w;
						m_c = std::exchange(o.m_c, nullptr);
						m_fd = o.m_fd;
						m_failed = o.m_failed;
						m_cut = std::move(o.m_cut);
						m_closes = std::move(o.m_closes);
					}

					return *this;
				}

				~lease()
				{
					give_back();
				}

				explicit operator bool() const
				{
					return m_c != nullptr;
				}

				u64 id() const
				{
					return m_c ? m_c->id : 0;
				}

				// One request (the closes waiting on the connection first): -1 when the connection failed in it (no answer in time, the
				// helper gone, a stop), else the helper's errno.
				int call(u16 op, u16 flags, u32 handle, u64 offset, const void* data, u32 len, hw::reply& r)
				{
					if (!m_c || m_failed)
					{
						return -1;
					}

					while (!m_closes.empty())
					{
						hw::reply c{};

						if (ask(hw::op_close, 0, m_closes.back(), 0, nullptr, 0, c) < 0)
						{
							return -1;
						}

						m_closes.pop_back();
						m_w->closes_sent(m_c);
					}

					return ask(op, flags, handle, offset, data, len, r);
				}

				void give_back()
				{
					if (m_c)
					{
						m_w->release(m_c, m_failed, m_cut, std::move(m_closes));
						m_c = nullptr;
					}
				}

			private:
				// A request, and for the log which one it was when the connection failed in it, how and after how long. (AI-assisted)
				int ask(u16 op, u16 flags, u32 handle, u64 offset, const void* data, u32 len, hw::reply& r)
				{
					const auto t0 = clock::now();
					errno = 0;
					const int err = request(m_fd, op, flags, handle, offset, data, len, r);

					if (err < 0)
					{
						const int e = errno; // (0: the helper closed the connection)
						const char* const what = op == hw::op_open ? "opening a file" : op == hw::op_write ? "a write" : op == hw::op_close ? "a close" :
							op == hw::op_fsync ? "a sync" : op == hw::op_mkdir ? "making a folder" : op == hw::op_rename ? "a rename" : "another call";
						m_failed = true;
						m_cut = fmt::format("%s: %s after %lld ms", what, e == EAGAIN || e == EWOULDBLOCK ? std::string("no answer") : e ? fmt::format("errno %d", e) :
							std::string("closed by the helper"), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count()));
					}

					return err;
				}

				title_file_writer* m_w = nullptr;
				conn* m_c = nullptr;
				int m_fd = -1;
				bool m_failed = false;
				std::string m_cut;
				std::vector<u32> m_closes;
			};

		public:
			bool covers(const std::string& path) override
			{
				return !m_stopping.load() && !relative_path(path).empty();
			}

			u64 open(const std::string& path, u32 flags, u64 dev, u64 ino, bool& unknown) override
			{
				unknown = false;
				const std::string rel = relative_path(path);

				if (rel.empty() || (!flags && !ino))
				{
					return 0;
				}

				u16 wflags = 0;
				wflags |= flags & open_create ? hw::f_create : 0;
				wflags |= flags & open_trunc ? hw::f_trunc : 0;
				wflags |= flags & open_excl ? hw::f_excl : 0;

				lease l = acquire(0, true);

				if (!l)
				{
					return 0;
				}

				hw::reply r{};
				const int err = l.call(hw::op_open, wflags, 0, 0, rel.data(), static_cast<u32>(rel.size()), r);

				if (err != 0)
				{
					unknown = err < 0 && flags != 0;
					note_failure(err);
					return 0;
				}

				// (a file the title has: only while the file at its path is that one)
				if (!flags && !same_file(path, dev, ino))
				{
					hw::reply c{};
					l.call(hw::op_close, 0, r.handle, 0, nullptr, 0, c);
					note_mismatch(path, dev, ino);
					return 0;
				}

				std::lock_guard lock(m_mutex);
				conn* const c = find_conn_locked(l.id());
				c->files++;
				m_counts.opened++;
				const u64 id = m_next++;
				m_files.emplace(id, entry{path, rel, c->id, r.handle, dev, ino});
				return id;
			}

			void identify(u64 file, u64 dev, u64 ino) override
			{
				std::lock_guard lock(m_mutex);

				if (const auto found = m_files.find(file); found != m_files.end())
				{
					found->second.dev = dev;
					found->second.ino = ino;
				}
			}

			u64 write(u64 file, u64 offset, const void* data, u64 size) override
			{
				u64 done = 0;

				while (done < size)
				{
					u32 handle = 0;
					u32 max_data = 0;
					lease l = hold_file(file, true, handle, max_data);

					if (!l)
					{
						break;
					}

					const u32 n = static_cast<u32>(std::min<u64>(size - done, max_data));
					hw::reply r{};
					const int err = l.call(hw::op_write, 0, handle, offset + done, static_cast<const u8*>(data) + done, n, r);

					if (err != 0 || r.value != n)
					{
						note_failure(err);
						break;
					}

					done += n;
					ps5::fswrites::count_helper(n);
					std::lock_guard lock(m_mutex);
					m_counts.writes++;
					m_counts.bytes += n;
				}

				return done;
			}

			bool sync(u64 file) override
			{
				u32 handle = 0;
				u32 max_data = 0;
				lease l = hold_file(file, false, handle, max_data);
				hw::reply r{};

				if (!l)
				{
					return false;
				}

				if (const int err = l.call(hw::op_fsync, 0, handle, 0, nullptr, 0, r); err != 0)
				{
					note_failure(err);
					return false;
				}

				std::lock_guard lock(m_mutex);
				m_counts.syncs++;
				return true;
			}

			void close(u64 file) override
			{
				std::lock_guard lock(m_mutex);
				const auto found = m_files.find(file);

				if (found == m_files.end())
				{
					return;
				}

				const entry e = std::move(found->second);
				m_files.erase(found);

				// (sent by the connection's next holder: the title's close does not wait for the helper)
				if (conn* const c = e.conn ? find_conn_locked(e.conn) : nullptr; c && !c->dead)
				{
					c->to_close.push_back(e.remote);
				}
			}

			bool create_dir(const std::string& path) override
			{
				const std::string rel = relative_path(path);

				if (rel.empty())
				{
					return false;
				}

				lease l = acquire(0, false);
				hw::reply r{};
				const int err = l ? l.call(hw::op_mkdir, 0, 0, 0, rel.data(), static_cast<u32>(rel.size()), r) : -2;
				l.give_back();

				if (err == 0)
				{
					std::lock_guard lock(m_mutex);
					m_counts.mkdirs++;
					return true;
				}

				note_failure(err);

				// (not answered: made there or not; it was not there before the call)
				struct stat st{};
				return err == -1 && ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
			}

			bool rename(const std::string& from, const std::string& to) override
			{
				const std::string rel_from = relative_path(from);
				const std::string rel_to = relative_path(to);

				if (rel_from.empty() || rel_to.empty())
				{
					return false;
				}

				std::string data = rel_from;
				data += '\0';
				data += rel_to;

				// PS5SX3 TB18.1: what is there by ps5::entry::stat_of (ps5_entry.h: lstat() where it answers, else stat()). lstat() alone fails
				// for every path in the title on the console: `from` was never "there before the call", so a rename made there whose answer was
				// cut was taken as not made, and the title's own then failed (ENOENT: it was done).
				struct stat st{};
				const bool from_there = ps5::entry::stat_of(from, st); // (for a call not answered, below)
				lease l = acquire(0, false);
				hw::reply r{};
				const int err = l ? l.call(hw::op_rename, 0, 0, 0, data.data(), static_cast<u32>(data.size()), r) : -2;
				l.give_back();
				note_failure(err);

				// (not answered: done there when `from`, there before the call, is gone and `to` is there)
				if (err != 0 && !(err == -1 && from_there && !ps5::entry::stat_of(from, st) && errno == ENOENT && ps5::entry::stat_of(to, st)))
				{
					return false;
				}

				std::lock_guard lock(m_mutex);
				m_counts.renames++;

				// The open files at the old path (or under it, a folder renamed) are at the new one now: a reopen looks for them there.
				for (auto& [id, e] : m_files)
				{
					if (e.path == from || (e.path.size() > from.size() && e.path.compare(0, from.size(), from) == 0 && e.path[from.size()] == '/'))
					{
						e.path = to + e.path.substr(from.size());
						e.rel = relative_path(e.path);
					}
				}

				return true;
			}

			// The calls in progress cut (their sockets shut down: they return at once, as unanswered) and none made while `on`.
			void stop(bool on)
			{
				std::lock_guard lock(m_mutex);
				m_stopping = on;

				if (on)
				{
					cut_all_locked();
				}
			}

			// use_helper() named a helper (or none): every connection dropped, the helper asked again at the next call.
			void reset()
			{
				std::lock_guard lock(m_mutex);
				cut_all_locked();
				m_port = 0;
				m_retry_at = {};
				m_backoff_ms = 0;
				m_told_off = false;
			}

			title_files_counts counts()
			{
				std::lock_guard lock(m_mutex);
				return m_counts;
			}

			// Called by a lease (m_mutex not held).
			void release(conn* c, bool failed, const std::string& cut, std::vector<u32>&& closes_left)
			{
				const u32 retry = retry_ms();
				std::lock_guard lock(m_mutex);
				c->busy = false;
				c->last_call = clock::now();

				if (failed && !c->dead)
				{
					c->dead = true;

					if (!m_stopping)
					{
						const bool first = m_backoff_ms == 0;
						m_counts.dropped++;
						failed_locked(retry);

						if (first)
						{
							ps5::log::warning("FS", "a connection to the PS5SX3 Helper failed in a call (%s): the title makes that call itself, and no new connection "
								"is made for %u s", cut.c_str(), m_backoff_ms / 1000);
						}
					}
				}

				if (c->dead || m_stopping)
				{
					remove_conn_locked(c); // (the helper closes what was open over it)
				}
				else
				{
					// (closes it did not send: sent by its next holder)
					c->to_close.insert(c->to_close.end(), closes_left.begin(), closes_left.end());
				}

				m_cv.notify_all();
			}

			void closes_sent(conn* c)
			{
				std::lock_guard lock(m_mutex);
				c->files -= c->files ? 1 : 0;
			}

		private:
			// The path relative to the title's root while use_helper() is on; empty otherwise (or not under it).
			static std::string relative_path(const std::string& path)
			{
				auto& h = helper_config();
				std::lock_guard lock(h.mutex);
				return h.on ? helper_path(h.title_root, h.extra_roots, g_extras.load() == 1, path) : std::string();
			}

			static bool helper_on()
			{
				auto& h = helper_config();
				std::lock_guard lock(h.mutex);
				return h.on;
			}

			static u32 retry_ms()
			{
				auto& h = helper_config();
				std::lock_guard lock(h.mutex);
				return h.terms.retry_ms;
			}

			// Whether the file at `path` is the title's (its descriptor's dev and ino), by the title's own fstat of it.
			static bool same_file(const std::string& path, u64 dev, u64 ino)
			{
				if (!ino)
				{
					return false;
				}

				const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);

				if (fd < 0)
				{
					return false;
				}

				struct stat st{};
				const bool same = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && static_cast<u64>(st.st_dev) == dev && static_cast<u64>(st.st_ino) == ino;
				::close(fd);
				return same;
			}

			static void set_timeout(int fd, u32 ms)
			{
				timeval tv{};
				tv.tv_sec = static_cast<time_t>(ms / 1000);
				tv.tv_usec = static_cast<suseconds_t>((ms % 1000) * 1000);
				::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
				::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			}

			static bool put(int fd, const void* p, usz n)
			{
				const char* c = static_cast<const char*>(p);

				while (n)
				{
#ifdef MSG_NOSIGNAL
					const ssize_t sent = ::send(fd, c, n, MSG_NOSIGNAL);
#else
					const ssize_t sent = ::send(fd, c, n, 0);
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

			static bool get(int fd, void* p, usz n)
			{
				char* c = static_cast<char*>(p);

				while (n)
				{
					const ssize_t got = ::recv(fd, c, n, 0);

					if (got < 0 && errno == EINTR)
					{
						continue;
					}

					if (got <= 0)
					{
						return false;
					}

					c += got;
					n -= static_cast<usz>(got);
				}

				return true;
			}

			// One request on a socket: -1 when it failed (closed, cut, not answered in time), else the reply's err. `payload`: its data.
			static int request(int fd, u16 op, u16 flags, u32 handle, u64 offset, const void* data, u32 len, hw::reply& r, std::string* payload = nullptr)
			{
				const hw::request q{hw::req_magic, op, flags, handle, len, offset};

				if (!put(fd, &q, sizeof(q)) || (len && !put(fd, data, len)) || !get(fd, &r, sizeof(r)) || r.magic != hw::rep_magic || r.len > 4096)
				{
					return -1;
				}

				if (r.len)
				{
					std::string text(r.len, '\0');

					if (!get(fd, text.data(), r.len))
					{
						return -1;
					}

					if (payload)
					{
						*payload = std::move(text);
					}
				}

				return r.err;
			}

			conn* find_conn_locked(u64 id)
			{
				for (auto& c : m_conns)
				{
					if (c->id == id)
					{
						return c.get();
					}
				}

				return nullptr;
			}

			// Closes it (not busy) and forgets it: the files open over it are opened again over another at their next write.
			void remove_conn_locked(conn* c)
			{
				if (c->fd >= 0)
				{
					::close(c->fd);
					c->fd = -1;
				}

				for (auto& [id, e] : m_files)
				{
					if (e.conn == c->id)
					{
						e.conn = 0;
						e.remote = 0;
					}
				}

				std::erase_if(m_conns, [c](const std::unique_ptr<conn>& p) { return p.get() == c; });
			}

			// Every connection: the idle ones closed, the busy ones shut down (their calls return as unanswered, and they are closed when
			// given back).
			void cut_all_locked()
			{
				for (usz i = 0; i < m_conns.size();)
				{
					conn* const c = m_conns[i].get();

					if (c->busy)
					{
						if (c->fd >= 0)
						{
							::shutdown(c->fd, SHUT_RDWR);
						}

						c->dead = true;
						i++;
					}
					else
					{
						remove_conn_locked(c);
					}
				}

				m_cv.notify_all();
			}

			// A connection for a call: the one `want` names (a file's), or any (the idle one with the fewest files; a new one while there
			// are fewer than k_max_conns). Empty when none is to be had within title_wait_ms (another thread's call on it is slow, the helper
			// does not answer, the emulator stops): the title makes the call itself.
			lease acquire(u64 want, bool for_open, bool* gone = nullptr)
			{
				std::unique_lock lock(m_mutex);
				return acquire_locked(lock, want, for_open, gone);
			}

			lease acquire_locked(std::unique_lock<std::mutex>& lock, u64 want, bool for_open, bool* gone = nullptr)
			{
				const auto until = clock::now() + std::chrono::milliseconds(title_wait_ms);
				bool counted = false; // in want's `waiting`

				const auto uncount = [&]()
				{
					if (counted)
					{
						if (conn* const c = find_conn_locked(want))
						{
							c->waiting--;
						}

						counted = false;
					}
				};

				while (!m_stopping && helper_on())
				{
					prune_idle_locked();

					if (want)
					{
						conn* const c = find_conn_locked(want);

						if (!c || c->dead)
						{
							uncount();

							if (gone)
							{
								*gone = true;
							}

							return {};
						}

						// (a thread that waited goes first: one that gives it back and asks again at once does not keep it)
						if (!c->busy && (!c->waiting || counted))
						{
							uncount();
							c->busy = true;
							return lease(this, c);
						}

						if (!counted)
						{
							c->waiting++;
							counted = true;
						}
					}
					else
					{
						conn* best = nullptr;

						for (auto& c : m_conns)
						{
							if (!c->busy && !c->dead && !c->waiting && (!for_open || c->files < k_files_per_conn) && (!best || c->files < best->files))
							{
								best = c.get();
							}
						}

						if (best)
						{
							best->busy = true;
							return lease(this, best);
						}

						if (m_conns.size() < k_max_conns && !m_connecting && clock::now() >= m_retry_at)
						{
							if (conn* const made = connect_locked(lock))
							{
								return lease(this, made);
							}

							return {}; // (the helper does not answer, or the emulator stops)
						}

						// (nothing to wait for: no connection is in use or being made, and none may be made now)
						if (!m_connecting && std::none_of(m_conns.begin(), m_conns.end(), [](const std::unique_ptr<conn>& c) { return c->busy; }))
						{
							return {};
						}
					}

					if (m_cv.wait_until(lock, until) == std::cv_status::timeout && clock::now() >= until)
					{
						m_counts.waits++;
						break;
					}
				}

				uncount();
				return {};
			}

			// A new connection (m_mutex held, let go while it connects): busy, for the caller. Null when the helper does not answer on
			// either port (not asked again for retry_ms, longer after each failure in a row) or the emulator stopped meanwhile.
			conn* connect_locked(std::unique_lock<std::mutex>& lock)
			{
				helper_terms terms;
				std::vector<std::string> extras;
				{
					auto& h = helper_config();
					std::lock_guard hl(h.mutex);

					if (!h.on || clock::now() < h.retry_at)
					{
						return nullptr;
					}

					terms = h.terms;
					extras = h.extra_roots;
				}

				m_connecting = true;
				conn* made = nullptr;
				bool cut = false; // (a stop or a reset cut it: not the helper's failure)
				std::string why;

				for (const u16 port : {m_port ? m_port : terms.port, m_port ? u16{0} : terms.spare_port})
				{
					if (!port || m_stopping)
					{
						continue;
					}

					auto fresh = std::make_unique<conn>();
					fresh->id = m_next_conn++;
					fresh->busy = true;
					fresh->fd = ::socket(AF_INET, SOCK_STREAM, 0);

					if (fresh->fd < 0)
					{
						why += fmt::format("%sno socket (errno %d)", why.empty() ? "" : "; ", errno);
						continue;
					}

					const int one = 1;
#ifdef SO_NOSIGPIPE
					::setsockopt(fresh->fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
					::setsockopt(fresh->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
					set_timeout(fresh->fd, terms.answer_ms);
					conn* const c = fresh.get();
					const int fd = c->fd;
					m_conns.push_back(std::move(fresh));

					lock.unlock();
					std::string why_here;
					u32 version = 0;
					u32 max_data = 0;
					sockaddr_in address{};
					address.sin_family = AF_INET;
					address.sin_port = htons(port);
					address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
					hw::reply r{};
					std::string root;

					if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
					{
						why_here = fmt::format("nothing on 127.0.0.1:%u (errno %d)", port, errno);
					}
					else if (request(fd, hw::op_ping, 0, 0, 0, nullptr, 0, r, &root) != 0)
					{
						why_here = fmt::format("no answer to the version request on 127.0.0.1:%u", port);
					}
					else
					{
						version = static_cast<u32>(r.value);
						max_data = r.handle;

						if (version < hw::min_version || !max_data)
						{
							why_here = fmt::format("127.0.0.1:%u answers as version %u, without the write service", port, version);
						}
						else if (right_root(terms.root, root, port, why_here))
						{
							set_timeout(fd, title_call_ms);

							// PS5SX3 TB14: the game data folder on a drive.
							if (!extras.empty() && version < hw::roots_version)
							{
								note_extras(false, extras, fmt::format("its version %u is older than 6", version));
							}
							else if (!extras.empty())
							{
								const std::string data = roots_payload(extras);
								hw::reply rr{};
								const int err = request(fd, hw::op_roots, hw::f_mkdirs, 0, 0, data.data(), static_cast<u32>(data.size()), rr);

								if (err < 0)
								{
									why_here = fmt::format("no answer about the game data folder on 127.0.0.1:%u", port);
								}
								else
								{
									note_extras(err == 0, extras, err ? std::string(std::strerror(err)) : std::string());
								}
							}
						}
					}

					lock.lock();

					if (why_here.empty() && !c->dead && !m_stopping)
					{
						c->last_call = clock::now();
						m_port = port;
						m_max_data = static_cast<u32>(std::min<u64>({u64{max_data}, u64{terms.max_piece}, u64{k_chunk}}));
						m_backoff_ms = 0;
						m_counts.connects++;

						if (!m_told_on)
						{
							m_told_on = true;
							ps5::log::info("FS", "the title's files under its folder are written by the PS5SX3 Helper (version %u, 127.0.0.1:%u, root %s%s%s)", version, port,
								root.c_str(), why.empty() ? "" : "; ", why.c_str());
						}

						made = c;
						break;
					}

					cut = cut || c->dead || m_stopping;
					c->busy = false;
					remove_conn_locked(c);
					why += (why.empty() ? "" : "; ") + (why_here.empty() ? std::string("the emulator stops") : why_here);

					if (cut)
					{
						break;
					}
				}

				m_connecting = false;
				m_cv.notify_all();

				if (!made && !cut && !m_stopping)
				{
					m_port = 0;
					failed_locked(terms.retry_ms);

					if (!m_told_off)
					{
						m_told_off = true;
						ps5::log::warning("FS", "the PS5SX3 Helper does not answer (%s): the title writes its files itself, the helper asked again in %u s",
							why.c_str(), m_backoff_ms / 1000);
					}
				}

				return made;
			}

			// The file's connection, held (`handle` its handle there, `max_data` a write's most): its own, waited for while another thread's
			// call on it ends (title_wait_ms at most); another (`reopen`), the file opened again over it, when its own was dropped and the file
			// at its path is still the title's. Empty: the title makes the call itself.
			lease hold_file(u64 file, bool reopen, u32& handle, u32& max_data)
			{
				std::unique_lock lock(m_mutex);
				auto found = m_files.find(file);

				if (found == m_files.end())
				{
					return {};
				}

				// (a lease is given back with m_mutex free: release() takes it)
				if (const u64 want = found->second.conn)
				{
					bool gone = false;
					lease l = acquire_locked(lock, want, false, &gone);
					found = m_files.find(file); // (the lock was let go while it waited)

					if (l && found != m_files.end() && found->second.conn == want)
					{
						handle = found->second.remote;
						max_data = m_max_data;
						return l;
					}

					if (l)
					{
						lock.unlock();
						return {};
					}

					if (!gone || found == m_files.end())
					{
						return {};
					}
				}

				if (!reopen || !found->second.ino)
				{
					return {};
				}

				const entry e = found->second;
				lease l = acquire_locked(lock, 0, true);
				lock.unlock();

				if (!l)
				{
					return {};
				}
				hw::reply r{};
				const int err = l.call(hw::op_open, 0, 0, 0, e.rel.data(), static_cast<u32>(e.rel.size()), r);

				if (err != 0)
				{
					note_failure(err);
					return {};
				}

				if (!same_file(e.path, e.dev, e.ino))
				{
					hw::reply c{};
					l.call(hw::op_close, 0, r.handle, 0, nullptr, 0, c);
					note_mismatch(e.path, e.dev, e.ino);
					return {};
				}

				lock.lock();
				found = m_files.find(file);
				conn* const c = find_conn_locked(l.id());

				if (found == m_files.end() || found->second.conn)
				{
					// (closed meanwhile, or opened again by another thread: this handle is not needed)
					c->files++;
					c->to_close.push_back(r.handle);
					lock.unlock();
					return {};
				}

				c->files++;
				found->second.conn = c->id;
				found->second.remote = r.handle;
				m_counts.reopened++;
				handle = r.handle;
				max_data = m_max_data;
				return l;
			}

			void prune_idle_locked()
			{
				const auto now = clock::now();

				for (usz i = 0; i < m_conns.size();)
				{
					conn* const c = m_conns[i].get();

					if (!c->busy && now - c->last_call > std::chrono::milliseconds(title_idle_ms))
					{
						remove_conn_locked(c); // (the helper closes what was open over it)
					}
					else
					{
						i++;
					}
				}
			}

			// Not asked for new connections for a while: retry_ms, twice as long after each failure in a row, 5 min at most.
			void failed_locked(u32 retry)
			{
				m_backoff_ms = std::clamp<u32>(m_backoff_ms ? m_backoff_ms * 2 : retry, retry, 5 * 60 * 1000);
				m_retry_at = clock::now() + std::chrono::milliseconds(m_backoff_ms);
			}

			// A call that did not succeed: -1 not answered, -2 no connection to make it on, else the helper's errno (it refused).
			void note_failure(int err)
			{
				if (err == 0)
				{
					return;
				}

				std::lock_guard lock(m_mutex);
				m_counts.refused += err > 0;
				m_counts.unanswered += err == -1;
			}

			void note_mismatch(const std::string& path, u64 dev, u64 ino)
			{
				std::lock_guard lock(m_mutex);

				if (!m_counts.mismatched++)
				{
					ps5::log::warning("FS", "%s: the file at that path is not the one the title has open (device 0x%llx, inode %llu): the title writes it itself",
						path.c_str(), static_cast<unsigned long long>(dev), static_cast<unsigned long long>(ino));
				}
			}

			std::mutex m_mutex;                          // never held in a call to the helper
			std::condition_variable m_cv;                // a connection given back, made or dropped
			std::vector<std::unique_ptr<conn>> m_conns;
			u64 m_next_conn = 1;
			bool m_connecting = false;                   // a thread makes one now
			std::atomic<bool> m_stopping{false};
			u16 m_port = 0;                              // the port that answered last
			u32 m_max_data = 4096;
			clock::time_point m_retry_at{};
			u32 m_backoff_ms = 0;
			bool m_told_on = false;
			bool m_told_off = false;
			std::unordered_map<u64, entry> m_files;
			u64 m_next = 1;
			title_files_counts m_counts;
		};

		title_file_writer& title_writer()
		{
			static title_file_writer s;
			return s;
		}

		void reset_title_files()
		{
			title_writer().reset();
		}
	}

	fs::remote_writer& title_files()
	{
		return title_writer();
	}

	title_files_counts title_files_count()
	{
		return title_writer().counts();
	}

	void title_files_stop(bool stopping)
	{
		title_writer().stop(stopping);

		if (!stopping)
		{
			return;
		}

		const title_files_counts c = title_writer().counts();

		if (c.opened || c.mkdirs || c.renames || c.refused || c.unanswered || c.waits)
		{
			ps5::log::info("FS", "the title's files through the PS5SX3 Helper so far: %llu opened (%llu again over a new connection), %llu write(s) of %llu MiB, %llu "
				"mkdir(s), %llu rename(s), %llu sync(s); the title made %llu call(s) the helper refused, %llu it did not answer, %llu for want of a free "
				"connection and %llu for a file no longer at its path; %llu connection(s), %llu dropped",
				static_cast<unsigned long long>(c.opened), static_cast<unsigned long long>(c.reopened), static_cast<unsigned long long>(c.writes),
				static_cast<unsigned long long>(c.bytes >> 20), static_cast<unsigned long long>(c.mkdirs), static_cast<unsigned long long>(c.renames),
				static_cast<unsigned long long>(c.syncs), static_cast<unsigned long long>(c.refused), static_cast<unsigned long long>(c.unanswered),
				static_cast<unsigned long long>(c.waits), static_cast<unsigned long long>(c.mismatched), static_cast<unsigned long long>(c.connects),
				static_cast<unsigned long long>(c.dropped));
		}
	}
}
