// RPCS3-PS5 (PS5SX3 TB14): the game data folder's place, the program's part (ps5/filesystem/ps5_hdd0.h has the rest): the choice applied at
// start and after a change (vfs.yml, RPCS3's VFS configuration, the PS5SX3 Helper's extra folder), Settings > Library Settings > Game data
// location's places (each drive's free space, its file system as the helper names it, a look at whether it can be written), the move on a
// thread of its own (the copy written by the helper when it runs, shown on the install panel; Circle stops it and it goes on later), and the
// drive watched while the shelf is up (a drive that is pulled out or comes back).
//
// The [HDD0] lines are what a console check needs: where the game data is and why, its drive's file system and free space, whether the
// helper writes there, how fast a move and the first big install were written.
//
// PS5SX3 TB15: "PS5SX3 data location": the same card moves everything (the whole root, ps5/filesystem/ps5_rootloc.h) to a drive and back
// (Move everything), on the same thread and panel; the title closes once it has switched (the root is chosen once a run: ps5_paths.h).
// While the root's drive is not connected the console's folder is used for this run, no game starts, and the card offers the console's
// storage again (without a copy). The [ROOT] lines say where the root is and why, and how a move of it went.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/filesystem/ps5_hdd0.h"
#include "ps5/shelf/shelf_folders.h"
#include "ps5/shelf/shelf_lang.h"

#include <memory>
#include <string>
#include <vector>

namespace ps5::launcher
{
	// Applies the choice (ps5.yml's "Game Data Folder" when it is set, else the shelf's): vfs.yml's /dev_hdd0/, ps5::hdd0::set_current, the
	// helper's extra folder, and the [HDD0] lines. `at_start`: before Emulator::Init (which reads vfs.yml); otherwise RPCS3's VFS configuration
	// is read again here (the caller has stopped the scan, which reads it).
	ps5::hdd0::decision apply_game_data(const std::string& yml_value, bool at_start);

	// The game data folder's place as the shelf shows it (the console's storage, a USB drive, extended storage).
	shelf::game_data_place game_data_place_of(const std::string& folder);

	// What a game's problem says while the game data's drive is not connected (game_entry::problem: the shelf refuses to start it and says why).
	extern const char* const k_game_data_missing;

	// PS5SX3 TB15: the same while the drive PS5SX3's data (its root) is on is not connected.
	extern const char* const k_data_missing;

	// The folders the PS5SX3 Helper may write to for the game data (ps5::install::set_helper_roots): the PS5SX3 folder that holds a drive's
	// game data folder (so that a move's "<folder>.moving" is under it too), none for the console's own.
	std::vector<std::string> helper_roots_for(const std::vector<std::string>& folders);

	class game_data
	{
	public:
		game_data();
		~game_data(); // a move or a cleanup is stopped (it goes on at the next start)

		void configure(const std::string& yml_value) { m_yml = yml_value; }

		// Settings > Library Settings > Game data location: the places (the drives looked at now; the sizes from the last measure()).
		shelf::game_data_view view();

		// The sizes of the game data in use and of the drives' game data folders, on the thread (the session's start; after a change).
		void measure();

		// The place in use (or chosen, when its drive is not connected), and whether its drive is not connected (PS5SX3 TB15: or the drive
		// of PS5SX3's data: missing_text() says which, a game's problem then).
		shelf::game_data_place now() const;
		bool missing() const;
		const char* missing_text() const;

		// Move to `to` (a folder of view()'s places) or Start empty there; resume the move that stopped. False and `why` (English, a text of
		// the menu) when it cannot be done now.
		bool start(const std::string& to, bool move, std::string& why);
		bool resume(std::string& why);

		// PS5SX3 TB15: Move everything to `to` (a place's root_folder), go on with such a move that stopped, or (the root's drive not connected)
		// the console's storage again. False and `why` (English, a text of the menu) when it cannot be done now.
		bool start_root(const std::string& to, std::string& why);
		bool resume_root(std::string& why);
		bool use_console_root(std::string& why);

		// A move or a cleanup runs on the thread (the install panel shows a move; a cleanup alone runs quietly), and the person's stop.
		bool busy() const;
		bool moving() const;
		void stop();

		// The install panel's lines while a move runs (active false otherwise), in the menu's language `l` (the launcher hands them to the
		// shelf's install panel, shelf::install_view).
		struct panel_view
		{
			bool active = false;
			std::string kicker, title, detail, status, note;
			float progress = 0.0f;
		};

		panel_view panel(shelf::lang l) const;

		// How a move, a Start empty or a cleanup ended (once). `switched`: the game data folder changed (the program reads RPCS3's VFS
		// configuration again and looks for games); `text`: what to say, in the menu's language `l`.
		struct ended
		{
			bool switched = false;
			bool failed = false;
			bool restart = false; // PS5SX3 TB15: PS5SX3's data is somewhere else from the next start: the title closes
			std::string text;
		};

		bool take_ended(ended& out, shelf::lang l);

		// The frame loop, every 2 s: the drive in use came back or went away. True when it changed (the program reads RPCS3's VFS
		// configuration again, looks for games, and says so).
		bool watch(bool& back);

		// The shelf's first start: an old folder a switched move left is deleted (quietly, on the thread); a move that stopped before its
		// switch is said (true: the toast is for the program to show).
		bool start_pending();

	private:
		void run(const ps5::hdd0::move_job& job); // the move on the thread
		void run_root(const ps5::hdd0::move_job& job); // TB15: the move of the root on the thread

		struct state;
		std::unique_ptr<state> m;
		std::string m_yml;
	};
}
