// PS5SX3 title runtime: dlmalloc 2.8.6 (Doug Lea, MIT-0: dlmalloc-2.8.6.c next to this file, unchanged) built the way the title heap
// uses it (ps5_title_heap.cpp):
//
// - mspaces only, no plain malloc of its own: the heap makes eight arenas (and the heap front, rpcs3/ps5/memory/ps5_heap_front.cpp,
//   up to eight more), each a locked mspace;
// - FOOTERS: every block carries its mspace, so a block is freed and reallocated in its own arena from any thread, and the front reads
//   a block's arena from the word after it;
// - 32-byte alignment (16 bytes of overhead a block, usable sizes 16 + 32k);
// - no sbrk; its "mmap" is the heap's segment mapper in direct memory (ps5_title_heap_map / ps5_title_heap_unmap), 16 MiB at a time, an
//   allocation of 32 MiB or more in a segment of its own, all of it in multiples of the 64 KiB direct-memory unit; no mremap;
// - blocking locks (pthread mutexes), not spin locks: a contended arena sleeps in the kernel instead of burning a core;
// - a fresh segment is not taken to be zeroed (calloc clears).
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include <stddef.h>

void* ps5_title_heap_map(size_t length);
int ps5_title_heap_unmap(void* address, size_t length);

#define ONLY_MSPACES 1
#define MSPACES 1
#define FOOTERS 1
#define USE_LOCKS 1
#define USE_SPIN_LOCKS 0
#define USE_RECURSIVE_LOCKS 0
#define MALLOC_ALIGNMENT ((size_t)32U)
#define HAVE_MORECORE 0
#define HAVE_MMAP 1
#define HAVE_MREMAP 0
#define MMAP_CLEARS 0
#define MMAP(s) ps5_title_heap_map(s)
#define DIRECT_MMAP(s) ps5_title_heap_map(s)
#define MUNMAP(a, s) ps5_title_heap_unmap((a), (s))
#define malloc_getpagesize ((size_t)0x10000U)
#define DEFAULT_GRANULARITY ((size_t)16U << 20)
#define DEFAULT_MMAP_THRESHOLD ((size_t)32U << 20)
#define NO_MALLINFO 1
#define NO_MALLOC_STATS 1
#define MALLOC_INSPECT_ALL 0

#include "dlmalloc-2.8.6.c"
