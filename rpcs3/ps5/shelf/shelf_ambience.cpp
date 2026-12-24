// RPCS3-PS5 launcher ("the shelf"): the background music (see shelf_ambience.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_ambience.h"

#include "shelf_dsp.h"
#include "shelf_sound.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>

namespace shelf
{
	namespace
	{
		constexpr float k_rate = static_cast<float>(k_sound_rate);

		// The control rate: the envelopes, the filters and the chords' clock move every 32 frames (1500 times a second); the samples in
		// between follow a straight line.
		constexpr unsigned k_block = 32;
		constexpr float k_block_seconds = static_cast<float>(k_block) / k_rate;

		constexpr int k_max_upper = 4;           // the upper voices of a chord, at most
		constexpr int k_parts = k_max_upper + 1; // part 0 is the bass, 1 to 4 the upper voices from low to high
		constexpr int k_max_voices = 24;         // the parts' notes and the ones still fading
		constexpr int k_max_glints = 4;
		constexpr int k_max_plucks = 8;
		constexpr int k_max_waves = 3;

		// The chords, in semitones above the key's first note, the root first. No dominant seventh, nothing that pulls; no iii (in E
		// major its D# rubs against the sounds' E).
		struct chord_def
		{
			int root;
			int count;
			int tones[5];
		};

		constexpr chord_def k_chords[] = {
			{0, 4, {0, 4, 7, 2, 0}},   // 0 I add9
			{0, 4, {0, 4, 7, 11, 0}},  // 1 I maj7
			{0, 5, {0, 4, 7, 9, 2}},   // 2 I 6/9
			{2, 4, {2, 5, 9, 0, 0}},   // 3 ii7
			{2, 5, {2, 5, 9, 0, 4}},   // 4 ii9
			{5, 4, {5, 9, 0, 4, 0}},   // 5 IV maj7
			{5, 4, {5, 9, 0, 7, 0}},   // 6 IV add9
			{5, 5, {5, 9, 0, 4, 7}},   // 7 IV maj9
			{7, 3, {7, 9, 2, 0, 0}},   // 8 V sus2
			{7, 3, {7, 0, 2, 0, 0}},   // 9 V sus4
			{9, 4, {9, 0, 4, 7, 0}},   // 10 vi7
			{9, 5, {9, 0, 4, 7, 11}},  // 11 vi9
		};
		constexpr int k_chord_count = static_cast<int>(std::size(k_chords));

		constexpr uint32_t chords_of(std::initializer_list<int> list)
		{
			uint32_t bits = 0;

			for (const int i : list)
			{
				bits |= 1u << i;
			}

			return bits;
		}

		// How likely a move from a chord on one root to one on another is (a move not listed does not happen; the same root in another
		// colour, add9 to maj7, is 0.7).
		struct move
		{
			int from, to;
			float weight;
		};

		// A major key's gentle moves: I to IV and vi, IV back to I, ii to V, V to I and vi.
		constexpr move k_moves_major[] = {
			{0, 5, 3.0f}, {0, 9, 3.0f}, {0, 2, 2.0f}, {0, 7, 1.5f},
			{2, 7, 2.5f}, {2, 5, 2.0f}, {2, 0, 1.5f}, {2, 9, 1.5f},
			{5, 0, 3.0f}, {5, 2, 2.0f}, {5, 9, 2.0f}, {5, 7, 1.5f},
			{7, 0, 3.0f}, {7, 9, 2.5f}, {7, 5, 1.5f}, {7, 2, 0.5f},
			{9, 5, 3.0f}, {9, 2, 2.0f}, {9, 0, 1.5f}, {9, 7, 1.0f},
		};

		// Around the key's minor chord (vi as home: C# minor in E major): vi to IV and ii and back.
		constexpr move k_moves_minor[] = {
			{9, 5, 3.0f}, {9, 2, 2.5f}, {9, 7, 1.0f}, {9, 0, 1.0f},
			{5, 9, 3.0f}, {5, 2, 1.5f}, {5, 0, 1.0f},
			{2, 9, 2.5f}, {2, 5, 2.0f}, {2, 7, 1.0f},
			{7, 9, 2.5f}, {7, 5, 1.5f},
			{0, 9, 2.0f}, {0, 5, 2.0f},
		};

		// Around IV (its Lydian colour: A with D# in E major): IV to I, ii and vi and back to IV.
		constexpr move k_moves_lydian[] = {
			{5, 0, 2.5f}, {5, 2, 2.0f}, {5, 9, 2.0f}, {5, 7, 1.5f},
			{0, 5, 3.0f}, {0, 2, 1.5f}, {0, 9, 1.5f},
			{2, 5, 3.0f}, {2, 0, 1.5f},
			{9, 5, 3.0f}, {9, 2, 1.5f},
			{7, 5, 2.0f}, {7, 0, 2.0f},
		};

		// A style of the music: its harmony, its voices' sound, what moves over them, its room (an octave lower since the owner's "less
		// shrill, with bassier notes", 2026-10-19: the voices, the shimmer, the keys and the waves; the bass a fourth, so that it stays
		// clear rather than a rumble TVs cannot play). The defaults are the first style's (what
		// the launcher plays); the others change what makes them theirs. Every style costs about the same: at most five voices of two
		// oscillators and two filters, a few sines, two filtered noises, the one room.
		struct style
		{
			const char* name = "current";
			// the harmony: the keys it moves between (the same twice: it stays), the chords (bits of k_chords), the moves, the first
			// chord's roots (bits), how long a chord lasts, how many chords before the key may change, how often the bass stays
			int keys[2] = {4, 9};
			uint32_t chords = 0xfffu;
			const move* moves = k_moves_major;
			int move_count = static_cast<int>(std::size(k_moves_major));
			uint32_t first_roots = (1u << 0) | (1u << 5);
			float chord_min = 11.0f, chord_max = 21.0f;
			int key_stay_first = 7, key_stay_min = 5, key_stay_span = 6;
			float pedal = 0.35f;
			// the voices: how many above the bass, their range and the middle they are pulled to, the bass's lowest note, the wave
			// (0 soft saw, 1 warm, 2 light), the levels, the oscillators' beating (Hz), the envelopes (seconds), the cutoff (octaves
			// above the note: base + range * brightness), the brightness's slow waves (centre, depth)
			int upper = 4;
			int upper_low = 45, upper_high = 69, centre = 54;
			int bass_low = 33;
			int table = 0;
			float voice_gain = 0.36f, top_gain = 0.32f, bass_gain = 0.34f;
			float beat_min = 0.18f, beat_max = 0.55f, bass_beat_min = 0.04f, bass_beat_max = 0.08f;
			float attack_min = 3.5f, attack_max = 6.5f, bass_attack_min = 4.5f, bass_attack_max = 7.0f;
			float release_min = 3.5f, release_max = 6.0f;
			float cut_base = 1.3f, cut_range = 1.9f, cut_max = 5200.0f, q = 0.8f;
			float bright_centre = 0.5f, bright_depth = 1.0f;
			// the shimmer: high quiet notes of the chord (how many at once, how often, how loud, where, how slowly they swell)
			int glints = 2;
			float glint_every_min = 3.5f, glint_every_max = 9.0f;
			float glint_gain_min = 0.03f, glint_gain_max = 0.05f;
			int glint_low = 74, glint_high = 86;
			float glint_attack_min = 2.5f, glint_attack_max = 4.5f;
			// the keys: soft struck notes of the chord now and then (0: none)
			float pluck_every_min = 0.0f, pluck_every_max = 0.0f, pluck_gain = 0.0f;
			int pluck_low = 57, pluck_high = 74;
			// the waves: swells of filtered noise (0: none)
			float wave_every_min = 0.0f, wave_every_max = 0.0f, wave_gain = 0.0f;
			// the pad: the chords' voices and bass (false: only what moves over them, the keys over the brown noise)
			bool pad = true;
			// brown noise under it all (0: none): steady and warm, white noise through a leaky integrator without its hiss (a low-pass)
			// or its rumble (a high-pass at 45 Hz), one generator a side, swelling by a decibel or so over a minute, nothing rhythmic
			float brown_gain = 0.0f, brown_low_pass = 600.0f;
			// the room, the mix, and the level that brings the style to about -20 dBFS
			float room_seconds = 3.8f, room_damping = 4800.0f, room_sway = 9.0f;
			float room_low_cut = 150.0f; // Hz: what goes into the room loses its lows below this (0: all of it goes in)
			float send_pad = 0.45f, dry_pad = 0.62f, wet = 0.55f;
			float scale = 0.357f;
		};

