// PS5SX3 TB16.4 (AI-assisted): the in-game menu's Skylanders Portal page (an item of the Game category, ps5_xmb_menu.h), what RPCS3's
// Skylanders Manager (rpcs3qt/skylander_dialog.cpp) is on the desktop, for the emulated portal (ps5/input/ps5_skylanders.h).
//
//   the slots     the portal's eight slots, each with the figure on it (its file's name) or "Empty": Cross chooses a figure for the
//                 slot (the figure files list), Square lifts the slot's figure off, Circle goes back to the XMB
//   the files     the figure files there are (<root>/skylanders/, a USB drive's /skylanders/): Cross puts the figure on the portal in
//                 that slot (what was there is lifted first), Circle goes back to the slots
//
// With a real portal passed through (ps5/input/ps5_usbd_portal.h) the page only says so: the figures go on the real one.
// Its words are RPCS3's localized strings (Emu/localized_string_id.h HOME_MENU_SKYLANDERS_*).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_xmb_menu.h"

#include <memory>
#include <string>

namespace rsx::overlays::xmb
{
	// Whether the Game category has the item: a Skylanders game, or the game has a Skylanders portal.
	bool skylanders_item_wanted(const std::string& title);

	// The item's line under it ("Place and lift figures: 2 on the portal").
	std::string skylanders_item_line();

	std::shared_ptr<page> make_skylanders_page();
}
