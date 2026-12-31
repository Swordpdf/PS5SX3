// RPCS3-PS5 launcher ("the shelf"): what the launcher knows about a game.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace shelf
{
	struct game_entry
	{
		std::string key;        // a name that stays the same between runs: the title ID, or the file's name for one without
		std::string title;
		std::string title_id;   // BLUS30127, or empty
		std::string path;       // what RPCS3 boots: a disc image, or a game's folder
		std::string kind;       // "Disc image", "Game folder" or "Installed"
		std::string version;    // "1.00", or empty
		std::string region;     // "USA", "Europe", "Japan", "Asia", or empty
		uint64_t size_bytes = 0;
		uint32_t resolutions = 0; // PARAM.SFO's RESOLUTION bits: 1 480p, 2 576p, 4 720p, 8 1080p, 16 480p 16:9, 32 576p 16:9
		std::string icon_path;  // a copy of ICON0.PNG (the tile), or empty
		std::string pic_path;   // a copy of PIC1.PNG (the background), or empty
		std::string problem;    // why the game cannot be started as it is (shown in place of the stats), or empty
		std::vector<std::string> trophy_sets; // the trophy sets its TROPDIR holds ("NPWR00153_00"), and its update's in dev_hdd0/game/<ID>/TROPDIR
		// PS5SX3 TB13: the game has a configuration file of its own (RPCS3 reads it instead of the launcher's, so the recommended settings are
		// off): the XMB says so under its name in amber, with Triangle > Restore recommended settings. The launcher sets it (not the scan).
		bool own_config = false;
		// PS5SX3 TB15.3 (Triangle > Game version, shelf_versions.h): a disc game's update installed in dev_hdd0/game/<ID> ("01.09"; the version it
		// starts as), or empty; and whether a version was chosen for it (the automatic updates leave it there). The launcher sets them (not the scan).
		std::string update_version;
		bool version_pinned = false;
		// PS5SX3 TB23 (AI-assisted): a game of a multi-game disc other than its first: the disc's folder it is in ("PS3_GM01"; the first game is
		// PS3_GAME's, and has none). The PS3 lists each game of such a disc on its own (Fighting Edition, BLES02129: PS3_GAME, PS3_GM01,
		// PS3_GM02), and so does RPCS3 (game_enumeration's add_disc_dir, and its disc images since RPCS3 PR 18571). Such a game of a disc image
		// has the image's path: RPCS3 boots that folder of it as /dev_bdvd/PS3_GAME (Emulator::SetGameDir, ps5_launcher.cpp); one of a disc
		// folder has its own folder as its path (<disc>/PS3_GM01), which RPCS3 boots so by itself (Emulator::GetBdvdDir).
		std::string game_dir;
	};

	// PS5SX3 TB23: the name of a disc's folder that holds one of its other games: "PS3_GM" and two digits (rpcs3::utils::is_ps3_gm_dir_name).
	bool is_extra_game_dir(std::string_view name);

	// PS5SX3 TB23: a game of a multi-game disc image other than its first (game_dir set): it shares the image (its path) with the disc's other
	// games, so it has no home screen tile of its own, and deleting it deletes the image.
	bool is_image_extra_game(const game_entry& g);

	// PS5SX3 TB23: the disc a game is on, as one thing to delete: a disc image, or a disc's folder (for the game of a PS3_GMxx folder of a disc
	// folder, the folder above it); the game's path for every other game.
	std::string disc_path_of(const game_entry& g);

	// "15.4 GB", "820 MB".
	std::string format_size(uint64_t bytes);

	// "1080p" for a game whose PARAM.SFO lists 1080p, and so on; empty when the game lists none.
	std::string best_resolution(uint32_t resolution_bits);

	// The region a Sony title ID's prefix stands for ("BLUS" is the United States), or empty.
	std::string region_of(const std::string& title_id);

	// PS5SX3 TB16.2: a title ID of a PS3 product Sony gave out: a disc's (BCUS98232, BLES00322) or a PSN title's (NPUB30391, PS1 and PSP
	// classics too): two letters BC, BL or NP, two more letters, five digits; after 1.0 also MRTC and five digits, a disc sold in several
	// regions (MRTC00003, Final Fantasy XIII, which crashed at every start without the firmware instead of being held back), and HC, HL and HP
	// instead of BC, BL and NP, the ID a converted game gets (HLES01195, HPEA00143: all 14 such IDs in the reports of 1.0 are PS3 games). Such a game
	// needs the PS3 firmware (without it every firmware library runs as RPCS3's HLE, and TB16's games crashed at boot); a test program or
	// homebrew (no title ID, or one of its own such as RPCS30001, NP0APOLLO, BREW00083) is started without it.
	bool is_ps3_product_id(const std::string& title_id);

	// PS5SX3 (AI-assisted, 2026-12-31): for a PSN game of which people install the update alone, as if it were the game: the file under USRDIR that
	// only the game's own package brings and that no version gets past its start without; null for every other game. Angry Birds Trilogy
	// (NPUB31088, NPEB01235): its 1.02 update, a package of 11 MB, starts like a game, does not find stream.dat and crashes (25 consoles of 1.0).
	const char* base_game_file(const std::string& title_id);

	// PS5SX3 TB18.1: a PS1 Classic installed from its package: dev_hdd0/game/<ID> with a PARAM.SFO of category 1P and USRDIR/ISO.BIN.EDAT (the
	// game's disc image, encrypted for the licence its NPD header names) where a PS3 game has its EBOOT.BIN. The scan lists it as an installed
	// game whose path is that file, which RPCS3 boots as it boots the game's folder (Emulator::GetElfPathFromDir picks it there): Emulator::Load
	// runs the PS3 firmware's PS1 emulator (dev_flash/ps1emu/ps1_newemu.self) with the game's folder for a PS1 game of dev_hdd0/game, and for no
	// other (a PS1 Classic in a games folder is not listed). It has no PS3 updates; RPCS3 keeps its saves on two memory cards of its own,
	// dev_hdd0/savedata/vmc/<ID>_mc1.VM1 and <ID>_mc2.VM1.
	constexpr const char* k_ps1_classic_file = "/USRDIR/ISO.BIN.EDAT";
	bool is_ps1_classic(const game_entry& game);

	// "just now", "2 hours ago", "3 days ago" for `then` (unix seconds) seen at `now`; empty when then is 0.
	std::string format_ago(int64_t then, int64_t now);

	// "4 h 12 min", "35 min", "less than a minute"; empty for 0.
	std::string format_duration(int64_t seconds);
}
