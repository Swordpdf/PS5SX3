// RPCS3-PS5 (PS5SX3 TB9, AI-assisted; the owner: "the shelf's choices win"): the options a person chose on the shelf for a game that has a
// configuration file of its own (<game path>.yml, or a config/custom_configs/config_<ID>.yml the launcher did not write, such as the one
// RPCS3's in-game "Save custom configuration?" writes with every setting in it). RPCS3 reads that file instead of the one the launcher writes,
// and the launcher never writes over it, so until TB8 the sheet's options did nothing for such a game. Now the launcher hands them over before
// it starts the game (shelf::options_over_own_config: only what the person chose, nothing of the recommended settings), and RPCS3's
// configuration gets them over the file, in memory, at each boot of the game: ps5_emu_fixups.cpp's game stage, which Emu/System.cpp runs right
// after it applied the file (the disc's boot, a restart, and the "continuous config" boot of the executable a disc's EBOOT.BIN starts), before
// the build's own limits. The file itself is not changed. A boot the launcher did not start (boot.txt's lines) gets nothing.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace ps5::gameoptions
{
	struct over_own_config
	{
		std::string title_id;               // the game's, for the logs
		std::string settings;               // a configuration's text ("Video:\n  Write Color Buffers: false\n"), or empty
		std::vector<std::string> libraries; // "libvdec.sprx:lle": each replaces what the boot's "Core: Libraries Control" says about its library
		std::string words;                  // what they are, for the logs: "Write Color Buffers false, libvdec.sprx:lle"

		// PS5SX3 TB11: the settings the game needs to run (shelf_merge.h, required_from_shipped: "# required" in the title's file for it), for
		// every launch of the game, a file of its own or not. They go over the boot's configuration before `settings`, so that an option the
		// person chose on the sheet still wins (the launcher leaves such a setting out of them anyway).
		std::string required;               // a configuration's text ("Video:\n  Driver Recovery Timeout: 30000000\n"), or empty
		std::string required_words;         // for the logs: "Driver Recovery Timeout 30000000"
	};

	// What the boots from now on put over the game's configuration (the launcher sets it before each game it starts, and clears it when the
	// game is over). Nothing in it (no required settings, no settings, no libraries) is the same as clear().
	void set_wanted(const over_own_config& wanted);
	void clear();

	// The boot's "Core: Libraries Control" (`list`) with the person's entries over it: each entry ("<name>.sprx:lle" or ":hle") replaces the
	// list's entries for its library, either way; the other entries stay. (Here so that tools/ps5/tests/defaults tests what the boot does.)
	inline std::set<std::string> libraries_over(std::set<std::string> list, const std::vector<std::string>& entries)
	{
		for (const std::string& entry : entries)
		{
			const std::string::size_type colon = entry.rfind(':');

			if (colon == std::string::npos)
			{
				continue;
			}

			const std::string name = entry.substr(0, colon);
			list.erase(name + ":lle");
			list.erase(name + ":hle");
			list.insert(entry);
		}

		return list;
	}
}

// PS5SX3 TB19: "Multithreaded RSX" for the game the launcher starts (ps5/launcher/ps5_launcher_switches.h): RPCS3's Video: Multithreaded RSX at
// each boot's global stage (after ps5.yml; the game's configuration file comes after it and wins), and the session log's words for what the
// game got. ps5_emu_fixups.cpp.
namespace ps5::mtrsx
{
	// `set`: the value RPCS3's configuration gets (nullopt: nothing is set, RPCS3's own configuration and the game's file decide); `on` what
	// the launcher expects the game to run with; `from` where that came from, for the logs.
	void set_wanted(std::optional<bool> set, bool on, const std::string& from);

	// After the boot: "on (Settings > Display Settings: On)", "off (the game's own configuration)", "off (RPCS3's configuration)", ...
	std::string session_text();

	// Whether a configuration's text (YAML, as RPCS3's files are) sets "Video: Multithreaded RSX", and to what.
	bool sets_multithreaded_rsx(const std::string& yaml_text, bool& value);
}
