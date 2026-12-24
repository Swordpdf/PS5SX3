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
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <string_view>

namespace ps5::sdata
{
	// A file whose name marks it as NPDRM data (".sdat" or ".edat", any case): the game that names its files so opens them as SDATA itself
	// (cellFsSdataOpen) and takes the size sys_fs_stat gives for the file's own size, as the PS3 gives it (TB18.2, PlayStation Home).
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

	// Whether a plain read-only open of `vpath` reads it decrypted when it is SDATA (the setting is on and a game runs).
	// `hdd0_game` is asked for only for a /dev_bdvd/PS3_GAME/ path that is not already the game's.
	template <typename HddGame>
	bool plain_scope(std::string_view vpath, std::string_view local_path, std::string_view game_dir, HddGame&& hdd0_game)
	{
		if (game_dir.empty())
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
