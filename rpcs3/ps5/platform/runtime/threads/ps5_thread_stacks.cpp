// PS5SX3 title runtime: every thread's stack in direct memory (the linker's --wrap=pthread_create, pthread_join and pthread_detach).
//
// Why. A thread the console's libkernel makes gets its stack from flexible memory, of which a title has a few hundred MiB (448 MiB, about
// 270 free once the title runs) shared with libc's heap. RPCS3, LLVM, the GPU driver and FFmpeg make a hundred threads and more; their
// stacks come from direct memory instead, the console's large pool.
//
// How. pthread_create gives the new thread a stack of its own: a reserved range of virtual addresses (the kernel picks where), its lowest
// 64 KiB left reserved and unmapped as a guard (an overflow faults there instead of writing over other memory), the rest direct memory
// mapped read-write. The size is what the attributes ask for (64 KiB at least, a multiple of 64 KiB); a thread made without a size gets
// c_default_stack. The caller's other attributes (scheduling, scope) are copied onto attributes of our own; a stack the caller gives is
// left alone, and so is a thread when no stack can be had (the console's default then, counted).
//
// A stack is given back only after its thread has ended completely. A joinable thread's stack goes back in pthread_join, once the real
// join has returned. A thread is never really detached: pthread_detach (or the detached attribute) marks it, and when it ends (a key
// destructor sees it go) a reaper thread of our own joins it and gives its stack back. So the stack outlives every last use the thread's
// exit makes of it.
//
// A fixed table of plain data behind a statically initialised lock: nothing here allocates.
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include "ps5_thread_stacks.h"

#include <pthread.h>
#include <sched.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>

extern "C"
{
	int __real_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg);
	int __real_pthread_join(pthread_t thread, void** value);
	int __real_pthread_detach(pthread_t thread);

	// The console's kernel library (libkernel); a host test supplies its own.
	int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment, int memory_type, int64_t* physical_start);
	int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
	int32_t sceKernelMapDirectMemory(void** address, size_t length, int protection, int flags, int64_t direct_start, size_t alignment);
	int64_t sceKernelGetDirectMemorySize(void);
	int32_t sceKernelReserveVirtualRange(void** address, size_t length, int flags, size_t alignment);
	int32_t sceKernelMunmap(void* address, size_t length);
}

namespace
{
	constexpr size_t c_unit = 0x10000;                 // the direct-memory unit, and the guard
	constexpr size_t c_min_stack = 0x10000;
	constexpr size_t c_default_stack = size_t{2} << 20;
	constexpr size_t c_max_stack = size_t{256} << 20;
	constexpr int c_prot_read_write = 0x01 | 0x02;
	constexpr int c_map_fixed = 0x10;
	constexpr int c_direct_cpu = 12;
	constexpr unsigned c_slots = 4096;

	enum class slot_state : unsigned char
	{
		free,
		made,     // the stack is mapped, the thread is being made or runs
		reaping,  // the reaper is joining it
	};

	struct slot
	{
		slot_state state;
		bool have_thread; // `thread` is set (by the maker after the real create, or by the thread itself, whichever is first)
		bool detached;    // pthread_detach was called, or the thread was made detached: the reaper joins it
		bool ended;       // the thread's key destructor ran: it is ending
		unsigned use;     // counts the slot's uses (claim): the maker checks it before it writes to the slot after the real create
		pthread_t thread;
		void* (*start)(void*);
		void* arg;
		uintptr_t region; // the reservation: guard, then stack
		size_t region_bytes;
		int64_t phys;
	};

	pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t g_reap = PTHREAD_COND_INITIALIZER;
	slot g_slots[c_slots];
	bool g_reaper_running = false;

	pthread_once_t g_once = PTHREAD_ONCE_INIT;
	pthread_key_t g_key;
	bool g_key_ok = false;
	size_t g_libkernel_default = 0; // the stack size of a fresh attributes object

