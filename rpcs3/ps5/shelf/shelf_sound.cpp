// RPCS3-PS5 launcher ("the shelf"): the interface's sounds and the launcher's mix (see shelf_sound.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_sound.h"

#include "shelf_ambience.h"
#include "shelf_dsp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <mutex>

namespace shelf
{
	namespace
	{
		constexpr float k_rate = static_cast<float>(k_sound_rate);

		// The notes (Hz): E major's pentatonic, E F# G# B C#, the notes both keys of the background music share (shelf_ambience.cpp). An octave
		// lower than the first set (owner, 2026-10-19: "less shrill, with bassier notes").
		constexpr float E3 = 164.81f, Fs3 = 185.0f, B3 = 246.94f;
		constexpr float Cs4 = 277.18f, E4 = 329.63f, Fs4 = 369.99f, Gs4 = 415.3f, B4 = 493.88f;
		constexpr float Cs5 = 554.37f, E5 = 659.26f, Gs5 = 830.61f, B5 = 987.77f;

		// A mode of something struck: a sine that starts within `attack` (a raised cosine, so it never clicks) and dies away (`decay`, the
		// time to 1/e); its pitch starts `glide` away (a fraction: -0.03 is 3 % flat) and settles within `glide_time` (to 1/e).
		struct partial
		{
			float start; // seconds
			float hz;
			float gain;
			float decay;
			float attack;
			float glide;
			float glide_time;
			float pan; // -1 left to 1 right
		};

		// A breath of noise through a band-pass whose centre moves from `from_hz` to `to_hz` while it sounds; `width` 0 is the same noise
		// on both sides, 1 two different ones.
		struct breath
		{
			float start;
			float from_hz;
			float to_hz;
			float q;
			float gain;
			float attack;
			float decay;
			float width;
		};

		struct recipe
		{
			float length;    // seconds
			float peak;      // the level the loudest sample is brought to
			float room;      // how much of the room is heard
			float room_time; // the room's ring, seconds to -60 dB
			std::vector<partial> partials;
			std::vector<breath> breaths;
		};

		// A note of glass: the fundamental and a small struck bar's next two modes (2.76 and 5.40 times the pitch), which die away much
		// sooner and give the ring its glassiness (`shine` scales them). Soft: the modes are quiet and the attack takes 2.5 ms.
		void glass(recipe& r, float start, float hz, float gain, float decay, float pan, float glide = 0.0f, float glide_time = 0.01f, float shine = 1.0f)
		{
			r.partials.push_back({start, hz, gain, decay, 0.0025f, glide, glide_time, pan});
			r.partials.push_back({start, hz * 2.756f, gain * 0.10f * shine, decay * 0.3f, 0.0016f, glide, glide_time, pan * 0.6f});
			r.partials.push_back({start, hz * 5.404f, gain * 0.025f * shine, decay * 0.12f, 0.0010f, glide, glide_time, -pan * 0.4f});
		}

		// A soft low tone under a note: its body.
		void body(recipe& r, float start, float hz, float gain, float decay)
		{
			r.partials.push_back({start, hz, gain, decay, 0.0030f, 0.0f, 0.01f, 0.0f});
		}

		// A knock of something hollow: odd harmonics, quickly gone.
		void knock(recipe& r, float start, float hz, float gain, float decay, float pan, float glide)
		{
			r.partials.push_back({start, hz, gain, decay, 0.0030f, glide, 0.008f, pan});
			r.partials.push_back({start, hz * 3.0f, gain * 0.2f, decay * 0.45f, 0.0025f, glide, 0.008f, pan});
			r.partials.push_back({start, hz * 5.0f, gain * 0.06f, decay * 0.25f, 0.0020f, glide, 0.008f, pan});
		}

