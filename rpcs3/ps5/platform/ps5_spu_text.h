// RPCS3-PS5 (PS5SX3, AI-assisted, 2026-12-31): the game's own words in the crash dump of an SPU thread.
//
// An SPU program that finds something wrong stops itself (an assert: STOP 0x3fff or STOPD). Before that it prints why, but the print of an
// SPU goes through an event port that the game has to connect. Where it did not, the print returns CELL_ENOTCONN (0x80010016) and TTY.log
// has nothing. The registers still point to what should have been printed (God of War: Ascension, r4 to r6), but the dump showed only the
// addresses. spu_thread::dump_regs prints the text behind such an address, as the PPU's dump always did.
//
// Plain C++, for the host test tools/ps5/tests/test-spu-text-ps5.sh.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ps5::sputext
{
	constexpr std::uint32_t c_ls_size = 0x40000; // the local storage
	constexpr std::uint32_t c_first = 0x80;      // below it a register is a small number, not an address
	constexpr std::size_t c_min = 4;             // fewer letters in a row are in code and tables too
	constexpr std::size_t c_max = 160;           // enough for a file name with its folders; a longer text is cut

	// The text at `addr` of the local storage `ls`, on one line and without spaces around it. Empty when there is none: another byte than ASCII
	// text (which ends with a zero) comes first, or it is shorter than c_min.
	inline std::string at(const std::uint8_t* ls, std::uint32_t addr)
	{
		std::string text;

		for (std::uint32_t i = addr; i >= c_first && i < c_ls_size && ls[i] && i - addr < c_max; i++)
		{
			const bool space = ls[i] == '\n' || ls[i] == '\r' || ls[i] == '\t';

			if (!space && (ls[i] < 0x20 || ls[i] > 0x7e))
			{
				return {};
			}

			text += space ? ' ' : static_cast<char>(ls[i]);
		}

		const std::size_t first = text.find_first_not_of(' ');

		if (first == std::string::npos)
		{
			return {};
		}

		text = text.substr(first, text.find_last_not_of(' ') + 1 - first);
		return text.size() < c_min ? std::string() : text;
	}
}
