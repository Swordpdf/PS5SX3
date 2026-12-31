// PS5SX3 TB11: the input lag of the picture path (see ps5_latency.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/video/ps5_latency.h"

#include "Emu/system_config.h"
#include "ps5/logging/ps5_log.h"

#include <atomic>
#include <chrono>
#include <string>

namespace ps5::latency
{
	namespace
	{
		std::atomic<std::uint32_t> g_images_setting{0};
		std::atomic<bool> g_match{true};
		std::atomic<int> g_framegen{-1};
		std::atomic<bool> g_made_for_framegen{false};
		std::atomic<double> g_logged_hz{-1.0};
		std::atomic<std::uint64_t> s_limiter_wait_us{0}; // TB13.2

		// The pad reads since the last present (0: none), in steady-clock nanoseconds.
		std::atomic<std::uint64_t> g_pad_first{0};
		std::atomic<std::uint64_t> g_pad_last{0};

		// The RSX thread's 10 s window.
		window g_window;
		std::uint64_t g_window_start = 0;

		std::uint64_t now_ns()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		const char* mode_name(int mode)
		{
			switch (mode)
			{
			case 0: return "immediate";
			case 1: return "mailbox";
			case 2: return "FIFO";
			case 3: return "FIFO relaxed";
			default: return "other";
			}
		}
	}

	void set_swapchain_images(std::uint32_t count)
	{
		g_images_setting.store(std::min<std::uint32_t>(count, 8), std::memory_order_relaxed);
	}

	std::uint32_t swapchain_images()
	{
		return g_images_setting.load(std::memory_order_relaxed);
	}

	void set_match_display_refresh(bool on)
	{
		g_match.store(on, std::memory_order_relaxed);
	}

	bool match_display_refresh()
	{
		return g_match.load(std::memory_order_relaxed);
	}

	void set_framegen_active(bool on)
	{
		g_framegen.store(on ? 1 : 0, std::memory_order_relaxed);
	}

	void forget_framegen_active()
	{
		g_framegen.store(-1, std::memory_order_relaxed);
	}

	bool framegen_active(bool unknown)
	{
		const int v = g_framegen.load(std::memory_order_relaxed);
		return v < 0 ? unknown : v != 0;
	}

	void add_limiter_wait_us(std::uint64_t us)
	{
		s_limiter_wait_us.fetch_add(us, std::memory_order_relaxed);
	}

	std::uint64_t take_limiter_wait_us()
	{
		return s_limiter_wait_us.exchange(0, std::memory_order_relaxed);
	}

	bool swapchain_made_for_framegen()
	{
		return g_made_for_framegen.load(std::memory_order_relaxed);
	}

	void note_swapchain(std::uint32_t min_count, std::uint32_t max_count, const int* modes, std::uint32_t mode_count, int mode_used, std::uint32_t asked,
		std::uint32_t made, bool framegen)
	{
		g_made_for_framegen.store(framegen, std::memory_order_relaxed);

		std::string offered;

		for (std::uint32_t i = 0; i < mode_count; i++)
		{
			offered += fmt::format("%s%d (%s)", i ? ", " : "", modes[i], mode_name(modes[i]));
		}

		const std::uint32_t setting = swapchain_images();
		ps5::log::info("GS", "swapchain: the surface allows %u to %s images, offers present modes %s; mode %d (%s) in use; %u image(s) asked (%s), %u made, "
			"%u frame(s) of the renderer in flight%s", min_count, max_count ? std::to_string(max_count).c_str() : "any", offered.empty() ? "none" : offered.c_str(), mode_used,
			mode_name(mode_used), asked, setting ? "ps5.yml Swapchain Images" : framegen ? "frame generation's" : mode_used == 2 ? "the fewest: FIFO queues every image more as lag" : "RPCS3's",
			made, frames_in_flight(made, setting), mode_used == 2 && made > 2 ? fmt::format(" (a full FIFO queue: up to %u flip(s) queued before a new frame)", made - 2).c_str() : "");
	}

