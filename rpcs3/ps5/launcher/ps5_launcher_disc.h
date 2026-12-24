// RPCS3-PS5 launcher (PS5SX3 TB10): the PS5SX3 Helper and the PS3 disc in the drive.
//
// The helper (rpcs3/ps5/helper, its README.md) is a program of its own that the title ships (/app0/PS5SX3Helper.elf) and sends to the
// console's ELF loader when the shelf comes up and no helper of its version runs; it copies a PS3 disc put in to the games folder,
// decrypts it with the person's disc key and starts it (logs/disc-launch.txt, which the launcher has read since TB9). The shelf shows the
// disc as the Game column's first item, fed by logs/disc-state.txt (shelf/shelf_disc.h); Cross on it starts the game once it is ready.
//
// What says the helper runs: its pid file (logs/ps5sx3-helper.pid: "pid=", "version="), whose time it touches every 3 s. The title cannot
// look at other processes (kern.proc answers ENOENT, even about the title itself), so a heartbeat older than 15 s is a helper that is gone;
// the helper itself checks a process's name before it ends one (only its own old copies).
//
// ps5.yml's "PS5: Disc Helper: false" leaves the helper alone (not started; a running one is not stopped).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_disc.h"
#include "ps5/shelf/shelf_library.h"
#include "util/types.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace ps5::launcher
{
	// The helper's launch block (rpcs3/ps5/helper/helper.h, helper_launch): found in the ELF by its marker; the title writes the root the
	// helper is to use there before it sends the file.
	inline constexpr char k_helper_launch_marker[] = "PS5SX3-HELPER-LAUNCH";
	inline constexpr u32 k_helper_launch_magic = 0x4c483553; // "S5HL"
	inline constexpr usz k_helper_launch_size = 624;         // sizeof(helper_launch)

	struct helper_status
	{
		bool file = false;     // the pid file is there
		bool alive = false;    // its heartbeat is fresh (15 s)
		int pid = 0;
		int version = 0;
		int64_t beat_age = -1; // seconds since the heartbeat
	};

	helper_status read_helper_status();

	// The helper the title ships: /app0/PS5SX3Helper.elf ($PS5_HELPER_ELF in the host harness).
	std::string helper_elf_path();

	// The title's root as the helper (a system process) sees it: a root under /app0 is given as the title folder's path in /data.
	std::string helper_root();

	// The launch block's offset in `elf` (its marker found once, its size inside the file), or umax.
	usz find_launch_block(const std::vector<u8>& elf);

	// The helper's version as built (the launch block's), 0 when the file has no block.
	int launch_block_version(const std::vector<u8>& elf);

	// Writes the root and who sent it (with the magic) into the launch block, and (PS5SX3 TB15, helper 11) its flags: k_helper_root_missing
	// while the drive of PS5SX3's data is not connected (the helper copies no disc). False when the file has none.
	inline constexpr u32 k_helper_root_missing = 1; // HELPER_FLAG_ROOT_MISSING
	bool fill_launch_block(std::vector<u8>& elf, const std::string& root, const std::string& sender, u32 flags = 0);

	// A game of the games folder by its name there (a folder, or a .iso), its title ID and its title, as the disc request
	// (logs/disc-launch.txt) and the shelf's disc item name it. False (with why, for the log) when the name is not one of the games folder's
	// or it holds no PS3 game. PS5SX3 TB15: `folder` is the folder the helper (version 11) copied the disc to (disc-launch.txt's fourth line,
	// disc-state.txt's games_dir): the root's games folder (as the helper sees it) or a disc copy folder of set_disc_copy_folders(); empty: the
	// games folder. "@disc" is the disc in the drive played from the drive (helper 12's disc read service): the game's path is then the
	// disc image ps5/filesystem/ps5_disc_play.h makes (ps5::discplay::begin() before the game starts).
	bool disc_game_of(const std::string& name, const std::string& id, const std::string& title, shelf::game_entry& game, std::string& why,
		const std::string& folder = {});

	// PS5SX3 TB15.3: the disc in the drive (`disc`, the helper's state) as the game played from the drive (disc_game_of's "@disc"), when its key
	// is `key`: what the shelf's disc item names in its options column (Restore recommended settings, Clear caches) while the library has no
	// copy of the disc. False when no disc is in, or it is another's.
	bool disc_in_drive_game(const shelf::disc_view& disc, const std::string& key, shelf::game_entry& game);

	// PS5SX3 TB15: the folders a disc copy may be in besides the games folder (the Game folders page's, each with its '/'): a disc request or a
	// disc state naming another folder is not taken.
	void set_disc_copy_folders(std::vector<std::string> folders);

	// PS5SX3 TB15: the folder of a disc state's copy as the title sees it (with its '/'): its games_dir when it is a disc copy folder, else the
	// games folder.
	std::string disc_folder_of(const std::string& games_dir);

	// PS5SX3 TB15: the person's choice for a disc, <root>/config/disc-play.txt ("<TITLE_ID>=play" or "=copy" lines, read by the helper too):
	// play it from the drive (true) or copy it (false). TB15.2: a disc without a line of its own follows the setting for a new disc
	// (disc_insert_mode: true for "play"). TB18.1: only for a helper older than this title's (its disc-state.txt has no mode=): this title's
	// helper reads the setting for every disc put in and the person's choice for that time only (write_disc_choice).
	bool disc_choice_play(const std::string& id);

	// PS5SX3 TB15.2: Settings > Library Settings > "When a PS3 disc goes in" (user_state "disc_insert"), for the helper (version 13) in
	// <root>/config/disc-insert.txt ("when=..."). An older helper copies every disc as before. TB18.1: "PS3 discs", "play" (Play from disc,
	// the default) or "copy" (Copy to storage), for every disc put in; the setting's old "ask" is "play".
	inline constexpr char k_disc_insert_default[] = "play";
	std::string disc_insert_mode(); // the file's (what the helper sees): "ask", "copy" or "play"; "copy" without the file
	bool write_disc_insert(const std::string& when);
	// The setting's value as this title writes it: "copy", else "play".
	std::string disc_insert_value(const std::string& setting);
	// Writes the choice for `id` (the other discs' lines kept). False when the file could not be written. (TB18.1: for an older helper.)
	bool set_disc_choice(const std::string& id, bool play);

	// PS5SX3 TB18.1: the person's choice for the disc in the drive, for this time it is in (<root>/logs/disc-choice.txt: "play", "copy" or
	// "again", shelf::disc_choice_text), made at `at` (ms). False when it could not be written.
	bool write_disc_choice(const shelf::disc_view& disc, const std::string& choice, uint64_t at);

	// PS5SX3 TB18.1: config/disc-play.txt (the choices helpers 12-23 kept for every time a disc went in) put aside as disc-play.txt.old, once at
	// the start: no helper takes a disc's old choice again (an older helper still running included).
	void retire_disc_choices();

	// PS5SX3 TB18.1: the game folders the library looks in (the Game folders page's folders that are there), for the helper as it sees them,
	// in config/disc-game-folders.txt (written when they changed): a finished copy of a disc in one of them is not copied again.
	void write_disc_game_folders(const std::vector<std::string>& folders);

	class disc_watch
	{
	public:
		// When the shelf comes up: starts the helper (on a thread of its own) when it does not run, or runs another version and is not busy
		// with a disc (copying or decrypting one; TB18: or the start request of its disc's game waiting, then the next look decides again).
		// At most once every two minutes. `enabled`: ps5.yml's "Disc Helper".
		void ensure_helper(bool enabled);

		// Once a second while the shelf is up: the disc as the helper says it, with the library's game that is its copy. True when it
		// changed since the last call (`out` is then the new one).
		bool poll(const std::vector<shelf::game_entry>& games, shelf::disc_view& out);

		// A notice for the shelf when a PS3 disc is in the drive and the helper could not be started (English, a text of the menu). Once
		// for each disc.
		bool take_notice(std::string& english);

		// PS5SX3 TB18.1: the person's choice for the disc in the drive, this time (write_disc_choice): until the helper took it (its
		// choice_at= is the choice's at), 10 s at most, poll() gives the disc as chosen (play from the drive, or not), so that its row does not
		// go back for the second or two the helper takes. False when it could not be written.
		bool choose(const shelf::disc_view& disc, const std::string& choice);

		const shelf::disc_view& view() const { return m_view; }

	private:
		struct pending_choice
		{
			std::string id;
			int64_t since = 0;
			std::string choice;
			uint64_t at = 0;
			std::chrono::steady_clock::time_point when{};
		};
		pending_choice m_pending; // (at 0: none)
		bool m_enabled = true;
		bool m_told_off = false;
		bool m_told_running = false;
		bool m_told_newer = false; // (a newer helper than the title's runs: said once)
		bool m_tried = false;
		int m_built = 0; // the title's helper's version (its launch block's), once read
		std::chrono::steady_clock::time_point m_last_try{};
		shelf::disc_view m_view;  // as given last (disc-state.txt is read again each time: a few hundred bytes)
		bool m_notice_given = false; // for the disc in the drive (again once its files are gone)
		std::string m_notice;
	};
}
