// PS5SX3 TB18.1 (AI-assisted): "Input Guard Until DRM Check": a game's pad input held back from its first pad read until its first DRM check,
// for the games ps5.yml's "Input Guard Until DRM Check" lists (title IDs; the title ships the list in ps5-defaults.yml, a person's own key
// replaces it whole, "" turns it off).
//
// Tales of Xillia and Tales of Xillia 2 stop for good on a white or grey screen when a button is pressed while their first logo (Bandai
// Namco's) is shown; a press on the second logo is fine (upstream RPCS3 #12465, open, labelled Regression: the savestates change, #10478;
// RPCS3's LLE libvdec does not help). In the testers' logs (TB1 to TB17.1) the game registers its trophies, reads ID_ENTER_BUTTON_ASSIGN,
// about 7 s later checks its save data a second time (cellSaveDataListAutoLoad) and only then starts reading its pad; in the runs that went
// on, its DLC check (sceNpDrmIsAvailable for /000/TLFILE.EDAT and on; Xillia 2: /101/ and on) came 5.7 to 10.1 s after that save check and
// the game's file reads went on. In the run that stopped, pad-record.txt has Options pressed 0.7 s after the game began to read its pad, and
// the DLC check never came.
//
// So for a listed game, from its first pad read until its first sceNpDrmIsAvailable or sceNpDrmIsAvailable2 call, and at most 15 s from that
// first read, what it reads of its pads (cellPadGetData, cellPadPeriphGetData, cellPadGetDataExtra) is no button pressed and the sticks
// centred: RPCS3's own way of keeping a game's input back while a system dialog closes (cellPad.cpp, ignore_input). The home menu (L1 + R1 +
// touch pad), the shelf and the overlays read the pads themselves (Input/pad_thread.cpp, the overlays' input loop, the pad service): they are
// not held back. A DRM check before the game's first pad read leaves the guard waiting for that read (the check that ends it is the one after
// the logos). A run booted from a savestate is not guarded (the logos are behind it, and no DRM check would come to end the hold); a restart
// from the home menu is a new run, guarded again. The log gets a line when the guard starts and one when it ends, and why.
//
// Plain C++ (no RPCS3 header) for the host test tools/ps5/tests/test-input-guard-ps5.sh; cellPad.cpp and sceNp.cpp reach it through
// ps5_input_guard.cpp (part of rpcs3_emu), and ps5_main.cpp gives it the list.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <string_view>

namespace ps5::input
{
	// The longest the guard holds a game's pad input, from its first pad read, when no DRM check comes.
	constexpr std::uint64_t input_guard_max_ms = 15'000;

	// One game run's guard. The caller keeps one per run and makes the calls one at a time; the times are milliseconds of a steady clock.
	class input_guard
	{
	public:
		enum class phase : std::uint8_t
		{
			off,     // a game that is not guarded (not listed, or booted from a savestate): nothing is held back
			armed,   // a guarded game that has not read its pad yet
			holding, // its pad reads get no input
			ended,   // over (reason() says why): nothing is held back again in this run
		};

		enum class end_reason : std::uint8_t
		{
			none,
			drm_check,  // the game called sceNpDrmIsAvailable or sceNpDrmIsAvailable2
			time_limit, // input_guard_max_ms after its first pad read, without one
		};

		// What a call changed, for the log line the caller writes.
		enum class change : std::uint8_t
		{
			none,
			started,
			ended,
		};

		// A new run of a game: armed when it is guarded (input_guard_wanted), off otherwise.
		void reset(bool guarded, std::uint64_t max_ms = input_guard_max_ms)
		{
			*this = input_guard{};
			m_phase = guarded ? phase::armed : phase::off;
			m_max_ms = max_ms;
		}

		// The game reads the pad of `port` at `now_ms`; `pressed`: a button of that pad is down (only counted). True when the read is to get no
		// input. `what` (if given) says whether this read started the guard or found its time over.
		bool pad_read(std::uint64_t now_ms, unsigned port, bool pressed, change* what = nullptr)
		{
			change c = change::none;

			if (m_phase == phase::armed)
			{
				m_phase = phase::holding;
				m_start_ms = now_ms;
				m_first_port = port;
				c = change::started;
			}
			else if (m_phase == phase::holding && now_ms >= m_start_ms + m_max_ms)
			{
				finish(end_reason::time_limit, m_start_ms + m_max_ms);
				c = change::ended;
			}

			if (what)
			{
				*what = c;
			}

			if (m_phase != phase::holding)
			{
				return false;
			}

			m_held_reads++;

			if (port < 64)
			{
				const std::uint64_t bit = std::uint64_t{1} << port;

				if (pressed && !(m_down_ports & bit))
				{
					m_held_presses++;
				}

				m_down_ports = pressed ? (m_down_ports | bit) : (m_down_ports & ~bit);
			}

			return true;
		}

		// The game calls sceNpDrmIsAvailable or sceNpDrmIsAvailable2 at `now_ms`. While it holds, the guard ends (by its time limit instead when
		// that was over before the check came); before the first pad read the check is counted and the guard stays armed.
		change drm_check(std::uint64_t now_ms)
		{
			if (m_phase == phase::armed)
			{
				m_early_drm_checks++;
				return change::none;
			}

			if (m_phase != phase::holding)
			{
				return change::none;
			}

			if (now_ms >= m_start_ms + m_max_ms)
			{
				finish(end_reason::time_limit, m_start_ms + m_max_ms);
			}
			else
			{
				finish(end_reason::drm_check, now_ms);
			}

			return change::ended;
		}

