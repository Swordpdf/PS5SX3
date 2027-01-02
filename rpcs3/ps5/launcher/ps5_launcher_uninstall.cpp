// RPCS3-PS5: deleting a game from the launcher (see ps5_launcher_uninstall.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_uninstall.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_pkg.h"

#include "Emu/System.h"
#include "Emu/system_utils.hpp"
#include "Utilities/Thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>

namespace ps5::launcher
{
	shelf::uninstall_places uninstall_places_of(const settings& s)
	{
		shelf::uninstall_places p;
		const std::string hdd0 = rpcs3::utils::get_hdd0_dir();
		const std::string& user = Emu.GetUsr();
		const std::string home = hdd0 + "home/" + (user.empty() ? std::string("00000001") : user) + "/"; // the user games run as (as trophy_dir())
		p.hdd0_game = rpcs3::utils::get_hdd0_game_dir();
		p.caches = rpcs3::utils::get_cache_dir();
		p.hdd1_caches = rpcs3::utils::get_hdd1_cache_dir();
		p.savedata = home + "savedata/";
		p.pictures = library_dir() + "art/";
		p.game_dirs = game_folders(s);

		for (const auto& more : {ps3_folders(p.game_dirs), top_folders(p.game_dirs)})
		{
			p.game_dirs.insert(p.game_dirs.end(), more.begin(), more.end());
		}

		// Never deleted, and neither is a folder that holds one: the console's own folders and its drives, RPCS3's root and its folders, the
		// places above, every game folder.
		p.keep = {"/", "/data/", "/mnt/", "/mnt/ext0/", "/mnt/ext1/", "/user/", "/system/", "/system_data/", "/app0/", ps5::paths::root() + "/", ps5::paths::emulator_dir(),
			ps5::paths::config_dir(), ps5::paths::cache_dir(), ps5::paths::logs_dir(), ps5::paths::shaders_dir(), ps5::paths::games_dir(),
			ps5::paths::emulator_dir() + "iso/", ps5::paths::emulator_dir() + "packages/", library_dir(), p.pictures, hdd0, p.hdd0_game, hdd0 + "home/", home,
			p.savedata, rpcs3::utils::get_hdd1_dir(), p.hdd1_caches, p.caches, rpcs3::utils::get_flash_dir()};

		for (int i = 0; i < 8; i++)
		{
			p.keep.push_back("/mnt/usb" + std::to_string(i) + "/");
		}

		// PS5SX3 TB14: the game data folder may be on a drive (<drive>/PS5SX3/dev_hdd0): the folders that hold it are kept too.
		for (std::string up = hdd0.substr(0, hdd0.size() > 1 ? hdd0.size() - 1 : 0); up.size() > 1;)
		{
			up = up.substr(0, up.rfind('/'));

			if (up.size() > 1)
			{
				p.keep.push_back(up + "/");
			}
		}

		p.keep.insert(p.keep.end(), p.game_dirs.begin(), p.game_dirs.end());

		// Nothing in them is deleted: the configuration, the trophies, the licences, the PS3 firmware; (PS5SX3 TB15) and the title's own folder,
		// the app (RPCS3's root, a drive's <drive>/PS5SX3/rpcs3, may be elsewhere: its folders above are kept, and every folder that holds it).
		p.keep_inside = {ps5::paths::config_dir(), home + "trophy/", home + "exdata/", rpcs3::utils::get_flash_dir()};

		if (!ps5::paths::title_folder().empty())
		{
			p.keep_inside.push_back(ps5::paths::title_folder() + "/");
		}

		// PS5SX3 TB18.1: except RPCS3's root in it (the usual layout): its games and dev_hdd0 are deleted again.
		p.root = ps5::paths::root() + "/";
		return p;
	}

	bool game_running(const std::string& title_id)
	{
		return !title_id.empty() && !Emu.IsStopped(true) && Emu.GetTitleID() == title_id;
	}

	std::vector<std::string> removed_package_ids(const shelf::uninstall_plan& plan, const shelf::uninstall_result& result)
	{
		std::vector<std::string> ids;

		for (const shelf::uninstall_path& p : result.removed)
		{
			const bool hdd0_folder = (p.part == shelf::uninstall_part::game && !plan.own_copy) || p.part == shelf::uninstall_part::updates ||
				p.part == shelf::uninstall_part::game_data;

			if (!hdd0_folder)
			{
				continue;
			}

			for (const std::string& id : {plan.title_id, p.path.substr(p.path.find_last_of('/') + 1)})
			{
				if (!id.empty() && std::find(ids.begin(), ids.end(), id) == ids.end())
				{
					ids.push_back(id);
				}
			}
		}

		return ids;
	}

