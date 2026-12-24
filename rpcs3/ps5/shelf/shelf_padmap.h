// RPCS3-PS5 launcher ("the shelf"), PS5SX3 TB21 (AI-assisted; the owner: "can we also add button mapping in the xmb? that works for all games
// or per game?"): Settings > Button Mapping (every game) and a game's Triangle > Button Mapping (that game, over every game's).
//
// What a map is: for each PS3 button, the DualSense button that presses it, only where it is not the one it is by default
// (ps5/input/ps5_pad_handler.cpp init_config: each button itself, Start = Options, Select = Touch Pad), and the sticks normal or swapped.
// Stored in launcher.txt ("setting pad_map ..." for every game, "game <key> opt.pad_map ..." for one) as "Cross=Circle;Circle=Cross;Sticks=Swapped".
//
// How a game gets it: RPCS3 reads one input configuration at boot (Emu/Io/pad_config.cpp cfg_input::load): the game's own
// config/input_configs/<title ID>/Default.yml if there is one, else config/input_configs/global/Default.yml, else the PS5 built-in default
// (players 1-4 the DualSense pads). Before a game starts the launcher writes the every-games map as the global file and, for a game with a map
// of its own, every games' map with the game's over it as the game's file (RPCS3 reads that one instead of the global one, not over it). A file
// the launcher wrote starts with k_marker; one without it (made on a PC, or by hand) is the person's own and is never written over or removed.
//
// Never mapped: the PS button (L1 + R1 + Touch Pad, the in-game menu's way in), the motion sensors, and the buttons the handler never reads
// (Share, PS, Mic, the Edge's). The shelf itself reads the pad as it is, so no map changes how the XMB is driven; the in-game menu and RPCS3's
// dialogs get the mapped buttons, as the game does. Plain C++ (tools/ps5/tests/test-padmap-ps5.sh).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace shelf::padmap
{
	inline constexpr const char* k_setting = "pad_map";  // the setting id (every game) and the game option id (one game)
	inline constexpr const char* k_sticks = "Sticks";     // the map's key for the sticks ("Swapped"; absent: normal)
	inline constexpr std::string_view k_marker = "# Written by the PS5SX3 launcher (Button Mapping)";

	// The PS3 buttons a map may change: RPCS3's cfg_pad keys, in the page's order, and their default DualSense button.
	struct ps3_button
	{
		const char* key;
		const char* standard;
	};

	inline const std::vector<ps3_button>& ps3_buttons()
	{
		static const std::vector<ps3_button> list = {
			{"Cross", "Cross"}, {"Circle", "Circle"}, {"Square", "Square"}, {"Triangle", "Triangle"},
			{"L1", "L1"}, {"R1", "R1"}, {"L2", "L2"}, {"R2", "R2"}, {"L3", "L3"}, {"R3", "R3"},
			{"Start", "Options"}, {"Select", "Touch Pad"},
			{"Up", "Up"}, {"Down", "Down"}, {"Left", "Left"}, {"Right", "Right"},
		};
		return list;
	}

	// The DualSense buttons one may take (ps5_pad_handler's names, as RPCS3's desktop DualSense handler writes them), in the page's order.
	inline const std::vector<const char*>& physical_buttons()
	{
		static const std::vector<const char*> list = {
			"Cross", "Circle", "Square", "Triangle", "L1", "R1", "L2", "R2", "L3", "R3", "Options", "Touch Pad", "Up", "Down", "Left", "Right",
		};
		return list;
	}

	using map = std::map<std::string, std::string>; // PS3 button (or "Sticks") -> the DualSense button (or "Swapped")

	inline const ps3_button* find_ps3(std::string_view key)
	{
		for (const ps3_button& b : ps3_buttons())
		{
			if (key == b.key)
			{
				return &b;
			}
		}

		return nullptr;
	}

	inline bool is_physical(std::string_view name)
	{
		return std::any_of(physical_buttons().begin(), physical_buttons().end(), [&](const char* p) { return name == p; });
	}

	// The DualSense button that presses `key` under `m` (its default when the map leaves it).
	inline std::string physical_of(const map& m, std::string_view key)
	{
		if (const auto it = m.find(std::string(key)); it != m.end())
		{
			return it->second;
		}

		const ps3_button* b = find_ps3(key);
		return b ? b->standard : "";
	}

	inline bool sticks_swapped(const map& m)
	{
		const auto it = m.find(k_sticks);
		return it != m.end() && it->second == "Swapped";
	}

	// PS5SX3 TB23 (AI-assisted; the #bugs forum, 2026-11-15: "after remapping R2 to R1 and R1 to R2 the USB guitar does not follow"): the map
	// for the USB pads (ps5/input/ps5_usb_pad_handler.h: PS3 guitars, drums and pads, which the input configuration does not reach): each PS3
	// button the map changes, with the USB pad's button that presses it. The USB pads name the buttons as the DualSense does, but for
	// "Start" and "Select" (the DualSense's "Options" and "Touch Pad"). The sticks stay as they are (a guitar's tilt and whammy are its axes).
	inline std::vector<std::pair<std::string, std::string>> usb_pairs(const map& m)
	{
		std::vector<std::pair<std::string, std::string>> out;

		for (const ps3_button& b : ps3_buttons())
		{
			std::string button = physical_of(m, b.key);

			if (button == b.standard)
			{
				continue;
			}

			button = button == "Options" ? "Start" : button == "Touch Pad" ? "Select" : button;
			out.emplace_back(b.key, button);
		}

		return out;
	}

	// `key` pressed by `physical` ("Swapped" or "Normal" for the sticks). Every game's map holds the changes alone (`explicit_default`
	// false: a default leaves it); a game's keeps a default it was given, so that it can put a button back over every game's change.
	inline void set(map& m, std::string_view key, std::string_view physical, bool explicit_default = false)
	{
		if (key == k_sticks)
		{
			if (physical == "Swapped" || (explicit_default && physical == "Normal"))
				m[k_sticks] = std::string(physical);
			else
				m.erase(k_sticks);
			return;
		}

		const ps3_button* b = find_ps3(key);

		if (!b || !is_physical(physical))
		{
			return;
		}

		if (physical == b->standard && !explicit_default)
			m.erase(std::string(key));
		else
			m[std::string(key)] = std::string(physical);
	}

	// Whether the map presses any button with another one, or swaps the sticks (a map of defaults alone needs no file).
	inline bool changes(const map& m)
	{
		if (sticks_swapped(m))
		{
			return true;
		}

		return std::any_of(ps3_buttons().begin(), ps3_buttons().end(), [&](const ps3_button& b) { return physical_of(m, b.key) != b.standard; });
	}

	// "Cross=Circle;Circle=Cross;Sticks=Swapped" (the PS3 buttons in the page's order, the sticks last); "" for no change.
	inline std::string to_text(const map& m)
	{
		std::string out;

		for (const ps3_button& b : ps3_buttons())
		{
			if (const auto it = m.find(b.key); it != m.end())
			{
				out += (out.empty() ? "" : ";") + std::string(b.key) + "=" + it->second;
			}
		}

		if (const auto it = m.find(k_sticks); it != m.end())
		{
			out += (out.empty() ? "" : ";") + std::string(k_sticks) + "=" + it->second;
		}

		return out;
	}

	// The stored text read back; what it does not know (a key, a button) is left out, and a default too unless `explicit_default` (a game's).
	inline map from_text(std::string_view text, bool explicit_default = false)
	{
		map m;

		while (!text.empty())
		{
			const size_t end = std::min(text.find(';'), text.size());
			const std::string_view part = text.substr(0, end);
			text.remove_prefix(std::min(end + 1, text.size()));
			const size_t eq = part.find('=');

			if (eq != std::string_view::npos)
			{
				set(m, part.substr(0, eq), part.substr(eq + 1), explicit_default);
			}
		}

		return m;
	}

	// A game's map over every game's: the game's buttons win one by one, and its sticks setting when it has one.
	inline map over(const map& every_game, const map& game)
	{
		map out = every_game;

		for (const auto& [key, value] : game)
		{
			out[key] = value;
		}

		return out;
	}

	// The input configuration RPCS3 reads (cfg_input's layout): the marker, then players 1 to 4 on the DualSense pads (as the built-in default
	// has them: a player without a Handler line would have none) with the changed buttons. RPCS3 fills every key left out with the handler's
	// default. Players 5 to 7 are left out: USB pads take them (ps5_usb_pad_handler.cpp).
	inline std::string input_config_text(const map& m, std::string_view what)
	{
		std::string config;

		for (const ps3_button& b : ps3_buttons())
		{
			if (const auto it = m.find(b.key); it != m.end() && it->second != b.standard)
			{
				config += "    " + std::string(b.key) + ": \"" + it->second + "\"\n";
			}
		}

		if (sticks_swapped(m))
		{
			config += "    Left Stick Left: \"RS X-\"\n    Left Stick Down: \"RS Y-\"\n    Left Stick Right: \"RS X+\"\n    Left Stick Up: \"RS Y+\"\n"
				"    Right Stick Left: \"LS X-\"\n    Right Stick Down: \"LS Y-\"\n    Right Stick Right: \"LS X+\"\n    Right Stick Up: \"LS Y+\"\n";
		}

		std::string out = std::string(k_marker) + ": " + std::string(what) + ". Settings > Button Mapping, or a game's\n"
			"# Triangle > Button Mapping, makes it again before the game starts; remove this line to keep your own changes.\n";

		for (int i = 1; i <= 4; i++)
		{
			out += "Player " + std::to_string(i) + " Input:\n  Handler: DualSense\n  Device: \"DualSense Pad #" + std::to_string(i) + "\"\n";

			if (!config.empty())
			{
				out += "  Config:\n" + config;
			}
		}

		return out;
	}

	// A title ID RPCS3 can name a game's own input configuration by (four letters, five digits: "BLUS30443"); a game without one has none.
	inline bool title_id_ok(std::string_view id)
	{
		if (id.size() != 9)
		{
			return false;
		}

		for (size_t i = 0; i < 9; i++)
		{
			if (i < 4 ? !(id[i] >= 'A' && id[i] <= 'Z') : !(id[i] >= '0' && id[i] <= '9'))
			{
				return false;
			}
		}

		return true;
	}

	// Whether a file there now is the launcher's (starts with the marker): only then is it written over or removed.
	inline bool launchers(std::string_view text)
	{
		return text.substr(0, k_marker.size()) == k_marker;
	}

	// What to do with one of the two files before a game starts.
	enum class file_step
	{
		keep,    // nothing to do (no map and no file of the launcher's; or the same text there)
		write,   // write `text` (no file, or the launcher's with another text)
		remove,  // the launcher's file, and no map any more
		theirs,  // a file of the person's own: left as it is (the map is not applied through this file)
	};

	inline file_step decide(bool exists, std::string_view now, bool wanted, std::string_view text)
	{
		if (exists && !launchers(now))
		{
			return file_step::theirs;
		}

		if (!wanted)
		{
			return exists ? file_step::remove : file_step::keep;
		}

		return exists && now == text ? file_step::keep : file_step::write;
	}
}
