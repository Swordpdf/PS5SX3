// RPCS3-PS5 (PS5SX3 TB8, AI-assisted): frame generation's "Auto", learned from the testers' logs. On a 60 Hz display frame generation holds
// every game at about 30 real frames a second (60 shown); some games run at a real 59.8 without it (on three consoles or more each, with the same
// or better 1% lows and no more crashes), so for them it halves the real frame rate and adds input lag. At 100 Hz and more it costs nothing
// (at 120 Hz it already gives 60 real frames).
//
// Settings > Display > "Frame generation": Auto (the default while ps5.yml does not set "Frame Generation"), On or Off. Auto is on, except on a
// display below 100 Hz for the games ps5.yml's "Frame Generation Auto Off" lists (the title ships the list in ps5-defaults.yml: made by
// rps5s3-agent/tuning/best_settings.py from the logs, it grows as they show more games; a person's own key replaces it whole). On and Off are
// what they say (On at a display below 100 Hz: the last paragraph here). Nothing here reads a file or knows the console:
// tools/ps5/tests/test-framegen-auto-ps5.sh tests it as it ships.
//
// TB13.2: Auto also decides while the game runs, for every game, on a display below 100 Hz (a tester: PlayStation All-Stars Battle Royale ran at
// half speed, "like x0.5 playback"; Splatterhouse the same with its recommended 60 FPS patch). The logs of 147 games show it: 59.8 real frames a
// second with frame generation off, 29.9 with it on. A game that counts its time in frames (fighting games, a 60 FPS patch's fixed 1/60 s step)
// then runs at half speed, not only at half the frames. So when Auto turned it on:
//   - a frame-rate patch applied to the game (an "fps" row of the recommended patches, or a patch whose name says FPS: "60 FPS", "Unlock FPS")
//     turns it off for the run (frame_rate_patch below; ps5/platform/ps5_patch_defaults.cpp);
//   - a game that frame generation holds at 30 while it would run at 45 or more (RPCS3's frame limiter sleeps half of each frame: the game is
//     ready for its next frame long before frame generation lets it) for 20 s in a row turns it off; a game that then runs at 30 by itself
//     for 30 s in a row gets it back, and then keeps it for the rest of the run (TB14.1: it switched up to five times in a 30 fps game)
//     (native_rate_watch below; rpcs3/Emu/RSX/VK/VKPresent.cpp).
//
// TB18: a game Auto would hold at 30 can never show that it would run at 60 (it is held), and RPCS3's frame limiter's sleep is no measure of it:
// in TB17.x, 357 sessions (163 games) were held at ~30 by Auto on a 60 Hz display; the watch turned frame generation off in 523 sessions, and 200 of
// them found the game at 30 by itself and turned it on again (a 30 fps game whose PPU queues its frames ahead sleeps 80-97% in the limiter), while a
// game that waits for the vblank itself sleeps little and was never let go (Bakugan Battle Brawlers, Rock Band and other games stayed at 30).
// So Auto now starts every game at a display below 100 Hz (not listed, no frame-rate patch) with frame generation OFF and measures the game's own
// frame rate (auto_judge below): 30 s in a row at 30 or less by itself turns it on; 20 s in a row at ~60 (50 or more) turns it off for the run.
// While it is on, a check now and then (60 s, then 120, 240, 480 s of play; sooner when the limiter's sleep hints that the game is ready early or
// when the game misses refreshes with it) turns it off for a few seconds and measures again. The Auto Off list stays (it spares the listed games
// even the first seconds), and so do the frame-rate patch rule, the game's own row and "Frame Generation Off Required".
//
// PS5SX3 TB19: Auto turns frame generation on only from seconds of play (gameplay_second below), never from films, menus, loads or compiles.
// Ratchet & Clank Future: Tools of Destruction's films and menus run at a locked 30 or 60 with RPCS3's RSX thread nearly idle (0.1-0.3 cores); its
// gameplay has the RSX thread at 0.3 cores or more; 20 of its 68 TB13-TB18 sessions without frame generation at 60 Hz had 30 s in a row at 31.5
// fps or less (films, menus, compile stalls). A second is play when the session log's row for it (ps5/platform/ps5_sessionlog.cpp, the CPU of the
// program's threads by kind) has the game running, the RSX thread at 0.3 cores or more, the compilers (shaders, PPU and SPU code) at about none
// (under 0.05 cores), and it is 20 s or more after the game's first frame. A window that is not play and under 50 fps pauses the counts (it
// neither counts toward the 30 s nor starts them again: a game's play before and after a film is the same game, however long the film); one at 50
// or more counts toward the 20 s at ~60 as in TB18. Why not that one too: the testers' sessions say a second at 60 is no film by its RSX load
// (in games at ~60 a quarter of their seconds at 60 have the RSX thread under 0.27 cores; at 30 fps it is busy, about a core, in 92% of the
// seconds), so gating it too only kept Auto measuring longer, into heavy scenes at 30. The judge replayed on the rows of 3489 TB13-TB18 sessions
// without frame generation on a display below 100 Hz (965 consoles, 663 games): sessions of games at a median over 35 fps that Auto turned on
// 103 (74 consoles) with TB18's judge, 152 (116) with both counts gated, 74 (57) with this; seconds such games were held at 30 below their own
// rate 9593, 11995, 6942. The cost: 30 fps games turned on in 796 of 1045 sessions (907 with TB18's), after a median of 179 s (91 s): their
// compile stalls and first 20 s no longer count. Tools of Destruction: none of its sessions turned on wrongly with either judge (TB18's ended
// Auto's part at ~60 in 68 of 72 of them); its Auto Off row stays. Without the session log's thread clocks (Session Log or Session Log Threads
// off) every second is judged, as in TB18.
//
// A person's On at a display below 100 Hz (AI-assisted). It held every game at 30 real frames there, whatever the game could do. In the reports of
// 1.0 that is 13.9% of all play time (5,980 sessions, 1,496 consoles), a third of it in games that run at 50 or more by themselves: on the same
// console, in the same version of the game, 59.8 without it and 29.9 with it (248 pairs), and 6.7 frames of 50 ms or more a minute instead of 2.3.
// So On now lets the game show its own rate first, with the same judge and On's numbers (auto_judge::for_on): on after 20 s in a row under 50
// fps, films and menus too (60 s once the game has held 50 for 20 s); a check after a minute with it, then after 4 and every 8, and sooner when
// the limiter's sleep hints at a faster game, until three hints in a row were wrong; a game at 50 or more keeps its real frames. Unlike Auto it
// takes games between 31.5 and 50 too, and nothing (the Auto Off list, a frame-rate patch, a minute at 60) keeps it off for the run. The games of
// the Auto On list have it for the whole run, and so has any game with a frame limit of 30. This judge replayed on the rows of 309 sessions without
// frame generation, of consoles that had the same game with On too: games at 55 or more lose 1 to 3% of their frames (49% with the old On), games
// under 33 have frame generation in 91 to 94% of their seconds under 50 fps, from about 25 s after the first frame.
// A check is about 6 s without it and no hitch (141 checks in 37 Auto sessions: the longest frame around one 46 ms, elsewhere 49). What the
// switches do to stability is not known: Auto, which makes them, had 1.10 times the crashes and freezes an hour of the old On, which never did, in
// the same games under 33 fps (0.81 to 1.49), and 1.27 times the freezes alone (0.90 to 1.93). And On's first switch comes earlier than Auto's:
// about 25 s after the first frame, not 53.
// At 100 Hz and more On is what it was: games at 57 or more lose nothing with it there (58 pairs: 59.8 without, 59.6 with it).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <string_view>

