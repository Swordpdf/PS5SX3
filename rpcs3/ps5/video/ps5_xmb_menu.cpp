// PS5SX3 TB8: RPCS3's in-game home menu as the PS3's XMB (see ps5_xmb_menu.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_xmb_menu.h"
#include "ps5_cheats_page.h"
#include "ps5_skylanders_page.h"

#include "ps5/platform/ps5_cheats_runtime.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/platform/ps5_sessionlog.h"
#include "ps5/shelf/shelf_math.h"

#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/FriendsList/overlay_friends_list_dialog.h"
#include "Emu/RSX/Overlays/HomeMenu/overlay_home_menu_settings.h"
#include "Emu/RSX/Overlays/Trophies/overlay_trophy_list_dialog.h"
#include "Emu/System.h"
#include "Emu/savestate_utils.hpp"
#include "ps5/platform/ps5_savestate.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <map>
#include <mutex>
#include <optional>

extern atomic_t<bool> g_user_asked_for_screenshot;

namespace rsx::overlays
{
	namespace
	{
		using namespace xmb;

		// ---- the design's numbers (InGame, InGameCheats, InGameCheatsEmpty; 1920 x 1080) ----

		constexpr f32 k_axis = 512.0f;          // the focused category's icon and every icon of its column are centred on this x
		constexpr f32 k_cat_step = 210.0f;      // the categories' icons, one line apart
		constexpr f32 k_cat_icon_y = 260.0f;    // ... their centres (the row's top 214 + 92 / 2)
		constexpr f32 k_cat_label_top = 316.0f; // the focused one's name under it (214 + 92 + 10)
		constexpr f32 k_focus_top = 384.0f;     // the focused item's top
		constexpr f32 k_above_top = 140.0f;     // the one before it, above the categories
		constexpr f32 k_ring = 50.0f;           // an item's ring, and the focused one's
		constexpr f32 k_ring_focus = 72.0f;
		constexpr f32 k_row_gap = 26.0f;
		constexpr f32 k_text_gap = 24.0f;       // from a ring to its text
		constexpr f32 k_right = 1810.0f;        // "right: 110px"
		constexpr f32 k_bottom = 1020.0f;       // "bottom: 60px"
		constexpr f32 k_hints_x = 476.0f;       // the hints start under the focused ring's left edge
		constexpr f32 k_note_w = 900.0f;        // a focused cheat's note wraps at this width

		constexpr f32 k_open_seconds = 0.15f;   // the menu fades in and out as RPCS3's own does

		f32 lerp(f32 a, f32 b, f32 t)
		{
			return a + (b - a) * t;
		}

		// The console's clock: "17/10 21:42" (the design's), or "17/10 9:42 PM" when the console shows 12 hours.
		std::string clock_text(std::time_t utc)
		{
			int64_t local = utc;
			sce_kernel_timesec timesec[2] = {};
			uint64_t dst[2] = {};

			if (sceKernelConvertUtcToLocaltime(utc, &local, &timesec[0], &dst[0]) != 0)
			{
				local = utc;
			}

			int32_t format[4] = {1, 0, 0, 0};
			const bool twelve = sceSystemServiceParamGetInt(3, &format[0]) == 0 && format[0] == 0;

			// The civil date of the day (Howard Hinnant's days_from_civil, inverted), without the C library's time zone.
			const int64_t days = local >= 0 ? local / 86400 : (local - 86399) / 86400;
			const int64_t secs = local - days * 86400;
			const int64_t z = days + 719468;
			const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
			const int64_t doe = z - era * 146097;
			const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
			const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
			const int64_t mp = (5 * doy + 2) / 153;
			const int day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
			const int month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
			const int hour = static_cast<int>(secs / 3600);
			const int minute = static_cast<int>(secs / 60 % 60);
			char text[32];

			if (twelve)
			{
				std::snprintf(text, sizeof(text), "%02d/%02d %d:%02d %s", day, month, (hour + 11) % 12 + 1, minute, hour < 12 ? "AM" : "PM");
			}
			else
			{
				std::snprintf(text, sizeof(text), "%02d/%02d %02d:%02d", day, month, hour, minute);
			}

			return text;
		}

		// The launcher's shoulder-button key (shelf_ui.cpp draw_key): its name in a rounded outline. Returns its width.
		f32 draw_key(canvas& c, f32 x, f32 mid, const std::string& label)
		{
			const f32 w = c.measure(face::semibold, 14.5f, label, 0.3f) + 20.0f;
			c.outline(x, mid - 12.0f, w, 24.0f, 8.0f, 1.6f, rgba(1.0f, 1.0f, 1.0f, 0.82f));
			c.text(face::semibold, 14.5f, label, x + w * 0.5f, mid + k_cap * 14.5f * 0.5f, rgba(1.0f, 1.0f, 1.0f, 0.94f), align::center, 0.3f);
			return w;
		}

		// A settings page of RPCS3's own (overlay_home_menu_settings.h) as a second-level page: RPCS3's controls as they are, drawn at the
		// design's scale under the XMB header.
		class settings_page final : public xmb::page
		{
		public:
			settings_page(std::shared_ptr<home_menu_page> p, icon ic)
				: m_page(std::move(p))
				, m_icon(ic)
			{
				m_page->hide_prompt_buttons();
				m_page->on_activate();
				m_page->back_color.a = 0.0f; // no panel of its own over the XMB's dimmed game
				m_page->refresh();
			}

			page_navigation on_button(pad_button button, bool is_auto_repeat, u64 auto_repeat_ms) override
			{
				// The PS button is L1 + R1 + the touch pad on the PS5, and the touch pad is also Select, which RPCS3's pages take as "back to
				// the default value": a touch pad press that comes with L1 and R1 is the menu's, not the page's.
				const auto now = std::chrono::steady_clock::now();

				if (button == pad_button::L1 || button == pad_button::R1)
				{
					m_shoulder = now;
				}
				else if (button == pad_button::select && now - m_shoulder < std::chrono::milliseconds(800))
				{
					return page_navigation::stay;
				}

				// Circle on a page with no parent is "exit" (a message box's buttons answer back or next): only that leaves the page.
				return m_page->handle_button_press(button, is_auto_repeat, auto_repeat_ms) == page_navigation::exit ? page_navigation::back : page_navigation::stay;
			}

			void draw(canvas& c, const game_info& game, f32 dx) override
			{
				draw_page_header(c, game, m_icon, m_page->title, game.line(), dx);
				// RPCS3's 1280 x 720 page, 786 x 420 of it (its Save / Discard buttons 20 under it), made 1.5 times larger: it fills the
				// design's rows from x 180 down to about y 960.
				c.embed(m_page->get_compiled(), 180.0f + dx, 255.0f, 1.5f);
				draw_hints(c, 180.0f + dx, {{button::circle, {}, "Back"}});
			}

			u64 repeat_ms(pad_button button) const override
			{
				// RPCS3's home menu steps its sliders every 10 ms while Left or Right is held.
				switch (button)
				{
				case pad_button::dpad_left:
				case pad_button::dpad_right:
				case pad_button::ls_left:
				case pad_button::ls_right:
					return 10;
				default:
					return user_interface::m_auto_repeat_ms_interval_default;
				}
			}

		private:
			std::shared_ptr<home_menu_page> m_page;
			icon m_icon;
			std::chrono::steady_clock::time_point m_shoulder{};
		};

		item action_item(std::string title, std::string sub, icon ic, std::function<page_navigation()> act)
		{
			item it;
			it.k = item::kind::action;
			it.title = std::move(title);
			it.sub = std::move(sub);
			it.ic = ic;
			it.act = std::move(act);
			return it;
		}

		item page_item(std::string title, std::string sub, icon ic, std::shared_ptr<xmb::page> p)
		{
			item it;
			it.k = item::kind::page;
			it.title = std::move(title);
			it.sub = std::move(sub);
			it.ic = ic;
			it.open = std::move(p);
			return it;
		}

