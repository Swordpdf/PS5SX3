// PS5SX3 title runtime: the title heap (ps5_title_heap.h).
//
// Why direct memory. A PS5 title's flexible memory (anonymous mappings, libc's heap, default thread stacks) is a few hundred MiB (448 MiB,
// about 270 free once the title runs), while RPCS3, LLVM and the GPU driver allocate gigabytes through malloc and new. Direct memory is
// the console's large pool (12 GiB on a base PS5, 13.5 on a Pro with the title's memory attribute), so malloc's memory comes from there.
//
// The range. At the first allocation the heap reserves one range of virtual addresses (16 GiB, the largest single reservation the kernel
// gives, at 0x2000000000 where that is free; 8, 4 or 2 GiB when the kernel refuses), and keeps every segment inside it: ps5_heap_owns is a
// range check, so the front tells the heap's blocks from libc's without a lookup.
//
// The segments. dlmalloc (ps5_dlmalloc.c) asks for memory 16 MiB at a time, or one segment for each allocation of 32 MiB or more. Each
// segment is direct memory of its own (sceKernelAllocateDirectMemory, CPU memory, 64 KiB aligned) mapped read-write at a fixed address in
// the range (sceKernelMapDirectMemory over the reservation), at the lowest place where it fits (first fit, 64 KiB aligned). A table of
// plain data behind a statically initialised lock keeps them in address order; it never allocates (it is called from inside malloc).
// Given back, a segment is unmapped, its place reserved again at once (so nothing else lands in the heap's range) and its direct memory
// released. dlmalloc joins segments that happen to be adjacent; it gives memory back as whole segments, which is all the table accepts:
// a call for part of a segment is refused, and dlmalloc keeps that memory (as it does when it cannot trim).
//
// The arenas. Eight locked dlmalloc mspaces, made as threads first need them; a thread is given one, round robin, at its first allocation
// (a pthread key: thread_local is emulated TLS here, which itself allocates). When a thread's arena cannot grow (the range or direct
// memory is used up), the other arenas are tried before the heap gives up and the front goes to libc. FOOTERS: a block knows its arena,
// so it is freed or reallocated into its own arena from any thread.
//
// Large Heap (ps5_title_heap_set_large_pages): segments placed on 2 MiB boundaries, 2 MiB multiples, 2 MiB aligned direct memory mapped
// with 2 MiB alignment, which lets the kernel use 2 MiB pages for them (fewer TLB misses on a heap of several GiB).
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include "ps5_title_heap.h"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C"
{
	// The console's kernel library (libkernel); a host test supplies its own.
	int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t* physical_start);
	int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
	int32_t sceKernelMapDirectMemory(void** address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
	int64_t sceKernelGetDirectMemorySize(void);
	int32_t sceKernelReserveVirtualRange(void** address, size_t length, int flags, size_t alignment);
	int32_t sceKernelMunmap(void* address, size_t length);

	// dlmalloc 2.8.6 (ps5_dlmalloc.c).
	void* create_mspace(size_t capacity, int locked);
	void* mspace_malloc(void* space, size_t bytes);
	void* mspace_memalign(void* space, size_t alignment, size_t bytes);
	void* mspace_realloc(void* space, void* block, size_t bytes);
	void mspace_free(void* space, void* block);
	size_t mspace_usable_size(const void* block);
}

namespace
{
	constexpr uintptr_t c_fail = ~uintptr_t{0}; // dlmalloc's MFAIL
	constexpr size_t c_unit = 0x10000;          // the direct-memory unit
	constexpr size_t c_page = 0x4000;           // the page size
	constexpr size_t c_2m = 0x200000;
	constexpr uintptr_t c_range_hint = 0x2000000000;
	constexpr size_t c_range_sizes[] = {size_t{16} << 30, size_t{8} << 30, size_t{4} << 30, size_t{2} << 30};
	constexpr int c_prot_read_write = 0x01 | 0x02;
	constexpr int c_map_fixed = 0x10;
	constexpr int c_direct_cpu = 12;
	constexpr unsigned c_max_segments = 4096;   // 16 GiB in 16 MiB segments is 1,024
	constexpr unsigned c_arenas = 8;

	constexpr size_t round_up(size_t value, size_t to)
	{
		return (value + to - 1) & ~(to - 1);
	}

	// ---- the range ----------------------------------------------------------------------------------------------------------------

	pthread_once_t g_range_once = PTHREAD_ONCE_INIT;
	std::atomic<uintptr_t> g_base{0};
	std::atomic<size_t> g_bytes{0};

	void reserve_range()
	{
		for (const size_t size : c_range_sizes)
		{
			void* at = reinterpret_cast<void*>(c_range_hint);

			if (sceKernelReserveVirtualRange(&at, size, 0, c_2m) == 0 && at)
			{
				g_bytes.store(size, std::memory_order_relaxed);
				g_base.store(reinterpret_cast<uintptr_t>(at), std::memory_order_release);
				return;
			}
		}
	}

