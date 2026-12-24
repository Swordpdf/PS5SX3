// RPCS3-PS5: a ledger of the program's direct-memory allocations.
//
// After a game the console's largest free block of direct memory is 3.7 GiB smaller than before it (m3g), while RPCS3's own memory is
// all given back: who holds the rest is not known. The linker wraps sceKernelAllocateDirectMemory and sceKernelReleaseDirectMemory (--wrap
// in tools/ps5/link-title.sh), so every allocation of the program's own code (RPCS3's memory backend, RADV-PS5's winsys and its video-out
// swapchain) passes through here, and the ledger keeps the ones that are alive with the address their allocating call returns to. The
// log's [MEM] lines print them by caller; tools/ps5/symbolize-crash.py's kind of arithmetic (the distance between _start's address in the
// log and in the unstripped ELF) turns a caller into a function.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <vector>

namespace ps5::mem
{
	// The live allocations that one place in the code made.
	struct ledger_group
	{
		std::uint64_t caller = 0; // the address the allocating call returns to
		std::uint64_t count = 0;  // allocations from there that are alive
		std::uint64_t bytes = 0;  // and their size together
	};

	struct ledger_summary
	{
		std::uint64_t live_count = 0;
		std::uint64_t live_bytes = 0;
		std::uint64_t made_count = 0;     // since the program started: allocations and their size
		std::uint64_t made_bytes = 0;
		std::uint64_t released_count = 0; // and release calls and the bytes they gave back (of what the ledger knew)
		std::uint64_t released_bytes = 0;
		std::uint64_t unknown_released_bytes = 0; // bytes of release calls that the ledger did not hold (should be 0)
		std::uint64_t dropped = 0;                // allocations that did not fit in the table (should be 0)
		std::vector<ledger_group> groups;         // the live ones by caller, the biggest first
	};

	ledger_summary ledger_summarize();

	// PS5SX3 TB11: the live bytes alone (ledger_summarize()'s live_bytes), kept as the table changes: a load, for the session log's row a second
	// (ledger_summarize() copies the 8192-entry table under the allocators' lock and groups it).
	std::uint64_t ledger_live_bytes();

	// What the wrappers call after the console has allocated, and released, a range of direct memory (public for the host test).
	void ledger_note_allocation(std::int64_t start, std::uint64_t length, std::uint64_t caller);
	void ledger_note_release(std::int64_t start, std::uint64_t length);

	// The address of the program's entry point, for turning a caller into an address of the ELF (see above).
	std::uint64_t ledger_entry_address();
}
