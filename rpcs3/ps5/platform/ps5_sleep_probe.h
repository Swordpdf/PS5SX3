// RPCS3-PS5: how precisely the console sleeps for a short time (boot.txt "sleep-probe").
//
// RPCS3 sleeps for short times all the time: the lv2 kernel's sys_timer_usleep and timed waits (lv2_obj::wait_timeout), the cellAudio
// thread's 5.3 ms period (thread_ctrl::wait_for), RSX's vblank (thread_ctrl::wait_for_accurate). On Linux it trusts the host's timers
// down to 10 us; everywhere else it assumes Windows's 500 us scheduler quantum and spins (MWAITX or a yield loop) through anything
// shorter. The console is neither: its kernel is FreeBSD's. In GTA IV the game's 35,000 short sleeps a second spin about four cores
// (m7 and m9: sys_timer_usleep "4.16 threads' worth of time" of a process using 8 to 9 cores), and the cellAudio thread's waits decide
// whether its sound arrives in time (m9: gaps in gameplay). This measures, for each way a thread can sleep on the console, how long a
// sleep of 20 us to 5 ms really takes, first with the CPUs idle and then with most of them busy, and logs what the kernel says about
// its clock (hz, the event timer, the scheduler), so that the precise way can replace the spinning.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::timing
{
	struct probe_result
	{
		bool ok = false;
		std::string text;
	};

	// Logs one line per way of sleeping ("[SLEEP] nanosleep: 20 us 31/45/120, 50 us ..." : the median, the 90th percentile and the
	// longest of what a sleep of that length took, in us), a line about the kernel's clock and one about RPCS3's spinning. `rounds`
	// sleeps of each length (5 to 200; the lengths of 1 ms and more get half as many). Runs in a thread of RPCS3's kind
	// (thread_ctrl::wait_for needs one). Takes a few seconds, longer when a way of sleeping is coarse. ok is false only when no way of
	// sleeping worked at all.
	probe_result sleep_probe(unsigned rounds);

	// m29, boot.txt "wake-probe [rounds]": how long one thread takes to wake another on the console. Two threads hand a token back and
	// forth `rounds` times (100 to 20000) in each of three ways: RPCS3's atomic wait (atomic_t::wait / notify_one: what thread_ctrl, the lv2
	// syncs and the SPUs' waits use), a std::condition_variable, and a spin on an atomic (the cache line's own cost), with the two threads
	// on two cores and on the two hardware threads of one core. Logs the median, 90th percentile and longest hand-off in us ("[WAKE] ...").
	probe_result wake_probe(unsigned rounds);
}
