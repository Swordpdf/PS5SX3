// RPCS3-PS5 (PS5SX3 TB18.9, AI-assisted; the owner: "roll back to tb17 settings for home - we have broken it", for Home only): ps5.yml's
// "Title Folder Writes", the games whose folders and non-replacing renames are the title's own calls, as up to TB18.
//
// With "Helper File Writes" on, the title's file calls go through the PS5SX3 Helper (fs::remote_writer, Utilities/File.h). Up to TB18
// fs::create_dir and fs::rename without overwrite never reached it on a console (their "is it there?" check asked lstat(), which fails for
// every path in the title), so the title made them itself. TB18.1 (ps5::entry::stat_of) sent them there, and on some consoles the title then
// did not see what the helper had made (Guitar Hero III's and Fight Night's save crashes; TB18.5 checks folders, not renames). PlayStation
// Home (NPIA00005) makes folders and renames them in place for its space cache downloads (USRDIR/CACHE_*). For a game this list names,
// fs::set_title_folder_writes(true) from its boot (ps5_emu_fixups.cpp's game stage) until the emulator stops (Emulator::Kill, and the next
// Emulator::Load starts without it): its mkdir()s and non-replacing renames are the title's; renames that may replace their target and the
// files' openings and writes still go through the helper. Every other game is as before.
//
// The title ships the list in ps5-defaults.yml; a person's own key in ps5.yml replaces it whole ("" for none). Title IDs read as the
// frame-generation lists are (ps5/launcher/ps5_launcher_framegen.h, parse_title_list).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <set>
#include <string>
#include <string_view>

namespace ps5::platform
{
	// The list (ps5_main.cpp at start-up, from ps5.yml's PS5/Title Folder Writes).
	void set_title_folder_writes_titles(const std::set<std::string>& titles);

	// At a game's boot: fs::set_title_folder_writes for `title_id` (on when the list names it, off otherwise); the PS5 log's line when it turns on.
	void apply_title_folder_writes(const std::string& title_id);

	// The PS5 log's line ("[FS] ...") for a listed game's boot.
	inline std::string title_folder_writes_text(std::string_view title_id, bool helper_writes)
	{
		return std::string(title_id) + ": folders and renames made by the title itself (TB17's way; ps5.yml's Title Folder Writes: renames that replace "
			"their target and file writes still go through the PS5SX3 Helper)" +
			(helper_writes ? "" : ", as every call is while Helper File Writes is off");
	}
}
