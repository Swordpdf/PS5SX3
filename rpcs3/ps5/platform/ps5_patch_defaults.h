// RPCS3-PS5: the patch database the title ships (game_patches/patch.yml) and the patches that are on by default, frame-rate patches included.
//
// RPCS3's patch engine (Utilities/bin_patch.cpp) loads <root>/patches/patch.yml, imported_patch.yml and <title ID>_patch.yml for every game, and turns
// a patch on only when <root>/config/patch_config.yml says so. The title ships RPCS3's own database, unchanged, in /app0/game_patches/patch.yml
// and loads it after the person's files (a patch the person has in a file of theirs is theirs: RPCS3's own rule for the same patch in two files),
// and a list of the patches that are on for a game (game_patches/patch_defaults.tsv, ps5_patch_rows.h). The engine asks for them in four places, all
// inside `#ifdef RPCS3_PLATFORM_PS5` in Utilities/bin_patch.cpp:
//
//   load_config()            ps5_patch_defaults_fill: the list's patches for the running game are put in the patch configuration first, then the
//                            person's own patch_config.yml is read over them, so that its entries (Enabled: true or false) always win;
//   append_title_patches()   ps5_append_shipped_patches: loads the shipped database last, and after it PS5SX3's own patches (game_patches/
//                            ps5sx3_patches.yml: ones the database does not have, such as ARMSX3's GTA IV collision fix; their rows that are on
//                            by default are in ps5sx3_patch_defaults.tsv, read with the list). When the database cannot be read the logs and the
//                            session report say why, and the person is told once a run;
//   load()                   ps5_shipped_patch_quiet: the shipped database repeats most of what a person's own copy of RPCS3's file holds; each
//                            repetition is counted instead of logged (up to 2,218 lines in RPCS3.log, which a session report embeds);
//   apply()                  ps5_patch_applied: a patch was applied; when it is a frame-rate patch of the list its pairing (Vblank Rate, Frame limit,
//                            Clocks scale, Vblank NTSC Fixup) is set, over the game's other defaults. So the settings are set exactly when the patch
//                            runs (not for another version of the game, not when the person turned the patch off), and logged "old -> new". PS5SX3:
//                            each time a program with the patch is loaded to run; not when ppu_precompile only compiles it ahead.
//
// Whether the list is used for a game is decided by the launcher before the game boots (set_plan): not for a game with a configuration file of its own,
// not when the game's "Recommended settings" are off, not with config/no-game-defaults.txt, config/no-default-patches.txt (config/no-fps-defaults.txt:
// the frame-rate patches only). The patches and their pairing are one thing: both are off or both are on. So a frame-rate patch that only the person's
// own switch turned on (the list is off) brings its pairing too, but not over a setting that is not RPCS3's default. A boot.txt run has no launcher:
// ps5.yml's PS5/Recommended Patches (default false) decides.
//
// PS5SX3 TB9: the rows a game needs to run (marked "required" in ps5sx3_patch_defaults.tsv: God of War: Ascension's Disable MLAA, PPU and SPU) are
// put in whatever of the above holds, for a launch of a game with a title ID and for a boot.txt run (plan::required); only the person's own switch
// for such a patch in patch_config.yml (the Patches pages write it) turns it off. The logs say when one stays on, and when one is applied, with the
// recommended patches off; and when the version of the game that runs has none of its own required patches while other versions have (the game's
// update has them).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_patch_rows.h"

#include <cstddef>
#include <string>
#include <vector>

namespace ps5::patchdefaults
{
	// Where the title keeps them (/app0/game_patches/).
	std::string shipped_dir();
	std::string patch_file();   // patch.yml: RPCS3's database, as RPCS3 distributes it
	std::string list_file();    // patch_defaults.tsv: the patches that are on by default
	std::string own_patch_file(); // ps5sx3_patches.yml: PS5SX3's own patches (not in RPCS3's database)
	std::string own_list_file();  // ps5sx3_patch_defaults.tsv: the ones of them that are on by default

	// What was decided for the game about to boot (set before Emu.BootGame): whether the list's patches are on for it, whether the frame-rate patches (and so
	// their pairing) are among them, a few words for the logs ("on", "off: the game's own switch", ...), and the settings the person chose in the options
	// sheet (a frame-rate patch whose pairing they contradict stays off). Not remembered between games: the launcher sets it for each.
	struct plan
	{
		bool on = false;
		bool frame_rate = true;
		bool required = false; // PS5SX3 TB9: the rows the game needs to run go in when `on` is not (nothing decided: not even those)
		std::string words = "off: nothing decided (a run without the launcher)";
		chosen_settings chosen;
	};

	void set_plan(const plan& p);
	plan current_plan();

	// What the list holds for a game (the rows for its serial; the ones for every game are not counted), PS5SX3's own list merged in (merge_own:
	// its required marks on the database's rows). Reads the list files.
	struct game_patches
	{
		bool list_there = false;           // the title has the list
		std::string database;              // the sha256 of the database it was made from ("" when it does not say)
		std::vector<row> rows;             // the rows of the game (not the ones for every game)
	};

	game_patches patches_for(const std::string& serial);

	// The settings a frame-rate patch of a game is about to set, with the values they replace: for the launcher's header and its summary. `replaced` is
	// by path ("Video/Vblank Rate" -> the value the game has without the pairing).
	struct pairing_note
	{
		std::string patch;                  // "Unlock FPS"
		std::string version;                // the app version the row is for ("01.00"), "All"
		std::vector<setting> settings;
	};

	std::vector<pairing_note> pairings_of(const std::vector<row>& game_rows, const std::string& app_version);

	// What this run did, for the session report: "recommended patches on: 5 row(s) for BLUS30443; frame-rate pairing: Unlock FPS (Vblank Rate 60 -> 120)".
	std::string session_text();

	// The running RPCS3's value of a setting by path ("Video/Vblank Rate"), or an empty string when there is no such setting.
	std::string setting_value(const std::string& path);

	// RPCS3's own default of a setting by path (the value built into RPCS3, whatever config.yml says), or an empty string when there is no such setting.
	std::string setting_default(const std::string& path);

	// PS5SX3 TB8: a patch RPCS3 applied (to the game's executable, a library of it or an SPU program, as it loaded), as its "Applied patch" log line
	// names it, and whether it is one of the title's recommended patches for the game (TB9: and one the game needs to run).
	struct applied_patch
	{
		std::string hash;            // "PPU-a2c90aafce24744d5ac6da8ad009ce301458c8a7"
		std::string description;     // the patch's name ("Unlock FPS")
		std::string patch_version;   // its own version in its file ("1.0")
		bool recommended = false;
		bool required = false;
	};

	// PS5SX3 TB9: whether the running game needs the patch to run (a required row of the boot's lists for its serial and version): the home menu's
	// Game patches page says so.
	bool required_now(const std::string& hash, const std::string& description);

	// The patches applied since the last call, in their order (the frontend writes them into the session log at each boot, and those a library or a
	// restart applies later; ps5_main.cpp calls it once before a boot to forget an earlier boot's).
	std::vector<applied_patch> take_applied();

	// [{"name":"Unlock FPS","hash":"PPU-...","patch_version":"1.0","recommended":true}, ...]: the session log's "[PATCHES] applied:" line (docs/PS5_CHEATS.md).
	// A patch the game needs to run has "required":true after "recommended" (the key is left out for the others).
	std::string applied_json(const std::vector<applied_patch>& list);
}
