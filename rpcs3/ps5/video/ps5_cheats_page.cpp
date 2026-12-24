// RPCS3-PS5 (m81; PS5SX3 TB8: in the XMB): the in-game menu's Cheats category and Game Patches page (see ps5_cheats_page.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_cheats_page.h"

#include "ps5/platform/ps5_cheats_runtime.h"
#include "ps5/platform/ps5_patch_menu.h"
#include "ps5/shelf/shelf_math.h"

#include <algorithm>
#include <cmath>

namespace rsx::overlays::xmb
{
	namespace
	{
		// The game's RPCS3 patches as checkboxes, the design's InGamePatches: header at (180, 120), the line at 238, rows of 82 px from
		// 300 (eight shown, the list scrolls), the focused one lit by a bar fading to the right between two thin lines.
		class patches_page final : public page
		{
		public:
			patches_page()
				: m_rows(ps5::patchmenu::rows())
			{
			}

			usz count() const
			{
				return m_rows.size();
			}

			page_navigation on_button(pad_button button, bool is_auto_repeat, u64 auto_repeat_ms) override
			{
				const bool sound = !is_auto_repeat || auto_repeat_ms >= user_interface::m_auto_repeat_ms_interval_default;
				const int n = static_cast<int>(m_rows.size());

				switch (button)
				{
				case pad_button::dpad_up:
				case pad_button::ls_up:
					if (m_sel > 0)
					{
						m_sel--;
						if (sound) play_sound(sound_effect::cursor);
					}

					break;
				case pad_button::dpad_down:
				case pad_button::ls_down:
					if (m_sel + 1 < n)
					{
						m_sel++;
						if (sound) play_sound(sound_effect::cursor);
					}

					break;
				case pad_button::cross:
					if (m_sel < n)
					{
						play_sound(sound_effect::accept);
						const usz i = static_cast<usz>(m_sel);
						const bool on = !m_rows[i].on;
						std::string error;

						if (ps5::patchmenu::set(i, on, error))
						{
							m_rows[i].on = on;
							m_error.clear();
							m_changed_here = true;
						}
						else
						{
							rsx_log.error("Game patches: %s", error);
							m_error = error;
						}
					}

					break;
				case pad_button::circle:
					play_sound(sound_effect::cancel);
					return page_navigation::back;
				default:
					break;
				}

				// The first row shown: the focused one stays in the eight, three from the top while the list goes on.
				m_first.target = static_cast<f32>(std::clamp(m_sel - 3, 0, std::max(0, n - k_rows)));
				return page_navigation::stay;
			}

			void update(f32 dt) override
			{
				m_first.update(dt);
			}

			void on_open() override
			{
				m_changed_here = false;
			}

			// PS5SX3 TB8: left after a change, while a patch differs from what the game started with: the menu offers the restart.
			std::string restart_reason() const override
			{
				const usz differ = static_cast<usz>(std::count_if(m_rows.begin(), m_rows.end(), [](const ps5::patchmenu::row& r) { return r.on != r.on_at_boot; }));

				if (!m_changed_here || !differ)
				{
					return {};
				}

				return fmt::format("%u patch%s changed. A patch changes the game as it loads: the game has it from its next start.", differ, differ == 1 ? "" : "es");
			}

			bool moving() const override
			{
				return !m_first.settled();
			}

