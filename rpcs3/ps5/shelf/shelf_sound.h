// RPCS3-PS5 launcher ("the shelf"): the interface's sounds, and the launcher's mix of them over the background music (shelf_ambience.h).
// The sounds are made by arithmetic, no recording of anyone's (2026-10-19, AI-assisted: in the manner of the PS3's XMB, not a copy of
// it): short, soft, glassy ticks and blips, each a few struck modes, a breath of filtered noise and a small room. The launcher plays the
// mix through the console's audio output (float stereo at 48 kHz, as the PS5SX2 port's frontend does), a grain at a time on its mixer
// thread; tools/ps5/shelf/render-sounds.cpp runs the same mix into WAV files.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

namespace shelf
{
	constexpr int k_sound_rate = 48000;
	constexpr int k_sound_count = 6; // the sounds of ui::sound, in its order: tick, tab, select, back, open, denied

	// The sound `index` (a ui::sound) as interleaved stereo floats at k_sound_rate; empty for an index that is none. Peak level at most
	// 0.35, silent at both ends. They have the soft ring of a small glass: a tick, a lower and airier tick between categories, a confirm of
	// two notes going up a fifth, a back of two duller ones going down a fourth, an open that swells, a dull double knock for "no". Their
	// notes are E, F#, G#, B and C# (G#5 for the tick, F#3 and E3 for the knock), which both keys of the background music have. `pitch`
	// scales every pitch (render-sounds renders 0.5 for comparison); the launcher plays 1.
	std::vector<float> render_sound(int index, float pitch = 1.0f);

	// The launcher's mix: the interface's sounds over the background music, a grain at a time. play(), set_music(), fade_out() and
	// restart() may come from any thread, mix() from one (the mixer's).
	class sound_mixer
	{
	public:
		static constexpr unsigned k_max_frames = 1024; // the longest grain mix() makes

		// `seed` chooses the music (the launcher gives it the clock; the previews a number), `music_style` its style (shelf_ambience.h; 0 is
		// the launcher's).
		explicit sound_mixer(uint32_t seed, int music_style = 0);
		~sound_mixer();

		sound_mixer(const sound_mixer&) = delete;
		sound_mixer& operator=(const sound_mixer&) = delete;

		// Plays the sound `index` (a ui::sound) over what is playing. The same sound asked for again within 25 ms is not doubled (a held
		// direction can step twice in one frame).
		void play(int index);

		// The background music: 0 off, 1 low (about -34 dBFS), 2 medium (6 dB more). It fades in from silence over 4 seconds when it starts
		// or comes back, and out over 1.5 seconds when it is set off.
		void set_music(int level);

		// Everything fades to silence: the music within `seconds`, the sounds within 50 ms. silent() says when it has.
		void fade_out(float seconds);
		bool silent() const;

		// After a fade_out(), playing again: the sounds that were playing are dropped and the music (if it is on) fades in again, as when
		// the shelf comes back after a game.
		void restart();

		// Writes the next `frames` (up to k_max_frames) as interleaved stereo.
		void mix(float* out, unsigned frames);

		// The grains mixed so far, and the longest time one took with the music playing (microseconds; 0 without music).
		uint64_t grains() const;
		unsigned longest_music_grain_us() const;

	private:
		struct impl;
		std::unique_ptr<impl> m;
	};
}
