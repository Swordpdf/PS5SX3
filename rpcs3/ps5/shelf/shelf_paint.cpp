// RPCS3-PS5 launcher ("the shelf"): the painter (see shelf_paint.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_paint.h"

#include <cmath>

namespace shelf
{
	void painter::begin(float width_px, float height_px)
	{
		m_width_px = width_px;
		m_height_px = height_px;
		m_scale = height_px / 1080.0f;
		m_width_dp = width_px / m_scale;
		m_height_dp = 1080.0f;
		m_vertices.clear();
		m_batches.clear();
		m_clips.clear();
		m_alphas.clear();
		m_current = nullptr;
	}

	void painter::push_clip(const rect& r)
	{
		rect px{r.x * m_scale, r.y * m_scale, r.w * m_scale, r.h * m_scale};

		if (!m_clips.empty())
		{
			px = px.intersect(m_clips.back());
		}
		else
		{
			px = px.intersect({0, 0, m_width_px, m_height_px});
		}

		m_clips.push_back(px);
	}

	void painter::pop_clip()
	{
		if (!m_clips.empty())
		{
			m_clips.pop_back();
		}
	}

	void painter::push_alpha(float a)
	{
		m_alphas.push_back((m_alphas.empty() ? 1.0f : m_alphas.back()) * a);
	}

	void painter::pop_alpha()
	{
		if (!m_alphas.empty())
		{
			m_alphas.pop_back();
		}
	}

	uint32_t painter::packed(const color& c) const
	{
		return pack(m_alphas.empty() ? c : c.scaled_alpha(m_alphas.back()));
	}

	batch& painter::open(const texture* tex)
	{
		bool clip = false;
		int cx = 0, cy = 0, cw = 0, ch = 0;

		if (!m_clips.empty())
		{
			const rect& c = m_clips.back();
			clip = true;
			cx = static_cast<int>(std::floor(c.x));
			cy = static_cast<int>(std::floor(c.y));
			cw = std::max(0, static_cast<int>(std::ceil(c.right())) - cx);
			ch = std::max(0, static_cast<int>(std::ceil(c.bottom())) - cy);
		}

		if (m_batches.empty() || m_batches.back().tex != tex || m_batches.back().clip != clip ||
			(clip && (m_batches.back().clip_x != cx || m_batches.back().clip_y != cy || m_batches.back().clip_w != cw || m_batches.back().clip_h != ch)))
		{
			batch b;
			b.first = static_cast<uint32_t>(m_vertices.size());
			b.tex = tex;
			b.clip = clip;
			b.clip_x = cx;
			b.clip_y = cy;
			b.clip_w = cw;
			b.clip_h = ch;
			m_batches.push_back(b);
		}

		m_current = tex;
		return m_batches.back();
	}

	void painter::close()
	{
		m_batches.back().count = static_cast<uint32_t>(m_vertices.size()) - m_batches.back().first;
	}

	// A quad over (x0, y0)-(x1, y1) in pixels whose corners get the picture coordinates (u0, v0)-(u1, v1), and their offset from
	// (cx, cy) as the shape's local position.
	void painter::quad(const texture* tex, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, float cx, float cy,
		uint32_t c0, uint32_t c1, float hw, float hh, float radius, float k, float q)
	{
		open(tex);
		const vertex a = {x0, y0, u0, v0, x0 - cx, y0 - cy, c0, c1, hw, hh, radius, k, q};
		const vertex b = {x1, y0, u1, v0, x1 - cx, y0 - cy, c0, c1, hw, hh, radius, k, q};
		const vertex c = {x1, y1, u1, v1, x1 - cx, y1 - cy, c0, c1, hw, hh, radius, k, q};
		const vertex d = {x0, y1, u0, v1, x0 - cx, y1 - cy, c0, c1, hw, hh, radius, k, q};
		m_vertices.insert(m_vertices.end(), {a, b, c, a, c, d});
		close();
	}

	void painter::fill(const rect& r, float radius, const color& c)
	{
		gradient(r, radius, c, c);
	}

	void painter::gradient(const rect& r, float radius, const color& top, const color& bottom)
	{
		const float x = r.x * m_scale, y = r.y * m_scale, w = r.w * m_scale, h = r.h * m_scale;
		const float rad = std::min(radius * m_scale, std::min(w, h) * 0.5f);
		quad(m_current, x - 1.0f, y - 1.0f, x + w + 1.0f, y + h + 1.0f, 0, 0, 0, 0, x + w * 0.5f, y + h * 0.5f, packed(top), packed(bottom), w * 0.5f, h * 0.5f, rad, kind::fill, 0);
	}