		// 5 "sparse-keys": a quiet warm pad of three voices, and over it soft struck notes of the chord (an electric piano's or a
		// celesta's kind of tone) every two to four seconds, sometimes two together.
		constexpr style k_sparse_keys = {.name = "sparse-keys", .chords = chords_of({0, 2, 3, 5, 9, 10}), .chord_min = 14.0f, .chord_max = 22.0f, .upper = 3,
			.upper_low = 43, .upper_high = 62, .centre = 51, .table = 1, .voice_gain = 0.18f, .top_gain = 0.16f, .bass_gain = 0.2f,
			.beat_min = 0.1f, .beat_max = 0.3f, .attack_min = 5.0f, .attack_max = 8.0f, .release_min = 5.0f, .release_max = 7.0f,
			.cut_base = 0.8f, .cut_range = 1.2f, .q = 0.7f, .bright_centre = 0.45f, .bright_depth = 0.9f, .glints = 0,
			.pluck_every_min = 1.8f, .pluck_every_max = 4.5f, .pluck_gain = 0.3f, .pluck_low = 57, .pluck_high = 74,
			.room_seconds = 3.5f, .room_damping = 5000.0f, .room_low_cut = 150.0f, .send_pad = 0.45f, .dry_pad = 0.65f, .wet = 0.55f, .scale = 0.711f};

		// A style made from another: its name, with or without the pad and the keys, the brown noise's level, its own level.
		constexpr style variant(style s, const char* name, bool pad, bool keys, float brown, float scale)
		{
			s.name = name;
			s.pad = pad;
			s.pluck_every_min = keys ? s.pluck_every_min : 0.0f;
			s.pluck_every_max = keys ? s.pluck_every_max : 0.0f;
			s.brown_gain = brown;
			s.scale = scale;
			return s;
		}

		// 0 "keys-over-waves", what the launcher plays (the owner's choice, 2026-10-19): the struck notes of sparse keys, as they were,
		// over sea waves washing on a shore, every 6 to 12 seconds and never in a rhythm, with a deep, quiet, steady wash under them (brown
		// noise below 350 Hz). No pad.
		constexpr style k_keys_over_waves = [] {
			style s = variant(k_sparse_keys, "keys-over-waves", false, true, 1.75f, 0.684f);
			s.brown_low_pass = 350.0f;
			s.wave_every_min = 6.0f;
			s.wave_every_max = 12.0f;
			s.wave_gain = 3.5f;
			return s;
		}();

