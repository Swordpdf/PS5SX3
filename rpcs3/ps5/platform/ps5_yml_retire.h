// PS5SX3 TB15: the ps5.yml of test builds 1 to 3, put aside. Those builds wrote a <root>/config/ps5.yml (headed "# RPCS3-PS5 test build 1
// (2026-10-11)..." or "# RPS5S3 Test Build 3 configuration...") that many testers still have: it forces on every game what was tuned for
// GTA IV and MW2 then (Frame Generation: true, Core: SPU XFloat Accuracy: Accurate, Audio buffering and time stretching off, a global "Steps"
// thread placement, Resolution Scale 300, SPU Placement Spread Main...). 21 of the 400 TB14 consoles still ran with Accurate XFloat from it.
//
// At the first start of a build with this change such a file becomes ps5.yml.old (kept, never deleted); the keys a player plausibly set
// in it themselves (PS5: Game Folders, Helper File Writes, Game Data Folder, Write Buffer KB; the whole Net section: DNS, RPCN) are written
// into a new ps5.yml. A file is only recognised by the two comment lines those builds wrote at its top, and only when it is a YAML map with a
// "PS5" map: a player's own ps5.yml is never touched. The new file has a header of its own, so a later start leaves it alone.
//
// The decision (decide_retire) reads no file; retire_file does the renames with the C library only, so tools/ps5/tests/ps5yml tests both.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>

namespace ps5::yml
{
	struct retire_plan
	{
		bool retire = false;          // the text is the ps5.yml of test build 1, 2 or 3
		std::string build;            // "test build 1" ... (what its header said)
		std::vector<std::string> carried; // the keys carried over ("PS5: Game Folders", "Net: DNS address", ...)
		std::string new_text;         // the new ps5.yml when `carried` is not empty, else empty (no new file)
	};

	// What to do with the text of a ps5.yml.
	retire_plan decide_retire(const std::string& text);

	struct retire_result
	{
		bool retired = false;   // the file was renamed
		std::string old_path;   // where it went (ps5.yml.old, or ps5.yml.old.2 ... when that is taken)
		retire_plan plan;
		std::string error;      // a rename or a write that failed (the file stays where it was when the rename failed)
	};

	// Puts the ps5.yml at `path` aside when decide_retire says so, and writes the carried keys into a new file at `path`.
	retire_result retire_file(const std::string& path);

	// The launcher's one-time toast: set by ps5_main.cpp when a file was put aside at this start, taken (once) by the shelf.
	void note_retired();
	bool take_retired_notice();

	inline constexpr const char* k_retired_toast = "Your old ps5.yml from an early test build was put aside (ps5.yml.old): it forced old settings on every game";
}