	std::atomic<void (*)(pthread_t)> g_made_hook{nullptr};

	std::atomic<unsigned> g_live{0}, g_peak{0};
	std::atomic<uint64_t> g_live_bytes{0}, g_peak_bytes{0}, g_made{0}, g_fallbacks{0}, g_reaped{0}, g_kernel_errors{0};

	struct lock
	{
		lock() { pthread_mutex_lock(&g_mutex); }
		~lock() { pthread_mutex_unlock(&g_mutex); }
		lock(const lock&) = delete;
		lock& operator=(const lock&) = delete;
	};

	template <typename T>
	void raise_peak(std::atomic<T>& peak, T now)
	{
		T seen = peak.load(std::memory_order_relaxed);

		while (now > seen && !peak.compare_exchange_weak(seen, now, std::memory_order_relaxed))
		{
		}
	}

	void thread_ending(void* value);

	void init_once()
	{
		g_key_ok = pthread_key_create(&g_key, thread_ending) == 0;
		pthread_attr_t fresh;

		if (pthread_attr_init(&fresh) == 0)
		{
			pthread_attr_getstacksize(&fresh, &g_libkernel_default);
			pthread_attr_destroy(&fresh);
		}
	}

	// ---- stacks -------------------------------------------------------------------------------------------------------------------

