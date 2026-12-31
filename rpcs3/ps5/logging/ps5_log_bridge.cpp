// RPCS3-PS5: RPCS3's own log on the console.
//
// RPCS3's logger (util/logs.cpp) writes RPCS3.log in <root>/logs/ like on the desktop. This listener also sends
// its errors, fatal errors and "always" lines to the platform log, tagged with the channel:
// "[RPCS3-PS5][VK][ERROR] ...", "[RPCS3-PS5][PPU][FATAL] ...". klog shows the fatal ones as they happen; the errors
// are in boot.log alone: a game can log thousands, and each one to klog held its thread for about 10 ms (ps5_log.cpp).
//
// report_fatal_error() is what the core calls on an unrecoverable error (fmt::throw_exception and friends); the
// desktop frontend shows a dialog, the PS5 one logs, notifies and leaves the title.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/logging/ps5_log_repeat.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_sessionlog.h"

#include "util/logs.hpp"
#include "Utilities/Thread.h"
#include "Emu/System.h"
#include "rpcs3_version.h"

#include <memory>
#include <mutex>

namespace
{
	std::mutex s_fatal_mutex;
	std::string s_first_fatal;
	unsigned long long s_runs_stopped = 0; // TB15.3: on_stop's count (ps5_log.h, forget_rpcs3_fatal_at_stop)
	bool s_exit_requested = false; // the game ends itself (ps5_log.h, rpcs3_exit_requested), until the stop

	// boot.log takes this many error lines of one channel a second (RPCS3.log takes more of each kind: util/logs.cpp). The serial port
	// used to hold them to about 100 to 300; boot.log has no size limit while a run lasts. (AI-assisted)
	constexpr std::uint32_t c_errors_per_second = 50;
	constinit ps5::logrepeat::limiter s_error_lines{};

	struct klog_listener final : logs::listener
	{
		void log(u64 stamp, const logs::message& msg, std::string_view prefix, std::string_view text) override
		{
			const logs::level lvl = msg;
			const char* tag = nullptr;

			// RPCS3 logs "Failed to access global config" (or "apply") as fatal when config.yml cannot be written (a read-only config folder on the
			// console), then goes on: the game runs. Counting it as the game's death stopped games that take more than 5 s to flip a
			// frame (Fat Princess, 5 reports of one console). It stays in the log.
			// The same goes for a patch file or the patch configuration that does not parse ("Failed to load patch file", "Failed to load patch
			// config file": a patches/patch.yml, imported_patch.yml or config/patch_config.yml edited by hand, or damaged). The patch engine goes
			// on without that file, and so does the game; four consoles lost a game 5 s after the boot to one such line. With the patch database
			// in every title (game_patches/patch.yml) a bad byte must never end a game.
			const auto only_a_file = [&text](std::string_view what) { return text.find(what) != std::string_view::npos; };
			const bool config_only = lvl == logs::level::fatal && (only_a_file("Failed to access global config") || only_a_file("Failed to apply global config") ||
				only_a_file("Failed to load patch file") || only_a_file("Failed to load patch config file"));

			bool while_closing = false;

			if (lvl == logs::level::fatal && !config_only)
			{
				// The first one only, as its first line: what died, in a form a notification can hold.
				std::lock_guard lock(s_fatal_mutex);
				while_closing = s_exit_requested;

				if (s_first_fatal.empty() && !while_closing)
				{
					// (a crash report starts with a line break)
					std::string_view first = text.substr(std::min(text.find_first_not_of(" \r\n"), text.size()));
					first = first.substr(0, first.find('\n')).substr(0, 110);
					s_first_fatal = fmt::format("[%s] %s", msg->name && *msg->name ? msg->name : "RPCS3", first);
				}
			}

			if (while_closing)
			{
				ps5::log::raw("[RPCS3-PS5][GAME] the game was asked to exit, and its clean-up failed: the error that follows does not count as a crash");
			}

			switch (lvl)
			{
			case logs::level::always: tag = ""; break;
			case logs::level::fatal: tag = "[FATAL]"; break;
			case logs::level::error: tag = "[ERROR]"; break;
			default: return;
			}

			const char* channel = msg->name && *msg->name ? msg->name : "RPCS3";

			if (lvl == logs::level::error)
			{
				const ps5::logrepeat::verdict v = s_error_lines.admit(reinterpret_cast<std::uintptr_t>(&msg), stamp / 1'000'000, c_errors_per_second);

				if (!v.keep)
				{
					return;
				}

				if (v.dropped_before)
				{
					ps5::log::to_file(fmt::format("[RPCS3-PS5][%s]%s %u more of this channel in the seconds before (RPCS3.log has them)", channel, tag, v.dropped_before).c_str());
				}
			}

			std::string line = fmt::format("[RPCS3-PS5][%s]%s ", channel, tag);

			if (!prefix.empty())
			{
				line += prefix;
				line += ": ";
			}

			line += text;

			if (lvl == logs::level::error)
			{
				ps5::log::to_file(line.c_str());
			}
			else
			{
				ps5::log::raw(line.c_str());
			}
		}
	};
}

