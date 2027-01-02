// RPCS3-PS5 (PS5SX3, AI-assisted): keeps the regions of texture and surface copies inside their images (Emu/RSX/VK/VKTextureCache.cpp,
// texture_cache::copy_transfer_regions_impl, and Emu/RSX/VK/VKTexture.cpp, blitter::scale_image), here so that a host test checks what ships.
//
// Why: with anti-aliasing an image has samples * floor(scale * pixels) columns and rows, while the regions are floor(scale * samples * pixels).
// At a scale that does not divide evenly the region can be a row or a column larger than the image: Killzone 3 reads a depth buffer of 320x90
// pixels with four samples each at 125 % as 225 rows of an image that has 224. A copy that changes the format then ends the game
// ("Verification failed", vk::copy_image_to_buffer), any other copy reads or writes past the image.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace ps5::copy_region
{
	// More than this is no rounding any more: the region was made for another size
	constexpr int max_rounding = 2;

	enum class result
	{
		fits,    // nothing changed
		rounded, // each side lost the row or column that its image does not have
		cut,     // a larger piece is missing: both sides end at the same place of the picture
		outside, // nothing to copy: the region is empty or starts outside of its image
	};

	// One axis of a copy from [src, src + src_size) in an image of src_limit pixels to [dst, dst + dst_size) in one of dst_limit pixels.
	// A size that is changed stays a multiple of src_step or dst_step: a copy that changes the format takes whole pixels of both formats.
	constexpr result fit(int src, int& src_size, int src_limit, int dst, int& dst_size, int dst_limit, int src_step = 1, int dst_step = 1)
	{
		int src_left = std::min(src_size, src_limit - src);
		int dst_left = std::min(dst_size, dst_limit - dst);

		if (src < 0 || dst < 0 || src_left <= 0 || dst_left <= 0)
		{
			return result::outside;
		}

		if (src_left == src_size && dst_left == dst_size)
		{
			return result::fits;
		}

		const bool rounded = src_size - src_left <= max_rounding && dst_size - dst_left <= max_rounding;

		if (!rounded)
		{
			src_left = static_cast<int>(std::min<std::int64_t>(src_left, std::int64_t{dst_left} * src_size / dst_size));
		}

		if (src_left < src_size)
		{
			src_left -= src_left % src_step;
		}

		if (!rounded)
		{
			dst_left = static_cast<int>(std::int64_t{src_left} * dst_size / src_size);
		}

		if (dst_left < dst_size)
		{
			dst_left -= dst_left % dst_step;
		}

		if (src_left <= 0 || dst_left <= 0)
		{
			return result::outside;
		}

		src_size = src_left;
		dst_size = dst_left;
		return rounded ? result::rounded : result::cut;
	}

	// The first few of each kind are written to the log with their numbers
	inline bool note(result r, bool empty)
	{
		static std::atomic<int> s_rounded = 0, s_empty = 0, s_other = 0;
		auto& count = empty ? s_empty : r == result::rounded ? s_rounded : s_other;
		return count.fetch_add(1, std::memory_order_relaxed) < (&count == &s_other ? 16 : 4);
	}
}
