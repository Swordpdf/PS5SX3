// RPCS3-PS5: test modes. A list of settings in ps5.yml ("Test Modes" in the PS5 section) that the person playing cycles through while the
// game runs, with two fingers on the controller's touch pad (held a third of a second, the pad not pressed down); the performance
// overlay shows the mode in force, the log marks each change and the profiler starts a window for it. Meant for comparing settings in the
// same place of a game within one run (ps5_main.cpp applies them; this file holds what the overlay shows).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::modes
{
	// What the overlay shows: "2/6 B: priorities" (empty: no test modes).
	void set_text(const std::string& text);
	std::string text();

	// m75: how long the overlay shows the mode after each change ("Test Mode Text Seconds"; 0: all the time). The owner wanted FPS and RES
	// alone on the overlay (m73g), and then to see which frame generation mode a touch picked (m75).
	void set_show_seconds(unsigned seconds);
}

// For rpcs3/Emu/RSX/Overlays/overlay_perf_metrics.cpp.
std::string ps5_test_mode_text();
