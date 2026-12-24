// RPCS3-PS5 launcher ("the shelf"): deleting a game of the library (PS5SX3 TB9, AI-assisted; the owner: "i want an option to uninstall games,
// from the xmb"). What deleting a game takes is worked out before anything goes (plan_uninstall: the shelf's Delete Game page shows it), and
// the deletion (run_uninstall) removes exactly what the plan names, after checking each path again:
//
//   - the game itself: an installed game's folder in dev_hdd0/game (PS5SX3 TB18.1: a PS1 Classic's too, whose path is its USRDIR/ISO.BIN.EDAT),
//     or the disc image or game folder the library found in a game folder (the person's own copy, on the console's storage or a USB drive);
//   - the title's folders of dev_hdd0/game: a disc game's dev_hdd0/game/<ID> (its updates and what the disc installed), the folders named
//     after its title ID (RPCS3's own rule for a title's data, rpcs3qt's game_list_actions), and game data (category GD) whose PARAM.SFO
//     names the title (what a game's first start installs, whatever its folder is called);
//   - its caches: RPCS3's (<cache>/<ID>/: the compiled PPU and SPU code, the shaders), its system caches on storage (dev_hdd1/caches/<ID>_*),
//     and the launcher's copies of its pictures;
//   - its save data (dev_hdd0/home/<user>/savedata/<ID>*), only when the person ticks it.
//
// Kept: trophies, licences (exdata .rap/.rif), the game's own settings (config/custom_configs) and patch choices (patch_config.yml), a PS1
// Classic's memory cards (dev_hdd0/savedata/vmc/<ID>_mc1.VM1 and _mc2.VM1: its saves stay, as the PS3 keeps them, for the game installed
// again); and, while another copy of the game is in the library (two dumps of one title ID), what the copies share: the title's folders of
// dev_hdd0/game, its caches and its save data.
//
// Nothing is deleted outside those places: a path must be one name in dev_hdd0/game, RPCS3's cache folder, dev_hdd1/caches, the save data
// folder or the launcher's pictures, or the exact path of the library's disc image or folder, inside one of the folders games are looked in
// with no symbolic link between the two. A path that holds or is one of the places kept (the root, its config folder, dev_hdd0, a game
// folder, ...) or lies in one kept whole (the config folder, the trophies, the licences, ...) is refused, and so is a folder another game of
// the library is in; RPCS3's root inside a folder kept whole (the title's folder holds it in the usual layout) is not kept whole with it, the
// rules above decide in it (PS5SX3 TB18.1). (Repeated slashes in the places and the game's paths count as one.) Symbolic links are removed themselves, never followed, and the deletion does not go into another drive mounted inside a folder.
// A game that is running is refused, and so is anything on a drive that cannot be written to (a USB drive that is read-only): before
// anything goes, every folder to change is asked whether it can be (access; on the console the platform layer's, which looks at the write
// bits only: a read-only drive shows at the first file instead). The game itself goes first and the deletion stops at the first error, so a
// game that cannot go leaves everything else in place.
//
// PS5SX3 TB18.1: what an entry is (a file, a folder, a link) is not asked of lstat() alone. In the title on the console lstat() fails (EPERM or
// EACCES: in the reports of TB11-TB18 no Delete Game plan had a single path, and the game was refused with "The launcher is not allowed to
// change it.", or for one in a subfolder of a game folder "It is not in a place the launcher deletes from"), and so does realpath() (EPERM, in
// every report). Where lstat() does not answer: readdir()'s type for the entry (a walk's own; for a path of the plan, its folder's list), then
// stat(). A folder is one only when readdir() says so, or realpath() says it is where its folder lists it; a listed name stat() finds nothing
// behind is a dangling link; a link is removed itself. An entry nothing can tell refuses the plan (save data: left out) or stops the
// deletion: never followed.
//
// Plain C++ and POSIX calls the title can import (lstat, stat, realpath, opendir, unlink, rmdir, access): no RPCS3, no std::filesystem
// (libc++'s remove_all imports openat and unlinkat, which only libkernel_sys has on the console). tools/ps5/tests/test-uninstall-ps5.sh tests
// it on a fake library, also with the console's answers (uninstall_test below).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_library.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace shelf
{
	// Where a game's parts are, and what is never deleted (each folder with a trailing '/'; an empty one is not looked at).
	struct uninstall_places
	{
		std::string hdd0_game;             // RPCS3's dev_hdd0/game/
		std::string caches;                // RPCS3's cache folder: <ID>/ in it holds the title's PPU, SPU and shader caches
		std::string hdd1_caches;           // dev_hdd1/caches/: <ID>_<name>/ are the title's system caches
		std::string savedata;              // dev_hdd0/home/<user>/savedata/
		std::string pictures;              // the launcher's copies of the games' pictures (cache/launcher/art/)
		std::vector<std::string> game_dirs; // the folders games are looked for in: a disc image or game folder of the library is in one
		std::vector<std::string> keep;      // never deleted, and neither is a folder that holds one of them
		std::vector<std::string> keep_inside; // nothing in them is deleted (the config folder, the trophies, the licences, dev_flash, the title's folder)
		std::string root;                  // RPCS3's root: a keep_inside folder that holds it (the title's folder) keeps only what lies outside it
	};

	enum class uninstall_part : uint8_t
	{
		game,      // the game itself: its folder in dev_hdd0/game, or the disc image or game folder of the library
		updates,   // a disc game's dev_hdd0/game/<ID>: its updates and what the disc installed
		game_data, // the title's other folders of dev_hdd0/game (game data its first start installed, ...)
		caches,    // RPCS3's caches of the title, its system caches, the launcher's copies of its pictures
		saves,     // its save data: only when the person ticks it
	};

	struct uninstall_path
	{
		uninstall_part part = uninstall_part::game;
		std::string path;      // the file or folder, no trailing '/'
		uint64_t bytes = 0;    // the sizes of the files in it
		uint64_t entries = 0;  // files, links and folders in it, itself included
		bool link = false;     // a symbolic link: removed itself, never followed
	};

	// Where the person's own copy of a game is (a disc image or game folder of the library), for the page's words.
	enum class uninstall_storage : uint8_t
	{
		console, // the console's storage (/data, or anywhere else)
		usb,     // a USB drive (/mnt/usb0 to /mnt/usb7)
		ext,     // extended storage (/mnt/ext0)
	};

	struct uninstall_plan
	{
		std::string key;      // the game's (game_entry)
		std::string title;
		std::string title_id;
		std::string kind;     // "Installed", "Disc image" or "Game folder"
		std::vector<uninstall_path> paths; // in the order they are deleted: the game first, the saves last
		bool own_copy = false;             // the game is the person's disc image or folder (not an installation)
		uninstall_storage storage = uninstall_storage::console;
		bool shared = false;               // another copy of the game is in the library: the title's folders, caches and saves stay
		std::string refused;               // why it cannot be deleted (English, a text of the menu), or empty
		std::string refused_path;          // the path that is why, or empty

		uint64_t bytes(bool with_saves) const;
		uint64_t entries(bool with_saves) const;
		size_t count(uninstall_part part) const;
		uint64_t bytes_of(uninstall_part part) const;
	};

	// The reasons plan_uninstall and run_uninstall give (texts of the menu: the shelf shows them translated).
	namespace uninstall_reason
	{
		constexpr const char* running = "The game is running. Close it first.";
		constexpr const char* nothing = "Nothing of this game was found to delete.";
		constexpr const char* outside = "It is not in a place the launcher deletes from, so nothing is deleted.";
		constexpr const char* other_game = "Another game of the library is in its folder, so nothing is deleted.";
		constexpr const char* read_only = "The drive it is on is read-only.";
		constexpr const char* not_allowed = "The launcher is not allowed to change it.";
		constexpr const char* in_use = "It is in use.";
		constexpr const char* other_drive = "Another drive is mounted inside it.";
		constexpr const char* no_drive = "The drive did not answer. Is it still plugged in?";
		constexpr const char* failed = "It could not be deleted.";
	}

	// Works out what deleting `game` (one of `library`) takes. Reads the places (folders listed, sizes, PARAM.SFOs of dev_hdd0/game) and changes
	// nothing. `running`: the game runs now (the plan is refused). Stops early with no path in the plan when *cancel becomes true (the caller
	// drops it).
	uninstall_plan plan_uninstall(const game_entry& game, const std::vector<game_entry>& library, const uninstall_places& places, bool running,
		const std::atomic<bool>* cancel = nullptr);

	struct uninstall_progress
	{
		std::atomic<uint64_t> entries{0}; // removed so far (files, links, folders)
		std::atomic<uint64_t> bytes{0};   // what the files removed held
	};

	struct uninstall_result
	{
		bool done = false;           // everything planned went
		uint64_t files = 0;          // files and links removed
		uint64_t folders = 0;        // folders removed
		uint64_t bytes = 0;          // what the files held
		std::string error;           // why it stopped (English, a text of the menu: uninstall_reason), or empty
		std::string error_path;      // what could not be deleted
		int error_number = 0;        // errno of the call that failed, or 0
		std::vector<uninstall_path> removed; // the plan's paths that went whole
	};

	// Deletes what `plan` names, in its order (the saves only `with_saves`), each path checked again first; stops at the first error. `running`
	// is asked first: a game that runs is refused with nothing deleted. A refused plan deletes nothing.
	uninstall_result run_uninstall(const uninstall_plan& plan, bool with_saves, const uninstall_places& places, const std::function<bool()>& running,
		uninstall_progress* progress = nullptr);

	// What stays, for the log: "saves/trophies/licences/settings/patches" (and "/updates/game data/caches" for a copy that shares them).
	std::string uninstall_kept(const uninstall_plan& plan, bool with_saves);

	// A title ID the PS3 way (four capitals and five digits: BLUS30127): only such an ID names its folders and save data by its first nine
	// characters (a homebrew's "ABC" would name every folder starting with ABC).
	bool standard_title_id(const std::string& id);

	// A PARAM.SFO's CATEGORY and TITLE_ID (false when the file is not one).
	bool read_sfo_ids(const std::string& path, std::string& category, std::string& title_id);

	namespace uninstall_test
	{
		// The host test's stand-ins for what the title's calls do on the console (PS5SX3 TB18.1): lstat() failing (EPERM), readdir() without
		// types, realpath() failing (EPERM).
		enum : int { no_lstat = 1, unknown_dtype = 2, no_realpath = 4 };
		void set_flags(int flags);
	}

	// ---- PS5SX3 TB13: Restore recommended settings (Triangle on a game; Settings > System Settings for all games) ----
	//
	// A game with a configuration file of its own (one RPCS3's "Save custom configuration" wrote before TB13 with every setting in it, or one the
	// person wrote) has its recommended settings off. Restoring puts that file aside: config/custom_configs/config_<ID>.yml becomes
	// config_<ID>.yml.bak (an older .bak is replaced), and so does <game path>.yml, which RPCS3 reads first; the launcher writes the recommended
	// file at the game's next start. The launcher's own file goes aside the same way, with the changes saved in the game (shelf_merge.h). For all
	// games: every config_*.yml of the folder, and each game's <path>.yml. A folder is never moved (a link goes aside itself, its target is not
	// touched); nothing else is touched (the options chosen on the shelf, the patch choices).
	//
	// PS5SX3 TB13.1: which files those are, and whether one is "of the game's own" (the amber line, recommended settings off), is decided by
	// game_config_paths and own_configuration_file below, for the boot and for the restore alike, so the two can never disagree. TB13 checked the
	// files to move with lstat() + S_ISREG while the boot used stat(): on the console the restore found "no configuration file to put aside" for
	// inFamous (BCES00609) whose full config_BCES00609.yml the boot read (TB12 saw lstat-based checks fail for every file there too). No lstat
	// any more: a file is renamed, and one that is not there (ENOENT) is not an error.
	struct restore_result
	{
		std::vector<std::string> moved; // the files put aside (their paths before)
		std::string error_path;         // the first file that could not be, or empty
		int error_number = 0;           // its errno

		bool ok() const { return error_path.empty(); }
	};

	// The configuration files RPCS3 reads for a game, in its order: <game path>.yml (when there is a path), then
	// <custom_config_dir>/config_<ID>.yml (when there is a title ID without a slash).
	std::vector<std::string> game_config_paths(const std::string& custom_config_dir, const std::string& title_id, const std::string& game_path);

	// The game's configuration file of its own, which RPCS3 reads instead of the launcher's, or empty: the first of game_config_paths that is
	// there and not a folder (stat(), as the boot's fs::is_file), config_<ID>.yml only without the launcher's marker line at its start (a file
	// that cannot be read counts as the game's own).
	std::string own_configuration_file(const std::string& custom_config_dir, const std::string& title_id, const std::string& game_path);

	// Puts aside every file of game_config_paths; afterwards own_configuration_file must be empty, else that file is the error (EEXIST).
	restore_result restore_recommended(const std::string& custom_config_dir, const std::string& title_id, const std::string& game_path);
	restore_result restore_recommended_all(const std::string& custom_config_dir, const std::vector<std::string>& game_paths);
}
