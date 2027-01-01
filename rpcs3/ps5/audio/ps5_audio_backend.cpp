// RPCS3-PS5: RPCS3's audio backend on the console's audio output (see ps5_audio_backend.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_audio_backend.h"

#include "Emu/Audio/audio_device_enumerator.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/audio/ps5_audio_mixer_stats.h"
#include "ps5/threading/ps5_thread.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

LOG_CHANNEL(ps5_audio_log, "PS5Audio");

namespace
{
	constexpr int c_user_system = 255; // SCE_USER_SERVICE_USER_ID_SYSTEM: the user the MAIN port takes
	constexpr int c_port_main = 0;     // SCE_AUDIO_OUT_PORT_TYPE_MAIN
	constexpr u32 c_rate = 48000;      // the only rate the main port plays
	constexpr int c_error_already_init = static_cast<int>(0x8026000e);

	// The feeder's priority on the console's scale (256 is the highest, 767 the lowest, 700 what a thread starts with). The thread is
	// awake for a few microseconds every 10 ms and must be on the CPU when its grain is due, however busy the game's threads are.
	constexpr int c_thread_priority = 450;

	constexpr u32 c_stack_bytes = 512u << 10;
	constexpr double c_log_window_ms = 10'000.0;
	constexpr u32 c_quiet_windows = 6; // a window without anything to say is logged every this many

	std::atomic<unsigned> s_grain_frames{512};
	// Set if 8ch output fails 200 times in a row without ever succeeding; reset before each launch.
	std::atomic<bool> s_force_stereo{false};

	using clock = std::chrono::steady_clock;

	double ms_between(clock::time_point from, clock::time_point to)
	{
		return std::chrono::duration<double, std::milli>(to - from).count();
	}

	u8* align_up(u8* pointer, uptr alignment)
	{
		return reinterpret_cast<u8*>((reinterpret_cast<uptr>(pointer) + alignment - 1) & ~(alignment - 1));
	}
}

PS5AudioBackend::PS5AudioBackend()
	: AudioBackend()
{
	const int init = sceAudioOutInit();
	m_init_ok = init == 0 || init == c_error_already_init;
	ps5::log::info("AUDIO", "sceAudioOutInit 0x%x%s", static_cast<unsigned>(init), m_init_ok ? "" : " (the backend is not usable)");
}

PS5AudioBackend::~PS5AudioBackend()
{
	Close();
}

bool PS5AudioBackend::Initialized()
{
	return m_init_ok;
}

bool PS5AudioBackend::Operational()
{
	return m_port.load() >= 0 && !m_failed.load();
}

