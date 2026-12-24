// PS5SX3 TB8: the XMB's look with RPCS3's overlay system (see ps5_xmb_draw.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_xmb_draw.h"

#include "ps5/shelf/shelf_font_data.h"
#include "ps5/shelf/shelf_icons.inc"

#include <stb_image.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <tuple>

namespace
{
	using namespace rsx::overlays;

	// The names the menu's fonts have for RPCS3's font code, and the face of shelf_font_data.h each is.
	struct builtin_font
	{
		const char* name;
		int face;
		f32 line;  // (ascent - descent) / units per em: stb_truetype's pixel height of a font of 1 px em
	};

	constexpr std::array<builtin_font, 5> k_builtin = {{
		{"PS5SX3 Inter Regular", 0, 1.2100f},
		{"PS5SX3 Inter Medium", 1, 1.2100f},
		{"PS5SX3 Inter SemiBold", 2, 1.2100f},
		{"PS5SX3 Inter Display Bold", 4, 1.2100f},
		{"PS5SX3 PromptFont", 5, 1.2000f}, // 930 and -270 of 1000 units
	}};

	const builtin_font& builtin_of(xmb::face f)
	{
		return k_builtin[static_cast<usz>(f)];
	}

	// ---- the icons: the boards' SVG paths (a 24 x 24 grid, lines only) ----

	constexpr std::array<const char*, static_cast<usz>(xmb::icon::count)> k_icon_paths = {{
		"",
		// pad, save, wand, bolt, cup, friends, settings
		"M6 8h12a4 4 0 0 1 4 4v1a4 4 0 0 1-7 2.6l-.6-.6H9.6l-.6.6A4 4 0 0 1 2 13v-1a4 4 0 0 1 4-4z M7 11v3M5.5 12.5h3",
		"M5 3h11l3 3v15H5z M8 3v6h8V3",
		"M4 20L14 10 M15 3v4 M13 5h4 M19.5 9v3 M18 10.5h3 M9 3.5v2.5 M7.75 4.75h2.5",
		"M13 2L5 13h6l-1 9 8-11h-6z",
		"M7 4h10v4a5 5 0 0 1-10 0V4z M7 6H4v1a3 3 0 0 0 3 3M17 6h3v1a3 3 0 0 1-3 3M12 13v4M8.5 17h7v3h-7z",
		"M9 5.8a3.2 3.2 0 1 0 0 6.4 3.2 3.2 0 0 0 0-6.4z M16.5 7.4a2.6 2.6 0 1 0 0 5.2 2.6 2.6 0 0 0 0-5.2z M3 20c1-3.5 3.3-5 6-5s5 1.5 6 5M14 15.5c2.6-.3 5 1.2 6 4",
		"M3 5h18v3H3z M3 11h18v3H3z M3 17h18v3H3z M8 4v5M15 10v5M10 16v5",
		// play, camera, restart, power, reload, sliders
		"M9 7l9 5-9 5z",
		"M4 8h3l2-2h6l2 2h3v11H4z M12 10.5a3 3 0 1 0 0 6 3 3 0 0 0 0-6z",
		"M20 12a8 8 0 1 1-2.3-5.7M20 4v5h-5",
		"M12 3v8M6.5 6.5a8 8 0 1 0 11 0",
		"M4 12a8 8 0 1 0 2.3-5.7M4 4v5h5",
		"M4 6h16M4 12h16M4 18h16 M9 4v4M15 10v4M7 16v4",
		// monitor, speaker, layers, gauge, bug (not on the boards: RPCS3's Debug settings), info, person
		"M3 5h18v11H3z M8 20h8M12 16v4",
		"M4 9h4l5-4v14l-5-4H4z M16 9a4 4 0 0 1 0 6",
		"M12 3l9 5-9 5-9-5z M3 13l9 5 9-5",
		"M4 16a8 8 0 1 1 16 0 M12 16l4-5",
		"M9 7a3 3 0 0 1 6 0 M8 9h8v5a4 4 0 0 1-8 0z M12 9v9 M4 11h4M16 11h4M4.5 16h3.5M16 16h3.5",
		"M12 3a9 9 0 1 0 0 18 9 9 0 0 0 0-18z M12 11v6 M12 7.5v.5",
		"M12 4a4 4 0 1 0 0 8 4 4 0 0 0 0-8z M4 21c1.5-4 4.5-6 8-6s6.5 2 8 6",
		// check, chevron_left, chevron_right
		"M4 12l5 5L20 6",
		"M15 5l-7 7 7 7",
		"M9 5l7 7-7 7",
		// savestate, input, patches, rpcn: drawn as save, pad, sliders and person
		"M5 3h11l3 3v15H5z M8 3v6h8V3",
		"M6 8h12a4 4 0 0 1 4 4v1a4 4 0 0 1-7 2.6l-.6-.6H9.6l-.6.6A4 4 0 0 1 2 13v-1a4 4 0 0 1 4-4z M7 11v3M5.5 12.5h3",
		"M4 6h16M4 12h16M4 18h16 M9 4v4M15 10v4M7 16v4",
		"M12 4a4 4 0 1 0 0 8 4 4 0 0 0 0-8z M4 21c1.5-4 4.5-6 8-6s6.5 2 8 6",
	}};

