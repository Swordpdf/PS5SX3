// RPCS3-PS5 (m79): the session log. Every game a person plays leaves, without anything to turn on, a record of how it ran: frame rate,
// frame times, dropped frames and stutters, the CPU each kind of thread took, the memory and the GPU memory in use, second by second,
// and how the session ended (the person left, the game ended, a fatal error, a crash, a hang, or nothing at all: the title was closed
// from the PS button, killed, or the power went). The profilers (Profile Seconds, Frame Profile) answer questions one asks on purpose;
// this one is on by default, and is what to look at after "it stuttered in that level" or "it crashed after an hour". Its cost is on the
// frontend's loop, not on the game's threads: about 0.1 to 0.4 ms a second on the host, most of it reading each thread's CPU clock (a
// kernel call each; with kstuff loaded the console's are slower), and every row says what the rows cost so far (row_us).
//
// ps5.yml, PS5 section:
//   Session Log: true             on (the default)
//   Session Log Keep: 30          the sessions kept (the oldest files go first; index.csv keeps a row for every session)
//   Session Log Stutter Ms: 50    a frame at least this long is a stutter (listed one by one in the session's .log, the first 100)
//   Session Log Threads: true     the CPU time of each of the program's threads, by kind (a kernel call per thread a second)
//
// The files, in <root>/logs/sessions/ (tools/ps5/session-report.py fetches and reads them):
//   <UTC date>-<time>_<title ID>.csv   one row a second (written five at a time): state, fps, frames, frame times (average, median, longest), dropped frames
//                                      (longer than one and a half times the second's median and 4 ms more), stutters, the process's CPU
//                                      in cores and by kind of thread (PPU, SPU, RSX, compilers, audio, other, and what the program's
//                                      list of threads does not account for: the driver's and the console's; up to 1.0 the compilers that
//                                      work during a game counted as PPU, SPU and RSX: ps5_sessionlog_rows.h kind_of), the busiest thread,
//                                      direct memory (the program's own allocations: guest memory, the title heap, the GPU driver's),
//                                      flexible memory free, the largest free block of direct memory, RPCS3's GPU memory and the
//                                      allocator's load, and what the row itself cost; TB6, at the end: the renderer's pipelines, its
//                                      descriptor sets' staging arrays (MiB) and descriptor sub-pools, the direct memory of RADV's
//                                      buffers, all of RPCS3's Vulkan memory, and of it the texture cache's and the render
//                                      targets' (MiB; ps5/video/ps5_rsx_memory.h); PS5SX3 TB8, at the end: what reached the console's
//                                      storage in that second (written_kib) and since the session began (written_total_mib), every file
//                                      of the title's together (ps5/filesystem/ps5_fswrites.h), and the system cache in memory and in its
//                                      spill file (syscache_mib, syscache_spill_mib: ps5/filesystem/ps5_memory_cache.h); PS5SX3 TB19:
//                                      rsx_busy, the share of the second the RSX thread was not idle (cpu_rsx is a full core while it
//                                      yields on an empty FIFO or spins on a semaphore; empty when unknown: ps5_sessionlog_rows.h);
//                                      after 1.0, at the end: where the RSX thread's second went, in percent (ps5/video/ps5_rsx_time.h):
//                                      rsx_game (it had nothing to do until the game sent more), rsx_limit (the frame limit),
//                                      rsx_gpu (it waited for the graphics chip), rsx_display (it waited for the screen and not for the
//                                      chip), rsx_drawing (the rest: its own work, and waits for locks), and of its own work apart
//                                      rsx_shaders (new shaders and pipelines), rsx_textures and rsx_vertices (uploads); rsx_offload (it
//                                      waited for the offload thread of Multithreaded RSX), rsx_delay (Driver Wake-Up Delay): these are 100
//                                      together. gpu_others: other threads waited for the graphics chip, the game's or the offload thread (a
//                                      sum over the threads). rsx_framegen: how much of rsx_gpu and rsx_display was a wait for a free picture
//                                      with frame generation's pictures before it; empty when it showed none. All empty when unknown
//   <same>.log                         the session's events with their time: the start (game, build, settings), stutters, seconds
//                                      without a frame and their end, the hang watch's snapshots, fatal errors, a summary every minute
//                                      (TB8: with the MiB written in it), and at the end the session's summary (average fps, 1% and 0.1%
//                                      lows, frame time percentiles, drops, stutters, freezes, CPU, the busiest threads, peak memory; TB6:
//                                      the renderer's peak memory and the title heap's growth per pipeline made; TB8: the MiB written and
//                                      the system cache's most). After 1.0 a minute's line ends with "; RSX thread: 16.7 ms a frame: game
//                                      6.1, limit 4.9, GPU 0.3, ...", and two lines of the summary say the same for the usual and for the slow
//                                      seconds (under 80% of the median second's frame rate): look first at what grew from the one to the
//                                      other, and in a game that is always slow at the largest part of the usual seconds. With frame
//                                      generation, compare with a session without it before the chip or the resolution is blamed
//   index.csv                          one row per session, for comparing runs (TB8: written_mib at the end; an older index gets the
//                                      column, empty in its rows, at the first start)
//   open.txt                           the session that is running; one found at start-up had no end, and is closed then from its rows
//
// A session is a game's run in the frontend (run_program in ps5_main.cpp): begin() when it booted, tick() from the frontend's loop,
// end() when the loop leaves; report_fatal_error() calls note_fatal(). The frame times come from the RSX thread's flip (flip(): a TSC
// read and a store into a ring that the loop reads once a second). The rows are written by the frontend's loop, never by a thread of
// the game's.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <atomic>
#include <string>
#include <string_view>

