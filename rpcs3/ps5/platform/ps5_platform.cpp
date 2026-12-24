// RPCS3-PS5: the title's frontend services (see ps5_platform.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_tty_log.h"

#include "util/logs.hpp"
#include "Utilities/Thread.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace
{
	struct main_task
	{
		std::function<void()> func;
		atomic_t<u32>* wake_up;
	};

	std::mutex g_tasks_mutex;
	std::deque<main_task> g_tasks;
	atomic_t<bool> g_exit_requested{false};
	atomic_t<u64> g_write_buffer_bytes{0};
	atomic_t<bool> g_plain_sdata{true}; // m78 "SDATA Plain Opens"

	// m69: the stop file (ps5_platform.h, exit_requested): when this run started (a stop file older than that is a leftover), and when
	// it is looked at next (steady clock, nanoseconds; the thread that moves it on does the look).
	const std::time_t g_run_start = std::time(nullptr);
	std::atomic<u64> g_stop_next_check{0};
	std::atomic<bool> g_stop_old_told{false};

	std::vector<std::string> stop_files()
	{
		std::vector<std::string> out;
#ifndef RPCS3_PS5_HOST
		out.emplace_back("/app0/rpcs3/stop.txt");
#endif
		std::string mine = ps5::paths::root() + "/stop.txt";

		if (out.empty() || out.front() != mine)
		{
			out.push_back(std::move(mine));
		}

		return out;
	}

	void poll_stop_file()
	{
		const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		u64 next = g_stop_next_check.load(std::memory_order_relaxed);

		if (now < next || !g_stop_next_check.compare_exchange_strong(next, now + 1'000'000'000ull, std::memory_order_relaxed))
		{
			return;
		}

		for (const std::string& path : stop_files())
		{
			struct stat st{};

			if (::stat(path.c_str(), &st) != 0)
			{
				continue;
			}

			// A second of slack: the PC's clock and the console's are not the same clock, and FTP sets the time it was written.
			const bool fresh = st.st_mtime + 1 >= g_run_start;
			const bool removed = ::unlink(path.c_str()) == 0;

			if (!fresh)
			{
				if (!g_stop_old_told.exchange(true))
				{
					ps5::log::info("PS5", "%s is older than this run (left by an earlier one): ignored%s", path.c_str(), removed ? ", and removed" : " (it could not be removed)");
				}

				continue;
			}

			ps5::log::stage("stop requested by %s (%s): leaving the way the person does", path.c_str(), removed ? "removed" : "it could not be removed");
			g_exit_requested = true;
			return;
		}
	}
}

u64 ps5_write_buffer_bytes()
{
	return g_write_buffer_bytes;
}

bool ps5_plain_sdata()
{
	return g_plain_sdata;
}

namespace ps5::platform
{
	void post_to_main_thread(std::function<void()> func, atomic_t<u32>* wake_up)
	{
		// On the main thread itself the call runs at once, as Qt's default connection does for the desktop
		// frontends: queueing it would leave BlockingCallFromMainThread waiting for the thread that waits.
		if (thread_ctrl::is_main())
		{
			if (func)
			{
				func();
			}

			if (wake_up)
			{
				*wake_up = true;
				wake_up->notify_one();
			}

			return;
		}

		std::lock_guard lock(g_tasks_mutex);
		g_tasks.push_back(main_task{std::move(func), wake_up});
	}

	void run_main_thread_tasks()
	{
		for (;;)
		{
			main_task task;

			{
				std::lock_guard lock(g_tasks_mutex);

				if (g_tasks.empty())
				{
					return;
				}

				task = std::move(g_tasks.front());
				g_tasks.pop_front();
			}

			if (task.func)
			{
				task.func();
			}

			if (task.wake_up)
			{
				*task.wake_up = true;
				task.wake_up->notify_one();
			}
		}
	}

	void notify(std::string_view text)
	{
		static sce_notification_request request;
		static std::mutex request_mutex;

		std::lock_guard lock(request_mutex);
		std::memset(&request, 0, sizeof(request));
		const usz n = std::min<usz>(text.size(), sizeof(request.message) - 1);
		std::memcpy(request.message, text.data(), n);
		request.message[n] = '\0';

		if (const s32 r = sceKernelSendNotificationRequest(0, &request, sizeof(request), 0); r < 0)
		{
			ps5::log::warning("UI", "notification refused: 0x%08x", static_cast<u32>(r));
		}
	}

	bool exit_requested()
	{
		if (!g_exit_requested)
		{
			poll_stop_file();
		}

		return g_exit_requested;
	}

	std::string stop_file_text()
	{
		std::string out;

		for (const std::string& path : stop_files())
		{
			out += (out.empty() ? "" : " or ") + path;
		}

		return out;
	}

	void set_write_buffer_kb(u32 kb)
	{
		g_write_buffer_bytes = static_cast<u64>(kb) * 1024;
	}

	void set_plain_sdata(bool on)
	{
		g_plain_sdata = on;
	}

	void request_exit()
	{
		g_exit_requested = true;
	}

	[[noreturn]] void exit_title(int status)
	{
		ps5::log::stage("leaving the title (status %d)", status);

		// Flush RPCS3's own log to its file, then the platform log.
		logs::listener::sync_all();

		// PS5SX3 TB18: and TTY.log's last lines (ps5_tty_log.h: its own thread writes it), before the session report is made from the files.
		// A fatal error or signal comes here too (report_fatal_error), with the game's threads perhaps still printing: what they queued
		// after the call is not waited for.
		if (!ps5::tty_log::drain(std::chrono::milliseconds(2000)))
		{
			ps5::log::warning("LOG", "TTY.log: the last lines were not all written within 2 s (the console's storage is behind)");
		}

		ps5::log::close_file();

#ifdef RPCS3_PS5_HOST
		// The host harness (tools/ps5/host): a Linux process, which ends with the status.
		std::fflush(nullptr);
		std::_Exit(status);
#endif

		// Returning from main or exit() ends in SIGSYS inside libkernel on this console; the system service ends
		// the title properly. It works asynchronously, so wait here for it.
		const s32 r = sceSystemServiceLoadExec("exit", nullptr);
		ps5::log::info("PS5", "sceSystemServiceLoadExec(\"exit\") returned 0x%08x; waiting for the system to close the title", static_cast<u32>(r));

		for (;;)
		{
			sceKernelUsleep(1000 * 1000);
		}
	}
}
