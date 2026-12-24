// PS5SX3 title runtime: the title heap, malloc's memory (see ps5_title_heap.cpp for how it works).
//
// The title's malloc family (the linker's --wrap=malloc and the rest) is rpcs3/ps5/memory/ps5_heap_front.cpp, which serves small blocks
// from caches of its own and everything else from here. What this heap cannot serve (its range or direct memory is used up) goes to the
// console libc's heap, and the front counts it here.
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#else
#include <stdbool.h>
#endif

// Allocation. Every block is 32-byte aligned and belongs to one of the heap's arenas (dlmalloc mspaces with FOOTERS), or to an arena the
// front made with create_mspace: free, realloc and usable_size work on all of them from any thread. nullptr when the heap cannot serve.
void* ps5_heap_malloc(size_t bytes);
void* ps5_heap_memalign(size_t alignment, size_t bytes);
void* ps5_heap_realloc(void* block, size_t bytes); // nullptr: the block is unchanged
void ps5_heap_free(void* block);
size_t ps5_heap_usable_size(const void* block);

// True when the address lies in the heap's range: a block of the heap's (or of an arena the front made), never libc's.
bool ps5_heap_owns(const void* address);

// The front served an allocation from libc's heap: counted for the [MEM] lines.
void ps5p_heap_count_fallback(void);

// dlmalloc's segment calls (ps5_dlmalloc.c): direct memory mapped read-write in the heap's range, in 64 KiB units. map gives (void*)~0
// when it cannot; unmap gives back whole segments (one, or several adjacent ones dlmalloc joined), anything else is refused (-1) and
// stays mapped.
void* ps5_title_heap_map(size_t length);
int ps5_title_heap_unmap(void* address, size_t length);

// ps5.yml "Large Heap" (rpcs3/ps5/memory/ps5_large_heap.cpp): from the time it is on, every new segment is placed on a 2 MiB boundary of
// the range, its length rounded up to 2 MiB, its direct memory 2 MiB aligned and mapped with 2 MiB alignment, so the kernel can map it in
// 2 MiB pages. Where the kernel refuses that, the segment is mapped the usual way and counted.
void ps5_title_heap_set_large_pages(bool on);
bool ps5_title_heap_large_pages(void);

struct ps5_title_heap_large_counts
{
	uint64_t large_segments; // segments mapped with 2 MiB alignment since the switch, and their bytes
	uint64_t large_bytes;
	uint64_t small_segments; // segments mapped since the switch that could not be (no 2 MiB room in the range, or the kernel refused)
	uint64_t small_bytes;
	uint64_t rounded;        // segments whose length was rounded up to 2 MiB, and the bytes that added
	uint64_t rounded_extra;
	uint64_t refused;        // 2 MiB aligned allocations or mappings the kernel refused
};

void ps5_title_heap_get_large_counts(struct ps5_title_heap_large_counts* counts);

// What the heap holds; a failure count besides the fields ps5_sce.h's ps5_heap_stats_t has.
struct ps5_title_heap_counts
{
	uintptr_t range_base;            // the reserved range; zero before the first allocation, or when the kernel refused it
	size_t range_bytes;
	size_t mapped_bytes;             // direct memory mapped for the heap now
	size_t peak_bytes;               // the most it has held
	unsigned segments;
	unsigned arenas;                 // the heap's own arenas made so far (the front's are counted by the front)
	unsigned long long libc_fallbacks;
	unsigned long long map_failures; // segment requests the range or the kernel refused
	unsigned long long kernel_errors; // unmaps or re-reservations the kernel refused (the segment stays out of use)
};

void ps5_title_heap_get_counts(struct ps5_title_heap_counts* counts);

#ifdef __cplusplus
}
#endif
