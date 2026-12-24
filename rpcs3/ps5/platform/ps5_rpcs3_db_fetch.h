// RPCS3-PS5 (PS5SX3 TB21, AI-assisted): System Update > Download patches and settings: RPCS3's game patches and its config database, fetched,
// checked and stored under the title's own folder (ps5_rpcs3_db.h says what the two are). Nothing runs by itself: only the page's row starts
// it (the owner: "Manual button").
//
// Where the files go, and how they are used:
//   - <root>/patches/downloaded/patch.yml: the patch engine loads it after the person's own patch files and before the database the title
//     ships (ps5_append_shipped_patches), so a newer version of a patch replaces the shipped one, the person's own files still win, and
//     PS5SX3's own patches (game_patches/ps5sx3_patches.yml, loaded last) win where their version is higher. Patches it adds are off until
//     the person turns them on on the Patches page: the recommended list (patch_defaults.tsv) is the title's and does not change.
//   - <root>/config/game_configs_wiki/: the config database filtered as the shipped game_configs_wiki was (wiki_config_files), and a
//     DOWNLOADED.txt that says it is whole. The launcher reads it instead of the shipped folder when it is there (game_configs_wiki_dir);
//     PS5SX3's own game_configs, the options chosen on the shelf and a configuration file of the person's own still win over it.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Utilities/File.h"
#include "Utilities/bin_patch.h"

#include <cstddef>
#include <functional>
#include <string>

namespace ps5::rpcs3db
{
	inline constexpr const char* k_configs_done = "DOWNLOADED.txt";

	// (inline: the patch engine and the launcher ask for these without the fetch's code: the host tests link neither)
	inline std::string downloaded_patch_file() // <root>/patches/downloaded/patch.yml
	{
		return patch_engine::get_patches_path() + "downloaded/patch.yml";
	}

	inline std::string downloaded_configs_dir() // <root>/config/game_configs_wiki/
	{
		return fs::get_config_dir(true) + "game_configs_wiki/";
	}

	inline bool downloaded_configs_there() // that folder is whole (its DOWNLOADED.txt is there)
	{
		return fs::is_file(downloaded_configs_dir() + k_configs_done);
	}

	struct outcome
	{
		enum class state
		{
			failed,
			updated,
			up_to_date,
		};

		state patches = state::failed;
		std::size_t patch_hashes = 0;   // executables and programs the downloaded patch.yml has patches for
		std::string patch_error;        // why not (patches == failed)

		bool configs = false;
		std::size_t config_files = 0;   // games the filtered config database has settings for
		std::string config_timestamp;
		std::string config_error;       // why not (!configs)

		bool cancelled = false;
	};

	// Both downloads, one after the other (a few MB; tens of seconds on a slow line). Blocking: run it on a thread of its own. `cancelled` is
	// asked between the steps and inside the transfers.
	outcome download_all(const std::function<bool()>& cancelled);
}
