// RPCS3-PS5: the title's entry point.
//
// The console's loader calls _start(process parameters, loader teardown) with nothing else prepared. The
// sequence PS5 homebrew titles use (libc's _init_env, then the static constructors, then main) is kept; before
// it, two things RPCS3 depends on and the console does not give:
//
// - Zeroed static storage. The loader leaves the part of the writable segment past the file image as it found it
//   (PS5_RetroArch measured statics holding a previous owner's data), and RPCS3 has megabytes of zero-initialised
//   tables (guest page flags, reservation stamps, ...).
// - The IEEE floating-point state. A title starts with flush-to-zero and denormals-are-zero set (MXCSR 0x9fe0);
//   RPCS3's host code and the PPU/SPU emulation expect the x86-64 default, 0x1f80. Threads inherit it.
//
// Leaving: returning from main ends in SIGSYS inside libkernel, so ps5_main never returns; it leaves through
// the system service (ps5::platform::exit_title).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/platform/ps5_sce.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/logging/ps5_log.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

using init_fn = void (*)();

extern "C"
{
	// Bounds of .bss, defined by buildfiles/ps5/rpcs3-ps5.ld.
	extern char __rpcs3_ps5_bss_start[];
	extern char __rpcs3_ps5_bss_end[];

	// Bounds of the constructor and destructor arrays, defined by the title linker script (ps5-pie.ld).
	extern init_fn __preinit_array_start[] __attribute__((weak));
	extern init_fn __preinit_array_end[] __attribute__((weak));
	extern init_fn __init_array_start[] __attribute__((weak));
	extern init_fn __init_array_end[] __attribute__((weak));
	extern init_fn __fini_array_start[] __attribute__((weak));
	extern init_fn __fini_array_end[] __attribute__((weak));

	// main(), by its symbol name: a C++ declaration of main may not carry a linkage specification.
	int ps5_title_main(int argc, char** argv) __asm__("main");
}

namespace
{
	// Volatile stores, so that the compiler does not turn this into a library call: none may run before the
	// static storage is clean.
	void clear_bss()
	{
		char* at = __rpcs3_ps5_bss_start;
		char* const end = __rpcs3_ps5_bss_end;

		for (; at < end && reinterpret_cast<std::uintptr_t>(at) % 8; at++)
		{
			*reinterpret_cast<volatile char*>(at) = 0;
		}

		for (; at + 8 <= end; at += 8)
		{
			*reinterpret_cast<volatile std::uint64_t*>(at) = 0;
		}

		for (; at < end; at++)
		{
			*reinterpret_cast<volatile char*>(at) = 0;
		}
	}

	void set_ieee_fp_state()
	{
		const std::uint32_t mxcsr = 0x1f80;
		__asm__ volatile("ldmxcsr %0" : : "m"(mxcsr));
	}

	void run_range(init_fn* first, init_fn* last)
	{
		if (!first || !last)
		{
			return;
		}

		for (; first != last; first++)
		{
			(*first)();
		}
	}

	void run_finalizers()
	{
		if (!__fini_array_start || !__fini_array_end)
		{
			return;
		}

		for (init_fn* at = __fini_array_end; at != __fini_array_start;)
		{
			(*--at)();
		}
	}
}

extern "C" [[noreturn]] __attribute__((visibility("default"))) void _start(void* process_parameters, void (*loader_teardown)())
{
	clear_bss();
	set_ieee_fp_state();

	// The process parameters start with argc; argv follows after 8 bytes.
	const int argc = *static_cast<const int*>(process_parameters);
	char** const argv = reinterpret_cast<char**>(static_cast<char*>(process_parameters) + sizeof(std::uint64_t));

	_init_env(process_parameters);

	if (loader_teardown)
	{
		std::atexit(loader_teardown);
	}

	std::atexit(run_finalizers);

	ps5::log::stage("static initialisation begins");
	run_range(__preinit_array_start, __preinit_array_end);
	run_range(__init_array_start, __init_array_end);
	ps5::log::stage("static initialisation done");

	const int status = ps5_title_main(argc, argv);

	// main does not return (see above); if it ever does, say so and leave the way it would have.
	ps5::log::error("PS5", "main returned %d", status);
	ps5::platform::exit_title(status);
}
