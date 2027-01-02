// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_system_dialog.h"
#include "ps5_dialog_text.h"
#include "ps5_xmb_draw.h"
#include "Emu/RSX/Overlays/overlays.h"

#include <atomic>
#include <cmath>
#include <span>
#include <utility>

// The title's own fonts (ps5_xmb_draw.cpp).
std::span<const u8> ps5_builtin_overlay_font(std::string_view name);

namespace ps5::dialogs
{
	using namespace rsx::overlays;

	struct settings
	{
		bool enabled;
		shelf::lang language;
	};

	static std::atomic<settings> s_settings{};

	// The PS5's own dialogs, in the overlay's 1280 x 720 units: a borderless,
	// square card around its content, and a bright capsule inside a detached
	// ring. A pair of capsules gives the PS5's 619 unit card.
	static constexpr f32 margin = 48.f;
	static constexpr f32 min_width = 520.f - 2 * margin;
	static constexpr f32 max_width = 740.f - 2 * margin;
	static constexpr f32 bars_width = 600.f; // fixed: captions change while a bar runs
	static constexpr f32 rail_height = 6.f;
	static constexpr f32 pill_width_min = 256.f, pill_height = 48.f, pill_gap = 11.f;
	static constexpr f32 ring_gap = 2.f, ring_width = 2.f;

	static constexpr auto inter_regular = "PS5SX3 Inter Regular";
	static constexpr auto inter_medium = "PS5SX3 Inter Medium";
	static constexpr auto inter_semibold = "PS5SX3 Inter SemiBold";

	struct typeface
	{
		font* face;
		f32 scale; // from the glyph pages' size to the size drawn
	};

	static typeface inter(const char* name, f32 em)
	{
		// A size no other overlay asks for. The pages then only ever hold
		// Inter: the first character of a page picks the file it is made from.
		// It stays close to 1:1 for 18 units at 2160p.
		font* const face = fontmgr::get(name, 23);
		return {face, em * xmb::k_line / face->get_size_px()};
	}

	static bool has_glyph(char32_t c)
	{
		// Every embedded Inter face has the same repertoire.
		static const stbtt_fontinfo info = []
		{
			stbtt_fontinfo result{};
			const auto data = ps5_builtin_overlay_font(inter_regular);
			if (data.empty() || !stbtt_InitFont(&result, data.data(), stbtt_GetFontOffsetForIndex(data.data(), 0)))
			{
				result.numGlyphs = 0;
			}
			return result;
		}();
		return info.numGlyphs && stbtt_FindGlyphIndex(&info, c);
	}

	static bool inter_covers(std::u32string_view chars)
	{
		return std::all_of(chars.begin(), chars.end(), [](char32_t c)
		{
			return c == U'\n' || text::invisible(c) || text::space(c) || has_glyph(c);
		});
	}

	static f32 measure(const typeface& type, std::string_view label)
	{
		const auto chars = utf8_to_u32string(label);
		f32 x = 0, y = 0;
		type.face->render_text_ex(x, y, chars.c_str(), chars.size(), u16{0xffff}, false);
		return x * type.scale;
	}

	static void put(compiled_resource& out, const typeface& type, std::string_view label, f32 left, f32 baseline, const xmb::rgba& color)
	{
		const auto chars = utf8_to_u32string(label);
		f32 x = 0, y = 0;
		auto verts = type.face->render_text_ex(x, y, chars.c_str(), chars.size(), u16{0xffff}, false);
		for (auto& v : verts)
		{
			v.values[0] = left + v.values[0] * type.scale;
			v.values[1] = baseline + v.values[1] * type.scale;
		}
		auto& cmd = out.append({});
		cmd.config.set_font(type.face);
		cmd.config.color = {color.r, color.g, color.b, color.a};
		cmd.config.disable_vertex_snap = true;
		cmd.verts = std::move(verts);
	}

	void configure(bool ps5_style, shelf::lang language)
	{
		s_settings.store({ps5_style, language});
	}

