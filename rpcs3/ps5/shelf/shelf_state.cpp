// RPCS3-PS5 launcher ("the shelf"): what the launcher remembers (see shelf_state.h).
//
// Copyright (C) 2026 swordpdf, Bushigan
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_state.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>

namespace shelf
{
	game_state& user_state::game(const std::string& key)
	{
		return m_games[key];
	}

	const game_state* user_state::find(const std::string& key) const
	{
		const auto it = m_games.find(key);
		return it == m_games.end() ? nullptr : &it->second;
	}

	std::string user_state::setting(const std::string& id, const std::string& fallback) const
	{
		const auto it = m_settings.find(id);
		return it == m_settings.end() ? fallback : it->second;
	}

	void user_state::set_setting(const std::string& id, const std::string& value)
	{
		if (m_settings[id] != value)
		{
			m_settings[id] = value;
			m_dirty = true;
		}
	}

	void user_state::set_selected(const std::string& key)
	{
		if (m_selected != key)
		{
			m_selected = key;
			m_dirty = true;
		}
	}

	namespace
	{
		// A folder as the state keeps it: with a trailing '/' (several in a row as one); empty for one the file cannot hold.
		std::string kept_folder(std::string path)
		{
			if (path.empty() || path[0] != '/' || path.find_first_of("\r\n") != std::string::npos)
			{
				return {};
			}

			while (path.size() > 1 && path.back() == '/')
			{
				path.pop_back();
			}

			return path == "/" ? path : path + "/";
		}
	}

	bool user_state::add_folder(const std::string& path)
	{
		const std::string folder = kept_folder(path);

		if (folder.empty() || std::find(m_folders.begin(), m_folders.end(), folder) != m_folders.end())
		{
			return false;
		}

		m_folders.push_back(folder);
		m_dirty = true;
		return true;
	}

	bool user_state::remove_folder(const std::string& path)
	{
		const auto it = std::find(m_folders.begin(), m_folders.end(), kept_folder(path));

		if (it == m_folders.end())
		{
			return false;
		}

		m_folders.erase(it);
		m_dirty = true;
		return true;
	}

	bool user_state::load(const std::string& path)
	{
		std::ifstream in(path);

		if (!in)
		{
			return false;
		}

		std::string line;

		while (std::getline(in, line))
		{
			std::istringstream ss(line);
			std::string what;
			ss >> what;

			if (what == "setting")
			{
				std::string id, value;
				ss >> id;
				std::getline(ss, value);
				m_settings[id] = value.empty() ? value : value.substr(1);
			}
			else if (what == "selected")
			{
				std::getline(ss, m_selected);

				if (!m_selected.empty())
				{
					m_selected.erase(0, 1);
				}
			}
			else if (what == "folder")
			{
				// The rest of the line, spaces and all (a line written on Windows loses its '\r').
				std::string path;
				std::getline(ss, path);

				if (!path.empty())
				{
					path.erase(0, 1);
				}

				if (!path.empty() && path.back() == '\r')
				{
					path.pop_back();
				}

				if (const std::string folder = kept_folder(path); !folder.empty() && std::find(m_folders.begin(), m_folders.end(), folder) == m_folders.end())
				{
					m_folders.push_back(folder);
				}
			}
			else if (what == "game")
			{
				std::string key, field, value;
				ss >> key >> field;
				std::getline(ss, value);

				if (!value.empty())
				{
					value.erase(0, 1);
				}

				game_state& g = m_games[key];

				if (field == "favorite")
				{
					g.favorite = value == "1";
				}
				else if (field == "last_played")
				{
					g.last_played = std::atoll(value.c_str());
				}
				else if (field == "play_seconds")
				{
					g.play_seconds = std::atoll(value.c_str());
				}
				else if (field == "launches")
				{
					g.launches = static_cast<uint32_t>(std::atoll(value.c_str()));
				}
				else if (field == "libs_notice")
				{
					g.libs_notice = value == "1";
				}
				else if (field.rfind("opt.", 0) == 0)
				{
					g.options[field.substr(4)] = value;
				}
			}
		}

		m_dirty = false;
		return true;
	}

