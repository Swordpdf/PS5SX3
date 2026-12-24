// RPCS3-PS5 (m43): memory tools for testing a game (see ps5_memtools.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_memtools.h"

#include "ps5/logging/ps5_log.h"

#include "Emu/CPU/CPUThread.h"
#include "Emu/Memory/vm.h"
#include "Utilities/File.h"

#include <zstd.h>

#include <cctype>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace
{
	std::mutex s_freeze_mutex;
	std::vector<ps5::memtools::freeze> s_freezes;
	std::string s_game_title;   // m53: the game that runs (set_game)
	std::string s_game_version;

	// m53: whether a freeze holds for the game that runs (under s_freeze_mutex).
	bool applies(const ps5::memtools::freeze& f)
	{
		return f.title.empty() || (f.title == s_game_title && (f.version.empty() || f.version == s_game_version));
	}
	std::vector<u64> s_freeze_counts; // m45: changes of each frozen value since the last report
	std::atomic<u64> s_freeze_changes{0};

	struct run
	{
		u32 address;
		u32 size;
	};

	// m45: the watched values and what was last logged of each.
	struct watch_state
	{
		ps5::memtools::watch w;
		bool seen = false;       // the first value (once its page is readable) was logged
		u64 last = 0;            // the last value read, as its bytes lie in memory
		u64 logged = 0;          // the last value logged
		u64 changes = 0;         // changes since that line
		double logged_at = 0.0;  // when
	};

	std::mutex s_watch_mutex;
	std::vector<watch_state> s_watches;
	double s_watch_window = 0.0;  // the start of the current 10 s window of the line limit
	u32 s_watch_lines = 0;        // lines in it
	u64 s_watch_dropped = 0;      // lines left out in it

	constexpr u32 watch_lines_per_window = 100;

	// "u8" ... "f64" -> size and float-ness; false for anything else.
	bool parse_type(const std::string& t, u32& size, bool& is_float)
	{
		is_float = t == "f32" || t == "f64";
		size = t == "u8" ? 1 : t == "u16" ? 2 : t == "u32" || t == "f32" ? 4 : t == "f64" ? 8 : 0;
		return size != 0;
	}

	// A value as its bytes lie in memory (the PS3's order, first byte in the low byte of `bytes`) -> its text.
	std::string value_text(u64 bytes, u32 size, bool is_float)
	{
		u64 v = 0;

		for (u32 i = 0; i < size; i++)
		{
			v = (v << 8) | ((bytes >> (8 * i)) & 0xff);
		}

		if (is_float)
		{
			return fmt::format("%g", size == 4 ? static_cast<double>(std::bit_cast<f32>(static_cast<u32>(v))) : std::bit_cast<f64>(v));
		}

		return fmt::format("%llu", static_cast<unsigned long long>(v));
	}
}

namespace ps5::memtools
{
	std::string dump(const std::string& path)
	{
		const auto start = std::chrono::steady_clock::now();
		std::vector<run> runs;
		std::vector<u8> data;
		u64 pages = 0;

		// The copy is made with every emulated thread held (no thread can free the memory while it is read), through RPCS3's "sudo"
		// view, which maps every allocated guest page read-write whatever protection the texture cache gave the normal view.
		cpu_thread::suspend_all<0>(nullptr, {}, [&]()
		{
			const auto scan = [&](u64 from, u64 to)
			{
				for (u64 a = from; a < to; a += 4096)
				{
					if (!vm::check_addr<4096>(static_cast<u32>(a), vm::page_readable))
					{
						continue;
					}

					if (!runs.empty() && u64{runs.back().address} + runs.back().size == a)
					{
						runs.back().size += 4096;
					}
					else
					{
						runs.push_back({static_cast<u32>(a), 4096});
					}

					pages++;
				}
			};

			scan(0x0000'0000, 0xC000'0000);
			scan(0xD000'0000, 0xE000'0000);

			data.resize(pages * 4096);
			usz at = 0;

			for (const run& r : runs)
			{
				std::memcpy(data.data() + at, vm::g_sudo_addr + r.address, r.size);
				at += r.size;
			}
		});

		const double held_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

		fs::file out(path, fs::rewrite);

		if (!out)
		{
			return fmt::format("cannot write %s (%s)", path, fs::g_tls_error);
		}

		// m45: one zstd frame (level 1: about half a second for a game's 200 MB, and a fraction of the size to send over).
		ZSTD_CCtx* const cctx = ZSTD_createCCtx();
		ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 1);
		std::vector<u8> buffer(ZSTD_CStreamOutSize());
		u64 written = 0;
		std::string error;

