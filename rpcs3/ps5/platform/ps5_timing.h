// RPCS3-PS5: precise short sleeps in place of RPCS3's spinning (ps5.yml "Sleep Way", "Precise Usleep", "Precise Audio Waits").
//
// Outside Linux, RPCS3 assumes the host's timers are no finer than Windows's 500 us scheduler quantum: lv2_obj::wait_timeout, the
// wait behind the game's sys_timer_usleep and every timed lv2 wait, hands the part of a sleep above a multiple of 500 us to a timed
// wait in the atomic wait engine (a condition variable up to TB15.2, _umtx_op since TB15.3) and spins through the rest with MWAITX or a
// yield loop; a usleep under 500 us is spun through whole. GTA IV sleeps 35,000 times a second, about 100 us each: about four of the
// eight or nine cores its process uses on the console are that spinning (m7, m9). The cellAudio thread paces its 5.3 ms periods with
// thread_ctrl::wait_for, the same condition-variable wait.
//
// With a precise way to sleep (the console's nanosleep, its sceKernelUsleep or an event queue's high-resolution timer: boot.txt
// "sleep-probe" measures them, and "Sleep Way: Auto" picks the best at start), "Precise Usleep" sleeps a game's usleep with it
// instead (in slices of at most 1 ms, looking at the thread's state between them, so that a pause or a stop is not held up) and the
// remainder of every other timed lv2 wait too (the part RPCS3 spins through, which nothing wakes early either); "Precise Audio Waits"
// has the cellAudio thread sleep its waits with it. Both are off unless ps5.yml turns them on, and a "Step" can turn them on or off
// while a game runs.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

namespace ps5::timing
{
	enum class sleep_way : u32
	{
		spin,          // none: RPCS3's own behaviour
		nanosleep,     // nanosleep()
		kernel_usleep, // sceKernelUsleep()
		hr_timer,      // a one-shot high-resolution timer on an event queue of the thread's own (sceKernelAddHRTimerEvent)
	};

	const char* way_name(sleep_way way);

	// "Auto", "Spin", "Nanosleep", "Kernel Usleep", "HR Timer" (any case). False for another name.
	bool parse_way(const std::string& text, sleep_way& way, bool& automatic);

	// Measures the three precise ways briefly (about 0.1 s) and returns the one whose sleeps of 100 us and 1 ms come closest to the time
	// asked, or spin when none comes within 250 us of 100 us. Logs what it measured.
	sleep_way calibrate();

	void set_way(sleep_way way);
	sleep_way way();

	void set_precise_usleep(bool on);
	bool precise_usleep();

	void set_precise_audio_waits(bool on);
	bool precise_audio_waits();

	// Sleeps for about `usec` microseconds with the chosen way (spin: RPCS3's own thread_ctrl::wait_for).
	void sleep(u64 usec);

	// What the RSX thread does while its FIFO is empty (ps5.yml "RSX Idle" in a step's or a test mode's PS5 map). Upstream it yields
	// to the scheduler on every pass: a system call each time, a whole core of kernel entries beside whatever runs on its sibling
	// hardware thread (m13 to m18: "rsx::thread" 1.00 core for about 14 ms of work in a 50 ms frame).
	//   Yield: as upstream.
	//   Pause: a short burst of PAUSE instructions instead of the system call (no latency added; the sibling gets the core's units).
	//   Sleep: Pause for the first "RSX Idle Sleep After Us" (default 500) of an idle stretch, then sleeps of "RSX Idle Sleep Us"
	//          (default 100) with the chosen sleep way (the HR timer's floor is about 114 us).
	enum class rsx_idle : u32
	{
		yield,
		pause,
		sleep,
	};

	const char* rsx_idle_name(rsx_idle mode);
	bool parse_rsx_idle(const std::string& text, rsx_idle& mode); // "Yield", "Pause", "Sleep" (any case)
	void set_rsx_idle(rsx_idle mode, u32 sleep_after_us, u32 sleep_us);
	std::string rsx_idle_text(); // "Sleep after 500 us, 100 us"