		item info_item(std::string title, std::string sub, icon ic)
		{
			item it;
			it.k = item::kind::info;
			it.title = std::move(title);
			it.sub = std::move(sub);
			it.ic = ic;
			return it;
		}

		// RPCS3's Restart Game (overlay_home_menu_main_menu.cpp): the game boots again from the start, its window kept. PS5SX3 TB8: the session
		// log says so, and why ("menu": the item itself; "patches", "cheats": the menu's "Restart the game now to apply?").
		void restart_game(const char* why)
		{
			rsx_log.notice("User selected restart in home menu");
			ps5::sessionlog::event_text(std::string("[GAME] restart: {\"from\":\"home menu\",\"for\":\"") + why + "\"}");

			Emu.CallFromMainThread([]()
			{
				// Make sure we keep the game window opened
				Emu.SetContinuousMode(true);
				Emu.Restart(true);
			});
		}
	}

	namespace xmb
	{
		std::string game_info::line() const
		{
			std::string out;

			for (const std::string* part : {&title, &serial, &version})
			{
				if (!part->empty())
				{
					out += (out.empty() ? "" : " \xC2\xB7 ") + *part;
				}
			}

			return out;
		}

		void draw_page_header(canvas& c, const game_info& game, icon ic, std::string_view title, std::string_view sub, f32 dx)
		{
			// InGamePatches: at (180, 120) the game's picture, 160 x 88 with 8 px corners (an icon on a light tile for a page that is not
			// about the game itself); 26 px right of it the title (30 px bold) and the line under it (20 px, 80 %), 6 px apart, the two
			// centred on the picture.
			const f32 x = 180.0f + dx, y = 120.0f;

			if (ic == icon::none && game.icon)
			{
				c.image(game.icon, x, y, 160.0f, 88.0f, 8.0f, rgba());
			}
			else
			{
				c.fill(x, y, 160.0f, 88.0f, 8.0f, rgba(1.0f, 1.0f, 1.0f, 0.12f));
				c.draw_icon(ic == icon::none ? icon::pad : ic, x + 80.0f, y + 44.0f, 46.0f, 1.5f, k_ink);
			}

			const f32 tx = x + 160.0f + 26.0f;
			const f32 max_w = k_right - tx;
			const f32 col_h = k_line * 30.0f + (sub.empty() ? 0.0f : 6.0f + k_line * 20.0f);
			const f32 top = y + (88.0f - col_h) * 0.5f;
			c.text(face::bold, 30.0f, c.fit(face::bold, 30.0f, title, max_w), tx, baseline_in_box(top, 30.0f), k_ink);

			if (!sub.empty())
			{
				c.text(face::regular, 20.0f, c.fit(face::regular, 20.0f, sub, max_w), tx, baseline_in_box(top + k_line * 30.0f + 6.0f, 20.0f), k_ink.alpha(0.8f));
			}
		}

		void draw_hints(canvas& c, f32 x, const std::vector<hint>& hints)
		{
			// InGame: 60 px from the bottom, 20 px words at 80 %, 36 px apart; a button's glyph (27 px, as the launcher's) and the keys centred
			// on the words' capitals.
			const f32 baseline = baseline_in_box(k_bottom - k_line * 20.0f, 20.0f);
			const f32 mid = baseline - k_cap * 20.0f * 0.5f;
			c.push_alpha(0.8f);

			for (const hint& h : hints)
			{
				if (h.glyph)
				{
					x += c.text(face::buttons, 27.0f, h.glyph, x, mid + 0.66f * 27.0f * 0.5f, rgba(1.0f, 1.0f, 1.0f, 0.92f)) + 10.0f;
				}

				for (usz i = 0; i < h.keys.size(); i++)
				{
					x += draw_key(c, x, mid, h.keys[i]) + (i + 1 < h.keys.size() ? 6.0f : 12.0f);
				}

				x += c.text(face::regular, 20.0f, h.words, x, baseline, k_ink) + 36.0f;
			}

			c.pop_alpha();
		}
	}

	struct ps5_xmb_menu::impl
	{
		std::mutex mutex;

		xmb::fonts fonts;
		game_info game;
		std::unique_ptr<image_info> icon0;

		struct category
		{
			std::string name;
			icon ic = icon::none;
			std::vector<item> items;
			int sel = 0;
		};

		std::vector<category> cats;
		int cat = 0;
		int cheats_cat = -1;
		std::vector<ps5::cheats::row> cheats; // as the Cheats column shows them
		std::string cheats_game;              // ps5::cheats::game(): empty when no game runs
		std::string cheats_where;             // the cheats folder's last two names ("rpcs3/cheats")
		f32 cheats_poll = 0.0f;               // seconds until the RSX thread looks at the notes again

		std::shared_ptr<xmb::page> page;      // the second-level page shown (also while it goes away)
		bool page_open = false;
		shelf::spring page_k{0.0f, 14.0f, 1.0f}; // 0 the XMB, 1 the page

		// PS5SX3 TB8: "Restart the game now to apply?" over the menu, after a change that applies only as the game loads: Game Patches left
		// with a change, a cheat turned on that changes the game's code (or off, one that changed it). Cross restarts (Restart Game's way),
		// Circle leaves it for the next start.
		struct restart_prompt
		{
			std::string why;                  // the line under the question
			const char* kind = "";            // "patches", "cheats" (the session log's restart line)
		};

		std::optional<restart_prompt> prompt; // shown, or still going away
		bool prompt_open = false;
		shelf::spring prompt_k{0.0f, 16.0f, 1.0f}; // 0 gone, 1 shown
		bool prompt_declined = false;         // Circle once: a cheat's change asks no more while the menu is open (each row says it)
		std::vector<usz> touched;             // the cheats the person changed while the menu is open

		shelf::spring cat_x{0.0f, 14.0f, 1.0f};
		shelf::spring scroll{0.0f, 15.0f, 1.0f};
		std::map<int, shelf::spring> grow;   // per row of the column: how focused it is (0 to 1)
		f32 cat_fade = 1.0f;                 // the column fading in after a change of category

		f32 fade = 0.0f;                     // the whole menu: in at the start, out at the end
		bool closing = false;
		bool closed = false;
		page_navigation close_as = page_navigation::exit;

		u64 last_us = 0;
		f32 display_scale = 1.0f;
		std::string clock;
		std::time_t clock_minute = -1;

		// The last picture: drawn again while nothing moves or changes (and while the input thread holds the lock).
		compiled_resource last;
		bool moving = true;      // an animation is under way
		u64 version = 1;         // what the menu shows changed (a button, the cheats' notes, the clock)
		u64 drawn_version = 0;
		f32 drawn_scale = 0.0f;
		bool drawn_paused = false;

		impl()
		{
			game.title = Emu.GetTitle();
			game.serial = Emu.GetTitleID();
			game.version = Emu.GetAppVersion();

			// The game's picture, for the Game Patches page's header.
			for (const std::string& dir : {Emu.GetSfoDir(false), Emu.GetSfoDir(true)})
			{
				if (!dir.empty() && fs::is_file(dir + "/ICON0.PNG"))
				{
					icon0 = std::make_unique<image_info>(dir + "/ICON0.PNG");

					if (icon0->get_data())
					{
						break;
					}

					icon0.reset();
				}
			}

			game.icon = icon0.get();
			build();
			update_clock();
		}

