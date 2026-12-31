// RPCS3-PS5 (PS5SX3 TB8, AI-assisted): a game's patches for the shelf's Patches page (see ps5_launcher.h, "a game's patches"). The patch files are
// the ones the engine reads for a boot (RPCS3's patch.yml and imported_patch.yml, <serial>_patch.yml, then the title's database and PS5SX3's own
// patches), read once a run for a game's serial and version (the database is 1.2 MB of YAML); what the game will boot with (the recommended set
// under the person's patch_config.yml) is looked at each time the page opens.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher.h"

#include "ps5/filesystem/ps5_title_files.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_patch_defaults.h"
#include "ps5/platform/ps5_patch_switches.h"
#include "ps5/platform/ps5_rpcs3_db_fetch.h"

#include "Emu/system_utils.hpp"
#include "Loader/PSF.h"
#include "Utilities/File.h"
#include "Utilities/bin_patch.h"

#include <chrono>

namespace ps5::launcher
{
	namespace
	{
		struct read_patches
		{
			std::string serial;
			std::string version;
			std::vector<ps5::patchswitch::game_patch> patches;
		};

		std::vector<read_patches> s_read; // a few games a run: looked through

		// The version a game's patches are for as it is installed (an update's when dev_hdd0 holds one RPCS3 boots).
		std::string version_of(const shelf::game_entry& game)
		{
			std::string hdd_id, hdd_version;
			bool executable = false;

			if (!game.title_id.empty() && game.title_id.find('/') == std::string::npos && game.title_id[0] != '.')
			{
				const std::string dir = rpcs3::utils::get_hdd0_game_dir() + game.title_id + "/";

				if (fs::is_file(dir + "PARAM.SFO"))
				{
					const psf::registry sfo = psf::load_object(dir + "PARAM.SFO");
					hdd_id = std::string(psf::get_string(sfo, "TITLE_ID"));
					hdd_version = std::string(psf::get_string(sfo, "APP_VER"));

					if (hdd_version.empty())
					{
						hdd_version = std::string(psf::get_string(sfo, "VERSION"));
					}

					executable = fs::is_file(dir + "USRDIR/EBOOT.BIN");
				}
			}

			return ps5::patchswitch::installed_version(game.version, game.kind == "Installed", hdd_id, game.title_id, hdd_version, executable);
		}

		const std::vector<ps5::patchswitch::game_patch>& patches_of(const std::string& serial, const std::string& version)
		{
			for (const read_patches& r : s_read)
			{
				if (r.serial == serial && r.version == version)
				{
					return r.patches;
				}
			}

			const auto start = std::chrono::steady_clock::now();
			patch_engine::patch_map map;
			const std::vector<std::string> files = {patch_engine::get_patches_path() + "patch.yml", patch_engine::get_imported_patch_path(),
				patch_engine::get_patches_path() + serial + "_patch.yml", ps5::rpcs3db::downloaded_patch_file(), ps5::patchdefaults::patch_file(),
				ps5::patchdefaults::own_patch_file()}; // (TB21: the downloaded database where the engine reads it, ps5_append_shipped_patches)

			for (const std::string& file : files)
			{
				if (const fs::file text = ps5::titlefiles::open(file))
				{
					// TB8.1: a patch file that is not a map is refused by load() before any node of it is read (the PS5 build has no
					// exceptions, so yaml-cpp's BadSubscript on such a file ended the title here at every start).
					if (!patch_engine::load(map, file, text.to_string()))
					{
						ps5::log::info("LAUNCHER", "patches of %s: %s was not read (RPCS3.log says why)", serial.c_str(), file.c_str());
					}
				}
			}

			read_patches& r = s_read.emplace_back();
			r.serial = serial;
			r.version = version;
			r.patches = ps5::patchswitch::match(map, serial, version);
			ps5::log::info("LAUNCHER", "patches of %s %s: %zu, from the patch files read in %.2f s", serial.c_str(), version.c_str(), r.patches.size(),
				std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
			return r.patches;
		}

		// The recommended patches the game would boot with (the plan the launcher makes before a boot: off for a game with its own configuration or
		// its recommended settings off, the frame-rate ones only with their settings), as a patch configuration. PS5SX3 TB9: and in `required` the
		// ones it needs to run, which are in it whatever the plan's switches say.
		patch_engine::patch_map recommended(const shelf::game_entry& game, const shelf::game_state* state, patch_engine::patch_map& required)
		{
			patch_engine::patch_map map;
			const game_defaults d = decide_game_defaults(game, state);

			if (d.patches.on || d.patches.required)
			{
				const ps5::patchdefaults::game_patches listed = ps5::patchdefaults::patches_for(game.title_id);
				ps5::patchdefaults::fill(map, ps5::patchdefaults::plan_rows(listed.rows, d.patches.on, d.patches.frame_rate, d.patches.required), d.patches.chosen);

				if (d.patches.required)
				{
					ps5::patchdefaults::fill(required, ps5::patchdefaults::required_rows(listed.rows));
				}
			}

			return map;
		}
	}

