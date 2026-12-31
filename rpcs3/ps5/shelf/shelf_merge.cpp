// RPCS3-PS5 launcher ("the shelf"): a game's custom configuration put together from its layers (see shelf_merge.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_merge.h"

#include "ps5/launcher/ps5_launcher_framegen.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <cstdlib>

namespace shelf
{
	namespace
	{
		// The lines the launcher puts after the marker (what the recommended settings did for the game): `text` starts with the marker line.
		std::string with_header(std::string text, const std::vector<std::string>& comments)
		{
			if (comments.empty() || text.empty())
			{
				return text;
			}

			std::string header;

			for (const std::string& line : comments)
			{
				header += (line.rfind('#', 0) == 0 ? line : "# " + line) + "\n";
			}

			const size_t eol = text.find('\n');
			text.insert(eol == std::string::npos ? text.size() : eol + 1, header);
			return text;
		}

		// Puts the settings of `node` over `merged` (a key of the same name is replaced).
		void put_over(YAML::Node& merged, const YAML::Node& node)
		{
			if (!merged.IsDefined() || merged.IsNull())
			{
				merged = node;
				return;
			}

			for (const auto& section : node)
			{
				for (const auto& item : section.second)
				{
					merged[section.first.Scalar()][item.first.Scalar()] = item.second;
				}
			}
		}

		// PS5SX3 TB13: the settings of `top` over `base` at every depth ("Video: Vulkan: Adapter" replaces only that setting of the sub-section).
		void deep_over(YAML::Node& base, const YAML::Node& top)
		{
			if (!base.IsDefined() || !base.IsMap())
			{
				base = YAML::Clone(top);
				return;
			}

			for (const auto& item : top)
			{
				const std::string key = item.first.Scalar();
				const YAML::Node& view = base;
				const YAML::Node there = view[key];

				if (item.second.IsMap() && there.IsDefined() && there.IsMap())
				{
					YAML::Node sub = base[key];
					deep_over(sub, item.second);
				}
				else
				{
					base[key] = YAML::Clone(item.second);
				}
			}
		}

		// The settings of `now` that `started` does not have as they are; `path` is where they are, for the list that is never taken.
		void collect_changes(const YAML::Node& started, const YAML::Node& now, YAML::Node& out, const std::string& path)
		{
			for (const auto& item : now)
			{
				const std::string key = item.first.Scalar();
				const std::string here = path.empty() ? key : path + "/" + key;

				// (The launcher decides the list; the display's rate sets Vblank NTSC Fixup while the game runs, ps5/video/ps5_latency.cpp.)
				if (here == "Core/Libraries Control" || here == "Video/Vblank NTSC Fixup")
				{
					continue;
				}

				// PS5SX3 TB18: frame generation's hold (29.92 at 59.94 Hz) is in Second Frame Limit while it runs: a save then is no change of
				// the person's. In two recent sets of the testers' reports, 156 of 1370 saves wrote it; the game then ran at 29.92 fps with frame
				// generation off too (the boot leaves such a value out since TB18 as well, ps5_emu_fixups.cpp).
				if (here == "Video/Second Frame Limit" && item.second.IsScalar() &&
					ps5::launcher::framegen_hold_limit(std::strtod(item.second.Scalar().c_str(), nullptr)))
				{
					continue;
				}

				const YAML::Node before = started.IsDefined() && started.IsMap() ? started[key] : YAML::Node();

				if (item.second.IsMap())
				{
					YAML::Node sub;
					collect_changes(before.IsDefined() && before.IsMap() ? before : YAML::Node(), item.second, sub, here);

					if (sub.IsDefined() && sub.IsMap() && sub.size())
					{
						out[key] = sub;
					}

					continue;
				}

				if (!before.IsDefined() || before.IsMap() || YAML::Dump(before) != YAML::Dump(item.second))
				{
					out[key] = YAML::Clone(item.second);
				}
			}
		}

		std::string emit(const YAML::Node& node)
		{
			YAML::Emitter out;
			out << node;
			return out.c_str();
		}

		// The block of comment lines at the end of the file (shelf_merge.h).
		std::string changes_block(const YAML::Node& changes)
		{
			std::string block = std::string(changes_marker) + " (PS5SX3 puts them over its recommended settings; Restore recommended settings takes them away):\n";
			const std::string text = emit(changes);

			for (size_t pos = 0; pos < text.size();)
			{
				const size_t end = std::min(text.find('\n', pos), text.size());
				const std::string_view line(text.data() + pos, end - pos);
				block += line.empty() ? std::string("#|\n") : std::string(changes_line_prefix) + std::string(line) + "\n";
				pos = end + 1;
			}

			return block;
		}

		YAML::Node load_map(const std::string& text)
		{
			if (text.empty())
			{
				return YAML::Node(YAML::NodeType::Undefined);
			}

			auto [node, error] = yaml_load(text);
			return error.empty() && node.IsDefined() && node.IsMap() ? node : YAML::Node(YAML::NodeType::Undefined);
		}
	}