	static bool supported(msg_dialog_source source, const MsgDialogType& type)
	{
		switch (source)
		{
		case msg_dialog_source::_cellMsgDialog:
		case msg_dialog_source::_cellSaveData:
		case msg_dialog_source::_cellGame:
		case msg_dialog_source::_cellCrossController:
		case msg_dialog_source::_sceNp:
		case msg_dialog_source::_sceNpTrophy:
			break;
		default:
			return false;
		}

		// Internal callers can bypass Open2. Preserve the original background
		// bit and fall back before taking any text for an unfamiliar mode.
		if (type.value & ~0x33f7u)
		{
			return false;
		}
		switch (type.button_type.unshifted())
		{
		case CELL_MSGDIALOG_TYPE_BUTTON_TYPE_NONE:
			return !type.default_cursor && type.progress_bar_count <= 2;
		case CELL_MSGDIALOG_TYPE_BUTTON_TYPE_OK:
			return !type.default_cursor && !type.progress_bar_count;
		case CELL_MSGDIALOG_TYPE_BUTTON_TYPE_YESNO:
			return type.default_cursor <= 1 && !type.progress_bar_count;
		default:
			return false;
		}
	}

	std::unique_ptr<presenter> presenter::create(msg_dialog_source source, const MsgDialogType& type, bool custom_background)
	{
		const auto [enabled, language] = s_settings.load();
		if (!enabled || custom_background || !supported(source, type))
		{
			return {};
		}

		auto result = std::make_unique<presenter>();
		result->m_type = type;
		result->m_language = language;
		// A progress dialog keeps Enter inert, so that a stray press cannot stop
		// an install. Its Back has no focus: only the cancel button answers it.
		const u32 buttons = type.button_type.unshifted();
		result->m_back_focused = buttons == CELL_MSGDIALOG_TYPE_BUTTON_TYPE_YESNO ? type.default_cursor == 1 :
			buttons == CELL_MSGDIALOG_TYPE_BUTTON_TYPE_NONE && !type.disable_cancel && !type.progress_bar_count;
		return result;
	}

	bool presenter::move_focus(bool right)
	{
		return m_type.button_type.unshifted() == CELL_MSGDIALOG_TYPE_BUTTON_TYPE_YESNO && m_back_focused.exchange(right) != right;
	}

	bool presenter::region::read(guard& source, font* renderer, bool caption, f32 width)
	{
		{
			std::lock_guard lock(source.mutex);
			if (source.dirty)
			{
				source.dirty = false;
				auto next = std::move(source.text);
				if (next == text && fallback == renderer)
				{
					return false;
				}
				text = std::move(next);
			}
			else if (fallback == renderer)
			{
				return false;
			}
		}

		fallback = renderer;
		glyphs.clear();
		start = 0;
		height = 0;
		extent = 0;
		if (text.empty())
		{
			return true;
		}

		// Inter when it has the whole string, as the buttons and the menu.
		// Otherwise the original label's font and codepage resolver for all of
		// it, never two fonts in one message. Measure once, then paint those
		// exact quads. No second, conflicting word wrap.
		auto chars = text::decode(text);
		std::replace(chars.begin(), chars.end(), U'\t', U' ');
		const bool embedded = inter_covers(chars);
		const typeface type = !embedded ? typeface{renderer, 1.f} : caption ? inter(inter_medium, 15) : inter(inter_regular, 18);
		const f32 em = embedded ? type.face->get_size_px() * type.scale / xmb::k_line : renderer->get_size_px();
		std::vector<stbtt_aligned_quad> quads(chars.size());
		std::vector<f32> advances(chars.size());
		for (usz i = 0; i < chars.size(); ++i)
		{
			const auto ch = chars[i];
			if (ch == U'\n' || text::invisible(ch))
			{
				continue;
			}
			auto& q = quads[i];
			f32 y = 0;
			if (embedded && text::space(ch) && !has_glyph(ch))
			{
				type.face->get_char(U' ', advances[i], y);
				advances[i] = ch == U'\u3000' ? em : advances[i] * type.scale;
				continue;
			}
			q = type.face->get_char(ch, advances[i], y);
			for (f32* v : {&q.x0, &q.x1, &q.y0, &q.y1, &advances[i]})
			{
				*v *= type.scale;
			}
		}

		auto& cmd = glyphs.draw_commands.emplace_back();
		const auto ink = caption ? xmb::hex(0xcdd0d6) : xmb::k_ink;
		cmd.config.set_font(type.face);
		cmd.config.color = {ink.r, ink.g, ink.b, 1.f};
		cmd.config.disable_vertex_snap = true;
		cmd.verts.reserve(chars.size() * 4);
		for (const auto [begin, end] : text::wrap(chars, advances, width - 4))
		{
			// Inter's own line box keeps the lines evenly spaced.
			f32 left = 0, right = 0, pen = 0;
			f32 ascent = em * (embedded ? xmb::k_ascent : 0.8f), descent = em * (embedded ? xmb::k_line - xmb::k_ascent : 0.2f);
			for (usz i = begin; i < end; ++i)
			{
				const auto& q = quads[i];
				left = std::min(left, pen + q.x0);
				right = std::max(right, pen + q.x1);
				ascent = std::max(ascent, -q.y0);
				descent = std::max(descent, q.y1);
				pen += advances[i];
			}
			// An indivisible cluster can be wider than the region.
			const f32 scale = width / std::max(width, right - left);
			const f32 origin = -(left + right) * scale / 2;
			const f32 baseline = height + ascent + 3;
			extent = std::max(extent, (right - left) * scale);
			pen = 0;
			for (usz i = begin; i < end; ++i)
			{
				const auto& q = quads[i];
				const f32 x0 = origin + (pen + q.x0) * scale, x1 = origin + (pen + q.x1) * scale;
				if (q.x0 < q.x1 && q.y0 < q.y1)
				{
					cmd.verts.emplace_back(x0, baseline + q.y0, q.s0, q.t0);
					cmd.verts.emplace_back(x1, baseline + q.y0, q.s1, q.t0);
					cmd.verts.emplace_back(x0, baseline + q.y1, q.s0, q.t1);
					cmd.verts.emplace_back(x1, baseline + q.y1, q.s1, q.t1);
				}
				pen += advances[i];
			}
			height += std::ceil(ascent + descent) + 6;
		}
		if (cmd.verts.empty())
		{
			glyphs.clear();
		}
		return true;
	}