	struct uninstaller::state
	{
		mutable std::mutex mutex;
		std::atomic<bool> cancel{false};
		bool deleting = false;
		bool have_plan = false;
		shelf::uninstall_plan plan;
		bool have_outcome = false;
		outcome done;
		shelf::uninstall_progress progress;
		std::unique_ptr<named_thread<std::function<void()>>> thread;
	};

	uninstaller::uninstaller()
		: m(std::make_unique<state>())
	{
	}

	uninstaller::~uninstaller()
	{
		m->cancel = true;
		m->thread.reset();
	}

	void uninstaller::plan(const shelf::game_entry& game, std::vector<shelf::game_entry> library, shelf::uninstall_places places, bool running)
	{
		if (deleting())
		{
			return;
		}

		// (a plan still being worked out is stopped: its walk looks at the flag between two files)
		m->cancel = true;
		m->thread.reset();
		m->cancel = false;

		{
			std::lock_guard lock(m->mutex);
			m->have_plan = false;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Launcher delete",
			[this, game, library = std::move(library), places = std::move(places), running]()
			{
				const auto start = std::chrono::steady_clock::now();
				shelf::uninstall_plan plan = shelf::plan_uninstall(game, library, places, running, &m->cancel);

				if (m->cancel.load())
				{
					return;
				}

				ps5::log::info("SHELF", "Delete Game page: %s: %zu path(s), %llu bytes in %llu file(s) and folder(s) (saves: %zu, %llu bytes)%s%s%s in %.2f s",
					game.title_id.empty() ? game.key.c_str() : game.title_id.c_str(), plan.paths.size(), static_cast<unsigned long long>(plan.bytes(false)),
					static_cast<unsigned long long>(plan.entries(false)), plan.count(shelf::uninstall_part::saves),
					static_cast<unsigned long long>(plan.bytes_of(shelf::uninstall_part::saves)), plan.shared ? "; another copy shares its updates, caches and saves" : "",
					plan.refused.empty() ? "" : "; refused: ", plan.refused.empty() ? "" : (plan.refused + " " + plan.refused_path).c_str(),
					std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());

				for (const shelf::uninstall_path& p : plan.paths)
				{
					ps5::log::info("SHELF", "  %s%s: %llu bytes, %llu entries", p.path.c_str(), p.link ? " (a link: itself only)" : "",
						static_cast<unsigned long long>(p.bytes), static_cast<unsigned long long>(p.entries));
				}

				std::lock_guard lock(m->mutex);
				m->plan = std::move(plan);
				m->have_plan = true;
			});
	}

	bool uninstaller::take_plan(shelf::uninstall_plan& out)
	{
		std::lock_guard lock(m->mutex);

		if (!m->have_plan)
		{
			return false;
		}

		out = std::move(m->plan);
		m->have_plan = false;
		return true;
	}

	void uninstaller::remove(shelf::uninstall_plan plan, bool with_saves, shelf::uninstall_places places, std::function<bool()> running)
	{
		if (deleting())
		{
			return;
		}

		m->cancel = true;
		m->thread.reset();
		m->cancel = false;
		m->progress.entries = 0;
		m->progress.bytes = 0;

		{
			std::lock_guard lock(m->mutex);
			m->deleting = true;
			m->have_outcome = false;
			m->have_plan = false;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Launcher delete",
			[this, plan = std::move(plan), with_saves, places = std::move(places), running = std::move(running)]()
			{
				const auto start = std::chrono::steady_clock::now();
				outcome o;
				o.result = shelf::run_uninstall(plan, with_saves, places, running, &m->progress);
				o.plan = plan;
				o.with_saves = with_saves;

				// The title's package markers: its game was deleted here, so the files they name that are still there are not installed again
				// by the launcher's pass (they would be: a package whose folder in dev_hdd0 is gone is new again).
				if (const std::vector<std::string> ids = removed_package_ids(plan, o.result); !ids.empty())
				{
					o.markers = ps5::pkg::mark_removed(ids);
				}

				o.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
				std::lock_guard lock(m->mutex);
				m->done = std::move(o);
				m->have_outcome = true;
				m->deleting = false;
			});
	}

	bool uninstaller::deleting() const
	{
		std::lock_guard lock(m->mutex);
		return m->deleting;
	}

	void uninstaller::progress(uint64_t& entries, uint64_t& bytes) const
	{
		entries = m->progress.entries.load();
		bytes = m->progress.bytes.load();
	}

	bool uninstaller::take_outcome(outcome& out)
	{
		std::lock_guard lock(m->mutex);

		if (!m->have_outcome)
		{
			return false;
		}

		out = std::move(m->done);
		m->have_outcome = false;
		return true;
	}
}
