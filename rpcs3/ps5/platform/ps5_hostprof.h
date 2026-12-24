// RPCS3-PS5: a sampling profiler of the host code a few chosen threads run (m31).
//
// The profiler of ps5_sampler.cpp says what the game's threads do (syscalls, waits, the guest's code addresses) and the SPU profile
// (ps5_spu_prof.cpp) which SPU programs run; neither says where the console's CPU time goes inside RPCS3 itself: in the code the
// recompilers made (the SPU's and the PPU's programs), in RPCS3's runtime (DMA, reservations, channels, the dispatcher, lv2), in the
// console's libraries (memcpy, the pthread calls, emulated TLS), or in the kernel's entry points. This one does.
//
// How: for each thread asked for (ps5.yml "Host Profile Threads", texts of thread names, at most four), a sampler thread of its own
// runs on the same CPUs at the console's highest priority (256) and, every "Host Profile Period Us" (1000), sends the thread SIGPROF
// when the thread's CPU clock says it ran for at least a quarter of that time. The wake-up of the sampler preempts the thread on their
// CPU, so the signal arrives at once, and the handler, on the thread itself, records the code address it was interrupted at, and the
// first return addresses into the title's code found on its stack (the caller in RPCS3 of a library function, or of the code the
// recompilers made). A thread allowed on several CPUs (main_thread on the SPUs' siblings) may be running on another CPU than its
// sampler: then the signal waits for its next kernel entry; each sample keeps the delay, so such late samples can be told apart.
//
// The samples go to a file (<root>/logs/hostprof-<title ID>-<n>.bin: tools/ps5/hostprof.py names them with the unstripped ELF of the
// same build) and a summary to the log: per thread, the samples in the title's code, in the console's libraries, and elsewhere (the
// recompilers' code).
//
// boot.txt "hostprof-test" checks it: a thread spinning in one function, pinned to one CPU, and a sleeping thread are profiled for a
// second.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

namespace ps5::hostprof
{
	struct options
	{
		std::vector<std::string> threads; // texts of thread names: the oldest listed thread whose name holds each (at most 4)
		u32 seconds = 30;                 // how long
		u32 period_us = 1000;             // between two samples of a thread (the console's sleeps add about 100 us)
		u32 code_functions = 48;          // AI-assisted (2026-11-04): "Host Profile Code Functions": how many of the hottest functions' code goes in
		u32 code_mb = 8;                  //   the file, and "Host Profile Code MB": at most this much of it
		u32 stall_us = 0;                 // AI-assisted (2026-11-04): "Host Profile Stall Us" (diagnostic, at most 900): a busy wait that long in
		                                  //   each sample's signal handler, so the thread loses a known share of its running time
	};

	// "PrimaryCellSpursKernel3, main_thread": the texts between the commas, trimmed.
	std::vector<std::string> parse_threads(const std::string& text);

	// Starts sampling now, one sampler per thread found; after `seconds` the samples go to `path` and a summary to the log ([HOSTPROF]).
	// False (and the log says why) when a profile is running or none of the threads is in the program's list.
	bool start(const options& opts, const std::string& path);

	// Whether a profile is running.
	bool running();

	// Ends a running profile now (the samples so far go to its file and the summary to the log), and waits for that.
	void stop();

	// What the last profile found, per thread (for the self-test).
	struct thread_summary
	{
		std::string name;
		u64 samples = 0;   // signals that came back
		u64 sent = 0;      // signals sent
		u64 idle = 0;      // periods skipped: the thread did not run for a quarter of the period
		u64 late = 0;      // samples whose signal took more than 200 us to arrive
		u64 in_title = 0;  // samples in the title's code
		u64 in_libs = 0;   // ... in the console's libraries
		u64 elsewhere = 0; // ... anywhere else (the recompilers' code)
		u64 in_range = 0;  // ... in [range_start, range_end) of the last summary call (the self-test's spinning function)
	};

	std::vector<thread_summary> last_summary(u64 range_start = 0, u64 range_end = 0);

	struct test_result
	{
		bool ok = false;
		std::string text;
	};

	// boot.txt "hostprof-test": a thread spinning in one function on one CPU and a thread that sleeps are profiled for a second; the
	// spinner's samples must be in its function, the sleeper must have next to none, and the file must be written to `path`.
	test_result selftest(const std::string& path);
}