	void presenter::region::paint(resource& out, u64 now, f32 width)
	{
		if (glyphs.draw_commands.empty())
		{
			return;
		}

		if (!start || now < start)
		{
			start = now;
		}

		f32 offset = 0;
		if (height > window)
		{
			// No new timer or input loop. On normal refreshes, pause at both
			// ends, then retrace the text. Each caption has its own clock.
			constexpr f32 speed = 20.f, pause = 1.5f;
			const f32 distance = height - window;
			const f32 half = pause + distance / speed;
			const f32 t = static_cast<f32>(std::fmod((now - start) / 1000000.0, 2 * half));
			offset = t < half ? std::max(0.f, t - pause) * speed : distance - std::max(0.f, t - half - pause) * speed;
			offset = std::clamp(offset, 0.f, distance);
		}
		out.add(glyphs, 640, top - offset, {640 - width / 2, top, 640 + width / 2, top + window});
	}

	static const xmb::fonts& chrome_fonts()
	{
		static const xmb::fonts fonts;
		return fonts;
	}

	void presenter::layout()
	{
		using namespace xmb;
		m_chrome.clear();
		canvas c(m_chrome, chrome_fonts(), 1.f);

		const auto localize = [&](std::string_view key)
		{
			const auto label = shelf::translate(m_language, key);
			return label.empty() ? key : label;
		};
		std::string_view accept, back;
		switch (m_type.button_type.unshifted())
		{
		case CELL_MSGDIALOG_TYPE_BUTTON_TYPE_YESNO:
			accept = localize("Yes");
			back = localize("No");
			break;
		case CELL_MSGDIALOG_TYPE_BUTTON_TYPE_OK:
			accept = localize("OK");
			break;
		default:
			if (!m_type.disable_cancel)
			{
				back = localize("Back");
			}
			break;
		}

		// Every capsule is as wide as the widest label in focus, so that moving
		// the focus changes no size.
		const bool pair = !accept.empty() && !back.empty();
		const bool actions = !accept.empty() || !back.empty();
		const auto focused = inter(inter_semibold, 18), plain = inter(inter_medium, 18);
		const f32 pill_width = std::max({pill_width_min, 64 + measure(focused, accept), 64 + measure(focused, back)});

		// Reserve the insets, actions, both rails and any captions. A long body
		// gets the remaining space within the 90% safe area.
		const u32 count = m_type.progress_bar_count;
		const bool has_content = count || m_body.height;
		const f32 body_gap = count && m_body.height ? 26.f : 0.f;
		const f32 action_gap = actions && has_content ? 32.f : 0.f;
		f32 fixed = (actions ? 42 + 42 : 44 + 44) + body_gap + action_gap + (actions ? pill_height : 0.f);
		for (u32 i = 0; i < count; ++i)
		{
			auto& caption = m_captions[i];
			caption.window = std::min(caption.height, 92.f);
			fixed += (i ? 24.f : 0.f) + (caption.window ? caption.window + 8 : 0.f) + rail_height;
		}

		m_body.window = std::min(m_body.height, 648.f - fixed);
		m_width = count ? bars_width :
			std::clamp(std::max(std::ceil(m_body.extent) + 4, actions ? pair ? 2 * pill_width + pill_gap : pill_width : 0.f), min_width, max_width);
		const f32 left = 640 - m_width / 2;
		const f32 card_left = left - margin, card_width = m_width + 2 * margin;
		const f32 height = fixed + m_body.window;
		const f32 top = (720.f - height) / 2;
		if (!m_type.bg_invisible)
		{
			c.fill(0, 0, 1280, 720, 0, hex(0x08090c, 0.74f));
		}

		// Elevation, not an outline, sets the card off from a live picture. Each
		// layer is the square card's own offset curve.
		for (const auto& [spread, alpha] : {std::pair{30.f, 0.03f}, {22.f, 0.04f}, {15.f, 0.05f}, {9.f, 0.06f}, {5.f, 0.07f}, {2.f, 0.08f}})
		{
			c.fill(card_left - spread, top - spread + 5, card_width + 2 * spread, height + 2 * spread, spread, hex(0x000000, alpha));
		}
		c.fill(card_left, top, card_width, height, 0, hex(0x17191e, 0.95f));
		m_body.top = top + (actions ? 42 : 44);
		f32 y = m_body.top + m_body.window + body_gap;
		for (u32 i = 0; i < count; ++i)
		{
			auto& caption = m_captions[i];
			y += i ? 24.f : 0.f;
			caption.top = y;
			y += caption.window ? caption.window + 8 : 0.f;
			m_rails[i] = y;
			c.fill(left, y, m_width, rail_height, rail_height / 2, hex(0xffffff, 0.18f));
			y += rail_height;
		}

		if (!actions)
		{
			return;
		}

		y += action_gap;
		// Words only, as on the PS5. Enter and Back are already logical actions
		// in the input loop, whichever buttons they are on.
		const auto pill = [&](f32 cx, std::string_view label, bool focus)
		{
			const f32 x = cx - pill_width / 2;
			if (focus)
			{
				constexpr f32 out = ring_gap + ring_width;
				c.outline(x - out, y - out, pill_width + 2 * out, pill_height + 2 * out, pill_height / 2 + out, ring_width, hex(0xe4e6eb, 0.85f));
			}
			c.fill(x, y, pill_width, pill_height, pill_height / 2, focus ? hex(0xe4e6eb) : hex(0xffffff, 0.12f));
			const auto& type = focus ? focused : plain;
			put(m_chrome, type, label, cx - measure(type, label) / 2, y + (pill_height + 18 * k_cap) / 2, focus ? hex(0x111318) : k_ink);
		};
		const f32 offset = pair ? (pill_width + pill_gap) / 2 : 0.f;
		if (!accept.empty())
		{
			pill(640 - offset, accept, !m_drawn_focus);
		}
		if (!back.empty())
		{
			pill(640 + offset, back, m_drawn_focus);
		}
	}

