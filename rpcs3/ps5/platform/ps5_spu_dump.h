#pragma once

// PS5SX3 (AI-assisted, 2026-12-31): what the SPU threads of a game run while its picture stands still, as log lines for the FIFO-empty report
// (rsx::thread::ps5_report_long_empty_fifo in RSXThread.cpp; collected by ps5_spu_dump_lines in SPUThread.cpp; test:
// tools/ps5/tests/test-spu-dump-ps5.sh).
//
// In 457 of the 1,368 freezes of 1.0 that never came back (304 consoles, 115 games) two or more SPU threads run at full speed: they wait for
// something in a loop of the game's, or a loop does not end. A report had no more of it than an address, and the code at that address is in no
// log. These lines let the loop be read: the instructions around the places where the thread is, its registers, and the line of memory it looks
// at (GETLLAR) as it read it and as it is. In Killzone 2 the loop is at 0x0ab60, in Prince of Persia at 0x0128c.
//
// Two things to know when reading them. Compiled code keeps the registers in the processor's and stores them when it leaves a function or calls
// RPCS3, so a value that changes inside a loop can be an older one. And it notes its address at such calls and between functions, not at every
// instruction, so the place can be some way before the loop.
//
// Only what the threads have in hand is read; nothing in the game changes.
//
// SPDX-License-Identifier: GPL-2.0-only

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace ps5::spudump
{
	constexpr unsigned c_looks = 8;        // at where the threads are, a millisecond apart
	constexpr unsigned c_max_threads = 6;  // with lines of their own
	constexpr unsigned c_max_code = 3;     // pieces of code for each
	constexpr std::uint32_t c_words = 64;  // instructions in a piece
	constexpr std::uint32_t c_before = 16; // of them before the place: a loop's address is mostly that of its first instruction
	constexpr std::uint32_t c_ls_size = 0x40000;

	struct code_piece
	{
		std::uint32_t from = 0;
		std::array<std::uint32_t, c_words> words{};

		bool operator==(const code_piece&) const = default;
	};

	struct thread_state
	{
		std::uint32_t id = 0;
		std::string name;                           // with the short hash of the program
		const char* waits_in = nullptr;             // it waits: the channel or the call
		std::vector<std::uint32_t> places;          // where it was, each once
		std::uint64_t weight = 0;                   // its block counter's rise from the first look to the last: 0 inside one compiled program
		std::array<std::uint32_t, 128> registers{}; // the first word of each
		std::uint32_t line = 0;                     // the line of memory it read last with GETLLAR, 0: none
		bool line_readable = false;
		std::array<std::uint8_t, 128> line_read{}, line_now{};
		std::uint32_t command = 0, lsa = 0, eal = 0, size = 0; // the last MFC command
		std::vector<code_piece> code;
	};

	// Where the pieces of code to show begin: around each place, unless one before it shows enough of what follows the place
	inline std::vector<std::uint32_t> code_starts(const std::vector<std::uint32_t>& places)
	{
		std::vector<std::uint32_t> starts;

		for (const std::uint32_t place : places)
		{
			const bool shown = std::any_of(starts.begin(), starts.end(), [&](std::uint32_t from) { return place >= from && place + c_before * 4 <= from + c_words * 4; });

			if (!shown && starts.size() < c_max_code)
			{
				starts.push_back(std::min(place > c_before * 4 ? place - c_before * 4 : 0, c_ls_size - c_words * 4));
			}
		}

		return starts;
	}

	template <typename... Args>
	void append(std::string& out, const char* format, Args... args)
	{
		char text[256];
		std::snprintf(text, sizeof(text), format, args...);
		out += text;
	}

	inline std::vector<std::string> describe(const std::vector<thread_state>& threads)
	{
		std::vector<std::pair<std::string, unsigned>> waits;
		unsigned running = 0;

		for (const thread_state& t : threads)
		{
			if (!t.waits_in)
			{
				running++;
				continue;
			}

			const auto same = std::find_if(waits.begin(), waits.end(), [&](const auto& w) { return w.first == t.waits_in; });
			same == waits.end() ? void(waits.emplace_back(t.waits_in, 1)) : void(same->second++);
		}

		std::vector<std::string> lines(1);
		append(lines[0], "PS5: the SPU threads: %u run, %u wait", running, static_cast<unsigned>(threads.size()) - running);

		for (const auto& [what, count] : waits)
		{
			append(lines[0], "%s%.60s %u", &what == &waits[0].first ? ": " : ", ", what.c_str(), count);
		}

		std::vector<const code_piece*> shown;
		unsigned listed = 0;

		for (const thread_state& t : threads)
		{
			if (t.waits_in || listed++ >= c_max_threads)
			{
				continue;
			}

			std::string& head = lines.emplace_back();
			append(head, "PS5:   0x%07x %.100s runs: at", t.id, t.name.c_str());

			for (const std::uint32_t place : t.places)
			{
				append(head, " 0x%05x", place);
			}

			append(head, " in %u looks, block weight +%llu; LR 0x%05x, SP 0x%05x; the last MFC command 0x%02x, 0x%05x <> 0x%x, size 0x%x", c_looks,
				static_cast<unsigned long long>(t.weight), t.registers[0], t.registers[1], t.command, t.lsa, t.eal, t.size);

			for (const code_piece& piece : t.code)
			{
				std::string& line = lines.emplace_back();
				append(line, "PS5:     code from 0x%05x:", piece.from);

				if (std::any_of(shown.begin(), shown.end(), [&](const code_piece* other) { return *other == piece; }))
				{
					line += " as above";
					continue;
				}

				shown.push_back(&piece);

				for (const std::uint32_t word : piece.words)
				{
					append(line, " %08x", word);
				}
			}

			std::string& registers = lines.emplace_back("PS5:     r0 to r127 as last stored, the first word of each:");

			for (const std::uint32_t value : t.registers)
			{
				append(registers, " %x", value);
			}

			if (!t.line)
			{
				continue;
			}

			const auto show = [&](const std::array<std::uint8_t, 128>& bytes)
			{
				std::string words;

				for (unsigned i = 0; i < 128; i += 4)
				{
					append(words, " %x", std::uint32_t{bytes[i]} << 24 | std::uint32_t{bytes[i + 1]} << 16 | std::uint32_t{bytes[i + 2]} << 8 | bytes[i + 3]);
				}

				return words;
			};

			std::string& line = lines.emplace_back();
			append(line, "PS5:     the line 0x%x as its GETLLAR read it:", t.line);
			line += show(t.line_read);
			line += "; now:" + (!t.line_readable ? " not readable" : t.line_now == t.line_read ? " the same" : show(t.line_now));
		}

		if (running > c_max_threads)
		{
			append(lines.emplace_back(), "PS5:   and %u more that run", running - c_max_threads);
		}

		return lines;
	}
}