	void forget_read_patches()
	{
		s_read.clear();
	}

	shelf::patch_page game_patches_page(const shelf::game_entry& game, const shelf::game_state* state)
	{
		shelf::patch_page page;
		page.version = version_of(game);

		if (game.title_id.empty())
		{
			return page;
		}

		std::vector<ps5::patchswitch::game_patch> patches = patches_of(game.title_id, page.version);
		std::string person;

		if (const fs::file file{patch_engine::get_patch_config_path()})
		{
			person = file.to_string();
		}

		patch_engine::patch_map required;
		const patch_engine::patch_map defaults = recommended(game, state, required);
		ps5::patchswitch::apply_state(patches, defaults, person, page.error, required);
		size_t on = 0, chosen = 0, suggested = 0, needed = 0;

		for (const ps5::patchswitch::game_patch& p : patches)
		{
			page.rows.push_back({p.description, p.author, p.notes, p.group, p.on, p.recommended, p.required});
			on += p.on ? 1 : 0;
			chosen += p.chosen ? 1 : 0;
			suggested += p.recommended ? 1 : 0;
			needed += p.required ? 1 : 0;
		}

		// (the count of the required ones only when there are any: the line of every other game stays as it was)
		const std::string required_words = needed ? ", " + std::to_string(needed) + " required" : std::string();
		ps5::log::info("LAUNCHER", "Patches page: %s %s: %zu patch(es), %zu on, %zu recommended, %zu with a switch of the person's%s%s%s", game.title_id.c_str(),
			page.version.c_str(), patches.size(), on, suggested, chosen, required_words.c_str(), page.error.empty() ? "" : "; ", page.error.c_str());
		return page;
	}

	bool switch_game_patch(const shelf::game_entry& game, int index, bool on, std::string& error)
	{
		static const std::vector<ps5::patchswitch::game_patch> none;
		const std::string version = version_of(game);
		const std::vector<ps5::patchswitch::game_patch>& patches = game.title_id.empty() ? none : patches_of(game.title_id, version);

		if (index < 0)
		{
			// Back to the recommended set: every switch of the person's for the game's patches goes.
			std::vector<ps5::patchswitch::keys> places;

			for (const ps5::patchswitch::game_patch& p : patches)
			{
				places.insert(places.end(), p.places.begin(), p.places.end());
			}

			if (!ps5::patchswitch::write_switches(places, false, true, error))
			{
				ps5::log::warning("LAUNCHER", "Patches page: %s %s back to the recommended patches: %s", game.title_id.c_str(), version.c_str(), error.c_str());
				return false;
			}

			ps5::log::info("LAUNCHER", "Patches page: %s %s back to the recommended patches (the person's switches of its %zu patch(es) taken out of patch_config.yml)",
				game.title_id.c_str(), version.c_str(), patches.size());
			return true;
		}

		if (static_cast<size_t>(index) >= patches.size())
		{
			error = "no such patch";
			return false;
		}

		const ps5::patchswitch::game_patch& p = patches[static_cast<size_t>(index)];

		if (!ps5::patchswitch::write_switches(p.places, on, false, error))
		{
			ps5::log::warning("LAUNCHER", "Patches page: \"%s\" for %s %s not changed: %s", p.description.c_str(), game.title_id.c_str(), version.c_str(), error.c_str());
			return false;
		}

		ps5::log::info("LAUNCHER", "Patches page: \"%s\" turned %s for %s %s (%zu place(s) in patch_config.yml): at the game's next start", p.description.c_str(),
			on ? "on" : "off", game.title_id.c_str(), version.c_str(), p.places.size());
		return true;
	}
}
