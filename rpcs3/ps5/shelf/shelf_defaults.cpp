// RPCS3-PS5 launcher ("the shelf"): the recommended settings of a game, decided and described (see shelf_defaults.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_defaults.h"

#include <algorithm>

namespace shelf
{
	defaults_plan decide_defaults(const defaults_facts& f)
	{
		defaults_plan plan;

		// PS5SX3 TB9: the patches a game needs to run stay on whatever the switches below say (the person's own switch for such a patch, in
		// patch_config.yml, is the only thing that turns it off). A game without a title ID has no patches at all.
		plan.required = f.has_title_id;

		// The reasons that turn everything off, the first that holds (the person's own file is the strongest: it replaces what the launcher writes;
		// PS5SX3 TB9: only the options the person chose on the sheet go over it, shelf_state.h's options_over_own_config).
		if (!f.has_title_id)
		{
			plan.off = defaults_off::no_title_id;
		}
		else if (f.own_config)
		{
			plan.off = defaults_off::own_config;
		}
		else if (f.all_off)
		{
			plan.off = defaults_off::all;
		}
		else if (f.game_off)
		{
			plan.off = defaults_off::game;
		}

		if (plan.off != defaults_off::none)
		{
			// PS5SX3 TB6: a configuration file of the person's own replaces the settings the launcher writes, but RPCS3 reads the patches
			// from patch_config.yml, not from that file. So the recommended patches that are not frame-rate ones (fixes, MLAA / blur / depth
			// of field off, mesh trimming, skipped intros) stay on for such a game, unless a switch the person set says otherwise (the game's
			// own switch, no-game-defaults.txt, no-default-patches.txt; their patch_config.yml still wins patch by patch). The frame-rate
			// patches stay off: the settings they need would go over the person's file. TB5: 12 of the 21 God of War: Ascension hangs without
			// the MLAA patch came from games with such a file (most of them RPCS3's own saved configuration, "Core:" on the first line); the
			// 51 runs that had an MLAA patch on had no MLAA time-out.
			if (plan.off == defaults_off::own_config && !f.game_off && !f.all_off && !f.patches_off)
			{
				plan.patches = true;
			}

			return plan;
		}

		plan.layers = true;
		plan.libs = true;
		plan.patches = !f.patches_off;
		plan.patches_switch = f.patches_off;
		plan.fps = plan.patches && !f.fps_off;
		plan.fps_switch = f.fps_off && plan.patches;
		return plan;
	}

	std::string defaults_words(const defaults_plan& plan)
	{
		switch (plan.off)
		{
		case defaults_off::no_title_id: return "off: the game has no title ID";
		case defaults_off::own_config: return plan.patches ? "off: the game has a configuration file of its own (the recommended patches stay on, without the frame-rate ones)"
			: "off: the game has a configuration file of its own";
		case defaults_off::all: return "off: config/no-game-defaults.txt";
		case defaults_off::game: return "off: the game's own switch (Recommended settings)";
		case defaults_off::none: break;
		}

		if (plan.patches_switch)
		{
			return "on, without the recommended patches (config/no-default-patches.txt)";
		}

		if (plan.fps_switch)
		{
			return "on, without the frame-rate patches (config/no-fps-defaults.txt)";
		}

		return "on";
	}

	namespace
	{
		std::string library_word(const std::string& name)
		{
			const size_t dot = name.rfind(".sprx");
			return dot == std::string::npos ? name : name.substr(0, dot);
		}
	}

	// The line in the menu's language (shelf_lang.h: its formats, rec_*).
	std::string defaults_line(const defaults_info& i, lang l)
	{
		const lang_formats& f = formats(l);
		const std::string lead = f.rec_lead;

		switch (i.off)
		{
		case defaults_off::game: return lead + f.rec_off_game;
		case defaults_off::all: return lead + f.rec_off_all;
		case defaults_off::own_config: return lead + f.rec_off_own_config;
		case defaults_off::no_title_id: return lead + f.rec_off_no_title_id;
		case defaults_off::none: break;
		}

		std::vector<std::string> parts;

		if (i.fixes)
		{
			const int n = static_cast<int>(std::min<size_t>(i.fixes, 1000000));
			parts.push_back(format_text(plural(l, f.rec_fixes, n), n));
		}

		if (!i.libs.empty())
		{
			std::string libs;

			for (const std::string& lib : i.libs)
			{
				libs += (libs.empty() ? "" : ", ") + library_word(lib);
			}

			if (i.libs_need_firmware)
			{
				libs += f.rec_needs_firmware;
			}
			else if (i.first_start)
			{
				libs += f.rec_first_start_longer;
			}

			parts.push_back(libs);
		}

		if (i.patches_switch)
		{
			parts.push_back(f.rec_patches_off);
		}
		else if (i.patches)
		{
			const int n = static_cast<int>(std::min<size_t>(i.patches, 1000000));
			parts.push_back(format_text(plural(l, f.rec_patches, n), n));
		}

		if (i.fps_switch)
		{
			parts.push_back(f.rec_fps_off_switch);
		}
		else if (i.fps_left_out && i.fps_patches.empty())
		{
			parts.push_back(f.rec_fps_off_limit);
		}
		else if (!i.fps_patches.empty())
		{
			std::string names;

			for (size_t n = 0; n < i.fps_patches.size() && n < 2; n++)
			{
				names += (names.empty() ? "" : " + ") + i.fps_patches[n];
			}

			std::string text = f.rec_fps + names;

			if (!i.fps_change.empty())
			{
				text += " (" + i.fps_change + ")";
			}

			parts.push_back(text);
		}

		if (parts.empty())
		{
			return lead + f.rec_nothing;
		}

		std::string line = lead;

		for (size_t n = 0; n < parts.size(); n++)
		{
			line += (n ? ", " : "") + parts[n];
		}

		return line;
	}

	std::string defaults_line(const defaults_info& info, bool french)
	{
		return defaults_line(info, french ? lang::fr : lang::en);
	}

	std::string first_start_notice(lang l)
	{
		return formats(l).first_start_notice;
	}

	std::string first_start_notice(bool french)
	{
		return first_start_notice(french ? lang::fr : lang::en);
	}
}
