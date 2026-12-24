// PS5SX3 TB18.1 (AI-assisted): the input guard in a game's run (see ps5_input_guard.h). cellPad.cpp asks it at each pad read of the game,
// sceNp.cpp tells it of the game's DRM checks, ps5_main.cpp gives it ps5.yml's list at the title's start. Part of rpcs3_emu.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/input/ps5_input_guard.h"
#include "ps5/logging/ps5_log.h"
#include "Emu/IdManager.h"
#include "Emu/System.h"

#include <atomic>
#include <chrono>
#include <mutex>

LOG_CHANNEL(cellPad);

namespace ps5::input
{
	namespace
	{
		std::mutex s_titles_mutex;
		std::set<std::string> s_titles; // ps5.yml's Input Guard Until DRM Check, under s_titles_mutex

		std::uint64_t steady_ms()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		// boot.log (and klog) as "[RPCS3-PS5][PAD] input guard: ...", and RPCS3's own log with its time, next to the game's calls.
		void write(const std::string& line)
		{
			ps5::log::info("PAD", "input guard: %s", line.c_str());
			cellPad.notice("PS5 input guard: %s", line);
		}
	}

	namespace detail
	{
		// One game run's guard. g_fxo makes one at every boot (a restart in place from the home menu too) and drops it when the run ends. It is
		// made while the boot reads the savestate the run comes from, if there is one: Emu.DeserialManager() is set only then.
		struct input_guard_run
		{
			const bool from_savestate = Emu.DeserialManager() != nullptr;
			std::atomic<bool> settled{false}; // nothing more to do in this run: the game's pad reads and DRM checks go by without the lock
			std::mutex mutex;
			bool decided = false; // under the mutex, as the rest
			std::string title_id;
			input_guard guard;

			input_guard_run() = default;
			input_guard_run(const input_guard_run&) = delete;
			input_guard_run& operator=(const input_guard_run&) = delete;

			// The run's end (its threads are gone): a guard that still held says so, so that every start line has an end.
			~input_guard_run()
			{
				if (guard.state() == input_guard::phase::holding)
				{
					write(input_guard_stop_text(title_id, guard, steady_ms()));
				}
			}
		};
	}

	namespace
	{
		// Under the run's lock: the run's first pad read or DRM check decides whether it is guarded (the title is known by then).
		void decide(detail::input_guard_run& run)
		{
			if (run.decided)
			{
				return;
			}

			run.decided = true;
			run.title_id = Emu.GetTitleID();
			bool listed = false;

			{
				std::lock_guard lock(s_titles_mutex);
				listed = input_guard_wanted(run.title_id, s_titles, false);
			}

			run.guard.reset(listed && !run.from_savestate);

			if (listed && run.from_savestate)
			{
				write(input_guard_savestate_text(run.title_id));
			}
		}

		detail::input_guard_run* unsettled_run()
		{
			detail::input_guard_run* const run = g_fxo->try_get<detail::input_guard_run>();
			return run && !run->settled.load(std::memory_order_acquire) ? run : nullptr;
		}
	}

	void set_input_guard_titles(const std::set<std::string>& titles)
	{
		std::lock_guard lock(s_titles_mutex);
		s_titles = titles;
	}

	bool input_guard_may_hold()
	{
		return unsettled_run() != nullptr;
	}

	bool input_guard_pad_read(unsigned port, bool pressed)
	{
		detail::input_guard_run* const run = unsettled_run();

		if (!run)
		{
			return false;
		}

		std::lock_guard lock(run->mutex);
		decide(*run);
		input_guard::change what = input_guard::change::none;
		const bool hold = run->guard.pad_read(steady_ms(), port, pressed, &what);

		if (what == input_guard::change::started)
		{
			write(input_guard_start_text(run->title_id, run->guard));
		}
		else if (what == input_guard::change::ended)
		{
			write(input_guard_end_text(run->title_id, run->guard, {}));
		}

		if (run->guard.settled())
		{
			run->settled.store(true, std::memory_order_release);
		}

		return hold;
	}

	void input_guard_drm_check(const char* function)
	{
		detail::input_guard_run* const run = unsettled_run();

		if (!run)
		{
			return;
		}

		std::lock_guard lock(run->mutex);
		decide(*run);
		const bool armed = run->guard.state() == input_guard::phase::armed;

		if (run->guard.drm_check(steady_ms()) == input_guard::change::ended)
		{
			write(input_guard_end_text(run->title_id, run->guard, function ? function : "?"));
		}
		else if (armed && run->guard.early_drm_checks() == 1)
		{
			write(run->title_id + " checked a DRM licence (" + (function ? function : "?") + ") before its first pad read: the guard still starts at that read");
		}

		if (run->guard.settled())
		{
			run->settled.store(true, std::memory_order_release);
		}
	}
}
