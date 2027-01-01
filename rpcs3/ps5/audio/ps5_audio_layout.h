// RPCS3-PS5: channel packing and format selection for libSceAudioOut's 2- and 8-channel main ports.
//
// libSceAudioOut takes 1, 2, or 8 channels (not 6). 8CH_STD matches RPCS3's mixer order
// (FL, FR, C, LFE, BL, BR, SL, SR); plain 8CH swaps back and side (FL, FR, C, LFE, SL, SR, BL, BR).
// Any 3-6 channel layout is packed into an 8-channel grain with unused speaker slots zeroed.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <cstring>
#include <iterator>

namespace ps5::audio
{
	inline constexpr uint32_t c_max_channels = 8;
	inline constexpr uint32_t c_max_frame_bytes = c_max_channels * sizeof(float);

	inline constexpr const char* c_format_names[] = {
		"S16_MONO", "S16_STEREO", "S16_8CH",
		"FLOAT_MONO", "FLOAT_STEREO", "FLOAT_8CH",
		"S16_8CH_STD", "FLOAT_8CH_STD",
	};

	constexpr const char* format_name(uint32_t format)
	{
		return format < std::size(c_format_names) ? c_format_names[format] : "UNKNOWN";
	}

	constexpr uint32_t port_format(uint32_t channels, bool s16, bool std_order)
	{
		if (channels <= 2)
		{
			return (s16 ? 0u : 3u) + (channels == 2 ? 1u : 0u);
		}

		return std_order ? (s16 ? 6u : 7u) : (s16 ? 2u : 5u);
	}

	// RPCS3 logical channel index for each 8CH_STD slot (FL, FR, C, LFE, BL, BR, SL, SR); -1 = silent.
	// Plain 8CH swaps slots 4/5 (BL/BR) with 6/7 (SL/SR), i.e. slot ^ 2 for slot >= 4.
	inline constexpr int8_t c_std_slots[9][8] = {
		{}, {}, {},
		{ 0, 1, -1, 2, -1, -1, -1, -1 }, // 3: stereo + LFE
		{ 0, 1, -1, -1, -1, -1, 2, 3 },  // 4: quadraphonic (FL, FR, SL, SR)
		{ 0, 1, -1, 4, -1, -1, 2, 3 },   // 5: quadraphonic + LFE (FL, FR, SL, SR, LFE)
		{ 0, 1, 2, 3, -1, -1, 4, 5 },    // 6: surround 5.1 (FL, FR, C, LFE, SL, SR)
		{},
		{ 0, 1, 2, 3, 4, 5, 6, 7 },      // 8: surround 7.1 (FL, FR, C, LFE, BL, BR, SL, SR)
	};

	constexpr bool needs_packing(uint32_t channels, bool std_order)
	{
		return channels > 2 && (channels < 8 || !std_order);
	}

	template <typename T>
	inline void pack_samples(uint32_t channels, bool std_order, uint32_t frames, const uint8_t* src, uint8_t* dst)
	{
		std::memset(dst, 0, static_cast<size_t>(frames) * c_max_channels * sizeof(T));

		if (channels > c_max_channels)
		{
			return;
		}

		for (uint32_t slot = 0; slot < c_max_channels; ++slot)
		{
			const int from = c_std_slots[channels][std_order || slot < 4 ? slot : (slot ^ 2)];

			if (from < 0)
			{
				continue;
			}

			for (uint32_t i = 0; i < frames; ++i)
			{
				std::memcpy(
					dst + (static_cast<size_t>(i) * c_max_channels + slot) * sizeof(T),
					src + (static_cast<size_t>(i) * channels + static_cast<uint32_t>(from)) * sizeof(T),
					sizeof(T));
			}
		}
	}

	inline void pack_grain(uint32_t channels, bool s16, bool std_order, uint32_t frames, const uint8_t* src, uint8_t* dst)
	{
		if (s16)
		{
			pack_samples<uint16_t>(channels, std_order, frames, src, dst);
		}
		else
		{
			pack_samples<uint32_t>(channels, std_order, frames, src, dst);
		}
	}
}