namespace ps5::launcher
{
	struct framegen_decision
	{
		bool on = true;
		bool auto_may_change = false; // TB13.2: Auto decides in the run (TB18: from off: auto_judge) at a display below 100 Hz
		bool chosen = false; // a person's On; with auto_may_change the run decides with On's numbers (auto_judge::for_on), not Auto's
		std::string reason; // for the log: "Auto: BLUS30902 is one of the games it stays off for at the display's 60 Hz, from the testers' logs (...)"
	};

	// `setting` is the row's value ("auto", "on" or "off"; another word is "auto"), `from_yml` true when it is not the person's choice in Settings
	// but ps5.yml's "Frame Generation", `refresh_hz` the display's refresh rate (0 when it is not known: taken as 60 Hz), `auto_off` the titles of
	// "Frame Generation Auto Off" and `have_list` whether there is such a key at all.
	framegen_decision decide_frame_generation(std::string_view setting, bool from_yml, double refresh_hz, std::string_view title_id,
		const std::set<std::string>& auto_off, bool have_list);

	// PS5SX3 TB17.4 (the owner: "can we have a per game option for framegen?"): the game's own row of Game Settings, "Frame generation"
	// (opt.frame_gen in launcher.txt: "on" or "off"; absent, or another word, is Game default). The game's On or Off wins over Settings >
	// Display, ps5.yml's Frame Generation and Auto with its Auto Off list (below 100 Hz an On waits for the game's own frame rate, as Settings'
	// On does; the run never changes an Off); on Game default the decision is decide_frame_generation's with the rest of the arguments.
	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list);

	// PS5SX3 TB17.7: the games whose frames stop for good with frame generation (ps5.yml's "Frame Generation Off Required", title IDs; the
	// title ships the list in ps5-defaults.yml, a person's own key replaces it whole): off for them whatever the game's own row, Settings >
	// Display, ps5.yml's Frame Generation or Auto say, and the run never turns it on. Frostbite 2 and 3 games (Battlefield 3 and Hardline,
	// Army of TWO The Devil's Cartel, Medal of Honor Warfighter, Need for Speed Rivals) wait at a load for GCM label 67 (the RSX's
	// "semaphore_acquire has timed out" at 0x?0300430, expected 6, value 5, 0 changes), in the testers' reports only with frame generation
	// on: 26 reports with that time-out in TB3-TB17.4, all in sessions started with it on, none in the 30 Frostbite sessions started with it
	// off. Other games: the decision above.
	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list, const std::set<std::string>& off_required);

	// PS5SX3 TB18: the games frame generation runs at half speed on a display below 100 Hz (ps5.yml's "Frame Generation Off Required Below
	// 100 Hz", title IDs; the title ships the list in ps5-defaults.yml, a person's own key replaces it whole): games that run at 60 without it
	// and count their time in frames, so frame generation's hold at 30 real frames (two presents for each at 59.94 Hz) halves the game's speed,
	// not only its frames. PlayStation All-Stars Battle Royale (the testers' reports TB3-TB17.4, sessions of a minute or more): a median of
	// 29.9 real fps with it at 59.94 Hz (59 sessions on 20 consoles), 59.8 without it (52 sessions on 23); a TB17.4 tester: "x0.5 playback".
	// Auto already leaves it off for them (Frame Generation Auto Off); this list is for an On chosen for every game (Settings > Display,
	// ps5.yml's Frame Generation: after TB13.2 still 29.9 in 3 sessions on 2 consoles) and the game's own On: below 100 Hz it is off for them
	// whatever is chosen, and the run never turns it on. At 100 Hz and more they keep 60 real frames with it (a median of 59.8 in 9 sessions
	// on 5 consoles at 119.88 Hz): the decisions above.
	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list, const std::set<std::string>& off_required,
		const std::set<std::string>& off_below_100hz);

	// PS5SX3 TB20 (AI-assisted, the owner: "fg on for gow a"): the games Auto keeps frame generation on for at any display rate (ps5.yml's
	// "Frame Generation Auto On", title IDs; the title ships it in ps5-defaults.yml, a person's own key replaces it whole), and the run never
	// turns it off for them: neither the judge (auto_judge) nor a frame-rate patch (frame_rate_patch). God of War: Ascension, whose 1.12 runs
	// RPCS3's Unlock FPS with a 60 cap: a frame-rate patch otherwise ends Auto's part with it off at a display below 100 Hz. Only Auto's own
	// decision changes: the game's own row, Settings > Display's On or Off and ps5.yml's Frame Generation still win, and "Frame Generation Off
	// Required" (and below 100 Hz the Below 100 Hz and Auto Off lists) still go first. A person's On stays on for the whole run for them too: that is
	// why the title lists Blur and Need for Speed ProStreet here (Auto leaves it off for them below 100 Hz all the same: its Auto Off list).
	framegen_decision decide_game_frame_generation(std::string_view game_choice, std::string_view setting, bool from_yml, double refresh_hz,
		std::string_view title_id, const std::set<std::string>& auto_off, bool have_list, const std::set<std::string>& off_required,
		const std::set<std::string>& off_below_100hz, const std::set<std::string>& auto_on);

	// The method a person chose: the game's own row "Frame generation method" (opt.frame_gen_method: "fsr3", "mihawkgen" or "lossless"; absent or
	// another word: Game default), else Settings > Display's row (`setting`, empty while it is not set), else ps5.yml's Frame Generation Method
	// (`yml`, empty while it is not set), else FSR3. `source` says which, for the log. (The clean-licence build, 2026-12-03: FSR3 is the only method
	// and the rows are gone; the launcher reports a choice an earlier build saved that is not FSR3.)
	struct framegen_method_decision
	{
		std::string method; // "fsr3", "mihawkgen" or "lossless" (Settings' or ps5.yml's word as it is)
		std::string source; // "the game's own choice in Game Settings", "Settings > Display", "ps5.yml's Frame Generation Method", "the default"
	};

	framegen_method_decision decide_frame_generation_method(std::string_view game_choice, std::string_view setting, std::string_view yml);

	// "BLUS30902 BLES01702, NPEB01140" -> the title IDs (separated by spaces or commas; anything that is not a title ID, nine letters and
	// digits, is left out and counted in `ignored`).
	std::set<std::string> parse_title_list(std::string_view text, size_t* ignored = nullptr);

	// TB13.2: whether an applied patch makes the game run at 60 fps or more (or count its time other than in frames held at 30): a row of the
	// recommended patches of the kind "fps" (`kind`, empty for a patch that is not one of them: 902 rows, 692 title IDs), or a patch whose name
	// says FPS ("60 FPS", "Unlock FPS", "Variable FPS", "Full 60FPS"), unless it says 30 ("Lock 30 FPS").
	inline bool frame_rate_patch(std::string_view kind, std::string_view name)
	{
		if (kind == "fps")
		{
			return true;
		}

		std::string low;
		low.reserve(name.size());

		for (const char c : name)
		{
			low += (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
		}

		if (low.find("30 fps") != std::string::npos || low.find("30fps") != std::string::npos)
		{
			return false;
		}

		return low.find("fps") != std::string::npos || low.find("frame rate") != std::string::npos || low.find("framerate") != std::string::npos;
	}

	// PS5SX3 TB18: whether RPCS3's "Second Frame Limit" holds a value frame generation sets while it runs: its latency hold
	// (rpcs3/Emu/RSX/VK/VKPresent.cpp, m74), the display's rate over the presents a game frame brings, less 0.05 fps (29.92 at 59.94 Hz;
	// 59.89, 39.91 or 29.92 at 119.88 Hz). Frame generation puts the game's own value back when it goes off, but a save of the game's
	// configuration while it held the game kept its value: until TB13 the home menu's Save wrote every setting into config_<ID>.yml (and
	// TB13's save of the changes alone still writes this one while it is on). From then on the game ran at 29.92 fps with frame generation
	// off too. A TB17.4 tester: PlayStation All-Stars Battle Royale at 29.9 fps and half speed in every session since TB3, frame generation
	// on or off, its config_BCUS98472.yml saved in TB3 with "Second Frame Limit: 29.919999999999998"; in the testers' reports TB3-TB11.1
	// three more consoles ran the game with the same value (one of them at 29.9 with frame generation off too). Nothing on the console sets the key
	// otherwise (the home menu has no row for it; no configuration the title ships or takes from the RPCS3 wiki names it): the boot leaves
	// such a value out (ps5_emu_fixups.cpp). Display rates are VideoOut's (mHz / 1000), the presents 2 to 4 (Frame Generation Multiplier).
	inline bool framegen_hold_limit(double limit)
	{
		if (!(limit > 0.0))
		{
			return false;
		}

		for (const double hz : {59.94, 60.0, 50.0, 119.88, 120.0, 100.0})
		{
			for (const double presents : {2.0, 3.0, 4.0})
			{
				if (std::abs(limit - (hz / presents - 0.05)) < 1e-6)
				{
					return true;
				}
			}
		}

		return false;
	}

	// TB13.2: the run-time part of Auto. Fed at each of the game's frames (its flip) with the time since the one before and the time RPCS3's frame
	// limiter slept before it (the hold that frame generation puts on the game: RSXThread.cpp, ps5::latency::take_limiter_wait_us), and whether
	// frame generation is on (`held`). Counted in windows of 2 s; a window under 20 frames a second (a load, a pause) counts for nothing either way.
	//   held:     a window where the game would run at `faster_fps` or more (its frames / the time it did not sleep in the limiter) counts; 20 s of
	//             them in a row: would_run_faster (Auto turns frame generation off).
	//   not held: a window at `slow_fps` or less (a game at 30 by itself) counts; 30 s of them in a row: runs_at_30 (Auto turns it on again).
	// Any other window starts the count again, and so does a change of `held`.
	// TB18: only auto_judge's hint now (held, 10 s): a reason to check sooner, not a verdict (see the top of this file).
	struct native_rate_watch
	{
		enum class verdict
		{
			none,
			would_run_faster,
			runs_at_30,
		};

		double window_s = 2.0;
		double off_after_s = 20.0;
		double on_after_s = 30.0;
		double faster_fps = 45.0;
		double slow_fps = 31.5;
		double busy_fps_floor = 20.0;

		double win_s = 0.0;
		double win_wait_s = 0.0;
		unsigned win_frames = 0;
		double run_s = 0.0;
		bool was_held = false;

		void reset()
		{
			win_s = win_wait_s = run_s = 0.0;
			win_frames = 0;
		}

		verdict add(double dt_ms, double waited_ms, bool held)
		{
			if (held != was_held)
			{
				was_held = held;
				reset();
			}

			// a frame after a pause (a load, the home menu) is no frame of a running game
			if (!(dt_ms > 0.0) || dt_ms > 250.0)
			{
				return verdict::none;
			}

			win_s += dt_ms / 1000.0;
			win_wait_s += std::min(std::max(waited_ms, 0.0), dt_ms) / 1000.0;
			win_frames++;

			if (win_s < window_s)
			{
				return verdict::none;
			}

			const double rate = win_frames / win_s;
			const double busy = win_s - win_wait_s;
			const double would = busy > 0.0 ? win_frames / busy : 1e9;
			const double length = win_s;
			win_s = win_wait_s = 0.0;
			win_frames = 0;

			if (rate < busy_fps_floor)
			{
				return verdict::none;
			}

			const bool counts = held ? would >= faster_fps : rate <= slow_fps;

			if (!counts)
			{
				run_s = 0.0;
				return verdict::none;
			}

			run_s += length;

			if (run_s + 1e-9 >= (held ? off_after_s : on_after_s))
			{
				run_s = 0.0;
				return held ? verdict::would_run_faster : verdict::runs_at_30;
			}

			return verdict::none;
		}
	};

	// PS5SX3 TB19: what a second of the game is to Auto's judge (see the top of this file). The session log decides it from its row for the second
	// (ps5::sessionlog::g_last_second; ps5/platform/ps5_sessionlog.cpp) and the renderer passes it to auto_judge::add with each flip.
	enum class second_kind : unsigned char
	{
		unknown,  // no thread clocks (Session Log or Session Log Threads off): judged, as in TB18
		gameplay, // judged
		other,    // a film, a menu, a load, a compile, the first 20 s after the first frame: under 50 fps it neither counts nor breaks a count
	};

	struct gameplay_rule
	{
		double rsx_cores = 0.3;            // RPCS3's RSX thread(s): Tools of Destruction's films and menus 0.1-0.3, its gameplay 0.3 or more
		double compile_cores = 0.05;       // shader, PPU and SPU compilers: about none
		double after_first_frame_s = 20.0; // intros, logos, the first load
	};

	// `running`: the session's state for the second is "running" (not paused, loading or compiling); `since_first_frame_s`: from the game's first
	// frame to the start of the second (below 0 before it); `cpu_rsx` and `cpu_compile`: the cores the RSX and the compiler threads took in it.
	inline second_kind gameplay_second(bool running, double since_first_frame_s, double cpu_rsx, double cpu_compile, const gameplay_rule& r = {})
	{
		return running && since_first_frame_s >= r.after_first_frame_s && cpu_rsx >= r.rsx_cores && cpu_compile < r.compile_cores ?
			second_kind::gameplay : second_kind::other;
	}

	// TB18: Auto's part in the run at a display below 100 Hz, from the game's first frame (rpcs3/Emu/RSX/VK/VKPresent.cpp feeds it at each of the
	// game's flips: the time since the one before, the time RPCS3's frame limiter slept before it, and `capped`: a frame limit holds the game at 30
	// with or without frame generation, so it costs nothing). Counted in windows of 2 s of the game's own frames; a window under 20 frames a second
	// (a load, a pause, the home menu) counts for nothing and breaks no count.
	//   measuring (frame generation off; every run starts here): 30 s in a row at 31.5 fps or less (a game at 30 by itself): on (at once when
	//     `capped`); 20 s in a row at 50 or more (a game at ~60): off for the rest of the run (Auto's part ends); a window in between breaks both.
	//   on: a check after 60 s of play with it (then 120, 240, 480 and every 480 s: each check that finds the game at 30 doubles the wait), or
	//     sooner, not before 20 s with it (40, 80, ... likewise), when the limiter's sleep says the game would run at 45 or more for 10 s
	//     (native_rate_watch, the hint) or the game misses the display's refreshes with it (10 s in a row at 28.5 or less: frames of three
	//     refreshes, not two). None while `capped`. A check costs about 6 s without it (the display keeps its swapchain through it: VKPresent.cpp).
	//   checking (frame generation off): the first window left out (the switch), the next 2 (4 s) measured: over 31.5 fps: measuring again (the
	//     seconds at 50 or more count toward the 20 s); 31.5 or less: on again, except after missed refreshes when the game ran a steady 29 or more
	//     by itself, 1 fps or more above its rate with it: off for the run (frame generation's pacing costs this game frames).
	// The data behind the numbers (TB17.x, sessions without frame generation of at least 2 minutes): of 81 sessions of games at a median of 55 fps
	// or more, 7 had 20 s in a row at 30 or less (an intro film, a cut scene), 5 had 30 s; of 34 sessions of games at 30, 4 had 10 s in a row at
	// 50 or more (menus), 2 had 20 s.
	// PS5SX3 TB19: `kind` (second_kind above, the session log's word on the last second: it reaches the judge a second late, so a window counts
	// as play only when all of its frames came with gameplay): a window under 50 fps with a frame of a second that is not gameplay is left out
	// while measuring and checking: it neither counts toward the 30 s nor starts a count again (a pause, not a reset), however long such a stretch
	// lasts (a 5-minute film): the counts go on with the next play. A window at 50 or more counts as in TB18, play or not (see the top of this
	// file). A step's `left_out` says how many seconds were left out inside the count behind it. The `on` phase (its schedule, the hint, missed
	// refreshes) and a frame limit of 30 do not look at it: a check only switches frame generation off for a few seconds to measure.
	// A person's On at a display below 100 Hz is judged with other numbers: for_on() below.
	struct auto_judge
	{
		enum class phase
		{
			measuring,
			on,
			checking,
			off_for_run,
		};

		enum class action
		{
			none,
			turn_on,
			turn_off,
			end_off, // off for the rest of the run: Auto's part ends
		};

		enum class why
		{
			none,
			runs_at_30,       // measuring -> on: 30 or less by itself
			capped_at_30,     // measuring -> on: a frame limit of 30
			runs_at_60,       // measuring -> off for the run: ~60 by itself
			check_due,        // on -> checking: the schedule
			check_hint,       // on -> checking: the limiter's sleep
			check_missed,     // on -> checking: frames missed the display's refreshes with it
			check_30,         // checking -> on: 30 or less by itself
			check_faster,     // checking -> measuring: faster by itself (frame generation stays off)
			check_missed_off, // checking -> off for the run: a steady 30 by itself, fewer frames with it
		};

		struct step
		{
			action act = action::none;
			why reason = why::none;
			double rate = 0.0;    // the game's frames a second behind the decision (by itself; with it for check_missed and check_hint)
			double with_fg = 0.0; // check_missed_off: its rate with frame generation
			double seconds = 0.0; // how long that lasted (s of play)
			double next_s = 0.0;  // turn_on: the next scheduled check, in s of play with it
			double left_out = 0.0; // PS5SX3 TB19: s of other seconds (films, menus, loads, compiles) inside that count, left out
		};

		double window_s = 2.0;
		double floor_fps = 20.0;
		double slow_fps = 31.5;
		double fast_fps = 50.0;
		double on_after_s = 30.0;
		double sixty_after_s = 20.0;
		double first_check_s = 60.0;
		double max_check_s = 480.0;
		double early_check_s = 20.0;
		double hint_after_s = 10.0;
		double missed_fps = 28.5;
		double missed_after_s = 10.0;
		double steady_fps = 29.0;
		unsigned check_windows = 2;
		double check_growth = 2.0; // the wait for the next check, after one that found the game slow: this many times the last
		bool ends_at_60 = true;    // ~60 by itself ends it for the run (Auto); false: the first time is said (action::none, why::runs_at_60), it goes on
		double on_again_after_s = 30.0; // then: how long it must be slow in a row once it has held ~60
		unsigned hint_tries = ~0u; // this many hints in a row that found the game slow: the hint is not listened to any more

		phase ph = phase::measuring;

		// A person's On at a display below 100 Hz (the last paragraph at the top of this file). There is no rate in between (under 50 is slow, 50 or
		// more is not), every second counts (the caller passes second_kind::unknown) and a game under 20 fps gets it too. No check on missed
		// refreshes (a game under 30 has them all the time). The hint until it was wrong three times in a row: in 1.0 it freed 35 of the 44 Auto
		// sessions of games at 50 or more in which frame generation had come on, 34 of them by its third try; in 124 of games at 30 it asked for
		// 395 checks and was wrong every time.
		static auto_judge for_on()
		{
			auto_judge j;
			j.floor_fps = 5.0;
			j.slow_fps = j.fast_fps;
			j.on_after_s = 20.0;
			j.on_again_after_s = 60.0;
			j.check_growth = 4.0;
			j.hint_tries = 3;
			j.missed_after_s = 1e9;
			j.ends_at_60 = false;
			return j;
		}

		phase state() const
		{
			return ph;
		}

		// Measuring: how long the game must be slow in a row for frame generation to come on.
		double on_after() const
		{
			return said_60 ? on_again_after_s : on_after_s;
		}

		step add(double dt_ms, double waited_ms, bool capped, second_kind kind = second_kind::unknown)
		{
			step out;

			if (ph == phase::off_for_run)
			{
				return out;
			}

			if (!started)
			{
				started = true;
				check_gap = first_check_s;
				early_gap = early_check_s;
				hint = {};
				hint.off_after_s = hint_after_s;
			}

			// a frame after a pause (a load, the home menu) is no frame of a running game
			if (!(dt_ms > 0.0) || dt_ms > 250.0)
			{
				return out;
			}

			if (ph == phase::on && !capped && wrong_hints < hint_tries && hint.add(dt_ms, waited_ms, true) == native_rate_watch::verdict::would_run_faster)
			{
				hinted = true;
			}

			win_s += dt_ms / 1000.0;
			win_frames++;
			win_other = win_other || kind == second_kind::other;

			if (win_s < window_s)
			{
				return out;
			}

			const double len = win_s;
			const double frames = win_frames;
			const double rate = frames / len;
			const bool judged = !win_other;
			win_s = 0.0;
			win_frames = 0;
			win_other = false;

			if (rate < floor_fps)
			{
				return out;
			}

			// PS5SX3 TB19: not gameplay, under 50 fps: paused (the counts stay as they are)
			if (!judged && rate < fast_fps && !(ph == phase::measuring && capped) && (ph == phase::measuring || (ph == phase::checking && !skip)))
			{
				left_out_s += (slow_s > 0.0 || fast_s > 0.0 || ph == phase::checking) ? len : 0.0;
				return out;
			}

			switch (ph)
			{
			case phase::measuring:
			{
				if (capped)
				{
					enter_on();
					return {action::turn_on, why::capped_at_30, rate, 0.0, 0.0, check_gap};
				}

				if (rate >= fast_fps)
				{
					if (fast_s <= 0.0)
					{
						left_out_s = 0.0; // a new count
					}

					fast_s += len;
					fast_frames += frames;
					slow_s = slow_frames = 0.0;

					if (fast_s + 1e-9 >= sixty_after_s && (ends_at_60 || !said_60))
					{
						said_60 = true;
						ph = ends_at_60 ? phase::off_for_run : ph;
						return {ends_at_60 ? action::end_off : action::none, why::runs_at_60, fast_frames / fast_s, 0.0, fast_s, 0.0, left_out_s};
					}
				}
				else if (rate <= slow_fps)
				{
					if (slow_s <= 0.0)
					{
						left_out_s = 0.0;
					}

					slow_s += len;
					slow_frames += frames;
					fast_s = fast_frames = 0.0;

					if (slow_s + 1e-9 >= on_after())
					{
						const step s{action::turn_on, why::runs_at_30, slow_frames / slow_s, 0.0, slow_s, check_gap, left_out_s};
						enter_on();
						return s;
					}
				}
				else
				{
					slow_s = slow_frames = fast_s = fast_frames = 0.0;
					left_out_s = 0.0;
				}

				return out;
			}
			case phase::on:
			{
				if (capped)
				{
					// a frame limit of 30: nothing to gain without it; nothing counts toward a check
					missed_s = missed_frames = 0.0;
					hinted = false;
					return out;
				}

				on_s += len;

				if (rate <= missed_fps)
				{
					missed_s += len;
					missed_frames += frames;
				}
				else
				{
					missed_s = missed_frames = 0.0;
				}

				why trigger = why::none;
				double seen = rate;

				if (missed_s + 1e-9 >= missed_after_s && on_s + 1e-9 >= early_gap)
				{
					trigger = why::check_missed;
					seen = missed_frames / missed_s;
				}
				else if (hinted && on_s + 1e-9 >= early_gap)
				{
					trigger = why::check_hint;
				}
				else if (on_s + 1e-9 >= check_gap)
				{
					trigger = why::check_due;
				}

				hinted = false;

				if (trigger == why::none)
				{
					return out;
				}

				ph = phase::checking;
				checking_for = trigger;
				rate_with = seen;
				skip = 1;
				chk_n = 0;
				chk_s = chk_frames = 0.0;
				left_out_s = 0.0;
				return {action::turn_off, trigger, seen, 0.0, trigger == why::check_missed ? missed_s : on_s, 0.0};
			}
			case phase::checking:
			{
				if (skip)
				{
					skip--;
					return out;
				}

				chk_s += len;
				chk_frames += frames;

				if (++chk_n < check_windows)
				{
					return out;
				}

				const double r = chk_frames / chk_s;

				if (r > slow_fps)
				{
					ph = phase::measuring;
					wrong_hints = 0;
					slow_s = slow_frames = 0.0;
					fast_s = r >= fast_fps ? chk_s : 0.0;
					fast_frames = r >= fast_fps ? chk_frames : 0.0;
					const double left = left_out_s;
					left_out_s = fast_s > 0.0 ? left_out_s : 0.0;

					if (ends_at_60 && fast_s > 0.0 && fast_s + 1e-9 >= sixty_after_s)
					{
						ph = phase::off_for_run;
						return {action::end_off, why::runs_at_60, r, 0.0, fast_s, 0.0, left};
					}

					return {action::none, why::check_faster, r, 0.0, chk_s, 0.0, left};
				}

				if (checking_for == why::check_missed && r >= steady_fps && r >= rate_with + 1.0)
				{
					ph = phase::off_for_run;
					return {action::end_off, why::check_missed_off, r, rate_with, chk_s, 0.0, left_out_s};
				}

				check_gap = std::min(check_gap * check_growth, max_check_s);
				early_gap = std::min(early_gap * 2.0, max_check_s);
				wrong_hints += checking_for == why::check_hint;
				const double left = left_out_s;
				enter_on();
				return {action::turn_on, why::check_30, r, 0.0, chk_s, check_gap, left};
			}
			case phase::off_for_run:
				break;
			}

			return out;
		}

	private:
		bool started = false;
		bool said_60 = false;
		unsigned wrong_hints = 0; // the checks in a row that a hint asked for and that found the game slow
		double win_s = 0.0;
		unsigned win_frames = 0;
		bool win_other = false;  // PS5SX3 TB19: a frame of the window fell in a second that is not gameplay
		double left_out_s = 0.0; // PS5SX3 TB19: s left out inside the count (measuring) or the check
		double slow_s = 0.0, slow_frames = 0.0, fast_s = 0.0, fast_frames = 0.0;
		double on_s = 0.0, missed_s = 0.0, missed_frames = 0.0;
		double check_gap = 60.0, early_gap = 20.0;
		bool hinted = false;
		native_rate_watch hint;
		why checking_for = why::none;
		double rate_with = 0.0;
		unsigned skip = 0, chk_n = 0;
		double chk_s = 0.0, chk_frames = 0.0;

		void enter_on()
		{
			ph = phase::on;
			left_out_s = 0.0;
			on_s = missed_s = missed_frames = 0.0;
			slow_s = slow_frames = fast_s = fast_frames = 0.0;
			hinted = false;
			hint.reset();
		}
	};
}
