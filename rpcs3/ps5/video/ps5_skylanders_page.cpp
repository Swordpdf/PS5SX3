// PS5SX3 TB16.4 (AI-assisted): the in-game menu's Skylanders Portal page (see ps5_skylanders_page.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_skylanders_page.h"

#include "ps5/input/ps5_skylanders.h"
#include "ps5/input/ps5_toy_portal.h"
#include "ps5/shelf/shelf_math.h"

#include "Emu/localized_string.h"

#include <algorithm>

namespace rsx::overlays::xmb
{
	namespace
	{
		namespace sky = ps5::input::skylanders;

		std::string loc(localized_string_id id, const std::string& arg = {})
		{
			return get_localized_string(id, arg.c_str());
		}

		// The design's second-level page (as Game Patches): header at (180, 120), the line at 238, rows of 82 px from 300 (eight shown,
		// the list scrolls), the focused one lit by a bar fading to the right between two thin lines.
		class skylanders_page final : public page
		{
		public:
			page_navigation on_button(pad_button button, bool is_auto_repeat, u64 auto_repeat_ms) override
			{
				const bool sound = !is_auto_repeat || auto_repeat_ms >= user_interface::m_auto_repeat_ms_interval_default;

				if (sky::portal() != sky::portal_kind::emulated)
				{
					if (button == pad_button::circle)
					{
						play_sound(sound_effect::cancel);
						return page_navigation::back;
					}

					return page_navigation::stay;
				}

				const int n = m_choosing ? static_cast<int>(m_files.size()) : sky::slot_count;
				int& sel = m_choosing ? m_file_sel : m_slot_sel;

				switch (button)
				{
				case pad_button::dpad_up:
				case pad_button::ls_up:
					if (sel > 0)
					{
						sel--;
						if (sound) play_sound(sound_effect::cursor);
					}

					break;
				case pad_button::dpad_down:
				case pad_button::ls_down:
					if (sel + 1 < n)
					{
						sel++;
						if (sound) play_sound(sound_effect::cursor);
					}

					break;
				case pad_button::cross:
					play_sound(sound_effect::accept);

					if (!m_choosing)
					{
						// The files there are now; the slot's own figure focused when it is one of them.
						m_message.clear();
						m_files = sky::files();
						const sky::slot s = sky::get(m_slot_sel);
						const auto it = std::find_if(m_files.begin(), m_files.end(), [&](const sky::figure_file& f) { return s.used && f.path == s.path; });
						m_file_sel = it != m_files.end() ? static_cast<int>(it - m_files.begin()) : 0;
						m_choosing = true;
						m_first.set(static_cast<f32>(first_shown(m_file_sel, static_cast<int>(m_files.size()))));
						return page_navigation::stay;
					}

					if (m_file_sel < static_cast<int>(m_files.size()))
					{
						const sky::figure_file& f = m_files[static_cast<usz>(m_file_sel)];
						set_message(sky::place(m_slot_sel, f.path), f.label);
						m_choosing = false;
						m_first.set(0.0f);
					}

					return page_navigation::stay;
				case pad_button::square:
					if (!m_choosing)
					{
						const sky::slot s = sky::get(m_slot_sel);

						if (sky::remove(m_slot_sel))
						{
							play_sound(sound_effect::accept);
							m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_LIFTED, s.label);
							m_message_bad = false;
						}
					}

					break;
				case pad_button::circle:
					play_sound(sound_effect::cancel);

					if (m_choosing)
					{
						m_choosing = false;
						m_first.set(0.0f);
						return page_navigation::stay;
					}

					return page_navigation::back;
				default:
					break;
				}

				if (m_choosing)
				{
					m_first.target = static_cast<f32>(first_shown(m_file_sel, static_cast<int>(m_files.size())));
				}

				return page_navigation::stay;
			}

			void update(f32 dt) override
			{
				m_first.update(dt);
			}

			bool moving() const override
			{
				return !m_first.settled();
			}

			void on_open() override
			{
				m_choosing = false;
				m_message.clear();
				m_first.set(0.0f);
			}

