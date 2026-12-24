// RPCS3-PS5: emulated TLS, in place of compiler-rt's __emutls_get_address.
//
// The title has no TLS segment: every thread_local lives in emulated TLS. Each thread gets its own copy of a
// variable, allocated on the thread's first use and found through a pthread key; the compiler emits a control object
// per variable (__emutls_v.<name>) and calls __emutls_get_address(&control) for every access. Same ABI as
// compiler-rt's and libgcc's implementations.
//
// Why not compiler-rt's: it frees a thread's copies in the first round of pthread key destructors. A thread_local
// with a destructor (a std::string, a std::unordered_map) is destroyed through __cxa_thread_atexit (the payload SDK
// platform layer's then; the title runtime's since 2026-12-04, platform/runtime/libc/ps5rt_misc.cpp), whose list is
// run by a pthread key destructor too. libkernel runs key destructors
// in the order the keys were created, and the emulated-TLS key comes first (the first thread_local is used during
// static initialisation). So those destructors ran on freed memory: heap corruption at every thread exit. On the
// console, milestone 2's first run (2026-09-29) read 0x33 in ~unordered_map of ErrorCodes.cpp's g_tls_error_stats,
// then a PPU thread's exit aborted in dlmalloc (docs/console-runs/2026-09-29-m2/).
//
// Here a thread's copies are freed in the last round (PTHREAD_DESTRUCTOR_ITERATIONS): the key's destructor puts
// them back for the rounds before, so every other destructor, those of thread_locals included, still finds them.
// tools/ps5/tests/emutls/ checks both behaviours on Linux.
//
// The title link binds __emutls_get_address to rpcs3_ps5___emutls_get_address (tools/ps5/link-title.sh), so
// compiler-rt's is never linked.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include <pthread.h>

#include <climits> // PTHREAD_DESTRUCTOR_ITERATIONS on glibc (the host test); the console's pthread.h has it
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

extern "C"
{
	// The compiler's control object for one thread_local (layout fixed by the ABI).
	struct rpcs3_ps5_emutls_control
	{
		std::size_t size;
		std::size_t align;

		union
		{
			std::uintptr_t index; // 1 + the variable's slot in each thread's array; 0 until first used
			void* address;
		} object;

		const void* value; // initial contents, or null for zeros
	};

	void* rpcs3_ps5___emutls_get_address(rpcs3_ps5_emutls_control* control);
}

namespace
{
	// One thread's copies.
	struct thread_copies
	{
		std::uintptr_t rounds_left; // key destructor rounds that put the copies back instead of freeing them
		std::uintptr_t size;        // entries in slots
		void** slots;               // slot i: the copy of the variable with index i + 1, or null
	};

	// Freed in the last round of key destructors.
	static_assert(PTHREAD_DESTRUCTOR_ITERATIONS >= 1);
	constexpr std::uintptr_t c_rounds_kept = PTHREAD_DESTRUCTOR_ITERATIONS - 1;

	pthread_key_t s_key;
	pthread_once_t s_key_once = PTHREAD_ONCE_INIT;
	pthread_mutex_t s_index_mutex = PTHREAD_MUTEX_INITIALIZER;
	std::uintptr_t s_indices = 0; // indices given out

	[[noreturn]] void fail()
	{
		// Nothing can be reported from here: a thread_local may be what failed.
		std::abort();
	}

	void free_copy(void* copy)
	{
		// The block malloc returned is stored just below the copy (allocate_copy).
		std::free(static_cast<void**>(copy)[-1]);
	}

	void key_destructor(void* value)
	{
		thread_copies* const copies = static_cast<thread_copies*>(value);

		if (copies->rounds_left > 0)
		{
			// Not yet: other keys' destructors (C++ thread_local destructors among them) may still use the copies.
			copies->rounds_left--;
			pthread_setspecific(s_key, copies);
			return;
		}

		for (std::uintptr_t i = 0; i < copies->size; i++)
		{
			if (copies->slots[i])
			{
				free_copy(copies->slots[i]);
			}
		}

		std::free(copies->slots);
		std::free(copies);
	}

	void create_key()
	{
		if (pthread_key_create(&s_key, key_destructor) != 0)
		{
			fail();
		}
	}

	std::uintptr_t index_of(rpcs3_ps5_emutls_control* control)
	{
		std::uintptr_t index = __atomic_load_n(&control->object.index, __ATOMIC_ACQUIRE);

		if (index == 0)
		{
			pthread_once(&s_key_once, create_key);
			pthread_mutex_lock(&s_index_mutex);
			index = control->object.index;

			if (index == 0)
			{
				index = ++s_indices;
				__atomic_store_n(&control->object.index, index, __ATOMIC_RELEASE);
			}

			pthread_mutex_unlock(&s_index_mutex);
		}

		return index;
	}

	void* allocate_copy(const rpcs3_ps5_emutls_control* control)
	{
		const std::size_t align = control->align > sizeof(void*) ? control->align : sizeof(void*);

		if ((align & (align - 1)) != 0 || control->size > SIZE_MAX - align - sizeof(void*))
		{
			fail();
		}

		void* const block = std::malloc(control->size + align + sizeof(void*));

		if (!block)
		{
			fail();
		}

		const std::uintptr_t at = (reinterpret_cast<std::uintptr_t>(block) + sizeof(void*) + align - 1) & ~(align - 1);
		void* const copy = reinterpret_cast<void*>(at);
		static_cast<void**>(copy)[-1] = block;

		if (control->value)
		{
			std::memcpy(copy, control->value, control->size);
		}
		else
		{
			std::memset(copy, 0, control->size);
		}

		return copy;
	}

	thread_copies* copies_with_slot(std::uintptr_t index)
	{
		thread_copies* copies = static_cast<thread_copies*>(pthread_getspecific(s_key));

		if (copies && index <= copies->size)
		{
			return copies;
		}

		if (!copies)
		{
			copies = static_cast<thread_copies*>(std::calloc(1, sizeof(thread_copies)));

			if (!copies)
			{
				fail();
			}

			copies->rounds_left = c_rounds_kept;
		}

		// Room for every index given out so far, and some.
		std::uintptr_t size = copies->size ? copies->size : 16;

		while (size < index)
		{
			size *= 2;
		}

		void** const slots = static_cast<void**>(std::calloc(size, sizeof(void*)));

		if (!slots)
		{
			fail();
		}

		if (copies->slots)
		{
			std::memcpy(slots, copies->slots, copies->size * sizeof(void*));
			std::free(copies->slots);
		}

		copies->slots = slots;
		copies->size = size;

		if (pthread_setspecific(s_key, copies) != 0)
		{
			fail();
		}

		return copies;
	}
}

extern "C" void* rpcs3_ps5___emutls_get_address(rpcs3_ps5_emutls_control* control)
{
	const std::uintptr_t index = index_of(control);
	thread_copies* const copies = copies_with_slot(index);
	void*& slot = copies->slots[index - 1];

	if (!slot)
	{
		slot = allocate_copy(control);
	}

	return slot;
}
