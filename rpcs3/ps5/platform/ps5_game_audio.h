// RPCS3-PS5: the game audio output format (Settings > Sound Settings > "Game audio output", Stereo by default).
// Applied in ps5_emu_fixups.cpp before ps5.yml, so ps5.yml and a game's own config override it naturally.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string_view>

namespace ps5::gameaudio
{
	// Launcher setting string ("stereo", "5.1", "7.1"); empty disables the launcher override (boot.txt).
	void set_wanted(std::string_view setting);
}
