// RPCS3-PS5 launcher ("the shelf"): text (see shelf_text.h).
//
// The atlas and the way a glyph's field is made follow the PCSX2 port's frontend; what is new is that the atlas holds several
// faces, makes a glyph only when something first draws it, and reaches for fallback fonts.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_text.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

namespace shelf
{
	struct text_atlas::font_data
	{
		stbtt_fontinfo info{};
		float base_scale = 0; // font units -> base pixels
		int ascent = 0;
		int descent = 0;
		int line_gap = 0;
		int cap_units = 0;    // the height of an H
	};

	uint32_t next_codepoint(const char*& s)
	{
		const unsigned char c = static_cast<unsigned char>(*s);

		if (c < 0x80)
		{
			s++;
			return c;
		}

		const int extra = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : (c >= 0xC0) ? 1 : -1;

		if (extra < 0)
		{
			s++;
			return 0xFFFD;
		}

		uint32_t cp = c & (0x3F >> extra);
		s++;

		for (int i = 0; i < extra; i++)
		{
			const unsigned char cc = static_cast<unsigned char>(*s);

			if ((cc & 0xC0) != 0x80)
			{
				return 0xFFFD;
			}

			cp = (cp << 6) | (cc & 0x3F);
			s++;
		}

		return cp;
	}

	namespace
	{
		std::vector<size_t> codepoint_ends(const std::string& text)
		{
			std::vector<size_t> ends;
			const char* start = text.c_str();

			for (const char* p = start; *p;)
			{
				next_codepoint(p);
				ends.push_back(static_cast<size_t>(p - start));
			}

			return ends;
		}

		std::string trimmed_end(std::string s)
		{
			while (!s.empty() && s.back() == ' ')
			{
				s.pop_back();
			}

			return s;
		}

		// The squared distance from each element of a line to the nearest seed (f is 0 at a seed and huge elsewhere): Felzenszwalb and
		// Huttenlocher's lower envelope of parabolas.
		void distance_line(const double* f, double* d, int n, int* v, double* z)
		{
			int k = 0;
			v[0] = 0;
			z[0] = -1e30;
			z[1] = 1e30;

			for (int q = 1; q < n; q++)
			{
				double s = 0.0;

				for (;;)
				{
					s = ((f[q] + static_cast<double>(q) * q) - (f[v[k]] + static_cast<double>(v[k]) * v[k])) / (2.0 * q - 2.0 * v[k]);

					if (s <= z[k] && k > 0)
					{
						k--;
					}
					else
					{
						break;
					}
				}

				k++;
				v[k] = q;
				z[k] = s;
				z[k + 1] = 1e30;
			}

			k = 0;

			for (int q = 0; q < n; q++)
			{
				while (z[k + 1] < q)
				{
					k++;
				}

				d[q] = static_cast<double>(q - v[k]) * (q - v[k]) + f[v[k]];
			}
		}

		// For each cell of a w x h grid, the squared distance to the nearest cell where `seed` is set.
		std::vector<double> distance_squared(const std::vector<uint8_t>& seed, int w, int h)
		{
			const double huge = 1e12;
			std::vector<double> grid(static_cast<size_t>(w) * h);

			for (size_t i = 0; i < grid.size(); i++)
			{
				grid[i] = seed[i] ? 0.0 : huge;
			}

			const int n = std::max(w, h);
			std::vector<double> f(static_cast<size_t>(n)), d(static_cast<size_t>(n)), z(static_cast<size_t>(n) + 1);
			std::vector<int> v(static_cast<size_t>(n));

			for (int x = 0; x < w; x++)
			{
				for (int y = 0; y < h; y++)
				{
					f[static_cast<size_t>(y)] = grid[static_cast<size_t>(y) * w + x];
				}

				distance_line(f.data(), d.data(), h, v.data(), z.data());

				for (int y = 0; y < h; y++)
				{
					grid[static_cast<size_t>(y) * w + x] = d[static_cast<size_t>(y)];
				}
			}

			for (int y = 0; y < h; y++)
			{
				for (int x = 0; x < w; x++)
				{
					f[static_cast<size_t>(x)] = grid[static_cast<size_t>(y) * w + x];
				}

				distance_line(f.data(), d.data(), w, v.data(), z.data());

				for (int x = 0; x < w; x++)
				{
					grid[static_cast<size_t>(y) * w + x] = d[static_cast<size_t>(x)];
				}
			}

			return grid;
		}

