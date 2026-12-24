// PS5SX3 TB8: drawing the PS3 XMB's look with RPCS3's overlay system (the in-game menu, ps5_xmb_menu.h): the shapes, text, icons and
// soft light of the launcher's XMB (ps5/shelf, which draws with a Vulkan painter of its own) as the draw commands of an RSX overlay,
// which the overlay renderer of the game's Vulkan backend lays over the game's picture.
//
//   space     the design's 1920 x 1080 (Claude outputs/PS5SX3-XMB-design): the menu's overlay says that is its virtual size, so every
//             number of the boards is used as it is, and the renderer scales it to the display (1.0 at 1080p, 2.0 at 2160p)
//   shapes    rounded rectangles, circles and their outlines through the overlay shader's signed distance functions, edges smooth at
//             any size; a horizontal gradient and the glow of a focused ring as pictures made here once (a ramp, a blurred disc)
//   text      the launcher's own fonts (Inter, PromptFont for the controller's buttons), built into the title (ps5/shelf/shelf_font_data.h)
//             and given to RPCS3's font code under names of their own (overlay_fonts.cpp asks ps5_builtin_overlay_font() first); a few
//             sizes are made into glyph pages (1 MiB each) and the sizes between them are drawn scaled
//   icons     the boards' own stroke icons (SVG paths on a 24 x 24 grid) rasterised here with round ends, at the size they are drawn at
//             on the display, and kept for the rest of the run
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/RSX/Overlays/overlay_controls.h"

#include <string>
#include <string_view>
#include <vector>

namespace rsx::overlays::xmb
{
	// The design's screen.
	constexpr f32 screen_w = 1920.0f;
	constexpr f32 screen_h = 1080.0f;

	// Inter's vertical metrics (rpcs3/ps5/shelf/fonts: hhea ascender 1984 and descender -494 of 2048 units, capital height 1490): the
	// baseline of a line box of font size F (CSS "line-height: normal") is k_ascent * F below its top, and the box is k_line * F tall.
	constexpr f32 k_ascent = 0.96875f;
	constexpr f32 k_line = 1.2100f;
	constexpr f32 k_cap = 0.7275f;

	struct rgba
	{
		f32 r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;

		constexpr rgba() = default;
		constexpr rgba(f32 r_, f32 g_, f32 b_, f32 a_ = 1.0f) : r(r_), g(g_), b(b_), a(a_) {}

		constexpr rgba alpha(f32 k) const { return {r, g, b, a * k}; }
	};

	// #rrggbb
	constexpr rgba hex(u32 rgb, f32 a = 1.0f)
	{
		return {static_cast<f32>((rgb >> 16) & 255u) / 255.0f, static_cast<f32>((rgb >> 8) & 255u) / 255.0f, static_cast<f32>(rgb & 255u) / 255.0f, a};
	}

	// The boards' ink (#f4f6fa) and the pill's dark text (#15161a).
	constexpr rgba k_ink = hex(0xf4f6fa);
	constexpr rgba k_dark = hex(0x15161a);

	// Inter Regular, Medium, SemiBold, Inter Display Bold, PromptFont.
	enum class face : u8
	{
		regular,
		medium,
		semibold,
		bold,
		buttons,
	};

	enum class align : u8
	{
		left,
		center,
		right,
	};

	// The boards' icons (their SVG paths are in ps5_xmb_draw.cpp).
	enum class icon : u8
	{
		none,
		pad, save, wand, bolt, cup, friends, settings,
		play, camera, restart, power, reload, sliders,
		monitor, speaker, layers, gauge, bug, info, person,
		check, chevron_left, chevron_right,
		// TB19.8: sl1kz's icons of their own (drawn as save, pad, sliders and person when his atlas is missing)
		savestate, input, patches, rpcn,
		count
	};

	// PromptFont's glyphs of the controller's buttons (as the launcher's shelf_text.h names them).
	namespace button
	{
		constexpr const char* cross = "\xE2\x87\xA3";
		constexpr const char* circle = "\xE2\x87\xA2";
		constexpr const char* triangle = "\xE2\x87\xA1";
		constexpr const char* square = "\xE2\x87\xA0";
		constexpr const char* dpad = "\xE2\x86\xA2";
	}

