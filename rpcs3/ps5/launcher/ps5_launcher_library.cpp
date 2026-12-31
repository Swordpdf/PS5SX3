// RPCS3-PS5: the launcher's folders, settings and the checks of its library scan and of its trophies (see ps5_launcher.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher.h"
#include "ps5_launcher_framegen.h"
#include "ps5_launcher_trophies.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/filesystem/ps5_title_files.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_rpcs3_db_fetch.h"
#include "ps5/platform/ps5_trophies.h"
#include "ps5/shelf/shelf_state.h"

#include "Emu/System.h"
#include "Emu/system_utils.hpp"
#include "Utilities/File.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <set>

namespace ps5::launcher
{
	namespace
	{
		std::string with_slash(std::string dir)
		{
			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		// "NPWR00153_00,NPWR00154_00", or "none".
		std::string joined(const std::vector<std::string>& names)
		{
			std::string out;

			for (const std::string& name : names)
			{
				out += (out.empty() ? "" : ",") + name;
			}

			return out.empty() ? "none" : out;
		}

		// "2026-10-07 16:03:12 UTC", or "never" for 0.
		std::string utc_time(int64_t unix_seconds)
		{
			if (unix_seconds <= 0)
			{
				return "never";
			}

			const std::time_t t = static_cast<std::time_t>(unix_seconds);
			std::tm tm{};
			char text[40];

			if (!::gmtime_r(&t, &tm) || !std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S UTC", &tm))
			{
				return std::to_string(unix_seconds);
			}

			return text;
		}

		// One set as trophy-check logs it: "NPWR00153_00 "Killzone 2": 3 of 84 earned (5%), platinum 0/1, gold 0/3, silver 1/8,
		// bronze 2/72, 10 hidden, last 2026-10-07 16:03:12 UTC; 84 pictures, ICON0 yes".
		std::string describe_set(const shelf::trophy_set& s)
		{
			int hidden = 0;
			int pictures = 0;

			for (const shelf::trophy_entry& t : s.trophies)
			{
				hidden += t.hidden ? 1 : 0;
				pictures += t.icon_path.empty() ? 0 : 1;
			}

			return fmt::format("%s \"%s\": %d of %d earned (%d%%), platinum %d/%d, gold %d/%d, silver %d/%d, bronze %d/%d, %d hidden, last %s; %d pictures, ICON0 %s",
				s.id, s.title, s.unlocked(), s.count(), s.percent(), s.unlocked(shelf::trophy_grade::platinum), s.count(shelf::trophy_grade::platinum),
				s.unlocked(shelf::trophy_grade::gold), s.count(shelf::trophy_grade::gold), s.unlocked(shelf::trophy_grade::silver),
				s.count(shelf::trophy_grade::silver), s.unlocked(shelf::trophy_grade::bronze), s.count(shelf::trophy_grade::bronze), hidden,
				utc_time(s.last_unlocked()), pictures, s.icon_path.empty() ? "no" : "yes");
		}

		// PS5SX3 TB19: an A/B switch's two keys (ps5_launcher_switches.h): `key` true or false (left unset when it is not there or is another
		// word, which is logged), `list_key` title IDs separated by spaces (or a list of such lines).
		void read_switch(const YAML::Node& section, const char* key, const char* list_key, std::optional<bool>& value, std::set<std::string>& games)
		{
			if (const YAML::Node node = section[key]; node && node.IsScalar())
			{
				const std::string& v = node.Scalar();

				if (v == "true" || v == "True" || v == "yes" || v == "on" || v == "1")
				{
					value = true;
				}
				else if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
				{
					value = false;
				}
				else
				{
					ps5::log::error("CFG", "ps5.yml: PS5/%s must be true or false, not '%s'", key, v.c_str());
				}
			}

			if (const YAML::Node node = section[list_key]; node)
			{
				size_t ignored = 0;

				if (node.IsScalar())
				{
					games = parse_title_list(node.Scalar(), &ignored);
				}
				else if (node.IsSequence())
				{
					for (const YAML::Node& item : node)
					{
						if (item.IsScalar())
						{
							games.merge(parse_title_list(item.Scalar(), &ignored));
						}
					}
				}
				else if (!node.IsNull())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/%s must be title IDs separated by spaces", list_key);
				}

				if (ignored)
				{
					ps5::log::error("CFG", "ps5.yml: PS5/%s: %zu word(s) that are not title IDs left out", list_key, ignored);
				}
			}
		}
	}