		bool has_cubic_curves(const stbtt_fontinfo* info, int glyph)
		{
			stbtt_vertex* verts = nullptr;
			const int count = stbtt_GetGlyphShape(info, glyph, &verts);
			bool found = false;

			for (int i = 0; i < count && !found; i++)
			{
				found = verts[i].type == STBTT_vcubic;
			}

			if (verts)
			{
				stbtt_FreeShape(info, verts);
			}

			return found;
		}

		// stb_truetype's field decides inside and outside by counting crossings and does not follow cubic curves, so the glyphs of
		// CFF fonts (the Japanese and Korean fallbacks, PromptFont) get theirs from a 4x coverage raster instead (which fills by
		// winding): a signed distance to the nearest edge between covered and uncovered samples, positive inside, averaged down.
		unsigned char* sdf_from_coverage(const stbtt_fontinfo* info, float scale, int glyph, int pad, float dist_scale, int* w, int* h, int* xoff, int* yoff)
		{
			const int ss = 4;
			int bw = 0, bh = 0, bx = 0, by = 0;
			unsigned char* cov = stbtt_GetGlyphBitmap(info, scale * ss, scale * ss, glyph, &bw, &bh, &bx, &by);

			if (!cov)
			{
				return nullptr;
			}

			int ix0 = 0, iy0 = 0, ix1 = 0, iy1 = 0;
			stbtt_GetGlyphBitmapBox(info, glyph, scale, scale, &ix0, &iy0, &ix1, &iy1);

			const int ow = ix1 - ix0 + 2 * pad;
			const int oh = iy1 - iy0 + 2 * pad;

			// The raster on a grid of the output's area at 4x (a cell's origin is at (ix0 - pad) * ss, (iy0 - pad) * ss in raster coordinates).
			const int gw = ow * ss, gh = oh * ss;
			const int gx0 = (ix0 - pad) * ss, gy0 = (iy0 - pad) * ss;
			std::vector<uint8_t> inside(static_cast<size_t>(gw) * gh, 0), outside(static_cast<size_t>(gw) * gh, 0);

			for (int y = 0; y < gh; y++)
			{
				for (int x = 0; x < gw; x++)
				{
					const int cx = gx0 + x - bx, cy = gy0 + y - by;
					const bool on = cx >= 0 && cy >= 0 && cx < bw && cy < bh && cov[static_cast<size_t>(cy) * bw + cx] >= 128;
					(on ? inside : outside)[static_cast<size_t>(y) * gw + x] = 1;
				}
			}

			stbtt_FreeBitmap(cov, nullptr);

			const std::vector<double> to_outside = distance_squared(outside, gw, gh); // for a covered cell: how far to an uncovered one
			const std::vector<double> to_inside = distance_squared(inside, gw, gh);
			unsigned char* out = static_cast<unsigned char*>(STBTT_malloc(static_cast<size_t>(ow) * oh, nullptr));

			for (int py = 0; py < oh; py++)
			{
				for (int px = 0; px < ow; px++)
				{
					double sum = 0.0;

					for (int sy = 0; sy < ss; sy++)
					{
						for (int sx = 0; sx < ss; sx++)
						{
							const size_t i = static_cast<size_t>(py * ss + sy) * gw + (px * ss + sx);
							// The edge lies between a covered and an uncovered cell: half a cell off from the nearest cell of the other kind.
							sum += inside[i] ? std::sqrt(to_outside[i]) - 0.5 : -(std::sqrt(to_inside[i]) - 0.5);
						}
					}

					const double d = sum / (ss * ss) / ss; // in output pixels
					out[static_cast<size_t>(py) * ow + px] = static_cast<unsigned char>(std::clamp(128.0 + d * dist_scale, 0.0, 255.0));
				}
			}

			*w = ow;
			*h = oh;
			*xoff = ix0 - pad;
			*yoff = iy0 - pad;
			return out;
		}
	}

	text_atlas::text_atlas()
	{
		for (int& f : m_face_font)
		{
			f = -1;
		}

		m_pixels.assign(static_cast<size_t>(m_w) * m_h, 0);
	}

	text_atlas::~text_atlas()
	{
		for (font_data* f : m_fonts)
		{
			delete f;
		}
	}