	// TB19.8: each icon's file among sl1kz's (rpcs3/ps5/shelf/icons, packed into shelf_icons.inc), in the order of xmb::icon; "" keeps the
	// drawn one (bolt, person, check and the chevrons have none of his).
	constexpr std::array<const char*, static_cast<usz>(xmb::icon::count)> k_icon_files = {{
		"",
		"ingame_game", "ingame_savestate_save", "ingame_cheats", "", "ingame_trophies", "ingame_friends", "ingame_settings",
		"ingame_game_resume", "ingame_game_screenshot", "ingame_game_restart", "ingame_game_exit", "ingame_savestate_load", "ingame_settings_advanced",
		"ingame_settings_video", "ingame_settings_audio", "ingame_settings_overlays", "ingame_settings_performanceoverlay", "ingame_settings_debug",
		"ingame_cheats_info", "",
		"", "", "",
		"ingame_savestate", "ingame_settings_input", "ingame_game_patches", "ingame_friends_rpcs",
	}};
	// His icons fill 384 of the 400 units of their square where the drawn ones fill about 19 of 24: drawn at this much of the size, both are
	// as big.
	constexpr f32 k_icon_file_scale = 0.82f;

	struct point
	{
		f32 x, y;
	};

	struct segment
	{
		point a, b;
	};

	// An SVG path's outline as straight segments: M L H V C S A Z, absolute and relative (curves and arcs cut into short lines).
	class path_reader
	{
	public:
		explicit path_reader(std::string_view d)
			: s(d)
		{
		}

