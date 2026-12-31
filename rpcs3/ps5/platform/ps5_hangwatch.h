// RPCS3-PS5 (m73c): the hang watch. Some runs stop showing frames while the game's sound goes on (inFamous, about one run in six from
// its savestate, 10-25 s in; 2026-10-06 also 5.5 minutes into a game with frame generation on): the picture, the frontend's loop and
// RPCS3's own heartbeats stop, the audio threads do not. Nothing in the log said where the threads were, and the console gives a payload
// no list of a title's threads (sysctl kern.proc.pid with KERN_PROC_INC_THREAD answers ENOENT, as it does to the title itself).
//
// So the program looks at itself: a thread of its own checks every second whether the running game has flipped a frame, and when it has
// not for "Hang Watch Seconds" (ps5.yml, PS5 section; 8 by default, 0 off), or has run a minute without its first frame and without
// anything being compiled, it writes to the log, once per stall ([HANG] lines):
//   1. every thread of the program's list (ps5/threading/ps5_thread.h) gets SIGUSR2; the handler, on the thread itself, records the code
//      address it was stopped at and the first return addresses into the title's code above its stack pointer (who called the library
//      or system function it is in). A thread that does not answer within half a second is inside the kernel and cannot take a
//      signal (blocked on a lock or in an uninterruptible wait), or gets no CPU to run the handler on (m73g: held to a CPU another
//      thread spins on, inFamous's RADT5 on 2026-10-07; the CPU times of step 2 tell which).
//   2. then each thread's CPU time over a second (a spinning thread uses ~1000 ms, a stuck one 0). Kernel calls: done after 1., in
//      case they hang too.
//   3. what the game's own threads wait for (ps5_guest_state.h).
// tools/ps5/symbolize-crash.py names the addresses with the unstripped ELF of the same build (the title's code is at fixed addresses).
//
// No allocation and no lock but the thread list's on the way to the log lines: the hang may hold the allocator's.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <functional>

namespace ps5::hangwatch
{
	// Starts the watch (once; `seconds` 0: nothing). `frames` gives the frames the game has flipped so far (0 before the first), `running`
	// whether a game runs now (not paused, stopped or loading); both are called from the watch's thread once a second.
	// `test_seconds` (ps5.yml "Hang Watch Test Seconds", 0 off): one snapshot that long after the first frame anyway, to see what the
	// threads look like when nothing is wrong.
	void start(unsigned seconds, std::function<std::uint64_t()> frames, std::function<bool()> running, unsigned test_seconds = 0);

	// The snapshot now (also a stall's): the [HANG] lines, headed by `why`.
	void snapshot(const char* why);

	// RPCS3-PS5 (AI-assisted): how far RPCS3 is with compiling code for the game: 0 when it compiles nothing, else a number that grows with
	// every file and module it finishes. While it grows, a game without new frames gets no snapshot, only a line, and another one when the game
	// goes on. Such seconds are no part of the minute after which a game without a first frame gets a snapshot either. Called from the watch's
	// thread once a second. Set it before start(); may be empty.
	void set_compile_progress(std::function<std::uint64_t()> progress);

	// RPCS3-PS5 (AI-assisted): how many of the game's threads are ready to run but get no turn, for that line (negative: not known now). It must
	// not wait for a lock. Set it before start(); may be empty.
	void set_held_up(std::function<int()> count);

	// PS5SX3 TB19.2: called from the watch's thread once a second while a running game flips no frame (`frames` flipped so far, `still`
	// seconds without a new one), after that second's snapshot if there was one. Set it before start(); may be empty.
	void set_stall_hook(std::function<void(std::uint64_t frames, unsigned still)> hook);

	// RPCS3-PS5 (AI-assisted): what a snapshot ends with (ps5_guest_state.h: what the game's own threads wait for): called with the function
	// that writes a line to logs/hang.log. Set it before start(); null: nothing.
	void set_guest_lines(void (*write)(void (*line)(const char* text)));
}
