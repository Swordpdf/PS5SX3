// RPCS3-PS5 launcher ("the shelf"): a game's version (PS5SX3 TB15.3, AI-assisted; the owner: "can people select what update to be on for a
// game, we should add an option for that"). Battlefield 3 freezes in its intro at 1.00 and runs at 1.09, a frame-rate patch matches one
// version only, GTA IV's versions behave differently, and a player may want the disc's 1.00 back: Triangle on a game > Game version lists the
// game's own version (the disc's, or an installed game's first), every update Sony's update server lists for it, the ones downloaded or kept on
// the console, and which one is installed; choosing one puts the game on it and keeps it there (the version is "pinned": the automatic
// updates and the packages found in the game folders leave the game alone; "Newest" takes the pin off). PS5SX3 TB18.1: without a pin they
// still stop at the last version the game's frame-rate patch fits (decide_update_hold below); the rows say which versions the patch fits.
//
// How a version goes away, and why only some files move. PS3 updates are packages installed into dev_hdd0/game/<ID>/, one after the other
// (an update may hold only what changed since the one before), and RPCS3 boots a disc game's dev_hdd0 EBOOT.BIN once a PARAM.SFO of category
// GD is there. The same folder may also hold what is not an update: the disc's own packages (PS3_GAME/INSDIR, PKGDIR, PS3_EXTRA, installed
// at the disc's first start: 3 GB of base data for Gran Turismo 5), and data a game's installer writes into a folder of its own title ID. And
// an installed (PSN) game IS that folder: its update writes over the game's own files. So:
//
//   - every update installed from now on has its file list recorded ("lists/<version>.txt", read from the package before it installs), and
//     the files of the game it writes over (an install data file, an installed game's own file) are moved aside first, into "originals/"
//     (PARAM.SFO is copied: the install's version check reads the installed one). The record of the updates installed since the game had
//     none is "chain.txt"; it holds while the game's PARAM.SFO still says what the record expects.
//   - with that record, going back moves only the updates' files (the union of their lists) into "kept-<version>/" and the originals back:
//     the game is as it was before its first update, its own data in place. Coming back up to a kept version moves its files back (no
//     download); another version is installed from its packages (the ones up to it, oldest first, downloaded when not on the console).
//   - without it (the updates went in before this build, by the automatic updater or a .pkg), the update's files are not known: for a disc
//     game the whole folder goes into "kept-<version>/" and the disc's lock file with it, so that RPCS3 installs the disc's own packages again
//     at its next start from the disc (the lock is what says they are in). An installed game cannot go back that way (its folder is the game):
//     its older versions are offered only once a record holds.
//
// Nothing is deleted: the versions set aside stay in dev_hdd0/.ps5sx3-versions/<ID>/ (the same drive as dev_hdd0/game, so a version moves in
// one rename a file, and out of dev_hdd0/game so that the library does not take it for a game), the package markers of the versions set aside
// (config/packages/) go with them. Saves (dev_hdd0/home) and the title's other folders are never touched. The pin is the game's own file,
// config/game-versions/<ID>.txt.
//
// The decisions (the menu's rows, the plan of a change, the files of the records) are pure; the moves are plain C++ and POSIX calls (lstat,
// rename, mkdir, rmdir, opendir; a copy for PARAM.SFO): tools/ps5/tests/test-game-versions-ps5.sh tests both on a fake dev_hdd0. The program's
// part (RPCS3's folders, the update list, the downloads and installs, the log) is ps5/launcher/ps5_launcher_versions.cpp.
//
// PS5SX3 TB18.1: lstat() fails (ENOSYS) for every path in the title on the console: what is there is asked as ps5/filesystem/ps5_entry.h
// says (lstat() where it answers, else stat(); a folder is gone into only when it is no link). The test runs the moves that way too.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace shelf
{
	// ---- versions as text ----

	// "01.09" as a number (1.09), the whole text read as RPCS3 reads one; -1 for something that is not a version (or empty).
	double version_value(const std::string& v);

	// The same version ("1.09" and "01.09"); texts that are not versions are the same only as texts.
	bool same_version(const std::string& a, const std::string& b);

	// "01.09" is shown as "1.09".
	std::string version_shown(const std::string& v);

	// ---- the pin (config/game-versions/<ID>.txt) ----

	struct version_pin
	{
		bool set = false;    // a version was chosen for the game
		bool base = false;   // ... the game's own (the disc's, or an installed game's first)
		std::string version; // ... or this update's ("01.05")
	};

	// "pin base" or "pin 01.05"; lines starting with '#' and anything else are not looked at.
	version_pin parse_pin(const std::string& text);
	std::string format_pin(const version_pin& pin, const std::string& title_id, const std::string& title);

	// Whether an update of this version may go in for a game with this pin (the automatic updates, the packages found in folders): any
	// without a pin, none for a game kept at its own version, up to the pinned one otherwise.
	bool pin_allows(const version_pin& pin, const std::string& version);

	// ---- the frame-rate patch's hold (PS5SX3 TB18.1) ----
	//
	// The owner's DARK SOULS (BLES01402) ran its disc's 1.00 with its recommended frame-rate patch "Unlock FPS" at about 56 fps. At TB18's
	// first start the automatic updates put 1.06 to 1.09 in; RPCS3's patch database has that patch for 01.00 only (its notes: for the game
	// without updates), so it no longer applied and the game ran at 29. Now the automatic updates, and the updates found in the game folders,
	// do not take a game past the last version its frame-rate patch fits while the patch fits the version it runs now: they stop at the
	// newest version the patch fits (Dark Souls: none, it stays at 1.00). A version chosen on Triangle > Game version wins (a pin: the updates
	// follow it), and a game whose Recommended settings (or frame-rate patches) are off has no frame-rate patch on, so nothing holds it.
	// Choosing Newest there installs the updates anyway.

	// A frame-rate patch that is on for the game, with the app versions RPCS3's patch database has it for.
	struct fps_patch
	{
		std::string name;                  // "Unlock FPS"
		std::vector<std::string> versions; // "01.00"; "All" for every version
	};

	bool fps_patch_fits(const fps_patch& patch, const std::string& version);

	struct update_hold
	{
		bool held = false;             // the updates would take the game past the patch: they stop at `keep`
		std::string keep;              // the newest version the patch fits: the one the game runs now, or an update's
		std::string past;              // the version the updates would have taken it to ("01.09")
		std::string patch;             // the patch ("Unlock FPS")
		std::vector<std::string> fits; // the versions it fits ("01.00")
	};

	// `on`: the game's recommended frame-rate patches are on (its Recommended settings, the switch files, no configuration file of its own);
	// `patches`: the frame-rate patches on for it; `current`: the version it runs now (the disc's or the game's own, or the update installed);
	// `updates`: the versions the updates would install (any order). Held when a patch fits `current` and none fits the newest of `updates`
	// (another frame-rate patch made for that version keeps the game's frame rate); `keep` is then the newest of `current` and `updates` a patch fits.
	// PS5SX3 TB21 (AI-assisted): `needed`: the patches the game needs to run (the shipped lists' "required" rows that are on for it), with the
	// versions they are for. No hold when one of them fits the newest of `updates` and not `current`: a fix the game needs beats its frame rate.
	// God of War: Ascension at 1.04 (RPCS3's Unlock FPS fits 1.04 only, since TB21's 1.12 one is off by default) still goes to 1.12, where the
	// eviction guard is (the MoveLocalMemory trap: 68 of TB19.8's crash reports at 1.12, none in TB20's).
	update_hold decide_update_hold(bool on, const version_pin& pin, const std::vector<fps_patch>& patches, const std::string& current,
		const std::vector<std::string>& updates, const std::vector<fps_patch>& needed = {});

	// Whether an update of this version may go in under the hold: any without one, up to `keep` with one.
	bool hold_allows(const update_hold& hold, const std::string& version);

	// "1.00", "1.00 and 1.02", "1.00, 1.02 and 1.04" (the shelf's way: "01.00" is 1.00); "every version" for "All". For the log.
	std::string versions_words(const std::vector<std::string>& versions);

	// ---- the records (dev_hdd0/.ps5sx3-versions/<ID>/) ----

	// chain.txt: the updates installed since the game had none ("from base"), or since an unknown state ("from unknown": updates whose files
	// are not all known), and the APP_VER its PARAM.SFO had then ("base") and must have now ("expect"; "-": no PARAM.SFO). "trying": the update
	// that goes in after them; the line stays when that did not end well, for its next try.
	struct version_chain
	{
		bool from_base = false;
		std::string base = "-";
		std::string expect = "-";
		std::vector<std::string> versions; // oldest first
		std::string trying;
	};

	version_chain parse_chain(const std::string& text);
	std::string format_chain(const version_chain& chain, const std::string& title_id);

	// The record holds: it starts with the game as it was without updates and the PARAM.SFO is still what it expects.
	bool chain_holds(const version_chain& chain, const std::string& sfo_now);

	// lists/<version>.txt: what an update's package writes into dev_hdd0/game/<ID>/ (paths under it, as on the disk) and the game's own files it
	// wrote over (kept in originals/).
	struct version_files
	{
		std::string version;
		std::string content_id;
		std::vector<std::string> dirs;
		std::vector<std::string> files;
		std::vector<std::string> originals;
	};

	version_files parse_version_files(const std::string& text);
	std::string format_version_files(const version_files& list);

	// The files of these updates (each once), and their folders (deepest first: what may be removed once empty).
	std::vector<std::string> union_files(const std::vector<version_files>& lists);
	std::vector<std::string> union_dirs(const std::vector<version_files>& lists);

	// An update's list without the game's own files: what is there of the others after an install that did not go in is the update's.
	version_files without_originals(version_files list);

	// kept-<version>/version.txt: how a version was set aside ("files": the updates' files under game/; "folder": the whole folder as game/,
	// with the disc's lock files), and its version.
	struct kept_info
	{
		bool folder = false;
		std::string version;
	};

	kept_info parse_kept(const std::string& text);
	std::string format_kept(const kept_info& info);

	// ---- the menu (Triangle > Game version) ----

	// A version the menu can offer: from Sony's update list, a download kept in <root>/cache/updates/<ID>/, a version set aside.
	struct version_offer
	{
		std::string version;
		uint64_t bytes = 0;     // the package's size
		bool listed = false;    // on Sony's list (url, sha1 below)
		std::string url;
		std::string sha1;
		bool downloaded = false; // its package is on the console (`path`)
		std::string path;
		bool kept = false;       // set aside on the console (kept-<version>/)
		bool kept_folder = false; // ... as a whole folder (kept_info::folder)
		uint64_t kept_bytes = 0;
	};

	// What is known of the game when the menu opens.
	struct version_facts
	{
		std::string key;          // the game's (game_entry)
		std::string title;
		std::string title_id;
		bool disc = false;        // a disc game (image or folder): its updates are a GD folder over the disc; else an installed game
		bool disc_started = true; // a disc game's own install data is in (it was started from its disc once)
		std::string base_version; // the game's own version ("01.00"), or empty when not known
		std::string installed;    // the update installed now, or empty (the game's own version)
		bool tracked = false;     // the record holds (chain_holds): the updates' files are known
		version_pin pin;
		bool list_ok = false;     // Sony's update list was read
		std::string list_error;
		std::vector<version_offer> offers; // any order, each version once
		std::vector<fps_patch> fps; // PS5SX3 TB18.1: the frame-rate patches on for the game (none while its Recommended settings are off)
	};

	enum class version_row_kind : uint8_t
	{
		newest,  // "Newest (automatic updates)": no pin
		base,    // the game's own version
		version, // an update
	};

	struct version_row
	{
		version_row_kind kind = version_row_kind::version;
		std::string version;     // the version it is ("01.05"; for newest the newest known, for base the game's own), or empty
		bool installed = false;  // the game is at it now
		bool chosen = false;     // the pin says it (newest: no pin)
		bool kept = false;       // set aside on the console: back without a download
		bool downloaded = false; // its package is on the console
		uint64_t download_bytes = 0; // what choosing it downloads
		bool enabled = true;
		std::string why;         // why it cannot be chosen (a text of the menu), or empty
		std::string fps_patch;   // PS5SX3 TB18.1: the game's frame-rate patch that fits this version ("Unlock FPS": the row shows it), or empty
	};

	struct version_menu
	{
		std::string key;
		std::string title;
		std::string title_id;
		bool disc = false;
		std::string installed;   // as version_facts
		std::string base_version;
		std::vector<version_row> rows;
		std::string note;        // a line under the rows (a text of the menu), or empty
		std::string fps_note;    // PS5SX3 TB18.1: the frame-rate patch's line after it (a text of the menu: fps_held, fps_past), or empty
	};

	// The reasons and notes (texts of the menu: the shelf shows them translated).
	namespace version_reason
	{
		constexpr const char* start_disc_first = "Start the game from its disc once first: its own data goes in before any update.";
		constexpr const char* untracked_installed = "This update went in before PS5SX3 kept track of its files, so the game cannot go back to an older version. Install the game's package again for that.";
		constexpr const char* missing_update = "An update this version needs is not on Sony's server any more.";
		constexpr const char* no_list = "Sony's update server could not be reached: only the versions on the console are shown.";
		constexpr const char* no_updates = "Sony's update server lists no update for this game.";
		// PS5SX3 TB18.1: the game's frame-rate patch (its name is on the rows of the versions it fits)
		constexpr const char* fps_held = "The automatic updates keep this game at the last version its frame-rate patch fits (the rows with its name): past it, the patch does not apply. Choose Newest or another version to update it anyway.";
		constexpr const char* fps_past = "The game's frame-rate patch fits only the versions with its name: choose one to have the patch again. The version taken off stays on the console.";
	}

	version_menu build_version_menu(const version_facts& facts);

	// ---- the plan of a change ----

	enum class aside_how : uint8_t
	{
		none,   // nothing installed to set aside
		files,  // the updates' files (the record holds)
		folder, // the whole folder (a disc game without a record)
	};

	struct version_plan
	{
		bool newest = false;        // the pin goes (the row "Newest")
		version_pin pin;            // else the pin written
		std::string target;         // the version the game ends at (empty: its own)
		aside_how aside = aside_how::none;
		std::string aside_version;  // the version set aside (kept-<it>/)
		std::string restore;        // a kept version moved back, or empty
		std::vector<std::string> install; // the updates installed, oldest first
		uint64_t download_bytes = 0;
		bool pin_only = false;      // nothing to move or install
		std::string refused;        // why not (a text of the menu), or empty
	};

	version_plan plan_version(const version_facts& facts, const version_row& row);

	// ---- the moves (POSIX) ----

	struct move_result
	{
		bool ok = true;
		size_t files = 0;
		std::string error_path;
		int error_number = 0;
	};

	// Moves the listed files (paths under from_dir) that are there to the same paths under to_dir, making the folders; a file already at a
	// destination is an error (EEXIST). On an error the files moved are moved back.
	move_result move_listed(const std::string& from_dir, const std::vector<std::string>& files, const std::string& to_dir);

	// Moves every file (and link) under from_dir to the same path under to_dir; what is at a destination goes first to the same path under
	// displaced_dir (a name with ".<n>" after it when that is taken). The folders left empty under from_dir go, from_dir too.
	move_result move_tree(const std::string& from_dir, const std::string& to_dir, const std::string& displaced_dir);

	// Before an update installs over a game whose record holds: the game's own files the package writes over (`package_files` that are there
	// and not an update's, `update_files`) go into originals_dir, moved, or copied for the names in `copy_names` (PARAM.SFO). `kept` gets every
	// such file the package writes over that originals_dir holds (moved now, or before by an install that did not end).
	move_result keep_originals(const std::string& game_dir, const std::vector<std::string>& package_files, const std::set<std::string>& update_files,
		const std::string& originals_dir, const std::set<std::string>& copy_names, std::vector<std::string>& kept);

	// An install that did not go in: the originals it named go back over what it left.
	move_result put_back_originals(const std::string& game_dir, const std::vector<std::string>& kept, const std::string& originals_dir);

	// A game counts as the version its PARAM.SFO says, and that file is one of the first an update writes. keep_sfo() copies it (none: an empty
	// copy) before the update; put_back_sfo() ends an update that did not go in: when `sfo` is another one now (`changed`), the copy is renamed
	// over it (a full drive has no room for a new file; an empty copy: the update's own goes).
	bool keep_sfo(const std::string& sfo, const std::string& copy);
	bool put_back_sfo(const std::string& sfo, const std::string& copy, bool& changed);

	// rmdir() of the folders under dir that are (or become) empty, deepest first, and of dir itself when `self`. Never removes a file.
	void remove_empty_dirs(const std::string& dir, bool self);

	// Small helpers: a folder and its parents; a file's whole content (false when it cannot be read) and an atomic write (a .new then rename);
	// the files under a folder (paths under it, sorted) and their sizes.
	bool make_dirs(const std::string& dir);
	bool read_text(const std::string& path, std::string& out);
	bool write_text(const std::string& path, const std::string& text);
	std::vector<std::string> files_under(const std::string& dir, uint64_t* bytes = nullptr);
	bool path_exists(const std::string& path); // lstat where it answers, else stat (ps5_entry.h stat_of)
	bool is_dir(const std::string& path);      // stat
}