	settings read_settings(const YAML::Node& section)
	{
		settings s;

		if (!section || !section.IsMap())
		{
			return s;
		}

		if (const YAML::Node node = section["Launcher"]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				s.enabled = false;
			}
			else if (v != "true" && v != "True" && v != "yes" && v != "on" && v != "1")
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Launcher must be true or false, not '%s'", v.c_str());
			}
		}

		if (const YAML::Node folders = section["Game Folders"]; folders)
		{
			if (folders.IsSequence())
			{
				for (const YAML::Node& folder : folders)
				{
					if (folder.IsScalar() && !folder.Scalar().empty())
					{
						s.game_folders.push_back(folder.Scalar());
					}
				}
			}
			else if (folders.IsScalar() && !folders.Scalar().empty())
			{
				s.game_folders.push_back(folders.Scalar());
			}
			else
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Game Folders must be a list of folders");
			}
		}

		if (const YAML::Node node = section["Game Updates"]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				s.game_updates = false;
			}
			else if (v != "true" && v != "True" && v != "yes" && v != "on" && v != "1")
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Game Updates must be true or false, not '%s'", v.c_str());
			}
		}

		if (const YAML::Node node = section["Install Packages"]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				s.install_packages = false;
			}
			else if (v != "true" && v != "True" && v != "yes" && v != "on" && v != "1")
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Install Packages must be true or false, not '%s'", v.c_str());
			}
		}

		// PS5SX3 TB12.1: "Helper File Writes" (ps5_launcher.h).
		if (const YAML::Node node = section["Helper File Writes"]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "true" || v == "True" || v == "yes" || v == "on" || v == "1")
			{
				s.helper_file_writes = true;
			}
			else if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				s.helper_file_writes = false; // TB13.2: on by default, so false has to turn it off
			}
			else
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Helper File Writes must be true or false, not '%s'", v.c_str());
			}
		}

		// PS5SX3 TB14: "Game Data Folder" (ps5_launcher_gamedata.h; its value is checked where it is applied).
		if (const YAML::Node node = section["Game Data Folder"]; node && node.IsScalar())
		{
			s.game_data_folder = node.Scalar();
		}

		// PS5SX3 TB10: "Disc Helper" (ps5_launcher_disc.h).
		if (const YAML::Node node = section["Disc Helper"]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				s.disc_helper = false;
			}
			else if (v != "true" && v != "True" && v != "yes" && v != "on" && v != "1")
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Disc Helper must be true or false, not '%s'", v.c_str());
			}
		}

		// TB8: "Frame Generation" only when it is set (the frontend reads its value too, ps5_main.cpp: a word that is not true or false is
		// reported there), and "Frame Generation Auto Off" (ps5_launcher_framegen.h; the title ships it in ps5-defaults.yml).
		if (const YAML::Node node = section["Frame Generation"]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "true" || v == "True" || v == "yes" || v == "on" || v == "1")
			{
				s.frame_generation = true;
			}
			else if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				s.frame_generation = false;
			}
		}

		// "Frame Generation Method": FSR3, the only method; an earlier build's MihawkGen or Lossless Scaling is kept as its word so the launcher
		// can report it (the frontend reports a word that is none of them, ps5_main.cpp)
		if (const YAML::Node node = section["Frame Generation Method"]; node && node.IsScalar())
		{
			std::string w;

			for (char c : node.Scalar())
			{
				if (std::isalnum(static_cast<unsigned char>(c)))
				{
					w += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
				}
			}

			s.frame_generation_method = w == "mihawkgen" || w == "mihawk" ? "mihawkgen" : w == "fsr3" || w == "fsr" ? "fsr3" :
				w == "lossless" || w == "losslessscaling" || w == "lsfg" ? "lossless" : "";
		}

		if (const YAML::Node node = section["Frame Generation Auto Off"]; node)
		{
			s.have_auto_off = true;
			size_t ignored = 0;

			if (node.IsScalar())
			{
				s.frame_generation_auto_off = parse_title_list(node.Scalar(), &ignored);
			}
			else if (node.IsSequence())
			{
				for (const YAML::Node& item : node)
				{
					if (item.IsScalar())
					{
						s.frame_generation_auto_off.merge(parse_title_list(item.Scalar(), &ignored));
					}
				}
			}
			else if (!node.IsNull())
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Auto Off must be title IDs separated by spaces");
			}

			if (ignored)
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Auto Off: %zu word(s) that are not title IDs left out", ignored);
			}
		}

		// PS5SX3 TB17.7: "Frame Generation Off Required" (ps5_launcher_framegen.h; the title ships it in ps5-defaults.yml), read as the list above
		if (const YAML::Node node = section["Frame Generation Off Required"]; node)
		{
			size_t ignored = 0;

			if (node.IsScalar())
			{
				s.frame_generation_off_required = parse_title_list(node.Scalar(), &ignored);
			}
			else if (node.IsSequence())
			{
				for (const YAML::Node& item : node)
				{
					if (item.IsScalar())
					{
						s.frame_generation_off_required.merge(parse_title_list(item.Scalar(), &ignored));
					}
				}
			}
			else if (!node.IsNull())
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Off Required must be title IDs separated by spaces");
			}

			if (ignored)
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Off Required: %zu word(s) that are not title IDs left out", ignored);
			}
		}

		// PS5SX3 TB19: "Dedicated PPU Core" (true or false, only when set) and "Dedicated PPU Core Games" (title IDs), ps5_launcher_switches.h
		read_switch(section, "Dedicated PPU Core", "Dedicated PPU Core Games", s.dedicated_ppu_core, s.dedicated_ppu_core_games);
		read_switch(section, "Multithreaded RSX", "Multithreaded RSX Games", s.multithreaded_rsx, s.multithreaded_rsx_games);

		// PS5SX3 TB18: "Frame Generation Off Required Below 100 Hz" (ps5_launcher_framegen.h; the title ships it in ps5-defaults.yml), read as the
		// lists above
		if (const YAML::Node node = section["Frame Generation Off Required Below 100 Hz"]; node)
		{
			size_t ignored = 0;

			if (node.IsScalar())
			{
				s.frame_generation_off_below_100hz = parse_title_list(node.Scalar(), &ignored);
			}
			else if (node.IsSequence())
			{
				for (const YAML::Node& item : node)
				{
					if (item.IsScalar())
					{
						s.frame_generation_off_below_100hz.merge(parse_title_list(item.Scalar(), &ignored));
					}
				}
			}
			else if (!node.IsNull())
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Off Required Below 100 Hz must be title IDs separated by spaces");
			}

			if (ignored)
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Off Required Below 100 Hz: %zu word(s) that are not title IDs left out", ignored);
			}
		}

		// PS5SX3 TB20 (AI-assisted): "Frame Generation Auto On" (ps5_launcher_framegen.h; the title ships it in ps5-defaults.yml), read as the lists above
		if (const YAML::Node node = section["Frame Generation Auto On"]; node)
		{
			size_t ignored = 0;

			if (node.IsScalar())
			{
				s.frame_generation_auto_on = parse_title_list(node.Scalar(), &ignored);
			}
			else if (node.IsSequence())
			{
				for (const YAML::Node& item : node)
				{
					if (item.IsScalar())
					{
						s.frame_generation_auto_on.merge(parse_title_list(item.Scalar(), &ignored));
					}
				}
			}
			else if (!node.IsNull())
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Auto On must be title IDs separated by spaces");
			}

			if (ignored)
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Auto On: %zu word(s) that are not title IDs left out", ignored);
			}
		}

		return s;
	}

	std::string library_dir()
	{
		return ps5::paths::cache_dir() + "launcher/";
	}

	std::string state_file()
	{
		return ps5::paths::config_dir() + "launcher.txt";
	}

	std::string custom_config_dir()
	{
		return ps5::paths::config_dir() + "custom_configs/";
	}

	std::string game_configs_dir()
	{
		return ps5::paths::executable_dir() + "game_configs/";
	}

	std::string game_configs_wiki_dir()
	{
		// PS5SX3 TB21 (AI-assisted): the config database System Update > Download patches and settings filtered the same way, when it is
		// whole (ps5_rpcs3_db_fetch.h), instead of the one the title ships
		if (ps5::rpcs3db::downloaded_configs_there())
		{
			return ps5::rpcs3db::downloaded_configs_dir();
		}

		return ps5::paths::executable_dir() + "game_configs_wiki/";
	}

	void keep_title_patches()
	{
		if (!ps5::paths::title_folder().empty())
		{
			return;
		}

		namespace pd = ps5::patchdefaults;
		size_t kept = 0;

		for (const std::string& path : {pd::list_file(), pd::own_list_file(), pd::own_patch_file(), pd::patch_file()})
		{
			kept += ps5::titlefiles::keep(path);
		}

		ps5::log::info("LAUNCHER", "the title's own files kept in memory (it does not run from its usual folder): %zu of 4 patch files", kept);
	}

	void keep_title_settings(const std::vector<std::string>& title_ids, const std::atomic<bool>* cancel)
	{
		if (!ps5::paths::title_folder().empty())
		{
			return;
		}

		const auto start = std::chrono::steady_clock::now();
		size_t games = 0;
		size_t kept = 0;

		for (const std::string& id : title_ids)
		{
			if (cancel && cancel->load())
			{
				break; // (a game is started, which waits for this)
			}

			if (!id.empty())
			{
				const std::string name = "config_" + id + ".yml";
				games++;
				kept += ps5::titlefiles::keep(game_configs_dir() + name);
				kept += ps5::titlefiles::keep(ps5::paths::executable_dir() + "game_configs_wiki/" + name);
			}
		}

		ps5::log::info("LAUNCHER", "the title's own files kept in memory: %zu with the settings of %zu game(s), in %.2f s", kept, games,
			std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
	}

	namespace
	{
		// The console's USB drives and extended storage, there or not.
		std::vector<std::string> drives()
		{
			std::vector<std::string> out;

			for (int i = 0; i < 8; i++)
			{
				out.push_back("/mnt/usb" + std::to_string(i));
			}

			out.push_back("/mnt/ext0");
			out.push_back("/mnt/ext1"); // TB13.2: the M.2 SSD (a tester's games there were neither scanned nor offered by the picker)
			return out;
		}

		// Every place games may be looked for, in order (each with a trailing '/', and once): the usual ones, ps5.yml's Game Folders (relative
		// to the root when not absolute), and (TB8) the ones the person added on the shelf.
		std::vector<std::pair<std::string, shelf::game_folder::source>> folder_candidates(const settings& s)
		{
			using source = shelf::game_folder::source;
			std::vector<std::pair<std::string, source>> candidates;
			candidates.emplace_back(ps5::paths::games_dir(), source::usual);
			candidates.emplace_back(ps5::paths::emulator_dir() + "iso/", source::usual);

			// The names PS3 people already use for their games (multiMAN and webMAN's PS3ISO and GAMES folders), on the console's
			// USB drives and extended storage, and in /data.
			std::vector<std::string> roots = drives();
			roots.insert(roots.begin(), "/data");

			// (AI-assisted) The last four are README.md's folder for games, /data/homebrew/PPSA99303/rpcs3/games/: a title that runs from another
			// place keeps its data in /data/rpcs3 (ps5_paths.cpp) and games_dir() with it, so whoever followed README.md found an empty library;
			// the same one where an older /data/rpcs3 that took its place set it aside; on a drive that has PS5SX3 under data/, as /data has; and
			// next to eboot.bin, where some put it.
			for (const std::string& root : roots)
			{
				for (const char* name : {"PS3ISO", "GAMES", "ps3", "PS3", "homebrew/PPSA99303/rpcs3/games", "homebrew/PPSA99303/rpcs3-before-move/games",
					"data/homebrew/PPSA99303/rpcs3/games", "homebrew/PPSA99303/games"})
				{
					candidates.emplace_back(root + "/" + name + "/", source::usual);
				}
			}

			for (const std::string& folder : s.game_folders)
			{
				candidates.emplace_back(folder.starts_with('/') ? folder : ps5::paths::root() + "/" + folder, source::ps5_yml);
			}

			for (const std::string& folder : s.added_folders)
			{
				candidates.emplace_back(folder, source::added);
			}

			std::vector<std::pair<std::string, source>> out;
			std::set<std::string> seen;

			for (auto& [path, from] : candidates)
			{
				if (seen.insert(with_slash(path)).second)
				{
					out.emplace_back(with_slash(path), from);
				}
			}

			return out;
		}
	}

	std::vector<std::string> game_folders(const settings& s, std::vector<std::string>* dropped)
	{
		std::vector<std::string> out;

		for (const auto& [folder, from] : folder_candidates(s))
		{
			if (fs::is_dir(folder))
			{
				out.push_back(folder);
			}
			else if (from == shelf::game_folder::source::ps5_yml)
			{
				// The usual places are only looked at when they are there; a folder the person named should be.
				ps5::log::error("SHELF", "ps5.yml: Game Folders names %s, which is not a folder", folder.c_str());
			}
		}

		// PS5SX3 TB8: each folder once, whatever the path to it (testers saw games twice: on a USB drive that ignores case, "ps3" and "PS3"
		// are one folder; a folder of ps5.yml may be one of the usual places through a link or through /app0).
		return shelf::unique_folders(out, folder_views(), dropped);
	}

	std::vector<std::string> top_folders(const std::vector<std::string>& folders)
	{
		std::vector<std::string> out = {"/data/homebrew/"};

		for (const std::string& drive : drives())
		{
			for (const char* name : {"/", "/homebrew/", "/data/homebrew/", "/PS5SX3/"})
			{
				out.push_back(drive + name);
			}
		}

		std::erase_if(out, [&](const std::string& folder)
		{
			return !fs::is_dir(folder) || std::find(folders.begin(), folders.end(), folder) != folders.end();
		});

		return out;
	}

	std::vector<std::string> ps3_folders(const std::vector<std::string>& folders)
	{
		const auto lower = [](std::string text)
		{
			std::transform(text.begin(), text.end(), text.begin(), [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });
			return text;
		};

		std::vector<std::string> out;
		std::set<std::string> known; // (in small letters: most drives take "ps3" and "PS3" for one folder)

		for (const std::string& folder : folders)
		{
			known.insert(lower(folder));
		}

		const auto add = [&](const std::string& folder)
		{
			// (not a game's own folder, "Gran Turismo 5 [PS3]": it is found as one)
			if (!fs::is_file(folder + "PS3_GAME/PARAM.SFO") && !fs::is_file(folder + "PARAM.SFO") && known.insert(lower(folder)).second)
			{
				out.push_back(folder);
			}
		};

		for (const std::string& drive : drives())
		{
			for (const auto& entry : fs::dir(drive))
			{
				if (!entry.is_directory || entry.name.empty() || entry.name[0] == '.')
				{
					continue;
				}

				const std::string name = lower(entry.name);
				const std::string folder = drive + "/" + entry.name + "/";

				if (name.find("ps3") != std::string::npos || name.find("playstation 3") != std::string::npos)
				{
					add(folder);
				}
				else if (name == "roms" || name == "emulation" || name == "rpcs3")
				{
					for (const auto& below : fs::dir(folder))
					{
						if (below.is_directory && lower(below.name) == (name == "rpcs3" ? "games" : "ps3"))
						{
							add(folder + below.name + "/");
						}
					}
				}
			}
		}

		return out;
	}

	std::vector<shelf::game_folder> folder_list(const settings& s)
	{
		// The usual places that are there (each once, as the scan looks in them), then ps5.yml's and the added ones as they are listed, there or
		// not: a folder the person named, or a USB drive that is out, stays on the page (where an added one can be taken off).
		using source = shelf::game_folder::source;
		std::vector<std::string> usual;
		std::vector<shelf::game_folder> out;

		for (const auto& [folder, from] : folder_candidates(s))
		{
			if (from == source::usual && fs::is_dir(folder))
			{
				usual.push_back(folder);
			}
		}

		for (const std::string& folder : shelf::unique_folders(usual, folder_views()))
		{
			out.push_back({folder, source::usual, true});
		}

		for (const auto& [folder, from] : folder_candidates(s))
		{
			if (from != source::usual)
			{
				out.push_back({folder, from, fs::is_dir(folder)});
			}
		}

		return out;
	}

	std::vector<std::string> added_folders()
	{
		shelf::user_state state;
		state.load(state_file());
		return state.folders();
	}

	std::vector<shelf::folder_view> folder_views()
	{
		// /app0 shows the title's own folder (nullfs: the folder's inodes, a device number of its own) when the title runs from one of its usual
		// places: a path under /app0 is the same file as the one under that folder (the root move's check, ps5_paths.cpp).
		const ps5::paths::detail::root_places places = ps5::paths::detail::console_places();

		// PS5SX3 game tiles: /app0 is the tile's folder then, not PS5SX3's (whose files it holds only as links and copies).
		if (places.game_tile)
		{
			return {};
		}

		const std::string folder = ps5::paths::detail::find_title_folder(places.app_dir, places.title_dirs);

		if (folder.empty())
		{
			return {};
		}

		return {{with_slash(places.app_dir), with_slash(folder)}};
	}

	shelf::scan_config make_scan_config(const settings& s)
	{
		shelf::scan_config cfg;
		std::vector<std::string> dropped;
		cfg.game_dirs = game_folders(s, &dropped);
		cfg.top_dirs = top_folders(cfg.game_dirs);
		cfg.views = folder_views();

		for (const std::string& folder : ps3_folders(cfg.game_dirs))
		{
			ps5::log::info("SHELF", "%s is named after the PS3: looked through for games too", folder.c_str());
			cfg.game_dirs.push_back(folder);
		}

		for (const std::string& note : dropped)
		{
			ps5::log::info("SHELF", "game folder %s: looked in once", note.c_str());
		}

		// RPCS3's own dev_hdd0 (where vfs.yml puts it), as for the trophy sets (trophy_dir), the packages and the updates: they install
		// there, and an update's TROPDIR is looked for there.
		cfg.installed_dir = rpcs3::utils::get_hdd0_game_dir();
		cfg.cache_dir = library_dir();
		return cfg;
	}

	std::string scan_check(const settings& yml)
	{
		// (with the folders added on the shelf, as the launcher looks in them)
		settings s = yml;
		s.added_folders = added_folders();
		const shelf::scan_config cfg = make_scan_config(s);
		ps5::log::stage("shelf-scan: looking for games");

		for (const std::string& dir : cfg.game_dirs)
		{
			ps5::log::info("SHELF", "  folder %s", dir.c_str());
		}

		ps5::log::info("SHELF", "  installed games: %s", cfg.installed_dir.c_str());

		shelf::scan_report first;
		const std::vector<shelf::game_entry> games = shelf::scan_games(cfg, &first);

		ps5::log::info("SHELF", "scan 1: %zu candidate(s), %zu game(s): %zu read, %zu remembered, %zu rejected%s, %.2f s", first.candidates, first.games, first.read,
			first.remembered, first.rejected, first.duplicates ? fmt::format(", %zu found again through another path", first.duplicates).c_str() : "", first.seconds);

		for (const shelf::game_entry& g : games)
		{
			ps5::log::info("SHELF", "  game %s \"%s\" [%s] id=%s version=%s region=%s size=%s resolution=%s icon=%s pic=%s trophies=%s%s%s", g.key.c_str(),
				g.title.c_str(), g.kind.c_str(), g.title_id.c_str(), g.version.c_str(), g.region.c_str(), shelf::format_size(g.size_bytes).c_str(),
				shelf::best_resolution(g.resolutions).c_str(), g.icon_path.empty() ? "no" : "yes", g.pic_path.empty() ? "no" : "yes",
				joined(g.trophy_sets).c_str(), g.problem.empty() ? "" : " problem: ", g.problem.c_str());
			// (PS5SX3 TB23: a multi-game disc's other game: its folder)
			ps5::log::info("SHELF", "    starts %s%s%s", g.path.c_str(), g.game_dir.empty() ? "" : " folder ", g.game_dir.c_str());
		}

		// A second look at an unchanged library reads nothing.
		shelf::scan_report second;
		const std::vector<shelf::game_entry> again = shelf::scan_games(cfg, &second);
		const bool same = again.size() == games.size() && std::equal(again.begin(), again.end(), games.begin(), [](const shelf::game_entry& a, const shelf::game_entry& b)
		{
			return a.key == b.key && a.title == b.title && a.path == b.path && a.icon_path == b.icon_path && a.pic_path == b.pic_path && a.problem == b.problem &&
				a.trophy_sets == b.trophy_sets && a.game_dir == b.game_dir;
		});

		ps5::log::info("SHELF", "scan 2: %zu game(s): %zu read again, %zu remembered, %.2f s%s", second.games, second.read, second.remembered, second.seconds,
			same ? ", the same list" : ", NOT the same list");

		if (second.read != 0 || second.remembered != second.games || !same)
		{
			ps5::log::error("SHELF", "the second scan should have taken everything from library.txt");
		}

		return fmt::format("%zu game(s) in %.2f s; the second look remembered %zu", first.games, first.seconds, second.remembered);
	}

	std::string trophy_dir()
	{
		// dev_hdd0 where vfs.yml puts it (rpcs3::utils reads the configuration, not the mounted VFS, so this works between games), and
		// the user every game runs as (ps5_main.cpp: Emu.SetUsr("00000001")).
		const std::string& user = Emu.GetUsr();
		return rpcs3::utils::get_hdd0_dir() + "home/" + (user.empty() ? std::string("00000001") : user) + "/trophy/";
	}

	std::string trophy_check(const settings& s)
	{
		const std::string root = trophy_dir();
		ps5::log::stage("trophy-check: the trophy sets in %s and the games they belong to", root.c_str());

		shelf::scan_report report;
		settings with_added = s; // (with the folders added on the shelf, as the launcher looks in them)
		with_added.added_folders = added_folders();
		const std::vector<shelf::game_entry> games = shelf::scan_games(make_scan_config(with_added), &report);
		const std::map<std::string, shelf::trophy_set> sets = read_trophy_sets(root);
		const std::map<std::string, std::vector<std::string>> remembered = ps5::trophies::remembered_sets();
		const std::map<std::string, std::vector<shelf::trophy_set>> by_game = match_trophies(games, sets, remembered);

		ps5::log::info("TROPHY", "%zu set(s) installed, %zu game(s) on the shelf, %zu title ID(s) in trophy_sets.txt", sets.size(), games.size(),
			remembered.size());

		std::set<std::string> matched;
		size_t with_trophies = 0;

		for (const shelf::game_entry& g : games)
		{
			const auto registered = remembered.find(g.title_id);
			ps5::log::info("TROPHY", "  game %s \"%s\": TROPDIR %s, registered %s", g.key.c_str(), g.title.c_str(), joined(g.trophy_sets).c_str(),
				registered == remembered.end() ? "none" : joined(registered->second).c_str());

			const auto it = by_game.find(g.key);

			if (it == by_game.end())
			{
				ps5::log::info("TROPHY", "    no trophy set installed");
				continue;
			}

			with_trophies++;

			for (const shelf::trophy_set& set : it->second)
			{
				matched.insert(set.id);
				ps5::log::info("TROPHY", "    set %s", describe_set(set).c_str());
			}
		}

		for (const auto& [name, set] : sets)
		{
			if (!matched.count(name))
			{
				ps5::log::info("TROPHY", "  no game on the shelf has the set %s", describe_set(set).c_str());
			}
		}

		return fmt::format("%zu set(s), %zu of %zu game(s) with trophies, %zu set(s) no game has", sets.size(), with_trophies, games.size(),
			sets.size() - matched.size());
	}
}
