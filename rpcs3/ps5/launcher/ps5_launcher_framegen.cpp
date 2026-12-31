// RPCS3-PS5 (PS5SX3 TB8): frame generation's "Auto" (see ps5_launcher_framegen.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_launcher_framegen.h"

#include <cmath>
#include <utility>

namespace ps5::launcher
{
	namespace
	{
		bool title_id_char(char c)
		{
			return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
		}

		// A person's On (`whose`: for the log). Below 100 Hz the game shows its own frame rate first (auto_judge::for_on).
		framegen_decision chosen_on(std::string whose, double refresh_hz)
		{
			const long hz = refresh_hz > 0.0 ? std::lround(refresh_hz) : 60;
			framegen_decision d;
			d.chosen = true;
			d.reason = std::move(whose);

			if (hz < 100)
			{
				d.on = false;
				d.auto_may_change = true;
				d.reason += "; at the display's " + std::to_string(hz) + " Hz a game that runs at 50 or more by itself keeps its real frames: off until it "
					"has run under 50 for 20 s";
			}

			return d;
		}
	}

	framegen_decision decide_frame_generation(std::string_view setting, bool from_yml, double refresh_hz, std::string_view title_id,
		const std::set<std::string>& auto_off, bool have_list)
	{
		framegen_decision d;

		if (setting == "on")
		{
			return chosen_on(from_yml ? "ps5.yml's Frame Generation: on" : "Settings > Display: On", refresh_hz);
		}

		if (setting == "off")
		{
			d.on = false;
			d.reason = from_yml ? "ps5.yml's Frame Generation: off" : "Settings > Display: Off";
			return d;
		}

		const long hz = refresh_hz > 0.0 ? std::lround(refresh_hz) : 60;
		const std::string rate = std::to_string(hz) + " Hz" + (refresh_hz > 0.0 ? "" : " (the display's rate is not known)");

		if (hz >= 100)
		{
			d.reason = "Auto: the display runs at " + rate + ", where the game keeps its own frame rate with it";
			return d;
		}

		// TB18: from here Auto starts the game without it and decides from the game's own frame rate in the run (auto_judge)
		const std::string measured = ": off until the game shows its own frame rate (on once it runs at 30 fps or less by itself, never once it runs at ~60)";

		if (!have_list)
		{
			d.on = false;
			d.reason = "Auto: the display runs at " + rate + " and there is no list of the games that run at full speed without it (ps5.yml's Frame Generation Auto Off)" + measured;
			d.auto_may_change = true;
			return d;
		}

		if (!title_id.empty() && auto_off.contains(std::string(title_id)))
		{
			d.on = false;
			// PS5SX3 TB19.2: the list is no longer only games that run at full speed without it (Blur: flashing reports), so the reason names the list.
			d.reason = "Auto: " + std::string(title_id) + " is one of the games it stays off for at the display's " + rate +
				", from the testers' logs (ps5.yml's Frame Generation Auto Off)";
			return d;
		}

		d.on = false;
		d.reason = "Auto: the display runs at " + rate + " and " + (title_id.empty() ? std::string("the game") : std::string(title_id)) +
			" is not one of the games that run at full speed without it" + measured;
		d.auto_may_change = true; // TB13.2: a frame-rate patch ends Auto's part; TB18: the run turns it on (auto_judge)
		return d;
	}

	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list)
	{
		if (game_choice == "on")
		{
			return chosen_on("the game's own choice in Game Settings: On", refresh_hz);
		}

		if (game_choice == "off")
		{
			framegen_decision d;
			d.on = false;
			d.reason = "the game's own choice in Game Settings: Off";
			return d;
		}

		return decide_frame_generation(setting, from_yml, refresh_hz, title_id, auto_off, have_list);
	}

	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list, const std::set<std::string>& off_required)
	{
		if (title_id.empty() || !off_required.contains(std::string(title_id)))
		{
			return decide_game_frame_generation(game_choice, setting, from_yml, refresh_hz, title_id, auto_off, have_list);
		}

		framegen_decision d;
		d.on = false;
		d.reason = std::string(title_id) + "'s frames stop at a load with it, from the testers' logs (ps5.yml's Frame Generation Off Required)";

		if (game_choice == "on")
		{
			d.reason += "; the game's own On in Game Settings is not used";
		}
		else if (game_choice != "off" && setting == "on")
		{
			d.reason += from_yml ? "; ps5.yml's Frame Generation: on is not used" : "; Settings > Display's On is not used";
		}

		return d;
	}

	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list, const std::set<std::string>& off_required,
		const std::set<std::string>& off_below_100hz)
	{
		// (the display's rate as decide_frame_generation reads it: not known is taken as 60 Hz)
		const long hz = refresh_hz > 0.0 ? std::lround(refresh_hz) : 60;

		if (title_id.empty() || hz >= 100 || off_required.contains(std::string(title_id)) || !off_below_100hz.contains(std::string(title_id)))
		{
			return decide_game_frame_generation(game_choice, setting, from_yml, refresh_hz, title_id, auto_off, have_list, off_required);
		}

		framegen_decision d;
		d.on = false;
		d.reason = std::string(title_id) + " runs at half speed with it at " + std::to_string(hz) +
			" Hz (its time counts in frames), from the testers' logs (ps5.yml's Frame Generation Off Required Below 100 Hz)";

		if (game_choice == "on")
		{
			d.reason += "; the game's own On in Game Settings is not used";
		}
		else if (game_choice != "off" && setting == "on")
		{
			d.reason += from_yml ? "; ps5.yml's Frame Generation: on is not used" : "; Settings > Display's On is not used";
		}

		return d;
	}

	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list, const std::set<std::string>& off_required,
		const std::set<std::string>& off_below_100hz, const std::set<std::string>& auto_on)
	{
		framegen_decision d = decide_game_frame_generation(game_choice, setting, from_yml, refresh_hz, title_id, auto_off, have_list, off_required,
			off_below_100hz);
		const std::string id(title_id);

		if (d.chosen && d.auto_may_change && auto_on.contains(id))
		{
			// a person's On for a listed game: on for the whole run, never checked (God of War: Ascension, as with Auto; two games for On alone:
			// ps5-defaults.yml says why)
			d.on = true;
			d.auto_may_change = false;
			d.reason = d.reason.substr(0, d.reason.find(';')) + "; " + id + " keeps it at any display (ps5.yml's Frame Generation Auto On)";
			return d;
		}

		const long hz = refresh_hz > 0.0 ? std::lround(refresh_hz) : 60;
		const bool auto_word = setting != "on" && setting != "off"; // (any other word is Auto)
		const bool game_row = game_choice == "on" || game_choice == "off";

		if (id.empty() || !auto_on.contains(id) || game_row || !auto_word || off_required.contains(id) ||
			(hz < 100 && (off_below_100hz.contains(id) || auto_off.contains(id))))
		{
			return d;
		}

		framegen_decision on;
		on.on = true;
		on.auto_may_change = false;
		on.reason = "Auto: " + id + " is one of the games it stays on for at any display, frame-rate patch or not (ps5.yml's Frame Generation Auto On)";
		return on;
	}

	framegen_method_decision decide_frame_generation_method(std::string_view game_choice, std::string_view setting, std::string_view yml)
	{
		if (game_choice == "fsr3" || game_choice == "mihawkgen" || game_choice == "lossless") // (the words of earlier builds' rows)
		{
			return {std::string(game_choice), "the game's own choice in Game Settings"};
		}

		if (!setting.empty())
		{
			return {std::string(setting), "Settings > Display"};
		}

		if (!yml.empty())
		{
			return {std::string(yml), "ps5.yml's Frame Generation Method"};
		}

		return {"fsr3", "the default"};
	}

	std::set<std::string> parse_title_list(std::string_view text, size_t* ignored)
	{
		std::set<std::string> out;
		size_t bad = 0;
		size_t i = 0;

		while (i < text.size())
		{
			while (i < text.size() && (text[i] == ' ' || text[i] == ',' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r'))
			{
				i++;
			}

			const size_t start = i;

			while (i < text.size() && text[i] != ' ' && text[i] != ',' && text[i] != '\t' && text[i] != '\n' && text[i] != '\r')
			{
				i++;
			}

			if (i == start)
			{
				continue;
			}

			const std::string_view word = text.substr(start, i - start);
			bool ok = word.size() == 9;

			for (const char c : word)
			{
				ok = ok && title_id_char(c);
			}

			if (ok)
			{
				out.emplace(word);
			}
			else
			{
				bad++;
			}
		}

		if (ignored)
		{
			*ignored = bad;
		}

		return out;
	}
}
