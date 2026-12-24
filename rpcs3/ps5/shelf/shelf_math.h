// RPCS3-PS5 launcher ("the shelf"): the small maths the interface needs: colours, easing and damped springs.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace shelf
{
	inline float clampf(float v, float lo, float hi)
	{
		return v < lo ? lo : (v > hi ? hi : v);
	}

	inline float saturate(float v)
	{
		return clampf(v, 0.0f, 1.0f);
	}

	inline float lerp(float a, float b, float t)
	{
		return a + (b - a) * t;
	}

	inline float smoothstep(float e0, float e1, float x)
	{
		const float t = saturate((x - e0) / (e1 - e0));
		return t * t * (3.0f - 2.0f * t);
	}

	inline float ease_out_cubic(float t)
	{
		const float u = 1.0f - saturate(t);
		return 1.0f - u * u * u;
	}

	inline float ease_in_out_cubic(float t)
	{
		t = saturate(t);
		return t < 0.5f ? 4.0f * t * t * t : 1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f;
	}

	// A damped spring toward a target (Ryan Juckett's closed form: exact for any step, so a slow frame cannot blow it up).
	// omega is the angular frequency in rad/s (higher is snappier), zeta the damping ratio (1 is critical, below 1 overshoots).
	struct spring
	{
		float x = 0.0f;
		float v = 0.0f;
		float target = 0.0f;
		float omega = 16.0f;
		float zeta = 1.0f;

		spring() = default;

		explicit spring(float value, float omega_ = 16.0f, float zeta_ = 1.0f)
			: x(value), target(value), omega(omega_), zeta(zeta_)
		{
		}

		void set(float value)
		{
			x = target = value;
			v = 0.0f;
		}

		void update(float dt)
		{
			if (dt <= 0.0f)
			{
				return;
			}

			const float eps = 0.0001f;
			const float pos = x - target;
			const float vel = v;
			float pp, pv, vp, vv;

			if (zeta > 1.0f + eps)
			{
				const float za = -omega * zeta;
				const float zb = omega * std::sqrt(zeta * zeta - 1.0f);
				const float z1 = za - zb;
				const float z2 = za + zb;
				const float e1 = std::exp(z1 * dt);
				const float e2 = std::exp(z2 * dt);
				const float inv_two_zb = 1.0f / (2.0f * zb);
				const float e1_over = e1 * inv_two_zb;
				const float e2_over = e2 * inv_two_zb;
				const float z1e1_over = z1 * e1_over;
				const float z2e2_over = z2 * e2_over;
				pp = e1_over * z2 - z2e2_over + e2;
				pv = -e1_over + e2_over;
				vp = (z1e1_over - z2e2_over + e2) * z2;
				vv = -z1e1_over + z2e2_over;
			}
			else if (zeta < 1.0f - eps)
			{
				const float omega_zeta = omega * zeta;
				const float alpha = omega * std::sqrt(1.0f - zeta * zeta);
				const float exp_term = std::exp(-omega_zeta * dt);
				const float cos_term = std::cos(alpha * dt);
				const float sin_term = std::sin(alpha * dt);
				const float inv_alpha = 1.0f / alpha;
				const float exp_sin = exp_term * sin_term;
				const float exp_cos = exp_term * cos_term;
				const float exp_oz_sin_over_alpha = exp_term * omega_zeta * sin_term * inv_alpha;
				pp = exp_cos + exp_oz_sin_over_alpha;
				pv = exp_sin * inv_alpha;
				vp = -exp_sin * alpha - omega_zeta * exp_oz_sin_over_alpha;
				vv = exp_cos - exp_oz_sin_over_alpha;
			}
			else
			{
				const float exp_term = std::exp(-omega * dt);
				const float time_exp = dt * exp_term;
				const float time_exp_freq = time_exp * omega;
				pp = time_exp_freq + exp_term;
				pv = time_exp;
				vp = -omega * time_exp_freq;
				vv = -time_exp_freq + exp_term;
			}

			x = pos * pp + vel * pv + target;
			v = pos * vp + vel * vv;
		}

		bool settled(float eps = 0.0005f) const
		{
			return std::fabs(x - target) < eps && std::fabs(v) < eps * 4.0f;
		}
	};

	// A move to a target in a set time, eased out (PS5SX3 TB8: the XMB's slide from category to category). It ends on the target exactly (a
	// spring only comes near it), and a new target on the way starts a new move from where it is.
	struct tween
	{
		float x = 0.0f;
		float from = 0.0f;
		float target = 0.0f;
		float t = 1.0f;          // how far the move is (0 to 1)
		float seconds = 0.2f;

		tween() = default;

		explicit tween(float value, float seconds_ = 0.2f)
			: x(value), from(value), target(value), seconds(seconds_)
		{
		}

		void set(float value)
		{
			x = from = target = value;
			t = 1.0f;
		}

		void go(float value)
		{
			if (value == target)
			{
				return;
			}

			from = x;
			target = value;
			t = 0.0f;
		}

		void update(float dt)
		{
			if (t < 1.0f && dt > 0.0f)
			{
				t = seconds > 0.0f ? std::min(1.0f, t + dt / seconds) : 1.0f;
				t = t > 0.9999f ? 1.0f : t; // (frame times that add up to the time end the move, whatever their rounding)
			}

			x = t >= 1.0f ? target : lerp(from, target, ease_out_cubic(t));
		}

		bool settled() const
		{
			return t >= 1.0f;
		}
	};

	struct color
	{
		float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;

		constexpr color() = default;

		constexpr color(float r_, float g_, float b_, float a_ = 1.0f)
			: r(r_), g(g_), b(b_), a(a_)
		{
		}

		color with_alpha(float alpha) const
		{
			return {r, g, b, alpha};
		}

		color scaled_alpha(float k) const
		{
			return {r, g, b, a * k};
		}
	};

	inline color mix(const color& x, const color& y, float t)
	{
		return {lerp(x.r, y.r, t), lerp(x.g, y.g, t), lerp(x.b, y.b, t), lerp(x.a, y.a, t)};
	}

	// 0xAABBGGRR: the byte order of R8G8B8A8 in memory on a little-endian machine.
	inline uint32_t pack(const color& c)
	{
		const auto q = [](float v) { return static_cast<uint32_t>(saturate(v) * 255.0f + 0.5f); };
		return q(c.r) | (q(c.g) << 8) | (q(c.b) << 16) | (q(c.a) << 24);
	}

	inline color rgb8(unsigned r, unsigned g, unsigned b, float a = 1.0f)
	{
		return {r / 255.0f, g / 255.0f, b / 255.0f, a};
	}

	// hue 0..1, saturation 0..1, value 0..1
	inline color from_hsv(float h, float s, float v, float a = 1.0f)
	{
		h = h - std::floor(h);
		const float k = h * 6.0f;
		const int i = static_cast<int>(k) % 6;
		const float f = k - std::floor(k);
		const float p = v * (1.0f - s);
		const float q = v * (1.0f - f * s);
		const float t = v * (1.0f - (1.0f - f) * s);

		switch (i)
		{
		case 0: return {v, t, p, a};
		case 1: return {q, v, p, a};
		case 2: return {p, v, t, a};
		case 3: return {p, q, v, a};
		case 4: return {t, p, v, a};
		default: return {v, p, q, a};
		}
	}

	struct rect
	{
		float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;

		float right() const { return x + w; }
		float bottom() const { return y + h; }
		float cx() const { return x + w * 0.5f; }
		float cy() const { return y + h * 0.5f; }

		rect intersect(const rect& o) const
		{
			const float x0 = std::max(x, o.x);
			const float y0 = std::max(y, o.y);
			const float x1 = std::min(right(), o.right());
			const float y1 = std::min(bottom(), o.bottom());
			return {x0, y0, std::max(0.0f, x1 - x0), std::max(0.0f, y1 - y0)};
		}
	};
}