		// The sounds (ui::sound's order).
		recipe glass_recipe(int index)
		{
			recipe r{};

			switch (index)
			{
			case 0: // tick: moving in a column. G#5 with the ring of glass, G#4 under it for body, a touch of low noise for the edge
				r = {0.10f, 0.19f, 0.05f, 0.25f, {}, {}};
				glass(r, 0.0f, Gs5, 1.0f, 0.010f, 0.0f);
				body(r, 0.0f, Gs4, 0.45f, 0.009f);
				r.breaths.push_back({0.0f, 1600.0f, 1600.0f, 0.7f, 0.08f, 0.0008f, 0.0015f, 0.3f});
				break;
			case 1: // tab: between categories. Lower (C#5), a little longer, with a breath of air sweeping up (0.9 to 2.2 kHz), wider in the stereo
				r = {0.18f, 0.19f, 0.08f, 0.35f, {}, {}};
				glass(r, 0.0f, Cs5, 1.0f, 0.016f, 0.0f, -0.02f, 0.006f);
				body(r, 0.0f, Cs4, 0.4f, 0.012f);
				r.breaths.push_back({0.0f, 900.0f, 2200.0f, 0.9f, 0.3f, 0.006f, 0.024f, 0.9f});
				break;
			case 2: // select: E5 then B5, a fifth up, each sliding into its pitch, with E4 under them
				r = {0.60f, 0.21f, 0.12f, 0.7f, {}, {}};
				glass(r, 0.0f, E5, 1.0f, 0.085f, -0.15f, -0.03f, 0.008f);
				glass(r, 0.055f, B5, 0.85f, 0.13f, 0.15f, -0.02f, 0.008f);
				body(r, 0.0f, E4, 0.4f, 0.06f);
				r.breaths.push_back({0.0f, 2500.0f, 2500.0f, 1.2f, 0.04f, 0.0015f, 0.004f, 0.6f});
				break;
			case 3: // back: B4 then F#4, a fourth down, duller, B3 under them
				r = {0.32f, 0.18f, 0.08f, 0.45f, {}, {}};
				glass(r, 0.0f, B4, 1.0f, 0.04f, 0.12f, 0.02f, 0.01f, 0.6f);
				glass(r, 0.05f, Fs4, 0.9f, 0.06f, -0.12f, 0.015f, 0.01f, 0.5f);
				body(r, 0.0f, B3, 0.3f, 0.035f);
				break;
			case 4: // open: a breath that swells upwards (0.6 to 1.8 kHz), and C#5 and G#5 ringing out of it over C#4
				r = {0.60f, 0.18f, 0.13f, 0.8f, {}, {}};
				r.breaths.push_back({0.0f, 600.0f, 1800.0f, 1.1f, 0.45f, 0.030f, 0.05f, 1.0f});
				glass(r, 0.02f, Cs5, 0.7f, 0.09f, -0.2f, -0.03f, 0.012f);
				glass(r, 0.065f, Gs5, 0.6f, 0.12f, 0.2f, -0.02f, 0.012f);
				body(r, 0.02f, Cs4, 0.3f, 0.06f);
				break;
			case 5: // denied: two dull knocks, F#3 then E3
				r = {0.32f, 0.20f, 0.04f, 0.25f, {}, {}};
				knock(r, 0.0f, Fs3, 1.0f, 0.03f, 0.0f, 0.04f);
				knock(r, 0.11f, E3, 0.85f, 0.035f, 0.0f, 0.04f);
				break;
			default:
				break;
			}

			return r;
		}

		// The room the sounds ring in: lines of 5 to 24 ms, a small space, its highs damped above 4.5 kHz.
		constexpr std::array<int, dsp::room::k_lines> k_sound_room = {241, 353, 467, 593, 719, 857, 983, 1129};

		// The background music's levels (set_music 1 and 2) over its own (shelf_ambience.h): about -34 and -28 dBFS.
		constexpr float k_music_low = 0.2f;
		constexpr float k_music_medium = 0.4f;
		constexpr float k_music_fade_in = 4.0f;  // seconds
		constexpr float k_music_fade_out = 1.5f;
		constexpr float k_music_glide = 0.6f;    // a change of level, seconds (to 1/e)
		constexpr float k_sounds_fade_out = 0.05f;
	}

