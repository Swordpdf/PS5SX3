// RPCS3-PS5 (PS5SX3 TB15): "PS5SX3 data location": the whole root (games/, dev_hdd0/, dev_hdd1/, config/, cache/, logs/, savestates/, the
// shaders, iso/ ...) on a USB drive, extended storage or the M.2 SSD, while the app (eboot.bin, sce_sys, the helper, the installer) stays in
// the title's folder, where homebrew loaders start it. The pointer rpcs3-location.txt in the title's folder names the root (ps5_paths.h); this
// is its move, Settings > Library Settings > Game data location > Move everything on the shelf.
//
// The move is the game data folder's (ps5_hdd0.h move(): the copy into "<to>.moving" with a done list, so a move that stops goes on where it
// was; the check by both walks; the switch; the old copy kept until a game has started from the new place, deleted at the start after that),
// with the root's own parts:
//   - its record and done list are in the title's folder (rpcs3-location-move.txt, rpcs3-location-move-done.txt): the root moves, they stay;
//   - the logs and the shelf's own state (config/launcher.txt) change while the copy runs: they are copied last, as they are then;
//   - the copy's configuration files name the new root (ps5::paths::detail::fix_config_paths; the old texts in config/before-move);
//   - the switch writes the drive's id file (<drive>/PS5SX3/ps5sx3-data.txt) and the pointer. The title goes on in the old root until it
//     starts again (the root is chosen once a run): the launcher closes it.
// The old root is renamed "<root>.moved" and deleted by cleanup() (only a folder named rpcs3, never the root in use).
//
// The game data folder moved on its own (TB14, vfs.yml naming a drive's PS5SX3/dev_hdd0) stays where it is: vfs.yml goes with the root and
// still names it. dev_hdd0 in the root (the console's) goes with the root.
//
// Nothing here knows RPCS3 or the shelf. Host test: tools/ps5/tests/test-hdd0-ps5.sh (its root part).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_hdd0.h"

#include <atomic>
#include <functional>
#include <string>

namespace ps5::rootloc
{
	// The root next to eboot.bin ("<title folder>/rpcs3"), and a drive's ("<drive>/PS5SX3/rpcs3").
	std::string console_root(const std::string& title_folder);
	std::string root_on(const std::string& drive);

	// The move's record, its done list, the pointer (as config_files' choice), the live files, the switch's writes. `d`: where the drives are.
	ps5::hdd0::config_files files(const std::string& title_folder, const ps5::hdd0::drives& d = {});

	// Why the root cannot be moved now, in English (a text of the menu), or "": it is not the title folder's or the pointer's (rpcs3-root.txt,
	// /data/rpcs3), its drive is not connected, or a move of the game data folder stopped before its switch (`hdd0_journal`: its record).
	std::string why_not(const std::string& title_folder, const std::string& root, bool root_missing, const std::string& hdd0_journal,
		const ps5::hdd0::drives& d = {});

	// The move (job.from: the root now; job.to: console_root() or root_on(); job.to_console for the first). As ps5::hdd0::move().
	// PS5SX3 TB16.1: `free_space` and `root_for_sizes` as ps5::hdd0::config_files's (the helper's free bytes where the copy goes).
	ps5::hdd0::move_result move(const ps5::hdd0::move_job& job, const std::string& title_folder, ps5::hdd0::copier& c,
		const std::function<void(const ps5::hdd0::move_progress&)>& progress, const std::atomic<bool>& stop, const ps5::hdd0::drives& d = {},
		std::function<long long(const std::string&)> free_space = {}, const std::string& root_for_sizes = {});

	ps5::hdd0::pending read_pending(const std::string& title_folder);

	// A game started from `current_root`: the record of a switched move says "cleanup" then (the next start deletes the old root).
	bool confirm_switch(const std::string& title_folder, const std::string& current_root);

	// Deletes the old root of a switched, confirmed move (ps5::hdd0::cleanup() with the root's rules). True when nothing is left to delete.
	bool cleanup(const std::string& title_folder, const std::string& current_root, const std::function<void(uint64_t files)>& progress,
		const std::atomic<bool>& stop, std::string& error, const ps5::hdd0::drives& d = {});

	// The console's storage again, without a copy (the shelf's choice while the root's drive is not connected): the pointer says "console"
	// (its id kept for the log), a move that stopped before its switch is given up, a switched move's record goes (its old folder is kept,
	// never deleted: it is the console's root now). PS5SX3 uses it from its next start.
	bool use_console(const std::string& title_folder, std::string& error);
}
