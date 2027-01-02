// RPCS3-PS5: the patches that are on by default, as a list (game_patches/patch_defaults.tsv in the title) and how that list goes under RPCS3's patch
// configuration.
//
// RPCS3 turns a patch on only through <root>/config/patch_config.yml (hash > patch > game title > serial > app version > Enabled). The title ships
// RPCS3's patch database (game_patches/patch.yml) and a list of the patches that are on for a game unless the person says otherwise: tools/ps5/
// make-patch-defaults.py makes it from the database and tools/ps5/patch-policy.yml. This file reads the list and fills RPCS3's configuration map
// with it; the patch engine then reads the person's own patch_config.yml over it (Utilities/bin_patch.cpp, load_config), so an entry of the
// person's, true or false, always wins.
//
// A frame-rate patch (Unlock FPS, 60 FPS, ...) comes with the settings its Notes ask for (Vblank Rate, Frame limit, Clocks scale, Vblank NTSC Fixup):
// the "pairing". It is set when the patch is applied (ps5_patch_defaults.cpp), and a patch is only turned on here when nothing the person chose for the
// game (the options sheet's frame rate limit) disagrees with its pairing: a frame-rate patch without its pairing, or a pairing without its patch, does
// not happen.
//
// PS5SX3 TB9: a row can say that the game needs the patch to run ("required", the last column of PS5SX3's own list, ps5sx3_patch_defaults.tsv).
// Such a row stays in the patch configuration when the game's recommended patches are off (its Recommended settings switch, or a switch file):
// God of War: Ascension waits on its MLAA labels and does not get in without "Disable MLAA" (upstream RPCS3 issue #17179); its TB8 runs with the
// switch off hung with no patch applied (one console's five at the same frame each). Only the person's own switch for that patch in
// patch_config.yml turns it off.
//
// Nothing of the RPCS3 core but the patch engine's types (Utilities/bin_patch.h) is used here: tools/ps5/tests/patchdefaults tests this file as it
// ships. The file reading, the launcher's decision and the logging are in ps5_patch_defaults.cpp.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Utilities/bin_patch.h"

