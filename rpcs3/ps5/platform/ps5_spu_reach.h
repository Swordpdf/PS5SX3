// PS5SX3 (AI-assisted): which blocks of an SPU program can be reached from its entry point, for spu_recompiler_base::analyse
// (Emu/Cell/SPUCommonRecompiler.cpp; tools/ps5/tests/test-spu-reach-ps5.sh).
//
// RPCS3 asks this for one block after the other and walks back from each, over the branches that lead to it and the instructions before it,
// until it meets the entry point. The walks cover the same instructions again and again. With the 8,000 to 11,000 instructions of one of
// Midnight Club's or GTA IV's programs that takes 0.3 to 3 seconds on the PS5, on every SPU thread, and again for each new address the
// program is entered at: Midnight Club stood still for 23 to 37 seconds at the same place, GTA IV for as long as players waited. Walking
// forward from the entry point answers it for all blocks at once and looks at every instruction once.
//
// The answer is the same: a block can be reached if there is a way from the entry point to it, whichever end one starts from.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace ps5::spu_reach
{
	// The lowest block below limit that cannot be reached from entry without leaving the code below limit, or limit if there is none.
	// preds: block -> addresses of the instructions that lead to it. goes_on(addr): the instruction at addr is followed by the next one.
	// reached: one bit per instruction, only used here.
	template <typename Preds, typename Bits, typename GoesOn>
	std::uint32_t first_unreachable_block(const Preds& preds, std::uint32_t entry, std::uint32_t limit, Bits& reached, GoesOn&& goes_on)
	{
		// Where each instruction leads to: preds turned round
		std::vector<std::pair<std::uint32_t, std::uint32_t>> ways;

		for (const auto& [block, from] : preds)
		{
			for (const std::uint32_t addr : from)
			{
				ways.emplace_back(addr, block);
			}
		}

		std::sort(ways.begin(), ways.end());

		reached.reset();

		std::vector<std::uint32_t> starts{entry};

		while (!starts.empty())
		{
			std::uint32_t addr = starts.back();
			starts.pop_back();

			for (bool go = true; go && addr < limit && !reached[addr / 4]; addr += 4)
			{
				reached.set(addr / 4, true);

				for (auto it = std::lower_bound(ways.begin(), ways.end(), std::pair{addr, std::uint32_t{0}}); it != ways.end() && it->first == addr; it++)
				{
					starts.push_back(it->second);
				}

				go = goes_on(addr);
			}
		}

		for (const auto& [block, from] : preds)
		{
			if (block < limit && !reached[block / 4])
			{
				limit = block;
			}
		}

		return limit;
	}
}