		phase state() const { return m_phase; }
		end_reason reason() const { return m_reason; }

		// Nothing it does changes again in this run (off, or ended): the caller may stop asking.
		bool settled() const { return m_phase == phase::off || m_phase == phase::ended; }

		std::uint64_t max_ms() const { return m_max_ms; }
		std::uint64_t start_ms() const { return m_start_ms; }
		std::uint64_t end_ms() const { return m_end_ms; }
		unsigned first_port() const { return m_first_port; }

		// The pad reads that got no input, the presses (a button of a port going down) the game did not see, and the DRM checks that came before
		// the first pad read.
		std::uint64_t held_reads() const { return m_held_reads; }
		std::uint64_t held_presses() const { return m_held_presses; }
		std::uint64_t early_drm_checks() const { return m_early_drm_checks; }

	private:
		void finish(end_reason why, std::uint64_t at_ms)
		{
			m_phase = phase::ended;
			m_reason = why;
			m_end_ms = at_ms;
		}

		phase m_phase = phase::off;
		end_reason m_reason = end_reason::none;
		std::uint64_t m_max_ms = input_guard_max_ms;
		std::uint64_t m_start_ms = 0;
		std::uint64_t m_end_ms = 0;
		std::uint64_t m_held_reads = 0;
		std::uint64_t m_held_presses = 0;
		std::uint64_t m_early_drm_checks = 0;
		std::uint64_t m_down_ports = 0; // bit n: port n's pad had a button down at its last read that got no input
		unsigned m_first_port = 0;
	};

	// Whether a run of `title_id` is guarded: a title ps5.yml's "Input Guard Until DRM Check" lists, not booted from a savestate.
	inline bool input_guard_wanted(std::string_view title_id, const std::set<std::string>& titles, bool from_savestate)
	{
		return !from_savestate && !title_id.empty() && titles.count(std::string(title_id)) != 0;
	}

	// The log's lines (after "input guard: "), for the guard's start and end, and for a guarded game booted from a savestate. `function` is the
	// DRM call that ended it.
	inline std::string input_guard_start_text(std::string_view title_id, const input_guard& g)
	{
		return std::string(title_id) + " reads its pad for the first time (port " + std::to_string(g.first_port()) + "): it gets no button pressed and the "
			"sticks centred until its first DRM check (sceNpDrmIsAvailable), " + std::to_string(g.max_ms() / 1000) + " s at the most (ps5.yml's Input Guard "
			"Until DRM Check; the home menu and the overlays still get the pad)";
	}

	inline std::string input_guard_end_text(std::string_view title_id, const input_guard& g, std::string_view function)
	{
		char seconds[32];
		std::snprintf(seconds, sizeof(seconds), "%.1f", static_cast<double>(g.end_ms() - g.start_ms()) / 1000.0);
		std::string text = std::string("ended after ") + seconds + " s: ";

		if (g.reason() == input_guard::end_reason::drm_check)
		{
			text += std::string(title_id) + " checked a DRM licence (" + std::string(function) + ")";
		}
		else
		{
			text += "no DRM check came from " + std::string(title_id) + " in that time (the time limit)";
		}

		text += "; its pad input goes to it again (" + std::to_string(g.held_reads()) + " pad read(s) got no input, " + std::to_string(g.held_presses()) +
			" press(es) held back";

		if (g.early_drm_checks())
		{
			text += "; " + std::to_string(g.early_drm_checks()) + " DRM check(s) came before its first pad read";
		}

		return text + ")";
	}

	inline std::string input_guard_savestate_text(std::string_view title_id)
	{
		return std::string(title_id) + " was booted from a savestate: its pad input is not held back (Input Guard Until DRM Check is for the game's start)";
	}

	// The run stopped at `now_ms` (quit, restart, a crash) while the guard held.
	inline std::string input_guard_stop_text(std::string_view title_id, const input_guard& g, std::uint64_t now_ms)
	{
		char seconds[32];
		std::snprintf(seconds, sizeof(seconds), "%.1f", static_cast<double>(now_ms >= g.start_ms() ? now_ms - g.start_ms() : 0) / 1000.0);
		return std::string(title_id) + " stopped " + seconds + " s after its first pad read, its pad input still held back (" + std::to_string(g.held_reads()) +
			" pad read(s) got no input, " + std::to_string(g.held_presses()) + " press(es) held back)";
	}

	// The guard in a game's run (ps5_input_guard.cpp, part of rpcs3_emu). ps5_main.cpp, at the title's start: the title IDs of ps5.yml's "Input
	// Guard Until DRM Check".
	void set_input_guard_titles(const std::set<std::string>& titles);

	// cellPad.cpp, at each pad read of the game: whether this run's guard may still hold a read (a flag: false for a game it does not guard from
	// its first pad read on, and once the guard ended), and the read itself (true: the game gets no input).
	bool input_guard_may_hold();
	bool input_guard_pad_read(unsigned port, bool pressed);

	// sceNp.cpp: the game calls `function` (sceNpDrmIsAvailable or sceNpDrmIsAvailable2).
	void input_guard_drm_check(const char* function);

	// cellPad.cpp's call: `buttons` are the pad's buttons as the game would get them (anything with an m_pressed: Pad::m_buttons_external).
	template <typename Buttons>
	bool input_guard_hold_read(unsigned port, const Buttons& buttons)
	{
		if (!input_guard_may_hold())
		{
			return false;
		}

		bool pressed = false;

		for (const auto& button : buttons)
		{
			pressed = pressed || button.m_pressed;
		}

		return input_guard_pad_read(port, pressed);
	}
}