	void painter::hgradient(const rect& r, float radius, const color& left, const color& right)
	{
		// q = 1 turns the fill's gradient sideways (shaders/ui.frag).
		const float x = r.x * m_scale, y = r.y * m_scale, w = r.w * m_scale, h = r.h * m_scale;
		const float rad = std::min(radius * m_scale, std::min(w, h) * 0.5f);
		quad(m_current, x - 1.0f, y - 1.0f, x + w + 1.0f, y + h + 1.0f, 0, 0, 0, 0, x + w * 0.5f, y + h * 0.5f, packed(left), packed(right), w * 0.5f, h * 0.5f, rad, kind::fill, 1.0f);
	}

	void painter::outline(const rect& r, float radius, float width, const color& c)
	{
		const float x = r.x * m_scale, y = r.y * m_scale, w = r.w * m_scale, h = r.h * m_scale;
		const float rad = std::min(radius * m_scale, std::min(w, h) * 0.5f);
		quad(m_current, x - 1.0f, y - 1.0f, x + w + 1.0f, y + h + 1.0f, 0, 0, 0, 0, x + w * 0.5f, y + h * 0.5f, packed(c), 0, w * 0.5f, h * 0.5f, rad, kind::outline, width * m_scale);
	}

	void painter::shadow(const rect& r, float radius, float blur, const color& c, float dx, float dy)
	{
		const float x = (r.x + dx) * m_scale, y = (r.y + dy) * m_scale, w = r.w * m_scale, h = r.h * m_scale;
		const float rad = std::min(radius * m_scale, std::min(w, h) * 0.5f);
		const float b = blur * m_scale;
		const float e = b * 1.6f + 2.0f;
		quad(m_current, x - e, y - e, x + w + e, y + h + e, 0, 0, 0, 0, x + w * 0.5f, y + h * 0.5f, packed(c), 0, w * 0.5f, h * 0.5f, rad, kind::shadow, b);
	}

	void painter::picture(const texture* tex, const rect& r, float radius, const color& tint, const color& sheen, float sheen_pos, const rect& uv)
	{
		const float x = r.x * m_scale, y = r.y * m_scale, w = r.w * m_scale, h = r.h * m_scale;
		const float rad = std::min(radius * m_scale, std::min(w, h) * 0.5f);
		const float e = 1.0f;
		// The corners of the expanded quad extend the picture's coordinates by the same amount (the fade at the rim hides them).
		const float du = uv.w / w * e, dv = uv.h / h * e;
		quad(tex, x - e, y - e, x + w + e, y + h + e, uv.x - du, uv.y - dv, uv.x + uv.w + du, uv.y + uv.h + dv, x + w * 0.5f, y + h * 0.5f, packed(tint), packed(sheen),
			w * 0.5f, h * 0.5f, rad, kind::picture, sheen_pos);
	}

	void painter::arc(float cx, float cy, float radius, float width, float start, float sweep, const color& c)
	{
		const float x = cx * m_scale, y = cy * m_scale, r = radius * m_scale, w = width * m_scale;
		const float e = r + w + 2.0f;
		quad(m_current, x - e, y - e, x + e, y + e, 0, 0, 0, 0, x, y, packed(c), 0, r, w, start, kind::arc, sweep);
	}

	float painter::text(face f, const std::string& s, float x, float baseline, float px, const color& c, align a, float tracking, float weight)
	{
		open(nullptr);
		const float width = m_atlas.add_text(m_vertices, f, s.c_str(), x * m_scale, baseline * m_scale, px * m_scale, packed(c), a, tracking * m_scale, weight);
		close();

		if (m_text_log && !s.empty())
		{
			const float w = width / m_scale;
			const float x0 = a == align::left ? x : a == align::center ? x - w * 0.5f : x - w;
			m_text_log->push_back({rect{x0, baseline - m_atlas.cap_height(f, px), w, m_atlas.cap_height(f, px)}, (m_alphas.empty() ? 1.0f : m_alphas.back()) * c.a, s, m_text_layer});
		}

		return width / m_scale;
	}

	float painter::text_shadowed(face f, const std::string& s, float x, float baseline, float px, const color& c, align a, float tracking, float weight)
	{
		const float off = std::max(1.0f, px * 0.045f);
		text(f, s, x + off * 0.4f, baseline + off, px, color(0.0f, 0.0f, 0.0f, 0.42f * c.a), a, tracking, weight);
		return text(f, s, x, baseline, px, c, a, tracking, weight);
	}

	float painter::text_mid(face f, const std::string& s, float x, float y_mid, float px, const color& c, align a, float tracking, float weight)
	{
		return text(f, s, x, y_mid + m_atlas.cap_height(f, px) * 0.5f, px, c, a, tracking, weight);
	}

	float painter::measure(face f, const std::string& s, float px, float tracking)
	{
		return m_atlas.measure(f, s.c_str(), px, tracking);
	}

	std::string painter::fit(face f, const std::string& s, float px, float max_width, float tracking)
	{
		return m_atlas.fit(f, s, px, max_width, tracking);
	}

	std::vector<std::string> painter::wrap(face f, const std::string& s, float px, float max_width, size_t max_lines, float tracking)
	{
		return m_atlas.wrap(f, s, px, max_width, max_lines, tracking);
	}
}