	// The fonts of the menu, found once (on the thread that makes the menu, as RPCS3's own menus set theirs) and then only drawn with.
	class fonts
	{
	public:
		fonts();

		// The glyph pages that draw `f` at `em` px (the CSS font size), and the scale from their size to it.
		font* get(face f, f32 em, f32& scale) const;

	private:
		struct atlas
		{
			face f;
			f32 em = 0.0f;   // the em the pages are made at
			font* ref = nullptr;
		};

		std::vector<atlas> m_atlases;
	};

	// Draw commands for one frame of an overlay, in the design's space.
	class canvas
	{
	public:
		canvas(compiled_resource& out, const fonts& f, f32 display_scale);

		// Opacity, multiplied in for everything drawn until the matching pop.
		void push_alpha(f32 a);
		void pop_alpha();
		f32 alpha() const;

		// Everything drawn until the matching pop is cut to the rectangle (clips nest by intersection).
		void push_clip(f32 x0, f32 y0, f32 x1, f32 y1);
		void pop_clip();

		// A rectangle with rounded corners, filled; its outline `width` px wide inside its edge; a circle's outline.
		void fill(f32 x, f32 y, f32 w, f32 h, f32 radius, const rgba& c);
		void outline(f32 x, f32 y, f32 w, f32 h, f32 radius, f32 width, const rgba& c);
		void ring(f32 cx, f32 cy, f32 diameter, f32 width, const rgba& c);

		// CSS "box-shadow: 0 0 <blur>px <c>" of a circle: the light around it (not inside).
		void glow(f32 cx, f32 cy, f32 diameter, f32 blur, const rgba& c);

		// CSS "linear-gradient(90deg, left, right)" (colours that differ only in their alpha).
		void hgradient(f32 x, f32 y, f32 w, f32 h, const rgba& left, const rgba& right);

		// A picture in a rectangle with rounded corners.
		void image(const image_info_base* img, f32 x, f32 y, f32 w, f32 h, f32 radius, const rgba& tint);

		// One of the boards' icons, `size` px a side, its lines `stroke` units of its 24-unit grid wide.
		void draw_icon(icon i, f32 cx, f32 cy, f32 size, f32 stroke, const rgba& c);

		// Text with its baseline at `baseline`; returns its width.
		f32 text(face f, f32 em, std::string_view s, f32 x, f32 baseline, const rgba& c, align a = align::left, f32 tracking = 0.0f);

		// The same over a soft dark copy of itself (the boards' "text-shadow: 0 2px 8px rgba(0,0,0,0.45)", as the launcher draws it).
		f32 text_shadowed(face f, f32 em, std::string_view s, f32 x, f32 baseline, const rgba& c, align a = align::left);

		f32 measure(face f, f32 em, std::string_view s, f32 tracking = 0.0f) const;

		// `s` cut to `max_w` with "..." at its end when it is wider.
		std::string fit(face f, f32 em, std::string_view s, f32 max_w) const;

		// `s` in lines of at most `max_w` (broken between words; the last of `max_lines` cut with "...").
		std::vector<std::string> wrap(face f, f32 em, std::string_view s, f32 max_w, usz max_lines) const;

		// A whole compiled overlay (RPCS3's own 1280 x 720 elements: the settings pages) drawn at `scale` and moved to (x, y).
		void embed(const compiled_resource& r, f32 x, f32 y, f32 scale);

	private:
		compiled_resource::command& add();
		void sdf_quad(compiled_resource::command& cmd, f32 x, f32 y, f32 w, f32 h, f32 radius, f32 border, const color4f& inner, const color4f& edge);

		compiled_resource& m_out;
		const fonts& m_fonts;
		f32 m_scale;               // display pixels per design pixel (the icons' size on the display)
		std::vector<f32> m_alpha;
		std::vector<areaf> m_clip;
	};
}