	bool user_state::save(const std::string& path)
	{
		std::string text = "# RPCS3-PS5 launcher state: favourites, play times and per-game options.\n";

		for (const auto& [id, value] : m_settings)
		{
			text += "setting " + id + " " + value + "\n";
		}

		if (!m_selected.empty())
		{
			text += "selected " + m_selected + "\n";
		}

		for (const std::string& folder : m_folders)
		{
			text += "folder " + folder + "\n";
		}

		for (const auto& [key, g] : m_games)
		{
			if (key.find_first_of(" \t\r\n") != std::string::npos)
			{
				continue;
			}

			if (g.favorite)
			{
				text += "game " + key + " favorite 1\n";
			}

			if (g.last_played)
			{
				text += "game " + key + " last_played " + std::to_string(g.last_played) + "\n";
			}

			if (g.play_seconds)
			{
				text += "game " + key + " play_seconds " + std::to_string(g.play_seconds) + "\n";
			}

			if (g.launches)
			{
				text += "game " + key + " launches " + std::to_string(g.launches) + "\n";
			}

			if (g.libs_notice)
			{
				text += "game " + key + " libs_notice 1\n";
			}

			for (const auto& [option, value] : g.options)
			{
				text += "game " + key + " opt." + option + " " + value + "\n";
			}
		}

		const std::string tmp = path + ".tmp";
		{
			// (closed before it is asked: the last few KB are written then, and on a full storage that is what fails. A small state is all in them: it was
			// renamed over the old one as an empty file, and the favourites, options, folders and play times were gone)
			std::ofstream out(tmp, std::ios::binary);
			out << text;
			out.close();

			if (!out)
			{
				std::remove(tmp.c_str());
				return false;
			}
		}

		if (std::rename(tmp.c_str(), path.c_str()) != 0)
		{
			return false;
		}

		m_dirty = false;
		return true;
	}

