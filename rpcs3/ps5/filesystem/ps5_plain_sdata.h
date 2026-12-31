// PS5SX3: which files a plain open reads decrypted when they are SDATA (m78, "SDATA Plain Opens"), and whose sys_fs_stat gives the
// decrypted size (TB17.1). Used by Emu/Cell/lv2/sys_fs.cpp; tools/ps5/tests/plainsdata tests it on the host.
//
// In scope: a path in the running game's folder (Emu.GetDir()) or /app_home/, as before, and (TB18.7) a path under /dev_bdvd/PS3_GAME/
// when that mount is a folder of the HDD's game directory, a "disc game on the HDD". A "[GO]" copy is such a folder: a PSN package of a
// disc game (NPUB30902, NPEB01508) whose data files can be SDATA where the disc's are plain, mounted as the disc while the disc serial's
// update folder (BLUS30902, BLES01508) is booted, so Emu.GetDir() is the update folder and /dev_bdvd stayed out of scope. Mortal Kombat
// Komplete Edition stats /dev_bdvd/PS3_GAME/USRDIR/CONFIG/COALESCED.INI (the SDATA size, 0x28c30), copies it raw into USRDIR/MK9/CONFIG/,
// opens the copy (read decrypted: 0x289b5 bytes) and reads the size the disc file's stat gave: the 0x27b bytes past the end stay what was
// in the buffer, the parsed config asked for 0xabd00000 bytes of memory and the game wrote to 0x3 (TB17 and TB18.5, US and EU copies; some
// runs got through). Read decrypted, the disc file is what a disc holds (the plain 0x289b5 bytes), the copy is plain and every size agrees.
// A disc on a disc drive, a folder or an ISO is not on the HDD and is left as it is.
//
// Never in scope, wherever it is: a file named ".sdat" or ".edat" (named_npdrm).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <string_view>

namespace ps5::sdata
{
	// A file whose name marks it as NPDRM data (".sdat" or ".edat", any case). The game that names its files so opens them as SDATA itself
	// (cellFsSdataOpen); its plain opens and its sys_fs_stat are meant for the file as it is, and get that, as on the PS3 and in RPCS3.
	//
	// The size (TB18.2): PlayStation Home (NPIA00005) keeps what it downloads as USRDIR/CACHE_*/SCENES|OBJECTDEFS/<n>_DAT.sdat and stats a
	// cached file against the size it downloaded before it uses it: given the decrypted (smaller) size it took the complete file for a
	// cut-short download, fetched the "missing" bytes again and wrote them after the file's end (open O_CREAT|O_RDWR, +raw-decrypted
	// bytes), which broke the cached space. A space then loaded the first time (a fresh download) and not when it was opened again (the
	// cache): TB17.2 to TB18.1 on two consoles (both revival clients), 12 such appends in one TB18.1 session; never in TB16.x.
	//
	// The plain open (after 1.0): in 1.0 it still read these files decrypted while the stat gave the file's own, larger size. A game that
	// copies a .sdat file of its disc by that size then ran out of data before the end, at the last part of the file (AI-assisted):
	// - Driver San Francisco filled the copy's last block (up to 256 KiB) with what its buffer held. The copy had the right size but was
	//   neither SDATA nor whole; the game's SDATA open read it as it was, and the game crashed on the missing part: of
	//   install/character_global.fchunk.sdat when the single-player game was loaded (a read of 0x244dba91 or 0x244dc511), of
	//   character_globalsplit.fchunk.sdat in split screen (0x2c165a18, 0x2c166f18). 86 reports of 44 consoles; in the logs that show the
	//   copy, all 126 runs that loaded a damaged one had this crash and none of the 8 that loaded a whole one (all with the 1.01 update).
	// - Max Payne 3 asked for the rest of common.sdat without end: its installation never finished (41 reports of 40 consoles).
	// - Saints Row: The Third and Saints Row IV gave up on the first file at every start (8 reports of 5 consoles).
	// With an update booted, a disc folder or an ISO is not in scope: there these games installed properly (Saints Row IV: not seen).
	// PlayStation Home reads the first 16 bytes of each cached file through a plain open, closes it and opens it as SDATA: they are the
	// file's own header again, as on the PS3 (1.0 gave it decrypted bytes, and it went on to the SDATA open all the same).
	inline bool named_npdrm(std::string_view vpath)
	{
		const std::size_t dot = vpath.find_last_of('.');

		if (dot == std::string_view::npos || vpath.find('/', dot) != std::string_view::npos)
		{
			return false;
		}

		const std::string_view ext = vpath.substr(dot);

		const auto is = [&](std::string_view lower)
		{
			return ext.size() == lower.size() && std::equal(ext.begin(), ext.end(), lower.begin(), [](char c, char l) { return (c | 0x20) == l; });
		};

		return is(".sdat") || is(".edat");
	}

	// The virtual folder of a disc game's files.
	constexpr std::string_view c_disc_game = "/dev_bdvd/PS3_GAME/";

	// Whether `vpath` is a path of the running game (game_dir: Emu.GetDir(), empty when none runs) or its /app_home.
	inline bool in_game(std::string_view vpath, std::string_view game_dir)
	{
		return !game_dir.empty() && (vpath.starts_with(game_dir) || vpath.starts_with("/app_home/"));
	}

	// Whether `vpath`, whose host path is `local_path`, is a file of a disc game kept on the HDD (/dev_bdvd/PS3_GAME mounted to a folder
	// of `hdd0_game`, the host path of /dev_hdd0/game/ with its trailing slash).
	inline bool on_hdd_disc(std::string_view vpath, std::string_view local_path, std::string_view hdd0_game)
	{
		return vpath.starts_with(c_disc_game) && hdd0_game.size() > 1 && hdd0_game.ends_with('/') && local_path.size() > hdd0_game.size() &&
			local_path.starts_with(hdd0_game);
	}

	// Whether a plain read-only open of `vpath` reads it decrypted when it is SDATA (the setting is on and a game runs), and sys_fs_stat
	// gives its decrypted size: one answer for both, or a game that copies a file by its stat's size gets a damaged copy.
	// `hdd0_game` is asked for only for a /dev_bdvd/PS3_GAME/ path that is not already the game's.
	template <typename HddGame>
	bool plain_scope(std::string_view vpath, std::string_view local_path, std::string_view game_dir, HddGame&& hdd0_game)
	{
		if (game_dir.empty() || named_npdrm(vpath))
		{
			return false;
		}

		if (in_game(vpath, game_dir))
		{
			return true;
		}

		return vpath.starts_with(c_disc_game) && on_hdd_disc(vpath, local_path, hdd0_game());
	}
}