		constexpr style k_styles[] = {
			k_keys_over_waves,
			// 1 "current": the first one (E and A major, major sevenths and added ninths, four voices with a chorus, the shimmer).
			{},
			// 2 "warm-pads": rounder and darker, lower, slower; A major at home with its plagal moves (IV back to I), no shimmer, a drier
			// room.
			{.name = "warm-pads", .keys = {9, 4}, .chords = chords_of({0, 2, 3, 5, 6, 9, 10}), .chord_min = 16.0f, .chord_max = 26.0f,
				.upper_low = 43, .upper_high = 65, .centre = 53, .bass_low = 33, .table = 1, .voice_gain = 0.38f, .top_gain = 0.34f,
				.bass_gain = 0.4f, .beat_min = 0.08f, .beat_max = 0.25f, .attack_min = 5.0f, .attack_max = 8.0f, .release_min = 5.0f,
				.release_max = 7.0f, .cut_base = 0.9f, .cut_range = 1.3f, .q = 0.7f, .bright_centre = 0.45f, .bright_depth = 1.2f, .glints = 0,
				.room_seconds = 3.0f, .room_damping = 3500.0f, .room_sway = 8.0f, .room_low_cut = 120.0f, .send_pad = 0.35f, .dry_pad = 0.75f, .wet = 0.45f,
				.scale = 0.28f},
			// 3 "airy-shimmer": high and bright, the light wave, a quicker chorus, IV as home (its Lydian colour), shimmer three at a time,
			// a long bright room.
			{.name = "airy-shimmer", .chords = chords_of({0, 1, 4, 5, 7, 8, 11}), .moves = k_moves_lydian,
				.move_count = static_cast<int>(std::size(k_moves_lydian)), .first_roots = 1u << 5, .chord_min = 12.0f, .chord_max = 20.0f,
				.upper_low = 50, .upper_high = 72, .centre = 60, .bass_low = 35, .table = 2, .voice_gain = 0.3f, .top_gain = 0.27f,
				.bass_gain = 0.2f, .beat_min = 0.3f, .beat_max = 0.8f, .attack_min = 3.0f, .attack_max = 5.0f, .release_min = 4.0f,
				.release_max = 6.0f, .cut_base = 1.8f, .cut_range = 1.6f, .cut_max = 5000.0f, .q = 0.9f, .bright_centre = 0.6f,
				.bright_depth = 1.3f, .glints = 3, .glint_every_min = 2.0f, .glint_every_max = 5.0f, .glint_gain_min = 0.035f,
				.glint_gain_max = 0.055f, .glint_low = 76, .glint_high = 88, .glint_attack_min = 1.5f, .glint_attack_max = 3.0f,
				.room_seconds = 5.5f, .room_damping = 7000.0f, .room_sway = 12.0f, .room_low_cut = 200.0f, .send_pad = 0.6f, .dry_pad = 0.5f, .wet = 0.75f,
				.scale = 0.261f},
			// 4 "deep-space": C# minor (E major's vi at home), very slow, three low voices over a deep bass that often stays, a dark filter
			// that opens and closes in long sweeps, now and then a far, faint high note, a vast dark room.
			{.name = "deep-space", .keys = {4, 4}, .chords = chords_of({0, 4, 5, 8, 10, 11}), .moves = k_moves_minor,
				.move_count = static_cast<int>(std::size(k_moves_minor)), .first_roots = 1u << 9, .chord_min = 24.0f, .chord_max = 38.0f,
				.pedal = 0.6f, .upper = 3, .upper_low = 40, .upper_high = 62, .centre = 50, .bass_low = 33, .bass_gain = 0.42f,
				.beat_min = 0.03f, .beat_max = 0.12f, .bass_beat_min = 0.02f, .bass_beat_max = 0.05f, .attack_min = 7.0f, .attack_max = 11.0f,
				.bass_attack_min = 8.0f, .bass_attack_max = 12.0f, .release_min = 7.0f, .release_max = 10.0f, .cut_base = 0.5f,
				.cut_range = 1.6f, .q = 1.15f, .bright_centre = 0.4f, .bright_depth = 2.0f, .glints = 1, .glint_every_min = 9.0f,
				.glint_every_max = 16.0f, .glint_gain_min = 0.014f, .glint_gain_max = 0.024f, .glint_low = 86, .glint_high = 96,
				.glint_attack_min = 4.0f, .glint_attack_max = 7.0f, .room_seconds = 8.0f, .room_damping = 2600.0f, .room_sway = 14.0f,
				.room_low_cut = 160.0f, .send_pad = 0.7f, .dry_pad = 0.45f, .wet = 0.9f, .scale = 0.203f},
			// 5 "sparse-keys" (above).
			k_sparse_keys,
			// 6 "soft-waves": an open drone of two voices and the bass (suspended and added-ninth chords of E major, slow), under swells of
			// filtered noise that come and go like distant waves.
			{.name = "soft-waves", .keys = {4, 4}, .chords = chords_of({0, 6, 9, 10}), .chord_min = 20.0f, .chord_max = 30.0f, .upper = 2,
				.upper_low = 43, .upper_high = 60, .centre = 50, .table = 1, .voice_gain = 0.26f, .top_gain = 0.24f, .bass_gain = 0.3f,
				.beat_min = 0.05f, .beat_max = 0.15f, .attack_min = 6.0f, .attack_max = 9.0f, .release_min = 6.0f, .release_max = 8.0f,
				.cut_base = 0.8f, .cut_range = 1.2f, .q = 0.7f, .bright_centre = 0.4f, .bright_depth = 0.9f, .glints = 1,
				.glint_every_min = 10.0f, .glint_every_max = 18.0f, .glint_gain_min = 0.014f, .glint_gain_max = 0.02f, .glint_attack_min = 3.0f,
				.glint_attack_max = 5.0f, .wave_every_min = 6.0f, .wave_every_max = 11.0f, .wave_gain = 0.5f, .room_seconds = 4.0f,
				.room_damping = 4000.0f, .room_sway = 10.0f, .room_low_cut = 150.0f, .send_pad = 0.4f, .dry_pad = 0.7f, .wet = 0.5f, .scale = 0.552f},
			// 7 to 9 (owner, 2026-10-19: sparse keys, with brown noise in place of the pad or under it): the keys over brown noise, no pad;
			// the keys and the pad over brown noise; the pad and brown noise, no keys.
			variant(k_sparse_keys, "keys-over-brown", false, true, 1.88f, 0.684f),
			variant(k_sparse_keys, "keys-pad-brown", true, true, 0.91f, 0.633f),
			variant(k_sparse_keys, "pad-brown", true, false, 1.29f, 0.586f),
		};
		constexpr int k_style_count = static_cast<int>(std::size(k_styles));

		float move_weight(const style& st, int from, int to)
		{
			if (from == to)
			{
				return 0.7f;
			}

			for (int i = 0; i < st.move_count; i++)
			{
				if (st.moves[i].from == from && st.moves[i].to == to)
				{
					return st.moves[i].weight;
				}
			}

			return 0.0f;
		}

		int pitch_class(int n)
		{
			return ((n % 12) + 12) % 12;
		}

		bool in_major_scale(int pc, int key)
		{
			static constexpr bool scale[12] = {true, false, true, false, true, true, false, true, false, true, false, true};
			return scale[pitch_class(pc - key)];
		}

		// A note of the chord: two slightly detuned oscillators, each through a low-pass filter on its side of the stereo.
		struct voice
		{
			bool active = false;
			int part = -1; // the part it plays; -1 once it is let go
			int note = 0;
			float hz = 0.0f;
			uint32_t phase_a = 0, phase_b = 0;
			uint32_t step_a = 0, step_b = 0;
			float wait = 0.0f;    // seconds before it starts
			float attack = 4.0f;  // seconds to swell in
			float release = 6.0f; // seconds to fade (to -43 dB)
			float age = 0.0f;
			bool releasing = false;
			float env = 0.0f;   // the envelope, 0 to 1
			float gain = 0.0f;  // its level in the chord
			float level = 0.0f; // where the last block ended
			float al = 0.0f, ar = 0.0f, bl = 0.0f, br = 0.0f; // the oscillators' places in the stereo
			float bright = 0.0f; // its cutoff against the others, in octaves
			float sway = 0.0f, sway_step = 0.0f; // its level's slow movement (radians)
			float drift = 0.0f, drift_step = 0.0f; // its cutoff's
			dsp::svf left, right;
		};

		// A high note of the shimmer: a sine that swells, stays a moment and fades.
		struct glint
		{
			bool active = false;
			int note = 0;
			uint32_t phase = 0, step = 0;
			float attack = 3.0f, hold = 2.0f, release = 5.0f, age = 0.0f;
			bool releasing = false;
			float env = 0.0f, gain = 0.0f, level = 0.0f;
			float l = 0.0f, r = 0.0f;
		};

		// A struck note of the keys: three harmonics that start within 5 ms and die away, the upper ones sooner.
		struct pluck
		{
			bool active = false;
			uint32_t phase[3] = {}, step[3] = {};
			float gain[3] = {}, decay[3] = {}, level[3] = {};
			float age = 0.0f;
			float l = 0.0f, r = 0.0f;
		};