	bool have_range()
	{
		pthread_once(&g_range_once, reserve_range);
		return g_base.load(std::memory_order_acquire) != 0;
	}

	// ---- the segments -------------------------------------------------------------------------------------------------------------

	struct segment
	{
		uintptr_t at;
		size_t asked;   // what dlmalloc asked for (and gives back)
		size_t mapped;  // what is mapped: asked, or rounded up to 2 MiB
		int64_t phys;
		bool stuck;     // the kernel refused to unmap it or to reserve its place again: never used or placed over again
	};

	pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
	segment g_segments[c_max_segments];
	unsigned g_count = 0;

	std::atomic<size_t> g_mapped{0};
	std::atomic<size_t> g_peak{0};
	std::atomic<unsigned> g_live{0};
	std::atomic<unsigned long long> g_fallbacks{0};
	std::atomic<unsigned long long> g_map_failures{0};
	std::atomic<unsigned long long> g_kernel_errors{0};

	std::atomic<bool> g_large{false};
	std::atomic<uint64_t> g_large_segments{0}, g_large_bytes{0}, g_small_segments{0}, g_small_bytes{0}, g_rounded{0}, g_rounded_extra{0}, g_refused{0};

	struct lock
	{
		lock() { pthread_mutex_lock(&g_mutex); }
		~lock() { pthread_mutex_unlock(&g_mutex); }
		lock(const lock&) = delete;
		lock& operator=(const lock&) = delete;
	};

	struct place
	{
		uintptr_t at;    // 0: no room
		unsigned index;  // where the segment goes in the table
	};

	// The lowest place of size bytes, aligned, between the segments (under the lock).
	place first_fit(uintptr_t base, size_t bytes, size_t size, size_t alignment)
	{
		uintptr_t cursor = base;

		for (unsigned i = 0; i <= g_count; i++)
		{
			const uintptr_t at = round_up(cursor, alignment);
			const uintptr_t limit = i < g_count ? g_segments[i].at : base + bytes;

			if (at < limit && limit - at >= size)
			{
				return {at, i};
			}

			if (i < g_count)
			{
				cursor = g_segments[i].at + g_segments[i].mapped;
			}
		}

		return {0, 0};
	}

	// The segment that starts at address, or g_count (under the lock).
	unsigned find(uintptr_t address)
	{
		unsigned low = 0, high = g_count;

		while (low < high)
		{
			const unsigned mid = (low + high) / 2;

			if (g_segments[mid].at < address)
				low = mid + 1;
			else
				high = mid;
		}

		return low < g_count && g_segments[low].at == address ? low : g_count;
	}

	void note_mapped(size_t bytes)
	{
		const size_t now = g_mapped.fetch_add(bytes, std::memory_order_relaxed) + bytes;
		size_t peak = g_peak.load(std::memory_order_relaxed);

		while (now > peak && !g_peak.compare_exchange_weak(peak, now, std::memory_order_relaxed))
		{
		}

		g_live.fetch_add(1, std::memory_order_relaxed);
	}

	void note_unmapped(size_t bytes)
	{
		g_mapped.fetch_sub(bytes, std::memory_order_relaxed);
		g_live.fetch_sub(1, std::memory_order_relaxed);
	}

	void* map_failed()
	{
		g_map_failures.fetch_add(1, std::memory_order_relaxed);
		return reinterpret_cast<void*>(c_fail);
	}

	// ---- the arenas ---------------------------------------------------------------------------------------------------------------

	std::atomic<void*> g_arenas[c_arenas];
	std::atomic<unsigned> g_arena_count{0};
	std::atomic<unsigned> g_next_arena{0};
	pthread_mutex_t g_arena_mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
	pthread_key_t g_key;
	std::atomic<bool> g_key_ok{false};

	void make_key()
	{
		if (pthread_key_create(&g_key, nullptr) == 0)
		{
			g_key_ok.store(true, std::memory_order_release);
		}
	}

	void* arena(unsigned index)
	{
		if (void* const made = g_arenas[index].load(std::memory_order_acquire))
		{
			return made;
		}

		pthread_mutex_lock(&g_arena_mutex);
		void* space = g_arenas[index].load(std::memory_order_relaxed);

		if (!space && (space = create_mspace(0, 1)))
		{
			g_arenas[index].store(space, std::memory_order_release);
			g_arena_count.fetch_add(1, std::memory_order_relaxed);
		}

		pthread_mutex_unlock(&g_arena_mutex);
		return space;
	}