			void draw(canvas& c, const game_info& game, f32 dx) override
			{
				draw_page_header(c, game, icon::none, "Game Patches", game.line(), dx);
				const f32 x = 180.0f + dx;

				// "Changed: it applies when the game starts again (Restart Game)": right 110, top 138, 20 px semibold in a pill (padding
				// 10 x 18, corners 22, white at 14 %) with the restart icon, while a patch differs from what the game started with.
				if (std::any_of(m_rows.begin(), m_rows.end(), [](const ps5::patchmenu::row& r) { return r.on != r.on_at_boot; }))
				{
					const char* text = "Changed: it applies when the game starts again (Restart Game)";
					const f32 w = 18.0f + 22.0f + 14.0f + c.measure(face::semibold, 20.0f, text) + 18.0f;
					const f32 h = k_line * 20.0f + 20.0f;
					const f32 bx = 1810.0f + dx - w;
					const f32 mid = 138.0f + h * 0.5f;
					c.fill(bx, 138.0f, w, h, 22.0f, rgba(1.0f, 1.0f, 1.0f, 0.14f));
					c.draw_icon(icon::restart, bx + 18.0f + 11.0f, mid, 22.0f, 2.0f, k_ink);
					c.text(face::semibold, 20.0f, text, bx + 18.0f + 22.0f + 14.0f, mid - k_line * 20.0f * 0.5f + k_ascent * 20.0f, k_ink);
				}

				// The line under the header (what went wrong instead, when a change could not be written).
				if (m_error.empty())
				{
					c.text(face::regular, 20.0f, "A patch changes the game as it loads: a change applies at its next start (Restart Game).", x, baseline_in_box(238.0f, 20.0f), k_ink.alpha(0.8f));
				}
				else
				{
					c.text(face::regular, 20.0f, c.fit(face::regular, 20.0f, "Not changed: " + m_error, 1180.0f), x, baseline_in_box(238.0f, 20.0f), rgba(1.0f, 0.78f, 0.36f, 0.96f));
				}

				if (m_rows.empty())
				{
					// The PR's words for a game without any.
					c.text(face::semibold, 25.0f, "No RPCS3 patch for this game and version", x + 28.0f, 300.0f + 13.0f + k_ascent * 25.0f, k_ink);
					c.text(face::regular, 18.0f, "patch.yml, the title's own database, " + game.serial + "_patch.yml", x + 28.0f, 300.0f + 13.0f + k_line * 25.0f + 4.0f + k_ascent * 18.0f, k_ink.alpha(0.8f));
					draw_hints(c, x, {{button::circle, {}, "Back"}});
					return;
				}

				c.push_clip(0.0f, 300.0f, screen_w, 300.0f + k_row_h * k_rows);
				const f32 w = 1180.0f;

				for (int i = 0; i < static_cast<int>(m_rows.size()); i++)
				{
					const f32 top = 300.0f + (static_cast<f32>(i) - m_first.x) * k_row_h;

					if (top < 300.0f - k_row_h || top > 300.0f + k_row_h * k_rows)
					{
						continue;
					}

					const ps5::patchmenu::row& r = m_rows[static_cast<usz>(i)];

					if (i == m_sel)
					{
						c.hgradient(x, top, w, k_row_h, rgba(1.0f, 1.0f, 1.0f, 0.22f), rgba(1.0f, 1.0f, 1.0f, 0.04f));
						c.fill(x, top, w, 1.0f, 0.0f, rgba(1.0f, 1.0f, 1.0f, 0.35f));
						c.fill(x, top + k_row_h - 1.0f, w, 1.0f, 0.0f, rgba(1.0f, 1.0f, 1.0f, 0.35f));
					}

					// The checkbox: 30 x 30, corners 6, a 2 px edge; the check 20 px, 3 units wide.
					c.outline(x + 28.0f, top + 26.0f, 30.0f, 30.0f, 6.0f, 2.0f, k_ink.alpha(0.85f));

					if (r.on)
					{
						c.draw_icon(icon::check, x + 43.0f, top + 41.0f, 20.0f, 3.0f, k_ink);
					}

					// The name (25 px semibold) and under it the note (18 px, 80 %), the two centred in the row.
					std::string note = r.note;

					if (r.required)
					{
						// PS5SX3 TB9: a patch the game needs to run (on even with its Recommended settings off).
						note = std::string(r.on ? "Needed for this game to run" : "Needed for this game to run: turned off, it may hang") + (note.empty() ? "" : " \xC2\xB7 ") + note;
					}
					else if (r.recommended)
					{
						note = std::string(r.on ? "Recommended for this game" : "Recommended for this game: turned off, it may not run right") + (note.empty() ? "" : " \xC2\xB7 ") + note;
					}

					const f32 tx = x + 28.0f + 30.0f + 26.0f;
					const f32 tw = w - (tx - x) - 28.0f;
					const f32 col_top = top + (k_row_h - (k_line * 25.0f + 4.0f + k_line * 18.0f)) * 0.5f;
					c.text(face::semibold, 25.0f, c.fit(face::semibold, 25.0f, r.description, tw), tx, baseline_in_box(col_top, 25.0f), k_ink);
					c.text(face::regular, 18.0f, c.fit(face::regular, 18.0f, note, tw), tx, baseline_in_box(col_top + k_line * 25.0f + 4.0f, 18.0f), k_ink.alpha(0.8f));
				}

				c.pop_clip();

				draw_hints(c, x, {{button::cross, {}, "Turn on / off"}, {button::circle, {}, "Back"}});
				c.text(face::regular, 18.0f, "RPCS3's patches for this game and version \xC2\xB7 your choice is kept in config/patch_config.yml", 1810.0f + dx,
					baseline_in_box(1020.0f - k_line * 18.0f, 18.0f), k_ink.alpha(0.7f), align::right);
			}

