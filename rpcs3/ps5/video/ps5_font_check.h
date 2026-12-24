// RPCS3-PS5 (PS5SX3 TB18.1): whether a font file's bytes hold a whole font, asked before stb_truetype reads them (overlay_fonts.cpp).
// stb_truetype reads a font without its size: an empty file (no data at all) or one whose table directory or tables lie past its end is
// read outside the buffer. TB18: a font file of 0 bytes on two consoles ended the RSX thread 12 times when the shader loading dialog first
// drew (stbtt__isfont reading address 0). tools/ps5/tests/test-overlay-font-ps5.sh tests it with the real stb_truetype.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stb_truetype.h>

#include <cstddef>
#include <cstdint>

namespace ps5::fonts
{
	// The offset of the first font in `data` (a TrueType or OpenType file, or the first font of a collection), or -1 when the `size` bytes
	// hold none or one cut short: its table directory and every table it lists must lie inside them.
	inline int whole_font_offset(const unsigned char* data, size_t size)
	{
		// stbtt_GetFontOffsetForIndex reads up to 16 bytes (a collection's header and its first font's offset).
		if (!data || size < 16)
		{
			return -1;
		}

		const int offset = stbtt_GetFontOffsetForIndex(data, 0);

		if (offset < 0 || static_cast<size_t>(offset) > size - 12)
		{
			return -1;
		}

		const auto be16 = [&](size_t at) { return static_cast<uint32_t>(data[at]) << 8 | data[at + 1]; };
		const auto be32 = [&](size_t at) { return be16(at) << 16 | be16(at + 2); };

		// The table directory: 12 bytes, then 16 a table (tag, checksum, offset, length).
		const size_t dir = static_cast<size_t>(offset);
		const size_t tables = be16(dir + 4);

		if (tables == 0 || tables > (size - dir - 12) / 16)
		{
			return -1;
		}

		for (size_t i = 0; i < tables; i++)
		{
			const size_t record = dir + 12 + i * 16;

			if (uint64_t{be32(record + 8)} + be32(record + 12) > size)
			{
				return -1;
			}
		}

		return offset;
	}
}
