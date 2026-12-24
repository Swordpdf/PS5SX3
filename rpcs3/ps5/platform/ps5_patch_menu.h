// RPCS3-PS5 (m81): the patches of the game that runs, for the home menu's "Game patches" page (ps5/video/ps5_cheats_page.cpp): the
// mods of RPCS3's patch files (patch.yml, the title's shipped database, <title ID>_patch.yml: 60 FPS, a resolution, no motion blur, ...)
// whose game, serial and version are the running game's, each turned on or off in config/patch_config.yml. A patch changes the game's
// executable while it loads, so a change applies at the game's next start (the home menu's Restart Game).
//
// The person's patch_config.yml entries win over the recommended patches the title turns on by itself (ps5_patch_defaults.h), so a
// recommended patch turned off here stays off ("Enabled: false" is written, which RPCS3's own patch manager never writes).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

namespace ps5::patchmenu
{
	struct row
	{
		std::string description;  // the patch's name in its file
		std::string note;         // its author, its notes, its group
		bool on = false;          // what patch_config.yml (with the recommended patches) says now
		bool on_at_boot = false;  // ... what it said when the game started (the patch engine's own copy, read at the boot)
		bool recommended = false; // one of the title's recommended patches for the game (patch_defaults.tsv): the settings the title
		                          // ships for some games (game_configs) expect it on, e.g. Killzone 2's "Write Color Buffers: false"
		bool required = false;    // PS5SX3 TB9: the game needs it to run (ps5sx3_patch_defaults.tsv): on even with its Recommended settings off
	};

	// The running game's patches (its executable's hash), in name order; empty when no game runs or none has any.
	std::vector<row> rows();

	// Turns a patch (an index of rows()) on or off in patch_config.yml; false with `error` when the file could not be written.
	bool set(usz index, bool on, std::string& error);
}
