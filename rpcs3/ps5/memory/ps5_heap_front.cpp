// RPCS3-PS5: the title heap's front: the program's malloc family (the linker's --wrap=malloc and the rest, tools/ps5/link-title.sh) in
// front of the title heap (platform/runtime/heap/ps5_title_heap.h: dlmalloc mspaces in direct memory; the payload SDK's until the
// clean-licence build of 2026-12-04, which has the same interface and the same dlmalloc settings).
//
// Why. The title heap gives each thread one of eight locked dlmalloc arenas, round robin, at its first allocation. A first boot compiles
// PPU and SPU code with LLVM on up to 13 threads (and shaders on 13 more), and LLVM allocates and frees small objects all the time: compile
// threads that share an arena take turns at its lock, a block freed on another thread takes its arena's lock from there, and on the console
// a contended lock is a sleep in the kernel (the heap's dlmalloc blocks rather than spins). Upstream RPCS3 measured the same thing on Windows
// (GT6: PPU/SPU compiles 48% faster with a heap that scales across threads). Two things here take the lock out of the common path:
//
// - A cache for each thread that allocates or frees often (after its first c_warmup small blocks): arrays of freed blocks by size class (41 classes,
//   16 B to 32 KiB), at most 16 KiB or 64 blocks a class and 256 KiB in all. malloc takes the newest block of its class, free puts the block
//   in the freeing thread's cache; neither locks. A full class gives its older half back, and the blocks of one arena go back under its lock
//   once (mspace_bulk_free; a block's arena is read from its dlmalloc footer). A thread's cache is given back when the thread exits.
// - Arenas of the front's own (c_front_arenas, made when first needed) for the threads that still go to an arena most often (after
//   c_promote_trips trips): a thread holds one alone, so its lock is uncontended but for frees from other threads. An arena whose holder
//   has gone quiet is given to a busier thread. Their blocks are the heap's like any other: the same range, so ps5_heap_owns, free from
//   any thread and realloc work as before (dlmalloc's FOOTERS: a block knows its arena); their segments are mapped through the heap's
//   segment table (ps5_title_heap_map), whose counters the [MEM] lines print. Each arena maps one 16 MiB segment when made (dlmalloc's
//   granularity in the heap) and, like the heap's own eight, keeps its newest segment and what its threads freed: the price of more
//   arenas is up to c_front_arenas x 16 MiB or more of direct memory held after a compile (PS5_HEAP_FRONT_ARENAS sets the count).
//
// Measured on the host (tools/ps5/tests/test-title-heap-ps5.sh --bench, LLVM-like churn of 16 B to 64 KiB blocks, 5% freed on another
// thread): 13 threads went from 12.8 to 50 million allocations and frees a second, the time threads waited for an arena lock from 8.9 s
// to 2.1 s; one thread from 12.8 to 17. Freeing everything in bursts (a whole function at a time) gains at 13 threads (11.3 -> 21.8)
// and loses 10-20% on one thread: blocks kept in the caches stop the arena from joining its free space (dlmalloc then searches its
// trees).
//
// Unchanged: what the heap cannot serve goes to libc's heap and is counted (ps5p_heap_count_fallback), libc's own blocks go back to libc,
// realloc, aligned allocations past 32 bytes and blocks past 32 KiB go straight to the heap.
//
// No thread_local here: the emulated TLS of this port allocates through malloc. A pthread key holds each thread's state.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_heap_front.h"

#include "ps5/platform/runtime/heap/ps5_title_heap.h"

#include <pthread.h>
#include <sched.h>
#include <sys/types.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

extern "C"
{
	// The title heap's dlmalloc (platform/runtime/heap/ps5_dlmalloc.c: locked mspaces with FOOTERS, 32-byte alignment, segments from
	// ps5_title_heap_map in the heap's range). The heap's own functions are in ps5_title_heap.h.
	void* create_mspace(size_t capacity, int locked);
	void* create_mspace_with_base(void* base, size_t capacity, int locked);
	void* mspace_malloc(void* space, size_t bytes);
	size_t mspace_usable_size(const void* block);
	size_t mspace_bulk_free(void* space, void** array, size_t count);
	int mspace_trim(void* space, size_t pad);

	// libc's allocator, past the wraps.
	void* __real_malloc(size_t bytes);
	void* __real_calloc(size_t count, size_t bytes);
	void* __real_realloc(void* pointer, size_t bytes);
	void __real_free(void* pointer);
	int __real_posix_memalign(void** out, size_t alignment, size_t bytes);
	__attribute__((weak)) size_t __real_malloc_usable_size(const void* pointer);
}

