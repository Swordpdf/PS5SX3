// RPCS3-PS5 (m81): the patches of the game that runs, for the home menu (see ps5_patch_menu.h). PS5SX3 TB8: the keys, the reading and the
// writing of patch_config.yml are ps5_patch_switches.cpp's, which the shelf's Patches page uses too; what is the running game's (its
// executable's hash, the patches the engine read for it, the recommended patches of the plan the boot had) is here.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_patch_menu.h"
#include "ps5_patch_defaults.h"
#include "ps5_patch_switches.h"
#include "ps5_sessionlog.h"

#include "ps5/logging/ps5_log.h"

#include "Emu/IdManager.h"
#include "Emu/System.h"
#include "Utilities/bin_patch.h"

#include <algorithm>
#include <mutex>

// ps5/platform/ps5_patch_defaults.cpp: the running game's recommended patches, as load_config() puts them under the person's file.
void ps5_patch_defaults_fill(patch_engine::patch_map& config_map);

namespace
{
	// A patch of the running game, with the keys patch_config.yml files it under (the ones of its file that matched the game).
	struct found
	{
		ps5::patchswitch::keys keys;
		std::string note;
		bool on_at_boot = false;
	};

	std::mutex s_mutex;
	std::vector<found> s_found; // what rows() listed last

	std::vector<found> collect()
	{
		std::vector<found> out;
		const std::string hash = Emu.GetExecutableHash();
		const std::string serial = Emu.GetTitleID();
		const std::string version = Emu.GetAppVersion();
		const auto* engine = g_fxo->try_get<patch_engine>();

		if (hash.empty() || serial.empty() || !engine)
		{
			return out;
		}

		const patch_engine::patch_map& map = engine->ps5_patches();

		for (const std::string& key : {hash, serial + "-" + hash})
		{
			const auto container = map.find(key);

			if (container == map.end())
			{
				continue;
			}

			for (const auto& [description, patch] : container->second.patch_info_map)
			{
				found f;

				// (the running executable's own patches: one for every game counts too)
				if (!ps5::patchswitch::find_keys(patch, serial, version, true, f.keys, f.on_at_boot))
				{
					continue;
				}

				f.keys.hash = key;
				f.keys.description = description;
				std::vector<std::string> notes;

				if (!patch.author.empty())
				{
					notes.push_back(patch.author);
				}

				if (!patch.notes.empty())
				{
					// The first line, and not too long for the menu.
					std::string n = patch.notes.substr(0, patch.notes.find('\n'));
					notes.push_back(n.size() > 110 ? n.substr(0, 107) + "..." : n);
				}

				if (!patch.patch_group.empty())
				{
					notes.push_back("one of the group \"" + patch.patch_group + "\"");
				}

				f.note = fmt::merge(notes, " - ");
				out.push_back(std::move(f));
			}
		}

		std::sort(out.begin(), out.end(), [](const found& a, const found& b) { return a.keys.description < b.keys.description; });
		return out;
	}
}

namespace ps5::patchmenu
{
	std::vector<row> rows()
	{
		std::lock_guard lock(s_mutex);
		s_found = collect();

		// What patch_config.yml says now (with the recommended patches under it, as the next boot reads it).
		const patch_engine::patch_map config = patch_engine::load_config();
		// ... and the recommended patches alone (on unless the person's file says otherwise).
		patch_engine::patch_map defaults;
		ps5_patch_defaults_fill(defaults);
		std::vector<row> out;

		for (const found& f : s_found)
		{
			row& r = out.emplace_back();
			r.description = f.keys.description;
			r.note = f.note;
			r.on_at_boot = f.on_at_boot;
			r.on = ps5::patchswitch::switch_in(config, f.keys);
			r.recommended = ps5::patchswitch::switch_in(defaults, f.keys);
			r.required = ps5::patchdefaults::required_now(f.keys.hash, f.keys.description);
		}

		return out;
	}

	bool set(usz index, bool on, std::string& error)
	{
		std::lock_guard lock(s_mutex);

		if (index >= s_found.size())
		{
			error = "no such patch";
			return false;
		}

		const found& f = s_found[index];

		if (!ps5::patchswitch::write_switches({f.keys}, on, false, error))
		{
			return false;
		}

		ps5::log::info("PAT", "the home menu turned \"%s\" %s for %s %s (%s): at the game's next start", f.keys.description.c_str(), on ? "on" : "off",
			f.keys.serial.c_str(), f.keys.version.c_str(), f.keys.hash.c_str());

		// PS5SX3 TB8: the session log's line of the change (docs/PS5_CHEATS.md, "Logs").
		using ps5::sessionlog::quote;
		ps5::sessionlog::event_text(std::string("[PATCHES] turned ") + (on ? "on" : "off") + ": {\"name\":" + quote(f.keys.description) + ",\"hash\":" + quote(f.keys.hash) +
			",\"serial\":" + quote(f.keys.serial) + ",\"app_version\":" + quote(f.keys.version) + ",\"applies\":\"next start\"}");
		return true;
	}
}
