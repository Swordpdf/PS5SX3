// RPCS3-PS5 (PS5SX3, AI-assisted): the title's own patches and settings for games, kept in memory for when its folder goes away.
//
// With PS5SX3 on a USB drive or in another folder than /data/homebrew, nothing in its folder (/app0) can be read any more after a while on some
// consoles (28 of them in 1.0's reports; what takes the folder away is not known). A game then started without its settings, without its 60 fps patch and
// without the patches it needs to run. So the launcher keeps the patch files, and the settings of the games it finds and of the disc in the drive, while
// they can be read (keep_title_patches() and keep_title_settings(), ps5_launcher.h). Whoever reads such a file opens it here.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Utilities/File.h"

#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace ps5::titlefiles
{
	namespace detail
	{
		struct store
		{
			std::mutex mutex;
			std::map<std::string, std::string> texts; // by path; a text stays as it is once it is in, open() hands out views of it
		};

		inline store& kept()
		{
			static store* const s = new store; // (never destroyed: a game's thread may read while the title ends)
			return *s;
		}
	}

	// Keeps the text of a file (at most 4 MiB), once: true when it is kept, now or since before.
	inline bool keep(const std::string& path)
	{
		detail::store& s = detail::kept();

		if (std::lock_guard lock(s.mutex); s.texts.contains(path))
		{
			return true;
		}

		const fs::file file(path);

		if (!file || file.size() > (4u << 20))
		{
			return false;
		}

		std::string text(file.size(), '\0');

		if (file.read(text.data(), text.size()) != text.size())
		{
			return false; // (its drive went away meanwhile)
		}

		std::lock_guard lock(s.mutex);
		s.texts.emplace(path, std::move(text));
		return true;
	}

	// The file; its kept text when it cannot be opened; else a file that is not open.
	inline fs::file open(const std::string& path)
	{
		if (fs::file file(path); file)
		{
			return file;
		}

		detail::store& s = detail::kept();
		std::lock_guard lock(s.mutex);
		const auto found = s.texts.find(path);
		return found == s.texts.end() ? fs::file() : fs::file(found->second.data(), found->second.size());
	}
}