		std::vector<segment> read()
		{
			char cmd = 0;

			while (true)
			{
				skip();

				if (i >= s.size())
				{
					break;
				}

				if (std::isalpha(static_cast<unsigned char>(s[i])))
				{
					cmd = s[i++];
				}
				else if (!cmd)
				{
					break;
				}

				const bool rel = std::islower(static_cast<unsigned char>(cmd)) != 0;
				const point o = rel ? cur : point{0.0f, 0.0f};
				f32 v[7] = {};

				switch (std::tolower(static_cast<unsigned char>(cmd)))
				{
				case 'm':
					if (!numbers(v, 2)) return out;
					cur = start = {o.x + v[0], o.y + v[1]};
					cmd = rel ? 'l' : 'L'; // more pairs after a move are lines
					break;
				case 'l':
					if (!numbers(v, 2)) return out;
					line({o.x + v[0], o.y + v[1]});
					break;
				case 'h':
					if (!numbers(v, 1)) return out;
					line({o.x + v[0], cur.y});
					break;
				case 'v':
					if (!numbers(v, 1)) return out;
					line({cur.x, o.y + v[0]});
					break;
				case 'c':
					if (!numbers(v, 6)) return out;
					cubic({o.x + v[0], o.y + v[1]}, {o.x + v[2], o.y + v[3]}, {o.x + v[4], o.y + v[5]});
					break;
				case 's':
				{
					if (!numbers(v, 4)) return out;
					const bool smooth = prev == 'c' || prev == 's';
					const point c1 = smooth ? point{2.0f * cur.x - c2.x, 2.0f * cur.y - c2.y} : cur;
					cubic(c1, {o.x + v[0], o.y + v[1]}, {o.x + v[2], o.y + v[3]});
					break;
				}
				case 'a':
				{
					bool large = false, sweep = false;

					if (!numbers(v, 3) || !flag(large) || !flag(sweep) || !numbers(v + 3, 2)) return out;
					arc(v[0], v[1], v[2], large, sweep, {o.x + v[3], o.y + v[4]});
					break;
				}
				case 'z':
					line(start);
					cur = start;
					break;
				default:
					return out;
				}

				prev = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd)));
			}

			return out;
		}

	private:
		void skip()
		{
			while (i < s.size() && (s[i] == ' ' || s[i] == ',' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r'))
			{
				i++;
			}
		}

		bool number(f32& out_value)
		{
			skip();
			usz j = i;
			bool digits = false;

			if (j < s.size() && (s[j] == '-' || s[j] == '+'))
			{
				j++;
			}

			while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j])))
			{
				j++;
				digits = true;
			}

			if (j < s.size() && s[j] == '.')
			{
				j++;

				while (j < s.size() && std::isdigit(static_cast<unsigned char>(s[j])))
				{
					j++;
					digits = true;
				}
			}

			if (!digits)
			{
				return false;
			}

			out_value = std::strtof(std::string(s.substr(i, j - i)).c_str(), nullptr);
			i = j;
			return true;
		}

		bool numbers(f32* v, int n)
		{
			for (int k = 0; k < n; k++)
			{
				if (!number(v[k]))
				{
					return false;
				}
			}

			return true;
		}

		// An arc's flags may be written without a space after them ("a4 4 0 014 4").
		bool flag(bool& out_flag)
		{
			skip();

			if (i < s.size() && (s[i] == '0' || s[i] == '1'))
			{
				out_flag = s[i++] == '1';
				return true;
			}

			return false;
		}

		void line(point to)
		{
			out.push_back({cur, to});
			cur = to;
		}

		void cubic(point p1, point p2, point to)
		{
			const point p0 = cur;
			constexpr int n = 16;

			for (int k = 1; k <= n; k++)
			{
				const f32 t = static_cast<f32>(k) / n;
				const f32 u = 1.0f - t;
				line({u * u * u * p0.x + 3.0f * u * u * t * p1.x + 3.0f * u * t * t * p2.x + t * t * t * to.x,
					u * u * u * p0.y + 3.0f * u * u * t * p1.y + 3.0f * u * t * t * p2.y + t * t * t * to.y});
			}

			c2 = p2;
		}

		// The SVG specification's arc from its end points (implementation notes, F.6.5 and F.6.6).
		void arc(f32 rx, f32 ry, f32 rotation, bool large, bool sweep, point to)
		{
			const point from = cur;
			rx = std::fabs(rx);
			ry = std::fabs(ry);

			if (rx < 1e-6f || ry < 1e-6f || (from.x == to.x && from.y == to.y))
			{
				line(to);
				return;
			}

			const f32 phi = rotation * 3.14159265f / 180.0f;
			const f32 cp = std::cos(phi), sp = std::sin(phi);
			const f32 dx = (from.x - to.x) * 0.5f, dy = (from.y - to.y) * 0.5f;
			const f32 x1 = cp * dx + sp * dy;
			const f32 y1 = -sp * dx + cp * dy;

			if (const f32 lambda = x1 * x1 / (rx * rx) + y1 * y1 / (ry * ry); lambda > 1.0f)
			{
				rx *= std::sqrt(lambda);
				ry *= std::sqrt(lambda);
			}

			const f32 num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
			const f32 den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
			const f32 coef = (large == sweep ? -1.0f : 1.0f) * std::sqrt(std::max(0.0f, den > 0.0f ? num / den : 0.0f));
			const f32 cx1 = coef * rx * y1 / ry;
			const f32 cy1 = -coef * ry * x1 / rx;
			const f32 cx = cp * cx1 - sp * cy1 + (from.x + to.x) * 0.5f;
			const f32 cy = sp * cx1 + cp * cy1 + (from.y + to.y) * 0.5f;

			const auto angle = [](f32 ux, f32 uy, f32 vx, f32 vy) { return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy); };
			const f32 t1 = angle(1.0f, 0.0f, (x1 - cx1) / rx, (y1 - cy1) / ry);
			f32 dt = angle((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
			constexpr f32 tau = 6.28318531f;

			if (!sweep && dt > 0.0f)
			{
				dt -= tau;
			}
			else if (sweep && dt < 0.0f)
			{
				dt += tau;
			}

			const int n = std::max(6, static_cast<int>(std::ceil(std::fabs(dt) / (tau / 64.0f))));

			for (int k = 1; k < n; k++)
			{
				const f32 t = t1 + dt * static_cast<f32>(k) / static_cast<f32>(n);
				line({cx + rx * cp * std::cos(t) - ry * sp * std::sin(t), cy + rx * sp * std::cos(t) + ry * cp * std::sin(t)});
			}

			line(to);
		}

		std::string_view s;
		usz i = 0;
		point cur{0.0f, 0.0f};
		point start{0.0f, 0.0f};
		point c2{0.0f, 0.0f};
		char prev = 0;
		std::vector<segment> out;
	};

	// A picture made here: RGBA, white with the coverage in its alpha (drawn tinted).
	struct made_image final : image_info_base
	{
		std::vector<u8> px;

		made_image(int width, int height)
		{
			w = width;
			h = height;
			channels = 4;
			bpp = 4;
			px.assign(static_cast<usz>(width) * static_cast<usz>(height) * 4, 255);
		}

		const u8* get_data() const override { return px.data(); }

		void set_alpha(int x, int y, f32 a)
		{
			px[(static_cast<usz>(y) * static_cast<usz>(w) + static_cast<usz>(x)) * 4 + 3] = static_cast<u8>(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f);
		}
	};

	f32 distance_to(const segment& sg, f32 x, f32 y)
	{
		const f32 vx = sg.b.x - sg.a.x, vy = sg.b.y - sg.a.y;
		const f32 wx = x - sg.a.x, wy = y - sg.a.y;
		const f32 len2 = vx * vx + vy * vy;
		const f32 t = len2 > 0.0f ? std::clamp((wx * vx + wy * vy) / len2, 0.0f, 1.0f) : 0.0f;
		const f32 dx = wx - vx * t, dy = wy - vy * t;
		return std::sqrt(dx * dx + dy * dy);
	}

	// The icon's lines `stroke` units wide (round ends and corners) on `px` x `px` pixels: each pixel's distance to the nearest line, each
	// line looked at only near itself (on the RSX thread, the first time an icon is drawn at a size).
	std::unique_ptr<made_image> rasterize_icon(xmb::icon i, int px, f32 stroke)
	{
		const std::vector<segment> segs = path_reader(k_icon_paths[static_cast<usz>(i)]).read();
		auto img = std::make_unique<made_image>(px, px);
		const f32 unit = static_cast<f32>(px) / 24.0f;
		const f32 half = stroke * unit * 0.5f;
		const f32 reach = (half + 1.0f) / unit; // in units: where a line's soft edge ends
		std::vector<f32> nearest(static_cast<usz>(px) * static_cast<usz>(px), 1e9f);

		for (const segment& sg : segs)
		{
			const int x0 = std::max(0, static_cast<int>(std::floor((std::min(sg.a.x, sg.b.x) - reach) * unit)));
			const int x1 = std::min(px - 1, static_cast<int>(std::ceil((std::max(sg.a.x, sg.b.x) + reach) * unit)));
			const int y0 = std::max(0, static_cast<int>(std::floor((std::min(sg.a.y, sg.b.y) - reach) * unit)));
			const int y1 = std::min(px - 1, static_cast<int>(std::ceil((std::max(sg.a.y, sg.b.y) + reach) * unit)));

			for (int y = y0; y <= y1; y++)
			{
				for (int x = x0; x <= x1; x++)
				{
					f32& d = nearest[static_cast<usz>(y) * static_cast<usz>(px) + static_cast<usz>(x)];
					d = std::min(d, distance_to(sg, (static_cast<f32>(x) + 0.5f) / unit, (static_cast<f32>(y) + 0.5f) / unit));
				}
			}
		}

		for (int y = 0; y < px; y++)
		{
			for (int x = 0; x < px; x++)
			{
				img->set_alpha(x, y, half - nearest[static_cast<usz>(y) * static_cast<usz>(px) + static_cast<usz>(x)] * unit + 0.5f);
			}
		}

		return img;
	}

	// The light around a disc as CSS draws "box-shadow: 0 0 <blur>px": the disc blurred by a Gaussian of sigma blur / 2, kept only outside
	// the disc. One pixel per design pixel (it is smooth: the renderer's filtering enlarges it without a visible step).
	std::unique_ptr<made_image> make_glow(f32 diameter, f32 blur)
	{
		const f32 sigma = std::max(0.5f, blur * 0.5f);
		const int reach = static_cast<int>(std::ceil(sigma * 3.0f));
		const int size = static_cast<int>(std::ceil(diameter)) + 2 * reach + 2;
		const f32 c = static_cast<f32>(size) * 0.5f;
		const f32 r = diameter * 0.5f;
		const usz n = static_cast<usz>(size);
		std::vector<f32> disc(n * n), tmp(n * n);

		for (int y = 0; y < size; y++)
		{
			for (int x = 0; x < size; x++)
			{
				const f32 d = std::hypot(static_cast<f32>(x) + 0.5f - c, static_cast<f32>(y) + 0.5f - c);
				disc[static_cast<usz>(y) * n + static_cast<usz>(x)] = std::clamp(r - d + 0.5f, 0.0f, 1.0f);
			}
		}

		std::vector<f32> kernel(static_cast<usz>(2 * reach + 1));
		f32 sum = 0.0f;

		for (int k = -reach; k <= reach; k++)
		{
			const f32 v = std::exp(-0.5f * static_cast<f32>(k * k) / (sigma * sigma));
			kernel[static_cast<usz>(k + reach)] = v;
			sum += v;
		}

		for (f32& v : kernel)
		{
			v /= sum;
		}

		const auto at = [&](const std::vector<f32>& src, int x, int y) { return (x < 0 || y < 0 || x >= size || y >= size) ? 0.0f : src[static_cast<usz>(y) * n + static_cast<usz>(x)]; };

		for (int y = 0; y < size; y++)
		{
			for (int x = 0; x < size; x++)
			{
				f32 v = 0.0f;

				for (int k = -reach; k <= reach; k++)
				{
					v += kernel[static_cast<usz>(k + reach)] * at(disc, x + k, y);
				}

				tmp[static_cast<usz>(y) * n + static_cast<usz>(x)] = v;
			}
		}

		auto img = std::make_unique<made_image>(size, size);

		for (int y = 0; y < size; y++)
		{
			for (int x = 0; x < size; x++)
			{
				f32 v = 0.0f;

				for (int k = -reach; k <= reach; k++)
				{
					v += kernel[static_cast<usz>(k + reach)] * at(tmp, x, y + k);
				}

				img->set_alpha(x, y, v * (1.0f - disc[static_cast<usz>(y) * n + static_cast<usz>(x)]));
			}
		}

		return img;
	}

	// Pictures made once and kept for the rest of the run (as RPCS3's own home menu icons are): the overlay renderer keys its copies by
	// their address, so none of them is ever freed or replaced.
	struct made_images
	{
		std::mutex mutex;
		std::map<std::tuple<int, int, int>, std::unique_ptr<made_image>> icons; // icon, pixels, stroke in 1/100 units
		std::map<std::pair<int, int>, std::unique_ptr<made_image>> glows;       // diameter, blur
		std::unique_ptr<made_image> ramp;
	};

	made_images& images()
	{
		static made_images s;
		return s;
	}

	// TB19.8: sl1kz's atlas, decoded once: one byte a pixel, the icon's alpha (empty when it does not decode).
	const std::vector<u8>& icon_atlas()
	{
		static const std::vector<u8> s_atlas = []()
		{
			std::vector<u8> out;
			int w = 0, h = 0, channels = 0;

			if (u8* gray = stbi_load_from_memory(shelf_icons::png, static_cast<int>(sizeof(shelf_icons::png)), &w, &h, &channels, 1))
			{
				if (w == shelf_icons::cols * shelf_icons::cell && h == shelf_icons::rows * shelf_icons::cell)
				{
					out.assign(gray, gray + static_cast<usz>(w) * static_cast<usz>(h));
				}

				stbi_image_free(gray);
			}

			return out;
		}();

		return s_atlas;
	}

	// Icon `i` from sl1kz's atlas on `px` x `px` pixels (each pixel the mean of the atlas pixels it covers), or null when it has none there.
	std::unique_ptr<made_image> atlas_icon(xmb::icon i, int px)
	{
		const char* file = k_icon_files[static_cast<usz>(i)];
		const std::vector<u8>& atlas = icon_atlas();
		int index = -1;

		for (usz n = 0; *file && n < std::size(shelf_icons::names); n++)
		{
			if (std::string_view(shelf_icons::names[n]) == file)
			{
				index = static_cast<int>(n);
				break;
			}
		}

		if (index < 0 || atlas.empty())
		{
			return nullptr;
		}

		const int cell = shelf_icons::cell, stride = shelf_icons::cols * cell;
		const int ox = (index % shelf_icons::cols) * cell, oy = (index / shelf_icons::cols) * cell;
		const f32 side = static_cast<f32>(px) * k_icon_file_scale; // the icon's square, centred on the picture
		const f32 off = (static_cast<f32>(px) - side) * 0.5f;
		const f32 step = static_cast<f32>(cell) / side;           // atlas pixels per picture pixel (>= 1 at the sizes drawn)
		auto img = std::make_unique<made_image>(px, px);

		for (int y = 0; y < px; y++)
		{
			for (int x = 0; x < px; x++)
			{
				const f32 sx0 = (static_cast<f32>(x) - off) * step, sy0 = (static_cast<f32>(y) - off) * step;
				const int x0 = std::max(0, static_cast<int>(std::floor(sx0))), x1 = std::min(cell, static_cast<int>(std::ceil(sx0 + step)));
				const int y0 = std::max(0, static_cast<int>(std::floor(sy0))), y1 = std::min(cell, static_cast<int>(std::ceil(sy0 + step)));
				u32 sum = 0, n = 0;

				for (int v = y0; v < y1; v++)
				{
					for (int u = x0; u < x1; u++)
					{
						sum += atlas[static_cast<usz>(oy + v) * static_cast<usz>(stride) + static_cast<usz>(ox + u)];
						n++;
					}
				}

				img->set_alpha(x, y, n ? static_cast<f32>(sum) / (255.0f * static_cast<f32>(n)) : 0.0f);
			}
		}

		return img;
	}

	const made_image* icon_image(xmb::icon i, int px, f32 stroke)
	{
		made_images& m = images();
		std::lock_guard lock(m.mutex);
		auto& slot = m.icons[{static_cast<int>(i), px, static_cast<int>(std::lround(stroke * 100.0f))}];

		if (!slot)
		{
			// TB19.8: sl1kz's icon where there is one, else the drawn one
			slot = atlas_icon(i, px);

			if (!slot)
			{
				slot = rasterize_icon(i, px, stroke);
			}
		}

		return slot.get();
	}

	const made_image* glow_image(f32 diameter, f32 blur)
	{
		made_images& m = images();
		std::lock_guard lock(m.mutex);
		auto& slot = m.glows[{static_cast<int>(std::lround(diameter)), static_cast<int>(std::lround(blur))}];

		if (!slot)
		{
			slot = make_glow(diameter, blur);
		}

		return slot.get();
	}

	// White, opaque at the left and clear at the right.
	const made_image* ramp_image()
	{
		made_images& m = images();
		std::lock_guard lock(m.mutex);

		if (!m.ramp)
		{
			m.ramp = std::make_unique<made_image>(256, 1);

			for (int x = 0; x < 256; x++)
			{
				m.ramp->set_alpha(x, 0, 1.0f - static_cast<f32>(x) / 255.0f);
			}
		}

		return m.ramp.get();
	}

	// The icons' standard sizes on the boards (design pixels): a size between two (an animation) is drawn from the next larger one.
	constexpr std::array<f32, 9> k_icon_sizes = {16.0f, 20.0f, 22.0f, 26.0f, 36.0f, 46.0f, 60.0f, 72.0f, 84.0f};

	f32 icon_raster_size(f32 size)
	{
		for (const f32 s : k_icon_sizes)
		{
			if (size <= s + 0.01f)
			{
				return s;
			}
		}

		return std::ceil(size);
	}

	// The end of each UTF-8 character of `s` (a cut never splits one).
	std::vector<usz> char_ends(std::string_view s)
	{
		std::vector<usz> ends;

		for (usz i = 1; i <= s.size(); i++)
		{
			if (i == s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80)
			{
				ends.push_back(i);
			}
		}

		return ends;
	}
}

