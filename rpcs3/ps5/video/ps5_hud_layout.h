// RPCS3-PS5: the parts of the HUD (the FPS and RES counter in every game, video/ps5_hud.cpp and Emu/RSX/Overlays/overlay_perf_metrics.cpp) that
// need nothing of RPCS3, so that a host test (tools/ps5/tests/test-hud-ps5.sh) checks the code that ships: the counter's FPS line.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdio>
#include <string>

namespace ps5::hud
{
	// The developer's switch: an empty file <root>/logs/hud-off takes the counter's forcing away (A/B cost runs, clean footage).
	// Read when a game's RSX thread starts. It is in no tester text, no ps5.yml and no shelf option: the owner wants the HUD "at all times".
	inline constexpr const char* k_off_file = "hud-off";

	// The frame generation presents more often than the game flips (a game at 30 fps shows 60), and the overlay counts presents. The game's
	// own rate (its flips, which the session log counts too) stands beside the FPS when the two differ by a quarter and a frame; a negative
	// game_fps is "not known yet" (the first window).
	inline bool shows_game_rate(double fps, double game_fps)
	{
		return game_fps >= 0.0 && fps > game_fps * 1.25 + 1.0;
	}

	// "FPS : 59.94", or "FPS : 59.94 (game 29.97)".
	inline std::string fps_line(double fps, double game_fps)
	{
		char text[96];

		if (shows_game_rate(fps, game_fps))
		{
			std::snprintf(text, sizeof(text), "FPS : %05.2f (game %.2f)", fps, game_fps);
		}
		else
		{
			std::snprintf(text, sizeof(text), "FPS : %05.2f", fps);
		}

		return text;
	}
} // namespace ps5::hud