	std::string merge_settings(const merge_input& in, std::vector<std::string>* problems)
	{
		if (in.wiki.empty() && in.shipped.empty() && in.changes.empty())
		{
			return with_header(in.options, in.comments);
		}

		YAML::Node merged;

		// The config database's settings first, then the title's own over them. The firmware libraries of these two files are not taken as they are (see
		// shelf_merge.h).
		const std::pair<const std::string*, const std::string*> layers[] = {{&in.wiki, &in.wiki_name}, {&in.shipped, &in.shipped_name}};

		for (const auto& [text, name] : layers)
		{
			if (text->empty())
			{
				continue;
			}

			auto [node, error] = yaml_load(*text);

			if (!error.empty() || !node.IsMap())
			{
				if (problems)
				{
					problems->push_back(*name + " is not a YAML map (" + error + "): its settings are not used");
				}

				continue;
			}

			// (The core is built without exceptions: a node that is not there is asked IsDefined() before anything else, through a const view.)
			const YAML::Node& view = node;

			if (const YAML::Node core_view = view["Core"]; core_view.IsDefined() && core_view.IsMap() && core_view["Libraries Control"].IsDefined())
			{
				YAML::Node core = node["Core"];
				core.remove("Libraries Control");

				if (core.size() == 0)
				{
					node.remove("Core");
				}
			}

			put_over(merged, node);
		}

		// PS5SX3 TB13: the person's changes saved in the game over the recommended settings (a sub-section's settings one by one), the options
		// chosen on the shelf over them; the changes go at the end again, as their block (shelf_merge.h).
		const YAML::Node changes = load_map(in.changes);

		if (changes.IsDefined())
		{
			deep_over(merged, changes);
		}

		if (!in.options.empty())
		{
			auto [node, error] = yaml_load(in.options);

			if (error.empty() && node.IsMap())
			{
				put_over(merged, node);
			}
		}

		if (!merged.IsDefined() || !merged.IsMap() || merged.size() == 0)
		{
			return {};
		}

		const std::string text = with_header(std::string(custom_config_marker) + "\n" + emit(merged) + "\n", in.comments);
		return changes.IsDefined() && changes.size() ? text + changes_block(changes) : text;
	}

	bool is_launcher_config(std::string_view start)
	{
		return start.starts_with(custom_config_marker);
	}

	std::string config_changes(const std::string& started, const std::string& now)
	{
		const YAML::Node before = load_map(started);
		const YAML::Node after = load_map(now);

		if (!after.IsDefined())
		{
			return {};
		}

		YAML::Node out;
		collect_changes(before, after, out, {});
		return out.IsDefined() && out.IsMap() && out.size() ? emit(out) + "\n" : std::string();
	}

	std::string changes_of_config(std::string_view text)
	{
		std::string yaml;
		bool in_block = false;

		for (size_t pos = 0; pos < text.size();)
		{
			const size_t end = std::min(text.find('\n', pos), text.size());
			std::string_view line = text.substr(pos, end - pos);
			pos = end + 1;

			if (!line.empty() && line.back() == '\r')
			{
				line.remove_suffix(1);
			}

			if (!in_block)
			{
				in_block = line.starts_with(changes_marker);
				continue;
			}

			if (line == "#|")
			{
				yaml += "\n";
			}
			else if (line.starts_with(changes_line_prefix))
			{
				yaml += std::string(line.substr(std::string_view(changes_line_prefix).size())) + "\n";
			}
			else
			{
				break; // the block ends at the first other line
			}
		}

		const YAML::Node node = load_map(yaml);
		return node.IsDefined() && node.size() ? yaml : std::string();
	}

	std::string put_changes_over(const std::string& older, const std::string& newer)
	{
		YAML::Node merged = load_map(older);
		const YAML::Node top = load_map(newer);

		if (top.IsDefined())
		{
			deep_over(merged, top);
		}

		return merged.IsDefined() && merged.IsMap() && merged.size() ? emit(merged) + "\n" : std::string();
	}

	std::string saved_in_game_config(const std::string& file, const std::string& changes)
	{
		const YAML::Node top = load_map(changes);
		std::string header = std::string(custom_config_marker) + "\n";
		YAML::Node merged(YAML::NodeType::Undefined);

		if (is_launcher_config(file))
		{
			// The file's header (its comment lines up to the first setting; never its changes block, which is at its end), and its settings.
			header.clear();

			for (size_t pos = 0; pos < file.size();)
			{
				const size_t end = std::min(file.find('\n', pos), file.size());
				const std::string_view line(file.data() + pos, end - pos);
				pos = end + 1;

				if (!line.starts_with("#") || line.starts_with(changes_marker))
				{
					break;
				}

				header += std::string(line) + "\n";
			}

			merged = load_map(file);
		}

		if (top.IsDefined())
		{
			deep_over(merged, top);
		}

		if (!merged.IsDefined() || !merged.IsMap() || merged.size() == 0)
		{
			return {};
		}

		return header + emit(merged) + "\n" + (top.IsDefined() && top.size() ? changes_block(top) : std::string());
	}

