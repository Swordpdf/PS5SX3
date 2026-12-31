// RPCS3-PS5: the console's picture output as a Vulkan surface.
//
// The PS5 has no window system: RADV-PS5 shows what it renders through VideoOut, which it offers as a display of
// VK_KHR_display (one display, one plane; the mode the console is in, 3840x2160 at 59.94 Hz). The surface for it is
// made here; RPCS3's own swapchain code (swapchain_WSI) does the rest.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <vulkan/vulkan_core.h>

namespace ps5::video
{
	// The size of the display: 3840x2160, what VideoOut is on the console (the mode found when the surface is made
	// is what counts; this is what the GS frame reports before that).
	constexpr unsigned display_width = 3840;
	constexpr unsigned display_height = 2160;

	// Makes the surface for the physical device's display: the display's best mode (largest, then the one nearest to the
	// preferred refresh rate, or the fastest) on a plane that can show it. Returns VK_NULL_HANDLE, after logging why, when
	// there is none.
	VkSurfaceKHR create_display_surface(VkInstance instance, VkPhysicalDevice gpu);

	// The refresh rate the mode is chosen for: 0 (the default) the fastest, 60 the mode nearest to 60 Hz, and so on. Applies to
	// the surfaces made after the call (the launcher's and the game's alike).
	void set_preferred_refresh(double hz);

	// The mode the last surface was made in (zeros before the first).
	struct display_mode
	{
		unsigned width = 0;
		unsigned height = 0;
		double hz = 0.0;
		unsigned offered = 0; // how many modes the display listed
	};

	display_mode last_display_mode();

	// The refresh rate the next surface gets: the mode create_display_surface would choose now among those the display listed for the last
	// one (they stay the same while the title runs; only the preferred rate changes). 0 before the first surface.
	double next_refresh_hz();
}