// Build-time knobs, for the host benchmark and tests: the front's own arenas (0: none), the caches (0: none, the title heap's own arenas
// behind these wraps), the largest class a cache keeps (a class size: 512, 1024, 1280, ... 32768).
#ifndef PS5_HEAP_FRONT_ARENAS
#define PS5_HEAP_FRONT_ARENAS 8 // TB16.2, the owner: at most 8 x 16 MiB held after a compile (12 measured about 10% faster at 13 threads)
#endif
#ifndef PS5_HEAP_FRONT_CACHE
#define PS5_HEAP_FRONT_CACHE 1
#endif

namespace
{
	// --- size classes ---------------------------------------------------------------------------------------------------------------------
	// dlmalloc here aligns chunks to 32 bytes with 16 bytes of header and footer, so a block's usable size is 16 + 32k: the classes up to
	// 496 bytes are exactly those; past 512 there are four a doubling (640, 768, 896, 1024, 1280, ...) up to 32 KiB.
	constexpr unsigned c_small_classes = 16;

	constexpr size_t class_size_of(unsigned bin)
	{
		if (bin < c_small_classes)
			return 16 + 32 * size_t{bin};
		if (bin == c_small_classes)
			return 512;
		const unsigned step = bin - c_small_classes - 1; // 0 = 640
		const size_t base = size_t{512} << (step / 4);
		return base + base / 4 * (step % 4 + 1);
	}

	constexpr unsigned log2_floor(size_t value)
	{
		return 63u - static_cast<unsigned>(__builtin_clzll(value));
	}

	// The class an allocation of this many bytes takes (bytes <= c_max_class): the smallest that holds it.
	constexpr unsigned bin_for_request(size_t bytes)
	{
		if (bytes <= 496)
			return static_cast<unsigned>((bytes + 15) / 32);
		if (bytes <= 512)
			return c_small_classes;
		const unsigned e = log2_floor(bytes - 1); // base < bytes <= 2 base
		const size_t base = size_t{1} << e;
		const unsigned quarter = static_cast<unsigned>((bytes - base + base / 4 - 1) / (base / 4)); // 1..4
		return c_small_classes + (e - 9) * 4 + quarter;
	}

#ifndef PS5_HEAP_FRONT_MAX_CLASS
#define PS5_HEAP_FRONT_MAX_CLASS 32768
#endif
	constexpr size_t c_max_class = PS5_HEAP_FRONT_MAX_CLASS;
	constexpr unsigned c_bins = bin_for_request(c_max_class) + 1;
	// A block whose usable size is this or more is not kept (the next class past the last).
	constexpr size_t c_max_cached_usable = class_size_of(c_bins);

	static_assert(class_size_of(15) == 496 && class_size_of(16) == 512 && class_size_of(17) == 640 && class_size_of(20) == 1024);
	static_assert(class_size_of(c_bins - 1) == c_max_class && bin_for_request(32768) == 40);

	// The list a free block of this usable size goes on (16 <= usable < c_max_cached_usable): the largest class it holds.
	inline unsigned bin_for_usable(size_t usable)
	{
		if (usable < 512)
			return static_cast<unsigned>((usable - 16) / 32);
		const unsigned e = log2_floor(usable);
		const size_t base = size_t{1} << e;
		const unsigned quarter = static_cast<unsigned>((usable - base) / (base / 4)); // 0..3
		const unsigned bin = c_small_classes + (e - 9) * 4 + quarter;
		return bin < c_bins ? bin : c_bins - 1;
	}

	// --- bounds -------------------------------------------------------------------------------------------------------------------------
	// A thread's cache starts after this many allocations and frees of small blocks: threads that allocate now and then hold nothing.
	constexpr unsigned c_warmup = 256;
	// What one class may hold: 16 KiB of blocks, between 2 and 64 of them.
	constexpr size_t c_list_bytes = 16384;
	constexpr unsigned c_list_min = 2;
	constexpr unsigned c_list_max = 64;
	// What a thread's cache may hold in all; past it every class gives back its older half.
	constexpr size_t c_cache_bytes = 256 * 1024;
	// Arena trips (allocations the cache could not serve, and blocks it gave back) before a thread gets an arena of its own.
	constexpr unsigned long long c_promote_trips = 4096;
	constexpr unsigned c_front_arenas = PS5_HEAP_FRONT_ARENAS;