	const std::vector<option_def>& game_option_defs()
	{
		static const std::vector<option_def> defs = {
			// The recommended settings (shelf_state.h): no YAML of its own, the launcher reads it. The first option, so that it is the first thing on the
			// sheet; "Off" is the value "off".
			{defaults_option_id, "Recommended settings", "Applies what is known to help this game: RPCS3's recommended settings, the PS3 firmware's video library where the game needs it, and RPCS3's patches for it, frame-rate patches with their settings included. Off: only the options chosen here.",
				"", "", false, {{"On", ""}, {"Off", "off"}}},
			// PS5SX3 TB9 (the owner: the shelf's choices win): each setting's first choice is "Game default", which writes nothing, and every value
			// offered after it is written as it is, RPCS3's own default value among them ("Off", "Auto", "100%", ...). Until TB8 the first choice was
			// that default value and wrote nothing, so it could not win over a configuration that said otherwise: a God of War: Ascension whose own
			// configuration file said "Write Color Buffers: true" (RPCS3's in-game "Save custom configuration?" writes every setting, the config
			// database's among them) kept it on with the sheet's "Write colour buffers" on Off (a TB8 report).
			{"res_scale", "Resolution scale", "Draws the 3D picture at a multiple of the game's own resolution. 300% of a 720p game is 4K.", "Video", "Resolution Scale", false,
				{{"Game default", ""}, {"100%", "100"}, {"150%", "150"}, {"200%", "200"}, {"250%", "250"}, {"300%", "300"}}},
			// PS5SX3 PR #3: RPCS3's "Output Scaling Mode", how the game's picture is enlarged to the screen. It matters when the picture is
			// smaller than the screen (a resolution scale below 300% on a 4K TV). FSR 4 only in builds made with the ps5-fsr4 SDK (--fsr4).
#ifdef RPCS3_PS5_FSR4
			{"output_scaling", "Upscaling", "How the game's picture is enlarged to the screen when it is drawn smaller than the screen. FSR 1 is sharper than bilinear. FSR 4 is experimental and costs about 11 ms a frame from 720p to 4K.", "Video", "Output Scaling Mode", true,
				{{"Game default", ""}, {"Bilinear", "Bilinear"}, {"FSR 1", "FidelityFX Super Resolution"}, {"NIS", "NVIDIA Image Scaling"}, {"SGSR", "Snapdragon Game Super Resolution"},
				 {"FSR 4 (experimental)", "FidelityFX Super Resolution 4"}}},
#else
			// (2026-11-15: at 300% of a 720p game the picture is already 4K: FSR 1 then only sharpens, with the in-game menu's CAS sharpening)
			// (2026-11-15, the owner: Lossless Scaling's upscalers: NVIDIA Image Scaling and Snapdragon GSR, two of those it offers, from their own
			// open sources)
			{"output_scaling", "Upscaling", "How the game's picture is enlarged to the screen when it is drawn smaller than the screen. FSR 1, NIS (NVIDIA Image Scaling) and SGSR (Snapdragon GSR) are sharper than bilinear. When the picture is already as big as the screen (300% of a 720p game), FSR 1 only sharpens it.", "Video", "Output Scaling Mode", true,
				{{"Game default", ""}, {"Bilinear", "Bilinear"}, {"FSR 1", "FidelityFX Super Resolution"}, {"NIS", "NVIDIA Image Scaling"}, {"SGSR", "Snapdragon Game Super Resolution"}}},
#endif
			{"frame_limit", "Frame rate limit", "Caps the frame rate. Auto follows what each game asks for.", "Video", "Frame limit", true,
				{{"Game default", ""}, {"Auto", "Auto"}, {"30 fps", "30"}, {"60 fps", "60"}, {"Off", "Off"}}},
			// PS5SX3 TB17.4 (the owner: "can we have a per game option for framegen?"): frame generation for this game. No YAML of its own (RPCS3
			// has no such setting): the launcher reads it before the game (ps5/launcher/ps5_launcher_framegen.h, decide_game_frame_generation).
			// Game default is what Settings > Display gives every game (Auto with its rules, or On or Off); On or Off here wins over it, over
			// ps5.yml and over Auto's list. (After 1.0: below 100 Hz the run turns On off for a game that runs at 50 or more by itself.)
			// (PS5SX3 clean-licence build (2026-12-03, AI-assisted): the method row that was here is gone with MihawkGen and Lossless Scaling: FSR 3 is
			// the only method.)
			{"frame_gen", "Frame generation", "Shows an extra frame between two of the game's frames, so 30 frames a second look like 60. At 60 Hz it leaves 30 real frames, so it stays off in a game that reaches 50 by itself, with On too. Game default follows Settings > Display Settings. On or Off here is this game's own choice and wins over it.",
				"", "", false, {{"Game default", ""}, {"Off", "off"}, {"On", "on"}}},
			// PS5SX3 TB19: the game's main PPU thread on a CPU of its own (ps5/launcher/ps5_launcher_switches.h). No YAML of its own: the launcher
			// reads it before the game. Game default follows Settings > Display Settings (and ps5.yml); a game with Title Steps keeps those.
			{"ppu_core", "Dedicated PPU core", "Gives this game's main PPU thread a CPU of its own. Game default follows Settings > Display Settings. On or Off here wins over it.",
				"", "", false, {{"Game default", ""}, {"Off", "off"}, {"On", "on"}}},
			// PS5SX3 TB19: RPCS3's Multithreaded RSX for this game. No YAML of its own (the launcher hands it over before the game, so that the
			// game's own configuration file still wins); Game default follows Settings > Display Settings (and ps5.yml).
			{"mtrsx", "Multithreaded RSX", "Moves this game's vertex and texture uploads off the RSX thread. Game default follows Settings > Display Settings. A setting in the game's own configuration file wins.",
				"", "", false, {{"Game default", ""}, {"Off", "off"}, {"On", "on"}}},
			// (0, RPCS3's default, overrides nothing: the game's own filtering)
			{"af", "Anisotropic filtering", "Keeps textures sharp at a slant, such as roads. Costs GPU time.", "Video", "Anisotropic Filter Override", false,
				{{"Game default", ""}, {"Auto", "0"}, {"2x", "2"}, {"4x", "4"}, {"8x", "8"}, {"16x", "16"}}},
			// (Background: RPCS3's "Async Recompiler (multi-threaded)", the console's default, ps5_emu_fixups.cpp)
			{"shader_mode", "Shader compilation", "Shaders compile in the background, so an object can be missing for a moment. The interpreter fills gaps but takes minutes to set up.", "Video", "Shader Mode", true,
				{{"Game default", ""}, {"Background", "Async Recompiler (multi-threaded)"}, {"Recompiler + interpreter", "Async Recompiler with Shader Interpreter"}, {"Interpreter only", "Shader Interpreter only"}}},
			// (RPCS3 writes V-Sync off as "Disabled")
			{"vsync", "V-Sync", "Waits for the display before showing a frame. Removes tearing.", "Video", "VSync Mode", true,
				{{"Game default", ""}, {"Off", "Disabled"}, {"Full", "Full"}, {"Adaptive", "Adaptive"}}},
			{"wcb", "Write colour buffers", "Fixes missing effects in some games, at a cost in speed.", "Video", "Write Color Buffers", false,
				{{"Game default", ""}, {"Off", "false"}, {"On", "true"}}},
			// PS5SX3 TB16.4 (the owner, for Gran Turismo 6 and Dark Souls II): four more of RPCS3's Video switches (system_config.h), written as
			// "true"/"false" as "wcb" is.
			{"rcb", "Read colour buffers", "Fixes some effects and videos that read back the picture, at a cost in speed.", "Video", "Read Color Buffers", false,
				{{"Game default", ""}, {"Off", "false"}, {"On", "true"}}},
			{"zcull_off", "Disable ZCull occlusion queries", "Fixes flickering or missing objects in some games. May cost speed in others.", "Video", "Disable ZCull Occlusion Queries", false,
				{{"Game default", ""}, {"Off", "false"}, {"On", "true"}}},
			{"cpu_blit", "Force CPU blit", "Copies images on the CPU. Fixes some games' image copies (Gran Turismo), at a cost in speed.", "Video", "Force CPU Blit", false,
				{{"Game default", ""}, {"Off", "false"}, {"On", "true"}}},
			{"strict_rsx", "Strict rendering mode", "Renders more accurately, which fixes some graphics glitches, at a cost in speed.", "Video", "Strict Rendering Mode", false,
				{{"Game default", ""}, {"Off", "false"}, {"On", "true"}}},
			// m66: RPCS3's "RSX FIFO Fetch Accuracy". Fast measured 0.74 ms a frame faster in inFamous (29.42 against 30.16 ms, the same
			// picture in frame dumps); RPCS3's default is Atomic because Fast breaks some games. PS5SX3 TB15.3 (the owner: "also implement this",
			// RPCS3's settings page): all four of RPCS3's values (system_config_types.cpp, rsx_fifo_mode). "Ordered & Atomic" also fetches the
			// command cache in order (RSXFIFO.cpp); "PS3" does that too and does not recover from a broken command (rsx_methods.cpp,
			// RSXThread.cpp recover_fifo): the game stops with an error. The values stored before ("Atomic", "Fast") are still choices.
			{"rsx_fifo", "RSX command reads", "How the game's graphics commands are read. Fast skips checks and saves CPU time (inFamous: 0.7 ms a frame), but some games draw wrongly or hang with it. Accurate is RPCS3's default. Accurate, ordered can fix rare graphics hangs. As on PS3 stops the game at a broken command (for testing).", "Core", "RSX FIFO Fetch Accuracy", true,
				{{"Game default", ""}, {"Fast", "Fast"}, {"Accurate", "Atomic"}, {"Accurate, ordered", "Ordered & Atomic"}, {"As on PS3", "PS3"}}},
			// PS5SX3 TB15.3: RPCS3's "SPU Block Size" (spu_block_size_type: Safe, the default, Mega, Giga), how far the SPU recompilers
			// (SPUCommonRecompiler.cpp, both ASMJIT and LLVM) follow a program's branches into one compiled block. The SPU cache file is named after
			// it (spu-<size>-v1-tane.dat), so a change starts a new one.
			{"spu_block", "SPU block size", "How much SPU code is compiled as one block. Mega and Giga make bigger blocks: faster in some games, but they can break others. Safe is RPCS3's default. A change compiles the game's SPU code again.", "Core", "SPU Block Size", true,
				{{"Game default", ""}, {"Safe", "Safe"}, {"Mega", "Mega"}, {"Giga", "Giga"}}},
			// PS5SX3 TB16.5 (the owner: a switch per game, off by default, rather than on for every game): RPCS3's "Compatible Savestate Mode"
			// (system_config.h, savestate section; the desktop's "SPU Savestates-Compatible Mode"). Without it the SPU recompiler marks an SPU
			// unsavable for the whole of an SPU_RdEventStat read and of an MFC command (SPULLVMRecompiler.cpp), where SPURS kernels spend their idle
			// time, so a savestate's lock fails ("failed to lock SPU threads execution": about 60 sessions of TB13 to TB16, many SPURS games; a
			// Spider-Man: Shattered Dimensions froze right after it). Read when the SPU code is compiled, at boot: a change takes effect at the
			// game's next start. Spider-Man: Shattered Dimensions' shipped configurations (config_BLUS30499.yml, config_BLES00946.yml) set it, so
			// its Game default is on there; Off on the sheet wins over them.
			{"savestate_spu", "Savestate-compatible SPU", "Lets a savestate pause the SPUs at any moment. Turn it on for a game whose savestates fail. Costs some SPU speed. Takes effect at the game's next start.", "Savestate", "Compatible Savestate Mode", false,
				{{"Game default", ""}, {"Off", "false"}, {"On", "true"}}},
		};

		return defs;
	}

