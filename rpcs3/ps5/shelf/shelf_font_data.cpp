// RPCS3-PS5 launcher ("the shelf"): the files of the fonts built into the title (see shelf_font_data.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_font_data.h"

namespace shelf
{
	namespace
	{
#include "shelf_fonts.inc"
	}

	std::span<const uint8_t> embedded_font_file(int face)
	{
		switch (face)
		{
		case 0: return {shelf_font_regular, sizeof(shelf_font_regular)};
		case 1: return {shelf_font_medium, sizeof(shelf_font_medium)};
		case 2: return {shelf_font_semibold, sizeof(shelf_font_semibold)};
		case 3: return {shelf_font_display_semibold, sizeof(shelf_font_display_semibold)};
		case 4: return {shelf_font_display_bold, sizeof(shelf_font_display_bold)};
		case 5: return {shelf_font_icons, sizeof(shelf_font_icons)};
		default: return {};
		}
	}
}