	constexpr unsigned list_limit(unsigned bin)
	{
		const size_t count = c_list_bytes / class_size_of(bin);
		return count < c_list_min ? c_list_min : count > c_list_max ? c_list_max : static_cast<unsigned>(count);
	}

	// --- a thread's cache ---------------------------------------------------------------------------------------------------------------
	// Written by its thread only; the counters are atomics so that a report from another thread reads them whole.
	struct thread_cache
	{
		void* slots[c_bins][c_list_max]; // each class's free blocks, oldest first: the blocks themselves are not written but for the key
		unsigned short counts[c_bins];
		size_t bytes;
		uintptr_t key; // in the second word of each block on a list: a block freed twice is noticed
		int arena;     // the front's arena this thread holds, or -1
		unsigned long long trips;
		unsigned long long next_promote; // the trip count at which it next asks for an arena of its own
		unsigned since_trim;             // blocks given back in bulk since it last asked an arena to return free segments
		uintptr_t trim_space;            // the arena it gave back to last since then
		std::atomic<unsigned long long> hits, misses, flushed, flushed_single, double_frees, held_bytes;
		std::atomic<bool> in_use;
		thread_cache* next; // every cache made, for reports and for reuse
	};

	template <typename T>
	inline void bump(std::atomic<T>& counter, T by = 1)
	{
		counter.store(counter.load(std::memory_order_relaxed) + by, std::memory_order_relaxed);
	}

	std::atomic<thread_cache*> g_caches{nullptr};
	std::atomic<unsigned> g_caches_live{0};
	pthread_key_t g_key;
	pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
	std::atomic<bool> g_key_ok{false};
	// The key's value once its destructor has run: odd, like a warm-up count, and never counted on from.
	constexpr uintptr_t c_exited = ~uintptr_t{0};

	// --- the front's arenas ---------------------------------------------------------------------------------------------------------------
	// Made when first given (0 none, 1 being made, 2 made, 3 refused), kept for the life of the program, each held by one thread at a time.
	// A holder stamps its arena with the epoch now and then; the epoch moves on every c_epoch_trips trips of any thread. An arena whose
	// holder has not been seen for c_stale_epochs is given to a thread that needs one, and its old holder lets go when it next comes. Two
	// threads on one arena for a moment is only a shared lock: every arena is locked.
	constexpr unsigned c_slots = c_front_arenas > 0 ? c_front_arenas : 1;
	constexpr unsigned long long c_epoch_trips = 1024;
	constexpr unsigned long long c_stale_epochs = 256;

	struct arena_slot
	{
		void* space;
		std::atomic<int> state;
		std::atomic<thread_cache*> holder;
		std::atomic<unsigned long long> stamp;
	};

	arena_slot g_slots[c_slots];
	std::atomic<unsigned long long> g_epoch{0};

	// --- whose block -----------------------------------------------------------------------------------------------------------------------
	// dlmalloc's FOOTERS: the word after a chunk (the next chunk's prev_foot) is its mspace xor a secret of dlmalloc's, the same for every
	// mspace. The secret is read once from a block of a small mspace made in a buffer here, and checked against a second. With it a cache
	// gives its blocks back an arena at a time, under that arena's lock once (mspace_bulk_free). Only arenas known to be mspaces are
	// trusted: the front's own, and the title heap's as their blocks are seen. A block of no known arena is freed on its own, as before.
	constexpr unsigned c_known_max = 32;
	std::atomic<uintptr_t> g_known[c_known_max];
	std::atomic<unsigned> g_known_count{0};
	pthread_mutex_t g_known_lock = PTHREAD_MUTEX_INITIALIZER;
	uintptr_t g_magic = 0;
	bool g_magic_ok = false;
	pthread_once_t g_magic_once = PTHREAD_ONCE_INIT;
	alignas(64) unsigned char g_probe_space[2][16384];

	inline uintptr_t chunk_word(const void* block, ptrdiff_t at)
	{
		uintptr_t word;
		std::memcpy(&word, static_cast<const unsigned char*>(block) + at, sizeof(word));
		return word;
	}

	// The footer word of a block in use: chunk = block - 16, size = the chunk's head word & ~7, footer at chunk + size.
	inline uintptr_t footer_of(const void* block)
	{
		const uintptr_t size = chunk_word(block, -8) & ~uintptr_t{7};
		return chunk_word(block, static_cast<ptrdiff_t>(size) - 16);
	}

