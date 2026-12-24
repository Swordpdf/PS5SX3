// RPCS3-PS5 (m59): what the console's environment costs, measured from inside the title (boot.txt "env-probe [rounds]", or ps5.yml
// "Env Probe: true" once at start). Mihawk measured kernel calls at about 20 us each with kstuff active and 0.73 us with it paused
// (PS5_Vulkan jobs/r33); RPCS3 makes kernel calls in its frame loop (clock reads in the driver's query and fence paths, futex-emulation
// waits, protection changes for the texture cache, usleeps), so their price decides how much of a frame they take. This puts numbers on:
//
//   a TSC read, clock_gettime (the kernel's monotonic clock, the fast clock's beside it (m61), the thread's CPU clock), getpid, sched_yield,
//   nanosleep(0), an uncontended mutex,
//   mprotect of one 16 KiB page (the texture cache's unit), a cache line bounced between two threads (one core's two threads, two cores of
//   one CCX, two CCXs), and a 16 MiB memcpy (bandwidth beyond the 4 MB L3).
//
// Each line: the median, the 90th percentile and the longest of `rounds` timed calls (in ns), or the rate for the copy. Takes about a second.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>

namespace ps5::envprobe
{
	struct result
	{
		bool ok = false;
		std::vector<std::string> lines; // one a measurement, for the log
		std::string summary;            // one line, for the boot summary
	};

	result run(unsigned rounds);
}
