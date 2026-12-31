// RPCS3-PS5 (PS5SX3 TB18.1): what a disc carries for its first start, and RPCS3's mark that it went in (see ps5_pkg_disc_data.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_pkg_disc_data.h"
#include "ps5/platform/ps5_pkg_version.h"

#include "Loader/ISO.h"
#include "Utilities/File.h"

namespace ps5::pkg
{
	namespace
	{
		// RPCS3's marks of a disc's first start: dev_hdd0/game/<this>/<ID>_v<APP_VER> (the folder's name starts with a full-width dollar sign, U+FF04,
		// as Emulator::Load and its make_path_verbose at the start write it)
		constexpr const char* k_locks_folder = "\xEF\xBC\x84locks/";

		// The root of a disc folder (with its '/'): the folder when its PS3_GAME is in it, the folder above when it is the PS3_GAME folder itself
		// (the shelf's two layouts of a disc folder, shelf_scan.cpp's disc_folder_of); empty for any other folder.
		std::string disc_root_of(std::string path)
		{
			while (path.size() > 1 && path.back() == '/')
			{
				path.pop_back();
			}

			if (path.empty())
			{
				return {};
			}

			if (fs::is_dir(path + "/PS3_GAME"))
			{
				return path + "/";
			}

			const usz slash = path.find_last_of('/');
			return slash != umax && slash > 0 && path.compare(slash + 1, std::string::npos, "PS3_GAME") == 0 ? path.substr(0, slash + 1) : std::string();
		}
	}

	std::vector<std::string> disc_data_of(const std::string& path, bool image)
	{
		std::vector<std::string> found;

		if (image)
		{
			iso_archive archive(path);

			if (!archive.is_valid())
			{
				return found;
			}

			for (const disc_data_dir dir : k_disc_data_dirs)
			{
				const std::string folder = disc_data_folder(dir);
				const iso_fs_node* node = archive.retrieve(folder);

				if (!node || !node->metadata.is_directory)
				{
					continue;
				}

				for (const auto& child : node->children)
				{
					const std::string package = disc_data_package(dir, child->metadata.name, child->metadata.is_directory);

					if (!package.empty() && (dir == disc_data_dir::insdir || archive.is_file(folder + "/" + package)))
					{
						found.push_back(folder + "/" + package);
					}
				}
			}

			return found;
		}

		const std::string root = disc_root_of(path);

		if (root.empty())
		{
			return found;
		}

		for (const disc_data_dir dir : k_disc_data_dirs)
		{
			const std::string folder = std::string(disc_data_folder(dir)) + "/";

			if (!fs::is_dir(root + folder))
			{
				continue;
			}

			for (const auto& entry : fs::dir(root + folder))
			{
				const std::string package = disc_data_package(dir, entry.name, entry.is_directory);

				if (!package.empty() && (dir == disc_data_dir::insdir || fs::is_file(root + folder + package)))
				{
					found.push_back(folder + package);
				}
			}
		}

		return found;
	}

	bool disc_marked(const std::string& hdd0_game, const std::string& title_id)
	{
		if (title_id.empty() || hdd0_game.empty())
		{
			return false;
		}

		if (fs::is_file(hdd0_game + ".locks/" + title_id))
		{
			return true;
		}

		for (auto&& entry : fs::dir{hdd0_game + k_locks_folder})
		{
			if (names_title_lock(entry.name, title_id))
			{
				return true;
			}
		}

		return false;
	}

	std::string disc_marked_version(const std::string& hdd0_game, const std::string& title_id)
	{
		std::string newest;
		double newest_number = 0;

		if (title_id.empty() || hdd0_game.empty())
		{
			return newest;
		}

		for (auto&& entry : fs::dir{hdd0_game + k_locks_folder})
		{
			const std::string version(title_lock_version(entry.name, title_id));

			if (double number = 0; version_number(version, number) && (newest.empty() || number > newest_number))
			{
				newest = version;
				newest_number = number;
			}
		}

		return newest;
	}
}
