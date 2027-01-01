// RPCS3-PS5: RPCS3's audio backend on the console's audio output (libSceAudioOut).
//
// cellAudio (and sys_rsxaudio) mix into a ring buffer and let the backend pull from it: Cubeb, XAudio2 and FAudio have the system's audio
// thread call a write callback whenever the device wants bytes. The console has no callback. Its port takes one grain (a multiple of 256
// frames) per call of sceAudioOutOutput, and the call returns when the port has taken the grain before, which is what paces a caller at
// the hardware's 48 kHz. So this backend runs a thread of its own: it asks the write callback for a grain, hands it to the port, and
// goes round again. What the callback cannot give (the mixer has not filled the ring buffer yet, or fell behind) repeats the last sample,
// as Cubeb's backend does.
//
// The port is the MAIN port of the system user (the same open the launcher's sounds make: it closes its port before a game starts and
// opens it again afterwards), at 48 kHz in mono, stereo, or 8-channel surround (float or 16-bit). Layouts of 3-6 channels are packed
// into an 8-channel port grain with the unused slots silent; 7.1 streams directly via 8CH_STD (with fallback to remapped 8CH or stereo).
//
// The setting that selects it is RPCS3's "Audio / Renderer: Cubeb" (the default), which in every RPCS3 build means the platform's own
// audio; "Null" stays silent.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/Audio/AudioBackend.h"
#include "ps5/audio/ps5_audio_layout.h"

#include <pthread.h>

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

class PS5AudioBackend final : public AudioBackend
{
public:
	// What the feeder thread has done since Open. A grain is one call of the write callback and one of sceAudioOutOutput.
	struct stats
	{
		u64 grains = 0;    // handed to the port
		u64 empty = 0;     // the callback gave nothing (the mixer has not started, or the game's audio is silent): the grain repeated the last sample
		u64 partial = 0;   // it gave less than a grain: the rest repeated the last sample
		u64 busy = 0;      // the callback's lock was not free in time: the grain was silence
		u64 behind = 0;    // sceAudioOutOutput came back at once: the port had a free slot, so the thread was a grain behind
		u64 errors = 0;    // sceAudioOutOutput failed
		double blocked_total_ms = 0.0; // how long sceAudioOutOutput held the thread, all calls together
		double blocked_avg_ms = 0.0;   // ... on average (a grain is 10.7 ms at 512 frames); get_stats() fills it in
		double blocked_max_ms = 0.0;   // ... at most, since the log's last window
		double fill_max_ms = 0.0;      // the most time the write callback took, likewise
		bool paced_by_clock = false;   // the port did not pace the thread, so the clock does
	};

	PS5AudioBackend();
	~PS5AudioBackend() override;

	PS5AudioBackend(const PS5AudioBackend&) = delete;
	PS5AudioBackend& operator=(const PS5AudioBackend&) = delete;

	std::string_view GetName() const override { return "PS5 AudioOut"sv; }

	bool Initialized() override;
	bool Operational() override;

	bool Open(std::string_view dev_id, AudioFreq freq, AudioSampleSize sample_size, AudioChannelCnt ch_cnt, audio_channel_layout layout) override;
	void Close() override;

	f64 GetCallbackFrameLen() override;

	void Play() override;
	void Pause() override;

	stats get_stats();

private:
	static void* thread_entry(void* self);
	void run();

	// Fills one grain for the port from the write callback (or with silence). Returns what was wrong with it, for the counters.
	enum class fill_result
	{
		full,
		partial,
		empty,
		busy,
	};

	fill_result fill(u8* buffer);

	bool m_init_ok = false;
	std::atomic<int> m_port{-1};
	std::atomic<bool> m_quit{false};
	std::atomic<bool> m_failed{false};
	pthread_t m_thread{};
	bool m_thread_running = false;

	u32 m_grain_frames = 512;
	u32 m_frame_bytes = 8;
	u32 m_grain_bytes = 0;
	u32 m_port_grain_bytes = 0;
	bool m_std_order = false;
	std::vector<u8> m_storage; // two port grains, each at a 256-byte boundary
	std::vector<u8> m_scratch; // logical grain buffer when packing/remapping into 8ch; empty on direct paths
	u8* m_buffers[2]{};

	std::array<u8, ps5::audio::c_max_frame_bytes> m_last_sample{}; // under m_cb_mutex

	std::mutex m_stats_mutex;
	stats m_stats{};
};

namespace ps5::audio
{
	// The grain the backend opens its port with, in frames: 256, 512, 768 ... 2048 (the console's own choices). 512 by default (10.7 ms at 48
	// kHz): a grain of 256 leaves the thread 5.3 ms to come back in, which a loaded console does not always give. Applies to ports opened
	// from now on. False (and nothing changes) for another value.
	bool set_grain_frames(unsigned frames);
	unsigned grain_frames();

	void reset_force_stereo();

	struct probe_result
	{
		bool ok = false;
		std::string text;
	};

	// boot.txt's "audio-test [5.1|7.1] [seconds]": plays a stereo tone (0.5 s L/R/Both) or a 1 s/speaker surround sweep.
	probe_result probe(unsigned seconds, AudioChannelCnt channels = AudioChannelCnt::STEREO);
}