		// A wave breaking and washing on a shore: brown noise (each side its own: warm, never a hiss) through a low-pass that opens as the
		// wave swells to its crest and closes as it washes back, and a high-pass at 60 Hz (no rumble). Its place in the stereo drifts a little
		// from one wave to the next.
		struct wave
		{
			bool active = false;
			float age = 0.0f;
			float rise = 3.0f;   // seconds the swell gathers
			float hold = 0.4f;   // at its crest
			float wash = 2.5f;   // the wash back's time constant
			float crest = 1200.0f; // the cutoff at the crest
			float gain = 0.0f, level = 0.0f;
			float l = 0.0f, r = 0.0f;
			float source_l = 0.0f, source_r = 0.0f; // the brown noise's integrators
			dsp::svf left, right;
			float low_l = 0.0f, low_r = 0.0f; // the high-pass's own low-pass
		};

		// The room's lines: 41 to 109 ms.
		constexpr std::array<int, dsp::room::k_lines> k_room_lines = {1987, 2333, 2731, 3119, 3557, 4027, 4561, 5227};

		// The textures' parts of the mix (the pad's are the style's): dry, and into the room.
		constexpr float k_send_glint = 0.9f, k_dry_glint = 0.3f;
		constexpr float k_send_pluck = 0.55f, k_dry_pluck = 0.7f;
		constexpr float k_send_wave = 0.3f, k_dry_wave = 0.8f;
	}

	struct ambience::state
	{
		state(uint32_t seed, int style_index)
			: st(k_styles[std::clamp(style_index, 0, k_style_count - 1)]), rng(seed), noise(seed * 2654435761u + 1u),
			  brown_left(seed * 2246822519u + 3u), brown_right(seed * 3266489917u + 5u), waves(dsp::tables()),
			  room(k_room_lines, k_rate, st.room_seconds, st.room_damping, st.room_sway)
		{
			key = st.keys[rng.below(2)];

			for (float& p : bright_phase)
			{
				p = rng.range(0.0f, dsp::k_two_pi);
			}

			until_glint = rng.range(5.0f, 9.0f);
			key_stay = st.key_stay_first;
			table = st.table == 1 ? &waves.warm : st.table == 2 ? &waves.light : &waves.soft_saw;
			until_pluck = st.pluck_every_min > 0.0f ? rng.range(2.0f, 4.0f) : 0.0f;
			until_wave = st.wave_every_min > 0.0f ? rng.range(1.0f, 3.0f) : 0.0f;
			low_cut = st.room_low_cut > 0.0f ? 1.0f - std::exp(-dsp::k_two_pi * st.room_low_cut / k_rate) : 0.0f;
			brown_lp = 1.0f - std::exp(-dsp::k_two_pi * st.brown_low_pass / k_rate);
			brown_hp = 1.0f - std::exp(-dsp::k_two_pi * 45.0f / k_rate);
			brown_phase[0] = brown_left.range(0.0f, dsp::k_two_pi);
			brown_phase[1] = brown_right.range(0.0f, dsp::k_two_pi);
		}

		const style& st;
		dsp::random rng;
		dsp::random noise; // the waves' noise (its own, so the chords do not depend on it)
		dsp::random brown_left, brown_right; // the brown noise's two generators
		const dsp::wave_tables& waves;
		const dsp::wave_table* table = nullptr;
		dsp::room room;
		float low_cut = 0.0f;             // the room input's high-pass (a one-pole low-pass taken away)
		float cut_l = 0.0f, cut_r = 0.0f;
		// the brown noise: integrators, low-passes, the high-passes' own low-passes, coefficients, the swell's phases
		float brown_l = 0.0f, brown_r = 0.0f, brown_lp_l = 0.0f, brown_lp_r = 0.0f, brown_hp_l = 0.0f, brown_hp_r = 0.0f;
		float brown_lp = 0.0f, brown_hp = 0.0f, brown_level = 0.0f;
		float brown_phase[2] = {};
		voice voices[k_max_voices];
		glint glints[k_max_glints];
		pluck plucks[k_max_plucks];
		wave swells[k_max_waves];

		int key = 4;
		int chord = -1;            // a k_chords index; -1 before the first
		int notes[k_parts] = {};   // what the parts play now (0: nothing yet)
		float until_change = 0.0f; // seconds to the next chord
		int chords_in_key = 0;
		int key_stay = 7;          // chords before the music may cross to the other key
		float until_glint = 6.0f;
		float until_pluck = 0.0f;
		float until_wave = 0.0f;
		int last_pluck = 0;
		float wave_place = 0.0f; // where the last wave broke (-1 left to 1 right)
		float time = 0.0f;
		float bright_phase[3] = {};

		float pad_l[k_block] = {}, pad_r[k_block] = {};
		float glint_l[k_block] = {}, glint_r[k_block] = {};
		float pluck_l[k_block] = {}, pluck_r[k_block] = {};
		float wave_l[k_block] = {}, wave_r[k_block] = {};
		float brown_out_l[k_block] = {}, brown_out_r[k_block] = {};
		float out[k_block * 2] = {};
		unsigned out_pos = k_block; // the frames of `out` already handed out

		bool chord_has(int pc) const
		{
			const chord_def& c = k_chords[chord];

			for (int i = 0; i < c.count; i++)
			{
				if (pitch_class(key + c.tones[i]) == pitch_class(pc))
				{
					return true;
				}
			}

			return false;
		}

		void let_go(voice& v, float release)
		{
			if (v.wait > 0.0f)
			{
				v.active = false; // it never started
				return;
			}

			v.releasing = true;
			v.release = release;
			v.part = -1;
		}

		void start_voice(int part, int note, float wait)
		{
			voice* v = nullptr;

			for (voice& c : voices)
			{
				if (!c.active)
				{
					v = &c;
					break;
				}
			}

			if (!v)
			{
				// Every slot is busy (it does not happen with these times): the quietest fading note gives up its place.
				for (voice& c : voices)
				{
					if (c.releasing && (!v || c.env < v->env))
					{
						v = &c;
					}
				}

				if (!v)
				{
					return;
				}
			}

			*v = voice{};
			v->active = true;
			v->part = part;
			v->note = note;
			v->hz = dsp::midi_hz(static_cast<float>(note));
			v->wait = wait;
			v->attack = part == 0 ? rng.range(st.bass_attack_min, st.bass_attack_max) : rng.range(st.attack_min, st.attack_max);

			// The two oscillators beat slowly against each other, at the same rate whatever the pitch (the bass much slower, or it would
			// pulse): the chorus.
			const float beat = part == 0 ? rng.range(st.bass_beat_min, st.bass_beat_max) : rng.range(st.beat_min, st.beat_max);
			v->step_a = dsp::phase_step(v->hz - beat * 0.5f, k_rate);
			v->step_b = dsp::phase_step(v->hz + beat * 0.5f, k_rate);
			v->phase_a = rng.next();
			v->phase_b = rng.next();

			const float spread = st.upper > 1 ? 1.2f / static_cast<float>(st.upper - 1) : 0.0f;
			const float place = part == 0 ? 0.0f : -0.6f + spread * static_cast<float>(part - 1) + rng.range(-0.1f, 0.1f);
			dsp::pan_gains(place - 0.3f, v->al, v->ar);
			dsp::pan_gains(place + 0.3f, v->bl, v->br);

			v->gain = (part == 0 ? st.bass_gain : part == st.upper ? st.top_gain : st.voice_gain) * rng.range(0.85f, 1.0f);
			v->bright = part == 0 ? -0.5f : rng.range(-0.3f, 0.3f);
			v->sway = rng.range(0.0f, dsp::k_two_pi);
			v->sway_step = dsp::k_two_pi * k_block_seconds / rng.range(13.0f, 29.0f);
			v->drift = rng.range(0.0f, dsp::k_two_pi);
			v->drift_step = dsp::k_two_pi * k_block_seconds / rng.range(17.0f, 37.0f);
		}

