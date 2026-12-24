// PS5SX3 TB15: the ps5.yml of test builds 1 to 3, put aside (see ps5_yml_retire.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_yml_retire.h"

#include "util/yaml.hpp"

#include <atomic>
#include <cstdio>

namespace ps5::yml
{
	namespace
	{
		std::atomic<bool> s_retired_notice{false};

		// The first `count` lines of `text` (without their line ends; a UTF-8 byte order mark before the first is left out).
		std::vector<std::string> first_lines(const std::string& text, size_t count)
		{
			std::vector<std::string> lines;
			size_t pos = text.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0;

			while (lines.size() < count && pos < text.size())
			{
				size_t end = text.find('\n', pos);
				end = end == std::string::npos ? text.size() : end;
				std::string line = text.substr(pos, end - pos);

				if (!line.empty() && line.back() == '\r')
				{
					line.pop_back();
				}

				lines.push_back(std::move(line));
				pos = end + 1;
			}

			return lines;
		}

		// "test build N" when `line` is the first line one of those builds wrote, else empty:
		//   "# RPCS3-PS5 test build 1 (2026-10-11), frame generation on: the settings every game starts with. ..."
		//   "# RPCS3-PS5 test build 1 (2026-10-11): the settings every game starts with. ..."
		//   "# RPS5S3 Test Build 3 configuration, frame generation ON with color/depth buffer reads. ..."
		std::string header_build(const std::string& line)
		{
			struct form
			{
				const char* prefix;
				const char* after; // what follows the build's digit
			};

			for (const form& f : {form{"# RPCS3-PS5 test build ", " ("}, form{"# RPS5S3 Test Build ", " configuration"}})
			{
				const std::string prefix = f.prefix;

				if (line.size() > prefix.size() && line.compare(0, prefix.size(), prefix) == 0)
				{
					const char digit = line[prefix.size()];

					if (digit >= '1' && digit <= '3' && line.compare(prefix.size() + 1, std::string(f.after).size(), f.after) == 0)
					{
						return std::string("test build ") + digit;
					}
				}
			}

			return {};
		}

		constexpr const char* k_second_line = "# changes the main video settings per game. Leave this file as it is unless we ask you to change something.";

		// The "PS5" keys a player plausibly set in that file themselves (the builds wrote none of them but Write Buffer KB, which a player may
		// have changed and whose value then is the build's default anyway).
		constexpr const char* k_ps5_keys[] = {"Game Folders", "Helper File Writes", "Game Data Folder", "Write Buffer KB"};

		bool file_exists(const std::string& path)
		{
			if (std::FILE* f = std::fopen(path.c_str(), "rb"))
			{
				std::fclose(f);
				return true;
			}

			return false;
		}

		bool read_all(const std::string& path, std::string& out)
		{
			std::FILE* f = std::fopen(path.c_str(), "rb");

			if (!f)
			{
				return false;
			}

			char buf[16384];
			size_t n;

			while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
			{
				out.append(buf, n);
			}

			const bool ok = !std::ferror(f);
			std::fclose(f);
			return ok;
		}

		bool write_all(const std::string& path, const std::string& text)
		{
			std::FILE* f = std::fopen(path.c_str(), "wb");

			if (!f)
			{
				return false;
			}

			bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
			ok = std::fclose(f) == 0 && ok;
			return ok;
		}
	}

	retire_plan decide_retire(const std::string& text)
	{
		retire_plan plan;
		const std::vector<std::string> lines = first_lines(text, 3);

		if (lines.empty())
		{
			return plan;
		}

		const std::string build = header_build(lines[0]);
		bool second = false;

		for (size_t i = 1; i < lines.size(); i++)
		{
			second = second || lines[i] == k_second_line;
		}

		if (build.empty() || !second)
		{
			return plan;
		}

		// (The core is built without exceptions: yaml_load catches, and nodes are looked at through const views.)
		auto [root, error] = yaml_load(text);
		const YAML::Node& view = root;

		if (!error.empty() || !root.IsMap() || !view["PS5"].IsDefined() || !view["PS5"].IsMap())
		{
			return plan; // not what those builds wrote (and not a file RPCS3 could apply): left alone
		}

		plan.retire = true;
		plan.build = build;

		YAML::Node out(YAML::NodeType::Map);
		YAML::Node ps5(YAML::NodeType::Map);
		const YAML::Node old_ps5 = view["PS5"];

		for (const char* key : k_ps5_keys)
		{
			if (const YAML::Node value = old_ps5[key]; value.IsDefined() && !value.IsNull())
			{
				ps5[key] = YAML::Clone(value);
				plan.carried.push_back(std::string("PS5: ") + key);
			}
		}

		if (ps5.size() != 0)
		{
			out["PS5"] = ps5;
		}

		if (const YAML::Node net = view["Net"]; net.IsDefined() && net.IsMap() && net.size() != 0)
		{
			out["Net"] = YAML::Clone(net);

			for (const auto& item : net)
			{
				plan.carried.push_back("Net: " + (item.first.IsScalar() ? item.first.Scalar() : std::string("?")));
			}
		}

		if (!plan.carried.empty())
		{
			YAML::Emitter emitter;
			emitter << out;
			plan.new_text = "# PS5SX3: the settings carried over from the ps5.yml of an early test build (now ps5.yml.old, which forced that build's\n"
				"# settings on every game). Your own settings go here; the title ships its defaults itself.\n" +
				std::string(emitter.c_str()) + "\n";
		}

		return plan;
	}

	retire_result retire_file(const std::string& path)
	{
		retire_result result;
		std::string text;

		if (!read_all(path, text))
		{
			return result; // no ps5.yml (or none that can be read): nothing to do
		}

		result.plan = decide_retire(text);

		if (!result.plan.retire)
		{
			return result;
		}

		// ps5.yml.old, or the first of ps5.yml.old.2 ... ps5.yml.old.9 that is free (an older one is never written over).
		std::string old_path = path + ".old";

		for (int i = 2; file_exists(old_path); i++)
		{
			if (i > 9)
			{
				result.error = "ps5.yml.old to ps5.yml.old.9 are all taken";
				return result;
			}

			old_path = path + ".old." + std::to_string(i);
		}

		if (std::rename(path.c_str(), old_path.c_str()) != 0)
		{
			result.error = "the rename to " + old_path + " failed";
			return result;
		}

		result.retired = true;
		result.old_path = old_path;

		if (!result.plan.new_text.empty())
		{
			const std::string tmp = path + ".tmp";

			if (!write_all(tmp, result.plan.new_text) || std::rename(tmp.c_str(), path.c_str()) != 0)
			{
				std::remove(tmp.c_str());
				result.error = "the new ps5.yml with the carried keys could not be written (they are still in " + old_path + ")";
			}
		}

		return result;
	}

	void note_retired()
	{
		s_retired_notice = true;
	}

	bool take_retired_notice()
	{
		return s_retired_notice.exchange(false);
	}
}
