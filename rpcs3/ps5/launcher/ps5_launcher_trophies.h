// RPCS3-PS5: the launcher's trophies. RPCS3 keeps every trophy set a game registered in a folder of its own,
// dev_hdd0/home/<user>/trophy/<NP communication ID>_<nn>/ (see shelf/shelf_trophies.h); this reads those folders and finds the game
// each belongs to: the sets in the game's own TROPDIR (game_entry::trophy_sets, found by the scan) and the sets the game registered
// when it ran (config/trophy_sets.txt, ps5::trophies::remembered_sets()).
//
// Only POSIX calls, pugixml and the standard library, not RPCS3's fs:: or vfs::: it runs on the launcher's scan thread between
// games, when RPCS3's virtual file system is not there, and it is tested on its own on the host (tools/ps5/host/test-trophies.sh).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_library.h"
#include "ps5/shelf/shelf_trophies.h"

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ps5::launcher
{
	// Reads one set's folder (with or without a trailing '/'): the trophies from TROPCONF.SFM in its order, what is earned and when from
	// TROPUSR.DAT (a missing one, or one that does not read, leaves every trophy locked), and the pictures that are there. False, with the
	// reason in `why`, when TROPCONF.SFM is missing, too big, or not a list of trophies.
	bool read_trophy_set(const std::string& folder, shelf::trophy_set& out, std::string& why);

	// Every set under trophy_root (<hdd0>/home/<user>/trophy/), by folder name. RPCS3's folders of a set being installed
	// ("<set>.＄temp＄<number>") and what is not a folder are left out; a folder that does not read is logged (once a run) and left out.
	// When `cancel` becomes true it stops before the next set, and what it returns is not the whole folder: the launcher's scan thread
	// is joined by the frame loop ("Scan for games", a game starting), which must not wait for every set of a slow disk.
	std::map<std::string, shelf::trophy_set> read_trophy_sets(const std::string& trophy_root, const std::atomic<bool>* cancel = nullptr);

	// Game key -> the game's sets that are installed: first those its TROPDIR names, then those it registered (title ID -> set names),
	// each once. A game without any is not in the map.
	std::map<std::string, std::vector<shelf::trophy_set>> match_trophies(const std::vector<shelf::game_entry>& games,
		const std::map<std::string, shelf::trophy_set>& sets, const std::map<std::string, std::vector<std::string>>& remembered_by_title_id);

	// A CellRtcTick (microseconds since 0001-01-01, what TROPUSR.DAT holds) in unix seconds; 0 (no time known) for 0, for a time before
	// 1970, and for one from the year 3000 on, which only a damaged file holds.
	int64_t trophy_tick_to_unix(uint64_t tick);
}
