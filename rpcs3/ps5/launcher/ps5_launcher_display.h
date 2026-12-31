// RPCS3-PS5: where the launcher's frames go. On the console that is the picture output (VideoOut, shown by RADV-PS5 as a
// VK_KHR_display display, through RPCS3's own instance and swapchain classes, the way the Vulkan renderer and the vulkan-test
// get there); in the host harness it is offscreen images on the system's software Vulkan.
//
// The display belongs to one owner at a time: the launcher opens it, and closes it completely (device idle, swapchain and
// instance destroyed) before a game is booted, because the game's own renderer makes its own.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_render.h"

#include <memory>
#include <string>

namespace ps5::launcher
{
	class display
	{
	public:
		virtual ~display() = default;

		// The Vulkan instance, the device, the swapchain, and the launcher's renderer over its images. False (with `error`) when
		// a step failed; every step is logged.
		virtual bool open(std::string& error) = 0;

		// Waits for the GPU and lets go of everything. Safe to call more than once; the destructor does it too.
		virtual void close() = 0;

		virtual bool is_open() const = 0;
		virtual shelf::renderer& renderer() = 0;
		virtual unsigned width() const = 0;
		virtual unsigned height() const = 0;

		// A line for the About page: "3840 x 2160 at 119.88 Hz".
		virtual std::string describe() const = 0;

		// TB8: the refresh rate the display opens at next, which is the one a game started now gets (ps5/video/ps5_display.h), 0 before it was opened.
		// Not the rate it is open at: the player may have changed the setting in this menu since. (1.0 decided frame generation by the menu's rate then:
		// a game at 60 Hz was held at 30 frames as if the display ran at 120, and one at 120 Hz never got it.)
		virtual double refresh_hz() const = 0;

		// The refresh rate the display's mode is chosen for the next time it is opened: 0 the fastest, 60 the mode nearest to 60 Hz,
		// and so on (the host's offscreen display has no modes and ignores it).
		virtual void set_preferred_refresh(double hz) = 0;

		// Draws one frame and shows it. False on a Vulkan error (error() says which); the display is then best closed.
		virtual bool draw(const shelf::frame& frame) = 0;
		virtual const std::string& error() const = 0;
	};

	std::unique_ptr<display> make_display();
}
