// PS5SX3 TB15: a game's file found when its name on the console differs only in case. A PS3 disc is ISO 9660/UDF, where a game may ask for
// "AUDIOEVENTS.SCHEMA.XML.Z" and get "audioevents.schema.xml.z"; a copy on the console's own file system (UFS) is case-sensitive, so the
// open fails with CELL_ENOENT (The Force Unleashed, BLUS30445: /dev_bdvd/PS3_GAME/USRDIR/SHARED/ASSETS/DEFSCHEMAS/AUDIOEVENTS.SCHEMA.XML.Z,
// then the game hung).
//
// Only after a lookup missed (sys_fs.cpp: open without O_CREAT, stat, opendir), and only for a game's own read paths (/dev_bdvd,
// /app_home, /dev_hdd0/game), each part of the path below the game's root that is not there is looked for in its folder without regard to
// ASCII case. Exactly one match: the path with it; none, or more than one (an ambiguous name: "a.txt" and "A.TXT"), the miss stays a miss.
// A normal hit costs nothing more; a created file keeps the name the game gave it. Folder listings and outcomes are kept in small LRU
// caches (a few seconds, since the game's data folder changes), so a game that asks for the same missing file again and again pays a few
// stats, not a listing.
//
// Nothing here knows RPCS3's file system: the caller hands it a stat and a listing (sys_fs.cpp gives fs::get_stat and fs::dir;
// tools/ps5/tests/casefs tests it on a real folder).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps5::casefs
{
	// The virtual roots a path's case fallback may work below, the deepest first ("/dev_bdvd/PS3_GAME" then "/dev_bdvd"; "/app_home";
	// "/dev_hdd0/game"): the caller takes the first whose host folder the path's host path is under (/dev_bdvd/PS3_GAME is a mount of its
	// own for a game on the HDD). Empty when the path is not a game's (the fallback is not tried).
	std::vector<std::string_view> game_roots(std::string_view vpath);

	// Whether a miss of `vpath` is looked into: a game's path, and not a file the game creates (O_CREAT: its name stays the game's).
	bool tried(std::string_view vpath, bool creating);

	// ASCII case-insensitive equality (the bytes of a UTF-8 name above 0x7f compare as they are).
	bool iequal(std::string_view a, std::string_view b);

	struct ops
	{
		std::function<bool(const std::string& path)> exists;                                    // a file or a folder is there
		std::function<bool(const std::string& dir, std::vector<std::string>& names)> list;      // the names in a folder (false: no folder)
	};

	enum class outcome
	{
		none,      // nothing found
		found,     // `path` is the file
		ambiguous, // more than one name matched at `path`'s part
	};

	struct resolved
	{
		outcome what = outcome::none;
		std::string path;   // found: the host path; ambiguous: the folder and the part asked for
	};

	class resolver
	{
	public:
		explicit resolver(ops o, size_t dirs = 64, size_t results = 256, std::chrono::milliseconds keep = std::chrono::seconds(5));

		// `local` (a host path under `floor`, the host folder of the game's root, which is not changed) when its parts are found without
		// regard to case. Thread-safe.
		resolved resolve(const std::string& floor, const std::string& local);

		// True the first time for `key` (the caller logs once per file); at most 4096 keys are remembered.
		bool first_time(const std::string& key);

		void clear();

		// For the test: how many folders were listed so far.
		size_t listings() const { return m_listings; }

	private:
		using clock = std::chrono::steady_clock;

		struct dir_entry
		{
			std::vector<std::string> names;
			clock::time_point at;
			std::list<std::string>::iterator lru;
		};

		struct result_entry
		{
			resolved r;
			clock::time_point at;
			std::list<std::string>::iterator lru;
		};

		const std::vector<std::string>* listing(const std::string& dir, clock::time_point now);
		resolved walk(const std::string& floor, const std::string& local, clock::time_point now);

		ops m_ops;
		size_t m_max_dirs, m_max_results;
		std::chrono::milliseconds m_keep;
		std::mutex m_mutex;
		std::unordered_map<std::string, dir_entry> m_dirs;
		std::list<std::string> m_dir_lru;
		std::unordered_map<std::string, result_entry> m_results;
		std::list<std::string> m_result_lru;
		std::unordered_set<std::string> m_said;
		size_t m_listings = 0;
	};
}