		// A part moves to `note`: the note it played fades and the new one swells in a moment later. A note the chords share is held. A
		// step (a second) and any move of the bass do not overlap: the old note is nearly gone when the new one starts (two notes a step
		// apart would rub, and two bass notes beat).
		void set_part(int part, int note)
		{
			const int old = notes[part];

			if (old == note)
			{
				return;
			}

			const bool apart = old != 0 && (part == 0 || std::abs(note - old) <= 2);

			for (voice& v : voices)
			{
				if (v.active && v.part == part)
				{
					let_go(v, apart ? rng.range(2.0f, 2.8f) : rng.range(st.release_min, st.release_max));
				}
			}

			const float wait = old == 0 ? rng.range(0.0f, 2.5f) : apart ? rng.range(1.5f, 2.5f) : rng.range(0.0f, 2.0f);
			start_voice(part, note, wait);
			notes[part] = note;
		}

		// The upper voices' notes for the chord `pcs`: each voice to a near note of the chord, the chord's notes covered, no two voices on
		// the same note or a semitone apart, the voices neither crowded nor spread too far, pulled to the middle of their range. Every
		// choice within a fifth of where each voice is gets a cost; the cheapest wins (a little chance mixed in, so that equal choices vary).
		void voice_lead(const int* pcs, int count, int bass, int* result)
		{
			const int n = st.upper;
			int from[k_max_upper];

			for (int i = 0; i < n; i++)
			{
				// The first chord is looked for around the middle (with four voices: D3 F#3 A3 D4 for the first style).
				static constexpr int k_first[k_max_upper] = {-4, 0, 3, 8};
				const int first = n == 4 ? st.centre + k_first[i] : st.centre + (i * 2 - (n - 1)) * 3;
				from[i] = notes[i + 1] ? notes[i + 1] : first;
			}

			int cand[k_max_upper][12];
			int ncand[k_max_upper] = {};

			for (int i = 0; i < n; i++)
			{
				for (int m = std::max(st.upper_low, from[i] - 7); m <= std::min(st.upper_high, from[i] + 7) && ncand[i] < 12; m++)
				{
					for (int t = 0; t < count; t++)
					{
						if (pitch_class(m) == pcs[t])
						{
							cand[i][ncand[i]++] = m;
							break;
						}
					}
				}
			}

			float best = 1e9f;
			int pick[k_max_upper] = {};
			int idx[k_max_upper] = {};

			// Every combination in order (at most 12^4, in practice about 4^4).
			while (true)
			{
				bool valid = true;
				int v[k_max_upper] = {};

				for (int i = 0; i < n; i++)
				{
					if (ncand[i] == 0)
					{
						valid = false;
						break;
					}

					v[i] = cand[i][idx[i]];

					if (i > 0 && v[i] <= v[i - 1])
					{
						valid = false;
					}
				}

				if (valid)
				{
					float cost = 0.0f;
					int sum = 0;

					for (int i = 0; i < n; i++)
					{
						cost += static_cast<float>(std::abs(v[i] - from[i]));
						sum += v[i];
					}

					// The chord's notes that no upper voice plays (the bass plays the root), and the notes played twice.
					for (int t = 0; t < count; t++)
					{
						int times = 0;

						for (int i = 0; i < n; i++)
						{
							times += pitch_class(v[i]) == pcs[t] ? 1 : 0;
						}

						cost += times > 1 ? 2.5f * static_cast<float>(times - 1) : 0.0f;

						if (times == 0 && pcs[t] != pitch_class(bass))
						{
							cost += 3.0f;
						}
					}

					for (int i = 1; i < n; i++)
					{
						const int gap = v[i] - v[i - 1];
						// A whole step below A3 beats roughly (two notes 20 Hz apart), and a third below E3 is mud: low down, the voices stand apart.
						cost += gap == 1 ? 12.0f : gap == 2 ? (v[i - 1] < 57 ? 6.0f : v[i - 1] < 64 ? 1.5f : 0.0f) : 0.0f;
						cost += v[i - 1] < 52 && gap < 5 ? 3.0f : 0.0f;
					}

					const int span = v[n - 1] - v[0];
					cost += span < (n > 2 ? 10 : 5) ? 3.0f : span > 26 ? 3.0f : 0.0f;
					// The lowest voice an octave or more over the bass, and below A3 not a second, seventh or ninth from it (it beats against the
					// bass's harmonics: the bass stays clear).
					const int over = (v[0] - bass) % 12;
					cost += v[0] - bass < 12 ? 14.0f : 0.0f;
					cost += v[0] < 57 && (over == 1 || over == 2 || over == 10 || over == 11) ? 6.0f : 0.0f;
					// A pull to the middle, stronger the further they are, or over an hour they wander to an edge.
					const float off = static_cast<float>(sum) / static_cast<float>(n) - static_cast<float>(st.centre);
					cost += 0.12f * off * off;
					cost += rng.range(0.0f, 0.8f);

					if (cost < best)
					{
						best = cost;
						std::copy(v, v + n, pick);
					}
				}

				// The next combination.
				int i = n - 1;

				while (i >= 0 && ++idx[i] >= std::max(ncand[i], 1))
				{
					idx[i] = 0;
					i--;
				}

				if (i < 0)
				{
					break;
				}
			}

			if (best >= 1e9f)
			{
				// Nothing fits (it does not happen with these ranges): the voices keep their notes.
				std::copy(from, from + n, pick);
			}

			std::copy(pick, pick + n, result);
		}

