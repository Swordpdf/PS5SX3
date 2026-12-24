// RPCS3-PS5 launcher ("the shelf"): a game's home screen tile (PS5SX3 game tiles, helper 23), as its options column (Triangle) shows it.
//
// The PS5SX3 Helper makes a lasting PS5 home screen tile for a game when the shelf asks it (launcher/ps5_launcher_hometile.h: a request file
// in /data/ps5sx3-game-tiles/requests, and the helper's state.txt saying how each tile is). The launcher reads what the helper says once a
// second and gives the shelf what it means for each game (home_tiles_view); this file turns that into the column's row, "Add to Home Screen"
// or "Remove from Home Screen" (or the words of a request on its way, which Cross does not take), and the line under the game's facts.
//
// Nothing here reads a file or knows the helper: it is the table of the design (pure, for the host tests and the preview tool).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_library.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace shelf
{
	// Where a game's tile is, as the launcher understood the helper (and its own request files).
	enum class home_tile_phase : uint8_t
	{
		none,           // no tile, nothing asked
		asking_add,     // the shelf's own request to make one is there, not taken yet (at most 15 s)
		asking_remove,  // ... to take it off
		building,       // the helper makes the tile's folder
		waiting_app,    // made: the home screen gets it once PS5SX3 (any app) is closed
		waiting_smp,    // made: ShadowMount+ is busy or does not answer
		registering,    // ShadowMount+ took it: it shows in a moment
		on,             // on the home screen (or being updated after an update of PS5SX3)
		removing_app,   // being taken off: once PS5SX3 is closed (TB18.1: the launcher gives none of these two any more, a tile the
		removing,       // being taken off                     helper takes off is no tile: home_tile_phase_of's table and the preview)
		failed_nospace, // the last request for it failed: not enough free space on the console's storage
		failed_limit,   // ... every home screen tile of PS5SX3 is in use
		failed_nogame,  // ... the game was not found
		failed_other,   // ... another reason (the helper's log says it)
		no_answer,      // the shelf's own request was not taken in 15 s and was withdrawn (shown 10 s)
		leaving         // PS5SX3 TB18.2: its tile is being taken off and goes once PS5SX3 (any app) is closed; Add makes another one
	};

	struct home_tile_game
	{
		bool eligible = false; // a tile may be made for it (its path has a tile's form, its kind is one a tile starts; the launcher decides)
		home_tile_phase phase = home_tile_phase::none;
	};

	struct home_tiles_view
	{
		bool known = false;  // the launcher looked (without it the column has no such row: the preview tool, a title without the feature)
		bool helper = false; // a PS5SX3 Helper with game tiles (version 23 or newer) runs
		bool off = false;    // <root>/flags/nogametile (or the helper's): no new tiles; a tile there can still be removed
		std::map<std::string, home_tile_game> games; // by game_entry::key (a game not in it: no tile, none can be made)
	};

	struct home_tile_row
	{
		bool shown = false;
		bool active = false;          // Cross takes it (else the shelf says it is still working on the tile)
		bool remove = false;          // Cross asks for the tile to go (else for one to be made)
		const char* label = nullptr;  // English, a text of the menu
		const char* status = nullptr; // the line under the game's facts (English, a text of the menu), or null
	};

	// The row for `game` (never for the disc item: the caller leaves it out). A game with a problem gets no "Add" row.
	home_tile_row home_tile_row_of(const home_tiles_view& view, const game_entry& game);

	// The helper's state.txt words: a tile line's status and detail ("waiting", "app"); a request's result ("failed:nospace"; none for a
	// result that is not a failure).
	home_tile_phase home_tile_phase_of(std::string_view status, std::string_view detail);
	home_tile_phase home_tile_failure_of(std::string_view result);

	// The helper has a tile for the game (a tile line).
	bool home_tile_present(home_tile_phase phase);

	// The phase's name ("waiting_app"), and back (the preview tool's --home-tiles); false for another word.
	const char* home_tile_phase_name(home_tile_phase phase);
	bool home_tile_phase_from_name(std::string_view name, home_tile_phase& out);
}
