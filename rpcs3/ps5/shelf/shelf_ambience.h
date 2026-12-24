// RPCS3-PS5 launcher ("the shelf"): the background music (2026-10-19, AI-assisted), made as it plays, no recording and no file.
//
// What the launcher plays (style 0, the owner's choice): soft struck notes (an electric piano's or a celesta's kind of tone) every two to
// four seconds, sometimes two together, over the sea: waves breaking and washing on a shore every 6 to 12 seconds, never in a rhythm,
// each warm brown noise that swells, holds at its crest and washes back while a low-pass opens and closes with it, drifting a little left
// or right from one wave to the next, over a deep, quiet, steady wash. The notes are those of a chord engine that runs underneath:
// major sevenths, added ninths, sixth-nines, minor sevenths, suspended fifths of E major and A major, a chord for 14 to 22 seconds, the
// next by chance weighted towards the gentle moves, now and then across to the other key on a chord the two share: it does not repeat.
//
// The engine has eight more styles, rendered for the owner to choose from and kept for the preview tool: a pad of four voices and a bass
// (two detuned oscillators each through a moving low-pass, voice-led from chord to chord, a high shimmer, a room), warm pads, airy
// shimmer, deep space, sparse keys (that pad under the notes), soft waves, and sparse keys with brown noise three ways. All an octave
// lower since the owner's "less shrill, with bassier notes".
//
// It costs a few hundredths of a millisecond a grain, every style (tools/ps5/shelf/render-sounds.cpp --bench measures it). sound_mixer
// (shelf_sound.h) plays it under the interface's sounds and sets its level.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace shelf
{
	class ambience
	{
	public:
		// The same seed makes the same music (the previews); the launcher gives it the clock. `style` is one of styles(), 0 what the
		// launcher plays.
		explicit ambience(uint32_t seed, int style = 0);
		~ambience();

		ambience(const ambience&) = delete;
		ambience& operator=(const ambience&) = delete;

		static int styles();
		static const char* style_name(int style); // "current", "warm-pads", ...

		// The next `frames` of the music, as interleaved stereo at k_sound_rate (shelf_sound.h), at its own level: about -20 dBFS (RMS),
		// its peaks below -8 dBFS. The first seconds swell in from silence.
		void render(float* out, unsigned frames);

		// The chord now, for a person reading along ("E major, IV maj7: A2 | G#3 C#4 E4 A4"); render-sounds prints the progression.
		std::string describe() const;

	private:
		struct state;
		std::unique_ptr<state> m;
	};
}
