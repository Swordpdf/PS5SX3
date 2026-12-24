// RPCS3-PS5: trophies on the console. A PS3 game unlocks its trophies through RPCS3's sceNpTrophy, which keeps them in the game's
// trophy folder (dev_hdd0/home/<user>/trophy/<NP communication ID>_<nn>/TROPUSR.DAT) and asks the frontend to announce each one
// (TrophyNotificationBase). This is that frontend: a PS5 notification with the trophy's picture and the console's own trophy sound
// (ps5_toast.h), RPCS3's pop-up drawn in the game (rsx::overlays::trophy_notification), both, or nothing. The trophies stay RPCS3's:
// they are not PS5 trophies and never reach PSN.
//
// It also remembers which trophy sets each game registered (config/trophy_sets.txt), so that the launcher can show a game's
// trophies without asking the game.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_lang.h"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class TrophyNotificationBase;

namespace ps5::trophies
{
	// How an earned trophy is announced.
	enum class popups
	{
		system,  // a PS5 notification: the trophy's picture, its name, its grade, and the trophy sound (the platinum one for a platinum)
		overlay, // RPCS3's own pop-up, drawn into the game's picture (no sound: the console has no sound files for it)
		both,
		off,
	};

	// "system", "overlay", "both", "off" (the launcher's setting and ps5.yml's "Trophy Popups" use these words; "on" is "system").
	// False for anything else (popups is left as it was).
	bool parse_popups(std::string_view text, popups& out);
	const char* popups_name(popups p);

	// The setting, for the next trophies (any thread). The default is popups::system.
	void set_popups(popups p);
	popups get_popups();

	// The language of the notification's words: French or English (the launcher's language, or the console's).
	// The language of the PS5 notifications' words ("Gold trophy"): the menu's (or for a boot.txt run the console's). shelf/shelf_lang.h.
	void set_language(shelf::lang language);

	// The object RPCS3's g_emu_callbacks.get_trophy_notification_dialog hands out (ps5_callbacks.cpp).
	std::unique_ptr<TrophyNotificationBase> make_notification();

	// A game starts running (ps5_callbacks.cpp, on_run): no PS5 notification in its first seconds (the console showed the first ones
	// of a game without their pictures, PS5SX2 2026-10-05), and RPCS3's pop-ups start a new queue (the old game's may have been
	// destroyed before they took their turn, which would block the queue for good).
	void on_game_start();

	// sceNpTrophyRegisterContext installed a game's set (Emu/Cell/Modules/sceNpTrophy.cpp): remembered in config/trophy_sets.txt,
	// one "<title ID> <set>" line each ("BLES01807 NPWR03885_00"). Cheap when the line is there already.
	void remember_set(std::string_view title_id, std::string_view set_name);

	// What config/trophy_sets.txt says: title ID -> the sets it registered, in the order they were first seen.
	std::map<std::string, std::vector<std::string>> remembered_sets();

	// boot.txt "trophy-toast <set> <id>": announces a trophy of an installed set the way an unlock would, without unlocking it (to
	// see the notification on the TV). Returns false (and logs why) when the set or the trophy is not there.
	bool test_notification(const std::string& set_name, int trophy_id);
}

// For the core (sceNpTrophy.cpp, under RPCS3_PLATFORM_PS5): ps5::trophies::remember_set.
void ps5_trophy_set_registered(const std::string& title_id, const std::string& set_name);