	std::vector<float> render_sound(int index, float pitch)
	{
		if (index < 0 || index >= k_sound_count)
		{
			return {};
		}

		recipe r = glass_recipe(index);

		// Every pitch scaled (render-sounds' comparison an octave lower), the noise's bands with it.
		for (partial& p : r.partials)
		{
			p.hz *= pitch;
		}

		for (breath& b : r.breaths)
		{
			b.from_hz *= pitch;
			b.to_hz *= pitch;
		}

		const size_t frames = static_cast<size_t>(r.length * k_rate);
		std::vector<float> dry(frames * 2, 0.0f);

		for (const partial& p : r.partials)
		{
			if (p.hz * (1.0f + std::max(p.glide, 0.0f)) > 20000.0f)
			{
				continue;
			}

			float left, right;
			dsp::pan_gains(p.pan, left, right);

			for (size_t i = static_cast<size_t>(p.start * k_rate); i < frames; i++)
			{
				const float t = static_cast<float>(i) / k_rate - p.start;
				const float rise = t < p.attack ? 0.5f - 0.5f * std::cos(dsp::k_pi * t / p.attack) : 1.0f;
				const float envelope = rise * std::exp(-t / p.decay);

				if (t > p.attack && envelope < 1e-5f)
				{
					break;
				}

				// The phase of a pitch that starts `glide` away and settles exponentially: its integral, so it never drifts.
				const float phase = dsp::k_two_pi * p.hz * (t + p.glide * p.glide_time * (1.0f - std::exp(-t / p.glide_time)));
				const float s = std::sin(phase) * envelope * p.gain;
				dry[i * 2] += s * left;
				dry[i * 2 + 1] += s * right;
			}
		}

		dsp::random noise(0x5eed0000u + static_cast<uint32_t>(index) * 7919u);

		for (const breath& b : r.breaths)
		{
			dsp::svf fl, fr;
			const float sweep = b.attack + 2.0f * b.decay;

			for (size_t i = static_cast<size_t>(b.start * k_rate); i < frames; i++)
			{
				const float t = static_cast<float>(i) / k_rate - b.start;
				const float rise = t < b.attack ? 0.5f - 0.5f * std::cos(dsp::k_pi * t / b.attack) : 1.0f;
				const float envelope = rise * std::exp(-t / b.decay);

				if (t > b.attack && envelope < 1e-5f)
				{
					break;
				}

				if ((i & 15) == 0)
				{
					const float centre = b.from_hz * std::pow(b.to_hz / b.from_hz, std::min(1.0f, t / sweep));
					fl.set(centre, b.q, k_rate);
					fr.set_like(fl);
				}

				const float n1 = noise.bipolar();
				const float n2 = noise.bipolar();
				dry[i * 2] += fl.band(n1) * envelope * b.gain;
				dry[i * 2 + 1] += fr.band(n2 * b.width + n1 * (1.0f - b.width)) * envelope * b.gain;
			}
		}

		// The room, mixed in under the sound.
		std::vector<float> wet(frames * 2, 0.0f);
		dsp::room room(k_sound_room, k_rate, r.room_time, 4500.0f, 0.0f);

		for (size_t i = 0; i < frames; i++)
		{
			float l, rr;
			room.process(dry[i * 2], dry[i * 2 + 1], l, rr);
			wet[i * 2] = dry[i * 2] + l * r.room;
			wet[i * 2 + 1] = dry[i * 2 + 1] + rr * r.room;
		}

		// The last 10 ms fade to nothing, and the whole is brought to its level.
		const size_t fade = static_cast<size_t>(0.010f * k_rate);

		for (size_t i = 0; i < fade && i < frames; i++)
		{
			const float g = 0.5f - 0.5f * std::cos(dsp::k_pi * static_cast<float>(i) / static_cast<float>(fade));
			wet[(frames - 1 - i) * 2] *= g;
			wet[(frames - 1 - i) * 2 + 1] *= g;
		}

		float peak = 0.0f;

		for (const float s : wet)
		{
			peak = std::max(peak, std::fabs(s));
		}

		if (peak > 0.0f)
		{
			const float scale = std::min(r.peak, 0.35f) / peak;

			for (float& s : wet)
			{
				s *= scale;
			}
		}

		return wet;
	}

	struct sound_mixer::impl
	{
		struct voice
		{
			int index = 0;
			size_t position = 0; // in floats
		};

		static constexpr size_t k_max_voices = 8;

		impl(uint32_t seed, int music_style)
			: music(seed, music_style)
		{
			for (int i = 0; i < k_sound_count; i++)
			{
				sounds[static_cast<size_t>(i)] = render_sound(i);
			}

			voices.reserve(k_max_voices);
		}

		std::array<std::vector<float>, k_sound_count> sounds;
		std::mutex mutex;
		std::vector<voice> voices; // under the mutex
		ambience music;

		std::atomic<int> music_level{0};
		std::atomic<float> closing{0.0f}; // > 0: fading out to silence within that many seconds
		std::atomic<bool> restart_asked{false};
		std::atomic<bool> silent{false};
		std::atomic<uint64_t> grains{0};
		std::atomic<unsigned> longest_us{0};

		// The mixer thread's own.
		float fade = 0.0f;  // the music's fade, 0 to 1 (the curve's input)
		float level = 0.0f; // its level, gliding to the one asked for
		float gain = 0.0f;  // the music's gain at the end of the last grain
		float keys = 1.0f;  // the sounds' gain (1 but while fading out)
		float scratch[k_max_frames * 2] = {};
	};

	sound_mixer::sound_mixer(uint32_t seed, int music_style)
		: m(std::make_unique<impl>(seed, music_style))
	{
	}

