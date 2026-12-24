// RPCS3-PS5 (m61): "Fast Clock", clock_gettime(CLOCK_MONOTONIC) answered from the TSC instead of a kernel call.
//
// Every clock_gettime is a kernel call on the PS5. Mihawk measured 20 us a call with kstuff active and 0.73 us with it paused
// (PS5_Vulkan jobs/r33), and the port's own probes timed a vkGetQueryPoolResults at 2 us on the owner's console. The monotonic clock is read
// far more often than it looks: RADV reads it once in every vkGetQueryPoolResults even when it does not wait (radv_query.c; RPCS3 asks
// for one ZCULL query at a time, 12,700 a second in GTA IV), in every fence poll that finds the GPU not done, and in every turn of its
// 1.5 ms wait spin; libc++'s steady_clock reads it for every std::chrono deadline RPCS3 computes. The title link wraps clock_gettime
// (tools/ps5/link-title.sh, --wrap=clock_gettime): with ps5.yml's PS5 "Fast Clock: true" CLOCK_MONOTONIC is computed from the TSC
// (invariant, the same on every CPU) against an anchor taken from the kernel's clock, about as cheap as reading the TSC; every other clock,
// and CLOCK_MONOTONIC with it off, goes to the kernel as before. A test mode can switch it while a game runs ("Set: PS5: Fast Clock: ...").
//
// The anchor: the kernel's clock read between two TSC reads (the closest of 16 tries), and the TSC's rate from sceKernelGetTscFrequency.
// check() (every 10 s from the loop that serves the game) compares the two clocks again: when the kernel's runs ahead by more than 20 us
// the anchor moves forward to it (never back, so the clock stays monotonic) and the rate is corrected by what was measured.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>

#include <time.h>

namespace ps5::fastclock
{
	// On or off (the first time on: the anchor is taken). Any thread, any time.
	void set(bool on);
	bool on();

	// The kernel's clock_gettime, whatever "Fast Clock" says (for probes and comparisons).
	int kernel_clock_gettime(clockid_t id, timespec* ts);

	// The fast clock's CLOCK_MONOTONIC in ns (takes the anchor if there is none yet).
	std::uint64_t now_ns();

	// Compares the fast clock with the kernel's and moves the anchor forward when the kernel's is ahead by more than 20 us. Returns
	// what it found ("" when the clock is off), for the log.
	std::string check();

	// boot.txt "fastclock-test": the fast clock against the kernel's (largest difference), steps back over two threads, and what a
	// read costs each way.
	struct test_result
	{
		bool ok = false;
		std::string text;
	};

	test_result selftest();
}