	void learn_magic()
	{
		void* const first = create_mspace_with_base(g_probe_space[0], sizeof(g_probe_space[0]), 0);
		void* const second = create_mspace_with_base(g_probe_space[1], sizeof(g_probe_space[1]), 0);
		void* const a = first ? mspace_malloc(first, 40) : nullptr;
		void* const b = second ? mspace_malloc(second, 200) : nullptr;
		if (!a || !b || mspace_usable_size(a) < 40 || mspace_usable_size(b) < 200)
			return;
		const uintptr_t magic = footer_of(a) ^ reinterpret_cast<uintptr_t>(first);
		g_magic = magic;
		g_magic_ok = magic != 0 && (footer_of(b) ^ magic) == reinterpret_cast<uintptr_t>(second);
	}

	bool known_arena(uintptr_t space)
	{
		const unsigned count = g_known_count.load(std::memory_order_acquire);
		for (unsigned i = 0; i < count; i++)
			if (g_known[i].load(std::memory_order_relaxed) == space)
				return true;
		return false;
	}

	void add_known_arena(uintptr_t space)
	{
		pthread_mutex_lock(&g_known_lock);
		const unsigned count = g_known_count.load(std::memory_order_relaxed);
		if (!known_arena(space) && count < c_known_max)
		{
			g_known[count].store(space, std::memory_order_relaxed);
			g_known_count.store(count + 1, std::memory_order_release);
		}
		pthread_mutex_unlock(&g_known_lock);
	}

	// The arena of a block of the heap in use, or 0 when it cannot be told.
	inline uintptr_t arena_of(const void* block)
	{
		return g_magic_ok ? footer_of(block) ^ g_magic : 0;
	}

	// A block the title heap just gave: its arena is an mspace for certain, so the front may batch frees into it.
	inline void note_heap_block(const void* block)
	{
		if (g_magic_ok && block && ps5_heap_owns(block))
			if (const uintptr_t space = arena_of(block); space && !known_arena(space))
				add_known_arena(space);
	}

	void thread_exit(void* value);

	void make_key()
	{
		g_key_ok.store(pthread_key_create(&g_key, thread_exit) == 0, std::memory_order_release);
	}

	std::atomic<bool> g_magic_tried{false};

	// Frees blocks of the heap: those of a known arena under its lock once, the rest one by one (how many, returned). dlmalloc's own free
	// gives entirely free segments back to direct memory now and then (every 4095 frees of an arena, release_unused_segments); its bulk
	// free does not, so the thread asks for that (mspace_trim) every c_trim_blocks blocks it gave back in bulk, and when it exits.
	constexpr unsigned c_trim_blocks = 1024;

	unsigned free_batch(void** batch, unsigned count, unsigned& since_trim, uintptr_t& trim_space)
	{
		if (!g_magic_tried.load(std::memory_order_acquire))
		{
			pthread_once(&g_magic_once, learn_magic);
			g_magic_tried.store(true, std::memory_order_release);
		}
		unsigned single = 0;
		for (unsigned first = 0; first < count; first++)
		{
			if (!batch[first])
				continue;
			const uintptr_t space = arena_of(batch[first]);
			if (space && known_arena(space))
			{
				// The other arenas' blocks stay in the array.
				since_trim += count - first - static_cast<unsigned>(mspace_bulk_free(reinterpret_cast<void*>(space), batch + first, count - first));
				trim_space = space;
				if (since_trim >= c_trim_blocks)
				{
					since_trim = 0;
					trim_space = 0;
					mspace_trim(reinterpret_cast<void*>(space), 0);
				}
			}
			if (batch[first])
			{
				ps5_heap_free(batch[first]);
				batch[first] = nullptr;
				single++;
			}
		}
		return single;
	}

	// Gives back the oldest of a class's blocks, keeping the newest keep.
	void flush_list(thread_cache& cache, unsigned bin, unsigned keep)
	{
		const unsigned held = cache.counts[bin];
		if (held <= keep)
			return;
		const unsigned count = held - keep;
		void** const slots = cache.slots[bin];
		void* batch[c_list_max];
		std::memcpy(batch, slots, count * sizeof(void*));
		std::memmove(slots, slots + count, keep * sizeof(void*));
		cache.counts[bin] = static_cast<unsigned short>(keep);
		cache.bytes -= class_size_of(bin) * count;
		cache.held_bytes.store(cache.bytes, std::memory_order_relaxed);
		cache.trips += count;
		bump(cache.flushed, static_cast<unsigned long long>(count));
		bump(cache.flushed_single, static_cast<unsigned long long>(free_batch(batch, count, cache.since_trim, cache.trim_space)));
	}