	sound_mixer::~sound_mixer() = default;

	void sound_mixer::play(int index)
	{
		if (index < 0 || index >= k_sound_count || m->sounds[static_cast<size_t>(index)].empty())
		{
			return;
		}

		std::lock_guard lock(m->mutex);
		constexpr size_t just_started = static_cast<size_t>(0.025f * k_rate) * 2;

		for (const impl::voice& v : m->voices)
		{
			if (v.index == index && v.position < just_started)
			{
				return;
			}
		}

		if (m->voices.size() < impl::k_max_voices)
		{
			m->voices.push_back({index, 0});
		}
	}

	void sound_mixer::set_music(int level)
	{
		m->music_level = std::clamp(level, 0, 2);
	}

	void sound_mixer::fade_out(float seconds)
	{
		m->silent = false;
		m->closing = std::max(seconds, 0.01f);
	}

	bool sound_mixer::silent() const
	{
		return m->silent.load();
	}

	void sound_mixer::restart()
	{
		{
			std::lock_guard lock(m->mutex);
			m->voices.clear();
		}

		m->closing = 0.0f;
		m->silent = false;
		m->restart_asked = true;
	}

	uint64_t sound_mixer::grains() const
	{
		return m->grains.load();
	}

	unsigned sound_mixer::longest_music_grain_us() const
	{
		return m->longest_us.load();
	}

	void sound_mixer::mix(float* out, unsigned frames)
	{
		impl& s = *m;
		frames = std::min(frames, k_max_frames);
		std::memset(out, 0, sizeof(float) * frames * 2);

		if (s.restart_asked.exchange(false))
		{
			s.fade = 0.0f;
			s.gain = 0.0f;
			s.keys = 1.0f;
		}

		const float seconds = static_cast<float>(frames) / k_rate;
		const float closing = s.closing.load();
		const int want = s.music_level.load();

		// The music: its fade moves towards on or off, its level glides to the one asked for (Low and Medium), and the gain follows a
		// smooth curve of the fade.
		if (closing > 0.0f)
		{
			s.fade = std::max(0.0f, s.fade - seconds / closing);
		}
		else if (want > 0)
		{
			s.fade = std::min(1.0f, s.fade + seconds / k_music_fade_in);
			const float target = want == 1 ? k_music_low : k_music_medium;
			s.level += (target - s.level) * (1.0f - std::exp(-seconds / k_music_glide));
		}
		else
		{
			s.fade = std::max(0.0f, s.fade - seconds / k_music_fade_out);
		}

		const float gain = s.level * dsp::smoothstep(s.fade);

		if (gain > 0.0f || s.gain > 0.0f)
		{
			const auto start = std::chrono::steady_clock::now();
			s.music.render(s.scratch, frames);
			const float step = (gain - s.gain) / static_cast<float>(frames);
			float g = s.gain;

			for (unsigned i = 0; i < frames; i++)
			{
				g += step;
				out[i * 2] += s.scratch[i * 2] * g;
				out[i * 2 + 1] += s.scratch[i * 2 + 1] * g;
			}

			const unsigned us = static_cast<unsigned>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());

			if (us > s.longest_us.load(std::memory_order_relaxed))
			{
				s.longest_us = us;
			}
		}

		s.gain = gain;

		// The interface's sounds, over it.
		const float keys = closing > 0.0f ? std::max(0.0f, s.keys - seconds / k_sounds_fade_out) : 1.0f;

		{
			std::lock_guard lock(s.mutex);
			const float step = (keys - s.keys) / static_cast<float>(frames * 2);

			for (impl::voice& v : s.voices)
			{
				const std::vector<float>& samples = s.sounds[static_cast<size_t>(v.index)];
				const size_t n = std::min<size_t>(static_cast<size_t>(frames) * 2, samples.size() - v.position);
				float g = s.keys;

				for (size_t i = 0; i < n; i++)
				{
					g += step;
					out[i] += samples[v.position + i] * g;
				}

				v.position += n;
			}

			std::erase_if(s.voices, [&](const impl::voice& v) { return v.position >= s.sounds[static_cast<size_t>(v.index)].size(); });
		}

		s.keys = keys;

		// Several sounds at once must not clip.
		for (unsigned i = 0; i < frames * 2; i++)
		{
			out[i] = std::clamp(out[i], -0.9f, 0.9f);
		}

		s.silent = closing > 0.0f && gain <= 0.0f && keys <= 0.0f;
		s.grains.fetch_add(1, std::memory_order_relaxed);
	}
}