namespace ps5::log
{
	std::string rpcs3_first_fatal()
	{
		std::lock_guard lock(s_fatal_mutex);
		return s_first_fatal;
	}

	void clear_rpcs3_fatal()
	{
		std::lock_guard lock(s_fatal_mutex);
		s_first_fatal.clear();
		s_exit_requested = false; // (a new start: a game that ended by itself just as it was asked to)
	}

	std::string forget_rpcs3_fatal_at_stop()
	{
		std::lock_guard lock(s_fatal_mutex);
		s_runs_stopped++;
		s_exit_requested = false;
		std::string fatal = std::move(s_first_fatal);
		s_first_fatal.clear();
		return fatal;
	}

	unsigned long long rpcs3_runs_stopped()
	{
		std::lock_guard lock(s_fatal_mutex);
		return s_runs_stopped;
	}

	void rpcs3_exit_requested()
	{
		std::lock_guard lock(s_fatal_mutex);
		s_exit_requested = true;
	}

	// Adds the klog listener to RPCS3's logger (once).
	void attach_rpcs3_logger()
	{
		static const auto s_listener = []()
		{
			auto l = std::make_unique<klog_listener>();
			logs::listener::add(l.get());
			return l;
		}();

		static_cast<void>(s_listener);
	}
}

[[noreturn]] void report_fatal_error(std::string_view text, bool /*is_html*/, bool /*include_help_text*/)
{
	std::string buf(text);

	if (text.find("\nThread id = ") == umax && !thread_ctrl::is_main())
	{
		fmt::append(buf, "\n\nThread id = %u.", thread_ctrl::get_tid());
	}

	if (Emulator::IsAvailable())
	{
		const std::string name = Emu.GetTitleAndTitleID();
		fmt::append(buf, "\nTitle: \"%s\" (emulation is %s)", name.empty() ? "N/A" : name.c_str(), Emu.IsStopped() ? "stopped" : "running");
	}

	fmt::append(buf, "\nBuild: \"%s\"", rpcs3::get_verbose_version());

	// One klog line per line of the report.
	for (usz start = 0; start < buf.size();)
	{
		usz end = buf.find('\n', start);

		if (end == umax)
		{
			end = buf.size();
		}

		if (end > start)
		{
			ps5::log::raw(fmt::format("[RPCS3-PS5][FATAL] %s", std::string_view(buf).substr(start, end - start)).c_str());
		}

		start = end + 1;
	}

	// m79: the game's session log ends on it (ps5/platform/ps5_sessionlog.h).
	ps5::sessionlog::note_fatal(text);

	// PS5SX3: the crash report knows what helps (ps5_crash.cpp). (AI-assisted)
	if (const char* plain = ps5::log::player_text())
	{
		ps5::platform::notify(plain);
		ps5::platform::exit_title(1);
	}

	// The toast says what it was (the report's first line, as far as it fits); logs/boot.log has all of it.
	std::string_view first = std::string_view(text).substr(std::min(std::string_view(text).find_first_not_of(" \r\n"), text.size()));
	first = first.substr(0, first.find('\n')).substr(0, 100);
	std::string toast = fmt::format("RPCS3 stopped: %s (logs/boot.log)", first);

	// PS5SX3: while a saved state is read (from its header until the game runs, on any thread): the name of RPCS3's check tells a player nothing,
	// so the toast says what cannot be used, and what can. Two reasons do not speak against the state: too little memory in one piece, which a
	// fresh start mostly has again (1.0: all 13 states of that kind that were tried once more loaded), and refused executable memory, whose own
	// text (ps5/memory/vm_ps5.cpp) says what helps.
	if (Emulator::IsAvailable() && Emu.DeserialManager() && !first.starts_with("The console refused executable memory"))
	{
		toast = text.find("std::bad_alloc") != umax ? "PS5SX3: not enough memory for this saved state. The state is fine: start PS5SX3 again and load it first"
			: "PS5SX3: this saved state cannot be loaded, so PS5SX3 closed. Start the game from its tile instead";
	}

	ps5::platform::notify(toast);
	ps5::platform::exit_title(1);
}
