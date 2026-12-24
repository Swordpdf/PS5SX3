// RPCS3-PS5 launcher ("the shelf"): the recommended settings of a game, decided and described (see "recommended settings" in shelf_state.h).
//
// What is known to help a game comes in four parts that are on for every game until the person says otherwise: the settings of the config database and
// of the title's own files (layers), the PS3 firmware's video library for the games that need it (libs), RPCS3's patches for the game (patches), and the
// frame-rate patches with the Vblank Rate / Frame limit / Clocks scale they need (fps). The launcher decides before each launch which parts apply
// (decide_defaults); nothing here reads a file or knows RPCS3, so tools/ps5/tests/defaults tests it as it ships.
//
// The patches and the settings that go with a frame-rate patch are one thing: a frame-rate patch is on exactly when its settings are set (the engine sets
// them when the patch is applied, ps5/platform/ps5_patch_defaults.cpp), so `patches` and `fps` follow the same switches, and `fps` is never on without
// `patches`.
//
// PS5SX3 TB9: the patches a game needs to run (`required`, ps5/platform/ps5_patch_rows.h) are not a recommendation: no switch here turns them off,
// only the person's own switch for such a patch (the Patches pages, patch_config.yml). God of War: Ascension's TB8 runs with its Recommended settings
// off hung without its Disable MLAA patches.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_lang.h"
#include "shelf_state.h"

#include <cstddef>
#include <string>
#include <vector>

namespace shelf
{
	// What the launcher knows about the game and the person's switches.
	struct defaults_facts
	{
		bool has_title_id = true;   // a game without a title ID has no custom configuration and no patches
		bool game_off = false;      // the game's own switch: the first option of the sheet, "Recommended settings: Off"
		bool all_off = false;       // config/no-game-defaults.txt: nothing recommended for any game
		bool patches_off = false;   // config/no-default-patches.txt: no recommended patches (frame-rate ones included)
		bool fps_off = false;       // config/no-fps-defaults.txt: no frame-rate patches and none of their settings
		// The game has a configuration file the launcher did not write (RPCS3 reads it instead of the launcher's). None of the recommended settings go
		// over it; PS5SX3 TB9: the options the person chose do (shelf_state.h, options_over_own_config).
		bool own_config = false;
	};

	enum class defaults_off
	{
		none,         // on
		no_title_id,
		own_config,
		game,
		all,
	};

	struct defaults_plan
	{
		defaults_off off = defaults_off::none; // why everything is off, or none
		bool layers = false;                   // the config database's settings and the title's own go under the person's options
		bool libs = false;                     // the recommended firmware libraries (the launcher still asks whether the PS3 firmware has them)
		bool patches = false;                  // the recommended patches
		bool fps = false;                      // the frame-rate patches and their settings; never on without `patches`
		bool required = false;                 // the patches the game needs to run, on whatever the switches say (a game with a title ID)
		bool patches_switch = false;           // config/no-default-patches.txt did turn the patches off
		bool fps_switch = false;               // config/no-fps-defaults.txt did turn the frame-rate patches off
	};

	defaults_plan decide_defaults(const defaults_facts& facts);

	// A few words for the logs: "on", "off: the game's own switch (Recommended settings)", "on, without the recommended patches (config/no-default-patches.txt)".
	std::string defaults_words(const defaults_plan& plan);

	// What the options sheet says about the recommended settings of the focused game.
	struct defaults_info
	{
		defaults_off off = defaults_off::none;
		bool patches_switch = false;
		bool fps_switch = false;
		size_t fixes = 0;                       // the settings the config database's file and the title's own file hold for the game
		std::vector<std::string> libs;          // the firmware libraries the recommended settings would use for the game ("libvdec.sprx")
		bool libs_need_firmware = false;        // the game has one, and the PS3 firmware (or part of it) is missing
		size_t patches = 0;                     // the patches (not frame-rate ones) that are on for the game, distinct
		std::vector<std::string> fps_patches;   // the frame-rate patches that are on for the game ("Unlock FPS")
		std::string fps_change;                 // what they set: "Vblank Rate 60 -> 120; Frame limit 30 -> 60", or empty when they set nothing
		bool fps_left_out = false;              // a frame-rate patch stays off because the person's Frame rate limit contradicts its settings
		bool first_start = false;               // a firmware library is among them and has not been started for this game yet
	};

	// The line under the options sheet's title: "Recommended: 5 fixes, libvdec, 3 patches, frame rate: Unlock FPS (Vblank Rate 60 -> 120)", in the
	// menu's language (shelf_lang.h; the bool form: French or English).
	std::string defaults_line(const defaults_info& info, lang l);
	std::string defaults_line(const defaults_info& info, bool french);

	// The notice for the first start of a game with a recommended firmware library (a system notification shows it).
	std::string first_start_notice(lang l);
	std::string first_start_notice(bool french);
}
