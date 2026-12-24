// PS5SX3 (ps5sx3-tod-rsx round 2): ps5.yml "Large Heap": the title heap's segments (malloc's memory, rpcs3/ps5/platform/runtime/heap) in the
// kernel's 2 MiB pages.
//
// Why. The title heap maps its segments with 64 KiB alignment, so the whole host heap is in 16 KiB pages: everything malloc and new hand
// out (RPCS3's texture cache sections and image views, its program and vertex caches, RADV's image views and descriptor bookkeeping) lies
// in pages the second-level TLB covers 2,048 of (32 MiB, or 8 MiB if the 16 KiB pages are not merged), against a heap of several GiB. The
// RSX thread of R&C Tools of Destruction (~5,870 draws a frame) spends most of its time on single pointer loads that miss the caches; each
// such load on a new page is a page walk too (the m49 probe: 144 ns against 44 ns a dependent load over 512 MiB, small against 2 MiB
// pages). In 2 MiB pages the TLB covers 4 GiB.
//
// How. Off (the default), nothing changes. On, from the time it is set (ps5.yml is read before the game, after the heap's first
// segments), the heap places each new segment on a 2 MiB boundary of its range with its length rounded up to 2 MiB (dlmalloc's segments
// are 16 MiB multiples already; an allocation of 32 MiB or more gets a segment of its own, rounded), takes 2 MiB aligned direct memory
// for it and maps it with 2 MiB alignment (the m49 probe's recipe). Where the range has no 2 MiB room left, or the kernel refuses, the
// segment is mapped the usual way. (Until the clean-licence build, 2026-12-04, this was done from outside a heap that was not ours, by
// link wraps of its segment calls; the heap does it itself now.)
// The [MEM] lines count the segments in 2 MiB pages and the ones that could not be; at the switch, a probe chases random pages through
// a block in 16 KiB pages and one in 2 MiB pages and logs both (ns a step), which says whether the kernel gives the heap 2 MiB pages.
//
// Costs: up to 2 MiB more direct memory for each allocation of 32 MiB or more while it lives; 2 MiB aligned direct memory can leave gaps
// in the direct pool (the [MEM] lines' largest free block). Always off in the host harness.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ps5::mem
{
	struct large_heap_counts
	{
		std::uint64_t large_segments = 0; // heap segments mapped in 2 MiB pages since the switch
		std::uint64_t large_bytes = 0;
		std::uint64_t small_segments = 0; // heap segments that could not be (no 2 MiB room in the range, or the kernel refused)
		std::uint64_t small_bytes = 0;
		std::uint64_t rounded = 0;        // requests rounded up to 2 MiB, and the bytes added
		std::uint64_t rounded_extra = 0;
		std::uint64_t refused = 0;        // 2 MiB aligned allocations or mappings the kernel refused (64 KiB alignment then)
	};

	// Set once, when ps5.yml is read. Logs the probe when it turns the switch on.
	void set_large_heap(bool on);
	bool large_heap();
	large_heap_counts large_heap_stats();

	// The [MEM] line's text, or empty while the switch is off.
	std::string large_heap_text();
}
