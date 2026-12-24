// RPCS3-PS5 (PS5SX3 TB19.7, AI-assisted): the size of the scratch image a format-converting texture copy goes through
// (Emu/RSX/VK/VKTextureCache.cpp, texture_cache::copy_transfer_regions_impl), here so that a host test
// (tools/ps5/tests/test-typeless-scratch-ps5.sh) checks the numbers that ship.
//
// Why: when a texture is read from a render target of another format (a B8 texture out of a 32-bit colour target, say), the region is first
// re-typed into a scratch image of the texture's format (vk::get_typeless_helper), written at (0, 0) and read from (0, 0). Upstream still asks
// for that scratch image as wide as the region's FAR edge in the source (convert_x + convert_w) and as tall as its bottom row (src_y + src_h),
// a leftover of RPCS3 767979ea4 (2023), which moved the write to (0, 0) but kept the request. convert_x is the region's x in the source,
// times the two formats' byte ratio, times the resolution scale: a B8 texture 2048 pixels into a 32-bit target asks for more than 16384
// columns at 200 % already, more than the PS5's GPU allows, and vk::image::validate ends the game ("The renderer requested an image larger
// than the limit allowed for by your GPU hardware"). TB13 to TB19.6: Far Cry 3 (BLUS30687), at 200 and 300 %, always at the same draw (two
// 637x351 colour targets in the game's 32 KiB-pitch render target atlas, a B8 637x351 texture from that atlas). The reports name no size, but
// at 200 % this is the only image such a draw can ask for that passes 16384: its targets had no MSAA, and every other image made while
// drawing (render targets, texture copies and atlases, the other scratch images) is at most twice a PS3 size (4096) on a side.
//
// The region needs convert_w x src_h; the PS5 asks for that. Nothing else reads or writes the scratch image in between.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace ps5::typeless_scratch
{
	struct extent
	{
		std::uint32_t width;
		std::uint32_t height;
	};

	// What the format-converting copy writes and then reads: the converted region, at (0, 0).
	constexpr extent convert_extent(std::uint32_t convert_w, std::uint32_t src_h)
	{
		return { convert_w, src_h };
	}

	// What upstream asks for: the region's far corner in the source.
	constexpr extent upstream_convert_extent(std::uint32_t convert_x, std::uint32_t convert_w, std::uint32_t src_y, std::uint32_t src_h)
	{
		return { convert_x + convert_w, src_y + src_h };
	}

	// vk::get_typeless_helper rounds both sides up to 256 (Emu/RSX/VK/vkutils/scratch.cpp) before vk::image::validate compares the longer one
	// with the GPU's maxImageDimension2D.
	constexpr std::uint32_t made_side(std::uint32_t side)
	{
		return (side + 255u) & ~255u;
	}

	constexpr bool fits(extent e, std::uint32_t limit)
	{
		return made_side(e.width) <= limit && made_side(e.height) <= limit;
	}
}
