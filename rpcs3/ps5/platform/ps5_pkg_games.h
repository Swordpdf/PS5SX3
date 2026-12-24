// RPCS3-PS5 (PS5SX3 TB24, AI-assisted; the owner, 2026-11-21: "i need carbon installed"): the "[GO]" packages, theme-installer packages
// whose entries are a disc folder in dev_hdd0/GAMES/<title ID>/. Need for Speed Carbon's "[BLUS30016]-[GO]_Part1/2/3.pkg" are three of
// them: each a whole package (debug-signed, content type 9 Theme, content ID CUSTOM-INSTALLER_00-...), every entry under
// "../../dev_hdd0/GAMES/BLUS30016/" (PS3_DISC.SFB, PS3_GAME/...), the small files in all three and the big ones spread across them.
// RPCS3 refuses them ("PKG entry path escapes installation directory"). PS5SX3 puts them where its own game folders are: games/<ID>/
// (ps5::paths::games_dir), each part into the same folder, which the shelf then finds as a game folder (Crypto/unpkg.cpp).
//
// This header is the decision alone (no file system): which packages are such, and where an entry goes.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::pkg::games_folder
{
	inline constexpr std::string_view k_root = "../../dev_hdd0/GAMES/";

	// A title ID as such folders are named: four capitals, five digits ("BLUS30016").
	inline bool title_id_ok(std::string_view id)
	{
		if (id.size() != 9)
		{
			return false;
		}

		for (size_t i = 0; i < 9; i++)
		{
			const char c = id[i];

			if (i < 4 ? !(c >= 'A' && c <= 'Z') : !(c >= '0' && c <= '9'))
			{
				return false;
			}
		}

		return true;
	}

	// The folders above the game's own ("../../dev_hdd0", "../../dev_hdd0/GAMES", and "../../dev_hdd0/GAMES/<ID>" itself), with or without a
	// closing '/': the package makes them, PS5SX3 has them already.
	inline bool is_parent_folder(std::string_view name, std::string_view id)
	{
		while (name.ends_with('/'))
		{
			name.remove_suffix(1);
		}

		return name == "../../dev_hdd0" || name == "../../dev_hdd0/GAMES" || (name.starts_with(k_root) && name.substr(k_root.size()) == id);
	}

	// Whether a path in the game's folder names ".." anywhere, or starts at the root (such a package is not taken as one: RPCS3 refuses it).
	inline bool climbs(std::string_view rel)
	{
		if (rel.starts_with('/') || rel.starts_with('\\'))
		{
			return true;
		}

		size_t start = 0;

		while (start <= rel.size())
		{
			size_t end = rel.find_first_of("/\\", start);
			end = end == std::string_view::npos ? rel.size() : end;

			if (rel.substr(start, end - start) == "..")
			{
				return true;
			}

			start = end + 1;
		}

		return false;
	}

	// The game's title ID when every entry of the package is in "../../dev_hdd0/GAMES/<ID>/" (or is one of the folders above it) and at least
	// one is in it; nothing for every other package (what RPCS3 does with it stays as it is).
	inline std::optional<std::string> title_of(const std::vector<std::string>& names)
	{
		std::string id;

		for (const std::string& name : names)
		{
			if (name.starts_with(k_root) && name.size() > k_root.size() + 9 && name[k_root.size() + 9] == '/')
			{
				id = name.substr(k_root.size(), 9);
				break;
			}
		}

		if (!title_id_ok(id))
		{
			return std::nullopt;
		}

		const std::string prefix = std::string(k_root) + id + "/";
		bool any = false;

		for (const std::string& name : names)
		{
			if (is_parent_folder(name, id))
			{
				continue;
			}

			if (!name.starts_with(prefix) || name.size() == prefix.size() || climbs(std::string_view(name).substr(prefix.size())))
			{
				return std::nullopt;
			}

			any = true;
		}

		return any ? std::optional<std::string>(id) : std::nullopt;
	}

	// An entry's path in games/<ID>/: "" for a folder above it (left out), nothing for an entry that is not the game's (refused, as before).
	// The path it gives is checked as every entry's is (it may not leave the folder).
	inline std::optional<std::string> mapped(std::string_view name, std::string_view id)
	{
		if (is_parent_folder(name, id))
		{
			return std::string();
		}

		const std::string prefix = std::string(k_root) + std::string(id) + "/";

		if (!name.starts_with(prefix) || name.size() == prefix.size())
		{
			return std::nullopt;
		}

		return std::string(name.substr(prefix.size()));
	}
}
