// RPCS3-PS5 (PS5SX3 TB18.1): what a disc carries for its first start, and RPCS3's mark that it went in, read from the files (the rules are
// ps5_pkg_version.h's: disc_data_package, names_title_lock, and why the launcher asks). The launcher's package pass
// (ps5/launcher/ps5_launcher_packages.cpp) asks before it installs a disc game's updates and DLC; tools/ps5/tests/test-disc-packages-ps5.sh
// runs these on folder dumps and a disc image with RPCS3's own Utilities/File.cpp and Loader/ISO.cpp.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <vector>

namespace ps5::pkg
{
	// The packages Emulator::Load installs at a disc's first start (PS3_GAME/INSDIR, PS3_GAME/PKGDIR, PS3_EXTRA), as paths under the disc's
	// root ("PS3_GAME/INSDIR/DATA000.PKG"), in the order it looks. `image`: `path` is a disc image (.iso), read through its directory tree as
	// RPCS3 mounts it; otherwise a disc's folder: the one its PS3_GAME is in, or the PS3_GAME folder itself (the shelf's two layouts of a disc
	// folder). Empty for anything else (a game copied out of its package, an image that does not read).
	std::vector<std::string> disc_data_of(const std::string& path, bool image);

	// Whether RPCS3's mark of a first start of a disc of the title is in `hdd0_game` (dev_hdd0/game/, with its '/'): a name of the title in its
	// <full-width $>locks/ folder (names_title_lock: any version of the disc), or .locks/<ID> (older builds).
	bool disc_marked(const std::string& hdd0_game, const std::string& title_id);

	// The version of the disc that such a mark names (title_lock_version), the newest of several; empty: none names one. (AI-assisted)
	std::string disc_marked_version(const std::string& hdd0_game, const std::string& title_id);
}
