// RPCS3-PS5 launcher ("the shelf"): Clear caches (PS5SX3 TB15, AI-assisted). Triangle on a game > Clear caches offers three choices, each with
// its size: the shaders (shaders_cache/), the PPU and SPU caches (everything else of the title's cache: the compiled PPU objects, spu-*.dat, ...)
// or everything; Settings > System Settings > Clear all caches clears every game's and RPCS3's debug dumps (ppu_progs/, spu_progs/, shaderlog/).
// The next start rebuilds them (a longer first start, some shader stutter at first): it is for a crash that keeps coming back or glitches after
// an update. The system cache (dev_hdd1) is in RAM and not touched.
//
// Where they are: RPCS3's per-title caches folder (rpcs3::utils::get_cache_dir(), <root>/cache/cache/) holds <TITLE_ID>/ppu-<hash>-<module>/ with
// the PPU objects, the SPU cache and shaders_cache/ in it; the debug dumps are in the cache folder itself (<root>/cache/). A game's caches are
// the folders of its title IDs (the game's own, and those of the library's other copies of the same title, a disc and its PSN version: the
// launcher gives them), as Delete Game finds them (shelf_uninstall.h: <caches>/<ID>).
//
// What is deleted stays inside those folders: a path is one, two or three names below the per-title caches folder, or one name below a debug
// dump folder, with no symbolic link on the way (a link found is removed itself, never followed) and no other drive (a folder of another drive
// is not gone into). PS5SX3 TB14.1's lesson: an entry is never taken as absent because one call did not answer for it. What an entry is comes
// from readdir()'s type, lstat() (a link), stat(), opendir() and open() in turn; whether a folder is a link from readdir()'s type or lstat(),
// and when neither answers, from realpath() (the folder's real path must be its parent's plus its name). An entry none of them can tell is
// counted (sizes say "at least") and stops the clear with its path in the log: nothing is skipped without a word. Folders the clear empties are
// removed with rmdir() only (which never takes a folder with something left in it). PS5SX3 TB18.1: a path given alone (the plan's, the
// folders on its way) takes readdir()'s type from its folder's listing (ps5/filesystem/ps5_entry.h): in the title on the console lstat() and
// realpath() fail for every path, and every TB18 clear stopped at the title's cache folder.
//
// Plain C++ and POSIX calls the title can import (no RPCS3, no std::filesystem). tools/ps5/tests/test-cache-clear-ps5.sh tests it on a fake
// cache folder.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace shelf
{
	enum class cache_choice : uint8_t
	{
		shaders,    // the shaders (every shaders_cache/ of the title's caches)
		code,       // the PPU and SPU caches: everything else of the title's caches
		everything, // all of the title's caches (Clear all caches: every title's, and the debug dumps)
	};

	struct cache_places
	{
		std::string caches; // RPCS3's per-title caches folder (<root>/cache/cache/): <TITLE_ID>/ in it
		std::string root;    // the cache folder (<root>/cache/): the debug dumps ppu_progs/, spu_progs/, shaderlog/ in it
	};

	struct cache_path
	{
		cache_choice part = cache_choice::code; // shaders or code (Clear all caches: everything)
		std::string path;      // no trailing '/'
		uint64_t bytes = 0;    // the files' sizes
		uint64_t entries = 0;  // files, links and folders, itself included
		uint64_t unknown = 0;  // entries that could not be told (their sizes are not in bytes; the clear stops at them)
		bool link = false;     // a symbolic link: removed itself
	};

	struct cache_plan
	{
		std::string key;                 // the game's (game_entry::key), empty for every game's
		std::vector<std::string> ids;    // the title IDs whose caches these are (empty for every game's)
		std::vector<cache_path> paths;   // what a clear can delete
		std::vector<std::string> holders; // folders a clear empties are removed after it (rmdir only): the title folders, their ppu-* folders
		bool all = false;                // Clear all caches

		// What a choice frees (everything: all of it), and the entries it meets that could not be told. (Here, so that the shelf's interface,
		// which shows them, needs nothing else of this file.)
		uint64_t bytes(cache_choice choice) const
		{
			uint64_t n = 0;

			for (const cache_path& p : paths)
			{
				n += choice == cache_choice::everything || p.part == choice ? p.bytes : 0;
			}

			return n;
		}

		uint64_t unknown(cache_choice choice) const
		{
			uint64_t n = 0;

			for (const cache_path& p : paths)
			{
				n += choice == cache_choice::everything || p.part == choice ? p.unknown : 0;
			}

			return n;
		}
	};

	struct cache_progress
	{
		std::atomic<uint64_t> entries{0};
		std::atomic<uint64_t> bytes{0};
	};

	struct cache_result
	{
		bool done = false;            // everything the choice names went
		uint64_t files = 0;           // files and links removed
		uint64_t folders = 0;         // folders removed
		uint64_t bytes = 0;           // what the files held
		std::string error;            // why it stopped (English, a text of the menu), or empty
		std::string error_path;
		int error_number = 0;
		std::vector<std::string> removed; // the plan's paths that went whole (each logged), and the folders emptied and removed
	};

	namespace cache_reason
	{
		constexpr const char* outside = "It is not in the cache folder, so nothing was deleted.";
		constexpr const char* unknown = "An entry in it could not be read.";
		constexpr const char* other_drive = "Another drive is mounted inside it.";
		constexpr const char* failed = "It could not be deleted.";
	}

	// A game's caches (`ids`: its title IDs; one that cannot name a folder is left out), or with `all` every title's and the debug dumps. Reads
	// and changes nothing else.
	cache_plan plan_cache_clear(const cache_places& places, const std::vector<std::string>& ids);
	cache_plan plan_cache_clear_all(const cache_places& places);

	// Deletes what `choice` names of `plan` (Clear all caches: everything), each path checked again first; stops at the first error. The folders
	// emptied go with rmdir().
	cache_result run_cache_clear(const cache_plan& plan, cache_choice choice, const cache_places& places, cache_progress* progress = nullptr);

	const char* cache_choice_name(cache_choice choice); // "shaders", "ppu+spu", "everything" (the log's)

	namespace cache_test
	{
		// The host test's stand-ins for what the console's calls did (TB14.1): lstat() failing, readdir() without types, stat() giving an odd
		// mode, realpath() failing.
		enum : int { no_lstat = 1, unknown_dtype = 2, odd_mode = 4, no_realpath = 8 };
		void set_flags(int flags);
	}
}