		void build()
		{
			// Game (RPCS3's main menu: Resume, Take Screenshot, Restart, Exit; the PR's Game patches page in between, as the design has it).
			category game_cat{"Game", icon::pad, {}, 0};

			game_cat.items.push_back(action_item(get_localized_string(localized_string_id::HOME_MENU_RESUME), game.title.empty() ? "Back to the game" : "Back to " + game.title, icon::play, []()
			{
				rsx_log.notice("User selected resume in home menu");
				return page_navigation::exit;
			}));

			game_cat.items.push_back(action_item(get_localized_string(localized_string_id::HOME_MENU_SCREENSHOT), "A picture of the game as it is now", icon::camera, []()
			{
				rsx_log.notice("User selected screenshot in home menu");
				return page_navigation::exit_for_screenshot;
			}));

			usz patches = 0;
			std::shared_ptr<xmb::page> patches_page = make_patches_page(patches);
			game_cat.items.push_back(page_item("Game Patches", patches_item_line(patches), icon::patches, std::move(patches_page)));

			// PS5SX3 TB16.4: a Skylanders game's portal, the figures of the emulated one placed from files (ps5_skylanders_page.h).
			if (skylanders_item_wanted(game.title))
			{
				game_cat.items.push_back(page_item(get_localized_string(localized_string_id::HOME_MENU_SKYLANDERS_PORTAL), skylanders_item_line(), icon::person,
					make_skylanders_page()));
			}

			game_cat.items.push_back(action_item(get_localized_string(localized_string_id::HOME_MENU_RESTART), "Starts the game again from the beginning", icon::restart, []()
			{
				restart_game("menu");
				return page_navigation::exit;
			}));

			game_cat.items.push_back(action_item(get_localized_string(localized_string_id::HOME_MENU_EXIT_GAME), "Back to the shelf", icon::power, []()
			{
				rsx_log.notice("User selected exit game in home menu");

				Emu.CallFromMainThread([]
				{
					Emu.GracefulShutdown(true, true);
				});

				return page_navigation::stay;
			}));

			cats.push_back(std::move(game_cat));

			// Save State (RPCS3's savestate page, overlay_home_menu_savestate.cpp).
			category save_cat{"Save State", icon::savestate, {}, 0};
			const bool suspend_mode = g_cfg.savestate.suspend_emu.get();

			save_cat.items.push_back(action_item(get_localized_string(suspend_mode ? localized_string_id::HOME_MENU_SAVESTATE_AND_EXIT : localized_string_id::HOME_MENU_SAVESTATE_SAVE),
				suspend_mode ? "The snapshot, then back to the shelf" : "A snapshot of the whole game to come back to", icon::save, [suspend_mode]()
			{
				rsx_log.notice("User selected savestate in home menu");

				Emu.CallFromMainThread([suspend_mode]()
				{
					if (!suspend_mode)
					{
						// PS5SX3 TB12: the frontend boots the saved state (ps5_savestate.h), not Emu.Restart() in place.
						ps5::savestate::save_and_continue();
						return;
					}

					Emu.Kill(false, true);
				});

				return page_navigation::exit;
			}));

			for (u32 save_index = 1; !suspend_mode && save_index <= 4; save_index++)
			{
				if (!boot_current_game_savestate(true, save_index))
				{
					break;
				}

				const localized_string_id str_id = static_cast<localized_string_id>(static_cast<usz>(localized_string_id::HOME_MENU_RELOAD_SAVESTATE) + (save_index - 1));
				std::string sub;

				if (fs::stat_t st{}; fs::get_stat(get_savestate_file(Emu.GetTitleID(), Emu.GetBoot(), save_index), st))
				{
					sub = "Saved " + clock_text(static_cast<std::time_t>(st.mtime));
				}

				save_cat.items.push_back(action_item(get_localized_string(str_id), std::move(sub), icon::reload, [save_index]()
				{
					rsx_log.notice("User selected reload savestate(%u) in home menu", save_index);
					// PS5SX3 TB12: the frontend boots it (ps5_savestate.h), with the game's title ID, after the game has stopped.
					Emu.CallFromMainThread([save_index]() { ps5::savestate::reload(save_index); });
					return page_navigation::exit;
				}));
			}

			cats.push_back(std::move(save_cat));

			// Cheats (PR #7: platform/ps5_cheats_runtime.h).
			cheats_cat = static_cast<int>(cats.size());
			cheats_game = ps5::cheats::game();
			cheats = ps5::cheats::rows();
			cheats_where = ps5::cheats::folder();

			while (!cheats_where.empty() && cheats_where.back() == '/')
			{
				cheats_where.pop_back();
			}

			if (const usz last = cheats_where.rfind('/'); last != std::string::npos && last > 0)
			{
				if (const usz parent = cheats_where.rfind('/', last - 1); parent != std::string::npos)
				{
					cheats_where.erase(0, parent + 1);
				}
			}

			cats.push_back({"Cheats", icon::wand, cheat_items(cheats, cheats_game, game), 0});

			// Trophies (RPCS3's trophy list, when the game has registered its trophies).
			category trophy_cat{get_localized_string(localized_string_id::HOME_MENU_TROPHIES), icon::cup, {}, 0};
			std::string trop_name;
			{
				current_trophy_name& current_id = g_fxo->get<current_trophy_name>();
				std::lock_guard lock(current_id.mtx);
				trop_name = current_id.name;
			}

			if (!trop_name.empty())
			{
				trophy_cat.items.push_back(action_item(get_localized_string(localized_string_id::HOME_MENU_TROPHIES), game.title, icon::cup, [trop_name]()
				{
					rsx_log.notice("User selected trophies in home menu");

					Emu.CallFromMainThread([trop_name]()
					{
						if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
						{
							manager->create<rsx::overlays::trophy_list_dialog>()->show(trop_name);
						}
					});

					return page_navigation::stay;
				}));
			}
			else
			{
				trophy_cat.items.push_back(info_item("No trophies", "This game has not registered a trophy set.", icon::cup));
			}

			cats.push_back(std::move(trophy_cat));

			// Friends (RPCS3's friends list, with RPCN set up).
			category friends_cat{get_localized_string(localized_string_id::HOME_MENU_FRIENDS), icon::friends, {}, 0};

			if (rsx::overlays::friends_list_dialog::rpcn_configured())
			{
				friends_cat.items.push_back(action_item(get_localized_string(localized_string_id::HOME_MENU_FRIENDS),
					get_localized_string(localized_string_id::HOME_MENU_FRIENDS_REQUESTS) + ", " + get_localized_string(localized_string_id::HOME_MENU_FRIENDS_GAME_INVITES) + ", " +
						get_localized_string(localized_string_id::HOME_MENU_FRIENDS_BLOCKED), icon::friends, []()
				{
					rsx_log.notice("User selected friends in home menu");

					Emu.CallFromMainThread([]()
					{
						if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
						{
							const error_code result = manager->create<rsx::overlays::friends_list_dialog>()->show(true, [](s32 status)
							{
								rsx_log.notice("Closing friends list with status %d", status);
							});

							(result ? rsx_log.error : rsx_log.notice)("Opened friends list with result %d", s32{result});
						}
					});

					return page_navigation::stay;
				}));
			}
			else
			{
				rsx_log.notice("Friends list hidden in home menu. RPCN is not configured.");
				friends_cat.items.push_back(info_item("RPCN is not set up", "The launcher's Network > RPCN account signs in, then the friends list is here.", icon::rpcn));
			}

			cats.push_back(std::move(friends_cat));

			// Settings (RPCS3's settings pages, overlay_home_menu_settings.cpp; the design's order, Debug last). Each is made now, as RPCS3's
			// home menu makes its own when it opens, at RPCS3's 1280 x 720 scale (settings_page draws it larger).
			category settings_cat{get_localized_string(localized_string_id::HOME_MENU_SETTINGS), icon::settings, {}, 0};
			const auto settings_item = [](std::shared_ptr<home_menu_page> p, icon ic, std::string sub)
			{
				std::string title = p->title;
				return page_item(std::move(title), std::move(sub), ic, std::make_shared<settings_page>(std::move(p), ic));
			};

			constexpr s16 x = 0, y = 0;
			constexpr u16 w = 786, h = 420;
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_video>(x, y, w, h, false, nullptr), icon::monitor, "Resolution scale, frame limit, upscaling, V-Sync"));
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_audio>(x, y, w, h, false, nullptr), icon::speaker, "Master volume and buffering"));
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_input>(x, y, w, h, false, nullptr), icon::input, "Pads, the PS Move cursor and the camera"));
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_advanced>(x, y, w, h, false, nullptr), icon::sliders, "SPU threads, VBlank frequency, RSX accuracy"));
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_overlays>(x, y, w, h, false, nullptr), icon::layers, "Trophy pop-ups and the compiling hints"));
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_performance_overlay>(x, y, w, h, false, nullptr), icon::gauge, "More than FPS and RES"));
			settings_cat.items.push_back(settings_item(std::make_shared<home_menu_settings_debug>(x, y, w, h, false, nullptr), icon::bug, "The debug overlays and the texture LOD bias"));
			cats.push_back(std::move(settings_cat));

			select_cat(0, true);
		}

		// ---- the column and the categories ----

		category& current()
		{
			return cats[static_cast<usz>(cat)];
		}

		const item* focused() const
		{
			const category& c = cats[static_cast<usz>(cat)];
			return c.sel >= 0 && c.sel < static_cast<int>(c.items.size()) ? &c.items[static_cast<usz>(c.sel)] : nullptr;
		}

		bool select_row(int row, bool instant)
		{
			category& c = current();

			if (c.items.empty())
			{
				return false;
			}

			row = std::clamp(row, 0, static_cast<int>(c.items.size()) - 1);

			if (instant)
			{
				grow.clear();
				grow[row] = shelf::spring(1.0f, 17.0f, 0.85f);
				scroll.set(static_cast<f32>(row));
			}
			else if (row != c.sel)
			{
				if (grow.count(c.sel))
				{
					grow[c.sel].target = 0.0f;
				}

				shelf::spring& s = grow[row];

				if (s.omega != 17.0f)
				{
					s = shelf::spring(0.0f, 17.0f, 0.85f);
				}

				s.target = 1.0f;
				scroll.target = static_cast<f32>(row);
			}
			else
			{
				return false;
			}

			c.sel = row;
			return true;
		}

		bool select_cat(int to, bool instant)
		{
			to = std::clamp(to, 0, static_cast<int>(cats.size()) - 1);

			if (to == cat && !instant)
			{
				return false;
			}

			cat = to;
			cat_x.target = static_cast<f32>(to);

			if (instant)
			{
				cat_x.set(static_cast<f32>(to));
			}
			else
			{
				cat_fade = 0.0f;
			}

			select_row(current().sel, true);
			cheats_poll = 0.0f;
			return true;
		}

		// The Cheats column again from ps5::cheats (on the input thread: the cheats' lock is taken while the menu's is held, never the other
		// way round).
		void set_cheats(std::vector<ps5::cheats::row> rows)
		{
			// PS5SX3 TB8: a cheat the person changed here that a restart now applies (on: it changes the game's code, which the PPU compiled
			// as the game loaded; off: it changed it) brings the question at once, unless they said "Not now" already.
			for (usz i = 0; i < rows.size() && !prompt_declined && !prompt_open; i++)
			{
				const bool before = i < cheats.size() && cheats[i].restart;

				if (rows[i].restart && !before && std::find(touched.begin(), touched.end(), i) != touched.end())
				{
					show_prompt(rows[i].on ? "\"" + rows[i].title + "\" changes the game's code, which the game compiled as it loaded: it has the cheat from its next start."
						: "\"" + rows[i].title + "\" changed the game's code: the code is as it was from the game's next start.", "cheats");
				}
			}

			cheats = std::move(rows);
			version++;
			category& c = cats[static_cast<usz>(cheats_cat)];
			c.items = cheat_items(cheats, cheats_game, game);
			c.sel = std::clamp(c.sel, 0, std::max(0, static_cast<int>(c.items.size()) - 1));
		}

		void touch(usz index)
		{
			if (std::find(touched.begin(), touched.end(), index) == touched.end())
			{
				touched.push_back(index);
			}
		}

		void show_prompt(std::string why, const char* kind)
		{
			prompt = restart_prompt{std::move(why), kind};
			prompt_open = true;
			prompt_k.target = 1.0f;
			version++;
			rsx_log.notice("Home menu: asking for a restart (%s)", kind);
		}

		// ---- input (the overlay manager's input thread, the lock held) ----

		void start_close(page_navigation as)
		{
			if (!closing)
			{
				closing = true;
				close_as = as;
			}
		}

		void on_button(pad_button button, bool is_auto_repeat, u64 repeat_ms)
		{
			if (closing)
			{
				return;
			}

			version++;

			// L1 + R1 + the touch pad again: back to the game.
			if (button == pad_button::ps)
			{
				play_sound(sound_effect::cancel);
				start_close(page_navigation::exit);
				return;
			}

			// A quick auto repeat would make a nasty noise of the cursor sound (RPCS3's pages leave it out too).
			const bool sound = !is_auto_repeat || repeat_ms >= user_interface::m_auto_repeat_ms_interval_default;

			// PS5SX3 TB8: "Restart the game now to apply?": Cross restarts, Circle not now; nothing else while it shows.
			if (prompt && prompt_open)
			{
				if (button == pad_button::cross && !is_auto_repeat)
				{
					play_sound(sound_effect::accept);
					restart_game(prompt->kind);
					start_close(page_navigation::exit);
				}
				else if (button == pad_button::circle && !is_auto_repeat)
				{
					play_sound(sound_effect::cancel);
					rsx_log.notice("Home menu: no restart now (%s): the change applies at the game's next start", prompt->kind);
					prompt_declined = prompt_declined || std::string_view(prompt->kind) == "cheats";
					prompt_open = false;
					prompt_k.target = 0.0f;
				}

				return;
			}

			if (page && page_open)
			{
				switch (page->on_button(button, is_auto_repeat, repeat_ms))
				{
				case page_navigation::back:
					page_open = false;
					page_k.target = 0.0f;

					// A change on it that applies as the game loads (Game Patches): the question at once.
					if (std::string why = page->restart_reason(); !why.empty())
					{
						show_prompt(std::move(why), "patches");
					}

					break;
				case page_navigation::exit:
				case page_navigation::exit_for_screenshot:
					start_close(page_navigation::exit);
					break;
				default:
					break;
				}

				return;
			}

			category& c = current();
			const item* it = focused();
			const bool has_choice = it && ((it->k == item::kind::cheat && it->index < cheats.size() && !cheats[it->index].choices.empty()) || it->k == item::kind::option);

			switch (button)
			{
			case pad_button::dpad_up:
			case pad_button::ls_up:
				if (select_row(c.sel - 1, false) && sound) play_sound(sound_effect::cursor);
				break;
			case pad_button::dpad_down:
			case pad_button::ls_down:
				if (select_row(c.sel + 1, false) && sound) play_sound(sound_effect::cursor);
				break;
			case pad_button::dpad_left:
			case pad_button::ls_left:
			case pad_button::dpad_right:
			case pad_button::ls_right:
			{
				const int step = (button == pad_button::dpad_left || button == pad_button::ls_left) ? -1 : 1;

				if (has_choice)
				{
					// The design's Left / Right: the focused cheat's choice.
					const usz index = it->index;
					ps5::cheats::choose(index, it->k == item::kind::option ? it->option : 0, step);
					touch(index);
					set_cheats(ps5::cheats::rows());
					if (sound) play_sound(sound_effect::cursor);
				}
				else if (select_cat(cat + step, false) && sound)
				{
					play_sound(sound_effect::cursor);
				}

				break;
			}
			case pad_button::cross:
				if (it)
				{
					activate(*it);
				}

				break;
			case pad_button::circle:
				play_sound(sound_effect::cancel);
				start_close(page_navigation::exit);
				break;
			default:
				break;
			}
		}

		void activate(const item& it)
		{
			switch (it.k)
			{
			case item::kind::action:
			{
				play_sound(sound_effect::accept);
				const page_navigation nav = it.act ? it.act() : page_navigation::stay;

				if (nav == page_navigation::exit || nav == page_navigation::exit_for_screenshot)
				{
					start_close(nav);
				}

				break;
			}
			case item::kind::page:
				if (it.open)
				{
					play_sound(sound_effect::accept);
					rsx_log.notice("User selected '%s' in the home menu", it.title);
					page = it.open;
					page->on_open();
					page_open = true;
					page_k.target = 1.0f;
				}

				break;
			case item::kind::cheat:
				play_sound(sound_effect::accept);
				ps5::cheats::toggle(it.index);
				touch(it.index);
				set_cheats(ps5::cheats::rows());
				break;
			case item::kind::option:
				play_sound(sound_effect::accept);
				ps5::cheats::choose(it.index, it.option, 1);
				touch(it.index);
				set_cheats(ps5::cheats::rows());
				break;
			case item::kind::all_off:
				play_sound(sound_effect::accept);
				ps5::cheats::all_off();

				for (usz i = 0; i < cheats.size(); i++)
				{
					touch(i);
				}

				set_cheats(ps5::cheats::rows());
				break;
			case item::kind::info:
				break;
			}
		}

		// ---- time (the RSX thread, the lock held) ----

		void update_clock()
		{
			const std::time_t now = std::time(nullptr);

			if (now / 60 != clock_minute)
			{
				clock_minute = now / 60;
				clock = clock_text(now);
				version++;
			}
		}

		void animate(f32 dt)
		{
			fade = closing ? std::max(0.0f, fade - dt / k_open_seconds) : std::min(1.0f, fade + dt / k_open_seconds);
			cat_x.update(dt);
			scroll.update(dt);
			page_k.update(dt);
			cat_fade = std::min(1.0f, cat_fade + dt * 5.0f);

			for (auto it = grow.begin(); it != grow.end();)
			{
				it->second.update(dt);
				it = it->second.target == 0.0f && it->second.x < 0.002f ? grow.erase(it) : std::next(it);
			}

			if (page)
			{
				page->update(dt);

				if (!page_open && page_k.x < 0.002f)
				{
					page.reset(); // gone: the item keeps it for the next time
				}
			}

			prompt_k.update(dt);

			if (prompt && !prompt_open && prompt_k.x < 0.002f)
			{
				prompt.reset();
			}

			// The notes of the Cheats column can change without a button: an entry that changed the game's code says "Restart the game
			// to apply" once the main thread's loop has run it. Looked at twice a second, never waiting for the cheats' lock.
			if (cat == cheats_cat && !page && !cheats_game.empty())
			{
				cheats_poll -= dt;

				if (cheats_poll <= 0.0f)
				{
					cheats_poll = 0.5f;
					std::vector<ps5::cheats::row> rows;

					if (ps5::cheats::try_rows(rows) && rows.size() == cheats.size())
					{
						bool changed = false;

						for (usz i = 0; i < rows.size() && !changed; i++)
						{
							changed = rows[i].note != cheats[i].note || rows[i].on != cheats[i].on || rows[i].choices != cheats[i].choices;
						}

						if (changed)
						{
							set_cheats(std::move(rows));
						}
					}
				}
			}

			update_clock();

			moving = closing || fade < 1.0f || cat_fade < 1.0f || !cat_x.settled() || !scroll.settled() || !page_k.settled() || (page && page->moving()) ||
				!prompt_k.settled() || std::any_of(grow.begin(), grow.end(), [](const auto& g) { return !g.second.settled(); });
		}

		// ---- drawing (the RSX thread, the lock held) ----

		void draw(canvas& c)
		{
			c.push_alpha(fade);
			const f32 k = shelf::ease_in_out_cubic(std::clamp(page_k.x, 0.0f, 1.0f));

			// The game dimmed: the XMB's rgba(10, 11, 14, 0.66), a page's rgba(8, 9, 12, 0.78).
			c.fill(0.0f, 0.0f, screen_w, screen_h, 0.0f, rgba(lerp(10.0f, 8.0f, k) / 255.0f, lerp(11.0f, 9.0f, k) / 255.0f, lerp(14.0f, 12.0f, k) / 255.0f, lerp(0.66f, 0.78f, k)));

			if (k < 0.998f)
			{
				// (Fainter under "Restart the game now to apply?", so that nothing of it shows through the question's panel.)
				c.push_alpha((1.0f - k) * (1.0f - 0.65f * std::clamp(prompt_k.x, 0.0f, 1.0f)));
				draw_xmb(c);
				c.pop_alpha();
			}

			if (page && k > 0.002f)
			{
				c.push_alpha(k);
				page->draw(c, game, (1.0f - k) * 60.0f);
				c.pop_alpha();
			}

			if (prompt && prompt_k.x > 0.002f)
			{
				c.push_alpha(shelf::ease_out_cubic(std::clamp(prompt_k.x, 0.0f, 1.0f)));
				draw_prompt(c, *prompt);
				c.pop_alpha();
			}

			c.pop_alpha();
		}

		// PS5SX3 TB8: "Restart the game now to apply?" as the design's dialogs are (DeleteGame: the page dimmed to rgba(8, 9, 12, 0.72); a
		// panel 1000 px wide from x 460, padding 44 x 48, corners 18, rgba(22, 24, 29, 0.94) with a 1 px edge at 14 %; its header the game's
		// picture, 160 x 88, and the title, 30 px bold, with the line under it, 19 px at 80 %; the buttons 56 px pills, 22 px; the hints along
		// the bottom from x 460), centred on the screen.
		void draw_prompt(canvas& c, const restart_prompt& p)
		{
			c.fill(0.0f, 0.0f, screen_w, screen_h, 0.0f, rgba(8.0f / 255.0f, 9.0f / 255.0f, 12.0f / 255.0f, 0.72f));

			const f32 x = 460.0f, w = 1000.0f, pad_x = 48.0f, pad_y = 44.0f;
			const f32 inner = w - pad_x * 2.0f;
			const std::vector<std::string> why = c.wrap(face::regular, 21.0f, p.why, inner, 3);
			const char* note = "Restart Game starts the game again from the beginning: what you have not saved is lost.";
			const f32 why_h = 1.45f * 21.0f * static_cast<f32>(why.size());
			const f32 h = pad_y + 88.0f + 24.0f + why_h + 12.0f + k_line * 18.0f + 30.0f + 56.0f + pad_y;
			const f32 top = std::round((screen_h - h) * 0.5f) - 20.0f;

			c.fill(x, top, w, h, 18.0f, rgba(22.0f / 255.0f, 24.0f / 255.0f, 29.0f / 255.0f, 0.94f));
			c.outline(x, top, w, h, 18.0f, 1.0f, rgba(1.0f, 1.0f, 1.0f, 0.14f));

			// The header: the game's picture (the restart icon on a light tile when it has none), the question and the game.
			const f32 hx = x + pad_x, hy = top + pad_y;

			if (game.icon)
			{
				c.image(game.icon, hx, hy, 160.0f, 88.0f, 8.0f, rgba());
			}
			else
			{
				c.fill(hx, hy, 160.0f, 88.0f, 8.0f, rgba(1.0f, 1.0f, 1.0f, 0.12f));
				c.draw_icon(icon::restart, hx + 80.0f, hy + 44.0f, 46.0f, 1.5f, k_ink);
			}

			const f32 tx = hx + 160.0f + 26.0f;
			const std::string line = game.line();
			const f32 col_h = k_line * 30.0f + (line.empty() ? 0.0f : 6.0f + k_line * 19.0f);
			const f32 col_top = hy + (88.0f - col_h) * 0.5f;
			c.text(face::bold, 30.0f, c.fit(face::bold, 30.0f, "Restart the game now to apply?", x + w - pad_x - tx), tx, baseline_in_box(col_top, 30.0f), k_ink);

			if (!line.empty())
			{
				c.text(face::regular, 19.0f, c.fit(face::regular, 19.0f, line, x + w - pad_x - tx), tx, baseline_in_box(col_top + k_line * 30.0f + 6.0f, 19.0f), k_ink.alpha(0.8f));
			}

			// What changed (21 px, line-height 1.45, 88 %), and what a restart costs (18 px, 75 %).
			f32 y = hy + 88.0f + 24.0f;

			for (const std::string& l : why)
			{
				c.text(face::regular, 21.0f, l, hx, y + (1.45f * 21.0f - k_line * 21.0f) * 0.5f + k_ascent * 21.0f, k_ink.alpha(0.88f));
				y += 1.45f * 21.0f;
			}

			y += 12.0f;
			c.text(face::regular, 18.0f, c.fit(face::regular, 18.0f, note, inner), hx, baseline_in_box(y, 18.0f), k_ink.alpha(0.75f));

			// The buttons, right-aligned: "Not now" outlined, "Restart Game" light (Cross: the question's answer).
			const f32 by = top + h - pad_y - 56.0f;
			const auto pill = [&](f32 right, const char* glyph, const char* words, bool light)
			{
				const f32 gw = c.measure(face::buttons, 26.0f, glyph);
				const f32 tw = c.measure(face::semibold, 22.0f, words);
				const f32 pw = 34.0f + gw + 12.0f + tw + 34.0f;
				const f32 px = right - pw;
				const f32 mid = by + 28.0f;

				if (light)
				{
					c.fill(px, by, pw, 56.0f, 28.0f, rgba(1.0f, 1.0f, 1.0f, 0.2f));
					c.outline(px, by, pw, 56.0f, 28.0f, 1.0f, rgba(1.0f, 1.0f, 1.0f, 0.5f));
				}
				else
				{
					c.outline(px, by, pw, 56.0f, 28.0f, 1.0f, rgba(1.0f, 1.0f, 1.0f, 0.32f));
				}

				c.text(face::buttons, 26.0f, glyph, px + 34.0f, mid + 0.66f * 26.0f * 0.5f, rgba(1.0f, 1.0f, 1.0f, 0.92f));
				c.text(face::semibold, 22.0f, words, px + 34.0f + gw + 12.0f, mid + k_cap * 22.0f * 0.5f, k_ink); // its capitals centred
				return pw;
			};

			const f32 restart_w = pill(x + w - pad_x, button::cross, "Restart Game", true);
			pill(x + w - pad_x - restart_w - 14.0f, button::circle, "Not now", false);

			// The hints, as every page has them.
			draw_hints(c, x, {{button::cross, {}, "Restart Game"}, {button::circle, {}, "Not now: it applies at the game's next start"}});
		}

		void draw_status(canvas& c)
		{
			// Top right (right 110, top 64), 22 px apart on one line: "Game paused" while the emulator is paused (only with "Pause
			// Emulation During Home Menu", off by default), the game, the console's date and time.
			const f32 mid = 64.0f + k_line * 24.0f * 0.5f;
			const auto baseline = [&](f32 em) { return mid - k_line * em * 0.5f + k_ascent * em; };
			f32 x = k_right;
			x -= c.text(face::medium, 24.0f, clock, x, baseline(24.0f), k_ink.alpha(0.92f), align::right) + 22.0f;

			if (const std::string line = game.line(); !line.empty())
			{
				x -= c.text(face::medium, 20.0f, c.fit(face::medium, 20.0f, line, 900.0f), x, baseline(20.0f), k_ink.alpha(0.85f), align::right) + 22.0f;
			}

			if (Emu.IsPaused())
			{
				// font 18 bold, padding 5 x 14, corners 14, white at 16 %
				const f32 w = c.measure(face::semibold, 18.0f, "Game paused") + 28.0f;
				const f32 h = k_line * 18.0f + 10.0f;
				c.fill(x - w, mid - h * 0.5f, w, h, 14.0f, rgba(1.0f, 1.0f, 1.0f, 0.16f));
				c.text(face::semibold, 18.0f, "Game paused", x - w + 14.0f, baseline(18.0f), k_ink);
			}
		}

		// The height of a row's text column when it is focused (the cheats' notes wrap at 900 px), and the note's lines.
		struct column
		{
			f32 h = 0.0f;
			f32 gap = 4.0f;
			std::vector<std::string> lines;
		};

		column focused_column(canvas& c, const item& it, f32 text_x) const
		{
			column col;
			const bool cheat_row = it.k == item::kind::cheat || it.k == item::kind::option;
			col.gap = cheat_row ? 6.0f : 4.0f;

			if (!it.sub.empty())
			{
				col.lines = cheat_row ? c.wrap(face::regular, 20.0f, it.sub, k_note_w, 3) : std::vector<std::string>{c.fit(face::regular, 20.0f, it.sub, k_right - text_x)};
			}

			col.h = k_line * 30.0f + (col.lines.empty() ? 0.0f : col.gap + k_line * 20.0f * static_cast<f32>(col.lines.size()));
			return col;
		}

		void draw_xmb(canvas& c)
		{
			draw_status(c);

			// The categories: the focused one's icon larger and named under it.
			for (usz i = 0; i < cats.size(); i++)
			{
				const f32 off = static_cast<f32>(i) - cat_x.x;
				const f32 cx = k_axis + off * k_cat_step;

				if (cx < -120.0f || cx > screen_w + 120.0f)
				{
					continue;
				}

				const f32 f = shelf::saturate(1.0f - std::fabs(off));
				c.draw_icon(cats[i].ic, cx, k_cat_icon_y, lerp(60.0f, 84.0f, f), 1.5f, k_ink.alpha(lerp(0.62f, 1.0f, f)));

				if (f > 0.01f)
				{
					c.text_shadowed(face::semibold, 25.0f, cats[i].name, cx, baseline_in_box(k_cat_label_top, 25.0f), k_ink.alpha(f), align::center);
				}
			}

			const category& cc = cats[static_cast<usz>(cat)];
			const item* it = focused();

			// The column, fading in after a change of category.
			c.push_alpha(shelf::ease_out_cubic(cat_fade));

			if (cc.items.size() == 1 && cc.items[0].k == item::kind::info && cat == cheats_cat)
			{
				draw_info(c, cc.items[0]);
			}
			else
			{
				const f32 s = scroll.x;
				const int n = static_cast<int>(cc.items.size());
				const int first = std::max(0, static_cast<int>(std::floor(s)) - 3);
				const int last = std::min(n - 1, static_cast<int>(std::ceil(s)) + 10);
				const f32 focus_h = it ? std::max(k_ring_focus, focused_column(c, *it, k_axis + k_ring_focus * 0.5f + k_text_gap).h) : k_ring_focus;

				for (int i = first; i <= last; i++)
				{
					const auto g = grow.find(i);
					const f32 gr = g == grow.end() ? 0.0f : shelf::saturate(g->second.x);
					const f32 d = static_cast<f32>(i) - s;
					f32 top = 0.0f, a = 1.0f;

					if (d >= 0.0f)
					{
						top = d <= 1.0f ? k_focus_top + d * (focus_h + k_row_gap) : k_focus_top + focus_h + k_row_gap + (d - 1.0f) * (k_ring + k_row_gap);
					}
					else if (d >= -1.0f)
					{
						top = lerp(k_focus_top, k_above_top, -d);
						a = lerp(1.0f, 0.55f, -d);
					}
					else
					{
						top = k_above_top + (d + 1.0f) * (k_ring + k_row_gap);
						a = 0.55f * shelf::saturate(2.0f + d);
					}

					a *= 1.0f - shelf::smoothstep(940.0f, 1012.0f, top + lerp(k_ring, focus_h, gr));

					if (a > 0.003f)
					{
						draw_row(c, cc.items[static_cast<usz>(i)], top, gr, a);
					}
				}
			}

			c.pop_alpha();

			// Bottom right: where the focused cheat comes from ("From rpcs3/cheats: Demon's Souls BLUS30443 01.00.ncl"; PS5SX3 TB8: "Built into
			// PS5SX3: ..." for the title's own files).
			if (cat == cheats_cat && it && (it->k == item::kind::cheat || it->k == item::kind::option) && it->index < cheats.size() && !cheats[it->index].file.empty())
			{
				const std::string text = (cheats[it->index].shipped ? "Built into PS5SX3: " : "From " + cheats_where + ": ") + cheats[it->index].file;
				c.text(face::regular, 18.0f, c.fit(face::regular, 18.0f, text, 760.0f), k_right, baseline_in_box(k_bottom - k_line * 18.0f, 18.0f), k_ink.alpha(0.7f), align::right);
			}

			// The hints (the design's words for each category).
			std::vector<hint> hints;

			if (cat == cheats_cat)
			{
				if (it && it->k != item::kind::info)
				{
					hints.push_back({button::cross, {}, "On / Off"});

					if (it->k == item::kind::option || (it->k == item::kind::cheat && it->index < cheats.size() && !cheats[it->index].choices.empty()))
					{
						hints.push_back({button::dpad, {}, "Choice"});
					}
				}

				hints.push_back({button::circle, {}, "Back to the game"});
			}
			else
			{
				hints.push_back({nullptr, {"L1", "R1", "Touch"}, "Close"});

				if (it && it->k != item::kind::info)
				{
					hints.push_back({button::cross, {}, "Choose"});
				}

				hints.push_back({button::circle, {}, "Back to the game"});
			}

			// (Under "Restart the game now to apply?", whose own hints take their place.)
			c.push_alpha(1.0f - std::clamp(prompt_k.x, 0.0f, 1.0f));
			draw_hints(c, k_hints_x, hints);
			c.pop_alpha();
		}

		// One row of the column, its top at `top`, `gr` focused (0 to 1): the ring and its icon, the name, and for the focused one the
		// line under it; a cheat's ON / OFF pill and choice.
		void draw_row(canvas& c, const item& it, f32 top, f32 gr, f32 a)
		{
			const bool cheat_row = it.k == item::kind::cheat || it.k == item::kind::option;
			const ps5::cheats::row* row = cheat_row && it.index < cheats.size() ? &cheats[it.index] : nullptr;
			const f32 ring = lerp(k_ring, k_ring_focus, gr);
			const f32 tx = k_axis + ring * 0.5f + k_text_gap;
			// (A row that is not focused at all needs nothing of its focused layout.)
			const column col = gr > 0.0f ? focused_column(c, it, k_axis + k_ring_focus * 0.5f + k_text_gap) : column{};
			const f32 row_h = lerp(k_ring, std::max(k_ring_focus, col.h), gr);
			const f32 cy = top + row_h * 0.5f;

			// An unfocused row at 80 %, as a whole (the design's opacity on the row).
			c.push_alpha(a * lerp(0.8f, 1.0f, gr));

			if (gr > 0.01f)
			{
				c.glow(k_axis, cy, ring, 28.0f, rgba(1.0f, 1.0f, 1.0f, 0.35f * gr));
			}

			c.ring(k_axis, cy, ring, 2.0f, k_ink.alpha(0.8f));
			c.draw_icon(it.ic, k_axis, cy, lerp(26.0f, 36.0f, gr), 1.6f, k_ink);

			// The name: 23 px medium, 30 px bold when focused, its column (with the line under it) centred on the ring.
			const f32 em = lerp(23.0f, 30.0f, gr);
			const face title_face = gr > 0.5f ? face::bold : face::medium;
			const f32 title_base = lerp(cy - k_line * 23.0f * 0.5f + k_ascent * 23.0f, cy - col.h * 0.5f + k_ascent * 30.0f, gr);
			const f32 line_mid = lerp(cy, cy - col.h * 0.5f + k_line * 30.0f * 0.5f, gr); // the middle of the name's line (the pill's)
			std::string title = it.k == item::kind::option ? fmt::format("Choice %u", it.option + 1) : it.title;
			// (A cheat's name leaves room for its pill and, focused, its choice: 252 px and 30 before it.)
			title = c.fit(title_face, em, title, cheat_row ? 860.0f : k_right - tx);
			const f32 title_w = c.text_shadowed(title_face, em, title, tx, title_base, k_ink);
			f32 line_w = title_w;

			if (row)
			{
				f32 x = tx + title_w + 16.0f;

				if (it.k == item::kind::cheat)
				{
					// ON / OFF: 16 px bold, 0.04 em apart, padding 3 x 12, corners 12; ON light with dark letters.
					const char* state = row->on ? "ON" : "OFF";
					const f32 pw = c.measure(face::semibold, 16.0f, state, 0.64f) + 24.0f;
					const f32 ph = k_line * 16.0f + 6.0f;
					c.fill(x, line_mid - ph * 0.5f, pw, ph, 12.0f, row->on ? k_ink.alpha(0.92f) : rgba(1.0f, 1.0f, 1.0f, 0.16f));
					c.text(face::semibold, 16.0f, state, x + 12.0f, line_mid - k_line * 16.0f * 0.5f + k_ascent * 16.0f, row->on ? k_dark : k_ink, align::left, 0.64f);
					x += pw + 16.0f;
				}

				// The choice as text on a row that is not focused (20 px, 80 %).
				const usz option = it.k == item::kind::option ? it.option : 0;
				const std::string value = option < row->choices.size() ? row->choices[option] : std::string();

				if (!value.empty() && gr < 0.999f)
				{
					c.push_alpha(1.0f - gr);
					c.text(face::regular, 20.0f, value, x, line_mid - k_line * 20.0f * 0.5f + k_ascent * 20.0f, k_ink.alpha(0.8f));
					c.pop_alpha();
				}

				line_w = x - 16.0f - tx;
				line_w = std::max(line_w, title_w);

				// The focused one's choice: < Choice > 30 px right of its text.
				if (!value.empty() && gr > 0.001f)
				{
					f32 note_w = 0.0f;

					for (const std::string& l : col.lines)
					{
						note_w = std::max(note_w, c.measure(face::regular, 20.0f, l));
					}

					f32 gx = tx + std::max(line_w, note_w) + 30.0f;
					const f32 vw = std::max(140.0f, c.measure(face::semibold, 26.0f, value));
					c.push_alpha(gr);
					c.fill(gx, cy - 22.0f, 44.0f, 44.0f, 22.0f, rgba(1.0f, 1.0f, 1.0f, 0.12f));
					c.draw_icon(icon::chevron_left, gx + 22.0f, cy, 22.0f, 2.2f, k_ink);
					gx += 44.0f + 12.0f;
					c.text(face::semibold, 26.0f, value, gx + vw * 0.5f, cy - k_line * 26.0f * 0.5f + k_ascent * 26.0f, k_ink, align::center);
					gx += vw + 12.0f;
					c.fill(gx, cy - 22.0f, 44.0f, 44.0f, 22.0f, rgba(1.0f, 1.0f, 1.0f, 0.12f));
					c.draw_icon(icon::chevron_right, gx + 22.0f, cy, 22.0f, 2.2f, k_ink);
					c.pop_alpha();
				}
			}

			// The line under the focused one (20 px, 85 %).
			if (gr > 0.02f && !col.lines.empty())
			{
				c.push_alpha(gr);
				f32 y = cy - col.h * 0.5f + k_line * 30.0f + col.gap;

				for (const std::string& l : col.lines)
				{
					c.text(face::regular, 20.0f, l, tx, baseline_in_box(y, 20.0f), k_ink.alpha(0.85f));
					y += k_line * 20.0f;
				}

				c.pop_alpha();
			}

			c.pop_alpha();
		}

		// The design's InGameCheatsEmpty: the ring (with the focused glow) and an info icon, the title, and two paragraphs.
		void draw_info(canvas& c, const item& it)
		{
			const f32 cy = k_focus_top + k_ring_focus * 0.5f;
			c.glow(k_axis, cy, k_ring_focus, 28.0f, rgba(1.0f, 1.0f, 1.0f, 0.35f));
			c.ring(k_axis, cy, k_ring_focus, 2.0f, k_ink.alpha(0.8f));
			c.draw_icon(icon::info, k_axis, cy, 36.0f, 1.6f, k_ink);

			const f32 tx = k_axis + k_ring_focus * 0.5f + k_text_gap;
			f32 y = k_focus_top + 14.0f;
			c.text_shadowed(face::bold, 30.0f, c.fit(face::bold, 30.0f, it.title, 1080.0f), tx, baseline_in_box(y, 30.0f), k_ink);
			y += k_line * 30.0f + 10.0f;

			// line-height 1.45: the half leading above each line's box
			const auto paragraph = [&](const std::string& text, f32 em, f32 opacity)
			{
				const f32 lh = 1.45f * em;

				for (const std::string& l : c.wrap(face::regular, em, text, 1080.0f, 4))
				{
					c.text(face::regular, em, l, tx, y + (lh - k_line * em) * 0.5f + k_ascent * em, k_ink.alpha(opacity));
					y += lh;
				}
			};

			paragraph(it.sub, 21.0f, 0.88f);

			if (!it.more.empty())
			{
				y += 10.0f;
				paragraph(it.more, 19.0f, 0.7f);
			}
		}

		// "cat=Cheats sel=1 rows=[...]" (the host harness's check of what the menu shows).
		std::string describe() const
		{
			std::string out;

			if (prompt && prompt_open)
			{
				out = fmt::format("prompt=Restart the game now to apply? (%s: %s); ", prompt->kind, prompt->why);
			}

			if (page && page_open)
			{
				out += "page open; ";
			}

			const category& c = cats[static_cast<usz>(cat)];
			out += fmt::format("cat=%s sel=%d rows=[", c.name, c.sel);

			for (usz i = 0; i < c.items.size(); i++)
			{
				const item& it = c.items[i];
				out += i ? "|" : "";
				out += it.k == item::kind::option ? fmt::format("Choice %u", it.option + 1) : it.title;

				if (it.k == item::kind::cheat && it.index < cheats.size())
				{
					out += cheats[it.index].on ? " ON" : " OFF";

					if (!cheats[it.index].choices.empty())
					{
						out += " <" + cheats[it.index].choices[0] + ">";
					}

					if (cheats[it.index].recommended)
					{
						out += " [recommended]";
					}
				}
			}

			out += "]";
			return out;
		}
	};

	ps5_xmb_menu::ps5_xmb_menu()
		: m(std::make_unique<impl>())
	{
		m_allow_input_on_pause = true;
		use_window_space = true; // over the whole display, whatever the game's shape
		return_code = selection_code::canceled;
	}

	ps5_xmb_menu::~ps5_xmb_menu() = default;

	void ps5_xmb_menu::set_render_viewport(u16 /*width*/, u16 height)
	{
		// Display pixels per design pixel: the icons are made at the size they are shown at.
		m->display_scale = height ? static_cast<f32>(height) / screen_h : 1.0f;
	}

	void ps5_xmb_menu::update(u64 timestamp_us)
	{
		bool finish = false;

		{
			std::unique_lock lock(m->mutex, std::try_to_lock);

			if (!lock)
			{
				return; // the input thread has it: the next update's step is longer
			}

			const f32 dt = m->last_us ? std::clamp(static_cast<f32>(timestamp_us - m->last_us) / 1e6f, 0.0f, 0.1f) : 0.0f;
			m->last_us = timestamp_us;
			m->animate(dt);
			finish = m->closing && m->fade <= 0.0f && !m->closed;
			m->closed = m->closed || finish;
		}

		if (finish)
		{
			// As RPCS3's home menu leaves (overlay_home_menu.cpp).
			const page_navigation as = m->close_as;
			close(true, true);

			if (g_cfg.misc.pause_during_home_menu)
			{
				Emu.BlockingCallFromMainThread([]()
				{
					Emu.Resume();
				});
			}

			if (as == page_navigation::exit_for_screenshot)
			{
				rsx_log.notice("Taking screenshot after exiting home menu");
				g_user_asked_for_screenshot = true;
			}
		}
	}

	void ps5_xmb_menu::on_button_pressed(pad_button button_press, bool is_auto_repeat)
	{
		std::lock_guard lock(m->mutex);

		// A page's own repeat for Left / Right (RPCS3's sliders), the default elsewhere.
		m_auto_repeat_ms_interval = m->page && m->page_open ? m->page->repeat_ms(button_press) : m_auto_repeat_ms_interval_default;
		m->on_button(button_press, is_auto_repeat, m_auto_repeat_ms_interval);
	}

	compiled_resource ps5_xmb_menu::get_compiled()
	{
		if (!visible)
		{
			return {};
		}

		std::unique_lock lock(m->mutex, std::try_to_lock);

		if (!lock)
		{
			return m->last; // a button is being handled: the last picture once more
		}

		// The same picture as last time while nothing moves or changes (the menu is still on the screen in every frame).
		const bool paused = Emu.IsPaused();

		if (!m->moving && m->drawn_version == m->version && m->drawn_scale == m->display_scale && m->drawn_paused == paused)
		{
			return m->last;
		}

		compiled_resource out;
		canvas c(out, m->fonts, m->display_scale);
		m->draw(c);
		m->last = out;
		m->drawn_version = m->version;
		m->drawn_scale = m->display_scale;
		m->drawn_paused = paused;
		return out;
	}

	error_code ps5_xmb_menu::show(std::function<void(s32 status)> on_close)
	{
		visible = false;
		this->on_close = std::move(on_close);
		visible = true;

		const auto notify = std::make_shared<atomic_t<u32>>(0);
		auto& overlayman = g_fxo->get<display_manager>();

		overlayman.attach_thread_input(
			uid, "Home menu",
			[notify]() { *notify = true; notify->notify_one(); }
		);

		if (g_cfg.misc.pause_during_home_menu)
		{
			Emu.BlockingCallFromMainThread([]()
			{
				Emu.Pause(false, false);
			});
		}

		while (!Emu.IsStopped() && !*notify)
		{
			notify->wait(false, atomic_wait_timeout{1'000'000});
		}

		return CELL_OK;
	}

	void ps5_xmb_menu::ps5_test_frame(const std::string& buttons, u16 display_height, const std::function<void(const compiled_resource&, const std::string&)>& use)
	{
		ps5_xmb_menu menu;
		menu.visible = true;
		menu.set_render_viewport(static_cast<u16>(display_height * 16 / 9), display_height);

		const auto press = [&](pad_button b)
		{
			menu.on_button_pressed(b, false);

			// Each press settles before the next, as a person's would.
			std::lock_guard lock(menu.m->mutex);

			for (int k = 0; k < 40; k++)
			{
				menu.m->animate(0.05f);
			}
		};

		for (usz i = 0; i < buttons.size(); i++)
		{
			switch (buttons[i])
			{
			case '<': press(pad_button::dpad_left); break;
			case '>': press(pad_button::dpad_right); break;
			case '^': press(pad_button::dpad_up); break;
			case 'v': press(pad_button::dpad_down); break;
			case 'x': press(pad_button::cross); break;
			case 'o': press(pad_button::circle); break;
			case 'c':
			{
				// "c<category name>/": Right from the first category until that one is focused.
				const usz end = std::min(buttons.find('/', i + 1), buttons.size());
				const std::string name = buttons.substr(i + 1, end - i - 1);
				i = end;

				for (int k = 0; k < 10 && menu.m->current().name != name; k++)
				{
					press(pad_button::dpad_right);
				}

				break;
			}
			default:
				break;
			}
		}

		std::string description;

		{
			std::lock_guard lock(menu.m->mutex);

			for (int k = 0; k < 40; k++)
			{
				menu.m->animate(0.05f);
			}

			menu.m->fade = 1.0f;
			description = menu.m->describe();
		}

		use(menu.get_compiled(), description);
	}
}
