// RPCS3-PS5 (PS5SX3 TB19): the room in cellAudio's ring buffer (rpcs3/Emu/Cell/Modules/cellAudio.cpp, audio_ringbuffer) over what its
// buffering mode aims at, for the console's audio backend (ps5_audio_backend.h).
//
// RPCS3 sizes the ring buffer the mixer writes and the backend reads at the desired buffer duration + 20 ms. A PC backend's callback takes
// a few milliseconds at a time; ours takes a whole grain of the console's port (512 frames, 10.7 ms; ps5.yml can make it up to 2048), and
// when the feeder thread comes back a grain late (the port then takes the next grain at once: the backend's "behind" count, about 2 every
// 10 s on every console in the TB17-TB19 logs) the mixer goes on mixing (its period lengthens to at most 6.4 ms above the aim) and the
// ring buffer, aimed at 37 ms with a 54 ms ceiling, fills up: the next 5.3 ms block is thrown away (simple_ringbuf::push takes nothing
// that does not fit). The game's sound then runs ahead of real time by what was thrown away, 0.11 % (the mixer made 1878 periods a 10 s
// window where the port played 1876), 0.3 s over a 5-minute song: Guitar Hero World Tour's notes drift away from its music (TB17.4).
// Two grains more room take a late grain and the one after it; the mixer still aims at the same fill, so the delay does not grow.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

namespace ps5::audio
{
	// Seconds of ring buffer added on top of RPCS3's desired duration + 20 ms, for a backend that takes grain_seconds at a time.
	constexpr double ring_headroom_seconds(double grain_seconds)
	{
		return grain_seconds > 0.0 ? 2.0 * grain_seconds : 0.0;
	}
}