	bool text_atlas::set_face(face f, const uint8_t* data)
	{
		if (!data)
		{
			return false;
		}

		font_data* fd = new font_data();

		if (!stbtt_InitFont(&fd->info, data, stbtt_GetFontOffsetForIndex(data, 0)))
		{
			delete fd;
			return false;
		}

		fd->base_scale = stbtt_ScaleForMappingEmToPixels(&fd->info, base_px);
		stbtt_GetFontVMetrics(&fd->info, &fd->ascent, &fd->descent, &fd->line_gap);

		int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
		fd->cap_units = stbtt_GetCodepointBox(&fd->info, 'H', &x0, &y0, &x1, &y1) ? y1 : static_cast<int>(fd->ascent * 0.7f);

		m_fonts.push_back(fd);
		m_face_font[static_cast<int>(f)] = static_cast<int>(m_fonts.size()) - 1;
		return true;
	}

	bool text_atlas::add_fallback(const uint8_t* data)
	{
		if (!data)
		{
			return false;
		}

		font_data* fd = new font_data();

		if (!stbtt_InitFont(&fd->info, data, stbtt_GetFontOffsetForIndex(data, 0)))
		{
			delete fd;
			return false;
		}

		fd->base_scale = stbtt_ScaleForMappingEmToPixels(&fd->info, base_px);
		stbtt_GetFontVMetrics(&fd->info, &fd->ascent, &fd->descent, &fd->line_gap);
		m_fonts.push_back(fd);
		m_fallbacks.push_back(static_cast<int>(m_fonts.size()) - 1);
		return true;
	}

	bool text_atlas::face_has(face f, uint32_t cp) const
	{
		const int font = m_face_font[static_cast<int>(f)];
		return font >= 0 && font < static_cast<int>(m_fonts.size()) && stbtt_FindGlyphIndex(&m_fonts[static_cast<size_t>(font)]->info, static_cast<int>(cp)) != 0;
	}

	bool text_atlas::make_glyph(int font, uint32_t cp, glyph& g)
	{
		font_data& f = *m_fonts[static_cast<size_t>(font)];
		const int index = stbtt_FindGlyphIndex(&f.info, static_cast<int>(cp));

		if (index == 0 && cp != ' ')
		{
			return false;
		}

		int advance = 0, lsb = 0;
		stbtt_GetGlyphHMetrics(&f.info, index, &advance, &lsb);

		g = glyph{};
		g.font = font;
		g.index = index;
		g.advance = advance * f.base_scale;

		int w = 0, h = 0, xoff = 0, yoff = 0;
		unsigned char* sdf = has_cubic_curves(&f.info, index) ? sdf_from_coverage(&f.info, f.base_scale, index, pad, 128.0f / spread, &w, &h, &xoff, &yoff)
			: stbtt_GetGlyphSDF(&f.info, f.base_scale, index, pad, 128, 128.0f / spread, &w, &h, &xoff, &yoff);

		if (sdf && w > 0 && h > 0 && *std::max_element(sdf, sdf + static_cast<size_t>(w) * h) < 128)
		{
			stbtt_FreeSDF(sdf, nullptr);
			sdf = sdf_from_coverage(&f.info, f.base_scale, index, pad, 128.0f / spread, &w, &h, &xoff, &yoff);
		}

		if (sdf && w > 0 && h > 0)
		{
			if (m_pen_x + w + 1 > m_w)
			{
				m_pen_x = 0;
				m_pen_y += m_row_h + 1;
				m_row_h = 0;
			}

			if (m_pen_y + h + 1 > m_h)
			{
				stbtt_FreeSDF(sdf, nullptr);
				m_full_logged = true;
				return true; // the atlas is full: the glyph keeps its advance and is not drawn
			}

			for (int y = 0; y < h; y++)
			{
				std::memcpy(&m_pixels[static_cast<size_t>(m_pen_y + y) * m_w + m_pen_x], sdf + static_cast<size_t>(y) * w, static_cast<size_t>(w));
			}

			g.u0 = static_cast<float>(m_pen_x) / m_w;
			g.v0 = static_cast<float>(m_pen_y) / m_h;
			g.u1 = static_cast<float>(m_pen_x + w) / m_w;
			g.v1 = static_cast<float>(m_pen_y + h) / m_h;
			g.x0 = static_cast<float>(xoff);
			g.y0 = static_cast<float>(yoff);
			g.x1 = static_cast<float>(xoff + w);
			g.y1 = static_cast<float>(yoff + h);
			m_pen_x += w + 1;
			m_row_h = std::max(m_row_h, h);
			m_dirty = true;
		}

		if (sdf)
		{
			stbtt_FreeSDF(sdf, nullptr);
		}

		return true;
	}

