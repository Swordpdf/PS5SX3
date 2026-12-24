// RPCS3-PS5: a map of the code the recompilers made (m33), for the host profiler (ps5_hostprof.h).
//
// Utilities/JITASM.cpp's jit_announce, which RPCS3 calls for every function LLVM's JIT loads (the SPU programs' functions
// "__spu-0x<entry>-<hash>", their chunks "__spu-cx..." and called functions "__spu-fx...", the PPU modules' functions) and for
// the stubs it builds with asmjit (the SPU dispatcher's ubertrampolines "__ub<n>", the gateways), hands each one here: address,
// size and name. On Linux upstream writes a perf map; the console has no perf, so a profile asks this map instead.
//
// A range can be announced again after its code was freed (a PPU compile's temporary JIT gives its memory back): the newest
// announcement of an address wins.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace ps5::jitmap
{
	void note(u64 address, u64 size, std::string_view name);

	struct entry
	{
		u64 address = 0;
		u64 size = 0;
		u64 seq = 0; // the order of the announcements (newer is higher)
		std::string name;
	};

	// A copy of the map, sorted by address (equal addresses: the newest first).
	std::vector<entry> snapshot();

	// Announcements in the map, and the ones that found it full.
	u64 count();
	u64 dropped();
}
