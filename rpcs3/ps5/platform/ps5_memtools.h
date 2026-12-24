// RPCS3-PS5 (m43): memory tools for testing a game: a dump of the game's memory on a gesture (L3 + R3 held), to find a value offline
// (tools/ps5/memscan.py: a game's health, say, from dumps taken at known values), and values held fixed while the game runs.
//
// ps5.yml, PS5 section:
//   Memory Dump Seconds: 1            L3 + R3 (both sticks pressed in) held that long write logs/memdump-<title>-<n>.bin.zst;
//                                     0 (the default): off. Two fingers on the touch pad stay the savestate's gesture.
//   Memory Dump At Seconds: [20, 25]  m45: dumps written by themselves that many seconds after the game's boot (no person needed:
//                                     the game left alone, a dump every few seconds shows what changes)
//   Freeze:                           values written again every pass of the loop that serves the game (about every 10 ms):
//     - "0x30a5c1d4 f32 20"           address (the PS3's), type (u8, u16, u32, f32, f64; big-endian, as the PS3 stores them), value
//                                     (m70: "force" after it writes a value in read-only memory too; a step or a test mode may
//                                     replace the list while the game runs)
//   Watch:                            m45: values whose changes go to the log ("[WATCH] 0x30a5c1d4 f32: 20 -> 17 at +31.25 s"),
//     - "0x30a5c1d4 f32"              at most one line a quarter of a second for each (with the number of changes in between)
//
// A dump is a zstd frame (level 1; `zstd -d` gives the file memscan.py reads) of "RPS5MEM1", u32 version (1), u32 runs, then each run
// {u32 address, u32 size, the bytes}: the guest pages RPCS3 has allocated and marks readable, below 0xC0000000 (the RSX's local memory
// and what follows are left out) and in the stack area 0xD0000000-0xDFFFFFFF, copied with every emulated thread held
// (cpu_thread::suspend_all) through RPCS3's "sudo" view, which maps every allocated page read-write whatever the texture cache did to
// the normal view. A frozen value is written through the same view while RPCS3 marks its page writable; the game may still see its own
// change for the few milliseconds before the next pass.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

namespace ps5::memtools
{
	// Writes the dump; the text says what was written (or why nothing was).
	std::string dump(const std::string& path);

	struct freeze
	{
		u32 address = 0;
		u32 size = 0;       // 1, 2, 4 or 8 bytes
		u64 bytes = 0;      // the value in the PS3's byte order, in the low `size` bytes (as they go to memory, first byte first)
		std::string text;   // as ps5.yml says it
		std::string title;  // m53: only while this game runs (its title ID), empty: any game
		std::string version; // m53: ... and only this version of it (PARAM.SFO's APP_VER, e.g. "01.09"), empty: any
		bool force = false;  // m70: "force" after the value: also written while the page is read-only (a game's constants); the
		                     // texture cache's write protection is not looked at, so only for values no texture shares a page with
	};

	// "0x30a5c1d4 f32 20" -> a freeze; false with `error` set when the text is not one. m53: a title ID first, with a version after a slash
	// if wanted ("NPEB00882/01.09 0x00f6d54c f32 0.5"), holds the value only while that game runs: the addresses of one game are
	// anything in another.
	bool parse_freeze(const std::string& text, freeze& out, std::string& error);

	void set_freezes(std::vector<freeze> list);

	// m70: how many of the freezes hold for the game set_game() named last.
	usz count_applying();

	// m53: the game that runs now (its title ID and version), for the freezes that name one; empty when none runs. Returns how many of
	// the freezes apply to it.
	usz set_game(const std::string& title, const std::string& version);

	// The loop that serves the game calls this on every pass; it writes the values whose pages are writable.
	void apply_freezes();

	// How many writes changed a value since the last call (the game had moved it), for the progress log.
	u64 take_freeze_changes();

	// m45: the same for each frozen value: "0x30a5c1d4 3, 0x30a5c1e0 950" (the ones the game changed), empty when none was.
	std::string take_freeze_report();

	struct watch
	{
		u32 address = 0;
		u32 size = 0;          // 1, 2, 4 or 8 bytes
		bool is_float = false;
		std::string text;      // as ps5.yml says it
	};

	// "0x30a5c1d4 f32" -> a watch; false with `error` set when the text is not one.
	bool parse_watch(const std::string& text, watch& out, std::string& error);

	void set_watches(std::vector<watch> list);

	// The loop that serves the game calls this on every pass with the seconds since the game's boot; it logs what changed.
	void poll_watches(double seconds);
}