	void flush_all(thread_cache& cache, bool keep_half)
	{
		for (unsigned bin = 0; bin < c_bins; bin++)
			if (cache.counts[bin])
				flush_list(cache, bin, keep_half ? cache.counts[bin] / 2 : 0);
	}

	void release_arena(thread_cache& cache)
	{
		if (cache.arena >= 0)
		{
			thread_cache* self = &cache;
			g_slots[cache.arena].holder.compare_exchange_strong(self, nullptr, std::memory_order_release, std::memory_order_relaxed);
			cache.arena = -1;
		}
	}

	void give_back(thread_cache& cache)
	{
		flush_all(cache, false);
		if (cache.trim_space)
			mspace_trim(reinterpret_cast<void*>(cache.trim_space), 0);
		if (cache.arena >= 0 && reinterpret_cast<uintptr_t>(g_slots[cache.arena].space) != cache.trim_space)
			mspace_trim(g_slots[cache.arena].space, 0);
		cache.since_trim = 0;
		cache.trim_space = 0;
		release_arena(cache);
		cache.trips = 0;
		cache.next_promote = c_promote_trips;
		g_caches_live.fetch_sub(1, std::memory_order_relaxed);
		cache.in_use.store(false, std::memory_order_release);
	}

	// The key's destructor. The thread's later frees (other keys' destructors: thread_locals, and this port's emulated TLS, which frees its
	// copies in the last round, ps5_emutls.cpp) go straight to the arenas: the key holds c_exited for every round that is left, so that no
	// new cache is made that no round would give back. (Not instrumented at all for the host tests' ThreadSanitizer, whose own key
	// destructor ends the thread's state in the last round, before this one: no_sanitize("thread") would still call its function-entry
	// hook, which crashed there. The cache itself goes back in the first round, while the thread's state is alive.)
#if defined(__has_attribute) && __has_attribute(disable_sanitizer_instrumentation)
	__attribute__((disable_sanitizer_instrumentation))
#endif
	void thread_exit(void* value)
	{
		const uintptr_t word = reinterpret_cast<uintptr_t>(value);
		if (word && !(word & 1))
			give_back(*static_cast<thread_cache*>(value));
		pthread_setspecific(g_key, reinterpret_cast<void*>(c_exited));
	}

	thread_cache* new_cache()
	{
		// A cache a thread that exited left behind first.
		for (thread_cache* cache = g_caches.load(std::memory_order_acquire); cache; cache = cache->next)
		{
			bool free = false;
			if (!cache->in_use.load(std::memory_order_relaxed) && cache->in_use.compare_exchange_strong(free, true, std::memory_order_acquire))
			{
				g_caches_live.fetch_add(1, std::memory_order_relaxed);
				return cache;
			}
		}

		void* const memory = ps5_heap_malloc(sizeof(thread_cache));
		if (!memory)
			return nullptr;
		std::memset(memory, 0, sizeof(thread_cache));
		thread_cache* const cache = new (memory) thread_cache{};
		cache->arena = -1;
		cache->next_promote = c_promote_trips;
		cache->key = reinterpret_cast<uintptr_t>(cache) ^ 0x5a17c0de9e3779b9ull;
		cache->in_use.store(true, std::memory_order_relaxed);
		thread_cache* head = g_caches.load(std::memory_order_relaxed);
		do
			cache->next = head;
		while (!g_caches.compare_exchange_weak(head, cache, std::memory_order_release, std::memory_order_relaxed));
		g_caches_live.fetch_add(1, std::memory_order_relaxed);
		return cache;
	}