	const char* option_follows_setting(const option_def& def)
	{
		// (none since the clean-licence build: the only one was "Frame generation method")
		static_cast<void>(def);
		return nullptr;
	}

	// PS5SX3 TB23: Game Settings' pages, by the type of setting (see shelf_state.h). The icons: the in-game menu's Video, Performance overlay,
	// Advanced, Debug and Savestate ones (ps5/video/ps5_xmb_draw.cpp draws the same).
	const std::vector<option_page>& game_option_pages()
	{
		static const std::vector<option_page> pages = {
			{"Picture", "How the game's picture is enlarged to the screen, and how sharp textures stay at a slant.", "ingame_settings_video",
				{"output_scaling", "af"}},
			{"Frame rate", "How fast the game may run, and whether it waits for the display.",
				"ingame_settings_performanceoverlay", {"frame_limit", "vsync"}},
			{"Performance", "Where the game's threads run and how its shaders and SPU code are compiled. Each can help one game and slow another.",
				"ingame_settings_advanced", {"ppu_core", "mtrsx", "shader_mode", "rsx_fifo", "spu_block"}},
			{"Graphics fixes", "For missing effects, flickering and other drawing problems in this game. Most cost some speed.", "ingame_settings_debug",
				{"wcb", "rcb", "zcull_off", "cpu_blit", "strict_rsx"}},
			{"Compatibility", "Savestates, and the PS3 firmware's libraries the game runs with.", "ingame_savestate", {"savestate_spu", libs_option_id}},
		};

		return pages;
	}

