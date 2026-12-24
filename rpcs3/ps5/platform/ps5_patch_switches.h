// RPCS3-PS5 (PS5SX3 TB8, AI-assisted): a game's patches and their switches in config/patch_config.yml. The home menu's Game Patches page
// (ps5_patch_menu.h) lists the running game's, found by its executable's hash; the shelf's Patches page (the owner, 2026-10-18: set a game's
// patches before starting it) lists a game's without it running, found by its serial and its version as installed (an update's when one is
// in dev_hdd0), under every hash they have. Both write the switches here.
//
// patch_config.yml is RPCS3's: <hash>: <patch>: <game title>: <serial>: <app version>: {Enabled: true|false, Configurable Values: ...}. A switch
// written here keeps what else the entry holds; "back to the recommended set" removes the person's Enabled (and a level it leaves empty), so
// the title's recommended patches (ps5_patch_defaults.h) decide again. The file is written whole through a pending file (renamed over it once
// whole), as patch_engine::save_config does.
//
// Nothing here needs RPCS3 running: tools/ps5/tests/test-patch-engine-ps5.sh tests it with RPCS3's own patch loader.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Utilities/bin_patch.h"

#include <string>
#include <vector>

namespace ps5::patchswitch
{
	// A patch's place in patch_config.yml.
	struct keys
	{
		std::string hash;        // "PPU-<sha1>" (or "<serial>-PPU-<sha1>", RPCS3's "alternative patch"), "SPU-...", ...
		std::string description; // the patch's name in its file
		std::string title;       // the game's name as the patch file has it
		std::string serial;      // the title ID, or "All"
		std::string version;     // the app version, or "All"
	};

	// Where `patch` matches a game: its title, serial and version keys (the most specific serial, then version, as the engine's apply() picks them)
	// and the file's own Enabled there; false when it is for other games. `any_serial` lets a patch for every game ("All") match (a running game's
	// executable is known; before it runs, only the patches that name the serial are the game's).
	bool find_keys(const patch_engine::patch_info& patch, const std::string& serial, const std::string& version, bool any_serial, keys& out, bool& enabled);

	// What `map` (patch_config.yml's layout, or a patch configuration) says of the patch at its keys; `known` false when it says nothing.
	bool switch_in(const patch_engine::patch_map& map, const keys& k, bool* known = nullptr);

	// A patch of a game for the shelf: one description, under every hash it has for the game's serial and version (an executable, an SPU program).
	struct game_patch
	{
		std::string description;
		std::string author;
		std::string notes;          // the first line of its notes
		std::string group;          // its patch group (only one of a group runs)
		std::vector<keys> places;
		bool on = false;            // as the game will boot: the person's switch, else the recommended set's
		bool recommended = false;   // in the recommended set for the game
		bool chosen = false;        // the person's patch_config.yml has a switch for it
		bool required = false;      // PS5SX3 TB9: the game needs it to run (in the recommended set even when the game's Recommended settings are off)
	};

	// The patches of `map` (patch files read with patch_engine::load) whose serials name `serial` and whose versions name `version` (or All), in name order.
	std::vector<game_patch> match(const patch_engine::patch_map& map, const std::string& serial, const std::string& version);

	// on, recommended and chosen, from the recommended set (`defaults`: a patch configuration patchdefaults::fill made for the game, empty when the
	// recommended patches are off for it) and the person's patch_config.yml (its text; empty when there is none). False with `error` when that
	// text is not YAML (then nothing of it counts). PS5SX3 TB9: `required` (a patch configuration of the game's required rows) gives `required`;
	// with the recommended patches off those rows are the whole recommended set.
	bool apply_state(std::vector<game_patch>& patches, const patch_engine::patch_map& defaults, const std::string& person_yaml, std::string& error,
		const patch_engine::patch_map& required = {});

	// patch_config.yml's text with the switches at `places` set to `on`, or (`back`) without the person's Enabled there. False with `error`, the text
	// unchanged, when it is not YAML.
	bool set_switches(std::string& yaml_text, const std::vector<keys>& places, bool on, bool back, std::string& error);

	// The same on config/patch_config.yml (patch_engine::get_patch_config_path()), written whole.
	bool write_switches(const std::vector<keys>& places, bool on, bool back, std::string& error);

	// The version a patch is matched against for a game as it is installed: an update's APP_VER when dev_hdd0/game/<ID>/ holds the game's update
	// with an executable (RPCS3 then boots the update; an installed game is that folder itself), else the game's own ("1.05" as the scan shows it
	// is "01.05" again).
	std::string installed_version(const std::string& game_version, bool installed_game, const std::string& hdd_title_id, const std::string& title_id,
		const std::string& hdd_app_version, bool hdd_executable);
}
