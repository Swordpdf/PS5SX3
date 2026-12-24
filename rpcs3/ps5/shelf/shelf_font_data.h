// RPCS3-PS5 launcher ("the shelf"): the files of the fonts built into the title (Inter and PromptFont, both under the SIL Open Font
// License; rpcs3/ps5/shelf/fonts, embedded by tools/ps5/shelf/embed-fonts.py). PS5SX3 TB8: they are part of every build, not only of
// the launcher's: the in-game menu draws with them too (ps5/video/ps5_xmb_draw.h), and RPCS3's core, which it is part of, is in every
// build. No other header of the shelf is needed for them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace shelf
{
	// A face's font file, by shelf::face's order (shelf_text.h): 0 Inter Regular, 1 Medium, 2 SemiBold, 3 Inter Display SemiBold,
	// 4 Inter Display Bold, 5 PromptFont (the controller's buttons). Empty for any other number. The data lives as long as the program.
	std::span<const uint8_t> embedded_font_file(int face);
}