	namespace
	{
		// The options on Game Settings' home, in order, above the pages' rows.
		constexpr const char* k_home_options[] = {defaults_option_id, "res_scale", "frame_gen"};

		// Where an id is named: -1 the home, a page's index, -2 nowhere.
		int option_place(std::string_view id)
		{
			for (const char* home : k_home_options)
			{
				if (id == home)
				{
					return -1;
				}
			}

			const std::vector<option_page>& pages = game_option_pages();

			for (size_t p = 0; p < pages.size(); p++)
			{
				if (std::find(pages[p].ids.begin(), pages[p].ids.end(), id) != pages[p].ids.end())
				{
					return static_cast<int>(p);
				}
			}

			return -2;
		}
	}

	std::vector<option_row> game_option_rows(int page)
	{
		const std::vector<option_def>& defs = game_option_defs();
		const std::vector<option_page>& pages = game_option_pages();
		const bool home = page < 0 || page >= static_cast<int>(pages.size());
		std::vector<option_row> rows;

		const auto add = [&](std::string_view id)
		{
			if (id == libs_option_id)
			{
				rows.push_back({option_row::kind::libraries, 0});
				return;
			}

			for (size_t i = 0; i < defs.size(); i++)
			{
				if (defs[i].id == id)
				{
					rows.push_back({option_row::kind::option, i});
					return;
				}
			}
		};

		if (home)
		{
			for (const char* id : k_home_options)
			{
				add(id);
			}

			for (size_t p = 0; p < pages.size(); p++)
			{
				rows.push_back({option_row::kind::page, p});
			}
		}
		else
		{
			for (const std::string& id : pages[static_cast<size_t>(page)].ids)
			{
				add(id);
			}
		}

		// The options no one names: at the end of the last page (on the home when there is no page).
		const bool last = pages.empty() ? home : !home && page + 1 == static_cast<int>(pages.size());

		if (last)
		{
			for (size_t i = 0; i < defs.size(); i++)
			{
				if (option_place(defs[i].id) == -2)
				{
					rows.push_back({option_row::kind::option, i});
				}
			}
		}

		if (home)
		{
			rows.push_back({option_row::kind::reset, 0});
		}

		return rows;
	}

