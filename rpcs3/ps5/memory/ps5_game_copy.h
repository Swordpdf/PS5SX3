#pragma once

// PS5SX3 (AI-assisted, 2026-12-31): a copy of the game's memory for the drawing thread that may run past what the game has allocated.
//
// RPCS3 copies a vertex array from its first used attribute on, a whole stride for every vertex, the last one too. An array that ends where the
// game's memory ends is then read past it, by as many bytes as lie before that attribute (Batman: Arkham Asylum: 16 bytes, three consoles), and
// an index can lie outside its array. The PS3's RSX reads what the shader uses and has no such page fault. Here the memory behind is protected:
// the drawing thread died in memcpy ("Segfault reading location 0000001040600000"), the game was over (1.0: 9 reports, 7 consoles).
//
// Plain C++, no RPCS3 core: tools/ps5/tests/test-game-copy-ps5.sh.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace ps5::mem
{
	// `length` bytes of the game's memory at `addr`, which the host reads at `src`, to `dst`. What the game has not allocated becomes zeros.
	// `readable(addr, size)` is vm::check_addr. Returns how many bytes were not there.
	template <typename F>
	std::uint32_t copy_from_game(void* dst, const void* src, std::uint32_t addr, std::uint32_t length, F&& readable)
	{
		if (readable(addr, length)) [[likely]]
		{
			std::memcpy(dst, src, length);
			return 0;
		}

		std::uint32_t missing = 0;

		for (std::uint32_t done = 0; done < length;)
		{
			// (the address comes round at 4 GiB, as the host's second view of the game's memory does behind the first one)
			const std::uint32_t at = addr + done;
			const std::uint32_t part = std::min<std::uint32_t>(length - done, 4096 - at % 4096);
			char* const to = static_cast<char*>(dst) + done;

			if (readable(at, part))
			{
				std::memcpy(to, static_cast<const char*>(src) + done, part);
			}
			else
			{
				std::memset(to, 0, part);
				missing += part;
			}

			done += part;
		}

		return missing;
	}

	// Whether the n-th event of its kind (from 0) gets a line in the log: the first five, then the 8th, 16th, 32nd, ...
	constexpr bool worth_a_line(std::uint32_t n)
	{
		return n < 5 || (n + 1 >= 8 && !((n + 1) & n));
	}
}
