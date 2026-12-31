// RPCS3-PS5: the one place that decides where RPCS3's files live on the console.
//
//   <root>/dev_hdd0  dev_hdd1  dev_flash  games  cache  config  logs  shaders
//
// <root> is the folder "rpcs3" next to the title's eboot.bin, /data/homebrew/PPSA99303/rpcs3 (TB7; the title checks that it
// is that folder: its eboot.bin is /app0/eboot.bin). TB1 to TB6 used /data/rpcs3: the first start of TB7 moves it next to
// eboot.bin (one rename on the console's storage) and the paths in its configuration files follow. A folder "rpcs3" already
// there that no build has run in (no logs/boot.log: a tester's logger switches, made there after TB6's guide) is renamed
// rpcs3-before-move first, and its switches join the moved root. Where the title runs from elsewhere, or the move fails,
// /data/rpcs3 stays the root (the session logger looks in both places). A title only sees /data
// once it is jailbroken (the PS5SX2 Helper does this for the title IDs in /data/whitelist.txt, shortly after start), so the
// choice waits for /data at most 10 s; a console without that can name another root in /app0/rpcs3-root.txt (first line, an
// absolute path, e.g. /app0/rpcs3: the title's own folder is writable under ShadowMountPlus), which /app0 shows from the first
// instruction on. The choice is made at the first call (a static constructor's, at times) and never changes while the title runs.
//
// PS5SX3 TB15: "PS5SX3 data location": the root may be on a USB drive or extended storage (/mnt/usb0 .. /mnt/usb7, /mnt/ext0, the M.2 SSD
// /mnt/ext1), moved there on the shelf (Settings > Library Settings > Game data location, Move everything; ps5_rootloc.h). The app itself
// (eboot.bin, sce_sys, PS5SX3Helper.elf, PS5SX3-Installer.elf) stays in the title's folder, where homebrew loaders start it from; a small
// file there, the pointer <title folder>/rpcs3-location.txt (/data/homebrew/PPSA99303/rpcs3-location.txt), says where the root is:
//
//   where=/mnt/usb0/PS5SX3/rpcs3   a drive's PS5SX3/rpcs3 folder, or "console" (the folder next to eboot.bin: as without the file)
//   id=0123456789abcdef            the same as the drive's <drive>/PS5SX3/ps5sx3-data.txt: the root is found again on another USB port
//   fs=exfatfs                     its file system when it was chosen (the log's)
//
// The pointer is the one source of truth for the root's place: ps5.yml cannot say it (it lives inside the root). The PS5SX3 Helper
// (helper_paths.c) and the installer (tools/ps5/installer/src/paths.c) read it too. It is looked at after rpcs3-root.txt (which wins) and
// once the title folder is known. A pointer whose folder is not there, and whose id no other drive's PS5SX3/rpcs3 has: the root is the
// console's folder next to eboot.bin for this run (logs, settings), root_missing() says so and names the folder it wanted; nothing is made on
// a drive, no game starts (the launcher's), and the shelf offers going back to the console's storage. A pointer that names anything else
// than a drive's PS5SX3 folder is not used (the log says why).
//
// RPCS3's fs::get_config_dir(), get_cache_dir(), get_log_dir(), get_temp_dir() and get_executable_dir() return
// these paths on the PS5 (Utilities/File.cpp). Nothing here touches the file system except root() (reading
// /app0/rpcs3-root.txt once) and the functions documented to.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>

namespace ps5::paths
{
	// "/data/homebrew/PPSA99303/rpcs3", "/data/rpcs3" or the override (no trailing slash).
	const std::string& root();

	// Why it is that root, for the start-up log (the override file's path, "next to eboot.bin", a move, or why /data/rpcs3 stayed).
	const char* root_source();

	// PS5SX3 TB15: the pointer named a folder on a drive that is not there (nor found on another drive): the root is the console's folder for
	// this run. root_wanted() is the folder the pointer named ("" otherwise).
	bool root_missing();
	const std::string& root_wanted();

	// PS5SX3 TB15: the title's folder as FTP shows it ("/data/homebrew/PPSA99303"), "" when the title does not run from there (or the override
	// file decides the root: the pointer is not used then); and the pointer there ("<title folder>/rpcs3-location.txt", or "").
	const std::string& title_folder();
	std::string pointer_file();

	// TB7: the choice of the root, given its places (the console's: console_places(); the host test gives its own).
	namespace detail
	{
		struct root_places
		{
			std::string override_file;            // a file naming the root (its first line), "" for none
			std::string app_dir;                  // the title's own folder as the title sees it: "/app0"
			std::vector<std::string> title_dirs;  // the folders the title can run from, where FTP shows them: /data/homebrew/PPSA99303
			std::string legacy_root;              // TB1-TB6's root: "/data/rpcs3"
			unsigned wait_ms = 0;                 // how long to wait for the legacy root's parent (/data) to be visible
			std::string mnt = "/mnt";             // TB15: where the drives are (usb0..usb7, ext0, ext1)
			unsigned drive_wait_ms = 0;           // TB15: how long to wait for the pointer's drive folder (a drive still being mounted)
			// PS5SX3 game tiles (helper 23): the title runs as a game's home screen tile (a copy of PS5SX3 in /data/homebrew/PPSA993nn whose
			// folder has ps5sx3-game-tile.txt, launcher/ps5_launcher_hometile.h). Its eboot.bin is a copy, so the inode check cannot find the
			// title's folder: once /data is visible and title_dirs[0] has an eboot.bin, that folder is PS5SX3's (the override file is not read)
			// and the pointer and next-to-eboot rules decide the root as in PS5SX3 itself (Move everything, a renumbered USB drive, a missing
			// drive). Without that eboot.bin the usual rules (the tile's rpcs3-root.txt, which the helper keeps) decide.
			bool game_tile = false;
			bool disc_tile = false; // the title runs as a PS3 disc's tile: its eboot.bin is a copy too (helper/disc_tile.h). For runs_elsewhere. (AI-assisted)
		};

