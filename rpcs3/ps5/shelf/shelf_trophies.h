// RPCS3-PS5 launcher ("the shelf"): a game's trophies as the launcher shows them. RPCS3 keeps one folder per trophy set,
// dev_hdd0/home/<user>/trophy/<NP communication ID>_<nn>/ (TROPCONF.SFM: the names, grades and descriptions; TROPUSR.DAT: what is
// earned and when; TROP<id>.PNG and ICON0.PNG: the pictures), made when a game first registers its set. The program reads them
// (launcher/ps5_launcher_trophies.cpp) and hands them to the interface (ui::set_trophies), which only draws what it is given.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace shelf
{
	// A trophy's grade, as TROPCONF.SFM names it (ttype "P", "G", "S", "B").
	enum class trophy_grade : uint8_t
	{
		unknown,
		platinum,
		gold,
		silver,
		bronze,
	};

	// What a grade counts towards a set's progress: the PS3's own weights (a platinum 180 points, gold 90, silver 30, bronze 15).
	constexpr int trophy_points(trophy_grade g)
	{
		switch (g)
		{
		case trophy_grade::platinum: return 180;
		case trophy_grade::gold: return 90;
		case trophy_grade::silver: return 30;
		case trophy_grade::bronze: return 15;
		default: return 0;
		}
	}

	struct trophy_entry
	{
		int id = 0;                        // TROPCONF's id: the picture is TROP<id, three digits>.PNG
		trophy_grade grade = trophy_grade::unknown;
		bool hidden = false;               // its name and description stay secret until it is earned
		bool unlocked = false;
		int64_t unlocked_at = 0;           // when it was earned, unix seconds (UTC); 0 when locked or unknown
		std::string name;
		std::string detail;                // its description
		std::string icon_path;             // its picture on the console's file system, or empty when there is none
	};

	struct trophy_set
	{
		std::string id;                    // the folder's name, the NP communication ID and its number: "NPWR00153_00"
		std::string title;                 // TROPCONF's title-name ("Killzone 2")
		std::string icon_path;             // the set's picture (ICON0.PNG), or empty
		std::vector<trophy_entry> trophies; // in TROPCONF's order

		int count() const { return static_cast<int>(trophies.size()); }

		int unlocked() const
		{
			return static_cast<int>(std::count_if(trophies.begin(), trophies.end(), [](const trophy_entry& t) { return t.unlocked; }));
		}

		int count(trophy_grade g) const
		{
			return static_cast<int>(std::count_if(trophies.begin(), trophies.end(), [g](const trophy_entry& t) { return t.grade == g; }));
		}

		int unlocked(trophy_grade g) const
		{
			return static_cast<int>(std::count_if(trophies.begin(), trophies.end(), [g](const trophy_entry& t) { return t.grade == g && t.unlocked; }));
		}

		// The progress the PS3 shows, 0 to 100: the earned points over all the points, rounded down (so 100 means every trophy).
		int percent() const
		{
			int earned = 0, total = 0;

			for (const trophy_entry& t : trophies)
			{
				total += trophy_points(t.grade);
				earned += t.unlocked ? trophy_points(t.grade) : 0;
			}

			if (total <= 0)
			{
				return trophies.empty() ? 0 : 100 * unlocked() / count();
			}

			return earned >= total ? 100 : std::min(99, 100 * earned / total);
		}

		// When the last trophy was earned (unix seconds), or 0.
		int64_t last_unlocked() const
		{
			int64_t last = 0;

			for (const trophy_entry& t : trophies)
			{
				last = std::max(last, t.unlocked ? t.unlocked_at : int64_t{0});
			}

			return last;
		}
	};
}
