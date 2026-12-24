// PS5SX3 title runtime: every thread's stack in direct memory (see ps5_thread_stacks.cpp).
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ps5_thread_stacks_counts
{
	unsigned live;           // stacks mapped now, and the most at once
	unsigned peak;
	uint64_t live_bytes;     // their direct memory (guards not counted), and the most at once
	uint64_t peak_bytes;
	uint64_t made;           // stacks made since the start
	uint64_t fallbacks;      // threads that got the console's default stack (no slot, or no memory)
	uint64_t reaped;         // detached threads joined by the reaper
	uint64_t kernel_errors;  // unmaps or releases the kernel refused
};

void ps5_thread_stacks_get_counts(struct ps5_thread_stacks_counts* counts);

#ifdef __cplusplus
}
#endif