// overlay_fonts.cpp asks for this before it looks for a font file.
std::span<const u8> ps5_builtin_overlay_font(std::string_view name)
{
	for (const builtin_font& f : k_builtin)
	{
		if (name == f.name)
		{
			return shelf::embedded_font_file(f.face);
		}
	}

	return {};
}

namespace rsx::overlays::xmb
{
	// ---- fonts ----

	fonts::fonts()
	{
		// The glyph pages made: one or two sizes a face (CSS px), the sizes between drawn scaled from the nearest.
		constexpr std::pair<face, f32> pages[] = {
			{face::regular, 20.0f},
			{face::medium, 20.0f},
			{face::semibold, 16.0f},
			{face::semibold, 25.0f},
			{face::bold, 30.0f},
			{face::buttons, 27.0f},
		};

		for (const auto& [f, em] : pages)
		{
			// RPCS3's font code takes whole points and makes glyphs of ceil(pt * 4 / 3) px from the ascent to the descent; the em of that
			// is px / line. The point size whose em is nearest.
			const f32 line = builtin_of(f).line;
			int best_pt = 6;
			f32 best_em = 0.0f;

			for (int pt = 6; pt <= 72; pt++)
			{
				const f32 e = std::ceil(static_cast<f32>(pt) * 96.0f / 72.0f) / line;

				if (best_em == 0.0f || std::fabs(e - em) < std::fabs(best_em - em))
				{
					best_pt = pt;
					best_em = e;
				}
			}

			m_atlases.push_back({f, best_em, fontmgr::get(builtin_of(f).name, best_pt)});
		}
	}

