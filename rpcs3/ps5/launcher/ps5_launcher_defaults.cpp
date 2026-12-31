// RPCS3-PS5 launcher: the recommended settings of a game (see ps5_launcher.h, "recommended settings").
//
// Before each launch the launcher decides which parts of what is known to help the game apply (shelf::decide_defaults), and tells the two who write
// it down: shelf::apply_game_options (the game's custom configuration: the settings of the config database and of the title, the firmware libraries,
// and a header that says what was applied) and the patch engine (the patches, and the settings of the frame-rate patches). The same decision, made
// without the launch, is the line under the options sheet's title. PS5SX3 TB9: a game with a configuration file of its own gets none of it, but the
// options the person chose for it go over that file when it boots (hand_over_own_config_options).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/filesystem/ps5_title_files.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_game_options.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/shelf/shelf_merge.h"

#include "Utilities/File.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <map>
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

		// The file as a YAML map, or an undefined node (a missing, odd or big file).
		bool load_map(const std::string& path, YAML::Node& out)
		{
			const fs::file file = ps5::titlefiles::open(path);

			if (!file || file.size() > (4u << 20))
			{
				return false;
			}

			auto [node, error] = yaml_load(file.to_string());

			if (!error.empty())
			{
				return false;
			}

			const YAML::Node& root = node;

			if (!root.IsDefined() || !root.IsMap())
			{
				return false;
			}

			out = node;
			return true;
		}

		// PS5SX3 TB11: the settings the game needs to run (the "# required" lines of the title's file for it, shelf_merge.h), but those the person
		// chose on the sheet (`chosen`). After 1.0 (AI-assisted): and the config database's "Accurate RSX reservation access" (shelf_merge.h,
		// with_database_required).
		shelf::required_settings title_required(const shelf::game_entry& game, const std::map<std::string, std::string>& chosen)
		{
			if (game.title_id.empty())
			{
				return {};
			}

			const auto text_in = [&](const std::string& dir) -> std::string
			{
				if (dir.empty())
				{
					return {};
				}

				const fs::file file = ps5::titlefiles::open(with_slash(dir) + "config_" + game.title_id + ".yml");
				return file && file.size() <= (4u << 20) ? file.to_string() : std::string{};
			};

			return shelf::required_from_shipped(shelf::with_database_required(text_in(game_configs_dir()), text_in(game_configs_wiki_dir())), chosen);
		}

		// A scalar setting of a configuration file: "Video", "Vblank Rate".
		bool read_setting(const std::string& path, const std::string& section, const std::string& key, std::string& out)
		{
			YAML::Node root;

			if (!load_map(path, root))
			{
				return false;
			}

			const YAML::Node& view = root;
			const YAML::Node sec = view[section];

			if (!sec.IsDefined() || !sec.IsMap())
			{
				return false;
			}

			const YAML::Node value = sec[key];

			if (!value.IsDefined() || !value.IsScalar())
			{
				return false;
			}

			out = value.Scalar();
			return true;
		}

		// The settings the title's files hold for the game ("Section/Key"): the config database's and the title's own, a key in both once. The
		// firmware libraries are not counted: they are decided apart (ps5_launcher_packages.cpp).
		std::set<std::string> layer_settings(const shelf::game_entry& game)
		{
			std::set<std::string> keys;

			if (game.title_id.empty())
			{
				return keys;
			}

			const std::string name = "config_" + game.title_id + ".yml";
			std::vector<std::string> paths;

			if (const std::string wiki = game_configs_wiki_dir(); !wiki.empty())
			{
				paths.push_back(with_slash(wiki) + name);
			}

			paths.push_back(with_slash(game_configs_dir()) + name);

			for (const std::string& path : paths)
			{
				YAML::Node root;

				if (!load_map(path, root))
				{
					continue;
				}

				for (const auto& section : root)
				{
					if (!section.second.IsMap())
					{
						continue;
					}

					for (const auto& item : section.second)
					{
						if (section.first.Scalar() == "Core" && item.first.Scalar() == "Libraries Control")
						{
							continue;
						}

						keys.insert(section.first.Scalar() + "/" + item.first.Scalar());
					}
				}
			}

			return keys;
		}

		// What a setting is for the game without a frame-rate patch's settings: the title's file for the game, the config database's, the person's
		// ps5.yml and config.yml, then RPCS3's own default.
		std::string value_without_pairing(const shelf::game_entry& game, const std::string& path)
		{
			const size_t slash = path.find('/');
			const std::string section = path.substr(0, slash);
			const std::string key = slash == std::string::npos ? std::string{} : path.substr(slash + 1);
			std::string value;

			if (!game.title_id.empty())
			{
				const std::string name = "config_" + game.title_id + ".yml";

				if (read_setting(with_slash(game_configs_dir()) + name, section, key, value))
				{
					return value;
				}

				if (const std::string wiki = game_configs_wiki_dir(); !wiki.empty() && read_setting(with_slash(wiki) + name, section, key, value))
				{
					return value;
				}
			}

			if (read_setting(ps5::paths::ps5_config_file(), section, key, value) || read_setting(ps5::paths::config_dir() + "config.yml", section, key, value))
			{
				return value;
			}

			return ps5::patchdefaults::setting_default(path);
		}

		// The game's app version as RPCS3's patches write it: the shelf shows "1.05", the database has "01.05".
		std::string patch_version_of(const std::string& shown)
		{
			const size_t dot = shown.find('.');
			return dot == 1 ? "0" + shown : shown;
		}

		// The rows that apply to the game's version, or all of them when the game's version is not known to the list (a game updated past the
		// versions the patch database has still gets what its serial has: the patch engine decides with the version it really boots).
		std::vector<ps5::patchdefaults::row> rows_for_version(const std::vector<ps5::patchdefaults::row>& rows, const std::string& shown_version)
		{
			const std::string version = patch_version_of(shown_version);
			std::vector<ps5::patchdefaults::row> match;

			for (const auto& r : rows)
			{
				if (r.version == version || r.version == "All")
				{
					match.push_back(r);
				}
			}

			return match.empty() ? rows : match;
		}

		// Which parts of the recommended settings are on for the game, and the settings a frame-rate patch must agree with (else it stays off):
		// the options chosen on the sheet, then the ones the game needs to run.
		struct plan_and_choices
		{
			shelf::defaults_plan plan;
			std::map<std::string, std::string> chosen;
		};

		plan_and_choices plan_of(const shelf::game_entry& game, const shelf::game_state* state)
		{
			plan_and_choices out;
			const defaults_switches sw = read_defaults_switches();
			shelf::defaults_facts facts;
			facts.has_title_id = !game.title_id.empty();
			facts.game_off = state && !shelf::defaults_on(*state);
			facts.all_off = sw.all;
			facts.patches_off = sw.patches;
			facts.fps_off = sw.fps;
			facts.own_config = has_own_configuration(game);
			out.plan = shelf::decide_defaults(facts);

			if (state)
			{
				out.chosen = shelf::chosen_settings(*state);
			}

			// PS5SX3 TB15.3: and the settings the game needs to run, which go over its configuration at each boot (hand_over_own_config_options): a
			// frame-rate patch whose settings say otherwise stays off, as for the sheet's choices (which win over both). GTA IV runs with test build
			// 1's settings, its Frame limit 30 among them: its "Unlock FPS" (Frame limit 60) would set 60 when it is applied, after them.
			for (const auto& [path, value] : title_required(game, out.chosen).values)
			{
				out.chosen.emplace(path, value);
			}

			return out;
		}

		// PS5SX3 TB18.1: the person's patch_config.yml turns the row's patch off (hash > patch > game title > serial > app version > Enabled: false,
		// as the Patches pages write a switch). Each level is asked whether it is a map first (the PS5 build has no exceptions), and no node is
		// assigned to another (yaml-cpp would change the one assigned to).
		bool switched_off(const YAML::Node& config, const ps5::patchdefaults::row& r)
		{
			const auto child = [](const YAML::Node& node, const std::string& key) -> YAML::Node
			{
				return node.IsDefined() && node.IsMap() ? node[key] : YAML::Node();
			};

			const YAML::Node enabled = child(child(child(child(child(child(config, r.hash), r.name), r.title), r.serial), r.version), "Enabled");
			return enabled.IsDefined() && enabled.IsScalar() && enabled.Scalar() == "false";
		}
	}

	defaults_switches read_defaults_switches()
	{
		const std::string dir = ps5::paths::config_dir();
		defaults_switches s;
		s.all = fs::is_file(dir + "no-game-defaults.txt");
		s.patches = fs::is_file(dir + "no-default-patches.txt");
		s.fps = fs::is_file(dir + "no-fps-defaults.txt");
		return s;
	}

	game_defaults decide_game_defaults(const shelf::game_entry& game, const shelf::game_state* state)
	{
		game_defaults out;
		plan_and_choices decided = plan_of(game, state);

		out.plan = decided.plan;
		out.apply.layers = out.plan.layers;
		out.patches.on = out.plan.patches;
		out.patches.frame_rate = out.plan.fps;
		out.patches.required = out.plan.required; // PS5SX3 TB9: the patches the game needs to run, whatever its switches say
		out.patches.words = shelf::defaults_words(out.plan);
		out.patches.chosen = std::move(decided.chosen); // (the sheet's choices and the settings the game needs to run: plan_of)

		shelf::defaults_info& info = out.info;
		info.off = out.plan.off;
		info.patches_switch = out.plan.patches_switch;
		info.fps_switch = out.plan.fps_switch;

		const std::string id = game.title_id.empty() ? game.key : game.title_id;

		if (out.plan.off != shelf::defaults_off::none)
		{
			out.log_line = "recommended settings for " + id + ": " + out.patches.words;
			return out;
		}

		// The settings of the title's files.
		info.fixes = layer_settings(game).size();

		// The firmware libraries.
		const recommended_libraries libs = recommended_libraries_for(game);

		for (const std::string& entry : libs.entries)
		{
			std::string name;
			bool lle = false;

			if (shelf::parse_library_entry(entry, name, lle))
			{
				info.libs.push_back(name);
			}
		}

		info.libs_need_firmware = libs.need_firmware;
		info.first_start = !info.libs.empty() && state && !state->libs_notice;

		// The patches and the frame-rate patches, with what the frame-rate ones set.
		std::string patch_words;
		std::vector<std::string> fps_lines;

		if (out.plan.patches && !game.title_id.empty())
		{
			const ps5::patchdefaults::game_patches found = ps5::patchdefaults::patches_for(game.title_id);
			const std::vector<ps5::patchdefaults::row> rows = rows_for_version(found.rows, game.version);
			std::set<std::string> plain, fps;
			std::vector<ps5::patchdefaults::row> paired; // the frame-rate rows whose settings apply

			for (const ps5::patchdefaults::row& r : rows)
			{
				if (!r.frame_rate())
				{
					plain.insert(r.name);
				}
				else if (!out.plan.fps)
				{
					continue;
				}
				else if (!ps5::patchdefaults::compatible(r, out.patches.chosen))
				{
					info.fps_left_out = true;
				}
				else if (fps.insert(r.name).second)
				{
					info.fps_patches.push_back(r.name);
					paired.push_back(r);
				}
			}

			info.patches = plain.size();

			// What the frame-rate patches set, each setting once (the first patch that names it), with the value it replaces.
			std::vector<ps5::patchdefaults::setting> settings;
			std::map<std::string, std::string> old_values;

			for (const ps5::patchdefaults::row& r : paired)
			{
				for (const ps5::patchdefaults::setting& s : r.pairing)
				{
					if (!old_values.count(s.path()))
					{
						old_values[s.path()] = value_without_pairing(game, s.path());
						settings.push_back(s);
					}
				}
			}

			if (!settings.empty())
			{
				info.fps_change = ps5::patchdefaults::describe_change(settings, old_values);
			}

			patch_words = std::to_string(info.patches) + " patch(es)";

			for (const std::string& name : info.fps_patches)
			{
				patch_words += ", frame-rate patch " + name;
			}

			if (!info.fps_change.empty())
			{
				patch_words += " [" + info.fps_change + "]";
			}

			if (info.fps_left_out)
			{
				patch_words += ", a frame-rate patch stays off (it needs a setting you chose, or the game requires, otherwise)";
			}

			// The header of the custom configuration, for the frame-rate patches: the values each replaces. (The patch engine sets them when the patch
			// is applied, ps5/platform/ps5_patch_defaults.cpp; the PAT lines of the log say what it did.)
			for (const ps5::patchdefaults::row& r : paired)
			{
				if (r.pairing.empty())
				{
					continue;
				}

				std::map<std::string, std::string> olds;

				for (const auto& s : r.pairing)
				{
					olds[s.path()] = value_without_pairing(game, s.path());
				}

				fps_lines.push_back("Frame-rate patch \"" + r.name + "\" (" + (r.version == "All" ? "all versions" : r.version) + "): " +
					ps5::patchdefaults::describe_change(r.pairing, olds) + ". Set when the patch is applied, over the settings of this file.");
			}
		}

		std::string lib_words;

		for (const std::string& entry : libs.entries)
		{
			lib_words += (lib_words.empty() ? "" : ", ") + entry;
		}

		const std::string libs_text = lib_words.empty() ? (libs.need_firmware ? "wanted, the PS3 firmware is missing" : "none") : lib_words;
		const std::string summary = "settings of the title's files: " + std::to_string(info.fixes) + "; firmware libraries: " + libs_text + "; patches: " +
			(patch_words.empty() ? (out.plan.patches ? "none" : "off") : patch_words);
		out.log_line = "recommended settings for " + id + ": " + out.patches.words + "; " + summary;
		out.apply.comments.push_back("Recommended settings: " + out.patches.words + ". " + summary);
		out.apply.comments.insert(out.apply.comments.end(), fps_lines.begin(), fps_lines.end());
		return out;
	}

	frame_rate_facts frame_rate_facts_for(const shelf::game_entry& game, const shelf::game_state* state)
	{
		frame_rate_facts out;
		const plan_and_choices decided = plan_of(game, state);
		out.words = shelf::defaults_words(decided.plan);
		out.on = decided.plan.patches && decided.plan.fps && !game.title_id.empty();

		if (!out.on)
		{
			return out;
		}

		// (every version's rows of the game: which versions a patch fits is the point; a row the person switched off on the Patches page is not one)
		const ps5::patchdefaults::game_patches found = ps5::patchdefaults::patches_for(game.title_id);
		std::vector<ps5::patchdefaults::row> rows;
		YAML::Node person;
		const bool switches = load_map(patch_engine::get_patch_config_path(), person);

		for (const ps5::patchdefaults::row& r : found.rows)
		{
			if (!(r.frame_rate() && switches && switched_off(person, r)))
			{
				rows.push_back(r);
			}
		}

		for (const ps5::patchdefaults::frame_rate_fit& fit : ps5::patchdefaults::frame_rate_fits(rows, game.title_id, decided.chosen))
		{
			out.patches.push_back({fit.name, fit.versions});
		}

		// PS5SX3 TB21 (AI-assisted): the patches the game needs to run, by patch, with their versions (God of War: Ascension's eviction guard is
		// for 1.12, its Disable MLAA for 1.04 and 1.12): an update to a version one of them is made for is not held (decide_update_hold).
		std::map<std::string, size_t> needed_at;

		for (const ps5::patchdefaults::row& r : found.rows)
		{
			if (!r.required || (switches && switched_off(person, r)))
			{
				continue;
			}

			const std::string key = r.hash + "|" + r.name;
			const auto [it, fresh] = needed_at.try_emplace(key, out.needed.size());

			if (fresh)
			{
				out.needed.push_back({r.name, {}});
			}

			std::vector<std::string>& versions = out.needed[it->second].versions;

			if (std::find(versions.begin(), versions.end(), r.version) == versions.end())
			{
				versions.push_back(r.version);
			}
		}

		return out;
	}

	void hand_over_own_config_options(const shelf::game_entry& game, const shelf::game_state* state, bool own_config)
	{
		// Only what the person chose (no option on Game default, nothing of the recommended settings), and only for a game whose own file RPCS3
		// reads instead of the launcher's: for the others the launcher's file holds the options already.
		const shelf::own_config_options chosen = own_config && state ? shelf::options_over_own_config(*state) : shelf::own_config_options{};

		// PS5SX3 TB11: and for every game, the settings it needs to run (the "# required" lines of the title's file for it, shelf_merge.h), but
		// those the person chose on the sheet: a file of the game's own, or the recommended settings turned off, does not take them away.
		const shelf::required_settings required = title_required(game, state ? shelf::chosen_settings(*state) : std::map<std::string, std::string>{});

		if (chosen.empty() && required.empty())
		{
			ps5::gameoptions::clear();
			return;
		}

		ps5::gameoptions::over_own_config wanted;
		wanted.title_id = game.title_id;
		wanted.settings = chosen.settings;
		wanted.libraries = chosen.libraries;
		wanted.required = required.settings;

		for (const std::string& word : chosen.words)
		{
			wanted.words += (wanted.words.empty() ? "" : ", ") + word;
		}

		for (const std::string& word : required.words)
		{
			wanted.required_words += (wanted.required_words.empty() ? "" : ", ") + word;
		}

		ps5::gameoptions::set_wanted(wanted);

		if (!required.empty())
		{
			ps5::log::info("LAUNCHER", "settings %s needs to run, applied over its configuration at each boot%s: %s", game.title_id.c_str(),
				own_config ? " (over the game's own configuration file too)" : "", wanted.required_words.c_str());
		}

		if (!chosen.empty())
		{
			ps5::log::info("LAUNCHER", "options chosen on the shelf for %s, applied over the game's own configuration file: %s", game.title_id.c_str(), wanted.words.c_str());
		}
	}

	void notify_first_library_start(const shelf::game_entry& game, shelf::game_state& state, shelf::lang language)
	{
		if (state.recommended_libs.empty() || state.libs_notice)
		{
			return;
		}

		state.libs_notice = true;
		const std::string text = shelf::first_start_notice(language);
		ps5::log::info("LAUNCHER", "%s: %s", game.title_id.empty() ? game.key.c_str() : game.title_id.c_str(), text.c_str());
		ps5::platform::notify(text);
	}
}
