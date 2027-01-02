// RPCS3-PS5 launcher ("the shelf"): the interface (see shelf_ui.h).
//
// Layout is in dp (1080 of them make the screen's height). The look: the selected game's own art fills the screen, darkened at the
// left, the top and the bottom; the game's name is large on the left with what is known about it under; a rail of tiles runs along
// the bottom with the selected one enlarged and lit in the accent colour of its art. Everything moves on springs.
//
// Copyright (C) 2026 swordpdf, Phillow, Bushigan
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_ui.h"
#include "third_party/qrcodegen/qrcodegen.h" // (2026-11-22) the RPCN card's QR code
#include "shelf_ps3_art.h" // (2026-11-22) LaunchBox images of games you don't have
#include "ps5/platform/ps5_credits.h"

#include <algorithm>
#include <cctype>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace shelf
{
	namespace
	{
		constexpr float k_margin = 96.0f;
		constexpr float k_tile_w = 262.0f;
		constexpr float k_tile_h = 144.0f;
		constexpr float k_sel_w = 414.0f;
		constexpr float k_sel_h = 228.0f;
		constexpr float k_tile_gap = 22.0f;
		constexpr float k_rail_y = 868.0f;

		const color k_white{1.0f, 1.0f, 1.0f, 1.0f};
		const color k_text_hi{1.0f, 1.0f, 1.0f, 0.96f};
		const color k_text_mid{1.0f, 1.0f, 1.0f, 0.68f};
		const color k_text_lo{1.0f, 1.0f, 1.0f, 0.44f};
		const color k_ink{0.055f, 0.065f, 0.095f, 1.0f};
		const color k_amber{1.0f, 0.78f, 0.36f, 0.96f};

		const char* k_tab_names[] = {"Library", "Recent", "Favorites", "Settings"};
		// The account page's keyboard: Triangle switches the letters to capitals (rpcn_key). The last row (PS5SX3 PR #3 review) has the symbols
		// passwords often use.
		constexpr std::array<std::string_view, 5> k_rpcn_keys = {
			"1234567890-_",
			"qwertyuiop@.",
			"asdfghjkl:/?",
			"zxcvbnm+[]=#",
			"!$%&*()~^,;'",
		};
		constexpr int k_rpcn_key_columns = 12;

		// The character a key types. With the capitals nine keys of symbols change too, as they do with Shift: a password made on a PC may have any
		// character of a PC's keyboard, and { } < > | \ " ` and the space could not be typed. (Not - and _: a username has them, in capitals too.)
		// (AI-assisted)
		constexpr char rpcn_key(int x, int y, bool upper)
		{
			constexpr std::string_view symbols = "[],.?/'~^";
			constexpr std::string_view shifted = "{}<>|\\\"` ";
			const char c = k_rpcn_keys[static_cast<size_t>(y)][static_cast<size_t>(x)];

			if (upper && c >= 'a' && c <= 'z')
			{
				return static_cast<char>(c - 'a' + 'A');
			}

			const size_t i = upper ? symbols.find(c) : std::string_view::npos;
			return i == std::string_view::npos ? c : shifted[i];
		}

		static_assert([]()
		{
			for (char c = ' '; c <= '~'; c++)
			{
				bool typed = false;

				for (int key = 0; key < static_cast<int>(k_rpcn_keys.size()) * k_rpcn_key_columns; key++)
				{
					typed |= rpcn_key(key % k_rpcn_key_columns, key / k_rpcn_key_columns, false) == c || rpcn_key(key % k_rpcn_key_columns, key / k_rpcn_key_columns, true) == c;
				}

				if (!typed)
				{
					return false;
				}
			}

			return true;
		}(), "the account page's keyboard types every printable ASCII character");

		// The account page's rows: server, username, password, token, DNS server (PS5SX3 TB19.7), secondary DNS (TB23), save, test, friends
		// (TB19.7), back. The first k_rpcn_fields are typed on the keyboard.
		constexpr int k_rpcn_rows = 10;
		constexpr int k_rpcn_fields = 6;
		constexpr int k_rpcn_row_dns = 4;
		constexpr int k_rpcn_row_dns2 = 5;
		constexpr int k_rpcn_row_save = 6;
		constexpr int k_rpcn_row_test = 7;
		constexpr int k_rpcn_row_friends = 8;
		// PS5SX3 TB19.7: the friends panel at the right of the rows: a window of this many of its rows, scrolled by whole rows.
		constexpr int k_rpcn_friend_rows = 10;
		constexpr float k_rpcn_friend_row_h = 54.0f;
		// PS5SX3 friends: the Messages page's keyboard (Add Friend's too): four rows of keys, then the space bar (its own row, one key). Triangle
		// switches the letters to capitals.
		constexpr std::array<std::string_view, 4> k_chat_keys = {
			"1234567890-_",
			"qwertyuiop'?",
			"asdfghjkl:!(",
			"zxcvbnm,./)@",
		};
		constexpr int k_chat_key_columns = 12;
		constexpr int k_chat_key_rows = static_cast<int>(k_chat_keys.size()) + 1; // (the space bar's row)
		// The Friends column's pictures (a friend's, yours; Add Friend's and Messages' rings fit in the same box): small and focused, and the gap.
		constexpr float k_xmb_avatar = 64.0f, k_xmb_avatar_f = 112.0f, k_xmb_avatar_gap = 22.0f;
		// The Messages page: the conversations' rows at the left, the messages' panel at the right.
		constexpr float k_chat_list_w = 440.0f;
		constexpr float k_chat_list_row_h = 84.0f;
		constexpr int k_chat_list_rows = 8;

		constexpr const char* k_heart = "\xE2\x99\xA5";
		constexpr const char* k_heart_outline = "\xE2\x99\xA1";
		constexpr const char* k_left = "\xE2\x80\xB9";
		constexpr const char* k_right = "\xE2\x80\xBA";

		constexpr float k_pi = 3.14159265f;

		// The trophy list (2026-10-07, AI-assisted; since 2026-10-17 a page of the XMB, from y 280): it scrolls under a header that stays.
		// The list's area holds k_trophy_rows rows exactly, and it scrolls by whole rows, so that no row is cut at rest.
		constexpr float k_trophy_row_h = 94.0f;
		constexpr float k_trophy_step = 102.0f;                                       // a row and the gap under it
		constexpr int k_trophy_rows = 7;
		constexpr float k_trophy_list_h = k_trophy_step * k_trophy_rows - (k_trophy_step - k_trophy_row_h);
		constexpr float k_trophy_pic = 76.0f;

		// The firmware libraries page of the options sheet: the list shows k_lib_rows rows (k_lib_row_h dp each, the row 10 dp shorter).
		constexpr int k_lib_rows = 9;
		constexpr float k_lib_row_h = 58.0f;
		constexpr size_t k_lib_page_limit = 512; // libraries kept per list (RPCS3's table holds 143)

		// What the row and the page say when the libraries cannot be chosen. localize() finds their French by these very texts.
		constexpr const char* k_libs_missing = "The PS3 firmware is not installed. Put PS3UPDAT.PUP on a USB drive (or in the games folder) and choose Scan for games.";
		// ... and where the file comes from, after it on the empty library page. (AI-assisted)
		constexpr const char* k_firmware_source = "Sony offers that file on playstation.com: it is the PS3 system software update.";
		// The last line of the places the empty library page lists (after the first two or three of them). (AI-assisted)
		constexpr const char* k_or_usb_top = "or at the top of a USB drive";
		// Before the names of the disc images there that are no PS3 game's, and of archives. (AI-assisted)
		constexpr const char* k_unreadable_images = "Found, but not readable as a PS3 game";
		constexpr const char* k_libs_incomplete = "The PS3 firmware is incomplete. Put PS3UPDAT.PUP in RPCS3's Files folder (Settings, About) and restart RPCS3.";
		// PS5SX3 TB9 (the owner: the shelf's choices win): not a reason any more but a note under the help of every row of the options sheet (and on
		// the libraries page): the options chosen go over such a file when the game boots (shelf_state.h, options_over_own_config).
		constexpr const char* k_libs_own_config = "This game has a configuration file of its own: the options chosen here are applied over it.";
		constexpr const char* k_libs_no_title_id = "This game has no title ID, so the options chosen here are not used.";
		constexpr const char* k_libs_row_help = "Choose which PS3 firmware libraries this game loads as the PS3's own code (LLE) instead of RPCS3's built-in version (HLE). Some games need it, libvdec (the video decoder) for one. Needs the PS3 firmware.";
		constexpr const char* k_libs_vdec_help = "The video decoder. Some games need the firmware's one to play their videos right. The first start with it can take several minutes.";

		// The grades' colours: an icy platinum, a warm gold, a plain grey silver and a copper bronze, each distinct on the dark sheet.
		const color k_platinum{0.66f, 0.82f, 1.0f, 1.0f};
		const color k_gold{0.98f, 0.78f, 0.30f, 1.0f};
		const color k_silver{0.76f, 0.78f, 0.82f, 1.0f};
		const color k_bronze{0.84f, 0.55f, 0.34f, 1.0f};

		color grade_color(trophy_grade g)
		{
			switch (g)
			{
			case trophy_grade::platinum: return k_platinum;
			case trophy_grade::gold: return k_gold;
			case trophy_grade::silver: return k_silver;
			case trophy_grade::bronze: return k_bronze;
			default: return color(1, 1, 1, 0.9f);
			}
		}

		// The colour of a game's progress (the hero's ring, the sheet's bar): platinum once it is all earned, otherwise the best
		// grade earned so far.
		color progress_color(int percent, trophy_grade best)
		{
			return percent >= 100 ? k_platinum : grade_color(best);
		}

		// A grade's medal: a small disc in its colour, lit from above.
		void draw_disc(painter& p, float cx, float cy, float r, trophy_grade g)
		{
			const color c = grade_color(g);
			const rect d{cx - r, cy - r, r * 2.0f, r * 2.0f};
			p.shadow(d, r, r, c.with_alpha(0.35f));
			p.gradient(d, r, mix(c, color(1, 1, 1, 1), 0.38f), mix(c, color(0, 0, 0, 1), 0.16f));
		}

		// A trophy cup made of the painter's shapes (the fonts have none), `s` dp high around (cx, cy). The shapes do not overlap,
		// so a translucent colour stays even.
		void draw_cup(painter& p, float cx, float cy, float s, const color& c)
		{
			const float top = cy - s * 0.43f;
			const float bowl_w = s * 0.62f, bowl_h = s * 0.48f;

			// The bowl: the lower half of a rounded box, so its rim is straight.
			p.push_clip({cx - bowl_w * 0.5f - 1.0f, top, bowl_w + 2.0f, bowl_h});
			p.fill({cx - bowl_w * 0.5f, top - bowl_h, bowl_w, bowl_h * 2.0f}, bowl_w * 0.5f, c);
			p.pop_clip();

			// The handles, the stem and the foot.
			const float hr = s * 0.13f, hw = s * 0.07f;
			p.arc(cx - bowl_w * 0.5f, top + s * 0.17f, hr, hw, k_pi * 0.5f, k_pi, c);
			p.arc(cx + bowl_w * 0.5f, top + s * 0.17f, hr, hw, -k_pi * 0.5f, k_pi, c);
			p.fill({cx - s * 0.055f, top + bowl_h, s * 0.11f, s * 0.22f}, 0.0f, c);
			p.fill({cx - s * 0.23f, top + bowl_h + s * 0.22f, s * 0.46f, s * 0.12f}, s * 0.04f, c);
		}

		// A padlock in a dark disc: the mark of a trophy not earned yet, at the corner of its picture. (Opaque, as its shackle's
		// legs meet the arc.)
		void draw_lock(painter& p, float cx, float cy, float s)
		{
			p.fill({cx - s * 0.5f, cy - s * 0.5f, s, s}, s * 0.5f, color(0.03f, 0.04f, 0.06f, 0.86f));
			const color c(0.90f, 0.91f, 0.94f, 1.0f);
			const float u = s * 0.44f;
			const float body = cy - u * 0.02f;
			const float r = u * 0.29f, w = u * 0.15f;
			const float arc_y = body - u * 0.22f;
			p.arc(cx, arc_y, r, w, k_pi, k_pi, c);
			p.fill({cx - r - w * 0.5f, arc_y, w, body - arc_y}, 0.0f, c);
			p.fill({cx + r - w * 0.5f, arc_y, w, body - arc_y}, 0.0f, c);
			p.fill({cx - u * 0.5f, body, u, u * 0.66f}, u * 0.12f, c);
		}

		// A checkbox's check: dots along the mark's two strokes (the painter draws no slanted line), in a 30 x 30 box (TB8's Patches page; TB9's
		// Delete Game page's save data).
		void draw_check(painter& p, const rect& box, const color& ink)
		{
			const float pts[3][2] = {{7.0f, 15.5f}, {12.5f, 21.0f}, {23.0f, 9.5f}};

			for (int s = 0; s < 2; s++)
			{
				const float ax = pts[s][0], ay = pts[s][1], bx = pts[s + 1][0], by = pts[s + 1][1];
				const int steps = static_cast<int>(std::hypot(bx - ax, by - ay) / 0.8f) + 1;

				for (int k = 0; k <= steps; k++)
				{
					const float t = static_cast<float>(k) / static_cast<float>(steps);
					const float cx = box.x + lerp(ax, bx, t), cy = box.y + lerp(ay, by, t);
					p.fill({cx - 1.6f, cy - 1.6f, 3.2f, 3.2f}, 1.6f, ink);
				}
			}
		}

		// TB9: a path shortened at its start ("…/dev_hdd0/game/BLUS30127") when it is wider than max_w: its end is what tells it apart. (A cut
		// is never inside a UTF-8 character; the shortest tail that fits is found by halves.)
		std::string fit_tail(painter& p, face f, const std::string& text, float px, float max_w)
		{
			if (p.measure(f, text, px) <= max_w)
			{
				return text;
			}

			const auto tail_at = [&](size_t cut)
			{
				while (cut < text.size() && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
				{
					cut++;
				}

				return cut;
			};

			size_t lo = 1, hi = text.size();

			while (lo < hi)
			{
				const size_t mid = lo + (hi - lo) / 2;

				if (p.measure(f, "…" + text.substr(tail_at(mid)), px) <= max_w)
				{
					hi = mid;
				}
				else
				{
					lo = mid + 1;
				}
			}

			return "…" + text.substr(tail_at(lo));
		}

		// The day (year, month 1 to 12, day 1 to 31) of a count of days since 1970-01-01 (Howard Hinnant's civil_from_days).
		void civil_from_days(int64_t z, int& year, int& month, int& day)
		{
			z += 719468;
			const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
			const int64_t doe = z - era * 146097;
			const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
			const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
			const int64_t mp = (5 * doy + 2) / 153;
			day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
			month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
			year = static_cast<int>(yoe + era * 400 + (month <= 2 ? 1 : 0));
		}

		std::string lower(std::string s)
		{
			for (char& c : s)
			{
				if (c >= 'A' && c <= 'Z')
				{
					c = static_cast<char>(c - 'A' + 'a');
				}
			}

			return s;
		}

		std::string upper(std::string s)
		{
			for (char& c : s)
			{
				if (c >= 'a' && c <= 'z')
				{
					c = static_cast<char>(c - 'a' + 'A');
				}
			}

			return s;
		}

		// The texture coordinates that show a picture of `tex_aspect` covering a screen of `screen_aspect`, zoomed, and shifted by pan (-1 to 1).
		void cover_xf(float tex_aspect, float screen_aspect, float zoom, float pan_x, float pan_y, float out[4])
		{
			float sx = 1.0f, sy = 1.0f;

			if (tex_aspect > screen_aspect)
			{
				sx = screen_aspect / tex_aspect;
			}
			else
			{
				sy = tex_aspect / screen_aspect;
			}

			sx /= zoom;
			sy /= zoom;
			out[0] = sx;
			out[1] = sy;
			out[2] = (1.0f - sx) * (0.5f + pan_x * 0.5f);
			out[3] = (1.0f - sy) * (0.5f + pan_y * 0.5f);
		}

		struct setting_row
		{
			const char* id;
			const char* label;
			const char* help;
			bool action;
			std::vector<option_choice> choices;
		};

		// PS5SX3 TB8: the games' language: "Same as the console", then the PS3's languages in its own menu's order (shelf_lang.h).
		std::vector<option_choice> game_language_choices()
		{
			std::vector<option_choice> choices = {{"Same as the console", "system"}};

			for (int i = 0; i < k_ps3_language_count; i++)
			{
				choices.push_back({ps3_languages()[i].english, ps3_languages()[i].code});
			}

			return choices;
		}

		const std::vector<setting_row>& setting_rows()
		{
			static const std::vector<setting_row> rows = {
				{"display_hz", "Display refresh rate", "How fast the screen is driven. Games that run at 60 frames a second or less look the same at either; 120 Hz makes this menu smoother.", false,
					{{"Automatic (highest)", "auto"}, {"60 Hz", "60"}, {"120 Hz", "120"}}},
				// TB6 (2026-10-17, AI-assisted): frame generation for every game (ps5/video/ps5_framegen.h; the launcher sets it before each game,
				// ps5.yml's "Frame Generation" while the row is not set). TB8: Auto, the default when ps5.yml does not set it (the launcher decides by
				// the display's rate and the games the testers' logs show at full speed without it: ps5/launcher/ps5_launcher_framegen.h).
				// PS5SX3 (after 1.0): below 100 Hz On waits for the game's own frame rate too, and the text says so.
				{"frame_gen", "Frame generation", "Shows an extra frame between two of the game's frames (AMD FSR 3), so 30 frames a second look like 60. Moving edges can smear and controls react a little later: turn it off if a game looks or feels wrong. At 60 Hz it leaves a game 30 real frames, so it stays off in games that reach 50 by themselves. There, On adds it to all slower games, Auto only to those at about 30.", false,
					{{"Auto", "auto"}, {"On", "on"}, {"Off", "off"}}},
				// PS5SX3 TB19 (AI-assisted): the game's main PPU thread on a CPU of its own, for every game (ps5/launcher/ps5_launcher_switches.h; the
				// launcher reads it before each game; ps5.yml's "Dedicated PPU Core" wins over it, a game's own row over both). Off by default.
				{"ppu_core", "Dedicated PPU core", "Gives each game's main PPU thread a CPU of its own. It can help games the CPU holds back, and slow others: try it game by game in Game Settings.", false,
					{{"Off", "off"}, {"On", "on"}}},
				// PS5SX3 TB19 (AI-assisted): RPCS3's Multithreaded RSX for every game (the launcher hands it to RPCS3's configuration before each game;
				// ps5.yml's "Multithreaded RSX" wins over it, a game's own row over both, a configuration file of the game's that sets it over all).
				{"mtrsx", "Multithreaded RSX", "Moves the uploading of vertices and textures off the RSX thread onto a helper thread. It can help games the RSX thread holds back, and slow others: try it game by game in Game Settings.", false,
					{{"Off", "off"}, {"On", "on"}}},
				// PS5SX3 TB11 (the owner): the in-game overlay, the FPS and RES box of every game (ps5/video/ps5_hud.h; the
				// launcher sets it before each game).
				{"hud", "In-game overlay", "The frame counter (FPS and resolution) in the corner of every game. Off leaves the counter to RPCS3's Performance Overlay setting.", false,
					{{"On", "on"}, {"Off", "off"}}},
				{"game_notifications", "Debug pop-ups", "Show technical details to help troubleshoot games that load slowly or won't start. Errors and save warnings always appear.", false,
					{{"On", "on"}, {"Off", "off"}}},
				{"sounds", "Interface sounds", "The clicks when you move around this menu.", false, {{"On", "on"}, {"Off", "off"}}},
				// TB8 (2026-10-19, AI-assisted): the background music (shelf_ambience.h), and how loud it is (the launcher reads both).
				{"music", "Background music", "Calm music under this menu, made as it plays and never the same twice. It fades out when a game starts.", false,
					{{"On", "on"}, {"Off", "off"}}},
				{"music_level", "Music volume", "How loud the background music is.", false, {{"Low", "low"}, {"Medium", "medium"}}},
				{"game_audio", "Game audio output", "The speaker layout games are told to mix for (takes effect next time a game starts). Stereo works everywhere; Surround 5.1 and 7.1 send discrete surround channels to a compatible receiver or soundbar.", false,
					{{"Stereo", "stereo"}, {"Surround 5.1", "5.1"}, {"Surround 7.1", "7.1"}}},
				// 2026-10-07 (AI-assisted): how an earned trophy is announced (ps5::trophies::popups; the program reads the setting).
				{"trophy_popups", "Trophy pop-ups", "How a trophy you earn is announced while you play: a PS5 notification with its picture and the trophy sound (it needs the ELF loader on port 9021), RPCS3's pop-up drawn in the game, both, or nothing.", false,
					{{"PS5 notification", "system"}, {"In the game", "overlay"}, {"Both", "both"}, {"Off", "off"}}},
				{"updates", "Game updates", "When RPCS3 starts, each game's updates are looked for on Sony's update server, the way a PS3 does it, and installed.", false,
					{{"Automatic", "on"}, {"Off", "off"}}},
				// PS5SX3 PR #2: the menu's language. Its first choice, the default, follows the console (ui::language()).
				// 2026-10-17: Spanish, German, Italian, Russian and Greek too, TB15.3 Ukrainian (shelf_lang.h); each in its own language, never translated.
				{"language", "Language", "The language of this menu. Same as the console: the PS5's system language when this menu has it, otherwise English.", false,
					{{"Same as the console", "system"}, {"English", "en"}, {"Français", "fr"}, {"Español", "es"}, {"Deutsch", "de"}, {"Italiano", "it"},
						{"Русский", "ru"}, {"Ελληνικά", "el"}, {"Українська", "uk"}}},
				// PS5SX3 TB8: the language the games are told the PS3 is set to (RPCS3's System: Language; the launcher sets it before each game).
				{"game_lang", "Game language", "The language games are told the PS3 is set to: most show their menus and subtitles in it when they have it. Same as the console: the PS5's system language, or English (US) when the PS3 does not have it. A Language set in ps5.yml or in a game's own configuration file wins.", false,
					game_language_choices()},
				// PS5SX3 TB19.7: and the DNS server games use, and the friends (the page's rows).
				{"rpcn", "RPCN account", "Configure your RPCN account and test its login, set the DNS server games use, and add RPCN friends.", true, {}},
				// PS5SX3 TB8: the folders games are looked for in (the Game folders page and its picker).
				{"folders", "Game folders", "The folders games are looked for in. Add a folder of your own from the console's storage or a USB drive, or take off one you added.", true, {}},
				{"rescan", "Scan for games", "Looks again in the games folders and on USB drives, installs the new packages (.pkg) found there, and finds the installed games.", true, {}},
				// PS5SX3 TB14: where the game data folder (dev_hdd0) is: the console's storage, a USB drive or extended storage (its card).
				{"game_data", "Game data location", "Where installed games, DLC, game data and saves are kept. Put them on a USB drive or extended storage to free the console's storage.", true, {}},
				// PS5SX3 TB15.2 (the owner: a disc is not copied before the player says so): what a new PS3 disc does (the launcher hands it to the
				// PS5SX3 Helper, version 13, in config/disc-insert.txt; an older helper copies every disc). Ask me, the first choice, is the default.
				// TB18.1 (the owner: a disc switched to "copy" stayed "copy" each time it went in again): "PS3 discs", what every disc put in does;
				// Play from disc, the first choice, is the default (an old "ask" shows and acts as it); a disc's own choice holds until it comes out,
				// and a finished copy is played, never copied again by itself.
				{"disc_insert", "PS3 discs", "What a PS3 disc does each time it goes in. Play from disc: starts at once, loads a bit slower; keep the disc in. Copy to storage: copied to the disc copy folder (about 20 MB/s), then played from there. A finished copy is played, never copied again. For one disc, change it in its options (triangle button) until it comes out.", false,
					{{"Play from disc", "play"}, {"Copy to storage", "copy"}}},
				{"quit", "Exit RPCS3", "Closes the launcher and goes back to the console's home screen.", true, {}},
				// The XMB's Theme Settings (2026-10-17, AI-assisted): the colour behind it, its wave, and the PS3's habit of showing a game's own
				// picture behind it while the game is focused.
				{"theme", "Theme colour", "The colour behind the menu. By month changes it on the first day of each month, as the PS3 did.", false,
					// TB19.8 (the owner: "can we pick the color month in colors?"): each month's colour on its own too.
					{{"Silver", "silver"}, {"Indigo", "indigo"}, {"Crimson", "crimson"}, {"By month", "month"}, {"January", "m01"}, {"February", "m02"},
						{"March", "m03"}, {"April", "m04"}, {"May", "m05"}, {"June", "m06"}, {"July", "m07"}, {"August", "m08"}, {"September", "m09"},
						{"October", "m10"}, {"November", "m11"}, {"December", "m12"}}},
				{"wave", "Wave", "The line that drifts across the background. Still keeps it where it is, and the categories change without sliding.", false,
					{{"Animated", "on"}, {"Still", "still"}}},
				{"game_bg", "Game backgrounds", "A game's own picture behind the menu while it is focused, as the PS3 showed it.", false, {{"Off", "off"}, {"On", "on"}}},
				{"loading_screen", "Loading screen", "Simple shows a loading bar and a warning while saving. Detailed includes emulator information.", false,
					{{"Detailed", "detailed"}, {"Simple", "simple"}}},
				// PS5SX3 TB10 (AI-assisted): Settings > System Update, as the PS3's first Settings item: whether PS5SX3 looks for a newer test build
				// when it starts (the launcher reads the setting), and the look itself, which offers to install one (ps5/platform/ps5_selfupdate.h).
				{"app_updates", "Check at start", "When PS5SX3 starts, it asks the update server whether a newer version is out, and says so on the XMB. Nothing is downloaded until you choose to install it.", false,
					{{"On", "on"}, {"Off", "off"}}},
				// (2026-11-22, the owner: "count everyone anonymously") Settings > Network Settings: this console in PS5SX3's players by game
				// (ps5_social.h anon_playing_start); on unless turned off.
				{"anon_count", "Count my games anonymously", "While you play, PS5SX3 tells its server which game is running, with a random number for this console: no name and no RPCN account. That makes the PS5SX3 players by game on Online Status.", false,
					{{"On", "on"}, {"Off", "off"}}},
				// PS5SX3 TB13: Settings > System Settings: every game's own configuration file put aside (shelf_uninstall.h, restore_recommended_all).
				{"restore_all", "Restore recommended settings for all games", "Puts every game's own configuration file aside (kept as a .bak file), and the changes saved in the games, so each game starts with the recommended settings again. The options chosen in this menu stay.", true, {}},
				// PS5SX3 TB15: Settings > System Settings: every game's caches and the debug dumps (shelf_cache.h; a card asks first).
				{"clear_caches", "Clear all caches", "Deletes every game's shaders and PPU and SPU caches, and RPCS3's debug dumps. Each game builds them again at its next start: the first start takes longer and shaders stutter at first.", true, {}},
				{"check_updates", "Check for updates", "Asks the update server for the latest PS5SX3 version. To install it, PS5SX3 starts its installer through the ELF loader on port 9021 and closes: the installer downloads it, checks it, installs it and starts PS5SX3 again. Your games, saves and settings stay.", true, {}},
				// PS5SX3 TB21 (AI-assisted; the owner: "integrate downloading patches and configs from the rpcs3 repo from within the app",
				// "Manual button"): ps5/platform/ps5_rpcs3_db_fetch.h.
				// PS5SX3 TB21 (AI-assisted; the owner: "can we also add button mapping in the xmb? that works for all games or per game?"): shelf_padmap.h.
				{"pad_map", "Button Mapping", "Which DualSense button presses each PS3 button, for every game; a game can have its own in its Triangle menu. The XMB and the PS button (L1 + R1 + touch pad) stay as they are.", true, {}},
				{"download_db", "Download patches and settings", "Downloads RPCS3's latest game patches and its per-game settings database (the ones RPCS3 itself uses). New patches stay off until you turn them on in a game's Patches page; PS5SX3's own settings for a game and yours still come first. Games use them from their next start.", true, {}},
				// PS5SX3 friends (the owner: what you play is shown, "On, with Appear offline"): the Friends column's settings (you, triangle button);
				// the launcher reads them (ps5/platform/ps5_friends.h).
				{"friends_presence", "Show what I'm playing", "Your RPCN friends see the game you play, and that you are in the XMB. Off: they only see that you are online.", false,
					{{"On", "on"}, {"Off", "off"}}},
				{"friends_offline", "Appear offline", "The XMB does not sign in to RPCN by itself and nothing says what you play. A game that goes online through RPCN still signs you in, and your friends then see you online.", false,
					{{"Off", "off"}, {"On", "on"}}},
				{"friends_notify", "Friend notifications", "A card when a friend comes online, starts a game, sends you a message or asks to be your friend; in a game, a PS5 notification for a message.", false,
					{{"On", "on"}, {"Off", "off"}}},
				// (2026-11-22, the owner: "keyboard polish") a USB keyboard read directly sends key positions: this says what they type.
				// (2026-11-22, the owner: "Do not disturb") in a game, no PS5 notification for a message (they wait in Messages).
				{"friends_dnd", "Do not disturb while playing", "In a game, a message comes in quietly: no PS5 notification. It waits in Messages.", false,
					{{"Off", "off"}, {"On", "on"}}},
				{"friends_keyboard", "USB keyboard layout", "What the keys of a USB keyboard type in the friends pages. Automatic: the layout of the menu's language (French, Spanish, German, Italian), else US.", false,
					{{"Automatic", "auto"}, {"US", "us"}, {"UK", "uk"}, {"German", "de"}, {"French", "fr"}, {"Spanish", "es"}, {"Italian", "it"}}},
			};

			return rows;
		}

		const setting_row* setting_row_of(std::string_view id)
		{
			for (const setting_row& r : setting_rows())
			{
				if (id == r.id)
				{
					return &r;
				}
			}

			return nullptr;
		}

		// ---- the XMB's layout (2026-10-17, AI-assisted), in dp of a 1920 x 1080 screen, as the design has it (Claude outputs/PS5SX3-XMB-design):
		// the column's centre line, under the focused category's icon; the categories' spacing and the height of their icons' centres; where
		// the focused item's top is, and the one before it (above the categories); the sizes of a game's picture (its ICON0, 320 x 176) and of
		// the other items' rings, small and focused, and the gaps between them.
		constexpr float k_xmb_axis = 512.0f;
		constexpr float k_xmb_cat_step = 210.0f;
		constexpr float k_xmb_icon_y = 260.0f;
		constexpr float k_xmb_focus_y = 384.0f;
		constexpr float k_xmb_above_y = 120.0f;
		constexpr float k_xmb_tile_w = 128.0f, k_xmb_tile_h = 70.0f;
		constexpr float k_xmb_tile_fw = 236.0f, k_xmb_tile_fh = 130.0f;
		constexpr float k_xmb_ring = 50.0f, k_xmb_ring_f = 72.0f;
		constexpr float k_xmb_tile_gap = 22.0f, k_xmb_ring_gap = 26.0f;
		constexpr float k_side_w = 520.0f;   // the options column's rows (its shade reaches further left)
		constexpr float k_side_top = 250.0f;
		constexpr float k_page_x = 180.0f;   // the second-level pages: their header and rows start here, the rows from k_page_top down
		constexpr float k_page_top = 250.0f;
		constexpr float k_page_list_w = 1040.0f; // their rows' width (Game Settings', the Game folders page's)
		// PS5SX3 TB16.4: Game Settings' rows: up to k_opt_rows of them share the 720 dp above the hints (66 dp each at most); more than that, and
		// the rows stay k_opt_row_h dp and the list scrolls by whole rows under them (a window of k_opt_rows rows).
		constexpr float k_opt_list_h = 720.0f;
		constexpr int k_opt_rows = 12;
		constexpr float k_opt_row_h = k_opt_list_h / static_cast<float>(k_opt_rows);

		// TB8: the Game folders page (two lines a row: the folder, then where it comes from) and its picker (a line a row), each a window of
		// rows over the list that scrolls by whole rows, above the hints.
		constexpr float k_folder_row_h = 84.0f;
		constexpr int k_folder_rows = 8;
		constexpr float k_pick_row_h = 62.0f;
		constexpr int k_pick_rows = 11;

		// TB8: a game's Patches page (the design's Patches board): a line about what a patch does under the header, the checkbox rows from y 290 (82 dp
		// each, a window of eight), what the list is from at the right of the hints' line.
		constexpr float k_patch_top = 290.0f;
		constexpr float k_patch_row_h = 82.0f;
		constexpr int k_patch_rows = 8;
		// PS5SX3 TB21: the Button Mapping page's list (up to 18 rows: smaller ones)
		constexpr float k_pm_row_h = 56.0f;
		constexpr int k_pm_rows = 11;

		// TB9: a game's Delete Game page: its rows from y 290 (84 dp each: what goes and where, its size at the right; a window of seven), what
		// stays under them.
		constexpr float k_un_top = 290.0f;
		constexpr float k_un_row_h = 84.0f;
		constexpr int k_un_rows = 7;

		// The icons, drawn with the painter's shapes in a 24 x 24 box (as the design's stroke icons). TB19.8: sl1kz's icons (shelf_icons.inc)
		// take their places; xi_player, xi_rpcn and xi_patches are his only (drawn as xi_users, xi_globe and xi_gear without the atlas).
		enum xmb_icon
		{
			xi_users, xi_settings, xi_game, xi_network, xi_palette, xi_monitor, xi_speaker, xi_bell, xi_gear, xi_folder, xi_globe, xi_info, xi_power,
			xi_chat, xi_clock, xi_heart, xi_update, xi_player, xi_rpcn, xi_patches, xi_input, xi_friends,
			// PS5SX3 friends: drawn with the painter's shapes only (sl1kz's set has none of them): a speech bubble (Messages), a plus (Add
			// Friend), a signal (Online Status).
			xi_message, xi_add, xi_signal
		};

		// TB19.8: each icon's file among sl1kz's (rpcs3/ps5/shelf/icons), in the order of xmb_icon (up to xi_friends: PS5SX3 friends, the
		// in-game menu's Friends icon as the Friends category's).
		constexpr const char* k_xmb_icon_files[] = {"xmb_user", "xmb_settings", "xmb_game", "xmb_network", "xmb_settings_design",
			"xmb_settings_display", "xmb_settings_sound", "xmb_settings_notifications", "xmb_settings_system", "xmb_settings_library",
			"xmb_settings_network", "xmb_settings_info", "xmb_user_exit", "xmb_network_discord", "xmb_game_lastplayed", "xmb_game_favourites",
			"xmb_settings_update", "xmb_user_player", "xmb_network_rpcs", "ingame_game_patches", "ingame_settings_input", // (TB21: xi_input, Button Mapping)
			"ingame_friends"};
		static_assert(sizeof(k_xmb_icon_files) / sizeof(k_xmb_icon_files[0]) == xi_friends + 1, "an icon file for every xmb_icon of sl1kz's");
		// His icons fill 384 of the 400 units of their square (make-icons.py) where the drawn ones fill about 19 of 24: drawn at this much of
		// `size`, both are as big.
		constexpr float k_xmb_icon_scale = 0.82f;

		const char* const k_cat_names[] = {"Users", "Settings", "Game", "Network", "Friends"};
		const int k_cat_icons[] = {xi_users, xi_settings, xi_game, xi_network, xi_friends};

		// The Settings column: each page's settings (setting_rows() ids), or the things it does.
		struct xmb_page
		{
			const char* name;
			const char* sub;
			int icon;
			const char* settings[5]; // (PS5SX3 TB19: five, for Display Settings)
			const char* actions[3]; // (TB14: three, for Library Settings)
		};

		// (PS5SX3 TB10: System Update first, where the PS3 has it.)
		constexpr int k_system_update_page = 0;

		// PS5SX3 TB15.2: the disc item's question (state choose): disc_body's lines for an answer (k_disc_option, then 'x' for the cross button or
		// 't' for the triangle, then its name) and for what it means (k_disc_option_text, drawn this far in under it).
		constexpr char k_disc_option = '\x01';
		constexpr char k_disc_option_text = '\x02';
		constexpr float k_disc_option_indent = 38.0f;
		const xmb_page k_xmb_pages[] = {
			{"System Update", "Check for a newer PS5SX3 version", xi_update, {"app_updates", nullptr, nullptr}, {"check_updates", "download_db", nullptr}},
			{"Theme Settings", "Colour, wave and game backgrounds", xi_palette, {"theme", "wave", "game_bg", "loading_screen"}, {nullptr, nullptr, nullptr}},
			{"Display Settings", "Refresh rate, frame generation", xi_monitor, {"display_hz", "frame_gen", "ppu_core", "mtrsx"}, {nullptr, nullptr, nullptr}},
			{"Sound Settings", "Game audio, interface sounds, background music", xi_speaker, {"sounds", "music", "music_level", "game_audio"}, {nullptr, nullptr, nullptr}},
			// PS5SX3 TB21 (the owner: "you should add button mapping as its own entry in the settings list"): every game's Button Mapping page.
			{"Button Mapping", "Which button does what, for every game", xi_input, {nullptr, nullptr, nullptr}, {"pad_map", nullptr, nullptr}},
			{"Notification Settings", "Trophies, overlay and debug pop-ups", xi_bell, {"trophy_popups", "hud", "game_notifications"}, {nullptr, nullptr, nullptr}},
			{"System Settings", "Language and game updates", xi_gear, {"language", "game_lang", "updates"}, {"restore_all", "clear_caches", nullptr}},
			// TB8: the game folders (a page of their own), then the scan (as the design's board has it: "Scan for games, game folders"). TB14: and
			// where the game data folder is.
			// TB15.2: and what a new PS3 disc does (the page's one setting, above its actions; TB18.1: "PS3 discs", every disc put in).
			{"Library Settings", "Scan for games, game folders", xi_folder, {"disc_insert", nullptr, nullptr}, {"folders", "game_data", "rescan"}},
			{"Network Settings", "RPCN account, DNS server, friends", xi_globe, {"anon_count", nullptr, nullptr}, {"rpcn", nullptr, nullptr}}, // (TB19.7; 2026-11-22 anon_count)
			{"About", "Version, credits, folders", xi_info, {nullptr, nullptr, nullptr}, {"about", nullptr, nullptr}},
		};
		constexpr int k_xmb_page_count = static_cast<int>(sizeof(k_xmb_pages) / sizeof(k_xmb_pages[0]));

		// The themes: the colour at the middle of the screen (the shader darkens it to the edges) and the wave's. By month, the twelve months'.
		color hex(unsigned v)
		{
			return rgb8((v >> 16) & 255u, (v >> 8) & 255u, v & 255u);
		}

		struct theme_colors_def
		{
			unsigned centre;
			unsigned wave;
		};

		constexpr theme_colors_def k_theme_silver{0x6c727e, 0xe6ebf3};
		constexpr theme_colors_def k_theme_indigo{0x5a47b0, 0xcdbfff};
		constexpr theme_colors_def k_theme_crimson{0xa8283c, 0xffc2c9};
		constexpr theme_colors_def k_theme_months[12] = {
			{0x6c727e, 0xe6ebf3}, {0xa8843a, 0xffe2a8}, {0x6f9a3a, 0xdff5b8}, {0xb0607e, 0xffd0e0}, {0x3a9a5a, 0xc8f5d6}, {0x7a5ab0, 0xe0d0ff},
			{0x2f8f9a, 0xc8f0f5}, {0x3a6ab0, 0xcfe0ff}, {0x8a4aa0, 0xf0d0ff}, {0xa8702f, 0xffdcb0}, {0x8a6a52, 0xf0dccc}, {0xa8283c, 0xffc2c9}};
	}

	ui::ui(art_cache& art, user_state& state)
		: m_art(art), m_state(state)
	{
		m_scroll = spring(0.0f, 13.0f, 0.92f);
		m_sheet = spring(0.0f, 15.0f, 0.95f);
		m_launch = spring(0.0f, 7.0f, 1.0f);
		m_bg_mix = spring(1.0f, 9.0f, 1.0f);
		m_bg_blur = spring(0.0f, 8.0f, 1.0f);
		m_bg_dim = spring(0.0f, 8.0f, 1.0f);
		m_tab_x = spring(0.0f, 16.0f, 1.0f);
		m_tab_w = spring(0.0f, 16.0f, 1.0f);
		m_install_fade = spring(0.0f, 9.0f, 1.0f);
		m_install_bar = spring(0.0f, 14.0f, 1.0f);
		m_trophy_sheet = spring(0.0f, 15.0f, 0.95f);
		m_trophy_scroll = spring(0.0f, 16.0f, 1.0f);
		m_lib_scroll = spring(0.0f, 16.0f, 1.0f);
		m_cat_x = tween(static_cast<float>(xmb_cat::game), 0.2f);
		m_xmb_scroll = spring(0.0f, 15.0f, 1.0f);
		m_side = spring(0.0f, 16.0f, 0.95f);
		m_folders_scroll = spring(0.0f, 16.0f, 1.0f);
		m_folders_page = spring(0.0f, 15.0f, 0.95f);
		m_pick_scroll = spring(0.0f, 16.0f, 1.0f);
		m_side_scroll = spring(0.0f, 16.0f, 1.0f);
		m_patch_scroll = spring(0.0f, 16.0f, 1.0f);
		m_opt_scroll = spring(0.0f, 16.0f, 1.0f);
		m_patch_sheet = spring(0.0f, 15.0f, 0.95f);
		m_pm_sheet = spring(0.0f, 15.0f, 0.95f);
		m_pm_scroll = spring(0.0f, 16.0f, 1.0f);
		m_rpcn_page = spring(0.0f, 15.0f, 0.95f);
		m_fp_page = spring(0.0f, 15.0f, 0.95f); // PS5SX3 friends: the Friends column's page
		m_friend_items = friends_items(m_rpcn_friends);   // (you and Add Friend, until the list comes)
		m_un_sheet = spring(0.0f, 15.0f, 0.95f);
		m_un_dialog = spring(0.0f, 16.0f, 1.0f);
		m_un_bar = spring(0.0f, 14.0f, 1.0f);
		m_upd_card = spring(0.0f, 16.0f, 1.0f);
		m_rst_card = spring(0.0f, 16.0f, 1.0f);
		m_cc_card = spring(0.0f, 16.0f, 1.0f);
		m_cc_bar = spring(0.0f, 14.0f, 1.0f);
		m_vc_card = spring(0.0f, 16.0f, 1.0f); // TB15.3: Game version's card
		m_gd_card = spring(0.0f, 16.0f, 1.0f);
	}

	void ui::set_rpcn_account(const std::string& host, const std::string& npid, bool has_password, const std::string& token, const std::string& dns,
		const std::string& dns2)
	{
		m_rpcn_host = host.empty() ? "np.rpcs3.net" : host;
		m_rpcn_npid = npid;
		std::fill(m_rpcn_password.begin(), m_rpcn_password.end(), '\0');
		m_rpcn_password.clear();
		m_rpcn_token = token;
		m_rpcn_dns = dns.empty() ? std::string(k_default_dns) : dns;
		m_rpcn_dns2 = dns2;
		m_rpcn_has_password = has_password;
		m_rpcn_password_changed = false;
	}

	void ui::set_rpcn_status(const std::string& text, bool success)
	{
		m_rpcn_status = text;
		m_rpcn_status_success = success;
		show_toast(text, success ? 5.0f : 7.0f);
	}

	// (2026-11-22) A USB keyboard types while the friends page's keyboard is open (update_friends_page takes the keys), and on Messages
	// with a conversation chosen: there Enter or a character opens the keyboard for a reply (the owner: "a way, like enter, to start taking
	// inputs in the message field").
	bool ui::typing_wanted() const
	{
		return (m_mode == mode::friends && (m_kb_open || (m_fp == fp_kind::chat && !m_chat_with.empty()))) ||
			(m_mode == mode::rpcn && m_rpcn_editing); // (2026-11-22: the account page's fields too)
	}

	void ui::key_presses(const std::vector<typed_key>& keys)
	{
		using kind = typed_key::kind;

		for (const typed_key& k : keys)
		{
			switch (k.type)
			{
			case kind::up: m_key_steps[0]++; m_key_pressed |= button::up; break;
			case kind::down: m_key_steps[1]++; m_key_pressed |= button::down; break;
			case kind::left: m_key_steps[2]++; m_key_pressed |= button::left; break;
			case kind::right: m_key_steps[3]++; m_key_pressed |= button::right; break;
			case kind::enter: m_key_pressed |= button::cross; break;
			case kind::escape:
			case kind::backspace: m_key_pressed |= button::circle; break;
			case kind::tab: m_key_pressed |= button::triangle; break;
			case kind::text: break;
			}
		}
	}

	void ui::type_keys(std::vector<typed_key> keys)
	{
		if (!typing_wanted())
		{
			m_typed.clear();
			return;
		}

		for (typed_key& k : keys)
		{
			if (m_typed.size() < 256)
			{
				m_typed.push_back(std::move(k));
			}
		}
	}

	// PS5SX3 TB19.7: the friends list as the program has it. The focus stays on its entry (an accepted request goes on among the friends; an
	// entry that went leaves it on the row that took its place), and the window of rows keeps it in view.
	void ui::set_rpcn_friends(const rpcn_friends_view& view)
	{
		using kind = rpcn_friend_row::kind;
		const std::vector<rpcn_friend_row> before = rpcn_friend_rows(m_rpcn_friends);
		const rpcn_friend_row focused = m_rpcn_friend_row >= 0 && m_rpcn_friend_row < static_cast<int>(before.size()) ?
			before[static_cast<size_t>(m_rpcn_friend_row)] : rpcn_friend_row{};

		m_rpcn_friends = view;
		const std::vector<rpcn_friend_row> rows = rpcn_friend_rows(m_rpcn_friends);
		int row = rpcn_find_friend_row(rows, focused.type, focused.text);

		if (row < 0 && focused.type == kind::received)
		{
			row = rpcn_find_friend_row(rows, kind::friend_entry, focused.text);
		}

		if (row < 0)
		{
			row = std::clamp(m_rpcn_friend_row, 0, static_cast<int>(rows.size()) - 1);

			if (rows[static_cast<size_t>(row)].type == kind::heading)
			{
				row = rpcn_step_friend_row(rows, row, row + 1 < static_cast<int>(rows.size()) ? 1 : -1);
			}
		}

		m_rpcn_friend_row = row;

		if (!m_rpcn_confirm.empty() && rpcn_find_friend_row(rows, rows[static_cast<size_t>(row)].type, m_rpcn_confirm) != row)
		{
			m_rpcn_confirm.clear();
		}

		keep_rpcn_friend_shown(rows);

		// PS5SX3 friends: the Friends column's items, the focus staying on its item (a request accepted: on the friend it became).
		const int col = static_cast<int>(xmb_cat::friends);
		const friends_item was = m_xmb_row[col] >= 0 && m_xmb_row[col] < static_cast<int>(m_friend_items.size()) ?
			m_friend_items[static_cast<size_t>(m_xmb_row[col])] : friends_item{};
		m_friend_items = friends_items(m_rpcn_friends);
		const int new_row = friends_item_row(m_friend_items, was, m_xmb_row[col]);

		if (m_cat == xmb_cat::friends)
		{
			const bool moved = new_row != m_xmb_row[col];
			xmb_rebuild();

			if (moved)
			{
				m_xmb_row[col] = new_row;
				xmb_set_row(new_row, true);
			}

			// (the options column of an item that went closes)
			if (m_side_open && (new_row >= static_cast<int>(m_friend_items.size()) || !(m_friend_items[static_cast<size_t>(new_row)] == was)))
			{
				close_side();
			}
		}
		else
		{
			m_xmb_row[col] = new_row;
		}

		// The Messages page's conversation stays (a friend who went leaves it on the first one).
		if (m_mode == mode::friends && m_fp == fp_kind::chat && !find_friend(m_chat_with))
		{
			const std::vector<std::string> names = chat_names();
			m_chat_with = names.empty() ? std::string() : names.front();
			m_chat_scroll = 0;
		}

		m_chat_read_sent.clear(); // (the conversation shown is marked read again if new messages came)
	}

	// TB19.7: the friends panel's window of rows keeps the focused one in it, with the heading above an entry that is the first under it.
	void ui::keep_rpcn_friend_shown(const std::vector<rpcn_friend_row>& rows)
	{
		const int count = static_cast<int>(rows.size());
		const int row = m_rpcn_friend_row;
		const int want_top = row > 0 && rows[static_cast<size_t>(row - 1)].type == rpcn_friend_row::kind::heading ? row - 1 : row;
		int top = std::clamp(m_rpcn_friend_top, 0, std::max(0, count - k_rpcn_friend_rows));

		if (want_top < top)
		{
			top = want_top;
		}
		else if (row >= top + k_rpcn_friend_rows)
		{
			top = row - k_rpcn_friend_rows + 1;
		}

		m_rpcn_friend_top = top;
	}

	void ui::open_rpcn()
	{
		m_mode = mode::rpcn;
		m_rpcn_return_row = m_row; // Back returns to the "RPCN account" row of the settings
		m_row = 0;
		m_rpcn_editing = false;
		m_rpcn_status.clear();
		m_rpcn_friends_open = false; // (TB19.7)
		m_rpcn_confirm.clear();
		m_bg_blur.target = 1.0f;
		m_bg_dim.target = 0.35f;
		m_rpcn_page.target = 1.0f; // TB8: it slides in over the XMB as the other pages do
		m_sounds.push_back(sound::open);
	}

	void ui::close_rpcn()
	{
		m_mode = mode::browse;
		m_rpcn_shown_row = m_row;
		m_rpcn_page.target = 0.0f;
		m_row = m_rpcn_return_row;
		m_rpcn_editing = false;
		std::fill(m_rpcn_password.begin(), m_rpcn_password.end(), '\0');
		m_rpcn_password.clear();
		m_rpcn_password_changed = false;

		// PS5SX3 TB19.7: the friends list's connection is let go with the page (it signs in again when the list opens again). PS5SX3 friends:
		// unless the XMB stays signed in (the launcher decides, and gives the list again either way: the Friends column shows it).
		if (m_rpcn_friends_open || m_rpcn_friends.state != rpcn_friends_view::phase::closed)
		{
			ui_action a;
			a.kind = ui_action::type::rpcn_friends_close;
			m_actions.push_back(std::move(a));
		}

		m_rpcn_friends_open = false;
		m_rpcn_confirm.clear();
		m_sounds.push_back(sound::back);
	}

	// The field the keyboard types in: the focused row's (server, username, password, token, PS5SX3 TB19.7 the DNS server, TB23 the secondary
	// DNS server), or in the friends
	// panel the RPCN ID of the friend to add (TB19.7). Null on another row.
	std::string* ui::rpcn_field()
	{
		if (m_rpcn_friends_open)
		{
			return &m_rpcn_friend_id;
		}

		switch (m_row)
		{
		case 0: return &m_rpcn_host;
		case 1: return &m_rpcn_npid;
		case 2: return &m_rpcn_password;
		case 3: return &m_rpcn_token;
		case k_rpcn_row_dns: return &m_rpcn_dns;
		case k_rpcn_row_dns2: return &m_rpcn_dns2;
		default: return nullptr;
		}
	}

	size_t ui::rpcn_field_limit() const
	{
		if (m_rpcn_friends_open)
		{
			return 16; // an RPCN ID
		}

		return m_row == 0 ? 253 : m_row == 1 ? 16 : m_row == 2 ? 128 : m_row == k_rpcn_row_dns || m_row == k_rpcn_row_dns2 ? 15 : 16;
	}

	void ui::begin_rpcn_edit()
	{
		std::string* value = rpcn_field();

		if (!value)
		{
			return;
		}

		m_rpcn_edit_original = *value;
		m_rpcn_password_changed_original = m_rpcn_password_changed;
		if (!m_rpcn_friends_open && m_row == 2)
		{
			// A saved password is a PBKDF2 digest. It is never put back into the editor; typing starts a replacement.
			value->clear();
		}
		m_rpcn_editing = true;
		m_rpcn_shift = false;
		m_rpcn_key_x = 0;
		m_rpcn_key_y = 0;
		m_sounds.push_back(sound::open);
	}

	void ui::finish_rpcn_edit(bool accept)
	{
		if (!m_rpcn_editing)
		{
			return;
		}

		std::string* value = rpcn_field();

		if (!value)
		{
			m_rpcn_editing = false;
			return;
		}

		if (!accept)
		{
			*value = m_rpcn_edit_original;
			m_rpcn_password_changed = m_rpcn_password_changed_original;
		}
		else if (m_rpcn_friends_open)
		{
			// TB19.7: Add friend: an RPCN ID as RPCS3 takes one, or the keyboard stays and a toast says what one is.
			if (!valid_rpcn_npid(m_rpcn_friend_id))
			{
				show_toast(formats(language()).rpcn_bad_username, 6.0f);
				m_sounds.push_back(sound::denied);
				return;
			}

			m_rpcn_editing = false;
			emit_rpcn_friend(ui_action::type::rpcn_friend_add, m_rpcn_friend_id);
			m_rpcn_friend_id.clear();
			return;
		}
		else if (m_row == 2)
		{
			m_rpcn_password_changed = !m_rpcn_password.empty();
		}
		else if (m_row == k_rpcn_row_dns)
		{
			// TB19.7: the DNS server as RPCS3 will read it (empty: 8.8.8.8), or the keyboard stays and a toast says what it takes.
			const std::optional<std::string> dns = dns_server_value(m_rpcn_dns);

			if (!dns)
			{
				show_toast(formats(language()).rpcn_bad_dns, 7.0f);
				m_sounds.push_back(sound::denied);
				return;
			}

			m_rpcn_dns = *dns;
		}
		else if (m_row == k_rpcn_row_dns2)
		{
			// TB23: the secondary DNS server as RPCS3 will read it (empty: none), or the keyboard stays and a toast says what it takes.
			const std::optional<std::string> dns2 = secondary_dns_value(m_rpcn_dns2);

			if (!dns2)
			{
				show_toast(formats(language()).rpcn_bad_dns2, 7.0f);
				m_sounds.push_back(sound::denied);
				return;
			}

			m_rpcn_dns2 = *dns2;
		}

		m_rpcn_editing = false;
		m_sounds.push_back(accept ? sound::select : sound::back);
	}

	void ui::emit_rpcn_action(ui_action::type type)
	{
		ui_action a;
		a.kind = type;
		a.rpcn_host = m_rpcn_host;
		a.rpcn_npid = m_rpcn_npid;
		a.rpcn_password = m_rpcn_password;
		a.rpcn_token = m_rpcn_token;
		a.rpcn_dns = m_rpcn_dns;
		a.rpcn_dns2 = m_rpcn_dns2;
		a.rpcn_password_changed = m_rpcn_password_changed;
		m_actions.push_back(std::move(a));
		m_sounds.push_back(sound::select);
	}

	// TB19.7: a friends list action (the list opened or read again, a request sent or accepted, an entry removed); `name` an RPCN ID or empty.
	void ui::emit_rpcn_friend(ui_action::type type, const std::string& name)
	{
		ui_action a;
		a.kind = type;
		a.key = name;
		m_actions.push_back(std::move(a));
		m_sounds.push_back(sound::select);

		if (type == ui_action::type::rpcn_friend_add || type == ui_action::type::rpcn_friend_remove)
		{
			m_rpcn_friends.busy = true; // until the program's next view says how it went
		}
	}

	// TB19.7: the friends panel: Up and Down over its rows (the headings are passed over), Cross on Add friend opens the keyboard and on a
	// request received accepts it, Square twice removes a friend, rejects a request or takes one back (a first press only asks; moving on or
	// Circle forgets it), Triangle reads the list again (signs in again after a failure), Circle goes back to the page's rows. Nothing is sent
	// while a request is on its way.
	void ui::update_rpcn_friends(int n_up, int n_down)
	{
		using kind = rpcn_friend_row::kind;
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };
		const std::vector<rpcn_friend_row> rows = rpcn_friend_rows(m_rpcn_friends);
		m_rpcn_friend_row = std::clamp(m_rpcn_friend_row, 0, static_cast<int>(rows.size()) - 1);
		const int before = m_rpcn_friend_row;

		for (int i = 0; i < n_up; i++)
		{
			m_rpcn_friend_row = rpcn_step_friend_row(rows, m_rpcn_friend_row, -1);
		}

		for (int i = 0; i < n_down; i++)
		{
			m_rpcn_friend_row = rpcn_step_friend_row(rows, m_rpcn_friend_row, 1);
		}

		if (m_rpcn_friend_row != before)
		{
			m_sounds.push_back(sound::tick);
			m_rpcn_confirm.clear();
			keep_rpcn_friend_shown(rows);
		}

		const rpcn_friend_row& r = rows[static_cast<size_t>(m_rpcn_friend_row)];
		const bool ready = m_rpcn_friends.state == rpcn_friends_view::phase::ready;

		if (pressed(button::cross))
		{
			if (r.type == kind::add && ready)
			{
				begin_rpcn_edit();
			}
			else if (r.type == kind::received && ready && !m_rpcn_friends.busy)
			{
				m_rpcn_confirm.clear();
				emit_rpcn_friend(ui_action::type::rpcn_friend_add, r.text);
			}
			else
			{
				m_sounds.push_back(sound::denied);
			}
		}
		else if (pressed(button::square))
		{
			if ((r.type == kind::received || r.type == kind::friend_entry || r.type == kind::sent) && ready && !m_rpcn_friends.busy)
			{
				if (m_rpcn_confirm == r.text)
				{
					m_rpcn_confirm.clear();
					emit_rpcn_friend(ui_action::type::rpcn_friend_remove, r.text);
				}
				else
				{
					m_rpcn_confirm = r.text;
					m_sounds.push_back(sound::tick);
				}
			}
			else
			{
				m_sounds.push_back(sound::denied);
			}
		}
		else if (pressed(button::triangle))
		{
			m_rpcn_confirm.clear();
			emit_rpcn_friend(ui_action::type::rpcn_friends, {});
		}
		else if (pressed(button::circle))
		{
			if (!m_rpcn_confirm.empty())
			{
				m_rpcn_confirm.clear();
			}
			else
			{
				m_rpcn_friends_open = false;
			}

			m_sounds.push_back(sound::back);
		}
	}

	// "system" (Same as the console) is also what a state file without the setting means: the menu is in the console's language when it
	// has it (and its fonts can draw it), and in English on any other. A language set by hand that the fonts cannot draw is English too.
	lang ui::language() const
	{
		const std::string setting = m_state.setting("language", "system");
		const lang chosen = setting == "system" ? m_console_lang : lang_from_code(setting, m_console_lang);
		return language_available(chosen) ? chosen : lang::en;
	}

	// A settings row's value: what the person chose, or else the program's default for it (set_setting_default), or else its first choice.
	std::string ui::setting_value(const char* id, const std::string& first_choice) const
	{
		const auto it = m_setting_defaults.find(id);
		return m_state.setting(id, it == m_setting_defaults.end() ? first_choice : it->second);
	}

	size_t ui::shown_choice(const option_def& def, const game_state& game) const
	{
		const char* follows = option_follows_setting(def);
		const std::string followed = follows ? setting_value(follows, def.choices.front().value) : std::string();
		return option_choice_index(def, game, followed);
	}

	bool ui::option_chosen(const option_def& def, const game_state& game) const
	{
		return option_follows_setting(def) ? game.options.count(def.id) != 0 : option_choice_index(def, game) != 0;
	}

	// The menu's texts in its language, found by their English (shelf_lang.h; French since PS5SX3 PR #2). A text that its language's table
	// does not have stays English and is handed to the launcher's log once (take_untranslated()); test-launcher.sh runs a session in French
	// and fails on such a line, and make-lang.py refuses a language without every text the French has.
	std::string ui::localize(std::string_view english) const
	{
		const lang l = language();

		if (l == lang::en)
		{
			return std::string(english);
		}

		if (const std::string_view text = translate(l, english); !text.empty())
		{
			return std::string(text);
		}

		if (!english.empty() && !m_untranslated_seen.contains(english))
		{
			m_untranslated_seen.emplace(english);
			m_untranslated.emplace_back(english);
		}

		return std::string(english);
	}

	// TB9: why a game cannot start, in the menu's language: the scan's English (shelf_scan.cpp), a fixed text or one made from a problem format
	// with a file's name or a version in it, which comes back with the same parts (translate_problem). A miss is reported as localize() reports one.
	std::string ui::problem_text(std::string_view english) const
	{
		const lang l = language();

		if (l == lang::en || english.empty())
		{
			return std::string(english);
		}

		if (std::string text = translate_problem(l, english); !text.empty())
		{
			return text;
		}

		if (!m_untranslated_seen.contains(english))
		{
			m_untranslated_seen.emplace(english);
			m_untranslated.emplace_back(english);
		}

		return std::string(english);
	}

	std::string ui::grade_name(trophy_grade g) const
	{
		switch (g)
		{
		case trophy_grade::platinum: return localize("Platinum");
		case trophy_grade::gold: return localize("Gold");
		case trophy_grade::silver: return localize("Silver");
		case trophy_grade::bronze: return localize("Bronze");
		default: return {};
		}
	}

	// "Earned 3 Oct 2026" ("Obtenu le 3 oct. 2026", in each language its own way), the day on the console's clock.
	std::string ui::earned_on(int64_t unix_seconds) const
	{
		const lang_formats& f = formats(language());
		const int64_t local = unix_seconds + m_clock_offset;
		int year = 0, month = 1, day = 1;
		civil_from_days((local >= 0 ? local : local - 86399) / 86400, year, month, day);
		return format_text(day == 1 ? f.earned_on_first_day : f.earned_on, day, f.months_short[std::clamp(month, 1, 12) - 1], year);
	}

	// "42%" ("42 %": French, among others, puts a space before the sign).
	std::string ui::percent_text(int percent) const
	{
		return format_text(formats(language()).percent, percent);
	}

	void ui::set_install(const install_view& v)
	{
		if (v.active)
		{
			if (!m_install.active || v.index != m_install.index)
			{
				m_install_bar.set(0.0f); // a new package: its bar starts empty
			}

			if (!m_install.active)
			{
				m_install_stopping = false;
			}

			m_install_shown = v;
		}

		m_install = v;
		m_install_fade.target = v.active ? 1.0f : 0.0f;
		m_install_bar.target = v.active ? std::clamp(v.progress, 0.0f, 1.0f) : m_install_bar.target;
	}

	void ui::set_games(const std::vector<game_entry>* games)
	{
		m_games = games;
		m_names_ready.assign(games ? games->size() : 0, 0);
		m_art.set_games(games);
		m_sorted.clear();
		// (TB10: the disc's game is an index in the old list: none until the program gives the disc again)
		m_disc.game = -1;
		m_disc_next.game = -1;

		if (games)
		{
			for (size_t i = 0; i < games->size(); i++)
			{
				m_sorted.push_back(static_cast<int>(i));
			}

			std::stable_sort(m_sorted.begin(), m_sorted.end(), [&](int a, int b) { return lower((*games)[static_cast<size_t>(a)].title) < lower((*games)[static_cast<size_t>(b)].title); });
		}

		m_tile.clear();
		m_bg_a = m_bg_b = bg_layer{};
		rebuild_view(false);

		// Back on the game that was selected last time.
		if (!m_view.empty() && !m_state.selected().empty())
		{
			for (size_t i = 0; i < m_view.size(); i++)
			{
				if ((*m_games)[static_cast<size_t>(m_view[i])].key == m_state.selected())
				{
					m_sel = static_cast<int>(i);
					break;
				}
			}
		}

		m_scroll.set(static_cast<float>(m_sel));
		m_hero_from = m_hero_to = m_view.empty() ? -1 : m_view[static_cast<size_t>(m_sel)];
		m_hero_t = 1.0f;

		if (!m_view.empty())
		{
			spring& s = m_tile[m_sel];
			s = spring(1.0f, 17.0f, 0.8f);
		}

		// The XMB: the Game column again, on the same game (or, the first time, on the one selected last time).
		const int game_row_before = m_xmb_row[static_cast<int>(xmb_cat::game)];
		const xmb_cat cat = m_cat;
		m_cat = xmb_cat::game;
		xmb_rebuild();
		int row = std::min(game_row_before, static_cast<int>(m_items.size()) - 1);

		if (!m_view.empty())
		{
			for (size_t i = 0; i < m_items.size(); i++)
			{
				if (m_items[i].kind == xmb_kind::game && m_items[i].index == m_view[static_cast<size_t>(m_sel)])
				{
					row = static_cast<int>(i);
					break;
				}
			}
		}

		m_xmb_row[static_cast<int>(xmb_cat::game)] = std::max(0, row);
		m_cat = cat;
		xmb_rebuild();
		xmb_set_row(m_xmb_row[static_cast<int>(m_cat)], true);
	}

	void ui::set_trophies(std::map<std::string, std::vector<trophy_set>> by_game_key)
	{
		// The sheet may be open: it stays on its set (found by its name) and on its focused trophy (by its id).
		std::string set_id;

		if (const trophy_set* shown = trophy_shown())
		{
			set_id = shown->id;
		}

		const int keep_id = trophy_focused_id();
		m_trophies = std::move(by_game_key);
		m_trophy_summary.clear();

		for (const auto& [key, sets] : m_trophies)
		{
			// The hero's pill counts every set of the game, with the PS3's points for the percentage.
			trophy_set all;

			for (const trophy_set& s : sets)
			{
				all.trophies.insert(all.trophies.end(), s.trophies.begin(), s.trophies.end());
			}

			trophy_summary sum;
			sum.count = all.count();
			sum.unlocked = all.unlocked();
			sum.percent = all.percent();

			for (const trophy_grade g : {trophy_grade::bronze, trophy_grade::silver, trophy_grade::gold, trophy_grade::platinum})
			{
				sum.best = all.unlocked(g) > 0 ? g : sum.best;
			}

			m_trophy_summary[key] = sum;
		}

		m_trophy_set = 0;
		bool same_set = false;

		if (const std::vector<trophy_set>* sets = trophy_sets())
		{
			for (size_t i = 0; i < sets->size(); i++)
			{
				if ((*sets)[i].id == set_id)
				{
					m_trophy_set = static_cast<int>(i);
					same_set = true;
				}
			}
		}

		if (same_set)
		{
			sort_trophies(keep_id);
			scroll_trophies(m_mode != mode::trophies);
			return;
		}

		// The set shown is gone (or there was none): the first set from its top. Trophy ids start at 0 in every set, so the focused
		// id would find an unrelated trophy in another.
		m_trophy_row = 0;
		sort_trophies(-1);
		m_trophy_scroll.set(0.0f);
		m_trophy_fade = 0.0f;
	}

	// The game is looked for by its key: the rail may already be on another game while the sheet slides out.
	int ui::trophy_game() const
	{
		if (!m_games || m_trophy_game.empty())
		{
			return -1;
		}

		for (size_t i = 0; i < m_games->size(); i++)
		{
			if ((*m_games)[i].key == m_trophy_game)
			{
				return static_cast<int>(i);
			}
		}

		return -1;
	}

	const std::vector<trophy_set>* ui::trophy_sets() const
	{
		const auto it = m_trophies.find(m_trophy_game);
		return it == m_trophies.end() || it->second.empty() ? nullptr : &it->second;
	}

	const trophy_set* ui::trophy_shown() const
	{
		const std::vector<trophy_set>* sets = trophy_sets();
		return sets ? &(*sets)[static_cast<size_t>(std::clamp(m_trophy_set, 0, static_cast<int>(sets->size()) - 1))] : nullptr;
	}

	int ui::trophy_focused_id() const
	{
		const trophy_set* set = trophy_shown();

		if (!set || m_trophy_row < 0 || m_trophy_row >= static_cast<int>(m_trophy_order.size()))
		{
			return -1;
		}

		const int index = m_trophy_order[static_cast<size_t>(m_trophy_row)];
		return index >= 0 && index < set->count() ? set->trophies[static_cast<size_t>(index)].id : -1;
	}

	// The list in the chosen order, the focus on the trophy `keep_id` when it is there (otherwise where it was, within the list).
	void ui::sort_trophies(int keep_id)
	{
		m_trophy_order.clear();
		const trophy_set* set = trophy_shown();

		if (!set)
		{
			m_trophy_row = 0;
			return;
		}

		const std::vector<trophy_entry>& t = set->trophies;

		for (int i = 0; i < set->count(); i++)
		{
			m_trophy_order.push_back(i);
		}

		const auto at = [&](int i) -> const trophy_entry& { return t[static_cast<size_t>(i)]; };

		switch (m_trophy_sort)
		{
		case trophy_sort::earned:
			// The latest earned first, then the rest in the game's order.
			std::stable_sort(m_trophy_order.begin(), m_trophy_order.end(), [&](int a, int b)
			{
				if (at(a).unlocked != at(b).unlocked)
				{
					return at(a).unlocked;
				}

				return at(a).unlocked && at(a).unlocked_at > at(b).unlocked_at;
			});
			break;
		case trophy_sort::not_earned:
			std::stable_sort(m_trophy_order.begin(), m_trophy_order.end(), [&](int a, int b) { return !at(a).unlocked && at(b).unlocked; });
			break;
		case trophy_sort::grade:
			// Platinum first; a grade that is not known last.
			std::stable_sort(m_trophy_order.begin(), m_trophy_order.end(), [&](int a, int b)
			{
				const auto rank = [](trophy_grade g) { return g == trophy_grade::unknown ? 99 : static_cast<int>(g); };
				return rank(at(a).grade) < rank(at(b).grade);
			});
			break;
		default:
			break;
		}

		for (size_t i = 0; i < m_trophy_order.size(); i++)
		{
			if (keep_id >= 0 && at(m_trophy_order[i]).id == keep_id)
			{
				m_trophy_row = static_cast<int>(i);
				return;
			}
		}

		m_trophy_row = std::clamp(m_trophy_row, 0, std::max(0, static_cast<int>(m_trophy_order.size()) - 1));
	}

	// The list's scroll: the focused row stays in view with a row of the list on either side where there is one. Every place it
	// comes to rest is a whole number of rows.
	void ui::scroll_trophies(bool instant)
	{
		const float total = static_cast<float>(m_trophy_order.size()) * k_trophy_step - (k_trophy_step - k_trophy_row_h);
		const float most = std::max(0.0f, total - k_trophy_list_h);
		const float top = static_cast<float>(m_trophy_row) * k_trophy_step;
		const float margin = k_trophy_step;
		float target = m_trophy_scroll.target;

		if (top - target < margin)
		{
			target = top - margin;
		}

		if (top + k_trophy_row_h - target > k_trophy_list_h - margin)
		{
			target = top + k_trophy_row_h - k_trophy_list_h + margin;
		}

		target = clampf(target, 0.0f, most);

		if (instant)
		{
			m_trophy_scroll.set(target);
		}
		else
		{
			m_trophy_scroll.target = target;
		}
	}

	void ui::step_trophy(int delta)
	{
		const int next = std::clamp(m_trophy_row + delta, 0, std::max(0, static_cast<int>(m_trophy_order.size()) - 1));

		if (next != m_trophy_row)
		{
			m_trophy_row = next;
			scroll_trophies(false);
			m_sounds.push_back(sound::tick);
		}
	}

	void ui::open_trophies()
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		// The order chosen last time stays; the list starts at its top.
		m_mode = mode::trophies;
		m_trophy_game = g->key;
		m_trophy_set = 0;
		m_trophy_row = 0;
		sort_trophies(-1);
		m_trophy_scroll.set(0.0f);
		m_trophy_fade = 1.0f;
		m_trophy_sheet.target = 1.0f;
		m_sounds.push_back(sound::open);
	}

	void ui::close_trophies()
	{
		m_mode = mode::browse;
		m_trophy_sheet.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	int ui::selected_game() const
	{
		// The XMB: a game only while the focused item is one (not a folder, a settings page, ...).
		const xmb_item* it = xmb_focused();
		return it && (it->kind == xmb_kind::game || (it->kind == xmb_kind::disc && it->index >= 0)) ? it->index : -1;
	}

	int ui::art_center() const
	{
		if (!m_view.empty())
		{
			return m_sel;
		}

		// Nothing is selected (the settings page, an empty tab): the art stays where the last game was.
		for (size_t i = 0; i < m_sorted.size(); i++)
		{
			if (m_sorted[i] == m_last_game)
			{
				return static_cast<int>(i);
			}
		}

		return 0;
	}

	void ui::prepare_names(text_atlas& atlas)
	{
		constexpr int ahead = 12; // (what the art cache asks the tiles for)

		if (!m_games || !idle() || m_cat_x.t < 1.0f || std::fabs(m_xmb_scroll.target - m_xmb_scroll.x) > 0.01f)
		{
			return;
		}

		const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
		const std::vector<int>& order = art_order();
		const int center = art_center();

		for (int i = 0; i <= 2 * ahead; i++)
		{
			const int pos = center + (i % 2 ? (i + 1) / 2 : -(i / 2)); // the nearest first: 0, 1, -1, 2, -2, ...

			if (pos < 0 || pos >= static_cast<int>(order.size()) || m_names_ready[static_cast<size_t>(order[static_cast<size_t>(pos)])])
			{
				continue;
			}

			// The faces draw_xmb_item draws a game's row in: its name, the focused one's, and the line under that one.
			const size_t game = static_cast<size_t>(order[static_cast<size_t>(pos)]);
			const game_entry& g = (*m_games)[game];
			const std::string line = g.problem.empty() ? game_line(g, "  ·  ") : problem_text(g.problem);

			if (!atlas.warm(face::semibold, g.title.c_str(), until) || !atlas.warm(face::display_bold, g.title.c_str(), until) ||
				!atlas.warm(face::medium, line.c_str(), until))
			{
				return; // (the rest in the next frames)
			}

			m_names_ready[game] = 1;
		}
	}

	const game_entry* ui::current() const
	{
		const int g = selected_game();

		if (g >= 0)
		{
			return &(*m_games)[static_cast<size_t>(g)];
		}

		// PS5SX3 TB15.3: the disc item whose copy the library does not have: the disc itself (its options column and the pages it opens).
		const xmb_item* it = xmb_focused();
		return it && it->kind == xmb_kind::disc ? disc_game() : nullptr;
	}

	bool ui::take_action(ui_action& out)
	{
		if (m_actions.empty())
		{
			return false;
		}

		out = m_actions.front();
		m_actions.erase(m_actions.begin());
		return true;
	}

	bool ui::take_sound(sound& out)
	{
		if (m_sounds.empty())
		{
			return false;
		}

		out = m_sounds.front();
		m_sounds.erase(m_sounds.begin());
		return true;
	}

	void ui::rebuild_view(bool keep_selection)
	{
		const int keep = keep_selection ? selected_game() : -1;
		m_view.clear();

		if (m_games)
		{
			switch (m_tab)
			{
			case tab::library:
				m_view = m_sorted;
				break;
			case tab::recent:
			{
				for (const int g : m_sorted)
				{
					const game_state* st = m_state.find((*m_games)[static_cast<size_t>(g)].key);

					if (st && st->last_played > 0)
					{
						m_view.push_back(g);
					}
				}

				std::stable_sort(m_view.begin(), m_view.end(), [&](int a, int b)
				{
					return m_state.find((*m_games)[static_cast<size_t>(a)].key)->last_played > m_state.find((*m_games)[static_cast<size_t>(b)].key)->last_played;
				});
				break;
			}
			case tab::favorites:
			{
				for (const int g : m_sorted)
				{
					const game_state* st = m_state.find((*m_games)[static_cast<size_t>(g)].key);

					if (st && st->favorite)
					{
						m_view.push_back(g);
					}
				}

				break;
			}
			default:
				break;
			}
		}

		m_sel = 0;

		if (keep >= 0)
		{
			for (size_t i = 0; i < m_view.size(); i++)
			{
				if (m_view[i] == keep)
				{
					m_sel = static_cast<int>(i);
				}
			}
		}
	}

	void ui::select(int view_index, bool instant)
	{
		if (m_view.empty())
		{
			return;
		}

		view_index = std::clamp(view_index, 0, static_cast<int>(m_view.size()) - 1);

		if (view_index == m_sel && !instant)
		{
			return;
		}

		const int prev = m_sel;
		m_sel = view_index;
		m_scroll.target = static_cast<float>(m_sel);

		if (instant)
		{
			m_scroll.set(static_cast<float>(m_sel));
			m_tile.clear();
			m_tile[m_sel] = spring(1.0f, 17.0f, 0.8f);
			m_hero_from = m_hero_to = m_view[static_cast<size_t>(m_sel)];
			m_hero_t = 1.0f;
		}
		else
		{
			if (m_tile.count(prev))
			{
				m_tile[prev].target = 0.0f;
			}

			spring& s = m_tile[m_sel];

			if (s.omega != 17.0f)
			{
				s = spring(0.0f, 17.0f, 0.8f);
			}

			s.target = 1.0f;
			m_hero_from = m_hero_to == m_view[static_cast<size_t>(m_sel)] ? m_hero_from : m_hero_to;
			m_hero_to = m_view[static_cast<size_t>(m_sel)];
			m_hero_t = 0.0f;
			m_hero_dir = m_sel >= prev ? 1 : -1;
			m_sounds.push_back(sound::tick);
		}

		m_sheen = -1.0f;
		m_state.set_selected((*m_games)[static_cast<size_t>(m_view[static_cast<size_t>(m_sel)])].key);
	}

	void ui::set_tab(tab t, bool instant)
	{
		if (t == m_tab && !instant)
		{
			return;
		}

		m_tab = t;
		rebuild_view(false);
		m_row = 0;
		m_tile.clear();
		m_scroll.set(0.0f);

		if (!m_view.empty())
		{
			m_tile[0] = spring(1.0f, 17.0f, 0.8f);
			m_hero_from = m_hero_to = m_view[0];
			m_hero_t = 1.0f;
			m_state.set_selected((*m_games)[static_cast<size_t>(m_view[0])].key);
		}
		else
		{
			m_hero_from = m_hero_to = -1;
		}
	}

	void ui::change_tab(int delta)
	{
		const int next = std::clamp(static_cast<int>(m_tab) + delta, 0, static_cast<int>(tab::count) - 1);

		if (next != static_cast<int>(m_tab))
		{
			set_tab(static_cast<tab>(next), false);
			m_sounds.push_back(sound::tab);
		}
	}

	void ui::toggle_favorite()
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		game_state& st = m_state.game(g->key);
		st.favorite = !st.favorite;
		m_state.touch();
		show_toast(localize(st.favorite ? "Added to Favorites" : "Removed from Favorites"), 1.8f);
		m_sounds.push_back(sound::select);

		if (m_tab == tab::favorites && !st.favorite)
		{
			const int keep = m_sel;
			rebuild_view(false);
			m_tile.clear();

			if (!m_view.empty())
			{
				select(std::min(keep, static_cast<int>(m_view.size()) - 1), true);
			}
			else
			{
				m_hero_from = m_hero_to = -1;
			}

			// The XMB's Favorites folder loses the game: the focus stays where it was (on the next one), and the options column, which was
			// the game's, closes.
			if (m_cat == xmb_cat::game)
			{
				const int row = m_xmb_row[static_cast<int>(xmb_cat::game)];
				xmb_rebuild();
				xmb_set_row(row, true);
				m_side_open = false;
				m_side.target = 0.0f;
			}
		}
		else if (m_cat == xmb_cat::game)
		{
			xmb_rebuild(); // the folders' counts
		}
	}

	void ui::open_options()
	{
		if (!current())
		{
			return;
		}

		m_mode = mode::options;
		m_opt_page = -1; // (PS5SX3 TB23: on the home)
		m_row = 0;
		m_opt_scroll.set(0.0f);
		m_sheet.target = 1.0f;
		m_bg_blur.target = 1.0f;
		m_bg_dim.target = 0.32f;
		m_swap = 1.0f;
		m_sounds.push_back(sound::open);
		load_defaults();
		load_libraries();
	}

	void ui::close_options()
	{
		m_mode = mode::browse;
		m_sheet.target = 0.0f;
		m_bg_blur.target = 0.0f;
		m_bg_dim.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	// PS5SX3 TB23 (AI-assisted; the owner: "a more compacted menu based on the type of the setting. similar to ps5sx2"): a page of Game Settings
	// in the home's place, from its first row; its content fades in as the firmware libraries' page does.
	void ui::open_option_page(int page)
	{
		if (page < 0 || page >= static_cast<int>(game_option_pages().size()))
		{
			return;
		}

		m_opt_page = page;
		m_row = 0;
		m_opt_scroll.set(0.0f);
		m_swap = 0.0f;
		m_sounds.push_back(sound::open);
	}

	// Back to the home, on the page's row.
	void ui::close_option_page()
	{
		const int page = m_opt_page;
		const std::vector<option_row> rows = game_option_rows(-1);
		m_opt_page = -1;
		m_row = 0;

		for (size_t i = 0; i < rows.size(); i++)
		{
			if (rows[i].k == option_row::kind::page && static_cast<int>(rows[i].index) == page)
			{
				m_row = static_cast<int>(i);
			}
		}

		m_opt_scroll.set(0.0f);
		scroll_list(m_opt_scroll, m_row, static_cast<int>(rows.size()), k_opt_rows);
		m_opt_scroll.set(m_opt_scroll.target);
		m_swap = 0.0f;
		m_sounds.push_back(sound::back);
	}

	// What the person set on a page for the game, for its row of the home (as PS5SX2's page rows say it): the first two of its options not on
	// their first choice ("Upscaling: FSR 1"), " +N" for more; empty when none is.
	std::string ui::option_page_summary(size_t page) const
	{
		const game_entry* g = current();
		const game_state* st = g ? m_state.find(g->key) : nullptr;

		if (!st)
		{
			return {};
		}

		const std::vector<option_def>& defs = game_option_defs();
		const std::string colon = formats(language()).colon;
		std::vector<std::string> set;

		for (const option_row& r : game_option_rows(static_cast<int>(page)))
		{
			if (r.k == option_row::kind::libraries)
			{
				if (const size_t changed = library_choices_of_game().size())
				{
					set.push_back(localize("Firmware libraries") + colon + std::to_string(changed));
				}
			}
			else if (r.k == option_row::kind::option && option_chosen(defs[r.index], *st))
			{
				const option_def& def = defs[r.index];
				set.push_back(localize(def.label) + colon + localize(def.choices[shown_choice(def, *st)].label));
			}
		}

		std::string out;

		for (size_t i = 0; i < set.size() && i < 2; i++)
		{
			out += (i ? "  \xC2\xB7  " : "") + set[i];
		}

		if (set.size() > 2)
		{
			out += "  +" + std::to_string(set.size() - 2);
		}

		return out;
	}

	void ui::draw_icon_file(painter& p, const char* file, float cx, float cy, float size, const color& c)
	{
		rect uv;

		if (const texture* atlas = m_art.ui_icon(file, uv))
		{
			const float side = size * k_xmb_icon_scale;
			p.picture(atlas, {cx - side * 0.5f, cy - side * 0.5f, side, side}, 0.0f, c, {0, 0, 0, 0}, 0.0f, uv);
		}
		else
		{
			draw_xmb_icon(p, xi_settings, cx, cy, size, c); // (no atlas: the drawn sliders)
		}
	}

	// ---- the recommended settings (shelf_defaults.h) ----

	// Asks the program what the recommended settings do for the game (when the options sheet opens, and when the game's switch changes).
	void ui::load_defaults()
	{
		m_defaults_info = defaults_info{};
		m_have_defaults = false;
		const game_entry* g = current();

		if (g && m_defaults_provider)
		{
			m_defaults_info = m_defaults_provider(*g, m_state.find(g->key));
			m_have_defaults = true;
		}
	}

	// ---- the firmware libraries (shelf_state.h, "firmware libraries") ----

	// Asks the program about the game (when the options sheet opens): the libraries it can choose among, and whether it can at all.
	void ui::load_libraries()
	{
		m_lib_info = library_info{};
		m_lib_pages[0].clear();
		m_lib_pages[1].clear();
		const game_entry* g = current();

		if (g && m_lib_provider)
		{
			const game_state* st = m_state.find(g->key);
			m_lib_info = m_lib_provider(*g, !st || defaults_on(*st));
		}

		for (const firmware_library& lib : m_lib_info.libs)
		{
			if (library_offered(lib.name))
			{
				m_lib_pages[lib.hle_default ? 0 : 1].push_back(lib);
			}
		}

		for (std::vector<firmware_library>& page : m_lib_pages)
		{
			// libvdec first: it is the library this page was made for; then by name.
			std::sort(page.begin(), page.end(), [](const firmware_library& a, const firmware_library& b)
			{
				const bool a_first = a.name == "libvdec.sprx", b_first = b.name == "libvdec.sprx";
				return a_first != b_first ? a_first : a.name < b.name;
			});
			page.erase(std::unique(page.begin(), page.end(), [](const firmware_library& a, const firmware_library& b) { return a.name == b.name; }), page.end());

			if (page.size() > k_lib_page_limit)
			{
				page.resize(k_lib_page_limit);
			}
		}

		m_lib_page = 0;
		m_lib_row = 0;
		m_lib_scroll.set(0.0f);
	}

	// Why the libraries cannot be chosen for the current game (English, as localize() has it), or empty when they can. (PS5SX3 TB9: a game with a
	// configuration file of its own can have them chosen: they go over that file's list when it boots. own_config_note() says so.)
	std::string ui::libs_reason() const
	{
		if (m_lib_info.block == libs_block::no_title_id)
		{
			return k_libs_no_title_id;
		}

		switch (m_lib_info.firmware)
		{
		case firmware_state::missing: return k_libs_missing;
		case firmware_state::incomplete: return k_libs_incomplete;
		default: return {};
		}
	}

	// PS5SX3 TB9: for a game with a configuration file of its own, that the options chosen on the sheet go over that file (English, as localize()
	// has it); empty for the others.
	std::string ui::own_config_note() const
	{
		return m_lib_info.block == libs_block::own_config ? k_libs_own_config : std::string();
	}

	// The options sheet's row: what it shows at the right, and in which colour.
	std::string ui::libs_row_value(color& c) const
	{
		if (m_lib_info.block == libs_block::no_title_id)
		{
			c = k_amber;
			return localize("Not used");
		}

		if (m_lib_info.firmware != firmware_state::ready)
		{
			c = k_amber;
			return localize(m_lib_info.firmware == firmware_state::incomplete ? "PS3 firmware incomplete" : "Needs the PS3 firmware");
		}

		const size_t changed = library_choices_of_game().size();

		if (changed == 0)
		{
			c = k_text_mid;
			return localize("Game default");
		}

		c = k_text_hi; // (the XMB's pages have no accent colour)
		return format_text(formats(language()).libs_changed, static_cast<int>(changed));
	}

	library_choices ui::library_choices_of_game() const
	{
		const game_entry* g = current();
		const game_state* st = g ? m_state.find(g->key) : nullptr;

		if (!st)
		{
			return {};
		}

		const auto it = st->options.find(libs_option_id);
		library_choices choices = it == st->options.end() ? library_choices{} : parse_library_choices(it->second);

		// A choice for a library the firmware does not have (a firmware without it, a launcher.txt edited by hand) can be neither seen nor undone
		// on the page: it is not counted, and the next change drops it.
		if (!choices.empty() && m_lib_info.firmware == firmware_state::ready && m_lib_info.block != libs_block::no_title_id && !m_lib_info.libs.empty())
		{
			choices = usable_library_choices(choices, m_lib_info.libs);
		}

		return choices;
	}

	void ui::store_library_choices(const library_choices& choices)
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		game_state& st = m_state.game(g->key);

		if (choices.empty())
		{
			st.options.erase(libs_option_id);
		}
		else
		{
			st.options[libs_option_id] = format_library_choices(choices);
		}

		m_state.touch();
	}

	// Cross on the options sheet's row: the page, or the reason there is none.
	void ui::open_libraries()
	{
		if (const std::string reason = libs_reason(); !reason.empty())
		{
			show_toast(localize(reason), 6.0f);
			m_sounds.push_back(sound::denied);
			return;
		}

		m_mode = mode::libraries;
		m_lib_return_row = m_row;
		m_lib_page = m_lib_pages[0].empty() && !m_lib_pages[1].empty() ? 1 : 0;
		m_lib_row = 0;
		m_lib_scroll.set(0.0f);
		m_swap = 0.0f;
		m_sounds.push_back(sound::open);
	}

	void ui::close_libraries()
	{
		m_mode = mode::options;
		m_row = m_lib_return_row;
		scroll_list(m_opt_scroll, m_row, static_cast<int>(game_option_rows(m_opt_page).size()), k_opt_rows); // (TB23: on the page it is on)
		m_opt_scroll.set(m_opt_scroll.target);
		m_swap = 0.0f;
		m_sounds.push_back(sound::back);
	}

	// Cross on a library: the other way. What is stored stays a list of differences from what the game would do anyway (choose_library).
	void ui::toggle_library()
	{
		const std::vector<firmware_library>& page = m_lib_pages[m_lib_page];

		if (m_lib_row < 0 || m_lib_row >= static_cast<int>(page.size()))
		{
			return;
		}

		const firmware_library& lib = page[static_cast<size_t>(m_lib_row)];
		library_choices choices = library_choices_of_game();
		const library_state now = library_state_of(lib, choices, m_lib_info.inherited);
		choose_library(choices, m_lib_info.inherited, lib, !now.lle);
		store_library_choices(choices);
		m_sounds.push_back(sound::tick);

		// PS5SX3 TB13: Midnight Club: Los Angeles crashed at boot for a player who had set every library to the firmware's code, libaudio too.
		if (!now.lle && lib.name == "libaudio.sprx")
		{
			show_toast(localize("libaudio.sprx on the firmware's code (LLE) makes some games crash at boot, such as Midnight Club: Los Angeles. Keep RPCS3's own unless a game needs it."), 8.0f);
		}
	}

	// Triangle on a library: back to what the game would do without the choice.
	void ui::reset_library()
	{
		const std::vector<firmware_library>& page = m_lib_pages[m_lib_page];

		if (m_lib_row < 0 || m_lib_row >= static_cast<int>(page.size()))
		{
			return;
		}

		library_choices choices = library_choices_of_game();

		if (choices.erase(page[static_cast<size_t>(m_lib_row)].name))
		{
			store_library_choices(choices);
			m_sounds.push_back(sound::tick);
		}
	}

	void ui::start_launch()
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		if (!g->problem.empty())
		{
			// The reason is in the hero's amber line; the toast says it once more where the eyes are (TB9: in the menu's language, and long
			// enough to read what to do), and the launcher's log that the game was not started.
			show_toast(problem_text(g->problem), 6.0f);
			m_sounds.push_back(sound::denied);
			m_refused.push_back(g->key);
			return;
		}

		m_mode = mode::launching;
		m_launch.target = 1.0f;
		m_launch_time = 0.0f;
		m_launch_sent = false;
		m_bg_blur.target = 0.0f;
		m_bg_dim.target = 0.3f;
		m_sounds.push_back(sound::select);

		game_state& st = m_state.game(g->key);
		st.last_played = m_now;
		st.launches++;
		m_state.touch();
	}

	void ui::step_option(int row, int delta)
	{
		const auto& defs = game_option_defs();
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		game_state& st = m_state.game(g->key);

		if (row == static_cast<int>(defs.size()))
		{
			// "Firmware libraries": a page of their own, opened with Cross (update()), not stepped through.
			return;
		}

		if (row > static_cast<int>(defs.size()))
		{
			// "Reset to defaults"
			if (delta != 0 && !st.options.empty())
			{
				st.options.clear();
				m_state.touch();
				show_toast(localize("Options reset"), 1.6f);
				m_sounds.push_back(sound::select);
				load_defaults();
				load_libraries();
			}

			return;
		}

		const option_def& def = defs[static_cast<size_t>(row)];
		const int count = static_cast<int>(def.choices.size());
		const int index = static_cast<int>(shown_choice(def, st));
		const int next = (index + delta % count + count) % count;

		if (next == index)
		{
			return;
		}

		// (a row that follows a setting has no Game default: what is picked stays the game's own, Reset to defaults alone takes it away)
		if (next == 0 && !option_follows_setting(def))
		{
			st.options.erase(def.id);
		}
		else
		{
			st.options[def.id] = def.choices[static_cast<size_t>(next)].value;
		}

		m_state.touch();
		m_sounds.push_back(sound::tick);

		// What the recommended settings do for the game changes with their switch and with the frame rate limit (a frame-rate patch whose settings
		// contradict it stays off); the firmware libraries page shows the recommended ones only while the switch is on.
		if (def.id == defaults_option_id || def.id == "frame_limit")
		{
			load_defaults();
			load_libraries();
		}
	}

	void ui::step_setting(int row, int delta, bool activate)
	{
		const auto& rows = setting_rows();

		if (row < 0 || row >= static_cast<int>(rows.size()))
		{
			return;
		}

		const setting_row& r = rows[static_cast<size_t>(row)];

		if (r.action)
		{
			if (activate)
			{
				ui_action a;

				if (std::string(r.id) == "rescan")
				{
					a.kind = ui_action::type::rescan;
					show_toast(localize("Scanning for games…"), 2.0f);
				}
				else if (std::string(r.id) == "rpcn")
				{
					open_rpcn();
					return;
				}
				else if (std::string(r.id) == "folders")
				{
					open_folders();
					return;
				}
				else if (std::string(r.id) == "game_data")
				{
					// TB14: the card (the places are looked at now).
					open_game_data();
					return;
				}
				else if (std::string(r.id) == "quit")
				{
					a.kind = ui_action::type::quit;
				}
				else if (std::string(r.id) == "restore_all")
				{
					// TB13: the card asks first.
					open_restore({}, {});
					return;
				}
				else if (std::string(r.id) == "clear_caches")
				{
					// TB15: the card asks first (with the sizes).
					open_cache_card({}, {});
					return;
				}
				else if (std::string(r.id) == "pad_map")
				{
					// TB21: every game's Button Mapping page (a page of its own: nothing to hand the launcher).
					open_padmap(false);
					return;
				}
				else if (std::string(r.id) == "check_updates")
				{
					// TB10: one check at a time; its answer comes as update_checked().
					if (m_upd_checking)
					{
						show_toast(localize("Checking for updates…"), 2.5f);
						return;
					}

					a.kind = ui_action::type::check_update;
					m_upd_checking = true;
					show_toast(localize("Checking for updates…"), 2.5f);
				}
				else if (std::string(r.id) == "download_db")
				{
					// TB21: one download at a time; its answer comes as db_downloaded().
					if (m_db_busy)
					{
						show_toast(localize("Downloading patches and settings…"), 2.5f);
						return;
					}

					a.kind = ui_action::type::download_db;
					m_db_busy = true;
					show_toast(localize("Downloading patches and settings…"), 4.0f);
				}

				m_actions.push_back(a);
				m_sounds.push_back(sound::select);
			}

			return;
		}

		const int count = static_cast<int>(r.choices.size());
		const std::string current_value = setting_value(r.id, r.choices[0].value);
		int index = 0;

		for (int i = 0; i < count; i++)
		{
			if (r.choices[static_cast<size_t>(i)].value == current_value)
			{
				index = i;
			}
		}

		const int next = (index + (delta ? delta : 1) % count + count) % count;

		if (next == index)
		{
			return;
		}

		m_state.set_setting(r.id, r.choices[static_cast<size_t>(next)].value);
		m_sounds.push_back(sound::tick);

		if (std::string(r.id) == "display_hz")
		{
			ui_action a;
			a.kind = ui_action::type::set_display_hz;
			m_actions.push_back(a);
			show_toast(localize("The display mode changes the next time the launcher starts"), 3.0f);
		}
	}

	int ui::repeated(uint32_t bit, float dt, uint32_t held)
	{
		const int index = bit == button::up ? 0 : bit == button::down ? 1 : bit == button::left ? 2 : bit == button::square ? 4 : 3;
		repeat& r = m_repeat[index];

		if (!(held & bit))
		{
			r = repeat{};
			return 0;
		}

		// A direction starts repeating when it is pressed, not when it was already held as the session started (m_prev_held).
		if (!r.active && !(m_pressed & bit))
		{
			return 0;
		}

		if (!r.active)
		{
			r.active = true;
			r.held = 0.0f;
			r.next = 0.38f;
			return 1;
		}

		r.held += dt;
		int n = 0;

		while (r.held >= r.next && n < 2)
		{
			n++;
			r.next += 0.075f;
		}

		return n;
	}

	void ui::update(float dt, const input_state& in, int64_t now)
	{
		dt = std::clamp(dt, 0.0f, 0.1f);
		m_dt = dt;
		m_time += dt;
		m_now = now;
		m_intro = std::min(1.0f, m_intro + dt * 1.8f);
		m_toast_time = std::max(0.0f, m_toast_time - dt);

		uint32_t held = in.held;

		if (in.lx < -0.55f)
		{
			held |= button::left;
		}

		if (in.lx > 0.55f)
		{
			held |= button::right;
		}

		if (in.ly < -0.55f)
		{
			held |= button::up;
		}

		if (in.ly > 0.55f)
		{
			held |= button::down;
		}

		m_pressed = (held & ~m_prev_held) | m_key_pressed; // (2026-11-22: and a USB keyboard's, key_presses)
		m_prev_held = held;

		// TB10: a disc item that came or went while a sheet was open or a game was starting.
		if (m_disc_pending && idle() && !m_install.active)
		{
			apply_disc(m_disc_next);
		}

		const int n_up = repeated(button::up, dt, held) + m_key_steps[0];
		const int n_down = repeated(button::down, dt, held) + m_key_steps[1];
		const int n_left = repeated(button::left, dt, held) + m_key_steps[2];
		const int n_right = repeated(button::right, dt, held) + m_key_steps[3];
		m_key_pressed = 0;
		m_key_steps[0] = m_key_steps[1] = m_key_steps[2] = m_key_steps[3] = 0;
		m_square_repeats = repeated(button::square, dt, held); // (the friends page's keyboard: Square held keeps deleting)
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };

		if (m_upd_step != upd_step::none)
		{
			// TB10: the update card is over everything. On its question Cross starts the installer and Circle leaves it; nothing while the
			// installer is being started and PS5SX3 closes.
			if (m_upd_step == upd_step::ask)
			{
				if (pressed(button::cross))
				{
					m_upd_step = upd_step::starting;
					ui_action a;
					a.kind = ui_action::type::install_update;
					m_actions.push_back(a);
					m_sounds.push_back(sound::select);
				}
				else if (pressed(button::circle) || pressed(button::options))
				{
					m_upd_step = upd_step::none;
					m_upd_card.target = 0.0f;
					m_sounds.push_back(sound::back);
				}
			}
		}
		else if (m_rst_open)
		{
			// TB13: Restore recommended settings' card: Cross restores, Circle goes back.
			if (pressed(button::cross))
			{
				ui_action a;
				a.kind = ui_action::type::restore_defaults;
				a.key = m_rst_key;
				m_actions.push_back(a);
				m_rst_open = false;
				m_rst_card.target = 0.0f;
				m_sounds.push_back(sound::select);
			}
			else if (pressed(button::circle) || pressed(button::triangle))
			{
				m_rst_open = false;
				m_rst_card.target = 0.0f;
				m_sounds.push_back(sound::back);
			}
		}
		else if (m_cc_step != cc_step::none)
		{
			// TB15: Clear caches' card.
			update_cache_card(n_up, n_down);
		}
		else if (m_vc_step != vc_step::none)
		{
			// TB15.3: Game version's card.
			update_version_card(n_up, n_down);
		}
		else if (m_gd_step != gd_step::none)
		{
			// TB14: Game data location's card.
			update_game_data(n_up, n_down);
		}
		else if (m_install.active)
		{
			// Packages are being installed: nothing else can be done meanwhile, but it can be stopped.
			if (pressed(button::circle) && !m_install_stopping)
			{
				m_install_stopping = true;
				ui_action a;
				a.kind = ui_action::type::stop_install;
				m_actions.push_back(a);
				m_sounds.push_back(sound::back);
			}
		}
		else if (m_mode == mode::browse)
		{
			// The XMB (2026-10-17): the categories, the column and the options column.
			update_xmb(n_up, n_down, n_left, n_right);
		}
		else if (m_mode == mode::options)
		{
			// PS5SX3 TB23: the rows of the home (the recommended settings, Resolution scale and Frame generation, a row a page, "Reset to
			// defaults") or of a page (its options; Compatibility's "Firmware libraries" opens their page). Up to TB22 one list: the options,
			// "Firmware libraries" and "Reset to defaults".
			const std::vector<option_row> rows = game_option_rows(m_opt_page);
			const int count = static_cast<int>(rows.size());
			m_row = std::clamp(m_row, 0, std::max(0, count - 1));

			if (n_up && m_row > 0)
			{
				m_row--;
				m_sounds.push_back(sound::tick);
			}

			if (n_down && m_row + 1 < count)
			{
				m_row++;
				m_sounds.push_back(sound::tick);
			}

			// The focused row in the window of rows (TB16.4: the rows scroll when there are more than fit).
			scroll_list(m_opt_scroll, m_row, count, k_opt_rows);

			const option_row row = count > 0 ? rows[static_cast<size_t>(m_row)] : option_row{option_row::kind::reset, 0};
			// What step_option takes: an option's index, or past the libraries' number for "Reset to defaults" (Left and Right reset too, as before).
			const int defs_count = static_cast<int>(game_option_defs().size());
			const int step_row = row.k == option_row::kind::option ? static_cast<int>(row.index) : row.k == option_row::kind::reset ? defs_count + 1 : -1;

			if (n_left && step_row >= 0)
			{
				step_option(step_row, -1);
			}

			if (n_right && step_row >= 0)
			{
				step_option(step_row, +1);
			}

			if (pressed(button::cross))
			{
				// Cross only (an edge, not a repeat): a held Right must not open a page, nor flicker anything.
				if (row.k == option_row::kind::libraries)
				{
					open_libraries();
				}
				else if (row.k == option_row::kind::page)
				{
					open_option_page(static_cast<int>(row.index));
				}
				else
				{
					step_option(step_row, +1);
				}
			}
			else if (pressed(button::triangle) && (row.k == option_row::kind::option || row.k == option_row::kind::libraries))
			{
				const game_entry* g = current();
				const std::string id = row.k == option_row::kind::libraries ? std::string(libs_option_id) : game_option_defs()[row.index].id;

				if (g && m_state.game(g->key).options.erase(id))
				{
					m_state.touch();
					m_sounds.push_back(sound::tick);
				}
			}
			else if (pressed(button::circle) && m_opt_page >= 0)
			{
				// From a page back to the home, on its row (Square and Options still close Game Settings from anywhere).
				close_option_page();
			}
			else if (pressed(button::circle) || pressed(button::square) || pressed(button::options))
			{
				close_options();
			}
		}
		else if (m_mode == mode::libraries)
		{
			// Up and Down move (they repeat), L2 and R2 jump a page of the list, L1 and R1 (or Left and Right pressed) go from one list to the
			// other, Cross changes the library, Triangle puts it back, Circle goes back to the options. Left and Right do not change a
			// library: they repeat while held, and a toggle would flicker.
			const std::vector<firmware_library>& page = m_lib_pages[m_lib_page];
			const int count = static_cast<int>(page.size());
			const int move = (n_down - n_up) + (pressed(button::r2) ? k_lib_rows - 1 : 0) - (pressed(button::l2) ? k_lib_rows - 1 : 0);

			if (move && count > 0)
			{
				const int next = std::clamp(m_lib_row + move, 0, count - 1);

				if (next != m_lib_row)
				{
					m_lib_row = next;
					m_sounds.push_back(sound::tick);
				}
			}

			const int want_page = pressed(button::r1) || pressed(button::right) ? 1 : pressed(button::l1) || pressed(button::left) ? 0 : m_lib_page;

			if (want_page != m_lib_page)
			{
				m_lib_page = want_page;
				m_lib_row = 0;
				m_lib_scroll.set(0.0f);
				m_swap = 0.0f;
				m_sounds.push_back(sound::tab);
			}

			if (pressed(button::cross))
			{
				toggle_library();
			}
			else if (pressed(button::triangle))
			{
				reset_library();
			}
			else if (pressed(button::circle) || pressed(button::square) || pressed(button::options))
			{
				close_libraries();
			}

			// The focused row stays in the list's window.
			const int list_count = static_cast<int>(m_lib_pages[m_lib_page].size());
			const int top = static_cast<int>(std::lround(m_lib_scroll.target));
			int want_top = top;

			if (m_lib_row < top)
			{
				want_top = m_lib_row;
			}
			else if (m_lib_row >= top + k_lib_rows)
			{
				want_top = m_lib_row - k_lib_rows + 1;
			}

			m_lib_scroll.target = static_cast<float>(std::clamp(want_top, 0, std::max(0, list_count - k_lib_rows)));
		}
		else if (m_mode == mode::rpcn)
		{
			if (m_rpcn_editing)
			{
				m_rpcn_key_x = (m_rpcn_key_x + n_right - n_left + k_rpcn_key_columns * 4) % k_rpcn_key_columns;
				m_rpcn_key_y = (m_rpcn_key_y + n_down - n_up + static_cast<int>(k_rpcn_keys.size()) * 4) % static_cast<int>(k_rpcn_keys.size());

				std::string scratch;
				std::string* value = rpcn_field();
				value = value ? value : &scratch;
				const size_t limit = rpcn_field_limit();

				if (pressed(button::cross) && value->size() < limit)
				{
					value->push_back(rpcn_key(m_rpcn_key_x, m_rpcn_key_y, m_rpcn_shift));
					m_sounds.push_back(sound::tick);
				}

				if (pressed(button::square) && !value->empty())
				{
					value->pop_back();
					m_sounds.push_back(sound::tick);
				}

				if (pressed(button::triangle))
				{
					m_rpcn_shift = !m_rpcn_shift;
					m_sounds.push_back(sound::tick);
				}

				// (2026-11-22) A USB keyboard: printable ASCII types (an account's fields take nothing else), Backspace deletes, Enter is
				// Options, Esc is Circle; the arrows do nothing.
				bool usb_accept = false, usb_back = false;

				for (const typed_key& k : m_typed)
				{
					if (usb_accept || usb_back)
					{
						break;
					}

					if (k.type == typed_key::kind::text && k.text.size() == 1 && k.text[0] >= 0x20 && k.text[0] < 0x7F && value->size() < limit)
					{
						value->push_back(k.text[0]);
						m_sounds.push_back(sound::tick);
					}
					else if (k.type == typed_key::kind::backspace && !value->empty())
					{
						value->pop_back();
						m_sounds.push_back(sound::tick);
					}
					else
					{
						usb_accept = k.type == typed_key::kind::enter;
						usb_back = k.type == typed_key::kind::escape;
					}
				}

				m_typed.clear();

				if (pressed(button::options) || usb_accept)
				{
					finish_rpcn_edit(true);
				}
				else if (pressed(button::circle) || usb_back)
				{
					finish_rpcn_edit(false);
				}
			}
			else if (m_rpcn_friends_open)
			{
				update_rpcn_friends(n_up, n_down); // PS5SX3 TB19.7
			}
			else
			{
				if (n_up && m_row > 0)
				{
					m_row--;
					m_sounds.push_back(sound::tick);
				}
				if (n_down && m_row + 1 < k_rpcn_rows)
				{
					m_row++;
					m_sounds.push_back(sound::tick);
				}

				if (pressed(button::cross))
				{
					if (m_row < k_rpcn_fields)
					{
						begin_rpcn_edit();
					}
					else if (m_row == k_rpcn_row_save)
					{
						emit_rpcn_action(ui_action::type::rpcn_save);
					}
					else if (m_row == k_rpcn_row_test)
					{
						m_rpcn_status = localize("Testing…");
						m_rpcn_status_success = false;
						emit_rpcn_action(ui_action::type::rpcn_test);
					}
					else if (m_row == k_rpcn_row_friends)
					{
						// TB19.7: the friends panel at the right; the list is signed in for (again) each time it opens.
						m_rpcn_friends_open = true;
						m_rpcn_friend_row = 0;
						m_rpcn_friend_top = 0;
						m_rpcn_confirm.clear();
						m_sounds.push_back(sound::open);
						ui_action a;
						a.kind = ui_action::type::rpcn_friends;
						m_actions.push_back(std::move(a));
					}
					else
					{
						close_rpcn();
					}
				}

				if (pressed(button::circle))
				{
					close_rpcn();
				}
			}
		}
		else if (m_mode == mode::friends)
		{
			update_friends_page(n_up, n_down, n_left, n_right); // PS5SX3 friends
		}
		else if (m_mode == mode::trophies)
		{
			const std::vector<trophy_set>* sets = trophy_sets();
			const int page = std::max(1, static_cast<int>(k_trophy_list_h / k_trophy_step) - 1);

			if (!m_trophy_order.empty())
			{
				if (n_up || n_down)
				{
					step_trophy(n_down - n_up);
				}

				if (pressed(button::l2))
				{
					step_trophy(-page);
				}

				if (pressed(button::r2))
				{
					step_trophy(+page);
				}

				if (pressed(button::triangle))
				{
					// The next order; the focus stays on its trophy, wherever that is now.
					const int keep = trophy_focused_id();
					m_trophy_sort = static_cast<trophy_sort>((static_cast<int>(m_trophy_sort) + 1) % static_cast<int>(trophy_sort::count));
					sort_trophies(keep);
					scroll_trophies(false);
					m_trophy_fade = 0.0f;
					m_sounds.push_back(sound::tick);
				}
			}

			// A game with several sets (rare): L1 and R1 go from one to the other.
			if (sets && sets->size() > 1)
			{
				const int next = std::clamp(m_trophy_set + (pressed(button::r1) ? 1 : 0) - (pressed(button::l1) ? 1 : 0), 0, static_cast<int>(sets->size()) - 1);

				if (next != m_trophy_set)
				{
					m_trophy_set = next;
					m_trophy_row = 0;
					sort_trophies(-1);
					m_trophy_scroll.set(0.0f);
					m_trophy_fade = 0.0f;
					m_sounds.push_back(sound::tab);
				}
			}

			if (pressed(button::circle) || pressed(button::options))
			{
				close_trophies();
			}
		}
		else if (m_mode == mode::folders)
		{
			// The Game folders page (TB8): Up and Down move (they repeat), L2 and R2 jump; Cross on "Add a folder…" opens the picker, Triangle takes
			// a folder the person added off the list, Circle goes back.
			const int count = static_cast<int>(m_game_folders.size()) + 1;
			const int move = (n_down - n_up) + (pressed(button::r2) ? k_folder_rows - 1 : 0) - (pressed(button::l2) ? k_folder_rows - 1 : 0);

			if (move)
			{
				const int next = std::clamp(m_folders_row + move, 0, count - 1);

				if (next != m_folders_row)
				{
					m_folders_row = next;
					m_sounds.push_back(sound::tick);
				}
			}

			if (pressed(button::cross))
			{
				if (m_folders_row == count - 1)
				{
					open_picker();
				}
			}
			else if (pressed(button::triangle))
			{
				remove_game_folder();
			}
			else if (pressed(button::square))
			{
				choose_disc_copy_folder(); // (PS5SX3 TB15)
			}
			else if (pressed(button::circle) || pressed(button::options))
			{
				close_folders();
			}

			scroll_list(m_folders_scroll, m_folders_row, static_cast<int>(m_game_folders.size()) + 1, k_folder_rows);
		}
		else if (m_mode == mode::picker)
		{
			// The folder picker (TB8): Up and Down move (they repeat), L2 and R2 jump; Cross opens a place or a folder, or uses the folder shown;
			// Circle goes up a folder (from a place to the places, from the places back to the page); Options goes back to the page at once.
			const int count = static_cast<int>(m_pick_rows.size());
			const int move = (n_down - n_up) + (pressed(button::r2) ? k_pick_rows - 1 : 0) - (pressed(button::l2) ? k_pick_rows - 1 : 0);

			if (move && count > 0)
			{
				const int next = std::clamp(m_pick_row + move, 0, count - 1);

				if (next != m_pick_row)
				{
					m_pick_row = next;
					m_sounds.push_back(sound::tick);
				}
			}

			if (pressed(button::cross) && m_pick_row >= 0 && m_pick_row < count)
			{
				const pick_row r = m_pick_rows[static_cast<size_t>(m_pick_row)];

				if (r.k == pick_row::kind::use)
				{
					picker_use();
				}
				else
				{
					picker_list(r.path, {}, 1.0f);
					m_sounds.push_back(sound::tick);
				}
			}
			else if (pressed(button::circle))
			{
				picker_back();
			}
			else if (pressed(button::options))
			{
				m_mode = mode::folders;
				m_pick_swap = 0.0f;
				m_pick_from = -1.0f;
				m_sounds.push_back(sound::back);
			}

			if (m_mode == mode::picker)
			{
				scroll_list(m_pick_scroll, m_pick_row, static_cast<int>(m_pick_rows.size()), k_pick_rows);
			}
		}
		else if (m_mode == mode::patches)
		{
			// A game's Patches page (TB8): the list is asked for once the page has shown "Reading…" (the patch files take a moment the first time);
			// Up and Down move (they repeat), L2 and R2 jump; Cross turns a patch on or off, Square puts the game's back to the recommended set;
			// Circle goes back.
			if (m_patch_wait > 0 && --m_patch_wait == 0)
			{
				load_patches();
			}

			const int count = static_cast<int>(m_patches.rows.size());
			const int move = (n_down - n_up) + (pressed(button::r2) ? k_patch_rows - 1 : 0) - (pressed(button::l2) ? k_patch_rows - 1 : 0);

			if (move && count > 0 && m_patch_wait == 0)
			{
				const int next = std::clamp(m_patch_row + move, 0, count - 1);

				if (next != m_patch_row)
				{
					m_patch_row = next;
					m_sounds.push_back(sound::tick);
				}
			}

			if (pressed(button::circle) || pressed(button::options))
			{
				close_patches();
			}
			else if (m_patch_wait == 0 && pressed(button::cross))
			{
				toggle_patch();
			}
			else if (m_patch_wait == 0 && pressed(button::square))
			{
				reset_patches();
			}

			scroll_list(m_patch_scroll, m_patch_row, count, k_patch_rows);
		}
		else if (m_mode == mode::padmap)
		{
			// TB21: the Button Mapping page: Up and Down move (they repeat), L2 and R2 jump; Left, Right and Cross change the focused row (Cross
			// and Right forward); Square puts the row back to its default, Triangle the whole page (a game's: back to every game's); Circle goes back.
			const int count = padmap_rows();
			const int move = (n_down - n_up) + (pressed(button::r2) ? k_pm_rows - 1 : 0) - (pressed(button::l2) ? k_pm_rows - 1 : 0);

			if (move)
			{
				const int next = std::clamp(m_pm_row + move, 0, count - 1);

				if (next != m_pm_row)
				{
					m_pm_row = next;
					m_sounds.push_back(sound::tick);
				}
			}

			if (pressed(button::circle) || pressed(button::options))
			{
				close_padmap();
			}
			else if (pressed(button::cross) || n_right > 0)
			{
				padmap_change(1);
			}
			else if (n_left > 0)
			{
				padmap_change(-1);
			}
			else if (pressed(button::square))
			{
				padmap_default_row();
			}
			else if (pressed(button::triangle))
			{
				padmap_reset();
			}

			scroll_list(m_pm_scroll, m_pm_row, count, k_pm_rows);
		}
		else if (m_mode == mode::uninstall)
		{
			// A game's Delete Game page (TB9): while the plan is worked out only Circle (back); then Up and Down move, Cross ticks the save data's
			// box or asks once more on "Delete Game", Circle goes back; on the question Cross deletes and Circle goes back to the page; nothing while
			// it deletes (it is not stopped half way); where it stopped, Circle (or Cross) closes the page.
			switch (m_un_step)
			{
			case un_step::planning:
				if (pressed(button::circle) || pressed(button::options))
				{
					close_uninstall();
				}

				break;
			case un_step::ready:
			{
				const std::vector<un_row> rows = un_rows();
				const int count = static_cast<int>(rows.size());
				const int move = n_down - n_up;

				if (move && count > 0)
				{
					const int next = std::clamp(m_un_row + move, 0, count - 1);

					if (next != m_un_row)
					{
						m_un_row = next;
						m_sounds.push_back(sound::tick);
					}
				}

				if (pressed(button::circle) || pressed(button::options))
				{
					close_uninstall();
				}
				else if (pressed(button::cross) && m_un_row >= 0 && m_un_row < count)
				{
					if (rows[static_cast<size_t>(m_un_row)].k == un_row::kind::saves)
					{
						m_un_saves = !m_un_saves;
						m_sounds.push_back(sound::tick);
					}
					else if (rows[static_cast<size_t>(m_un_row)].k == un_row::kind::action)
					{
						m_un_step = un_step::confirm;
						m_un_dialog.target = 1.0f;
						m_sounds.push_back(sound::open);
					}
				}

				break;
			}
			case un_step::confirm:
				if (pressed(button::cross))
				{
					m_un_step = un_step::deleting;
					m_un_entries = 0;
					m_un_bytes = 0;
					m_un_bar.set(0.0f);
					ui_action a;
					a.kind = ui_action::type::uninstall;
					a.game = un_game();
					a.key = m_un_key;
					a.with_saves = m_un_saves;
					m_actions.push_back(a);
					m_sounds.push_back(sound::select);
				}
				else if (pressed(button::circle))
				{
					m_un_step = un_step::ready;
					m_un_dialog.target = 0.0f;
					m_sounds.push_back(sound::back);
				}

				break;
			case un_step::deleting:
				break;
			case un_step::failed:
				if (pressed(button::circle) || pressed(button::cross) || pressed(button::options))
				{
					close_uninstall();
				}

				break;
			}
		}
		else
		{
			m_launch_time += dt;

			if (!m_launch_sent && m_launch.x > 0.96f && m_launch_time > 0.9f)
			{
				m_launch_sent = true;
				ui_action a;
				a.kind = ui_action::type::launch;
				a.game = selected_game();
				m_actions.push_back(a);
			}
		}

		// Movement.
		m_scroll.update(dt);
		m_sheet.update(dt);
		m_trophy_sheet.update(dt);
		m_trophy_scroll.update(dt);
		m_trophy_fade = std::min(1.0f, m_trophy_fade + dt * 4.0f);
		m_lib_scroll.update(dt);
		m_swap = std::min(1.0f, m_swap + dt * 6.0f);
		m_folders_page.update(dt);
		m_folders_scroll.update(dt);
		m_patch_sheet.update(dt);
		m_patch_scroll.update(dt);
		m_pm_scroll.update(dt);
		m_pm_sheet.update(dt);
		m_opt_scroll.update(dt);
		m_un_sheet.update(dt);
		m_un_dialog.update(dt);
		m_un_bar.update(dt);
		m_upd_card.update(dt);
		m_rst_card.update(dt);
		m_cc_card.update(dt);
		m_cc_bar.update(dt);
		m_vc_card.update(dt);
		m_gd_card.update(dt);
		m_rpcn_page.update(dt);
		m_fp_page.update(dt); // PS5SX3 friends
		m_pick_scroll.update(dt);
		m_pick_swap = std::min(1.0f, m_pick_swap + dt * 5.0f);
		m_install_fade.update(dt);
		m_install_bar.update(dt);
		m_launch.update(dt);
		m_bg_mix.update(dt);
		m_bg_blur.update(dt);
		m_bg_dim.update(dt);

		for (auto it = m_tile.begin(); it != m_tile.end();)
		{
			it->second.update(dt);

			if (it->first != m_sel && it->second.target == 0.0f && it->second.x < 0.002f)
			{
				it = m_tile.erase(it);
			}
			else
			{
				++it;
			}
		}

		m_hero_t = std::min(1.0f, m_hero_t + dt * 3.4f);
		m_sheen = std::min(2.2f, m_sheen + dt * 1.6f);

		// The XMB's movement: the category row, the column, each row's growth (the ones that shrank away are let go), the options column.
		m_cat_x.update(dt);
		m_xmb_scroll.update(dt);
		m_side.update(dt);
		m_side_scroll.update(dt);
		m_cat_fade = std::min(1.0f, m_cat_fade + dt * 5.0f);
		m_focus_time += dt;
		const int focus_row = m_xmb_row[static_cast<int>(m_cat)];

		for (auto it = m_xmb_grow.begin(); it != m_xmb_grow.end();)
		{
			it->second.update(dt);

			if (it->first != focus_row && it->second.target == 0.0f && it->second.x < 0.002f)
			{
				it = m_xmb_grow.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	void ui::update_background(float dt)
	{
		float blur = 0.0f, dim = 0.0f;

		if (m_install.active)
		{
			blur = 1.0f;
			dim = 0.4f;
		}
		else if (m_mode == mode::options || m_mode == mode::libraries || m_mode == mode::rpcn || m_mode == mode::trophies || m_mode == mode::folders ||
			m_mode == mode::picker || m_mode == mode::patches || m_mode == mode::uninstall || m_mode == mode::padmap || m_mode == mode::friends)
		{
			// The XMB's second-level pages: the background dimmed as the design's veil (55 %).
			blur = 1.0f;
			dim = 0.55f;
		}
		else if (m_mode == mode::launching)
		{
			blur = 0.0f;
			dim = 0.28f;
		}
		else if (m_tab == tab::settings)
		{
			blur = 0.92f;
			dim = 0.26f;
		}
		else if (m_view.empty())
		{
			blur = 0.9f;
			dim = 0.2f;
		}

		m_bg_blur.target = blur;
		m_bg_dim.target = dim;

		if (selected_game() >= 0)
		{
			m_last_game = selected_game();
		}

		const int game = m_last_game;
		const art_set& art = m_art.get(game);
		bg_layer want;
		want.game = game;
		want.blur = art.bg_blur;
		want.sharp = art.has_bg ? art.bg_sharp : nullptr;
		want.aspect = art.bg_aspect;

		if (m_bg_a.game == -1 && m_bg_b.game == -1)
		{
			m_bg_a = m_bg_b = want;
			m_bg_mix.set(1.0f);
		}
		else if (want.sharp != m_bg_b.sharp || want.blur != m_bg_b.blur)
		{
			if (m_bg_mix.x > 0.5f)
			{
				m_bg_a = m_bg_b;
			}

			m_bg_b = want;
			m_bg_mix.x = 0.0f;
			m_bg_mix.v = 0.0f;
			m_bg_mix.target = 1.0f;
		}
		else
		{
			// The same pictures: the accent and the aspect may still change.
			m_bg_b.aspect = want.aspect;
		}

		if (m_bg_mix.x > 0.998f && m_bg_a.game != m_bg_b.game)
		{
			m_bg_a = m_bg_b;
		}

		const float k = 1.0f - std::exp(-dt * 5.5f);
		m_accent = mix(m_accent, art.accent, k);
	}

	void ui::hint(painter& p, float& x, float y, const char* icon, const std::string& label, float a)
	{
		p.push_alpha(a);
		const float w = p.text_mid(face::icons, icon, x, y, 27.0f, color(1, 1, 1, 0.92f));
		x += w + 10.0f;
		x += p.text_mid(face::medium, label, x, y + 0.5f, 19.0f, k_text_mid) + 38.0f;
		p.pop_alpha();
	}

	// A shoulder button or a trigger: its name in a rounded key (PromptFont's are too fine to read at this size). Returns the key's width.
	float ui::draw_key(painter& p, float x, float y_mid, const char* label, float alpha)
	{
		const float px = 14.5f;
		const float w = p.measure(face::semibold, label, px, 0.3f) + 20.0f;
		const rect r{x, y_mid - 12.0f, w, 24.0f};
		p.outline(r, 8.0f, 1.6f, color(1, 1, 1, 0.82f * alpha));
		p.text_mid(face::semibold, label, r.cx(), y_mid + 0.5f, px, color(1, 1, 1, 0.94f * alpha), align::center, 0.3f);
		return w;
	}

	void ui::hint_pair(painter& p, float& x, float y, const char* key_a, const char* key_b, const std::string& label, float a)
	{
		p.push_alpha(a);
		x += draw_key(p, x, y, key_a, 1.0f) + 6.0f;
		x += draw_key(p, x, y, key_b, 1.0f) + 12.0f;
		x += p.text_mid(face::medium, label, x, y + 0.5f, 19.0f, k_text_mid) + 38.0f;
		p.pop_alpha();
	}

	void ui::draw_hints(painter& p, float a)
	{
		const float y = 1000.0f;
		float x = k_margin;

		if (m_upd_step != upd_step::none)
		{
			// TB10: the update card's buttons (none while the installer is started).
			if (m_upd_step == upd_step::ask)
			{
				hint(p, x, y, icon::circle, localize("Not now"), a);
				hint(p, x, y, icon::cross, localize("Install now"), a);
			}

			return;
		}

		if (m_rst_open)
		{
			// TB13: Restore recommended settings' card.
			hint(p, x, y, icon::circle, localize("Back"), a);
			hint(p, x, y, icon::cross, localize("Restore"), a);
			return;
		}

		if (m_cc_step != cc_step::none)
		{
			// TB15: Clear caches' card (no buttons while it clears).
			if (m_cc_step != cc_step::clearing)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
			}

			if (m_cc_step == cc_step::choose)
			{
				hint(p, x, y, icon::cross, localize("Clear"), a);
			}

			return;
		}

		if (m_vc_step != vc_step::none)
		{
			// TB15.3: Game version's card.
			hint(p, x, y, icon::circle, localize("Back"), a);

			if (m_vc_step == vc_step::choose && !m_vc_menu.rows.empty())
			{
				hint(p, x, y, icon::cross, localize("Select"), a);
			}

			return;
		}

		if (m_gd_step != gd_step::none)
		{
			// TB14: Game data location's card.
			hint(p, x, y, icon::circle, localize("Back"), a);
			const std::vector<gd_choice> choices = m_gd_step == gd_step::confirm ? gd_choices(m_gd_target) : std::vector<gd_choice>{};
			const gd_choice c = m_gd_choice >= 0 && m_gd_choice < static_cast<int>(choices.size()) ? choices[static_cast<size_t>(m_gd_choice)] : gd_choice::move;
			hint(p, x, y, icon::cross, localize(m_gd_step == gd_step::list || c == gd_choice::use_console ? "Select" : c == gd_choice::empty ? "Start empty" : "Move"), a);
			return;
		}

		if (m_mode == mode::rpcn)
		{
			if (m_rpcn_editing)
			{
				hint(p, x, y, icon::cross, localize("Type"), a);
				hint(p, x, y, icon::square, localize("Delete"), a);
				hint(p, x, y, icon::triangle, localize("Uppercase"), a);
				hint(p, x, y, icon::options, localize(m_rpcn_friends_open ? "Send request" : "Accept"), a);
			}
			else if (m_rpcn_friends_open)
			{
				// TB19.7: the friends panel: what Cross and Square do on the focused row, and Triangle's new look at the list.
				using kind = rpcn_friend_row::kind;
				const std::vector<rpcn_friend_row> rows = rpcn_friend_rows(m_rpcn_friends);
				const kind k = rows[static_cast<size_t>(std::clamp(m_rpcn_friend_row, 0, static_cast<int>(rows.size()) - 1))].type;
				const bool ready = m_rpcn_friends.state == rpcn_friends_view::phase::ready;
				hint(p, x, y, icon::circle, localize("Back"), a);

				if (ready && k == kind::add)
				{
					hint(p, x, y, icon::cross, localize("Add friend"), a);
				}
				else if (ready && k == kind::received)
				{
					hint(p, x, y, icon::cross, localize("Accept request"), a);
					hint(p, x, y, icon::square, localize("Reject request"), a);
				}
				else if (ready && k == kind::friend_entry)
				{
					hint(p, x, y, icon::square, localize("Remove friend"), a);
				}
				else if (ready && k == kind::sent)
				{
					hint(p, x, y, icon::square, localize("Take back request"), a);
				}

				hint(p, x, y, icon::triangle, localize("Refresh"), a);
			}
			else
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				hint(p, x, y, icon::cross, localize(m_row < k_rpcn_fields ? "Edit" : m_row == k_rpcn_row_friends ? "Open" : "Select"), a);
			}
			return;
		}

		if (m_mode == mode::friends)
		{
			// PS5SX3 friends: the keyboard's keys, or the page's.
			if (m_kb_open)
			{
				hint(p, x, y, icon::cross, localize("Type"), a);
				hint(p, x, y, icon::square, localize("Delete"), a);

				if (m_fp != fp_kind::add)
				{
					hint(p, x, y, icon::triangle, localize("Space"), a); // (the PS5's own keyboard's buttons, 2026-11-22)
				}

				hint(p, x, y, icon::l2, localize("Uppercase"), a);
				hint(p, x, y, icon::options, localize(m_fp == fp_kind::add ? "Send request" : m_fp == fp_kind::me ? "Accept" : "Send"), a);
				hint(p, x, y, icon::circle, localize("Back"), a);
			}
			else if (m_fp == fp_kind::chat)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);

				if (!m_chat_with.empty())
				{
					hint(p, x, y, icon::cross, localize("Reply"), a); // (2026-11-22: the keyboard; no quick replies)
				}
			}
			else if (m_fp == fp_kind::add)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				hint(p, x, y, icon::cross, localize("Add friend"), a);
			}
			else if (m_fp == fp_kind::shares)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				const std::vector<share_row> rows = share_rows();

				if (m_fp_row < static_cast<int>(rows.size()) && !m_rpcn_friends.shares_loading && share_row_acts(rows[static_cast<size_t>(m_fp_row)]))
				{
					const share_row::kind k = rows[static_cast<size_t>(m_fp_row)].k;
					hint(p, x, y, icon::cross, localize(k == share_row::kind::undo ? "Undo" : k == share_row::kind::share ? "Share" :
						k == share_row::kind::stop ? "Stop sharing" : "Use these settings"), a);
				}
			}
			else if (m_fp == fp_kind::feed)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);

				if (!m_rpcn_friends.feed.empty())
				{
					hint(p, x, y, icon::cross, localize("Profile"), a);
				}
			}
			else if (m_fp == fp_kind::met)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);

				// (Cross only where it does something: not on a friend, nor on someone asked already)
				const std::vector<met_player>& met = m_rpcn_friends.met;
				const std::string name = m_fp_row >= 0 && m_fp_row < static_cast<int>(met.size()) ? met[static_cast<size_t>(m_fp_row)].name : std::string();
				const bool sent = std::find(m_rpcn_friends.sent.begin(), m_rpcn_friends.sent.end(), name) != m_rpcn_friends.sent.end();

				if (!name.empty() && !find_friend(name) && !sent)
				{
					hint(p, x, y, icon::cross, localize("Add Friend"), a);
				}
			}
			else if (m_fp == fp_kind::invites)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				const std::vector<game_invite>& inv = m_rpcn_friends.invites;

				if (m_fp_row >= 0 && m_fp_row < static_cast<int>(inv.size()))
				{
					hint(p, x, y, icon::square, localize("Remove"), a);

					if (invite_game(inv[static_cast<size_t>(m_fp_row)]) >= 0)
					{
						hint(p, x, y, icon::cross, localize("Join"), a);
					}
				}
			}
			else if (m_fp == fp_kind::profile)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				hint(p, x, y, icon::cross, localize("Select"), a);
			}
			else if (m_fp == fp_kind::compare)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				hint_pair(p, x, y, "L1", "R1", localize("Game"), a);
			}
			else if (m_fp == fp_kind::me)
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				hint(p, x, y, icon::cross, localize(m_pic_open ? "Use it" : "Select"), a);

				if (m_pic_open)
				{
					hint(p, x, y, icon::triangle, localize("No picture"), a);
					hint_pair(p, x, y, "L1", "R1", localize("Pictures"), a);
				}
			}
			else
			{
				hint(p, x, y, icon::circle, localize("Back"), a);
				hint(p, x, y, icon::triangle, localize("Refresh"), a);

				if (m_fp == fp_kind::status)
				{
					if (m_status_row >= 0 && m_status_row < static_cast<int>(status_games().size()))
					{
						hint(p, x, y, icon::cross, localize("Go to game"), a);
					}

					hint(p, x, y, icon::square, localize("RPCN in the browser"), a); // (2026-11-22)
				}
			}

			return;
		}

		if (m_mode == mode::options)
		{
			hint(p, x, y, icon::circle, localize("Back"), a);
			// (PS5SX3 TB23: a page's row and the libraries' open; Triangle puts an option or the libraries back, not a page or the reset)
			const std::vector<option_row> rows = game_option_rows(m_opt_page);
			const option_row::kind k = m_row >= 0 && m_row < static_cast<int>(rows.size()) ? rows[static_cast<size_t>(m_row)].k : option_row::kind::reset;
			const bool opens = k == option_row::kind::libraries || k == option_row::kind::page;
			hint(p, x, y, icon::cross, localize(opens ? "Open" : k == option_row::kind::reset ? "Select" : "Next value"), a);

			if (k == option_row::kind::option || k == option_row::kind::libraries)
			{
				hint(p, x, y, icon::triangle, localize("Reset"), a);
			}

			return;
		}

		if (m_mode == mode::libraries)
		{
			hint(p, x, y, icon::circle, localize("Back"), a);
			hint(p, x, y, icon::cross, localize("Change"), a);
			hint(p, x, y, icon::triangle, localize("Reset"), a);
			hint_pair(p, x, y, "L1", "R1", localize("List"), a);
			hint_pair(p, x, y, "L2", "R2", localize("Jump"), a);
			return;
		}

		if (m_mode == mode::trophies)
		{
			const std::vector<trophy_set>* sets = trophy_sets();
			hint(p, x, y, icon::circle, localize("Back"), a);

			if (!m_trophy_order.empty())
			{
				hint(p, x, y, icon::triangle, localize("Sort"), a);
				hint_pair(p, x, y, "L2", "R2", localize("Page"), a);
			}

			if (sets && sets->size() > 1)
			{
				hint_pair(p, x, y, "L1", "R1", localize("Set"), a);
			}

			return;
		}

		if (m_mode == mode::folders)
		{
			// TB8: the Game folders page.
			const int count = static_cast<int>(m_game_folders.size());
			hint(p, x, y, icon::circle, localize("Back"), a);

			if (m_folders_row == count)
			{
				hint(p, x, y, icon::cross, localize("Select"), a);
			}
			else if (m_folders_row >= 0 && m_folders_row < count && m_game_folders[static_cast<size_t>(m_folders_row)].from == game_folder::source::added)
			{
				hint(p, x, y, icon::triangle, localize("Remove"), a);
			}

			// TB15: the disc copy folder
			if (m_folders_row >= 0 && m_folders_row < count && !m_game_folders[static_cast<size_t>(m_folders_row)].disc_copies &&
				m_game_folders[static_cast<size_t>(m_folders_row)].found && m_game_folders[static_cast<size_t>(m_folders_row)].copies_why.empty())
			{
				hint(p, x, y, icon::square, localize("Disc copies here"), a);
			}

			if (count + 1 > k_folder_rows)
			{
				hint_pair(p, x, y, "L2", "R2", localize("Jump"), a);
			}

			return;
		}

		if (m_mode == mode::padmap)
		{
			// TB21: the Button Mapping page.
			hint(p, x, y, icon::circle, localize("Back"), a);
			hint(p, x, y, icon::cross, localize("Change"), a);
			hint(p, x, y, icon::square, localize("Default"), a);
			hint(p, x, y, icon::triangle, localize("Reset"), a);
			return;
		}

		if (m_mode == mode::patches)
		{
			// TB8: a game's Patches page (the design's: Cross Turn on / off, Square Back to Recommended, Circle Back), and at the right of the line
			// what the list is from.
			hint(p, x, y, icon::circle, localize("Back"), a);

			if (!m_patches.rows.empty() && m_patch_wait == 0)
			{
				hint(p, x, y, icon::cross, localize("Turn on / off"), a);
				hint(p, x, y, icon::square, localize("Back to Recommended"), a);
			}

			if (static_cast<int>(m_patches.rows.size()) > k_patch_rows)
			{
				hint_pair(p, x, y, "L2", "R2", localize("Jump"), a);
			}

			p.push_alpha(a);
			p.text_mid(face::regular, p.fit(face::regular, localize("RPCS3's patches for this game and version · your choice is kept in config/patch_config.yml"), 18.0f,
				std::max(200.0f, p.width() - k_margin - x)), p.width() - k_margin, y + 0.5f, 18.0f, k_text_lo, align::right);
			p.pop_alpha();
			return;
		}

		if (m_mode == mode::uninstall)
		{
			// TB9: a game's Delete Game page: Back, and what Cross does on the focused row (the save data's box, "Delete Game"); on the second question
			// Delete Game and Back; nothing while it deletes.
			if (m_un_step == un_step::deleting)
			{
				return;
			}

			hint(p, x, y, icon::circle, localize("Back"), a);

			if (m_un_step == un_step::confirm)
			{
				hint(p, x, y, icon::cross, localize("Delete Game"), a);
			}
			else if (m_un_step == un_step::ready)
			{
				const std::vector<un_row> rows = un_rows();

				if (m_un_row >= 0 && m_un_row < static_cast<int>(rows.size()) && rows[static_cast<size_t>(m_un_row)].k != un_row::kind::part)
				{
					hint(p, x, y, icon::cross, localize(rows[static_cast<size_t>(m_un_row)].k == un_row::kind::saves ? "Change" : "Delete Game"), a);
				}
			}

			return;
		}

		if (m_mode == mode::picker)
		{
			// TB8: the folder picker.
			hint(p, x, y, icon::circle, localize("Back"), a);

			if (m_pick_row >= 0 && m_pick_row < static_cast<int>(m_pick_rows.size()))
			{
				hint(p, x, y, icon::cross, localize(m_pick_rows[static_cast<size_t>(m_pick_row)].k == pick_row::kind::use ? "Select" : "Open"), a);
			}

			if (static_cast<int>(m_pick_rows.size()) > k_pick_rows)
			{
				hint_pair(p, x, y, "L2", "R2", localize("Jump"), a);
			}

			return;
		}

		// The XMB (2026-10-17): the options column, then what Cross does on the focused item.
		if (m_side_open)
		{
			const std::vector<side_row> rows = side_rows();
			const bool choice = m_side_row >= 0 && m_side_row < static_cast<int>(rows.size()) && rows[static_cast<size_t>(m_side_row)].k == side_row::kind::choice;
			hint(p, x, y, icon::circle, localize("Back"), a);
			hint(p, x, y, icon::cross, localize(choice ? "Change" : "Select"), a);
			return;
		}

		if (m_folder)
		{
			hint(p, x, y, icon::circle, localize("Back"), a);
		}

		const xmb_item* it = xmb_focused();

		if (!it)
		{
			return;
		}

		switch (it->kind)
		{
		case xmb_kind::game:
		{
			hint(p, x, y, icon::cross, localize("Play"), a);
			hint(p, x, y, icon::triangle, localize("Options"), a);
			hint(p, x, y, icon::square, localize("Game Settings"), a);
			hint(p, x, y, icon::options, localize("Trophies"), a);
			hint_pair(p, x, y, "L2", "R2", localize("Jump"), a);

			// Where the game is among the column's games.
			char count[32];
			std::snprintf(count, sizeof(count), "%d / %d", m_sel + 1, static_cast<int>(m_view.size()));
			p.push_alpha(a);
			p.text_mid(face::medium, count, p.width() - k_margin, y + 0.5f, 19.0f, k_text_lo, align::right, 0.5f);
			p.pop_alpha();
			break;
		}
		case xmb_kind::folder_recent:
		case xmb_kind::folder_favorites:
		case xmb_kind::page:
		case xmb_kind::player:
		case xmb_kind::rpcn:
			hint(p, x, y, icon::cross, localize("Open"), a);
			break;
		case xmb_kind::quit:
		case xmb_kind::discord:
			hint(p, x, y, icon::cross, localize("Select"), a);
			break;
		// PS5SX3 friends
		case xmb_kind::friend_me:
			hint(p, x, y, icon::cross, localize("Your profile"), a);
			hint(p, x, y, icon::triangle, localize("Options"), a);
			break;
		case xmb_kind::friend_add:
		case xmb_kind::friend_messages:
		case xmb_kind::friend_met:
		case xmb_kind::friend_feed:
		case xmb_kind::friend_invites:
		case xmb_kind::net_status:
			hint(p, x, y, icon::cross, localize("Open"), a);
			break;
		case xmb_kind::friend_received:
			hint(p, x, y, icon::cross, localize("Accept request"), a);
			hint(p, x, y, icon::triangle, localize("Options"), a);
			break;
		case xmb_kind::friend_entry:
			hint(p, x, y, icon::cross, localize("Profile"), a);
			hint(p, x, y, icon::triangle, localize("Options"), a);
			break;
		case xmb_kind::friend_sent:
			hint(p, x, y, icon::triangle, localize("Options"), a);
			break;
		case xmb_kind::disc:
			if (m_disc.st == disc_view::state::choose)
			{
				// PS5SX3 TB15.2: the question, its two answers (TB15.3: the copy in its options column)
				hint(p, x, y, icon::cross, localize("Play from disc"), a);
				hint(p, x, y, icon::triangle, localize(disc_sheet_open() ? "Options" : "Copy to the console"), a);
				break;
			}

			if (m_disc.st == disc_view::state::ready)
			{
				hint(p, x, y, icon::cross, localize("Play"), a);
			}

			if (disc_sheet_open())
			{
				// PS5SX3 TB15.3: its options column (the game's settings, and play it from the drive or copy it)
				hint(p, x, y, icon::triangle, localize("Options"), a);
			}
			break;
		default:
			break;
		}
	}

	// TB26 (the owner: "add my socials on the top left like sx2 and sxp and remove the ads on the bottom"): the owner's handles, each after
	// its logo, small and see-through on the clock's line, on every shelf screen. The line of credits and the Discord link that ran along the
	// bottom edge is gone; Settings, About names everybody (ps5_launcher.cpp, set_about).
	void ui::draw_socials(painter& p, float a)
	{
		const float y = 72.0f; // the clock's (draw_clock)
		const float px = 19.0f;
		float x = k_margin;

		const auto handle = [&](const char* logo, const char* name)
		{
			const color ink(1, 1, 1, 0.55f), shadow(0, 0, 0, 0.45f);
			p.text_mid(face::icons, logo, x + 1.5f, y + 1.5f, px + 2.0f, shadow);
			x += p.text_mid(face::icons, logo, x, y, px + 2.0f, ink) + 10.0f;
			p.text_mid(face::medium, name, x + 1.5f, y + 2.0f, px, shadow, align::left, 0.2f);
			x += p.text_mid(face::medium, name, x, y + 0.5f, px, ink, align::left, 0.2f) + 28.0f;
		};

		p.push_alpha(a);
		handle(icon::discord, PS5SX3_SOCIAL_DISCORD);
		handle(icon::x_twitter, PS5SX3_SOCIAL_X);
		p.pop_alpha();
	}

	void ui::draw_top_bar(painter& p, float a)
	{
		p.push_alpha(a);
		const float W = p.width();
		const float y = 84.0f;

		const float wm = p.text_mid(face::display_bold, "RPCS3", k_margin, y, 30.0f, k_text_hi, align::left, 1.4f);
		const rect pill{k_margin + wm + 14.0f, y - 12.0f, 42.0f, 24.0f};
		p.fill(pill, 12.0f, color(1, 1, 1, 0.16f));
		p.text_mid(face::semibold, "PS5", pill.cx(), y + 0.5f, 13.0f, k_text_mid, align::center, 1.0f);

		float x = pill.right() + 92.0f;
		draw_key(p, x - 66.0f, y, "L1", 0.55f);

		for (int i = 0; i < static_cast<int>(tab::count); i++)
		{
			const std::string tab_name = localize(k_tab_names[i]);
			const float w = p.measure(face::semibold, tab_name, 24.0f);
			const bool active = i == static_cast<int>(m_tab);

			if (active)
			{
				m_tab_x.target = x;
				m_tab_w.target = w;

				if (m_tab_w.x == 0.0f)
				{
					m_tab_x.set(x);
					m_tab_w.set(w);
				}

				if (m_focus == focus::tabs && m_mode == mode::browse)
				{
					p.fill({x - 20.0f, y - 23.0f, w + 40.0f, 46.0f}, 23.0f, color(1, 1, 1, 0.14f));
				}
			}

			p.text_mid(face::semibold, tab_name, x, y, 24.0f, active ? k_text_hi : k_text_lo);
			x += w + 48.0f;
		}

		draw_key(p, x - 48.0f + 18.0f, y, "R1", 0.55f);

		m_tab_x.update(m_dt);
		m_tab_w.update(m_dt);
		p.fill({m_tab_x.x, y + 24.0f, std::max(4.0f, m_tab_w.x), 3.5f}, 2.0f, color(1, 1, 1, 0.95f));

		// The clock.
		const int64_t seconds = ((m_now + m_clock_offset) % 86400 + 86400) % 86400;
		char buffer[24];
		const int hour = static_cast<int>(seconds / 3600);
		const int minute = static_cast<int>(seconds / 60 % 60);

		if (m_clock_12h)
		{
			std::snprintf(buffer, sizeof(buffer), "%d:%02d %s", (hour + 11) % 12 + 1, minute, hour < 12 ? "AM" : "PM");
		}
		else
		{
			std::snprintf(buffer, sizeof(buffer), "%02d:%02d", hour, minute);
		}

		p.text_mid(face::medium, buffer, W - k_margin, y, 27.0f, k_text_hi, align::right, 0.6f);
		p.pop_alpha();
	}

	void ui::draw_button(painter& p, const rect& r, const char* icon_glyph, const std::string& label, bool primary, float a)
	{
		p.push_alpha(a);
		const float radius = r.h * 0.5f;

		if (primary)
		{
			p.shadow(r, radius, 26.0f, color(0, 0, 0, 0.35f), 0, 10.0f);
			p.fill(r, radius, color(0.97f, 0.975f, 1.0f, 1.0f));
		}
		else
		{
			p.fill(r, radius, color(1, 1, 1, 0.13f));
			p.outline(r, radius, 1.5f, color(1, 1, 1, 0.20f));
		}

		const color ink = primary ? k_ink : k_text_hi;
		float x = r.x + 26.0f;

		if (icon_glyph && *icon_glyph)
		{
			x += p.text_mid(face::icons, icon_glyph, x, r.cy(), 28.0f, primary ? color(k_ink.r, k_ink.g, k_ink.b, 0.9f) : k_text_hi) + 12.0f;
		}

		if (!label.empty())
		{
			p.text_mid(face::semibold, label, x, r.cy() + 0.5f, 23.0f, ink);
		}

		p.pop_alpha();
	}

	void ui::draw_hero_text(painter& p, int game, float alpha, float dx)
	{
		if (game < 0 || alpha <= 0.002f)
		{
			return;
		}

		const game_entry& g = (*m_games)[static_cast<size_t>(game)];
		p.push_alpha(alpha);

		const float x = k_margin + dx;
		const float max_w = 980.0f;

		float size = 82.0f;
		std::vector<std::string> lines = p.wrap(face::display_bold, g.title, size, max_w, 1);

		if (p.measure(face::display_bold, g.title, size) > max_w)
		{
			size = 66.0f;
			lines = p.wrap(face::display_bold, g.title, size, max_w, 2);
		}

		const float line_h = size * 1.06f;
		const float last_baseline = 458.0f;
		const float first_baseline = last_baseline - line_h * static_cast<float>(lines.size() - 1);

		for (size_t i = 0; i < lines.size(); i++)
		{
			p.text_shadowed(face::display_bold, lines[i], x, first_baseline + line_h * static_cast<float>(i), size, k_white, align::left, -size * 0.012f);
		}

		// The line above the name: the ID, the region, and where the game comes from.
		std::string over;

		for (const std::string& part : {g.title_id, localize(g.region), localize(g.kind)})
		{
			if (!part.empty())
			{
				over += (over.empty() ? "" : "   \xC2\xB7   ") + upper(part);
			}
		}

		p.text_mid(face::semibold, over, x, first_baseline - p.cap_height(face::display_bold, size) - 36.0f, 16.0f, k_text_mid, align::left, 2.2f);

		// Chips: what the game asks of the display, its version and its size.
		std::vector<std::string> chips;

		if (const std::string res = best_resolution(g.resolutions); !res.empty())
		{
			chips.push_back(res);
		}

		if (!g.update_version.empty() || !g.version.empty())
		{
			// (TB15.3: a disc game's installed update is the version it starts as)
			chips.push_back("v" + (g.update_version.empty() ? g.version : g.update_version));
		}

		if (g.version_pinned)
		{
			chips.push_back(localize("Version kept")); // TB15.3: Triangle > Game version keeps it there
		}

		if (const std::string size_text = format_size(g.size_bytes); !size_text.empty())
		{
			chips.push_back(size_text);
		}

		float cx = x;
		const float stats_y = chips.empty() ? 528.0f : 560.0f;

		for (const std::string& chip : chips)
		{
			const float w = p.measure(face::semibold, chip, 16.0f) + 28.0f;
			const rect r{cx, 494.0f, w, 32.0f};
			p.fill(r, 16.0f, color(1, 1, 1, 0.11f));
			p.outline(r, 16.0f, 1.0f, color(1, 1, 1, 0.16f));
			p.text_mid(face::semibold, chip, r.cx(), r.cy() + 0.5f, 16.0f, k_text_hi, align::center, 0.3f);
			cx += w + 10.0f;
		}

		// What the launcher knows about playing it.
		const std::string stats = game_line(g, "   ·   ");

		if (!g.problem.empty())
		{
			// A game that cannot be started says why, where the stats would be.
			const std::vector<std::string> reason = p.wrap(face::medium, problem_text(g.problem), 20.0f, max_w, 2);

			for (size_t i = 0; i < reason.size(); i++)
			{
				p.text_mid(face::medium, reason[i], x, stats_y + 28.0f * static_cast<float>(i), 20.0f, k_amber);
			}
		}
		else
		{
			p.text_mid(face::medium, stats, x, stats_y, 20.0f, k_text_mid);

			float extra_y = stats_y + 32.0f;

			if (const std::string friends = friends_play_line(g); !friends.empty())
			{
				p.text_mid(face::semibold, friends, x, extra_y, 20.0f, color(0.62f, 0.91f, 0.74f, 0.96f)); // (2026-11-22)
				extra_y += 30.0f;
			}

			if (const std::string online = online_tag(g); !online.empty())
			{
				p.text_mid(face::semibold, online, x, extra_y, 20.0f, color(0.45f, 0.72f, 1.0f, 1.0f)); // (2026-11-22) the network's online play
			}
		}

		p.pop_alpha();
	}

	void ui::draw_hero(painter& p, float a)
	{
		const float t = m_hero_t;
		const float in = ease_out_cubic(t);
		const float out = 1.0f - ease_out_cubic(std::min(1.0f, t * 1.7f));

		if (t < 1.0f && m_hero_from >= 0 && m_hero_from != m_hero_to)
		{
			draw_hero_text(p, m_hero_from, a * out, -static_cast<float>(m_hero_dir) * (1.0f - out) * 30.0f);
		}

		draw_hero_text(p, m_hero_to, a * (t < 1.0f ? in : 1.0f), static_cast<float>(m_hero_dir) * (1.0f - in) * 30.0f);

		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		const rect play{k_margin, 606.0f, 220.0f, 60.0f};
		const rect options{play.right() + 14.0f, play.y, 196.0f, 60.0f};
		const rect fav{options.right() + 14.0f, play.y, 60.0f, 60.0f};
		// A game that cannot start (its reason is in the line above) is not the white button that invites a press.
		const bool playable = g->problem.empty();
		draw_button(p, play, icon::cross, localize("Play"), playable, playable ? a : a * 0.6f);
		draw_button(p, options, icon::square, localize("Options"), false, a);

		const game_state* st = m_state.find(g->key);
		const bool is_fav = st && st->favorite;
		p.push_alpha(a);
		p.fill(fav, 30.0f, color(1, 1, 1, 0.13f));
		p.outline(fav, 30.0f, 1.5f, color(1, 1, 1, 0.20f));
		p.text_mid(face::semibold, is_fav ? k_heart : k_heart_outline, fav.cx(), fav.cy() + 1.0f, 28.0f, is_fav ? mix(m_accent, k_white, 0.25f) : k_text_hi, align::center);
		p.pop_alpha();

		// How far the game's trophies are, once RPCS3 has installed its set (the first time the game starts). It comes in with the
		// game's name.
		if (const auto it = m_trophy_summary.find(g->key); it != m_trophy_summary.end() && it->second.count > 0)
		{
			draw_trophy_pill(p, fav.right() + 14.0f, play.y, it->second, a * (t < 1.0f ? in : 1.0f));
		}
	}

	// The hero's trophy pill, beside the heart: a ring filled as far as the game is (with a cup in it), the percentage and the count.
	void ui::draw_trophy_pill(painter& p, float x, float y, const trophy_summary& s, float a)
	{
		const std::string percent = percent_text(s.percent);
		const std::string count = std::to_string(s.unlocked) + "/" + std::to_string(s.count);
		const float pw = p.measure(face::semibold, percent, 23.0f);
		const float cw = p.measure(face::medium, count, 19.0f);
		const rect r{x, y, 64.0f + pw + 12.0f + cw + 28.0f, 60.0f};
		const color ring = progress_color(s.percent, s.best);

		p.push_alpha(a);

		if (s.percent >= 100)
		{
			p.shadow(r, 30.0f, 26.0f, k_platinum.with_alpha(0.30f));
		}

		p.fill(r, 30.0f, color(1, 1, 1, 0.13f));
		p.outline(r, 30.0f, 1.5f, color(1, 1, 1, 0.20f));

		const float rx = r.x + 33.0f, ry = r.cy();
		p.arc(rx, ry, 16.0f, 3.5f, 0.0f, 2.0f * k_pi, color(1, 1, 1, 0.18f));

		if (s.unlocked > 0)
		{
			// At least a sliver for a game just begun (its first bronze can be under 1%).
			p.arc(rx, ry, 16.0f, 3.5f, -0.5f * k_pi, 2.0f * k_pi * std::max(0.03f, static_cast<float>(s.percent) / 100.0f), ring);
		}

		draw_cup(p, rx, ry + 0.5f, 15.0f, s.unlocked > 0 ? mix(ring, k_white, 0.35f) : k_text_mid);
		float tx = r.x + 64.0f;
		tx += p.text_mid(face::semibold, percent, tx, r.cy() + 0.5f, 23.0f, k_text_hi) + 12.0f;
		p.text_mid(face::medium, count, tx, r.cy() + 0.5f, 19.0f, k_text_mid);
		p.pop_alpha();
	}

	void ui::draw_tile(painter& p, int game, const rect& r, float selected, float alpha, float pulse)
	{
		const art_set& art = m_art.get(game);
		const game_entry& g = (*m_games)[static_cast<size_t>(game)];
		const float radius = lerp(15.0f, 20.0f, selected);
		p.push_alpha(alpha);

		p.shadow(r, radius, lerp(16.0f, 30.0f, selected), color(0, 0, 0, lerp(0.30f, 0.55f, selected)), 0.0f, lerp(8.0f, 18.0f, selected));

		if (selected > 0.01f)
		{
			rect glow = r;
			glow.x -= 8.0f;
			glow.y -= 8.0f;
			glow.w += 16.0f;
			glow.h += 16.0f;
			p.shadow(glow, radius + 8.0f, 54.0f, art.accent.with_alpha(0.42f * selected), 0.0f, 10.0f);
		}

		const float dim = lerp(0.58f, 1.0f, selected);
		const color tint(dim, dim, dim, 1.0f);

		if (art.placeholder)
		{
			p.picture(art.placeholder, r, radius, tint);
		}
		else
		{
			p.fill(r, radius, color(0.10f, 0.12f, 0.18f, 1.0f));
		}

		if (art.has_icon && art.icon)
		{
			const color sheen(1.0f, 1.0f, 1.0f, 0.42f * selected);
			p.picture(art.icon, r, radius, color(dim, dim, dim, ease_out_cubic(art.icon_fade)), sheen, selected > 0.5f ? m_sheen : -2.0f);
		}
		else
		{
			// No picture of its own: the name on the gradient.
			const float pad = 16.0f;
			const float size = lerp(19.0f, 27.0f, selected);
			const std::vector<std::string> lines = p.wrap(face::display_semibold, g.title, size, r.w - 2.0f * pad, 3);
			const float lh = size * 1.15f;
			float y = r.cy() - lh * static_cast<float>(lines.size() - 1) * 0.5f;

			for (const std::string& line : lines)
			{
				p.text_mid(face::display_semibold, line, r.cx(), y, size, color(1, 1, 1, 0.94f * dim), align::center);
				y += lh;
			}
		}

		if (selected > 0.01f)
		{
			p.outline(r, radius, 3.0f, color(1, 1, 1, (0.86f + 0.14f * pulse) * selected));
		}

		// A marker on the favourites.
		const game_state* st = m_state.find(g.key);

		if (st && st->favorite)
		{
			const rect badge{r.right() - 40.0f, r.y + 10.0f, 30.0f, 30.0f};
			p.fill(badge, 15.0f, color(0, 0, 0, 0.55f));
			p.text_mid(face::semibold, k_heart, badge.cx(), badge.cy() + 0.5f, 17.0f, mix(art.accent, k_white, 0.4f), align::center);
		}

		p.pop_alpha();
	}

	void ui::draw_rail(painter& p, float a)
	{
		const int n = static_cast<int>(m_view.size());

		if (!n)
		{
			return;
		}

		const float W = p.width();
		const float pulse = 0.5f + 0.5f * std::sin(m_time * 3.2f);

		// The tiles' left edges: an even step, plus how much wider the enlarged ones are than the rest.
		const auto width_of = [&](int i)
		{
			const auto it = m_tile.find(i);
			return lerp(k_tile_w, k_sel_w, it == m_tile.end() ? 0.0f : saturate(it->second.x));
		};

		const auto base_x = [&](int i)
		{
			float x = static_cast<float>(i) * (k_tile_w + k_tile_gap);

			for (const auto& [index, s] : m_tile)
			{
				if (index < i)
				{
					x += (k_sel_w - k_tile_w) * saturate(s.x);
				}
			}

			return x;
		};

		const float f = clampf(m_scroll.x, 0.0f, static_cast<float>(n - 1));
		const int f0 = static_cast<int>(std::floor(f));
		const float x_at = lerp(base_x(f0), base_x(std::min(n - 1, f0 + 1)), f - static_cast<float>(f0));

		struct entry
		{
			int index;
			rect r;
			float sel;
			float alpha;
		};

		std::vector<entry> visible;

		for (int i = std::max(0, f0 - 5); i < n; i++)
		{
			const float sel = m_tile.count(i) ? saturate(m_tile.at(i).x) : 0.0f;
			const float w = width_of(i);
			const float h = lerp(k_tile_h, k_sel_h, sel);
			const float x = k_margin + base_x(i) - x_at;

			if (x > W)
			{
				break;
			}

			const float alpha = saturate((x + w - (k_margin - 96.0f)) / 110.0f);

			if (alpha <= 0.0f)
			{
				continue;
			}

			visible.push_back({i, {x, k_rail_y - h * 0.5f, w, h}, sel, alpha * a});
		}

		std::stable_sort(visible.begin(), visible.end(), [](const entry& l, const entry& r) { return l.sel < r.sel; });

		for (const entry& e : visible)
		{
			draw_tile(p, m_view[static_cast<size_t>(e.index)], e.r, e.sel, e.alpha, pulse);
		}
	}

	// Game Settings, a page of the XMB (2026-10-17, AI-assisted; it was a sheet at the right): the game's options at the left, the focused
	// one's choices in the column at the right with its help (on "Recommended settings", what they do for this game under it). The firmware
	// libraries are a page of their own in the same place (draw_libraries).
	void ui::draw_options(painter& p, float open)
	{
		const int game = selected_game();
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		p.push_alpha(smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));
		const bool libs_page = m_mode == mode::libraries;
		std::string sub = g->title;

		if (!g->title_id.empty())
		{
			sub += "  ·  " + g->title_id;
		}

		// (PS5SX3 TB23: a page of Game Settings is called by its name, as the firmware libraries' page is)
		const auto& pages = game_option_pages();
		const bool on_page = !libs_page && m_opt_page >= 0 && m_opt_page < static_cast<int>(pages.size());
		draw_page_header(p, game, xi_gear, localize(libs_page ? "Firmware libraries" : on_page ? pages[static_cast<size_t>(m_opt_page)].name : "Game Settings"), sub, dx);

		// The page's content fades in after a change between the options and the firmware libraries (m_swap).
		p.push_alpha(smoothstep(0.0f, 1.0f, m_swap));

		if (libs_page)
		{
			draw_libraries(p, dx);
			p.pop_alpha();
			p.pop_alpha();
			return;
		}

		const auto& defs = game_option_defs();
		const game_state* st = m_state.find(g->key);
		const game_state none;
		const game_state& gs = st ? *st : none;
		// The rows (PS5SX3 TB23: the home's or a page's, game_option_rows; up to TB22 one list of every option, "Firmware libraries" and "Reset
		// to defaults"): options, a page's row (its icon, what is set on it, a chevron), "Firmware libraries" (it opens its page) and "Reset to
		// defaults"; 66 dp each while they fit above the hints. PS5SX3 TB16.4: more than k_opt_rows, and they are k_opt_row_h dp each in a
		// window that scrolls by whole rows (m_opt_scroll), with a scroll bar at its right; the hints stay where they are.
		const std::vector<option_row> rows = game_option_rows(on_page ? m_opt_page : -1);
		const int n_rows = static_cast<int>(rows.size());
		const option_row focus = m_row >= 0 && m_row < n_rows ? rows[static_cast<size_t>(m_row)] : option_row{option_row::kind::reset, 0};
		const bool scrolls = n_rows > k_opt_rows;
		const float row_h = scrolls ? k_opt_row_h : std::min(66.0f, k_opt_list_h / static_cast<float>(std::max(1, n_rows)));
		const float scroll = scrolls ? m_opt_scroll.x : 0.0f;
		const rect list{k_page_x + dx, k_page_top, 1040.0f, scrolls ? k_opt_list_h : row_h * static_cast<float>(n_rows)};
		const color value_color(1, 1, 1, 0.85f);
		p.push_clip({0.0f, list.y - 2.0f, list.right() + 12.0f, list.h + 4.0f});

		// (only the rows in the window, whole or in part: none is drawn under the clip only)
		for (int i = std::max(0, static_cast<int>(std::floor(scroll + 0.02f))); i < n_rows && static_cast<float>(i) < scroll + static_cast<float>(k_opt_rows) - 0.02f; i++)
		{
			const option_row& r = rows[static_cast<size_t>(i)];
			const rect row{list.x, list.y + (static_cast<float>(i) - scroll) * row_h, list.w, row_h};
			const bool focused = i == m_row;
			const face label_face = focused ? face::display_bold : face::semibold;
			const float lx = row.x + 28.0f;
			const float vx = row.right() - 28.0f;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			// TB23: a hairline between the home's parts (its options, the pages, the reset); none next to the focus bar's own lines.
			if (i > 0 && r.k != rows[static_cast<size_t>(i) - 1].k && r.k != option_row::kind::libraries && !focused && i - 1 != m_row)
			{
				p.fill({lx, row.y, row.w - 56.0f, 1.0f}, 0.0f, color(1, 1, 1, 0.12f));
			}

			if (r.k == option_row::kind::reset)
			{
				const bool any = st && !st->options.empty();
				p.text_mid(label_face, localize("Reset to defaults"), lx, row.cy(), 24.0f, any ? k_text_hi : k_text_lo);
				continue;
			}

			if (r.k == option_row::kind::page)
			{
				// TB23: a page's row of the home: its icon, its name, what is set on it at the right (as PS5SX2's page rows), a chevron.
				const option_page& pg = pages[r.index];
				draw_icon_file(p, pg.icon, lx + 15.0f, row.cy(), 38.0f, focused ? k_text_hi : color(1, 1, 1, 0.78f));
				const float tx = lx + 48.0f;
				const std::string label = localize(pg.name);
				p.text_mid(label_face, label, tx, row.cy(), 24.0f, k_text_hi);
				p.text_mid(face::semibold, k_right, vx, row.cy() - 1.0f, 28.0f, focused ? k_text_hi : k_text_lo, align::right);

				if (const std::string summary = option_page_summary(r.index); !summary.empty())
				{
					const float room = std::max(40.0f, vx - 26.0f - (tx + p.measure(label_face, label, 24.0f)) - 48.0f);
					p.text_mid(face::medium, p.fit(face::medium, summary, 21.0f, room), vx - 26.0f, row.cy(), 21.0f, value_color, align::right);
				}

				continue;
			}

			const std::string label = localize(r.k == option_row::kind::libraries ? "Firmware libraries" : defs[r.index].label);
			p.text_mid(label_face, label, lx, row.cy(), 24.0f, k_text_hi);
			// The value at the right; shortened rather than drawn over the label when a translation is long.
			const float room = std::max(40.0f, vx - (lx + p.measure(label_face, label, 24.0f)) - 48.0f);

			if (r.k == option_row::kind::libraries)
			{
				color vc = value_color;
				const std::string value = p.fit(face::medium, libs_row_value(vc), 21.0f, std::max(40.0f, room - 26.0f));
				p.text_mid(face::semibold, k_right, vx, row.cy() - 1.0f, 28.0f, focused ? k_text_hi : k_text_lo, align::right);
				p.text_mid(face::medium, value, vx - 26.0f, row.cy(), 21.0f, vc, align::right);
				continue;
			}

			const option_def& def = defs[r.index];
			const size_t choice = shown_choice(def, gs);
			const std::string value = p.fit(face::medium, localize(def.choices[choice].label), 21.0f, room);
			const float vw = p.measure(face::medium, value, 21.0f);
			p.text_mid(face::medium, value, vx, row.cy(), 21.0f, value_color, align::right);

			// Changed by the person (not the game's default): a dot before the value.
			if (option_chosen(def, gs))
			{
				p.fill({vx - vw - 16.0f - 9.0f, row.cy() - 4.5f, 9.0f, 9.0f}, 4.5f, k_text_hi);
			}
		}

		p.pop_clip();

		if (scrolls)
		{
			const rect track{list.right() + 18.0f, list.y + 4.0f, 4.0f, list.h - 8.0f};
			const float thumb_h = std::max(24.0f, track.h * static_cast<float>(k_opt_rows) / static_cast<float>(n_rows));
			const float thumb_y = track.y + (track.h - thumb_h) * saturate(scroll / std::max(1.0f, static_cast<float>(n_rows - k_opt_rows)));
			p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
		}

		// The column at the right: what the focused row is, its choices with the chosen one lit, and its help.
		draw_page_shade(p, dx);
		const float W = m_width;
		const float cx = W - k_side_w + 48.0f + dx;
		const float cw = k_side_w - 48.0f - 56.0f;
		float y = k_page_top;
		std::string head, help;
		color help_color = k_text_mid;

		if (focus.k == option_row::kind::option)
		{
			const option_def& def = defs[focus.index];
			head = localize(def.label);
			help = localize(def.help);
		}
		else if (focus.k == option_row::kind::page)
		{
			// TB23: a page's row: what is on the page (below), then what the page is for.
			head = localize(pages[focus.index].name);
			help = localize(pages[focus.index].tagline);
		}
		else if (focus.k == option_row::kind::libraries)
		{
			const std::string reason = libs_reason();
			head = localize("Firmware libraries");
			help = localize(reason.empty() ? std::string(k_libs_row_help) : reason);
			help_color = reason.empty() ? k_text_mid : k_amber;
		}
		else
		{
			head = localize("Reset to defaults");
			help = localize("Puts every option of this game back to how RPCS3 runs it unless told otherwise.");
		}

		p.text_mid(face::medium, p.fit(face::medium, head, 20.0f, cw), cx, y + 29.0f, 20.0f, k_text_lo);
		y += 58.0f;

		if (focus.k == option_row::kind::page)
		{
			// TB23: the page's rows with their values as the page shows them (a dot before what the person chose), a line each.
			for (const option_row& r : game_option_rows(static_cast<int>(focus.index)))
			{
				std::string label, value;
				color vc = k_text_mid;
				bool chosen = false;

				if (r.k == option_row::kind::libraries)
				{
					label = localize("Firmware libraries");
					value = libs_row_value(vc);
					chosen = !library_choices_of_game().empty();
				}
				else if (r.k == option_row::kind::option)
				{
					const option_def& def = defs[r.index];
					label = localize(def.label);
					value = localize(def.choices[shown_choice(def, gs)].label);
					chosen = option_chosen(def, gs);
					vc = chosen ? k_text_hi : k_text_mid;
				}
				else
				{
					continue;
				}

				const std::string shown = p.fit(face::medium, value, 19.0f, cw * 0.42f);
				const float vw = p.measure(face::medium, shown, 19.0f);
				p.text_mid(face::medium, p.fit(face::medium, label, 19.0f, std::max(40.0f, cw - vw - (chosen ? 44.0f : 24.0f))), cx, y + 21.0f, 19.0f,
					color(1, 1, 1, 0.84f));
				p.text_mid(face::medium, shown, cx + cw, y + 21.0f, 19.0f, vc, align::right);

				if (chosen)
				{
					p.fill({cx + cw - vw - 12.0f - 8.0f, y + 21.0f - 4.0f, 8.0f, 8.0f}, 4.0f, k_text_hi);
				}

				y += 42.0f;
			}
		}
		else if (focus.k == option_row::kind::option)
		{
			const option_def& def = defs[focus.index];
			const size_t chosen = shown_choice(def, gs);

			for (size_t c = 0; c < def.choices.size(); c++)
			{
				const rect bar{W - k_side_w + dx, y, k_side_w, 58.0f};
				const bool on = c == chosen;

				if (on)
				{
					p.fill(bar, 0.0f, color(1, 1, 1, 0.13f));
					p.fill({bar.x, bar.y, bar.w, 1.0f}, 0.0f, color(1, 1, 1, 0.35f));
					p.fill({bar.x, bar.bottom() - 1.0f, bar.w, 1.0f}, 0.0f, color(1, 1, 1, 0.35f));
				}

				p.arc(cx + 11.0f, bar.cy(), 10.0f, 2.0f, 0.0f, 6.2831853f, color(0.957f, 0.965f, 0.98f, 0.85f));

				if (on)
				{
					p.fill({cx + 6.0f, bar.cy() - 5.0f, 10.0f, 10.0f}, 5.0f, k_white);
				}

				p.text_mid(on ? face::semibold : face::medium, p.fit(face::medium, localize(def.choices[c].label), 24.0f, cw - 40.0f), cx + 40.0f, bar.cy(), 24.0f,
					on ? k_text_hi : color(1, 1, 1, 0.84f));
				y += 58.0f;
			}
		}
		else if (focus.k == option_row::kind::libraries)
		{
			// What the row says: how many libraries are changed, or why the page cannot open.
			color vc = k_text_hi;
			const std::string value = libs_row_value(vc);
			p.text_mid(face::semibold, p.fit(face::semibold, value, 24.0f, cw), cx, y + 29.0f, 24.0f, vc);
			y += 58.0f;
		}

		y += 18.0f;

		for (const std::string& line : p.wrap(face::regular, help, 19.0f, cw, 10))
		{
			p.text_mid(face::regular, line, cx, y + 14.0f, 19.0f, help_color);
			y += 29.0f;
		}

		// On "Recommended settings": what they do for this game (shelf_defaults.cpp's line, in the menu's language).
		if (focus.k == option_row::kind::option && defs[focus.index].id == defaults_option_id && m_have_defaults)
		{
			y += 16.0f;
			const color line_color = m_defaults_info.off == defaults_off::none ? color(0.62f, 0.91f, 0.74f, 0.95f) : k_text_lo;

			for (const std::string& line : p.wrap(face::medium, defaults_line(m_defaults_info, language()), 18.0f, cw, 5))
			{
				p.text_mid(face::medium, line, cx, y + 13.0f, 18.0f, line_color);
				y += 27.0f;
			}
		}

		// PS5SX3 TB9: a game with a configuration file of its own: what is chosen here goes over that file when the game boots. On every row, since
		// each row's Game default is then what that file says.
		if (const std::string note = own_config_note(); !note.empty())
		{
			y += 16.0f;

			for (const std::string& line : p.wrap(face::medium, localize(note), 18.0f, cw, 4))
			{
				p.text_mid(face::medium, line, cx, y + 13.0f, 18.0f, k_text_mid);
				y += 27.0f;
			}
		}

		p.pop_alpha();
		p.pop_alpha();
	}

	// The firmware libraries of the game's firmware (2026-10-17: a page of the XMB, as the design has it), in two lists between L1 and R1: the
	// ones RPCS3 runs as its built-in version unless told otherwise (where a change loads the firmware's code) and the ones it loads from the
	// firmware (where a change forces the built-in version). What the page is for above the list, the focused library's help under it.
	void ui::draw_libraries(painter& p, float dx)
	{
		const library_choices choices = library_choices_of_game();
		const float x0 = k_page_x + dx;
		const float list_w = std::min(1300.0f, m_width - 2.0f * k_page_x);

		// How many libraries the person changed (the options' row says the same), at the top right.
		{
			color vc = k_text_hi;
			const std::string value = libs_row_value(vc);
			const float w = p.measure(face::semibold, value, 20.0f) + 36.0f;
			const rect pill{m_width - 110.0f - w + dx, 146.0f, w, 36.0f};
			p.fill(pill, 18.0f, color(1, 1, 1, 0.14f));
			p.text_mid(face::semibold, value, pill.cx(), pill.cy() + 0.5f, 20.0f, vc, align::center);
		}

		// The two lists, as tabs between the shoulder buttons that change them.
		const float ty = 260.0f;
		float tx = x0;
		tx += draw_key(p, tx, ty, "L1", m_lib_page > 0 ? 1.0f : 0.35f) + 12.0f;

		for (int page = 0; page < 2; page++)
		{
			const bool active = page == m_lib_page;
			const face f = active ? face::display_bold : face::medium;
			const std::string label = localize(page == 0 ? "Built-in by default" : "Firmware by default") + "  " + std::to_string(m_lib_pages[page].size());
			const float w = p.measure(f, label, 21.0f) + 44.0f;
			const rect r{tx, ty - 24.0f, w, 48.0f};

			if (active)
			{
				p.fill(r, 24.0f, color(1, 1, 1, 0.20f));
				p.outline(r, 24.0f, 1.0f, color(1, 1, 1, 0.45f));
			}

			p.text_mid(f, label, r.cx(), ty + 0.5f, 21.0f, active ? k_text_hi : k_text_mid, align::center);
			tx += w + 12.0f;
		}

		draw_key(p, tx, ty, "R1", m_lib_page < 1 ? 1.0f : 0.35f);

		// What the page is for.
		float y = 317.0f;

		for (const std::string& line : p.wrap(face::regular, localize(k_libs_row_help), 19.0f, list_w, 2))
		{
			p.text_mid(face::regular, line, x0, y, 19.0f, color(1, 1, 1, 0.80f));
			y += 28.0f;
		}

		// The list, scrolling by rows.
		const std::vector<firmware_library>& libs = m_lib_pages[m_lib_page];
		const rect list{x0, 384.0f, list_w, k_lib_row_h * static_cast<float>(k_lib_rows)};
		const firmware_library* focused_lib = m_lib_row >= 0 && m_lib_row < static_cast<int>(libs.size()) ? &libs[static_cast<size_t>(m_lib_row)] : nullptr;

		if (libs.empty())
		{
			p.text_mid(face::medium, localize("No libraries here"), list.x + 28.0f, list.y + 29.0f, 22.0f, k_text_lo);
		}

		p.push_clip(list);

		for (int i = std::max(0, static_cast<int>(std::floor(m_lib_scroll.x)) - 1); i < static_cast<int>(libs.size()) && i <= m_lib_scroll.x + k_lib_rows + 1; i++)
		{
			const firmware_library& lib = libs[static_cast<size_t>(i)];
			const rect row{list.x, list.y + (static_cast<float>(i) - m_lib_scroll.x) * k_lib_row_h, list.w, k_lib_row_h};
			const bool focused = i == m_lib_row;
			const library_state state = library_state_of(lib, choices, m_lib_info.inherited, m_lib_info.recommended);
			const bool changed = state.source == library_source::chosen || state.lle != !lib.hle_default; // the person's choice, or not RPCS3's default

			if (focused)
			{
				draw_page_focus(p, row);
			}

			// The state at the right; before it a tag: "changed", or where it comes from when the global configuration or the recommended
			// settings, not the person, made it so.
			const float vx = row.right() - 28.0f;
			p.text_mid(face::semibold, localize(state.lle ? "Firmware (LLE)" : "Built-in (HLE)"), vx, row.cy(), 20.0f, changed ? k_text_hi : k_text_mid, align::right);
			float name_right = vx - 236.0f;
			std::string tag;

			if (state.source == library_source::inherited || state.source == library_source::recommended)
			{
				tag = localize(state.source == library_source::recommended ? "recommended" : "from config");
			}
			else if (changed)
			{
				tag = localize("changed");
			}

			if (!tag.empty())
			{
				const float tw = p.measure(face::semibold, tag, 15.0f) + 20.0f;
				const rect pill{name_right - tw, row.cy() - 13.0f, tw, 26.0f};
				p.fill(pill, 10.0f, color(1, 1, 1, 0.18f));
				p.text_mid(face::semibold, tag, pill.cx(), pill.cy() + 0.5f, 15.0f, k_text_hi, align::center);
				name_right = pill.x - 16.0f;
			}

			// The library's name as the firmware has it: never translated.
			const face f = focused ? face::display_bold : face::semibold;
			p.text_mid(f, p.fit(f, lib.name, 22.0f, std::max(60.0f, name_right - (row.x + 28.0f))), row.x + 28.0f, row.cy(), 22.0f, k_text_hi);
		}

		p.pop_clip();

		// A scroll bar when the list is longer than the window.
		if (static_cast<int>(libs.size()) > k_lib_rows)
		{
			const rect track{list.right() + 18.0f, list.y + 4.0f, 4.0f, list.h - 8.0f};
			const float total = static_cast<float>(libs.size());
			const float thumb_h = std::max(24.0f, track.h * static_cast<float>(k_lib_rows) / total);
			const float thumb_y = track.y + (track.h - thumb_h) * saturate(m_lib_scroll.x / std::max(1.0f, total - static_cast<float>(k_lib_rows)));
			p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
		}

		// What the focused library is, and what changing it does.
		std::string help;
		color help_color = k_text_mid;

		if (m_lib_page == 1)
		{
			help = "Runs RPCS3's built-in version instead of the firmware's. Only for a game that fails with the firmware's: a library RPCS3 cannot replace stops the game.";
			help_color = k_amber;
		}
		else
		{
			help = library_help(focused_lib);
		}

		y = list.bottom() + 28.0f;

		for (const std::string& line : p.wrap(face::regular, localize(help), 18.0f, list_w, 2))
		{
			p.text_mid(face::regular, line, x0, y, 18.0f, help_color);
			y += 27.0f;
		}
	}

	// The help of a library of the first list (built-in by default): libvdec has its own words.
	std::string ui::library_help(const firmware_library* lib) const
	{
		if (lib && lib->name == "libvdec.sprx")
		{
			return k_libs_vdec_help;
		}

		return "Loads the firmware's own copy of this library instead of RPCS3's built-in one. Some games need it, others run worse. The first start with it can take several minutes.";
	}

	// The RPCN account, a page of the XMB (2026-10-17, AI-assisted; the design's RPCN Account board): the fields and the actions at the left,
	// the connection's status under them, and while a field is typed in, the keyboard at the right. PS5SX3 TB19.7: the DNS server among the
	// fields, and the Friends row, whose panel takes the keyboard's place at the right (the keyboard comes over it for Add friend).
	void ui::draw_rpcn(painter& p, float a)
	{
		// TB8: it slides in from the right and fades in, as the other pages do (and out again: its focused row then as it was).
		const float open = saturate(m_rpcn_page.x);
		const float dx = (1.0f - ease_out_cubic(open)) * 40.0f;
		const float x0 = k_page_x + dx;
		const int focus_row = m_mode == mode::rpcn ? m_row : m_rpcn_shown_row;
		p.push_alpha(a * smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));
		draw_page_header(p, -1, xi_globe, localize("RPCN account"), localize(setting_row_of("rpcn")->help), dx);

		const char* labels[k_rpcn_rows] = {"Server", "Username", "Password", "Token", "DNS server", "Secondary DNS", "Save account", "Test account", "Friends",
			"Back"};
		// (TB19.7: 64 before the DNS server and Friends rows, then 60 for nine; TB23: 54 for ten with the secondary DNS, as high as the nine
		// were, so the status still fits above the hints)
		const float row_h = 54.0f;
		const float row_w = 780.0f;

		const auto masked = [](const std::string& value)
		{
			return value.empty() ? std::string{} : std::string(std::min<size_t>(16, value.size()), '*');
		};

		for (int i = 0; i < k_rpcn_rows; i++)
		{
			const rect row{x0, k_page_top + static_cast<float>(i) * row_h, row_w, row_h};
			const bool focused = i == focus_row;
			const face label_face = focused ? face::display_bold : face::semibold;

			if (focused)
			{
				// (TB19.7: dimmer while the focus is in the friends panel this row opened)
				p.push_alpha(m_rpcn_friends_open ? 0.5f : 1.0f);
				draw_page_focus(p, row);
				p.pop_alpha();
			}

			p.text_mid(label_face, localize(labels[i]), row.x + 28.0f, row.cy(), 24.0f, k_text_hi);
			float vx = row.right() - 28.0f;

			if (i < k_rpcn_fields)
			{
				// The field being typed in has the caret at its end.
				if (m_rpcn_editing && focused && !m_rpcn_friends_open)
				{
					p.fill({vx - 2.0f, row.cy() - 13.0f, 2.0f, 26.0f}, 0.0f, k_text_hi.with_alpha(0.5f + 0.5f * std::cos(m_time * 6.0f)));
					vx -= 12.0f;
				}

				std::string value;
				if (i == 0) value = m_rpcn_host;
				if (i == 1) value = m_rpcn_npid;
				if (i == 2) value = m_rpcn_password_changed ? masked(m_rpcn_password) : localize(m_rpcn_has_password ? "Saved" : "Not set");
				if (i == 3) value = masked(m_rpcn_token);
				if (i == k_rpcn_row_dns) value = m_rpcn_dns;
				if (i == k_rpcn_row_dns2) value = m_rpcn_dns2; // (TB23: none shows the dash)
				if (value.empty()) value = "—";
				p.text_mid(face::medium, p.fit(face::medium, value, 21.0f, 420.0f), vx, row.cy(), 21.0f, color(1, 1, 1, 0.85f), align::right);
			}
			else if (i == k_rpcn_row_friends)
			{
				// TB19.7: it opens a panel: the chevron, and how many requests wait once the list was read.
				p.text_mid(face::medium, k_right, vx, row.cy(), 26.0f, color(1, 1, 1, 0.70f), align::right);

				if (m_rpcn_friends.state == rpcn_friends_view::phase::ready && !m_rpcn_friends.received.empty())
				{
					p.text_mid(face::semibold, std::to_string(m_rpcn_friends.received.size()), vx - 30.0f, row.cy(), 21.0f, k_amber, align::right);
				}
			}
		}

		// The connection's status under the rows.
		float sy = k_page_top + static_cast<float>(k_rpcn_rows) * row_h + 36.0f;
		p.text_mid(face::medium, localize("Connection status"), x0 + 28.0f, sy, 20.0f, color(1, 1, 1, 0.65f));
		sy += 34.0f;
		const std::string status_text = m_rpcn_status.empty() ? localize("Not tested") : m_rpcn_status;
		const color status_color = m_rpcn_status.empty() ? k_text_hi : m_rpcn_status_success ? color(0.62f, 0.91f, 0.74f, 0.96f) : k_amber;

		for (const std::string& line : p.wrap(face::semibold, status_text, 21.0f, row_w - 56.0f, 3))
		{
			p.text_mid(face::semibold, line, x0 + 28.0f, sy, 21.0f, status_color);
			sy += 30.0f;
		}

		if (m_rpcn_editing && m_mode == mode::rpcn)
		{
			// The keyboard: the field's name, the keys (the chosen one lit), and what the face buttons do.
			const float kw = 48.0f;
			const float gap = 6.0f;
			const float row_gap = 8.0f;
			const rect panel{1060.0f + dx, k_page_top, 700.0f, 28.0f + 34.0f + 5.0f * kw + 4.0f * row_gap + 20.0f + 48.0f + 28.0f};
			p.shadow(panel, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
			p.fill(panel, 18.0f, color(0.078f, 0.086f, 0.106f, 0.88f));
			p.outline(panel, 18.0f, 1.0f, color(1, 1, 1, 0.14f));
			p.text_mid(face::medium, localize(m_rpcn_friends_open ? "Friend's RPCN ID" : labels[m_row]), panel.x + 28.0f, panel.y + 28.0f + 11.0f, 18.0f,
				color(1, 1, 1, 0.70f));

			if (m_rpcn_friends_open)
			{
				// TB19.7: the RPCN ID being typed has no row of its own: it is on the keyboard's first line, the caret at its end.
				const float cx = panel.right() - 28.0f;
				const float cy = panel.y + 28.0f + 11.0f;
				p.fill({cx - 2.0f, cy - 13.0f, 2.0f, 26.0f}, 0.0f, k_text_hi.with_alpha(0.5f + 0.5f * std::cos(m_time * 6.0f)));
				p.text_mid(face::semibold, m_rpcn_friend_id, cx - 12.0f, cy, 21.0f, k_text_hi, align::right);
			}

			const float kx0 = panel.x + 28.0f;
			const float ky0 = panel.y + 28.0f + 34.0f;

			for (int ky = 0; ky < static_cast<int>(k_rpcn_keys.size()); ky++)
			{
				for (int kx = 0; kx < k_rpcn_key_columns; kx++)
				{
					const bool selected = kx == m_rpcn_key_x && ky == m_rpcn_key_y;
					const rect key{kx0 + static_cast<float>(kx) * (kw + gap), ky0 + static_cast<float>(ky) * (kw + row_gap), kw, kw};

					if (selected)
					{
						p.shadow(key, 10.0f, 16.0f, color(1, 1, 1, 0.30f));
					}

					p.fill(key, 10.0f, selected ? color(0.957f, 0.965f, 0.98f, 0.96f) : color(1, 1, 1, 0.10f));
					const char ch[2] = {rpcn_key(kx, ky, m_rpcn_shift), 0};
					const color ink = selected ? k_ink : k_text_hi;

					if (ch[0] == ' ')
					{
						// The space's sign, a flat bracket open at the top (the fonts have none).
						p.fill({key.cx() - 10.0f, key.cy(), 2.0f, 8.0f}, 0.0f, ink);
						p.fill({key.cx() - 10.0f, key.cy() + 6.0f, 20.0f, 2.0f}, 0.0f, ink);
						p.fill({key.cx() + 8.0f, key.cy(), 2.0f, 8.0f}, 0.0f, ink);
						continue;
					}

					p.text_mid(face::semibold, ch, key.cx(), key.cy() + 1.0f, 21.0f, ink, align::center);
				}
			}

			// Square deletes, Triangle switches to capitals (lit while it is on), Options takes the field.
			float bx = kx0;
			const float by = ky0 + 5.0f * kw + 4.0f * row_gap + 20.0f;
			const struct
			{
				const char* glyph;
				const char* label;
				bool lit;
				bool primary;
			} buttons[] = {{icon::square, "Delete", false, false}, {icon::triangle, "Uppercase", m_rpcn_shift, false},
				{icon::options, m_rpcn_friends_open ? "Send request" : "Accept", false, true}};

			for (const auto& b : buttons)
			{
				const std::string label = localize(b.label);
				const float w = 20.0f + p.measure(face::icons, b.glyph, 24.0f) + 10.0f + p.measure(face::semibold, label, 19.0f) + 20.0f;
				const rect r{bx, by, w, 48.0f};
				p.fill(r, 10.0f, color(1, 1, 1, b.primary || b.lit ? 0.22f : 0.10f));

				if (b.primary)
				{
					p.outline(r, 10.0f, 1.0f, color(1, 1, 1, 0.50f));
				}

				const float gw = p.text_mid(face::icons, b.glyph, r.x + 20.0f, r.cy(), 24.0f, k_text_hi);
				p.text_mid(face::semibold, label, r.x + 20.0f + gw + 10.0f, r.cy() + 0.5f, 19.0f, k_text_hi);
				bx += w + 10.0f;
			}
		}
		else if (m_rpcn_friends_open && m_mode == mode::rpcn)
		{
			draw_rpcn_friends(p, dx); // TB19.7
		}

		p.pop_alpha();
	}

	// PS5SX3 TB19.7: the friends panel, where the keyboard is while a field is typed in: its title and the account it is signed in as, Add
	// friend, then the requests received, the friends (a dot lit for those online) and the requests sent, each under its heading, in a window
	// of rows that scrolls by whole rows; before the list is signed in, why not (signing in, not set up, the failure). At its foot what the last
	// request came to, or that one is on its way.
	void ui::draw_rpcn_friends(painter& p, float dx)
	{
		using kind = rpcn_friend_row::kind;
		const rpcn_friends_view& v = m_rpcn_friends;
		const color green(0.62f, 0.91f, 0.74f, 0.96f);
		const rect panel{1060.0f + dx, k_page_top, 700.0f, 64.0f + static_cast<float>(k_rpcn_friend_rows) * k_rpcn_friend_row_h + 76.0f};
		p.shadow(panel, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
		p.fill(panel, 18.0f, color(0.078f, 0.086f, 0.106f, 0.88f));
		p.outline(panel, 18.0f, 1.0f, color(1, 1, 1, 0.14f));

		const std::string account = v.account.empty() ? m_rpcn_npid : v.account;
		p.text_mid(face::medium, localize("Friends"), panel.x + 28.0f, panel.y + 39.0f, 18.0f, color(1, 1, 1, 0.70f));
		p.text_mid(face::medium, p.fit(face::medium, account, 18.0f, 360.0f), panel.right() - 28.0f, panel.y + 39.0f, 18.0f, color(1, 1, 1, 0.50f), align::right);

		const std::vector<rpcn_friend_row> rows = rpcn_friend_rows(v);
		const float list_y = panel.y + 64.0f;
		const int top = std::clamp(m_rpcn_friend_top, 0, std::max(0, static_cast<int>(rows.size()) - k_rpcn_friend_rows));
		const float rx = panel.x + 12.0f;
		const float rw = panel.w - 24.0f;

		for (int i = top; i < std::min<int>(static_cast<int>(rows.size()), top + k_rpcn_friend_rows); i++)
		{
			const rpcn_friend_row& r = rows[static_cast<size_t>(i)];
			const rect row{rx, list_y + static_cast<float>(i - top) * k_rpcn_friend_row_h, rw, k_rpcn_friend_row_h};
			const bool focused = i == m_rpcn_friend_row;
			const float tx = row.x + 24.0f;
			const float right = row.right() - 20.0f;
			const bool confirming = !m_rpcn_confirm.empty() && focused && r.text == m_rpcn_confirm;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			switch (r.type)
			{
			case kind::add:
			{
				// A plus, as the XMB's add items have it.
				const color c = v.state == rpcn_friends_view::phase::ready ? k_text_hi : k_text_lo;
				p.fill({tx, row.cy() - 1.0f, 16.0f, 2.0f}, 1.0f, c);
				p.fill({tx + 7.0f, row.cy() - 8.0f, 2.0f, 16.0f}, 1.0f, c);
				p.text_mid(focused ? face::display_bold : face::semibold, localize("Add friend"), tx + 30.0f, row.cy(), 22.0f, c);
				break;
			}
			case kind::heading:
				p.text_mid(face::medium, localize(r.text) + "  ·  " + std::to_string(r.count), tx, row.cy() + 6.0f, 17.0f, color(1, 1, 1, 0.55f));
				break;
			case kind::received:
			case kind::friend_entry:
			case kind::sent:
			{
				float nx = tx;

				if (r.type == kind::friend_entry)
				{
					p.fill({tx, row.cy() - 5.0f, 10.0f, 10.0f}, 5.0f, r.online ? green : color(1, 1, 1, 0.30f));
					nx += 22.0f;
				}

				std::string state;
				color state_color = color(1, 1, 1, 0.55f);

				if (confirming)
				{
					state = localize("Press again to confirm");
					state_color = k_amber;
				}
				else if (r.type == kind::received)
				{
					state = localize("Wants to be your friend");
					state_color = k_amber;
				}
				else if (r.type == kind::friend_entry)
				{
					state = localize(r.online ? "Online" : "Offline");
					state_color = r.online ? green : color(1, 1, 1, 0.55f);
				}
				else
				{
					state = localize("Waiting for an answer");
				}

				// The name first (an RPCN ID is 16 characters at most); its state takes the rest of the row.
				const face name_face = focused ? face::display_bold : face::semibold;
				const float name_w = std::min(p.measure(name_face, r.text, 22.0f), 300.0f);
				const float sw = p.text_mid(face::medium, p.fit(face::medium, state, 18.0f, std::max(160.0f, right - nx - name_w - 28.0f)), right, row.cy(), 18.0f,
					state_color, align::right);
				p.text_mid(name_face, p.fit(name_face, r.text, 22.0f, right - sw - 24.0f - nx), nx, row.cy(), 22.0f, k_text_hi);
				break;
			}
			}
		}

		// Under Add friend: why there is no list yet, or that it is empty.
		const float below = list_y + k_rpcn_friend_row_h + 34.0f;
		const shelf::lang_formats& f = formats(language());
		std::string why;
		color why_color = k_text_hi;

		switch (v.state)
		{
		case rpcn_friends_view::phase::closed:
		case rpcn_friends_view::phase::signing_in:
			why = format_text(f.rpcn_friends_signing_in, account.c_str());
			break;
		case rpcn_friends_view::phase::not_set_up:
			why = f.rpcn_friends_not_set_up;
			why_color = k_amber;
			break;
		case rpcn_friends_view::phase::failed:
			why = v.message;
			why_color = k_amber;
			break;
		case rpcn_friends_view::phase::ready:
			if (rows.size() == 1)
			{
				why = localize("No friends yet: add one with their RPCN ID");
				why_color = color(1, 1, 1, 0.65f);
			}
			break;
		}

		float wy = below;

		for (const std::string& line : p.wrap(face::semibold, why, 21.0f, rw - 48.0f, 4))
		{
			p.text_mid(face::semibold, line, rx + 24.0f, wy, 21.0f, why_color);
			wy += 30.0f;
		}

		// The scroll bar, when the rows are more than the window.
		if (static_cast<int>(rows.size()) > k_rpcn_friend_rows)
		{
			const float track_h = static_cast<float>(k_rpcn_friend_rows) * k_rpcn_friend_row_h;
			const rect track{panel.right() - 8.0f, list_y, 3.0f, track_h};
			const float thumb_h = std::max(30.0f, track_h * static_cast<float>(k_rpcn_friend_rows) / static_cast<float>(rows.size()));
			const float thumb_y = track.y + (track.h - thumb_h) * saturate(static_cast<float>(top) / static_cast<float>(rows.size() - k_rpcn_friend_rows));
			p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
		}

		// At the foot: a request on its way, or what the last one came to.
		const float fy = panel.bottom() - 38.0f;

		if (v.busy)
		{
			p.text_mid(face::semibold, localize("Waiting for the RPCN server…"), panel.x + 36.0f, fy, 19.0f, color(1, 1, 1, 0.75f));
		}
		else if (v.state == rpcn_friends_view::phase::ready && !v.message.empty())
		{
			p.text_mid(face::semibold, p.fit(face::semibold, v.message, 19.0f, panel.w - 72.0f), panel.x + 36.0f, fy, 19.0f, v.message_success ? green : k_amber);
		}
	}

	// The trophies of a game, a page of the XMB (2026-10-17, AI-assisted; it was a sheet at the right): the set's picture, name and progress
	// in the header, each grade's tally at the top right, and the trophies in a list that scrolls under them. Hidden trophies keep their
	// secret (name, description and picture) until they are earned.
	void ui::draw_trophies(painter& p, float open)
	{
		const int game = trophy_game();

		if (game < 0)
		{
			return;
		}

		const game_entry* g = &(*m_games)[static_cast<size_t>(game)];
		const std::vector<trophy_set>* sets = trophy_sets();
		const trophy_set* set = trophy_shown();
		const bool any = set && !m_trophy_order.empty();
		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		const float x0 = k_page_x + dx;
		const float list_w = std::min(1560.0f, m_width - 2.0f * k_page_x);
		p.push_alpha(smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));

		// The header: the set's name (TROPCONF's, or the game's), "12 of 50 earned · 24 %", and the set's picture (its ICON0) over the game's
		// until it is ready (or when the set has none).
		std::string sub;

		if (any)
		{
			const int earned = set->unlocked(), total = set->count();
			const lang l = language();
			sub = format_text(plural(l, formats(l).trophies_earned, earned), earned, total);
			sub += "  ·  " + percent_text(set->percent());
		}

		draw_page_header(p, game, xi_info, set && !set->title.empty() ? set->title : g->title, sub, dx);
		float fade = 0.0f;

		if (const texture* icon = set ? m_art.icons().get(set->icon_path, 320, &fade) : nullptr)
		{
			p.picture(icon, {x0, 120.0f, 160.0f, 88.0f}, 8.0f, color(1, 1, 1, ease_out_cubic(fade)));
		}

		if (any)
		{
			// How far the set is, as a bar after the header's line; it fills as the page comes in.
			const float tx = x0 + 160.0f + 26.0f;
			const float bar_x = tx + p.measure(face::medium, sub, 20.0f) + 22.0f;
			const rect track{bar_x, 164.0f + 21.0f - 3.0f, 300.0f, 6.0f};

			if (track.right() < m_width - 520.0f)
			{
				p.fill(track, 3.0f, color(1, 1, 1, 0.16f));

				if (set->unlocked() > 0)
				{
					const float frac = static_cast<float>(set->percent()) / 100.0f * ease_out_cubic(saturate(open));
					p.fill({track.x, track.y, std::max(track.h, track.w * frac), track.h}, 3.0f, color(0.902f, 0.922f, 0.953f, 1.0f));
				}
			}

			// Each grade's tally at the top right: platinum first.
			float rx = m_width - 110.0f + dx;

			for (const trophy_grade gr : {trophy_grade::bronze, trophy_grade::silver, trophy_grade::gold, trophy_grade::platinum})
			{
				const int of = set->count(gr);

				if (!of)
				{
					continue;
				}

				const std::string tally = std::to_string(set->unlocked(gr)) + "/" + std::to_string(of);
				rx -= p.text_mid(face::semibold, tally, rx, 164.0f, 22.0f, k_text_hi, align::right);
				draw_disc(p, rx - 19.0f, 164.0f, 9.0f, gr);
				rx -= 38.0f + 30.0f;
			}
		}

		// Which set, when the game has several: "Set 1 of 2" between the shoulder buttons that change it, under the tallies.
		if (sets && sets->size() > 1)
		{
			const int n = static_cast<int>(sets->size());
			const int index = std::clamp(m_trophy_set, 0, n - 1);
			char which[64];
			std::snprintf(which, sizeof(which), "%s", format_text(formats(language()).set_of, index + 1, n).c_str());
			const float y = 212.0f;
			float rx = m_width - 110.0f + dx;
			rx -= p.measure(face::semibold, "R1", 14.5f, 0.3f) + 20.0f;
			draw_key(p, rx, y, "R1", index + 1 < n ? 1.0f : 0.35f);
			rx -= 12.0f;
			rx -= p.text_mid(face::semibold, which, rx, y + 0.5f, 18.0f, k_text_mid, align::right, 0.2f) + 12.0f;
			draw_key(p, rx - p.measure(face::semibold, "L1", 14.5f, 0.3f) - 20.0f, y, "L1", index > 0 ? 1.0f : 0.35f);
		}

		if (!any)
		{
			// Nothing yet: RPCS3 installs a game's set when the game first registers it.
			const float ex = m_width * 0.5f + dx;
			const float ey = 470.0f;
			draw_cup(p, ex, ey, 116.0f, color(1, 1, 1, 0.13f));
			p.text(face::display_bold, localize("No trophies yet"), ex, ey + 134.0f, 34.0f, k_text_hi, align::center, -0.3f);
			float y = ey + 184.0f;

			for (const std::string& l : p.wrap(face::regular, localize("RPCS3 installs a game's trophies the first time the game starts. Play it once and they appear here."), 21.0f, 680.0f, 4))
			{
				p.text_mid(face::regular, l, ex, y, 21.0f, k_text_mid, align::center);
				y += 32.0f;
			}

			p.pop_alpha();
			return;
		}

		// Above the list: the order it is in (Triangle changes it), and where the focus is.
		{
			static constexpr const char* sorts[] = {"Game order", "Earned first", "Not earned first", "By grade"};
			const float y = 254.0f;
			const float iw = p.text_mid(face::icons, icon::triangle, x0 + 28.0f, y, 22.0f, k_text_lo);
			p.text_mid(face::semibold, localize(sorts[static_cast<int>(m_trophy_sort)]), x0 + 28.0f + iw + 10.0f, y + 0.5f, 17.0f, k_text_mid, align::left, 0.3f);
			char where[32];
			std::snprintf(where, sizeof(where), "%d / %d", m_trophy_row + 1, static_cast<int>(m_trophy_order.size()));
			p.text_mid(face::medium, where, x0 + list_w - 28.0f, y + 0.5f, 17.0f, k_text_lo, align::right, 0.5f);
		}

		// The list, cut to its area; a row half out of it is half faded.
		const rect list{x0, 280.0f, list_w, k_trophy_list_h};
		const float scroll = m_trophy_scroll.x;
		const int n = static_cast<int>(m_trophy_order.size());
		const int first = std::max(0, static_cast<int>(std::floor(scroll / k_trophy_step)) - 1);
		const float list_alpha = 0.25f + 0.75f * ease_out_cubic(m_trophy_fade);
		p.push_clip(list);

		for (int i = first; i < n; i++)
		{
			const rect row{list.x, list.y + static_cast<float>(i) * k_trophy_step - scroll, list.w, k_trophy_row_h};

			if (row.y > list.bottom())
			{
				break;
			}

			if (row.bottom() < list.y)
			{
				continue;
			}

			const float seen = std::min(saturate((row.bottom() - list.y) / row.h), saturate((list.bottom() - row.y) / row.h));
			const trophy_entry& t = set->trophies[static_cast<size_t>(m_trophy_order[static_cast<size_t>(i)])];
			draw_trophy_row(p, row, t, i == m_trophy_row, list_alpha * smoothstep(0.0f, 1.0f, seen));
		}

		p.pop_clip();
		p.pop_alpha();
	}

	void ui::draw_trophy_row(painter& p, const rect& row, const trophy_entry& t, bool focused, float a)
	{
		p.push_alpha(a);

		if (focused)
		{
			draw_page_focus(p, row);
		}

		// The picture: the trophy's own (dimmed while it is not earned), a "?" for a hidden one, a cup until it is ready.
		const bool secret = t.hidden && !t.unlocked;
		const rect pic{row.x + 28.0f, row.cy() - k_trophy_pic * 0.5f, k_trophy_pic, k_trophy_pic};
		const float radius = 12.0f;
		p.gradient(pic, radius, color(1, 1, 1, 0.10f), color(1, 1, 1, 0.05f));

		if (secret)
		{
			p.text_mid(face::display_bold, "?", pic.cx(), pic.cy(), 40.0f, color(1, 1, 1, 0.42f), align::center);
		}
		else
		{
			float fade = 0.0f;
			const texture* tex = m_art.icons().get(t.icon_path, 176, &fade);
			const float shown = tex ? ease_out_cubic(fade) : 0.0f;

			if (shown < 1.0f)
			{
				draw_cup(p, pic.cx(), pic.cy(), 38.0f, color(1, 1, 1, 0.20f * (1.0f - shown)));
			}

			if (tex)
			{
				const float k = t.unlocked ? 1.0f : 0.38f;
				p.picture(tex, pic, radius, color(k, k, k, shown));
			}
		}

		p.outline(pic, radius, 1.0f, color(1, 1, 1, t.unlocked ? 0.16f : 0.08f));

		if (!t.unlocked)
		{
			draw_lock(p, pic.right() - 6.0f, pic.bottom() - 6.0f, 26.0f);
		}

		// The grade and when it was earned, at the right.
		const float right = row.right() - 32.0f;
		const float column = 236.0f;

		if (t.grade != trophy_grade::unknown)
		{
			const float ww = p.text_mid(face::semibold, grade_name(t.grade), right, row.cy() - 15.0f, 19.0f, t.unlocked ? k_text_hi : k_text_mid, align::right);
			draw_disc(p, right - ww - 16.0f, row.cy() - 15.0f, 7.5f, t.grade);
		}

		const std::string when = t.unlocked ? (t.unlocked_at > 0 ? earned_on(t.unlocked_at) : localize("Earned")) : localize("Not earned");
		p.text_mid(face::regular, when, right, t.grade != trophy_grade::unknown ? row.cy() + 16.0f : row.cy(), 17.0f, t.unlocked ? k_text_mid : k_text_lo, align::right);

		// The name and the description (two lines at most), together in the middle of the row.
		const float tx = pic.right() + 24.0f;
		const float tw = right - column - tx;
		const std::string name = secret ? localize("Hidden trophy") : t.name;
		const std::string detail = secret ? localize("Earn it to see what it is.") : t.detail;
		const std::vector<std::string> lines = detail.empty() ? std::vector<std::string>{} : p.wrap(face::regular, detail, 18.0f, tw, 2);
		float y = row.cy() - (lines.empty() ? 0.0f : (29.0f + 23.0f * static_cast<float>(lines.size() - 1)) * 0.5f);
		p.text_mid(face::semibold, p.fit(face::semibold, name, 22.0f, tw), tx, y, 22.0f, t.unlocked ? k_text_hi : color(1, 1, 1, 0.80f));
		y += 29.0f;

		for (const std::string& line : lines)
		{
			p.text_mid(face::regular, line, tx, y, 18.0f, t.unlocked ? k_text_mid : color(1, 1, 1, 0.52f));
			y += 23.0f;
		}

		p.pop_alpha();
	}

	void ui::draw_settings(painter& p, float a)
	{
		p.push_alpha(a);
		p.text(face::display_bold, localize("Settings"), k_margin, 224.0f, 64.0f, k_white, align::left, -0.8f);

		const auto& rows = setting_rows();
		const float w = 880.0f;
		float y = 290.0f;
		// 92 dp a row while six fit; closer beyond that, so that three lines of help still end well above the hints (seven rows
		// since the trophy pop-ups, 2026-10-07).
		const float step = std::min(92.0f, (860.0f - y) / static_cast<float>(rows.size()));

		for (size_t i = 0; i < rows.size(); i++)
		{
			const setting_row& r = rows[i];
			const rect row{k_margin - 16.0f, y, w, step - 8.0f};
			const bool focused = m_focus == focus::rail && static_cast<int>(i) == m_row;

			if (focused)
			{
				p.fill(row, 22.0f, color(1, 1, 1, 0.115f));
				p.fill({row.x + 12.0f, row.y + 22.0f, 4.0f, row.h - 44.0f}, 2.0f, m_accent);
			}

			p.text_mid(face::medium, localize(r.label), row.x + 36.0f, row.cy(), 26.0f, k_text_hi);

			if (!r.action)
			{
				const std::string current_value = setting_value(r.id, r.choices[0].value);
				std::string label = r.choices[0].label;

				for (const option_choice& c : r.choices)
				{
					if (c.value == current_value)
					{
						label = c.label;
					}
				}

				label = localize(label);

				const float vx = row.right() - 46.0f;
				const float vw = p.measure(face::semibold, label, 23.0f);
				p.text_mid(face::semibold, label, vx, row.cy(), 23.0f, k_text_mid, align::right);

				if (focused)
				{
					p.text_mid(face::semibold, k_left, vx - vw - 22.0f, row.cy() - 1.0f, 30.0f, k_text_hi, align::center);
					p.text_mid(face::semibold, k_right, vx + 22.0f, row.cy() - 1.0f, 30.0f, k_text_hi, align::center);
				}
			}
			else if (focused)
			{
				p.text_mid(face::icons, icon::cross, row.right() - 46.0f, row.cy(), 28.0f, k_text_hi, align::right);
			}

			y += step;
		}

		// The help for the row the pointer is on.
		if (m_focus == focus::rail && m_row < static_cast<int>(rows.size()))
		{
			const std::vector<std::string> lines = p.wrap(face::regular, localize(rows[static_cast<size_t>(m_row)].help), 20.0f, w - 40.0f, 3);
			float hy = y + 30.0f;

			for (const std::string& line : lines)
			{
				p.text_mid(face::regular, line, k_margin + 20.0f, hy, 20.0f, k_text_lo);
				hy += 30.0f;
			}
		}

		// About.
		const rect card{1100.0f, 290.0f, 724.0f, 80.0f + 44.0f * static_cast<float>(m_about.size())};
		p.fill(card, 26.0f, color(1, 1, 1, 0.07f));
		p.outline(card, 26.0f, 1.0f, color(1, 1, 1, 0.12f));
		p.text_mid(face::semibold, localize("ABOUT"), card.x + 36.0f, card.y + 40.0f, 15.0f, k_text_lo, align::left, 2.4f);
		float ay = card.y + 90.0f;

		for (const auto& [key, value] : m_about)
		{
			p.text_mid(face::medium, localize(key), card.x + 36.0f, ay, 20.0f, k_text_lo);
			p.text_mid(face::medium, p.fit(face::medium, value, 20.0f, card.w - 72.0f - 190.0f), card.x + 230.0f, ay, 20.0f, k_text_hi);
			ay += 44.0f;
		}

		p.pop_alpha();
	}

	// What the empty library page says first while the PS3 firmware is missing: why, what to do, and where the file comes from. (AI-assisted)
	std::string ui::firmware_missing_text() const
	{
		return (m_firmware_bad_file.empty() ? localize(k_libs_missing) + " " : localize(m_firmware_bad_file) + ". ") + localize(k_firmware_source);
	}

	// The files found that are no PS3 game (disc images, archives), on the same page: two names, and that there are more. (AI-assisted)
	std::string ui::unreadable_images_text() const
	{
		std::string names;

		for (size_t i = 0; i < m_unreadable_images.size() && i < 2; i++)
		{
			names += (i ? ", " : "") + m_unreadable_images[i];
		}

		return localize(k_unreadable_images) + formats(language()).colon + names + (m_unreadable_images.size() > 2 ? ", …" : "");
	}

	void ui::draw_empty(painter& p, float a)
	{
		p.push_alpha(a);
		std::string title, body;

		bool show_places = false;

		if (m_tab == tab::library)
		{
			if (m_scanning)
			{
				title = localize("Looking for games…");
				body = localize("The first look at a large library can take a while. What the launcher reads is remembered, so the next start is quick.");
			}
			else
			{
				title = localize("No games yet");
				body = localize("Put game images (.iso, with the .dkey file of a Redump image next to it), game folders or packages (.pkg, installed for you) in one of these places, then choose Scan for games in Settings.");
				show_places = !m_places.empty();
			}
		}
		else if (m_tab == tab::recent)
		{
			title = localize("Nothing played yet");
			body = localize("The games you start show up here, the latest first.");
		}
		else
		{
			title = localize("No favorites yet");
			body = localize("Press the triangle button on a game to keep it here.");
		}

		p.text(face::display_bold, title, k_margin, 470.0f, 76.0f, k_white, align::left, -1.0f);
		const std::vector<std::string> lines = p.wrap(face::regular, body, 26.0f, 860.0f, 4);
		float y = 530.0f;

		for (const std::string& line : lines)
		{
			p.text_mid(face::regular, line, k_margin, y, 26.0f, k_text_mid);
			y += 38.0f;
		}

		if (show_places)
		{
			y += 10.0f;

			for (size_t i = 0; i < m_places.size() && i < 4; i++)
			{
				p.text_mid(face::medium, m_places[i], k_margin, y, 24.0f, k_text_hi);
				y += 36.0f;
			}
		}

		p.pop_alpha();
	}

	// The start of a game, as the XMB's (2026-10-17, AI-assisted; the design's Starting board): the game's own picture comes up behind
	// (draw(): m_art_show), darker towards the bottom; its tile lit at the left with its name and what is going on next to it, the note about
	// the first start under them (where the design has the compile's progress: the game shows that itself), the spinner at the bottom right.
	void ui::draw_launch(painter& p, float l)
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		const art_set& art = m_art.get(selected_game());
		const float W = p.width();
		const float H = p.height();
		p.push_alpha(smoothstep(0.30f, 0.85f, l));

		// Darker towards the bottom, under the text.
		p.gradient({0.0f, H - 560.0f, W, 308.0f}, 0.0f, color(0, 0, 0, 0.0f), color(0, 0, 0, 0.55f));
		p.gradient({0.0f, H - 252.0f, W, 252.0f}, 0.0f, color(0, 0, 0, 0.55f), color(0, 0, 0, 0.78f));

		// The tile, rising into place, lit.
		const float rise = (1.0f - ease_out_cubic(saturate((l - 0.2f) / 0.8f))) * 30.0f;
		const rect r{110.0f, 560.0f + rise, 236.0f, 130.0f};
		p.shadow(r, 8.0f, 34.0f, color(1, 1, 1, 0.25f));

		if (art.placeholder)
		{
			p.picture(art.placeholder, r, 8.0f);
		}
		else
		{
			p.fill(r, 8.0f, color(0.10f, 0.12f, 0.18f, 1.0f));
		}

		if (art.has_icon && art.icon)
		{
			p.picture(art.icon, r, 8.0f, color(1, 1, 1, ease_out_cubic(art.icon_fade)));
		}

		const float tx = r.right() + 30.0f;
		const float tw = std::max(200.0f, W - tx - 140.0f);
		const float cap = p.cap_height(face::display_bold, 40.0f);
		p.text_shadowed(face::display_bold, p.fit(face::display_bold, g->title, 40.0f, tw, -0.4f), tx, r.cy() - 18.0f + cap * 0.5f, 40.0f, k_white, align::left, -0.4f);
		const std::string status = m_launch_status.empty() ? localize("Starting…") : m_launch_status;
		p.text_mid(face::medium, p.fit(face::medium, status, 22.0f, tw), tx, r.cy() + 26.0f, 22.0f, color(1, 1, 1, 0.85f));
		p.text_mid(face::regular, localize("The first start of a game can take a few minutes."), r.x, r.bottom() + 70.0f, 20.0f, color(1, 1, 1, 0.80f));

		// The spinner: a quarter of a ring going round.
		const float sx = W - 110.0f - 24.0f;
		const float sy = H - 110.0f - 24.0f;
		p.arc(sx, sy, 19.0f, 3.0f, 0.0f, 6.2831853f, color(0.957f, 0.965f, 0.98f, 0.25f));
		p.arc(sx, sy, 19.0f, 3.0f, m_time * 4.6f, 1.5707963f, color(0.957f, 0.965f, 0.98f, 1.0f));
		p.pop_alpha();
	}

	void ui::draw_install(painter& p, float a)
	{
		const install_view& v = m_install.active ? m_install : m_install_shown;
		const float W = p.width();
		const float cw = 1000.0f, ch = 384.0f;
		const rect card{W * 0.5f - cw * 0.5f, 318.0f + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;
		const float inner = cw - 112.0f;

		p.push_alpha(a);
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));

		// PS5SX3 TB13: the launcher's own fixed texts (the "Starting the helper" panel) in the menu's language; a package's name or a status made
		// from numbers has no translation and stays as it is (no miss reported: most of them are names).
		const auto known = [&](const std::string& text) -> std::string
		{
			const std::string_view t = text.empty() ? std::string_view() : translate(language(), text);
			return t.empty() ? text : std::string(t);
		};

		// Which package of how many, and a spinner: something is happening even while the bar waits.
		std::string kicker = known(v.kicker);

		if (kicker.empty())
		{
			kicker = localize("INSTALLING PACKAGE");

			if (v.count > 1)
			{
				kicker += " " + format_text(formats(language()).installing_of, v.index, v.count);
			}
		}

		p.text_mid(face::semibold, kicker, cx, card.y + 64.0f, 15.0f, k_text_lo, align::left, 2.4f);
		const float sx = card.right() - 70.0f, sy = card.y + 64.0f;
		p.arc(sx, sy, 13.0f, 3.0f, 0.0f, 6.2831853f, color(1, 1, 1, 0.14f));
		p.arc(sx, sy, 13.0f, 3.0f, m_time * 4.6f, 4.2f, color(1, 1, 1, 0.9f));

		p.text(face::display_semibold, p.fit(face::display_semibold, known(v.title), 46.0f, inner, -0.4f), cx, card.y + 138.0f, 46.0f, k_text_hi, align::left, -0.4f);
		p.text_mid(face::medium, p.fit(face::medium, v.detail, 23.0f, inner), cx, card.y + 188.0f, 23.0f, k_text_mid);

		// The bar, and the percentage of the package.
		const rect track{cx, card.y + 240.0f, inner, 10.0f};
		const float frac = saturate(m_install_bar.x);
		p.fill(track, 5.0f, color(1, 1, 1, 0.13f));

		if (frac > 0.001f)
		{
			const rect done{track.x, track.y, std::max(track.h, track.w * frac), track.h};
			p.shadow(done, 5.0f, 18.0f, m_accent.with_alpha(0.5f));
			p.fill(done, 5.0f, mix(m_accent, k_white, 0.3f));
		}

		char percent[16];
		std::snprintf(percent, sizeof(percent), "%d%%", static_cast<int>(saturate(v.progress) * 100.0f));
		p.text_mid(face::semibold, percent, track.right(), card.y + 286.0f, 21.0f, k_text_hi, align::right);
		const std::string status = m_install_stopping ? localize("Stopping…") : v.status.empty() ? localize("Installing…") : known(v.status);
		p.text_mid(face::medium, p.fit(face::medium, status, 21.0f, inner - 120.0f), cx, card.y + 286.0f, 21.0f, k_text_mid);

		if (!m_install_stopping)
		{
			float hx = cx;
			hint(p, hx, card.bottom() - 42.0f, icon::circle, localize("Stop"), 1.0f);
		}

		p.pop_alpha();

		// Under the panel: where the packages come from, and what becomes of them. PS5SX3 TB9: once the console slows the install's writes
		// down (the testers' installs: about 2 MB/s after the first 2 GB or so), that it does, and that the install goes on.
		p.push_alpha(a);
		const std::vector<std::string> lines = p.wrap(face::regular, v.slowed ?
			localize("The PS5 slows down long writes by apps, so this install now goes more slowly. It continues by itself: leave it running until it ends.") :
			v.note.empty() ?
			localize("New packages in the games folder and on USB drives are installed when RPCS3 starts. The .pkg file stays where it is: you can delete it once the game is on the shelf.") :
			known(v.note), 19.0f, cw - 60.0f, 2);
		float y = card.bottom() + 52.0f;

		for (const std::string& line : lines)
		{
			p.text_mid(face::regular, line, W * 0.5f, y, 19.0f, k_text_lo, align::center);
			y += 30.0f;
		}

		p.pop_alpha();
	}

	// ---- the XMB (2026-10-17, AI-assisted) ----

	// A category's column: Users (the player, quitting), Settings (its pages), Game (the two folders, then the games; in a folder only its
	// games), Network (the account, the Discord). A column with no game says why in an item of its own. xmb_rebuild() makes the focused
	// category's (m_items); TB8: another's is drawn while the category row slides past it.
	std::vector<ui::xmb_item> ui::xmb_items_of(xmb_cat cat) const
	{
		std::vector<xmb_item> items;

		switch (cat)
		{
		case xmb_cat::users:
			items.push_back({xmb_kind::player, -1});
			items.push_back({xmb_kind::quit, -1});
			break;
		case xmb_cat::settings:
			for (int i = 0; i < k_xmb_page_count; i++)
			{
				items.push_back({xmb_kind::page, i});
			}
			break;
		case xmb_cat::network:
			items.push_back({xmb_kind::rpcn, -1});
			items.push_back({xmb_kind::net_status, -1}); // PS5SX3 friends: Online Status
			items.push_back({xmb_kind::discord, -1});
			break;
		case xmb_cat::friends:
		{
			// PS5SX3 friends: shelf::friends_items (you, Add Friend, Messages, the requests, the friends).
			for (size_t i = 0; i < m_friend_items.size(); i++)
			{
				using fk = friends_item::kind;
				const fk k = m_friend_items[i].type;
				const xmb_kind kind = k == fk::me ? xmb_kind::friend_me : k == fk::add ? xmb_kind::friend_add : k == fk::messages ? xmb_kind::friend_messages : k == fk::met ? xmb_kind::friend_met : k == fk::feed ? xmb_kind::friend_feed : k == fk::invites ? xmb_kind::friend_invites :
					k == fk::received ? xmb_kind::friend_received : k == fk::friend_entry ? xmb_kind::friend_entry : xmb_kind::friend_sent;
				items.push_back({kind, static_cast<int>(i)});
			}

			if (items.empty())
			{
				items.push_back({xmb_kind::friend_me, -1});
				items.push_back({xmb_kind::friend_add, -1});
			}

			break;
		}
		default:
			if (!m_folder)
			{
				// TB10: the PS3 disc in the drive comes first, as on the PS3.
				if (m_disc.present())
				{
					items.push_back({xmb_kind::disc, m_disc.game});
				}

				// TB14: the two folders only once the library has a game: without one both can only be empty (they count the library's
				// games), and the column's words (the empty item) come right after the disc, or first.
				if (!m_sorted.empty())
				{
					items.push_back({xmb_kind::folder_recent, -1});
					items.push_back({xmb_kind::folder_favorites, -1});
				}
			}

			for (const int g : m_view)
			{
				items.push_back({xmb_kind::game, g});
			}

			if (m_view.empty())
			{
				items.push_back({xmb_kind::empty, -1});
			}
			break;
		}

		return items;
	}

	void ui::xmb_rebuild()
	{
		m_items = xmb_items_of(m_cat);
		int& row = m_xmb_row[static_cast<int>(m_cat)];
		row = std::clamp(row, 0, static_cast<int>(m_items.size()) - 1);
	}

	bool ui::less_motion() const
	{
		return setting_value("wave", "on") == "still";
	}

	const ui::xmb_item* ui::xmb_focused() const
	{
		const int row = m_xmb_row[static_cast<int>(m_cat)];
		return row >= 0 && row < static_cast<int>(m_items.size()) ? &m_items[static_cast<size_t>(row)] : nullptr;
	}

	void ui::xmb_set_row(int row, bool instant)
	{
		if (m_items.empty())
		{
			return;
		}

		row = std::clamp(row, 0, static_cast<int>(m_items.size()) - 1);
		int& current_row = m_xmb_row[static_cast<int>(m_cat)];

		if (instant)
		{
			m_xmb_grow.clear();
			m_xmb_grow[row] = spring(1.0f, 17.0f, 0.85f);
			m_xmb_scroll.set(static_cast<float>(row));
		}
		else if (row != current_row)
		{
			if (m_xmb_grow.count(current_row))
			{
				m_xmb_grow[current_row].target = 0.0f;
			}

			spring& s = m_xmb_grow[row];

			if (s.omega != 17.0f)
			{
				s = spring(0.0f, 17.0f, 0.85f);
			}

			s.target = 1.0f;
			m_xmb_scroll.target = static_cast<float>(row);
			m_sounds.push_back(sound::tick);
		}
		else
		{
			return;
		}

		current_row = row;
		m_focus_time = 0.0f;
		m_sheen = -1.0f;
		const xmb_item& it = m_items[static_cast<size_t>(row)];

		if (it.kind == xmb_kind::game && m_games)
		{
			// The rest of the shelf (the art cache, the sheets, the selection remembered for the next start) follows the game's place in the view.
			for (size_t i = 0; i < m_view.size(); i++)
			{
				if (m_view[i] == it.index)
				{
					m_sel = static_cast<int>(i);
					break;
				}
			}

			m_scroll.set(static_cast<float>(m_sel));
			m_state.set_selected((*m_games)[static_cast<size_t>(it.index)].key);
		}
	}

	void ui::xmb_set_cat(int cat, bool instant)
	{
		cat = std::clamp(cat, 0, static_cast<int>(xmb_cat::count) - 1);

		if (cat == static_cast<int>(m_cat) && !instant)
		{
			return;
		}

		m_prev_cat = instant ? -1 : static_cast<int>(m_cat);
		m_cat = static_cast<xmb_cat>(cat);

		// PS5SX3 TB8 (the owner, 2026-10-18: "a mini animation to the right-left in xmb (now it looks static)"): the row slides to the category in
		// 0.2 s, eased out, and a press on the way (a held direction repeats) slides on from where it is; the columns go with their icons
		// (draw_xmb). With the wave Still, the shelf's one choice of less motion, the row is there at once and the columns cross-fade in place.
		if (instant || less_motion())
		{
			m_cat_x.set(static_cast<float>(cat));
		}
		else
		{
			m_cat_x.go(static_cast<float>(cat));
		}

		if (!instant)
		{
			m_cat_fade = less_motion() ? 0.0f : 1.0f;
			m_sounds.push_back(sound::tab);
		}

		// PS5SX3 friends: the Friends column wants the list: signed in for (again after a failure) unless it is there or on its way. With Appear
		// offline on, the XMB is signed in only while the column is looked at: leaving it lets the connection go (the launcher keeps it otherwise).
		if (m_cat == xmb_cat::friends && m_rpcn_friends.state != rpcn_friends_view::phase::ready &&
			m_rpcn_friends.state != rpcn_friends_view::phase::signing_in)
		{
			ui_action a;
			a.kind = ui_action::type::rpcn_friends;
			m_actions.push_back(std::move(a));
		}
		else if (m_prev_cat == static_cast<int>(xmb_cat::friends) && m_cat != xmb_cat::friends && setting_value("friends_offline", "off") == "on" &&
			m_rpcn_friends.state != rpcn_friends_view::phase::closed)
		{
			ui_action a;
			a.kind = ui_action::type::rpcn_friends_close;
			m_actions.push_back(std::move(a));
		}

		xmb_rebuild();
		xmb_set_row(m_xmb_row[cat], true);
	}

	void ui::xmb_activate()
	{
		const xmb_item* it = xmb_focused();

		if (!it)
		{
			return;
		}

		switch (it->kind)
		{
		case xmb_kind::player:
		case xmb_kind::rpcn:
			open_rpcn();
			break;
		case xmb_kind::quit:
		{
			ui_action a;
			a.kind = ui_action::type::quit;
			m_actions.push_back(a);
			m_sounds.push_back(sound::select);
			break;
		}
		case xmb_kind::page:
			open_side();
			break;
		case xmb_kind::folder_recent:
			xmb_open_folder(tab::recent);
			break;
		case xmb_kind::folder_favorites:
			xmb_open_folder(tab::favorites);
			break;
		case xmb_kind::game:
			start_launch();
			break;
		case xmb_kind::discord:
			show_toast(PS5SX3_DISCORD_MARK_TEXT, 3.5f);
			m_sounds.push_back(sound::select);
			break;
		case xmb_kind::disc:
			activate_disc();
			break;
		// PS5SX3 friends
		case xmb_kind::friend_me:
			open_friends_page(fp_kind::me, {}); // PS5SX3 friends step 2: your profile (Triangle: the settings)
			break;
		case xmb_kind::friend_add:
			if (m_rpcn_friends.state != rpcn_friends_view::phase::ready)
			{
				show_toast(m_rpcn_friends.state == rpcn_friends_view::phase::not_set_up ? std::string(formats(language()).rpcn_friends_not_set_up) :
					m_rpcn_friends.state == rpcn_friends_view::phase::failed ? m_rpcn_friends.message :
					format_text(formats(language()).rpcn_friends_signing_in, m_rpcn_friends.account.c_str()), 5.0f);
				m_sounds.push_back(sound::denied);
				break;
			}

			open_friends_page(fp_kind::add, {});
			break;
		case xmb_kind::friend_messages:
			open_friends_page(fp_kind::chat, {});
			break;
		case xmb_kind::friend_met:
			open_friends_page(fp_kind::met, {});
			break;
		case xmb_kind::friend_feed:
			open_friends_page(fp_kind::feed, {});
			break;
		case xmb_kind::friend_invites:
			open_friends_page(fp_kind::invites, {});
			break;
		case xmb_kind::friend_entry:
			if (it->index >= 0 && it->index < static_cast<int>(m_friend_items.size()))
			{
				open_friends_page(fp_kind::profile, m_friend_items[static_cast<size_t>(it->index)].name); // PS5SX3 friends step 2: their profile
			}
			break;
		case xmb_kind::friend_received:
			if (it->index >= 0 && it->index < static_cast<int>(m_friend_items.size()) && !m_rpcn_friends.busy)
			{
				emit_rpcn_friend(ui_action::type::rpcn_friend_add, m_friend_items[static_cast<size_t>(it->index)].name);
			}
			else
			{
				m_sounds.push_back(sound::denied);
			}
			break;
		case xmb_kind::friend_sent:
			open_side();
			break;
		case xmb_kind::net_status:
			open_friends_page(fp_kind::status, {});
			break;
		default:
			break;
		}
	}

	void ui::xmb_open_folder(tab t)
	{
		m_folder_row = m_xmb_row[static_cast<int>(xmb_cat::game)];
		m_folder = true;
		m_tab = t;
		rebuild_view(false);
		m_xmb_row[static_cast<int>(xmb_cat::game)] = 0;
		xmb_rebuild();
		xmb_set_row(0, true);
		m_cat_fade = 0.0f;
		m_prev_cat = -1; // (the column that fades in is the folder's: no category's goes)
		m_sounds.push_back(sound::open);
	}

	void ui::xmb_close_folder()
	{
		m_folder = false;
		m_tab = tab::library;
		rebuild_view(false);
		m_xmb_row[static_cast<int>(xmb_cat::game)] = m_folder_row;
		xmb_rebuild();
		xmb_set_row(m_folder_row, true);
		m_cat_fade = 0.0f;
		m_prev_cat = -1;
		m_sounds.push_back(sound::back);
	}

	// The controller on the XMB: Left and Right go from category to category (L1 and R1 too), Up and Down from item to item (L2 and R2 six at a
	// time), Cross opens or starts, Circle leaves a folder, Triangle opens the options column (a game's, a settings page's). Square and Options
	// keep their shortcuts to a game's options sheet and its trophies. In the options column Up and Down move, Cross chooses, and Circle,
	// Triangle or Left close it.
	void ui::update_xmb(int n_up, int n_down, int n_left, int n_right)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };

		if (m_side_open)
		{
			const std::vector<side_row> rows = side_rows();
			const auto focusable = [&](int i)
			{
				return i >= 0 && i < static_cast<int>(rows.size()) &&
					(rows[static_cast<size_t>(i)].k == side_row::kind::choice || rows[static_cast<size_t>(i)].k == side_row::kind::action);
			};

			// PS5SX3 game tiles: a row above the focused one may come or go while the column is open (the tile's line under its row): the focus
			// stays on its row, found again by its id and value (else it stays where it is).
			if (!m_side_focus.first.empty() && (!focusable(m_side_row) || rows[static_cast<size_t>(m_side_row)].id != m_side_focus.first ||
				rows[static_cast<size_t>(m_side_row)].value != m_side_focus.second))
			{
				for (int i = 0; i < static_cast<int>(rows.size()); i++)
				{
					if (focusable(i) && rows[static_cast<size_t>(i)].id == m_side_focus.first && rows[static_cast<size_t>(i)].value == m_side_focus.second)
					{
						m_side_row = i;
						break;
					}
				}
			}

			for (int n = 0; n < n_down; n++)
			{
				for (int i = m_side_row + 1; i < static_cast<int>(rows.size()); i++)
				{
					if (focusable(i))
					{
						m_side_row = i;
						m_sounds.push_back(sound::tick);
						break;
					}
				}
			}

			for (int n = 0; n < n_up; n++)
			{
				for (int i = m_side_row - 1; i >= 0; i--)
				{
					if (focusable(i))
					{
						m_side_row = i;
						m_sounds.push_back(sound::tick);
						break;
					}
				}
			}

			const std::pair<std::string, std::string> focus_before = m_side_focus;
			m_side_focus = focusable(m_side_row) ? std::make_pair(rows[static_cast<size_t>(m_side_row)].id, rows[static_cast<size_t>(m_side_row)].value) :
				std::pair<std::string, std::string>();

			if (m_side_focus.first != focus_before.first)
			{
				m_friend_confirm.clear(); // (PS5SX3 friends: moving on forgets a removal or a block asked about once)
			}

			if (pressed(button::cross) && focusable(m_side_row))
			{
				side_activate(rows[static_cast<size_t>(m_side_row)]);
			}
			else if (pressed(button::circle) || pressed(button::triangle) || n_left)
			{
				close_side();
			}

			return;
		}

		if (m_folder)
		{
			// In a folder: Left goes back out, as Circle does; the other categories wait until then.
			if (n_left || pressed(button::l1))
			{
				xmb_close_folder();
				return;
			}
		}
		else
		{
			const int cat = static_cast<int>(m_cat);
			const int step = n_right - n_left + (pressed(button::r1) ? 1 : 0) - (pressed(button::l1) ? 1 : 0);

			if (step)
			{
				xmb_set_cat(cat + step, false);
			}
		}

		const int move = n_down - n_up + (pressed(button::r2) ? 6 : 0) - (pressed(button::l2) ? 6 : 0);

		if (move)
		{
			xmb_set_row(m_xmb_row[static_cast<int>(m_cat)] + move, false);
		}

		const xmb_item* it = xmb_focused();
		const bool on_game = it && it->kind == xmb_kind::game;

		// One of these a frame: two pressed together would leave one sheet open over the start of a game.
		if (pressed(button::cross))
		{
			xmb_activate();
		}
		else if (pressed(button::circle))
		{
			if (m_folder)
			{
				xmb_close_folder();
			}
		}
		else if (pressed(button::triangle))
		{
			if (it && (it->kind == xmb_kind::game || it->kind == xmb_kind::page || it->kind == xmb_kind::friend_me || it->kind == xmb_kind::friend_received ||
				it->kind == xmb_kind::friend_entry || it->kind == xmb_kind::friend_sent))
			{
				open_side(); // (PS5SX3 friends: you, a request, a friend)
			}
			else if (it && it->kind == xmb_kind::disc && disc_sheet_open())
			{
				open_side(); // PS5SX3 TB15.3: its options column, as a game's (its play or copy choice is a row of it)
			}
			else if (it && it->kind == xmb_kind::disc && m_disc.st == disc_view::state::choose)
			{
				choose_disc(false); // PS5SX3 TB15.2: copy it (a disc without a title ID, which has no options column)
			}
		}
		else if (pressed(button::square))
		{
			if (on_game)
			{
				open_options();
			}
		}
		else if (pressed(button::options))
		{
			if (on_game)
			{
				open_trophies();
			}
		}
	}

	void ui::open_side()
	{
		const xmb_item* it = xmb_focused();

		const bool friend_item = it && (it->kind == xmb_kind::friend_me || it->kind == xmb_kind::friend_received || it->kind == xmb_kind::friend_entry ||
			it->kind == xmb_kind::friend_sent);

		if (!it || (it->kind != xmb_kind::game && it->kind != xmb_kind::page && !friend_item && (it->kind != xmb_kind::disc || !disc_sheet_open())))
		{
			return;
		}

		m_friend_confirm.clear(); // (PS5SX3 friends: a removal or a block asked about once is forgotten)
		m_side_open = true;
		m_side.target = 1.0f;
		m_side_row = -1;
		m_side_scroll.set(0.0f);
		m_side_snap = true;

		// A settings page starts on its first setting's choice; a game on its first action.
		const std::vector<side_row> rows = side_rows();

		for (int i = 0; i < static_cast<int>(rows.size()); i++)
		{
			const side_row& r = rows[static_cast<size_t>(i)];

			if (r.k == side_row::kind::choice && r.checked)
			{
				m_side_row = i;
				break;
			}

			if (r.k == side_row::kind::action && m_side_row < 0)
			{
				m_side_row = i;
			}

			// TB15.3: the disc's question open: on its other answer (Cross on the item plays it from the disc; here it is copied)
			if (r.id == "disc_copy")
			{
				m_side_row = i;
				break;
			}
		}

		// (PS5SX3 game tiles: the row the focus stays on when rows above it come or go: update_xmb)
		m_side_focus = m_side_row >= 0 ? std::make_pair(rows[static_cast<size_t>(m_side_row)].id, rows[static_cast<size_t>(m_side_row)].value) :
			std::pair<std::string, std::string>();
		m_sounds.push_back(sound::open);
	}

	void ui::close_side()
	{
		m_side_open = false;
		m_side.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	std::vector<ui::side_row> ui::side_rows() const
	{
		std::vector<side_row> rows;
		const xmb_item* it = xmb_focused();

		if (!it)
		{
			return rows;
		}

		const auto add = [&](side_row::kind k, std::string label, std::string id = {}, std::string value = {}, bool checked = false)
		{
			side_row r;
			r.k = k;
			r.label = std::move(label);
			r.id = std::move(id);
			r.value = std::move(value);
			r.checked = checked;
			rows.push_back(std::move(r));
		};

		const std::string colon = formats(language()).colon;

		// PS5SX3 TB15.3: the disc item's column is its game's (the library's copy of it, or the disc itself, by its title ID), after the disc's
		// own row: play it from the drive or copy it (the question's two answers while it asks). Nothing that deletes or moves the game.
		const bool on_disc = it->kind == xmb_kind::disc;
		const game_entry* disc_g = on_disc ? disc_game() : nullptr;

		if (disc_g)
		{
			if (m_disc.st == disc_view::state::choose)
			{
				add(side_row::kind::action, localize("Play from disc"), "disc_play");
				add(side_row::kind::action, localize("Copy to the console"), "disc_copy");
			}
			else if (disc_choice_open())
			{
				// TB18.1: what this time does (its finished copy played, from the disc, or copied), switched for this time only; and a finished
				// copy made again (not while a copy runs, nor with a helper that does not know it)
				add(side_row::kind::action, localize("PS3 disc") + colon + localize(disc_choice_label()), "disc_choice");

				if (disc_again_open())
				{
					add(side_row::kind::action, localize("Copy again"), "disc_again");
				}
			}
		}

		if ((it->kind == xmb_kind::game && m_games) || disc_g)
		{
			const game_entry& g = disc_g ? *disc_g : (*m_games)[static_cast<size_t>(it->index)];
			const bool in_library = disc_g != &m_disc_entry; // (the disc alone: no Favorites, no trophies yet)
			const game_state* st = m_state.find(g.key);

			if (in_library)
			{
				add(side_row::kind::action, localize(st && st->favorite ? "Remove from Favorites" : "Add to Favorites"), "favorite");
			}

			add(side_row::kind::action, localize("Recommended settings") + colon + localize(!st || defaults_on(*st) ? "On" : "Off"), "defaults");
			add(side_row::kind::action, localize("Game Settings"), "game_settings");

			// (2026-11-22, the owner: "Friends' game settings") the settings friends shared for this game, and yours shared with them
			if (padmap::title_id_ok(g.title_id) && m_rpcn_friends.state == rpcn_friends_view::phase::ready &&
				m_rpcn_friends.social.state == social_view::phase::ready)
			{
				add(side_row::kind::action, localize("Friends' Settings"), "friend_settings");
			}

			add(side_row::kind::action, localize("Firmware libraries"), "libraries");
			add(side_row::kind::action, localize("Patches"), "patches"); // TB8: the game's patches, set before it starts

			if (padmap::title_id_ok(g.title_id))
			{
				add(side_row::kind::action, localize("Button Mapping"), "pad_map_game"); // TB21: this game's, over every game's
			}

			// TB15.3: the disc's version, each update, the one it is kept at (PS5SX3 TB18.1: not for a PS1 Classic, which has no PS3 updates). After
			// 1.0: for the disc in the drive too: its updates come in by themselves, and a game's own line about old versions sends people here
			if (!is_ps1_classic(g))
			{
				add(side_row::kind::action, localize("Game version"), "versions");
			}

			if (in_library)
			{
				add(side_row::kind::action, localize("Trophies"), "trophies");
			}

			// PS5SX3 game tiles: the game's home screen tile (the PS5SX3 Helper makes it; not for the disc item). A request on its way is dimmed.
			// Where the tile is goes right under its row (under the facts it was below the screen's end while the row was focused: the column is
			// longer than the screen since this row).
			if (const home_tile_row tile = in_library && !on_disc ? home_tile_row_of(m_home_tiles, g) : home_tile_row{}; tile.shown)
			{
				add(side_row::kind::action, localize(tile.label), "home_tile", tile.remove ? "remove" : "add");
				rows.back().dim = !tile.active;

				if (tile.status)
				{
					add(side_row::kind::text, localize(tile.status));
				}
			}

			add(side_row::kind::action, localize("Restore recommended settings"), "restore"); // TB13: the game's own configuration put aside (a card asks first)
			add(side_row::kind::action, localize("Clear caches"), "caches"); // TB15: its shaders, PPU and SPU caches (a card with the sizes asks first)

			if (!on_disc)
			{
				add(side_row::kind::action, localize("Delete Game"), "delete"); // TB9: its page says what goes (the game, its data, its caches) and what stays
			}

			// What the shelf knows of the game, under its actions.
			std::string facts = g.title_id;
			const auto join = [&](const std::string& part)
			{
				if (!part.empty())
				{
					facts += (facts.empty() ? "" : "  ·  ") + part;
				}
			};
			join(g.region.empty() ? std::string() : localize(g.region));
			join(g.kind.empty() ? std::string() : localize(g.kind));
			join(g.update_version.empty() ? (g.version.empty() ? std::string() : "v" + g.version) : "v" + g.update_version); // (TB15.3: its update's)
			join(g.version_pinned ? localize("Version kept") : std::string());

			if (!facts.empty())
			{
				add(side_row::kind::text, facts);
			}

			if (!g.problem.empty())
			{
				add(side_row::kind::text, problem_text(g.problem));
			}
		}
		else if (it->kind == xmb_kind::page)
		{
			const xmb_page& page = k_xmb_pages[it->index];

			for (const char* id : page.settings)
			{
				const setting_row* r = id ? setting_row_of(id) : nullptr;

				if (!r || r->choices.empty())
				{
					continue;
				}

				add(side_row::kind::title, localize(r->label), r->id);
				const std::string current_value = setting_value(r->id, r->choices[0].value);

				// (TB8: a list longer than the screen, the games' languages, has its help under its title, where it is seen as the list is entered)
				const bool help_first = r->choices.size() > 8;

				if (help_first)
				{
					add(side_row::kind::text, localize(r->help), r->id);
				}

				for (const option_choice& c : r->choices)
				{
					// The language menu: each language in its own language (only "Same as the console" is translated), Russian and Greek
					// only when the menu's fonts can draw them.
					const bool a_language = std::string_view(r->id) == "language" && c.value != "system";

					if (a_language && !language_available(lang_from_code(c.value)))
					{
						continue;
					}

					add(side_row::kind::choice, a_language ? c.label : localize(c.label), r->id, c.value, c.value == current_value);
				}

				if (!help_first)
				{
					add(side_row::kind::text, localize(r->help), r->id);
				}
			}

			for (const char* page_action : page.actions)
			{
				if (!page_action)
				{
					continue;
				}

				const std::string action = page_action;

				if (action == "about")
				{
					for (const auto& [key, value] : m_about)
					{
						add(side_row::kind::text, localize(key) + colon + value);
					}
				}
				else if (const setting_row* r = setting_row_of(action))
				{
					add(side_row::kind::action, localize(r->label), r->id);
					add(side_row::kind::text, localize(r->help), r->id);

					if (action == "rpcn")
					{
						add(side_row::kind::text, m_rpcn_host + "  ·  " + (m_rpcn_npid.empty() ? localize("Not set") : m_rpcn_npid), r->id);
					}

					// TB15: where PS3 discs are copied.
					if (action == "folders")
					{
						for (const game_folder& f : m_game_folders)
						{
							if (f.disc_copies)
							{
								add(side_row::kind::text, localize("Disc copies go to") + colon + f.path, r->id);
							}
						}
					}

					// TB14: where the game data is now.
					if (action == "game_data" && m_gd_now_known)
					{
						add(side_row::kind::text, localize(m_gd_now_missing ? "Not connected" : "In use") + colon + game_data_place_name(m_gd_now), r->id);
					}

					// TB10: the build that runs, and the newer one a check found (or that a check is running).
					if (action == "check_updates")
					{
						if (!m_upd_this.empty())
						{
							add(side_row::kind::text, localize("Installed") + colon + m_upd_this, r->id);
						}

						if (m_upd_checking)
						{
							add(side_row::kind::text, localize("Checking for updates…"), r->id);
						}
						else if (!m_upd_latest.empty())
						{
							add(side_row::kind::text, localize("Available") + colon + m_upd_latest, r->id);
						}
					}

					// TB21
					if (action == "download_db" && m_db_busy)
					{
						add(side_row::kind::text, localize("Downloading patches and settings…"), r->id);
					}
				}
			}
		}
		else if (it->kind == xmb_kind::friend_me)
		{
			// PS5SX3 friends: your settings (as a settings page's), the account page, and the players you blocked.
			for (const char* id : {"friends_presence", "friends_offline", "friends_notify", "friends_dnd", "friends_keyboard"})
			{
				const setting_row* r = setting_row_of(id);
				add(side_row::kind::title, localize(r->label), r->id);
				const std::string current_value = setting_value(r->id, r->choices[0].value);

				for (const option_choice& c : r->choices)
				{
					add(side_row::kind::choice, localize(c.label), r->id, c.value, c.value == current_value);
				}

				add(side_row::kind::text, localize(r->help), r->id);
			}

			add(side_row::kind::action, localize("RPCN account"), "rpcn");
			const size_t blocked = split_names(setting_value("friends_blocked", "")).size();

			if (blocked)
			{
				add(side_row::kind::action, localize(m_friend_confirm == "friends_unblock" ? "Press again to confirm" : "Unblock everyone"), "friends_unblock");
				add(side_row::kind::text, localize("Blocked players") + colon + std::to_string(blocked));
			}
		}
		else if ((it->kind == xmb_kind::friend_received || it->kind == xmb_kind::friend_entry || it->kind == xmb_kind::friend_sent) &&
			it->index >= 0 && it->index < static_cast<int>(m_friend_items.size()))
		{
			// PS5SX3 friends: what can be done with a request or a friend. Removing and blocking ask once more (the row says so).
			const std::string& name = m_friend_items[static_cast<size_t>(it->index)].name;
			const auto confirm = [&](const char* id, const char* label) { return localize(m_friend_confirm == id ? "Press again to confirm" : label); };

			if (it->kind == xmb_kind::friend_received)
			{
				add(side_row::kind::action, localize("Accept request"), "friend_accept", name);
				add(side_row::kind::action, localize("Reject request"), "friend_reject", name);
				add(side_row::kind::action, confirm("friend_block", "Block"), "friend_block", name);
				add(side_row::kind::text, localize("Blocking rejects the request, and their next requests and messages are dropped."));
			}
			else if (it->kind == xmb_kind::friend_entry)
			{
				add(side_row::kind::action, localize("Send Message"), "friend_message", name);
				add(side_row::kind::action, confirm("friend_remove", "Remove Friend"), "friend_remove", name);
				add(side_row::kind::action, confirm("friend_block", "Block"), "friend_block", name);

				if (const rpcn_friend* f = find_friend(name))
				{
					color c;
					add(side_row::kind::text, friend_line(*f, c));
				}

				add(side_row::kind::text, localize("Blocking removes the friend, and their requests and messages are dropped."));
			}
			else
			{
				add(side_row::kind::action, localize("Take back request"), "friend_takeback", name);
			}
		}

		return rows;
	}

	void ui::side_activate(const side_row& r)
	{
		if (r.k == side_row::kind::choice)
		{
			choose_setting(r.id, r.value);
			return;
		}

		if (r.id == "disc_choice")
		{
			switch_disc_choice(); // PS5SX3 TB15.3: the disc's row (the column stays: the row says the new choice)
		}
		else if (r.id == "disc_again")
		{
			copy_disc_again(); // PS5SX3 TB18.1
		}
		else if (r.id == "disc_play" || r.id == "disc_copy")
		{
			// TB15.3: the question's answer; the item then says the disc is being made ready
			m_side_open = false;
			m_side.target = 0.0f;
			choose_disc(r.id == "disc_play");
		}
		else if (r.id == "favorite")
		{
			toggle_favorite();
		}
		else if (r.id == "defaults")
		{
			step_option(0, +1); // the options sheet's first row: the game's recommended settings, on or off
		}
		else if (r.id == "game_settings")
		{
			m_side_open = false;
			m_side.target = 0.0f;
			open_options();
		}
		else if (r.id == "friend_settings")
		{
			m_side_open = false;
			m_side.target = 0.0f;

			if (const game_entry* g = current())
			{
				open_shares(*g, selected_game());
			}
		}
		else if (r.id == "libraries")
		{
			// The page itself, over the game's options sheet (as from its row); when it cannot open, the reason, and nothing else opens.
			load_libraries();

			if (const std::string reason = libs_reason(); !reason.empty())
			{
				show_toast(localize(reason), 6.0f);
				m_sounds.push_back(sound::denied);
				return;
			}

			m_side_open = false;
			m_side.target = 0.0f;
			open_options();
			// (PS5SX3 TB23: from the page their row is on, Compatibility; Circle comes back to it, then to the home)
			m_opt_page = game_option_page_of(libs_option_id);
			const std::vector<option_row> rows = game_option_rows(m_opt_page);

			for (size_t i = 0; i < rows.size(); i++)
			{
				if (rows[i].k == option_row::kind::libraries)
				{
					m_row = static_cast<int>(i);
				}
			}

			open_libraries();
		}
		else if (r.id == "trophies")
		{
			m_side_open = false;
			m_side.target = 0.0f;
			open_trophies();
		}
		else if (r.id == "home_tile")
		{
			// PS5SX3 game tiles: the launcher asks the PS5SX3 Helper and says what comes (a toast); the column stays, its row says how it goes.
			if (r.dim)
			{
				show_toast(localize("Still working on this game's tile: wait a moment."), 3.0f);
				m_sounds.push_back(sound::denied);
			}
			else if (const game_entry* g = current())
			{
				ui_action a;
				a.kind = ui_action::type::home_tile;
				a.key = g->key;
				a.add = r.value != "remove";
				m_actions.push_back(a);
				m_sounds.push_back(sound::select);
			}
		}
		else if (r.id == "patches")
		{
			m_side_open = false;
			m_side.target = 0.0f;
			open_patches();
		}
		else if (r.id == "pad_map_game")
		{
			m_side_open = false;
			m_side.target = 0.0f;
			open_padmap(true);
		}
		else if (r.id == "restore")
		{
			// TB13: the card asks first (over the XMB, the column closed).
			if (const game_entry* g = current())
			{
				m_side_open = false;
				m_side.target = 0.0f;
				open_restore(g->key, g->title);
			}
		}
		else if (r.id == "caches")
		{
			// TB15: the card asks first (over the XMB, the column closed).
			if (const game_entry* g = current())
			{
				m_side_open = false;
				m_side.target = 0.0f;
				open_cache_card(g->key, g->title);
			}
		}
		else if (r.id == "versions")
		{
			// TB15.3: Game version's card (over the XMB, the column closed).
			if (const game_entry* g = current())
			{
				m_side_open = false;
				m_side.target = 0.0f;
				open_version_card(g->key, g->title);
			}
		}
		else if (r.id == "delete")
		{
			m_side_open = false;
			m_side.target = 0.0f;
			open_uninstall();
		}
		else if (r.id == "friend_message")
		{
			// PS5SX3 friends: the Messages page on the friend's conversation.
			m_side_open = false;
			m_side.target = 0.0f;
			open_friends_page(fp_kind::chat, r.value);
		}
		else if (r.id == "friend_accept" || r.id == "friend_reject" || r.id == "friend_takeback" || r.id == "friend_remove" || r.id == "friend_block" ||
			r.id == "friends_unblock")
		{
			// PS5SX3 friends: a request answered or taken back, a friend removed, a player blocked (the list of those is a setting: their next
			// requests are rejected and their messages dropped by the launcher), everyone unblocked. Removing and blocking ask once more.
			if ((r.id == "friend_remove" || r.id == "friend_block" || r.id == "friends_unblock") && m_friend_confirm != r.id)
			{
				m_friend_confirm = r.id;
				m_sounds.push_back(sound::tick);
				return;
			}

			m_friend_confirm.clear();

			if (r.id == "friends_unblock")
			{
				m_state.set_setting("friends_blocked", "");
				show_toast(localize("Everyone you blocked is unblocked."), 3.5f);
				m_sounds.push_back(sound::select);
				return;
			}

			if (m_rpcn_friends.busy)
			{
				m_sounds.push_back(sound::denied);
				return;
			}

			if (r.id == "friend_block")
			{
				m_state.set_setting("friends_blocked", with_name(setting_value("friends_blocked", ""), r.value, true));
			}

			m_side_open = false;
			m_side.target = 0.0f;
			emit_rpcn_friend(r.id == "friend_accept" ? ui_action::type::rpcn_friend_add : ui_action::type::rpcn_friend_remove, r.value);
		}
		else
		{
			// The settings' actions (Scan for games, the RPCN account, the game folders), as the settings page did them.
			if (r.id == "rpcn" || r.id == "folders" || r.id == "game_data")
			{
				m_side_open = false;
				m_side.target = 0.0f;
			}

			const auto& rows = setting_rows();

			for (size_t i = 0; i < rows.size(); i++)
			{
				if (r.id == rows[i].id)
				{
					step_setting(static_cast<int>(i), +1, true);
				}
			}
		}
	}

	// ---- PS5SX3 friends (AI-assisted): the Friends column's page ----

	const rpcn_friend* ui::find_friend(const std::string& name) const
	{
		for (const rpcn_friend& f : m_rpcn_friends.friends)
		{
			if (f.name == name)
			{
				return &f;
			}
		}

		return nullptr;
	}

	std::string ui::friend_line(const rpcn_friend& f, color& c) const
	{
		const color green(0.62f, 0.91f, 0.74f, 0.96f);

		switch (activity_of(f.online, f.game, f.status))
		{
		case friend_activity::offline:
			c = k_text_mid;
			return localize("Offline");
		case friend_activity::online:
			c = green;
			return localize("Online");
		case friend_activity::xmb:
			c = green;
			return localize("In the XMB");
		case friend_activity::playing:
			c = green;
			return localize("Playing") + " " + f.game;
		}

		return {};
	}

	std::vector<std::string> ui::chat_names() const
	{
		std::map<std::string, int64_t> last;

		for (const auto& [name, messages] : m_rpcn_friends.chats)
		{
			if (!messages.empty())
			{
				last[name] = messages.back().time;
			}
		}

		return chat_order(m_rpcn_friends.friends, last);
	}

	void ui::open_friends_page(fp_kind kind, const std::string& with)
	{
		m_mode = mode::friends;
		m_fp = kind;
		m_fp_page.target = 1.0f;
		m_bg_blur.target = 1.0f;
		m_bg_dim.target = 0.35f;
		m_kb_open = false;
		m_kb_text.clear();
		m_kb_x = 0;
		m_kb_y = 0;
		m_kb_shift = false;
		m_chat_scroll = 0;
		m_chat_read_sent.clear();
		m_status_row = -1; // (2026-11-22) Online Status: no game row focused at first
		m_sounds.push_back(sound::open);

		if (kind == fp_kind::chat)
		{
			// On the friend's conversation (from the friend's item: the replies at once), or the newest one (from Messages: the list).
			const std::vector<std::string> names = chat_names();
			m_chat_with = !with.empty() ? with : names.empty() ? std::string() : names.front();
			m_chat_reply = !with.empty();
		}
		else if (kind == fp_kind::add)
		{
			m_kb_open = true; // (the RPCN ID at once)
		}
		else if (kind == fp_kind::met || kind == fp_kind::feed || kind == fp_kind::invites)
		{
			m_fp_row = 0;
		}
		else if (kind == fp_kind::profile)
		{
			// PS5SX3 friends step 2: a friend's profile; their trophies are asked for (they come with the program's next view).
			m_fp_friend = with;
			m_fp_row = 0;
			m_friend_confirm.clear();
			emit_social(ui_action::type::social_friend, with);
		}
		else if (kind == fp_kind::compare)
		{
			m_cmp_game = 0;
			m_cmp_top = 0;
		}
		else if (kind == fp_kind::me)
		{
			m_fp_row = 0;
			m_pic_open = false;
			m_friend_confirm.clear();
		}
		else
		{
			ui_action a;
			a.kind = ui_action::type::rpcn_status;
			m_actions.push_back(std::move(a));
		}
	}

	void ui::emit_social(ui_action::type type, const std::string& key, const std::string& text, int number, bool add)
	{
		ui_action a;
		a.kind = type;
		a.key = key;
		a.text = text;
		a.number = number;
		a.add = add;
		m_actions.push_back(std::move(a));
	}

	std::vector<std::string> ui::profile_rows() const
	{
		std::vector<std::string> rows = {"message"};

		if (!compare_games().empty())
		{
			rows.push_back("compare");
		}

		rows.insert(rows.end(), {"remove", "block", "back"});
		return rows;
	}

	// The games of the friend's trophies that you have too (your set of it, by its NP communication ID), in the friend's order.
	std::vector<std::pair<const trophy_set*, const shelf::trophy_game*>> ui::compare_games() const
	{
		std::vector<std::pair<const trophy_set*, const shelf::trophy_game*>> out;
		const auto it = m_rpcn_friends.profiles.find(m_fp_friend);

		if (it == m_rpcn_friends.profiles.end())
		{
			return out;
		}

		for (const shelf::trophy_game& g : it->second.trophies)
		{
			for (const auto& [key, sets] : m_trophies)
			{
				const auto s = std::find_if(sets.begin(), sets.end(), [&](const trophy_set& t) { return t.id == g.id; });

				if (s != sets.end())
				{
					out.emplace_back(&*s, &g);
					break;
				}
			}
		}

		return out;
	}

	std::vector<std::string> ui::me_rows() const
	{
		// (2026-11-22: "Count me in the players by game" gave way to Settings > Network Settings > Count my games anonymously)
		return {"picture", "about", "share_trophies", "discord", "delete", "back"};
	}

	std::vector<int> ui::picture_games() const
	{
		std::vector<int> out;

		for (const int g : m_sorted)
		{
			if (m_games && !(*m_games)[static_cast<size_t>(g)].icon_path.empty())
			{
				out.push_back(g);
			}
		}

		return out;
	}

	// A friend's profile page: Up and Down over its rows, Cross does the row (Remove Friend and Block ask once more), Circle goes back.
	void ui::update_friend_profile(int n_up, int n_down)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };
		const std::vector<std::string> rows = profile_rows();
		const int before = m_fp_row;
		m_fp_row = std::clamp(m_fp_row + n_down - n_up, 0, static_cast<int>(rows.size()) - 1);

		if (m_fp_row != before)
		{
			m_sounds.push_back(sound::tick);
			m_friend_confirm.clear();
		}

		if (pressed(button::circle))
		{
			close_friends_page();
			return;
		}

		if (!pressed(button::cross))
		{
			return;
		}

		const std::string& row = rows[static_cast<size_t>(m_fp_row)];

		if (row == "message")
		{
			const std::string name = m_fp_friend;
			open_friends_page(fp_kind::chat, name);
		}
		else if (row == "compare")
		{
			m_fp = fp_kind::compare;
			m_cmp_game = 0;
			m_cmp_top = 0;
			m_sounds.push_back(sound::open);
		}
		else if (row == "remove" || row == "block")
		{
			if (m_friend_confirm != row)
			{
				m_friend_confirm = row;
				m_sounds.push_back(sound::tick);
			}
			else if (m_rpcn_friends.busy)
			{
				m_sounds.push_back(sound::denied);
			}
			else
			{
				m_friend_confirm.clear();

				if (row == "block")
				{
					m_state.set_setting("friends_blocked", with_name(setting_value("friends_blocked", ""), m_fp_friend, true));
				}

				emit_rpcn_friend(ui_action::type::rpcn_friend_remove, m_fp_friend);
				close_friends_page();
			}
		}
		else
		{
			close_friends_page();
		}
	}

	// The comparison: Up and Down scroll the trophies, L1 and R1 (Left and Right) go from game to game, Circle goes back to the profile.
	void ui::update_compare(int n_up, int n_down)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };
		const auto games = compare_games();

		if (pressed(button::circle) || games.empty())
		{
			m_fp = fp_kind::profile;
			m_sounds.push_back(sound::back);
			return;
		}

		const int step = (pressed(button::r1) || pressed(button::right) ? 1 : 0) - (pressed(button::l1) || pressed(button::left) ? 1 : 0);

		if (step)
		{
			m_cmp_game = (m_cmp_game + step + static_cast<int>(games.size())) % static_cast<int>(games.size());
			m_cmp_top = 0;
			m_sounds.push_back(sound::tab);
		}

		m_cmp_game = std::clamp(m_cmp_game, 0, static_cast<int>(games.size()) - 1);
		const int count = games[static_cast<size_t>(m_cmp_game)].first->count();
		const int top = std::clamp(m_cmp_top + n_down - n_up, 0, std::max(0, count - 7));

		if (top != m_cmp_top)
		{
			m_cmp_top = top;
			m_sounds.push_back(sound::tick);
		}
	}

	// Your profile page: Up and Down over its rows; Cross on Picture opens the pictures at the right (L1 and R1 between Built-in, From a game
	// and From USB; the direction buttons over them; Cross takes one; Triangle none; Circle closes them), on About me the keyboard, on a switch
	// turns it over, on Delete asks once more. Circle goes back.
	void ui::update_my_profile(int n_up, int n_down, int n_left, int n_right)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };
		const bool ready = m_rpcn_friends.social.state == social_view::phase::ready;

		if (m_pic_open)
		{
			const int tab = (m_pic_tab + (pressed(button::r1) ? 1 : 0) - (pressed(button::l1) ? 1 : 0) + 3) % 3;

			if (tab != m_pic_tab)
			{
				m_pic_tab = tab;
				m_pic_index = 0;
				m_pic_top = 0;
				m_sounds.push_back(sound::tab);
			}

			if (m_pic_tab == 0)
			{
				// The built-in pictures, eight a row.
				const int i = std::clamp(m_pic_index + n_right - n_left + 8 * (n_down - n_up), 0, k_builtin_avatars - 1);

				if (i != m_pic_index)
				{
					m_pic_index = i;
					m_sounds.push_back(sound::tick);
				}
			}
			else if (m_pic_tab == 1)
			{
				const int count = static_cast<int>(picture_games().size());
				const int i = std::clamp(m_pic_index + n_down - n_up, 0, std::max(0, count - 1));

				if (i != m_pic_index)
				{
					m_pic_index = i;
					m_sounds.push_back(sound::tick);
					m_pic_top = std::clamp(m_pic_top, std::max(0, i - 5), i);
				}
			}

			if (pressed(button::cross) && ready)
			{
				if (m_pic_tab == 0)
				{
					emit_social(ui_action::type::social_builtin, {}, {}, m_pic_index);
				}
				else if (m_pic_tab == 1)
				{
					const std::vector<int> games = picture_games();

					if (m_pic_index < static_cast<int>(games.size()))
					{
						emit_social(ui_action::type::social_picture, "game:" + (*m_games)[static_cast<size_t>(games[static_cast<size_t>(m_pic_index)])].key);
					}
				}
				else
				{
					emit_social(ui_action::type::social_picture, "file");
				}

				m_pic_open = false;
				m_sounds.push_back(sound::select);
			}
			else if (pressed(button::triangle) && ready)
			{
				emit_social(ui_action::type::social_builtin, {}, {}, -1);
				m_pic_open = false;
				m_sounds.push_back(sound::select);
			}
			else if (pressed(button::circle))
			{
				m_pic_open = false;
				m_sounds.push_back(sound::back);
			}
			else if (pressed(button::cross))
			{
				m_sounds.push_back(sound::denied);
			}

			return;
		}

		const std::vector<std::string> rows = me_rows();
		const int before = m_fp_row;
		m_fp_row = std::clamp(m_fp_row + n_down - n_up, 0, static_cast<int>(rows.size()) - 1);

		if (m_fp_row != before)
		{
			m_sounds.push_back(sound::tick);
			m_friend_confirm.clear();
		}

		if (pressed(button::circle))
		{
			close_friends_page();
			return;
		}

		if (!pressed(button::cross))
		{
			return;
		}

		const std::string& row = rows[static_cast<size_t>(m_fp_row)];

		if (row == "back")
		{
			close_friends_page();
			return;
		}

		if (row == "delete" && m_rpcn_friends.social.left)
		{
			// (after Delete my profile the row is "Use PS5SX3's server again": no second press, nothing is lost by it)
			emit_social(ui_action::type::social_rejoin);
			m_sounds.push_back(sound::select);
			return;
		}

		if (!ready)
		{
			// (nothing can change while PS5SX3's server is not reached: the page says why)
			m_sounds.push_back(sound::denied);
			return;
		}

		if (row == "picture")
		{
			m_pic_open = true;
			m_pic_tab = 0;
			m_pic_index = std::max(0, m_rpcn_friends.social.me.builtin);
			m_pic_top = 0;
			m_sounds.push_back(sound::open);
		}
		else if (row == "about")
		{
			m_kb_open = true;
			m_kb_text = m_rpcn_friends.social.me.about;
			m_kb_x = 0;
			m_kb_y = 0;
			m_kb_shift = false;
			m_sounds.push_back(sound::open);
		}
		else if (row == "share_trophies" || row == "share_playing" || row == "discord")
		{
			const social_view& s = m_rpcn_friends.social;
			const bool on = row == "share_trophies" ? s.me.shares_trophies : row == "share_playing" ? s.share_playing : s.discord;
			emit_social(ui_action::type::social_switch, row, {}, -1, !on);
			m_sounds.push_back(sound::select);
		}
		else if (row == "delete")
		{
			if (m_friend_confirm != row)
			{
				m_friend_confirm = row;
				m_sounds.push_back(sound::tick);
			}
			else
			{
				m_friend_confirm.clear();
				emit_social(ui_action::type::social_delete);
				m_sounds.push_back(sound::select);
			}
		}
	}

	void ui::close_friends_page()
	{
		m_mode = mode::browse;
		m_fp_page.target = 0.0f;
		m_kb_open = false;
		m_kb_text.clear();
		m_sounds.push_back(sound::back);
	}

	void ui::mark_chat_read()
	{
		const auto it = m_rpcn_friends.chats.find(m_chat_with);

		if (m_chat_with.empty() || it == m_rpcn_friends.chats.end() || chat_unread(it->second) == 0 || m_chat_read_sent == m_chat_with)
		{
			return;
		}

		m_chat_read_sent = m_chat_with;
		ui_action a;
		a.kind = ui_action::type::rpcn_chat_read;
		a.key = m_chat_with;
		m_actions.push_back(std::move(a));
	}

	void ui::send_chat(const std::string& text)
	{
		const std::string clean = chat_clean(text);

		if (clean.empty() || m_chat_with.empty())
		{
			m_sounds.push_back(sound::denied);
			return;
		}

		ui_action a;
		a.kind = ui_action::type::rpcn_chat_send;
		a.key = m_chat_with;
		a.text = clean;
		m_actions.push_back(std::move(a));
		m_sounds.push_back(sound::select);
		m_chat_scroll = 0;
	}

	// The page's controls. The keyboard (Messages' Square, a "Type a message" reply, Add Friend): the direction buttons over the keys (the space
	// bar is the last row), Cross types, Square deletes, Triangle is a space and L2 switches to capitals (the PS5's own keyboard's buttons),
	// Options sends (or sends the request), Circle closes it.
	// Messages: Up and Down choose the conversation (the list), Cross (or Square) types a reply, Right reads the conversation (Up and Down
	// scroll it, Left or Circle go back to the list), Circle goes out. Online Status: Triangle looks again.
	void ui::update_friends_page(int n_up, int n_down, int n_left, int n_right)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };

		if (m_kb_open)
		{
			m_kb_y = (m_kb_y + n_down - n_up + k_chat_key_rows * 4) % k_chat_key_rows;

			if (m_kb_y < k_chat_key_rows - 1)
			{
				m_kb_x = (m_kb_x + n_right - n_left + k_chat_key_columns * 4) % k_chat_key_columns;
			}

			if (n_up || n_down || ((n_left || n_right) && m_kb_y < k_chat_key_rows - 1))
			{
				m_sounds.push_back(sound::tick);
			}

			const size_t limit = m_fp == fp_kind::add ? 16 : m_fp == fp_kind::me ? 140 : k_chat_max_bytes; // (step 2: About me, 140)

			// A character typed in, when it fits: not past the field's limit, no space first or twice in a row, only an RPCN ID's characters
			// in Add Friend's field.
			const auto type_in = [&](const std::string& ch)
			{
				const bool id_char = ch.size() == 1 && ((ch[0] >= 'a' && ch[0] <= 'z') || (ch[0] >= 'A' && ch[0] <= 'Z') || (ch[0] >= '0' && ch[0] <= '9') ||
					ch[0] == '-' || ch[0] == '_');

				if (ch.empty() || m_kb_text.size() + ch.size() > limit || (ch == " " && (m_kb_text.empty() || m_kb_text.back() == ' ')) ||
					(m_fp == fp_kind::add && !id_char))
				{
					return false;
				}

				m_kb_text += ch;
				return true;
			};

			// The last character out (a whole one: a USB keyboard can type more than ASCII).
			const auto erase = [&]()
			{
				while (!m_kb_text.empty())
				{
					const unsigned char c = static_cast<unsigned char>(m_kb_text.back());
					m_kb_text.pop_back();

					if ((c & 0xC0) != 0x80)
					{
						break;
					}
				}
			};

			// (2026-11-22) A USB keyboard's keys (ps5_usb_keyboard.h): characters type, Backspace deletes, Enter and Esc act as Options
			// and Circle below.
			bool usb_accept = false;
			bool usb_back = false;

			if (!m_typed.empty())
			{
				bool typed = false;
				bool refused = false;

				for (const typed_key& k : m_typed)
				{
					if (usb_accept || usb_back)
					{
						break;
					}

					switch (k.type)
					{
					case typed_key::kind::text: (type_in(k.text) ? typed : refused) = true; break;
					case typed_key::kind::backspace:
						if (!m_kb_text.empty())
						{
							erase();
							typed = true;
						}
						break;
					case typed_key::kind::enter: usb_accept = true; break;
					case typed_key::kind::escape: usb_back = true; break;
					default: break; // (the arrows: the field has no cursor)
					}
				}

				m_typed.clear();

				if (typed || refused)
				{
					m_sounds.push_back(typed ? sound::tick : sound::denied);
				}
			}

			// (2026-11-22, the owner: Triangle is the space, as on the PS5's own keyboard; L2 switches to capitals there too)
			if (pressed(button::cross) || pressed(button::triangle))
			{
				std::string ch;

				if (pressed(button::triangle) || m_kb_y == k_chat_key_rows - 1)
				{
					ch = m_fp == fp_kind::add ? std::string() : " ";
				}
				else
				{
					char c = k_chat_keys[static_cast<size_t>(m_kb_y)][static_cast<size_t>(m_kb_x)];
					c = m_kb_shift && c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
					ch = std::string(1, c);
				}

				m_sounds.push_back(type_in(ch) ? sound::tick : sound::denied);
			}
			else if (m_square_repeats > 0 && !m_kb_text.empty())
			{
				// (2026-11-22, the owner: held, Square keeps deleting, after a moment, as the direction buttons repeat)
				for (int i = 0; i < m_square_repeats && !m_kb_text.empty(); i++)
				{
					erase();
				}

				m_sounds.push_back(sound::tick);
			}
			else if (pressed(button::l2))
			{
				m_kb_shift = !m_kb_shift;
				m_sounds.push_back(sound::tick);
			}
			else if (pressed(button::options) || usb_accept)
			{
				if (m_fp == fp_kind::me)
				{
					// PS5SX3 friends step 2: About me (empty takes it off).
					emit_social(ui_action::type::social_about, {}, chat_clean(m_kb_text));
					m_kb_open = false;
					m_sounds.push_back(sound::select);
				}
				else if (m_fp == fp_kind::add)
				{
					// An RPCN ID as RPCS3 takes one, or the keyboard stays and a toast says what one is.
					if (!valid_rpcn_npid(m_kb_text))
					{
						show_toast(formats(language()).rpcn_bad_username, 6.0f);
						m_sounds.push_back(sound::denied);
					}
					else if (!m_rpcn_friends.busy)
					{
						emit_rpcn_friend(ui_action::type::rpcn_friend_add, m_kb_text);
						m_kb_text.clear();
					}
				}
				else
				{
					send_chat(m_kb_text);

					if (!chat_clean(m_kb_text).empty())
					{
						m_kb_text.clear();
						m_kb_open = false;
					}
				}
			}
			else if (pressed(button::circle) || usb_back)
			{
				if (m_fp == fp_kind::add)
				{
					close_friends_page();
				}
				else
				{
					m_kb_open = false;
					m_sounds.push_back(sound::back);
				}
			}

			return;
		}

		// PS5SX3 friends step 2
		if (m_fp == fp_kind::profile)
		{
			update_friend_profile(n_up, n_down);
			return;
		}

		if (m_fp == fp_kind::compare)
		{
			update_compare(n_up, n_down);
			return;
		}

		if (m_fp == fp_kind::me)
		{
			update_my_profile(n_up, n_down, n_left, n_right);
			return;
		}

		if (m_fp == fp_kind::status)
		{
			// (2026-11-22, the owner: "QR + browser") Square: RPCN's live numbers in the PS5's own browser (slow there: the QR code is the main way)
			if (pressed(button::square))
			{
				ui_action a;
				a.kind = ui_action::type::open_browser;
				a.key = k_rpcn_stats_url;
				m_actions.push_back(std::move(a));
				m_sounds.push_back(sound::select);
				show_toast(localize("Opening rpcs3.net/rpcn in the PS5's browser"), 2.4f);
			}

			if (pressed(button::triangle))
			{
				ui_action a;
				a.kind = ui_action::type::rpcn_status;
				m_actions.push_back(std::move(a));
				m_sounds.push_back(sound::tick);
			}
			else if (pressed(button::circle))
			{
				close_friends_page();
			}
			else if (pressed(button::cross))
			{
				// (2026-11-22) on a game you have: to it in the Game column; otherwise back, as before
				const std::vector<int> owned = status_games();

				if (m_status_row >= 0 && m_status_row < static_cast<int>(owned.size()))
				{
					m_sounds.push_back(sound::select);
					go_to_game(owned[static_cast<size_t>(m_status_row)]);
				}
				else
				{
					close_friends_page();
				}
			}

			// (2026-11-22) Up and Down: the rows of games you have (none focused at first: Up from the first lets go)
			if (n_down || n_up)
			{
				const int count = static_cast<int>(status_games().size());
				const int before = m_status_row;
				m_status_row = count == 0 ? -1 : std::clamp(m_status_row + n_down - n_up, -1, count - 1);

				if (m_status_row != before)
				{
					m_sounds.push_back(sound::tick);
				}
			}

			return;
		}

		// (2026-11-22) Friends' Settings: Up and Down, Cross does the row's (shares_activate), Circle goes back.
		if (m_fp == fp_kind::shares)
		{
			const std::vector<share_row> rows = share_rows();
			const int before = m_fp_row;
			m_fp_row = std::clamp(m_fp_row + n_down - n_up, 0, std::max(0, static_cast<int>(rows.size()) - 1));

			if (m_fp_row != before)
			{
				m_sounds.push_back(sound::tick);
			}

			if (pressed(button::circle))
			{
				close_friends_page();
			}
			else if (pressed(button::cross) && m_fp_row < static_cast<int>(rows.size()))
			{
				shares_activate(rows[static_cast<size_t>(m_fp_row)]);
			}

			return;
		}

		// (2026-11-22) What's New: Up and Down, Cross opens the friend's profile, Circle goes back.
		if (m_fp == fp_kind::feed)
		{
			const std::vector<feed_item>& feed = m_rpcn_friends.feed;
			const int before = m_fp_row;
			m_fp_row = std::clamp(m_fp_row + n_down - n_up, 0, std::max(0, static_cast<int>(feed.size()) - 1));

			if (m_fp_row != before)
			{
				m_sounds.push_back(sound::tick);
			}

			if (pressed(button::circle))
			{
				close_friends_page();
			}
			else if (pressed(button::cross) && m_fp_row < static_cast<int>(feed.size()))
			{
				const std::string name = feed[static_cast<size_t>(m_fp_row)].name;

				if (find_friend(name))
				{
					open_friends_page(fp_kind::profile, name);
				}
				else
				{
					m_sounds.push_back(sound::denied);
				}
			}

			return;
		}

		// (2026-11-22, the owner: "Join and invite") Game Invites: Up and Down, Cross starts the game (one you have) with the invite, Square
		// takes the invite off the list, Circle goes back.
		if (m_fp == fp_kind::invites)
		{
			std::vector<game_invite>& inv = m_rpcn_friends.invites;
			const int before = m_fp_row;
			m_fp_row = std::clamp(m_fp_row + n_down - n_up, 0, std::max(0, static_cast<int>(inv.size()) - 1));

			if (m_fp_row != before)
			{
				m_sounds.push_back(sound::tick);
			}

			if (pressed(button::circle))
			{
				close_friends_page();
			}
			else if (pressed(button::square) && m_fp_row < static_cast<int>(inv.size()))
			{
				ui_action a;
				a.kind = ui_action::type::rpcn_invite_drop;
				a.key = std::to_string(inv[static_cast<size_t>(m_fp_row)].id);
				m_actions.push_back(std::move(a));
				inv.erase(inv.begin() + m_fp_row); // (at once; the launcher's list follows)
				m_fp_row = std::max(0, std::min(m_fp_row, static_cast<int>(inv.size()) - 1));
				m_sounds.push_back(sound::select);

				if (inv.empty())
				{
					close_friends_page();
				}
			}
			else if (pressed(button::cross) && m_fp_row < static_cast<int>(inv.size()))
			{
				const game_invite it = inv[static_cast<size_t>(m_fp_row)];
				const int g = invite_game(it);

				if (g < 0)
				{
					show_toast(localize("You don't have this game in PS5SX3."), 4.0f);
					m_sounds.push_back(sound::denied);
				}
				else
				{
					// The game in the Game column, started as its own item starts it; the invite goes with it.
					go_to_game(g);
					start_launch();

					if (m_mode == mode::launching)
					{
						ui_action a;
						a.kind = ui_action::type::rpcn_invite_accept;
						a.key = std::to_string(it.id);
						a.text = (*m_games)[static_cast<size_t>(g)].title_id;
						a.game = g;
						m_actions.push_back(std::move(a));
					}
				}
			}

			return;
		}

		// (2026-11-22) Players Met: Up and Down, Cross sends a friend request (not to a friend, nor twice), Circle goes back.
		if (m_fp == fp_kind::met)
		{
			const std::vector<met_player>& met = m_rpcn_friends.met;
			const int before = m_fp_row;
			m_fp_row = std::clamp(m_fp_row + n_down - n_up, 0, std::max(0, static_cast<int>(met.size()) - 1));

			if (m_fp_row != before)
			{
				m_sounds.push_back(sound::tick);
			}

			if (pressed(button::circle))
			{
				close_friends_page();
			}
			else if (pressed(button::cross) && m_fp_row < static_cast<int>(met.size()))
			{
				const std::string& name = met[static_cast<size_t>(m_fp_row)].name;
				const bool sent = std::find(m_rpcn_friends.sent.begin(), m_rpcn_friends.sent.end(), name) != m_rpcn_friends.sent.end();

				if (find_friend(name) || sent || m_rpcn_friends.busy)
				{
					m_sounds.push_back(sound::denied);
				}
				else
				{
					emit_rpcn_friend(ui_action::type::rpcn_friend_add, name);
					m_sounds.push_back(sound::select);
				}
			}

			return;
		}

		if (m_fp == fp_kind::add)
		{
			if (pressed(button::cross))
			{
				m_kb_open = true;
				m_sounds.push_back(sound::open);
			}
			else if (pressed(button::circle))
			{
				close_friends_page();
			}

			return;
		}

		// Messages. (2026-11-22, the owner: no quick replies: Cross types a reply; Right reads the conversation, Up and Down scroll it.)
		const std::vector<std::string> names = chat_names();

		// (2026-11-22) A USB keyboard here: Enter opens the keyboard for a reply, and so does a character (it stays in m_typed: the keyboard
		// types it on its first frame); Esc is Circle.
		bool key_open = false;
		bool key_back = false;

		// (the arrows first: the direction buttons' moves; then the first key left says what to open or leave)
		for (auto k = m_typed.begin(); k != m_typed.end();)
		{
			const typed_key::kind t = k->type;

			if (t != typed_key::kind::up && t != typed_key::kind::down && t != typed_key::kind::left && t != typed_key::kind::right)
			{
				++k;
				continue;
			}

			(t == typed_key::kind::up ? n_up : t == typed_key::kind::down ? n_down : t == typed_key::kind::left ? n_left : n_right)++;
			k = m_typed.erase(k);
		}

		if (!m_typed.empty())
		{
			const typed_key::kind first = m_typed.front().type;
			key_open = first == typed_key::kind::text || first == typed_key::kind::enter;
			key_back = first == typed_key::kind::escape;

			if (first != typed_key::kind::text)
			{
				m_typed.erase(m_typed.begin());
			}

			if (!key_open)
			{
				m_typed.clear();
			}
		}

		if (!m_chat_reply)
		{
			int row = 0;

			for (size_t i = 0; i < names.size(); i++)
			{
				row = names[i] == m_chat_with ? static_cast<int>(i) : row;
			}

			const int next = std::clamp(row + n_down - n_up, 0, std::max(0, static_cast<int>(names.size()) - 1));

			if (!names.empty() && (next != row || m_chat_with.empty()))
			{
				m_chat_with = names[static_cast<size_t>(next)];
				m_chat_scroll = 0;
				m_chat_read_sent.clear();
				m_sounds.push_back(sound::tick);
			}

			if ((pressed(button::cross) || pressed(button::square) || key_open) && !m_chat_with.empty())
			{
				m_kb_open = true;
				m_sounds.push_back(sound::open);
			}
			else if (n_right && !m_chat_with.empty())
			{
				m_chat_reply = true;
				m_sounds.push_back(sound::tick);
			}
			else if (pressed(button::circle) || key_back)
			{
				close_friends_page();
				return;
			}
		}
		else
		{
			const auto it = m_rpcn_friends.chats.find(m_chat_with);
			const int count = it == m_rpcn_friends.chats.end() ? 0 : static_cast<int>(it->second.size());
			const int scroll = std::clamp(m_chat_scroll + n_up - n_down, 0, std::max(0, count - 1));

			if (scroll != m_chat_scroll)
			{
				m_sounds.push_back(sound::tick);
			}

			m_chat_scroll = scroll;

			if (pressed(button::cross) || pressed(button::square) || key_open)
			{
				m_kb_open = true;
				m_sounds.push_back(sound::open);
			}
			else if (pressed(button::circle) || n_left || key_back)
			{
				m_chat_reply = false;
				m_sounds.push_back(sound::back);
			}
		}

		mark_chat_read();
	}

	// A friend's picture: until profiles have their own (a server of PS5SX3's: the design's step 2), the name's first letter on a colour of its
	// own (the name's hash picks it: the same on every console), with the online dot at its corner.
	// PS5SX3 friends step 2: the built-in pictures (k_builtin_avatars, "builtin:<n>"): one of eight colours and one of four marks drawn with the
	// painter's shapes (a ring, a square, a plus, three dots).
	void ui::draw_builtin_avatar(painter& p, int n, const rect& r)
	{
		static constexpr unsigned k_tones[][2] = {{0x4f7cff, 0x1b3f9a}, {0xff7a59, 0xa3271b}, {0x45d483, 0x13693b}, {0xb072ff, 0x4b1f8f},
			{0x2fc4d8, 0x0d5f6b}, {0xffd36b, 0xb0711a}, {0xff6fae, 0x8f1f55}, {0x9aa3ad, 0x3b4249}};
		const auto& tone = k_tones[static_cast<size_t>(n % 8)];
		const float radius = r.w * 0.14f;
		p.gradient(r, radius, hex(tone[0]), hex(tone[1]));
		const color ink(1, 1, 1, 0.92f);
		const float s = r.w * 0.5f;      // the mark's size
		const float sw = std::max(2.0f, r.w * 0.06f);

		switch (n / 8)
		{
		case 0:
			p.arc(r.cx(), r.cy(), s * 0.42f, sw, 0.0f, 6.2831853f, ink);
			break;
		case 1:
			p.outline({r.cx() - s * 0.4f, r.cy() - s * 0.4f, s * 0.8f, s * 0.8f}, s * 0.08f, sw, ink);
			break;
		case 2:
			p.fill({r.cx() - sw * 0.5f, r.cy() - s * 0.45f, sw, s * 0.9f}, sw * 0.5f, ink);
			p.fill({r.cx() - s * 0.45f, r.cy() - sw * 0.5f, s * 0.9f, sw}, sw * 0.5f, ink);
			break;
		default:
			for (int k = -1; k <= 1; k++)
			{
				const float d = s * 0.22f;
				p.fill({r.cx() + static_cast<float>(k) * s * 0.36f - d * 0.5f, r.cy() - d * 0.5f, d, d}, d * 0.5f, ink);
			}
			break;
		}
	}

	void ui::draw_avatar(painter& p, const std::string& name, const rect& r, float grow, int online)
	{
		static constexpr unsigned k_tones[][2] = {{0x4f7cff, 0x1b3f9a}, {0xff7a59, 0xa3271b}, {0x45d483, 0x13693b}, {0xb072ff, 0x4b1f8f},
			{0x2fc4d8, 0x0d5f6b}, {0xffd36b, 0xb0711a}, {0xff6fae, 0x8f1f55}, {0x7ee06a, 0x2d6b1d}};
		uint32_t h = 2166136261u;

		for (const char c : name)
		{
			h = (h ^ static_cast<unsigned char>(lower(std::string(1, c))[0])) * 16777619u;
		}

		const auto& tone = k_tones[h % (sizeof(k_tones) / sizeof(k_tones[0]))];
		const float radius = r.w * 0.14f;

		if (grow > 0.01f)
		{
			p.shadow(r, radius, 30.0f, color(1, 1, 1, 0.35f * grow));
		}

		p.shadow(r, radius, 14.0f, color(0, 0, 0, 0.30f), 0.0f, 6.0f);

		// PS5SX3 friends step 2: the player's picture from PS5SX3's server (yours, or a friend's): their own, a built-in one, else the letter.
		const friend_profile* prof = nullptr;

		if (const auto it = m_rpcn_friends.profiles.find(name); it != m_rpcn_friends.profiles.end())
		{
			prof = &it->second;
		}
		else if (name == (m_rpcn_friends.account.empty() ? m_rpcn_npid : m_rpcn_friends.account))
		{
			prof = &m_rpcn_friends.social.me;
		}

		float fade = 0.0f;
		const texture* pic = prof && !prof->picture.empty() ? m_art.icons().get(prof->picture, 256, &fade) : nullptr;

		if (prof && prof->builtin >= 0 && !pic)
		{
			draw_builtin_avatar(p, prof->builtin, r);
		}
		else
		{
			p.gradient(r, radius, hex(tone[0]), hex(tone[1]));
			const std::string letter = name.empty() ? std::string("?") : upper(name.substr(0, 1));
			p.text_mid(face::display_bold, letter, r.cx(), r.cy() + r.h * 0.02f, r.h * 0.52f, color(1, 1, 1, 0.95f * (1.0f - fade)), align::center);
		}

		if (pic)
		{
			p.picture(pic, r, radius, color(1, 1, 1, ease_out_cubic(fade)));
		}

		if (online >= 0)
		{
			const float d = std::max(12.0f, r.w * 0.22f);
			const rect dot{r.right() - d * 0.72f, r.bottom() - d * 0.72f, d, d};
			p.fill({dot.x - 3.0f, dot.y - 3.0f, d + 6.0f, d + 6.0f}, d * 0.5f + 3.0f, color(0.16f, 0.17f, 0.20f, 1.0f));
			p.fill(dot, d * 0.5f, online ? color(0.62f, 0.91f, 0.74f, 1.0f) : color(1, 1, 1, 0.32f));
		}
	}

	// The page: it slides in from the right and fades in, as the others do; its header, then Messages, Add Friend or Online Status.
	void ui::draw_friends_page(painter& p, float open)
	{
		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		p.push_alpha(smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));

		switch (m_fp)
		{
		case fp_kind::chat:
			draw_page_header(p, -1, xi_message, localize("Messages"), localize("Short messages between you and your RPCN friends."), dx);
			draw_chat(p, dx);
			break;
		case fp_kind::add:
			draw_page_header(p, -1, xi_add, localize("Add Friend"), localize("Type their RPCN ID: they get a friend request."), dx);
			draw_add_friend(p, dx);
			break;
		case fp_kind::status:
			draw_page_header(p, -1, xi_signal, localize("Online Status"), localize("RPCN, your friends online, and what PS5SX3 players play now."), dx);
			draw_online_status(p, dx);
			break;
		case fp_kind::profile:
			draw_friend_profile(p, dx);
			break;
		case fp_kind::compare:
			draw_compare(p, dx);
			break;
		case fp_kind::me:
			draw_my_profile(p, dx);
			break;
		case fp_kind::shares:
			draw_page_header(p, m_games && m_shares_index >= 0 && m_shares_index < static_cast<int>(m_games->size()) &&
				(*m_games)[static_cast<size_t>(m_shares_index)].key == m_shares_key ? m_shares_index : -1, xi_gear, localize("Friends' Settings"), m_shares_game, dx);
			draw_shares(p, dx);
			break;
		case fp_kind::feed:
			draw_page_header(p, -1, xi_bell, localize("What's New"), localize("Your friends' latest trophies. Cross opens their profile."), dx);
			draw_feed(p, dx);
			break;
		case fp_kind::met:
			draw_page_header(p, -1, xi_users, localize("Players Met"), localize("People from your online games. Cross sends them a friend request."), dx);
			draw_met(p, dx);
			break;
		case fp_kind::invites:
			draw_page_header(p, -1, xi_game, localize("Game Invites"), localize("Your friends' invites to their games. Cross starts the game and joins them."), dx);
			draw_invites(p, dx);
			break;
		}

		p.pop_alpha();
	}

	// PS5SX3 friends step 2: a profile's head: the picture (big), the name, what they are doing, About me.
	void ui::draw_profile_head(painter& p, const std::string& name, const friend_profile* prof, float dx)
	{
		const rect pic{k_page_x + dx, 96.0f, 144.0f, 144.0f};
		const rpcn_friend* f = find_friend(name);
		draw_avatar(p, name, pic, 0.0f, f ? (f->online ? 1 : 0) : -1);
		const float tx = pic.right() + 28.0f;
		const float tw = m_width - tx - 140.0f;
		p.text_mid(face::display_bold, p.fit(face::display_bold, name, 34.0f, tw), tx, pic.y + 24.0f, 34.0f, k_text_hi);
		float y = pic.y + 66.0f;

		if (f)
		{
			color c;
			const std::string line = friend_line(*f, c);
			p.text_mid(face::medium, p.fit(face::medium, line, 21.0f, tw), tx, y, 21.0f, c);
			y += 34.0f;
		}

		if (prof && !prof->about.empty())
		{
			for (const std::string& l : p.wrap(face::regular, prof->about, 21.0f, std::min(tw, 1100.0f), 2))
			{
				p.text_mid(face::regular, l, tx, y, 21.0f, color(1, 1, 1, 0.86f));
				y += 30.0f;
			}
		}
	}

	// A friend's profile: the head, the rows (Send Message, Compare Trophies when you have one of their games, Remove Friend, Block, Back), and
	// their trophies at the right when they share them: the level, what is earned, the latest games with their progress.
	void ui::draw_friend_profile(painter& p, float dx)
	{
		const auto it = m_rpcn_friends.profiles.find(m_fp_friend);
		const friend_profile* prof = it == m_rpcn_friends.profiles.end() ? nullptr : &it->second;
		draw_profile_head(p, m_fp_friend, prof, dx);

		const std::vector<std::string> rows = profile_rows();
		const float x0 = k_page_x + dx;
		const float y0 = 300.0f;

		for (size_t i = 0; i < rows.size(); i++)
		{
			const rect row{x0, y0 + static_cast<float>(i) * 54.0f, 780.0f, 54.0f};
			const bool focused = static_cast<int>(i) == m_fp_row;
			const std::string& id = rows[i];

			if (focused)
			{
				draw_page_focus(p, row);
			}

			const char* label = id == "message" ? "Send Message" : id == "compare" ? "Compare Trophies" : id == "remove" ? "Remove Friend" : id == "block" ? "Block" : "Back";
			const std::string text = m_friend_confirm == id ? localize("Press again to confirm") : localize(label);
			p.text_mid(focused ? face::display_bold : face::semibold, text, row.x + 28.0f, row.cy(), 24.0f, m_friend_confirm == id ? k_amber : k_text_hi);

			if (id == "message")
			{
				if (const auto ch = m_rpcn_friends.chats.find(m_fp_friend); ch != m_rpcn_friends.chats.end() && chat_unread(ch->second))
				{
					p.text_mid(face::medium, format_text(plural(language(), formats(language()).count_new, chat_unread(ch->second)), static_cast<int>(chat_unread(ch->second))), row.right() - 28.0f, row.cy(), 20.0f, k_amber, align::right);
				}
			}
			else if (id == "compare")
			{
				p.text_mid(face::medium, k_right, row.right() - 28.0f, row.cy(), 26.0f, color(1, 1, 1, 0.70f), align::right);
			}
		}

		// (2026-11-22) their play time, under the rows (with the trophies: shared or not together)
		if (prof && prof->shares_trophies && m_rpcn_friends.social.state == social_view::phase::ready)
		{
			draw_play_time(p, *prof, x0 + 28.0f, y0 + static_cast<float>(rows.size()) * 54.0f + 46.0f, 724.0f, "Play time");
		}

		// The trophies' card.
		const rect card{1060.0f + dx, y0, 700.0f, 470.0f};
		p.shadow(card, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
		p.fill(card, 18.0f, color(0.078f, 0.086f, 0.106f, 0.86f));
		p.outline(card, 18.0f, 1.0f, color(1, 1, 1, 0.14f));
		float y = card.y + 40.0f;
		p.text_mid(face::medium, localize("Trophies"), card.x + 28.0f, y, 19.0f, color(1, 1, 1, 0.6f));

		if (m_rpcn_friends.social.state != social_view::phase::ready)
		{
			// (off: not signed in yet, Appear offline, or the profile deleted; the last says how to come back)
			const social_view& s = m_rpcn_friends.social;
			const char* why = s.state == social_view::phase::failed ? "PS5SX3's server could not be reached." :
				s.state == social_view::phase::signing_in ? "Signing in…" :
				s.left ? "You deleted your profile from PS5SX3's server: My profile > Use PS5SX3's server again." : "Not signed in to PS5SX3's server.";
			float ly = y + 50.0f;

			for (const std::string& l : p.wrap(face::medium, localize(why), 20.0f, card.w - 56.0f, 3))
			{
				p.text_mid(face::medium, l, card.x + 28.0f, ly, 20.0f, k_text_mid);
				ly += 30.0f;
			}

			return;
		}

		if (!prof || !prof->shares_trophies || prof->trophies.empty())
		{
			const std::string why = !prof ? localize("No profile on PS5SX3's server yet.") : localize("Their trophies are not shared.");
			p.text_mid(face::medium, why, card.x + 28.0f, y + 50.0f, 20.0f, k_text_mid);
			return;
		}

		draw_trophy_summary(p, prof->trophies, card.x + 28.0f, y + 48.0f, card.w - 56.0f, 5);
	}

	// ---- (2026-11-22, the owner: "Friends' game settings") ----

	void ui::open_shares(const game_entry& g, int index)
	{
		if (m_shares_key != g.key)
		{
			m_shares_undo.reset();
		}

		m_shares_key = g.key;
		m_shares_title_id = g.title_id;
		m_shares_game = g.title;
		m_shares_index = index;
		open_friends_page(fp_kind::shares, {});
		m_fp_row = 0;
		ui_action a;
		a.kind = ui_action::type::social_shares;
		a.key = g.title_id;
		m_actions.push_back(std::move(a));
	}

	std::map<std::string, std::string> ui::my_shareable() const
	{
		const game_state* st = m_state.find(m_shares_key);
		return st ? shareable_options(st->options, game_option_defs()) : std::map<std::string, std::string>{};
	}

	// Whether Cross does something on a row (shares_activate's refusals): Share with nothing set or with what is shared already, a friend's that
	// are the game's already (or have nothing this build takes) do nothing.
	bool ui::share_row_acts(const share_row& row) const
	{
		const rpcn_friends_view& v = m_rpcn_friends;
		const std::vector<option_def>& defs = game_option_defs();

		if (row.k == share_row::kind::share)
		{
			const std::map<std::string, std::string> mine = my_shareable();
			return !(v.shares_mine && shareable_options(v.shares_mine->options, defs) == mine);
		}

		if (row.k == share_row::kind::friend_entry)
		{
			const std::map<std::string, std::string> theirs = row.index < v.shares.size() ? shareable_options(v.shares[row.index].options, defs) :
				std::map<std::string, std::string>{};
			return row.index < v.shares.size() && theirs != my_shareable();
		}

		return true;
	}

	std::vector<ui::share_row> ui::share_rows() const
	{
		const rpcn_friends_view& v = m_rpcn_friends;
		const bool here = v.shares_title == m_shares_title_id && !v.shares_loading;
		std::vector<share_row> rows;

		if (m_shares_undo)
		{
			rows.push_back({share_row::kind::undo, 0});
		}

		rows.push_back({share_row::kind::share, 0});

		if (here && v.shares_mine)
		{
			rows.push_back({share_row::kind::stop, 0});
		}

		for (size_t i = 0; here && i < v.shares.size(); i++)
		{
			rows.push_back({share_row::kind::friend_entry, i});
		}

		return rows;
	}

	// Cross on a row: Undo puts back what the game had before a friend's were taken; Share sends yours (not when nothing is set, nor when they
	// are shared as they are); Stop sharing takes them off the server; a friend's: the game takes them (all its options: theirs, the rest on
	// Game default), the first time keeping what it had for Undo.
	void ui::shares_activate(const share_row& row)
	{
		const rpcn_friends_view& v = m_rpcn_friends;
		const std::vector<option_def>& defs = game_option_defs();
		const std::map<std::string, std::string> mine = my_shareable();
		const auto send = [&](std::string text)
		{
			ui_action a;
			a.kind = ui_action::type::social_share;
			a.key = m_shares_title_id;
			a.text = std::move(text);
			m_actions.push_back(std::move(a));
			m_sounds.push_back(sound::select);
		};

		if (v.shares_loading)
		{
			m_sounds.push_back(sound::denied);
			return;
		}

		switch (row.k)
		{
		case share_row::kind::undo:
		{
			m_state.game(m_shares_key).options = *m_shares_undo;
			m_state.touch();
			m_shares_undo.reset();
			m_fp_row = 0;
			show_toast(localize("Your own settings are back"), 2.0f);
			m_sounds.push_back(sound::select);
			break;
		}
		case share_row::kind::share:
			if (v.shares_mine && shareable_options(v.shares_mine->options, defs) == mine)
			{
				m_sounds.push_back(sound::denied);
			}
			else
			{
				// (every option on Game default: "\n", which the launcher reads as no options; "" is Stop sharing)
				send(mine.empty() ? std::string("\n") : options_text(mine));
			}

			break;
		case share_row::kind::stop:
			send({});
			break;
		case share_row::kind::friend_entry:
		{
			if (row.index >= v.shares.size())
			{
				break;
			}

			const shared_settings& s = v.shares[row.index];
			std::map<std::string, std::string> theirs = shareable_options(s.options, defs);
			game_state& st = m_state.game(m_shares_key);

			if (theirs == shareable_options(st.options, defs)) // (theirs may be none: every option on Game default)
			{
				m_sounds.push_back(sound::denied);
				break;
			}

			if (!m_shares_undo)
			{
				m_shares_undo = st.options;
				m_fp_row++; // (Undo comes first now: on the same friend)
			}

			st.options = std::move(theirs);
			m_state.touch();
			show_toast(s.name + localize("'s settings are on for this game"), 2.4f);
			m_sounds.push_back(sound::select);
			break;
		}
		}
	}

	void ui::draw_shares(painter& p, float dx)
	{
		const rpcn_friends_view& v = m_rpcn_friends;
		const std::vector<option_def>& defs = game_option_defs();
		const std::vector<share_row> rows = share_rows();
		const std::map<std::string, std::string> mine = my_shareable();
		const auto tr = [this](const std::string& s) { return localize(s); };
		const auto words = [&](const std::map<std::string, std::string>& o)
		{
			const std::string w = options_words(shareable_options(o, defs), defs, tr);
			return w.empty() ? localize("Every option on Game default") : w;
		};
		const color green(0.62f, 0.91f, 0.74f, 0.96f);
		const float x0 = k_page_x + dx;
		float y = 290.0f;
		constexpr int k_shown = 7;
		const int top = std::clamp(m_fp_row - k_shown / 2, 0, std::max(0, static_cast<int>(rows.size()) - k_shown));

		for (int i = top; i < static_cast<int>(rows.size()) && i < top + k_shown; i++)
		{
			const share_row& r = rows[static_cast<size_t>(i)];
			const rect row{x0, y, 1180.0f, 76.0f};
			const bool focused = i == m_fp_row;
			std::string name, line, state;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			switch (r.k)
			{
			case share_row::kind::undo:
				name = localize("Back to your own settings");
				line = words(*m_shares_undo);
				break;
			case share_row::kind::share:
				name = localize(v.shares_mine ? "Share my settings again" : "Share my settings with friends");
				line = words(mine); // ("Every option on Game default" when nothing is set: shared as such)
				state = !v.shares_mine ? std::string() : shareable_options(v.shares_mine->options, defs) == mine ? localize("Shared") :
					localize("Changed since you shared them");
				break;
			case share_row::kind::stop:
				name = localize("Stop sharing");
				line = localize("Your friends will no longer see your settings for this game");
				break;
			case share_row::kind::friend_entry:
			{
				const shared_settings& s = v.shares[r.index];
				const game_state* st = m_state.find(m_shares_key);
				name = s.name;
				line = ago_text(s.updated) + "  \xC2\xB7  " + words(s.options);
				state = st && shareable_options(s.options, defs) == shareable_options(st->options, defs) ? localize("In use") : std::string();
				break;
			}
			}

			if (r.k == share_row::kind::friend_entry)
			{
				draw_avatar(p, name, {row.x + 20.0f, row.y + 10.0f, 56.0f, 56.0f}, 0.0f, -1);
			}
			else
			{
				draw_xmb_icon(p, r.k == share_row::kind::share ? xi_users : xi_gear, row.x + 48.0f, row.cy(), 40.0f, color(1, 1, 1, 0.86f));
			}

			p.text_mid(focused ? face::display_bold : face::semibold, name, row.x + 96.0f, row.y + 26.0f, 24.0f, k_text_hi);
			p.text_mid(face::medium, p.fit(face::medium, line, 19.0f, state.empty() ? 1040.0f : 820.0f), row.x + 96.0f, row.y + 54.0f, 19.0f, k_text_mid);

			if (!state.empty())
			{
				p.text_mid(face::semibold, state, row.right() - 28.0f, row.cy(), 20.0f, green, align::right);
			}

			y += 80.0f;
		}

		const bool here = v.shares_title == m_shares_title_id;
		const std::string note = !here || v.shares_loading ? localize("Asking PS5SX3's server for your friends' settings...") :
			v.shares_failed ? localize("PS5SX3's server could not be reached. Try again later.") :
			v.shares.empty() ? localize("None of your friends shared settings for this game yet.") : std::string();

		if (!note.empty())
		{
			p.text_mid(face::medium, note, x0 + 24.0f, y + 30.0f, 21.0f, k_text_mid);
		}
	}

	// (2026-11-22) What's New: each friend's game by its latest trophy: their picture, name and the game, how far they are ("34 of 71
	// earned", Platinum) and when; the game's picture at the right.
	void ui::draw_feed(painter& p, float dx)
	{
		const std::vector<feed_item>& feed = m_rpcn_friends.feed;
		const float x0 = k_page_x + dx;
		float y = 290.0f;
		const lang l = language();
		const lang_formats& f = formats(l);

		if (feed.empty())
		{
			p.text_mid(face::medium, localize("No trophies from your friends yet."), x0, y + 30.0f, 22.0f, k_text_mid);
			return;
		}

		constexpr int k_shown = 8;
		const int top = std::clamp(m_fp_row - k_shown / 2, 0, std::max(0, static_cast<int>(feed.size()) - k_shown));

		for (int i = top; i < static_cast<int>(feed.size()) && i < top + k_shown; i++)
		{
			const feed_item& it = feed[static_cast<size_t>(i)];
			const rect row{x0, y, 1180.0f, 76.0f};
			const bool focused = i == m_fp_row;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			draw_avatar(p, it.name, {row.x + 20.0f, row.y + 10.0f, 56.0f, 56.0f}, 0.0f, -1);
			const rect badge{row.right() - 20.0f - 96.0f, row.cy() - 27.0f, 96.0f, 54.0f};
			draw_game_badge(p, badge, it.title, game_by({}, it.title));
			const float tw = badge.x - 24.0f - (row.x + 96.0f);
			p.text_mid(focused ? face::display_bold : face::semibold, p.fit(face::semibold, it.name + "  \xC2\xB7  " + it.title, 23.0f, tw), row.x + 96.0f,
				row.y + 26.0f, 23.0f, k_text_hi);
			std::string line = format_text(plural(l, f.trophies_earned, it.earned), it.earned, it.total);

			if (it.platinum)
			{
				line += "  \xC2\xB7  " + localize("Platinum");
			}

			line += "  \xC2\xB7  " + ago_text(it.last);
			p.text_mid(face::medium, p.fit(face::medium, line, 19.0f, tw), row.x + 96.0f, row.y + 54.0f, 19.0f,
				it.platinum ? color(0.80f, 0.85f, 1.0f, 0.95f) : k_text_mid);
			y += 80.0f;
		}
	}

	// (2026-11-22, the owner: "Join and invite") an invite's game in your library: by its title ID (PS5SX3 learnt its communication ID), by
	// its trophies (their set has the same ID), or by its name; -1 when you don't have it.
	int ui::invite_game(const game_invite& it) const
	{
		if (const int g = game_by(it.title_id, it.game); g >= 0)
		{
			return g;
		}

		if (!m_games || it.comid.empty())
		{
			return -1;
		}

		for (const auto& [key, sets] : m_trophies)
		{
			for (const trophy_set& s : sets)
			{
				if (s.id != it.comid)
				{
					continue;
				}

				for (size_t i = 0; i < m_games->size(); i++)
				{
					if ((*m_games)[i].key == key)
					{
						return static_cast<int>(i);
					}
				}
			}
		}

		return -1;
	}

	// (2026-11-22) Game Invites: each friend's picture, name and game, and when; the game's picture at the right; whether Cross can start it.
	void ui::draw_invites(painter& p, float dx)
	{
		const std::vector<game_invite>& inv = m_rpcn_friends.invites;
		const float x0 = k_page_x + dx;
		float y = 290.0f;

		if (inv.empty())
		{
			p.text_mid(face::medium, localize("No invites right now."), x0, y + 30.0f, 22.0f, k_text_mid);
			return;
		}

		constexpr int k_shown = 8;
		const int top = std::clamp(m_fp_row - k_shown / 2, 0, std::max(0, static_cast<int>(inv.size()) - k_shown));

		for (int i = top; i < static_cast<int>(inv.size()) && i < top + k_shown; i++)
		{
			const game_invite& it = inv[static_cast<size_t>(i)];
			const rect row{x0, y, 1180.0f, 76.0f};
			const bool focused = i == m_fp_row;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			const int g = invite_game(it);
			const std::string game = !it.game.empty() ? it.game : g >= 0 ? (*m_games)[static_cast<size_t>(g)].title : localize("A game");
			draw_avatar(p, it.name, {row.x + 20.0f, row.y + 10.0f, 56.0f, 56.0f}, 0.0f, -1);
			const rect badge{row.right() - 20.0f - 96.0f, row.cy() - 27.0f, 96.0f, 54.0f};
			draw_game_badge(p, badge, game, g);
			const float tw = badge.x - 24.0f - (row.x + 96.0f);
			p.text_mid(focused ? face::display_bold : face::semibold, p.fit(face::semibold, it.name + "  \xC2\xB7  " + game, 23.0f, tw), row.x + 96.0f,
				row.y + 26.0f, 23.0f, k_text_hi);
			const std::string line = (g >= 0 ? localize("Cross starts the game and joins them") : localize("You don't have this game in PS5SX3.")) +
				"  \xC2\xB7  " + ago_text(it.time);
			p.text_mid(face::medium, p.fit(face::medium, line, 19.0f, tw), row.x + 96.0f, row.y + 54.0f, 19.0f,
				g >= 0 ? color(0.62f, 0.91f, 0.74f, 0.96f) : k_text_mid);
			y += 80.0f;
		}
	}

	// (2026-11-22) Players Met: each one's picture, name, the game and when; at the right, whether they are your friend or asked already.
	void ui::draw_met(painter& p, float dx)
	{
		const std::vector<met_player>& met = m_rpcn_friends.met;
		const float x0 = k_page_x + dx;
		float y = 290.0f;

		if (met.empty())
		{
			p.text_mid(face::medium, localize("No one yet: the players of your online games show up here."), x0, y + 30.0f, 22.0f, k_text_mid);
			return;
		}

		constexpr int k_shown = 8;
		const int top = std::clamp(m_fp_row - k_shown / 2, 0, std::max(0, static_cast<int>(met.size()) - k_shown));

		for (int i = top; i < static_cast<int>(met.size()) && i < top + k_shown; i++)
		{
			const met_player& m = met[static_cast<size_t>(i)];
			const rect row{x0, y, 1180.0f, 76.0f};
			const bool focused = i == m_fp_row;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			draw_avatar(p, m.name, {row.x + 20.0f, row.y + 10.0f, 56.0f, 56.0f}, 0.0f, -1);
			p.text_mid(focused ? face::display_bold : face::semibold, m.name, row.x + 96.0f, row.y + 26.0f, 24.0f, k_text_hi);
			const std::string where = (m.game.empty() ? std::string() : m.game + "  ·  ") + ago_text(m.time);
			p.text_mid(face::medium, p.fit(face::medium, where, 19.0f, 760.0f), row.x + 96.0f, row.y + 54.0f, 19.0f, k_text_mid);
			const bool sent = std::find(m_rpcn_friends.sent.begin(), m_rpcn_friends.sent.end(), m.name) != m_rpcn_friends.sent.end();
			const std::string state = find_friend(m.name) ? localize("Your friend") : sent ? localize("Request sent") : std::string();

			if (!state.empty())
			{
				p.text_mid(face::semibold, state, row.right() - 28.0f, row.cy(), 20.0f, color(0.62f, 0.91f, 0.74f, 0.96f), align::right);
			}

			y += 80.0f;
		}
	}

	// (2026-11-22) A game's line about friends: playing it now (their presence), else have played it (their shared trophies); "" for none.
	std::string ui::friends_play_line(const game_entry& g) const
	{
		if (m_rpcn_friends.state != rpcn_friends_view::phase::ready)
		{
			return {};
		}

		std::vector<std::string> ids;

		if (const auto it = m_trophies.find(g.key); it != m_trophies.end())
		{
			for (const trophy_set& s : it->second)
			{
				ids.push_back(s.id);
			}
		}

		const friends_play fp = friends_playing(m_rpcn_friends, g.title, ids);
		const auto said = [&](const std::vector<std::string>& v, const char* one, const char* many)
		{
			return v.size() == 1 ? v[0] + " " + localize(one) :
				v[0] + " " + localize("and") + " " + std::to_string(v.size() - 1) + " " + localize("more") + " " + localize(many);
		};

		return !fp.now.empty() ? said(fp.now, "is playing this", "are playing this") :
			!fp.before.empty() ? said(fp.before, "has played this", "have played this") : std::string();
	}

	// (2026-11-22) Play time: the total, then the most played games (three), under a profile's rows.
	void ui::draw_play_time(painter& p, const friend_profile& prof, float x, float y, float w, const char* title)
	{
		if (prof.play_seconds <= 0)
		{
			return;
		}

		const auto time_text = [&](int64_t seconds)
		{
			return seconds < 3600 ? std::to_string(std::max<int64_t>(1, seconds / 60)) + " " + localize("min") :
				std::to_string(seconds / 3600) + " " + localize("h");
		};

		p.text_mid(face::medium, localize(title), x, y, 19.0f, color(1, 1, 1, 0.6f));
		y += 38.0f;
		p.text_mid(face::display_bold, time_text(prof.play_seconds) + " " + localize("in PS5SX3"), x, y, 26.0f, k_text_hi);
		y += 40.0f;

		for (size_t i = 0; i < prof.most_played.size() && i < 3; i++)
		{
			const std::string hours = time_text(prof.most_played[i].second);
			const float hw = p.text_mid(face::semibold, hours, x + w, y, 20.0f, k_text_mid, align::right);
			p.text_mid(face::medium, p.fit(face::medium, prof.most_played[i].first, 20.0f, w - hw - 24.0f), x, y, 20.0f, k_text_hi);
			y += 32.0f;
		}
	}

	void ui::draw_trophy_summary(painter& p, const std::vector<shelf::trophy_game>& games, float x, float y, float w, size_t games_shown)
	{
		int points = 0, earned = 0, platinums = 0;

		for (const shelf::trophy_game& g : games)
		{
			points += g.points;
			earned += g.earned;
			platinums += g.platinum ? 1 : 0;
		}

		p.text_mid(face::display_bold, std::to_string(trophy_level(points)), x, y + 4.0f, 44.0f, k_text_hi);
		p.text_mid(face::medium, localize("level"), x, y + 40.0f, 17.0f, color(1, 1, 1, 0.6f));
		const std::string facts = format_text(plural(language(), formats(language()).count_trophies, earned), static_cast<int>(earned)) + "  ·  " +
			format_text(plural(language(), formats(language()).count_platinum, platinums), static_cast<int>(platinums)) +
			"  ·  " + count_text(games.size());
		p.text_mid(face::semibold, p.fit(face::semibold, facts, 21.0f, w - 114.0f), x + 102.0f, y + 10.0f, 21.0f, k_text_hi);
		y += 86.0f;

		for (size_t i = 0; i < games.size() && i < games_shown; i++)
		{
			const shelf::trophy_game& g = games[i];
			const int pct = g.total ? 100 * g.earned / g.total : 0;
			const std::string right = g.platinum ? percent_text(100) + "  ·  " + localize("Platinum") : percent_text(pct);
			const float rw = p.text_mid(face::medium, right, x + w, y, 19.0f, g.platinum ? k_platinum : color(1, 1, 1, 0.72f), align::right);
			p.text_mid(face::semibold, p.fit(face::semibold, g.title, 20.0f, w - rw - 20.0f), x, y, 20.0f, k_text_hi);
			const rect bar{x, y + 18.0f, w, 6.0f};
			p.fill(bar, 3.0f, color(1, 1, 1, 0.16f));
			p.fill({bar.x, bar.y, std::max(6.0f, bar.w * static_cast<float>(g.platinum ? 100 : pct) / 100.0f), bar.h}, 3.0f, g.platinum ? k_platinum : color(0.957f, 0.965f, 0.98f, 0.92f));
			y += 56.0f;
		}
	}

	// Your trophies of a game next to a friend's: the game, both progresses, then its trophies (your copy's names; a hidden one you have not
	// earned stays hidden) with a mark for each of you.
	void ui::draw_compare(painter& p, float dx)
	{
		const auto games = compare_games();

		if (games.empty())
		{
			return;
		}

		const auto& [set, theirs] = games[static_cast<size_t>(std::clamp(m_cmp_game, 0, static_cast<int>(games.size()) - 1))];

		// (the header's picture: the game's, as on its trophies page; the game is the one whose trophies hold this set)
		int game = -1;

		for (const auto& [key, sets] : m_trophies)
		{
			if (std::any_of(sets.begin(), sets.end(), [&](const trophy_set& s) { return &s == set; }))
			{
				for (size_t g = 0; m_games && g < m_games->size() && game < 0; g++)
				{
					game = (*m_games)[g].key == key ? static_cast<int>(g) : -1;
				}

				break;
			}
		}

		draw_page_header(p, game, xi_info, set->title, localize("Your trophies next to") + " " + m_fp_friend + (games.size() > 1 ? "  ·  " +
			std::to_string(m_cmp_game + 1) + " / " + std::to_string(games.size()) : std::string()), dx);
		const color theirs_c(0.62f, 0.72f, 1.0f, 0.96f);
		const float x0 = k_page_x + dx;
		const float w = 1580.0f;
		const int mine_pct = set->percent();
		const int their_pct = theirs->total ? 100 * theirs->earned / theirs->total : 0;

		// The two progresses.
		const auto progress = [&](float x, const std::string& who, int pct, const color& c)
		{
			p.text_mid(face::semibold, who, x, 258.0f, 20.0f, k_text_hi);
			p.text_mid(face::semibold, percent_text(pct), x + 700.0f, 258.0f, 20.0f, k_text_hi, align::right);
			p.fill({x, 276.0f, 700.0f, 6.0f}, 3.0f, color(1, 1, 1, 0.16f));
			p.fill({x, 276.0f, std::max(6.0f, 7.0f * static_cast<float>(pct)), 6.0f}, 3.0f, c);
		};

		progress(x0, localize("You"), mine_pct, color(0.957f, 0.965f, 0.98f, 0.92f));
		progress(x0 + 820.0f, m_fp_friend, their_pct, theirs_c);

		const std::vector<trophy_row> rows = trophy_compare(*set, *theirs);
		const float list_y = 320.0f;
		p.text_mid(face::medium, localize("Trophy"), x0 + 84.0f, list_y, 17.0f, color(1, 1, 1, 0.55f));
		p.text_mid(face::medium, localize("You"), x0 + w - 300.0f, list_y, 17.0f, color(1, 1, 1, 0.55f));
		p.text_mid(face::medium, m_fp_friend, x0 + w - 150.0f, list_y, 17.0f, color(1, 1, 1, 0.55f));

		for (int i = m_cmp_top; i < std::min<int>(static_cast<int>(rows.size()), m_cmp_top + 7); i++)
		{
			const trophy_entry& t = set->trophies[static_cast<size_t>(i)];
			const trophy_row& r = rows[static_cast<size_t>(i)];
			const float y = list_y + 30.0f + static_cast<float>(i - m_cmp_top) * 80.0f;
			const rect row{x0, y, w, 76.0f};

			if (i == m_cmp_top)
			{
				p.fill(row, 8.0f, color(1, 1, 1, 0.05f));
			}

			draw_disc(p, x0 + 40.0f, row.cy(), 13.0f, t.grade);
			const bool secret = t.hidden && !t.unlocked;
			p.text_mid(face::semibold, p.fit(face::semibold, secret ? localize("Hidden trophy") : t.name, 22.0f, w - 500.0f), x0 + 84.0f, row.cy() - 13.0f, 22.0f, k_text_hi);
			p.text_mid(face::medium, p.fit(face::medium, secret ? std::string() : t.detail, 17.0f, w - 500.0f), x0 + 84.0f, row.cy() + 15.0f, 17.0f, k_text_mid);
			p.text_mid(face::semibold, r.mine ? "\xE2\x9C\x93" : "\xE2\x80\x94", x0 + w - 300.0f, row.cy(), 22.0f, r.mine ? k_text_hi : color(1, 1, 1, 0.4f));
			p.text_mid(face::semibold, r.theirs ? "\xE2\x9C\x93" : "\xE2\x80\x94", x0 + w - 150.0f, row.cy(), 22.0f, r.theirs ? theirs_c : color(1, 1, 1, 0.4f));
		}
	}

	// Your profile: the head (what your friends see), the rows, and at the right either the pictures to choose from or the server's word.
	void ui::draw_my_profile(painter& p, float dx)
	{
		const social_view& s = m_rpcn_friends.social;
		const std::string account = !m_rpcn_friends.account.empty() ? m_rpcn_friends.account : m_rpcn_npid;
		draw_profile_head(p, account, &s.me, dx);

		const std::vector<std::string> rows = me_rows();
		const float x0 = k_page_x + dx;
		const float y0 = 290.0f;
		const bool ready = s.state == social_view::phase::ready;

		for (size_t i = 0; i < rows.size(); i++)
		{
			const rect row{x0, y0 + static_cast<float>(i) * 54.0f, 780.0f, 54.0f};
			const bool focused = static_cast<int>(i) == m_fp_row;
			const std::string& id = rows[i];

			if (focused)
			{
				p.push_alpha(m_pic_open || m_kb_open ? 0.5f : 1.0f);
				draw_page_focus(p, row);
				p.pop_alpha();
			}

			const char* label = id == "picture" ? "Picture" : id == "about" ? "About me" : id == "share_trophies" ? "Share my trophies and play time" :
				id == "share_playing" ? "Count me in the players by game" : id == "discord" ? "Post what I play to Discord" :
				id == "delete" ? (s.left ? "Use PS5SX3's server again" : "Delete my profile from the server") : "Back";
			const bool confirming = m_friend_confirm == id;
			p.push_alpha(ready || id == "back" || (id == "delete" && s.left) ? 1.0f : 0.45f);
			const float lw = p.text_mid(focused ? face::display_bold : face::semibold, localize(confirming ? "Press again to confirm" : label), row.x + 28.0f, row.cy(), 24.0f,
				confirming ? k_amber : k_text_hi);
			std::string value;

			if (id == "picture")
			{
				value = !s.me.picture.empty() ? localize("Your own") : s.me.builtin >= 0 ? localize("Built-in") + " " + std::to_string(s.me.builtin + 1) : localize("None");
			}
			else if (id == "about")
			{
				value = s.me.about.empty() ? "—" : s.me.about;
			}
			else if (id == "share_trophies" || id == "share_playing" || id == "discord")
			{
				const bool on = id == "share_trophies" ? s.me.shares_trophies : id == "share_playing" ? s.share_playing : s.discord;
				value = localize(on ? "On" : "Off");
			}

			if (!value.empty())
			{
				p.text_mid(face::medium, p.fit(face::medium, value, 21.0f, std::max(120.0f, row.w - 56.0f - lw - 40.0f)), row.right() - 28.0f, row.cy(), 21.0f,
					color(1, 1, 1, 0.85f), align::right);
			}

			p.pop_alpha();
		}

		// (2026-11-22) your play time as your friends see it (when you share your trophies)
		if (s.me.shares_trophies)
		{
			draw_play_time(p, s.me, x0 + 28.0f, y0 + static_cast<float>(rows.size()) * 54.0f + 46.0f, 724.0f, "Your play time");
		}

		const rect panel{1060.0f + dx, y0, 700.0f, 520.0f};

		if (m_kb_open)
		{
			const float kh = 28.0f + 34.0f + static_cast<float>(k_chat_key_rows) * 48.0f + static_cast<float>(k_chat_key_rows - 1) * 8.0f + 20.0f + 48.0f + 28.0f;
			draw_keyboard(p, {panel.x, panel.y, panel.w, kh}, localize("About me"), m_kb_text, "Accept");
			return;
		}

		p.shadow(panel, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
		p.fill(panel, 18.0f, color(0.078f, 0.086f, 0.106f, 0.88f));
		p.outline(panel, 18.0f, 1.0f, color(1, 1, 1, 0.14f));

		if (!m_pic_open)
		{
			// What the server says: signed in, why not, or the last change refused.
			float y = panel.y + 44.0f;
			p.text_mid(face::display_bold, localize("PS5SX3's server"), panel.x + 28.0f, y, 24.0f, k_text_hi);
			y += 44.0f;
			const std::string state = s.state == social_view::phase::ready ? localize("Signed in: your friends see this profile") :
				s.state == social_view::phase::signing_in ? localize("Signing in…") : s.state == social_view::phase::failed ? localize("Not reached") :
				s.left ? localize("Not used") : localize("Not signed in");
			p.text_mid(face::semibold, state, panel.x + 28.0f, y, 20.0f, s.state == social_view::phase::ready ? color(0.62f, 0.91f, 0.74f, 0.96f) : k_amber);
			y += 40.0f;

			// (after a delete, this run or an earlier one: what it means and how to come back)
			const std::string said = s.message == "deleted" ? localize("Everything the server kept of you is deleted.") + " " +
					localize("PS5SX3 stays off the server until you choose Use PS5SX3's server again.") :
				s.left ? localize("You deleted your profile from the server. Use PS5SX3's server again starts a new, empty one.") : s.message;

			for (const std::string& l : p.wrap(face::medium, said, 19.0f, panel.w - 56.0f, 3))
			{
				p.text_mid(face::medium, l, panel.x + 28.0f, y, 19.0f, k_amber);
				y += 28.0f;
			}

			y += 16.0f;

			for (const std::string& l : p.wrap(face::medium, localize("Only your RPCN friends who have you as a friend too see your picture, About me, trophies and play time. Messages to a friend who is offline wait on the server until they sign in (30 days at most)."),
				19.0f, panel.w - 56.0f, 6))
			{
				p.text_mid(face::medium, l, panel.x + 28.0f, y, 19.0f, k_text_mid);
				y += 28.0f;
			}

			// (what your friends see of your trophies, when they are shared: the summary the server has)
			// (in the room left: the level line needs 160 px, the latest game 56 more; a longer translation of the words above leaves less)
			const float bottom = panel.y + panel.h - 24.0f;

			if (s.state == social_view::phase::ready && s.me.shares_trophies && !s.me.trophies.empty() && y + 22.0f + 34.0f + 110.0f <= bottom)
			{
				y += 22.0f;
				p.fill({panel.x + 28.0f, y, panel.w - 56.0f, 1.0f}, 0.0f, color(1, 1, 1, 0.12f));
				y += 34.0f;
				p.text_mid(face::medium, localize("Your trophies, as your friends see them"), panel.x + 28.0f, y, 19.0f, color(1, 1, 1, 0.6f));
				draw_trophy_summary(p, s.me.trophies, panel.x + 28.0f, y + 48.0f, panel.w - 56.0f, y + 48.0f + 86.0f + 30.0f <= bottom ? 1 : 0);
			}

			return;
		}

		// The pictures: three tabs.
		const char* tabs[] = {"Built-in", "From a game", "From USB"};
		float tx = panel.x + 28.0f;

		for (int t = 0; t < 3; t++)
		{
			const std::string label = localize(tabs[t]);
			const float w = p.measure(face::semibold, label, 19.0f) + 36.0f;
			const rect chip{tx, panel.y + 24.0f, w, 38.0f};
			p.fill(chip, 19.0f, t == m_pic_tab ? color(0.957f, 0.965f, 0.98f, 0.96f) : color(1, 1, 1, 0.10f));
			p.text_mid(face::semibold, label, chip.cx(), chip.cy() + 0.5f, 19.0f, t == m_pic_tab ? k_ink : k_text_hi, align::center);
			tx += w + 10.0f;
		}

		const float gy = panel.y + 84.0f;

		if (m_pic_tab == 0)
		{
			const float cell = 70.0f, gap = 12.0f;

			for (int n = 0; n < k_builtin_avatars; n++)
			{
				const rect r{panel.x + 28.0f + static_cast<float>(n % 8) * (cell + gap), gy + static_cast<float>(n / 8) * (cell + gap), cell, cell};
				draw_builtin_avatar(p, n, r);

				if (n == m_pic_index)
				{
					p.outline({r.x - 4.0f, r.y - 4.0f, r.w + 8.0f, r.h + 8.0f}, r.w * 0.14f + 4.0f, 3.0f, k_white);
				}
			}

			p.text_mid(face::medium, localize("Cross: use it  ·  Triangle: no picture"), panel.x + 28.0f, gy + 4.0f * (cell + gap) + 18.0f, 18.0f, k_text_mid);
		}
		else if (m_pic_tab == 1)
		{
			const std::vector<int> games = picture_games();

			if (games.empty())
			{
				p.text_mid(face::medium, localize("No game of your library has an icon."), panel.x + 28.0f, gy + 20.0f, 19.0f, k_text_mid);
			}

			const int top = std::clamp(m_pic_top, 0, std::max(0, static_cast<int>(games.size()) - 6));

			for (int i = top; i < std::min<int>(static_cast<int>(games.size()), top + 6); i++)
			{
				const rect row{panel.x + 12.0f, gy + static_cast<float>(i - top) * 66.0f, panel.w - 24.0f, 62.0f};

				if (i == m_pic_index)
				{
					draw_page_focus(p, row);
				}

				const game_entry& g = (*m_games)[static_cast<size_t>(games[static_cast<size_t>(i)])];
				const art_set& art = m_art.get(games[static_cast<size_t>(i)]);
				const rect icon{row.x + 16.0f, row.cy() - 22.0f, 80.0f, 44.0f};

				if (art.has_icon && art.icon)
				{
					p.picture(art.icon, icon, 4.0f);
				}
				else
				{
					p.fill(icon, 4.0f, color(1, 1, 1, 0.10f));
				}

				p.text_mid(i == m_pic_index ? face::display_bold : face::semibold, p.fit(face::semibold, g.title, 20.0f, row.w - 130.0f), icon.right() + 18.0f, row.cy(), 20.0f, k_text_hi);
			}
		}
		else
		{
			float y = gy + 20.0f;

			for (const std::string& l : p.wrap(face::medium, localize("Put a picture named avatar.png or avatar.jpg on a USB drive (at its top, or in its PS5SX3 folder) or in the PS5SX3 folder, then press Cross. It is cut square from its middle and made 128 x 128."),
				20.0f, panel.w - 56.0f, 6))
			{
				p.text_mid(face::medium, l, panel.x + 28.0f, y, 20.0f, k_text_hi);
				y += 30.0f;
			}
		}
	}

	// The keyboard's panel: what is typed for (its title) and the text at the top right with the caret at its end, the keys (the chosen one lit;
	// the space bar the last row), and what Square, Triangle and Options do.
	void ui::draw_keyboard(painter& p, const rect& panel, const std::string& title, const std::string& value, const char* accept_label)
	{
		const float kw = 48.0f;
		const float gap = 6.0f;
		const float row_gap = 8.0f;
		p.shadow(panel, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
		p.fill(panel, 18.0f, color(0.078f, 0.086f, 0.106f, 0.985f)); // (over the messages: what is under it does not show through)
		p.outline(panel, 18.0f, 1.0f, color(1, 1, 1, 0.14f));
		const float ty = panel.y + 28.0f + 11.0f;
		p.text_mid(face::medium, title, panel.x + 28.0f, ty, 18.0f, color(1, 1, 1, 0.70f));
		const float cx = panel.right() - 28.0f;
		p.fill({cx - 2.0f, ty - 13.0f, 2.0f, 26.0f}, 0.0f, k_text_hi.with_alpha(0.5f + 0.5f * std::cos(m_time * 6.0f)));
		const float title_w = p.measure(face::medium, title, 18.0f);
		p.text_mid(face::semibold, fit_tail(p, face::semibold, value, 21.0f, std::max(80.0f, panel.w - 56.0f - title_w - 36.0f)), cx - 12.0f, ty, 21.0f, k_text_hi,
			align::right);

		const float kx0 = panel.x + 28.0f;
		const float ky0 = panel.y + 28.0f + 34.0f;

		for (int ky = 0; ky < k_chat_key_rows; ky++)
		{
			const bool space = ky == k_chat_key_rows - 1;

			for (int kx = 0; kx < (space ? 1 : k_chat_key_columns); kx++)
			{
				const bool selected = ky == m_kb_y && (space || kx == m_kb_x);
				const float w = space ? kw * static_cast<float>(k_chat_key_columns) + gap * static_cast<float>(k_chat_key_columns - 1) : kw;
				const rect key{kx0 + static_cast<float>(kx) * (kw + gap), ky0 + static_cast<float>(ky) * (kw + row_gap), w, kw};

				if (selected)
				{
					p.shadow(key, 10.0f, 16.0f, color(1, 1, 1, 0.30f));
				}

				// (Add Friend: an RPCN ID has no space; its bar is dimmed)
				const bool dim = space && m_fp == fp_kind::add;
				p.push_alpha(dim ? 0.35f : 1.0f);
				p.fill(key, 10.0f, selected ? color(0.957f, 0.965f, 0.98f, 0.96f) : color(1, 1, 1, 0.10f));
				p.pop_alpha();
				std::string label;

				if (space)
				{
					label = localize("Space");
				}
				else
				{
					char ch = k_chat_keys[static_cast<size_t>(ky)][static_cast<size_t>(kx)];
					ch = m_kb_shift && ch >= 'a' && ch <= 'z' ? static_cast<char>(ch - 'a' + 'A') : ch;
					label = std::string(1, ch);
				}

				p.text_mid(face::semibold, label, key.cx(), key.cy() + 1.0f, space ? 19.0f : 21.0f, selected ? k_ink : k_text_hi, align::center);
			}
		}

		float bx = kx0;
		const float by = ky0 + static_cast<float>(k_chat_key_rows) * kw + static_cast<float>(k_chat_key_rows - 1) * row_gap + 20.0f;
		const struct
		{
			const char* glyph;
			const char* label;
			bool lit;
			bool primary;
		} buttons[] = {{icon::square, "Delete", false, false}, {icon::triangle, "Space", false, false}, {icon::l2, "Uppercase", m_kb_shift, false},
			{icon::options, accept_label, false, true}};

		for (const auto& b : buttons)
		{
			// (no space in an RPCN ID: Add Friend's keyboard has no Space)
			if (b.glyph == icon::triangle && m_fp == fp_kind::add)
			{
				continue;
			}

			const std::string label = localize(b.label);
			const float w = 20.0f + p.measure(face::icons, b.glyph, 24.0f) + 10.0f + p.measure(face::semibold, label, 19.0f) + 20.0f;
			const rect r{bx, by, w, 48.0f};
			p.fill(r, 10.0f, color(1, 1, 1, b.primary || b.lit ? 0.22f : 0.10f));

			if (b.primary)
			{
				p.outline(r, 10.0f, 1.0f, color(1, 1, 1, 0.50f));
			}

			const float gw = p.text_mid(face::icons, b.glyph, r.x + 20.0f, r.cy(), 24.0f, k_text_hi);
			p.text_mid(face::semibold, label, r.x + 20.0f + gw + 10.0f, r.cy() + 0.5f, 19.0f, k_text_hi);
			bx += w + 10.0f;
		}
	}

	// Messages: the conversations at the left (each friend's, the newest first: the friend's picture, name, its last message or what the friend
	// is doing, its unread count), the focused one's messages at the right (the friend's at the left, yours at the right with "Delivered" or
	// "Not delivered"; the newest at the bottom, Up and Down scroll), and the keyboard over them while typing.
	void ui::draw_chat(painter& p, float dx)
	{
		const shelf::lang_formats& f = formats(language());
		const color green(0.62f, 0.91f, 0.74f, 0.96f);
		const std::vector<std::string> names = chat_names();
		const float x0 = k_page_x + dx;
		const float y0 = 256.0f;

		const auto clock_text = [&](int64_t t)
		{
			const int64_t local = t + m_clock_offset;
			const int64_t today = (m_now + m_clock_offset) / 86400;
			const int64_t day = local / 86400;
			const int minutes = static_cast<int>((local % 86400) / 60);
			char hm[16];

			if (m_clock_12h)
			{
				const int h = minutes / 60 % 12;
				std::snprintf(hm, sizeof(hm), "%d:%02d %s", h ? h : 12, minutes % 60, minutes >= 720 ? "PM" : "AM");
			}
			else
			{
				std::snprintf(hm, sizeof(hm), "%02d:%02d", minutes / 60, minutes % 60);
			}

			if (day == today)
			{
				return std::string(hm);
			}

			int y = 0, m = 1, d = 1;
			civil_from_days(day, y, m, d);
			return std::to_string(d) + " " + f.months_short[m - 1] + "  " + hm;
		};

		// The conversations.
		if (names.empty())
		{
			const std::string why = m_rpcn_friends.state == rpcn_friends_view::phase::ready ? localize("No friends yet: add one with their RPCN ID") :
				m_rpcn_friends.state == rpcn_friends_view::phase::not_set_up ? std::string(f.rpcn_friends_not_set_up) :
				m_rpcn_friends.state == rpcn_friends_view::phase::failed ? m_rpcn_friends.message :
				format_text(f.rpcn_friends_signing_in, m_rpcn_friends.account.c_str());
			float wy = y0 + 30.0f;

			for (const std::string& line : p.wrap(face::semibold, why, 21.0f, k_chat_list_w + 600.0f, 4))
			{
				p.text_mid(face::semibold, line, x0 + 20.0f, wy, 21.0f, m_rpcn_friends.state == rpcn_friends_view::phase::ready ? k_text_mid : k_amber);
				wy += 30.0f;
			}

			return;
		}

		int focus = 0;

		for (size_t i = 0; i < names.size(); i++)
		{
			focus = names[i] == m_chat_with ? static_cast<int>(i) : focus;
		}

		const int top = std::clamp(focus - k_chat_list_rows + 2, 0, std::max(0, static_cast<int>(names.size()) - k_chat_list_rows));

		for (int i = top; i < std::min<int>(static_cast<int>(names.size()), top + k_chat_list_rows); i++)
		{
			const std::string& name = names[static_cast<size_t>(i)];
			const rect row{x0, y0 + static_cast<float>(i - top) * k_chat_list_row_h, k_chat_list_w, k_chat_list_row_h};
			const rpcn_friend* fr = find_friend(name);
			const auto ch = m_rpcn_friends.chats.find(name);
			const bool has = ch != m_rpcn_friends.chats.end() && !ch->second.empty();

			if (i == focus)
			{
				p.push_alpha(m_chat_reply ? 0.5f : 1.0f);
				draw_page_focus(p, row);
				p.pop_alpha();
			}

			draw_avatar(p, name, {row.x + 20.0f, row.cy() - 26.0f, 52.0f, 52.0f}, 0.0f, fr ? (fr->online ? 1 : 0) : -1);
			const float tx = row.x + 20.0f + 52.0f + 18.0f;
			const float right = row.right() - 20.0f;
			float tw = 0.0f;

			if (has)
			{
				tw = p.text_mid(face::medium, clock_text(ch->second.back().time), right, row.cy() - 13.0f, 16.0f, k_text_mid, align::right);
			}

			const int unread = has ? chat_unread(ch->second) : 0;

			if (unread)
			{
				const std::string n = std::to_string(unread);
				const float bw = std::max(24.0f, p.measure(face::semibold, n, 15.0f) + 14.0f);
				const rect badge{right - bw, row.cy() + 2.0f, bw, 24.0f};
				p.fill(badge, 12.0f, k_amber.with_alpha(1.0f));
				p.text_mid(face::semibold, n, badge.cx(), badge.cy() + 0.5f, 15.0f, k_ink, align::center);
			}

			p.text_mid(i == focus ? face::display_bold : face::semibold, p.fit(face::semibold, name, 22.0f, right - tx - tw - 14.0f), tx, row.cy() - 13.0f, 22.0f, k_text_hi);
			color lc = k_text_mid;
			std::string line;

			if (has)
			{
				const chat_message& last = ch->second.back();
				line = last.mine() ? localize("You") + f.colon + last.text : last.text;
			}
			else if (fr)
			{
				line = friend_line(*fr, lc);
			}

			p.text_mid(face::medium, p.fit(face::medium, line, 18.0f, right - tx - (unread ? 40.0f : 0.0f)), tx, row.cy() + 15.0f, 18.0f, lc);
		}

		// The focused conversation's messages.
		const rect panel{x0 + k_chat_list_w + 40.0f, y0, 1100.0f, 560.0f};
		p.shadow(panel, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
		p.fill(panel, 18.0f, color(0.078f, 0.086f, 0.106f, 0.86f));
		p.outline(panel, 18.0f, 1.0f, color(1, 1, 1, 0.14f));
		const rpcn_friend* with = find_friend(m_chat_with);
		float hx = panel.x + 32.0f;
		const float hy = panel.y + 36.0f;
		hx += p.text_mid(face::display_bold, m_chat_with, hx, hy, 22.0f, k_text_hi) + 14.0f;

		if (with)
		{
			color lc;
			const std::string line = friend_line(*with, lc);
			p.fill({hx, hy - 6.0f, 12.0f, 12.0f}, 6.0f, with->online ? green : color(1, 1, 1, 0.32f));
			p.text_mid(face::medium, p.fit(face::medium, line, 18.0f, panel.right() - hx - 60.0f), hx + 22.0f, hy, 18.0f, lc);
		}

		p.fill({panel.x + 32.0f, panel.y + 64.0f, panel.w - 64.0f, 1.0f}, 0.0f, color(1, 1, 1, 0.10f));
		const auto ch = m_rpcn_friends.chats.find(m_chat_with);
		const float area_top = panel.y + 76.0f;
		float by = panel.bottom() - 22.0f;

		if (ch == m_rpcn_friends.chats.end() || ch->second.empty())
		{
			p.text_mid(face::medium, localize("No messages yet."), panel.cx(), panel.y + panel.h * 0.55f, 21.0f, k_text_mid, align::center);
		}
		else
		{
			const std::vector<chat_message>& msgs = ch->second;
			const float max_w = 620.0f;
			const int last = static_cast<int>(msgs.size()) - 1 - std::clamp(m_chat_scroll, 0, static_cast<int>(msgs.size()) - 1);
			p.push_clip({panel.x, area_top, panel.w, panel.bottom() - area_top});

			for (int i = last; i >= 0 && by > area_top; i--)
			{
				const chat_message& m = msgs[static_cast<size_t>(i)];
				const std::vector<std::string> lines = p.wrap(face::medium, m.text, 21.0f, max_w - 36.0f, 6);
				float lw = 0.0f;

				for (const std::string& l : lines)
				{
					lw = std::max(lw, p.measure(face::medium, l, 21.0f));
				}

				const float bh = 20.0f + 29.0f * static_cast<float>(lines.size());
				const float bw = lw + 36.0f;
				std::string meta = clock_text(m.time);

				if (m.st == chat_message::state::sent)
				{
					meta += "  ·  " + localize("Delivered");
				}
				else if (m.st == chat_message::state::not_delivered)
				{
					meta += "  ·  " + localize("Not delivered: they were offline");
				}
				else if (m.st == chat_message::state::queued)
				{
					meta += "  ·  " + localize("Waiting for them on PS5SX3's server"); // (PS5SX3 friends step 2)
				}

				const float meta_y = by - 9.0f;
				const float bubble_bottom = by - 24.0f;
				const rect bubble{m.mine() ? panel.right() - 32.0f - bw : panel.x + 32.0f, bubble_bottom - bh, bw, bh};
				p.fill(bubble, 16.0f, m.mine() ? color(0.914f, 0.929f, 0.953f, 1.0f) : color(1, 1, 1, 0.12f));
				float ly = bubble.y + 10.0f + 14.5f;

				for (const std::string& l : lines)
				{
					p.text_mid(face::medium, l, bubble.x + 18.0f, ly, 21.0f, m.mine() ? k_ink : k_text_hi);
					ly += 29.0f;
				}

				p.text_mid(face::medium, meta, m.mine() ? bubble.right() - 6.0f : bubble.x + 6.0f, meta_y, 15.0f,
					m.st == chat_message::state::not_delivered ? k_amber : color(1, 1, 1, 0.5f), m.mine() ? align::right : align::left);
				by = bubble.y - 14.0f;
			}

			p.pop_clip();
		}

		// Under the conversation, a friend who is offline. (2026-11-22, the owner: the quick replies are gone.)
		const float cy = panel.bottom() + 40.0f;

		if (with && !with->online)
		{
			// (PS5SX3 friends step 2: with PS5SX3's server, the message waits there for them)
			const bool server = m_rpcn_friends.social.state == social_view::phase::ready;
			p.text_mid(face::medium, p.fit(face::medium, localize(server ? "Offline: your message waits on PS5SX3's server until they sign in." :
				"Offline: RPCN only hands messages to friends who are online. It is kept here as not delivered."), 18.0f, panel.w), panel.x, cy, 18.0f,
				server ? k_text_mid : k_amber);
		}

		if (m_kb_open)
		{
			const float kh = 28.0f + 34.0f + static_cast<float>(k_chat_key_rows) * 48.0f + static_cast<float>(k_chat_key_rows - 1) * 8.0f + 20.0f + 48.0f + 28.0f;
			draw_keyboard(p, {panel.right() - 700.0f, panel.bottom() + 70.0f - kh, 700.0f, kh}, localize("Message to") + " " + m_chat_with, m_kb_text, "Send");
		}
	}

	// Add Friend: the RPCN ID being typed (big), what an RPCN ID is, what the last request came to, the keyboard at the right.
	void ui::draw_add_friend(painter& p, float dx)
	{
		const float x0 = k_page_x + dx;
		float y = 300.0f;
		p.text_mid(face::medium, localize("Friend's RPCN ID"), x0, y, 20.0f, k_text_mid);
		y += 52.0f;
		p.text_mid(face::display_bold, m_kb_text.empty() ? std::string("—") : m_kb_text, x0, y, 44.0f, k_text_hi);
		y += 64.0f;

		for (const std::string& line : p.wrap(face::medium, localize("An RPCN ID is 3 to 16 letters, digits, - and _. Ask your friend for theirs: it is their RPCN username."), 20.0f, 780.0f, 3))
		{
			p.text_mid(face::medium, line, x0, y, 20.0f, k_text_mid);
			y += 30.0f;
		}

		y += 24.0f;

		if (m_rpcn_friends.busy)
		{
			p.text_mid(face::semibold, localize("Sending…"), x0, y, 21.0f, k_text_hi);
		}
		else if (!m_rpcn_friends.message.empty())
		{
			for (const std::string& line : p.wrap(face::semibold, m_rpcn_friends.message, 21.0f, 780.0f, 3))
			{
				p.text_mid(face::semibold, line, x0, y, 21.0f, m_rpcn_friends.message_success ? color(0.62f, 0.91f, 0.74f, 0.96f) : k_amber);
				y += 30.0f;
			}
		}

		if (!m_rpcn_friends.sent.empty())
		{
			y += 30.0f;
			p.text_mid(face::medium, localize("Requests sent") + "  ·  " + std::to_string(m_rpcn_friends.sent.size()), x0, y, 18.0f, k_text_mid);

			for (size_t i = 0; i < m_rpcn_friends.sent.size() && i < 5; i++)
			{
				y += 30.0f;
				p.text_mid(face::semibold, m_rpcn_friends.sent[i], x0, y, 20.0f, k_text_hi);
			}
		}

		if (m_kb_open)
		{
			const float kh = 28.0f + 34.0f + static_cast<float>(k_chat_key_rows) * 48.0f + static_cast<float>(k_chat_key_rows - 1) * 8.0f + 20.0f + 48.0f + 28.0f;
			draw_keyboard(p, {1060.0f + dx, k_page_top, 700.0f, kh}, localize("Friend's RPCN ID"), m_kb_text, "Send request");
		}
	}

	// (2026-11-22, the owner: "how do we improve the ui on those?") Online Status: three cards (RPCN with your connection and the QR code of
	// RPCN's live numbers, your friends online, PS5SX3's players by game) and, under them, other networks' players (PS Rewired). A game's row:
	// its icon (yours when you have the game, else a letter tile), a bar for its players against the list's most, the count; Up and Down go
	// through the rows of games you have, Cross goes to the game.
	namespace
	{
		constexpr float k_status_top = 236.0f;     // the three cards
		constexpr float k_status_card_h = 470.0f;
		constexpr float k_status_net_h = 190.0f;   // the networks' row under them
		constexpr size_t k_status_ps5sx3_rows = 5; // games in the PS5SX3 players card
		constexpr size_t k_status_net_rows = 6;    // games in a network's card (3 rows a column)

		// A title for matching another console's or network's game to one of yours: letters and digits, lower case ("MotorStorm: Apocalypse").
		std::string status_key(std::string_view title)
		{
			std::string out;

			for (const char c : title)
			{
				if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
				{
					out += c;
				}
				else if (c >= 'A' && c <= 'Z')
				{
					out += static_cast<char>(c - 'A' + 'a');
				}
			}

			return out;
		}
	}

	// (2026-11-22, the owner: "Yes, add it") the network that runs a game's online play (its list of games, by title or another name of it),
	// and how many play it there now.
	std::string ui::online_tag(const game_entry& g) const
	{
		const social_view& sv = m_rpcn_friends.social;

		if (sv.state != social_view::phase::ready)
		{
			return {};
		}

		const std::string key = status_key(g.title);

		for (const network_count& n : sv.networks)
		{
			for (const std::vector<std::string>& names : n.supported)
			{
				if (std::none_of(names.begin(), names.end(), [&](const std::string& s) { return !key.empty() && status_key(s) == key; }))
				{
					continue;
				}

				int playing = 0;

				for (const auto& [title, count] : n.games)
				{
					if (status_key(title) == status_key(names.front()))
					{
						playing = count;
					}
				}

				return localize("Online:") + " " + n.name + (playing > 0 ? "  \xC2\xB7  " + format_text(plural(language(), formats(language()).count_playing, playing), playing) : std::string());
			}
		}

		return {};
	}

	int ui::game_by(std::string_view title_id, std::string_view title) const
	{
		if (!m_games)
		{
			return -1;
		}

		if (m_title_index_src != m_games || m_title_index_n != m_games->size())
		{
			m_title_index_src = m_games;
			m_title_index_n = m_games->size();
			m_title_by_id.clear();
			m_title_by_name.clear();

			for (size_t i = 0; i < m_games->size(); i++)
			{
				const game_entry& g = (*m_games)[i];
				m_title_by_id.emplace(g.title_id, static_cast<int>(i));
				m_title_by_name.emplace(status_key(g.title), static_cast<int>(i));
			}
		}

		if (!title_id.empty())
		{
			if (const auto it = m_title_by_id.find(std::string(title_id)); it != m_title_by_id.end())
			{
				return it->second;
			}
		}

		const std::string key = status_key(title);

		if (!key.empty())
		{
			if (const auto it = m_title_by_name.find(key); it != m_title_by_name.end())
			{
				return it->second;
			}
		}

		return -1;
	}

	// The rows Up and Down go through: the games you have among the PS5SX3 card's and the networks' (in the order they are drawn).
	std::vector<int> ui::status_games() const
	{
		std::vector<int> out;
		const social_view& sv = m_rpcn_friends.social;

		if (sv.state != social_view::phase::ready)
		{
			return out;
		}

		for (size_t i = 0; i < sv.top_games.size() && i < k_status_ps5sx3_rows; i++)
		{
			if (const int g = game_by(i < sv.top_game_ids.size() ? sv.top_game_ids[i] : std::string(), sv.top_games[i].first); g >= 0)
			{
				out.push_back(g);
			}
		}

		for (size_t n = 0; n < sv.networks.size() && n < 2; n++)
		{
			for (size_t i = 0; i < sv.networks[n].games.size() && i < k_status_net_rows; i++)
			{
				if (const int g = game_by({}, sv.networks[n].games[i].first); g >= 0)
				{
					out.push_back(g);
				}
			}
		}

		return out;
	}

	void ui::go_to_game(int game)
	{
		close_friends_page();

		if (m_folder)
		{
			xmb_close_folder();
		}

		xmb_set_cat(static_cast<int>(xmb_cat::game), false);
		xmb_rebuild();

		for (size_t i = 0; i < m_items.size(); i++)
		{
			if (m_items[i].kind == xmb_kind::game && m_items[i].index == game)
			{
				xmb_set_row(static_cast<int>(i), false);
				break;
			}
		}
	}

	// A game's picture in a row: yours (its icon) when you have the game, else a tile in a colour of its own with its first letter.
	void ui::draw_game_badge(painter& p, const rect& r, const std::string& title, int game)
	{
		if (game >= 0)
		{
			const art_set& art = m_art.get(game);

			if (art.has_icon && art.icon)
			{
				p.picture(art.icon, r, 5.0f);
				p.outline(r, 5.0f, 1.0f, color(1, 1, 1, 0.18f));
				return;
			}
		}

		// (2026-11-22, the owner: "game icons, same way we pull covers") a game you don't have: its LaunchBox image once it came (asked for
		// the first time it is shown), a clear logo on a dark tile or a box front by its top; else the letter tile below.
		if (const shelf::ps3_art* art = game < 0 ? ps3_art_of(status_key(title)) : nullptr)
		{
			const std::string key = art->key;

			if (const auto it = m_covers.find(key); it == m_covers.end())
			{
				m_covers[key] = {}; // (asked: "" until the answer)
				ui_action a;
				a.kind = ui_action::type::cover_wanted;
				a.key = key;
				a.text = art->file;
				m_actions.push_back(std::move(a));
			}
			else if (!it->second.empty())
			{
				float fade = 1.0f;

				if (const texture* tex = m_art.icons().get(it->second, 256, &fade); tex && tex->width > 0 && tex->height > 0)
				{
					const float ta = static_cast<float>(tex->width) / static_cast<float>(tex->height);

					if (art->kind == 'L')
					{
						// (the logo, as big as fits with a margin, on a dark tile)
						p.fill(r, 5.0f, color(0.10f, 0.11f, 0.14f, 0.95f));
						const float mw = r.w - 8.0f, mh = r.h - 8.0f;
						const float w = std::min(mw, mh * ta), h = w / ta;
						p.picture(tex, {r.cx() - w * 0.5f, r.cy() - h * 0.5f, w, h}, 0.0f, color(1, 1, 1, fade));
					}
					else
					{
						// (the box front's top as wide as the badge: its band and its title)
						const float ra = r.w / r.h;
						const float vh = std::min(1.0f, ta / ra);
						p.picture(tex, r, 5.0f, color(1, 1, 1, fade), {0, 0, 0, 0}, 0.0f, {0.0f, 0.0f, 1.0f, vh});
					}

					p.outline(r, 5.0f, 1.0f, color(1, 1, 1, 0.16f));
					return;
				}
			}
		}

		static const color k_tiles[] = {{0.36f, 0.42f, 0.78f, 1}, {0.62f, 0.33f, 0.52f, 1}, {0.26f, 0.55f, 0.52f, 1}, {0.70f, 0.47f, 0.25f, 1},
			{0.45f, 0.36f, 0.70f, 1}, {0.30f, 0.52f, 0.33f, 1}, {0.66f, 0.32f, 0.32f, 1}, {0.33f, 0.47f, 0.62f, 1}};
		uint32_t h = 2166136261u;

		for (const char c : title)
		{
			h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
		}

		const color base = k_tiles[h % (sizeof(k_tiles) / sizeof(k_tiles[0]))];
		p.fill(r, 5.0f, base.with_alpha(0.92f));
		p.outline(r, 5.0f, 1.0f, color(1, 1, 1, 0.16f));
		const uint8_t lead = title.empty() ? 0 : static_cast<uint8_t>(title[0]);
		const size_t len = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4; // (the first letter's UTF-8 bytes)
		const std::string_view letter = title.empty() ? std::string_view("?") : std::string_view(title).substr(0, len);
		p.text_mid(face::display_bold, std::string(letter), r.cx(), r.cy() + 1.0f, r.h * 0.56f, color(1, 1, 1, 0.95f), align::center);
	}

	// A game's row: its picture, its title with a bar under it (its players against the list's most), the count at the right; the focus when Up
	// and Down are on it.
	void ui::draw_status_row(painter& p, const rect& row, const std::string& title, int game, int players, int most, bool focused)
	{
		if (focused)
		{
			draw_page_focus(p, row);
		}

		const float bh = std::min(36.0f, row.h - 10.0f);
		const rect badge{row.x + 10.0f, row.cy() - bh * 0.5f, std::floor(bh * 16.0f / 9.0f), bh};
		draw_game_badge(p, badge, title, game);
		const float tx = badge.right() + 14.0f;
		const float cw = p.text_mid(face::semibold, std::to_string(players), row.right() - 12.0f, row.cy() - 5.0f, 20.0f, k_text_hi, align::right);
		const float tw = std::max(60.0f, row.right() - 12.0f - cw - 18.0f - tx);
		p.text_mid(focused ? face::display_bold : face::semibold, p.fit(face::semibold, title, 19.0f, tw), tx, row.cy() - 5.0f, 19.0f,
			game >= 0 ? k_text_hi : color(1, 1, 1, 0.80f));
		const rect track{tx, row.cy() + 11.0f, row.right() - 12.0f - tx, 4.0f};
		p.fill(track, 2.0f, color(1, 1, 1, 0.08f));
		const float share = most > 0 ? std::clamp(static_cast<float>(players) / static_cast<float>(most), 0.04f, 1.0f) : 0.0f;
		p.fill({track.x, track.y, track.w * share, track.h}, 2.0f, color(0.45f, 0.72f, 1.0f, game >= 0 ? 0.95f : 0.70f));
	}

	// "Live · updated 2 minutes ago" with a pulsing dot, ending at `right` (the time when it is known).
	void ui::draw_live(painter& p, float x, float y, int64_t updated, bool from_left)
	{
		const color green(0.62f, 0.91f, 0.74f, 0.96f);
		// (the time of the counts as the clock shows it: "19:42", or "7:42 PM", the same in every language)
		std::string when;

		if (updated > 0)
		{
			const int minutes = static_cast<int>((((updated + m_clock_offset) % 86400) + 86400) % 86400 / 60);
			char hm[16];

			if (m_clock_12h)
			{
				const int h = minutes / 60 % 12;
				std::snprintf(hm, sizeof(hm), "%d:%02d %s", h ? h : 12, minutes % 60, minutes >= 720 ? "PM" : "AM");
			}
			else
			{
				std::snprintf(hm, sizeof(hm), "%02d:%02d", minutes / 60, minutes % 60);
			}

			when = hm;
		}

		const std::string text = localize("Live") + (when.empty() ? std::string() : "  \xC2\xB7  " + when);
		const float w = from_left ? p.text_mid(face::medium, text, x + 20.0f, y, 17.0f, k_text_mid) :
			p.text_mid(face::medium, text, x, y, 17.0f, k_text_mid, align::right);
		const float pulse = 0.5f + 0.5f * std::sin(m_time * 2.6f);
		const float cx = from_left ? x + 5.0f : x - w - 14.0f;
		const float r = 5.0f + 3.5f * pulse;
		p.fill({cx - r, y - r, r * 2.0f, r * 2.0f}, r, green.with_alpha(0.25f * (1.0f - pulse)));
		p.fill({cx - 5.0f, y - 5.0f, 10.0f, 10.0f}, 5.0f, green);
	}

	// The RPCN page's QR code (dark on white, the standard quiet zone of 4, whole pixels a module), as big as fits `box`; its rectangle.
	rect ui::draw_rpcn_qr(painter& p, const rect& box)
	{
		if (m_rpcn_qr_size == 0)
		{
			uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
			uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(6)];
			m_rpcn_qr_size = -1;

			if (qrcodegen_encodeText(k_rpcn_stats_url, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 6, qrcodegen_Mask_AUTO, true))
			{
				const int size = qrcodegen_getSize(qr);
				m_rpcn_qr.assign(static_cast<size_t>(size) * static_cast<size_t>(size), 0);

				for (int y = 0; y < size; y++)
				{
					for (int x = 0; x < size; x++)
					{
						m_rpcn_qr[static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)] = qrcodegen_getModule(qr, x, y) ? 1 : 0;
					}
				}

				m_rpcn_qr_size = size;
			}
		}

		if (m_rpcn_qr_size <= 0)
		{
			return {box.right(), box.y, 0.0f, 0.0f};
		}

		constexpr int quiet = 4;
		const int n = m_rpcn_qr_size;
		const float mod = std::max(1.0f, std::floor(std::min(box.w, box.h) / static_cast<float>(n + 2 * quiet)));
		const float side = mod * static_cast<float>(n + 2 * quiet);
		const rect q{std::floor(box.right() - side), std::floor(box.cy() - side * 0.5f), side, side};
		p.fill(q, 8.0f, color(1, 1, 1, 1));
		const color ink(0.04f, 0.045f, 0.06f, 1.0f);

		for (int y = 0; y < n; y++)
		{
			for (int x0 = 0; x0 < n;)
			{
				if (!m_rpcn_qr[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x0)])
				{
					x0++;
					continue;
				}

				int x1 = x0;

				while (x1 < n && m_rpcn_qr[static_cast<size_t>(y) * static_cast<size_t>(n) + static_cast<size_t>(x1)])
				{
					x1++;
				}

				p.fill({q.x + static_cast<float>(x0 + quiet) * mod, q.y + static_cast<float>(y + quiet) * mod, static_cast<float>(x1 - x0) * mod, mod}, 0.0f, ink);
				x0 = x1;
			}
		}

		return q;
	}

	void ui::draw_online_status(painter& p, float dx)
	{
		const shelf::lang_formats& f = formats(language());
		const color green(0.62f, 0.91f, 0.74f, 0.96f);
		const rpcn_friends_view& v = m_rpcn_friends;
		const social_view& sv = v.social;
		const float x0 = k_page_x + dx;
		const auto panel = [&](const rect& r)
		{
			p.shadow(r, 18.0f, 40.0f, color(0, 0, 0, 0.40f), 0.0f, 16.0f);
			p.fill(r, 18.0f, color(0.078f, 0.086f, 0.106f, 0.86f));
			p.outline(r, 18.0f, 1.0f, color(1, 1, 1, 0.14f));
		};
		const std::vector<int> owned = status_games();
		const int focus_game = m_status_row >= 0 && m_status_row < static_cast<int>(owned.size()) ? owned[static_cast<size_t>(m_status_row)] : -1;
		bool focus_drawn = false; // (the same game in two lists: the focus on the first)
		const auto is_focus = [&](int game)
		{
			if (game < 0 || game != focus_game || focus_drawn)
			{
				return false;
			}

			focus_drawn = true;
			return true;
		};

		// ---- RPCN: the connection, then its live numbers' QR code
		const rect card{x0, k_status_top, 500.0f, k_status_card_h};
		panel(card);
		float y = card.y + 42.0f;
		p.text_mid(face::display_bold, "RPCN", card.x + 28.0f, y, 26.0f, k_text_hi);

		std::string state;
		color sc = k_amber;

		switch (v.state)
		{
		case rpcn_friends_view::phase::ready: state = localize("Connected"); sc = green; break; // (2026-11-22: "Up" is the direction in the tables)
		case rpcn_friends_view::phase::signing_in: state = localize("Signing in…"); sc = k_text_hi; break;
		case rpcn_friends_view::phase::not_set_up: state = localize("Not set up"); break;
		case rpcn_friends_view::phase::failed: state = localize("Not reachable"); break;
		case rpcn_friends_view::phase::closed:
			state = setting_value("friends_offline", "off") == "on" ? localize("Appear offline") : localize("Not signed in");
			sc = k_text_mid;
			break;
		}

		const float sw = p.text_mid(face::semibold, state, card.right() - 28.0f, y, 20.0f, sc, align::right);

		if (v.state == rpcn_friends_view::phase::ready)
		{
			const float pulse = 0.5f + 0.5f * std::sin(m_time * 2.6f);
			const float r = 6.0f + 4.0f * pulse;
			p.fill({card.right() - 28.0f - sw - 22.0f - r + 6.0f, y - r, r * 2.0f, r * 2.0f}, r, green.with_alpha(0.25f * (1.0f - pulse)));
			p.fill({card.right() - 28.0f - sw - 22.0f, y - 6.0f, 12.0f, 12.0f}, 6.0f, green);
		}

		y += 36.0f;
		p.text_mid(face::medium, m_rpcn_host, card.x + 28.0f, y, 19.0f, k_text_mid);
		y += 22.0f;
		p.fill({card.x + 28.0f, y, card.w - 56.0f, 1.0f}, 0.0f, color(1, 1, 1, 0.10f));
		y += 30.0f;

		int online = 0;

		for (const rpcn_friend& fr : v.friends)
		{
			online += fr.online ? 1 : 0;
		}

		const auto line = [&](const std::string& label, const std::string& value, const color& c)
		{
			p.text_mid(face::medium, label, card.x + 28.0f, y, 19.0f, k_text_mid);
			p.text_mid(face::semibold, p.fit(face::semibold, value, 19.0f, card.w - 240.0f), card.right() - 28.0f, y, 19.0f, c, align::right);
			y += 36.0f;
		};

		const std::string account = !v.account.empty() ? v.account : m_rpcn_npid;
		line(localize("Account"), account.empty() ? localize("Not set") : account, k_text_hi);

		if (v.state == rpcn_friends_view::phase::ready)
		{
			line(localize("Answer time"), v.ping_ms >= 0 ? std::to_string(v.ping_ms) + " ms" : std::string("—"), k_text_hi);
			line(localize("Friends online"), std::to_string(online) + " / " + std::to_string(v.friends.size()), online ? green : k_text_hi);
			line(localize("Friend requests"), std::to_string(v.received.size()), v.received.empty() ? k_text_hi : k_amber);
			line(localize("Your friends see"), localize(setting_value("friends_offline", "off") == "on" ? "Appear offline" :
				setting_value("friends_presence", "on") == "on" ? "In the XMB" : "Online"), k_text_hi);
		}
		else
		{
			const std::string why = v.state == rpcn_friends_view::phase::not_set_up ? std::string(f.rpcn_friends_not_set_up) :
				v.state == rpcn_friends_view::phase::failed ? v.message : std::string();

			for (const std::string& l : p.wrap(face::semibold, why, 19.0f, card.w - 56.0f, 4))
			{
				p.text_mid(face::semibold, l, card.x + 28.0f, y, 19.0f, k_amber);
				y += 28.0f;
			}
		}

		// (the QR code of RPCN's live numbers: on rpcs3.net/rpcn only, no feed PS5SX3 may read; Square opens the page in the PS5's browser)
		const float qr_top = card.bottom() - 162.0f;
		p.fill({card.x + 28.0f, qr_top, card.w - 56.0f, 1.0f}, 0.0f, color(1, 1, 1, 0.10f));
		const rect q = draw_rpcn_qr(p, {card.x + 28.0f, qr_top + 14.0f, card.w - 56.0f, 134.0f});
		const float qw = std::max(120.0f, q.x - 22.0f - (card.x + 28.0f));
		p.text_mid(face::semibold, p.fit(face::semibold, localize("Live player counts"), 19.0f, qw), card.x + 28.0f, qr_top + 36.0f, 19.0f, k_text_hi);
		p.text_mid(face::semibold, p.fit(face::semibold, "rpcs3.net/rpcn", 18.0f, qw), card.x + 28.0f, qr_top + 62.0f, 18.0f, color(0.45f, 0.72f, 1.0f, 1.0f));
		float qy = qr_top + 94.0f;

		for (const std::string& l : p.wrap(face::medium, localize("Scan it with your phone, or press Square to open it here."), 16.0f, qw, 3))
		{
			p.text_mid(face::medium, l, card.x + 28.0f, qy, 16.0f, k_text_mid);
			qy += 21.0f;
		}

		// ---- the friends playing now
		const rect list{card.right() + 30.0f, k_status_top, 500.0f, k_status_card_h};
		panel(list);
		float ly = list.y + 42.0f;
		p.text_mid(face::display_bold, localize("Friends online"), list.x + 28.0f, ly, 26.0f, k_text_hi);
		ly += 30.0f;
		int shown = 0;

		for (const rpcn_friend& fr : v.friends)
		{
			if (!fr.online || shown == 6)
			{
				continue;
			}

			ly += 56.0f;
			shown++;
			draw_avatar(p, fr.name, {list.x + 28.0f, ly - 21.0f, 42.0f, 42.0f}, 0.0f, -1);
			const float nw = p.text_mid(face::semibold, fr.name, list.x + 28.0f + 42.0f + 16.0f, ly, 21.0f, k_text_hi);
			color lc;
			const std::string what = friend_line(fr, lc);
			p.text_mid(face::medium, p.fit(face::medium, what, 19.0f, list.w - 42.0f - 16.0f - nw - 80.0f), list.right() - 28.0f, ly, 19.0f, lc, align::right);
		}

		if (!shown)
		{
			p.text_mid(face::medium, localize(v.state == rpcn_friends_view::phase::ready ? "None of your friends is online now." : "Sign in to see your friends."),
				list.x + 28.0f, ly + 50.0f, 20.0f, k_text_mid);
		}

		// ---- PS5SX3's players by game now (PS5SX3's server: those who turned "Count me in" on)
		const rect pc{list.right() + 30.0f, k_status_top, 500.0f, k_status_card_h};
		panel(pc);
		float py = pc.y + 42.0f;
		p.text_mid(face::display_bold, localize("PS5SX3 players"), pc.x + 28.0f, py, 26.0f, k_text_hi);

		if (sv.players < 0) // (2026-11-22: the counts need no sign-in any more)
		{
			py += 40.0f;
			const std::string why = sv.state == social_view::phase::failed ? sv.message : localize(sv.state == social_view::phase::signing_in ? "Signing in…" : "Not signed in");

			for (const std::string& l : p.wrap(face::medium, why, 20.0f, pc.w - 56.0f, 4))
			{
				p.text_mid(face::medium, l, pc.x + 28.0f, py, 20.0f, sv.state == social_view::phase::failed ? k_amber : k_text_mid);
				py += 30.0f;
			}
		}
		else
		{
			draw_live(p, pc.right() - 28.0f, py, sv.summary_updated);
			py += 56.0f;
			const float nw = p.text_mid(face::display_bold, std::to_string(sv.players), pc.x + 28.0f, py, 48.0f, k_text_hi);
			p.text_mid(face::medium, plural(language(), f.label_playing_now, sv.players), pc.x + 28.0f + nw + 14.0f, py + 6.0f, 20.0f, k_text_mid);
			py += 40.0f;
			const int most = sv.top_games.empty() ? 0 : std::max_element(sv.top_games.begin(), sv.top_games.end(),
				[](const auto& a, const auto& b) { return a.second < b.second; })->second;

			for (size_t i = 0; i < sv.top_games.size() && i < k_status_ps5sx3_rows; i++)
			{
				const int g = game_by(i < sv.top_game_ids.size() ? sv.top_game_ids[i] : std::string(), sv.top_games[i].first);
				draw_status_row(p, {pc.x + 16.0f, py, pc.w - 32.0f, 52.0f}, sv.top_games[i].first, g, sv.top_games[i].second, most, is_focus(g));
				py += 54.0f;
			}

			if (sv.top_games.empty())
			{
				p.text_mid(face::medium, localize("No one is playing right now."), pc.x + 28.0f, py + 24.0f, 20.0f, k_text_mid);
			}

			p.text_mid(face::medium, localize("Every PS5SX3 playing now, counted anonymously."), pc.x + 28.0f, pc.bottom() - 24.0f, 15.0f,
				color(1, 1, 1, 0.5f));
		}

		// (2026-11-22) where the pictures of games you don't have come from
		p.text_mid(face::medium, localize("Game art: LaunchBox Games Database"), pc.right(), card.bottom() + 30.0f + k_status_net_h + 22.0f, 14.0f,
			color(1, 1, 1, 0.4f), align::right);

		// ---- other networks' players now (PS5SX3's server counts them; counts only): PS Rewired, and RPCN if its numbers ever come
		const std::vector<network_count>& nets = sv.state == social_view::phase::ready ? sv.networks : std::vector<network_count>{};
		const float row_w = pc.right() - card.x;
		const size_t cards = std::min<size_t>(2, nets.size());

		for (size_t i = 0; i < cards; i++)
		{
			const network_count& n = nets[i];
			const float w = cards == 1 ? row_w : (row_w - 30.0f) * 0.5f;
			const rect nc{card.x + static_cast<float>(i) * (w + 30.0f), card.bottom() + 30.0f, w, k_status_net_h};
			panel(nc);
			p.text_mid(face::display_bold, n.name, nc.x + 28.0f, nc.y + 42.0f, 26.0f, k_text_hi);
			const float bw = p.text_mid(face::display_bold, std::to_string(n.players), nc.x + 28.0f, nc.y + 98.0f, 48.0f, k_text_hi);
			p.text_mid(face::medium, plural(language(), f.label_online_now, n.players), nc.x + 28.0f + bw + 12.0f, nc.y + 104.0f, 20.0f, k_text_mid);
			draw_live(p, nc.x + 28.0f, nc.y + 140.0f, n.updated, true);
			p.text_mid(face::medium, localize("Counts from") + " " + n.site, nc.x + 28.0f, nc.bottom() - 22.0f, 15.0f, color(1, 1, 1, 0.5f));
			const float gx = nc.x + 340.0f;
			const int cols = std::max(1, static_cast<int>((nc.right() - 16.0f - gx + 24.0f) / 420.0f));
			const float cw = (nc.right() - 16.0f - gx - 24.0f * static_cast<float>(cols - 1)) / static_cast<float>(cols);

			if (n.games.empty())
			{
				p.text_mid(face::medium, localize("No PS3 games with players right now."), gx + 12.0f, nc.cy(), 20.0f, k_text_mid);
			}

			const int most = n.games.empty() ? 0 : std::max_element(n.games.begin(), n.games.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->second;

			for (size_t gi = 0; gi < n.games.size() && gi < std::min<size_t>(k_status_net_rows, static_cast<size_t>(cols) * 3); gi++)
			{
				const int g = game_by({}, n.games[gi].first);
				const float rx = gx + (cw + 24.0f) * static_cast<float>(gi / 3);
				const float ry = nc.y + 14.0f + 54.0f * static_cast<float>(gi % 3);
				draw_status_row(p, {rx, ry, cw, 52.0f}, n.games[gi].first, g, n.games[gi].second, most, is_focus(g));
			}
		}
	}

	void ui::choose_setting(const std::string& id, const std::string& value)
	{
		const setting_row* r = setting_row_of(id);

		if (!r || r->choices.empty() || setting_value(r->id, r->choices[0].value) == value)
		{
			return;
		}

		m_state.set_setting(id, value);
		m_sounds.push_back(sound::tick);

		if (id == "display_hz")
		{
			ui_action a;
			a.kind = ui_action::type::set_display_hz;
			m_actions.push_back(a);
			show_toast(localize("The display mode changes the next time the launcher starts"), 3.0f);
		}
	}

	// "Played 2 hours ago · 4 h 12 min in total", in the menu's language (its formats: shelf_lang.h), with the same steps as
	// shelf_library.cpp's format_ago and format_duration (minutes up to 89, hours up to 35, then days; a minute rounded).
	// (2026-11-22) How long ago, in the menu's language: "just now", "5 minutes ago", "3 hours ago", "2 days ago" (game_line's steps).
	std::string ui::ago_text(int64_t then) const
	{
		const lang l = language();
		const lang_formats& f = formats(l);
		const int64_t d = std::max<int64_t>(0, m_now - then);

		if (d < 90)
		{
			return f.ago_now;
		}

		if (d < 90 * 60)
		{
			const int minutes = static_cast<int>((d + 30) / 60);
			return format_text(plural(l, f.ago_minutes, minutes), minutes);
		}

		if (d < 36 * 3600)
		{
			const int hours = static_cast<int>((d + 1800) / 3600);
			return format_text(plural(l, f.ago_hours, hours), hours);
		}

		const int days = static_cast<int>(std::min<int64_t>((d + 43200) / 86400, 1000000));
		return format_text(plural(l, f.ago_days, days), days);
	}

	std::string ui::game_line(const game_entry& g, const char* separator) const
	{
		const game_state* st = m_state.find(g.key);

		if (!st || st->last_played <= 0)
		{
			return localize("Not played yet");
		}

		const lang l = language();
		const lang_formats& f = formats(l);
		const int64_t d = m_now - st->last_played;
		std::string stats;

		if (d < 90)
		{
			stats = f.played_now;
		}
		else if (d < 90 * 60)
		{
			const int minutes = static_cast<int>((d + 30) / 60);
			stats = format_text(plural(l, f.played_minutes, minutes), minutes);
		}
		else if (d < 36 * 3600)
		{
			const int hours = static_cast<int>((d + 1800) / 3600);
			stats = format_text(plural(l, f.played_hours, hours), hours);
		}
		else
		{
			const int days = static_cast<int>(std::min<int64_t>((d + 43200) / 86400, 1000000));
			stats = format_text(plural(l, f.played_days, days), days);
		}

		if (st->play_seconds > 0)
		{
			std::string total;

			if (st->play_seconds < 60)
			{
				total = f.less_than_a_minute;
			}
			else
			{
				const int minutes = static_cast<int>(std::min<int64_t>(st->play_seconds / 60, 60000000));
				total = minutes < 60 ? format_text(f.duration_minutes, minutes) : format_text(f.duration_hours_minutes, minutes / 60, minutes % 60);
			}

			stats += separator + format_text(f.in_total, total.c_str());
		}

		return stats;
	}

	// "5 games", in the menu's language and with its plural.
	std::string ui::count_text(size_t games) const
	{
		const lang l = language();
		const int n = static_cast<int>(std::min<size_t>(games, 1000000));
		return format_text(plural(l, formats(l).games, n), n);
	}

	void ui::theme_colors(color& centre, color& wave) const
	{
		const std::string theme = setting_value("theme", "silver");
		theme_colors_def t = k_theme_silver;

		if (theme == "indigo")
		{
			t = k_theme_indigo;
		}
		else if (theme == "crimson")
		{
			t = k_theme_crimson;
		}
		else if (theme == "month")
		{
			int year = 0, month = 1, day = 1;
			civil_from_days((m_now + m_clock_offset) / 86400, year, month, day);
			t = k_theme_months[std::clamp(month - 1, 0, 11)];
		}
		else if (theme.size() == 3 && theme[0] == 'm' && theme[1] >= '0' && theme[1] <= '1' && theme[2] >= '0' && theme[2] <= '9')
		{
			// TB19.8: one month's colour, whatever the date ("m01" to "m12")
			t = k_theme_months[std::clamp((theme[1] - '0') * 10 + (theme[2] - '0') - 1, 0, 11)];
		}

		centre = hex(t.centre);
		wave = hex(t.wave);
	}

	// The XMB's icons: the design's stroke icons (24 x 24, lines 1.5 wide) made of the painter's rings, arcs, outlines and bars, centred on
	// (cx, cy) and `size` dp a side.
	void ui::draw_xmb_icon(painter& p, int icon, float cx, float cy, float size, const color& c)
	{
		// TB19.8: sl1kz's icon, white in the atlas, in the colour asked for.
		if (icon >= 0 && icon <= xi_friends)
		{
			rect uv;

			if (const texture* atlas = m_art.ui_icon(k_xmb_icon_files[icon], uv))
			{
				const float side = size * k_xmb_icon_scale;
				p.picture(atlas, {cx - side * 0.5f, cy - side * 0.5f, side, side}, 0.0f, c, {0, 0, 0, 0}, 0.0f, uv);
				return;
			}
		}

		icon = icon == xi_player || icon == xi_friends ? xi_users : icon == xi_rpcn ? xi_globe : icon == xi_patches ? xi_gear : icon == xi_input ? xi_game : icon;
		const float u = size / 24.0f;
		const float sw = 1.5f * u;
		constexpr float tau = 6.2831853f;
		const auto px = [&](float x) { return cx + (x - 12.0f) * u; };
		const auto py = [&](float y) { return cy + (y - 12.0f) * u; };
		const auto ring = [&](float x, float y, float r) { p.arc(px(x), py(y), r * u, sw, 0.0f, tau, c); };
		const auto arc = [&](float x, float y, float r, float start, float sweep) { p.arc(px(x), py(y), r * u, sw, start, sweep, c); };
		const auto box = [&](float x0, float y0, float x1, float y1, float radius)
		{
			p.outline({px(x0) - sw * 0.5f, py(y0) - sw * 0.5f, (x1 - x0) * u + sw, (y1 - y0) * u + sw}, radius * u + sw * 0.5f, sw, c);
		};
		const auto bar = [&](float x0, float y0, float x1, float y1) // a straight line along x or y
		{
			p.fill({px(x0) - sw * 0.5f, py(y0) - sw * 0.5f, (x1 - x0) * u + sw, (y1 - y0) * u + sw}, sw * 0.5f, c);
		};
		const auto dot = [&](float x, float y, float r) { p.fill({px(x) - r * u, py(y) - r * u, 2.0f * r * u, 2.0f * r * u}, r * u, c); };

		switch (icon)
		{
		case xi_users:
			ring(12.0f, 8.0f, 4.0f);
			arc(12.0f, 21.0f, 8.0f, tau * 0.5f, tau * 0.5f); // the shoulders: the upper half
			break;
		case xi_settings:
			box(3.0f, 5.0f, 21.0f, 8.0f, 1.0f);
			box(3.0f, 11.0f, 21.0f, 14.0f, 1.0f);
			box(3.0f, 17.0f, 21.0f, 20.0f, 1.0f);
			bar(8.0f, 4.0f, 8.0f, 9.0f);
			bar(15.0f, 10.0f, 15.0f, 15.0f);
			bar(10.0f, 16.0f, 10.0f, 21.0f);
			break;
		case xi_game:
			box(2.0f, 8.0f, 22.0f, 17.5f, 4.75f);
			bar(7.0f, 10.5f, 7.0f, 15.0f);
			bar(4.75f, 12.75f, 9.25f, 12.75f);
			dot(16.5f, 11.5f, 1.0f);
			dot(18.5f, 14.0f, 1.0f);
			break;
		case xi_network:
		case xi_globe:
			ring(12.0f, 12.0f, 9.0f);
			bar(3.0f, 12.0f, 21.0f, 12.0f);
			box(8.5f, 3.0f, 15.5f, 21.0f, 3.5f); // a meridian
			break;
		case xi_palette:
			ring(12.0f, 12.0f, 9.0f);
			dot(8.0f, 11.0f, 1.2f);
			dot(11.0f, 7.5f, 1.2f);
			dot(15.5f, 8.5f, 1.2f);
			dot(15.0f, 15.5f, 2.0f);
			break;
		case xi_monitor:
			box(3.0f, 5.0f, 21.0f, 16.0f, 1.5f);
			bar(12.0f, 16.0f, 12.0f, 20.0f);
			bar(8.0f, 20.0f, 16.0f, 20.0f);
			break;
		case xi_speaker:
			box(4.0f, 9.0f, 9.0f, 15.0f, 1.0f);
			arc(9.0f, 12.0f, 4.5f, -tau * 0.125f, tau * 0.25f);
			arc(9.0f, 12.0f, 8.5f, -tau * 0.125f, tau * 0.25f);
			break;
		case xi_bell:
			arc(12.0f, 11.0f, 6.0f, tau * 0.5f, tau * 0.5f);
			bar(6.0f, 11.0f, 6.0f, 16.0f);
			bar(18.0f, 11.0f, 18.0f, 16.0f);
			bar(4.0f, 17.0f, 20.0f, 17.0f);
			dot(12.0f, 20.0f, 1.4f);
			break;
		case xi_gear:
			ring(12.0f, 12.0f, 3.5f);
			ring(12.0f, 12.0f, 7.5f);
			bar(12.0f, 2.0f, 12.0f, 4.5f);
			bar(12.0f, 19.5f, 12.0f, 22.0f);
			bar(2.0f, 12.0f, 4.5f, 12.0f);
			bar(19.5f, 12.0f, 22.0f, 12.0f);
			break;
		case xi_folder:
			box(3.0f, 7.0f, 21.0f, 19.0f, 1.5f);
			bar(3.0f, 5.0f, 10.0f, 5.0f);
			bar(3.0f, 5.0f, 3.0f, 7.0f);
			bar(10.0f, 5.0f, 10.0f, 7.0f);
			break;
		case xi_info:
			ring(12.0f, 12.0f, 9.0f);
			bar(12.0f, 11.0f, 12.0f, 17.0f);
			dot(12.0f, 7.75f, 1.1f);
			break;
		case xi_power:
			arc(12.0f, 13.0f, 8.0f, -tau * 0.25f + 0.62f, tau - 1.24f);
			bar(12.0f, 3.0f, 12.0f, 11.0f);
			break;
		case xi_chat:
			box(3.0f, 4.0f, 21.0f, 16.0f, 3.0f);
			bar(8.0f, 16.0f, 8.0f, 20.0f);
			bar(8.0f, 20.0f, 11.0f, 20.0f);
			break;
		case xi_clock:
			ring(12.0f, 12.0f, 9.0f);
			bar(12.0f, 7.0f, 12.0f, 12.0f);
			bar(12.0f, 12.0f, 15.5f, 12.0f);
			break;
		case xi_heart:
			p.text_mid(face::semibold, k_heart, cx, cy, size * 0.82f, c, align::center);
			break;
		case xi_update:
			// (TB10) An arrow down into a tray; the arrow's head as two strokes of overlapping dots (the shapes have no slanted line).
			bar(12.0f, 3.0f, 12.0f, 14.5f);

			for (int i = 1; i <= 5; i++)
			{
				const float d = static_cast<float>(i) * 0.95f;
				dot(12.0f - d, 14.5f - d, 0.85f);
				dot(12.0f + d, 14.5f - d, 0.85f);
			}

			bar(4.0f, 20.0f, 20.0f, 20.0f);
			bar(4.0f, 16.5f, 4.0f, 20.0f);
			bar(20.0f, 16.5f, 20.0f, 20.0f);
			break;
		// PS5SX3 friends
		case xi_message:
			// A speech bubble with two lines of text, its tail at the lower left.
			box(3.0f, 4.5f, 21.0f, 16.5f, 3.0f);
			bar(7.0f, 8.5f, 17.0f, 8.5f);
			bar(7.0f, 12.5f, 13.5f, 12.5f);
			bar(7.5f, 16.5f, 7.5f, 20.5f);
			bar(7.5f, 20.5f, 11.0f, 20.5f);
			break;
		case xi_add:
			bar(12.0f, 5.0f, 12.0f, 19.0f);
			bar(5.0f, 12.0f, 19.0f, 12.0f);
			break;
		case xi_signal:
			// A signal: a dot and two arcs over it.
			dot(12.0f, 17.5f, 1.6f);
			arc(12.0f, 17.5f, 5.5f, tau * 0.625f, tau * 0.25f);
			arc(12.0f, 17.5f, 10.0f, tau * 0.625f, tau * 0.25f);
			break;
		default:
			break;
		}
	}

	// A picture in the Game column: a folder's (its gradient and icon) or a game's (its ICON0, or its name on a gradient until there is one),
	// with the focused one's glow.
	void ui::draw_xmb_tile(painter& p, const xmb_item& it, const rect& r, float grow, float a)
	{
		const float radius = 8.0f;

		if (grow > 0.01f)
		{
			p.shadow(r, radius, 34.0f, color(1, 1, 1, 0.35f * grow));
		}

		p.shadow(r, radius, 14.0f, color(0, 0, 0, 0.30f), 0.0f, 6.0f);

		if (it.kind == xmb_kind::disc)
		{
			draw_disc_tile(p, r, grow);
			return;
		}

		if (it.kind != xmb_kind::game || !m_games)
		{
			p.gradient(r, radius, rgb8(0x7f, 0x87, 0x96), rgb8(0x4a, 0x50, 0x5b));
			draw_xmb_icon(p, it.kind == xmb_kind::folder_recent ? xi_clock : xi_heart, r.cx(), r.cy(), r.h * 0.52f, color(0.957f, 0.965f, 0.98f, 1.0f));
			return;
		}

		const art_set& art = m_art.get(it.index);
		const game_entry& g = (*m_games)[static_cast<size_t>(it.index)];

		if (art.placeholder)
		{
			p.picture(art.placeholder, r, radius);
		}
		else
		{
			p.fill(r, radius, color(0.10f, 0.12f, 0.18f, 1.0f));
		}

		if (art.has_icon && art.icon)
		{
			const color sheen(1.0f, 1.0f, 1.0f, 0.40f * grow);
			p.picture(art.icon, r, radius, color(1, 1, 1, ease_out_cubic(art.icon_fade)), sheen, grow > 0.5f ? m_sheen : -2.0f);
		}
		else
		{
			// No picture of its own: the name on the gradient.
			const float size = lerp(12.0f, 20.0f, grow);
			const std::vector<std::string> lines = p.wrap(face::display_semibold, g.title, size, r.w - 16.0f, 3);
			const float lh = size * 1.15f;
			float y = r.cy() - lh * static_cast<float>(lines.size() - 1) * 0.5f;

			for (const std::string& line : lines)
			{
				p.text_mid(face::display_semibold, line, r.cx(), y, size, color(1, 1, 1, 0.94f), align::center);
				y += lh;
			}
		}

		// The favourites' mark.
		const game_state* st = m_state.find(g.key);

		if (st && st->favorite)
		{
			const float s = lerp(18.0f, 26.0f, grow);
			const rect badge{r.right() - s - 5.0f, r.y + 5.0f, s, s};
			p.fill(badge, s * 0.5f, color(0, 0, 0, 0.55f));
			p.text_mid(face::semibold, k_heart, badge.cx(), badge.cy() + 0.5f, s * 0.58f, color(1, 1, 1, 0.92f), align::center);
		}

		(void)a;
	}

	// One item of the column, `d` rows after the column's position (fractional while it moves): the focused one's top at k_xmb_focus_y, the
	// ones after it below it, the one before it above the categories (dimmer), the others leaving the screen. Its picture or ring is
	// centred on the column's line (`dx` from it while the category row slides), its name to the right, and under the focused one's name its line.
	void ui::draw_xmb_item(painter& p, const xmb_item& it, float d, float grow, float a, float dx)
	{
		const bool tile = it.kind == xmb_kind::folder_recent || it.kind == xmb_kind::folder_favorites || it.kind == xmb_kind::game || it.kind == xmb_kind::disc;
		// PS5SX3 friends: every item of the Friends column is a square picture's size (Add Friend's and Messages' rings in it), so its rows
		// keep one spacing.
		const bool avatar = it.kind == xmb_kind::friend_me || it.kind == xmb_kind::friend_add || it.kind == xmb_kind::friend_messages ||
			it.kind == xmb_kind::friend_met || it.kind == xmb_kind::friend_feed || it.kind == xmb_kind::friend_invites ||
			it.kind == xmb_kind::friend_received || it.kind == xmb_kind::friend_entry || it.kind == xmb_kind::friend_sent;
		const float w = tile ? lerp(k_xmb_tile_w, k_xmb_tile_fw, grow) : avatar ? lerp(k_xmb_avatar, k_xmb_avatar_f, grow) : lerp(k_xmb_ring, k_xmb_ring_f, grow);
		const float h = tile ? lerp(k_xmb_tile_h, k_xmb_tile_fh, grow) : w;
		// Where it goes follows the rows before it: the Game column's empty item (its last, drawn as a ring) comes after the column's tiles
		// (the disc, the folders), so it is placed with their sizes and gaps (TB14: with a ring's it went up over the row before it).
		const bool tile_row = tile || it.kind == xmb_kind::empty;
		const float big = tile_row ? k_xmb_tile_fh : avatar ? k_xmb_avatar_f : k_xmb_ring_f;
		const float small = tile_row ? k_xmb_tile_h : avatar ? k_xmb_avatar : k_xmb_ring;
		const float gap = tile_row ? k_xmb_tile_gap : avatar ? k_xmb_avatar_gap : k_xmb_ring_gap;
		float top = 0.0f, alpha = 1.0f;

		if (d >= 0.0f)
		{
			top = d <= 1.0f ? k_xmb_focus_y + d * (big + gap) : k_xmb_focus_y + big + gap + (d - 1.0f) * (small + gap);
			top += m_xmb_push * saturate(d); // (TB10: under a focused disc item with lines of its own)
		}
		else if (d >= -1.0f)
		{
			top = lerp(k_xmb_focus_y, k_xmb_above_y, -d);
			alpha = lerp(1.0f, 0.55f, -d);
		}
		else
		{
			top = k_xmb_above_y + (d + 1.0f) * (small + gap);
			alpha = 0.55f * saturate(2.0f + d);
		}

		alpha *= 1.0f - smoothstep(940.0f, 1012.0f, top + h);

		if (alpha < 0.003f)
		{
			return;
		}

		p.push_alpha(alpha * a);
		const float axis = k_xmb_axis + dx;
		const rect box{axis - w * 0.5f, top, w, h};
		const color ink(0.957f, 0.965f, 0.98f, 1.0f);

		std::string title, sub;
		int icon = xi_info;

		switch (it.kind)
		{
		case xmb_kind::player:
			title = localize("Player 1");
			sub = "RPCN  ·  " + (m_rpcn_npid.empty() ? localize("Not set") : m_rpcn_npid);
			icon = xi_player;
			break;
		case xmb_kind::quit:
			title = localize("Quit to PS5 Home Screen");
			sub = localize("Closes the launcher and goes back to the console's home screen.");
			icon = xi_power;
			break;
		case xmb_kind::page:
			title = localize(k_xmb_pages[it.index].name);
			sub = localize(k_xmb_pages[it.index].sub);
			icon = k_xmb_pages[it.index].icon;

			// TB10: a newer build a check found is said under System Update.
			if (it.index == k_system_update_page && !m_upd_latest.empty())
			{
				sub = format_text(formats(language()).update_badge, m_upd_latest.c_str());
			}

			break;
		case xmb_kind::folder_recent:
		case xmb_kind::folder_favorites:
		{
			const bool recent = it.kind == xmb_kind::folder_recent;
			size_t n = 0;

			for (const int g : m_sorted)
			{
				const game_state* st = m_state.find((*m_games)[static_cast<size_t>(g)].key);
				n += st && (recent ? st->last_played > 0 : st->favorite) ? 1 : 0;
			}

			title = localize(recent ? "Recently Played" : "Favorites");
			sub = count_text(n);
			break;
		}
		case xmb_kind::game:
		{
			const game_entry& g = (*m_games)[static_cast<size_t>(it.index)];
			title = g.title;
			sub = g.problem.empty() ? game_line(g, "  ·  ") : problem_text(g.problem);

			if (const std::string friends = friends_play_line(g); !friends.empty() && g.problem.empty())
			{
				sub += "  ·  " + friends; // (2026-11-22) friends play this
			}

			if (const std::string online = online_tag(g); !online.empty() && g.problem.empty())
			{
				sub += "  ·  " + online; // (2026-11-22) the network that runs its online play
			}
			break;
		}
		case xmb_kind::rpcn:
			title = localize("RPCN account");
			sub = m_rpcn_host + "  ·  " + (m_rpcn_npid.empty() ? localize("Not set") : m_rpcn_npid);
			icon = xi_rpcn;
			break;
		case xmb_kind::discord:
			title = "Discord";
			sub = PS5SX3_DISCORD_MARK_TEXT;
			icon = xi_chat;
			break;
		case xmb_kind::disc:
			title = m_disc.title.empty() ? localize("PS3 disc") : m_disc.title;
			break;
		default:
			break;
		}

		// PS5SX3 friends: the Friends column's items and Online Status. A friend's picture (or a ring for Add Friend and Messages), its name, and
		// under the focused one's name what it is doing; the others say it after their name, dimmer. A conversation's unread messages are a
		// count at the picture's corner.
		color sub_color = k_text_mid;
		std::string friend_name;
		int online = -1;
		int unread = 0;

		if (it.kind == xmb_kind::net_status)
		{
			title = localize("Online Status");
			sub = localize("RPCN, your friends online, and what PS5SX3 players play");
			icon = xi_signal;
		}
		else if (avatar)
		{
			const shelf::lang_formats& f = formats(language());
			const friends_item fi = it.index >= 0 && it.index < static_cast<int>(m_friend_items.size()) ? m_friend_items[static_cast<size_t>(it.index)] :
				friends_item{it.kind == xmb_kind::friend_add ? friends_item::kind::add : friends_item::kind::me, {}};
			const color green(0.62f, 0.91f, 0.74f, 0.96f);

			switch (it.kind)
			{
			case xmb_kind::friend_me:
			{
				const std::string account = !m_rpcn_friends.account.empty() ? m_rpcn_friends.account : m_rpcn_npid;
				friend_name = account.empty() ? std::string("?") : account;
				title = account.empty() ? localize("RPCN account") : account;

				switch (m_rpcn_friends.state)
				{
				case rpcn_friends_view::phase::ready:
					online = setting_value("friends_offline", "off") == "on" ? 0 : 1;
					sub = setting_value("friends_offline", "off") == "on" ? localize("Appear offline") :
						localize(setting_value("friends_presence", "on") == "on" ? "Online · your friends see what you play" : "Online · what you play is hidden");
					sub_color = setting_value("friends_offline", "off") == "on" ? k_text_mid : green;
					break;
				case rpcn_friends_view::phase::not_set_up:
					sub = f.rpcn_friends_not_set_up;
					sub_color = k_amber;
					break;
				case rpcn_friends_view::phase::failed:
					sub = m_rpcn_friends.message;
					sub_color = k_amber;
					break;
				default:
					sub = setting_value("friends_offline", "off") == "on" ? localize("Appear offline") : format_text(f.rpcn_friends_signing_in, title.c_str());
					break;
				}

				break;
			}
			case xmb_kind::friend_add:
				title = localize("Add Friend");
				sub = localize("Send a friend request with their RPCN ID");
				icon = xi_add;
				break;
			case xmb_kind::friend_feed:
				title = localize("What's New");
				sub = m_rpcn_friends.feed.empty() ? std::string() : m_rpcn_friends.feed.front().name + "  \xC2\xB7  " + m_rpcn_friends.feed.front().title;
				icon = xi_bell;
				break;
			case xmb_kind::friend_invites:
			{
				const std::vector<game_invite>& inv = m_rpcn_friends.invites;
				title = localize("Game Invites");
				sub = inv.empty() ? std::string() : inv.front().name + "  \xC2\xB7  " + (inv.front().game.empty() ? localize("A game") : inv.front().game);
				icon = xi_game;
				break;
			}
			case xmb_kind::friend_met:
				title = localize("Players Met");
				sub = format_text(plural(language(), formats(language()).count_players_met, static_cast<long long>(m_rpcn_friends.met.size())),
					static_cast<int>(m_rpcn_friends.met.size()));
				icon = xi_users;
				break;
			case xmb_kind::friend_messages:
			{
				for (const auto& [name, messages] : m_rpcn_friends.chats)
				{
					unread += find_friend(name) ? chat_unread(messages) : 0;
				}

				title = localize("Messages");
				sub = unread ? format_text(plural(language(), formats(language()).count_new_messages, unread), static_cast<int>(unread)) :
					localize("Short messages with your friends");
				sub_color = unread ? k_amber : k_text_mid;
				icon = xi_message;
				break;
			}
			case xmb_kind::friend_received:
				friend_name = title = fi.name;
				sub = localize("Wants to be your friend");
				sub_color = k_amber;
				break;
			case xmb_kind::friend_entry:
				friend_name = title = fi.name;

				if (const rpcn_friend* fr = find_friend(fi.name))
				{
					sub = friend_line(*fr, sub_color);
					online = fr->online ? 1 : 0;
				}

				if (const auto ch = m_rpcn_friends.chats.find(fi.name); ch != m_rpcn_friends.chats.end())
				{
					unread = chat_unread(ch->second);
				}

				break;
			case xmb_kind::friend_sent:
				friend_name = title = fi.name;
				sub = localize("Waiting for an answer");
				break;
			default:
				break;
			}

			(void)green;
		}

		if (it.kind == xmb_kind::empty)
		{
			// The column's own words when it has no game: what fills it.
			std::string body;
			bool places = false;

			if (m_folder)
			{
				title = localize(m_tab == tab::recent ? "Nothing played yet" : "No favorites yet");
				body = localize(m_tab == tab::recent ? "The games you start show up here, the latest first." :
					"Press the triangle button on a game and choose Add to Favorites to keep it here.");
			}
			else if (m_scanning)
			{
				title = localize("Looking for games…");
				body = localize("The first look at a large library can take a while. What the launcher reads is remembered, so the next start is quick.");
			}
			else
			{
				title = localize("No games yet");
				body = localize("Put game images (.iso, with the .dkey file of a Redump image next to it), game folders or packages (.pkg, installed for you) in one of these places, then choose Scan for games in Settings.");
				places = !m_places.empty();
			}

			const rect ring_box{axis - k_xmb_ring_f * 0.5f, top, k_xmb_ring_f, k_xmb_ring_f};
			p.outline(ring_box, k_xmb_ring_f * 0.5f, 2.0f, ink.with_alpha(0.8f));
			draw_xmb_icon(p, m_scanning ? xi_clock : xi_info, ring_box.cx(), ring_box.cy(), k_xmb_ring_f * 0.5f, ink);
			const float tx = ring_box.right() + 24.0f;

			// TB14: under a focused disc's own lines the block goes low: its lines fade out above the buttons' line
			// (draw_hints, y 1000) instead of running into them, as the items going off the screen do. Focused, all of it shows.
			const auto line = [&p](float y_mid, auto&& draw)
			{
				const float la = 1.0f - smoothstep(930.0f, 962.0f, y_mid);

				if (la > 0.003f)
				{
					p.push_alpha(la);
					draw();
					p.pop_alpha();
				}
			};

			line(ring_box.cy() - 8.0f, [&] { p.text_shadowed(face::display_bold, title, tx, ring_box.cy() + 2.0f, 30.0f, k_white, align::left, -0.3f); });
			float y = ring_box.cy() + 40.0f;

			if (!m_folder && !m_scanning && m_firmware_missing)
			{
				for (const std::string& firmware_line : p.wrap(face::medium, firmware_missing_text(), 21.0f, 900.0f, 4))
				{
					line(y, [&] { p.text_mid(face::medium, firmware_line, tx, y, 21.0f, k_amber); });
					y += 31.0f;
				}

				y += 8.0f;
			}

			if (places && !m_unreadable_images.empty())
			{
				for (const std::string& images_line : p.wrap(face::medium, unreadable_images_text(), 21.0f, 900.0f, 2))
				{
					line(y, [&] { p.text_mid(face::medium, images_line, tx, y, 21.0f, k_amber); });
					y += 31.0f;
				}

				y += 8.0f;
			}

			for (const std::string& body_line : p.wrap(face::regular, body, 21.0f, 900.0f, 4))
			{
				line(y, [&] { p.text_mid(face::regular, body_line, tx, y, 21.0f, k_text_mid); });
				y += 31.0f;
			}

			if (places)
			{
				y += 8.0f;

				for (size_t i = 0; i < m_places.size() && i < (m_firmware_missing ? 2 : 3); i++)
				{
					line(y, [&] { p.text_mid(face::medium, m_places[i], tx, y, 21.0f, k_text_hi); });
					y += 31.0f;
				}

				line(y, [&] { p.text_mid(face::medium, localize(k_or_usb_top), tx, y, 21.0f, k_text_hi); });
			}

			p.pop_alpha();
			return;
		}

		if (tile)
		{
			draw_xmb_tile(p, it, box, grow, a);
		}
		else if (avatar && !friend_name.empty())
		{
			draw_avatar(p, friend_name, box, grow, online); // PS5SX3 friends
		}
		else
		{
			// (PS5SX3 friends: Add Friend's and Messages' rings, as big as a ring item's in the picture's box)
			const rect ring = avatar ? rect{box.cx() - w * 0.39f, box.cy() - w * 0.39f, w * 0.78f, w * 0.78f} : box;

			if (grow > 0.01f)
			{
				p.shadow(ring, ring.w * 0.5f, 28.0f, color(1, 1, 1, 0.35f * grow));
			}

			p.outline(ring, ring.w * 0.5f, 2.0f, ink.with_alpha(0.8f));
			draw_xmb_icon(p, icon, ring.cx(), ring.cy(), ring.w * 0.5f, ink);
		}

		// PS5SX3 friends: the unread messages' count at the picture's (the ring's) top right corner.
		if (unread > 0)
		{
			const std::string n = unread > 99 ? std::string("99+") : std::to_string(unread);
			const float bh = lerp(22.0f, 28.0f, grow);
			const float bw = std::max(bh, p.measure(face::semibold, n, bh * 0.62f) + bh * 0.6f);
			const rect badge{box.right() - bw * 0.6f, box.y - bh * 0.35f, bw, bh};
			p.fill(badge, bh * 0.5f, k_amber.with_alpha(1.0f));
			p.text_mid(face::semibold, n, badge.cx(), badge.cy() + 0.5f, bh * 0.62f, k_ink, align::center);
		}

		// The name, and under the focused one's its line (PS5SX3 TB15.3: up to the options column while it is open, not under it).
		const float tx = box.right() + (tile ? 26.0f : 24.0f);
		float max_w = std::max(200.0f, m_width - tx - 120.0f);

		if (m_side_open || m_side.x >= 0.01f)
		{
			max_w = std::max(200.0f, std::min(max_w, m_width - k_side_w - 48.0f - tx));
		}
		const float title_px = lerp(23.0f, 30.0f, grow);
		const float title_y = box.cy() - 16.0f * grow;
		const std::string shown = p.fit(grow > 0.5f ? face::display_bold : face::semibold, title, title_px, max_w);
		p.text_shadowed(grow > 0.5f ? face::display_bold : face::semibold, shown, tx, title_y + p.cap_height(face::semibold, title_px) * 0.5f, title_px,
			color(1, 1, 1, lerp(0.84f, 1.0f, grow)));

		// PS5SX3 friends: a friend's (a request's) doing after its name while it is not focused, dimmer, going as it grows (its line takes over).
		if (avatar && (it.kind == xmb_kind::friend_entry || it.kind == xmb_kind::friend_received || it.kind == xmb_kind::friend_sent) && grow < 0.98f &&
			!sub.empty())
		{
			const float nx = tx + p.measure(face::semibold, shown, title_px) + 16.0f;
			p.push_alpha(1.0f - grow);
			p.text_mid(face::medium, p.fit(face::medium, sub, 19.0f, std::max(80.0f, tx + max_w - nx)), nx, title_y + 1.0f, 19.0f, sub_color.with_alpha(sub_color.a * 0.85f));
			p.pop_alpha();
		}

		if (grow > 0.02f && !sub.empty())
		{
			const bool problem = it.kind == xmb_kind::game && !(*m_games)[static_cast<size_t>(it.index)].problem.empty();
			float sub_y = box.cy() + 22.0f * grow;
			p.push_alpha(grow);

			// A game that cannot start says why in full, on up to three lines: such a line ends with what to do about it, and one line cut
			// that off in every language ("... put PS3UPDAT.PUP (4.92 or newer) on a USB drive (or in th..."). (AI-assisted)
			const std::vector<std::string> lines = problem ? p.wrap(face::medium, sub, 20.0f, max_w, 3) :
				std::vector<std::string>{p.fit(face::medium, sub, 20.0f, max_w)};

			for (size_t i = 0; i < lines.size(); i++)
			{
				sub_y += i ? 28.0f : 0.0f;
				p.text_mid(face::medium, lines[i], tx, sub_y, 20.0f, problem ? k_amber : sub_color);
			}

			// PS5SX3 friends step 2: a friend's About me under what they are doing.
			if (it.kind == xmb_kind::friend_entry)
			{
				if (const auto pr = m_rpcn_friends.profiles.find(friend_name); pr != m_rpcn_friends.profiles.end() && !pr->second.about.empty())
				{
					p.text_mid(face::regular, p.fit(face::regular, "\xE2\x80\x9C" + pr->second.about + "\xE2\x80\x9D", 19.0f, max_w), tx, box.cy() + 22.0f * grow + 32.0f, 19.0f,
						color(1, 1, 1, 0.6f));
				}
			}

			// TB13: a game running on a configuration file of its own: its recommended settings are off, and Triangle restores them.
			// (Under a reason of three lines it would run into the next game's name.)
			if (it.kind == xmb_kind::game && (*m_games)[static_cast<size_t>(it.index)].own_config && lines.size() < 3)
			{
				p.text_mid(face::medium, p.fit(face::medium, localize("Your own settings: recommended settings are off · Triangle to restore"), 20.0f, max_w), tx,
					sub_y + 30.0f, 20.0f, k_amber);
			}

			p.pop_alpha();
		}

		// TB10: the disc item: what it is doing (amber when something is wanted of the person), a bar while it copies or decrypts, and, focused,
		// what to do (the key's names and where they go, what is needed, ...).
		if (it.kind == xmb_kind::disc && grow > 0.02f)
		{
			bool warn = false;
			const std::string line = disc_line(p, warn);
			p.push_alpha(grow);
			p.text_mid(face::medium, p.fit(face::medium, line, 20.0f, max_w), tx, box.cy() + 22.0f * grow, 20.0f, warn ? k_amber : k_text_mid);
			float y = box.cy() + 22.0f * grow + 34.0f;

			if (m_disc.busy())
			{
				const float w = std::min(520.0f, max_w);
				const float f = m_disc.total ? saturate(static_cast<float>(static_cast<double>(m_disc.done) / static_cast<double>(m_disc.total))) : 0.0f;
				p.fill({tx, y - 3.0f, w, 6.0f}, 3.0f, color(1, 1, 1, 0.18f));
				p.fill({tx, y - 3.0f, std::max(6.0f, w * f), 6.0f}, 3.0f, color(0.957f, 0.965f, 0.98f, 0.92f));
				y += 26.0f;
			}

			size_t warn_from = 0;
			const std::vector<std::string> body_lines = disc_body(p, &warn_from);

			for (size_t b = 0; b < body_lines.size(); b++)
			{
				const std::string& body = body_lines[b];

				if (body.size() >= 2 && body[0] == k_disc_option)
				{
					// TB15.2: an answer to the disc's question: its button, then what it does
					const float w = p.text_mid(face::icons, body[1] == 'x' ? shelf::icon::cross : shelf::icon::triangle, tx, y, 25.0f, color(1, 1, 1, 0.95f));
					p.text_mid(face::semibold, p.fit(face::semibold, body.substr(2), 20.0f, max_w - w - 10.0f), tx + w + 10.0f, y + 0.5f, 20.0f, k_text_hi);
				}
				else if (!body.empty() && body[0] == k_disc_option_text)
				{
					p.text_mid(face::regular, p.fit(face::regular, body.substr(1), 19.0f, max_w - k_disc_option_indent), tx + k_disc_option_indent, y, 19.0f, k_text_mid);
				}
				else
				{
					p.text_mid(face::regular, p.fit(face::regular, body, 19.0f, max_w), tx, y, 19.0f, b >= warn_from ? k_amber : k_text_hi);
				}

				y += 28.0f;
			}

			p.pop_alpha();
		}

		p.pop_alpha();
	}

	void ui::draw_xmb(painter& p, float a)
	{
		p.push_alpha(a);

		// The categories: the focused one's icon bigger and named under it (a folder's name in its place while one is open).
		for (int c = 0; c < static_cast<int>(xmb_cat::count); c++)
		{
			const float off = static_cast<float>(c) - m_cat_x.x;
			const float cx = k_xmb_axis + off * k_xmb_cat_step;

			if (cx < -120.0f || cx > m_width + 120.0f)
			{
				continue;
			}

			const float f = saturate(1.0f - std::fabs(off));
			draw_xmb_icon(p, k_cat_icons[c], cx, k_xmb_icon_y, lerp(60.0f, 84.0f, f), color(0.957f, 0.965f, 0.98f, lerp(0.62f, 1.0f, f)));

			if (f > 0.01f)
			{
				std::string label = localize(k_cat_names[c]);

				if (c == static_cast<int>(xmb_cat::game) && m_folder)
				{
					label = localize(m_tab == tab::recent ? "Recently Played" : "Favorites");
				}

				p.text_shadowed(face::semibold, label, cx, 340.0f, 25.0f, color(1, 1, 1, f), align::center);
			}
		}

		// The columns (PS5SX3 TB8): a category's column hangs under its icon and goes with it while the row slides, fading out as it leaves the
		// column's line (gone four fifths of the way to the next category) and in as it comes to it: the one left slides out, the one chosen
		// slides in, one the row passes shows as it goes by. At rest the focused column alone is drawn, on the line exactly (k_xmb_axis). With
		// the wave Still the row does not slide: the column left fades out in place as the one chosen fades in.
		const int cat = static_cast<int>(m_cat);

		if (less_motion())
		{
			const float k = ease_out_cubic(m_cat_fade);

			if (m_prev_cat >= 0 && m_prev_cat != cat && k < 1.0f)
			{
				draw_xmb_column(p, m_prev_cat, 0.0f, 1.0f - k);
			}

			draw_xmb_column(p, cat, 0.0f, k);
		}
		else
		{
			const float x = m_cat_x.x;
			const int lo = std::max(0, static_cast<int>(std::floor(x)));
			const int hi = std::min(static_cast<int>(xmb_cat::count) - 1, static_cast<int>(std::ceil(x)));

			for (int c = lo; c <= hi; c++)
			{
				const float off = static_cast<float>(c) - x;
				const float k = smoothstep(0.0f, 1.0f, saturate(1.0f - std::fabs(off) * 1.25f));
				draw_xmb_column(p, c, off * k_xmb_cat_step, c == cat ? k * ease_out_cubic(m_cat_fade) : k);
			}
		}

		p.pop_alpha();
	}

	// A category's column: the focused one's as it moves (its scroll, each row's growth); another's (the one left, or one the row passes) as it
	// was left, its row focused.
	void ui::draw_xmb_column(painter& p, int cat, float dx, float a)
	{
		if (a < 0.003f)
		{
			return;
		}

		p.push_alpha(a);

		if (cat == static_cast<int>(m_cat))
		{
			const float s = m_xmb_scroll.x;
			const int n = static_cast<int>(m_items.size());
			const int first = std::max(0, static_cast<int>(std::floor(s)) - 2);
			const int last = std::min(n - 1, static_cast<int>(std::ceil(s)) + 8);

			// TB10: the items after a focused disc item go down to make room for its lines (TB13: and after a game's own-settings line).
			m_xmb_push = 0.0f;

			for (int i = first; i <= last; i++)
			{
				if (m_items[static_cast<size_t>(i)].kind == xmb_kind::game && m_games && (*m_games)[static_cast<size_t>(m_items[static_cast<size_t>(i)].index)].own_config)
				{
					const auto grow_it = m_xmb_grow.find(i);
					m_xmb_push = std::max(m_xmb_push, (grow_it == m_xmb_grow.end() ? 0.0f : saturate(grow_it->second.x)) * 30.0f);
				}

				if (m_items[static_cast<size_t>(i)].kind == xmb_kind::disc)
				{
					const auto grow_it = m_xmb_grow.find(i);
					const float grow = grow_it == m_xmb_grow.end() ? 0.0f : saturate(grow_it->second.x);
					const size_t lines = disc_body(p).size();
					m_xmb_push = grow * ((m_disc.busy() ? 26.0f : 0.0f) + 28.0f * static_cast<float>(lines) + (lines || m_disc.busy() ? 12.0f : 0.0f));
				}
			}

			for (int i = first; i <= last; i++)
			{
				const auto grow_it = m_xmb_grow.find(i);
				const float grow = grow_it == m_xmb_grow.end() ? 0.0f : saturate(grow_it->second.x);
				draw_xmb_item(p, m_items[static_cast<size_t>(i)], static_cast<float>(i) - s, grow, 1.0f, dx);
			}

			m_xmb_push = 0.0f;
		}
		else if (cat >= 0 && cat < static_cast<int>(xmb_cat::count))
		{
			const std::vector<xmb_item> items = xmb_items_of(static_cast<xmb_cat>(cat));
			const int n = static_cast<int>(items.size());
			const int row = std::clamp(m_xmb_row[cat], 0, std::max(0, n - 1));

			for (int i = std::max(0, row - 2); i <= std::min(n - 1, row + 8); i++)
			{
				draw_xmb_item(p, items[static_cast<size_t>(i)], static_cast<float>(i - row), i == row ? 1.0f : 0.0f, 1.0f, dx);
			}
		}

		p.pop_alpha();
	}

	// ---- the disc in the drive (PS5SX3 TB10, AI-assisted) ----

	void ui::set_disc(const disc_view& disc)
	{
		disc_view d = disc;

		// TB15.2: a question just answered: being made ready until the helper takes the answer (it looks every 2 s; 8 s at most).
		if (d.st == disc_view::state::choose && !d.id.empty() && d.id == m_disc_chosen_id && m_time - m_disc_chosen_at < 8.0f)
		{
			d.st = disc_view::state::detected;
		}

		// TB14.3: the speed shown, eased (the helper's is over its last ~8 s; this keeps the figure from jumping at each file), from the
		// start of each copy or decryption.
		if (!d.busy())
		{
			m_disc_rate = 0.0f;
			m_disc_rate_st = disc_view::state::none;
		}
		else if (d.st != m_disc_rate_st)
		{
			m_disc_rate_st = d.st;
			m_disc_run_since = m_time;
			m_disc_rate = static_cast<float>(d.rate_bs);
			m_disc_rate_updated = d.updated;
		}
		else if (d.updated != m_disc_rate_updated)
		{
			m_disc_rate_updated = d.updated;
			const float rate = static_cast<float>(d.rate_bs);
			m_disc_rate = m_disc_rate <= 0.0f || rate <= 0.0f ? rate : m_disc_rate + (rate - m_disc_rate) * 0.35f;
		}

		if (!m_games || d.game < 0 || d.game >= static_cast<int>(m_games->size()))
		{
			d.game = -1;
		}

		// The same item (there or not, the same game): only what it says changes.
		if (d.present() == m_disc.present() && d.game == m_disc.game)
		{
			m_disc = d;
			m_disc_pending = false;
			return;
		}

		if (idle() && !m_install.active)
		{
			apply_disc(d);
		}
		else
		{
			m_disc_next = d;
			m_disc_pending = true;
		}
	}

	void ui::apply_disc(const disc_view& d)
	{
		const bool before = m_disc.present();
		const bool after = d.present();
		const int game_cat = static_cast<int>(xmb_cat::game);
		const int old_row = m_xmb_row[game_cat];
		m_disc = d;
		m_disc_pending = false;

		if (before == after)
		{
			// (another game for the item: the column is made again, the focus where it was)
			if (m_cat == xmb_cat::game && !m_folder)
			{
				xmb_rebuild();
				xmb_set_row(old_row, true);
			}

			return;
		}

		const int shift = after ? 1 : -1;

		if (m_folder)
		{
			// The Game column is a folder's now: the row it goes back to moves with the item.
			m_folder_row = std::max(0, m_folder_row + shift);
			return;
		}

		const bool focus_disc = after && m_cat == xmb_cat::game && !m_side_open && m_mode == mode::browse;
		m_xmb_row[game_cat] = std::max(0, old_row + shift);

		if (m_cat != xmb_cat::game)
		{
			return;
		}

		xmb_rebuild();
		xmb_set_row(m_xmb_row[game_cat], true);

		if (focus_disc)
		{
			xmb_set_row(0, false); // (from where the focus was, up to the disc)
		}
	}

	void ui::activate_disc()
	{
		if (m_disc.st == disc_view::state::choose)
		{
			choose_disc(true); // PS5SX3 TB15.2: play it from the disc
			return;
		}

		if (m_disc.st == disc_view::state::ready)
		{
			if (m_disc.game >= 0)
			{
				start_launch(); // (the focused item's game is the disc's copy: as its own item starts it)
				return;
			}

			ui_action a;
			a.kind = ui_action::type::launch_disc;
			m_actions.push_back(a);
			m_sounds.push_back(sound::select);
			return;
		}

		// Not ready: why, where the eyes are.
		std::string text;

		switch (m_disc.st)
		{
		case disc_view::state::detected:
		case disc_view::state::copying:
		case disc_view::state::decrypting:
			text = localize(m_disc.play_chosen ? "The disc is being made ready to play from the drive." :
				"The disc is being copied to the console: it can be played when the copy is done.");
			break;
		case disc_view::state::needs_key:
			text = localize("This disc needs its disc key") + formats(language()).colon + (m_disc.key_any ? m_disc.folder : m_disc.key_name);
			break;
		default:
			text = disc_error_text();
			break;
		}

		show_toast(text, 6.0f);
		m_sounds.push_back(sound::denied);
	}

	// PS5SX3 TB15: the disc item switches between playing it from the drive and copying it, once its title ID is known and the helper can play
	// discs (version 12). TB15.3: a row of its options column (Triangle), no longer Triangle itself.
	bool ui::disc_choice_open() const
	{
		return m_disc.present() && m_disc.can_play && !m_disc.id.empty();
	}

	// PS5SX3 TB15.3: Triangle on the disc item opens its options column once its title ID is known (in every state: the settings can be chosen
	// before the disc is copied or played).
	bool ui::disc_sheet_open() const
	{
		return m_disc.present() && !m_disc.id.empty();
	}

	// The game the disc item's column and pages are about: the library's copy of the disc, else the disc itself as the launcher starts it from
	// the drive (ps5_launcher_disc.cpp, disc_game_of: key and title ID its TITLE_ID's letters and digits). The settings, patches and caches are
	// the title ID's, so what is chosen here before the copy is the copy's too.
	const game_entry* ui::disc_game() const
	{
		if (!disc_sheet_open())
		{
			return nullptr;
		}

		if (m_games && m_disc.game >= 0 && m_disc.game < static_cast<int>(m_games->size()))
		{
			return &(*m_games)[static_cast<size_t>(m_disc.game)];
		}

		std::string id;

		for (const char c : m_disc.id)
		{
			if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
			{
				id += c;
			}
		}

		if (id.empty())
		{
			return nullptr;
		}

		const std::string title = m_disc.title.empty() ? id : m_disc.title;

		if (m_disc_entry.key != id || m_disc_entry.title != title)
		{
			m_disc_entry = game_entry{};
			m_disc_entry.key = id;
			m_disc_entry.title = title;
			m_disc_entry.title_id = id;
			m_disc_entry.kind = "Disc image";
			m_disc_entry.region = region_of(id);
		}

		return &m_disc_entry;
	}

	// How wide the disc item's lines go: 900 dp, and while the options column is open beside it (TB15.3) up to the column's edge, so that
	// none of them (the key file's name) goes under it.
	float ui::disc_text_w() const
	{
		if (!m_side_open && m_side.x < 0.01f)
		{
			return 900.0f;
		}

		const float tx = k_xmb_axis + k_xmb_tile_fw * 0.5f + 26.0f;
		return std::clamp(m_width - k_side_w - 48.0f - tx, 400.0f, 900.0f);
	}

	// PS5SX3 TB18.1: the disc's row in its options column says what this time does: its finished copy played (Cross starts it), played from
	// the disc, or copied (also while a copy made again runs, or one stopped).
	const char* ui::disc_choice_label() const
	{
		if (m_disc.play_chosen)
		{
			return "Play from disc";
		}

		return m_disc.plays_copy() ? "Play the copy" : "Copy to storage";
	}

	void ui::switch_disc_choice()
	{
		const bool play = !m_disc.play_chosen;
		ui_action a;
		a.kind = ui_action::type::disc_choice;
		a.key = play ? "play" : "copy";
		m_actions.push_back(a);
		m_disc.play_chosen = play; // (the launcher's next look says the same: TB18.1, the helper's mode= once it took the choice)

		if (!m_disc.mode.empty())
		{
			m_disc.mode = play ? "play" : "copy";
		}

		// (TB18.1: for this time the disc is in; an older helper keeps it for the disc, as before)
		show_toast(localize(m_disc.mode.empty() ? (play ? "The disc will be played from the drive. A copy that was running stops; its folder is kept." :
			"The disc will be copied to the console.") : play ? "This time the disc is played from the drive. A copy that was running stops; its folder is kept." :
			m_disc.copied ? "This time the disc's finished copy is played." : "This time the disc is copied to storage."), 6.0f);
		m_sounds.push_back(sound::select);
	}

	// PS5SX3 TB18.1: "Copy again" is offered for a finished copy while no copy runs, with a helper that knows it (mode=), and not again until the
	// copy it asked for shows (10 s at most).
	bool ui::disc_again_open() const
	{
		const bool asked = m_disc.id == m_disc_again_id && m_time - m_disc_again_at < 10.0f;
		return m_disc.copied && !m_disc.mode.empty() && !m_disc.busy() && !asked;
	}

	// PS5SX3 TB18.1: the disc copied again although its copy is finished (the finished copy stays until the new one is done, then the new one
	// takes its place).
	void ui::copy_disc_again()
	{
		ui_action a;
		a.kind = ui_action::type::disc_choice;
		a.key = "again";
		m_actions.push_back(a);
		m_disc.play_chosen = false;
		m_disc.mode = "copy";
		m_disc_again_id = m_disc.id;
		m_disc_again_at = m_time;
		show_toast(localize("The disc is copied again. Its finished copy is replaced once the new one is done."), 6.0f);
		m_sounds.push_back(sound::select);
	}

	// PS5SX3 TB15.2: the answer to the disc item's question (state choose): saved for the disc as Triangle saves it, and the item says it is
	// being made ready until the helper (it looks every 2 s) has taken it.
	void ui::choose_disc(bool play)
	{
		ui_action a;
		a.kind = ui_action::type::disc_choice;
		a.key = play ? "play" : "copy";
		m_actions.push_back(a);
		m_disc.play_chosen = play;
		m_disc_chosen_id = m_disc.id;
		m_disc_chosen_at = m_time;
		m_disc.st = disc_view::state::detected;
		show_toast(localize(play ? "The disc will be played from the drive. Keep it in the drive while you play." :
			"The disc will be copied to the console."), 6.0f);
		m_sounds.push_back(sound::select);
	}

	std::string ui::disc_progress_text() const
	{
		return format_text(formats(language()).uninstall_progress, size_text(m_disc.done).c_str(), size_text(m_disc.total).c_str());
	}

	std::string ui::disc_error_text() const
	{
		const std::string& e = m_disc.error;

		if (e == disc_error::no_space) return localize("Not enough free space for the copy");
		if (e == disc_error::key_wrong) return localize("This disc key does not fit this disc");
		if (e == disc_error::key_unreadable) return localize("The disc key file is not a disc key");
		if (e == disc_error::read_failed) return localize("The disc could not be read");
		if (e == disc_error::incomplete) return localize("The copy of this disc is incomplete");
		if (e == disc_error::no_files) return localize("The PS5 shows no PS3 game files on this disc");
		if (e == disc_error::folder_missing) return localize("The disc copy folder is not there");
		if (e == disc_error::folder_fat32) return localize("The disc copy folder is on a FAT32 drive");
		if (e == disc_error::disc_busy) return localize("PS5SX2's disc helper is using the drive");
		return localize("The copy stopped");
	}

	// The speed of a copy or a decryption, and the time left: "21.8 MB/s  ·  about 8 min left". "— MB/s" (and no time left) when the helper
	// has not written its file for 15 s (a drive that waits on a bad sector, a helper that stopped); no time left in the run's first 10 s.
	std::string ui::disc_speed_text() const
	{
		if (!m_disc.busy())
		{
			return {};
		}

		const lang_formats& f = formats(language());
		const int64_t age = m_now - m_disc.updated;
		const bool stale = m_disc.updated > 0 && age > 15;

		if (stale)
		{
			return format_text(f.disc_rate, "—");
		}

		if (m_disc.rate_bs == 0 || m_disc_rate <= 0.0f)
		{
			return {}; // (not known yet, or a helper before TB14.3)
		}

		const double mbs = static_cast<double>(m_disc_rate) / 1e6;
		char number[32];
		std::snprintf(number, sizeof(number), mbs >= 100.0 ? "%.0f" : "%.1f", mbs);
		std::string n = number;

		if (const size_t dot = n.find('.'); dot != std::string::npos)
		{
			n.replace(dot, 1, f.decimal_point);
		}

		std::string text = format_text(f.disc_rate, n.c_str());

		if (m_disc.eta_s >= 0 && m_time - m_disc_run_since >= 10.0f)
		{
			text += "  ·  ";
			text += m_disc.eta_s < 60 ? std::string(f.disc_eta_less_minute) :
				format_text(f.disc_eta_minutes, static_cast<int>(std::min<int64_t>((m_disc.eta_s + 30) / 60, 9999)));
		}

		return text;
	}

	// The speed goes on a line of its own (the body's first) when the line under the name would be too wide with it (German, Russian, ...).
	bool ui::disc_speed_own_line(painter& p) const
	{
		bool warn = false;
		const std::string speed = disc_speed_text();
		return !speed.empty() && disc_line(p, warn).find(speed) == std::string::npos;
	}

	std::string ui::disc_line(painter& p, bool& warn) const
	{
		const std::string dot = "  ·  ";
		// PS5SX3 TB16.5 (helper 16): a disc in an external (USB) drive says so
		const std::string disc_word = localize("PS3 disc") + (m_disc.usb() ? " (USB)" : "");
		warn = false;
		// TB14.3: the speed after the rest of the line, when it fits there
		const auto with_speed = [&](std::string line)
		{
			if (const std::string speed = disc_speed_text(); !speed.empty() && p.measure(face::medium, line + dot + speed, 20.0f) <= disc_text_w())
			{
				line += dot + speed;
			}

			return line;
		};

		switch (m_disc.st)
		{
		case disc_view::state::detected:
			return disc_word + dot + localize("Reading the disc…");
		case disc_view::state::copying:
			if (m_disc.play_chosen)
			{
				return disc_word + dot + localize("Switching to playing from the disc…"); // (TB15: the copy stops in a moment)
			}

			return with_speed(localize("Copying the disc to the console") + dot + disc_progress_text() + dot + percent_text(m_disc.percent));
		case disc_view::state::decrypting:
			return with_speed(localize("Unlocking the copy with the disc key") + dot + disc_progress_text() + dot + percent_text(m_disc.percent));
		case disc_view::state::needs_key:
			warn = true;
			return localize("This disc needs its disc key");
		case disc_view::state::ready:
			return disc_word + dot + localize(m_disc.from_disc ? "Ready to play from the disc: press the cross button" : "Ready: press the cross button to play");
		case disc_view::state::error:
			warn = true;
			return disc_error_text();
		case disc_view::state::choose:
			return disc_word + dot + localize("Choose how to play it"); // (TB15.2)
		case disc_view::state::none:
			break;
		}

		return {};
	}

	std::vector<std::string> ui::disc_body(painter& p, size_t* warn_from) const
	{
		std::vector<std::string> lines;
		if (warn_from)
		{
			*warn_from = static_cast<size_t>(-1);
		}
		// (TB15.3: 900 dp wide, narrower beside the options column: disc_text_w; a line too long for it, a key file's name, goes on to the next)
		const float text_w = disc_text_w();
		const auto para = [&](std::string_view english)
		{
			for (std::string& line : p.wrap(face::regular, localize(english), 19.0f, text_w, 5))
			{
				lines.push_back(std::move(line));
			}
		};
		const auto whole = [&](const std::string& text)
		{
			if (p.measure(face::regular, text, 19.0f) <= text_w)
			{
				lines.push_back(text);
				return;
			}

			for (std::string& line : p.wrap(face::regular, text, 19.0f, text_w, 3))
			{
				lines.push_back(std::move(line));
			}
		};
		const std::string colon = formats(language()).colon;
		const std::string& e = m_disc.error;

		switch (m_disc.st)
		{
		case disc_view::state::choose:
		{
			// PS5SX3 TB15.2: the two answers, each with its button (a line that starts with k_disc_option and the button's letter) and what it
			// means (lines that start with k_disc_option_text, drawn indented under it); then the disc's size and the free space.
			const auto option = [&](char button, const std::string& label, std::string_view english)
			{
				lines.push_back(std::string(1, k_disc_option) + button + label);

				for (std::string& line : p.wrap(face::regular, localize(english), 19.0f, text_w - k_disc_option_indent, 3))
				{
					lines.push_back(std::string(1, k_disc_option_text) + line);
				}
			};
			option('x', localize("Play from disc"), "Starts now. Loads a bit slower; keep the disc in the drive while you play.");
			// (TB15.3: Triangle opens the disc's options column, where it is copied)
			option('t', disc_sheet_open() ? localize("Options") + colon + localize("Copy to the console") : localize("Copy to the console"),
				"About 20 MB/s. Then it plays from the console, and the disc can go back in its box.");

			// (an encrypted disc: the key file the helper found and checked; a long name goes on to a second line)
			if (!m_disc.key_used.empty())
			{
				for (std::string& line : p.wrap(face::regular, localize("Disc key") + colon + m_disc.key_used, 19.0f, text_w, 3))
				{
					lines.push_back(std::move(line));
				}
			}

			std::string sizes;

			if (m_disc.total)
			{
				sizes = localize("Size") + colon + size_text(m_disc.total);
			}

			if (m_disc.free_bytes)
			{
				sizes += (sizes.empty() ? "" : "  ·  ") + localize("Free") + colon + size_text(m_disc.free_bytes);
			}

			if (!sizes.empty())
			{
				whole(sizes);
			}

			if (m_disc.free_bytes && m_disc.needed > m_disc.free_bytes)
			{
				if (warn_from)
				{
					*warn_from = lines.size();
				}

				lines.push_back(localize("Not enough free space for the copy"));
			}
			break;
		}
		case disc_view::state::needs_key:
			if (m_disc.key_any)
			{
				// (AI-assisted, helper 32) what a disc key is, and where to put it: any name does. Under it the disc's title and ID, which the key's
				// game and region have to be.
				para("A PS3 disc is encrypted and needs its disc key: a small .dkey file, which Redump lists for each game and region. Put it in the games folder or at the top of a USB drive, under any name. It is found by itself; the disc can stay in.");
				whole(m_disc.folder);
				whole(localize("Folder") + colon + m_disc.games_dir);
				break;
			}

			para(m_disc.asking ? "Put its disc key in the games folder under one of these names. Then choose to play it from the disc or copy it; the disc can stay in." :
				m_disc.play_chosen ? "Put its disc key in the games folder under one of these names. The game can be played from the disc when the file is there; the disc can stay in." :
				"Put its disc key in the games folder under one of these names. The copy starts by itself when the file is there; the disc can stay in.");
			whole(m_disc.key_name);
			whole(m_disc.key_alt);
			whole(localize("Folder") + colon + m_disc.games_dir);
			break;
		case disc_view::state::error:
			if (e == disc_error::no_space)
			{
				para("Free some space on the console, then put the disc in again.");
				whole(localize("Needed") + colon + size_text(m_disc.needed) + "  ·  " + localize("Free") + colon + size_text(m_disc.free_bytes));
			}
			else if (e == disc_error::key_wrong)
			{
				para(m_disc.key_any ? "Check that the disc key file is this disc's (the same game and region). Once the right one is there, the disc goes on by itself." :
					"Check that the disc key file is this disc's (the same game and region), then put the disc in again.");
				whole(m_disc.key_name);
			}
			else if (e == disc_error::key_unreadable)
			{
				para("A disc key file holds 32 hexadecimal digits (or the key's 16 bytes).");
				whole(m_disc.key_name);
			}
			else if (e == disc_error::read_failed)
			{
				para("Clean the disc and put it in again.");
			}
			else if (e == disc_error::incomplete)
			{
				para("Delete this folder in the games folder, then put the disc in again:");
				whole(m_disc.games_dir + m_disc.detail);
			}
			else if (e == disc_error::no_files)
			{
				para("The disc may be dirty, or it is not a PS3 game disc.");
			}
			else if (e == disc_error::folder_missing || e == disc_error::folder_fat32)
			{
				// PS5SX3 TB15: the disc copy folder (Settings > Library Settings > Game folders)
				para(e == disc_error::folder_missing ? "Connect its drive, or choose another folder for disc copies in Settings > Library Settings > Game folders, then put the disc in again:" :
					"A FAT32 drive cannot hold files of 4 GB. Choose another folder for disc copies in Settings > Library Settings > Game folders, then put the disc in again:");
				whole(m_disc.detail);
			}
			else if (e == disc_error::disc_busy)
			{
				para("Copy the disc instead (in its options: triangle button), or play it from the drive while PS5SX2's disc helper is not running.");
			}
			else
			{
				para("Put the disc in again: the copy goes on from where it stopped.");
			}
			break;
		case disc_view::state::copying:
		case disc_view::state::decrypting:
			// TB14.3: the speed, under the bar, when the line under the name has no room for it
			if (disc_speed_own_line(p))
			{
				lines.push_back(disc_speed_text());
			}

			// TB15.1: a copy through the PS5's mount (the helper's slow=): why it is slow, and what makes it faster, in amber
			if (m_disc.st == disc_view::state::copying && !m_disc.slow.empty())
			{
				if (warn_from)
				{
					*warn_from = lines.size();
				}

				para(m_disc.slow == "ps5sx2" ? "Slow copy: PS5SX2's disc helper is running, so the disc is read through the PS5's mount. Start PS5SX3 without it for copies about 4 times faster." :
				                               "Slow copy: the drive could not be read directly, so the disc is read through the PS5's mount (about 4 times slower).");
			}
			break;
		default:
			break;
		}

		// (AI-assisted) The PS3 firmware is needed for the disc too: said here at once, not when its key is there and the game is started (1084
		// consoles with 1.0 had a disc waiting for its key and no firmware; the disc's lines spoke of the key alone).
		if (m_firmware_missing && (m_disc.st == disc_view::state::needs_key || m_disc.st == disc_view::state::ready))
		{
			if (warn_from)
			{
				*warn_from = lines.size();
			}

			para(m_firmware_bad_file.empty() ? std::string_view(k_libs_missing) : std::string_view(m_firmware_bad_file));
		}

		return lines;
	}

	// The disc item's picture: a disc on the PS3's dark blue, with the copy's or the decryption's progress around it; once the library has the
	// disc's copy, the game's own picture with a small disc on it.
	void ui::draw_disc_tile(painter& p, const rect& r, float grow)
	{
		const float radius = 8.0f;
		const color ink(0.957f, 0.965f, 0.98f, 1.0f);

		if (m_disc.game >= 0 && m_games)
		{
			const art_set& art = m_art.get(m_disc.game);

			if (art.has_icon && art.icon)
			{
				if (art.placeholder)
				{
					p.picture(art.placeholder, r, radius);
				}

				p.picture(art.icon, r, radius, color(1, 1, 1, ease_out_cubic(art.icon_fade)), color(1.0f, 1.0f, 1.0f, 0.40f * grow), grow > 0.5f ? m_sheen : -2.0f);
				const float s = lerp(20.0f, 30.0f, grow);
				const float cx = r.x + 6.0f + s * 0.5f, cy = r.y + 6.0f + s * 0.5f;
				p.fill({cx - s * 0.5f, cy - s * 0.5f, s, s}, s * 0.5f, color(0, 0, 0, 0.60f));
				p.arc(cx, cy, s * 0.34f, 1.6f, 0.0f, 6.2831853f, ink);
				p.arc(cx, cy, s * 0.09f, 1.4f, 0.0f, 6.2831853f, ink);
				return;
			}
		}

		p.gradient(r, radius, rgb8(0x1d, 0x2c, 0x5a), rgb8(0x08, 0x0d, 0x1e));
		const float cx = r.cx(), cy = r.cy();
		const float big = r.h * 0.40f;
		const bool warn = m_disc.st == disc_view::state::error || m_disc.st == disc_view::state::needs_key;
		const color rim = warn ? k_amber : ink;
		p.arc(cx, cy, big, lerp(1.6f, 2.4f, grow), 0.0f, 6.2831853f, rim.with_alpha(m_disc.busy() ? 0.30f : 0.85f));
		p.arc(cx, cy, big * 0.62f, 1.0f, 0.0f, 6.2831853f, ink.with_alpha(0.25f));
		p.arc(cx, cy, big * 0.20f, lerp(1.4f, 2.0f, grow), 0.0f, 6.2831853f, ink.with_alpha(0.85f));

		if (m_disc.busy())
		{
			const float f = m_disc.total ? saturate(static_cast<float>(static_cast<double>(m_disc.done) / static_cast<double>(m_disc.total))) : 0.0f;
			p.arc(cx, cy, big, lerp(2.6f, 3.6f, grow), -1.5707963f, 6.2831853f * f, ink);
		}
		else if (m_disc.st == disc_view::state::detected)
		{
			p.arc(cx, cy, big, lerp(2.6f, 3.6f, grow), m_time * 4.6f, 1.5707963f, ink); // (reading: a quarter going round)
		}

		const float px = lerp(11.0f, 15.0f, grow);
		p.text_mid(face::semibold, "PS3", r.right() - 8.0f, r.bottom() - px * 0.9f, px, ink.with_alpha(0.8f), align::right);
	}

	// The options column at the right edge: a dark shade from the edge, and its rows: a setting's title, its choices (a ring, filled for the
	// one chosen), the actions, and lines of text (a setting's help only while one of its choices is focused).
	void ui::draw_side(painter& p, float a)
	{
		const float k = ease_out_cubic(saturate(m_side.x));

		if (k < 0.003f)
		{
			return;
		}

		const float W = m_width;
		const float slide = (1.0f - k) * 60.0f;
		p.push_alpha(a * k);
		draw_page_shade(p, slide);

		const std::vector<side_row> rows = side_rows();
		const std::string focused_id = m_side_row >= 0 && m_side_row < static_cast<int>(rows.size()) ? rows[static_cast<size_t>(m_side_row)].id : std::string();
		const float x = W - k_side_w + 48.0f + slide;
		const float row_w = k_side_w - 48.0f;
		const xmb_item* it = xmb_focused();
		const float top = it && it->kind == xmb_kind::game ? 330.0f : k_side_top;

		// Where each row goes (a help's lines depend on the font), then (PS5SX3 TB8: System Settings' game languages are longer than the screen)
		// the column scrolled so that the focused row stays two rows clear of the column's ends; a row passing an end fades.
		struct placed
		{
			float y = 0.0f;
			std::vector<std::string> lines; // a help's
			bool shown = true;
		};

		std::vector<placed> at(rows.size());
		float y = top;

		for (size_t i = 0; i < rows.size(); i++)
		{
			const side_row& r = rows[i];
			at[i].y = y;

			if (r.k == side_row::kind::title)
			{
				y += 50.0f;
			}
			else if (r.k == side_row::kind::text)
			{
				at[i].shown = r.id.empty() || r.id == focused_id; // another setting's help is not shown

				if (at[i].shown)
				{
					at[i].lines = p.wrap(face::regular, r.label, 18.0f, row_w - 56.0f, 10);
					y += 6.0f + 27.0f * static_cast<float>(at[i].lines.size()) + 10.0f;
				}
			}
			else
			{
				y += 58.0f;
			}
		}

		const float bottom = 960.0f; // above the hints
		float target = m_side_scroll.target;

		if (m_side_row >= 0 && m_side_row < static_cast<int>(rows.size()))
		{
			const float fy = at[static_cast<size_t>(m_side_row)].y;
			const float margin = 116.0f;
			target = std::max(target, fy + 58.0f + margin - bottom);

			// The focused setting's help under its choices, in view too while the focused row stays in view.
			for (size_t i = static_cast<size_t>(m_side_row) + 1; i < rows.size(); i++)
			{
				if (rows[i].k == side_row::kind::text && rows[i].id == focused_id && at[i].shown && !focused_id.empty())
				{
					const float help_bottom = at[i].y + 6.0f + 27.0f * static_cast<float>(at[i].lines.size()) + 10.0f;
					target = std::max(target, help_bottom + 20.0f - bottom);
					break;
				}
			}

			target = std::min(target, fy - top - margin);
		}

		target = std::clamp(target, 0.0f, std::max(0.0f, y + 20.0f - bottom));
		m_side_scroll.target = target;

		if (m_side_snap)
		{
			m_side_snap = false;
			m_side_scroll.set(target);
		}

		const float scroll = m_side_scroll.x;
		const auto edge_alpha = [&](float row_top, float row_h)
		{
			const float in_top = scroll > 0.5f ? smoothstep(top - 40.0f, top + 12.0f, row_top) : 1.0f;
			const float in_bottom = 1.0f - smoothstep(bottom - 50.0f, bottom + 10.0f, row_top + row_h);
			return in_top * in_bottom;
		};

		for (int i = 0; i < static_cast<int>(rows.size()); i++)
		{
			const side_row& r = rows[static_cast<size_t>(i)];
			const placed& pl = at[static_cast<size_t>(i)];
			const bool focused = i == m_side_row && m_side_open;
			y = pl.y - scroll;

			if (!pl.shown)
			{
				continue;
			}

			if (r.k == side_row::kind::title)
			{
				if (const float ea = edge_alpha(y, 50.0f); ea > 0.003f)
				{
					p.push_alpha(ea);
					p.text_mid(face::medium, r.label, x, y + 25.0f, 20.0f, k_text_lo);
					p.pop_alpha();
				}

				continue;
			}

			if (r.k == side_row::kind::text)
			{
				y += 6.0f;

				for (const std::string& line : pl.lines)
				{
					if (const float ea = edge_alpha(y, 27.0f); ea > 0.003f)
					{
						p.push_alpha(ea);
						p.text_mid(face::regular, line, x, y + 13.0f, 18.0f, k_text_mid);
						p.pop_alpha();
					}

					y += 27.0f;
				}

				continue;
			}

			const float ea = edge_alpha(y, 58.0f);

			if (ea < 0.003f)
			{
				continue;
			}

			p.push_alpha(ea);
			const rect bar{W - k_side_w + slide, y, k_side_w, 58.0f};

			if (focused)
			{
				p.fill(bar, 0.0f, color(1, 1, 1, 0.13f));
				p.fill({bar.x, bar.y, bar.w, 1.0f}, 0.0f, color(1, 1, 1, 0.35f));
				p.fill({bar.x, bar.bottom() - 1.0f, bar.w, 1.0f}, 0.0f, color(1, 1, 1, 0.35f));
			}

			float tx = x;

			if (r.k == side_row::kind::choice)
			{
				p.arc(x + 11.0f, bar.cy(), 10.0f, 2.0f, 0.0f, 6.2831853f, color(0.957f, 0.965f, 0.98f, 0.85f));

				if (r.checked)
				{
					p.fill({x + 6.0f, bar.cy() - 5.0f, 10.0f, 10.0f}, 5.0f, k_white);
				}

				tx += 40.0f;
			}

			// (TB13: a label too long for the row is drawn smaller, down to 19 dp, before it is shortened: "Restore recommended settings for all games")
			const float label_w = row_w - (tx - x) - 24.0f;
			const float natural = p.measure(face::semibold, r.label, 24.0f);
			const float px = natural > label_w ? std::max(19.0f, 24.0f * label_w / natural) : 24.0f;
			p.text_mid(focused ? face::semibold : face::medium, p.fit(face::semibold, r.label, px, label_w), tx, bar.cy(), px,
				r.dim ? color(1, 1, 1, focused ? 0.62f : 0.48f) : focused || r.checked ? k_text_hi : color(1, 1, 1, 0.84f)); // (PS5SX3 game tiles: dim)
			p.pop_alpha();
		}

		p.pop_alpha();
	}

	// ---- the XMB's second-level pages (2026-10-17, AI-assisted; the design's Game Settings, Firmware Libraries, RPCN Account and Trophies
	// boards): over the background, dimmed (update_background), with the XMB gone, a header at the top left, the rows from k_page_top down
	// with the focused one lit by a bar that fades to the right between two thin lines, and the hints at the bottom left. Each page comes in
	// from `dx` dp to the right.

	void ui::draw_page_header(painter& p, int game, int icon, const std::string& title, const std::string& sub, float dx)
	{
		const rect tile{k_page_x + dx, 120.0f, 160.0f, 88.0f};
		p.shadow(tile, 8.0f, 18.0f, color(0, 0, 0, 0.35f), 0.0f, 6.0f);

		if (game >= 0 && m_games)
		{
			// The game's picture (its ICON0) over its gradient, as its tile in the Game column.
			const art_set& art = m_art.get(game);

			if (art.placeholder)
			{
				p.picture(art.placeholder, tile, 8.0f);
			}
			else
			{
				p.fill(tile, 8.0f, color(0.10f, 0.12f, 0.18f, 1.0f));
			}

			if (art.has_icon && art.icon)
			{
				p.picture(art.icon, tile, 8.0f, color(1, 1, 1, ease_out_cubic(art.icon_fade)));
			}
		}
		else
		{
			color centre, wave;
			theme_colors(centre, wave);
			p.gradient(tile, 8.0f, mix(centre, k_white, 0.16f), mix(centre, k_ink, 0.35f));
			draw_xmb_icon(p, icon, tile.cx(), tile.cy(), 46.0f, color(0.957f, 0.965f, 0.98f, 1.0f));
		}

		p.outline(tile, 8.0f, 1.0f, color(1, 1, 1, 0.14f));
		const float tx = tile.right() + 26.0f;
		const float tw = std::max(200.0f, m_width - tx - 140.0f);
		p.text_mid(face::display_bold, p.fit(face::display_bold, title, 30.0f, tw), tx, sub.empty() ? tile.cy() : tile.cy() - 17.0f, 30.0f, k_text_hi);

		if (!sub.empty())
		{
			p.text_mid(face::medium, p.fit(face::medium, sub, 20.0f, tw), tx, tile.cy() + 21.0f, 20.0f, color(1, 1, 1, 0.80f));
		}
	}

	void ui::draw_page_focus(painter& p, const rect& row)
	{
		p.hgradient(row, 0.0f, color(1, 1, 1, 0.22f), color(1, 1, 1, 0.04f));
		p.fill({row.x, row.y, row.w, 1.0f}, 0.0f, color(1, 1, 1, 0.35f));
		p.fill({row.x, row.bottom() - 1.0f, row.w, 1.0f}, 0.0f, color(1, 1, 1, 0.35f));
	}

	void ui::draw_page_shade(painter& p, float dx)
	{
		// Dark from the right edge (about 77 % from just before the column's text on, as the design's 78 %), fading out to the left over about
		// 250 dp from x 1200 (two soft rectangles, no hard line; the owner, 2026-10-17: the fade further left): the options column's and a
		// page's column of choices. Game Settings' rows end at x 1220, where it is under 2 %.
		const float W = m_width;
		p.shadow({W - k_side_w - 110.0f + dx, -300.0f, k_side_w + 510.0f, p.height() + 600.0f}, 0.0f, 140.0f, color(0.035f, 0.04f, 0.05f, 0.62f));
		p.shadow({W - k_side_w - 40.0f + dx, -300.0f, k_side_w + 440.0f, p.height() + 600.0f}, 0.0f, 110.0f, color(0.035f, 0.04f, 0.05f, 0.45f));
	}

	// ---- the Game folders page and its folder picker (PS5SX3 TB8, AI-assisted; the owner: "can we add the pick your path for games like we did
	// with ps5sx2?"): the page lists the folders games are looked for in (the program's list), each with where it comes from, and "Add a
	// folder…" at its end; the picker takes the page's place: the console's storage and its drives, then a folder's folders under "Use this
	// folder", as PS5SX2's picker does. Both are second-level pages of the XMB (the design's GameData board): over the dimmed background, the
	// header at the top left, the rows from k_page_top down, the focused row's details in the column at the right.

	void ui::set_game_folders(std::vector<game_folder> folders)
	{
		m_game_folders = std::move(folders);

		// A folder just added is focused once the program's list has it.
		if (!m_folders_focus.empty())
		{
			for (size_t i = 0; i < m_game_folders.size(); i++)
			{
				if (m_game_folders[i].path == m_folders_focus)
				{
					m_folders_row = static_cast<int>(i);
				}
			}

			m_folders_focus.clear();
		}

		m_folders_row = std::clamp(m_folders_row, 0, static_cast<int>(m_game_folders.size()));
		scroll_list(m_folders_scroll, m_folders_row, static_cast<int>(m_game_folders.size()) + 1, k_folder_rows);
	}

	// A list's scroll (in rows) that keeps `row` in a window of `window` rows, moving it as little as it can.
	void ui::scroll_list(spring& scroll, int row, int count, int window)
	{
		const int top = static_cast<int>(std::lround(scroll.target));
		int want = top;

		if (row < top)
		{
			want = row;
		}
		else if (row >= top + window)
		{
			want = row - window + 1;
		}

		scroll.target = static_cast<float>(std::clamp(want, 0, std::max(0, count - window)));
	}

	void ui::open_folders()
	{
		m_mode = mode::folders;
		m_folders_page.target = 1.0f;
		m_folders_row = 0;
		m_folders_scroll.set(0.0f);
		m_pick_swap = 1.0f;
		m_sounds.push_back(sound::open);
	}

	void ui::close_folders()
	{
		m_mode = mode::browse;
		m_folders_page.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	// Triangle on a folder the person added: off the list (nothing on the drive changes), and the program looks for games again. The usual places
	// and ps5.yml's folders are not the page's to take off: it says where they come from.
	void ui::remove_game_folder()
	{
		if (m_folders_row < 0 || m_folders_row >= static_cast<int>(m_game_folders.size()))
		{
			return;
		}

		const game_folder f = m_game_folders[static_cast<size_t>(m_folders_row)];

		if (f.from != game_folder::source::added)
		{
			show_toast(localize(f.from == game_folder::source::ps5_yml ? "Listed in ps5.yml (PS5: Game Folders): change it there." :
				"One of the launcher's usual places: it is looked in whenever it is there."), 4.0f);
			m_sounds.push_back(sound::back);
			return;
		}

		m_state.remove_folder(f.path);
		m_game_folders.erase(m_game_folders.begin() + m_folders_row); // (until the program's list comes)
		m_folders_row = std::min(m_folders_row, static_cast<int>(m_game_folders.size()));
		scroll_list(m_folders_scroll, m_folders_row, static_cast<int>(m_game_folders.size()) + 1, k_folder_rows);
		ui_action a;
		a.kind = ui_action::type::folders_changed;
		m_actions.push_back(a);
		show_toast(localize("Taken off the game folders. Nothing in it was deleted."), 3.5f);
		m_sounds.push_back(sound::select);
	}

	// PS5SX3 TB15: Square on a folder of the Game folders page: PS3 discs are copied there from now on (the program writes it for the PS5SX3
	// Helper, ui_action::disc_copy_folder). Only a folder of the list (so the scan finds every copy) that is there, on a drive that can hold
	// files of 4 GB.
	void ui::choose_disc_copy_folder()
	{
		if (m_folders_row < 0 || m_folders_row >= static_cast<int>(m_game_folders.size()))
		{
			return;
		}

		game_folder& f = m_game_folders[static_cast<size_t>(m_folders_row)];
		const char* refuse = f.disc_copies ? "PS3 discs are copied to this folder already." : !f.found ? "This folder is not there now. A USB drive that is not plugged in?" :
			!f.copies_why.empty() ? f.copies_why.c_str() : nullptr;

		if (refuse)
		{
			show_toast(localize(refuse), 5.0f);
			m_sounds.push_back(sound::denied);
			return;
		}

		for (game_folder& other : m_game_folders)
		{
			other.disc_copies = false; // (until the program's list comes)
		}

		f.disc_copies = true;
		ui_action a;
		a.kind = ui_action::type::disc_copy_folder;
		a.key = f.path;
		m_actions.push_back(a);
		show_toast(localize("PS3 discs are copied to this folder from now on. A copy that has begun goes on where it is."), 5.0f);
		m_sounds.push_back(sound::select);
	}

	void ui::open_picker()
	{
		m_mode = mode::picker;
		picker_list({}, {}, 1.0f);
		m_sounds.push_back(sound::open);
	}

	// The picker shows `dir` ("" for the places) with the focus on the row of `focus` when it has one; its list comes in from the right (`from` 1:
	// a folder was opened) or from the left (-1: back up).
	void ui::picker_list(const std::string& dir, const std::string& focus, float from)
	{
		const folder_listing listing = m_folder_provider ? m_folder_provider(dir) : folder_listing{};
		m_pick_dir = dir;
		m_pick_rows.clear();
		m_pick_unreadable = !dir.empty() && !listing.readable;

		if (dir.empty())
		{
			m_pick_places.clear();

			for (const storage_place& place : listing.places)
			{
				const char* name = place.what == storage_place::kind::usb ? "USB drive" : place.what == storage_place::kind::ext ? "Extended storage" : "Console storage";
				m_pick_rows.push_back({pick_row::kind::place, name, folder_with_slash(place.path), place.path});
				m_pick_places.push_back(folder_with_slash(place.path));
			}
		}
		else
		{
			m_pick_rows.push_back({pick_row::kind::use, "Use this folder", folder_with_slash(dir), listing.readable ? folder_count_text(listing.games, listing.games_more) : std::string()});

			for (const std::string& name : listing.folders)
			{
				m_pick_rows.push_back({pick_row::kind::folder, name, folder_with_slash(dir) + name + "/", {}});
			}
		}

		m_pick_row = 0;

		for (size_t i = 0; i < m_pick_rows.size(); i++)
		{
			if (!focus.empty() && m_pick_rows[i].path == focus)
			{
				m_pick_row = static_cast<int>(i);
			}
		}

		m_pick_scroll.set(0.0f);
		scroll_list(m_pick_scroll, m_pick_row, static_cast<int>(m_pick_rows.size()), k_pick_rows);
		m_pick_scroll.set(m_pick_scroll.target);
		m_pick_swap = 0.0f;
		m_pick_from = from;
	}

	// Circle in the picker: up a folder; a place's own folder goes back to the places, and the places back to the page.
	void ui::picker_back()
	{
		m_sounds.push_back(sound::back);

		if (m_pick_dir.empty())
		{
			m_mode = mode::folders;
			m_pick_swap = 0.0f;
			m_pick_from = -1.0f;
			return;
		}

		const std::string here = folder_with_slash(m_pick_dir);
		const bool place = std::find(m_pick_places.begin(), m_pick_places.end(), here) != m_pick_places.end();
		std::string up;

		if (!place)
		{
			up = here.substr(0, here.size() - 1);
			up = up.substr(0, up.find_last_of('/') + 1); // "/data/a/b/" -> "/data/a/"
		}

		picker_list(place || up.size() <= 1 ? std::string() : up, here, -1.0f);
	}

	// "Use this folder": onto the list (unless it is on it), back to the page with it focused, and the program looks for games in it.
	void ui::picker_use()
	{
		const std::string dir = folder_with_slash(m_pick_dir);
		const bool listed = std::any_of(m_game_folders.begin(), m_game_folders.end(), [&](const game_folder& f) { return f.path == dir; });

		if (listed || !m_state.add_folder(dir))
		{
			show_toast(localize("This folder is listed already"), 3.0f);
			m_sounds.push_back(sound::back);
			return;
		}

		m_game_folders.push_back({dir, game_folder::source::added, true}); // (until the program's list comes)
		m_folders_row = static_cast<int>(m_game_folders.size()) - 1;
		m_folders_focus = dir;
		scroll_list(m_folders_scroll, m_folders_row, static_cast<int>(m_game_folders.size()) + 1, k_folder_rows);
		ui_action a;
		a.kind = ui_action::type::folders_changed;
		m_actions.push_back(a);
		show_toast(localize("Added to the game folders. Looking for games…"), 3.5f);
		m_sounds.push_back(sound::select);
		m_mode = mode::folders;
		m_pick_swap = 0.0f;
		m_pick_from = -1.0f;
	}

	// A place's name in the menu's language ("USB drive 2" for /mnt/usb1), "Use this folder" too.
	std::string ui::place_label(const pick_row& r) const
	{
		std::string label = localize(r.label);
		const size_t n = r.path.size();

		if (r.k == pick_row::kind::place && n >= 6 && r.path.compare(n - 6, 4, "/usb") == 0 && r.path[n - 2] >= '0' && r.path[n - 2] <= '9')
		{
			label += " " + std::to_string(r.path[n - 2] - '0' + 1); // "/mnt/usb1/": USB drive 2
		}

		return label;
	}

	// A path in lines of at most `max_w`, broken after a '/' where it can be (a name longer than a line is broken where it must).
	std::vector<std::string> ui::wrap_path(painter& p, face f, const std::string& path, float px, float max_w, size_t max_lines) const
	{
		std::vector<std::string> lines;
		std::string line;
		size_t start = 0;

		while (start < path.size())
		{
			const size_t slash = path.find('/', start);
			const size_t end = slash == std::string::npos ? path.size() : slash + 1;
			const std::string part = path.substr(start, end - start);
			start = end;

			if (!line.empty() && p.measure(f, line + part, px) > max_w)
			{
				lines.push_back(line);
				line.clear();
			}

			line += part;

			while (p.measure(f, line, px) > max_w)
			{
				// One name wider than a line: as much of it as fits (wrap breaks a word between its characters).
				const std::vector<std::string> pieces = p.wrap(f, line, px, max_w, 2);

				if (pieces.size() < 2 || pieces[0].empty() || pieces[0].size() >= line.size())
				{
					break; // (drawn as it is)
				}

				lines.push_back(pieces[0]);
				line = line.substr(pieces[0].size());
			}
		}

		if (!line.empty())
		{
			lines.push_back(line);
		}

		if (lines.size() > max_lines)
		{
			lines.resize(max_lines);
			lines.back() = p.fit(f, lines.back() + "…", px, max_w);
		}

		return lines;
	}

	// "5 games" in the menu's language; "300+ games" when the count stopped (its number with a plus after it).
	std::string ui::folder_count_text(int games, bool more) const
	{
		std::string text = count_text(static_cast<size_t>(std::max(0, games)));

		if (more)
		{
			const std::string number = std::to_string(games);

			if (const size_t at = text.find(number); at != std::string::npos)
			{
				text.insert(at + number.size(), "+");
			}
		}

		return text;
	}

	void ui::draw_folders(painter& p, float open)
	{
		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		const bool picking = m_mode == mode::picker;
		p.push_alpha(smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));
		draw_page_header(p, -1, xi_folder, localize(picking ? "Add a folder" : "Game folders"),
			picking ? (m_pick_dir.empty() ? localize("Choose where to look") : m_pick_dir) : localize("Where the launcher looks for games"), dx);

		// The list (the folders, or the picker's), sliding in after a change between the two or of folder.
		const float swap = ease_out_cubic(m_pick_swap);
		const float sx = dx + (1.0f - swap) * 48.0f * m_pick_from;
		p.push_alpha(smoothstep(0.0f, 1.0f, m_pick_swap));

		if (picking)
		{
			draw_picker(p, sx);
		}
		else
		{
			const int count = static_cast<int>(m_game_folders.size()) + 1;
			const rect list{k_page_x + sx, k_page_top, k_page_list_w, k_folder_row_h * static_cast<float>(k_folder_rows)};
			const float scroll = m_folders_scroll.x;
			const color ink(0.957f, 0.965f, 0.98f, 1.0f);
			const auto games_in = [&](const std::string& folder)
			{
				size_t n = 0;

				for (size_t i = 0; m_games && i < m_games->size(); i++)
				{
					n += (*m_games)[i].path.compare(0, folder.size(), folder) == 0 ? 1 : 0;
				}

				return n;
			};

			p.push_clip({0.0f, list.y - 2.0f, m_width, list.h + 4.0f});

			for (int i = std::max(0, static_cast<int>(std::floor(scroll)) - 1); i < count && static_cast<float>(i) <= scroll + static_cast<float>(k_folder_rows) + 1.0f; i++)
			{
				const rect row{list.x, list.y + (static_cast<float>(i) - scroll) * k_folder_row_h, list.w, k_folder_row_h};
				const bool focused = i == m_folders_row && m_mode == mode::folders;
				const face f = focused ? face::display_bold : face::semibold;

				if (focused)
				{
					draw_page_focus(p, row);
				}

				if (i == count - 1)
				{
					// "Add a folder…": a plus in a ring, then the words.
					const float r = 15.0f;
					const float cx = row.x + 28.0f + r;
					p.arc(cx, row.cy(), r, 2.0f, 0.0f, 6.2831853f, ink.with_alpha(0.85f));
					p.fill({cx - 7.0f, row.cy() - 1.0f, 14.0f, 2.0f}, 1.0f, ink);
					p.fill({cx - 1.0f, row.cy() - 7.0f, 2.0f, 14.0f}, 1.0f, ink);
					p.text_mid(f, localize("Add a folder…"), cx + r + 18.0f, row.cy(), 24.0f, k_text_hi);
					continue;
				}

				// The folder, and under it where it comes from and how many of the games are in it.
				const game_folder& gf = m_game_folders[static_cast<size_t>(i)];
				std::string line = localize(gf.from == game_folder::source::added ? "Added by you" : gf.from == game_folder::source::ps5_yml ? "From ps5.yml" : "Usual place");
				color line_color = k_text_mid;

				if (!gf.found)
				{
					line += "  ·  " + localize("Not found");
					line_color = k_amber;
				}
				else
				{
					// (while the library is looked at again, after a change here, the games it had are not the count)
					line += "  ·  " + (m_scanning ? localize("Looking for games…") : count_text(games_in(gf.path)));
				}

				// TB15: where PS3 discs are copied
				if (gf.disc_copies)
				{
					line += "  ·  " + localize("Disc copies go here");
				}

				p.text_mid(f, p.fit(f, gf.path, 24.0f, list.w - 56.0f), row.x + 28.0f, row.cy() - 14.0f, 24.0f, k_text_hi);
				p.text_mid(face::medium, p.fit(face::medium, line, 19.0f, list.w - 56.0f), row.x + 28.0f, row.cy() + 18.0f, 19.0f, line_color);
			}

			p.pop_clip();

			if (count > k_folder_rows)
			{
				const rect track{list.right() + 18.0f, list.y + 4.0f, 4.0f, list.h - 8.0f};
				const float thumb_h = std::max(24.0f, track.h * static_cast<float>(k_folder_rows) / static_cast<float>(count));
				const float thumb_y = track.y + (track.h - thumb_h) * saturate(scroll / std::max(1.0f, static_cast<float>(count - k_folder_rows)));
				p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
				p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
			}
		}

		p.pop_alpha();

		// The column at the right: what the focused row is, and what Cross or Triangle do there.
		draw_page_shade(p, dx);
		const float cx = m_width - k_side_w + 48.0f + dx;
		const float cw = k_side_w - 48.0f - 56.0f;
		std::string head, path, body;
		color body_color = k_text_mid;

		if (picking)
		{
			if (m_pick_row >= 0 && m_pick_row < static_cast<int>(m_pick_rows.size()))
			{
				const pick_row& r = m_pick_rows[static_cast<size_t>(m_pick_row)];
				head = r.k == pick_row::kind::folder ? localize("Folder") : place_label(r);
				path = r.path;

				if (r.k == pick_row::kind::use)
				{
					body = localize("Games are looked for in this folder and in the folders in it, two levels down. The launcher then looks for games again.");
				}
			}
			else if (m_pick_dir.empty())
			{
				head = localize("Add a folder");
				body = localize("No storage found");
				body_color = k_amber;
			}

			if (m_pick_unreadable)
			{
				body = localize("This folder cannot be read.");
				body_color = k_amber;
			}
		}
		else if (m_folders_row >= 0 && m_folders_row < static_cast<int>(m_game_folders.size()))
		{
			const game_folder& gf = m_game_folders[static_cast<size_t>(m_folders_row)];
			head = localize("Folder");
			path = gf.path;
			body = localize(gf.from == game_folder::source::added ? "A folder you added. The triangle button takes it off the list; nothing in it is deleted." :
				gf.from == game_folder::source::ps5_yml ? "Listed in ps5.yml (PS5: Game Folders): change it there." :
				"One of the launcher's usual places: it is looked in whenever it is there.");

			if (!gf.found)
			{
				body = localize("This folder is not there now. A USB drive that is not plugged in?") + " " + body;
				body_color = k_amber;
			}

			// TB15: the disc copy folder, and the free space of its drive.
			if (gf.disc_copies)
			{
				body = localize("PS3 discs put in the drive are copied to this folder.") + " " + body;
			}
			else if (gf.found && gf.copies_why.empty())
			{
				body += " " + localize("The square button makes it the folder PS3 discs are copied to.");
			}
			else if (gf.found)
			{
				body += " " + localize(gf.copies_why);
			}

			if (gf.found && gf.free_bytes)
			{
				body += " " + localize("Free") + formats(language()).colon + size_text(gf.free_bytes) + ".";
			}
		}
		else
		{
			head = localize("Add a folder…");
			body = localize("Choose a folder on the console's storage or on a USB drive. The launcher then looks for disc images and game folders in it, and in the folders in it.");
		}

		float y = k_page_top;
		p.text_mid(face::medium, p.fit(face::medium, head, 20.0f, cw), cx, y + 29.0f, 20.0f, k_text_lo);
		y += 58.0f;

		if (!path.empty())
		{
			for (const std::string& line : wrap_path(p, face::semibold, path, 22.0f, cw, 4))
			{
				p.text_mid(face::semibold, line, cx, y + 15.0f, 22.0f, k_text_hi);
				y += 32.0f;
			}

			y += 14.0f;
		}

		for (const std::string& line : p.wrap(face::regular, body, 19.0f, cw, 10))
		{
			p.text_mid(face::regular, line, cx, y + 14.0f, 19.0f, body_color);
			y += 29.0f;
		}

		p.pop_alpha();
	}

	// The picker's list: the places (each with its path at the right), or "Use this folder" (with the games found there) and the folder's folders
	// (each with the mark of a folder to go into).
	void ui::draw_picker(painter& p, float sx)
	{
		const rect list{k_page_x + sx, k_page_top, k_page_list_w, k_pick_row_h * static_cast<float>(k_pick_rows)};
		const int count = static_cast<int>(m_pick_rows.size());
		const float scroll = m_pick_scroll.x;

		if (count == 0)
		{
			p.text_mid(face::medium, localize("No storage found"), list.x + 28.0f, list.y + 31.0f, 22.0f, k_text_lo);
			return;
		}

		p.push_clip({0.0f, list.y - 2.0f, m_width, list.h + 4.0f});

		for (int i = std::max(0, static_cast<int>(std::floor(scroll)) - 1); i < count && static_cast<float>(i) <= scroll + static_cast<float>(k_pick_rows) + 1.0f; i++)
		{
			const pick_row& r = m_pick_rows[static_cast<size_t>(i)];
			const rect row{list.x, list.y + (static_cast<float>(i) - scroll) * k_pick_row_h, list.w, k_pick_row_h};
			const bool focused = i == m_pick_row && m_mode == mode::picker;
			const face f = focused ? face::display_bold : face::semibold;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			const float vx = row.right() - 28.0f;
			float right = vx;

			if (r.k != pick_row::kind::use)
			{
				// A place or a folder: the mark of something to go into.
				p.text_mid(face::semibold, k_right, vx, row.cy() - 1.0f, 28.0f, focused ? k_text_hi : k_text_lo, align::right);
				right -= 26.0f;
			}

			if (!r.value.empty())
			{
				const std::string value = p.fit(face::medium, r.value, 21.0f, 360.0f);
				p.text_mid(face::medium, value, right, row.cy(), 21.0f, color(1, 1, 1, 0.85f), align::right);
				right -= p.measure(face::medium, value, 21.0f) + 24.0f;
			}

			// A place's name and "Use this folder" are the menu's words; a folder's name is its own.
			const std::string label = r.k == pick_row::kind::folder ? r.label : place_label(r);
			p.text_mid(f, p.fit(f, label, 24.0f, std::max(60.0f, right - (row.x + 28.0f))), row.x + 28.0f, row.cy(), 24.0f, k_text_hi);
		}

		p.pop_clip();

		if (count > k_pick_rows)
		{
			const rect track{list.right() + 18.0f, list.y + 4.0f, 4.0f, list.h - 8.0f};
			const float thumb_h = std::max(24.0f, track.h * static_cast<float>(k_pick_rows) / static_cast<float>(count));
			const float thumb_y = track.y + (track.h - thumb_h) * saturate(scroll / std::max(1.0f, static_cast<float>(count - k_pick_rows)));
			p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
		}
	}

	// ---- a game's Patches page (PS5SX3 TB8, AI-assisted; the design's "Game: Triangle > Patches" board, in the home menu's Game Patches page's
	// words where the two meet): the game's patches as it will boot, a checkbox each with its note; a change is written at once (patch_config.yml)
	// and applies at the game's next start, which the shelf always starts fresh.

	void ui::open_patches()
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		m_mode = mode::patches;
		m_patch_game = g->key;
		m_patches = patch_page{};
		m_patch_row = 0;
		m_patch_error.clear();
		m_patch_scroll.set(0.0f);
		m_patch_wait = 2; // ("Reading…" is drawn before the patch files are read: the first time they take a moment)
		m_patch_sheet.target = 1.0f;
		m_sounds.push_back(sound::open);
	}

	void ui::close_patches()
	{
		m_mode = mode::browse;
		m_patch_wait = 0;
		m_patch_sheet.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	void ui::load_patches()
	{
		const game_entry* g = current();
		m_patches = g && m_patch_provider && g->key == m_patch_game ? m_patch_provider(*g) : patch_page{};
		m_patch_row = std::clamp(m_patch_row, 0, std::max(0, static_cast<int>(m_patches.rows.size()) - 1));
	}

	// Cross: the focused patch on or off, written at once. A patch of a group turned on turns the others of its group off: the engine applies
	// one patch of a group, and RPCS3's own patch manager unchecks the others the same way.
	void ui::toggle_patch()
	{
		const game_entry* g = current();

		if (!g || m_patch_row < 0 || m_patch_row >= static_cast<int>(m_patches.rows.size()))
		{
			return;
		}

		patch_row& r = m_patches.rows[static_cast<size_t>(m_patch_row)];
		std::string error;

		if (m_patch_switcher && m_patch_switcher(*g, m_patch_row, !r.on, error))
		{
			r.on = !r.on;
			m_patch_error.clear();

			for (size_t i = 0; r.on && !r.group.empty() && i < m_patches.rows.size(); i++)
			{
				patch_row& other = m_patches.rows[i];

				if (static_cast<int>(i) == m_patch_row || !other.on || other.group != r.group)
				{
					continue;
				}

				if (m_patch_switcher(*g, static_cast<int>(i), false, error))
				{
					other.on = false;
				}
				else
				{
					m_patch_error = error.empty() ? "patch_config.yml" : error;
				}
			}

			m_sounds.push_back(sound::tick);
			return;
		}

		m_patch_error = error.empty() ? "patch_config.yml" : error;
		m_sounds.push_back(sound::back);
	}

	// Square: the game's patches back to the recommended set (the person's switches for them go), and the list again.
	void ui::reset_patches()
	{
		const game_entry* g = current();

		if (!g || m_patches.rows.empty())
		{
			return;
		}

		std::string error;

		if (m_patch_switcher && m_patch_switcher(*g, -1, false, error))
		{
			m_patch_error.clear();
			load_patches();
			show_toast(localize("Back to the recommended patches"), 2.5f);
			m_sounds.push_back(sound::select);
			return;
		}

		m_patch_error = error.empty() ? "patch_config.yml" : error;
		m_sounds.push_back(sound::back);
	}

	void ui::draw_patches(painter& p, float open)
	{
		const game_entry* g = current();

		if (!g || g->key != m_patch_game)
		{
			return;
		}

		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		const float x0 = k_page_x + dx;
		p.push_alpha(smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));

		// The header: the game's picture, "Patches", and the game, its serial and the version the patches are for (as installed: an update's).
		std::string sub = g->title;
		std::string version = m_patches.version.empty() ? g->version : m_patches.version;

		while (version.size() > 1 && version[0] == '0' && version[1] >= '0' && version[1] <= '9')
		{
			version.erase(0, 1); // "01.08" is shown as "1.08", as the shelf shows versions
		}

		if (!g->title_id.empty())
		{
			sub += "  ·  " + g->title_id;
		}

		if (!version.empty())
		{
			sub += "  ·  v" + version;
		}

		draw_page_header(p, selected_game(), xi_patches, localize("Patches"), sub, dx);

		// Under it: what a patch does and when a change applies, or why a change was not written (amber).
		const std::string& problem = !m_patch_error.empty() ? m_patch_error : m_patches.error;

		if (!problem.empty())
		{
			p.text_mid(face::regular, p.fit(face::regular, localize("Not changed") + formats(language()).colon + problem, 20.0f, 1180.0f), x0, 250.0f, 20.0f, k_amber);
		}
		else
		{
			p.text_mid(face::regular, p.fit(face::regular, localize("A patch changes the game as it loads: a change applies the next time the game starts."), 20.0f, 1180.0f),
				x0, 250.0f, 20.0f, color(1, 1, 1, 0.80f));
		}

		if (m_patch_wait > 0)
		{
			p.text_mid(face::semibold, localize("Reading RPCS3's patch list…"), x0 + 28.0f, k_patch_top + 41.0f, 25.0f, k_text_hi);
			p.pop_alpha();
			return;
		}

		if (m_patches.rows.empty())
		{
			p.text_mid(face::semibold, localize("No RPCS3 patch for this game and version"), x0 + 28.0f, k_patch_top + 30.0f, 25.0f, k_text_hi);
			const std::string files = localize("From patch.yml, the title's own patch database and the game's own patch file") +
				(g->title_id.empty() ? std::string() : " (" + g->title_id + "_patch.yml)");
			p.text_mid(face::regular, p.fit(face::regular, files, 18.0f, 1180.0f), x0 + 28.0f, k_patch_top + 66.0f, 18.0f, color(1, 1, 1, 0.80f));
			p.pop_alpha();
			return;
		}

		const int count = static_cast<int>(m_patches.rows.size());
		const rect list{x0, k_patch_top, 1180.0f, k_patch_row_h * static_cast<float>(k_patch_rows)};
		const float scroll = m_patch_scroll.x;
		const color ink(0.957f, 0.965f, 0.98f, 1.0f);
		const std::string colon = formats(language()).colon;
		p.push_clip({0.0f, list.y - 2.0f, m_width, list.h + 4.0f});

		for (int i = std::max(0, static_cast<int>(std::floor(scroll)) - 1); i < count && static_cast<float>(i) <= scroll + static_cast<float>(k_patch_rows) + 1.0f; i++)
		{
			const patch_row& r = m_patches.rows[static_cast<size_t>(i)];
			const rect row{list.x, list.y + (static_cast<float>(i) - scroll) * k_patch_row_h, list.w, k_patch_row_h};
			const bool focused = i == m_patch_row && m_mode == mode::patches;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			// The checkbox (30 x 30, corners 6, a 2 dp edge) and, when the patch is on, its check: dots along the mark's two strokes (the painter
			// draws no slanted line).
			const rect box{row.x + 28.0f, row.cy() - 15.0f, 30.0f, 30.0f};
			p.outline(box, 6.0f, 2.0f, ink.with_alpha(0.85f));

			if (r.on)
			{
				draw_check(p, box, ink);
			}

			// The name (25 semibold) and under it the note (18, 80 %): recommended or not (PS5SX3 TB9: or needed for the game to run, which its
			// Recommended settings switch does not turn off), then the patch's author, notes and group.
			std::vector<std::string> parts;

			if (r.required)
			{
				parts.push_back(localize(r.on ? "Needed for this game to run" : "Needed for this game to run: turned off, it may hang"));
			}
			else if (r.recommended)
			{
				parts.push_back(localize(r.on ? "Recommended for this game" : "Recommended for this game: turned off, it may not run right"));
			}

			for (const std::string* part : {&r.author, &r.notes})
			{
				if (!part->empty())
				{
					parts.push_back(*part);
				}
			}

			if (!r.group.empty())
			{
				parts.push_back(localize("One of the group") + colon + r.group);
			}

			std::string note;

			for (const std::string& part : parts)
			{
				note += (note.empty() ? "" : "  ·  ") + part;
			}

			const float tx = box.right() + 26.0f;
			const float tw = row.right() - 28.0f - tx;
			p.text_mid(focused ? face::display_bold : face::semibold, p.fit(face::semibold, r.name, 25.0f, tw), tx, note.empty() ? row.cy() : row.cy() - 13.0f, 25.0f, k_text_hi);

			if (!note.empty())
			{
				p.text_mid(face::regular, p.fit(face::regular, note, 18.0f, tw), tx, row.cy() + 18.0f, 18.0f, (r.recommended || r.required) && !r.on ? k_amber : color(1, 1, 1, 0.80f));
			}
		}

		p.pop_clip();

		if (count > k_patch_rows)
		{
			const rect track{list.right() + 18.0f, list.y + 4.0f, 4.0f, list.h - 8.0f};
			const float thumb_h = std::max(24.0f, track.h * static_cast<float>(k_patch_rows) / static_cast<float>(count));
			const float thumb_y = track.y + (track.h - thumb_h) * saturate(scroll / std::max(1.0f, static_cast<float>(count - k_patch_rows)));
			p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
		}

		p.pop_alpha();
	}

	// ---- the Button Mapping page (PS5SX3 TB21, AI-assisted; the owner: "can we also add button mapping in the xmb? that works for all games or
	// per game?"; shelf_padmap.h says what a map is and how a game gets it). Every game's page (Settings > Button Mapping): a
	// row for each PS3 button (the DualSense button that presses it) and one for the sticks. A game's page (its Triangle column) has a first row
	// more, this game's mapping: the same as every game's, or its own (which starts as every game's; changing a button makes it its own). Each
	// change is kept at once (launcher.txt); the launcher writes the input configurations RPCS3 reads before the next game starts.

	int ui::padmap_rows() const
	{
		return static_cast<int>(padmap::ps3_buttons().size()) + 1 + (m_pm_for_game ? 1 : 0);
	}

	padmap::map ui::padmap_effective() const
	{
		const padmap::map every = padmap::from_text(m_state.setting(padmap::k_setting, ""));
		return !m_pm_for_game ? m_pm_map : m_pm_own ? padmap::over(every, m_pm_map) : every;
	}

	void ui::open_padmap(bool for_game)
	{
		m_pm_for_game = false;
		m_pm_game.clear();
		m_pm_own = false;
		m_pm_map.clear();

		if (for_game)
		{
			const game_entry* g = current();

			if (!g)
			{
				return;
			}

			m_pm_for_game = true;
			m_pm_game = g->key;

			if (const game_state* st = m_state.find(g->key))
			{
				if (const auto it = st->options.find(padmap::k_setting); it != st->options.end() && !it->second.empty())
				{
					m_pm_own = true;
					m_pm_map = padmap::from_text(it->second, true);
				}
			}
		}
		else
		{
			m_pm_map = padmap::from_text(m_state.setting(padmap::k_setting, ""));
		}

		m_mode = mode::padmap;
		m_pm_row = 0;
		m_pm_scroll.set(0.0f);
		m_pm_sheet.target = 1.0f;
		m_sounds.push_back(sound::open);
	}

	void ui::close_padmap()
	{
		m_mode = mode::browse;
		m_pm_sheet.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	void ui::padmap_store()
	{
		if (!m_pm_for_game)
		{
			m_state.set_setting(padmap::k_setting, padmap::to_text(m_pm_map));
			m_state.touch();
			return;
		}

		game_state& st = m_state.game(m_pm_game);

		if (m_pm_own)
		{
			// (never an empty value: that would read as every game's)
			if (m_pm_map.empty())
			{
				const bool swapped = padmap::sticks_swapped(padmap::from_text(m_state.setting(padmap::k_setting, "")));
				padmap::set(m_pm_map, padmap::k_sticks, swapped ? "Swapped" : "Normal", true);
			}

			st.options[padmap::k_setting] = padmap::to_text(m_pm_map);
		}
		else
		{
			st.options.erase(padmap::k_setting);
		}

		m_state.touch();
	}

	// Cross and Right (dir 1), Left (-1) on the focused row.
	void ui::padmap_change(int dir)
	{
		int row = m_pm_row;

		if (m_pm_for_game)
		{
			if (row == 0)
			{
				m_pm_own = !m_pm_own;
				m_pm_map = m_pm_own ? padmap::from_text(m_state.setting(padmap::k_setting, "")) : padmap::map{};
				padmap_store();
				m_sounds.push_back(sound::tick);
				return;
			}

			row--;

			if (!m_pm_own)
			{
				m_pm_own = true;
				m_pm_map = padmap::from_text(m_state.setting(padmap::k_setting, ""));
			}
		}

		const std::vector<padmap::ps3_button>& buttons = padmap::ps3_buttons();
		const padmap::map now = padmap_effective();

		if (row < static_cast<int>(buttons.size()))
		{
			const std::vector<const char*>& list = padmap::physical_buttons();
			const std::string current_one = padmap::physical_of(now, buttons[static_cast<size_t>(row)].key);
			int at = 0;

			for (size_t i = 0; i < list.size(); i++)
			{
				if (current_one == list[i])
				{
					at = static_cast<int>(i);
				}
			}

			const int n = static_cast<int>(list.size());
			padmap::set(m_pm_map, buttons[static_cast<size_t>(row)].key, list[static_cast<size_t>(((at + dir) % n + n) % n)], m_pm_for_game);
		}
		else
		{
			padmap::set(m_pm_map, padmap::k_sticks, padmap::sticks_swapped(now) ? "Normal" : "Swapped", m_pm_for_game);
		}

		padmap_store();
		m_sounds.push_back(sound::tick);
	}

	// Square: the focused row back to its default (a game's first row: back to every game's).
	void ui::padmap_default_row()
	{
		int row = m_pm_row;

		if (m_pm_for_game)
		{
			if (row == 0 || !m_pm_own)
			{
				if (m_pm_own)
				{
					padmap_reset();
				}

				return;
			}

			row--;
		}

		const std::vector<padmap::ps3_button>& buttons = padmap::ps3_buttons();

		if (row < static_cast<int>(buttons.size()))
		{
			padmap::set(m_pm_map, buttons[static_cast<size_t>(row)].key, buttons[static_cast<size_t>(row)].standard, m_pm_for_game);
		}
		else
		{
			padmap::set(m_pm_map, padmap::k_sticks, "Normal", m_pm_for_game);
		}

		padmap_store();
		m_sounds.push_back(sound::tick);
	}

	// Triangle: every button back to its default (a game's page: the game back to every game's mapping).
	void ui::padmap_reset()
	{
		m_pm_map.clear();
		m_pm_own = false;
		padmap_store();
		m_sounds.push_back(sound::select);
	}

	void ui::draw_padmap(painter& p, float open)
	{
		const game_entry* g = current();

		if (m_pm_for_game && (!g || g->key != m_pm_game))
		{
			return;
		}

		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		const float x0 = k_page_x + dx;
		p.push_alpha(smoothstep(0.0f, 1.0f, saturate(open * 1.4f)));

		if (m_pm_for_game)
		{
			draw_page_header(p, selected_game(), xi_input, localize("Button Mapping"), g->title + "  ·  " + g->title_id, dx);
		}
		else
		{
			draw_page_header(p, -1, xi_input, localize("Button Mapping"), localize("Every game"), dx);
		}

		// (the page's whole width: the line is longer in French, German, Greek and Russian than the list is wide)
		p.text_mid(face::regular, p.fit(face::regular, localize("A change applies the next time a game starts. The XMB and the PS button (L1 + R1 + touch pad) are not changed."),
			20.0f, 1560.0f), x0, 250.0f, 20.0f, color(1, 1, 1, 0.80f));

		// The buttons' names as the console prints them: START, SELECT, OPTIONS and L1 to R3 as they are, the others in the menu's language.
		const auto name = [&](const std::string& n) -> std::string
		{
			if (n == "Start" || n == "Select" || n == "Options")
			{
				std::string up = n;
				std::transform(up.begin(), up.end(), up.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
				return up;
			}

			return n.size() == 2 && (n[0] == 'L' || n[0] == 'R') ? n : localize(n);
		};

		const padmap::map now = padmap_effective();
		const std::vector<padmap::ps3_button>& buttons = padmap::ps3_buttons();
		const int count = padmap_rows();
		const rect list{x0, k_patch_top, 1180.0f, k_pm_row_h * static_cast<float>(k_pm_rows)};
		const float scroll = m_pm_scroll.x;
		const bool following = m_pm_for_game && !m_pm_own;
		p.push_clip({0.0f, list.y - 2.0f, m_width, list.h + 4.0f});

		for (int i = std::max(0, static_cast<int>(std::floor(scroll)) - 1); i < count && static_cast<float>(i) <= scroll + static_cast<float>(k_pm_rows) + 1.0f; i++)
		{
			const rect row{list.x, list.y + (static_cast<float>(i) - scroll) * k_pm_row_h, list.w, k_pm_row_h};
			const bool focused = i == m_pm_row && m_mode == mode::padmap;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			std::string label, value;
			bool changed = false;
			const int b = i - (m_pm_for_game ? 1 : 0);

			if (m_pm_for_game && i == 0)
			{
				label = localize("This game's mapping");
				value = localize(m_pm_own ? "Its own" : "Same as every game");
				changed = m_pm_own;
			}
			else if (b < static_cast<int>(buttons.size()))
			{
				const padmap::ps3_button& pb = buttons[static_cast<size_t>(b)];
				const std::string physical = padmap::physical_of(now, pb.key);
				label = name(pb.key);
				value = name(physical);
				changed = physical != pb.standard;
			}
			else
			{
				label = localize("Sticks");
				changed = padmap::sticks_swapped(now);
				value = localize(changed ? "Swapped" : "Normal");
			}

			const bool dim = following && i > 0;
			p.text_mid(focused ? face::display_bold : face::semibold, p.fit(face::semibold, label, 25.0f, 560.0f), row.x + 28.0f, row.cy(), 25.0f,
				dim ? k_text_lo : k_text_hi);
			p.text_mid(face::semibold, p.fit(face::semibold, value, 25.0f, 520.0f), row.right() - 28.0f, row.cy(), 25.0f,
				dim ? k_text_lo : changed ? k_amber : k_text_hi, align::right);
		}

		p.pop_clip();

		if (count > k_pm_rows)
		{
			const rect track{list.right() + 18.0f, list.y + 4.0f, 4.0f, list.h - 8.0f};
			const float thumb_h = std::max(24.0f, track.h * static_cast<float>(k_pm_rows) / static_cast<float>(count));
			const float thumb_y = track.y + (track.h - thumb_h) * saturate(scroll / std::max(1.0f, static_cast<float>(count - k_pm_rows)));
			p.fill(track, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({track.x, thumb_y, track.w, thumb_h}, 2.0f, color(1, 1, 1, 0.45f));
		}

		p.pop_alpha();
	}

	// ---- a game's Delete Game page (PS5SX3 TB9, AI-assisted; the owner: "i want an option to uninstall games, from the xmb"): what deleting the
	// game takes, as the program worked it out (shelf_uninstall.h): a row for each part that goes (the game, its updates, its game data, its
	// caches) with where it is and its size, the save data as a box to tick (not ticked: it stays), "Delete Game", and under them what stays. The
	// right column says what the focused row is, with every path. Cross on "Delete Game" asks once more ("This cannot be undone"); then the
	// program deletes it on a thread of its own while a card says how far it is. A second-level page of the XMB as the Patches page is.

	void ui::open_uninstall()
	{
		const game_entry* g = current();

		if (!g)
		{
			return;
		}

		m_mode = mode::uninstall;
		m_un_key = g->key;
		m_un_title = g->title;
		m_un_id = g->title_id;
		m_un_step = un_step::planning;
		m_un_plan = uninstall_plan{};
		m_un_row = 0;
		m_un_saves = false;
		m_un_entries = 0;
		m_un_bytes = 0;
		m_un_error.clear();
		m_un_error_path.clear();
		m_un_sheet.target = 1.0f;
		m_un_dialog.set(0.0f);
		m_un_bar.set(0.0f);

		ui_action a;
		a.kind = ui_action::type::uninstall_plan;
		a.game = selected_game();
		a.key = g->key;
		m_actions.push_back(a);
		m_sounds.push_back(sound::open);
	}

	void ui::close_uninstall()
	{
		m_mode = mode::browse;
		m_un_sheet.target = 0.0f;
		m_un_dialog.target = 0.0f;
		m_sounds.push_back(sound::back);
	}

	void ui::set_uninstall_plan(const uninstall_plan& plan)
	{
		if (m_mode != mode::uninstall || m_un_step != un_step::planning || plan.key != m_un_key)
		{
			return; // (the plan of a page that closed meanwhile)
		}

		m_un_plan = plan;
		m_un_step = un_step::ready;

		// The focus starts on "Delete Game", with the save data's box just above it; on the first row when the game cannot be deleted.
		const std::vector<un_row> rows = un_rows();
		m_un_row = !rows.empty() && rows.back().k == un_row::kind::action ? static_cast<int>(rows.size()) - 1 : 0;
	}

	void ui::set_uninstall_progress(uint64_t entries, uint64_t bytes)
	{
		// The bar goes by the bytes freed, as the line under it says (by the files and folders gone when the plan holds no bytes: links, empty
		// folders); freeing a file's space is what takes the time on the console's drives.
		m_un_entries = entries;
		m_un_bytes = bytes;
		const uint64_t total_bytes = m_un_plan.bytes(m_un_saves);
		const uint64_t total = total_bytes ? total_bytes : m_un_plan.entries(m_un_saves);
		const uint64_t done = total_bytes ? bytes : entries;
		m_un_bar.target = total ? clampf(static_cast<float>(static_cast<double>(done) / static_cast<double>(total)), 0.0f, 1.0f) : 0.0f;
	}

	void ui::uninstall_finished(const uninstall_result& result)
	{
		if (!result.done)
		{
			m_un_step = un_step::failed;
			m_un_error = result.error.empty() ? std::string(uninstall_reason::failed) : result.error;
			m_un_error_path = result.error_path;
			m_un_entries = result.files + result.folders; // (what went before it stopped: the card says whether anything did)
			m_un_dialog.target = 1.0f;
			m_sounds.push_back(sound::denied);
			return;
		}

		// Everything went: the page closes, and the next game of the column (the one before it, for the last) takes the focus once the program
		// gives the games again (set_games goes to the selected game).
		if (m_mode == mode::uninstall)
		{
			const int deleted = un_game();
			int row = -1;

			for (size_t i = 0; i < m_items.size(); i++)
			{
				if (m_items[i].kind == xmb_kind::game && m_items[i].index == deleted)
				{
					row = static_cast<int>(i);
				}
			}

			for (const int next : {row + 1, row - 1})
			{
				if (row >= 0 && next >= 0 && next < static_cast<int>(m_items.size()) && m_items[static_cast<size_t>(next)].kind == xmb_kind::game && m_games)
				{
					m_state.set_selected((*m_games)[static_cast<size_t>(m_items[static_cast<size_t>(next)].index)].key);
					break;
				}
			}

			m_mode = mode::browse;
			m_un_sheet.target = 0.0f;
			m_un_dialog.target = 0.0f;
		}

		m_un_bar.target = 1.0f;
		show_toast(format_text(formats(language()).uninstall_done, m_un_title.c_str(), size_text(result.bytes).c_str()), 5.0f);
		m_sounds.push_back(sound::select);
	}

	int ui::un_game() const
	{
		for (size_t i = 0; m_games && i < m_games->size(); i++)
		{
			if ((*m_games)[i].key == m_un_key)
			{
				return static_cast<int>(i);
			}
		}

		return -1;
	}

	std::vector<ui::un_row> ui::un_rows() const
	{
		std::vector<un_row> rows;

		if (m_un_step == un_step::planning)
		{
			return rows;
		}

		for (const uninstall_part part : {uninstall_part::game, uninstall_part::updates, uninstall_part::game_data, uninstall_part::caches})
		{
			if (m_un_plan.count(part))
			{
				rows.push_back({un_row::kind::part, part});
			}
		}

		if (m_un_plan.count(uninstall_part::saves))
		{
			rows.push_back({un_row::kind::saves, uninstall_part::saves});
		}

		if (m_un_plan.refused.empty())
		{
			rows.push_back({un_row::kind::action, uninstall_part::game});
		}

		return rows;
	}

	std::string ui::un_row_label(const un_row& r) const
	{
		if (r.k == un_row::kind::action)
		{
			return localize("Delete Game");
		}

		switch (r.part)
		{
		case uninstall_part::game: return localize(!m_un_plan.own_copy ? "Installed game" : m_un_plan.kind == "Disc image" ? "Disc image" : "Game folder");
		case uninstall_part::updates: return localize("Updates and installed data");
		case uninstall_part::game_data: return localize("Game data");
		case uninstall_part::caches: return localize("Caches");
		case uninstall_part::saves: return localize("Also delete the save data");
		}

		return {};
	}

	std::string ui::un_storage_text() const
	{
		switch (m_un_plan.storage)
		{
		case uninstall_storage::usb: return localize("Your own copy of the game: it is deleted from the USB drive, and cannot be brought back.");
		case uninstall_storage::ext: return localize("Your own copy of the game: it is deleted from the extended storage, and cannot be brought back.");
		case uninstall_storage::console: break;
		}

		return localize("Your own copy of the game: it is deleted from the console's storage, and cannot be brought back.");
	}

	std::string ui::un_body(const un_row& r) const
	{
		if (r.k == un_row::kind::action)
		{
			return localize("Deletes everything listed here. It cannot be undone.");
		}

		switch (r.part)
		{
		case uninstall_part::game:
			return m_un_plan.own_copy ? un_storage_text() : localize("The game as it was installed from its package, with its updates and add-ons.");
		case uninstall_part::updates: return localize("The game's updates, and what the disc installed on the console's storage.");
		case uninstall_part::game_data: return localize("Data the game installed on the console's storage, at its first start for one.");
		case uninstall_part::caches:
			return localize("What RPCS3 made for this game: its compiled code and shaders, and the game's system cache. They are made again the next time the game starts.");
		case uninstall_part::saves: return localize("Your save data of this game. It stays unless this is ticked.");
		}

		return {};
	}

	std::string ui::un_kept_text() const
	{
		std::string text = localize(m_un_saves ? "Kept: trophies, licences, the game's own settings and its patch choices." :
			"Kept: your save data, trophies, licences, the game's own settings and its patch choices.");

		if (m_un_plan.shared)
		{
			text += " " + localize("Another copy of this game is in the library: its updates, game data, caches and save data stay for it.");
		}

		return text;
	}

	// "12.3 GB" in the menu's language ("12,3 Go"): the steps of format_size (shelf_library.cpp), at least "1 KB" for a few bytes.
	std::string ui::size_text(uint64_t bytes) const
	{
		const lang_formats& f = formats(language());
		const double gib = static_cast<double>(bytes) / static_cast<double>(1ull << 30);
		const double mib = static_cast<double>(bytes) / static_cast<double>(1ull << 20);
		char number[32];
		const char* unit = f.size_kb;

		if (bytes >= (1ull << 30) * 10)
		{
			std::snprintf(number, sizeof(number), "%.0f", gib);
			unit = f.size_gb;
		}
		else if (bytes >= (1ull << 30))
		{
			std::snprintf(number, sizeof(number), "%.1f", gib);
			unit = f.size_gb;
		}
		else if (bytes >= (1ull << 20))
		{
			std::snprintf(number, sizeof(number), "%.0f", mib);
			unit = f.size_mb;
		}
		else
		{
			std::snprintf(number, sizeof(number), "%llu", static_cast<unsigned long long>(bytes ? std::max<uint64_t>(1, (bytes + 512) / 1024) : 0));
		}

		std::string n = number;

		if (const size_t dot = n.find('.'); dot != std::string::npos)
		{
			n.replace(dot, 1, f.decimal_point);
		}

		return format_text(unit, n.c_str());
	}

	void ui::draw_uninstall(painter& p, float open)
	{
		const float dx = (1.0f - ease_out_cubic(saturate(open))) * 40.0f;
		const float x0 = k_page_x + dx;
		const float page_a = smoothstep(0.0f, 1.0f, saturate(open * 1.4f));
		const lang_formats& f = formats(language());
		const color ink(0.957f, 0.965f, 0.98f, 1.0f);
		p.push_alpha(page_a);

		// The header: the game's picture, "Delete Game", the game and its ID.
		std::string sub = m_un_title;

		if (!m_un_id.empty())
		{
			sub += "  ·  " + m_un_id;
		}

		draw_page_header(p, un_game(), xi_game, localize("Delete Game"), sub, dx);

		// Under it: how much deleting it frees, why it cannot be deleted (amber), or that it is being worked out (with a spinner where the rows come).
		if (m_un_step == un_step::planning)
		{
			p.text_mid(face::regular, localize("Working out what is deleted…"), x0, 250.0f, 20.0f, color(1, 1, 1, 0.80f));
			const float sx = x0 + 28.0f + 15.0f, sy = k_un_top + 42.0f;
			p.arc(sx, sy, 15.0f, 3.0f, 0.0f, 6.2831853f, color(1, 1, 1, 0.14f));
			p.arc(sx, sy, 15.0f, 3.0f, m_time * 4.6f, 1.5707963f, color(1, 1, 1, 0.9f));
			p.pop_alpha();
			return;
		}

		if (!m_un_plan.refused.empty())
		{
			p.text_mid(face::regular, p.fit(face::regular, localize(m_un_plan.refused), 20.0f, 1180.0f), x0, 250.0f, 20.0f, k_amber);
		}
		else
		{
			p.text_mid(face::regular, p.fit(face::regular, format_text(f.uninstall_frees, size_text(m_un_plan.bytes(m_un_saves)).c_str()), 20.0f, 1180.0f), x0, 250.0f,
				20.0f, color(1, 1, 1, 0.80f));
		}

		// The rows: the parts that go (a ring with a minus), the save data's box, "Delete Game" (a white disc with a minus). Each with where it is
		// (the first path, and how many more) and its size at the right.
		const std::vector<un_row> rows = un_rows();
		const int count = static_cast<int>(rows.size());
		const rect list{x0, k_un_top, k_page_list_w, k_un_row_h * static_cast<float>(k_un_rows)};
		const auto paths_of = [&](uninstall_part part, uint64_t& bytes)
		{
			std::vector<std::string> paths;
			bytes = 0;

			for (const uninstall_path& up : m_un_plan.paths)
			{
				if (up.part == part)
				{
					paths.push_back(up.path);
					bytes += up.bytes;
				}
			}

			return paths;
		};

		for (int i = 0; i < count && i < k_un_rows; i++)
		{
			const un_row& r = rows[static_cast<size_t>(i)];
			const rect row{list.x, list.y + static_cast<float>(i) * k_un_row_h, list.w, k_un_row_h};
			const bool focused = i == m_un_row;
			const face lf = focused ? face::display_bold : face::semibold;
			const float mx = row.x + 28.0f + 15.0f;

			if (focused)
			{
				draw_page_focus(p, row);
			}

			if (r.k == un_row::kind::saves)
			{
				const rect box{row.x + 28.0f, row.cy() - 15.0f, 30.0f, 30.0f};
				p.outline(box, 6.0f, 2.0f, ink.with_alpha(0.85f));

				if (m_un_saves)
				{
					draw_check(p, box, ink);
				}
			}
			else if (r.k == un_row::kind::action)
			{
				p.fill({mx - 15.0f, row.cy() - 15.0f, 30.0f, 30.0f}, 15.0f, ink.with_alpha(0.94f));
				p.fill({mx - 7.0f, row.cy() - 1.0f, 14.0f, 2.0f}, 1.0f, k_ink);
			}
			else
			{
				p.arc(mx, row.cy(), 15.0f, 2.0f, 0.0f, 6.2831853f, ink.with_alpha(0.85f));
				p.fill({mx - 7.0f, row.cy() - 1.0f, 14.0f, 2.0f}, 1.0f, ink);
			}

			const float tx = row.x + 28.0f + 30.0f + 24.0f;
			const float vx = row.right() - 28.0f;
			std::string second, value;
			color second_color = k_text_mid;

			if (r.k == un_row::kind::action)
			{
				second = localize("This cannot be undone."); // (how much it frees is the line above the rows)
			}
			else
			{
				uint64_t bytes = 0;
				const std::vector<std::string> paths = paths_of(r.part, bytes);
				const long long more = static_cast<long long>(paths.size()) - 1;

				if (r.k == un_row::kind::saves)
				{
					second = format_text(plural(language(), f.uninstall_saves, static_cast<long long>(paths.size())), static_cast<int>(paths.size()), size_text(bytes).c_str());
					second_color = m_un_saves ? k_text_mid : k_text_lo;
				}
				else if (!paths.empty())
				{
					// (the start of a long path shortened: its end tells it apart)
					const std::string first = more > 0 ? std::string() : paths[0];
					second = more > 0 ? format_text(plural(language(), f.uninstall_more, more), fit_tail(p, face::medium, paths[0], 19.0f, 560.0f).c_str(), static_cast<int>(more)) :
						fit_tail(p, face::medium, first, 19.0f, vx - tx);
				}

				value = size_text(bytes);
			}

			float right = vx;

			if (!value.empty())
			{
				p.text_mid(face::medium, value, vx, row.cy() - 14.0f, 21.0f, r.k == un_row::kind::saves && !m_un_saves ? k_text_lo : color(1, 1, 1, 0.85f), align::right);
				right = vx - p.measure(face::medium, value, 21.0f) - 24.0f;
			}

			p.text_mid(lf, p.fit(lf, un_row_label(r), 24.0f, std::max(60.0f, right - tx)), tx, row.cy() - 14.0f, 24.0f, k_text_hi);
			p.text_mid(face::medium, p.fit(face::medium, second, 19.0f, vx - tx), tx, row.cy() + 18.0f, 19.0f, second_color);
		}

		// What stays, under the rows.
		float y = list.y + static_cast<float>(std::min(count, k_un_rows)) * k_un_row_h + 34.0f;

		for (const std::string& line : p.wrap(face::regular, un_kept_text(), 19.0f, list.w - 56.0f, 4))
		{
			p.text_mid(face::regular, line, list.x + 28.0f, y, 19.0f, color(1, 1, 1, 0.72f));
			y += 29.0f;
		}

		// The column at the right: what the focused row is, every path of it, and what it means (the person's own copy in amber: it cannot be
		// brought back). A refused plan names the path that is why.
		draw_page_shade(p, dx);
		const float cx = m_width - k_side_w + 48.0f + dx;
		const float cw = k_side_w - 48.0f - 56.0f;
		float cy = k_page_top;

		if (m_un_row >= 0 && m_un_row < count)
		{
			const un_row& r = rows[static_cast<size_t>(m_un_row)];
			p.text_mid(face::medium, p.fit(face::medium, un_row_label(r), 20.0f, cw), cx, cy + 29.0f, 20.0f, k_text_lo);
			cy += 58.0f;

			if (r.k != un_row::kind::action)
			{
				uint64_t bytes = 0;
				size_t shown = 0;

				for (const std::string& path : paths_of(r.part, bytes))
				{
					if (++shown > 6)
					{
						break;
					}

					for (const std::string& line : wrap_path(p, face::semibold, path, 20.0f, cw, 3))
					{
						p.text_mid(face::semibold, line, cx, cy + 14.0f, 20.0f, k_text_hi);
						cy += 29.0f;
					}

					cy += 8.0f;
				}

				cy += 10.0f;
			}

			const bool warn = r.k == un_row::kind::part && r.part == uninstall_part::game && m_un_plan.own_copy;

			for (const std::string& line : p.wrap(face::regular, un_body(r), 19.0f, cw, 10))
			{
				p.text_mid(face::regular, line, cx, cy + 14.0f, 19.0f, warn ? k_amber : k_text_mid);
				cy += 29.0f;
			}
		}

		if (!m_un_plan.refused.empty() && !m_un_plan.refused_path.empty())
		{
			cy += 16.0f;

			for (const std::string& line : wrap_path(p, face::semibold, m_un_plan.refused_path, 20.0f, cw, 4))
			{
				p.text_mid(face::semibold, line, cx, cy + 14.0f, 20.0f, k_amber);
				cy += 29.0f;
			}
		}

		p.pop_alpha();

		if (m_un_dialog.x > 0.003f)
		{
			draw_uninstall_dialog(p, saturate(m_un_dialog.x) * page_a);
		}
	}

	// The card over the page: the second question, the deletion's progress, or where it stopped. Its buttons are in the hints' line.
	void ui::draw_uninstall_dialog(painter& p, float a)
	{
		const float W = p.width();
		const float H = p.height();
		const lang_formats& f = formats(language());
		const float cw = 1000.0f;
		const float inner = cw - 112.0f;

		// As tall as what it says: the question's last lines (what is kept, or that the person's own copy goes) wrap in some languages.
		const std::vector<std::string> question_lines = m_un_step == un_step::confirm ?
			p.wrap(face::regular, m_un_plan.own_copy ? un_storage_text() : un_kept_text(), 19.0f, inner, 3) : std::vector<std::string>{};
		const float ch = m_un_step == un_step::confirm ? 284.0f + 29.0f * static_cast<float>(std::max<size_t>(question_lines.size(), 1) - 1) :
			m_un_step == un_step::failed ? 330.0f : 314.0f;
		const rect card{W * 0.5f - cw * 0.5f, 330.0f + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;

		p.push_alpha(a);
		p.fill({0.0f, 0.0f, W, H}, 0.0f, color(0, 0, 0, 0.40f));
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));

		if (m_un_step == un_step::failed)
		{
			const bool partly = m_un_entries > 0;
			p.text(face::display_semibold, p.fit(face::display_semibold, localize(partly ? "Not everything was deleted" : "Nothing was deleted"), 40.0f, inner, -0.4f), cx,
				card.y + 92.0f, 40.0f, k_amber, align::left, -0.4f);
			float y = card.y + 146.0f;

			for (const std::string& line : p.wrap(face::medium, localize(m_un_error), 22.0f, inner, 2))
			{
				p.text_mid(face::medium, line, cx, y, 22.0f, k_text_hi);
				y += 32.0f;
			}

			y += 6.0f;

			for (const std::string& line : wrap_path(p, face::semibold, m_un_error_path, 20.0f, inner, 2))
			{
				p.text_mid(face::semibold, line, cx, y, 20.0f, k_amber);
				y += 29.0f;
			}

			y += 10.0f;

			if (partly)
			{
				for (const std::string& line : p.wrap(face::regular, localize("What went before it is gone. The library is looked at again."), 19.0f, inner, 2))
				{
					p.text_mid(face::regular, line, cx, y, 19.0f, k_text_lo);
					y += 29.0f;
				}
			}
		}
		else if (m_un_step == un_step::confirm)
		{
			p.text(face::display_semibold, p.fit(face::display_semibold, format_text(f.uninstall_confirm, m_un_title.c_str()), 40.0f, inner, -0.4f), cx, card.y + 92.0f, 40.0f,
				k_text_hi, align::left, -0.4f);
			float y = card.y + 150.0f;
			p.text_mid(face::medium, localize("This cannot be undone."), cx, y, 23.0f, k_text_hi);
			y += 38.0f;
			p.text_mid(face::medium, p.fit(face::medium, format_text(f.uninstall_frees, size_text(m_un_plan.bytes(m_un_saves)).c_str()), 21.0f, inner), cx, y, 21.0f, k_text_mid);
			y += 40.0f;

			for (const std::string& line : question_lines)
			{
				p.text_mid(face::regular, line, cx, y, 19.0f, m_un_plan.own_copy ? k_amber : k_text_lo);
				y += 29.0f;
			}
		}
		else
		{
			// Deleting (and the card fading with the page once it is done): the game, a bar of the files and folders gone, the bytes freed.
			p.text_mid(face::semibold, localize("Deleting…"), cx, card.y + 64.0f, 17.0f, k_text_lo);
			const float sx = card.right() - 70.0f, sy = card.y + 64.0f;
			p.arc(sx, sy, 13.0f, 3.0f, 0.0f, 6.2831853f, color(1, 1, 1, 0.14f));
			p.arc(sx, sy, 13.0f, 3.0f, m_time * 4.6f, 4.2f, color(1, 1, 1, 0.9f));
			p.text(face::display_semibold, p.fit(face::display_semibold, m_un_title, 46.0f, inner, -0.4f), cx, card.y + 138.0f, 46.0f, k_text_hi, align::left, -0.4f);

			const rect track{cx, card.y + 210.0f, inner, 10.0f};
			const float frac = saturate(m_un_bar.x);
			p.fill(track, 5.0f, color(1, 1, 1, 0.13f));

			if (frac > 0.001f)
			{
				const rect done{track.x, track.y, std::max(track.h, track.w * frac), track.h};
				color centre, wave;
				theme_colors(centre, wave);
				p.shadow(done, 5.0f, 18.0f, wave.with_alpha(0.45f));
				p.fill(done, 5.0f, mix(wave, k_white, 0.3f));
			}

			p.text_mid(face::semibold, percent_text(static_cast<int>(saturate(m_un_bar.target) * 100.0f)), track.right(), card.y + 258.0f, 21.0f, k_text_hi, align::right);
			p.text_mid(face::medium, p.fit(face::medium, format_text(f.uninstall_progress, size_text(m_un_bytes).c_str(), size_text(m_un_plan.bytes(m_un_saves)).c_str()), 21.0f,
				inner - 120.0f), cx, card.y + 258.0f, 21.0f, k_text_mid);
		}

		p.pop_alpha();
	}

	// ---- Settings > System Update (PS5SX3 TB10, AI-assisted) ----

	void ui::update_checked(update_found found, const std::string& build, const std::string& notes, const std::string& error, bool asked)
	{
		const lang_formats& f = formats(language());

		if (asked)
		{
			m_upd_checking = false;

			// "Checking for updates…" goes as the answer comes.
			if (m_toast == localize("Checking for updates…"))
			{
				m_toast_time = std::min(m_toast_time, 0.35f);
			}
		}

		if (found == update_found::available)
		{
			m_upd_latest = build;
			m_upd_notes = notes;

			if (asked && m_upd_step == upd_step::none)
			{
				m_upd_step = upd_step::ask;
				m_upd_card.target = 1.0f;
				m_sounds.push_back(sound::open);
			}
			else if (!asked)
			{
				show_toast(format_text(f.update_badge, build.c_str()), 6.0f);
			}

			return;
		}

		if (found != update_found::error)
		{
			m_upd_latest.clear(); // (this build is the latest, or newer)
			m_upd_notes.clear();
		}

		if (!asked)
		{
			return; // the check at start says nothing unless there is an update
		}

		if (found == update_found::error)
		{
			show_toast(format_text(f.update_failed, error.c_str()), 7.0f);
		}
		else
		{
			show_toast(format_text(f.update_current, m_upd_this.c_str()), 5.0f);
		}
	}

	void ui::db_downloaded(const std::string& message)
	{
		m_db_busy = false;

		if (m_toast == localize("Downloading patches and settings…"))
		{
			m_toast_time = std::min(m_toast_time, 0.35f);
		}

		show_toast(message, 8.0f);
	}

	void ui::update_started()
	{
		if (m_upd_step != upd_step::none)
		{
			m_upd_step = upd_step::closing;
		}
	}

	void ui::update_start_failed(update_failure why, const std::string& detail)
	{
		m_upd_step = upd_step::none;
		m_upd_card.target = 0.0f;
		show_toast(why == update_failure::no_loader ? localize("No ELF loader answered on port 9021: installing an update needs a jailbreak with an ELF loader. Nothing was changed.") :
			why == update_failure::no_installer ? localize("The installer is not in PS5SX3's folder (PS5SX3-Installer.elf): install the update by hand.") :
			why == update_failure::elsewhere ? localize("Updates go to /data/homebrew/PPSA99303, but this PS5SX3 runs from another folder: copy the new version's files over the old ones in that other folder by hand.") :
			format_text(formats(language()).update_start_failed, detail.c_str()), 9.0f);
		m_sounds.push_back(sound::denied);
	}

	// ---- Restore recommended settings (PS5SX3 TB13, AI-assisted; God of War: Ascension and The Saboteur ran without their recommended settings
	// after RPCS3's "Save custom configuration" had written a full file of their own) ----

	void ui::open_restore(const std::string& key, const std::string& title)
	{
		m_rst_open = true;
		m_rst_key = key;
		m_rst_title = title;
		m_rst_card.target = 1.0f;
		m_sounds.push_back(sound::open);
	}

	void ui::restore_finished(size_t moved, bool ok)
	{
		if (!ok)
		{
			show_toast(localize("A configuration file could not be put aside: see the log."), 6.0f);
			m_sounds.push_back(sound::denied);
			return;
		}

		show_toast(localize(moved ? "Recommended settings restored: they apply at the next start." :
			"There was no configuration file of its own to put aside: the recommended settings apply already."), 5.0f);
	}

	// The card over everything, as the update's: the question, the game (none for every game), what is put aside and what stays. Its buttons are
	// in the hints' line.
	void ui::draw_restore_card(painter& p, float a)
	{
		const float W = p.width();
		const float H = p.height();
		const float cw = 1000.0f;
		const float inner = cw - 112.0f;
		const bool all = m_rst_key.empty();
		const std::vector<std::string> body = p.wrap(face::regular,
			localize(all ? "Every game's own configuration file and the changes saved in the games are put aside (kept as .bak files). Each game starts with the recommended settings again; the options chosen in this menu stay." :
				"The game's own configuration file and the changes saved in the game are put aside (kept as a .bak file). The game starts with the recommended settings again; the options chosen in this menu stay."),
			19.0f, inner, 5);
		const float ch = 150.0f + (m_rst_title.empty() ? 0.0f : 34.0f) + 29.0f * static_cast<float>(body.size()) + 40.0f;
		const rect card{W * 0.5f - cw * 0.5f, 300.0f + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;

		p.push_alpha(a);
		p.fill({0.0f, 0.0f, W, H}, 0.0f, color(0, 0, 0, 0.40f));
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));

		const std::string title = localize(all ? "Restore recommended settings for all games?" : "Restore recommended settings?");
		p.text(face::display_semibold, p.fit(face::display_semibold, title, 40.0f, inner, -0.4f), cx, card.y + 92.0f, 40.0f, k_text_hi, align::left, -0.4f);
		float y = card.y + 146.0f;

		if (!m_rst_title.empty())
		{
			p.text_mid(face::medium, p.fit(face::medium, m_rst_title, 22.0f, inner), cx, y, 22.0f, k_text_mid);
			y += 34.0f;
		}

		for (const std::string& line : body)
		{
			p.text_mid(face::regular, line, cx, y, 19.0f, k_text_lo);
			y += 29.0f;
		}

		p.pop_alpha();
	}

	// ---- Clear caches (PS5SX3 TB15, AI-assisted): a game's (Triangle's column) or every game's (Settings > System Settings), on a card over
	// everything as Restore recommended settings'. ----

	void ui::open_cache_card(const std::string& key, const std::string& title)
	{
		m_cc_step = cc_step::sizing;
		m_cc_key = key;
		m_cc_title = title;
		m_cc_plan = {};
		m_cc_row = 0;
		m_cc_total = 0;
		m_cc_done = 0;
		m_cc_bar.set(0.0f);
		m_cc_card.target = 1.0f;
		ui_action a;
		a.kind = ui_action::type::cache_sizes;
		a.key = key;
		m_actions.push_back(a);
		m_sounds.push_back(sound::open);
	}

	void ui::set_cache_plan(const cache_plan& plan)
	{
		if (m_cc_step != cc_step::sizing || plan.key != m_cc_key)
		{
			return; // (the card closed, or another one is open)
		}

		m_cc_plan = plan;
		m_cc_step = cc_step::choose;
		m_cc_row = m_cc_key.empty() ? 2 : 0;
	}

	void ui::set_cache_progress(uint64_t bytes)
	{
		m_cc_done = bytes;
		m_cc_bar.target = m_cc_total ? clampf(static_cast<float>(static_cast<double>(bytes) / static_cast<double>(m_cc_total)), 0.0f, 1.0f) : 0.0f;
	}

	void ui::cache_finished(const cache_result& result)
	{
		m_cc_step = cc_step::none;
		m_cc_card.target = 0.0f;

		if (!result.done)
		{
			show_toast(localize("The caches could not all be cleared: see the log.") + " " + localize(result.error), 7.0f);
			m_sounds.push_back(sound::denied);
			return;
		}

		show_toast(localize("Caches cleared. Space freed") + formats(language()).colon + size_text(result.bytes), 5.0f);
		m_sounds.push_back(sound::select);
	}

	void ui::cache_refused(const std::string& english)
	{
		m_cc_step = cc_step::none;
		m_cc_card.target = 0.0f;
		show_toast(localize(english), 6.0f);
		m_sounds.push_back(sound::denied);
	}

	void ui::update_cache_card(int n_up, int n_down)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };

		if (m_cc_step == cc_step::clearing)
		{
			return; // (nothing until it ends)
		}

		if (pressed(button::circle) || pressed(button::triangle))
		{
			m_cc_step = cc_step::none;
			m_cc_card.target = 0.0f;
			m_sounds.push_back(sound::back);
			return;
		}

		if (m_cc_step != cc_step::choose)
		{
			return;
		}

		if (!m_cc_key.empty() && (n_up || n_down))
		{
			const int row = std::clamp(m_cc_row + n_down - n_up, 0, 2);

			if (row != m_cc_row)
			{
				m_cc_row = row;
				m_sounds.push_back(sound::tick);
			}
		}

		if (pressed(button::cross))
		{
			const cache_choice choice = static_cast<cache_choice>(m_cc_row);

			if (m_cc_plan.bytes(choice) == 0 && std::none_of(m_cc_plan.paths.begin(), m_cc_plan.paths.end(),
				[&](const cache_path& p) { return choice == cache_choice::everything || p.part == choice; }))
			{
				m_sounds.push_back(sound::denied); // (nothing to clear)
				return;
			}

			ui_action a;
			a.kind = ui_action::type::cache_clear;
			a.key = m_cc_key;
			a.cache = choice;
			m_actions.push_back(a);
			m_cc_step = cc_step::clearing;
			m_cc_total = m_cc_plan.bytes(choice);
			m_cc_done = 0;
			m_cc_bar.set(0.0f);
			m_sounds.push_back(sound::select);
		}
	}

	void ui::draw_cache_card(painter& p, float a)
	{
		const float W = p.width();
		const float H = p.height();
		const float cw = 1100.0f;
		const float inner = cw - 112.0f;
		const float row_h = 64.0f;
		const bool all = m_cc_key.empty();
		const bool clearing = m_cc_step == cc_step::clearing;
		const int count = clearing ? 0 : all ? 1 : 3;
		std::string sub;

		if (all)
		{
			sub = localize("Every game's shaders and PPU and SPU caches, and RPCS3's debug dumps.");
		}
		else
		{
			sub = m_cc_title;

			for (size_t i = 0; i < m_cc_plan.ids.size(); i++)
			{
				sub += (i ? ", " : "  \xC2\xB7  ") + m_cc_plan.ids[i];
			}
		}

		const bool nothing = m_cc_step == cc_step::choose && m_cc_plan.paths.empty();
		const std::string help = m_cc_step == cc_step::sizing ? localize("Working out the sizes…") : nothing ? localize("There is nothing to clear.") :
			localize("The next start builds them again: the first start takes longer and shaders stutter at first. Clear them when a crash keeps coming back or a game glitches after an update.");
		const std::vector<std::string> body = clearing ? std::vector<std::string>{} : p.wrap(face::regular, help, 19.0f, inner, 4);
		const std::vector<std::string> sub_lines = p.wrap(face::medium, sub, 22.0f, inner, 2);
		const float ch = 150.0f + 31.0f * static_cast<float>(sub_lines.size()) + 3.0f + row_h * static_cast<float>(count) + (clearing ? 110.0f : 34.0f) +
			29.0f * static_cast<float>(body.size()) + 30.0f;
		const rect card{W * 0.5f - cw * 0.5f, std::max(70.0f, (H - ch) * 0.5f - 40.0f) + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;

		p.push_alpha(a);
		p.fill({0.0f, 0.0f, W, H}, 0.0f, color(0, 0, 0, 0.40f));
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));
		p.text_layer(); // (the card covers the XMB's texts)
		const std::string title = localize(clearing ? "Clearing…" : all ? "Clear all caches?" : "Clear caches?");
		p.text(face::display_semibold, p.fit(face::display_semibold, title, 40.0f, inner, -0.4f), cx, card.y + 92.0f, 40.0f, k_text_hi, align::left, -0.4f);
		float y = card.y + 146.0f;

		for (const std::string& line : sub_lines)
		{
			p.text_mid(face::medium, line, cx, y, 22.0f, k_text_mid);
			y += 31.0f;
		}

		y += 3.0f;

		for (int i = 0; i < count; i++)
		{
			const int choice = all ? 2 : i;
			const rect row{card.x + 28.0f, y, cw - 56.0f, row_h};
			const char* label = choice == 0 ? "Shaders" : choice == 1 ? "PPU and SPU caches" : "Everything";
			std::string value = "…";

			if (m_cc_step == cc_step::choose)
			{
				const cache_choice c = static_cast<cache_choice>(choice);
				value = size_text(m_cc_plan.bytes(c)) + (m_cc_plan.unknown(c) ? "+" : "");
			}

			if (choice == m_cc_row && m_cc_step == cc_step::choose && !nothing)
			{
				draw_page_focus(p, row);
			}

			p.text_mid(face::medium, p.fit(face::medium, localize(label), 24.0f, inner * 0.62f), cx, row.cy(), 24.0f, nothing ? k_text_lo : k_text_hi);
			p.text_mid(face::regular, p.fit(face::regular, value, 20.0f, inner * 0.36f), card.right() - 56.0f, row.cy(), 20.0f, k_text_mid, align::right);
			y += row_h;
		}

		if (clearing)
		{
			// The bar of the bytes freed, and how far it is.
			const rect track{cx, y + 24.0f, inner, 10.0f};
			const float frac = saturate(m_cc_bar.x);
			p.fill(track, 5.0f, color(1, 1, 1, 0.13f));

			if (frac > 0.001f)
			{
				const rect done{track.x, track.y, std::max(track.h, track.w * frac), track.h};
				color centre, wave;
				theme_colors(centre, wave);
				p.shadow(done, 5.0f, 18.0f, wave.with_alpha(0.45f));
				p.fill(done, 5.0f, mix(wave, k_white, 0.3f));
			}

			p.text_mid(face::semibold, percent_text(static_cast<int>(saturate(m_cc_bar.target) * 100.0f)), track.right(), y + 72.0f, 21.0f, k_text_hi, align::right);
			p.text_mid(face::medium, p.fit(face::medium, format_text(formats(language()).uninstall_progress, size_text(m_cc_done).c_str(), size_text(m_cc_total).c_str()), 21.0f,
				inner - 120.0f), cx, y + 72.0f, 21.0f, k_text_mid);
			y += 110.0f;
		}
		else
		{
			y += 34.0f;
		}

		for (const std::string& line : body)
		{
			p.text_mid(face::regular, line, cx, y, 19.0f, k_text_lo);
			y += 29.0f;
		}

		p.pop_alpha();
	}

	// ---- Game version (PS5SX3 TB15.3, AI-assisted; the owner: "can people select what update to be on for a game"): a game's versions on a
	// card over everything, as Clear caches'. Newest (no pin), the game's own, each update; Cross puts the game on one (shelf_versions.h). ----

	namespace
	{
		constexpr int k_vc_rows = 7; // the rows the card shows at once
	}

	void ui::open_version_card(const std::string& key, const std::string& title)
	{
		m_vc_step = vc_step::loading;
		m_vc_key = key;
		m_vc_title = title;
		m_vc_menu = {};
		m_vc_row = 0;
		m_vc_top = 0;
		m_vc_card.target = 1.0f;
		ui_action a;
		a.kind = ui_action::type::game_versions;
		a.key = key;
		m_actions.push_back(a);
		m_sounds.push_back(sound::open);
	}

	void ui::set_version_menu(const version_menu& menu)
	{
		if (m_vc_step != vc_step::loading || menu.key != m_vc_key)
		{
			return; // (the card closed, or another one is open)
		}

		m_vc_menu = menu;
		m_vc_step = vc_step::choose;
		m_vc_row = 0;

		// The focus starts on the version chosen (Newest when none is).
		for (int i = 0; i < static_cast<int>(menu.rows.size()); i++)
		{
			if (menu.rows[static_cast<size_t>(i)].chosen)
			{
				m_vc_row = i;
				break;
			}
		}

		m_vc_top = std::clamp(m_vc_row - k_vc_rows / 2, 0, std::max(0, static_cast<int>(menu.rows.size()) - k_vc_rows));
	}

	void ui::version_finished(bool ok, const std::string& title, const std::string& version, const std::string& english_error)
	{
		if (!ok)
		{
			show_toast(localize(english_error), 8.0f);
			m_sounds.push_back(sound::denied);
			return;
		}

		const lang_formats& f = formats(language());
		show_toast(version.empty() ? format_text(f.version_set_own, title.c_str()) : format_text(f.version_set, title.c_str(), version_shown(version).c_str()), 6.0f);
		m_sounds.push_back(sound::select);
	}

	void ui::version_refused(const std::string& english)
	{
		m_vc_step = vc_step::none;
		m_vc_card.target = 0.0f;
		show_toast(localize(english), 6.0f);
		m_sounds.push_back(sound::denied);
	}

	void ui::update_version_card(int n_up, int n_down)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };

		if (pressed(button::circle) || pressed(button::triangle))
		{
			m_vc_step = vc_step::none;
			m_vc_card.target = 0.0f;
			m_sounds.push_back(sound::back);
			return;
		}

		if (m_vc_step != vc_step::choose || m_vc_menu.rows.empty())
		{
			return;
		}

		const int count = static_cast<int>(m_vc_menu.rows.size());
		const int row = std::clamp(m_vc_row + n_down - n_up + (pressed(button::r2) ? k_vc_rows : 0) - (pressed(button::l2) ? k_vc_rows : 0), 0, count - 1);

		if (row != m_vc_row)
		{
			m_vc_row = row;
			m_sounds.push_back(sound::tick);
		}

		m_vc_top = std::clamp(m_vc_top, std::max(0, m_vc_row - k_vc_rows + 1), m_vc_row);

		if (pressed(button::cross))
		{
			const version_row& r = m_vc_menu.rows[static_cast<size_t>(m_vc_row)];

			if (!r.enabled)
			{
				m_sounds.push_back(sound::denied); // (the line under the rows says why)
				return;
			}

			ui_action a;
			a.kind = ui_action::type::game_version_set;
			a.key = m_vc_key;
			a.version = r;
			m_actions.push_back(a);
			m_vc_step = vc_step::none;
			m_vc_card.target = 0.0f;
			m_sounds.push_back(sound::select);
		}
	}

	std::string ui::version_row_label(const version_row& r) const
	{
		switch (r.kind)
		{
		case version_row_kind::newest:
			return localize("Newest (automatic updates)");
		case version_row_kind::base:
			return localize(m_vc_menu.disc ? "The disc's version" : "The game's own version") + (r.version.empty() ? std::string() : "  \xC2\xB7  v" + version_shown(r.version));
		case version_row_kind::version:
			break;
		}

		return localize("Version") + " " + version_shown(r.version);
	}

	std::string ui::version_row_value(const version_row& r) const
	{
		std::string out;
		const auto add = [&](const std::string& part)
		{
			out += (out.empty() ? "" : "  \xC2\xB7  ") + part;
		};

		if (r.kind == version_row_kind::newest && !r.version.empty())
		{
			add("v" + version_shown(r.version));
		}

		if (r.installed)
		{
			add(localize("Installed"));
		}

		if (r.chosen)
		{
			add(localize("Chosen"));
		}

		if (!r.installed)
		{
			if (r.kept)
			{
				add(localize("Kept on the console"));
			}
			else if (r.download_bytes)
			{
				add(localize("Download") + formats(language()).colon + size_text(r.download_bytes));
			}
			else if (r.downloaded)
			{
				add(localize("Downloaded"));
			}
		}

		// PS5SX3 TB18.1: the game's frame-rate patch fits this version (its name, as RPCS3's patch database has it)
		if (!r.fps_patch.empty())
		{
			add(r.fps_patch);
		}

		return out;
	}

	void ui::draw_version_card(painter& p, float a)
	{
		const float W = p.width();
		const float H = p.height();
		const float cw = 1100.0f;
		const float inner = cw - 112.0f;
		const float row_h = 60.0f;
		const bool loading = m_vc_step != vc_step::choose && m_vc_menu.rows.empty();
		const int total = static_cast<int>(m_vc_menu.rows.size());
		const int count = loading ? 0 : std::min(total, k_vc_rows);
		std::string sub = m_vc_title;

		if (!m_vc_menu.title_id.empty())
		{
			sub += "  \xC2\xB7  " + m_vc_menu.title_id;
		}

		// Under the rows: why the focused row cannot be chosen, else what choosing does; and the list's note.
		std::string help;

		if (loading)
		{
			help = localize("Looking for the game's versions\xE2\x80\xA6");
		}
		else
		{
			const version_row* focused = m_vc_row >= 0 && m_vc_row < total ? &m_vc_menu.rows[static_cast<size_t>(m_vc_row)] : nullptr;
			help = focused && !focused->enabled && !focused->why.empty() ? localize(focused->why) :
				localize("The version chosen is kept: the automatic updates leave the game alone until Newest is chosen. A version taken off stays on the console and comes back without a download.");

			if (!m_vc_menu.note.empty())
			{
				help += " " + localize(m_vc_menu.note);
			}

			// PS5SX3 TB18.1: the frame-rate patch's line (the automatic updates keep the game at the last version it fits, or the game is past it)
			if (!m_vc_menu.fps_note.empty())
			{
				help += " " + localize(m_vc_menu.fps_note);
			}
		}

		const std::vector<std::string> body = p.wrap(face::regular, help, 19.0f, inner, 7);
		const std::vector<std::string> sub_lines = p.wrap(face::medium, sub, 22.0f, inner, 2);
		const float ch = 150.0f + 31.0f * static_cast<float>(sub_lines.size()) + 3.0f + row_h * static_cast<float>(count) + 34.0f +
			29.0f * static_cast<float>(body.size()) + 30.0f;
		const rect card{W * 0.5f - cw * 0.5f, std::max(70.0f, (H - ch) * 0.5f - 40.0f) + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;

		p.push_alpha(a);
		p.fill({0.0f, 0.0f, W, H}, 0.0f, color(0, 0, 0, 0.40f));
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));
		p.text_layer(); // (the card covers the XMB's texts)
		const std::string title = localize("Game version");
		p.text(face::display_semibold, p.fit(face::display_semibold, title, 40.0f, inner, -0.4f), cx, card.y + 92.0f, 40.0f, k_text_hi, align::left, -0.4f);
		float y = card.y + 146.0f;

		for (const std::string& line : sub_lines)
		{
			p.text_mid(face::medium, line, cx, y, 22.0f, k_text_mid);
			y += 31.0f;
		}

		y += 3.0f;
		const int top = std::clamp(m_vc_top, 0, std::max(0, total - count));

		for (int i = 0; i < count; i++)
		{
			const int index = top + i;
			const version_row& r = m_vc_menu.rows[static_cast<size_t>(index)];
			const rect row{card.x + 28.0f, y, cw - 56.0f, row_h};

			if (index == m_vc_row && m_vc_step == vc_step::choose)
			{
				draw_page_focus(p, row);
			}

			const color label_color = r.enabled ? k_text_hi : k_text_lo;
			const std::string value = version_row_value(r);
			const float value_w = value.empty() ? 0.0f : std::min(inner * 0.48f, p.measure(face::regular, value, 19.0f) + 8.0f);
			p.text_mid(face::medium, p.fit(face::medium, version_row_label(r), 23.0f, inner - value_w - 24.0f), cx, row.cy(), 23.0f, label_color);

			if (!value.empty())
			{
				p.text_mid(face::regular, p.fit(face::regular, value, 19.0f, inner * 0.48f), card.right() - 56.0f, row.cy(), 19.0f,
					r.chosen || r.installed ? k_text_hi : k_text_mid, align::right);
			}

			y += row_h;
		}

		// (more rows than shown: a thin bar at the right says where the window is)
		if (total > count && count > 0)
		{
			const float track_h = row_h * static_cast<float>(count);
			const float track_y = y - track_h;
			const float knob_h = std::max(24.0f, track_h * static_cast<float>(count) / static_cast<float>(total));
			const float knob_y = track_y + (track_h - knob_h) * static_cast<float>(top) / static_cast<float>(total - count);
			p.fill({card.right() - 20.0f, track_y, 4.0f, track_h}, 2.0f, color(1, 1, 1, 0.10f));
			p.fill({card.right() - 20.0f, knob_y, 4.0f, knob_h}, 2.0f, color(1, 1, 1, 0.45f));
		}

		y += 34.0f;

		for (const std::string& line : body)
		{
			p.text_mid(face::regular, line, cx, y, 19.0f, k_text_lo);
			y += 29.0f;
		}

		p.pop_alpha();
	}

	// ---- Settings > Library Settings > Game data location (PS5SX3 TB14, AI-assisted; a player asked, through the owner, to keep the PS3's hard
	// disk, dev_hdd0, on a USB drive instead of the console's storage): a card over everything, as Restore recommended settings'. The list of
	// places, then for another place Move or Start empty. ----

	std::string ui::game_data_place_name(const game_data_place& pl) const
	{
		const char last = pl.drive.empty() ? '0' : pl.drive.back();
		const int number = last >= '0' && last <= '9' ? last - '0' + 1 : 1;

		if (pl.what == storage_place::kind::usb)
		{
			return localize("USB drive") + " " + std::to_string(number); // "/mnt/usb1": USB drive 2, as the folder picker says
		}

		if (pl.what == storage_place::kind::ext)
		{
			return localize("Extended storage") + (number > 1 ? " " + std::to_string(number) : std::string()); // (ext1, the M.2 SSD: 2)
		}

		return localize("Console storage");
	}

	void ui::open_game_data()
	{
		m_gd = m_gd_provider ? m_gd_provider() : game_data_view{};

		if (m_gd.places.empty())
		{
			show_toast(localize("The places for the game data cannot be looked at now."), 5.0f);
			m_sounds.push_back(sound::denied);
			return;
		}

		const std::vector<int> rows = gd_rows();
		m_gd_row = 0;

		for (size_t i = 0; i < rows.size(); i++)
		{
			if (rows[i] >= 0 && m_gd.places[static_cast<size_t>(rows[i])].current)
			{
				m_gd_row = static_cast<int>(i);
			}
		}

		m_gd_step = m_gd_shown = gd_step::list;
		m_gd_target = -1;
		m_gd_card.target = 1.0f;
		m_sounds.push_back(sound::open);
	}

	std::vector<int> ui::gd_rows() const
	{
		std::vector<int> rows;

		if (!m_gd.pending_to.empty() && !m_gd.from_yml)
		{
			rows.push_back(-1);
		}

		if (!m_gd.pending_root_to.empty() && !m_gd.root_missing)
		{
			rows.push_back(-2); // (TB15: Move everything that stopped)
		}

		for (size_t i = 0; i < m_gd.places.size(); i++)
		{
			rows.push_back(static_cast<int>(i));
		}

		return rows;
	}

	// PS5SX3 TB15: what the confirm card offers for a place: Move and Start empty for the game data (not to where it is, not while ps5.yml
	// decides), Move everything for all of PS5SX3's data (not to where it is, not while it cannot move); while the drive of PS5SX3's data is not
	// connected, only the console's storage again.
	std::vector<ui::gd_choice> ui::gd_choices(int place) const
	{
		std::vector<gd_choice> c;

		if (place < 0 || place >= static_cast<int>(m_gd.places.size()))
		{
			return c;
		}

		const game_data_place& pl = m_gd.places[static_cast<size_t>(place)];

		if (m_gd.root_missing)
		{
			if (pl.drive.empty())
			{
				c.push_back(gd_choice::use_console);
			}

			return c;
		}

		if (!pl.current && !m_gd.from_yml)
		{
			c.push_back(gd_choice::move);
			c.push_back(gd_choice::empty);
		}

		// (TB15.3: also while it cannot move: the card greys it and says why, root_why_not; a drive's too when PS5SX3 does not run from its
		// usual folder and the places have no PS5SX3 data folder)
		if (gd_all_offered(pl))
		{
			c.push_back(gd_choice::move_all);
		}

		return c;
	}

	bool ui::gd_all_fits() const
	{
		if (m_gd_target < 0 || m_gd_target >= static_cast<int>(m_gd.places.size()))
		{
			return false;
		}

		const game_data_place& pl = m_gd.places[static_cast<size_t>(m_gd_target)];
		return !pl.free_known || pl.free_bytes >= m_gd.root_bytes + (64ull << 20); // (TB16.1: not known: the move checks the room itself)
	}

	bool ui::gd_move_fits() const
	{
		if (m_gd_target < 0 || m_gd_target >= static_cast<int>(m_gd.places.size()))
		{
			return false;
		}

		const game_data_place& pl = m_gd.places[static_cast<size_t>(m_gd_target)];
		return !pl.free_known || pl.free_bytes >= m_gd.current_bytes + (64ull << 20); // (TB16.1: not known: the move checks the room itself)
	}

	// PS5SX3 TB15.3: whether a place's card has Move everything (greyed when root_why_not says it cannot move).
	bool ui::gd_all_offered(const game_data_place& pl) const
	{
		return !pl.root_here && (!pl.root_folder.empty() || (!m_gd.root_why_not.empty() && !pl.drive.empty()));
	}

	// PS5SX3 TB15.3: a drive that cannot take the game data nor all of PS5SX3's data (Start empty still can): its row is greyed and says so.
	bool ui::gd_no_room(const game_data_place& pl) const
	{
		if (pl.current || pl.root_here || pl.drive.empty())
		{
			return false;
		}

		const uint64_t need = std::max<uint64_t>(1, std::min(m_gd.current_bytes, m_gd.root_bytes));
		return game_data_block(pl, need) == place_block::no_space;
	}

	std::string ui::gd_place_value(const game_data_place& pl) const
	{
		if (pl.current && !m_gd.root_missing)
		{
			// (AI-assisted, 2026-12-31: no figure while a size is not known yet, here and below: with very many files that takes minutes)
			return m_gd.missing ? localize("Not connected") : localize("In use") + (m_gd.current_bytes ? "  ·  " + size_text(m_gd.current_bytes) : std::string());
		}

		if (!pl.there)
		{
			return localize("Not connected");
		}

		// TB15: all of PS5SX3's data is here (the game data elsewhere)
		if (pl.root_here && !m_gd.root_missing)
		{
			return localize("PS5SX3 data") + (m_gd.root_bytes ? "  ·  " + size_text(m_gd.root_bytes) : std::string());
		}

		if (pl.kind == game_data_place::fs::fat32)
		{
			return localize("FAT32: cannot be used");
		}

		if (pl.kind == game_data_place::fs::readonly)
		{
			return localize("Read-only");
		}

		// TB15.3
		if (pl.kind == game_data_place::fs::unrecognised)
		{
			return localize("File system not recognised");
		}

		// TB16.1: no free figure rather than a wrong one (a title's statvfs() of a drive gives its root's numbers)
		std::string text = pl.free_known ? localize("Free") + formats(language()).colon + size_text(pl.free_bytes) : std::string();

		if (gd_no_room(pl))
		{
			text = localize("Not enough space") + "  ·  " + text;
		}

		if (!pl.fs_name.empty())
		{
			text += (text.empty() ? "" : "  ·  ") + pl.fs_name;
		}

		return text;
	}

	std::string ui::gd_help(int row) const
	{
		const std::vector<int> rows = gd_rows();

		if (row < 0 || row >= static_cast<int>(rows.size()))
		{
			return {};
		}

		if (rows[static_cast<size_t>(row)] < 0)
		{
			return localize("Goes on with the move that did not finish, from where it stopped.");
		}

		const game_data_place& pl = m_gd.places[static_cast<size_t>(rows[static_cast<size_t>(row)])];

		// TB15: the drive of PS5SX3's data is not connected.
		if (m_gd.root_missing)
		{
			return localize(pl.drive.empty() ? "Use the console's storage while the drive with your PS5SX3 data is not connected. Your data on the drive stays as it is." :
				"The drive with your PS5SX3 data is not connected: connect it and start PS5SX3 again, or choose Console storage.");
		}

		// TB15: Move everything is offered here (TB15.3: or why it cannot be used now)
		const bool usable = pl.there && pl.kind != game_data_place::fs::fat32 && pl.kind != game_data_place::fs::readonly && pl.kind != game_data_place::fs::unrecognised;
		const std::string all = !gd_all_offered(pl) || !usable ? std::string() : m_gd.root_why_not.empty() ?
			" " + localize("Move everything puts all of your PS5SX3 data here: games, saves, settings and caches.") :
			" " + localize("Move everything cannot be used now") + formats(language()).colon + localize(m_gd.root_why_not);

		// TB15.3: no drive is connected (or none that PS5SX3 sees): what to do to get one on this card
		const bool any_drive = std::any_of(m_gd.places.begin(), m_gd.places.end(), [](const game_data_place& p) { return !p.drive.empty(); });
		const std::string connect = any_drive ? std::string() :
			" " + localize("No drive is connected. To move your data, connect a USB drive, extended storage or an M.2 SSD formatted as exFAT (not FAT32), then open this page again.");

		if (m_gd.from_yml)
		{
			return localize("Set in ps5.yml (Game Data Folder): change it there.") + all;
		}

		if (pl.root_here && !pl.current)
		{
			return localize("All of your PS5SX3 data is here now: games, saves, settings and caches.") + connect;
		}

		if (pl.current)
		{
			return localize(m_gd.missing ? "This drive is not connected. Connect it, or choose another place: its games show up again when it is back." :
				"Your installed games, DLC, game data and saves are here now.") + all + connect;
		}

		if (!pl.there)
		{
			return localize("This drive is not connected.");
		}

		if (pl.kind == game_data_place::fs::fat32)
		{
			return localize("This drive is formatted as FAT32, which cannot hold files of 4 GB or more (big PSN games have them). Format it as exFAT on a computer to use it.");
		}

		if (pl.kind == game_data_place::fs::readonly)
		{
			return localize("Nothing can be written to this drive.");
		}

		// TB15.3
		if (pl.kind == game_data_place::fs::unrecognised)
		{
			return localize("PS5SX3 cannot use this drive's file system: format it as exFAT on a computer to use it.");
		}

		if (gd_no_room(pl))
		{
			return localize("There is not enough free space here to move your data: free some space on it, or choose Start empty.") + all;
		}

		std::string text;

		if (pl.has_data)
		{
			text = localize("This place already holds PS5SX3 game data") + formats(language()).colon + size_text(pl.data_bytes) + ". ";
		}

		text += localize(pl.kind == game_data_place::fs::exfat ? "exFAT works, but it does not tell upper and lower case apart as the PS3 does: a few games may not find a file." :
			"Your game data can be moved here, or this place can start empty.");
		return text + all;
	}

	void ui::update_game_data(int n_up, int n_down)
	{
		const auto pressed = [&](uint32_t b) { return (m_pressed & b) != 0; };

		const auto close = [&](sound s)
		{
			m_gd_step = gd_step::none;
			m_gd_card.target = 0.0f;
			m_sounds.push_back(s);
		};

		const auto refuse = [&](const char* english)
		{
			show_toast(localize(english), 6.0f);
			m_sounds.push_back(sound::denied);
		};

		if (m_gd_step == gd_step::list)
		{
			const std::vector<int> rows = gd_rows();
			const int count = static_cast<int>(rows.size());
			const int before = m_gd_row;
			m_gd_row = std::clamp(m_gd_row + n_down - n_up, 0, std::max(0, count - 1));

			if (m_gd_row != before)
			{
				m_sounds.push_back(sound::tick);
			}

			if (pressed(button::circle) || pressed(button::triangle))
			{
				close(sound::back);
				return;
			}

			if (!pressed(button::cross) || count == 0)
			{
				return;
			}

			const int place = rows[static_cast<size_t>(m_gd_row)];

			if (place < 0)
			{
				ui_action a;
				a.kind = place == -2 ? ui_action::type::game_data_root_resume : ui_action::type::game_data_resume;
				a.key = place == -2 ? m_gd.pending_root_to : m_gd.pending_to;
				m_actions.push_back(a);
				close(sound::select);
				return;
			}

			const game_data_place& pl = m_gd.places[static_cast<size_t>(place)];
			const std::vector<gd_choice> choices = gd_choices(place);

			if (m_gd.root_missing && choices.empty())
			{
				refuse("The drive with your PS5SX3 data is not connected: connect it and start PS5SX3 again, or choose Console storage.");
				return;
			}

			if (choices.empty())
			{
				refuse(m_gd.from_yml ? "Set in ps5.yml (Game Data Folder): change it there." : pl.current && m_gd.missing ? "This drive is not connected." :
					pl.root_here ? "All of your PS5SX3 data is here already." : "Your game data is already here.");
				return;
			}

			if (!pl.there)
			{
				refuse("This drive is not connected.");
				return;
			}

			if (pl.kind == game_data_place::fs::fat32)
			{
				refuse("FAT32 drives cannot hold files of 4 GB or more: format the drive as exFAT to use it.");
				return;
			}

			if (pl.kind == game_data_place::fs::readonly)
			{
				refuse("Nothing can be written to this drive.");
				return;
			}

			if (pl.kind == game_data_place::fs::unrecognised)
			{
				refuse("PS5SX3 cannot use this drive's file system: format it as exFAT on a computer to use it.");
				return;
			}

			m_gd_target = place;
			m_gd_choice = choices[0] == gd_choice::move && (!gd_move_fits() || m_gd.missing) ? 1 : 0;
			m_gd_step = m_gd_shown = gd_step::confirm;
			m_sounds.push_back(sound::open);
		}
		else if (m_gd_step == gd_step::confirm)
		{
			const std::vector<gd_choice> choices = gd_choices(m_gd_target);
			const int before = m_gd_choice;
			m_gd_choice = std::clamp(m_gd_choice + n_down - n_up, 0, std::max(0, static_cast<int>(choices.size()) - 1));

			if (m_gd_choice != before)
			{
				m_sounds.push_back(sound::tick);
			}

			if (pressed(button::circle) || pressed(button::triangle))
			{
				m_gd_step = m_gd_shown = gd_step::list;
				m_sounds.push_back(sound::back);
				return;
			}

			if (!pressed(button::cross))
			{
				return;
			}

			if (m_gd_choice < 0 || m_gd_choice >= static_cast<int>(choices.size()))
			{
				return;
			}

			const gd_choice c = choices[static_cast<size_t>(m_gd_choice)];

			if (c == gd_choice::move && m_gd.missing)
			{
				refuse("The game data's drive is not connected: there is nothing to move. Choose Start empty, or connect the drive.");
				return;
			}

			if (c == gd_choice::move && !gd_move_fits())
			{
				refuse("There is not enough free space there for your game data.");
				return;
			}

			// TB15.3: Move everything while all of the data cannot move (rpcs3-root.txt, a move of the game data that stopped)
			if (c == gd_choice::move_all && !m_gd.root_why_not.empty())
			{
				show_toast(localize(m_gd.root_why_not), 6.0f);
				m_sounds.push_back(sound::denied);
				return;
			}

			// TB15: all of PS5SX3's data
			if (c == gd_choice::move_all && !gd_all_fits())
			{
				refuse("There is not enough free space there for your PS5SX3 data.");
				return;
			}

			const game_data_place& to = m_gd.places[static_cast<size_t>(m_gd_target)];
			ui_action a;
			a.kind = c == gd_choice::move ? ui_action::type::game_data_move : c == gd_choice::empty ? ui_action::type::game_data_empty :
				c == gd_choice::move_all ? ui_action::type::game_data_move_all : ui_action::type::game_data_root_console;
			a.key = c == gd_choice::move_all || c == gd_choice::use_console ? to.root_folder : to.folder;
			m_actions.push_back(a);
			close(sound::select);
		}
	}

	// The card: its title and what it is about, its rows (the places with what each one is; or Move and Start empty), and the focused row's
	// words under them. Its buttons are in the hints' line.
	void ui::draw_game_data_card(painter& p, float a)
	{
		const float W = p.width();
		const float H = p.height();
		const float cw = 1100.0f;
		const float inner = cw - 112.0f;
		const float row_h = 64.0f;
		const bool confirm = m_gd_shown == gd_step::confirm && m_gd_target >= 0 && m_gd_target < static_cast<int>(m_gd.places.size());
		const std::vector<int> rows = gd_rows();
		const std::vector<gd_choice> choices = confirm ? gd_choices(m_gd_target) : std::vector<gd_choice>{};
		const gd_choice focus = m_gd_choice >= 0 && m_gd_choice < static_cast<int>(choices.size()) ? choices[static_cast<size_t>(m_gd_choice)] : gd_choice::move;
		std::string title, sub, help;
		std::vector<std::string> sub_lines;
		int count = 0;

		if (confirm)
		{
			const game_data_place& to = m_gd.places[static_cast<size_t>(m_gd_target)];
			// (TB15: Move everything goes from where all of the data is; the rest from where the game data is)
			const bool all = focus == gd_choice::move_all || focus == gd_choice::use_console;
			const auto from = std::find_if(m_gd.places.begin(), m_gd.places.end(), [&](const game_data_place& pl) { return all ? pl.root_here : pl.current; });
			title = localize(focus == gd_choice::use_console ? "Use the console's storage?" : focus == gd_choice::move_all ? "Move all of your PS5SX3 data?" : "Move your game data?");
			sub = (from != m_gd.places.end() ? game_data_place_name(*from) : game_data_place_name(m_gd.places.front())) // (TB15.3: no PS5SX3 data folder known: the console's)
				+ "  \xE2\x86\x92  " + game_data_place_name(to);
			count = static_cast<int>(choices.size());

			switch (focus)
			{
			case gd_choice::move:
				help = localize("Copies your installed games, DLC, game data and saves there, checks the copy, then deletes them from where they are now. It can take a long time; if it stops, it goes on the next time.");

				if (!gd_move_fits())
				{
					help = localize("There is not enough free space there for your game data.") + " " + help;
				}

				break;
			case gd_choice::empty:
				help = localize(to.has_data ? "Uses the game data that place already holds. Your game data stays where it is now and comes back when you choose that place again." :
					"Uses the new place as it is, empty. Your game data stays where it is now and comes back when you choose that place again.");
				break;
			case gd_choice::move_all:
				help = localize("Copies all of your PS5SX3 data there (games folder, game data and saves, settings, caches), checks the copy, then PS5SX3 closes and starts from there. The old copy is deleted once a game has started from the new place.");

				if (!m_gd.hdd0_in_root)
				{
					help += " " + localize("Your game data stays where it is: its place is chosen above.");
				}

				if (to.has_root)
				{
					help += " " + localize("The PS5SX3 data that place already holds is kept under another name.");
				}

				if (!gd_all_fits())
				{
					help = localize("There is not enough free space there for your PS5SX3 data.") + " " + help;
				}

				if (!m_gd.root_why_not.empty()) // (TB15.3)
				{
					help = localize(m_gd.root_why_not);
				}

				break;
			case gd_choice::use_console:
				help = localize("PS5SX3 closes and starts again with its data in its folder on the console's storage (empty when there is none). Your data on the drive stays as it is: move it back when the drive is connected again.");
				break;
			}

			if (to.kind == game_data_place::fs::exfat && focus != gd_choice::use_console)
			{
				help += " " + localize("exFAT works, but it does not tell upper and lower case apart as the PS3 does: a few games may not find a file.");
			}

			sub_lines = p.wrap(face::medium, sub, 22.0f, inner, 2);
		}
		else
		{
			title = localize("Game data location");
			sub = localize("Where installed games, DLC, game data and saves are kept (the PS3's hard disk).");
			count = static_cast<int>(rows.size());
			help = gd_help(m_gd_row);
			sub_lines = p.wrap(face::medium, sub, 22.0f, inner, 2);

			// TB15: where all of PS5SX3's data is
			const auto root = std::find_if(m_gd.places.begin(), m_gd.places.end(), [](const game_data_place& pl) { return pl.root_here; });

			if (root != m_gd.places.end())
			{
				sub_lines.push_back(p.fit(face::medium, localize("All PS5SX3 data") + formats(language()).colon + game_data_place_name(*root) +
					(m_gd.root_missing ? "  ·  " + localize("Not connected") : std::string()), 22.0f, inner));
			}
		}

		const std::vector<std::string> body = p.wrap(face::regular, help, 19.0f, inner, 5);
		const float ch = 150.0f + 31.0f * static_cast<float>(sub_lines.size()) + 3.0f + row_h * static_cast<float>(count) + 34.0f + 29.0f * static_cast<float>(body.size()) + 30.0f;
		const rect card{W * 0.5f - cw * 0.5f, std::max(70.0f, (H - ch) * 0.5f - 40.0f) + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;

		p.push_alpha(a);
		p.fill({0.0f, 0.0f, W, H}, 0.0f, color(0, 0, 0, 0.40f));
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));
		p.text_layer(); // (TB15: the card covers the XMB's texts)
		p.text(face::display_semibold, p.fit(face::display_semibold, title, 40.0f, inner, -0.4f), cx, card.y + 92.0f, 40.0f, k_text_hi, align::left, -0.4f);
		float y = card.y + 146.0f;

		for (const std::string& line : sub_lines)
		{
			p.text_mid(face::medium, line, cx, y, 22.0f, k_text_mid);
			y += 31.0f;
		}

		y += 3.0f;

		for (int i = 0; i < count; i++)
		{
			const rect row{card.x + 28.0f, y, cw - 56.0f, row_h};
			const bool focused = confirm ? i == m_gd_choice : i == m_gd_row;
			std::string label, value;
			bool dim = false, warn = false;

			if (confirm)
			{
				const gd_choice c = choices[static_cast<size_t>(i)];
				label = localize(c == gd_choice::move ? "Move my game data" : c == gd_choice::empty ? "Start empty" : c == gd_choice::move_all ? "Move everything" :
					"Use the console's storage");
				const uint64_t bytes = c == gd_choice::move && !m_gd.missing ? m_gd.current_bytes : c == gd_choice::move_all ? m_gd.root_bytes : 0;
				value = bytes ? size_text(bytes) : std::string();
				dim = (c == gd_choice::move && (m_gd.missing || !gd_move_fits())) || (c == gd_choice::move_all && (!gd_all_fits() || !m_gd.root_why_not.empty()));
			}
			else if (rows[static_cast<size_t>(i)] < 0)
			{
				// (TB15: -2, Move everything that stopped)
				const bool all = rows[static_cast<size_t>(i)] == -2;
				label = localize(all ? "Resume moving everything" : "Resume the move");
				const std::string pending = all ? m_gd.pending_root_to : m_gd.pending_to;
				const auto to = std::find_if(m_gd.places.begin(), m_gd.places.end(), [&](const game_data_place& pl) { return (all ? pl.root_folder : pl.folder) == pending; });
				value = to != m_gd.places.end() ? game_data_place_name(*to) : pending;
			}
			else
			{
				const game_data_place& pl = m_gd.places[static_cast<size_t>(rows[static_cast<size_t>(i)])];
				label = game_data_place_name(pl);
				value = gd_place_value(pl);
				dim = !pl.current && (!pl.there || pl.kind == game_data_place::fs::fat32 || pl.kind == game_data_place::fs::readonly ||
					pl.kind == game_data_place::fs::unrecognised || gd_no_room(pl)); // (TB15.3: greyed with its reason, not left out)
				warn = (pl.current && m_gd.missing && !m_gd.root_missing) || (pl.root_here && m_gd.root_missing) || pl.kind == game_data_place::fs::exfat ||
					pl.kind == game_data_place::fs::fat32 || pl.kind == game_data_place::fs::unrecognised;
			}

			if (focused)
			{
				draw_page_focus(p, row);
			}

			p.text_mid(face::medium, p.fit(face::medium, label, 24.0f, inner * 0.52f), cx, row.cy(), 24.0f, dim ? k_text_lo : k_text_hi);
			p.text_mid(face::regular, p.fit(face::regular, value, 20.0f, inner * 0.46f), card.right() - 56.0f, row.cy(), 20.0f, warn ? k_amber : dim ? k_text_lo : k_text_mid,
				align::right);
			y += row_h;
		}

		y += 34.0f;

		for (const std::string& line : body)
		{
			p.text_mid(face::regular, line, cx, y, 19.0f, k_text_lo);
			y += 29.0f;
		}

		p.pop_alpha();
	}

	// The card over everything (as the Delete Game page's): "TB10 is available: install now?", the build's notes, what happens; then the
	// installer starting, and PS5SX3 closing. Its buttons are in the hints' line.
	void ui::draw_update_card(painter& p, float a)
	{
		const float W = p.width();
		const float H = p.height();
		const lang_formats& f = formats(language());
		const float cw = 1000.0f;
		const float inner = cw - 112.0f;
		const bool ask = m_upd_step == upd_step::ask || (m_upd_step == upd_step::none && m_upd_card.target == 0.0f && !m_upd_latest.empty());
		const std::vector<std::string> notes = ask && !m_upd_notes.empty() ? p.wrap(face::regular, m_upd_notes, 19.0f, inner, 6) : std::vector<std::string>{};
		const std::vector<std::string> body = p.wrap(face::regular,
			localize(ask ? "PS5SX3 closes, and its installer downloads the new build, checks it, installs it and starts PS5SX3 again. Your games, saves and settings stay as they are." :
				m_upd_step == upd_step::starting ? "Starting the installer…" :
				"The installer is running. PS5SX3 closes now and starts again once the update is installed."),
			ask ? 19.0f : 22.0f, inner, 3);
		const float ch = 150.0f + 29.0f * static_cast<float>(notes.size()) + (notes.empty() ? 0.0f : 16.0f) + (ask ? 29.0f : 32.0f) * static_cast<float>(body.size()) + 40.0f;
		const rect card{W * 0.5f - cw * 0.5f, 300.0f + (1.0f - a) * 28.0f, cw, ch};
		const float cx = card.x + 56.0f;

		p.push_alpha(a);
		p.fill({0.0f, 0.0f, W, H}, 0.0f, color(0, 0, 0, 0.40f));
		p.shadow(card, 32.0f, 70.0f, color(0, 0, 0, 0.55f), 0.0f, 24.0f);
		p.fill(card, 32.0f, color(0.048f, 0.058f, 0.090f, 0.94f));
		p.gradient(card, 32.0f, color(1, 1, 1, 0.09f), color(1, 1, 1, 0.015f));
		p.outline(card, 32.0f, 1.5f, color(1, 1, 1, 0.15f));

		const std::string build = m_upd_latest.empty() ? std::string("?") : m_upd_latest;
		const std::string title = format_text(ask ? f.update_available : f.update_installing, build.c_str());
		p.text(face::display_semibold, p.fit(face::display_semibold, title, 40.0f, inner, -0.4f), cx, card.y + 92.0f, 40.0f, k_text_hi, align::left, -0.4f);
		float y = card.y + 146.0f;

		for (const std::string& line : notes)
		{
			p.text_mid(face::regular, line, cx, y, 19.0f, k_text_mid);
			y += 29.0f;
		}

		y += notes.empty() ? 0.0f : 16.0f;

		if (!ask)
		{
			const float sx = card.right() - 70.0f;
			p.arc(sx, y, 13.0f, 3.0f, 0.0f, 6.2831853f, color(1, 1, 1, 0.14f));
			p.arc(sx, y, 13.0f, 3.0f, m_time * 4.6f, 4.2f, color(1, 1, 1, 0.9f));
		}

		for (const std::string& line : body)
		{
			p.text_mid(ask ? face::regular : face::medium, line, cx, y, ask ? 19.0f : 22.0f, ask ? k_text_lo : k_text_hi);
			y += ask ? 29.0f : 32.0f;
		}

		p.pop_alpha();
	}

	void ui::draw_clock(painter& p, float a)
	{
		p.push_alpha(a);
		const int64_t seconds = ((m_now + m_clock_offset) % 86400 + 86400) % 86400;
		char buffer[24];
		const int hour = static_cast<int>(seconds / 3600);
		const int minute = static_cast<int>(seconds / 60 % 60);

		if (m_clock_12h)
		{
			std::snprintf(buffer, sizeof(buffer), "%d:%02d %s", (hour + 11) % 12 + 1, minute, hour < 12 ? "AM" : "PM");
		}
		else
		{
			std::snprintf(buffer, sizeof(buffer), "%02d:%02d", hour, minute);
		}

		p.text_mid(face::medium, buffer, p.width() - k_margin, 72.0f, 25.0f, k_text_hi, align::right, 0.6f);
		p.pop_alpha();
	}

	void ui::draw(painter& p, background& bg)
	{
		m_width = p.width();
		update_background(m_dt);

		// The background.
		const float screen_aspect = p.width() / p.height();
		const float zoom = 1.075f + 0.02f * std::sin(m_time * 0.11f);
		const float pan_x = 0.55f * std::sin(m_time * 0.07f);
		const float pan_y = 0.35f * std::cos(m_time * 0.05f);
		cover_xf(m_bg_a.aspect, screen_aspect, zoom, pan_x, pan_y, bg.a_xf);
		cover_xf(m_bg_b.aspect, screen_aspect, zoom, pan_x, pan_y, bg.b_xf);
		bg.a_sharp = m_bg_a.sharp ? m_bg_a.sharp : m_bg_a.blur;
		bg.a_blur = m_bg_a.blur;
		bg.b_sharp = m_bg_b.sharp ? m_bg_b.sharp : m_bg_b.blur;
		bg.b_blur = m_bg_b.blur;
		bg.mix_b = saturate(m_bg_mix.x);
		bg.blur = saturate(m_bg_blur.x);
		bg.dim = saturate(m_bg_dim.x);
		bg.accent[0] = m_accent.r;
		bg.accent[1] = m_accent.g;
		bg.accent[2] = m_accent.b;
		bg.accent[3] = 0.20f + 0.08f * (1.0f - bg.blur);
		bg.exposure = 0.92f;
		bg.saturation = 0.94f;
		bg.time = m_time;
		bg.glow_y = 0.80f;

		// The XMB's background (shaders/bg.frag): the theme's colour and its wave, still or drifting; a focused game's own picture comes in
		// behind it after a moment when "Game backgrounds" is on, and while a game starts.
		color centre, wave;
		theme_colors(centre, wave);
		const bool game_bg = setting_value("game_bg", "off") == "on";
		const float want_art = m_mode == mode::launching ? 1.0f : game_bg && selected_game() >= 0 && m_focus_time > 0.6f ? 1.0f : 0.0f;
		m_art_show += (want_art - m_art_show) * (1.0f - std::exp(-m_dt * 4.0f));
		bg.theme[0] = centre.r;
		bg.theme[1] = centre.g;
		bg.theme[2] = centre.b;
		bg.theme[3] = 1.0f;
		bg.accent[0] = wave.r;
		bg.accent[1] = wave.g;
		bg.accent[2] = wave.b;
		bg.accent[3] = 0.62f;
		bg.scrim[0] = m_art_show;
		bg.scrim[3] = 0.22f;
		bg.blur = std::max(bg.blur, 0.45f);
		bg.time = setting_value("wave", "on") == "still" ? 3.0f : m_time;

		const float launch = saturate(m_launch.x);
		const float install = saturate(m_install_fade.x);
		const float ui_alpha = smoothstep(0.0f, 1.0f, m_intro) * (1.0f - smoothstep(0.0f, 0.42f, launch));
		const float rpcn = saturate(m_rpcn_page.x);
		const float friends_page = saturate(m_fp_page.x); // PS5SX3 friends
		const float sheets = saturate(std::max({m_sheet.x, m_trophy_sheet.x, m_folders_page.x, m_patch_sheet.x, m_un_sheet.x, m_pm_sheet.x, rpcn, friends_page}));
		const float under = (1.0f - sheets) * (1.0f - install); // the XMB goes while a page comes in; the package panel hides the rest

		if (ui_alpha > 0.002f)
		{
			// The XMB (2026-10-17): it replaces the tabs, the hero and the rail; the settings page is its Settings column. TB8: the RPCN
			// account page slides in over it and out again as the other pages do (it took the XMB's place at once).
			if (under > 0.003f)
			{
				draw_xmb(p, ui_alpha * under);
				draw_side(p, ui_alpha * under);
			}

			if (rpcn > 0.003f)
			{
				draw_rpcn(p, ui_alpha * (1.0f - install));
			}

			if (friends_page > 0.003f)
			{
				p.push_alpha(ui_alpha * (1.0f - install));
				draw_friends_page(p, friends_page); // PS5SX3 friends
				p.pop_alpha();
			}

			draw_hints(p, ui_alpha * (1.0f - install));
			draw_socials(p, ui_alpha * (1.0f - install));
		}

		if (m_sheet.x > 0.003f)
		{
			draw_options(p, m_sheet.x);
		}

		if (m_trophy_sheet.x > 0.003f)
		{
			draw_trophies(p, m_trophy_sheet.x);
		}

		if (m_folders_page.x > 0.003f)
		{
			draw_folders(p, m_folders_page.x);
		}

		if (m_patch_sheet.x > 0.003f)
		{
			draw_patches(p, m_patch_sheet.x);
		}

		if (m_pm_sheet.x > 0.003f)
		{
			draw_padmap(p, m_pm_sheet.x); // TB21
		}

		if (m_un_sheet.x > 0.003f)
		{
			draw_uninstall(p, m_un_sheet.x);
		}

		if (launch > 0.01f)
		{
			draw_launch(p, launch);
		}

		// The clock on every page as on the PS3 (over a page's column), and while a game starts.
		if (const float clock_a = std::max(ui_alpha, smoothstep(0.30f, 0.85f, launch)) * (1.0f - install); clock_a > 0.002f)
		{
			draw_clock(p, clock_a);
		}

		if (install > 0.003f)
		{
			draw_install(p, install);
		}

		if (m_upd_card.x > 0.003f)
		{
			draw_update_card(p, saturate(m_upd_card.x));
		}

		if (m_rst_card.x > 0.003f)
		{
			draw_restore_card(p, saturate(m_rst_card.x));
		}

		if (m_cc_card.x > 0.003f)
		{
			draw_cache_card(p, saturate(m_cc_card.x));
		}

		if (m_vc_card.x > 0.003f)
		{
			draw_version_card(p, saturate(m_vc_card.x));
		}

		if (m_gd_card.x > 0.003f)
		{
			draw_game_data_card(p, saturate(m_gd_card.x));
		}

		if (m_toast_time > 0.0f && !m_toast.empty())
		{
			// The XMB's notification (2026-10-17): a card at the top right under the clock, as the PS3 showed them (not over the items
			// above the categories), its picture in the theme's colour. In over its first 0.15 s, sliding in from the right; out over its
			// last 0.35 s. (TB9: four lines at most: why a game did not start and what to do takes three or four in some languages.)
			const float a = std::min(saturate(m_toast_time / 0.35f), saturate((m_toast_total - m_toast_time) / 0.15f));
			const std::vector<std::string> lines = p.wrap(face::medium, m_toast, 20.0f, 560.0f, 4);
			float text_w = 0.0f;

			for (const std::string& line : lines)
			{
				text_w = std::max(text_w, p.measure(face::medium, line, 20.0f));
			}

			const float w = 22.0f + 44.0f + 18.0f + text_w + 28.0f;
			const float h = std::max(80.0f, 34.0f + 28.0f * static_cast<float>(lines.size()));
			const float slide = (1.0f - smoothstep(0.0f, 1.0f, saturate(a))) * 24.0f;
			const rect r{p.width() - k_margin - w + slide, 112.0f, w, h};
			color centre, wave;
			theme_colors(centre, wave);
			p.push_alpha(saturate(a));
			p.shadow(r, 16.0f, 40.0f, color(0, 0, 0, 0.35f), 0.0f, 16.0f);
			p.fill(r, 16.0f, color(0.078f, 0.086f, 0.106f, 0.90f));
			p.outline(r, 16.0f, 1.0f, color(1, 1, 1, 0.14f));
			const rect tile{r.x + 22.0f, r.cy() - 22.0f, 44.0f, 44.0f};

			if (!m_toast_avatar.empty())
			{
				draw_avatar(p, m_toast_avatar, tile, 0.0f, -1); // PS5SX3 friends: the friend's picture
			}
			else
			{
				p.fill(tile, 10.0f, mix(centre, k_white, 0.18f));
				draw_xmb_icon(p, xi_info, tile.cx(), tile.cy(), 26.0f, color(0.957f, 0.965f, 0.98f, 1.0f));
			}
			float ty = r.cy() - 14.0f * static_cast<float>(std::max<size_t>(lines.size(), 1) - 1);

			for (const std::string& line : lines)
			{
				p.text_mid(face::medium, line, tile.right() + 18.0f, ty, 20.0f, k_text_hi);
				ty += 28.0f;
			}

			p.pop_alpha();
		}
	}
}
