// RPCS3-PS5: Clear caches from the launcher (PS5SX3 TB15, AI-assisted). The XMB's Clear caches (Triangle on a game) and Clear all caches
// (Settings > System Settings) ask what there is (sizes), then for a clear; shelf/shelf_cache.h decides what goes and deletes it; this is the
// program's part: where RPCS3 keeps the caches on this console, which title IDs a game's caches are under, and a thread for the work (a big
// game's shader cache holds tens of thousands of files: the menu goes on moving meanwhile). Every folder or file removed is logged ([CACHE]).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_cache.h"
#include "ps5/shelf/shelf_library.h"

#include <memory>
#include <string>
#include <vector>

namespace ps5::launcher
{
	// RPCS3's per-title caches folder and the cache folder (the debug dumps) on this console.
	shelf::cache_places cache_places_now();

	// A game runs now (the shelf is not up then; a last check before a clear).
	bool any_game_running();

	// The title IDs a game's caches are under: its own, and those of the library's other copies of the same title (a disc and its PSN version).
	std::vector<std::string> cache_ids_of(const shelf::game_entry& game, const std::vector<shelf::game_entry>& library);

	// The sizes and the clear on a thread of their own, one at a time.
	class cache_clearer
	{
	public:
		cache_clearer();
		~cache_clearer(); // waits for a clear to end

		void plan(std::string key, std::vector<std::string> ids, bool all); // a game's (key, ids) or every game's (all)
		bool take_plan(shelf::cache_plan& out);

		void clear(shelf::cache_plan plan, shelf::cache_choice choice);
		bool busy() const; // working out the sizes or clearing
		bool clearing() const;
		uint64_t progress_bytes() const;
		bool take_result(shelf::cache_result& out, shelf::cache_plan& plan, shelf::cache_choice& choice);

	private:
		struct state;
		std::unique_ptr<state> m;
	};
}
