// RPCS3-PS5: the profiler and the file system benchmark (ps5_sampler.cpp).
//
// The profiler answers "where does the time go" for a running game without a debugger: it counts every lv2 syscall
// and how long it took, splits a file read or write into its stages (waiting for the mount point's mutex, the host's
// read or write, waking up again), and samples every PPU thread about a hundred times a second: what state it is in,
// which syscall, where the scheduler's queue has it (running, or ready and waiting for one of the "PPU Threads"
// places), how much host CPU it uses, and the code addresses it runs. A report of the last window goes to the log
// every "Profile Seconds" (the PS5 section of ps5.yml; 0 = off, the default).
//
// The benchmark (boot.txt "fs-bench [MB]") measures the host's files with the game's own block size, without RPCS3's
// scheduler in the way, so that a slow install can be told from a slow disk.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>

namespace ps5::prof
{
	// Turns the profiler on (syscall timing, sampling); a report of each window of report_seconds goes to the log.
	void start(u32 report_seconds);

	// Turns it off and reports the last, partial window.
	void stop();

	bool enabled();

	// Samples the PPU threads and the scheduler's queue; reports when a window is over. Call it about every 10 ms
	// from one thread (the frontend's main loop).
	void poll();

	// Ends the window now (its report goes to the log) and starts the next one: a change made while the game runs (a test mode) gets
	// windows of its own.
	void cut(const std::string& why);

	struct bench_result
	{
		bool ok = false;
		std::string text; // one line, for the log and the notification
	};

	// Writes and reads back <megabytes> MB in 32 KB blocks in the hdd0 folder, reads the biggest disc image in the
	// games folder in 32 KB and 1 MB blocks, and copies from it to the hdd0 folder the way the game's installer does
	// (a read and a write per block). MB/s per 32 MB are in the log. Each test stops at its time limit (30 s for the
	// write, 20 s for the copy, 10 s for the reads), so a slow disk does not hold the boot for minutes.
	bench_result fs_bench(u32 megabytes);

	// boot.txt "fs-probe [MB]" (ps5_fsprobe.cpp): the file system's answers to the questions the m3d run left: what the kernel says about the
	// mounts (type, flags, sync writes), the price per call of writes and reads in blocks of 32 KB, 128 KB, 1 MB and 4 MB (each call timed),
	// in the title's folder and in other places (/data, USB, temp), the installer's copy, a stream of 32 KB writes for half a minute (does it
	// slow down?), and the write buffer of the port (32 KB calls collected into 1 MB writes, with a check that every block arrives in
	// order). Every phase moves <megabytes> MB at most (default 64) and has a time limit.
	bench_result fs_probe(u32 megabytes);

	// boot.txt "fs-selftest" (ps5_fsprobe.cpp): the write buffer of the port (fs::file::buffer_writes) must change nothing a game can see. A random
	// script of writes, seeks, reads, truncations, size and path queries runs on a plain file and on a file with a write buffer (three buffer
	// sizes, three seeds each): every answer and the final bytes must be equal. Then four threads write buffered files while another one reads
	// them through their paths. Writes a few MB in the hdd0 folder and removes them. A slow disk does not hold the boot for minutes: no
	// new run starts after `limit_seconds` (default 150; the plain files' writes are what the disk charges for), and the result says so.
	bench_result fs_selftest(u32 limit_seconds = 150);
}