	// The calling thread's cache; a thread gets one after its first c_warmup allocations and frees of small blocks, which are counted here.
	thread_cache* current_cache()
	{
		if constexpr (!PS5_HEAP_FRONT_CACHE)
			return nullptr;
		if (!g_key_ok.load(std::memory_order_acquire))
		{
			pthread_once(&g_key_once, make_key);
			if (!g_key_ok.load(std::memory_order_acquire))
				return nullptr;
		}
		const uintptr_t word = reinterpret_cast<uintptr_t>(pthread_getspecific(g_key));
		if (word && !(word & 1)) [[likely]]
			return reinterpret_cast<thread_cache*>(word);
		if (word == c_exited)
			return nullptr;
		// Warming up: the count, shifted, with the low bit set.
		const uintptr_t count = word >> 1;
		if (count + 1 < c_warmup)
		{
			pthread_setspecific(g_key, reinterpret_cast<void*>(((count + 1) << 1) | 1));
			return nullptr;
		}
		thread_cache* const cache = new_cache();
		pthread_setspecific(g_key, cache ? static_cast<void*>(cache) : reinterpret_cast<void*>(uintptr_t{1}));
		return cache;
	}

	bool make_arena(arena_slot& slot)
	{
		int state = 0;
		if (slot.state.compare_exchange_strong(state, 1, std::memory_order_acq_rel))
		{
			// The heap's range exists by now: this thread has allocated from the title heap's arenas.
			slot.space = create_mspace(0, 1);
			if (slot.space)
				add_known_arena(reinterpret_cast<uintptr_t>(slot.space));
			slot.state.store(slot.space ? 2 : 3, std::memory_order_release);
			return slot.space != nullptr;
		}
		while ((state = slot.state.load(std::memory_order_acquire)) == 1)
			sched_yield();
		return state == 2;
	}

	// An arena of the thread's own: a free one, or one whose holder has gone quiet.
	void promote(thread_cache& cache)
	{
		pthread_once(&g_magic_once, learn_magic);
		const unsigned long long epoch = g_epoch.load(std::memory_order_relaxed);
		for (int pass = 0; pass < 2 && cache.arena < 0; pass++)
		{
			for (unsigned i = 0; i < c_front_arenas; i++)
			{
				arena_slot& slot = g_slots[i];
				if (slot.state.load(std::memory_order_acquire) == 3)
					continue;
				thread_cache* holder = slot.holder.load(std::memory_order_relaxed);
				const bool take = pass == 0 ? holder == nullptr : holder != nullptr && slot.stamp.load(std::memory_order_relaxed) + c_stale_epochs < epoch;
				if (!take || !slot.holder.compare_exchange_strong(holder, &cache, std::memory_order_acquire, std::memory_order_relaxed))
					continue;
				if (!make_arena(slot))
				{
					thread_cache* self = &cache;
					slot.holder.compare_exchange_strong(self, nullptr, std::memory_order_release, std::memory_order_relaxed);
					continue;
				}
				slot.stamp.store(epoch, std::memory_order_relaxed);
				cache.arena = static_cast<int>(i);
				break;
			}
		}
		cache.next_promote = cache.trips + c_epoch_trips;
	}

	// An allocation from an arena: the thread's own when it holds one, otherwise the title heap's choice.
	void* arena_malloc(thread_cache* cache, size_t bytes)
	{
		if (cache)
		{
			if (++cache->trips % c_epoch_trips == 0)
				g_epoch.fetch_add(1, std::memory_order_relaxed);
			if (cache->arena >= 0)
			{
				arena_slot& slot = g_slots[cache->arena];
				if (slot.holder.load(std::memory_order_relaxed) != cache)
					cache->arena = -1; // given to a busier thread while this one was quiet
				else
				{
					if (cache->trips % 256 == 0)
						slot.stamp.store(g_epoch.load(std::memory_order_relaxed), std::memory_order_relaxed);
					if (void* const block = mspace_malloc(slot.space, bytes))
						return block;
				}
			}
			else if (c_front_arenas && cache->trips >= cache->next_promote)
			{
				promote(*cache);
				if (cache->arena >= 0)
					if (void* const block = mspace_malloc(g_slots[cache->arena].space, bytes))
						return block;
			}
		}
		void* const block = ps5_heap_malloc(bytes);
		if (cache && (cache->trips & 63) == 0)
			note_heap_block(block);
		return block;
	}

	inline void* pop(thread_cache& cache, unsigned bin)
	{
		if (!cache.counts[bin])
			return nullptr;
		void* const block = cache.slots[bin][--cache.counts[bin]];
		cache.bytes -= class_size_of(bin);
		cache.held_bytes.store(cache.bytes, std::memory_order_relaxed);
		static_cast<uintptr_t*>(block)[1] = 0;
		return block;
	}

