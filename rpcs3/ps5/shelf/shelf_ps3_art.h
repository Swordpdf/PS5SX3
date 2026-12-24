// RPCS3-PS5 launcher (PS5SX3 2026-11-22, AI-assisted; the owner: "game icons, same way we pull covers i guess, with a fallback to what they are
// now if the covers can't download"): the PS3 games of the LaunchBox Games Database by name, each with one image (shelf_ps3_art.inc, made by
// tools/ps5/shelf/make-ps3-art.py from LaunchBox's Metadata.xml). The shelf shows it for a game it does not have (Online Status' rows); the
// launcher downloads it once (ps5/platform/ps5_covers.h) from https://images.launchbox-app.com/<file>.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string_view>

namespace shelf
{
	struct ps3_art
	{
		const char* key;  // the game's name: lower case, letters and digits ("resistance2")
		char kind;        // 'L' a clear logo (a transparent picture, drawn on a tile), 'F' a box front (drawn by its top)
		const char* file; // its file at https://images.launchbox-app.com/
	};

	// The image for a game by its key, or nullptr.
	const ps3_art* ps3_art_of(std::string_view key);
}