bool PS5AudioBackend::Open(std::string_view dev_id, AudioFreq freq, AudioSampleSize sample_size, AudioChannelCnt ch_cnt, audio_channel_layout layout)
{
	if (!m_init_ok)
	{
		ps5_audio_log.error("Open() called without an initialized audio output");
		return false;
	}

	Close();

	if (!dev_id.empty() && dev_id != audio_device_enumerator::DEFAULT_DEV_ID)
	{
		ps5::log::warning("AUDIO", "the console has one audio output: the device '%s' is ignored", std::string(dev_id).c_str());
	}

	if (freq != AudioFreq::FREQ_48K)
	{
		ps5::log::error("AUDIO", "the console's main audio port plays 48000 Hz; %u Hz was asked for: no sound", static_cast<u32>(freq));
		return false;
	}

	m_sampling_rate = freq;
	m_sample_size = sample_size;

	const u32 requested = static_cast<u32>(ch_cnt);
	// Clamp output channels to requested so setup_channel_layout keeps explicit layouts.
	setup_channel_layout(requested, std::min(requested, s_force_stereo.load() ? 2u : ps5::audio::c_max_channels), layout, ps5_audio_log);

	const bool s16 = get_convert_to_s16();
	m_grain_frames = s_grain_frames.load();
	m_std_order = get_channels() == 8; // 7.1 prefers 8CH_STD (direct); 3-6ch prefer plain 8CH

	const auto open_port = [&]()
	{
		return sceAudioOutOpen(c_user_system, c_port_main, 0, m_grain_frames, c_rate,
			ps5::audio::port_format(get_channels(), s16, m_std_order));
	};

	int port = open_port();

	if (port < 0 && get_channels() > 2)
	{
		const u32 tried = ps5::audio::port_format(get_channels(), s16, m_std_order);
		m_std_order = !m_std_order;
		const u32 next = ps5::audio::port_format(get_channels(), s16, m_std_order);
		ps5::log::warning("AUDIO", "sceAudioOutOpen(%s=%u) failed: 0x%08x; trying %s (%u)",
			ps5::audio::format_name(tried), tried, static_cast<unsigned>(port), ps5::audio::format_name(next), next);
		port = open_port();
	}

	// Keep the same sample width on stereo fallback (cellAudio and sys_rsxaudio cache it).
	if (port < 0 && get_channels() > 2)
	{
		const u32 tried = ps5::audio::port_format(get_channels(), s16, m_std_order);
		ps5::log::warning("AUDIO", "sceAudioOutOpen(%s=%u) failed: 0x%08x; falling back to %s stereo",
			ps5::audio::format_name(tried), tried, static_cast<unsigned>(port), s16 ? "16-bit" : "float");
		setup_channel_layout(requested, std::min(requested, 2u), layout, ps5_audio_log);
		m_std_order = false;
		port = open_port();
	}

	if (port < 0)
	{
		ps5::log::error("AUDIO", "sceAudioOutOpen failed: 0x%08x (another part of the title may hold the main port): no sound", static_cast<unsigned>(port));
		return false;
	}

	const u32 channels = get_channels();
	const u32 port_channels = channels > 2 ? ps5::audio::c_max_channels : channels;
	m_frame_bytes = channels * get_sample_size();
	m_grain_bytes = m_grain_frames * m_frame_bytes;
	m_port_grain_bytes = m_grain_frames * port_channels * get_sample_size();

	// Two grains, each at a 256-byte boundary: the thread fills one while the port still reads the other.
	m_storage.assign(2ull * m_port_grain_bytes + 512, 0);
	m_buffers[0] = align_up(m_storage.data(), 256);
	m_buffers[1] = align_up(m_buffers[0] + m_port_grain_bytes, 256);
	m_scratch.assign(ps5::audio::needs_packing(channels, m_std_order) ? m_grain_bytes : 0, 0);

	m_failed = false;
	m_quit = false;

	{
		std::lock_guard lock(m_stats_mutex);
		m_stats = {};
	}

	{
		std::lock_guard lock(m_cb_mutex);
		m_playing = false;
		m_last_sample.fill(0);
	}

	m_port = port;

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, c_stack_bytes);
	const int created = pthread_create(&m_thread, &attr, &PS5AudioBackend::thread_entry, this);
	pthread_attr_destroy(&attr);

	if (created != 0)
	{
		ps5::log::error("AUDIO", "the feeder thread could not be started (%d): no sound", created);
		sceAudioOutClose(port);
		m_port = -1;
		return false;
	}

	m_thread_running = true;

	const u32 fmt = ps5::audio::port_format(channels, s16, m_std_order);
	const std::string extra = channels > 2
		? fmt::format(" (%s%s)", ps5::audio::format_name(fmt), m_scratch.empty() ? "" : ", packed")
		: std::string{};
	ps5::log::info("AUDIO", "port 0x%x open: %s, %u channel(s)%s, %u Hz, %u-frame grains (%.1f ms each)", static_cast<unsigned>(port),
		s16 ? "16-bit" : "float", channels, extra.c_str(), c_rate, m_grain_frames, 1000.0 * m_grain_frames / c_rate);
	return true;
}

