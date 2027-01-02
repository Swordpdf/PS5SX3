// RPCS3-PS5: PS3 packages (.pkg), installed from the "pkg" line of boot.txt and by the launcher, which installs the new
// packages it finds where it looks for games (see ps5_pkg.cpp and ps5/launcher/ps5_launcher_packages.cpp).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace ps5::pkg
{
	struct result
	{
		bool ok = false;      // installed now, or installed by an earlier run
		bool skipped = false; // an earlier run installed it: nothing was done
		std::string text;     // one line for the boot summary and the notification
		bool no_room = false; // not installed: the storage has no room for it (AI-assisted)
		bool outside = false; // not installed, and never will be: k_outside (AI-assisted)
	};

	// What an installer for a modified PS3 is (its files belong in folders of the console other than its own, which RPCS3 refuses): the reason in
	// result::text, and in info::error once the launcher knows it. (AI-assisted)
	inline constexpr const char* k_outside = "made for a modified PS3: it puts files outside its own folder";

	// What a package is, read from its header and its PARAM.SFO; nothing is installed.
	struct info
	{
		bool valid = false;
		std::string error;      // why it cannot be installed here (not a PS3 package, damaged, a part missing), or empty
		std::string content_id; // the header's content ID, one per package: UP1004-BLUS30127_00-GTAIVPATCH000108
		std::string title_id;   // PARAM.SFO's TITLE_ID
		std::string title;      // PARAM.SFO's TITLE (one line)
		std::string category;   // PARAM.SFO's CATEGORY: HG a game for the hard disk, GD game data (an update or DLC), ...
		std::string version;    // APP_VER, or VERSION when it has none
		std::string kind;       // for people: "Game", "Update", "DLC", "Licence", "Theme", "Avatar", "PS1 game", "Package"
		std::string target;     // where it goes, under dev_hdd0/ ("game/BLUS30127/"), or empty when that is not one folder
		u32 content_type = 0;
		bool patch = false;     // the package says it is a patch: a game's update
		u64 install_bytes = 0;  // about what it takes on the disk (the header's data size)
		std::string path;       // m55: the file it was read from (a package split in parts: its _00.pkg)
		std::string digest;     // m55: the header's QA digest (32 hex digits), one per package where the content ID is not: a game
		                        // sold in two packages has one content ID and version in both (inFamous, NPEA00252 Part1 and Part2)
	};

	// Opens the package at path (a package split in parts is named by its _00.pkg) and reads what it is.
	info read_info(const std::string& path);

	// PS5SX3 TB19.8: a package in FAT32 parts as the PS3's own tools write them, NAME.pkg.66600, NAME.pkg.66601, ... (some leave the last
	// part as NAME.pkg; the owner's God of War: Ascension Part1, 2026-11-02, was .66600 + .66601 + NAME.pkg, "not a PS3 package" before).
	// The parts that make the package `path` names (its .66600), in order, when they are all there and their sizes add up to the header's
	// package size exactly; empty otherwise (and for any other path). PS5SX3 TB22.2: parts named by any tool (NAME.pkg.001, NAME.part1.pkg,
	// NAME_1.pkg, NAME.pkg.part1, ...), found by what the files hold (ps5_pkg_split.h); RPCS3 still joins NAME_00.pkg, NAME_01.pkg itself.
	std::vector<std::string> split_parts(const std::string& path);

	// PS5SX3 TB22.2: what split_parts found, and how much of the package the files beside `path` hold. header: path starts with the package
	// header; want: the package's size the header gives (0 without one); have: the bytes of the parts found (path alone when none follows).
	struct split_info
	{
		std::vector<std::string> parts; // full paths, the first part first; empty unless they make the whole package
		bool header = false;
		bool rpcs3_parts = false; // NAME_00.pkg of RPCS3's own multi-file packages: its reader joins the parts
		u64 have = 0;
		u64 want = 0;

		bool split() const { return !parts.empty(); }
		bool incomplete() const { return header && !rpcs3_parts && parts.empty() && want > have; } // a first part, the rest missing
	};

	split_info split_state(const std::string& path);

	// True when a run installed this package before (the same content ID and version, recorded in <root>/config/packages/)
	// and what it installed is still there. m55: a marker names the packages it stands for by their digests (and, written by an
	// earlier build, the file it was installed from): another package with the same content ID and version, the other part of
	// a game sold in two packages, is not installed by it. PS5SX3 TB9: also true for a package whose game was deleted on the shelf while
	// this very file was there (known_state).
	bool installed_before(const info& package);

	// PS5SX3 TB9: what installed_before makes of a package, with why: new (never installed, or its folder in dev_hdd0 is gone), installed, or
	// its game deleted on the shelf while this very file was there (ps5_pkg_marker.h): the launcher's pass leaves the last two alone.
	enum class known
	{
		new_package,
		installed,
		removed_on_shelf,
	};

	known known_state(const info& package);

	// PS5SX3 TB9: a game deleted on the shelf: the markers of the packages of these title IDs (their first line) get a "removed" line for each
	// package file they name that is still there (ps5_pkg_marker.h), so that the launcher's pass does not install the game again from them.
	// Returns how many markers changed (each one is logged).
	size_t mark_removed(const std::vector<std::string>& title_ids);

	// PS5SX3 TB9: how an install's writes go (ps5/filesystem/ps5_install_writer.h, the install's monitor), for the progress screen.
	struct write_state
	{
		u64 written = 0;     // bytes on the storage so far
		u64 total = 0;       // about what the package holds (its header's data size)
		double rate = 0.0;   // MiB/s over the last 10 s (since the start, for the first 10 s)
		bool slowed = false; // the console slows the install's writes down (see ps5::install::monitor)
	};

	struct options
	{
		bool notify = true;                         // the console's notifications: installing, installed, did not install
		bool serve_main_thread = true;              // run the main thread's tasks while waiting (only when called on the main thread)
		std::function<void(int permille)> progress; // how far it is (0 to 1000), about 50 times a second while it installs
		std::function<bool()> cancelled;            // asked as often: true stops the installation
		std::function<void(const write_state&)> writes; // PS5SX3 TB9: how its writes go, four times a second while it installs
		bool again = false;                         // PS5SX3 TB15.3: installed even when a marker says an earlier run installed it (Game version)
	};

	// Installs the package at path into RPCS3's dev_hdd0 with RPCS3's own package reader: a game or its update lands in
	// dev_hdd0/game/<folder>/ (a game update makes RPCS3 boot the patched game from then on), a licence package in
	// dev_hdd0/home/<user>/exdata/. RPCS3's core must be initialised and stopped. Progress and errors go to the PS5 log and,
	// in short, to the screen (options::notify). A package that was installed before (installed_before) is not installed again.
	result install(const std::string& path, const options& opt = {});

	// Copies a licence (.rap) or an EDAT file (.edat) into dev_hdd0/home/<user>/exdata/, where RPCS3 looks for them when a
	// PSN game or its DLC starts, the way the desktop's "Install Packages/Raps/Edats" does. True when it is there afterwards;
	// `copied` says whether it was copied now (false: the same file was there already).
	bool install_licence(const std::string& path, bool& copied, std::string& error);

	// PS5SX3 TB13 (ps5_pkg_start.h): a stopped install's folder (dev_hdd0's path, as package_reader names it) moved aside in one rename, into
	// dev_hdd0/.ps5sx3-partial/; false when it could not be (the caller removes it itself then).
	bool set_aside_partial(const std::string& install_path);

	// PS5SX3 TB13: deletes what is in dev_hdd0/.ps5sx3-partial/, a file at a time, until `stop` says true (asked between files); the rest is
	// deleted the next time. Returns the files and folders deleted. Run it on a thread of its own (the launcher's scan, after the scan).
	size_t empty_partials(const std::function<bool()>& stop);

	// PS5SX3 TB13: the title IDs whose install did not end and left its new folder in dev_hdd0 (a record that stays in config/packages/, see
	// ps5_pkg_start.h): the shelf does not offer those games as finished (the next install of the package takes the folder over).
	std::vector<std::string> unfinished_installs();

	// Whether an install of this package was cut short (PS5SX3 closed, the power gone; its record is still there), and may be tried again.
	enum class cut
	{
		none,
		again,
		too_often,
	};

	cut cut_short(const std::string& content_id, const std::string& version);

	// PS5SX3 TB15.3 (the shelf's Game version, ps5/shelf/shelf_versions.h): the marker an install of this content ID and version writes
	// (config/packages/<content ID>-<version>.installed), whether it is there or not.
	std::string marker_file(const std::string& content_id, const std::string& version);

	// PS5SX3 TB15.3: the files and folders the package at `path` writes under its folder (dev_hdd0/<info::target>), as named on the disk;
	// nothing is installed. False with `error` when it cannot be read.
	bool list_files(const std::string& path, std::vector<std::string>& files, std::vector<std::string>& dirs, std::string& error);
}
