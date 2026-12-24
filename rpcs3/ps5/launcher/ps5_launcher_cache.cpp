// RPCS3-PS5: Clear caches from the launcher (see ps5_launcher_cache.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_cache.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/System.h"
#include "Emu/system_utils.hpp"
#include "Utilities/Thread.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>

namespace ps5::launcher
{
	shelf::cache_places cache_places_now()
	{
		shelf::cache_places p;
		p.caches = rpcs3::utils::get_cache_dir(); // <root>/cache/cache/
		p.root = ps5::paths::cache_dir();         // <root>/cache/
		return p;
	}

	bool any_game_running()
	{
		return !Emu.IsStopped(true);
	}

	std::vector<std::string> cache_ids_of(const shelf::game_entry& game, const std::vector<shelf::game_entry>& library)
	{
		std::vector<std::string> ids;

		if (!game.title_id.empty())
		{
			ids.push_back(game.title_id);
		}

		for (const shelf::game_entry& g : library)
		{
			if (g.key != game.key && !g.title_id.empty() && !game.title.empty() && g.title == game.title &&
				std::find(ids.begin(), ids.end(), g.title_id) == ids.end())
			{
				ids.push_back(g.title_id);
			}
		}

		return ids;
	}

	struct cache_clearer::state
	{
		mutable std::mutex mutex;
		bool working = false;
		bool clearing = false;
		bool have_plan = false;
		shelf::cache_plan plan;
		bool have_result = false;
		shelf::cache_result result;
		shelf::cache_plan result_plan;
		shelf::cache_choice result_choice = shelf::cache_choice::everything;
		shelf::cache_progress progress;
		std::unique_ptr<named_thread<std::function<void()>>> thread;
	};

	cache_clearer::cache_clearer()
		: m(std::make_unique<state>())
	{
	}

	cache_clearer::~cache_clearer()
	{
		m->thread.reset();
	}

	void cache_clearer::plan(std::string key, std::vector<std::string> ids, bool all)
	{
		if (busy())
		{
			return;
		}

		m->thread.reset();

		{
			std::lock_guard lock(m->mutex);
			m->working = true;
			m->have_plan = false;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Launcher caches", [this, key = std::move(key), ids = std::move(ids), all]()
		{
			const auto start = std::chrono::steady_clock::now();
			const shelf::cache_places places = cache_places_now();
			shelf::cache_plan plan = all ? shelf::plan_cache_clear_all(places) : shelf::plan_cache_clear(places, ids);
			plan.key = key;
			std::string id_list;

			for (const std::string& id : plan.ids)
			{
				id_list += (id_list.empty() ? "" : ",") + id;
			}

			ps5::log::info("CACHE", "sizes of %s: shaders %llu, ppu+spu %llu, everything %llu bytes in %zu path(s)%s (%llu unreadable) in %.2f s", all ? "every game's caches" : id_list.c_str(),
				static_cast<unsigned long long>(plan.bytes(shelf::cache_choice::shaders)), static_cast<unsigned long long>(plan.bytes(shelf::cache_choice::code)),
				static_cast<unsigned long long>(plan.bytes(shelf::cache_choice::everything)), plan.paths.size(), all ? " and the debug dumps" : "",
				static_cast<unsigned long long>(plan.unknown(shelf::cache_choice::everything)), std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());

			std::lock_guard lock(m->mutex);
			m->plan = std::move(plan);
			m->have_plan = true;
			m->working = false;
		});
	}

	bool cache_clearer::take_plan(shelf::cache_plan& out)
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

	void cache_clearer::clear(shelf::cache_plan plan, shelf::cache_choice choice)
	{
		if (busy())
		{
			return;
		}

		m->thread.reset();
		m->progress.entries = 0;
		m->progress.bytes = 0;

		{
			std::lock_guard lock(m->mutex);
			m->working = true;
			m->clearing = true;
			m->have_result = false;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Launcher caches", [this, plan = std::move(plan), choice]()
		{
			const auto start = std::chrono::steady_clock::now();
			shelf::cache_result r = shelf::run_cache_clear(plan, choice, cache_places_now(), &m->progress);
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

			for (const std::string& path : r.removed)
			{
				const auto it = std::find_if(plan.paths.begin(), plan.paths.end(), [&](const shelf::cache_path& p) { return p.path == path; });
				ps5::log::info("CACHE", "  removed %s%s", path.c_str(), it == plan.paths.end() ? " (emptied folder)" :
					fmt::format(" (%llu bytes%s)", static_cast<unsigned long long>(it->bytes), it->link ? ", a link: itself only" : "").c_str());
			}

			if (r.done)
			{
				ps5::log::info("CACHE", "cleared %s (%s): %llu bytes freed, %llu file(s), %llu folder(s), %.1f s", plan.all ? "every game's caches" : plan.key.c_str(),
					plan.all ? "everything" : shelf::cache_choice_name(choice), static_cast<unsigned long long>(r.bytes), static_cast<unsigned long long>(r.files),
					static_cast<unsigned long long>(r.folders), seconds);
			}
			else
			{
				ps5::log::warning("CACHE", "clearing %s (%s) stopped at %s: %s (errno %d); %llu bytes freed before it", plan.all ? "every game's caches" : plan.key.c_str(),
					plan.all ? "everything" : shelf::cache_choice_name(choice), r.error_path.c_str(), r.error.c_str(), r.error_number, static_cast<unsigned long long>(r.bytes));
			}

			std::lock_guard lock(m->mutex);
			m->result = std::move(r);
			m->result_plan = plan;
			m->result_choice = choice;
			m->have_result = true;
			m->working = false;
			m->clearing = false;
		});
	}

	bool cache_clearer::busy() const
	{
		std::lock_guard lock(m->mutex);
		return m->working;
	}

	bool cache_clearer::clearing() const
	{
		std::lock_guard lock(m->mutex);
		return m->clearing;
	}

	uint64_t cache_clearer::progress_bytes() const
	{
		return m->progress.bytes.load();
	}

	bool cache_clearer::take_result(shelf::cache_result& out, shelf::cache_plan& plan, shelf::cache_choice& choice)
	{
		std::lock_guard lock(m->mutex);

		if (!m->have_result)
		{
			return false;
		}

		out = std::move(m->result);
		plan = std::move(m->result_plan);
		choice = m->result_choice;
		m->have_result = false;
		return true;
	}
}
