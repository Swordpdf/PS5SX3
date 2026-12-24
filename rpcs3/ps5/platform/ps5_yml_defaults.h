// PS5SX3 TB8: the "PS5" settings the title runs with: the ones it ships (ps5-defaults.yml next to eboot.bin: PS5SX3's own choices, most
// of them for one game) under the person's own <root>/config/ps5.yml. Testers no longer have to keep a ps5.yml from an earlier build to get
// the settings the test console uses (TB1 shipped one; from TB3 on there was none, and a game's tuning went out as files to copy by hand).
//
// Nothing here reads a file: ps5_main.cpp reads both texts and hands the result to load_frontend_settings(); tools/ps5/tests/ps5yml tests
// this file as it ships (with yaml-cpp, the reader RPCS3 uses).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>

namespace ps5::yml
{
	// The text of `own` (the person's ps5.yml) with the "PS5" keys of `shipped` (the title's ps5-defaults.yml) added under it. A key the
	// person sets wins whole, except these that add up:
	//  - "Freeze": the two lists are joined, the shipped entries first (a value the person freezes at the same address is written last);
	//  - "SPU Approximate Programs": the two lists of words are joined (TB9: unless the person's "SPU Approximate Programs Shipped" is false:
	//    then the shipped list is left out);
	//  - TB20: "SPU Relaxed Programs" the same way (also left out with "SPU Approximate Programs Shipped: false"), and "SPU Reservation Lock
	//    Lines" (always joined: a lock line only keeps a game's line on RPCS3's own commit);
	//  - "Title Steps": game by game (the person's steps for a title ID replace the shipped ones for that game, the other games keep theirs).
	// PS5SX3 TB15.3: but a game the shipped "Title Steps Required" names (title IDs separated by spaces) gets the shipped steps whatever the
	// person's file says: their steps for it are replaced (and a "Title Steps" of theirs that is not a map, which the frontend ignores), and the
	// shipped SPU Approximate Programs of that game ("<title ID>:<program>") stay with "SPU Approximate Programs Shipped: false". It is what a
	// "# required" setting of a game's configuration file is (shelf_merge.h), for the PS5 section: GTA IV runs with test build 1's PS5 settings.
	// That key is the title's alone (the person's own "Title Steps Required" is not used).
	// Only the "PS5" section of the shipped text is used. A shipped text that is not a YAML map with a "PS5" map is left out (`problems` says
	// so); the person's own text is returned as it is when it is not a YAML map (load_frontend_settings reports that, as before).
	std::string merge_ps5_settings(const std::string& shipped, const std::string& own, std::vector<std::string>* problems = nullptr);
}