void PS5AudioBackend::Close()
{
	if (m_thread_running)
	{
		// The thread is inside sceAudioOutOutput for at most one grain.
		m_quit = true;
		pthread_join(m_thread, nullptr);
		m_thread_running = false;
	}

	if (const int port = m_port.exchange(-1); port >= 0)
	{
		const int closed = sceAudioOutClose(port);
		const stats s = get_stats();
		ps5::log::info("AUDIO", "port closed (0x%x): %llu grains, %llu empty, %llu partial, %llu busy, %llu behind, %llu errors", static_cast<unsigned>(closed),
			static_cast<unsigned long long>(s.grains), static_cast<unsigned long long>(s.empty), static_cast<unsigned long long>(s.partial),
			static_cast<unsigned long long>(s.busy), static_cast<unsigned long long>(s.behind), static_cast<unsigned long long>(s.errors));
	}

	std::lock_guard lock(m_cb_mutex);
	m_playing = false;
	m_last_sample.fill(0);
}

f64 PS5AudioBackend::GetCallbackFrameLen()
{
	if (m_port.load() < 0)
	{
		ps5_audio_log.error("GetCallbackFrameLen() called without an open port");
	}

	return static_cast<f64>(m_grain_frames) / c_rate;
}

void PS5AudioBackend::Play()
{
	if (m_port.load() < 0)
	{
		ps5_audio_log.error("Play() called without an open port");
		return;
	}

	if (m_playing)
	{
		return;
	}

	std::lock_guard lock(m_cb_mutex);
	m_playing = true;
}

void PS5AudioBackend::Pause()
{
	if (m_port.load() < 0)
	{
		ps5_audio_log.error("Pause() called without an open port");
		return;
	}

	if (!m_playing)
	{
		return;
	}

	std::lock_guard lock(m_cb_mutex);
	m_playing = false;
	m_last_sample.fill(0);
}

PS5AudioBackend::stats PS5AudioBackend::get_stats()
{
	std::lock_guard lock(m_stats_mutex);
	stats copy = m_stats;
	copy.blocked_avg_ms = copy.grains ? copy.blocked_total_ms / static_cast<double>(copy.grains) : 0.0;
	return copy;
}

PS5AudioBackend::fill_result PS5AudioBackend::fill(u8* buffer)
{
	// As Cubeb's data callback does: a callback that cannot take the lock in time (Play, Pause or SetWriteCallback hold it) plays silence
	// rather than make the port wait.
	std::unique_lock lock(m_cb_mutex, std::defer_lock);

	if (!lock.try_lock_for(std::chrono::milliseconds{2}))
	{
		std::memset(buffer, 0, m_port_grain_bytes);
		return fill_result::busy;
	}

	if (!m_write_callback || !m_playing)
	{
		std::memset(buffer, 0, m_port_grain_bytes);
		return fill_result::empty;
	}

	u8* const dst = m_scratch.empty() ? buffer : m_scratch.data();
	u32 written = std::min(m_write_callback(m_grain_bytes, dst), m_grain_bytes);
	written -= written % m_frame_bytes;

	if (written >= m_frame_bytes)
	{
		std::memcpy(m_last_sample.data(), dst + written - m_frame_bytes, m_frame_bytes);
	}

	for (u32 i = written; i < m_grain_bytes; i += m_frame_bytes)
	{
		std::memcpy(dst + i, m_last_sample.data(), m_frame_bytes);
	}

	if (!m_scratch.empty())
	{
		ps5::audio::pack_grain(get_channels(), get_convert_to_s16(), m_std_order, m_grain_frames, dst, buffer);
	}

	return written == m_grain_bytes ? fill_result::full : written ? fill_result::partial : fill_result::empty;
}

void* PS5AudioBackend::thread_entry(void* self)
{
	static_cast<PS5AudioBackend*>(self)->run();
	return nullptr;
}

