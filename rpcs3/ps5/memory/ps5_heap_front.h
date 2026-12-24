// RPCS3-PS5: the title heap's front (ps5_heap_front.cpp): small-block caches for each thread and arenas of their own for the threads that
// allocate the most, in front of the title heap (platform/runtime/heap: dlmalloc mspaces in direct memory).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

extern "C"
{
	struct ps5_heap_front_stats_t
	{
		unsigned caches;               // threads with a cache now
		unsigned arenas_made;          // the front's own arenas made so far (each maps at least one 16 MiB segment)
		unsigned arenas_bound;         // of those, held by a thread now
		unsigned long long cached_bytes; // what the caches hold (blocks the program freed, kept for its next allocations)
		unsigned long long hits;       // allocations a cache served
		unsigned long long misses;     // allocations that went to an arena
		unsigned long long flushed;    // blocks the caches gave back to their arenas
		unsigned long long flushed_single; // of those, the ones given back one at a time (an arena the front could not tell)
		unsigned long long double_frees; // a block freed twice into one cache: the second free was ignored
	};

	// Reads without stopping anything: a report, not a decision. All zero when the front is not linked (the host harness).
	void ps5_heap_front_stats(ps5_heap_front_stats_t* stats);

	// The front's arena the calling thread holds, or -1 (tests and diagnostics).
	int ps5_heap_front_thread_arena(void);
}
