// PS5SX3 (AI-assisted): what a PPU thread of a frozen game looks at while it asks again and again, for rsx::thread::ps5_report_long_empty_fifo
// (RSXThread.cpp; test: tools/ps5/tests/test-poll-dump-ps5.sh).
//
// In almost half of 1.0's freezes one thread of the game polls: it reads something in memory, sleeps for 30 us and reads it again (Blur, God of
// War: Ascension, Need for Speed: The Run, Battlefield 3, Assassin's Creed III and IV), or does so without a pause (Max Payne 3, some of GTA IV's).
// A report named that thread and where it was called from, but not what it waits for. These lines let it be read: the instructions around the place
// it is at, the functions called there, the registers that keep their values across a call, and the memory read through them, with the value that
// never came.
//
// Nothing here touches the game: it only reads, through `read`, which says no where there is nothing to read. Text is left out (see text_words).
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace ps5::poll
{
	// A sleep this short is a question asked again and again (30 us in most games). Sound threads sleep for 500 us and more.
	constexpr std::uint64_t c_short_sleep_us = 200;

	constexpr std::size_t c_max_memory = 14; // lines of memory per thread

	struct thread_state
	{
		std::string name;
		bool runs; // the game's own code, not a system call
		std::uint32_t cia;
		std::uint32_t lr;
		std::uint64_t gpr[32];
	};

	// The threads worth lines, copied while the list of the threads is locked: the first four that poll or run, the first two that wait for an
	// event flag (how the SPUs' tasks wake a PPU thread: cellSpursEventFlagWait, cellSync2; what it waits for is in memory too)
	struct watched
	{
		std::vector<thread_state> threads;
		unsigned polling = 0;
		unsigned flags = 0;

		// function: the system call or library function the thread is in, null while it runs the game's own code
		void look(std::string name, const char* function, std::uint64_t argument, const std::uint64_t (&gpr)[32], std::uint32_t cia, std::uint64_t lr)
		{
			const auto is = [&](const char* other) { return function && !std::strcmp(function, other); };
			const bool polls = !function || (is("sys_timer_usleep") && argument <= c_short_sleep_us) || is("sys_ppu_thread_yield");

			if (polls ? polling++ < 4 : is("sys_event_flag_wait") && flags++ < 2)
			{
				thread_state& t = threads.emplace_back();
				t.name = std::move(name);
				t.runs = !function;
				t.cia = cia & ~3u;
				t.lr = static_cast<std::uint32_t>(lr) & ~3u;
				std::copy_n(gpr, 32, t.gpr);
			}
		}
	};

	struct load
	{
		std::uint32_t at;      // the instruction
		std::uint32_t address; // what it reads with the registers as they are now
		bool wide;             // 8 bytes
	};

	// The address a load instruction reads, if it is made of registers that keep their values across a call (r1, r2, r13-r31)
	inline bool find_load(std::uint32_t op, const std::uint64_t (&gpr)[32], load& out)
	{
		const std::uint32_t ra = op >> 16 & 31, rb = op >> 11 & 31;
		const auto kept = [](std::uint32_t r) { return r == 1 || r == 2 || r >= 13; };

		switch (op >> 26)
		{
		case 32: case 33: case 34: case 35: // lwz(u), lbz(u)
		case 40: case 41: case 42: case 43: // lhz(u), lha(u)
			out.address = static_cast<std::uint32_t>(gpr[ra]) + static_cast<std::int16_t>(op);
			out.wide = false;
			return kept(ra);
		case 58: // ld(u), lwa
			out.address = static_cast<std::uint32_t>(gpr[ra]) + static_cast<std::int16_t>(op & 0xfffc);
			out.wide = !(op & 2);
			return kept(ra);
		case 31:
			switch (op >> 1 & 0x3ff)
			{
			case 21: case 84: // ldx, ldarx
			case 20: case 23: case 87: case 279: // lwarx, lwzx, lbzx, lhzx
				out.address = (ra ? static_cast<std::uint32_t>(gpr[ra]) : 0) + static_cast<std::uint32_t>(gpr[rb]);
				out.wide = (op >> 1 & 0x3ff) == 21 || (op >> 1 & 0x3ff) == 84;
				return kept(rb) && (!ra || kept(ra));
			default:
				return false;
			}
		default:
			return false;
		}
	}

	// Which 4-byte words hold a part of a text of five characters or more. A report shows no text from the game's memory: it can be a name
	template <std::size_t N>
	std::uint64_t text_words(const unsigned char (&bytes)[N])
	{
		static_assert(N <= 256);
		std::uint64_t words = 0;

		for (std::size_t i = 0, length = 0; i <= N; i++)
		{
			if (i < N && bytes[i] >= 0x20 && bytes[i] < 0x7f)
			{
				length++;
				continue;
			}

			for (std::size_t b = i - length; length >= 5 && b < i; b++)
			{
				words |= std::uint64_t{1} << (b / 4);
			}

			length = 0;
		}

		return words;
	}

	// The lines about one thread. read(address, bytes, size): copies the game's memory, false if it cannot be read
	template <typename Read>
	std::vector<std::string> describe(const thread_state& t, Read&& read)
	{
		std::vector<std::string> lines{"PS5:   what " + t.name + " looks at" + (t.runs ? " (it runs):" : ":")};

		const auto hex = [](std::uint64_t value, bool all_digits = false)
		{
			char text[24];
			std::snprintf(text, sizeof(text), all_digits ? "%08llx" : "%llx", static_cast<unsigned long long>(value));
			return std::string(text);
		};

		const auto word = [&](std::uint32_t address, std::uint32_t& value)
		{
			unsigned char b[4];

			if (address % 4 || !read(address, b, 4))
			{
				return false;
			}

			value = std::uint32_t{b[0]} << 24 | std::uint32_t{b[1]} << 16 | std::uint32_t{b[2]} << 8 | b[3];
			return true;
		};

		std::vector<load> loads;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> calls; // from, to

		const auto show_code = [&](std::uint32_t from, std::uint32_t count, const std::string& what)
		{
			std::string line = "PS5:     code from 0x" + hex(from) + what + ":";

			for (std::uint32_t i = 0, op; i < count; i++)
			{
				line += word(from + i * 4, op) ? " " + hex(op, true) : " -";
			}

			lines.push_back(std::move(line));
		};

		// The 32 instructions before and after a place: the loop is around it. What they read and call, the nearest first
		const auto search = [&](std::uint32_t place)
		{
			show_code(place - 0x80, 64, "");

			for (std::uint32_t i = 0, op; i < 64; i++)
			{
				const std::uint32_t at = i % 2 ? place - (i + 1) * 2 : place + i * 2;

				if (!word(at, op))
				{
					continue;
				}

				if (load l{at, 0, false}; find_load(op, t.gpr, l))
				{
					loads.push_back(l);
				}
				else if ((op & 0xfc000003) == 0x48000001 && (t.runs || at != t.lr - 4)) // bl, except the call it is in
				{
					const std::uint32_t to = at + (static_cast<std::int32_t>(op << 6) >> 6 & ~3);

					if (calls.size() < 3 && std::none_of(calls.begin(), calls.end(), [&](const auto& c) { return c.second == to; }))
					{
						calls.emplace_back(at, to);
					}
				}
			}
		};

		if (t.runs)
		{
			search(t.cia);
		}

		if (!t.runs || t.lr - (t.cia - 0x80) >= 0x100)
		{
			search(t.lr);
		}

		for (const auto& [from, to] : calls)
		{
			show_code(to, 32, " (called at 0x" + hex(from) + ")");
		}

		std::string registers = "PS5:     registers:";

		for (const int r : {1, 2, 3, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31})
		{
			unsigned char b[8];

			for (int i = 0; i < 8; i++)
			{
				b[i] = static_cast<unsigned char>(t.gpr[r] >> (56 - i * 8));
			}

			registers += " r" + std::to_string(r) + "=" + (text_words(b) ? "text" : hex(t.gpr[r]));
		}

		lines.push_back(std::move(registers));

		// The memory: what the loads read, then what the pointers they got lead to, then what the kept registers point to
		std::vector<std::uint32_t> shown;

		const auto show_memory = [&](std::uint32_t address, const std::string& what)
		{
			const std::uint32_t from = address & ~127u;
			unsigned char b[4 + 128 + 4]{};

			if (shown.size() >= c_max_memory || std::find(shown.begin(), shown.end(), from) != shown.end() || !read(from, b + 4, 128))
			{
				return;
			}

			// The words next to it only tell whether a text goes on there
			read(from - 4, b, 4);
			read(from + 128, b + 4 + 128, 4);
			shown.push_back(from);
			const std::uint64_t text = text_words(b);
			std::string line = "PS5:     memory from 0x" + hex(from) + " (" + what + " 0x" + hex(address) + "):";

			for (std::uint32_t i = 1; i <= 32; i++)
			{
				const unsigned char* const w = b + i * 4;
				line += text >> i & 1 ? " text" : " " + hex(std::uint32_t{w[0]} << 24 | std::uint32_t{w[1]} << 16 | std::uint32_t{w[2]} << 8 | w[3]);
			}

			lines.push_back(std::move(line));
		};

		for (const load& l : loads)
		{
			show_memory(l.address, "0x" + hex(l.at) + " reads");
		}

		for (const load& l : loads)
		{
			if (std::uint32_t value = 0; word((l.address & ~3u) + (l.wide ? 4 : 0), value) && value >= 0x10000 && value % 4 == 0)
			{
				show_memory(value, "0x" + hex(l.at) + " got");
			}
		}

		for (int r = 31; r >= 14; r--)
		{
			if (t.gpr[r] >= 0x10000 && t.gpr[r] <= 0xffffffff)
			{
				show_memory(static_cast<std::uint32_t>(t.gpr[r]), "r" + std::to_string(r) + " is");
			}
		}

		return lines;
	}
}
