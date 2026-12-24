// RPCS3-PS5 launcher ("the shelf"): the folders games are looked for in, as Settings > Library Settings > Game folders shows them, and
// what that page's folder picker lists of the console's storage (PS5SX3 TB8, AI-assisted; the owner: "can we add the pick your path for
// games like we did with ps5sx2?"). The folders the person adds are kept in the launcher's state (user_state::folders, launcher.txt) and
// count as ps5.yml's Game Folders do.
//
// Nothing here knows the interface: the launcher hands the page its list (ui::set_game_folders) and lets the picker look at folders
// through look_at (ui::set_folder_provider).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace shelf
{
	// A folder games are looked for in.
	struct game_folder
	{
		enum class source
		{
			usual,   // one of the launcher's own places (<root>/games, a PS3ISO, GAMES or PS3 folder of /data or a drive): looked in whenever it is there
			ps5_yml, // ps5.yml's Game Folders
			added,   // added on the Game folders page (the person can remove it there)
		};

		std::string path; // with a trailing '/'
		source from = source::usual;
		bool found = true; // the folder is there now (a USB drive may be out)

		// PS5SX3 TB15: the disc copy folder (where the PS5SX3 Helper copies PS3 discs; one of these folders, so that the scan finds every copy):
		// whether it is this one, the free space of its drive, and why a copy may not go there ("" it may: FAT32 and read-only drives may not).
		bool disc_copies = false;
		uint64_t free_bytes = 0;
		std::string copies_why;
	};

	// A place the picker starts from (the ones that are there): the console's storage (/data), the USB drives (/mnt/usb0 to /mnt/usb7), the
	// extended storage (/mnt/ext0, and the M.2 SSD /mnt/ext1).
	struct storage_place
	{
		enum class kind
		{
			console, // "Console storage"
			usb,     // "USB drive"
			ext,     // "Extended storage"
		};

		kind what = kind::console;
		std::string path; // "/data", no trailing '/'
	};

	// What the picker shows: at the top (an empty folder name) the places; in a folder its folders (sorted without regard to case, hidden and
	// system ones left out, at most 2000), and how many games the scan would find in it and in the folders in it (disc images and game
	// folders, one level down: about).
	struct folder_listing
	{
		std::vector<storage_place> places;
		std::vector<std::string> folders;
		int games = 0;
		bool games_more = false; // there are more than `games`: the count stopped (a folder of hundreds of game folders, on a slow drive)
		bool readable = true;
	};

	// `dir` "" for the places. `prefix` is put before every path looked at (the preview tool's stand-in for the console's storage; empty on
	// the console): what is shown and kept is the path without it.
	folder_listing look_at(const std::string& dir, const std::string& prefix = {});

	// "/mnt/usb0/games" -> "/mnt/usb0/games/" (and "/" stays "/").
	std::string folder_with_slash(std::string path);

	// PS5SX3 TB14: Settings > Library Settings > Game data location: where the game data folder (RPCS3's dev_hdd0: installed PSN games, DLC,
	// game data, saves) is, and where it could be (ps5/filesystem/ps5_hdd0.h). The launcher makes it when the card opens.
	struct game_data_place
	{
		enum class fs
		{
			ok,
			exfat,    // usable, with a warning (upper and lower case are one)
			fat32,    // refused: no file of 4 GB or more
			readonly, // refused
			unknown,  // not known (no PS5SX3 Helper to ask): usable
			unrecognised, // PS5SX3 TB15.3: a file system PS5SX3 cannot keep data on (NTFS, HFS+, a disc's, one the console cannot read): refused
		};

		storage_place::kind what = storage_place::kind::console;
		std::string drive;          // "/mnt/usb0", "" for the console's storage
		std::string folder;         // the game data folder there (<root>/dev_hdd0, <drive>/PS5SX3/dev_hdd0)
		bool current = false;       // the folder in use (or chosen, when its drive is not connected)
		bool there = true;          // its drive is connected
		fs kind = fs::ok;
		std::string fs_name;        // "exFAT", "UFS", ... ("" not known)
		uint64_t free_bytes = 0;
		bool free_known = true;     // PS5SX3 TB16.1: false: no free figure (no helper's, and the title's statvfs() gives its root's numbers)
		uint64_t data_bytes = 0;    // game data its folder holds already
		bool has_data = false;      // ... a folder with files in it

		// PS5SX3 TB15: "PS5SX3 data location": the folder all of PS5SX3's data (RPCS3's root) has there (the console's next to eboot.bin, a
		// drive's <drive>/PS5SX3/rpcs3), whether the data is there (or wanted there while its drive is not connected), and whether another
		// one is (a move sets it aside).
		std::string root_folder;
		bool root_here = false;
		bool has_root = false;
	};

	// PS5SX3 TB15.3: why a place cannot take the game data or all of PS5SX3's data (`need_bytes`: what would be copied there; 0 for Start
	// empty), the first that holds: its drive is not connected, FAT32, read-only, a file system PS5SX3 cannot use, too little free space (the
	// copy and 64 MB). none: it can. The card greys a row or a choice with it and says why, instead of leaving the place out.
	enum class place_block
	{
		none,
		not_connected,
		fat32,
		readonly,
		unrecognised,
		no_space,
	};

	inline place_block game_data_block(const game_data_place& pl, uint64_t need_bytes)
	{
		if (!pl.there)
		{
			return place_block::not_connected;
		}

		switch (pl.kind)
		{
		case game_data_place::fs::fat32: return place_block::fat32;
		case game_data_place::fs::readonly: return place_block::readonly;
		case game_data_place::fs::unrecognised: return place_block::unrecognised;
		default: break;
		}

		// (TB16.1: a free figure that is not known blocks nothing: the move checks the room itself)
		return need_bytes && pl.free_known && pl.free_bytes < need_bytes + (64ull << 20) ? place_block::no_space : place_block::none;
	}

	struct game_data_view
	{
		std::vector<game_data_place> places; // the console's storage, then the drives that are connected (and the current one when it is not)
		uint64_t current_bytes = 0;          // the game data in use now (what Move copies)
		bool missing = false;                // the current folder's drive is not connected
		bool from_yml = false;               // ps5.yml's Game Data Folder decides: the card only shows the places
		std::string pending_to;              // a move that stopped before it switched: its target folder, or ""

		// PS5SX3 TB15: all of PS5SX3's data (Move everything): its size, its drive not connected (the console's folder is used for this
		// run), why it cannot move now (English, "" it can), whether the game data is in it (it moves with it), a move of it that stopped.
		uint64_t root_bytes = 0;
		bool root_missing = false;
		std::string root_why_not;
		bool hdd0_in_root = true;
		std::string pending_root_to;
	};
}