		const auto feed = [&](const void* p, usz n, ZSTD_EndDirective mode)
		{
			ZSTD_inBuffer in{p, n, 0};

			while (error.empty())
			{
				ZSTD_outBuffer o{buffer.data(), buffer.size(), 0};
				const usz left = ZSTD_compressStream2(cctx, &o, &in, mode);

				if (ZSTD_isError(left))
				{
					error = ZSTD_getErrorName(left);
					break;
				}

				if (o.pos && out.write(buffer.data(), o.pos) != o.pos)
				{
					error = "the file could not be written";
					break;
				}

				written += o.pos;

				if (mode == ZSTD_e_end ? left == 0 : in.pos == in.size)
				{
					break;
				}
			}
		};

		const u32 version = 1;
		const u32 count = ::size32(runs);
		feed("RPS5MEM1", 8, ZSTD_e_continue);
		feed(&version, sizeof(version), ZSTD_e_continue);
		feed(&count, sizeof(count), ZSTD_e_continue);
		usz at = 0;

		for (const run& r : runs)
		{
			feed(&r.address, sizeof(r.address), ZSTD_e_continue);
			feed(&r.size, sizeof(r.size), ZSTD_e_continue);
			feed(data.data() + at, r.size, ZSTD_e_continue);
			at += r.size;
		}

		feed(nullptr, 0, ZSTD_e_end);
		ZSTD_freeCCtx(cctx);
		out.close();

		if (!error.empty())
		{
			return fmt::format("%s: %s", path, error);
		}