	void match_display(double display_hz)
	{
		const bool ntsc = is_ntsc_rate(display_hz);
		const bool was = g_cfg.video.vblank_ntsc.get();
		const bool log = g_logged_hz.exchange(display_hz) != display_hz;
		const int rate = static_cast<int>(g_cfg.video.vblank_rate.get());

		if (!match_display_refresh())
		{
			if (log)
			{
				ps5::log::info("GS", "vblank: Match Display Refresh is off (ps5.yml): RPCS3's vblank stays %d Hz%s on a %.3f Hz display", rate, was ? " * 1000/1001 (Vblank NTSC Fixup)" : "",
					display_hz);
			}

			return;
		}

		if (ntsc && !was)
		{
			g_cfg.video.vblank_ntsc.set(true);
			g_backup_cfg.video.vblank_ntsc.set(true); // (AI-assisted) not a change of the person's: the in-game menu offered to save or discard it, and Discard set it back
			ps5::log::info("GS", "vblank: the display is %.3f Hz: RPCS3's vblank follows it (Vblank NTSC Fixup on: %d Hz * 1000/1001 = %.3f Hz), and so do its 30, 60 and "
				"120 fps frame limits; a producer at exactly %d would fill the display's FIFO queue (ps5.yml Match Display Refresh: false keeps it)", display_hz, rate,
				ntsc_limit(rate), rate);
			return;
		}

		if (log)
		{
			ps5::log::info("GS", "vblank: the display is %.3f Hz; RPCS3's vblank %d Hz%s", display_hz, rate, was ? " * 1000/1001 (Vblank NTSC Fixup, as set)" : "");
		}
	}

	void note_pad_read()
	{
		const std::uint64_t t = now_ns();
		g_pad_last.store(t, std::memory_order_relaxed);

		if (g_pad_first.load(std::memory_order_relaxed) == 0)
		{
			std::uint64_t none = 0;
			g_pad_first.compare_exchange_strong(none, t, std::memory_order_relaxed);
		}
	}

	void note_acquire(double waited_ms)
	{
		g_window.add_acquire(waited_ms);
	}

	void note_present(std::uint32_t in_flight, std::uint32_t images)
	{
		const std::uint64_t t = now_ns();
		const std::uint64_t first = g_pad_first.exchange(0, std::memory_order_relaxed);
		const std::uint64_t last = g_pad_last.load(std::memory_order_relaxed);
		double oldest = -1.0, newest = -1.0;

		if (first && first <= t)
		{
			oldest = static_cast<double>(t - first) / 1e6;
			newest = last >= first && last <= t ? static_cast<double>(t - last) / 1e6 : oldest;
		}

		g_window.add_present(oldest, newest, in_flight);

		if (!g_window_start)
		{
			g_window_start = t;
			return;
		}

		const double seconds = static_cast<double>(t - g_window_start) / 1e9;

		if (seconds < 10.0)
		{
			return;
		}

		const window& w = g_window;
		ps5::log::info("GS", "latency, %.1f s: %llu presents; input to present %.1f ms on average (from the first pad read after the previous present; %.1f from the "
			"last read; most %.1f; %llu presents had a read); waits for a swapchain image %.2f ms on average, most %.1f, %llu of %llu found every image queued or on "
			"screen; %u images; frames in flight %.2f on average, most %u",
			seconds, static_cast<unsigned long long>(w.presents), w.oldest_avg(), w.newest_avg(), w.oldest_max_ms, static_cast<unsigned long long>(w.with_input),
			w.acquire_avg(), w.acquire_max_ms, static_cast<unsigned long long>(w.acquire_waits), static_cast<unsigned long long>(w.acquires), images, w.in_flight_avg(),
			w.in_flight_max);
		g_window = {};
		g_window_start = t;
	}
}