			void draw(canvas& c, const game_info& game, f32 dx) override
			{
				draw_page_header(c, game, icon::none, loc(localized_string_id::HOME_MENU_SKYLANDERS_PORTAL), game.line(), dx);
				const f32 x = 180.0f + dx;
				const sky::portal_kind kind = sky::portal();

				if (kind != sky::portal_kind::emulated)
				{
					const std::string line = kind == sky::portal_kind::real ? loc(localized_string_id::HOME_MENU_SKYLANDERS_REAL_LINE, sky::real_portal_name())
						: loc(localized_string_id::HOME_MENU_SKYLANDERS_NO_PORTAL);
					c.text(face::regular, 20.0f, c.fit(face::regular, 20.0f, line, 1400.0f), x, baseline_in_box(238.0f, 20.0f), k_ink.alpha(0.8f));
					draw_hints(c, x, {{button::circle, {}, loc(localized_string_id::RSX_OVERLAYS_LIST_CANCEL)}});
					return;
				}

				// The line under the header: what the last button did, else where the figures come from (or which slot is being chosen for).
				if (!m_message.empty())
				{
					c.text(face::regular, 20.0f, c.fit(face::regular, 20.0f, m_message, 1400.0f), x, baseline_in_box(238.0f, 20.0f),
						m_message_bad ? rgba(1.0f, 0.78f, 0.36f, 0.96f) : k_ink.alpha(0.9f));
				}
				else
				{
					const std::string line = m_choosing ? loc(localized_string_id::HOME_MENU_SKYLANDERS_CHOOSE, std::to_string(m_slot_sel + 1))
						: loc(localized_string_id::HOME_MENU_SKYLANDERS_EMULATED_LINE, sky::main_folder());
					c.text(face::regular, 20.0f, c.fit(face::regular, 20.0f, line, 1400.0f), x, baseline_in_box(238.0f, 20.0f), k_ink.alpha(0.8f));
				}

				if (m_choosing)
				{
					draw_files(c, x);
					draw_hints(c, x, {{button::cross, {}, loc(localized_string_id::HOME_MENU_SKYLANDERS_PLACE)}, {button::circle, {}, loc(localized_string_id::RSX_OVERLAYS_LIST_CANCEL)}});
					return;
				}

				draw_slots(c, x);

				std::vector<hint> hints{{button::cross, {}, loc(localized_string_id::HOME_MENU_SKYLANDERS_PLACE)}};

				if (sky::get(m_slot_sel).used)
				{
					hints.push_back({button::square, {}, loc(localized_string_id::HOME_MENU_SKYLANDERS_LIFT)});
				}

				hints.push_back({button::circle, {}, loc(localized_string_id::RSX_OVERLAYS_LIST_CANCEL)});
				draw_hints(c, x, hints);
			}

		private:
			static constexpr f32 k_row_h = 82.0f;
			static constexpr int k_rows = 8;
			static constexpr f32 k_w = 1180.0f;

			bool m_choosing = false; // the files list (for slot m_slot_sel), else the slots
			int m_slot_sel = 0;
			int m_file_sel = 0;
			std::vector<sky::figure_file> m_files;
			shelf::spring m_first{0.0f, 15.0f, 1.0f};
			std::string m_message;
			bool m_message_bad = false;

			static int first_shown(int sel, int n)
			{
				return std::clamp(sel - 3, 0, std::max(0, n - k_rows));
			}

