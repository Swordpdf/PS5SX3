// RPCS3-PS5 launcher: a game's version (PS5SX3 TB15.3, AI-assisted; the owner: "can people select what update to be on for a game, we should
// add an option for that"). The shelf's Triangle > Game version (shelf/shelf_ui.cpp) asks what the game's versions are (version_lister: the
// update list from Sony's server, the downloads kept in <root>/cache/updates/<ID>/, the versions set aside in dev_hdd0/.ps5sx3-versions/<ID>/,
// the one installed in dev_hdd0/game/<ID>/), and a choice puts the game on that version (switch_game_version, on the launcher's scan job:
// the install panel shows the downloads and installs). shelf/shelf_versions.h says what moves where and why; this is the program's part.
//
// The automatic updates (update_games) and the packages found in the game folders (install_new_packages) leave a pinned game alone above its
// pin (game_version_pin, shelf::pin_allows); every update installed by them or by a change of version has its file list recorded first
// (versions_before_update / versions_after_update), so that a later change can move exactly the update's files.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_launcher.h"

#include "ps5/platform/ps5_pkg.h"
#include "ps5/shelf/shelf_library.h"
#include "ps5/shelf/shelf_versions.h"

#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace ps5::launcher
{
	// The pin of a title (config/game-versions/<ID>.txt; none when there is no file).
	shelf::version_pin game_version_pin(const std::string& title_id);

	// Each game's version as it starts (game_entry::update_version: a disc game's installed update, or empty) and its pin
	// (game_entry::version_pinned), for the shelf. A few small files a game.
	void mark_versions(std::vector<shelf::game_entry>& games);

	// What the updater and the package pass say of an update before it installs, and give back after.
	struct version_note
	{
		std::string title_id;
		std::string version;
		bool recorded = false;          // the file list was read and written (lists/<version>.txt)
		bool tracked = false;           // the record held (or began): the game's own files it writes over were kept
		std::vector<std::string> originals;
		bool sfo_kept = false;          // the game's PARAM.SFO from before was copied (it says which version the game counts as)
		bool no_room = false;           // the storage had no room for that copy: the update is not to be installed (no_room_for_update())
	};

	// Before an update's package (`path`, of `title_id`) installs: its file list recorded, and (while the record holds) the game's own files it
	// writes over kept. `listed`: the versions Sony's list has for the title (how a game with no record is known to have no update yet), may be
	// empty. Logged; stops the install (no_room) only when the storage is full.
	version_note versions_before_update(const std::string& title_id, const std::string& path, const std::vector<std::string>& listed);

	// After it: the record goes on (installed), or the originals and the PARAM.SFO go back (not installed: the update is offered again).
	void versions_after_update(const version_note& note, bool installed);

	// An update PS5SX3 was closed in (or the power went) never got to versions_after_update(), and the game counts as that update: its PARAM.SFO goes
	// back here, and the game's own files it had set aside. True when the game counts as its version from before again. (Not for an update that was
	// cut short again and again: ps5_pkg_start.h.)
	bool versions_after_cut(const std::string& title_id);

	// versions_after_cut() for every game: once when PS5SX3 starts, before the shelf looks for games (never while a package goes in).
	void versions_after_cuts();

	// The result of an update that is not begun (version_note::no_room); its package is kept, as after an install that failed.
	ps5::pkg::result no_room_for_update();

	// The package pass: an update package found in a folder, for a title whose pin does not allow its version, is left alone (true; logged once
	// through `told`).
	bool update_held_by_pin(const std::string& title_id, const std::string& version, const std::string& kind, std::set<std::string>& told);

	// PS5SX3 TB18.1: the version dev_hdd0/game/<ID> holds (its PARAM.SFO's APP_VER: an update, a disc's own data, an installed game), or empty.
	std::string hdd_app_version(const std::string& title_id);

	// The menu's facts and rows for a game (`library` for the copies of its title ID); fetches Sony's list (blocking, `stop` asked). PS5SX3 TB18.1:
	// with the game's frame-rate patches (`frame_rate`, empty: as for a game nobody chose anything for): the rows of the versions they fit name
	// them, and a line says when the automatic updates keep the game at the last of them.
	shelf::version_facts game_version_facts(const shelf::game_entry& game, const std::vector<shelf::game_entry>& library, const std::function<bool()>& stop,
		const frame_rate_source& frame_rate = {});

	// The menu's work on a thread of its own, one game at a time.
	class version_lister
	{
	public:
		version_lister();
		~version_lister();

		void ask(const shelf::game_entry& game, std::vector<shelf::game_entry> library, frame_rate_source frame_rate = {});
		bool take(shelf::version_facts& facts, shelf::version_menu& menu);
		bool busy() const;

	private:
		struct state;
		std::unique_ptr<state> m;
	};

	struct version_switch_result
	{
		bool ok = false;
		bool changed = false;        // something in dev_hdd0 changed (the library is read again)
		std::string version;         // the version the game is at now ("" its own)
		std::string error;           // why not (a text of the menu), or empty
		std::string detail;          // for the log
	};

	// Puts the game on the row's version, as shelf::plan_version plans it, with the facts the menu was made from: the pin written first, then
	// the version installed now set aside, a kept one moved back, the updates downloaded and installed. Blocks (the scan job). `report` shows
	// the downloads and installs on the install panel; `gate` as the updater's.
	version_switch_result switch_game_version(const shelf::version_facts& facts, const shelf::version_row& row, const std::function<bool()>& stop,
		const std::function<void(const package_progress&)>& report, const install_gate& gate);
}