	// The heap's block back to a cache, or to its arena.
	void heap_block_free(void* block)
	{
		const size_t usable = ps5_heap_usable_size(block);
		thread_cache* const cache = usable >= 16 && usable < c_max_cached_usable ? current_cache() : nullptr;
		if (!cache)
		{
			ps5_heap_free(block);
			return;
		}

		const unsigned bin = bin_for_usable(usable);
		uintptr_t* const words = static_cast<uintptr_t*>(block);

		if (words[1] == cache->key)
		{
			for (unsigned i = 0; i < cache->counts[bin]; i++)
				if (cache->slots[bin][i] == block)
				{
					bump(cache->double_frees);
					return;
				}
		}

		if (cache->counts[bin] >= list_limit(bin))
			flush_list(*cache, bin, list_limit(bin) / 2);
		words[1] = cache->key;
		cache->slots[bin][cache->counts[bin]++] = block;
		cache->bytes += class_size_of(bin);
		if (cache->bytes > c_cache_bytes)
			flush_all(*cache, true);
		cache->held_bytes.store(cache->bytes, std::memory_order_relaxed);
	}

	// An allocation from the heap; nullptr when direct memory refuses it.
	void* heap_block_malloc(size_t bytes)
	{
		if (bytes <= c_max_class)
		{
			if (thread_cache* const cache = current_cache())
			{
				const unsigned bin = bin_for_request(bytes);
				if (void* const block = pop(*cache, bin))
				{
					bump(cache->hits);
					return block;
				}
				bump(cache->misses);
				return arena_malloc(cache, class_size_of(bin));
			}
		}
		return ps5_heap_malloc(bytes);
	}

	void* front_malloc(size_t bytes)
	{
		if (void* const block = heap_block_malloc(bytes))
			return block;
		ps5p_heap_count_fallback();
		return __real_malloc(bytes);
	}
}

