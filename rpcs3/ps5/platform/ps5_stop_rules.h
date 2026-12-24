// PS5SX3 TB13: the rules of a game's stop on the console that need no console to check (tools/ps5/tests/test-stop-rules-ps5.sh).
//
// When a game is closed (the home menu's "Exit game", the shelf, a fatal error), RPCS3 signals every emulation thread, joins them one after
// the other, and its stop watchdog gives up after about 10 s: "Stopping the emulator took too long: a thread has probably deadlocked", a
// fatal error that ended the title. 0.6% of the TB8 to TB11 sessions ended so. Most of those threads were not stuck but slow, on the
// console's writes (which slow down once a title has written a lot) and on its log (every RPCS3 error line also goes to klog and boot.log,
// about 10 ms each):
//   - the renderer's pipeline workers finished their whole queue before they stopped (fixed in Emu/RSX/VK/VKPipelineCompiler.cpp);
//   - a PPU thread that ends prints its table of failed calls ("Stat: 'sys_fs_unlink' failed ... [x4]"), one error line each: 2056 lines
//     in an NBA 2K13 report, 1125 in a Call of Duty Classic one (error_stats_report below);
//   - a PPU thread in a long write of the game's (a save, a game data install) cannot be interrupted.
// So the watchdog on the console waits longer before it gives up (stop_wait_more_seconds), takes a snapshot of the threads at the first
// mark (the reports had no stack of the thread that did not stop), says so on the screen, and when the stop never comes the title closes
// itself instead of the fatal error: the emulator's own state is half torn down by then, so the shelf cannot come back in this run.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace ps5::stop
{
	// The watchdog's first mark (RPCS3's own, about 10 s after the threads were signalled), then this much more before the title closes.
	constexpr unsigned stop_wait_more_seconds = 25;

	// What the frontend's own wait for a stop (ps5_main.cpp's stop_emulator) allows: both marks and a little more, so that the watchdog
	// decides and the frontend does not declare the emulator stuck before it.
	constexpr unsigned stop_wait_total_seconds = 10 + stop_wait_more_seconds + 5;

	// The exit status of a title that closed itself because the emulator did not stop (ps5::platform::exit_title; the session logger's
	// report counts it with the crashes, cause "stop-deadlock").
	constexpr int stop_timeout_exit_status = 4;

	// True from the moment the emulator's join of its threads has ended until the next stop begins (Emu/System.cpp): what the watchdog's
	// wait above looks at, since a savestate may still be written after the join for as long as it takes.
	extern std::atomic<bool> g_join_ended;

	// The failed calls of a thread that ends that go to the error log (and so to klog and boot.log, ~10 ms a line on the console): the most
	// frequent first. The others go to RPCS3.log only.
	constexpr std::size_t error_stat_error_lines = 16;

	struct error_stats_split
	{
		std::vector<std::pair<std::string, std::size_t>> loud;  // error lines, the most frequent first (ties by text)
		std::vector<std::pair<std::string, std::size_t>> quiet; // RPCS3.log only, in the same order
		std::size_t quiet_calls = 0;                            // the calls the quiet ones counted
	};

	// RPCS3's table of a thread's failed calls (Emu/Cell/ErrorCodes.cpp: the text, the times it failed; the first three of each were logged
	// already, so only those that failed more than 3 times are reported), split as above.
	template <typename Map>
	error_stats_split error_stats_report(const Map& stats, std::size_t max_loud = error_stat_error_lines)
	{
		std::vector<std::pair<std::string, std::size_t>> all;

		for (const auto& [text, count] : stats)
		{
			if (count > 3)
			{
				all.emplace_back(text, static_cast<std::size_t>(count));
			}
		}

		std::sort(all.begin(), all.end(), [](const auto& a, const auto& b)
		{
			return a.second != b.second ? a.second > b.second : a.first < b.first;
		});

		error_stats_split out;

		for (std::size_t i = 0; i < all.size(); i++)
		{
			if (i < max_loud)
			{
				out.loud.push_back(std::move(all[i]));
			}
			else
			{
				out.quiet_calls += all[i].second;
				out.quiet.push_back(std::move(all[i]));
			}
		}

		return out;
	}

	// What the watchdog decides at a check after its first mark: wait on, or close the title. `stopped`: the emulator's join has ended.
	enum class overdue_step
	{
		stopped,   // the stop came after all: the shelf comes back as usual
		wait,      // keep waiting
		close,     // give up: the title closes itself
	};

	inline overdue_step overdue_decision(bool stopped, double seconds_since_first_mark, unsigned wait_more_seconds = stop_wait_more_seconds)
	{
		if (stopped)
		{
			return overdue_step::stopped;
		}

		return seconds_since_first_mark >= wait_more_seconds ? overdue_step::close : overdue_step::wait;
	}
}
