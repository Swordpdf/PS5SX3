// RPCS3-PS5 (m52): frame dumps, to look at what the screen showed around a moment (the owner: "black things (comes and goes really
// fast) its like textures dissapearing moementarily", at each switch of a bench's test modes; "you should prolly frame dump").
//
// ps5.yml, PS5 section:
//   Frame Dump Frames: 24      a burst of that many presented frames, from "Frame Dump Before Ms" before each timed switch of the test
//                              modes ("Test Mode Seconds"); 0 (the default): off
//   Frame Dump Before Ms: 300  how long before the switch the burst starts
//   Frame Dump Width: 640      the frames are scaled down to this width on the GPU (the height follows the picture's shape)
//   Frame Dump At Seconds: [70, 90]  bursts that long after the game's boot, with or without test modes
//
// Each burst is logs/framedump-<title>-<n>.bin.zst: one zstd frame of "RPS5FRM1", u32 version (2; 1 before m73e), u32 width, u32 height,
// u32 frames, u32 1 when the pixels are B,G,R,A (else R,G,B,A), u32 label length, the label (what was about to happen and when), then for
// each frame an f64 (milliseconds since the burst began, at the flip), (version 2) a u32 of flags (1: a frame that frame generation made,
// ps5/video/ps5_framegen.h, taken before the game's frame it was shown before) and width * height * 4 bytes. tools/ps5/framedump.py makes
// PNGs of them and points at frames that differ from both neighbours (a flash).
//
// The game's own picture (RPCS3's image_to_flip) is taken at the flip, before RPCS3's overlays are drawn; each frame waits for the GPU
// (about one frame's GPU time), so a burst runs a little slower than the game around it.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

namespace ps5::framedump
{
	struct settings
	{
		u32 frames = 0;
		u32 before_ms = 300;
		u32 width = 640;
		std::vector<double> at_seconds;
	};

	// At start-up; `title` names the files (it may change when a game boots: see set_title).
	void configure(const settings& s);
	const settings& get();
	void set_title(const std::string& title);

	// The loop that serves the game: a burst starts with the next flip. False when one is still being taken.
	bool arm(const std::string& label);

	// The RSX thread at each flip: whether this frame is wanted (an atomic read), and at what width.
	bool want();
	u32 width();

	// The RSX thread: the frame, w x h 32-bit pixels, row pitch w * 4. Copied; the burst is written by a thread of its own.
	void put(const void* pixels, u32 w, u32 h, bool is_bgra, bool generated = false);

	// The loop: the log lines about bursts written since the last call.
	std::vector<std::string> take_reports();
}
