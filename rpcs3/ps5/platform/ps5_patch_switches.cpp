// RPCS3-PS5 (PS5SX3 TB8): a game's patches and their switches in config/patch_config.yml (see ps5_patch_switches.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_patch_switches.h"

#include "Utilities/File.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <map>

namespace ps5::patchswitch
{
	namespace
	{
		// The person's switch at a patch's keys in patch_config.yml's tree: true/false when there is one (an entry's Enabled, or the legacy
		// true/false entry); an entry that only sets Configurable Values says nothing about it.
		bool person_switch(const YAML::Node& root, const keys& k, bool& on)
		{
			YAML::Node level = root;

			for (const std::string* key : {&k.hash, &k.description, &k.title, &k.serial})
			{
				if (!level.IsMap())
				{
					return false;
				}

				const YAML::Node next = level[*key];

				if (!next.IsDefined())
				{
					return false;
				}

				level.reset(next);
			}

			if (!level.IsMap())
			{
				return false;
			}

			const YAML::Node entry = level[k.version];

			if (!entry.IsDefined())
			{
				return false;
			}

			if (entry.IsScalar())
			{
				on = entry.as<bool>(false); // the legacy form, as load_config() reads it
				return true;
			}

			if (entry.IsMap())
			{
				if (const YAML::Node enabled = entry[patch_key::enabled]; enabled.IsDefined() && enabled.IsScalar())
				{
					on = enabled.as<bool>(false);
					return true;
				}
			}

			return false;
		}
	}

	bool find_keys(const patch_engine::patch_info& patch, const std::string& serial, const std::string& version, bool any_serial, keys& out, bool& enabled)
	{
		for (const auto& [title, serials] : patch.titles)
		{
			const std::string found_serial = serials.contains(serial) ? serial : any_serial && serials.contains(patch_key::all) ? std::string(patch_key::all) : std::string();

			if (found_serial.empty())
			{
				continue;
			}

			const patch_engine::patch_app_versions& versions = ::at32(serials, found_serial);
			const std::string found_version = versions.contains(version) ? version : versions.contains(patch_key::all) ? std::string(patch_key::all) : std::string();

			if (found_version.empty())
			{
				continue;
			}

			out.title = title;
			out.serial = found_serial;
			out.version = found_version;
			enabled = ::at32(versions, found_version).enabled;
			return true;
		}

		return false;
	}

	bool switch_in(const patch_engine::patch_map& map, const keys& k, bool* known)
	{
		if (known)
		{
			*known = false;
		}

		if (const auto h = map.find(k.hash); h != map.end())
		{
			if (const auto d = h->second.patch_info_map.find(k.description); d != h->second.patch_info_map.end())
			{
				if (const auto t = d->second.titles.find(k.title); t != d->second.titles.end())
				{
					if (const auto s = t->second.find(k.serial); s != t->second.end())
					{
						if (const auto v = s->second.find(k.version); v != s->second.end())
						{
							if (known)
							{
								*known = true;
							}

							return v->second.enabled;
						}
					}
				}
			}
		}

		return false;
	}

	std::vector<game_patch> match(const patch_engine::patch_map& map, const std::string& serial, const std::string& version)
	{
		std::map<std::string, game_patch> by_name;

		if (serial.empty())
		{
			return {};
		}

		for (const auto& [hash, container] : map)
		{
			for (const auto& [description, patch] : container.patch_info_map)
			{
				keys k;
				bool enabled = false;

				if (!find_keys(patch, serial, version, false, k, enabled))
				{
					continue;
				}

				k.hash = hash;
				k.description = description;
				game_patch& g = by_name[description];

				if (g.places.empty())
				{
					g.description = description;
					g.author = patch.author;
					g.notes = patch.notes.substr(0, patch.notes.find('\n'));
					g.group = patch.patch_group;
				}

				g.places.push_back(std::move(k));
			}
		}

		std::vector<game_patch> out;

		for (auto& [name, g] : by_name)
		{
			// (one order whatever the hash map's: by hash)
			std::sort(g.places.begin(), g.places.end(), [](const keys& a, const keys& b) { return a.hash < b.hash; });
			out.push_back(std::move(g));
		}

		return out;
	}