	const text_atlas::glyph* text_atlas::find(int face_index, uint32_t cp)
	{
		const uint64_t key = (static_cast<uint64_t>(face_index) << 32) | cp;
		const auto it = m_glyphs.find(key);

		if (it != m_glyphs.end())
		{
			return &it->second;
		}

		const auto start = std::chrono::steady_clock::now();
		glyph g{};
		bool ok = false;
		const int primary = m_face_font[face_index];

		if (primary >= 0)
		{
			ok = make_glyph(primary, cp, g);
		}

		if (!ok)
		{
			for (const int font : m_fallbacks)
			{
				// (A fallback's glyph is the same in every face: made once, not again for the bold face of the focused game's name.)
				const uint64_t shared = (static_cast<uint64_t>(static_cast<int>(face::count) + font) << 32) | cp;

				if (const auto made = m_glyphs.find(shared); made != m_glyphs.end())
				{
					g = made->second;
					ok = true;
					break;
				}

				if ((ok = make_glyph(font, cp, g)))
				{
					m_glyphs.emplace(shared, g);
					break;
				}
			}
		}

		m_work.glyphs++;
		m_work.ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

		if (!ok)
		{
			if (cp == '?')
			{
				return nullptr;
			}

			const glyph* question = find(face_index, '?');

			if (!question)
			{
				return nullptr;
			}

			return &m_glyphs.emplace(key, *question).first->second;
		}

		return &m_glyphs.emplace(key, g).first->second;
	}

	float text_atlas::kern(int font, int prev_index, int index) const
	{
		const font_data& f = *m_fonts[static_cast<size_t>(font)];
		return static_cast<float>(stbtt_GetGlyphKernAdvance(&f.info, prev_index, index)) * f.base_scale;
	}

	bool text_atlas::warm(face f, const char* utf8, std::chrono::steady_clock::time_point until)
	{
		for (const char* p = utf8; *p;)
		{
			const uint32_t cp = next_codepoint(p);

			if (m_glyphs.contains((static_cast<uint64_t>(static_cast<int>(f)) << 32) | cp))
			{
				continue;
			}

			if (std::chrono::steady_clock::now() >= until)
			{
				return false;
			}

			find(static_cast<int>(f), cp);
		}

		return true;
	}

	text_atlas::work text_atlas::take_work()
	{
		const work w = m_work;
		m_work = {};
		return w;
	}

	bool text_atlas::take_dirty()
	{
		const bool dirty = m_dirty;
		m_dirty = false;
		return dirty;
	}

	float text_atlas::cap_height(face f, float px) const
	{
		const int font = m_face_font[static_cast<int>(f)];
		return font < 0 ? px * 0.7f : m_fonts[static_cast<size_t>(font)]->cap_units * m_fonts[static_cast<size_t>(font)]->base_scale * (px / base_px);
	}

	float text_atlas::ascent(face f, float px) const
	{
		const int font = m_face_font[static_cast<int>(f)];
		return font < 0 ? px * 0.9f : m_fonts[static_cast<size_t>(font)]->ascent * m_fonts[static_cast<size_t>(font)]->base_scale * (px / base_px);
	}

	float text_atlas::descent(face f, float px) const
	{
		const int font = m_face_font[static_cast<int>(f)];
		return font < 0 ? px * 0.25f : -m_fonts[static_cast<size_t>(font)]->descent * m_fonts[static_cast<size_t>(font)]->base_scale * (px / base_px);
	}

	float text_atlas::measure(face f, const char* utf8, float px, float tracking)
	{
		const float s = px / base_px;
		float x = 0;
		int prev_font = -1;
		int prev_index = 0;
		int count = 0;

		for (const char* p = utf8; *p;)
		{
			const glyph* g = find(static_cast<int>(f), next_codepoint(p));

			if (!g)
			{
				continue;
			}

			if (prev_font == g->font)
			{
				x += kern(g->font, prev_index, g->index) * s;
			}

			x += g->advance * s + tracking;
			prev_font = g->font;
			prev_index = g->index;
			count++;
		}

		return count ? x - tracking : 0.0f;
	}

