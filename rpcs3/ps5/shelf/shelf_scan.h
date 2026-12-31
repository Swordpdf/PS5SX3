// RPCS3-PS5 launcher ("the shelf"): looking for games. Disc images (.iso, with the .dkey or .key of a Redump image next to
// them), game folders (a disc's PS3_GAME folder, or a package's PARAM.SFO and USRDIR) and games installed on the console's
// hard disk (dev_hdd0/game/<ID>) are found and read with RPCS3's own readers (Loader/ISO, Loader/PSF): the title, ID, version,
// resolution and size, the trophy sets in its TROPDIR (and in its update's, dev_hdd0/game/<ID>/TROPDIR), and the pictures ICON0.PNG
// and PIC1.PNG, which are kept as files in the cache folder. What was read
// once is remembered (library.txt in the cache folder, by path, size and time), so a start with an unchanged library reads
// nothing. A game that RPCS3 cannot start as it is gets the reason (game_entry::problem), and the launcher does not start it: a disc
// image without the key that fits it; PS5SX3 TB9: a disc folder whose EBOOT.BIN is still encrypted,
// a PSN game without its licence (each game folder's and installed game's executable is looked at on every scan: its first KB). PS5SX3 TB18.1:
// an installed PS1 Classic (shelf_library.h, is_ps1_classic) is listed too, by its USRDIR/ISO.BIN.EDAT, which says the licence it needs.
// PS5SX3 TB23 (AI-assisted): a multi-game disc (a disc image or a disc folder with PS3_GM01, PS3_GM02, ... beside PS3_GAME, each with a
// PARAM.SFO: Fighting Edition, BLES02129; and the backups people make so) is one game for each of those folders, as the PS3 and RPCS3 list
// them: game_entry::game_dir names the folder (shelf_library.h). library.txt (5) remembers each by the image's path and its folder.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_image.h"
#include "shelf_library.h"
#include "shelf_state.h"

