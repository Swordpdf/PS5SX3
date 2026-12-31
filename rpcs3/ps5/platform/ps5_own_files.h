// PS5SX3 (AI-assisted, 2026-12-31): the file of its own that a game missed right before it crashed.
//
// A game whose copy lacks a file mostly does not say so. It goes on with the null pointer it got in place of the file, and all the player sees is
// "Access violation reading location 0x4". 1.0: 66 crash reports of 39 consoles, 20 games, where the same game opens that very file on other
// consoles: a folder that was still being copied (one console sent four such reports in 50 minutes; then the copy was complete, and the game
// ran), a disc copied without some of its files, a download without all of its packages.
//
// So sys_fs.cpp tells this watch which of its own files a game opens and which it does not find, until it has opened more than k_opened_max of
// them (a copy that lacks something the game needs stops within its first few files). When the game crashes within k_near of a miss, ps5_main.cpp
// names the file, in boot.log and on the screen. A game's own files are its disc's when the disc is a folder, and those of the installed game
// when there is no disc. Not a disc image's: an image has all of its disc's files, so what a game does not find there is not on the disc either.
// (1.0: 13 crash reports came right after a miss that running games on other consoles have too, 11 of them of images.)
//
// Header-only: tools/ps5/tests/ownfiles/own_files_test.cpp.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::ownfiles
{
	inline constexpr std::size_t k_opened_max = 5; // different files
	inline constexpr std::chrono::seconds k_near{2};

	class watch
	{
	public:
		using clock = std::chrono::steady_clock;

		// False once the game has opened enough of its files, or for a savestate: nobody needs to look at a path any more.
		bool on() const
		{
			return m_on.load(std::memory_order_relaxed);
		}

		// Before a program's threads run. `on` false: it goes on in the middle (a savestate), its first files were opened long ago.
		void start(bool on)
		{
			std::lock_guard lock(m_mutex);
			m_opened.clear();
			m_missed.clear();
			m_on = on;
		}

		void opened(std::string_view path)
		{
			std::lock_guard lock(m_mutex);

			if (!on() || std::find(m_opened.begin(), m_opened.end(), path) != m_opened.end())
			{
				return;
			}

			m_opened.emplace_back(path);

			if (m_opened.size() > k_opened_max)
			{
				m_on = false;
				m_opened.clear();
				m_missed.clear();
			}
		}

		void missed(std::string_view path, clock::time_point now = clock::now())
		{
			std::lock_guard lock(m_mutex);

			if (on())
			{
				m_missed = path;
				m_when = now;
			}
		}

		// The own file or folder the game looked for last without finding it, when that was within k_near before `now`; else empty.
		std::string just_missed(clock::time_point now = clock::now())
		{
			std::lock_guard lock(m_mutex);
			return m_missed.empty() || now - m_when > k_near ? std::string() : m_missed;
		}

	private:
		std::atomic<bool> m_on{false};
		std::mutex m_mutex;
		std::vector<std::string> m_opened;
		std::string m_missed;
		clock::time_point m_when{};
	};

	inline watch g_watch;

	// A path as the screen shows it: from the disc's or the game's folder on ("PS3_GAME/USRDIR/..." or "NPEB00308/USRDIR/..."), and of a long one
	// the end.
	inline std::string shown(std::string_view path, std::size_t max = 80)
	{
		for (const std::string_view root : {std::string_view("/dev_bdvd/"), std::string_view("/dev_hdd0/game/")})
		{
			if (path.starts_with(root))
			{
				path.remove_prefix(root.size());
				break;
			}
		}

		return path.size() <= max ? std::string(path) : "..." + std::string(path.substr(path.size() - (max - 3)));
	}
}
