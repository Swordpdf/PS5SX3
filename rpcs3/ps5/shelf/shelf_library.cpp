// RPCS3-PS5 launcher ("the shelf"): what the launcher knows about a game (see shelf_library.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_library.h"

#include <cstdio>
#include <string_view>

namespace shelf
{
	std::string format_size(uint64_t bytes)
	{
		char text[32];

		if (bytes >= (1ull << 30) * 10)
		{
			std::snprintf(text, sizeof(text), "%.0f GB", static_cast<double>(bytes) / (1ull << 30));
		}
		else if (bytes >= (1ull << 30))
		{
			std::snprintf(text, sizeof(text), "%.1f GB", static_cast<double>(bytes) / (1ull << 30));
		}
		else if (bytes >= (1ull << 20))
		{
			std::snprintf(text, sizeof(text), "%.0f MB", static_cast<double>(bytes) / (1ull << 20));
		}
		else if (bytes)
		{
			std::snprintf(text, sizeof(text), "%.0f KB", static_cast<double>(bytes) / 1024.0);
		}
		else
		{
			return {};
		}

		return text;
	}

	std::string best_resolution(uint32_t bits)
	{
		if (bits & 8)
		{
			return "1080p";
		}

		if (bits & 4)
		{
			return "720p";
		}

		if (bits & (2 | 32))
		{
			return "576p";
		}

		if (bits & (1 | 16))
		{
			return "480p";
		}

		return {};
	}

	bool is_ps3_product_id(const std::string& id)
	{
		if (id.size() != 9 || !(id.compare(0, 2, "BC") == 0 || id.compare(0, 2, "BL") == 0 || id.compare(0, 2, "NP") == 0 || id.compare(0, 4, "MRTC") == 0 ||
			id.compare(0, 2, "HC") == 0 || id.compare(0, 2, "HL") == 0 || id.compare(0, 2, "HP") == 0))
		{
			// PS5SX3: a PS3 game packaged anew, with Sony's number but an H as its first letter (HPEB00857 is The House of the Dead 4, NPEB00857;
			// HLES01195 is Tomb Raider Anniversary, of the disc BLES01195), needs the firmware as the original does. (AI-assisted)
			return id.size() == 9 && id[0] == 'H' && (is_ps3_product_id('N' + id.substr(1)) || is_ps3_product_id('B' + id.substr(1)));
		}

		for (size_t i = 2; i < 4; i++)
		{
			if (id[i] < 'A' || id[i] > 'Z')
			{
				return false;
			}
		}

		for (size_t i = 4; i < 9; i++)
		{
			if (id[i] < '0' || id[i] > '9')
			{
				return false;
			}
		}

		return true;
	}

	const char* base_game_file(const std::string& id)
	{
		return id == "NPUB31088" || id == "NPEB01235" ? "stream.dat" : nullptr;
	}

	bool is_ps1_classic(const game_entry& game)
	{
		const std::string_view tail = k_ps1_classic_file;
		return game.kind == "Installed" && game.path.size() > tail.size() && std::string_view(game.path).substr(game.path.size() - tail.size()) == tail;
	}

	bool is_extra_game_dir(std::string_view name)
	{
		return name.size() == 8 && name.substr(0, 6) == "PS3_GM" && name[6] >= '0' && name[6] <= '9' && name[7] >= '0' && name[7] <= '9';
	}

	bool is_image_extra_game(const game_entry& g)
	{
		return g.kind == "Disc image" && !g.game_dir.empty();
	}

	std::string disc_path_of(const game_entry& g)
	{
		if (g.kind != "Game folder" || g.game_dir.empty())
		{
			return g.path;
		}

		// (<disc>/PS3_GM01, with or without a '/' at its end: the folder above it)
		std::string path = g.path;

		while (path.size() > 1 && path.back() == '/')
		{
			path.pop_back();
		}

		const size_t slash = path.find_last_of('/');
		return slash == std::string::npos || slash == 0 || path.substr(slash + 1) != g.game_dir ? g.path : path.substr(0, slash);
	}

	std::string region_of(const std::string& id)
	{
		if (id.size() < 4)
		{
			return {};
		}

		// The third letter of a title ID is the region: BLUS, BCUS (United States), BLES, BCES (Europe), BLJM, BCJS (Japan), BLAS, BCAS (Asia), BLKS (Korea).
		switch (id[2])
		{
		case 'U': return "USA";
		case 'E': return "Europe";
		case 'J': return "Japan";
		case 'A': return "Asia";
		case 'K': return "Korea";
		case 'H': return "Hong Kong";
		default: return {};
		}
	}

	std::string format_ago(int64_t then, int64_t now)
	{
		if (then <= 0)
		{
			return {};
		}

		const int64_t d = now - then;
		char text[48];

		if (d < 90)
		{
			return "just now";
		}

		if (d < 90 * 60)
		{
			std::snprintf(text, sizeof(text), "%lld minutes ago", static_cast<long long>((d + 30) / 60));
		}
		else if (d < 36 * 3600)
		{
			const long long h = static_cast<long long>((d + 1800) / 3600);
			std::snprintf(text, sizeof(text), h == 1 ? "%lld hour ago" : "%lld hours ago", h);
		}
		else
		{
			const long long days = static_cast<long long>((d + 43200) / 86400);
			std::snprintf(text, sizeof(text), days == 1 ? "%lld day ago" : "%lld days ago", days);
		}

		return text;
	}

	std::string format_duration(int64_t seconds)
	{
		if (seconds <= 0)
		{
			return {};
		}

		char text[48];

		if (seconds < 60)
		{
			return "less than a minute";
		}

		const long long minutes = static_cast<long long>(seconds / 60);

		if (minutes < 60)
		{
			std::snprintf(text, sizeof(text), "%lld min", minutes);
		}
		else
		{
			std::snprintf(text, sizeof(text), "%lld h %lld min", minutes / 60, minutes % 60);
		}

		return text;
	}
}
