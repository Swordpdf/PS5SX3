// PS5SX3 TB11: the input lag of the picture path, and what keeps it short.
//
// A tester (MotorStorm: Pacific Rift, God of War: Ascension, MotorStorm Complete Edition) felt every game's controls late a few minutes
// into play, at a steady 30 fps with frame generation off and the pad read on time. VideoOut offers only FIFO presents (RADV-PS5's
// wsi_common_videoout.c: minImageCount 2, maxImageCount 5), and RPCS3's swapchain asked for max(minImageCount + 2, 3) images: 4, with
// as many frames of the renderer in flight. Two ways that turns into lag:
//   - a producer a hair faster than the display (RPCS3's vblank and frame limits at 60.000 or 30.000 against a 59.94 Hz TV) fills
//     the FIFO queue in a minute or two, and from then on every frame waits behind the flips queued before it (2 with 4 images: one
//     image on screen, one being drawn);
//   - a renderer that runs ahead of the GPU keeps up to (frames in flight - 1) frames recorded and not yet drawn.
// On the console the swapchain now asks for the fewest images the surface allows (2; the VideoOut swapchain makes at least 3, so 3:
// one flip queued at most) unless frame generation is on (it presents several images a game frame), the renderer keeps 2 frames in
// flight, RPCS3's vblank and its 30/60 frame limits follow a 59.94 (or 119.88) Hz display, and a [GS] line every 10 s measures the
// input-to-present time.
//
// The pure parts (the image count, the rate test, the 10 s window) are in this header for the host test
// (tools/ps5/tests/test-latency-ps5.sh); the rest is ps5_latency.cpp.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ps5::latency
{
	// ps5.yml "Swapchain Images": 0 (the default) the fewest the surface allows; another number asks for that many (within the surface's
	// limits; 4 is what builds before TB11 had). "Match Display Refresh" (true): RPCS3's vblank and frame limits follow a 59.94 Hz display.
	void set_swapchain_images(std::uint32_t count);
	std::uint32_t swapchain_images();
	void set_match_display_refresh(bool on);
	bool match_display_refresh();

	// Whether frame generation presents this renderer's frames: VKPresent.cpp says so at each flip, and forgets it when the renderer goes
	// (`unknown` is the answer until then: ps5::framegen::wanted(), which this file cannot name in a build without Vulkan).
	void set_framegen_active(bool on);
	void forget_framegen_active();
	bool framegen_active(bool unknown);
	// The kind of swapchain the last one was made for (frame generation's or the short one): a change makes the renderer make a new one.
	bool swapchain_made_for_framegen();

	// TB13.2: the time RPCS3's frame limiter slept before the game's flips (RSXThread.cpp adds it; the renderer takes it at each flip, for frame
	// generation's Auto: a game it holds at 30 that sleeps half of each frame would run at 60).
	void add_limiter_wait_us(std::uint64_t us);
	std::uint64_t take_limiter_wait_us();

	// PS5SX3 (AI-assisted): the presents one of the game's frames brings with frame generation, at most. At 60 Hz the generated frame and the game's.
	// Above 90 Hz the generated one is shown for two refreshes at 30 fps (VKPresent.cpp, `repeats`), or the multiplier's (ps5.yml "Frame Generation
	// Multiplier") two or three generated ones for one refresh each.
	inline std::uint32_t most_presents(double display_hz, std::uint32_t multiplier)
	{
		return display_hz <= 90.0 ? 2 : std::max<std::uint32_t>(multiplier, 3);
	}

	// The count of images to ask for. `min_count` and `max_count` are the surface's (max 0: no limit), `fifo` whether the present mode
	// is FIFO, `framegen` whether frame generation presents, `setting` ps5.yml's Swapchain Images (0: automatic), `presents` most_presents().
	inline std::uint32_t choose_swapchain_images(std::uint32_t min_count, std::uint32_t max_count, bool fifo, bool framegen, std::uint32_t setting,
		std::uint32_t presents = 2)
	{
		std::uint32_t want;

		if (setting)
		{
			want = setting;
		}
		else if (fifo && !framegen)
		{
			// Every image more than the one on screen and the one drawn is a refresh of lag once the queue is full.
			want = std::max<std::uint32_t>(min_count, 2);
		}
		else if (fifo)
		{
			// TB11.1: frame generation too. With RPCS3's 4 the queue stayed full (TB11 reports: every present waited a refresh for an
			// image, 429 of 429 in 10 s), 3 refreshes of lag after the frame; 3 keep one on screen, one queued and one drawn.
			// PS5SX3 (AI-assisted): 3 are one for each of two presents and the one on screen. At three presents a frame (30 fps on a 120 Hz display) the
			// game's own frame found none: the RSX thread waited for the GPU and then for the next refresh, 8 to 15 ms of every frame in 1.0's
			// reports (2 at 60 Hz), so the two worked in turns instead of at once, and a game that dipped once could stay at 20 fps.
			want = std::max<std::uint32_t>(min_count, presents + 1);
		}
		else
		{
			// RPCS3's own choice: frame generation presents 2 to 4 images for each of the game's frames, and a non-FIFO mode does not queue.
			want = std::max<std::uint32_t>(min_count + 2, 3);
		}

		want = std::max(want, std::max<std::uint32_t>(min_count, 1));

		if (max_count > 0)
		{
			want = std::min(want, max_count);
		}

		return want;
	}

	// PS5SX3 (AI-assisted): the refreshes a generated frame may be shown for on a display above 90 Hz: one of the `images` is on screen and one is for the
	// game's own frame. With 4 images a third one (below 21 fps) would make the RSX thread wait for the display at every frame again.
	inline std::uint32_t most_repeats(std::uint32_t images)
	{
		return images > 4 ? 3 : 2;
	}

	// PS5SX3 (AI-assisted): whether the FIFO queue empties by itself: the game's frame takes more `refreshes` than it brings presents. A present that waits
	// for an image then waits for the GPU, not for a queue that stays full.
	inline bool queue_drains(double refreshes, std::uint32_t presents)
	{
		return refreshes - static_cast<double>(presents) >= 0.5;
	}

	// The renderer's frames in flight (VKGSRender's frame contexts: frames recorded and submitted, not yet known drawn) for a swapchain of
	// `images`: RPCS3 keeps as many as images, so a renderer ahead of the GPU holds up to (images - 1) frames more of lag. Two on the
	// console (the GPU draws one while the next is recorded), unless ps5.yml's Swapchain Images (`setting`) asks for RPCS3's own way.
	inline std::uint32_t frames_in_flight(std::uint32_t images, std::uint32_t setting)
	{
		const std::uint32_t n = std::max<std::uint32_t>(images, 1);
		return setting ? n : std::min<std::uint32_t>(n, 2);
	}

	// A display rate of the NTSC family (59.94, 119.88, 29.97 Hz: n * 30 * 1000 / 1001), which RPCS3's 60 Hz vblank outruns.
	inline bool is_ntsc_rate(double hz)
	{
		if (!(hz > 1.0))
		{
			return false;
		}

		const double base = hz * 1001.0 / 1000.0 / 30.0; // 59.94 -> 2.0
		const double whole = std::round(base);
		return whole >= 1.0 && std::fabs(base - whole) < 0.0015 && std::fabs(hz - whole * 30.0) > 0.03;
	}

	// The 30, 60 and 120 fps frame limits (and the vblank's own rate) a display of the NTSC family wants: 1000/1001 of them.
	inline double ntsc_limit(double limit)
	{
		return limit * 1000.0 / 1001.0;
	}

	// PS5SX3 TB18: one step of RPCS3's frame limiter (RSXThread.cpp, handle_emu_flip: the same arithmetic as its own for the other limits), with
	// which frame generation's hold (the second frame limit) holds a game at a frame limit of PS3 Native whose flip waits for no vblank (the
	// game asked for none; a flip that waits for its vblank is held in whole vblanks: hold_defers below). `now_us` the time, `target_us` when the
	// next flip may go (RSXThread's target_rsx_flip_time, 0 before the first), `rate` the limit (frames a second, > 0), `first` the run's first
	// flip (it never waits). The wait (none under 1 ms, as RPCS3's) and the next target, one limit's time after this flip's (the later of now
	// and the target).
	struct limiter_step
	{
		std::uint64_t wait_us;
		std::uint64_t next_target_us;
	};

	inline limiter_step limit_flip(std::uint64_t now_us, std::uint64_t target_us, double rate, bool first)
	{
		const std::uint64_t needed_us = static_cast<std::uint64_t>(1000000 / rate);
		const std::uint64_t time = std::max<std::uint64_t>(now_us, target_us > needed_us ? target_us - needed_us : 0);
		const std::uint64_t wait_us = !first && target_us > time + 1000 ? target_us - time : 0;
		return {wait_us, std::max(time, target_us) + needed_us};
	}

	// (AI-assisted) The frame limiter's sleep, in slices of 1 ms between which the RSX thread answers the threads that wait for it. With Write
	// Color Buffers a game's thread that touches a colour buffer waits until the RSX thread has handed the picture's work to the GPU; the RSX
	// thread slept to the flip's time first, up to a whole frame, and the game with it: FIFA Street lost 8 % of its sound at 60 fps with the
	// limits Auto and 60 (reports of 1.0), next to nothing with PS3 Native, whose flip waits without a sleep. `sleep` takes microseconds (false:
	// the thread has to stop), `serve` does what others wait for; not in the last millisecond, so that the flip keeps its time. Returns how long
	// it slept, without the time `serve` took.
	template <typename Now, typename Sleep, typename Serve>
	std::uint64_t limiter_sleep(std::uint64_t wait_us, Now now, Sleep sleep, Serve serve)
	{
		const std::uint64_t start = now();
		const std::uint64_t end = start + wait_us;
		std::uint64_t served_us = 0;

		for (std::uint64_t t = start; t < end;)
		{
			if (!sleep(std::min<std::uint64_t>(end - t, 1000)))
			{
				break;
			}

			t = now();

			if (t + 1000 < end)
			{
				serve();
				served_us += now() - t;
				t = now();
			}
		}

		return wait_us - std::min(wait_us, served_us);
	}

	// PS5SX3 TB18: frame generation's hold over a flip at a frame limit of PS3 Native that waits for its vblank (RSXThread.cpp), in whole
	// vblanks. At a vblank the flip goes when the hold's time (`target_us`) is at most 1 ms away (RPCS3's limiter's margin); otherwise it waits
	// for the next vblank. So the flip goes at the first vblank at or after the hold's time, never between two vblanks: a sleep there took its
	// time from the game's next frame (which then missed its own vblank), and that frame's wait for the vblank was no limiter's sleep to frame
	// generation's Auto.
	inline bool hold_defers(std::uint64_t now_us, std::uint64_t target_us)
	{
		return target_us > now_us + 1000;
	}

	// The hold's time after a flip at `now_us`: one hold (`rate` frames a second, > 0) after the last, so that the flips keep the hold's rate
	// (with a flip put off by a vblank now and then: every 10 s or so for a game at 29.97 under a hold of 29.92 on RPCS3's 59.94 Hz vblank); a
	// flip later than its time by more than `credit_us` (a vblank: a slow frame, a pause) makes up at most that much.
	inline std::uint64_t hold_next_target(std::uint64_t now_us, std::uint64_t target_us, double rate, std::uint64_t credit_us)
	{
		return std::max<std::uint64_t>(target_us, now_us > credit_us ? now_us - credit_us : 0) + static_cast<std::uint64_t>(1000000 / rate);
	}

	// PS5SX3 (AI-assisted, 2026-12-31): whether the in-game menu, a dialog or a message has to be presented by itself (RPCS3's "native UI" flip,
	// VKGSRender::do_local_task). Each frame the game shows has them in it already, so only when the game has shown none for 50 ms. RPCS3 asks for
	// one 16.6 ms after the last present of any kind; a game's flip did not end that wish, so with the menu open the same picture was presented
	// again right after most of the game's frames, and that present waits up to a refresh for a free image. The graphics thread then stood still
	// at the start of a command buffer the game had filled, for long enough that a game with two buffers filled the other one as well and set PUT
	// back to that very start: GET == PUT, "empty", for good (Spider-Man: Web of Shadows, Spider-Man 3, Kung Fu Panda).
	inline bool ui_needs_present(std::uint64_t now_us, std::uint64_t last_game_frame_us)
	{
		return now_us >= last_game_frame_us + 50'000;
	}

	// RPCS3's vblank period in microseconds (its vblank thread, RSXThread.cpp: 1000000, or 1001000 with Vblank NTSC Fixup, over the rate).
	inline std::uint64_t vblank_period_us(std::uint64_t rate, bool ntsc)
	{
		return (ntsc ? 1001000 : 1000000) / std::max<std::uint64_t>(rate, 1);
	}

	// Ten seconds of presents: the input's age at each (from the first pad read after the last present, and from the latest one), the
	// time the renderer waited for a swapchain image (a full FIFO queue makes it wait), and the frames in flight.
	struct window
	{
		std::uint64_t presents = 0;
		std::uint64_t with_input = 0;  // presents that had a pad read since the one before
		double oldest_sum_ms = 0;      // present - the first pad read since the last present
		double oldest_max_ms = 0;
		double newest_sum_ms = 0;      // present - the last pad read before it
		std::uint64_t acquires = 0;
		double acquire_sum_ms = 0;
		double acquire_max_ms = 0;
		std::uint64_t acquire_waits = 0; // acquires that waited 2 ms or more: every image was queued or on screen
		std::uint64_t in_flight_sum = 0;
		std::uint32_t in_flight_max = 0;

		void add_acquire(double waited_ms)
		{
			acquires++;
			acquire_sum_ms += waited_ms;
			acquire_max_ms = std::max(acquire_max_ms, waited_ms);
			acquire_waits += waited_ms >= 2.0;
		}

		// `oldest_ms` / `newest_ms` < 0: no pad read since the last present.
		void add_present(double oldest_ms, double newest_ms, std::uint32_t in_flight)
		{
			presents++;
			in_flight_sum += in_flight;
			in_flight_max = std::max(in_flight_max, in_flight);

			if (oldest_ms >= 0.0 && newest_ms >= 0.0)
			{
				with_input++;
				oldest_sum_ms += oldest_ms;
				oldest_max_ms = std::max(oldest_max_ms, oldest_ms);
				newest_sum_ms += newest_ms;
			}
		}

		double oldest_avg() const { return with_input ? oldest_sum_ms / static_cast<double>(with_input) : 0.0; }
		double newest_avg() const { return with_input ? newest_sum_ms / static_cast<double>(with_input) : 0.0; }
		double acquire_avg() const { return acquires ? acquire_sum_ms / static_cast<double>(acquires) : 0.0; }
		double in_flight_avg() const { return presents ? static_cast<double>(in_flight_sum) / static_cast<double>(presents) : 0.0; }
	};

	// The surface's image limits, the present modes it offers and the count chosen: one [GS] line for each swapchain made.
	void note_swapchain(std::uint32_t min_count, std::uint32_t max_count, const int* modes, std::uint32_t mode_count, int mode_used, std::uint32_t asked,
		std::uint32_t made, bool framegen);

	// At the renderer's start: RPCS3's vblank to 59.94 Hz on such a display (Vblank NTSC Fixup), logged.
	void match_display(double display_hz);

	// The game read a pad (cellPadGetData and its kin): any thread, a clock read and two relaxed atomics.
	void note_pad_read();

	// The renderer (RSX thread): the wait for a swapchain image, and a present of the game's frame with the frames in flight; the [GS]
	// latency line every 10 s.
	void note_acquire(double waited_ms);
	void note_present(std::uint32_t in_flight, std::uint32_t images);
}