	config_decision decide_config_write(bool file_exists, bool ours, bool wanted_empty)
	{
		config_decision d;

		if (file_exists && !ours)
		{
			// The game's own: left as it is (PS5SX3 TB9: the options go over it when the game boots, shelf_merge.h).
			d.own_file = true;
			return d;
		}

		if (wanted_empty)
		{
			d.action = file_exists ? config_action::remove : config_action::none;
			return d;
		}

		d.action = config_action::write;
		return d;
	}
}

namespace shelf
{
	namespace
	{
		std::string_view trimmed(std::string_view s)
		{
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
			{
				s.remove_prefix(1);
			}

			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
			{
				s.remove_suffix(1);
			}

			return s;
		}

		// The line without its comment when that comment is "# required" (a '#' after a space or a tab starts a YAML comment), or nothing.
		bool strip_required(std::string_view line, std::string_view& setting)
		{
			for (size_t pos = line.find('#'); pos != std::string_view::npos; pos = line.find('#', pos + 1))
			{
				if (pos == 0 || (line[pos - 1] != ' ' && line[pos - 1] != '\t'))
				{
					continue;
				}

				// The first comment of the line is the comment: what follows it is not looked at again.
				if (trimmed(line.substr(pos + 1)) != "required")
				{
					return false;
				}

				setting = trimmed(line.substr(0, pos));
				return true;
			}

			return false;
		}
	}

	std::string with_database_required(std::string shipped, const std::string& database)
	{
		constexpr const char* key = "Accurate RSX reservation access";

		// What a file says about the setting, or nothing.
		const auto said = [&](const std::string& text) -> std::string
		{
			const YAML::Node root = load_map(text);

			if (!root.IsDefined())
			{
				return {};
			}

			const YAML::Node core = root["Core"];

			if (!core.IsDefined() || !core.IsMap())
			{
				return {};
			}

			const YAML::Node value = core[key];
			return value.IsDefined() && value.IsScalar() ? value.Scalar() : std::string{};
		};

		if (said(database) == "true" && said(shipped).empty())
		{
			shipped += "\nCore:\n  " + std::string(key) + ": true  # required\n";
		}

		return shipped;
	}

	required_settings required_from_shipped(const std::string& shipped, const std::map<std::string, std::string>& chosen)
	{
		std::vector<std::string> sections;
		std::map<std::string, std::string> lines;
		std::string section;

		for (size_t pos = 0; pos < shipped.size();)
		{
			const size_t end = std::min(shipped.find('\n', pos), shipped.size());
			const std::string_view line(shipped.data() + pos, end - pos);
			pos = end + 1;
			const std::string_view text = trimmed(line);

			if (text.empty() || text.front() == '#')
			{
				continue;
			}

			if (line.front() != ' ' && line.front() != '\t')
			{
				// "Video:" (a comment after it is allowed); anything else at the start of a line ends the section.
				const size_t colon = text.find(':');
				std::string_view rest = colon == std::string_view::npos ? std::string_view{} : trimmed(text.substr(colon + 1));
				section = colon != std::string_view::npos && (rest.empty() || rest.front() == '#') ? std::string(trimmed(text.substr(0, colon))) : std::string();
				continue;
			}

			std::string_view setting;

			if (section.empty() || !strip_required(line, setting))
			{
				continue;
			}

			const size_t colon = setting.find(':');

			if (colon == std::string_view::npos)
			{
				continue;
			}

			const std::string key(trimmed(setting.substr(0, colon)));
			const std::string_view value = trimmed(setting.substr(colon + 1));

			if (key.empty() || value.empty() || (section == "Core" && key == "Libraries Control") || chosen.count(section + "/" + key))
			{
				continue;
			}

			if (!lines.count(section))
			{
				sections.push_back(section);
			}

			lines[section] += "  " + key + ": " + std::string(value) + "\n";
		}

		required_settings out;

		for (const std::string& s : sections)
		{
			out.settings += s + ":\n" + lines[s];
		}

		if (out.settings.empty())
		{
			return out;
		}

		// What RPCS3 will read of it: a map of sections, each a map of single values; otherwise none of it (a line the reader does not take as
		// written would put something else over the person's file).
		auto [node, error] = yaml_load(out.settings);
		const YAML::Node& root = node;

		if (!error.empty() || !root.IsMap())
		{
			return {};
		}

		for (const std::string& s : sections)
		{
			const YAML::Node sec = root[s];

			if (!sec.IsDefined() || !sec.IsMap())
			{
				return {};
			}

			for (const auto& item : sec)
			{
				if (!item.second.IsScalar())
				{
					return {};
				}

				out.words.push_back(item.first.Scalar() + " " + item.second.Scalar());
				out.values[s + "/" + item.first.Scalar()] = item.second.Scalar();
			}
		}

		return out;
	}
}