	bool map_stack(slot& s, size_t stack_bytes)
	{
		const size_t region_bytes = stack_bytes + c_unit;
		void* region = nullptr;

		if (sceKernelReserveVirtualRange(&region, region_bytes, 0, c_unit) != 0 || !region)
		{
			return false;
		}

		int64_t phys = -1;

		if (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), stack_bytes, c_unit, c_direct_cpu, &phys) != 0)
		{
			sceKernelMunmap(region, region_bytes);
			return false;
		}

		void* const want = static_cast<char*>(region) + c_unit;
		void* at = want;

		if (sceKernelMapDirectMemory(&at, stack_bytes, c_prot_read_write, c_map_fixed, phys, c_unit) != 0 || at != want)
		{
			sceKernelMunmap(region, region_bytes);
			sceKernelReleaseDirectMemory(phys, stack_bytes);
			return false;
		}

		s.region = reinterpret_cast<uintptr_t>(region);
		s.region_bytes = region_bytes;
		s.phys = phys;
		const unsigned live = g_live.fetch_add(1, std::memory_order_relaxed) + 1;
		const uint64_t bytes = g_live_bytes.fetch_add(stack_bytes, std::memory_order_relaxed) + stack_bytes;
		raise_peak(g_peak, live);
		raise_peak(g_peak_bytes, bytes);
		g_made.fetch_add(1, std::memory_order_relaxed);
		return true;
	}

	void unmap_stack(const slot& s)
	{
		const size_t stack_bytes = s.region_bytes - c_unit;

		if (sceKernelMunmap(reinterpret_cast<void*>(s.region), s.region_bytes) != 0)
		{
			g_kernel_errors.fetch_add(1, std::memory_order_relaxed);
			return; // still mapped: its direct memory stays with it
		}

		if (sceKernelReleaseDirectMemory(s.phys, stack_bytes) != 0)
		{
			g_kernel_errors.fetch_add(1, std::memory_order_relaxed);
		}

		g_live.fetch_sub(1, std::memory_order_relaxed);
		g_live_bytes.fetch_sub(stack_bytes, std::memory_order_relaxed);
	}

	// ---- the table (under the lock) -----------------------------------------------------------------------------------------------

	slot* claim()
	{
		for (slot& s : g_slots)
		{
			if (s.state == slot_state::free)
			{
				const unsigned use = s.use + 1;
				s = {};
				s.use = use;
				s.state = slot_state::made;
				return &s;
			}
		}

		return nullptr;
	}

	slot* find(pthread_t thread)
	{
		for (slot& s : g_slots)
		{
			if (s.state == slot_state::made && s.have_thread && pthread_equal(s.thread, thread))
			{
				return &s;
			}
		}

		return nullptr;
	}

	// ---- the thread's side --------------------------------------------------------------------------------------------------------

	void* trampoline(void* value)
	{
		slot* const s = static_cast<slot*>(value);
		void* (*start)(void*);
		void* arg;

		{
			lock guard;
			s->thread = pthread_self();
			s->have_thread = true;
			start = s->start;
			arg = s->arg;
		}

		if (g_key_ok)
		{
			pthread_setspecific(g_key, s);
		}

		return start(arg);
	}

	// The thread is ending (after its start function returned or it called pthread_exit): a detached one is the reaper's from here.
	void thread_ending(void* value)
	{
		slot* const s = static_cast<slot*>(value);
		lock guard;
		s->ended = true;

		if (s->detached)
		{
			pthread_cond_signal(&g_reap);
		}
	}

	void* reaper(void*)
	{
		for (;;)
		{
			slot* next = nullptr;
			pthread_t thread;

			{
				lock guard;

				while (!next)
				{
					for (slot& s : g_slots)
					{
						if (s.state == slot_state::made && s.detached && s.ended && s.have_thread)
						{
							next = &s;
							break;
						}
					}

					if (!next)
					{
						pthread_cond_wait(&g_reap, &g_mutex);
					}
				}

				next->state = slot_state::reaping;
				thread = next->thread;
			}

			// Returns once the thread has ended completely: its stack is not used any more.
			__real_pthread_join(thread, nullptr);
			unmap_stack(*next);
			g_reaped.fetch_add(1, std::memory_order_relaxed);

			lock guard;
			next->state = slot_state::free;
		}

		return nullptr;
	}

	// Under the lock.
	void start_reaper()
	{
		if (g_reaper_running)
		{
			return;
		}

		pthread_t thread;
		g_reaper_running = __real_pthread_create(&thread, nullptr, reaper, nullptr) == 0;
	}

	bool caller_stack(const pthread_attr_t* attr)
	{
		void* address = nullptr;
#ifdef __GLIBC__
		// (glibc's pthread_attr_getstack reports an address made from the size even when no stack was given)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
		return pthread_attr_getstackaddr(attr, &address) == 0 && address;
#pragma clang diagnostic pop
#else
		size_t size = 0;
		return pthread_attr_getstack(attr, &address, &size) == 0 && address;
#endif
	}

	// The caller's attributes but the stack and the detached state, on a fresh attributes object.
	void copy_attributes(const pthread_attr_t* from, pthread_attr_t* to)
	{
		int value = 0;
		sched_param param{};

		if (pthread_attr_getinheritsched(from, &value) == 0)
			pthread_attr_setinheritsched(to, value);
		if (pthread_attr_getschedpolicy(from, &value) == 0)
			pthread_attr_setschedpolicy(to, value);
		if (pthread_attr_getschedparam(from, &param) == 0)
			pthread_attr_setschedparam(to, &param);
		if (pthread_attr_getscope(from, &value) == 0)
			pthread_attr_setscope(to, value);
	}

	// The real pthread_create, then the hook.
	int create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg)
	{
		const int result = __real_pthread_create(thread, attr, start, arg);

		if (void (*const hook)(pthread_t) = g_made_hook.load(std::memory_order_acquire); hook && result == 0)
		{
			hook(*thread);
		}

		return result;
	}
}