		void next_chord()
		{
			int from_root = 0;

			if (chord >= 0)
			{
				from_root = k_chords[chord].root;

				// Now and then the music crosses to the other key, on a chord the two keys share.
				if (st.keys[0] != st.keys[1] && ++chords_in_key >= key_stay)
				{
					const int other = key == st.keys[0] ? st.keys[1] : st.keys[0];
					const chord_def& c = k_chords[chord];
					const int root_there = pitch_class(key + c.root - other);
					bool shared = root_there == 0 || root_there == 2 || root_there == 5 || root_there == 7 || root_there == 9;

					for (int i = 0; i < c.count && shared; i++)
					{
						shared = in_major_scale(key + c.tones[i], other);
					}

					if (shared)
					{
						key = other;
						from_root = root_there;
						chords_in_key = 0;
						key_stay = st.key_stay_min + rng.below(st.key_stay_span);
					}
				}
			}

			// The next chord, by the moves' weights (not the same chord again).
			float total = 0.0f;
			float weights[k_chord_count];

			for (int i = 0; i < k_chord_count; i++)
			{
				const bool first = chord < 0;
				const bool allowed = (st.chords >> i) & 1u;
				weights[i] = !allowed ? 0.0f : first ? (((st.first_roots >> k_chords[i].root) & 1u) ? 1.0f : 0.0f) : move_weight(st, from_root, k_chords[i].root);

				if (!first && i == chord && from_root == k_chords[chord].root)
				{
					weights[i] = 0.0f;
				}

				total += weights[i];
			}

			float pick = rng.uniform() * total;
			int next = chord >= 0 ? chord : 0;

			for (int i = 0; i < k_chord_count; i++)
			{
				if (pick < weights[i])
				{
					next = i;
					break;
				}

				pick -= weights[i];
				next = weights[i] > 0.0f ? i : next;
			}

			chord = next;
			const chord_def& c = k_chords[chord];
			int pcs[5];

			for (int i = 0; i < c.count; i++)
			{
				pcs[i] = pitch_class(key + c.tones[i]);
			}

			if (st.pad)
			{
				// The bass: the root, or (a pedal) the note it holds when that is in the new chord too.
				int bass = st.bass_low + pitch_class(key + c.root - st.bass_low);

				if (notes[0] != 0 && chord_has(notes[0]) && rng.chance(st.pedal))
				{
					bass = notes[0];
				}

				int upper[k_max_upper];
				voice_lead(pcs, c.count, bass, upper);
				set_part(0, bass);

				for (int i = 0; i < st.upper; i++)
				{
					set_part(i + 1, upper[i]);
				}
			}

			// The shimmer's notes that are not in the new chord fade.
			for (glint& g : glints)
			{
				if (g.active && !chord_has(g.note))
				{
					g.releasing = true;
					g.release = std::min(g.release, 3.0f);
				}
			}

			until_change = rng.range(st.chord_min, st.chord_max);
		}

		void start_glint()
		{
			int playing = 0;
			glint* slot = nullptr;

			for (glint& g : glints)
			{
				playing += g.active && !g.releasing ? 1 : 0;
				slot = !g.active && !slot ? &g : slot;
			}

			if (chord < 0 || playing >= st.glints || !slot)
			{
				return;
			}

			const chord_def& c = k_chords[chord];
			int note = st.glint_low + pitch_class(key + c.tones[rng.below(c.count)] - st.glint_low);

			if (note + 12 <= st.glint_high && rng.chance(0.35f))
			{
				note += 12;
			}

			for (const glint& g : glints)
			{
				if (g.active && g.note == note)
				{
					return;
				}
			}

			*slot = glint{};
			slot->active = true;
			slot->note = note;
			slot->step = dsp::phase_step(dsp::midi_hz(static_cast<float>(note)), k_rate);
			slot->attack = rng.range(st.glint_attack_min, st.glint_attack_max);
			slot->hold = rng.range(1.0f, 4.0f);
			slot->release = rng.range(4.0f, 7.0f);
			slot->gain = rng.range(st.glint_gain_min, st.glint_gain_max);
			dsp::pan_gains(rng.range(-0.7f, 0.7f), slot->l, slot->r);
		}

		void add_pluck(int note, float velocity)
		{
			pluck* p = nullptr;

			for (pluck& c : plucks)
			{
				if (!c.active)
				{
					p = &c;
					break;
				}
			}

			if (!p)
			{
				return;
			}

			*p = pluck{};
			p->active = true;
			const float hz = dsp::midi_hz(static_cast<float>(note));
			const float decay = rng.range(0.9f, 1.3f); // seconds to 1/e
			static constexpr float k_ratio[3] = {1.0f, 2.0f, 3.0f}, k_gain[3] = {1.0f, 0.3f, 0.08f}, k_decay[3] = {1.0f, 0.45f, 0.25f};

			for (int k = 0; k < 3; k++)
			{
				p->step[k] = dsp::phase_step(hz * k_ratio[k], k_rate);
				p->gain[k] = st.pluck_gain * velocity * k_gain[k];
				p->decay[k] = decay * k_decay[k];
			}

			dsp::pan_gains(rng.range(-0.5f, 0.5f), p->l, p->r);
		}

		// A note of the chord in the keys' range (not the one struck last), and now and then a second one under it.
		void start_pluck()
		{
			if (chord < 0)
			{
				return;
			}

			const chord_def& c = k_chords[chord];
			int note = 0;

			for (int tries = 0; tries < 3 && (note == 0 || note == last_pluck); tries++)
			{
				note = st.pluck_low + pitch_class(key + c.tones[rng.below(c.count)] - st.pluck_low);
				note += note + 12 <= st.pluck_high && rng.chance(0.5f) ? 12 : 0;
			}

			add_pluck(note, rng.range(0.6f, 1.0f));
			last_pluck = note;

			if (rng.chance(0.25f))
			{
				// The nearest note of the chord a third or more below it.
				for (int below = note - 3; below >= note - 9 && below >= st.pluck_low; below--)
				{
					if (chord_has(below))
					{
						add_pluck(below, rng.range(0.45f, 0.75f));
						break;
					}
				}
			}
		}

		void start_wave()
		{
			wave* w = nullptr;

			for (wave& c : swells)
			{
				if (!c.active)
				{
					w = &c;
					break;
				}
			}

			if (!w)
			{
				return;
			}

			*w = wave{};
			w->active = true;
			w->rise = rng.range(2.5f, 4.0f);
			w->hold = rng.range(0.5f, 1.2f);
			w->wash = rng.range(2.5f, 4.0f);
			w->crest = rng.range(900.0f, 1600.0f);
			w->gain = st.wave_gain * rng.range(0.7f, 1.0f); // waves of every size
			wave_place = std::clamp(wave_place + rng.range(-0.3f, 0.3f), -0.5f, 0.5f);
			dsp::pan_gains(wave_place, w->l, w->r);
		}