extern "C"
{
	void* __wrap_malloc(size_t bytes)
	{
		return front_malloc(bytes);
	}

	void* __wrap_calloc(size_t count, size_t bytes)
	{
		size_t total = 0;
		if (__builtin_mul_overflow(count, bytes, &total))
		{
			errno = ENOMEM;
			return nullptr;
		}
		if (void* const block = heap_block_malloc(total))
		{
			// Direct memory comes back holding what it held before, and a cached block holds what the program wrote.
			std::memset(block, 0, total);
			return block;
		}
		ps5p_heap_count_fallback();
		return __real_calloc(count, bytes);
	}

	void __wrap_free(void* pointer)
	{
		if (!pointer)
			return;
		if (ps5_heap_owns(pointer))
			heap_block_free(pointer);
		else
			__real_free(pointer);
	}

	size_t __wrap_malloc_usable_size(const void* pointer)
	{
		if (!pointer)
			return 0;
		if (ps5_heap_owns(pointer))
			return ps5_heap_usable_size(pointer);
		return __real_malloc_usable_size ? __real_malloc_usable_size(pointer) : 0;
	}

	void* __wrap_realloc(void* pointer, size_t bytes)
	{
		if (!pointer)
			return front_malloc(bytes);
		// FreeBSD gives realloc(p, 0) a minimum-size object.
		if (!bytes)
			bytes = 1;

		if (ps5_heap_owns(pointer))
		{
			if (void* const moved = ps5_heap_realloc(pointer, bytes))
				return moved;
			// Direct memory refused: the block moves to libc's heap.
			void* const copy = __real_malloc(bytes);
			if (!copy)
				return nullptr;
			ps5p_heap_count_fallback();
			const size_t kept = ps5_heap_usable_size(pointer);
			std::memcpy(copy, pointer, kept < bytes ? kept : bytes);
			heap_block_free(pointer);
			return copy;
		}

		if (void* const moved = __real_realloc(pointer, bytes); moved || !__real_malloc_usable_size)
			return moved;
		// libc's heap refused: its block moves to the title heap.
		void* const copy = heap_block_malloc(bytes);
		if (!copy)
			return nullptr;
		const size_t kept = __real_malloc_usable_size(pointer);
		std::memcpy(copy, pointer, kept < bytes ? kept : bytes);
		__real_free(pointer);
		return copy;
	}

	void* __wrap_reallocf(void* pointer, size_t bytes)
	{
		void* const moved = __wrap_realloc(pointer, bytes);
		if (!moved)
			__wrap_free(pointer);
		return moved;
	}

	void* __wrap_reallocarray(void* pointer, size_t count, size_t bytes)
	{
		size_t total = 0;
		if (__builtin_mul_overflow(count, bytes, &total))
		{
			errno = ENOMEM;
			return nullptr;
		}
		return __wrap_realloc(pointer, total);
	}

	int __wrap_posix_memalign(void** out, size_t alignment, size_t bytes)
	{
		if (alignment < sizeof(void*) || (alignment & (alignment - 1)))
			return EINVAL;
		// Every block of the heap is 32-byte aligned (its MALLOC_ALIGNMENT): a smaller alignment is a plain allocation.
		void* const block = alignment <= 32 ? heap_block_malloc(bytes) : ps5_heap_memalign(alignment, bytes);
		if (block)
		{
			*out = block;
			return 0;
		}
		ps5p_heap_count_fallback();
		return __real_posix_memalign(out, alignment, bytes);
	}

	void* __wrap_aligned_alloc(size_t alignment, size_t bytes)
	{
		void* block = nullptr;
		if (const int result = __wrap_posix_memalign(&block, alignment < sizeof(void*) ? sizeof(void*) : alignment, bytes))
		{
			errno = result;
			return nullptr;
		}
		return block;
	}

	void* __wrap_memalign(size_t alignment, size_t bytes)
	{
		return __wrap_aligned_alloc(alignment, bytes);
	}

	// libc's getdelim would grow the buffer with libc's realloc, which must never see a block of the heap.
	ssize_t __wrap_getdelim(char** line, size_t* capacity, int delimiter, FILE* stream)
	{
		if (!line || !capacity || !stream)
		{
			errno = EINVAL;
			return -1;
		}
		if (!*line)
			*capacity = 0;

		size_t length = 0;
		for (;;)
		{
			const int c = std::fgetc(stream);
			if (c == EOF)
			{
				if (!length || std::ferror(stream))
					return -1;
				break;
			}
			if (length + 2 > *capacity)
			{
				const size_t grown = *capacity < 64 ? 128 : *capacity * 2;
				if (grown > static_cast<size_t>(SSIZE_MAX))
				{
					errno = EOVERFLOW;
					return -1;
				}
				char* const moved = static_cast<char*>(__wrap_realloc(*line, grown));
				if (!moved)
					return -1;
				*line = moved;
				*capacity = grown;
			}
			(*line)[length++] = static_cast<char>(c);
			if (c == static_cast<unsigned char>(delimiter))
				break;
		}
		(*line)[length] = '\0';
		return static_cast<ssize_t>(length);
	}

	ssize_t __wrap_getline(char** line, size_t* capacity, FILE* stream)
	{
		return __wrap_getdelim(line, capacity, '\n', stream);
	}

	int ps5_heap_front_thread_arena(void)
	{
		if (!g_key_ok.load(std::memory_order_acquire))
			return -1;
		const uintptr_t word = reinterpret_cast<uintptr_t>(pthread_getspecific(g_key));
		thread_cache* const cache = (word & 1) ? nullptr : reinterpret_cast<thread_cache*>(word);
		if (!cache || cache->arena < 0)
			return -1;
		// Given to another thread since this one last came: it lets go at its next trip.
		return g_slots[cache->arena].holder.load(std::memory_order_relaxed) == cache ? cache->arena : -1;
	}

	void ps5_heap_front_stats(ps5_heap_front_stats_t* stats)
	{
		*stats = {};
		stats->caches = g_caches_live.load(std::memory_order_relaxed);
		for (unsigned i = 0; i < c_front_arenas; i++)
		{
			const bool made = g_slots[i].state.load(std::memory_order_acquire) == 2;
			stats->arenas_made += made;
			stats->arenas_bound += made && g_slots[i].holder.load(std::memory_order_relaxed) != nullptr;
		}
		for (thread_cache* cache = g_caches.load(std::memory_order_acquire); cache; cache = cache->next)
		{
			stats->cached_bytes += cache->held_bytes.load(std::memory_order_relaxed);
			stats->hits += cache->hits.load(std::memory_order_relaxed);
			stats->misses += cache->misses.load(std::memory_order_relaxed);
			stats->flushed += cache->flushed.load(std::memory_order_relaxed);
			stats->flushed_single += cache->flushed_single.load(std::memory_order_relaxed);
			stats->double_frees += cache->double_frees.load(std::memory_order_relaxed);
		}
	}
}