			void set_message(sky::result r, const std::string& label)
			{
				m_message_bad = r != sky::result::ok && r != sky::result::ok_read_only;

				switch (r)
				{
				case sky::result::ok: m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_PLACED, label); break;
				case sky::result::ok_read_only: m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_PLACED, label) + " \xC2\xB7 " + loc(localized_string_id::HOME_MENU_SKYLANDERS_READ_ONLY); break;
				case sky::result::too_small: m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_ERR_SMALL); break;
				case sky::result::in_use: m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_ERR_IN_USE); break;
				case sky::result::no_portal: m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_ERR_NO_PORTAL); break;
				default: m_message = loc(localized_string_id::HOME_MENU_SKYLANDERS_ERR_OPEN); break;
				}
			}

			// A row: the bar when focused, a disc (filled: something there), the name (25 px semibold) and its note (18 px, 80 %).
			static void draw_row(canvas& c, f32 x, f32 top, bool focused, bool filled, const std::string& title, const std::string& note)
			{
				if (focused)
				{
					c.hgradient(x, top, k_w, k_row_h, rgba(1.0f, 1.0f, 1.0f, 0.22f), rgba(1.0f, 1.0f, 1.0f, 0.04f));
					c.fill(x, top, k_w, 1.0f, 0.0f, rgba(1.0f, 1.0f, 1.0f, 0.35f));
					c.fill(x, top + k_row_h - 1.0f, k_w, 1.0f, 0.0f, rgba(1.0f, 1.0f, 1.0f, 0.35f));
				}

				c.ring(x + 43.0f, top + 41.0f, 30.0f, 2.0f, k_ink.alpha(0.85f));

				if (filled)
				{
					c.fill(x + 35.0f, top + 33.0f, 16.0f, 16.0f, 8.0f, k_ink);
				}

				const f32 tx = x + 28.0f + 30.0f + 26.0f;
				const f32 tw = k_w - (tx - x) - 28.0f;
				const f32 col_top = top + (k_row_h - (k_line * 25.0f + 4.0f + k_line * 18.0f)) * 0.5f;
				c.text(face::semibold, 25.0f, c.fit(face::semibold, 25.0f, title, tw), tx, baseline_in_box(col_top, 25.0f), filled ? k_ink : k_ink.alpha(0.6f));
				c.text(face::regular, 18.0f, c.fit(face::regular, 18.0f, note, tw), tx, baseline_in_box(col_top + k_line * 25.0f + 4.0f, 18.0f), k_ink.alpha(0.8f));
			}

			void draw_slots(canvas& c, f32 x) const
			{
				for (int i = 0; i < sky::slot_count; i++)
				{
					const sky::slot s = sky::get(i);
					std::string note = loc(localized_string_id::HOME_MENU_SKYLANDERS_SLOT, std::to_string(i + 1));

					if (s.used && s.read_only)
					{
						note += " \xC2\xB7 " + loc(localized_string_id::HOME_MENU_SKYLANDERS_READ_ONLY);
					}

					draw_row(c, x, 300.0f + static_cast<f32>(i) * k_row_h, i == m_slot_sel, s.used, s.used ? s.label : loc(localized_string_id::HOME_MENU_SKYLANDERS_EMPTY), note);
				}
			}

			void draw_files(canvas& c, f32 x) const
			{
				if (m_files.empty())
				{
					c.text(face::semibold, 25.0f, loc(localized_string_id::HOME_MENU_SKYLANDERS_NO_FILES), x + 28.0f, 300.0f + 13.0f + k_ascent * 25.0f, k_ink);
					c.text(face::regular, 18.0f, c.fit(face::regular, 18.0f, loc(localized_string_id::HOME_MENU_SKYLANDERS_WHERE, sky::main_folder()), 1400.0f), x + 28.0f,
						300.0f + 13.0f + k_line * 25.0f + 4.0f + k_ascent * 18.0f, k_ink.alpha(0.8f));
					return;
				}

				// Which files are on the portal now (their rows say so).
				std::vector<std::string> placed;

				for (int i = 0; i < sky::slot_count; i++)
				{
					const sky::slot s = sky::get(i);

					if (s.used)
					{
						placed.push_back(s.path);
					}
				}

				c.push_clip(0.0f, 300.0f, screen_w, 300.0f + k_row_h * k_rows);

				for (int i = 0; i < static_cast<int>(m_files.size()); i++)
				{
					const f32 top = 300.0f + (static_cast<f32>(i) - m_first.x) * k_row_h;

					if (top < 300.0f - k_row_h || top > 300.0f + k_row_h * k_rows)
					{
						continue;
					}

					const sky::figure_file& f = m_files[static_cast<usz>(i)];
					const bool on = std::find(placed.begin(), placed.end(), f.path) != placed.end();
					std::string note = f.where;

					if (on)
					{
						note = loc(localized_string_id::HOME_MENU_SKYLANDERS_ON_PORTAL) + " \xC2\xB7 " + note;
					}

					draw_row(c, x, top, i == m_file_sel, on, f.label, note);
				}

				c.pop_clip();
			}
		};
	}

	bool skylanders_item_wanted(const std::string& title)
	{
		// A Disney Infinity or LEGO Dimensions game has an emulated Skylanders portal too (as on the desktop), but no use for it.
		const ps5::input::toys::kind k = ps5::input::toys::game_kind(title);
		return k == ps5::input::toys::kind::skylanders || (k == ps5::input::toys::kind::none && sky::portal() != sky::portal_kind::none);
	}

	std::string skylanders_item_line()
	{
		switch (sky::portal())
		{
		case sky::portal_kind::emulated: return loc(localized_string_id::HOME_MENU_SKYLANDERS_ITEM_EMULATED, std::to_string(sky::placed()));
		case sky::portal_kind::real: return loc(localized_string_id::HOME_MENU_SKYLANDERS_ITEM_REAL);
		default: return loc(localized_string_id::HOME_MENU_SKYLANDERS_ITEM_NONE);
		}
	}

	std::shared_ptr<page> make_skylanders_page()
	{
		return std::make_shared<skylanders_page>();
	}
}