		void run_voice(voice& v, float brightness)
		{
			if (v.wait > 0.0f)
			{
				v.wait -= k_block_seconds;

				if (v.wait > 0.0f)
				{
					return;
				}
			}

			if (v.releasing)
			{
				v.env *= std::exp(-5.0f * k_block_seconds / v.release);

				if (v.env < 1e-4f)
				{
					v.active = false;
					return;
				}
			}
			else
			{
				v.age += k_block_seconds;
				v.env = dsp::smoothstep(v.age / v.attack);
			}

			v.sway += v.sway_step;
			v.drift += v.drift_step;
			v.sway -= v.sway > dsp::k_two_pi ? dsp::k_two_pi : 0.0f;
			v.drift -= v.drift > dsp::k_two_pi ? dsp::k_two_pi : 0.0f;

			const float level = v.env * v.gain * (1.0f + 0.1f * std::sin(v.sway));
			const float cutoff = std::clamp(v.hz * std::exp2(st.cut_base + st.cut_range * brightness + v.bright + 0.3f * std::sin(v.drift)), 140.0f, st.cut_max);
			v.left.set(cutoff, st.q, k_rate);
			v.right.set_like(v.left);

			const dsp::wave_table& w = *table;
			float g = v.level;
			const float dg = (level - v.level) / static_cast<float>(k_block);

			for (unsigned k = 0; k < k_block; k++)
			{
				g += dg;
				const float a = dsp::read(w, v.phase_a);
				const float b = dsp::read(w, v.phase_b);
				v.phase_a += v.step_a;
				v.phase_b += v.step_b;
				pad_l[k] += v.left.low(a * v.al + b * v.bl) * g;
				pad_r[k] += v.right.low(a * v.ar + b * v.br) * g;
			}

			v.level = level;
		}

		void run_glint(glint& g)
		{
			g.age += k_block_seconds;

			if (!g.releasing && g.age >= g.attack + g.hold)
			{
				g.releasing = true;
			}

			if (g.releasing)
			{
				g.env *= std::exp(-5.0f * k_block_seconds / g.release);

				if (g.env < 1e-4f)
				{
					g.active = false;
					return;
				}
			}
			else
			{
				g.env = dsp::smoothstep(g.age / g.attack);
			}

			const float level = g.env * g.gain;
			float a = g.level;
			const float da = (level - g.level) / static_cast<float>(k_block);

			for (unsigned k = 0; k < k_block; k++)
			{
				a += da;
				const float s = dsp::read(waves.sine, g.phase) * a;
				g.phase += g.step;
				glint_l[k] += s * g.l;
				glint_r[k] += s * g.r;
			}

			g.level = level;
		}

		void run_pluck(pluck& p)
		{
			p.age += k_block_seconds;
			const float rise = std::min(1.0f, p.age / 0.005f);
			float level[3], step[3];

			for (int h = 0; h < 3; h++)
			{
				level[h] = p.gain[h] * rise * std::exp(-p.age / p.decay[h]);
				step[h] = (level[h] - p.level[h]) / static_cast<float>(k_block);
			}

			if (p.age > 0.1f && level[0] < st.pluck_gain * 1e-4f)
			{
				p.active = false;
				return;
			}

			float a0 = p.level[0], a1 = p.level[1], a2 = p.level[2];

			for (unsigned k = 0; k < k_block; k++)
			{
				a0 += step[0];
				a1 += step[1];
				a2 += step[2];
				const float s = dsp::read(waves.sine, p.phase[0]) * a0 + dsp::read(waves.sine, p.phase[1]) * a1 + dsp::read(waves.sine, p.phase[2]) * a2;
				p.phase[0] += p.step[0];
				p.phase[1] += p.step[1];
				p.phase[2] += p.step[2];
				pluck_l[k] += s * p.l;
				pluck_r[k] += s * p.r;
			}

			std::copy(level, level + 3, p.level);
		}

		void run_wave(wave& w)
		{
			w.age += k_block_seconds;
			float env = 1.0f;

			if (w.age < w.rise)
			{
				// The swell gathers (a quarter sine, squared: it starts slowly and comes on).
				const float s = std::sin(0.5f * dsp::k_pi * w.age / w.rise);
				env = s * s;
			}
			else if (w.age > w.rise + w.hold)
			{
				env = std::exp(-(w.age - w.rise - w.hold) / w.wash);

				if (env < 1e-3f)
				{
					w.active = false;
					return;
				}
			}

			// Brighter at the crest, darker as it washes back: the cutoff follows the swell a little faster than the level does.
			w.left.set(220.0f + (w.crest - 220.0f) * env * std::sqrt(env), 0.55f, k_rate);
			w.right.set_like(w.left);
			const float level = env * w.gain;
			float g = w.level;
			const float dg = (level - w.level) / static_cast<float>(k_block);
			constexpr float hp = 0.00782f; // a one-pole at 60 Hz

			for (unsigned k = 0; k < k_block; k++)
			{
				g += dg;
				w.source_l = w.source_l * 0.998f + 0.025f * noise.bipolar();
				w.source_r = w.source_r * 0.998f + 0.025f * noise.bipolar();
				// (its rare tall spikes rounded off, as the wash's: about 2.2 times its RMS and up)
				float l = round_peak(w.left.low(w.source_l) * 1.25f) * 0.8f;
				float r = round_peak(w.right.low(w.source_r) * 1.25f) * 0.8f;
				w.low_l += hp * (l - w.low_l);
				w.low_r += hp * (r - w.low_r);
				l -= w.low_l;
				r -= w.low_r;
				wave_l[k] += l * g * w.l;
				wave_r[k] += r * g * w.r;
			}

			w.level = level;
		}

		// The brown noise's rare tall peaks rounded off (above 2.3 times its RMS, about one sample in fifty): noise stays noise, and they do
		// not eat the headroom the interface's sounds need.
		// The music's own rare peaks (0.5 of its level, 0.1 at Low) rounded off towards 0.7.
		static float round_output(float x)
		{
			constexpr float knee = 0.5f, top = 0.7f;
			const float a = std::fabs(x);
			return a <= knee ? x : std::copysign(knee + (top - knee) * std::tanh((a - knee) / (top - knee)), x);
		}

		static float round_peak(float x)
		{
			constexpr float knee = 0.25f, top = 0.35f;
			const float a = std::fabs(x);
			return a <= knee ? x : std::copysign(knee + (top - knee) * std::tanh((a - knee) / (top - knee)), x);
		}

