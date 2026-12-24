// RPCS3-PS5 (PS5SX3 TB19, AI-assisted): the A/B switches testers try game by game, so that the session logs show which games gain from
// them; the games that do get them later as their default (a list ps5-defaults.yml ships). Pure: nothing here reads a file or knows the
// console (tools/ps5/tests/test-framegen-auto-ps5.sh tests it as it ships).
//
//   "Dedicated PPU core": the game's main PPU thread ("PPU[0x1000000] main_thread") gets one CPU to itself, every other thread the placement
//     moves stays off it (ps5/threading/ps5_thread.h, plan_dedicated_core; ps5/platform/ps5_main.cpp applies it after the boot).
//   "Multithreaded RSX": RPCS3's Video: Multithreaded RSX (g_cfg.video.multithreaded_rsx), which moves vertex and texture uploads off
//     rsx::thread onto its "RSX Offloader" thread (Emu/RSX/RSXOffload.cpp); ps5/platform/ps5_emu_fixups.cpp sets it at each boot.
//
// Where a game's choice comes from, first match wins:
//   1. the game's own row in Game Settings (launcher.txt opt.ppu_core / opt.mtrsx: "on" or "off"; absent or another word: Game default);
//   2. ps5.yml's key ("Dedicated PPU Core" / "Multithreaded RSX": true or false), so that a tester can force it for every game;
//   3. Settings > Display Settings' row ("on"; "off" or not set: no game beyond the list below);
//   4. the game is in ps5.yml's list ("Dedicated PPU Core Games" / "Multithreaded RSX Games"; ps5-defaults.yml ships them, empty in TB19);
//   5. off.
// Then what the game itself brings wins over all of these (finish_dedicated_ppu_core, finish_multithreaded_rsx below): a game with Title Steps
// of its own (they place its threads by hand: God of War: Ascension, GTA IV, MW2) keeps them and gets no dedicated core; a game whose
// configuration file sets Multithreaded RSX (custom_configs, or the title's game_configs layered into the launcher's file) keeps that value.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace ps5::launcher
{
	struct switch_decision
	{
		bool on = false;
		bool forced = false; // the game's own row or ps5.yml's key said it (On or Off), not a default
		std::string source; // for the logs: "the game's own choice in Game Settings", "ps5.yml's Dedicated PPU Core", ...
	};

	// `game_choice` the game's row, `yml` ps5.yml's key when it sets it, `setting` the Settings row ("" while it is not set), `games` the list;
	// `yml_key` and `list_key` name the ps5.yml keys for the log.
	inline switch_decision decide_switch(std::string_view game_choice, std::optional<bool> yml, std::string_view setting, std::string_view title_id,
		const std::set<std::string>& games, std::string_view yml_key, std::string_view list_key)
	{
		if (game_choice == "on" || game_choice == "off")
		{
			return {game_choice == "on", true, std::string("the game's own choice in Game Settings: ") + (game_choice == "on" ? "On" : "Off")};
		}

		if (yml)
		{
			return {*yml, true, "ps5.yml's " + std::string(yml_key) + ": " + (*yml ? "true" : "false")};
		}

		if (setting == "on")
		{
			return {true, false, "Settings > Display Settings: On"};
		}

		if (!title_id.empty() && games.count(std::string(title_id)))
		{
			return {true, false, "the game's default: " + std::string(title_id) + " is in ps5.yml's " + std::string(list_key)};
		}

		return {false, false, setting == "off" ? "Settings > Display Settings: Off" : "the default (Settings > Display Settings is not set)"};
	}

	inline switch_decision decide_dedicated_ppu_core(std::string_view game_choice, std::optional<bool> yml, std::string_view setting, std::string_view title_id,
		const std::set<std::string>& games)
	{
		return decide_switch(game_choice, yml, setting, title_id, games, "Dedicated PPU Core", "Dedicated PPU Core Games");
	}

	inline switch_decision decide_multithreaded_rsx(std::string_view game_choice, std::optional<bool> yml, std::string_view setting, std::string_view title_id,
		const std::set<std::string>& games)
	{
		return decide_switch(game_choice, yml, setting, title_id, games, "Multithreaded RSX", "Multithreaded RSX Games");
	}

	// What the run does with the launcher's decision once the game is known (ps5_main.cpp, after the boot), and the session log's words
	// for it: "on (CPU 12)", "off", "off (the game's own Title Steps)". `cpu` the CPU the main thread gets (-1: none usable).
	struct ppu_core_run
	{
		bool on = false;
		std::string session; // the settings line's words after "dedicated PPU core "
		std::string log;     // the PS5 log's line
	};

	inline ppu_core_run finish_dedicated_ppu_core(const switch_decision& wanted, bool own_title_steps, int cpu, std::string_view title_id)
	{
		if (!wanted.on)
		{
			return {false, "off", "dedicated PPU core: off (" + wanted.source + ")"};
		}

		if (own_title_steps)
		{
			return {false, "off (the game's own Title Steps)", "dedicated PPU core: off: " + std::string(title_id) +
				" has Title Steps of its own, which place its threads and win (asked for by " + wanted.source + ")"};
		}

		if (cpu < 0)
		{
			return {false, "off (no CPU for it)", "dedicated PPU core: off: no CPU for it (asked for by " + wanted.source + ")"};
		}

		const std::string on = "on (CPU " + std::to_string(cpu) + ")";
		return {true, on, "dedicated PPU core: " + on + ": main_thread alone there, every other placed thread off it (" + wanted.source + ")"};
	}

	// Multithreaded RSX: `wanted` the launcher's decision (nullopt: the launcher did not start this boot), `config_value` what a configuration
	// file of the game's sets (nullopt: none sets it). The value the boot gets and where it came from: "on (Settings > Display Settings: On)".
	struct mtrsx_run
	{
		std::optional<bool> set; // what the launcher hands RPCS3's configuration (nullopt: nothing, the game's file or RPCS3's own decides)
		bool on = false;         // what the game should run with
		std::string from;
	};

	inline mtrsx_run finish_multithreaded_rsx(const std::optional<switch_decision>& wanted, std::optional<bool> config_value, std::string_view config_path)
	{
		if (config_value)
		{
			return {std::nullopt, *config_value, "the game's configuration file " + std::string(config_path) +
				(wanted ? " (" + wanted->source + ": not used)" : std::string())};
		}

		if (!wanted)
		{
			return {std::nullopt, false, "RPCS3's configuration"};
		}

		// An Off that is only a default touches nothing: a "Video: Multithreaded RSX" of ps5.yml's RPCS3 part (applied before) stays.
		if (!wanted->on && !wanted->forced)
		{
			return {std::nullopt, false, wanted->source};
		}

		return {wanted->on, wanted->on, wanted->source};
	}
}