void PS5AudioBackend::run()
{
	const ps5::thread::scoped_thread listed("Audio Out");

	int priority_before = -1;
	scePthreadGetprio(pthread_self(), &priority_before);
	const int priority_result = scePthreadSetprio(pthread_self(), c_thread_priority);
	ps5::log::info("AUDIO", "the feeder thread: priority %d, asked for %d: 0x%x", priority_before, c_thread_priority, static_cast<unsigned>(priority_result));

	const int port = m_port.load();
	const double period_ms = 1000.0 * m_grain_frames / c_rate;
	const u32 period_us = static_cast<u32>(period_ms * 1000.0);

	u32 index = 0;
	u64 grains = 0;
	u32 immediate_streak = 0; // calls of sceAudioOutOutput that came back at once, one after the other
	u32 error_streak = 0;
	bool clock_paced = false;
	clock::time_point clock_start{};
	u64 clock_grains = 0;

	clock::time_point window_start = clock::now();
	stats window_base{};
	u32 quiet_windows = 0;

	while (!m_quit.load(std::memory_order_acquire))
	{
		u8* const buffer = m_buffers[index];
		index ^= 1;

		const clock::time_point t0 = clock::now();
		const fill_result filled = fill(buffer);
		const clock::time_point t1 = clock::now();
		const int result = sceAudioOutOutput(port, buffer);
		const clock::time_point t2 = clock::now();

		const double fill_ms = ms_between(t0, t1);
		const double blocked_ms = ms_between(t1, t2);
		// The first grains find the port's queue empty and come back at once; after them, coming back at once means the thread was late.
		const bool immediate = result >= 0 && grains >= 4 && blocked_ms < 0.15 * period_ms;
		grains++;

		{
			std::lock_guard lock(m_stats_mutex);
			m_stats.grains++;

			switch (filled)
			{
			case fill_result::full: break;
			case fill_result::partial: m_stats.partial++; break;
			case fill_result::empty: m_stats.empty++; break;
			case fill_result::busy: m_stats.busy++; break;
			}

			if (result < 0)
			{
				m_stats.errors++;
			}
			else
			{
				m_stats.blocked_total_ms += blocked_ms;
				m_stats.blocked_max_ms = std::max(m_stats.blocked_max_ms, blocked_ms);
			}

			if (immediate)
			{
				m_stats.behind++;
			}

			m_stats.fill_max_ms = std::max(m_stats.fill_max_ms, fill_ms);
		}

		if (result < 0)
		{
			// The port does not take grains. Wait a grain's time, so that the loop does not spin; a port that fails for long is not operational,
			// which cellAudio answers by opening the backend again.
			if (++error_streak == 200)
			{
				m_failed = true;
				ps5::log::error("AUDIO", "sceAudioOutOutput has failed 200 times in a row (last: 0x%08x): the backend is not operational", static_cast<unsigned>(result));

				if (get_channels() > 2 && grains == error_streak)
				{
					s_force_stereo = true;
					ps5::log::warning("AUDIO", "8-channel output never succeeded: downgrading reopen to stereo for this game");
				}
			}
			else if (error_streak == 1)
			{
				ps5::log::error("AUDIO", "sceAudioOutOutput failed: 0x%08x", static_cast<unsigned>(result));
			}

			sceKernelUsleep(period_us);
		}
		else
		{
			error_streak = 0;
			immediate_streak = immediate ? immediate_streak + 1 : 0;

			if (immediate_streak >= 64 && !clock_paced)
			{
				// A port that never holds the thread would have it fill grains as fast as it can: the clock paces it instead.
				clock_paced = true;
				clock_start = t2;
				clock_grains = 0;

				{
					std::lock_guard lock(m_stats_mutex);
					m_stats.paced_by_clock = true;
				}

				ps5::log::warning("AUDIO", "sceAudioOutOutput came back at once 64 times in a row: the port does not pace the thread, the clock does");
			}

			if (clock_paced)
			{
				clock_grains++;
				const double due_ms = period_ms * static_cast<double>(clock_grains);
				const double now_ms = ms_between(clock_start, clock::now());

				if (now_ms < due_ms)
				{
					sceKernelUsleep(static_cast<u32>((due_ms - now_ms) * 1000.0));
				}
			}
		}

		if (const double window_ms = ms_between(window_start, t2); window_ms >= c_log_window_ms)
		{
			const stats now = get_stats();
			const u64 n = now.grains - window_base.grains;
			const u64 trouble = (now.partial - window_base.partial) + (now.busy - window_base.busy) + (now.behind - window_base.behind) + (now.errors - window_base.errors);

			// What RPCS3's mixer did in the same window (a game's cellAudio thread; nothing while the launcher or audio-test plays): printed
			// every window, and the port's line with it, so that a gap heard can be told apart from a late game (ps5_audio_mixer_stats.h).
			const std::string mixer_line = ps5::audio::mixer_report(ps5::audio::take_mixer_stats(), window_ms);

			if (trouble || !mixer_line.empty() || ++quiet_windows >= c_quiet_windows)
			{
				quiet_windows = 0;
				ps5::log::info("AUDIO", "%.1f s: %llu grains (%.1f a second), %llu empty, %llu partial, %llu busy, %llu behind, %llu errors; the port held the thread %.2f ms on average, %.2f ms at most; the mixer's callback took %.2f ms at most",
					window_ms / 1000.0, static_cast<unsigned long long>(n), static_cast<double>(n) * 1000.0 / window_ms, static_cast<unsigned long long>(now.empty - window_base.empty),
					static_cast<unsigned long long>(now.partial - window_base.partial), static_cast<unsigned long long>(now.busy - window_base.busy),
					static_cast<unsigned long long>(now.behind - window_base.behind), static_cast<unsigned long long>(now.errors - window_base.errors),
					n ? (now.blocked_total_ms - window_base.blocked_total_ms) / static_cast<double>(n) : 0.0, now.blocked_max_ms, now.fill_max_ms);
			}

			if (!mixer_line.empty())
			{
				ps5::log::info("AUDIO", "%s", mixer_line.c_str());
			}

			window_base = now;
			window_start = t2;

			// The maxima are per window: the next one starts afresh.
			std::lock_guard lock(m_stats_mutex);
			m_stats.blocked_max_ms = 0.0;
			m_stats.fill_max_ms = 0.0;
			window_base.blocked_max_ms = 0.0;
			window_base.fill_max_ms = 0.0;
		}
	}
}