		struct root_decision
		{
			std::string path;          // the root, no trailing '/'
			std::string source;        // why (root_source)
			std::string title_folder{};  // TB15: the title's folder (find_title_folder), "" when not known or not used
			bool missing = false;      // TB15: the pointer's folder is not there: `path` is the console's folder for this run
			std::string wanted{};        // ... the folder the pointer named
			std::string followed_from{}; // TB15: the pointer's folder was found on another drive by its id (the pointer is written again)
		};

		// TB15: the pointer file's name in the title's folder, and what it says.
		constexpr const char* pointer_name = "rpcs3-location.txt";

		struct pointer
		{
			bool there = false;  // the file is there
			std::string where;   // "console", a drive's PS5SX3/rpcs3 folder (no trailing '/'), or what else it said
			std::string id;
			std::string fstype;
		};

		pointer read_pointer(const std::string& file);
		// Written whole (a new file renamed over it, synced). False when it could not be.
		bool write_pointer(const std::string& file, const pointer& p);

		// The drives a root may be on, in order (<mnt>/usb0 .. usb7, ext0, ext1); a drive's root folder "<drive>/PS5SX3/rpcs3"; whether a
		// path may be a root on a drive (absolute, no "." or ".." part, on one of the drives, with a part named PS5SX3 below it).
		std::vector<std::string> drive_list(const std::string& mnt = "/mnt");
		std::string data_root_on(const std::string& drive);
		bool valid_data_root(const std::string& path, const std::string& mnt = "/mnt");

		// The id file of a root on a drive ("<root's parent>/ps5sx3-data.txt": "id=..."), read and written.
		std::string data_id_file(const std::string& root);
		std::string read_data_id(const std::string& root);
		bool write_data_id(const std::string& root, const std::string& id);

		// The configuration files of `dir`/config (.yml and .txt, one folder level down, not config/before-move) that name `old_root` as a whole
		// path name `new_root` instead; each as it was goes to config/before-move/. The number changed. (TB7's move, and TB15's of the root.)
		int fix_config_paths(const std::string& dir, const std::string& old_root, const std::string& new_root);

		root_places console_places();

		// The one of title_dirs whose eboot.bin is app_dir's (the same inode, size and modification time: /app0 is a view of it), or "".
		std::string find_title_folder(const std::string& app_dir, const std::vector<std::string>& title_dirs);

		// After 1.0: the title runs from another folder than those of title_dirs, for certain: its own eboot.bin and /data can be seen (a third of
		// the consoles: a USB drive's or the M.2 SSD's homebrew folder, another loader's). A disc's tile says it for the PS5SX3 it is a copy of. (AI-assisted)
		bool runs_elsewhere(const root_places& places);

		root_decision decide_root(const root_places& places);
	}

	// Directories, each with a trailing '/'.
	const std::string& emulator_dir(); // <root>/: RPCS3's $(EmulatorDir), holding dev_hdd0, dev_flash, ...
	const std::string& config_dir();   // <root>/config/: config.yml, vfs.yml, input_configs, custom_configs
	const std::string& cache_dir();    // <root>/cache/: PPU/SPU caches, RPCS3.buf
	const std::string& logs_dir();     // <root>/logs/: RPCS3.log, TTY.log, boot.log
	const std::string& shaders_dir();  // <root>/shaders/: the Vulkan driver's shader cache
	const std::string& games_dir();    // <root>/games/
	const std::string& temp_dir();     // <root>/cache/tmp/

	// The title's own folder, read-only data such as the overlay icons: "/app0/".
	const std::string& executable_dir();
	const std::string& executable_path(); // "/app0/eboot.bin"

	// The file that names the game or ELF to boot, and the PS5 configuration overrides.
	std::string boot_file();      // <root>/boot.txt
	std::string ps5_config_file(); // <root>/config/ps5.yml

	// Waits until the root's parent directory is visible (the jailbreak may still be on its way), at most
	// timeout_ms. Returns true when it is.
	bool wait_for_root(unsigned timeout_ms);

	// Creates the directory tree (folders 0777, so that FTP can manage them). On failure, error says which
	// folder and why.
	bool create_tree(std::string& error);

	// The programs boot.txt names, in order: every non-empty line, trimmed, that does not start with '#'. Each is
	// an absolute path on the console, a path relative to <root>, or a PS3 path (/dev_hdd0/..., /dev_flash/...).
	std::vector<std::string> read_boot_targets();
}
