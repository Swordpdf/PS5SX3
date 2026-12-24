// RPCS3-PS5 (PS5SX3, AI-assisted): what a game's SPURS instances do with their SPUs (the "[SPURS]" lines), and the switches that let a
// workload onto SPUs the game keeps it off ("SPURS Fill", "SPURS Ready Floor"; "SPURS Look Seconds" for the lines; ps5.yml's PS5 map in a
// step, ps5_main.cpp's apply_settings).
//
// God of War: Ascension (the owner's PS5 Pro, BCES01741 1.12, 2026-11-03, the native-60 bench): SPU Kernels 0-3 ran 98% busy with 0%
// waiting while Kernels 4 and 5 waited 11-15%, and the game's own job workload never ran on SPUs 4 and 5. libsre runs as LLE, so the real
// SPURS kernel picks the workloads: one goes on an SPU when its priority there is not 0, its contention is under its max contention and
// its ready count (SPURS1: ready count + requested idle SPUs) is over its contention (Emu/Cell/Modules/cellSpursSpu.cpp,
// spursKernel1SelectWorkload / spursKernel2SelectWorkload, RPCS3's rewrite of that kernel).
//
//   - the look: while a game runs, an SPU thread group named "...CellSpursKernelGroup" is a SPURS instance, its address the threads' second
//     argument (as rpcs3qt/kernel_explorer.cpp finds it), checked against the group ID and SPU count the structure holds. Its counts are
//     looked at on every pass of the frontend's loop (about 100 a second); every "SPURS Look Seconds" (0, the default: no lines) each workload gets
//     a line: name, priorities by SPU, max contention, SPUs on average, ready count, and the share of looks in which it wanted more SPUs
//     than it had (the kernel's own test), with how many of those it sat at its max contention.
//   - "SPURS Fill": entries "<name prefix>:<workload>" ("Big:3"; "*" for any, quoted in YAML): on the instance's SPUs where such a
//     workload's priority is 0 it gets the lowest one (15: it runs there only when no other workload wants that SPU), and its max
//     contention becomes the instance's SPU count. Written as cellSpursSetPriorities and cellSpursSetMaxContention write them
//     (Emu/Cell/Modules/cellSpurs.cpp): the priorities, then the system service's "update workload" message to every SPU. Checked each
//     second, written again when the game has set its own (the lines count the writes).
//   - "SPURS Ready Floor": entries "<prefix>:<workload>:<at least>": while such a workload's ready count is at least <at least> but under
//     the SPU count, it is raised to the SPU count on every pass, so that the kernel lets the workload onto more SPUs than the game asked
//     for. An experiment: the game's job system reads and swaps that count itself (cellSpursReadyCountSwap).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>

namespace ps5::spurs
{
	// The switches; empty: off. Each returns what it understood, for the log.
	std::string set_fill(const std::string& text);
	std::string set_ready_floor(const std::string& text);
	void set_look_seconds(u32 seconds);

	// Each pass of the frontend's loop while a game runs: the looks, once a second the fill, every "SPURS Look Seconds" the lines.
	void poll();

	// A game's end: the last lines; the switches and the instances are forgotten for the next game.
	void finish();
}