		// The brown noise of a block: each side's white noise through a leaky integrator (a corner near 15 Hz, falling 6 dB an octave above
		// it), a one-pole low-pass (the hiss) and a one-pole high-pass at 45 Hz (the rumble), at a level that swells by a decibel or so with
		// two slow waves of 41 and 67 seconds.
		void run_brown()
		{
			const float swell = 1.0f + 0.08f * std::sin(dsp::k_two_pi * time / 41.0f + brown_phase[0]) + 0.05f * std::sin(dsp::k_two_pi * time / 67.0f + brown_phase[1]);
			const float level = st.brown_gain * swell;
			float g = brown_level;
			const float dg = (level - brown_level) / static_cast<float>(k_block);

			for (unsigned k = 0; k < k_block; k++)
			{
				g += dg;
				brown_l = brown_l * 0.998f + 0.025f * brown_left.bipolar();
				brown_r = brown_r * 0.998f + 0.025f * brown_right.bipolar();
				brown_lp_l += brown_lp * (brown_l - brown_lp_l);
				brown_lp_r += brown_lp * (brown_r - brown_lp_r);
				brown_hp_l += brown_hp * (brown_lp_l - brown_hp_l);
				brown_hp_r += brown_hp * (brown_lp_r - brown_hp_r);
				brown_out_l[k] = round_peak(brown_lp_l - brown_hp_l) * g;
				brown_out_r[k] = round_peak(brown_lp_r - brown_hp_r) * g;
			}

			brown_level = level;
		}

		void make_block()
		{
			time += k_block_seconds;
			until_change -= k_block_seconds;

			if (until_change <= 0.0f)
			{
				next_chord();
			}

			if (st.glints > 0)
			{
				until_glint -= k_block_seconds;

				if (until_glint <= 0.0f)
				{
					start_glint();
					until_glint = rng.range(st.glint_every_min, st.glint_every_max);
				}
			}

			if (st.pluck_every_min > 0.0f)
			{
				until_pluck -= k_block_seconds;

				if (until_pluck <= 0.0f)
				{
					start_pluck();
					until_pluck = rng.range(st.pluck_every_min, st.pluck_every_max);
				}
			}

			if (st.wave_every_min > 0.0f)
			{
				until_wave -= k_block_seconds;

				if (until_wave <= 0.0f)
				{
					start_wave();
					until_wave = rng.range(st.wave_every_min, st.wave_every_max);
				}
			}

			// How open the filters are: three slow waves of 53, 89 and 149 seconds, so the brightness comes back the same only after hours.
			const float brightness = std::clamp(st.bright_centre + st.bright_depth * (0.2f * std::sin(dsp::k_two_pi * time / 53.0f + bright_phase[0]) +
				0.14f * std::sin(dsp::k_two_pi * time / 89.0f + bright_phase[1]) + 0.1f * std::sin(dsp::k_two_pi * time / 149.0f + bright_phase[2])), 0.05f, 0.95f);

			std::memset(pad_l, 0, sizeof(pad_l));
			std::memset(pad_r, 0, sizeof(pad_r));
			std::memset(glint_l, 0, sizeof(glint_l));
			std::memset(glint_r, 0, sizeof(glint_r));
			std::memset(pluck_l, 0, sizeof(pluck_l));
			std::memset(pluck_r, 0, sizeof(pluck_r));
			std::memset(wave_l, 0, sizeof(wave_l));
			std::memset(wave_r, 0, sizeof(wave_r));

			if (st.brown_gain > 0.0f)
			{
				run_brown();
			}

			for (voice& v : voices)
			{
				if (v.active)
				{
					run_voice(v, brightness);
				}
			}

			for (glint& g : glints)
			{
				if (g.active)
				{
					run_glint(g);
				}
			}

			for (pluck& p : plucks)
			{
				if (p.active)
				{
					run_pluck(p);
				}
			}

			for (wave& w : swells)
			{
				if (w.active)
				{
					run_wave(w);
				}
			}

			const bool noisy = st.brown_gain > 0.0f || st.wave_every_min > 0.0f;

			for (unsigned k = 0; k < k_block; k++)
			{
				float in_l = pad_l[k] * st.send_pad + glint_l[k] * k_send_glint + pluck_l[k] * k_send_pluck + wave_l[k] * k_send_wave;
				float in_r = pad_r[k] * st.send_pad + glint_r[k] * k_send_glint + pluck_r[k] * k_send_pluck + wave_r[k] * k_send_wave;

				if (low_cut > 0.0f)
				{
					// The lows stay out of the room: a long room keeps an old bass note ringing under the new one, and the two beat.
					cut_l += low_cut * (in_l - cut_l);
					cut_r += low_cut * (in_r - cut_r);
					in_l -= cut_l;
					in_r -= cut_r;
				}

				float wl, wr;
				room.process(in_l, in_r, wl, wr);
				out[k * 2] = (pad_l[k] * st.dry_pad + glint_l[k] * k_dry_glint + pluck_l[k] * k_dry_pluck + wave_l[k] * k_dry_wave + wl * st.wet) * st.scale;
				out[k * 2 + 1] = (pad_r[k] * st.dry_pad + glint_r[k] * k_dry_glint + pluck_r[k] * k_dry_pluck + wave_r[k] * k_dry_wave + wr * st.wet) * st.scale;
				out[k * 2] += brown_out_l[k] * st.scale;
				out[k * 2 + 1] += brown_out_r[k] * st.scale;

				if (noisy)
				{
					// Noise sums to a Gaussian: its rarest peaks (from about 3.5 times its RMS) rounded off, so they never eat the sounds' headroom.
					out[k * 2] = round_output(out[k * 2]);
					out[k * 2 + 1] = round_output(out[k * 2 + 1]);
				}
			}

			out_pos = 0;
		}
	};

	ambience::ambience(uint32_t seed, int style)
		: m(std::make_unique<state>(seed, style))
	{
	}

	ambience::~ambience() = default;

	int ambience::styles()
	{
		return k_style_count;
	}

	const char* ambience::style_name(int style)
	{
		return style >= 0 && style < k_style_count ? k_styles[style].name : "";
	}

	void ambience::render(float* out, unsigned frames)
	{
		while (frames > 0)
		{
			if (m->out_pos >= k_block)
			{
				m->make_block();
			}

			const unsigned n = std::min(frames, k_block - m->out_pos);
			std::memcpy(out, m->out + m->out_pos * 2, sizeof(float) * n * 2);
			out += n * 2;
			frames -= n;
			m->out_pos += n;
		}
	}

	std::string ambience::describe() const
	{
		static const char* const degrees[k_chord_count] = {"I add9", "I maj7", "I 6/9", "ii7", "ii9", "IV maj7", "IV add9", "IV maj9", "V sus2", "V sus4",
			"vi7", "vi9"};
		static const char* const names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
		const auto note = [](int n) { return std::string(names[pitch_class(n)]) + std::to_string(n / 12 - 1); };

		if (m->chord < 0)
		{
			return "(no chord yet)";
		}

		std::string text = std::string(names[m->key]) + " major, " + degrees[m->chord] + ": ";

		if (!m->st.pad)
		{
			return text + "(no pad)";
		}

		text += note(m->notes[0]) + " |";

		for (int i = 1; i <= m->st.upper; i++)
		{
			text += " " + note(m->notes[i]);
		}

		return text;
	}
}