	int game_option_page_of(std::string_view id)
	{
		const int place = option_place(id);

		if (place != -2)
		{
			return place;
		}

		const std::vector<option_def>& defs = game_option_defs();
		const bool option = std::any_of(defs.begin(), defs.end(), [&](const option_def& def) { return def.id == id; });
		return option ? static_cast<int>(game_option_pages().size()) - 1 : -1;
	}

	size_t option_choice_index(const option_def& def, const game_state& game, std::string_view followed)
	{
		const auto it = game.options.find(def.id);

		if (it == game.options.end() && (!option_follows_setting(def) || followed.empty()))
		{
			return 0;
		}

		const std::string_view value = it == game.options.end() ? followed : std::string_view(it->second);

		for (size_t i = 0; i < def.choices.size(); i++)
		{
			if (def.choices[i].value == value)
			{
				return i;
			}
		}

		return 0;
	}

	namespace
	{
		// The options not on their first choice, by section in the order the definitions first name them: the lines a configuration file has for
		// them ("  Write Color Buffers: false\n"), and with `words` what they are, for the logs ("Write Color Buffers false").
		void option_lines(const game_state& game, std::vector<std::string>& sections, std::map<std::string, std::string>& lines, std::vector<std::string>* words)
		{
			for (const option_def& def : game_option_defs())
			{
				const size_t index = option_choice_index(def, game);

				if (def.yaml_section.empty() || index == 0 || def.choices[index].value.empty())
				{
					continue;
				}

				if (!lines.count(def.yaml_section))
				{
					sections.push_back(def.yaml_section);
				}

				const std::string& value = def.choices[index].value;
				lines[def.yaml_section] += "  " + def.yaml_key + ": " + (def.yaml_quote ? "\"" + value + "\"" : value) + "\n";

				if (words)
				{
					words->push_back(def.yaml_key + " " + value);
				}
			}
		}
	}

	std::string make_custom_config(const game_state& game)
	{
		// Sections in the order the definitions first name them.
		std::vector<std::string> sections;
		std::map<std::string, std::string> lines;
		option_lines(game, sections, lines, nullptr);

		// The firmware libraries the person chose, and the ones the recommended settings add (game_state::recommended_libs): RPCS3's "Core:
		// Libraries Control" list, which a game's own list replaces the global one by, so it is the global list (with the recommended entries in it)
		// with the choices applied (effective_libraries). It goes into the same "Core:" block as the options above (a second "Core:" key would
		// make the file's meaning depend on the YAML reader).
		library_choices choices;

		if (const auto it = game.options.find(libs_option_id); it != game.options.end())
		{
			choices = parse_library_choices(it->second);
		}

		if (!choices.empty() || !game.recommended_libs.empty())
		{
			if (!lines.count("Core"))
			{
				sections.push_back("Core");
			}

			std::string& core = lines["Core"];
			core += "  Libraries Control:\n";

			for (const std::string& entry : effective_libraries(game.inherited_libs, choices))
			{
				core += "    - " + entry + "\n";
			}
		}

		if (sections.empty())
		{
			return {};
		}

		std::string text = std::string(custom_config_marker) + "\n";

		for (const std::string& section : sections)
		{
			text += section + ":\n" + lines[section];
		}

		return text;
	}

