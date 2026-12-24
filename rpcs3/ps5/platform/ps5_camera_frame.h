#pragma once

// PS5SX3 TB18.4: the picture of the PS5's "Fake" camera (ps5_plain_camera.h): a plain mid-grey frame in the format the game asked for. Plain
// C++ (the host test tools/ps5/tests/camera/camera_frame_test.cpp builds it without RPCS3).
//
// The formats are CellCameraFormat's (Emu/Cell/Modules/cellCamera.h): 0 unknown, 1 JPG, 2 RAW8, 3 YUV422 (Y0 U Y1 V), 4 RAW10, 5 RGBA,
// 6 YUV420, 7 V_Y1_U_Y0. 0x80 in every byte is a mid grey in RAW8 (a Bayer sensor's plain light), in the three YUV ones (luma 128, the
// chroma at its middle: no colour) and RAW10's bytes alike; RGBA gets opaque grey (alpha 0xFF: a game that blends the picture shows it
// whole). A JPG frame gets nothing: a constant fill is no JPEG, and a game decoding one would fail on it.

#include <cstdint>
#include <cstring>

namespace ps5::camera
{
	constexpr int32_t format_jpg = 1;
	constexpr int32_t format_rgba = 5;

	// Writes a grey frame of `format` into `buf` (`size` bytes, the frame size cellCamera gives the handler) and says how many bytes it wrote:
	// `size`, or 0 for a JPG, no buffer or no size.
	inline uint64_t fill_plain_frame(uint8_t* buf, uint64_t size, int32_t format)
	{
		if (!buf || !size || format == format_jpg)
		{
			return 0;
		}

		std::memset(buf, 0x80, static_cast<size_t>(size));

		if (format == format_rgba)
		{
			for (uint64_t i = 3; i < size; i += 4)
			{
				buf[i] = 0xFF;
			}
		}

		return size;
	}
}
