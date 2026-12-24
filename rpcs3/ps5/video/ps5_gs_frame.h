// RPCS3-PS5: the frame the Vulkan renderer draws into on the console.
//
// RPCS3's renderers ask a GSFrameBase (a window on a desktop) for its handle and size, and tell it when a frame was
// presented. The console has no window: the frame stands for the one display (VideoOut, 3840x2160), which the
// renderer reaches through VK_KHR_display (ps5_display.cpp), so the handle carries nothing. What the frame does:
// reports the display's size and refresh rate, hides the launch splash screen after the first presented frame (or it
// covers every frame), and logs the frame rate once a second.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/RSX/GSFrameBase.h"

class ps5_gs_frame final : public GSFrameBase
{
public:
	ps5_gs_frame();

	// The frame belongs to its renderer, which closes it when it is done (a window frame deletes itself the same way).
	void close() override { delete this; }
	void reset() override {}
	bool shown() override { return true; }
	void hide() override {}
	void show() override {}
	void toggle_fullscreen() override {}

	void delete_context(draw_context_t) override {}
	draw_context_t make_context() override { return nullptr; }
	void set_current(draw_context_t) override {}

	// A frame was presented (called from the RSX thread).
	void flip(draw_context_t ctx, bool skip_frame = false) override;

	int client_width() override;
	int client_height() override;
	f64 client_display_rate() override { return 59.94; }
	bool has_alpha() override { return false; }

	display_handle_t handle() const override;

	// No software presentation or recording: the picture goes out through the driver. Screenshots are BMP files in <root>/screenshots/,
	// one every "Screenshot Seconds" (ps5.yml, PS5 section; 0 = none).
	bool can_consume_frame() const override { return false; }
	void present_frame(std::vector<u8>&& data, u32 pitch, u32 width, u32 height, bool is_bgra) const override;
	void take_screenshot(std::vector<u8>&& sshot_data, u32 sshot_width, u32 sshot_height, bool is_bgra) override;

	void update_title(double /*fps*/ = 0.0) override {}

private:
	u64 m_frames = 0;           // presented so far
	u64 m_window_frames = 0;    // presented since the last log line
	u64 m_window_start_ms = 0;  // when that window began
	u64 m_last_flip_ms = 0;     // when the frame before this one was presented
	u32 m_short_windows = 0;    // one-second windows logged since the first frame or the last gap of a second (30 at most)
	u64 m_last_shot_ms = 0;     // when the last screenshot was asked for
	bool m_splash_hidden = false;
};

namespace ps5::video
{
	// "Screenshot Seconds" in the PS5 section of ps5.yml: a screenshot that often while a game draws (0 = none).
	extern atomic_t<u32> screenshot_seconds;

	// Set when a game's own first frame has flipped (ps5_main.cpp's game_progress): no screenshot is asked for before.
	extern atomic_t<bool> screenshots_armed;
}