	own_config_options options_over_own_config(const game_state& game)
	{
		own_config_options out;
		std::vector<std::string> sections;
		std::map<std::string, std::string> lines;
		option_lines(game, sections, lines, &out.words);

		for (const std::string& section : sections)
		{
			out.settings += section + ":\n" + lines[section];
		}

		// The firmware libraries the person chose, and only those (game_state::recommended_libs is the recommended settings'): each entry replaces what
		// the boot's list (the game's own file's, else the global one) says about its library, as effective_libraries does with a list.
		if (const auto it = game.options.find(libs_option_id); it != game.options.end())
		{
			for (const auto& [name, lle] : parse_library_choices(it->second))
			{
				out.libraries.push_back(name + (lle ? ":lle" : ":hle"));
			}
		}

		out.words.insert(out.words.end(), out.libraries.begin(), out.libraries.end());
		return out;
	}

	bool valid_library_name(std::string_view name)
	{
		constexpr std::string_view suffix = ".sprx";

		if (name.size() <= suffix.size() || name.size() > 64 || !name.ends_with(suffix))
		{
			return false;
		}

		for (const char c : name.substr(0, name.size() - suffix.size()))
		{
			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			{
				return false;
			}
		}

		return true;
	}

	bool library_offered(std::string_view name)
	{
		// libsre.sprx (SPURS) is not offered: RPCS3's built-in SPURS cannot start one (_spurs::initialize hands sys_spu_thread_initialize an
		// image without segments: CELL_EINVAL, upstream RPCS3 #9659), and since upstream d7ed328f4 its first vm::get() ends the game with
		// "vm::writer_lock is being used without cpu_flag::wait set by the caller!" (TB6: God of War: Ascension, cellSpursInitializeWithAttribute2,
		// two runs with 75 libraries chosen as the built-in version). A choice already stored for it is dropped at the next start.
		return valid_library_name(name) && name != "liblv2.sprx" && name != "libsysmodule.sprx" && name != "libsre.sprx" && !name.starts_with("libsysutil");
	}

	bool parse_library_entry(std::string_view text, std::string& name, bool& lle)
	{
		const size_t colon = text.rfind(':');

		if (colon == std::string_view::npos)
		{
			return false;
		}

		const std::string_view mode = text.substr(colon + 1);
		const std::string_view library = text.substr(0, colon);

		if ((mode != "lle" && mode != "hle") || !valid_library_name(library))
		{
			return false;
		}

		name = std::string(library);
		lle = mode == "lle";
		return true;
	}

	library_choices parse_library_choices(std::string_view value, size_t* ignored)
	{
		constexpr size_t limit = 256;
		library_choices choices;
		size_t bad = 0;

		while (!value.empty())
		{
			const size_t comma = value.find(',');
			const std::string_view part = value.substr(0, comma);
			value = comma == std::string_view::npos ? std::string_view{} : value.substr(comma + 1);
			std::string name;
			bool lle = false;

			if (!parse_library_entry(part, name, lle) || (choices.size() >= limit && !choices.count(name)))
			{
				bad++;
				continue;
			}

			// A library named both ways runs as the firmware's code in RPCS3 (its loader looks for ":lle" first).
			auto [it, added] = choices.emplace(std::move(name), lle);

			if (!added && lle)
			{
				it->second = true;
			}
		}

		if (ignored)
		{
			*ignored = bad;
		}

		return choices;
	}

	std::string format_library_choices(const library_choices& choices)
	{
		std::string text;

		for (const auto& [name, lle] : choices)
		{
			text += (text.empty() ? "" : ",") + name + (lle ? ":lle" : ":hle");
		}

		return text;
	}