	font* fonts::get(face f, f32 em, f32& scale) const
	{
		// The nearest size (by ratio), a larger one a little preferred: glyphs drawn smaller than made stay sharper than enlarged ones.
		const atlas* best = nullptr;
		const auto cost = [em](const atlas& a) { return std::fabs(std::log(em / a.em)) + (a.em < em ? 0.05f : 0.0f); };

		for (const atlas& a : m_atlases)
		{
			if (a.f == f && (!best || cost(a) < cost(*best)))
			{
				best = &a;
			}
		}

		if (!best || !best->ref)
		{
			scale = 1.0f;
			return nullptr;
		}

		scale = em / best->em;
		return best->ref;
	}

	// ---- canvas ----

	canvas::canvas(compiled_resource& out, const fonts& f, f32 display_scale)
		: m_out(out)
		, m_fonts(f)
		, m_scale(std::max(0.25f, display_scale))
	{
	}

	void canvas::push_alpha(f32 a)
	{
		m_alpha.push_back(alpha() * a);
	}

	void canvas::pop_alpha()
	{
		if (!m_alpha.empty())
		{
			m_alpha.pop_back();
		}
	}

	f32 canvas::alpha() const
	{
		return m_alpha.empty() ? 1.0f : m_alpha.back();
	}

	void canvas::push_clip(f32 x0, f32 y0, f32 x1, f32 y1)
	{
		areaf r(x0, y0, x1, y1);

		if (!m_clip.empty())
		{
			const areaf& o = m_clip.back();
			r = areaf(std::max(r.x1, o.x1), std::max(r.y1, o.y1), std::min(r.x2, o.x2), std::min(r.y2, o.y2));
		}

		m_clip.push_back(r);
	}

