// RPCS3-PS5: what RPCS3's audio mixer (the cellAudio thread, rpcs3/Emu/Cell/Modules/cellAudio.cpp) did, counted for the klog.
//
// The mixer runs a period every 5.3 ms (256 samples at 48 kHz). In each it mixes the block the game wrote into its audio port, puts
// it in the ring buffer the audio backend reads, and tells the game (an event) to write the next. A game that has not written its
// block yet is waited for (1 ms at a time), and after 10.7 ms (none of its ports written) or 21.3 ms (some) the mixer gives up on
// the period and skips it: that 5.3 ms of the game's sound is lost. A block the game had not written at all when it was mixed is
// old sound played again. Both are heard as chopping, while the audio port itself (the backend's line) runs without a gap: this is
// what was heard in GTA IV's gameplay on 2026-09-30 with m9a. The mixer's waits are thread_ctrl::wait_for, or the console's
// precise sleep with ps5.yml "Precise Audio Waits": how late they wake is counted too.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>

namespace ps5::audio
{
	struct mixer_stats
	{
		u64 periods[4]{};        // mixed, silent (no port playing), silent (the game wrote nothing), skipped (the game was too late)
		u64 mixed_untouched = 0; // mixed periods in which a playing port's block had not been written
		u64 mixed_incomplete = 0; // ... had been written only in part
		u64 waits[5]{};          // the period, for the game to start writing, for it to finish, the restart's alignment, the period without buffering
		u64 over_sum_us[5]{};    // how much later than asked each kind of wait woke up, in all
		u64 over_max_us[5]{};    // ... at most
		u64 samples = 0;         // periods with the buffer's figures (the buffering mode's)
		u64 enqueued_sum_us = 0; // the sound in the ring buffer when a period was done
		u64 enqueued_min_us = 0;
		u64 target_us = 0;       // what the mixer aims at (the desired buffer, adjusted), the last one seen
		u64 period_sum_us = 0;   // the period the mixer set itself (shorter when the buffer is low)
		u64 period_min_us = 0;
		f32 ratio_min = 1.0f;    // the lowest tempo time stretching asked for (1 = none)
		u64 dropped = 0;         // PS5SX3 TB19: blocks the ring buffer had no room for (thrown away: the game's sound jumps ahead)
	};

	// This window's counters (since the last call), and a fresh window.
	mixer_stats take_mixer_stats();

	// The klog line: "mixer: 1875 periods in 10.0 s (1875 due): ...". Empty when the mixer did nothing in the window.
	std::string mixer_report(const mixer_stats& stats, double window_ms);
}
