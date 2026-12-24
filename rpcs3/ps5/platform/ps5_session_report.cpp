// RPCS3-PS5: the session report uploader, the title's side (see ps5_session_report.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_session_report.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/libc/ps5_entropy.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_sessionlog.h"

extern "C"
{
#include "ps5/session_logger/lg.h"
}

#include <atomic>
#include <chrono>
#include <ctime>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef PS5SX3_LOG_RELAY_URL
// The testers' relay (a Cloudflare Worker; rpcs3's reports start with "RPS5S3 session report", which routes them to the PS5SX3 channel).
#define PS5SX3_LOG_RELAY_URL "https://ps5sx2-logs.ps5sx2.workers.dev/v1/logs"
#endif

namespace ps5::sessionreport
{
	namespace
	{
		std::atomic<bool> s_enabled{true};
		std::atomic<bool> s_started{false};
		std::atomic<long long> s_run_started{0}; // this run's started= in logger-run.txt (TB13.2: a run of the same pid before a restart is not this one)

		std::string root_without_slash()
		{
			std::string root = ps5::paths::root();

			while (root.size() > 1 && root.back() == '/')
			{
				root.pop_back();
			}

			return root;
		}

		bool exists(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0;
		}

		bool write_small(const std::string& path, const std::string& text)
		{
			const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

			if (fd < 0)
			{
				return false;
			}

			::fchmod(fd, 0666);
			const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
			::close(fd);
			return ok;
		}

		// The first time a console reports, a notice says so and how to stop it (the switch file name is the one thing to remember).
		void notice_once()
		{
			const std::string shown = ps5::paths::logs_dir() + "logger-notice-shown.txt";

			if (exists(shown))
			{
				return;
			}

			ps5::platform::notify("PS5SX3: after a run, its log is sent to the testers' Discord channel (no IP or account details).");
			write_small(shown, "shown\n");
		}

		[[noreturn]] void upload_loop()
		{
			// Let the title start first: the first pass is a little while after the start.
			std::this_thread::sleep_for(std::chrono::seconds(20));

			lg_config_init(root_without_slash().c_str(), PS5SX3_LOG_RELAY_URL, 1, static_cast<int>(::getpid()));
			lg_config_set_title_started(s_run_started.load());
			lg_log("the title's reporter starts (relay %s)", g_lg.relay_url[0] ? "set" : "none");

			for (;;)
			{
				// A report is a few seconds of a core's time (reading the logs, the TLS handshake, the upload): never while a game
				// runs. It waits on the shelf (a game session is open from the game's boot to its end).
				while (ps5::sessionlog::g_on.load(std::memory_order_relaxed))
				{
					std::this_thread::sleep_for(std::chrono::seconds(5));
				}

				if (s_enabled.load() && !lg_switch("logger-no-upload"))
				{
					notice_once();
					lg_run_once();
				}

				std::this_thread::sleep_for(std::chrono::minutes(10));
			}
		}
	} // namespace

	void set_enabled(bool enabled)
	{
		s_enabled.store(enabled);
	}

	void begin(const std::string& build)
	{
		unsigned char r[8]{};
		char nonce[17]{};

		if (rpcs3_ps5_random_bytes(r, sizeof(r)) != 0)
		{
			const auto t = static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count());

			for (int i = 0; i < 8; i++)
			{
				r[i] = static_cast<unsigned char>(t >> (i * 8));
			}
		}

		for (int i = 0; i < 8; i++)
		{
			std::snprintf(nonce + i * 2, 3, "%02x", r[i]);
		}

		const int pid = static_cast<int>(::getpid());
		const long long started = static_cast<long long>(std::time(nullptr));

		// build= is one line of printable ASCII (it goes into a report's header).
		std::string clean;

		for (const char c : build)
		{
			clean += (c >= 32 && c < 127) ? c : '?';
		}

		const std::string text = fmt::format("pid=%d\nstarted=%lld\nboot=0\nnonce=%s\nbuild=%s\ntitle=PPSA99303\n", pid, started, nonce, clean);

		if (!write_small(ps5::paths::logs_dir() + "logger-run.txt", text))
		{
			ps5::log::warning("REPORT", "logs/logger-run.txt could not be written: this run will not be reported");
			return;
		}

		s_run_started.store(started);

		// The line the report finds this run's part of boot.log by (lg_report.c).
		ps5::log::info("REPORT", "this run: pid %d, nonce %s, started %lld", pid, nonce, started);
	}

	void start_upload()
	{
		if (s_started.exchange(true))
		{
			return;
		}

		std::thread(upload_loop).detach();
	}
} // namespace ps5::sessionreport
