// RPCS3-PS5 launcher ("the shelf"): a disc image that ends before the disc it holds does (AI-assisted). In 1.0 such an image ended 60 starts on
// 39 consoles; on at least 12 of them it had grown between two lines of the log: it was still being copied. When its EBOOT.BIN is there the game
// starts, and stops or crashes where it reads a file that is not (43 reports on 28 consoles, whose players were not told).
//
// The sizes alone do not tell: after the last file comes padding, which nothing reads. So the image's file table is asked: a file that ends
// past the image's end is missing or cut.
//
// Standard C++ only: shelf_scan.cpp (image_shortage_of) reads the image, with RPCS3's own reader.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace shelf
{
	struct image_shortage
	{
		std::uint64_t have = 0;  // the image's size in bytes
		std::uint64_t need = 0;  // the disc's, by its volume descriptor (0: the image is as long as its disc, or it is no disc image)
		std::uint32_t files = 0; // files of the disc that are missing or cut (0 with a `need`: only padding is missing)
		std::string first;       // the one of them that comes first in the image
	};

	// The size of the ISO 9660 volume whose primary volume descriptor (sector 16) starts with these 136 bytes: its number of blocks at byte 80, the
	// block size at byte 128. 0 when it is none.
	inline std::uint64_t volume_size(const unsigned char (&pvd)[136])
	{
		if (pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0)
		{
			return 0;
		}

		const std::uint64_t blocks = std::uint64_t{pvd[80]} | std::uint64_t{pvd[81]} << 8 | std::uint64_t{pvd[82]} << 16 | std::uint64_t{pvd[83]} << 24;
		const std::uint64_t block_size = std::uint64_t{pvd[128]} | std::uint64_t{pvd[129]} << 8;
		return blocks * (block_size ? block_size : 2048);
	}

	// Adds to `out` the files below the folder `node` (an iso_fs_node of Loader/ISO.h; `dir` its path with a '/' at the end, empty for the root)
	// that end past out.have. `first_at` is where the first one so far starts in the image: UINT64_MAX before the first call.
	template <typename Node>
	void count_missing_files(const Node& node, const std::string& dir, image_shortage& out, std::uint64_t& first_at)
	{
		for (const auto& child : node.children)
		{
			if (!child || child->metadata.name == "." || child->metadata.name == "..")
			{
				continue;
			}

			const std::string path = dir + child->metadata.name;

			if (child->metadata.is_directory)
			{
				// (the disc's own system update: no game reads it)
				if (path != "PS3_UPDATE")
				{
					count_missing_files(*child, path + "/", out, first_at);
				}

				continue;
			}

			for (const auto& extent : child->metadata.extents)
			{
				const std::uint64_t at = extent.start * 2048; // (in sectors)

				if (!extent.size || at + extent.size <= out.have)
				{
					continue;
				}

				out.files++;

				if (at < first_at)
				{
					first_at = at;
					out.first = path;
				}

				break; // (a file of several extents counts once)
			}
		}
	}
}