namespace ps5::sessionlog
{
	struct settings
	{
		bool on = true;
		u32 keep = 30;
		u32 stutter_ms = 50;
		bool threads = true;
	};

	// At start-up, once the logs folder exists and before a game boots: also closes the previous start's session if it has no end, and
	// removes the sessions beyond `keep`.
	void configure(const settings& s);
	const settings& get();

	// A session is open: the RSX thread's flips are recorded.
	extern std::atomic<bool> g_on;

	void flip_slow();

	// The RSX thread, at each flip of the game's (rsx::thread::flip). A load and a branch without a session.
	inline void flip()
	{
		if (g_on.load(std::memory_order_relaxed))
		{
			flip_slow();
		}
	}

	// The GPU memory: once a second the session asks (g_vram_wanted), and the renderer answers at its next flip (VKPresent.cpp), with
	// what RPCS3's memory manager holds in device-local memory, that memory's size, and the allocator's load (percent).
	extern std::atomic<bool> g_vram_wanted;
	void note_vram(u64 used_bytes, u64 total_bytes, float load_percent);

	// PS5SX3 TB19: frame generation's Auto judges only seconds of play (ps5/launcher/ps5_launcher_framegen.h, gameplay_second and auto_judge). Each
	// row sets this from its second: 0 unknown (no session, or no thread clocks: Session Log Threads off), 1 gameplay (the game running, the RSX
	// thread at 0.3 cores or more, the compilers at about none, 20 s or more after the first frame), 2 anything else (a film, a menu, a load, a
	// compile; also from the session's start until its second row). The renderer reads it at each flip (a relaxed load): ps5::launcher::second_kind's values.
	extern std::atomic<u8> g_last_second;

	// The game booted: a new session (an open one ends first). `about` goes into the start of the .log (build, settings).
	void begin(const std::string& title_id, const std::string& title, const std::string& about);

	// The frontend's loop, as often as it likes: a row a second.
	void tick();

	// A line in the open session's .log, with its time (any thread; no lock, so the hang watch and a crash can write).
	[[gnu::format(printf, 1, 2)]] void event(const char* fmt, ...);

	// PS5SX3 TB8: the same for a line of any length (event() cuts at 768 bytes); it allocates, so not for the hang watch or a crash. The
	// lines that tools read go through it: "[PATCHES] applied: [...]", "[CHEATS] on: [...]" and the changes the person makes in the home
	// menu (docs/PS5_CHEATS.md, "Logs"). Nothing when no session is open.
	void event_text(std::string_view line);

	// `s` as a JSON string ("..." with quotes, backslashes and control characters escaped; UTF-8 as it is), for those lines.
	std::string quote(std::string_view s);

	// The session ends: `reason` (one or two words: "left", "ended", "time limit", "fatal error", ...) and what else is known.
	void end(const char* reason, const std::string& detail = {});

	// report_fatal_error(): the title is about to end. The fatal error goes into the .log, and the session is closed if the loop is
	// not inside it (otherwise the next start closes it from its rows).
	void note_fatal(std::string_view text);

	// boot.txt's "sessionlog-test": a scripted session (frames, a stutter, a freeze, the CPU and memory as they are) through the same
	// accounting and files; "passed: ..." or what went wrong.
	std::string selftest();
}
