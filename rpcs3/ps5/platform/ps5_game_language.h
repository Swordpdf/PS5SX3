// RPCS3-PS5 (PS5SX3 TB8, AI-assisted; the owner: "can the system lang apply to game lang as well?"): the language a game is told the PS3 is
// set to (RPCS3's "System: Language", CellSysutilLang), when the launcher starts it: the shelf's Settings > System Settings > "Game language",
// "Same as the console" by default (the PS5's system language; shelf_lang.h decides). The launcher hands it over before each game; RPCS3's
// configuration gets it at every boot after ps5.yml (ps5_emu_fixups.cpp), unless ps5.yml sets "System: Language" itself, and a game's own
// configuration file, read after that, wins as it does for any setting. A boot that the launcher did not start (boot.txt's lines) keeps
// RPCS3's own configuration.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::gamelang
{
	// The language for the boots from now on (CellSysutilLang 0 to 19), or -1: RPCS3's own configuration decides.
	void set_wanted(int cell_language);
	int wanted();

	// Whether the person's config/ps5.yml sets "System: Language", and to what (RPCS3's word for it, "Japanese"). Reads the file.
	bool ps5_yml_language(std::string& value);

	// Whether a configuration's text (YAML, as RPCS3's files are) sets "System: Language", and to what.
	bool sets_language(const std::string& yaml_text, std::string& value);

	// RPCS3's word for a language ("English (US)"), as its configuration writes it.
	std::string language_name(int cell_language);
}