	void canvas::pop_clip()
	{
		if (!m_clip.empty())
		{
			m_clip.pop_back();
		}
	}

	compiled_resource::command& canvas::add()
	{
		compiled_resource::command& cmd = m_out.append({});

		if (!m_clip.empty())
		{
			cmd.config.clip_rect = m_clip.back();
			cmd.config.clip_region = true;
		}

		return cmd;
	}

	void canvas::sdf_quad(compiled_resource::command& cmd, f32 x, f32 y, f32 w, f32 h, f32 radius, f32 border, const color4f& inner, const color4f& edge)
	{
		cmd.config.color = inner;
		cmd.config.disable_vertex_snap = true;

		auto& sdf = cmd.config.sdf_config;
		sdf.func = sdf_function::rounded_box;
		sdf.cx = x + w * 0.5f;
		sdf.cy = y + h * 0.5f;
		sdf.hx = w * 0.5f;
		sdf.hy = h * 0.5f;
		sdf.br = std::min({radius, w * 0.5f, h * 0.5f});
		sdf.bw = border;
		sdf.border_color = edge;

		// The quad reaches a little past the edge, for its soft pixels.
		constexpr f32 m = 2.0f;
		cmd.verts.resize(4);
		cmd.verts[0].vec4(x - m, y - m, 0.0f, 0.0f);
		cmd.verts[1].vec4(x + w + m, y - m, 1.0f, 0.0f);
		cmd.verts[2].vec4(x - m, y + h + m, 0.0f, 1.0f);
		cmd.verts[3].vec4(x + w + m, y + h + m, 1.0f, 1.0f);
	}

	void canvas::fill(f32 x, f32 y, f32 w, f32 h, f32 radius, const rgba& c)
	{
		const f32 a = c.a * alpha();

		if (a < 0.002f || w <= 0.0f || h <= 0.0f)
		{
			return;
		}

		auto& cmd = add();
		const color4f col(c.r, c.g, c.b, a);

		if (radius <= 0.0f)
		{
			// A plain rectangle: its corners on the display's pixels.
			cmd.config.color = col;
			cmd.verts.resize(4);
			cmd.verts[0].vec4(x, y, 0.0f, 0.0f);
			cmd.verts[1].vec4(x + w, y, 1.0f, 0.0f);
			cmd.verts[2].vec4(x, y + h, 0.0f, 1.0f);
			cmd.verts[3].vec4(x + w, y + h, 1.0f, 1.0f);
			return;
		}

		sdf_quad(cmd, x, y, w, h, radius, 0.0f, col, col);
	}

