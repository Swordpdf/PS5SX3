// PS5SX3 TB19: a game's configuration file that holds nothing (Emu/System.cpp, the custom config loop; tools/ps5/tests/test-custom-config-ps5.sh).
//
// RPCS3 reads <game path>.yml, else config/custom_configs/config_<ID>.yml. A file of 0 bytes (or only blanks) is no YAML map: cfg::decode
// says "node node is not a map", Emulator::Load logs "Failed to apply custom config" as fatal, and the launcher stops a game that logged a
// fatal error and flips no frame. The TB17 to TB18 reports have such a 0-byte config_<ID>.yml for Grand Theft Auto IV, Spider-Man: Web of
// Shadows, Batman: Arkham Origins, Max Payne 3, Call of Duty 4 and Spider-Man 3, each stopped after about 6 s, at every start. Such a file
// is now as if it were not there (one line says so) and the next configuration in RPCS3's order is used; the file itself is left as it is.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string_view>

namespace ps5::config
{
	// True for a file's text with nothing in it but blanks (spaces, tabs, line ends, a UTF-8 byte order mark): no setting at all.
	inline bool blank_config_text(std::string_view text)
	{
		if (text.starts_with("\xEF\xBB\xBF"))
		{
			text.remove_prefix(3);
		}

		return text.find_first_not_of(" \t\r\n\f\v") == std::string_view::npos;
	}
}
