// RPCS3-PS5 launcher ("the shelf"): the painter. What the interface draws is collected here as vertices and batches
// (a batch is a run of vertices that share a picture and a clip), and the renderer then draws them. Everything the interface
// asks for is in dp: 1080 dp is the height of the screen, whatever its size in pixels, so 2160 lines make every dp two pixels.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_math.h"
#include "shelf_text.h"

#include <string>
#include <vector>

namespace shelf
{
	struct texture; // the renderer's (a picture, or the text atlas)

	struct batch
	{
		uint32_t first = 0;
		uint32_t count = 0;
		const texture* tex = nullptr; // null: the text atlas
		bool clip = false;
		int clip_x = 0, clip_y = 0, clip_w = 0, clip_h = 0; // pixels
	};

	// A text the painter drew, where it went (dp) and how visible it was: the preview's check that no two texts overlap (TB14).
	struct text_box
	{
		rect r;
		float alpha = 1.0f;
		std::string s;
		int layer = 0; // PS5SX3 TB15: texts of a card drawn over the screen (text_layer()) are not held against those it covers
	};

	class painter
	{
	public:
		explicit painter(text_atlas& atlas)
			: m_atlas(atlas)
		{
		}

		// Starts a frame on a target of width x height pixels.
		void begin(float width_px, float height_px);

		float scale() const { return m_scale; }
		float width() const { return m_width_dp; }   // dp
		float height() const { return m_height_dp; } // dp

		// Everything drawn between push and pop is cut to the rectangle (in dp; clips nest by intersection).
		void push_clip(const rect& r);
		void pop_clip();

		// Everything drawn between push and pop has its opacity multiplied by a (opacities nest by multiplication).
		void push_alpha(float a);
		void pop_alpha();

		// A rounded rectangle, filled.
		void fill(const rect& r, float radius, const color& c);
		void gradient(const rect& r, float radius, const color& top, const color& bottom);
		// The same from left to right (the XMB's focus bars, 2026-10-17).
		void hgradient(const rect& r, float radius, const color& left, const color& right);

		// A rounded rectangle's outline, `width` dp wide and inside the rectangle.
		void outline(const rect& r, float radius, float width, const color& c);

		// A soft shadow (or a glow, in a colour) of a rounded rectangle, blurred over `blur` dp, moved by (dx, dy) dp.
		void shadow(const rect& r, float radius, float blur, const color& c, float dx = 0.0f, float dy = 0.0f);

		// A picture (the whole of it, or the part at uv) in a rounded rectangle. `tint` multiplies it; a sheen (a colour whose
		// alpha is its strength) passes over it at sheen_pos (-1 to 2).
		void picture(const texture* tex, const rect& r, float radius, const color& tint = {1, 1, 1, 1}, const color& sheen = {0, 0, 0, 0},
			float sheen_pos = 0.0f, const rect& uv = {0, 0, 1, 1});

		// A ring's arc: its centre, radius and width in dp, the angle it starts at and how far it goes (radians).
		void arc(float cx, float cy, float radius, float width, float start, float sweep, const color& c);

		// Text with the pen at (x, baseline) and px dp of em; returns its width in dp.
		float text(face f, const std::string& s, float x, float baseline, float px, const color& c, align a = align::left, float tracking = 0.0f, float weight = 0.0f);

		// The same with a soft dark shadow under it.
		float text_shadowed(face f, const std::string& s, float x, float baseline, float px, const color& c, align a = align::left, float tracking = 0.0f, float weight = 0.0f);

		// Text with its capitals centred on y (where the eye puts the middle of a line).
		float text_mid(face f, const std::string& s, float x, float y_mid, float px, const color& c, align a = align::left, float tracking = 0.0f, float weight = 0.0f);

		// With a list given, each text drawn is added to it (the preview tool; nothing on the console).
		void log_texts(std::vector<text_box>* log) { m_text_log = log; }

		// PS5SX3 TB15: what is drawn from here on covers what was drawn before (a card over the dimmed screen): its texts are logged as another
		// layer, which the preview's overlap check keeps apart.
		void text_layer() { m_text_layer++; }

		float measure(face f, const std::string& s, float px, float tracking = 0.0f);
		std::string fit(face f, const std::string& s, float px, float max_width, float tracking = 0.0f);
		std::vector<std::string> wrap(face f, const std::string& s, float px, float max_width, size_t max_lines, float tracking = 0.0f);

		float cap_height(face f, float px) const { return m_atlas.cap_height(f, px); }
		text_atlas& atlas() { return m_atlas; }

		const std::vector<vertex>& vertices() const { return m_vertices; }
		const std::vector<batch>& batches() const { return m_batches; }

	private:
		batch& open(const texture* tex);
		void close();
		void quad(const texture* tex, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, float cx, float cy,
			uint32_t c0, uint32_t c1, float hw, float hh, float radius, float k, float q);
		uint32_t packed(const color& c) const;

		text_atlas& m_atlas;
		std::vector<vertex> m_vertices;
		std::vector<batch> m_batches;
		std::vector<rect> m_clips;   // pixels
		std::vector<float> m_alphas;
		const texture* m_current = nullptr;
		std::vector<text_box>* m_text_log = nullptr;
		int m_text_layer = 0;
		float m_scale = 1.0f;
		float m_width_dp = 1920.0f;
		float m_height_dp = 1080.0f;
		float m_width_px = 1920.0f;
		float m_height_px = 1080.0f;
	};
}
