// RPCS3-PS5 launcher ("the shelf"): a game's patches as the Patches page shows them (PS5SX3 TB8, AI-assisted; the owner, 2026-10-18: set a
// game's patches before starting it). The program reads them (ps5/launcher/ps5_launcher_patches.cpp, with ps5/platform/ps5_patch_switches.h:
// RPCS3's patch files and the title's database, matched by the game's serial and its version as installed) and writes a change to
// config/patch_config.yml at once; it applies at the game's next start.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>

namespace shelf
{
	struct patch_row
	{
		std::string name;       // the patch's name in its file ("Unlock FPS")
		std::string author;
		std::string notes;      // the first line of its notes
		std::string group;      // its patch group: only one of a group runs
		bool on = false;        // as the game will boot
		bool recommended = false; // one of the title's recommended patches for the game (on unless turned off here)
		bool required = false;  // PS5SX3 TB9: the game needs it to run (on even with its Recommended settings off, unless turned off here)
	};

	struct patch_page
	{
		std::vector<patch_row> rows;
		std::string version;    // the app version they are for, as installed ("01.08" with an update)
		std::string error;      // what could not be read (patch_config.yml that is not YAML), or empty
	};
}
