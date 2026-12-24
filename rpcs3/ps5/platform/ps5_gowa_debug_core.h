// RPCS3-PS5 (PS5SX3 TB19.2, AI-assisted): God of War: Ascension's "PPU Trap" debug log, its plain parts (no RPCS3 core), for the host test
// tools/ps5/tests/test-gowa-debug-ps5.sh. The log itself is ps5_gowa_debug.h / .cpp.
//
// The game checks its own RSX local-memory heap before it moves a block ("MoveLocalMemory dst offset error: <dst> <size>" in TTY.log, then
// tw 31: 01.12 near PPU 0x3a2b70, trap PC 0x3a2bc0/0x3a27d0) and stops when dst + size ends past 0x0F900000, the 249 MiB of local memory
// cellGcmSys gives a game. It happens ~30 s after the game opens HECA275IGC when the full HECA075/HECA100/HECA200 sections are still loaded
// (runs that got past it had the LOD versions instead). This log is there to compare one run that traps with one that does not.
//
// Here: which titles and which flag file turn it on and what the flag file may say (options), the size budget that bounds the file, the
// ring of recent events dumped at the trap, the 1 MiB map of what RSX transfers wrote into local memory, the per-second transfer totals,
// the word dumps of guest memory, the search for the heap's limit word, the TTY line's numbers, and the text of each event.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::gowa_debug
{
	// God of War: Ascension: the discs (EU, UK, US, JP, Asia) and the downloads (EU, US), as rpcs3/ps5/title/game_configs/.
	inline constexpr std::string_view k_titles[] = {"BCES01741", "BCES01742", "BCUS98232", "BCJS37008", "BCAS25016", "NPEA00445", "NPUA80918"};

	constexpr bool is_gowa_title(std::string_view title_id)
	{
		for (const std::string_view id : k_titles)
		{
			if (id == title_id)
			{
				return true;
			}
		}

		return false;
	}

	// The flag file (any content, or the options below): <root>/flags/gowadebug, as the other flags also with ".txt" and in <root>/ itself.
	inline constexpr std::string_view k_flag = "gowadebug";

	inline std::vector<std::string> flag_paths(const std::string& root)
	{
		const std::string f(k_flag);
		return {root + "/flags/" + f, root + "/flags/" + f + ".txt", root + "/" + f, root + "/" + f + ".txt"};
	}

	// The log's name in <root>/logs/; the one of the run before is kept under the second name (a trap run is not lost to the next start).
	inline constexpr std::string_view k_log_name = "gowa-debug.txt";
	inline constexpr std::string_view k_prev_log_name = "gowa-debug-prev.txt";

	// What the flag file may say: words split by blanks, commas or new lines; "#" starts a comment to the end of the line. Numbers are
	// decimal or 0x hex. A word not understood is kept in `bad` (the log's head names it) and changes nothing.
	struct options
	{
		std::uint64_t cap_bytes = 16ull << 20; // capmb=N (1..256): the file's size cap
		std::uint32_t window_s = 90;           // window=N (0..3600): seconds after HECA275IGC is opened with every RSX transfer logged
		std::uint32_t snap_ms = 1000;          // snapms=N (100..60000): heap snapshots that often in that window
		std::uint32_t heap_addr = 0;           // heap=0xADDR: a guest address to snapshot (the trap dump's r28, from a run that trapped)
		std::uint32_t heap_len = 0x200;        // heaplen=N (16..0x4000)
		bool scan = true;                      // noscan: no search of main memory for the heap's limit word
		bool any_title = false;                // anytitle: also for a title that is not God of War: Ascension
		std::vector<std::string> bad;
	};

	inline bool parse_u32(std::string_view s, std::uint32_t& out)
	{
		unsigned base = 10;

		if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		{
			base = 16;
			s.remove_prefix(2);
		}

		if (s.empty() || s.size() > (base == 16 ? 8u : 10u))
		{
			return false;
		}

		std::uint64_t v = 0;

		for (const char c : s)
		{
			unsigned d;

			if (c >= '0' && c <= '9')
				d = static_cast<unsigned>(c - '0');
			else if (base == 16 && c >= 'a' && c <= 'f')
				d = static_cast<unsigned>(c - 'a' + 10);
			else if (base == 16 && c >= 'A' && c <= 'F')
				d = static_cast<unsigned>(c - 'A' + 10);
			else
				return false;

			v = v * base + d;
		}

		if (v > 0xffffffffull)
		{
			return false;
		}

		out = static_cast<std::uint32_t>(v);
		return true;
	}

	inline options parse_options(std::string_view text)
	{
		options o;
		std::string word;

		auto take = [&]()
		{
			if (word.empty())
			{
				return;
			}

			const std::size_t eq = word.find('=');
			const std::string_view key = std::string_view(word).substr(0, eq);
			const std::string_view val = eq == std::string::npos ? std::string_view{} : std::string_view(word).substr(eq + 1);
			std::uint32_t v = 0;
			bool ok = false;

			if (eq == std::string::npos)
			{
				if (key == "noscan")
					o.scan = false, ok = true;
				else if (key == "anytitle")
					o.any_title = true, ok = true;
				else if (key == "on" || key == "1" || key == "yes")
					ok = true; // the flag's usual content
			}
			else if (parse_u32(val, v))
			{
				if (key == "capmb" && v >= 1 && v <= 256)
					o.cap_bytes = std::uint64_t{v} << 20, ok = true;
				else if (key == "window" && v <= 3600)
					o.window_s = v, ok = true;
				else if (key == "snapms" && v >= 100 && v <= 60000)
					o.snap_ms = v, ok = true;
				else if (key == "heap" && v != 0)
					o.heap_addr = v & ~3u, ok = true;
				else if (key == "heaplen" && v >= 16 && v <= 0x4000)
					o.heap_len = (v + 3) & ~3u, ok = true;
			}

			if (!ok && o.bad.size() < 8)
			{
				o.bad.emplace_back(word.substr(0, 40));
			}

			word.clear();
		};

		bool comment = false;

		for (const char c : text)
		{
			if (c == '\n' || c == '\r')
			{
				comment = false;
				take();
			}
			else if (comment)
			{
			}
			else if (c == '#')
			{
				comment = true;
				take();
			}
			else if (c == ' ' || c == '\t' || c == ',' || c == ';')
			{
				take();
			}
			else if (word.size() < 64)
			{
				word.push_back(c);
			}
		}

		take();
		return o;
	}

	inline bool should_enable(bool flag_there, const options& o, std::string_view title_id)
	{
		return flag_there && (o.any_title || is_gowa_title(title_id));
	}

	// File names: the ones of the cinematic and of the opening chapter's sections (case does not matter).
	inline bool contains_nocase(std::string_view hay, std::string_view needle)
	{
		if (needle.size() > hay.size())
		{
			return false;
		}

		for (std::size_t i = 0; i + needle.size() <= hay.size(); i++)
		{
			std::size_t j = 0;

			for (; j < needle.size(); j++)
			{
				char a = hay[i + j];
				if (a >= 'a' && a <= 'z')
					a = static_cast<char>(a - 'a' + 'A');
				if (a != needle[j])
					break;
			}

			if (j == needle.size())
			{
				return true;
			}
		}

		return false;
	}

	inline bool is_heca(std::string_view path)
	{
		return contains_nocase(path, "HECA") || contains_nocase(path, "HEC200");
	}

	inline bool is_trigger(std::string_view path)
	{
		return contains_nocase(path, "HECA275IGC");
	}

	// The size budget. Each category may use its share of the cap (in 32nds), and all but the trap's together 7/8 of it: the trap dump
	// always has at least an eighth (2 MiB of the default 16). A category's first refusal is noted once (notes() bytes, at most
	// k_note_bytes each, outside the cap): the file never passes cap + k_categories * k_note_bytes.
	enum class cat : std::uint8_t
	{
		head,
		fs,
		gcm,
		tty,
		xfer,
		move,
		agg,
		snap,
		summary,
		trap,
		count_
	};

	inline constexpr std::size_t k_categories = static_cast<std::size_t>(cat::count_);
	inline constexpr const char* k_cat_names[k_categories] = {"head", "fs", "gcm", "tty", "xfer", "move", "agg", "snap", "summary", "trap"};
	inline constexpr std::uint8_t k_share32[k_categories] = {1, 3, 1, 2, 7, 4, 2, 4, 4, 32};
	inline constexpr std::size_t k_note_bytes = 160;

	class budget
	{
	public:
		explicit budget(std::uint64_t cap = 16ull << 20)
			: m_cap(cap)
		{
		}

		bool take(cat c, std::size_t n)
		{
			const std::size_t i = static_cast<std::size_t>(c);

			if (c != cat::trap && (m_used[i] + n > m_cap * k_share32[i] / 32 || m_regular + n > m_cap - m_cap / 8))
			{
				m_dropped[i]++;
				return false;
			}

			if (m_total + n > m_cap)
			{
				m_dropped[i]++;
				return false;
			}

			m_used[i] += n;
			m_total += n;

			if (c != cat::trap)
			{
				m_regular += n;
			}

			return true;
		}

		// True once for a category, at its first refusal: the caller writes one note (note()).
		bool first_drop(cat c)
		{
			const std::size_t i = static_cast<std::size_t>(c);
			return m_dropped[i] && !m_noted[i] && (m_noted[i] = true);
		}

		void note(std::size_t n)
		{
			m_notes += std::min(n, k_note_bytes);
		}

		std::uint64_t cap() const { return m_cap; }
		std::uint64_t total() const { return m_total; }
		std::uint64_t notes() const { return m_notes; }
		std::uint64_t used(cat c) const { return m_used[static_cast<std::size_t>(c)]; }
		std::uint64_t dropped(cat c) const { return m_dropped[static_cast<std::size_t>(c)]; }

	private:
		std::uint64_t m_cap;
		std::uint64_t m_total = 0;
		std::uint64_t m_regular = 0;
		std::uint64_t m_notes = 0;
		std::array<std::uint64_t, k_categories> m_used{};
		std::array<std::uint64_t, k_categories> m_dropped{};
		std::array<bool, k_categories> m_noted{};
	};

	// Events: written as lines when they happen and kept in a ring of the last k_ring, dumped at the trap.
	enum class ev : std::uint16_t
	{
		none,
		xfer_0039,     // NV0039 buffer copy: src, src length, dst, dst length (guest addresses: local memory is 0xC0000000 + offset)
		xfer_3089,     // NV3089 scaled image: the same
		set_tile,      // cellGcmSetTile: index | location << 8, offset, size, pitch
		set_tile_info, // cellGcmSetTileInfo: the same
		bind_tile,     // index
		unbind_tile,   // index
		bind_zcull,    // cellGcmBindZcull: index, offset, width, height
		set_zcull,     // cellGcmSetZcull: the same
		unbind_zcull,  // index
		display_buf,   // cellGcmSetDisplayBuffer: id, offset, pitch, width << 16 | height
		map_main,      // cellGcmMapMainMemory: ea, size, io offset
		map_ea_io,     // cellGcmMapEaIoAddress(WithFlags): ea, io, size
		unmap_io,      // GcmUnmapIoAddress: io, ea, size
		map_local,     // cellGcmMapLocalMemory: address, size
		gcm_init,      // _cellGcmInitBody: command size, io size, io address, local size
		rsx_mem_alloc, // sys_rsx_memory_allocate: size, address, handle
		rsx_mem_free,  // sys_rsx_memory_free: handle
		fs_open,       // sys_fs_open: fd, flags, the caller's LR (name: the file's name)
		fs_close,      // sys_fs_close: fd, ms open (name: the file's name)
		tty_mlm,       // the game's "MoveLocalMemory ... offset error" line: dst, size, dst + size, past 0x0F900000
		count_
	};

	struct ev_info
	{
		const char* name;
		const char* fields[4];
	};

	inline constexpr ev_info k_ev_info[static_cast<std::size_t>(ev::count_)] = {
		{"none", {"a", "b", "c", "d"}},
		{"NV0039", {"src", "srclen", "dst", "dstlen"}},
		{"NV3089", {"src", "srclen", "dst", "dstlen"}},
		{"SetTile", {"idx|loc<<8", "offset", "size", "pitch"}},
		{"SetTileInfo", {"idx|loc<<8", "offset", "size", "pitch"}},
		{"BindTile", {"idx", nullptr, nullptr, nullptr}},
		{"UnbindTile", {"idx", nullptr, nullptr, nullptr}},
		{"BindZcull", {"idx", "offset", "width", "height"}},
		{"SetZcull", {"idx", "offset", "width", "height"}},
		{"UnbindZcull", {"idx", nullptr, nullptr, nullptr}},
		{"SetDisplayBuffer", {"id", "offset", "pitch", "w<<16|h"}},
		{"MapMainMemory", {"ea", "size", "io", nullptr}},
		{"MapEaIoAddress", {"ea", "io", "size", nullptr}},
		{"UnmapIoAddress", {"io", "ea", "size", nullptr}},
		{"MapLocalMemory", {"address", "size", nullptr, nullptr}},
		{"GcmInit", {"cmdsize", "iosize", "ioaddr", "localsize"}},
		{"RsxMemAlloc", {"size", "addr", "handle", nullptr}},
		{"RsxMemFree", {"handle", nullptr, nullptr, nullptr}},
		{"fs_open", {"fd", "flags", "lr", nullptr}},
		{"fs_close", {"fd", "ms_open", nullptr, nullptr}},
		{"TTY MoveLocalMemory", {"dst", "size", "end", "past_limit"}},
	};

	struct event
	{
		std::uint64_t t_us = 0;
		ev kind = ev::none;
		std::uint32_t a = 0, b = 0, c = 0, d = 0;
		char name[24] = {}; // a file's name, its last 23 characters
	};

	inline void set_name(event& e, std::string_view path)
	{
		const std::size_t slash = path.find_last_of('/');
		std::string_view base = slash == std::string_view::npos ? path : path.substr(slash + 1);

		if (base.size() > sizeof(e.name) - 1)
		{
			base = base.substr(base.size() - (sizeof(e.name) - 1));
		}

		std::copy(base.begin(), base.end(), e.name);
		e.name[base.size()] = '\0';
	}

	inline constexpr std::size_t k_ring = 8192;

	class ring
	{
	public:
		void push(const event& e)
		{
			m_e[m_total % k_ring] = e;
			m_total++;
		}

		std::size_t size() const { return static_cast<std::size_t>(std::min<std::uint64_t>(m_total, k_ring)); }
		std::uint64_t total() const { return m_total; }

		// The last `n` (at most size()), oldest first.
		template <typename F>
		void for_last(std::size_t n, F&& f) const
		{
			n = std::min(n, size());

			for (std::uint64_t i = m_total - n; i < m_total; i++)
			{
				f(m_e[i % k_ring]);
			}
		}

	private:
		std::array<event, k_ring> m_e{};
		std::uint64_t m_total = 0;
	};

	// Seconds since the log started, as "t=12.345".
	inline std::string time_text(std::uint64_t t_us)
	{
		char b[32];
		std::snprintf(b, sizeof(b), "t=%llu.%03llu", static_cast<unsigned long long>(t_us / 1000000), static_cast<unsigned long long>(t_us / 1000 % 1000));
		return b;
	}

	// RSX local memory in guest addresses, and the part of it a game gets.
	inline constexpr std::uint32_t k_local_base = 0xC0000000u;
	inline constexpr std::uint32_t k_local_span = 0x10000000u;
	inline constexpr std::uint32_t k_game_local_size = 0x0F900000u;

	constexpr bool in_local(std::uint32_t addr)
	{
		return addr >= k_local_base && addr - k_local_base < k_local_span;
	}

	// An address as text: "L+0x0f8a0000" for local memory (the offset), "0x30120000" otherwise.
	inline std::string addr_text(std::uint32_t addr)
	{
		char b[24];
		if (in_local(addr))
			std::snprintf(b, sizeof(b), "L+0x%08x", addr - k_local_base);
		else
			std::snprintf(b, sizeof(b), "0x%08x", addr);
		return b;
	}

	inline std::string event_text(const event& e)
	{
		const std::size_t k = static_cast<std::size_t>(e.kind) < static_cast<std::size_t>(ev::count_) ? static_cast<std::size_t>(e.kind) : 0;
		const ev_info& info = k_ev_info[k];
		std::string s = time_text(e.t_us) + " " + info.name;
		const std::uint32_t v[4] = {e.a, e.b, e.c, e.d};
		const bool xfer = e.kind == ev::xfer_0039 || e.kind == ev::xfer_3089;

		for (int i = 0; i < 4; i++)
		{
			if (!info.fields[i])
			{
				continue;
			}

			char b[48];

			if (xfer && (i == 0 || i == 2))
				std::snprintf(b, sizeof(b), " %s=%s", info.fields[i], addr_text(v[i]).c_str());
			else
				std::snprintf(b, sizeof(b), " %s=0x%x", info.fields[i], v[i]);

			s += b;
		}

		if (xfer && in_local(e.c))
		{
			char b[48];
			std::snprintf(b, sizeof(b), " dstend=L+0x%08x", e.c - k_local_base + e.d);
			s += b;
		}

		if (e.name[0])
		{
			s += " name=";
			s += e.name;
		}

		return s;
	}

	// Which way a transfer went: 0 main to local, 1 local to local (a move), 2 local to main, 3 main to main.
	constexpr int direction(std::uint32_t src, std::uint32_t dst)
	{
		return in_local(src) ? (in_local(dst) ? 1 : 2) : (in_local(dst) ? 0 : 3);
	}

	inline constexpr const char* k_dir_names[4] = {"M->L", "L->L", "L->M", "M->M"};

	// What RSX transfers wrote into local memory, by MiB.
	struct local_map
	{
		std::array<std::uint64_t, 256> bytes{};
		std::array<std::uint32_t, 256> last_ms{};
		std::uint32_t max_end = 0;           // the highest end (offset) a transfer wrote to
		std::uint64_t past_limit_writes = 0; // writes that ended past k_game_local_size

		void add(std::uint32_t offset, std::uint32_t len, std::uint32_t t_ms)
		{
			if (!len || offset >= k_local_span)
			{
				return;
			}

			const std::uint64_t end = std::min<std::uint64_t>(std::uint64_t{offset} + len, k_local_span);
			max_end = std::max(max_end, static_cast<std::uint32_t>(end));

			if (end > k_game_local_size)
			{
				past_limit_writes++;
			}

			for (std::uint64_t pos = offset; pos < end;)
			{
				const std::size_t mib = static_cast<std::size_t>(pos >> 20);
				const std::uint64_t next = std::min<std::uint64_t>((std::uint64_t{mib} + 1) << 20, end);
				bytes[mib] += next - pos;
				last_ms[mib] = t_ms ? t_ms : 1;
				pos = next;
			}
		}

		// 16 rows of 16 MiB: '.' never written, 'o' written but not in the last 60 s, '#' in the last 60 s; a MiB at or past the 249 MiB
		// limit shows '!' when written. Then the highest end written.
		std::string text(std::uint32_t now_ms) const
		{
			std::string s;
			char b[96];

			for (std::size_t row = 0; row < 16; row++)
			{
				std::snprintf(b, sizeof(b), "    L+0x%08x |", static_cast<unsigned>(row << 24));
				s += b;

				for (std::size_t col = 0; col < 16; col++)
				{
					const std::size_t mib = row * 16 + col;
					char c = '.';

					if (last_ms[mib])
						c = (mib << 20) >= k_game_local_size ? '!' : (now_ms - last_ms[mib] <= 60000 ? '#' : 'o');

					s += c;
				}

				s += "|\n";
			}

			std::snprintf(b, sizeof(b), "    highest end written L+0x%08x (limit L+0x%08x), writes past the limit %llu\n", max_end, k_game_local_size,
				static_cast<unsigned long long>(past_limit_writes));
			s += b;
			return s;
		}
	};

	// Transfers added up by second: one line for each second that had any, written when a later second's first transfer comes (or flush()).
	struct xfer_agg
	{
		std::uint64_t sec = ~0ull;
		std::array<std::uint32_t, 4> n{};
		std::array<std::uint64_t, 4> bytes{};
		std::uint32_t max_local_end = 0;
		std::array<std::uint64_t, 4> total_n{};
		std::array<std::uint64_t, 4> total_bytes{};

		bool flush(std::string& out)
		{
			if (sec == ~0ull)
			{
				return false;
			}

			char b[256];
			std::snprintf(b, sizeof(b), "t=%llu agg M->L %u/%lluK L->L %u/%lluK L->M %u/%lluK M->M %u/%lluK maxdstend=L+0x%08x\n",
				static_cast<unsigned long long>(sec), n[0], static_cast<unsigned long long>(bytes[0] >> 10), n[1],
				static_cast<unsigned long long>(bytes[1] >> 10), n[2], static_cast<unsigned long long>(bytes[2] >> 10), n[3],
				static_cast<unsigned long long>(bytes[3] >> 10), max_local_end);
			out = b;
			sec = ~0ull;
			n = {};
			bytes = {};
			max_local_end = 0;
			return true;
		}

		// True (and `out` the finished second's line) when this transfer starts a new second.
		bool add(std::uint64_t now_sec, int dir, std::uint32_t len, std::uint32_t local_end, std::string& out)
		{
			bool line = false;

			if (sec != now_sec)
			{
				line = flush(out);
				sec = now_sec;
			}

			n[dir]++;
			bytes[dir] += len;
			total_n[dir]++;
			total_bytes[dir] += len;
			max_local_end = std::max(max_local_end, local_end);
			return line;
		}
	};

	// Guest memory as big-endian words, 8 to a line: "    0x00a01230: 0f900000 00000000 ...". `p` is that memory's bytes.
	inline std::string word_dump(std::uint32_t addr, const std::uint8_t* p, std::size_t n)
	{
		std::string s;
		char b[32];

		for (std::size_t i = 0; i + 4 <= n; i += 4)
		{
			if (i % 32 == 0)
			{
				std::snprintf(b, sizeof(b), "%s    0x%08x:", i ? "\n" : "", static_cast<unsigned>(addr + i));
				s += b;
			}

			const std::uint32_t w = std::uint32_t{p[i]} << 24 | std::uint32_t{p[i + 1]} << 16 | std::uint32_t{p[i + 2]} << 8 | p[i + 3];
			std::snprintf(b, sizeof(b), " %08x", w);
			s += b;
		}

		if (!s.empty())
		{
			s += '\n';
		}

		return s;
	}

	// The aligned addresses in [base, base + n) that hold `value` big-endian (at most `max` kept in `out`); returns how many were found.
	inline std::size_t find_be32(const std::uint8_t* p, std::size_t n, std::uint32_t base, std::uint32_t value, std::vector<std::uint32_t>& out, std::size_t max)
	{
		std::size_t found = 0;
		const std::uint8_t v0 = static_cast<std::uint8_t>(value >> 24), v1 = static_cast<std::uint8_t>(value >> 16),
			v2 = static_cast<std::uint8_t>(value >> 8), v3 = static_cast<std::uint8_t>(value);

		for (std::size_t i = 0; i + 4 <= n; i += 4)
		{
			if (p[i] == v0 && p[i + 1] == v1 && p[i + 2] == v2 && p[i + 3] == v3)
			{
				found++;

				if (out.size() < max)
				{
					out.push_back(base + static_cast<std::uint32_t>(i));
				}
			}
		}

		return found;
	}

	// The game's line "MoveLocalMemory dst offset error: 0f8f3400 19800" (hex, no 0x): its two numbers.
	inline bool parse_mlm(std::string_view line, std::uint32_t& dst, std::uint32_t& size)
	{
		const std::size_t at = line.find("MoveLocalMemory");

		if (at == std::string_view::npos)
		{
			return false;
		}

		const std::size_t colon = line.find("offset error:", at);

		if (colon == std::string_view::npos)
		{
			return false;
		}

		std::string_view rest = line.substr(colon + 13);
		std::uint32_t v[2];

		for (std::uint32_t& x : v)
		{
			while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t'))
				rest.remove_prefix(1);

			std::size_t len = 0;
			while (len < rest.size() && ((rest[len] >= '0' && rest[len] <= '9') || (rest[len] >= 'a' && rest[len] <= 'f') || (rest[len] >= 'A' && rest[len] <= 'F')))
				len++;

			if (!len || len > 8)
				return false;

			std::uint32_t r = 0;
			if (!parse_u32(std::string("0x") + std::string(rest.substr(0, len)), r))
				return false;

			x = r;
			rest.remove_prefix(len);
		}

		dst = v[0];
		size = v[1];
		return true;
	}
}
