// RPCS3-PS5 launcher ("the shelf"): the fonts built into the title (see shelf_fonts.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_fonts.h"
#include "shelf_font_data.h"

namespace shelf
{
	const uint8_t* embedded_font(face f)
	{
		// The files themselves are in shelf_font_data.cpp (PS5SX3 TB8: in every build, for the in-game menu too), in face's order.
		const std::span<const uint8_t> file = embedded_font_file(static_cast<int>(f));
		return file.empty() ? nullptr : file.data();
	}

	bool load_embedded_fonts(text_atlas& atlas)
	{
		bool ok = true;

		for (int i = 0; i < static_cast<int>(face::count); i++)
		{
			ok = atlas.set_face(static_cast<face>(i), embedded_font(static_cast<face>(i))) && ok;
		}

		return ok;
	}
}
