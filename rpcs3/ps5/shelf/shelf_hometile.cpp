// RPCS3-PS5 launcher ("the shelf"): a game's home screen tile in its options column (see shelf_hometile.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_hometile.h"

#include <array>
#include <utility>

namespace shelf
{
	namespace
	{
		// The column's texts (English: the menu's tables translate them).
		constexpr const char* k_add = "Add to Home Screen";
		constexpr const char* k_remove = "Remove from Home Screen";
		constexpr const char* k_adding = "Adding to Home Screen…";
		constexpr const char* k_removing = "Removing from Home Screen…";
		constexpr const char* k_on = "On the home screen";
		constexpr const char* k_being_made = "Home screen tile: being made";
		constexpr const char* k_after_close = "Home screen tile: appears once PS5SX3 is closed";
		constexpr const char* k_smp = "Home screen tile: waiting for ShadowMount+";
		constexpr const char* k_moment = "Home screen tile: appears in a moment";
		constexpr const char* k_goes_after_close = "Home screen tile: goes once PS5SX3 is closed";
		constexpr const char* k_being_removed = "Home screen tile: being removed";
		constexpr const char* k_no_space = "Home screen tile: could not be made (not enough free space)";
		constexpr const char* k_no_slot = "Home screen tile: could not be made (all home screen tiles are in use)";
		constexpr const char* k_no_game = "Home screen tile: could not be made (the game was not found)";
		constexpr const char* k_failed = "Home screen tile: could not be made (see the helper's log)";
		constexpr const char* k_no_helper = "Home screen tile: the PS5SX3 Helper is not running";
		constexpr const char* k_no_answer = "Home screen tile: the PS5SX3 Helper did not answer";

		constexpr std::array<std::pair<home_tile_phase, const char*>, 16> k_names = {{
			{home_tile_phase::none, "none"},
			{home_tile_phase::asking_add, "asking_add"},
			{home_tile_phase::asking_remove, "asking_remove"},
			{home_tile_phase::building, "building"},
			{home_tile_phase::waiting_app, "waiting_app"},
			{home_tile_phase::waiting_smp, "waiting_smp"},
			{home_tile_phase::registering, "registering"},
			{home_tile_phase::on, "on"},
			{home_tile_phase::removing_app, "removing_app"},
			{home_tile_phase::removing, "removing"},
			{home_tile_phase::failed_nospace, "failed_nospace"},
			{home_tile_phase::failed_limit, "failed_limit"},
			{home_tile_phase::failed_nogame, "failed_nogame"},
			{home_tile_phase::failed_other, "failed_other"},
			{home_tile_phase::no_answer, "no_answer"},
			{home_tile_phase::leaving, "leaving"},
		}};

		home_tile_row row(bool active, bool remove, const char* label, const char* status)
		{
			home_tile_row r;
			r.shown = true;
			r.active = active;
			r.remove = remove;
			r.label = label;
			r.status = status;
			return r;
		}
	}

	home_tile_row home_tile_row_of(const home_tiles_view& view, const game_entry& game)
	{
		if (!view.known)
		{
			return {};
		}

		const auto it = view.games.find(game.key);
		const home_tile_game t = it == view.games.end() ? home_tile_game{} : it->second;
		// "Add" only for a game a tile can start (and not with nogametile); "Remove" whenever the helper has a tile for it.
		const bool may_add = t.eligible && game.problem.empty() && !view.off;
		const auto add_row = [&](const char* status) { return may_add ? row(true, false, k_add, status) : home_tile_row{}; };

		// (a helper that does not run, or one before game tiles: its state.txt is not trusted, nothing can be asked)
		if (!view.helper)
		{
			return add_row(k_no_helper);
		}

		switch (t.phase)
		{
		case home_tile_phase::asking_add: return row(false, false, k_adding, k_being_made);
		case home_tile_phase::asking_remove: return row(false, true, k_removing, k_being_removed);
		case home_tile_phase::building: return row(true, true, k_remove, k_being_made);
		case home_tile_phase::waiting_app: return row(true, true, k_remove, k_after_close);
		case home_tile_phase::waiting_smp: return row(true, true, k_remove, k_smp);
		case home_tile_phase::registering: return row(true, true, k_remove, k_moment);
		case home_tile_phase::on: return row(true, true, k_remove, k_on);
		case home_tile_phase::removing_app: return row(false, true, k_removing, k_goes_after_close);
		case home_tile_phase::removing: return row(false, true, k_removing, k_being_removed);
		case home_tile_phase::failed_nospace: return add_row(k_no_space);
		case home_tile_phase::failed_limit: return add_row(k_no_slot);
		case home_tile_phase::failed_nogame: return add_row(k_no_game);
		case home_tile_phase::failed_other: return add_row(k_failed);
		case home_tile_phase::no_answer: return add_row(k_no_answer);
		// PS5SX3 TB18.2 (the owner: removing a tile "is not that obvious"): Add again at once, and the line says when the old one goes
		case home_tile_phase::leaving: return add_row(k_goes_after_close);
		case home_tile_phase::none: break;
		}

		return add_row(nullptr);
	}

	home_tile_phase home_tile_phase_of(std::string_view status, std::string_view detail)
	{
		if (status == "building")
		{
			return home_tile_phase::building;
		}

		if (status == "waiting")
		{
			return detail == "app" ? home_tile_phase::waiting_app : home_tile_phase::waiting_smp;
		}

		if (status == "registering")
		{
			return home_tile_phase::registering;
		}

		if (status == "ok" || status == "refreshing")
		{
			return home_tile_phase::on;
		}

		if (status == "removing")
		{
			return detail == "app" ? home_tile_phase::removing_app : home_tile_phase::removing;
		}

		// (a word of a later helper: the tile is there, being made as far as this title knows)
		return home_tile_phase::building;
	}

	home_tile_phase home_tile_failure_of(std::string_view result)
	{
		constexpr std::string_view failed = "failed:";

		if (result.size() < failed.size() || result.substr(0, failed.size()) != failed)
		{
			return home_tile_phase::none;
		}

		const std::string_view why = result.substr(failed.size());
		return why == "nospace" ? home_tile_phase::failed_nospace : why == "limit" ? home_tile_phase::failed_limit :
			why == "nogame" ? home_tile_phase::failed_nogame : home_tile_phase::failed_other;
	}

	bool home_tile_present(home_tile_phase phase)
	{
		switch (phase)
		{
		case home_tile_phase::building:
		case home_tile_phase::waiting_app:
		case home_tile_phase::waiting_smp:
		case home_tile_phase::registering:
		case home_tile_phase::on:
		case home_tile_phase::removing_app:
		case home_tile_phase::removing:
			return true;
		default:
			return false;
		}
	}

	const char* home_tile_phase_name(home_tile_phase phase)
	{
		for (const auto& [p, name] : k_names)
		{
			if (p == phase)
			{
				return name;
			}
		}

		return "?";
	}

	bool home_tile_phase_from_name(std::string_view name, home_tile_phase& out)
	{
		for (const auto& [p, n] : k_names)
		{
			if (name == n)
			{
				out = p;
				return true;
			}
		}

		return false;
	}
}
