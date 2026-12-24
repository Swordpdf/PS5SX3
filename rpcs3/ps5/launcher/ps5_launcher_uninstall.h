// RPCS3-PS5: deleting a game from the launcher (PS5SX3 TB9, AI-assisted; the owner: "i want an option to uninstall games, from the xmb"). The
// XMB's Delete Game (shelf/shelf_ui.cpp) asks what deleting a game takes and then for the deletion; shelf/shelf_uninstall.h decides what goes
// and deletes it; this is the program's part: where RPCS3 keeps a game's parts on this console, whether the game runs, and a thread for the
// work (a game's folder can hold tens of thousands of files on a slow USB drive: the menu goes on moving meanwhile). After a deletion the
// markers of the title's packages say so (ps5::pkg::mark_removed), so that the launcher's package pass does not install the game again from
// a .pkg that is still in a folder it looks in.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_launcher.h"

#include "ps5/shelf/shelf_uninstall.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ps5::launcher
{
	// Where a game's parts are on this console (RPCS3's dev_hdd0 and caches as vfs.yml has them, the save data of the user games run as, the
	// launcher's pictures), the folders games are looked for in, and what is never deleted (the root and its folders, the config folder, the
	// trophies and licences, the drives' own folders, the title's folder).
	shelf::uninstall_places uninstall_places_of(const settings& s);

	// The game with this title ID runs now (RPCS3's own test, rpcs3qt's game_list_actions::IsGameRunning).
	bool game_running(const std::string& title_id);

	// The title IDs whose package markers a deletion changes (ps5::pkg::mark_removed): the title's and the names of the folders of dev_hdd0/game
	// that went (a package installs into game/<its title ID>/). Empty when no folder of dev_hdd0/game went.
	std::vector<std::string> removed_package_ids(const shelf::uninstall_plan& plan, const shelf::uninstall_result& result);

	// The plan and the deletion on a thread of their own, one at a time.
	class uninstaller
	{
	public:
		uninstaller();
		~uninstaller(); // waits for a deletion to end (one is never cut in the middle of a folder)

		// Works out what deleting `game` takes (shelf::plan_uninstall). A plan asked for before, not ready yet, is dropped. Not while deleting.
		void plan(const shelf::game_entry& game, std::vector<shelf::game_entry> library, shelf::uninstall_places places, bool running);

		// The plan, once it is ready (once).
		bool take_plan(shelf::uninstall_plan& out);

		// Deletes what `plan` names (shelf::run_uninstall; the saves only `with_saves`), then marks the title's package markers. `running` is asked
		// first. Not while deleting.
		void remove(shelf::uninstall_plan plan, bool with_saves, shelf::uninstall_places places, std::function<bool()> running);

		bool deleting() const;
		void progress(uint64_t& entries, uint64_t& bytes) const;

		// The deletion's end, once: its result, its plan, whether the saves were asked for, how many package markers changed.
		struct outcome
		{
			shelf::uninstall_result result;
			shelf::uninstall_plan plan;
			bool with_saves = false;
			size_t markers = 0;
			double seconds = 0.0;
		};

		bool take_outcome(outcome& out);

	private:
		struct state;
		std::unique_ptr<state> m;
	};
}