namespace ps5::audio
{
	bool set_grain_frames(unsigned frames)
	{
		if (frames < 256 || frames > 2048 || frames % 256 != 0)
		{
			return false;
		}

		s_grain_frames = frames;
		return true;
	}

	unsigned grain_frames()
	{
		return s_grain_frames.load();
	}

	void reset_force_stereo()
	{
		s_force_stereo = false;
	}

	probe_result probe(unsigned seconds, AudioChannelCnt req_channels)
	{
		probe_result result;
		seconds = std::clamp(seconds, 1u, 600u);
		const bool surround = req_channels != AudioChannelCnt::STEREO;
		const audio_channel_layout layout = req_channels == AudioChannelCnt::SURROUND_7_1
			? audio_channel_layout::surround_7_1
			: req_channels == AudioChannelCnt::SURROUND_5_1
				? audio_channel_layout::surround_5_1
				: audio_channel_layout::stereo;

		if (surround)
		{
			reset_force_stereo();
		}

		// The tone's position, in frames: it outlives the backend, whose thread uses it until Close.
		u64 position = 0;

		PS5AudioBackend backend;

		if (!backend.Initialized())
		{
			result.text = "sceAudioOutInit failed";
			return result;
		}

		if (!backend.Open({}, AudioFreq::FREQ_48K, AudioSampleSize::FLOAT, req_channels, layout))
		{
			result.text = "the audio port did not open (see the log)";
			return result;
		}

		const u32 channels = backend.get_channels();

		if (surround && channels != static_cast<u32>(req_channels))
		{
			backend.Close();
			result.text = fmt::format("requested %u channels, got %u (fell back to stereo)", static_cast<u32>(req_channels), channels);
			return result;
		}

		struct tone_step
		{
			double hz;
			u32 mask;
		};

		static constexpr tone_step c_stereo[] = {{440.0, 1}, {660.0, 2}, {880.0, 3}};
		static constexpr tone_step c_surround[] = {
			{440.0, 1}, {523.25, 2}, {587.33, 4}, {80.0, 8},
			{659.25, 16}, {783.99, 32}, {880.0, 64}, {987.77, 128},
		};

		backend.SetWriteCallback([&position, channels, surround](u32 bytes, void* out) -> u32
		{
			const u64 segment = surround ? 48000 : 24000; // 1.0 s per speaker, or 0.5 s L/R/Both
			constexpr u64 fade = 480;                     // 10 ms
			constexpr double pi2 = 6.283185307179586;
			constexpr float amplitude = 0.25f;

			float* samples = static_cast<float*>(out);
			const u32 frames = bytes / (channels * static_cast<u32>(sizeof(float)));
			std::memset(samples, 0, static_cast<size_t>(frames) * channels * sizeof(float));

			const tone_step* const steps = surround ? c_surround : c_stereo;
			const u32 step_count = surround ? channels : 3u;

			for (u32 i = 0; i < frames; i++, position++)
			{
				const u64 at = position % segment;
				const tone_step& step = steps[(position / segment) % step_count];
				const double edge = static_cast<double>(std::min({at + 1, segment - at, fade})) / static_cast<double>(fade);
				const float sample = amplitude * static_cast<float>(edge * std::sin(pi2 * step.hz * (static_cast<double>(position) / c_rate)));

				if (channels == 1)
				{
					samples[i] = sample;
				}
				else
				{
					for (u32 c = 0; c < channels; ++c)
					{
						if (step.mask & (1u << c))
						{
							samples[static_cast<size_t>(i) * channels + c] = sample;
						}
					}
				}
			}

			return frames * channels * static_cast<u32>(sizeof(float));
		});

		if (surround)
		{
			ps5::log::info("AUDIO", "audio-test %s: sweeping %u channels (%s), 1 s each, for %u s",
				channels == 8 ? "7.1" : "5.1", channels,
				channels == 8 ? "FL, FR, C, LFE, BL, BR, SL, SR" : "FL, FR, C, LFE, SL, SR", seconds);
		}
		else
		{
			ps5::log::info("AUDIO", "audio-test: a tone on the left channel (440 Hz), the right (660 Hz) and both (880 Hz), half a second each, for %u s", seconds);
		}

		backend.Play();

		const auto start = clock::now();

		while (ms_between(start, clock::now()) < seconds * 1000.0 && !ps5::platform::exit_requested() && backend.Operational())
		{
			sceKernelUsleep(50'000);
		}

		const double ran_s = ms_between(start, clock::now()) / 1000.0;
		backend.Pause();
		const PS5AudioBackend::stats s = backend.get_stats();
		const bool operational = backend.Operational();
		backend.SetWriteCallback(nullptr);
		backend.Close();

		const double expected = ran_s * c_rate / ps5::audio::grain_frames();
		result.ok = operational && s.errors == 0 && !s.paced_by_clock && static_cast<double>(s.grains) >= 0.9 * expected;
		result.text = fmt::format("%.1f s, %llu grains of %u frames (%.0f expected), %llu partial, %llu busy, %llu behind, %llu errors, the port held the thread %.2f ms on average%s",
			ran_s, static_cast<unsigned long long>(s.grains), ps5::audio::grain_frames(), expected, static_cast<unsigned long long>(s.partial),
			static_cast<unsigned long long>(s.busy), static_cast<unsigned long long>(s.behind), static_cast<unsigned long long>(s.errors), s.blocked_avg_ms,
			s.paced_by_clock ? ", paced by the clock (the port did not hold the thread)" : "");
		return result;
	}
}