	bool apply_state(std::vector<game_patch>& patches, const patch_engine::patch_map& defaults, const std::string& person_yaml, std::string& error,
		const patch_engine::patch_map& required)
	{
		YAML::Node root;
		bool readable = true;

		if (!person_yaml.empty())
		{
			auto [node, parse_error] = yaml_load(person_yaml);

			if (!parse_error.empty())
			{
				error = "patch_config.yml does not read as YAML (" + parse_error + ")";
				readable = false;
			}
			else
			{
				root.reset(node);
			}
		}

		for (game_patch& g : patches)
		{
			g.recommended = false;
			g.chosen = false;
			g.required = false;
			bool person_on = false;

			for (const keys& k : g.places)
			{
				g.recommended = g.recommended || switch_in(defaults, k);
				g.required = g.required || switch_in(required, k);
				bool on = false;

				if (readable && root.IsMap() && person_switch(root, k, on))
				{
					// (one switch for the patch: the places are switched together; a place the person turned on wins)
					person_on = (g.chosen && person_on) || on;
					g.chosen = true;
				}
			}

			g.on = g.chosen ? person_on : g.recommended;
		}

		return readable;
	}

	bool set_switches(std::string& yaml_text, const std::vector<keys>& places, bool on, bool back, std::string& error)
	{
		YAML::Node root(YAML::NodeType::Map); // (a map from the start: a null node would not see what is put under a copy of it)

		if (!yaml_text.empty())
		{
			auto [node, parse_error] = yaml_load(yaml_text);

			if (!parse_error.empty())
			{
				error = "patch_config.yml does not read as YAML (" + parse_error + "): left as it is";
				return false;
			}

			if (node.IsMap())
			{
				root.reset(node);
			}
		}

		for (const keys& k : places)
		{
			if (back)
			{
				// Back to the recommended set: the person's Enabled goes, what else the entry holds stays; a level left empty goes too.
				std::vector<YAML::Node> path = {root};
				const std::string* names[] = {&k.hash, &k.description, &k.title, &k.serial, &k.version};
				bool there = true;

				for (const std::string* key : names)
				{
					const YAML::Node next = path.back().IsMap() ? path.back()[*key] : YAML::Node();

					if (!next.IsDefined())
					{
						there = false;
						break;
					}

					path.push_back(next);
				}

				if (!there)
				{
					continue;
				}

				YAML::Node entry = path.back();

				if (entry.IsMap())
				{
					entry.remove(patch_key::enabled);
				}

				// From the entry up: a level with nothing left in it (or a legacy true/false entry) is taken out of the one above it.
				for (size_t i = path.size() - 1; i > 0; i--)
				{
					const bool empty = (path[i].IsMap() && path[i].size() == 0) || (i == path.size() - 1 && path[i].IsScalar());

					if (!empty)
					{
						break;
					}

					path[i - 1].remove(*names[i - 1]);
				}

				continue;
			}

			// <hash>: <description>: <game>: <serial>: <version>: {Enabled: on} (each level a map; a level that is not one is replaced).
			YAML::Node level = root;

			for (const std::string* key : {&k.hash, &k.description, &k.title, &k.serial})
			{
				YAML::Node next = level[*key];

				if (!next.IsMap())
				{
					level[*key] = YAML::Node(YAML::NodeType::Map);
					next.reset(level[*key]);
				}

				level.reset(next);
			}

			YAML::Node entry = level[k.version];

			if (!entry.IsMap())
			{
				level[k.version] = YAML::Node(YAML::NodeType::Map);
				entry.reset(level[k.version]);
			}

			entry[patch_key::enabled] = on;
		}

		YAML::Emitter out;
		out << root;
		yaml_text = root.size() ? std::string(out.c_str(), out.size()) + "\n" : std::string();
		return true;
	}

	bool write_switches(const std::vector<keys>& places, bool on, bool back, std::string& error)
	{
		const std::string path = patch_engine::get_patch_config_path();
		std::string text;

		if (fs::file file{path})
		{
			text = file.to_string();
		}

		if (!set_switches(text, places, on, back, error))
		{
			return false;
		}

		// As patch_engine::save_config writes it: a file next to it, renamed over it once it is whole (a crash or a power cut in the middle of a
		// plain rewrite leaves a cut file, which the next boot cannot read: every patch setting of the person's is gone).
		fs::pending_file file(path);

		if (!file.file || file.file.write(text.data(), text.size()) < text.size() || !file.commit())
		{
			error = fmt::format("cannot write %s (%s)", path, fs::g_tls_error);
			return false;
		}

		return true;
	}

	std::string installed_version(const std::string& game_version, bool installed_game, const std::string& hdd_title_id, const std::string& title_id,
		const std::string& hdd_app_version, bool hdd_executable)
	{
		if (!title_id.empty() && hdd_title_id == title_id && !hdd_app_version.empty() && (installed_game || hdd_executable))
		{
			return hdd_app_version;
		}

		// The scan shows "01.05" as "1.05": the patch files write the app version as the PARAM.SFO has it.
		if (const size_t dot = game_version.find('.'); dot == 1)
		{
			return "0" + game_version;
		}

		return game_version;
	}
}