#include <cstddef>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::patchdefaults
{
	// One setting of a pairing: section "Video", key "Vblank Rate", value "120" (as RPCS3's configuration spells it).
	struct setting
	{
		std::string section;
		std::string key;
		std::string value;

		std::string path() const { return section + "/" + key; } // "Video/Vblank Rate"
	};

	// One patch for one game and app version: the keys of RPCS3's patch_config.yml, the patch's kind, and the pairing of a frame-rate patch.
	struct row
	{
		std::string hash;     // "PPU-83681f6110d33442329073b72b8dc88a2f677172" (the executable, an SPU program, a library or an overlay)
		std::string name;     // the patch's name ("Skip Intro Videos")
		std::string title;    // the game's title as the patch database has it ("Demon's Souls"); "All" for the patches of every game
		std::string serial;   // "BLUS30443", or "All"
		std::string version;  // "01.00", or "All"
		std::string kind;     // the policy's kind of the patch: "fps" for a frame-rate patch, else "fix", "visual", "skip", "res", ...
		std::vector<setting> pairing; // the settings a frame-rate patch needs; empty for the others and for a frame-rate patch that asks for none
		bool required = false; // PS5SX3 TB9: the game needs it to run; on even when the plan's recommended patches are off (never a frame-rate patch)

		bool frame_rate() const { return kind == "fps"; }
	};

	struct list
	{
		std::vector<row> rows;     // the rows kept (all of them, or the ones of one game and of every game)
		std::string database;      // the sha256 of the patch database the list was made from, as its header says ("" when it does not)
		std::string profile;       // "recommended"
		size_t declared = 0;       // the rows the header says the list holds (0: it says nothing)
		size_t total = 0;          // the rows the text holds
		size_t bad = 0;            // lines that are neither a comment nor a row
	};

	// Reads the text of a list. With `only_serial` only the rows of that game and the rows for every game ("All") are kept (the others are counted).
	// A line has 6, 7 or 8 fields (hash, patch, title, serial, app version, kind, the pairing 'Video/Vblank Rate=120;Core/Clocks scale=100' or '-',
	// and "required" or '-'). A frame-rate row marked required is not a row: the plan that keeps only the required rows sets no pairing.
	list parse(std::string_view text, std::string_view only_serial = {});

	// PS5SX3's own list (ps5sx3_patch_defaults.tsv) after the database's (patch_defaults.tsv): a row of it for a patch the database's list holds
	// too (the same hash, patch, game, serial and version) is that row, marked required when it says so (the database's patches are marked
	// required this way; the generated list stays what RPCS3's database and the policy give); the others are added after the database's rows.
	void merge_own(std::vector<row>& rows, const std::vector<row>& own);

	// "Video/Vblank Rate=120;Video/Frame limit=Off" as settings. False when it is not one (a part without '/' and '=' or with an empty name or value).
	bool parse_pairing(std::string_view text, std::vector<setting>& out);

	// The settings the person chose for the game in the options sheet, by path ("Video/Frame limit" -> "30").
	using chosen_settings = std::map<std::string, std::string>;

	// A row may be on when no setting of its pairing is one the person chose another value for.
	bool compatible(const row& r, const chosen_settings& chosen);

	// The rows a plan lets be on: all of them, or all but the frame-rate ones (config/no-fps-defaults.txt: a frame-rate patch and its settings go
	// together, so the patches are left out as well as the settings), and of those the rows whose settings are set when their patch is applied.
	std::vector<row> usable_rows(const std::vector<row>& rows, bool frame_rate);
	std::vector<row> pairable_rows(const std::vector<row>& usable);

	// PS5SX3 TB9: the rows a game needs to run, and the rows a plan puts into the patch configuration: the usable ones while its recommended
	// patches are on, else the required ones when the plan keeps them (`required`: a launch of a game with a title ID, whatever its switches say,
	// and a boot.txt run), else none.
	std::vector<row> required_rows(const std::vector<row>& rows);
	std::vector<row> plan_rows(const std::vector<row>& rows, bool on, bool frame_rate, bool required);

	// The app versions the required rows of the game with `serial` are for (not the rows for every game), sorted. When the version that runs is not
	// one of them, the game runs without the patches it needs that are its own: the log names the versions that have them (God of War: Ascension's
	// discs at 01.00 have no Disable MLAA in RPCS3's database; its update has).
	std::vector<std::string> required_versions(const std::vector<row>& rows, std::string_view serial);

	// PS5SX3 TB13: an executable of the game with `serial` at `version` has loaded, with `spu_images` SPU programs inside it, and `required_applied`
	// patches it needs to run were applied while it loaded (its own and the ones for every game, an SPU program's). The versions to name to the
	// person when that version runs without any patch it needs: the game has required rows of its own, none is for this version, and nothing
	// required went in, in an executable that carries SPU programs (an update's EBOOT.BIN that only starts the game's real executable carries
	// none and is not the game). Empty: nothing to say. God of War: Ascension's updates 01.05, 01.07 and 01.09 (TB3-TB12 reports: 49 of 61
	// sessions hung on the MLAA labels; their GOWA.SELF has no Disable MLAA in RPCS3's database and its MLAA SPU program is another build, which
	// the SPU patches do not match), while 01.00, 01.06, 01.08, 01.10 and 01.11 get the SPU program's patch and run.
	std::vector<std::string> missing_required(const std::vector<row>& rows, std::string_view serial, std::string_view version, size_t required_applied,
		size_t spu_images);

	// PS5SX3 TB22: the notification for a game whose version that loaded has none of the game's own required patches while a patch for every game
	// went in (`versions`: required_versions for its serial): until TB21 only the log said so. TB20-TB21 reports: all 20 of God of War: Ascension's
	// MoveLocalMemory traps were at 01.00-01.11 (01.00 x11: mostly the first start from the disc, whose update waits for that start; 01.05-01.11:
	// versions chosen on the shelf or reached by an update pass a launch stopped), where its eviction guard (01.12) is not. Empty message: nothing
	// to say (the version is one of them, a row is for every version, or there are none).
	struct version_note
	{
		std::string message;     // the first line: "<title> <version>: update it to <latest>"
		std::string sub_message; // the line under it
	};
	version_note old_version_note(std::string_view title, std::string_view version, const std::vector<std::string>& versions);

	// PS5SX3 TB22: the patches an executable gets as it loads (rpcs3/Emu/Cell/PPUModule.cpp: the executable's own and the SPU programs' inside
	// it). A normal boot: every patch that is on. A boot from a savestate: RPCS3 applies none (the savestate's memory is the game's as it was
	// saved, with the patches it had then); with ps5.yml "Savestate Patches" every one that is on (m56); without it, since TB22, the rows the game
	// needs to run (required). A savestate made before those shipped, or with them off, has none of them in its memory: TB20-TB21 reports, God of
	// War: Ascension 01.12 trapped on "MoveLocalMemory dst offset error" in 2 of its 9 boots from a savestate, 0 of its 613 normal boots (the
	// guard is a required row). Writing a patch's words again into a savestate that has them changes nothing; a calloc patch gets a new code cave
	// and the old one is no longer reached.
	enum class load_patches
	{
		all,      // every patch that is on
		required, // only the ones a row of the list marks required (and that are on: the person's own switch still turns one off)
	};

	constexpr load_patches patches_at_load(bool from_savestate, bool savestate_patches)
	{
		return from_savestate && !savestate_patches ? load_patches::required : load_patches::all;
	}

	// Whether a patch that is on goes in under `which`; `listed` is its row in the list (find_row), null for a patch the list does not name.
	inline bool applies_at_load(load_patches which, const row* listed)
	{
		return which == load_patches::all || (listed && listed->required);
	}

	// PS5SX3 (AI-assisted): whether a program's memory has everything the patch writes: a savestate's game then runs with it, although nothing was
	// applied. `at` gives the bytes at an address, null where the program has none (they do not count). The values at fixed places decide: a patch's
	// code of its own (calloc) can be anywhere and its jumps are not in the game's memory, so they are passed over. False when there is no value to go
	// by, and for a patch with a text or a file.
	bool in_memory(const patch_engine::patch_info& patch, const std::function<const u8*(u32 address, u32 size)>& at);

	// PS5SX3 (AI-assisted): the program's code at the places a patch changes, for the log: a line a place, "0x0098ef1c: <12 words> [<the word there>]
	// <12 words>". `at` as above, asked before anything is written. `said` has the places of this program with a line: one less than 9 words from
	// them gets none. At most 4 lines a patch and 16 a program.
	std::vector<std::string> code_lines(const patch_engine::patch_info& patch, const std::function<const u8*(u32 address, u32 size)>& at, std::vector<u32>& said);

	// Turns on, in RPCS3's patch configuration, every patch the rows name (a row for a patch the person's file says nothing about is the default), except the
	// rows whose pairing disagrees with `chosen` (they are listed in `left_out` when it is given). Returns the rows put in.
	size_t fill(patch_engine::patch_map& config_map, const std::vector<row>& rows, const chosen_settings& chosen = {}, std::vector<const row*>* left_out = nullptr);

	// The row for a patch that is about to be applied, for the game with `serial` and `version` (the serial and the version of the row may be "All").
	// Null when the list has none. The most specific row wins: the serial first, then the version.
	const row* find_row(const std::vector<row>& rows, std::string_view hash, std::string_view name, std::string_view serial, std::string_view version);

	// PS5SX3 TB19.4: the frame-rate row a game can borrow from another disc of the same executable. RPCS3's patch engine runs a patch only for the
	// serials and versions its entry lists, and a patch is keyed by the executable's hash, so a release the database leaves out runs the very same
	// code at 30 fps (TB13-TB19 reports: Alice: Madness Returns BLUS30607 on 23 consoles, Dante's Inferno BLES00714 on 16, Fallout 3 GOTY
	// BLES00738/40/41, Skyrim BLES01330, ...). `rows` are the list's frame-rate rows of every game; the row is one for this hash and patch name (not
	// one for every game), the ones for the same app version first; when they disagree on their settings there is none to borrow (which would be a
	// guess), nor when the person chose a setting the pairing contradicts. The patch engine asks only for a game its entry does not list at all
	// (Utilities/bin_patch.cpp): a serial the database names keeps the policy's decision (a patch held back for it stays off).
	const row* borrow_row(const std::vector<row>& rows, std::string_view hash, std::string_view name, std::string_view version, const chosen_settings& chosen = {});

	// What the rows hold for the game with `serial` (the rows for every game are not counted).
	struct summary
	{
		size_t rows = 0;
		std::vector<std::string> names;      // distinct patches that are not frame-rate patches, in the order of the list
		std::vector<std::string> fps_names;  // distinct frame-rate patches, in the order of the list
		std::vector<std::string> versions;   // distinct app versions, sorted
	};

	summary summarize(const std::vector<row>& rows, std::string_view serial);

	// PS5SX3 TB18.1: a frame-rate patch of a game and the app versions its rows are for: the launcher's updates stop at the last version one fits
	// (shelf/shelf_versions.h, decide_update_hold: Dark Souls BLES01402's "Unlock FPS" is for 01.00 only, and 1.09 runs at 30).
	struct frame_rate_fit
	{
		std::string name;                  // "Unlock FPS"
		std::vector<std::string> versions; // "01.00", sorted, each once; "All" when a row is for every version
	};

	// The frame-rate patches the rows turn on for the game with `serial` (its own rows, not the ones for every game), each once in the order of the
	// list, and of each the versions whose row agrees with `chosen` (compatible: a row whose settings the person contradicts is not turned on).
	std::vector<frame_rate_fit> frame_rate_fits(const std::vector<row>& rows, std::string_view serial, const chosen_settings& chosen = {});

	// The first 8 characters of a sha256 ("7a23a452"), for a log line.
	std::string short_sha(const std::string& sha256);

	// "Vblank Rate 60 -> 120; Frame limit Auto -> Off" for the settings of a pairing and the values they replace (`old_values` by path; a setting that has
	// none is shown as "?"): the words of the logs and of the custom configuration's header.
	std::string describe_change(const std::vector<setting>& pairing, const std::map<std::string, std::string>& old_values);
}
