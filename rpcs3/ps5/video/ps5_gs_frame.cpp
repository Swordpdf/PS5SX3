// RPCS3-PS5: the frame the Vulkan renderer draws into on the console (see ps5_gs_frame.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_gs_frame.h"
#include "ps5_display.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"
#include "Utilities/File.h"

#include <thread>

extern atomic_t<bool> g_user_asked_for_screenshot;

namespace ps5::video
{
	atomic_t<u32> screenshot_seconds = 0;
	atomic_t<bool> screenshots_armed = false;
}

ps5_gs_frame::ps5_gs_frame()
{
	m_window_start_ms = ps5::log::uptime_ms();
	// The first screenshot one period in: the very first flips (of a savestate's boot above all) can come before the renderer's
	// images exist, and the copy then faults in vk::image::push_layout.
	m_last_shot_ms = m_window_start_ms;
}

int ps5_gs_frame::client_width()
{
	return ps5::video::display_width;
}

int ps5_gs_frame::client_height()
{
	return ps5::video::display_height;
}

display_handle_t ps5_gs_frame::handle() const
{
	return ps5_display_t{};
}

void ps5_gs_frame::flip(draw_context_t, bool skip_frame)
{
	if (skip_frame)
	{
		return;
	}

	m_frames++;
	m_window_frames++;

	if (!m_splash_hidden)
	{
		// The launch splash (pic1.dds) is drawn above the title's own frames until this is called.
		const s32 result = sceSystemServiceHideSplashScreen();
		m_splash_hidden = true;
		ps5::log::stage("first frame presented; splash screen hidden (0x%08x)", static_cast<u32>(result));
	}

	const u64 now_ms = ps5::log::uptime_ms();

	// PS5SX3 (2026-11-22, boot.log's size): a line a second for the first 30 s of frames, and again for 30 s after a second or more without
	// a frame (a loading screen, a stall: the line that ends the long window shows it), then one a minute while the game runs on. A line a
	// second was 111k of the 788k lines of the owner's 162 MB boot.log, and logs/sessions/ has the frame rate of every second.
	if (m_last_flip_ms && now_ms - m_last_flip_ms >= 1000)
	{
		m_short_windows = 0;
	}

	m_last_flip_ms = now_ms;

	if (now_ms - m_window_start_ms >= (m_short_windows < 30 ? 1000u : 60'000u))
	{
		const double seconds = static_cast<double>(now_ms - m_window_start_ms) / 1000.0;
		ps5::log::info("GS", "%llu frames presented in %.1f s: %.1f fps (%llu in total)",
			static_cast<unsigned long long>(m_window_frames), seconds, static_cast<double>(m_window_frames) / seconds,
			static_cast<unsigned long long>(m_frames));

		m_window_frames = 0;
		m_window_start_ms = now_ms;
		m_short_windows += m_short_windows < 30;
	}

	// "Screenshot Seconds": the renderer copies the next frame out (VKPresent.cpp) and hands it to take_screenshot().
	if (!ps5::video::screenshots_armed)
	{
		m_last_shot_ms = now_ms; // the first one a period after the game's first frame
	}
	else if (const u32 period = ps5::video::screenshot_seconds; period && now_ms - m_last_shot_ms >= u64{period} * 1000)
	{
		m_last_shot_ms = now_ms;
		g_user_asked_for_screenshot = true;
	}
}

void ps5_gs_frame::present_frame(std::vector<u8>&&, u32, u32, u32, bool) const
{
	// Only used by recording, which can_consume_frame() = false rules out.
}

void ps5_gs_frame::take_screenshot(std::vector<u8>&& sshot_data, u32 sshot_width, u32 sshot_height, bool is_bgra)
{
	// <root>/screenshots/shot_<uptime ms>.bmp: a 32-bit top-down BMP needs no encoder, and the file is written on a thread of its own so
	// that the RSX thread only pays for the copy out of the GPU.
	const std::string dir = fs::get_config_dir() + "screenshots/";
	const std::string path = fmt::format("%sshot_%llu.bmp", dir, static_cast<unsigned long long>(ps5::log::uptime_ms()));

	std::thread([dir, path, data = std::move(sshot_data), sshot_width, sshot_height, is_bgra]() mutable
	{
		if (sshot_width == 0 || sshot_height == 0 || data.size() < usz{sshot_width} * sshot_height * 4)
		{
			ps5::log::error("GS", "screenshot: no picture (%ux%u, %zu bytes)", sshot_width, sshot_height, data.size());
			return;
		}

		if (!is_bgra)
		{
			for (usz i = 0; i + 3 < data.size(); i += 4)
			{
				std::swap(data[i], data[i + 2]);
			}
		}

		const u32 pixels_size = sshot_width * sshot_height * 4;
		u8 header[54]{};
		const auto put32 = [&](usz at, u32 value) { std::memcpy(header + at, &value, 4); };
		header[0] = 'B';
		header[1] = 'M';
		put32(2, 54 + pixels_size);                         // file size
		put32(10, 54);                                       // where the pixels start
		put32(14, 40);                                       // BITMAPINFOHEADER
		put32(18, sshot_width);
		put32(22, static_cast<u32>(-static_cast<s32>(sshot_height))); // negative: rows from the top
		header[26] = 1;                                      // planes
		header[28] = 32;                                     // bits per pixel (BGRA)
		put32(34, pixels_size);

		fs::create_path(dir);
		fs::file file(path, fs::rewrite);

		if (!file)
		{
			ps5::log::error("GS", "screenshot: %s could not be written (%s)", path.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			return;
		}

		file.write(header, sizeof(header));
		file.write(data.data(), pixels_size);
		ps5::log::info("GS", "screenshot: %s (%ux%u)", path.c_str(), sshot_width, sshot_height);
	}).detach();
}
