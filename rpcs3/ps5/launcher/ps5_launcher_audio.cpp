// RPCS3-PS5: the launcher's sounds on the console's audio output (see ps5_launcher_audio.h).
//
// The calls are libSceAudioOut's, as the PS5SX2 port's frontend makes them (the same open: system user 255, the main port, format 4
// = float stereo). sceAudioOutOutput blocks until the previous grain has been consumed, which paces the mixer thread. The host harness
// has the same calls (tools/ps5/host/sce_host.cpp: a port paced by the clock, which writes what it plays to PS5_HOST_AUDIO_OUT if set).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_audio.h"

#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/shelf/shelf_sound.h"
#include "ps5/shelf/shelf_thread.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <thread>

namespace ps5::launcher
{
	struct sound_player::impl
	{
		// Frames a call of sceAudioOutOutput plays: 10.7 ms, as the game's audio feeder (TB8: 256 before the music; a port takes one grain
		// ahead, so a late thread has a whole grain of slack, and a sound starts at most a grain later).
		static constexpr unsigned grain = 512;

		// Made at the first start (the sounds are rendered then) and kept: the music goes on where it was when the shelf comes back.
		std::unique_ptr<shelf::sound_mixer> mixer;
		std::atomic<bool> quit{false};
		shelf::worker_thread thread;
		int handle = -1;
		int music = 0;

		void run()
		{
			// The music plays all the time now: a grain that comes late is heard as a gap, where a late tick was not. Like the game's audio
			// feeder (ps5/audio/ps5_audio_backend.cpp), the thread asks for 450 on the console's scale (256 the highest, 700 a new thread's):
			// it is awake for a few hundredths of a millisecond every 10.7 ms and must be on the CPU when its grain is due.
			int before = -1;
			scePthreadGetprio(pthread_self(), &before);
			const int result = scePthreadSetprio(pthread_self(), 450);
			ps5::log::info("AUDIO", "the launcher's mixer thread: priority %d, asked for 450: 0x%x", before, static_cast<unsigned>(result));

			alignas(64) float buffer[grain * 2];

			while (!quit.load(std::memory_order_relaxed))
			{
				mixer->mix(buffer, grain);
				sceAudioOutOutput(handle, buffer);
			}
		}
	};

	sound_player::sound_player()
		: m_impl(std::make_unique<impl>())
	{
	}

	sound_player::~sound_player()
	{
		stop();
	}

	bool sound_player::start()
	{
		if (m_impl->handle >= 0)
		{
			return true;
		}

		if (!m_impl->mixer)
		{
			// The music's seed is the clock: each start of the title has its own.
			m_impl->mixer = std::make_unique<shelf::sound_mixer>(static_cast<uint32_t>(std::time(nullptr)));
		}

		m_impl->mixer->restart();
		m_impl->mixer->set_music(m_impl->music);

		// The title's own audio (RPCS3's) may call this again later and ignore the error of the second call.
		const int init = sceAudioOutInit();
		m_impl->handle = sceAudioOutOpen(255, 0, 0, impl::grain, shelf::k_sound_rate, 4);
		ps5::log::info("AUDIO", "sceAudioOutInit 0x%x, port %d (float stereo, %d Hz, %u-frame grains)", static_cast<unsigned>(init), m_impl->handle,
			shelf::k_sound_rate, impl::grain);

		if (m_impl->handle < 0)
		{
			m_impl->handle = -1;
			return false;
		}

		m_impl->quit = false;

		if (!m_impl->thread.start([this] { m_impl->run(); }, 512u << 10))
		{
			ps5::log::error("AUDIO", "the mixer thread could not be started");
			sceAudioOutClose(m_impl->handle);
			m_impl->handle = -1;
			return false;
		}

		return true;
	}

	void sound_player::stop()
	{
		if (m_impl->handle < 0)
		{
			return;
		}

		// The music and the sounds fade out rather than stop in the middle of a wave (a click), then two more grains of silence go out.
		m_impl->mixer->fade_out(0.3f);
		const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);

		while (!m_impl->mixer->silent() && std::chrono::steady_clock::now() < until)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}

		std::this_thread::sleep_for(std::chrono::milliseconds(24));
		m_impl->quit = true;
		m_impl->thread.join(); // it is inside sceAudioOutOutput for at most one grain (11 ms)
		sceAudioOutClose(m_impl->handle);
		m_impl->handle = -1;
		ps5::log::info("AUDIO", "the launcher's sound stopped (%s): %llu grains mixed, the longest with the music %u us (a grain lasts %u)",
			m_impl->mixer->silent() ? "faded out" : "cut: the fade did not end in time", static_cast<unsigned long long>(m_impl->mixer->grains()),
			m_impl->mixer->longest_music_grain_us(), impl::grain * 1000000u / shelf::k_sound_rate);
	}

	bool sound_player::running() const
	{
		return m_impl->handle >= 0;
	}

	void sound_player::play(int index)
	{
		if (m_impl->handle >= 0)
		{
			m_impl->mixer->play(index);
		}
	}

	void sound_player::set_music(int level)
	{
		m_impl->music = level;

		if (m_impl->mixer)
		{
			m_impl->mixer->set_music(level);
		}
	}
}
