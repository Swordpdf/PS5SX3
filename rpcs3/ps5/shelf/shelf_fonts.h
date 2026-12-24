// RPCS3-PS5 launcher ("the shelf"): the fonts built into the title (Inter and PromptFont, both under the SIL Open Font License).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_text.h"

namespace shelf
{
	// The data of a face (it lives as long as the program does).
	const uint8_t* embedded_font(face f);

	// Sets all the built-in faces on an atlas.
	bool load_embedded_fonts(text_atlas& atlas);
}
