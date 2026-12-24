// RPCS3-PS5 (PS5SX3 TB19.5, AI-assisted): ps5.yml's "FIFO GET Read Pointer Games", the games that get upstream RPCS3 #19606 with #19820
// (FIFO GET is the RSX's read pointer: the end of the block the Atomic FIFO read ahead, which stops at jumps / calls / returns) instead of
// the execution position every other game keeps (Emu/RSX/RSXFIFO.h, rsx::g_fifo_get_read_pointer).
//
// Need for Speed: The Run (BLES01298, BLUS30757, NPUB30664): every one of the testers' 307 sessions (TB3-TB19.4) ended within about six
// minutes, in-game in a "Dead FIFO commands queue state" after "Sink request spans multiple allocated blocks" from its JM_SPU job and "RET
// found without corresponding CALL"; Write Color Buffers off (TB19.2) and Read Color Buffers off (TB19.4) did not change it. Upstream issue
// #14444's tester went from that fatal error to a freeze with #19606 before #19820 fixed #19606's regressions.
//
// ps5-defaults.yml ships the list; a person's own key in ps5.yml replaces it whole: title IDs for those games, "all" for every game, ""
// for none. Title IDs read as the other title lists are (ps5/launcher/ps5_launcher_framegen.h, parse_title_list). Pure.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <set>
#include <string>
#include <string_view>

namespace ps5::platform
{
	// The list (ps5_main.cpp at start-up, from ps5.yml's PS5/FIFO GET Read Pointer Games; "*" = every game).
	void set_fifo_get_read_pointer_titles(const std::set<std::string>& titles);

	// At a game's boot (ps5_emu_fixups.cpp's game stage, before its RSX starts): rsx::g_fifo_get_read_pointer for `title_id`; the PS5 log's
	// line when it is on.
	void apply_fifo_get_read_pointer(const std::string& title_id);

	inline bool fifo_get_read_pointer_for(const std::set<std::string>& titles, std::string_view title_id)
	{
		return !title_id.empty() && (titles.contains(std::string(title_id)) || titles.contains("*"));
	}

	// The PS5 log's line ("[RSX] ...") for a listed game's boot.
	inline std::string fifo_get_read_pointer_text(std::string_view title_id, bool every_game)
	{
		return std::string(title_id) + ": FIFO GET = read pointer (upstream RPCS3 #19606 with #19820), from ps5.yml's FIFO GET Read Pointer Games" +
			(every_game ? " (all)" : "");
	}
}
