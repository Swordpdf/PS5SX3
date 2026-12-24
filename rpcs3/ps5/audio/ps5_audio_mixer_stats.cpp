// RPCS3-PS5: what RPCS3's audio mixer did, counted for the klog. See ps5_audio_mixer_stats.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_audio_mixer_stats.h"

#include <algorithm>
#include <mutex>

namespace
{
	std::mutex s_mutex;
	ps5::audio::mixer_stats s_window;

	// The mixer's period at 48 kHz: 256 samples.
	constexpr double c_period_ms = 256.0 * 1000.0 / 48000.0;
}

// Called by the cellAudio thread (rpcs3/Emu/Cell/Modules/cellAudio.cpp) at the end of every period.
void ps5_cellaudio_period(u32 kind, u32 active, u32 untouched, u32 incomplete, u64 enqueued_us, u64 target_us, u64 period_us, f32 ratio)
{
	std::lock_guard lock(s_mutex);
	ps5::audio::mixer_stats& w = s_window;

	if (kind < 4)
	{
		w.periods[kind]++;
	}

	if (kind == 0 && active)
	{
		w.mixed_untouched += untouched ? 1 : 0;
		w.mixed_incomplete += incomplete ? 1 : 0;
	}

	if (target_us)
	{
		w.enqueued_min_us = w.samples ? std::min(w.enqueued_min_us, enqueued_us) : enqueued_us;
		w.period_min_us = w.samples ? std::min(w.period_min_us, period_us) : period_us;
		w.samples++;
		w.enqueued_sum_us += enqueued_us;
		w.period_sum_us += period_us;
		w.target_us = target_us;
		w.ratio_min = std::min(w.ratio_min, ratio);
	}
}

// PS5SX3 TB19: ... when the ring buffer had no room for a block (audio_ringbuffer::commit_data).
void ps5_cellaudio_dropped(u32 /*samples*/)
{
	std::lock_guard lock(s_mutex);
	s_window.dropped++;
}

// ... and after each of its waits.
void ps5_cellaudio_wait(u32 kind, u64 asked_us, u64 took_us)
{
	if (kind >= 5)
	{
		return;
	}

	const u64 over = took_us > asked_us ? took_us - asked_us : 0;

	std::lock_guard lock(s_mutex);
	s_window.waits[kind]++;
	s_window.over_sum_us[kind] += over;
	s_window.over_max_us[kind] = std::max(s_window.over_max_us[kind], over);
}

namespace ps5::audio
{
	mixer_stats take_mixer_stats()
	{
		std::lock_guard lock(s_mutex);
		const mixer_stats taken = s_window;
		s_window = {};
		return taken;
	}

	std::string mixer_report(const mixer_stats& s, double window_ms)
	{
		const u64 periods = s.periods[0] + s.periods[1] + s.periods[2] + s.periods[3];

		if (!periods)
		{
			return {};
		}

		const auto over = [&](u32 kind)
		{
			return s.waits[kind] ? fmt::format("%llu, %.2f ms late on average, %.2f at most", static_cast<unsigned long long>(s.waits[kind]),
				static_cast<double>(s.over_sum_us[kind]) / 1000.0 / static_cast<double>(s.waits[kind]), static_cast<double>(s.over_max_us[kind]) / 1000.0) : std::string("0");
		};

		std::string text = fmt::format("mixer: %llu periods in %.1f s (%.0f due): %llu mixed (%llu with a block the game had not written, %llu with one half-written), "
			"%llu silent (no port playing), %llu silent (the game wrote nothing), %llu SKIPPED (the game was too late: 5.3 ms of sound lost each); "
			"waits for the period %s; for the game to start writing %s; for it to finish %s",
			static_cast<unsigned long long>(periods), window_ms / 1000.0, window_ms / c_period_ms, static_cast<unsigned long long>(s.periods[0]),
			static_cast<unsigned long long>(s.mixed_untouched), static_cast<unsigned long long>(s.mixed_incomplete), static_cast<unsigned long long>(s.periods[1]),
			static_cast<unsigned long long>(s.periods[2]), static_cast<unsigned long long>(s.periods[3]), over(0), over(1), over(2));

		if (s.waits[4])
		{
			text += "; for the period (no buffering) " + over(4);
		}

		if (s.samples)
		{
			text += fmt::format("; buffered %.0f ms on average, %.0f at least (aiming at %.0f); period %.2f ms on average, %.2f at shortest; tempo lowest %.3f",
				static_cast<double>(s.enqueued_sum_us) / 1000.0 / static_cast<double>(s.samples), static_cast<double>(s.enqueued_min_us) / 1000.0,
				static_cast<double>(s.target_us) / 1000.0, static_cast<double>(s.period_sum_us) / 1000.0 / static_cast<double>(s.samples),
				static_cast<double>(s.period_min_us) / 1000.0, s.ratio_min);
		}

		// PS5SX3 TB19: only when it happened, at the end, so that the line's earlier fields stay where log readers look for them.
		if (s.dropped)
		{
			text += fmt::format("; %llu DROPPED (the ring buffer was full: 5.3 ms of sound thrown away each, the game's sound jumps ahead)",
				static_cast<unsigned long long>(s.dropped));
		}

		return text;
	}
}
