// PS5SX3 TB23 (AI-assisted; a tester via the owner, 2026-11-21: "it would be cool if the game updated immediately to its newest version in
// the first boot so I wouldn't need to compile modules for games I didn't even know had updates"): the hand-over between the launcher and
// RPCS3's boot for a disc game's first start. Its updates wait for its disc's own data (INSDIR, PKGDIR, PS3_EXTRA), which RPCS3 installs in
// Emu::Load; the launcher sets a function here before the boot, and Load calls it right after that data went in, before it picks the
// executable ("Updates found" switches to the update's) and before anything compiles. The discs of before_first_run
// get them there as well; every other disc without own data gets them from its second start on. Header only: System.cpp needs no launcher header.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>

namespace ps5::bootupdate
{
	inline std::mutex& state_mutex()
	{
		static std::mutex m;
		return m;
	}

	inline std::function<void(const std::string&, bool)>& state_fn()
	{
		static std::function<void(const std::string&, bool)> fn;
		return fn;
	}

	// The disc games that get their updates before their very first run, although their disc has no data of its own: their disc's version ended
	// badly far more often than their update on the same consoles (1.0, sessions of consoles that ran both: Fight Night Champion 35 of 56 and 5 of
	// 154, Top Spin 4 10 of 11 and 5 of 42, Blur 49 of 76 and 76 of 200, Killzone 2 14 of 36 and 9 of 53, LittleBigPlanet 9 of 59 and 6 of 157).
	// Not every disc game: over all the others it was no better, and some are worse with their update (Max Payne 3, Portal 2, Grand Theft Auto IV
	// Complete Edition). An update of more than 300 MB waits for the home screen here too (update_games). (AI-assisted)
	inline bool before_first_run(std::string_view title_id)
	{
		constexpr std::string_view ids[] = {
			"BLES01039", "BLUS30608",                                        // Fight Night Champion
			"BLES00668", "BLUS30427",                                        // Top Spin 4
			"BLES00759", "BLUS30295",                                        // Blur
			"BCAS20066", "BCES00081", "BCUS98116",                           // Killzone 2
			"BCAS20078", "BCES00141", "BCES00611", "BCUS98148", "BCUS98208", // LittleBigPlanet
		};

		return std::find(std::begin(ids), std::end(ids), title_id) != std::end(ids);
	}

	// The launcher, before a game's boot (and with an empty function after it).
	inline void set(std::function<void(const std::string& title_id, bool own_data)> fn)
	{
		std::lock_guard lock(state_mutex());
		state_fn() = std::move(fn);
	}

	// Emu::Load, at a game's first start from its disc, after the disc's own data went in (`own_data`), or when it has none: the game's updates
	// now (returns when they are in, or nothing was to do).
	inline void run(const std::string& title_id, bool own_data)
	{
		std::function<void(const std::string&, bool)> fn;

		{
			std::lock_guard lock(state_mutex());
			fn = state_fn();
		}

		if (fn)
		{
			fn(title_id, own_data);
		}
	}
}