	void canvas::outline(f32 x, f32 y, f32 w, f32 h, f32 radius, f32 width, const rgba& c)
	{
		const f32 a = c.a * alpha();

		if (a < 0.002f || w <= 0.0f || h <= 0.0f)
		{
			return;
		}

		sdf_quad(add(), x, y, w, h, radius, width, color4f(c.r, c.g, c.b, 0.0f), color4f(c.r, c.g, c.b, a));
	}

	void canvas::ring(f32 cx, f32 cy, f32 diameter, f32 width, const rgba& c)
	{
		outline(cx - diameter * 0.5f, cy - diameter * 0.5f, diameter, diameter, diameter * 0.5f, width, c);
	}

	void canvas::glow(f32 cx, f32 cy, f32 diameter, f32 blur, const rgba& c)
	{
		const made_image* img = glow_image(diameter, blur);
		const f32 size = static_cast<f32>(img->w);
		// The picture's centre is between its two middle pixels.
		image(img, cx - size * 0.5f, cy - size * 0.5f, size, size, 0.0f, c);
	}

	void canvas::hgradient(f32 x, f32 y, f32 w, f32 h, const rgba& left, const rgba& right)
	{
		// The right colour all over, and the ramp over it with the alpha that makes the left edge the left colour (exact for colours
		// of one RGB: (1 - right.a)(1 - k) = 1 - left.a).
		fill(x, y, w, h, 0.0f, right);

		if (left.a > right.a && right.a < 1.0f)
		{
			image(ramp_image(), x, y, w, h, 0.0f, rgba(left.r, left.g, left.b, (left.a - right.a) / (1.0f - right.a)));
		}
	}

	void canvas::image(const image_info_base* img, f32 x, f32 y, f32 w, f32 h, f32 radius, const rgba& tint)
	{
		const f32 a = tint.a * alpha();

		if (!img || a < 0.002f || w <= 0.0f || h <= 0.0f || !img->get_data())
		{
			return;
		}

		auto& cmd = add();
		const color4f col(tint.r, tint.g, tint.b, a);
		cmd.config.texture_ref = image_resource_id::raw_image;
		cmd.config.external_data_ref = img;
		cmd.config.disable_vertex_snap = true;

		if (radius > 0.0f)
		{
			// The rounded corners cut by the shader's rounded box (it multiplies the picture); the quad and the picture's coordinates
			// both reach a little past the edge, for the soft pixels there.
			sdf_quad(cmd, x, y, w, h, radius, 0.0f, col, col);
			constexpr f32 m = 2.0f;
			const f32 du = m / w, dv = m / h;
			cmd.verts[0].vec4(x - m, y - m, -du, -dv);
			cmd.verts[1].vec4(x + w + m, y - m, 1.0f + du, -dv);
			cmd.verts[2].vec4(x - m, y + h + m, -du, 1.0f + dv);
			cmd.verts[3].vec4(x + w + m, y + h + m, 1.0f + du, 1.0f + dv);
			return;
		}

		cmd.config.color = col;
		cmd.verts.resize(4);
		cmd.verts[0].vec4(x, y, 0.0f, 0.0f);
		cmd.verts[1].vec4(x + w, y, 1.0f, 0.0f);
		cmd.verts[2].vec4(x, y + h, 0.0f, 1.0f);
		cmd.verts[3].vec4(x + w, y + h, 1.0f, 1.0f);
	}

	void canvas::draw_icon(icon i, f32 cx, f32 cy, f32 size, f32 stroke, const rgba& c)
	{
		if (i == icon::none || i >= icon::count || size <= 0.0f)
		{
			return;
		}

		// Made at the size it has on the display (the next standard size while it grows or shrinks).
		const int px = std::max(8, static_cast<int>(std::lround(icon_raster_size(size) * m_scale)));
		image(icon_image(i, px, stroke), cx - size * 0.5f, cy - size * 0.5f, size, size, 0.0f, c);
	}

	f32 canvas::text(face f, f32 em, std::string_view s, f32 x, f32 baseline, const rgba& c, align a, f32 tracking)
	{
		if (s.empty())
		{
			return 0.0f;
		}

		f32 scale = 1.0f;
		font* fnt = m_fonts.get(f, em, scale);

		if (!fnt)
		{
			return 0.0f;
		}

		const std::u32string t = utf8_to_u32string(s);
		f32 advance = 0.0f, unused = 0.0f;
		std::vector<vertex> v = fnt->render_text_ex(advance, unused, t.c_str(), t.size(), u16{0xffff}, false);
		const f32 width = advance * scale + tracking * static_cast<f32>(t.empty() ? 0 : t.size() - 1);
		const f32 x0 = a == align::center ? x - width * 0.5f : a == align::right ? x - width : x;
		const f32 alpha_now = c.a * alpha();

		if (alpha_now >= 0.002f && !v.empty())
		{
			for (usz k = 0; k < v.size(); k++)
			{
				v[k].values[0] = x0 + v[k].values[0] * scale + tracking * static_cast<f32>(k / 4);
				v[k].values[1] = baseline + v[k].values[1] * scale;
			}

			auto& cmd = add();
			cmd.config.set_font(fnt);
			cmd.config.color = color4f(c.r, c.g, c.b, alpha_now);
			// Glyphs where they fall (the pages are made at twice their size and often drawn scaled: snapping their corners to the
			// display's pixels would stretch them unevenly).
			cmd.config.disable_vertex_snap = true;
			cmd.verts = std::move(v);
		}

		return width;
	}