	unsigned thread_arena()
	{
		pthread_once(&g_key_once, make_key);

		if (!g_key_ok.load(std::memory_order_acquire))
		{
			return 0;
		}

		if (const uintptr_t word = reinterpret_cast<uintptr_t>(pthread_getspecific(g_key)))
		{
			return static_cast<unsigned>(word - 1);
		}

		const unsigned index = g_next_arena.fetch_add(1, std::memory_order_relaxed) % c_arenas;
		pthread_setspecific(g_key, reinterpret_cast<void*>(uintptr_t{index} + 1));
		return index;
	}

	// The thread's arena first, then the other arenas made so far.
	template <typename F>
	void* from_arenas(F&& allocate)
	{
		const unsigned own = thread_arena();

		if (void* const space = arena(own))
		{
			if (void* const block = allocate(space))
			{
				return block;
			}
		}

		for (unsigned step = 1; step < c_arenas; step++)
		{
			if (void* const space = g_arenas[(own + step) % c_arenas].load(std::memory_order_acquire))
			{
				if (void* const block = allocate(space))
				{
					return block;
				}
			}
		}

		return nullptr;
	}
}

extern "C"
{
	void* ps5_title_heap_map(size_t length)
	{
		if (length == 0 || length > (size_t{1} << 40) || !have_range())
		{
			return map_failed();
		}

		const uintptr_t base = g_base.load(std::memory_order_acquire);
		const size_t bytes = g_bytes.load(std::memory_order_relaxed);
		const size_t asked = round_up(length, c_unit);
		lock guard;

		if (g_count >= c_max_segments)
		{
			return map_failed();
		}

		const bool switch_on = g_large.load(std::memory_order_relaxed);
		size_t mapped = switch_on ? round_up(asked, c_2m) : asked;
		size_t alignment = switch_on ? c_2m : c_unit;
		place where = first_fit(base, bytes, mapped, alignment);

		if (!where.at && switch_on)
		{
			mapped = asked;
			alignment = c_unit;
			where = first_fit(base, bytes, mapped, alignment);
		}

		if (!where.at)
		{
			return map_failed();
		}

		int64_t phys = -1;
		int32_t result = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), mapped, alignment, c_direct_cpu, &phys);

		if (result != 0 && alignment == c_2m)
		{
			g_refused.fetch_add(1, std::memory_order_relaxed);
			alignment = c_unit;
			result = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), mapped, alignment, c_direct_cpu, &phys);
		}

		if (result != 0)
		{
			return map_failed();
		}

		void* at = reinterpret_cast<void*>(where.at);
		result = sceKernelMapDirectMemory(&at, mapped, c_prot_read_write, c_map_fixed, phys, alignment);

		if (result != 0 && alignment == c_2m)
		{
			g_refused.fetch_add(1, std::memory_order_relaxed);
			alignment = c_unit;
			at = reinterpret_cast<void*>(where.at);
			result = sceKernelMapDirectMemory(&at, mapped, c_prot_read_write, c_map_fixed, phys, alignment);
		}

		if (result != 0 || at != reinterpret_cast<void*>(where.at))
		{
			if (result == 0)
			{
				sceKernelMunmap(at, mapped);
			}

			sceKernelReleaseDirectMemory(phys, mapped);
			return map_failed();
		}

		std::memmove(&g_segments[where.index + 1], &g_segments[where.index], (g_count - where.index) * sizeof(segment));
		g_segments[where.index] = {where.at, asked, mapped, phys, false};
		g_count++;
		note_mapped(mapped);

		if (switch_on)
		{
			if (alignment == c_2m)
			{
				g_large_segments.fetch_add(1, std::memory_order_relaxed);
				g_large_bytes.fetch_add(mapped, std::memory_order_relaxed);
			}
			else
			{
				g_small_segments.fetch_add(1, std::memory_order_relaxed);
				g_small_bytes.fetch_add(mapped, std::memory_order_relaxed);
			}

			if (mapped > asked)
			{
				g_rounded.fetch_add(1, std::memory_order_relaxed);
				g_rounded_extra.fetch_add(mapped - asked, std::memory_order_relaxed);
			}
		}

		return at;
	}

	int ps5_title_heap_unmap(void* address, size_t length)
	{
		const uintptr_t start = reinterpret_cast<uintptr_t>(address);
		lock guard;
		const unsigned first = find(start);

		// The segments the call covers: one, or adjacent ones dlmalloc joined (each starting where the one before ends in dlmalloc's view).
		unsigned end = first;
		uintptr_t cursor = start;
		size_t left = length;

		while (left)
		{
			if (end >= g_count || g_segments[end].at != cursor || g_segments[end].stuck || g_segments[end].asked > left)
			{
				return -1;
			}

			left -= g_segments[end].asked;
			cursor += g_segments[end].asked;
			end++;
		}

		if (end == first)
		{
			return -1; // a length of zero
		}

		for (unsigned i = first; i < end; i++)
		{
			segment& s = g_segments[i];

			if (sceKernelMunmap(reinterpret_cast<void*>(s.at), s.mapped) != 0)
			{
				if (i == first)
				{
					return -1; // nothing has changed: dlmalloc keeps it all
				}

				s.stuck = true; // still mapped, out of dlmalloc's hands: it stays as it is
				g_kernel_errors.fetch_add(1, std::memory_order_relaxed);
				continue;
			}

			void* again = reinterpret_cast<void*>(s.at);

			if (sceKernelReserveVirtualRange(&again, s.mapped, c_map_fixed, c_page) != 0 || again != reinterpret_cast<void*>(s.at))
			{
				s.stuck = true; // a hole in the range: the table keeps its place so that no segment is ever mapped there
				g_kernel_errors.fetch_add(1, std::memory_order_relaxed);
			}

			if (sceKernelReleaseDirectMemory(s.phys, s.mapped) != 0)
			{
				g_kernel_errors.fetch_add(1, std::memory_order_relaxed);
			}

			note_unmapped(s.mapped);
		}

		unsigned out = first;

		for (unsigned i = first; i < end; i++)
		{
			if (g_segments[i].stuck)
			{
				g_segments[out++] = g_segments[i];
			}
		}

		std::memmove(&g_segments[out], &g_segments[end], (g_count - end) * sizeof(segment));
		g_count -= end - out;
		return 0;
	}

	void* ps5_heap_malloc(size_t bytes)
	{
		return from_arenas([bytes](void* space) { return mspace_malloc(space, bytes); });
	}

	void* ps5_heap_memalign(size_t alignment, size_t bytes)
	{
		return from_arenas([alignment, bytes](void* space) { return mspace_memalign(space, alignment, bytes); });
	}

	void* ps5_heap_realloc(void* block, size_t bytes)
	{
		if (!block)
		{
			return ps5_heap_malloc(bytes);
		}

		// FOOTERS: the block's own arena, whatever arena is named.
		if (void* const moved = mspace_realloc(nullptr, block, bytes))
		{
			return moved;
		}

		// Its arena could not grow: another one may have room.
		void* const copy = ps5_heap_malloc(bytes);

		if (copy)
		{
			std::memcpy(copy, block, std::min(bytes, mspace_usable_size(block)));
			mspace_free(nullptr, block);
		}

		return copy;
	}

	void ps5_heap_free(void* block)
	{
		if (block)
		{
			mspace_free(nullptr, block);
		}
	}

	size_t ps5_heap_usable_size(const void* block)
	{
		return block ? mspace_usable_size(block) : 0;
	}

	bool ps5_heap_owns(const void* address)
	{
		const uintptr_t base = g_base.load(std::memory_order_acquire);
		return base && reinterpret_cast<uintptr_t>(address) - base < g_bytes.load(std::memory_order_relaxed);
	}

	void ps5p_heap_count_fallback(void)
	{
		g_fallbacks.fetch_add(1, std::memory_order_relaxed);
	}

	void ps5_title_heap_set_large_pages(bool on)
	{
		g_large.store(on, std::memory_order_relaxed);
	}

	bool ps5_title_heap_large_pages(void)
	{
		return g_large.load(std::memory_order_relaxed);
	}

	void ps5_title_heap_get_large_counts(ps5_title_heap_large_counts* counts)
	{
		counts->large_segments = g_large_segments.load(std::memory_order_relaxed);
		counts->large_bytes = g_large_bytes.load(std::memory_order_relaxed);
		counts->small_segments = g_small_segments.load(std::memory_order_relaxed);
		counts->small_bytes = g_small_bytes.load(std::memory_order_relaxed);
		counts->rounded = g_rounded.load(std::memory_order_relaxed);
		counts->rounded_extra = g_rounded_extra.load(std::memory_order_relaxed);
		counts->refused = g_refused.load(std::memory_order_relaxed);
	}

	// Lock-free (atomics only): the crash report calls it from a signal handler.
	void ps5_title_heap_get_counts(ps5_title_heap_counts* counts)
	{
		counts->range_base = g_base.load(std::memory_order_acquire);
		counts->range_bytes = counts->range_base ? g_bytes.load(std::memory_order_relaxed) : 0;
		counts->mapped_bytes = g_mapped.load(std::memory_order_relaxed);
		counts->peak_bytes = g_peak.load(std::memory_order_relaxed);
		counts->segments = g_live.load(std::memory_order_relaxed);
		counts->arenas = g_arena_count.load(std::memory_order_relaxed);
		counts->libc_fallbacks = g_fallbacks.load(std::memory_order_relaxed);
		counts->map_failures = g_map_failures.load(std::memory_order_relaxed);
		counts->kernel_errors = g_kernel_errors.load(std::memory_order_relaxed);
	}
}
