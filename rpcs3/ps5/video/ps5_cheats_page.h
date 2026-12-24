// RPCS3-PS5 (m81; PS5SX3 TB8: in the XMB): the in-game menu's Cheats category and Game Patches page (ps5_xmb_menu.h), as the design
// has them (Claude outputs/PS5SX3-XMB-design: InGameCheats, InGameCheatsEmpty, InGamePatches).
//
//   Cheats        a row for each cheat of the running game (platform/ps5_cheats_runtime.h) with an ON / OFF pill: Cross turns it on or
//                 off; an entry with options shows its choice, and Left / Right on its row picks another (its second option and on get a
//                 "Choice N" row each); the focused row's note under its name; "Turn all off" last. A game with none says where its
//                 Artemis / NetCheat file goes and how tools/ps5/cheats-fetch.py gets it.
//   Game Patches  an item of the Game category that opens a page: the game's RPCS3 patches (platform/ps5_patch_menu.h) as checkboxes;
//                 Cross turns one on or off in patch_config.yml for the game's next start. A recommended one says so (and, turned off,
//                 that the game may not run right), and "Changed: it applies when the game starts again (Restart Game)" shows once
//                 something differs from what the game started with.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_xmb_menu.h"

#include "ps5/platform/ps5_cheats_runtime.h"

#include <memory>
#include <string>
#include <vector>

namespace rsx::overlays::xmb
{
	// The Cheats column for the game's cheats as ps5::cheats::rows() gives them; `game_id` is ps5::cheats::game() (empty: no game).
	std::vector<item> cheat_items(const std::vector<ps5::cheats::row>& rows, const std::string& game_id, const game_info& game);

	// The Game Patches page, with the game's patches read now; `count` gets how many there are.
	std::shared_ptr<page> make_patches_page(usz& count);

	// The Game Patches item's line: "3 patches for this game and version · a change applies at its next start".
	std::string patches_item_line(usz count);
}