	presenter::resource presenter::draw(guard& body, std::array<guard, 2>& captions, const std::array<bar::reading, 2>& bars,
		font* body_font, font* caption_font)
	{
		const u32 count = m_type.progress_bar_count;
		const f32 width = count ? bars_width : max_width;
		bool changed = m_body.read(body, body_font, false, width);
		for (u32 i = 0; i < count; ++i)
		{
			changed |= m_captions[i].read(captions[i], caption_font, true, width);
		}
		const bool focus = m_back_focused;
		if (changed || focus != m_drawn_focus || m_chrome.draw_commands.empty())
		{
			m_drawn_focus = focus;
			layout();
		}

		resource out = m_chrome;
		m_body.paint(out, m_now, m_width);
		xmb::canvas c(out, chrome_fonts(), 1.f);
		for (u32 i = 0; i < count; ++i)
		{
			m_captions[i].paint(out, m_now, m_width);
			const auto [value, limit] = bars[i];
			if (value > 0 && limit > 0 && std::isfinite(value) && std::isfinite(limit))
			{
				// Never narrower than its round ends.
				const f32 filled = std::max(rail_height, m_width * std::clamp(value / limit, 0.f, 1.f));
				c.fill(640 - m_width / 2, m_rails[i], filled, rail_height, rail_height / 2, xmb::hex(0xe6e8ec));
			}
		}
		return out;
	}
}
