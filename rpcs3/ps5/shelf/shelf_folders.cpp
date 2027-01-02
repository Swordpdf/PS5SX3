// RPCS3-PS5 launcher ("the shelf"): the folders games are looked for in, and the picker's look at the console's storage (see
// shelf_folders.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_folders.h"

#include <algorithm>
#include <cctype>
#include <string_view>

#include <dirent.h>
#include <sys/stat.h>

namespace shelf
{
	namespace
	{
		constexpr size_t k_folders_max = 2000;
		constexpr size_t k_counted_below = 64; // the folders whose own games are counted (one level down)
		constexpr size_t k_checks_max = 300;   // folders asked whether they are a game's, at most (each one or two stat calls)

		bool is_dir(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
		}

		bool is_file(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
		}

		bool ends_with_iso(std::string_view name)
		{
			if (name.size() < 4)
			{
				return false;
			}

			const std::string_view end = name.substr(name.size() - 4);
			return end[0] == '.' && std::tolower(static_cast<unsigned char>(end[1])) == 'i' && std::tolower(static_cast<unsigned char>(end[2])) == 's' &&
				std::tolower(static_cast<unsigned char>(end[3])) == 'o';
		}

		// What the scan takes for a game folder (shelf_scan.cpp's collect): a disc's folder (PS3_GAME) or a game copied out of its package.
		bool is_game_folder(const std::string& folder)
		{
			return is_file(folder + "PS3_GAME/PARAM.SFO") || (is_file(folder + "PARAM.SFO") && is_file(folder + "USRDIR/EBOOT.BIN"));
		}

		// Hidden folders, and the ones a computer's system puts on a drive. (AI-assisted) And the two in /data that the PS5SX3 Helper works with
		// (game_tile.h, helper_main.c): of 556 consoles whose players added a folder with 1.0, 47 added one of these, as they bear PS5SX3's name.
		bool hidden(std::string_view name)
		{
			return name.empty() || name[0] == '.' || name[0] == '$' || name == "System Volume Information" || name == "ps5sx3-game-tiles" ||
				name == "ps5sx3-disc-tile-stage";
		}

		struct entries
		{
			std::vector<std::string> folders;
			int images = 0;
			bool readable = false;
		};

		// A folder's folders and its disc images (`dir` with a trailing '/').
		entries read_folder(const std::string& dir, size_t max_folders)
		{
			entries out;
			DIR* d = ::opendir(dir.c_str());

			if (!d)
			{
				return out;
			}

			out.readable = true;

			while (const dirent* e = ::readdir(d))
			{
				const std::string_view name = e->d_name;

				if (hidden(name))
				{
					continue;
				}

				bool folder = false;
				bool file = false;

#ifdef DT_DIR
				if (e->d_type == DT_DIR)
				{
					folder = true;
				}
				else if (e->d_type == DT_REG)
				{
					file = true;
				}
				else
#endif
				{
					struct stat st{};

					if (::stat((dir + std::string(name)).c_str(), &st) == 0)
					{
						folder = S_ISDIR(st.st_mode);
						file = S_ISREG(st.st_mode);
					}
				}

				if (file && ends_with_iso(name))
				{
					out.images++;
				}
				else if (folder && out.folders.size() < max_folders)
				{
					out.folders.emplace_back(name);
				}
			}

			::closedir(d);
			return out;
		}

		bool less_nocase(const std::string& a, const std::string& b)
		{
			const size_t n = std::min(a.size(), b.size());

			for (size_t i = 0; i < n; i++)
			{
				const int ca = std::tolower(static_cast<unsigned char>(a[i]));
				const int cb = std::tolower(static_cast<unsigned char>(b[i]));

				if (ca != cb)
				{
					return ca < cb;
				}
			}

			return a.size() < b.size() || (a.size() == b.size() && a < b);
		}
	}

	std::string folder_with_slash(std::string path)
	{
		if (path.empty() || path.back() != '/')
		{
			path += '/';
		}

		return path;
	}

	folder_listing look_at(const std::string& dir, const std::string& prefix)
	{
		folder_listing out;

		if (dir.empty())
		{
			// The places that are there.
			if (is_dir(prefix + "/data"))
			{
				out.places.push_back({storage_place::kind::console, "/data"});
			}

			for (int i = 0; i < 8; i++)
			{
				const std::string usb = "/mnt/usb" + std::to_string(i);

				if (is_dir(prefix + usb))
				{
					out.places.push_back({storage_place::kind::usb, usb});
				}
			}

			// TB13.2: /mnt/ext1 is the M.2 SSD; it is extended storage too (the same name on the page).
			for (const char* ext : {"/mnt/ext0", "/mnt/ext1"})
			{
				if (is_dir(prefix + ext))
				{
					out.places.push_back({storage_place::kind::ext, ext});
				}
			}

			return out;
		}

		const std::string real = folder_with_slash(prefix + dir);
		entries here = read_folder(real, k_folders_max);
		out.readable = here.readable;
		out.games = here.images;
		size_t counted = 0;
		size_t checks = 0; // folders asked whether they are a game's: a slow drive is not read through for a count

		const auto game_folder = [&](const std::string& folder)
		{
			if (checks >= k_checks_max)
			{
				out.games_more = true;
				return false;
			}

			checks++;
			return is_game_folder(folder);
		};

		for (const std::string& name : here.folders)
		{
			const std::string folder = real + name + "/";

			if (game_folder(folder))
			{
				out.games++;
			}
			else if (!out.games_more && counted++ < k_counted_below)
			{
				// One level down, as the scan goes (it goes two): its images and game folders.
				const entries below = read_folder(folder, k_folders_max);
				out.games += below.images;

				for (const std::string& sub : below.folders)
				{
					out.games += game_folder(folder + sub + "/") ? 1 : 0;
				}
			}
		}

		std::sort(here.folders.begin(), here.folders.end(), less_nocase);
		out.folders = std::move(here.folders);
		return out;
	}
}
