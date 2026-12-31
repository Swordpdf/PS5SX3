// RPCS3-PS5 launcher ("the shelf"): text. A signed-distance-field atlas built lazily from a handful of faces (any size from
// one texture; a glyph gets its field the first time it is drawn), with the vertices the UI pipeline (shaders/ui.frag) takes.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace shelf
{
	// One vertex of the UI pipeline (shaders/ui.vert): pixels, the atlas or picture coordinate, pixels from a shape's
	// centre, two colours (RGBA8 as 0xAABBGGRR), four parameters (p3 is the kind) and one more.
	struct vertex
	{
		float x, y;
		float u, v;
		float lx, ly;
		uint32_t c0, c1;
		float p0, p1, p2, p3;
		float q;
	};

	static_assert(sizeof(vertex) == 52, "the pipeline's vertex stride");

	// The kinds of ui.frag (vertex::p3).
	namespace kind
	{
		constexpr float glyph = 0.0f;
		constexpr float fill = 1.0f;
		constexpr float picture = 2.0f;
		constexpr float shadow = 3.0f;
		constexpr float outline = 4.0f;
		constexpr float arc = 5.0f;
	}

	// Decodes one UTF-8 code point at *s and advances past it (a bad byte gives U+FFFD).
	uint32_t next_codepoint(const char*& s);

	enum class face : int
	{
		regular,          // Inter Regular: body text
		medium,           // Inter Medium
		semibold,         // Inter SemiBold: buttons, labels
		display_semibold, // Inter Display SemiBold
		display_bold,     // Inter Display Bold: titles
		icons,            // PromptFont: the controller's buttons
		count
	};

	enum class align
	{
		left,
		center,
		right
	};

	class text_atlas
	{
	public:
		text_atlas();
		~text_atlas();

		text_atlas(const text_atlas&) = delete;
		text_atlas& operator=(const text_atlas&) = delete;

		// TrueType or OpenType data (which must outlive the atlas) for a face. False when it cannot be read.
		bool set_face(face f, const uint8_t* data);

		// A font tried, in the order added, for a code point a face does not have (Japanese and Korean titles, for one).
		bool add_fallback(const uint8_t* data);

		// Whether the face's own font (not a fallback) has the code point: the menu offers Russian and Greek only when it can draw them
		// in its own fonts (a fallback's Cyrillic or Greek may be a different design, or lack the accents).
		bool face_has(face f, uint32_t cp) const;

		// Makes the fields of a string's glyphs now (so that drawing it later costs nothing), until `until` has come: false when there are more
		// to make. (A glyph takes about a millisecond, a Japanese or Chinese one ten.)
		bool warm(face f, const char* utf8, std::chrono::steady_clock::time_point until = std::chrono::steady_clock::time_point::max());

		// How many glyphs were made since the last call, and how long that took (for the log). (AI-assisted)
		struct work
		{
			int glyphs = 0;
			double ms = 0.0;
		};

		work take_work();

		// Width in pixels of the text at px (the em size in pixels), letter-spaced by `tracking` pixels.
		float measure(face f, const char* utf8, float px, float tracking = 0.0f);

		// The height of a capital letter and the distances from the baseline to the top and the bottom of the line.
		float cap_height(face f, float px) const;
		float ascent(face f, float px) const;
		float descent(face f, float px) const;

		// Appends the text as UI triangles with the pen at (x, baseline), and returns its width. `weight` moves the field's
		// edge: negative thins the text, positive thickens it (a tenth is a visible step).
		float add_text(std::vector<vertex>& out, face f, const char* utf8, float x, float baseline, float px, uint32_t color,
			align a = align::left, float tracking = 0.0f, float weight = 0.0f);

		// The text shortened with an ellipsis until it is at most max_width wide.
		std::string fit(face f, const std::string& text, float px, float max_width, float tracking = 0.0f);

		// The text broken at spaces into lines at most max_width wide; the last line is shortened with an ellipsis when the
		// text needs more than max_lines.
		std::vector<std::string> wrap(face f, const std::string& text, float px, float max_width, size_t max_lines, float tracking = 0.0f);

		// The atlas image (R8). take_dirty() says, once, whether glyphs were added since it last did.
		const uint8_t* pixels() const { return m_pixels.data(); }
		int width() const { return m_w; }
		int height() const { return m_h; }
		bool take_dirty();

		static constexpr float base_px = 64.0f; // the field's em size
		static constexpr int pad = 8;           // the field's padding in atlas pixels
		static constexpr float spread = 8.0f;   // the distance (in base pixels) from the edge that spans half the field's range

	private:
		struct font_data;
		struct glyph
		{
			float u0 = 0, v0 = 0, u1 = 0, v1 = 0; // in the atlas
			float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // the quad, from the pen, in base pixels (y down)
			float advance = 0;                    // in base pixels
			int font = 0;                         // which font drew it (kerning is only between glyphs of one font)
			int index = 0;                        // its glyph in that font
		};

		const glyph* find(int face_index, uint32_t cp);
		bool make_glyph(int font, uint32_t cp, glyph& g);
		float kern(int font, int prev_index, int index) const;

		std::vector<font_data*> m_fonts;
		int m_face_font[static_cast<int>(face::count)];
		std::vector<int> m_fallbacks; // the indices in m_fonts of the fallback fonts, in the order they are tried
		std::unordered_map<uint64_t, glyph> m_glyphs;
		std::vector<uint8_t> m_pixels;
		int m_w = 2048, m_h = 2048;
		int m_pen_x = 0, m_pen_y = 0, m_row_h = 0;
		bool m_dirty = true;
		work m_work;
		bool m_full_logged = false;
	};

	// PromptFont's glyphs for the controller's buttons (face::icons).
	namespace icon
	{
		constexpr const char* cross = "\xE2\x87\xA3";
		constexpr const char* circle = "\xE2\x87\xA2";
		constexpr const char* triangle = "\xE2\x87\xA1";
		constexpr const char* square = "\xE2\x87\xA0";
		constexpr const char* l1 = "\xE2\x86\xB0";
		constexpr const char* r1 = "\xE2\x86\xB1";
		constexpr const char* l2 = "\xE2\x86\xB2";
		constexpr const char* r2 = "\xE2\x86\xB3";
		constexpr const char* dpad = "\xE2\x86\xA2";
		constexpr const char* dpad_left_right = "\xE2\x86\x94"; // U+2194 is Inter's; PromptFont's own pad glyph is dpad
		constexpr const char* options = "\xE2\x88\x88";
		// TB26: Font Awesome Free's logos (tools/ps5/shelf/add-brand-glyphs.py; fonts/FontAwesome-LICENSE.txt)
		constexpr const char* discord = "\xEF\x8E\x92";   // U+F392
		constexpr const char* x_twitter = "\xEE\x98\x9B"; // U+E61B
	}
}
