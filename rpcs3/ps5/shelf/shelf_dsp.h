// RPCS3-PS5 launcher ("the shelf"): the small pieces of signal processing its sounds are made of (2026-10-19, AI-assisted): shelf_sound.cpp
// (the interface's sounds) and shelf_ambience.cpp (the background music) use them. A source of random numbers that gives the same numbers
// on every machine, a state-variable filter, a room (a feedback delay network) and the oscillators' wave tables. Nothing here allocates
// after it is made, so the console's mixer thread can run it.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace shelf::dsp
{
	constexpr float k_pi = 3.14159265358979323846f;
	constexpr float k_two_pi = 6.28318530717958647692f;

	// A tiny constant added where a signal goes round in a loop, so that a state dying away never reaches the denormal numbers (a slow path
	// of the console's CPU). It is 400 dB below the music.
	constexpr float k_denormal_guard = 1e-20f;

	// xorshift32 (G. Marsaglia): fast, and the same numbers for a seed on the console and on a PC.
	class random
	{
	public:
		explicit random(uint32_t seed)
			: m_state(seed ? seed : 0x2545f491u)
		{
		}

		uint32_t next()
		{
			m_state ^= m_state << 13;
			m_state ^= m_state >> 17;
			m_state ^= m_state << 5;
			return m_state;
		}

		// 0 to 1 (1 excluded)
		float uniform() { return static_cast<float>(next() >> 8) * (1.0f / 16777216.0f); }
		float range(float lo, float hi) { return lo + (hi - lo) * uniform(); }
		// -1 to 1
		float bipolar() { return uniform() * 2.0f - 1.0f; }
		// 0 to n - 1
		int below(int n) { return n > 0 ? static_cast<int>(next() % static_cast<uint32_t>(n)) : 0; }
		bool chance(float p) { return uniform() < p; }

	private:
		uint32_t m_state;
	};

	// The state-variable filter of the topology-preserving transform (A. Simper's form of V. Zavalishin's): a low-pass and a band-pass of the
	// same two states, stable at any cutoff and while the cutoff moves.
	class svf
	{
	public:
		void set(float cutoff, float q, float rate)
		{
			const float g = std::tan(k_pi * std::clamp(cutoff, 10.0f, rate * 0.45f) / rate);
			m_k = 1.0f / q;
			m_a1 = 1.0f / (1.0f + g * (g + m_k));
			m_a2 = g * m_a1;
			m_a3 = g * m_a2;
		}

		// The cutoff `other` was just set to, the state its own (the two sides of a stereo voice: one tangent for both).
		void set_like(const svf& other)
		{
			m_k = other.m_k;
			m_a1 = other.m_a1;
			m_a2 = other.m_a2;
			m_a3 = other.m_a3;
		}

		void run(float in, float& low, float& band)
		{
			const float v3 = in - m_ic2;
			const float v1 = m_a1 * m_ic1 + m_a2 * v3;
			const float v2 = m_ic2 + m_a2 * m_ic1 + m_a3 * v3;
			m_ic1 = 2.0f * v1 - m_ic1;
			m_ic2 = 2.0f * v2 - m_ic2;
			low = v2;
			band = v1;
		}

		float low(float in)
		{
			float l, b;
			run(in, l, b);
			return l;
		}

		// Its peak is 1 at the cutoff (the band-pass times k).
		float band(float in)
		{
			float l, b;
			run(in, l, b);
			return b * m_k;
		}

		void clear() { m_ic1 = m_ic2 = 0.0f; }

	private:
		float m_k = 1.41421356f;
		float m_a1 = 0.0f, m_a2 = 0.0f, m_a3 = 0.0f;
		float m_ic1 = 0.0f, m_ic2 = 0.0f;
	};

	// A room: a feedback delay network of eight lines (J.-M. Jot's). What comes out of the lines is mixed back into all of them by a
	// Hadamard matrix (sums and differences only); each line's gain sets how long the room rings (`seconds`, to -60 dB), and a one-pole
	// low-pass in each line lets the highs die sooner, as walls do. Four lines sway by a few samples (`sway`), slowly, so that no tone
	// rings in the room. Stereo in, stereo out (the left input feeds the even lines, the right the odd ones).
	class room
	{
	public:
		static constexpr int k_lines = 8;

		room(const std::array<int, k_lines>& lengths, float rate, float seconds, float damping_hz, float sway)
			: m_sway(sway)
		{
			for (int i = 0; i < k_lines; i++)
			{
				const int need = lengths[static_cast<size_t>(i)] + static_cast<int>(2.0f * sway) + 4;
				uint32_t size = 64;

				while (static_cast<int>(size) < need)
				{
					size <<= 1;
				}

				m_line[i].assign(size, 0.0f);
				m_mask[i] = size - 1;
				m_length[i] = static_cast<float>(lengths[static_cast<size_t>(i)]);
				m_gain[i] = std::pow(10.0f, -3.0f * m_length[i] / (seconds * rate));
			}

			m_damp = 1.0f - std::exp(-k_two_pi * damping_hz / rate);

			// The swaying lines' slow sines, as rotating pairs (no sine function a sample): periods of 3.1 to 7.3 seconds.
			const float periods[4] = {3.1f, 4.3f, 5.7f, 7.3f};

			for (int i = 0; i < 4; i++)
			{
				const float w = k_two_pi / (periods[i] * rate);
				m_rot_c[i] = std::cos(w);
				m_rot_s[i] = std::sin(w);
				m_osc_c[i] = std::cos(static_cast<float>(i) * 1.7f);
				m_osc_s[i] = std::sin(static_cast<float>(i) * 1.7f);
			}
		}

		void process(float in_l, float in_r, float& out_l, float& out_r)
		{
			float y[k_lines];

			for (int i = 0; i < k_lines; i++)
			{
				const std::vector<float>& line = m_line[i];
				float v;

				if (i < 4 && m_sway > 0.0f)
				{
					// A fractional delay: between the samples written d and d + 1 ago.
					const float d = m_length[i] + m_sway * (1.0f + m_osc_s[i]);
					const uint32_t whole = static_cast<uint32_t>(d);
					const float frac = d - static_cast<float>(whole);
					const float a = line[(m_write - whole) & m_mask[i]];
					const float b = line[(m_write - whole - 1) & m_mask[i]];
					v = a + (b - a) * frac;
				}
				else
				{
					v = line[(m_write - static_cast<uint32_t>(m_length[i])) & m_mask[i]];
				}

				m_state[i] += (v * m_gain[i] - m_state[i]) * m_damp;
				y[i] = m_state[i];
			}

			out_l = (y[0] + y[2] + y[4] + y[6]) * 0.5f;
			out_r = (y[1] + y[3] + y[5] + y[7]) * 0.5f;

			// The Hadamard matrix of order 8 in three rounds of sums and differences, scaled to keep the energy (1 / sqrt(8)).
			for (int step = 1; step < k_lines; step <<= 1)
			{
				for (int i = 0; i < k_lines; i += step << 1)
				{
					for (int j = i; j < i + step; j++)
					{
						const float a = y[j];
						const float b = y[j + step];
						y[j] = a + b;
						y[j + step] = a - b;
					}
				}
			}

			const float in[2] = {in_l + k_denormal_guard, in_r + k_denormal_guard};

			for (int i = 0; i < k_lines; i++)
			{
				m_line[i][m_write & m_mask[i]] = y[i] * 0.35355339f + in[i & 1];
			}

			m_write++;

			if (m_sway > 0.0f)
			{
				for (int i = 0; i < 4; i++)
				{
					const float c = m_osc_c[i] * m_rot_c[i] - m_osc_s[i] * m_rot_s[i];
					const float s = m_osc_s[i] * m_rot_c[i] + m_osc_c[i] * m_rot_s[i];
					m_osc_c[i] = c;
					m_osc_s[i] = s;
				}

				// The pairs are put back on the circle now and then (rounding would let them grow or shrink).
				if ((m_write & 1023u) == 0)
				{
					for (int i = 0; i < 4; i++)
					{
						const float r = 1.0f / std::sqrt(m_osc_c[i] * m_osc_c[i] + m_osc_s[i] * m_osc_s[i]);
						m_osc_c[i] *= r;
						m_osc_s[i] *= r;
					}
				}
			}
		}

	private:
		std::vector<float> m_line[k_lines];
		uint32_t m_mask[k_lines] = {};
		float m_length[k_lines] = {};
		float m_gain[k_lines] = {};
		float m_state[k_lines] = {};
		float m_damp = 1.0f;
		float m_sway = 0.0f;
		float m_rot_c[4] = {}, m_rot_s[4] = {};
		float m_osc_c[4] = {}, m_osc_s[4] = {};
		uint32_t m_write = 0;
	};

	// The oscillators' waves: one cycle in 2048 points, the first point again at the end (for the interpolation), read with a 32-bit phase.
	constexpr int k_table_bits = 11;
	constexpr uint32_t k_table_size = 1u << k_table_bits;
	using wave_table = std::array<float, k_table_size + 1>;

	struct wave_tables
	{
		wave_table sine;
		// A saw with only its first 24 harmonics, a little softer than 1/n: it does not alias up to 880 Hz (A5), above every note the
		// music plays with it, and the filters take it from there.
		wave_table soft_saw;
		// Rounder: 12 harmonics falling as 1/n^1.7 (up to 1.5 kHz notes).
		wave_table warm;
		// Lighter, for high notes: 8 harmonics as 1/n^1.3 (up to 2.4 kHz notes).
		wave_table light;
	};

	// Made the first time it is asked for (on the thread that makes the music, before the mixer thread runs it).
	inline const wave_tables& tables()
	{
		static const wave_tables t = []
		{
			wave_tables w{};

			// A wave of the first `count` harmonics at 1/n^`slope`, the last third fading out (a raised cosine, so the wave has no
			// ripple), brought to a peak of 1.
			const auto make = [](wave_table& table, int count, double slope)
			{
				const int full = count * 2 / 3;
				float peak = 0.0f;

				for (uint32_t n = 0; n <= k_table_size; n++)
				{
					const double x = 6.283185307179586 * static_cast<double>(n) / static_cast<double>(k_table_size);
					double s = 0.0;

					for (int k = 1; k <= count; k++)
					{
						const double taper = k <= full ? 1.0 : 0.5 + 0.5 * std::cos(3.141592653589793 * (k - full) / (count - full + 1));
						s += std::sin(k * x) * taper / std::pow(static_cast<double>(k), slope);
					}

					table[n] = static_cast<float>(s);
					peak = std::max(peak, std::fabs(table[n]));
				}

				for (float& s : table)
				{
					s /= peak;
				}
			};

			for (uint32_t n = 0; n <= k_table_size; n++)
			{
				w.sine[n] = static_cast<float>(std::sin(6.283185307179586 * static_cast<double>(n) / static_cast<double>(k_table_size)));
			}

			make(w.soft_saw, 24, 1.15);
			make(w.warm, 12, 1.7);
			make(w.light, 8, 1.3);
			return w;
		}();

		return t;
	}

	inline float read(const wave_table& table, uint32_t phase)
	{
		const uint32_t i = phase >> (32 - k_table_bits);
		const float frac = static_cast<float>(phase & ((1u << (32 - k_table_bits)) - 1u)) * (1.0f / static_cast<float>(1u << (32 - k_table_bits)));
		return table[i] + (table[i + 1] - table[i]) * frac;
	}

	// The phase step of a frequency at `rate`.
	inline uint32_t phase_step(float hz, float rate)
	{
		return static_cast<uint32_t>(static_cast<double>(hz) / static_cast<double>(rate) * 4294967296.0);
	}

	inline float midi_hz(float note)
	{
		return 440.0f * std::exp2((note - 69.0f) / 12.0f);
	}

	// 0 to 1 with a soft start and end.
	inline float smoothstep(float x)
	{
		x = std::clamp(x, 0.0f, 1.0f);
		return x * x * (3.0f - 2.0f * x);
	}

	// Equal-power panning: `pan` from -1 (left) to 1 (right).
	inline void pan_gains(float pan, float& left, float& right)
	{
		const float angle = (std::clamp(pan, -1.0f, 1.0f) + 1.0f) * (k_pi * 0.25f);
		left = std::cos(angle);
		right = std::sin(angle);
	}
}
