// RPCS3-PS5 launcher ("the shelf"): the text of a game's custom configuration (config/custom_configs/config_<title ID>.yml) put together from its layers.
//
// From the weakest to the strongest: the settings RPCS3's config database recommends for the game (rpcs3/ps5/title/game_configs_wiki), the settings
// the title ships for it (game_configs), and the options chosen in the launcher (make_custom_config). A setting of a stronger layer replaces the same
// setting of a weaker one. The firmware libraries ("Core: Libraries Control") of the two files are not taken over: whether a game gets a library depends
// on the PS3 firmware and on the person's own lists, which the launcher knows (ps5_launcher_packages.cpp), so the one list a game gets is written
// by make_custom_config with the options.
//
// Nothing here reads a file: shelf_scan.cpp (apply_game_options) reads the texts and writes the result, and tools/ps5/tests/defaults tests this file as
// it ships (with yaml-cpp, the reader RPCS3 uses).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_state.h"

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace shelf
{
	struct merge_input
	{
		std::string wiki;                 // the text of the config database's file for the game, or empty
		std::string shipped;              // the text of the title's own file for the game, or empty
		std::string options;              // make_custom_config's text for the game (it starts with the marker line), or empty
		std::string changes;              // PS5SX3 TB13: the person's changes saved in the game (changes_of_config), or empty
		std::string wiki_name = "the config database's file";  // what a problem with the text is called
		std::string shipped_name = "the title's own file";
		std::vector<std::string> comments; // lines for the header, after the marker ("# " is added to a line that has none)
	};

	// The configuration the game gets: empty when there is nothing to write, otherwise the marker line, the header lines, and the merged settings. A
	// layer that is not a YAML map is left out, and `problems` says so (one line each). The text starts with the launcher's marker line (YAML::Emitter
	// writes no comments, and a file without the marker is taken for one the person wrote at the next boot: later options are then never applied, and
	// the file is never removed). With no wiki and no shipped text (and no changes) the options are kept as they are. PS5SX3 TB13: the person's
	// changes saved in the game (`changes`) go over the wiki's and the title's settings, the options over them, and the changes block ends the text.
	std::string merge_settings(const merge_input& in, std::vector<std::string>* problems = nullptr);

	// Whether the start of a custom configuration file is the launcher's marker line (a byte order mark in front of it is not: the file is then taken
	// for the person's own).
	bool is_launcher_config(std::string_view start);

	// ---- PS5SX3 TB13: the changes the person saves in the game ----
	//
	// RPCS3's home menu ("Save custom configuration") used to write every setting of the running game into config_<ID>.yml, without the launcher's
	// marker: the launcher then took the file for one the person wrote, and the recommended settings (and patches) were off for the game from then
	// on (God of War: Ascension, The Saboteur). On the PS5 build the save keeps only what the person changed in the game: the settings that differ
	// from what the game started with (RPCS3's g_backup_cfg: the launcher's file, the options, the boot's fixups). They go into the launcher's file
	// (so RPCS3 reads them at once, after a restart of the game too), over its settings, and again at its end as a block of comment lines:
	//
	//   # Your changes, saved in the game (...)
	//   #| Video:
	//   #|   Resolution Scale: 150
	//
	// which the launcher reads back the next time it writes the file (merge_input::changes): they go over the recommended settings, the options
	// chosen on the shelf over them. Restore recommended settings (the file goes to .bak) takes them away. A file without the marker (a full one
	// saved before TB13, or one the person wrote) is still the game's own and is saved as RPCS3 does.
	constexpr const char* changes_marker = "# Your changes, saved in the game";
	constexpr const char* changes_line_prefix = "#| ";

	// The settings of `now` (a configuration's text, g_cfg.to_string()) that are not in `started` or differ from it, as a configuration's text
	// (sections and sub-sections kept), or empty when none does. "Core: Libraries Control" is never one (the launcher decides the list), nor
	// "Video: Vblank NTSC Fixup" (set by the display's rate while the game runs), nor (PS5SX3 TB18) a "Video: Second Frame Limit" that is frame
	// generation's own hold (ps5::launcher::framegen_hold_limit: it sets it while it runs and puts the game's back when it goes off).
	std::string config_changes(const std::string& started, const std::string& now);

	// The changes block of a configuration file's text (the launcher's, or one the save wrote), as a configuration's text; empty without one, or
	// when the block is not a YAML map.
	std::string changes_of_config(std::string_view text);

	// `newer` over `older` (two texts of changes; a setting of both takes newer's value). Empty when both are.
	std::string put_changes_over(const std::string& older, const std::string& newer);

	// What the in-game save writes: `file` (the launcher's file the game started with, or empty when there was none) with `changes` over its
	// settings and its header kept, then the changes block. Starts with the launcher's marker line.
	std::string saved_in_game_config(const std::string& file, const std::string& changes);

	// What to do about the game's configuration file: `wanted_empty` is that there is nothing to write. A file that is there and not the launcher's is
	// the game's own (`own_file`): it is never replaced or removed. PS5SX3 TB9 (the owner: the shelf's choices win): the options chosen in the
	// launcher go over such a file in memory when the game boots (shelf_state.h, options_over_own_config), so they are in effect for it too, and the
	// person is no longer told at the start that they are not used.
	enum class config_action
	{
		none,
		write,
		remove,
	};

	struct config_decision
	{
		config_action action = config_action::none;
		bool own_file = false;
	};

	config_decision decide_config_write(bool file_exists, bool ours, bool wanted_empty);

	// PS5SX3 TB11: the settings a game needs to run, which a configuration file of the person's own does not take away (the way TB9's required
	// patches stay on). A setting of the title's own file for the game (rpcs3/ps5/title/game_configs) is one when its line ends with the comment
	// "# required":
	//
	//   Video:
	//     Driver Recovery Timeout: 30000000  # required
	//
	// God of War: Ascension lost its 30 s Driver Recovery Timeout to a file RPCS3's "Save custom configuration?" had written (1 s in it) and hung
	// at 7.5 minutes (TB10, BCES01741). The launcher hands these over before each launch (ps5_launcher.h, hand_over_own_config_options) and the
	// game's boots put them over whatever configuration RPCS3 read (ps5/platform/ps5_game_options.h), before the options chosen on the sheet: a
	// setting the person chose there is theirs (`chosen`, "Section/Key" as chosen_settings gives them, is left out here). Only settings of a
	// section ("Section:" at the start of a line, then the setting indented) are taken, and not "Core: Libraries Control"; a text the YAML reader
	// does not take as a map gives nothing.
	struct required_settings
	{
		std::string settings;           // a configuration's text ("Video:\n  Driver Recovery Timeout: 30000000\n"), or empty
		std::vector<std::string> words; // for the logs: "Driver Recovery Timeout 30000000"
		// PS5SX3 TB15.3: the same settings by path, with the values as the reader takes them ("Video/Frame limit" -> "30"), the way chosen_settings
		// gives the sheet's: a frame-rate patch whose settings say otherwise stays off for the game, as for an option chosen there
		// (ps5_launcher_defaults.cpp; GTA IV's required Frame limit 30 keeps its "Unlock FPS" off).
		std::map<std::string, std::string> values;

		bool empty() const { return settings.empty(); }
	};

	required_settings required_from_shipped(const std::string& shipped, const std::map<std::string, std::string>& chosen = {});

	// After 1.0 (AI-assisted): one setting of RPCS3's config database is required for every game it is recommended for: "Core: Accurate RSX
	// reservation access: true" (145 title IDs). With it the graphics thread's writes to the game's memory take the lock the SPUs' atomic writes
	// take; without it such a write can get lost, and a game that waits for it stands still (Alice: Madness Returns, config_BLES01265.yml).
	// In 1.0's reports 140 sessions on 76 consoles had lost it, by the game's "Recommended settings" switch, a configuration file of its own or
	// RPCS3's in-game menu. Without the ends that have another cause (the shader interpreter, SPU block size Giga, Portal 2's own freeze, crashes)
	// that is 12 freezes on 11 consoles, where the same games, versions and points of play with it give 4: 3.7 times as often (1.4 to 10.8).
	// Write Color Buffers, off in most of these too, is not it: with only that one off 1 freeze in 150 minutes, with only this one off 4 in 72,
	// with both off 39 in 491. It costs no speed. The switch keeps the other settings: turning them off made no clear difference (562 sessions),
	// but for Blur's and the two Street games', which their files mark.
	// Gives `shipped` with the setting as a "# required" line after it, for required_from_shipped; `shipped` as it is when it names the setting
	// itself, or when `database` (the config database's file for the game, or nothing) does not recommend it.
	std::string with_database_required(std::string shipped, const std::string& database);
}