#include <atomic>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace shelf
{
	// PS5SX3 TB8: a folder that the title sees through another mount as well, as /app0 shows the title's own folder (nullfs: the folder's
	// inodes, but a device number of its own). A path under `shown` is the same file as the one under `real` (both with a trailing '/').
	struct folder_view
	{
		std::string shown; // "/app0/"
		std::string real;  // "/data/homebrew/PPSA99303/"
	};

	struct scan_config
	{
		std::vector<std::string> game_dirs; // where disc images and game folders are looked for (each with a trailing '/')
		std::vector<std::string> top_dirs;  // looked in after those, for what lies right in them only (a drive's top: not in its other folders)
		std::string installed_dir;          // dev_hdd0/game/ (with a trailing '/'), or empty
		std::string cache_dir;              // where the pictures and library.txt are kept (with a trailing '/')
		std::set<std::string> fresh_ids;    // title IDs read again even when remembered (a package or an update just changed them)
		std::vector<folder_view> views;     // folders seen through another mount too (a file there is the same file as the one it shows)
	};

	struct scan_report
	{
		size_t candidates = 0; // disc images and folders looked at
		size_t games = 0;      // what became an entry
		size_t read = 0;       // of those, read again
		size_t remembered = 0; // of those, taken from library.txt
		size_t rejected = 0;   // looked at, not a game (or unreadable)
		// ... the disc images among those, by file name: another console's, or damaged. When no game was found at all: then what else lies there
		// and may be meant as one, an archive or a file as large as a game. (AI-assisted)
		std::vector<std::string> unreadable_images;
		size_t duplicates = 0; // TB8: disc images and folders found a second time through another path (not looked at again)
		size_t folders_dropped = 0; // TB8: game folders that are a folder listed before (looked in once)
		double seconds = 0.0;
	};

	// PS5SX3 TB8: `dirs` without the folders that are one listed before them, in their order: the same folder whatever the path to it (stat's
	// device and inode, with the folder's size and time: a symbolic link, the same folder spelt in other capitals on a drive that ignores case,
	// a folder shown through another mount by `views`). A folder that cannot be looked at is kept as it is. `dropped` gets "<path> is <path>"
	// for each one left out. (Two spellings that differ only in a trailing '/' are one folder too.)
	std::vector<std::string> unique_folders(const std::vector<std::string>& dirs, const std::vector<folder_view>& views = {},
		std::vector<std::string>* dropped = nullptr);

	// Finds the games. Blocks (a scan of many large images over a slow disk can take a while: run it on a worker thread); stops
	// early, keeping what it found, when *cancel becomes true. Each disc image and game folder is listed once (TB8: testers saw games
	// twice): the game folders are looked in once each (unique_folders), and an image or folder found again through another path (a
	// folder inside another one that is listed too, a symbolic link) is left out, the first path found staying. Two different files with
	// one title ID (two dumps of a game) stay two games.
	std::vector<game_entry> scan_games(const scan_config& cfg, scan_report* report = nullptr, const std::atomic<bool>* cancel = nullptr);

	// What the file-name-safe form of a game's key is (for the picture files).
	std::string safe_file_name(const std::string& key);

	// PS5SX3 TB9: why RPCS3 refused to start a game, as far as its files say. RPCS3's own reason is a few words, which testers read as a broken game
	// and start it again (TB8: one disc folder whose EBOOT.BIN was still encrypted started 18 times, "did not boot: Invalid file or folder"; PSN
	// games without their licence, "Failed to decrypt content"; games that need a newer PS3 firmware, "Firmware is too old"). The scan marks the
	// first two before a start (game_entry::problem); a boot that fails anyway (a boot.txt line, a disc game's update) is explained here.
	enum class start_error
	{
		other,
		firmware_too_old, // game_boot_result::firmware_version
		decryption,       // game_boot_result::decryption_error
		invalid_file,     // game_boot_result::invalid_file_or_folder
		nothing_to_boot,  // game_boot_result::nothing_to_boot (PS5SX3 TB25)
	};

	struct start_failure
	{
		std::string problem; // for the person, in the words of game_entry::problem (English; the menu shows it in its language), or empty
		std::string log;     // what was found, for the log
	};

	// `path` as RPCS3 was given it (a game's folder, its EBOOT.BIN, a disc image); `installed_firmware` as utils::get_firmware_version() names
	// it. The firmware a game needs: PARAM.SFO's PS3_SYSTEM_VER, and its update's (dev_hdd0/game/<ID>) for a disc game that has one; the
	// licence: the one its executable's NPDRM layer needs (or its update's) when RPCS3 does not find its .rap; an invalid disc folder: its
	// EBOOT.BIN still encrypted. PS5SX3 TB25: "Nothing to boot": an install disc's image (or the disc) whose packages
	// went in, an install disc's folder, or a disc folder without its EBOOT.BIN. Empty when the files do not explain it.
	start_failure explain_start_failure(const std::string& path, start_error error, const std::string& installed_firmware);

	// A disc image that is not all there (shelf_image.h): whether `path` is one. An image as long as its disc costs one small read; the file table
	// is read only for a shorter one. (AI-assisted)
	image_shortage image_shortage_of(const std::string& path);

	// What the start of such an image says when it fails, in the words of game_entry::problem. (AI-assisted)
	std::string incomplete_image_problem(const image_shortage& shortage);

	// What the start of an encrypted disc image without its key says, and whether an image needs none: its PS3_GAME/USRDIR/EBOOT.BIN reads as a
	// program. (AI-assisted)
	extern const char* const k_problem_image_without_key;
	bool image_program_reads(const std::string& path);

	// What the start of a game says that is not there any more: the drive it was on is not connected, or its files were moved. (AI-assisted)
	extern const char* const k_problem_drive_gone;
	extern const char* const k_problem_files_gone;

	// What a start says whose game files RPCS3 could not read as a game, when nothing above explains it. (AI-assisted)
	extern const char* const k_problem_damaged;

	// PS5SX3 TB18.10: the languages a game lists in its PARAM.SFO (`path` as RPCS3 is given it: a disc image, a game's folder, its
	// USRDIR/EBOOT.BIN), for shelf::for_game_languages: bit n for a TITLE_%02d n that is not empty, in the game's PARAM.SFO or in its update's
	// (dev_hdd0/game/<ID>, for a disc game). nullopt when there is no PARAM.SFO to read (an image that does not open, a path gone).
	std::optional<uint32_t> title_languages(const std::string& path);

	// PS5SX3 TB18.1: the PS3 firmware's PS1 emulator, which RPCS3 runs a PS1 Classic with (dev_flash/ps1emu/ps1_newemu.self: without it the boot
	// ends "Failed to open executable", "did not boot: Invalid file or folder"), and what such a game says when it is not there (English, in the
	// words of game_entry::problem: the menu shows it in its language). The launcher does not start a PS1 Classic then (ps5_launcher.h,
	// ps1_emulator_missing), and a boot that failed so is explained with it (explain_start_failure).
	std::string ps1_emulator_path();
	extern const char* const k_problem_no_ps1_emulator;

	// What the PS3 games and the empty library page say when a PS3UPDAT.PUP was found and cannot be used. Before, only the log said it, and the
	// screen went on asking for the file that lay there. (AI-assisted)
	extern const char* const k_problem_bad_firmware_file;

	// What the launcher decided about the game's recommended settings (shelf_defaults.h) for the file apply_game_options writes: without them (layers
	// false) only the options chosen in the launcher are written; `comments` are lines for the header of the file, after the marker (what the
	// recommended settings did for the game). A file with nothing to write has no header either (RPCS3 would not take a file without a setting).
	struct apply_plan
	{
		bool layers = true;
		std::vector<std::string> comments;
	};

	// Before a game is booted: writes the game's custom configuration (config/custom_configs/config_<title ID>.yml) from the
	// settings the title ships for it (<defaults_dir>/config_<title ID>.yml: what a known game needs, rpcs3/ps5/title/game_configs)
	// with the options chosen for it over them, or removes the one this launcher wrote earlier when there are neither. Under both go
	// the settings RPCS3's config database recommends for the game (<wiki_dir>/config_<title ID>.yml, rpcs3/ps5/title/game_configs_wiki;
	// an empty or missing folder means none): a shipped setting or an option of the same key wins over them. A file the
	// launcher did not write (the game's own) is never replaced or removed; PS5SX3 TB9: the launcher puts the options chosen over it when the game
	// boots (options_over_own_config, ps5_launcher.h's hand_over_own_config_options), so that is not a failure. Returns false, with `note` saying
	// why, when the file could not be written. The "Core: Libraries Control" lists of the two files are not taken over: the list is the one the
	// launcher computed (game_state::inherited_libs and the options, make_custom_config). PS5SX3 TB13: the changes the person saved in the game
	// (the changes block of the launcher's file, shelf_merge.h) are kept: they go over the recommended settings, the options over them.
	bool apply_game_options(const std::string& custom_config_dir, const std::string& defaults_dir, const std::string& wiki_dir, const game_entry& game,
		const game_state* state, std::string& note, const apply_plan* plan = nullptr);
}
