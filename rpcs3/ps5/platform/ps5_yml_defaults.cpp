// PS5SX3 TB8: the title's shipped "PS5" settings under the person's ps5.yml (see ps5_yml_defaults.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_yml_defaults.h"

#include "util/yaml.hpp"

#include <cctype>
#include <set>
#include <sstream>

namespace ps5::yml
{
	namespace
	{
		// A title ID as the frontend keeps it (ps5_main.cpp upper-cases the keys of "Title Steps").
		std::string upper(std::string s)
		{
			for (char& c : s)
			{
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			}

			return s;
		}
	}

	std::string merge_ps5_settings(const std::string& shipped, const std::string& own, std::vector<std::string>* problems)
	{
		if (shipped.empty())
		{
			return own;
		}

		auto [base, error] = yaml_load(shipped);

		// (The core is built without exceptions: a node that is not there is asked IsDefined() before anything else, through a const view.)
		const YAML::Node& base_view = base;

		if (!error.empty() || !base.IsMap() || !base_view["PS5"].IsDefined() || !base_view["PS5"].IsMap())
		{
			if (problems)
			{
				problems->push_back("the title's ps5-defaults.yml is not a YAML map with a \"PS5\" map" + (error.empty() ? std::string() : " (" + error + ")") +
					": its settings are not used");
			}

			return own;
		}

		YAML::Node merged(YAML::NodeType::Map);

		if (!own.empty())
		{
			auto [mine, own_error] = yaml_load(own);

			if (!own_error.empty() || !mine.IsMap())
			{
				return own;
			}

			merged = mine;
		}

		const YAML::Node& merged_view = merged;

		if (merged_view["PS5"].IsDefined() && !merged_view["PS5"].IsNull() && !merged_view["PS5"].IsMap())
		{
			// The person's "PS5" is not a map: their text as it is (load_frontend_settings then uses none of it, as before).
			return own;
		}

		const YAML::Node shipped_ps5 = base_view["PS5"];
		YAML::Node ps5 = merged["PS5"];

		if (!merged_view["PS5"].IsDefined() || merged_view["PS5"].IsNull())
		{
			ps5 = YAML::Node(YAML::NodeType::Map);
		}

		// PS5SX3 TB9: "SPU Approximate Programs Shipped: false" (no, off, 0) in the person's PS5 section leaves the title's list out: theirs
		// alone, or none. The shipped list approximates half of some games' SPU programs, which the person may not want (GTA IV US crashed
		// with TB8's); until TB9 the two lists always added up.
		bool shipped_programs = true;

		if (const YAML::Node& ps5_view = ps5; ps5_view.IsMap())
		{
			if (const YAML::Node flag = ps5_view["SPU Approximate Programs Shipped"]; flag.IsDefined() && flag.IsScalar())
			{
				const std::string& v = flag.Scalar();
				shipped_programs = !(v == "false" || v == "False" || v == "no" || v == "off" || v == "0");
			}
		}

		// PS5SX3 TB15.3: the games whose shipped steps (and shipped SPU programs) win over the person's file ("Title Steps Required").
		std::set<std::string> required;

		if (const YAML::Node list = shipped_ps5["Title Steps Required"]; list.IsDefined() && list.IsScalar())
		{
			std::string word;

			for (const char c : list.Scalar() + " ")
			{
				if (c == ' ' || c == ',' || c == '\t' || c == '\n')
				{
					if (!word.empty())
					{
						required.insert(upper(word));
					}

					word.clear();
				}
				else
				{
					word += c;
				}
			}
		}

		for (const auto& item : shipped_ps5)
		{
			const std::string key = item.first.Scalar();
			const YAML::Node& ps5_view = ps5;
			const YAML::Node mine = ps5_view[key];

			if (key == "Title Steps Required")
			{
				ps5[key] = item.second; // the title's alone
				continue;
			}

			// PS5SX3 TB20 (AI-assisted): the shipped "SPU Relaxed Programs" (God of War: Ascension's and GTA IV's busiest programs) go with the
			// same switch: "SPU Approximate Programs Shipped: false" leaves both shipped float lists out (but a required game's entries).
			if ((key == "SPU Approximate Programs" || key == "SPU Relaxed Programs") && !shipped_programs)
			{
				// Only the programs of the games whose shipped settings are required ("NPEB00882:a8238f820a6a"), before the person's.
				std::string kept;

				if (item.second.IsScalar())
				{
					std::istringstream words(item.second.Scalar());

					for (std::string word; words >> word;)
					{
						if (const size_t colon = word.find(':'); colon != std::string::npos && required.count(upper(word.substr(0, colon))))
						{
							kept += (kept.empty() ? "" : " ") + word;
						}
					}
				}

				if (!kept.empty())
				{
					ps5[key] = mine.IsDefined() && mine.IsScalar() && !mine.Scalar().empty() ? kept + " " + mine.Scalar() : kept;
				}

				continue;
			}

			if (key == "Title Steps" && !required.empty() && item.second.IsMap() && mine.IsDefined() && !mine.IsNull())
			{
				// The person's steps for a required game (whatever the case of its title ID) give way to the shipped ones; a value that is not a
				// map (the frontend ignores it) becomes a map of the required games' steps.
				YAML::Node steps(YAML::NodeType::Map);

				if (mine.IsMap())
				{
					for (const auto& game : mine)
					{
						if (!game.first.IsScalar() || !required.count(upper(game.first.Scalar())))
						{
							steps[game.first] = game.second;
						}
					}
				}

				for (const auto& game : item.second)
				{
					const YAML::Node& steps_view = steps;

					if (required.count(upper(game.first.Scalar())) || (mine.IsMap() && !steps_view[game.first.Scalar()].IsDefined()))
					{
						steps[game.first.Scalar()] = game.second;
					}
				}

				ps5[key] = steps;
				continue;
			}

			if (!mine.IsDefined() || mine.IsNull())
			{
				ps5[key] = item.second;
			}
			else if (key == "Freeze" && mine.IsSequence() && item.second.IsSequence())
			{
				YAML::Node joined(YAML::NodeType::Sequence);

				for (const auto& entry : item.second)
				{
					joined.push_back(entry);
				}

				for (const auto& entry : mine)
				{
					joined.push_back(entry);
				}

				ps5[key] = joined;
			}
			else if ((key == "SPU Approximate Programs" || key == "SPU Relaxed Programs" || key == "SPU Reservation Lock Lines") && mine.IsScalar() &&
				item.second.IsScalar())
			{
				// PS5SX3 TB20 (AI-assisted): the Relaxed list and the CAS16 lock lines ("<title ID>:<word>", each for one game) add up as the
				// Approximate list does, so that a person's own entries for other games keep the shipped ones of God of War and GTA IV.
				ps5[key] = item.second.Scalar() + " " + mine.Scalar();
			}
			else if (key == "Title Steps" && mine.IsMap() && item.second.IsMap())
			{
				YAML::Node steps = ps5[key];

				for (const auto& game : item.second)
				{
					const YAML::Node& steps_view = steps;

					if (!steps_view[game.first.Scalar()].IsDefined())
					{
						steps[game.first.Scalar()] = game.second;
					}
				}
			}

			// Any other key the person sets: theirs.
		}

		merged["PS5"] = ps5;

		YAML::Emitter out;
		out << merged;
		return std::string(out.c_str()) + "\n";
	}
}