	std::vector<std::string> effective_libraries(const std::vector<std::string>& inherited, const library_choices& choices)
	{
		std::set<std::string> list;

		for (const std::string& entry : inherited)
		{
			std::string name;
			bool lle = false;

			if (parse_library_entry(entry, name, lle) && !choices.count(name))
			{
				list.insert(name + (lle ? ":lle" : ":hle"));
			}
		}

		for (const auto& [name, lle] : choices)
		{
			list.insert(name + (lle ? ":lle" : ":hle"));
		}

		return {list.begin(), list.end()};
	}

	library_state library_state_of(const firmware_library& lib, const library_choices& choices, const std::vector<std::string>& inherited,
		const std::vector<std::string>& recommended)
	{
		if (const auto it = choices.find(lib.name); it != choices.end())
		{
			return {it->second, library_source::chosen};
		}

		bool lle = false, hle = false;

		for (const std::string& entry : inherited)
		{
			std::string name;
			bool entry_lle = false;

			if (parse_library_entry(entry, name, entry_lle) && name == lib.name)
			{
				(entry_lle ? lle : hle) = true;
			}
		}

		if (lle || hle)
		{
			// Where the entry comes from: the recommended settings (they only add a library the global configuration does not name), or the global configuration.
			const bool from_recommended = std::any_of(recommended.begin(), recommended.end(), [&](const std::string& entry)
			{
				std::string name;
				bool entry_lle = false;
				return parse_library_entry(entry, name, entry_lle) && name == lib.name;
			});

			return {lle, from_recommended ? library_source::recommended : library_source::inherited}; // both ways: the firmware's code wins, as in RPCS3
		}

		return {!lib.hle_default, library_source::table};
	}

	std::vector<std::string> recommended_additions(const std::vector<std::string>& base, const std::vector<std::string>& recommended)
	{
		std::set<std::string> named;

		for (const std::string& entry : base)
		{
			std::string name;
			bool lle = false;

			if (parse_library_entry(entry, name, lle))
			{
				named.insert(name);
			}
		}

		std::set<std::string> added;

		for (const std::string& entry : recommended)
		{
			std::string name;
			bool lle = false;

			if (parse_library_entry(entry, name, lle) && !named.count(name))
			{
				added.insert(name + (lle ? ":lle" : ":hle"));
			}
		}

		return {added.begin(), added.end()};
	}

	std::vector<std::string> usable_recommended(const std::vector<std::string>& base, const std::vector<std::string>& recommended, bool firmware_ready,
		const std::vector<std::string>& firmware_libraries)
	{
		std::vector<std::string> usable;

		if (!firmware_ready)
		{
			return usable;
		}

		for (const std::string& entry : recommended_additions(base, recommended))
		{
			std::string name;
			bool lle = false;

			if (parse_library_entry(entry, name, lle) && library_offered(name) && std::find(firmware_libraries.begin(), firmware_libraries.end(), name) != firmware_libraries.end())
			{
				usable.push_back(entry);
			}
		}

		return usable;
	}

	bool defaults_on(const game_state& game)
	{
		const auto it = game.options.find(defaults_option_id);
		return it == game.options.end() || it->second != "off";
	}

	std::map<std::string, std::string> chosen_settings(const game_state& game)
	{
		std::map<std::string, std::string> out;

		for (const option_def& def : game_option_defs())
		{
			if (def.yaml_section.empty())
			{
				continue;
			}

			const size_t index = option_choice_index(def, game);

			if (index != 0 && !def.choices[index].value.empty())
			{
				out[def.yaml_section + "/" + def.yaml_key] = def.choices[index].value;
			}
		}

		return out;
	}

	void choose_library(library_choices& choices, const std::vector<std::string>& inherited, const firmware_library& lib, bool lle)
	{
		if (library_state_of(lib, {}, inherited).lle == lle)
		{
			choices.erase(lib.name);
		}
		else
		{
			choices[lib.name] = lle;
		}
	}

	library_choices usable_library_choices(const library_choices& choices, const std::vector<firmware_library>& libs)
	{
		library_choices usable;

		for (const auto& [name, lle] : choices)
		{
			if (library_offered(name) && std::any_of(libs.begin(), libs.end(), [&](const firmware_library& lib) { return lib.name == name; }))
			{
				usable.emplace(name, lle);
			}
		}

		return usable;
	}
}
