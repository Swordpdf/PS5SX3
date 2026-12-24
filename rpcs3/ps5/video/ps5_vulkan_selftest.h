// RPCS3-PS5: the Vulkan self-test (boot.txt line "vulkan-test [seconds] [bench]").
//
// Brings up RPCS3's own Vulkan objects (vk::instance, the physical device, the logical device the swapchain creates,
// and the display swapchain) on RADV-PS5 exactly as VKGSRender does, then presents frames of plain colour for a few
// seconds: red, green and blue for a second each (so a swapped channel order shows), then a slow colour sweep. It
// proves the whole path to the screen (driver, display surface, swapchain, submit and present) before any PS3 game
// depends on it. Every step is in the log; the result says where it stopped, or the frame rate it reached.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::video
{
	struct vulkan_test_result
	{
		bool ok = false;
		std::string text; // where it stopped, or what it reached (one line, for the log and the notification)
	};

	// `seconds` of colour frames; with `bench` the GPU's information first and the measurements and the 4K frames under load after
	// (ps5_gpu_probe.h says what they are).
	vulkan_test_result vulkan_self_test(unsigned seconds, bool bench = false);
}