extern "C"
{
	int __wrap_pthread_create(pthread_t* thread, const pthread_attr_t* attr, void* (*start)(void*), void* arg)
	{
		pthread_once(&g_once, init_once);

		if (attr && caller_stack(attr))
		{
			return create(thread, attr, start, arg);
		}

		size_t stack_bytes = c_default_stack;
		int detach_state = PTHREAD_CREATE_JOINABLE;

		if (attr)
		{
			size_t asked = 0;

			if (pthread_attr_getstacksize(attr, &asked) == 0 && asked && asked != g_libkernel_default)
			{
				stack_bytes = asked;
			}

			pthread_attr_getdetachstate(attr, &detach_state);
		}

		stack_bytes = (std::clamp(stack_bytes, c_min_stack, c_max_stack) + c_unit - 1) & ~(c_unit - 1);
		slot* s;
		unsigned use = 0;

		{
			// (the reaper reads `detached` of every slot in use, under the lock)
			lock guard;
			s = claim();

			if (s)
			{
				s->start = start;
				s->arg = arg;
				s->detached = detach_state == PTHREAD_CREATE_DETACHED;
				use = s->use;
			}
		}

		if (!s || !map_stack(*s, stack_bytes))
		{
			if (s)
			{
				lock guard;
				s->state = slot_state::free;
			}

			g_fallbacks.fetch_add(1, std::memory_order_relaxed);
			return create(thread, attr, start, arg);
		}

		pthread_attr_t own;
		int result = pthread_attr_init(&own);

		if (result == 0)
		{
			if (attr)
			{
				copy_attributes(attr, &own);
			}

			pthread_attr_setdetachstate(&own, PTHREAD_CREATE_JOINABLE);
			result = pthread_attr_setstack(&own, reinterpret_cast<void*>(s->region + c_unit), s->region_bytes - c_unit);

			if (result == 0)
			{
				pthread_t made;
				result = create(&made, &own, trampoline, s);

				if (result == 0)
				{
					*thread = made;
					lock guard;

					// The thread may have ended already and been joined or reaped, and the slot freed and claimed again by now (a
					// detached thread that returns at once, or a join by a thread it handed its own ID to): then it is not ours any more.
					if (s->use == use && s->state == slot_state::made)
					{
						s->thread = made;
						s->have_thread = true;

						if (s->detached)
						{
							start_reaper();

							if (s->ended)
							{
								pthread_cond_signal(&g_reap);
							}
						}
					}
				}
			}

			pthread_attr_destroy(&own);
		}

		if (result != 0)
		{
			unmap_stack(*s);
			lock guard;
			s->state = slot_state::free;
		}

		return result;
	}

	int __wrap_pthread_join(pthread_t thread, void** value)
	{
		const int result = __real_pthread_join(thread, value);

		if (result == 0)
		{
			slot* s;

			{
				lock guard;
				s = find(thread);

				if (s)
				{
					s->state = slot_state::reaping;
				}
			}

			if (s)
			{
				unmap_stack(*s);
				lock guard;
				s->state = slot_state::free;
			}
		}

		return result;
	}

	int __wrap_pthread_detach(pthread_t thread)
	{
		{
			lock guard;

			if (slot* const s = find(thread))
			{
				if (s->detached)
				{
					return EINVAL;
				}

				s->detached = true;
				start_reaper();

				if (s->ended)
				{
					pthread_cond_signal(&g_reap);
				}

				return 0;
			}
		}

		return __real_pthread_detach(thread);
	}

	void ps5_thread_stacks_set_made_hook(void (*hook)(pthread_t thread))
	{
		g_made_hook.store(hook, std::memory_order_release);
	}

	void ps5_thread_stacks_get_counts(ps5_thread_stacks_counts* counts)
	{
		counts->live = g_live.load(std::memory_order_relaxed);
		counts->peak = g_peak.load(std::memory_order_relaxed);
		counts->live_bytes = g_live_bytes.load(std::memory_order_relaxed);
		counts->peak_bytes = g_peak_bytes.load(std::memory_order_relaxed);
		counts->made = g_made.load(std::memory_order_relaxed);
		counts->fallbacks = g_fallbacks.load(std::memory_order_relaxed);
		counts->reaped = g_reaped.load(std::memory_order_relaxed);
		counts->kernel_errors = g_kernel_errors.load(std::memory_order_relaxed);
	}
}
