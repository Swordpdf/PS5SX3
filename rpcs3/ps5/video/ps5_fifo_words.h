// PS5SX3 (AI-assisted, 2026-12-31): the RSX's queue words for the log lines about a FIFO error (rsx::thread::ps5_report_fifo_error,
// Emu/RSX/RSXThread.cpp). Pure.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <cstdio>
#include <string>

namespace ps5::fifowords
{
	// `count` words of the queue from the IO address `from` on, in hex: "[...]" around the one at `mark`, "--------" where no memory is mapped,
	// "new<old" where the memory holds another word now than the copy the RSX has read ahead. now(io, word): the word in memory, read(io,
	// word): the word in that copy; false when there is none.
	template <typename Now, typename Read>
	std::string text(u32 from, u32 count, u32 mark, Now&& now, Read&& read)
	{
		std::string out;

		for (u32 i = 0; i < count; i++)
		{
			const u32 io = from + i * 4;
			u32 word = 0, old = 0;
			char b[24];

			if (!now(io, word))
			{
				std::snprintf(b, sizeof(b), "--------");
			}
			else if (read(io, old) && old != word)
			{
				std::snprintf(b, sizeof(b), "%08x<%08x", word, old);
			}
			else
			{
				std::snprintf(b, sizeof(b), "%08x", word);
			}

			out += i ? " " : "";
			out += io == mark ? std::string("[") + b + "]" : std::string(b);
		}

		return out;
	}
}