	float text_atlas::add_text(std::vector<vertex>& out, face f, const char* utf8, float x, float baseline, float px, uint32_t color,
		align a, float tracking, float weight)
	{
		const float width = measure(f, utf8, px, tracking);

		if (a == align::center)
		{
			x -= width * 0.5f;
		}
		else if (a == align::right)
		{
			x -= width;
		}

		const float s = px / base_px;

		// The field spans 128/255 over `spread` base pixels; one screen pixel is base_px/px base pixels.
		const float field_per_base_px = (128.0f / spread) / 255.0f;
		const float soft = std::max(0.5f * (base_px / px) * field_per_base_px, 0.004f);
		const float edge = 128.0f / 255.0f - weight * 0.09f;

		int prev_font = -1;
		int prev_index = 0;

		for (const char* p = utf8; *p;)
		{
			const glyph* g = find(static_cast<int>(f), next_codepoint(p));

			if (!g)
			{
				continue;
			}

			if (prev_font == g->font)
			{
				x += kern(g->font, prev_index, g->index) * s;
			}

			if (g->x1 > g->x0)
			{
				const float qx0 = x + g->x0 * s, qy0 = baseline + g->y0 * s;
				const float qx1 = x + g->x1 * s, qy1 = baseline + g->y1 * s;
				const vertex v0 = {qx0, qy0, g->u0, g->v0, 0, 0, color, 0, edge, soft, 0, kind::glyph, 0};
				const vertex v1 = {qx1, qy0, g->u1, g->v0, 0, 0, color, 0, edge, soft, 0, kind::glyph, 0};
				const vertex v2 = {qx1, qy1, g->u1, g->v1, 0, 0, color, 0, edge, soft, 0, kind::glyph, 0};
				const vertex v3 = {qx0, qy1, g->u0, g->v1, 0, 0, color, 0, edge, soft, 0, kind::glyph, 0};
				out.insert(out.end(), {v0, v1, v2, v0, v2, v3});
			}

			x += g->advance * s + tracking;
			prev_font = g->font;
			prev_index = g->index;
		}

		return width;
	}

	std::string text_atlas::fit(face f, const std::string& text, float px, float max_width, float tracking)
	{
		if (measure(f, text.c_str(), px, tracking) <= max_width)
		{
			return text;
		}

		const std::vector<size_t> ends = codepoint_ends(text);
		size_t lo = 0, hi = ends.size();

		// The longest prefix that fits with an ellipsis after it.
		while (lo < hi)
		{
			const size_t mid = (lo + hi + 1) / 2;
			const std::string s = trimmed_end(text.substr(0, ends[mid - 1])) + "\xE2\x80\xA6";

			if (measure(f, s.c_str(), px, tracking) <= max_width)
			{
				lo = mid;
			}
			else
			{
				hi = mid - 1;
			}
		}

		return trimmed_end(lo ? text.substr(0, ends[lo - 1]) : std::string()) + "\xE2\x80\xA6";
	}

	std::vector<std::string> text_atlas::wrap(face f, const std::string& text, float px, float max_width, size_t max_lines, float tracking)
	{
		std::vector<std::string> lines;
		std::string current;

		const auto push_word = [&](const std::string& word)
		{
			const std::string candidate = current.empty() ? word : current + " " + word;

			if (measure(f, candidate.c_str(), px, tracking) <= max_width)
			{
				current = candidate;
				return;
			}

			if (!current.empty())
			{
				lines.push_back(current);
				current.clear();
			}

			// A word wider than a line (Japanese titles have no spaces) is broken between characters.
			std::string rest = word;

			while (measure(f, rest.c_str(), px, tracking) > max_width)
			{
				const std::vector<size_t> ends = codepoint_ends(rest);
				size_t lo = 1, hi = ends.size();

				while (lo < hi)
				{
					const size_t mid = (lo + hi + 1) / 2;

					if (measure(f, rest.substr(0, ends[mid - 1]).c_str(), px, tracking) <= max_width)
					{
						lo = mid;
					}
					else
					{
						hi = mid - 1;
					}
				}

				lines.push_back(rest.substr(0, ends[lo - 1]));
				rest = rest.substr(ends[lo - 1]);
			}

			current = rest;
		};

		size_t start = 0;

		while (start <= text.size())
		{
			const size_t space = text.find(' ', start);
			const size_t end = space == std::string::npos ? text.size() : space;

			if (end > start)
			{
				push_word(text.substr(start, end - start));
			}

			if (space == std::string::npos)
			{
				break;
			}

			start = space + 1;
		}

		if (!current.empty())
		{
			lines.push_back(current);
		}

		if (max_lines && lines.size() > max_lines)
		{
			std::string tail;

			for (size_t i = max_lines - 1; i < lines.size(); i++)
			{
				tail += (tail.empty() ? "" : " ") + lines[i];
			}

			lines.resize(max_lines);
			lines.back() = fit(f, tail, px, max_width, tracking);
		}

		return lines;
	}
}