		const double total_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		return fmt::format("%llu bytes in %u runs, %llu compressed (the game held %.0f ms; %.0f ms with the file) -> %s",
			static_cast<unsigned long long>(pages * 4096), count, static_cast<unsigned long long>(written), held_ms, total_ms, path);
	}

	bool parse_freeze(const std::string& text, freeze& out, std::string& error)
	{
		char type[8]{};
		unsigned long long address = 0;
		char value[64]{};
		std::string title;
		std::string version;
		std::string rest = text;

		// m53: "<title ID>[/<version>] " first: the freeze holds only while that game runs.
		if (const usz space = text.find(' '); space != umax && !text.empty() && std::isalpha(static_cast<unsigned char>(text[0])))
		{
			const std::string game = text.substr(0, space);
			const usz slash = game.find('/');
			title = game.substr(0, slash);
			version = slash == umax ? std::string{} : game.substr(slash + 1);
			rest = text.substr(space + 1);

			if (title.size() != 9)
			{
				error = "a game is named by its title ID (9 characters, e.g. NPEB00882), with \"/<version>\" after it if wanted";
				return false;
			}
		}

		char extra[16]{};
		const int words = std::sscanf(rest.c_str(), "%llx %7s %63s %15s", &address, type, value, extra);

		if ((words != 3 && words != 4) || address > 0xFFFF'FFFFull)
		{
			error = "needs \"[<title ID>[/<version>]] <address> <type> <value> [force]\", e.g. \"0x30a5c1d4 f32 20\"";
			return false;
		}

		if (words == 4 && std::string(extra) != "force")
		{
			error = "the only word allowed after the value is \"force\" (written while the page is read-only too)";
			return false;
		}

		out = {};
		out.force = words == 4;
		out.address = static_cast<u32>(address);
		out.text = text;
		out.title = title;
		out.version = version;
		const std::string t = type;

		// No exceptions in this build: the number is read with strtoull/strtod and must use the whole word.
		char* end = nullptr;

		if (t == "u8" || t == "u16" || t == "u32")
		{
			const unsigned long long v = std::strtoull(value, &end, 0);
			out.size = t == "u8" ? 1 : t == "u16" ? 2 : 4;

			if (!end || *end || v >> (out.size * 8))
			{
				error = "the value is not a number that fits the type";
				return false;
			}

			out.bytes = v;
		}
		else if (t == "f32" || t == "f64")
		{
			const double v = std::strtod(value, &end);

			if (!end || *end)
			{
				error = "the value is not a number";
				return false;
			}

			out.size = t == "f32" ? 4 : 8;
			out.bytes = t == "f32" ? u64{std::bit_cast<u32>(static_cast<float>(v))} : std::bit_cast<u64>(v);
		}
		else
		{
			error = "the type must be u8, u16, u32, f32 or f64";
			return false;
		}

		if (out.address % out.size)
		{
			error = "the address is not aligned to the type";
			return false;
		}

		// To the PS3's byte order: the value's bytes most significant first.
		u64 be = 0;

		for (u32 i = 0; i < out.size; i++)
		{
			be |= ((out.bytes >> (8 * (out.size - 1 - i))) & 0xff) << (8 * i);
		}

		out.bytes = be;
		return true;
	}

	void set_freezes(std::vector<freeze> list)
	{
		std::lock_guard lock(s_freeze_mutex);
		s_freezes = std::move(list);
		s_freeze_counts.assign(s_freezes.size(), 0);
	}

	usz count_applying()
	{
		std::lock_guard lock(s_freeze_mutex);
		usz n = 0;

		for (const freeze& f : s_freezes)
		{
			n += applies(f);
		}

		return n;
	}

	usz set_game(const std::string& title, const std::string& version)
	{
		std::lock_guard lock(s_freeze_mutex);
		s_game_title = title;
		s_game_version = version;
		usz n = 0;

		for (const freeze& f : s_freezes)
		{
			n += applies(f);
		}

		return n;
	}

	void apply_freezes()
	{
		std::lock_guard lock(s_freeze_mutex);

		for (usz i = 0; i < s_freezes.size(); i++)
		{
			const freeze& f = s_freezes[i];

			if (!applies(f) || !vm::check_addr(f.address, f.force ? vm::page_readable : vm::page_writable, f.size))
			{
				continue;
			}

			u8* const p = vm::g_sudo_addr + f.address;
			u8 bytes[8];
			std::memcpy(bytes, &f.bytes, 8);

			if (std::memcmp(p, bytes, f.size) != 0)
			{
				std::memcpy(p, bytes, f.size);
				s_freeze_counts[i]++;
				s_freeze_changes.fetch_add(1, std::memory_order_relaxed);
			}
		}
	}

	u64 take_freeze_changes()
	{
		return s_freeze_changes.exchange(0);
	}

	std::string take_freeze_report()
	{
		std::lock_guard lock(s_freeze_mutex);
		std::string out;

		for (usz i = 0; i < s_freezes.size(); i++)
		{
			if (s_freeze_counts[i])
			{
				out += fmt::format("%s0x%08x %llu", out.empty() ? "" : ", ", s_freezes[i].address, static_cast<unsigned long long>(s_freeze_counts[i]));
				s_freeze_counts[i] = 0;
			}
		}

		s_freeze_changes.store(0);
		return out;
	}

	bool parse_watch(const std::string& text, watch& out, std::string& error)
	{
		char type[8]{};
		unsigned long long address = 0;

		if (std::sscanf(text.c_str(), "%llx %7s", &address, type) != 2 || address > 0xFFFF'FFFFull)
		{
			error = "needs \"<address> <type>\", e.g. \"0x30a5c1d4 f32\"";
			return false;
		}

		out = {};
		out.address = static_cast<u32>(address);
		out.text = text;

		if (!parse_type(type, out.size, out.is_float))
		{
			error = "the type must be u8, u16, u32, f32 or f64";
			return false;
		}

		if (out.address % out.size)
		{
			error = "the address is not aligned to the type";
			return false;
		}

		return true;
	}

	void set_watches(std::vector<watch> list)
	{
		std::lock_guard lock(s_watch_mutex);
		s_watches.clear();

		for (watch& w : list)
		{
			s_watches.push_back({std::move(w)});
		}

		s_watch_window = 0.0;
		s_watch_lines = 0;
		s_watch_dropped = 0;
	}

	void poll_watches(double seconds)
	{
		std::lock_guard lock(s_watch_mutex);

		if (s_watches.empty())
		{
			return;
		}

		if (seconds - s_watch_window >= 10.0)
		{
			if (s_watch_dropped)
			{
				ps5::log::info("WATCH", "%llu line(s) left out in the last 10 s (at most %u a window)", static_cast<unsigned long long>(s_watch_dropped), watch_lines_per_window);
			}

			s_watch_window = seconds;
			s_watch_lines = 0;
			s_watch_dropped = 0;
		}

		const auto line = [](const std::string& text)
		{
			if (s_watch_lines >= watch_lines_per_window)
			{
				s_watch_dropped++;
				return false;
			}

			s_watch_lines++;
			ps5::log::info("WATCH", "%s", text.c_str());
			return true;
		};

		for (watch_state& s : s_watches)
		{
			if (!vm::check_addr(s.w.address, vm::page_readable, s.w.size))
			{
				continue;
			}

			u64 raw = 0;
			std::memcpy(&raw, vm::g_sudo_addr + s.w.address, s.w.size);

			if (!s.seen)
			{
				if (line(fmt::format("0x%08x %s = %s at +%.2f s", s.w.address, s.w.text.substr(s.w.text.find(' ') + 1), value_text(raw, s.w.size, s.w.is_float), seconds)))
				{
					s.seen = true;
					s.last = s.logged = raw;
					s.logged_at = seconds;
				}

				continue;
			}

			if (raw != s.last)
			{
				s.last = raw;
				s.changes++;
			}

			if (s.changes && seconds - s.logged_at >= 0.25)
			{
				if (line(fmt::format("0x%08x: %s -> %s at +%.2f s%s", s.w.address, value_text(s.logged, s.w.size, s.w.is_float), value_text(s.last, s.w.size, s.w.is_float), seconds,
					s.changes > 1 ? fmt::format(" (%llu changes)", static_cast<unsigned long long>(s.changes)) : std::string())))
				{
					s.logged = s.last;
					s.changes = 0;
				}

				s.logged_at = seconds;
			}
		}
	}
}