	f32 canvas::text_shadowed(face f, f32 em, std::string_view s, f32 x, f32 baseline, const rgba& c, align a)
	{
		// The launcher's text_shadowed (shelf_paint.cpp): the same text a little right and down, black at 42 %.
		const f32 off = std::max(1.0f, em * 0.045f);
		text(f, em, s, x + off * 0.4f, baseline + off, rgba(0.0f, 0.0f, 0.0f, 0.42f * c.a), a);
		return text(f, em, s, x, baseline, c, a);
	}

	f32 canvas::measure(face f, f32 em, std::string_view s, f32 tracking) const
	{
		if (s.empty())
		{
			return 0.0f;
		}

		f32 scale = 1.0f;
		font* fnt = m_fonts.get(f, em, scale);

		if (!fnt)
		{
			return 0.0f;
		}

		const std::u32string t = utf8_to_u32string(s);
		f32 advance = 0.0f, unused = 0.0f;
		fnt->render_text_ex(advance, unused, t.c_str(), t.size(), u16{0xffff}, false);
		return advance * scale + tracking * static_cast<f32>(t.empty() ? 0 : t.size() - 1);
	}

	std::string canvas::fit(face f, f32 em, std::string_view s, f32 max_w) const
	{
		if (measure(f, em, s) <= max_w)
		{
			return std::string(s);
		}

		// The longest start of it that fits with "..." after it.
		const std::vector<usz> ends = char_ends(s);
		usz lo = 0, hi = ends.size();

		while (lo < hi)
		{
			const usz mid = (lo + hi + 1) / 2;
			std::string candidate(s.substr(0, ends[mid - 1]));

			if (measure(f, em, candidate + "...") <= max_w)
			{
				lo = mid;
			}
			else
			{
				hi = mid - 1;
			}
		}

		std::string out = lo ? std::string(s.substr(0, ends[lo - 1])) : std::string();

		while (!out.empty() && out.back() == ' ')
		{
			out.pop_back();
		}

		return out + "...";
	}

	std::vector<std::string> canvas::wrap(face f, f32 em, std::string_view s, f32 max_w, usz max_lines) const
	{
		// The words, and where each starts in `s`.
		std::vector<std::pair<std::string_view, usz>> words;

		for (usz i = 0; i < s.size();)
		{
			const usz space = std::min(s.find(' ', i), s.size());

			if (space > i)
			{
				words.emplace_back(s.substr(i, space - i), i);
			}

			i = space + 1;
		}

		std::vector<std::string> lines;
		std::string line;

		for (usz k = 0; k < words.size() && max_lines; k++)
		{
			std::string candidate = line.empty() ? std::string(words[k].first) : line + " " + std::string(words[k].first);

			if (line.empty() || measure(f, em, candidate) <= max_w)
			{
				line = std::move(candidate);
				continue;
			}

			lines.push_back(std::move(line));
			line = std::string(words[k].first);

			if (lines.size() == max_lines)
			{
				// No line left for the rest: the last one ends with it, cut.
				lines.back() = fit(f, em, lines.back() + " " + std::string(s.substr(words[k].second)), max_w);
				line.clear();
				break;
			}
		}

		if (!line.empty())
		{
			lines.push_back(std::move(line));
		}

		for (std::string& l : lines)
		{
			l = fit(f, em, l, max_w); // a word longer than the line
		}

		return lines;
	}

	void canvas::embed(const compiled_resource& r, f32 x, f32 y, f32 scale)
	{
		const f32 a = alpha();

		for (const compiled_resource::command& src : r.draw_commands)
		{
			compiled_resource::command& cmd = m_out.append(src);

			for (vertex& v : cmd.verts)
			{
				v.values[0] = x + v.values[0] * scale;
				v.values[1] = y + v.values[1] * scale;
			}

			auto& sdf = cmd.config.sdf_config;

			if (sdf.func != sdf_function::none)
			{
				sdf.cx = x + sdf.cx * scale;
				sdf.cy = y + sdf.cy * scale;
				sdf.hx *= scale;
				sdf.hy *= scale;
				sdf.br *= scale;
				sdf.bw *= scale;
				sdf.border_color.a *= a;
			}

			if (cmd.config.clip_region)
			{
				areaf& c = cmd.config.clip_rect;
				c = areaf(x + c.x1 * scale, y + c.y1 * scale, x + c.x2 * scale, y + c.y2 * scale);
			}

			cmd.config.color.a *= a;
		}
	}
}