		private:
			static constexpr f32 k_row_h = 82.0f;
			static constexpr int k_rows = 8;

			std::vector<ps5::patchmenu::row> m_rows;
			int m_sel = 0;
			shelf::spring m_first{0.0f, 15.0f, 1.0f};
			std::string m_error;
			bool m_changed_here = false; // a checkbox changed since the page was opened
		};
	}

	std::vector<item> cheat_items(const std::vector<ps5::cheats::row>& rows, const std::string& game_id, const game_info& game)
	{
		std::vector<item> out;

		if (game_id.empty())
		{
			item it;
			it.k = item::kind::info;
			it.title = "No game is running.";
			it.ic = icon::info;
			out.push_back(std::move(it));
			return out;
		}

		if (rows.empty())
		{
			// The design's InGameCheatsEmpty, with the PR's words.
			std::string folder = ps5::cheats::folder();

			while (!folder.empty() && folder.back() == '/')
			{
				folder.pop_back();
			}

			item it;
			it.k = item::kind::info;
			it.title = "No cheats for " + (game.title.empty() ? game_id : game.title);
			it.sub = "Put its Artemis / NetCheat file (\"... " + game_id + " ....ncl\") in " + folder + " and start the game again.";
			it.more = "On a PC: tools/ps5/cheats-fetch.py " + game_id + " --ftp [CONSOLE IP] fetches it from Artemis' list and sends it.";
			it.ic = icon::info;
			out.push_back(std::move(it));
			return out;
		}

		for (usz i = 0; i < rows.size(); i++)
		{
			const ps5::cheats::row& r = rows[i];
			item it;
			it.k = item::kind::cheat;
			it.title = r.title;
			it.ic = icon::bolt;
			it.index = i;
			it.sub = r.note;

			if (!r.constant)
			{
				it.sub = "Written once when turned on" + std::string(it.sub.empty() ? "" : " - ") + it.sub;
			}

			out.push_back(std::move(it));

			// An entry's second option and on: a row each ("Choice 2"), Left / Right or Cross picks.
			for (usz k = 1; k < r.choices.size(); k++)
			{
				item opt;
				opt.k = item::kind::option;
				opt.title = r.title;
				opt.ic = icon::sliders;
				opt.index = i;
				opt.option = k;
				out.push_back(std::move(opt));
			}
		}

		item off;
		off.k = item::kind::all_off;
		off.title = "Turn all off";
		off.sub = "Every cheat of " + (game.title.empty() ? game_id : game.title);

		// PS5SX3 TB8: the title's tuning that is on by default goes too, and stays off (the person's choice is kept).
		if (std::any_of(rows.begin(), rows.end(), [](const ps5::cheats::row& r) { return r.recommended; }))
		{
			off.sub += ", PS5SX3's recommended tuning too (it stays off until you turn it on)";
		}

		off.ic = icon::power;
		out.push_back(std::move(off));
		return out;
	}

	std::shared_ptr<page> make_patches_page(usz& count)
	{
		auto p = std::make_shared<patches_page>();
		count = p->count();
		return p;
	}

	std::string patches_item_line(usz count)
	{
		if (!count)
		{
			return "No RPCS3 patch for this game and version";
		}

		return fmt::format("%u patch%s for this game and version \xC2\xB7 a change applies at its next start", count, count == 1 ? "" : "es");
	}
}