	// The clock of the core the calling thread runs on, measured (m22): a chain of dependent adds runs one add a cycle on Zen 2, so the
	// adds done over a stretch of the TSC's time give the core's cycles per second. Best of `runs` runs of `adds` adds (about 0.3 ms
	// each at 3.5 GHz): a run the scheduler cut into counts fewer, hence the best. The PS5 Pro runs its CPU at 3.5 GHz, or 3.85 GHz in
	// the "High CPU Frequency Mode" a title may ask for; the system's own log line in BIG_APP mode says 3200 for every core.
	double probe_core_mhz(u32 runs = 9, u32 adds = 1u << 20);

	// The probe on each of the CPUs the program may use (0 to `cpus` - 1, one after another with the calling thread pinned to it, its
	// affinity put back after): "CPU 0 3490, CPU 1 3488, ..." (MHz).
	std::string probe_cpus_text(u32 cpus);

	// m70: ps5.yml "Usleep Rules": a game's sys_timer_usleep from one place, asking for one time, sleeps another. A rule is a line
	// "<title ID> <return address> <microseconds asked, 0 for any> <microseconds slept, 0 for a yield>", e.g. "BLUS30377 0x0033864c 1000
	// 100": MW2's main thread polls `while (!check()) Sys_Sleep(1)` at 0x00338648 (the wrapper multiplies by 1000), 720 times a second
	// at 45 fps, and wakes on average half a sleep after the condition came true. The return address is the LR of the syscall (the one
	// the profiler's "usleep from" lines print). Only the running game's rules hold (set_usleep_title); at most 16.
	struct usleep_rule
	{
		std::string title;
		u32 lr = 0;
		u64 asked = 0; // 0: any
		u64 to = 0;    // 0: a yield
	};

	// Parses one rule; false (and why) when it is not one.
	bool parse_usleep_rule(const std::string& text, usleep_rule& out, std::string& error);

	// The rules (all titles); the title whose rules hold (empty: none). Both may change while a game runs (a step or a test mode).
	void set_usleep_rules(const std::vector<usleep_rule>& rules);
	void set_usleep_title(const std::string& title);
	std::string usleep_rules_text(); // "BLUS30377 0x0033864c 1000 -> 100 us (4210 times)", the running title's

	// The hook (rpcs3/Emu/Cell/lv2/sys_timer.cpp): the time to sleep instead of `usec` for a call returning to `lr`.
	u64 apply_usleep_rules(u32 lr, u64 usec);

	// boot.txt "usleep-rules-test": the parser's refusals, matching by title, return address and time asked, and the counts; leaves the
	// rules as it found them. False and why when a check fails.
	bool usleep_rules_selftest(std::string& text);

	// m69: the CPU's power state as the kernel tells it, read the way libkernel reads it (firmware 11.40): "kern.cpumode 2,
	// kern.cpumode_game 1, CPU temperature 61". The probe above measures a core's clock with a chain of adds, which a busy SMT sibling
	// slows; this says which mode the system put the title in (PS5SX2 measures 3.84 GHz, RPCS3 3.4 to 3.75 under load) and how warm the
	// CPU is. Read-only: two sysctls and an ioctl on /dev/sbi.
	std::string power_text();
}

// The hooks RPCS3's own files call (rpcs3/Emu/Cell/lv2/lv2.cpp, rpcs3/Emu/Cell/Modules/cellAudio.cpp).
bool ps5_precise_usleep();
bool ps5_precise_audio_waits();
void ps5_precise_sleep(u64 usec);

// rpcs3/Emu/RSX/RSXFIFO.cpp, once a pass of the RSX thread's loop finds its FIFO still empty; idle_us: how long it has been empty.
void ps5_rsx_idle(u64 idle_us);

// m70: rpcs3/Emu/Cell/lv2/sys_timer.cpp, every sys_timer_usleep: "Usleep Rules" (ps5::timing::apply_usleep_rules).
u64 ps5_usleep_rule(u32 lr, u64 usec);
