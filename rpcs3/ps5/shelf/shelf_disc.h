// RPCS3-PS5 launcher (PS5SX3 TB10): the PS3 disc in the drive, as the shelf shows it ("disc in the drive", the Game column's first item).
//
// The PS5SX3 Helper (rpcs3/ps5/helper, a program of its own) copies a PS3 disc to the games folder, decrypts it with its key and says how
// far it is in logs/disc-state.txt: "key=value" lines (rpcs3/ps5/helper/disc_state.h has them all). The launcher reads that file once a
// second while the helper's heartbeat is fresh (ps5_launcher_disc.h), works out which game of the library is the disc's copy, and hands
// the result to the interface (ui::set_disc). Nothing here touches a file or the console: the host tests run it as it is
// (tools/ps5/tests/test-disc-state-ps5.sh).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_library.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace shelf
{
	struct disc_view
	{
		enum class state
		{
			none,       // no PS3 disc (or no helper): no item
			detected,   // a PS3 disc: its files are being looked at
			copying,    // copied to the games folder (done of total bytes)
			decrypting, // the copy decrypted with the disc key (done of total bytes)
			needs_key,  // the disc is encrypted and its key file is not in the games folder (key_name or key_alt, in games_dir)
			ready,      // the game can start (launch: a folder or a .iso of the games folder)
			error,      // it stopped: `error` says why
			choose      // PS5SX3 TB15.2 (helper 13): the person is asked to play it from the drive or copy it (total: its size; needed, free_bytes)
		};

		state st = state::none;
		std::string title;     // PARAM.SFO's TITLE (empty before it is read)
		std::string id;        // TITLE_ID
		std::string folder;    // "<Title> (<ID>)", the game's folder in the games folder
		std::string launch;    // ready: what to start, a name in the games folder
		uint64_t done = 0;
		uint64_t total = 0;
		int percent = 0;
		uint64_t rate_bs = 0;  // copying, decrypting: bytes a second over the helper's last ~8 s (rate_kbs, TB14.3; 0: not known, or an older helper)
		int64_t eta_s = -1;    // ... and the seconds left at the run's average speed (eta_s; -1: not known yet)
		std::string slow;      // copying (TB15.1): why the copy goes through the PS5's mount, slower (slow=: ps5sx2, no_dev, no_udf, other; "": it does not, or an older helper)
		std::string key_name;  // "Gran Turismo 5 (BCES00569).dkey"
		std::string key_alt;   // "BCES00569.dkey"
		std::string games_dir; // where the helper sees the games folder, with a trailing '/'
		std::string error;     // the helper's reason (below)
		uint64_t needed = 0;   // no_space: the bytes needed, and those free
		uint64_t free_bytes = 0;
		std::string detail;    // more about it (incomplete: the folder's name)
		int64_t since = 0;     // unix time the disc went in
		int64_t updated = 0;   // unix time the helper wrote the file
		int game = -1;         // the launcher's: the library's game that is this disc's copy (while ready), or -1
		// PS5SX3 TB15: a disc played from the drive (helper 12's disc read service)
		bool from_disc = false;   // the helper's source=disc: ready to be played from the drive (launch is "@disc")
		bool play_chosen = false; // the disc is played from the drive this time it is in: the helper's mode=play (TB18.1); with an older
		                          // helper (no mode=) the launcher's look at config/disc-play.txt
		bool can_play = false;    // the launcher's: the helper that runs can play discs from the drive (version 12 or later)
		// PS5SX3 TB15.2 (helper 13)
		std::string key_used;     // choose: the key file the helper found and checked (key_used=; empty for a plain disc)
		bool asking = false;      // the helper's ask=1 (needs_key): once the key is there, the person is asked (not copied by itself)
		// (AI-assisted, helper 32) the helper's key_any=1 (needs_key, key_wrong, key_unreadable): a key file under any name is taken, at the top of a
		// USB drive too, and the disc goes on by itself once one opens it
		bool key_any = false;
		// PS5SX3 TB16.5 (helper 16)
		std::string drive;        // "usb": the disc is in an external (USB) drive (drive=; empty: the PS5's own, or an older helper)
		std::string drive_name;   // ... its name (drive_name=: vendor, model, revision)
		bool usb() const { return drive == "usb"; }
		// PS5SX3 TB18.1 (the owner: a disc switched to "copy" stayed "copy" each time it went in again): every disc put in starts in the
		// setting (Settings > Library Settings > PS3 discs: Play from disc or Copy to storage); the person's choice on its options column
		// holds until it comes out (logs/disc-choice.txt, rpcs3/ps5/helper/disc_state.h). A finished copy is never copied again by itself.
		std::string mode;         // the helper's mode=: "play" (played from the drive) or "copy" (copied, or its finished copy played); empty:
		                          // an older helper (the launcher then reads config/disc-play.txt as before)
		bool copied = false;      // the helper's copied=1: a finished copy of the disc is there (its options offer it, or to copy it again)
		uint64_t choice_at = 0;   // the helper's choice_at=: the at= of the person's choice for this time that it took (0: none)
		// Cross plays the finished copy (ready from it, not from the drive).
		bool plays_copy() const { return st == state::ready && !from_disc && copied && mode == "copy"; }

		bool present() const { return st != state::none; }
		bool busy() const { return st == state::copying || st == state::decrypting; }
		bool operator==(const disc_view&) const = default;
	};

	// The helper's reasons for state::error.
	namespace disc_error
	{
		constexpr std::string_view no_space = "no_space";             // not enough free space for the copy (needed, free_bytes)
		constexpr std::string_view key_wrong = "key_wrong";           // the key file does not open this disc
		constexpr std::string_view key_unreadable = "key_unreadable"; // the key file is not a key
		constexpr std::string_view read_failed = "read_failed";       // the disc (its layout, a sector) could not be read
		constexpr std::string_view copy_failed = "copy_failed";       // the copy (or its decryption) stopped
		constexpr std::string_view incomplete = "incomplete";         // a copy misses files of the disc (detail: its folder)
		constexpr std::string_view no_files = "no_files";             // the PS5 shows no PS3 game files on this disc
		constexpr std::string_view folder_missing = "folder_missing"; // PS5SX3 TB15 (helper 11): the disc copy folder is not there (detail: it)
		constexpr std::string_view folder_fat32 = "folder_fat32";     // PS5SX3 TB15 (helper 11): the disc copy folder is on a FAT32 drive (detail: it)
		constexpr std::string_view disc_busy = "disc_busy";           // TB15: not played from the drive while PS5SX2's disc helper runs
	}

	// disc-state.txt's text as the helper writes it. An unknown or missing state is state::none; unknown keys are left out; a line break
	// at the end of a line may be "\r\n".
	disc_view parse_disc_state(std::string_view text);

	const char* disc_state_name(disc_view::state s);

	// The game of `games` that is the disc's copy: its path is `games_dir` (the launcher's games folder, with or without its trailing '/') and
	// the view's `launch`, for a ready disc. -1 when the library does not have it (yet).
	int match_disc_game(const disc_view& v, const std::vector<game_entry>& games, const std::string& games_dir);

	// PS5SX3 TB18.1: logs/disc-choice.txt as the title writes it (rpcs3/ps5/helper/disc_state.h has its format): the person's choice
	// `choice` ("play", "copy" or "again") for the disc `v` in the drive, for this time it is in (its id and since), made at `at` (ms; 0 is
	// written as 1). Empty when `v` has no title ID or no since, or `choice` is not one of those.
	std::string disc_choice_text(const disc_view& v, std::string_view choice, uint64_t at);

	// PS5SX3 TB18.1: config/disc-game-folders.txt, the game folders the library looks in, for the helper (a finished copy of a disc in one is
	// not copied again): a "folder=" line each, without its '/' at the end; an empty one, or one with a line break, left out.
	std::string disc_game_folders_text(const std::vector<std::string>& folders);
}
