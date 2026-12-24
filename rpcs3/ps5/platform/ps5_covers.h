// RPCS3-PS5 (PS5SX3 2026-11-22, AI-assisted; the owner: "game icons, same way we pull covers i guess, with a fallback to what they are now if
// the covers can't download"): the LaunchBox images the shelf wants for games it does not have (shelf/shelf_ps3_art.h), downloaded on a
// thread of their own, one at a time, from https://images.launchbox-app.com/<file>, and kept in <config>/covers/<key>.<png|jpg>. A file
// LaunchBox does not have (404) is remembered as <key>.none and never asked for again; "too many requests" (429) stops the downloads until
// PS5SX3 starts again; a failed connection is tried again in a later run. The flag nolaunchbox turns it off (the letter tiles stay).
// As PS5SX2 does (its covers): an image is fetched only when it is shown, and never put anywhere else.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <utility>
#include <vector>

namespace ps5::covers
{
	// The image for `key` (its LaunchBox file name); its answer comes back through take(). Asking twice is harmless.
	void want(const std::string& key, const std::string& file);

	// The answers since the last call: (key, the file's path, or "" when there is none).
	std::vector<std::pair<std::string, std::string>> take();
}
