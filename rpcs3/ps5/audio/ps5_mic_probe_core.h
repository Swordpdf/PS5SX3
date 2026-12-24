// PS5SX3 TB18.5 (AI-assisted): the microphone probe's parts that need no console (ps5_mic_probe.h says what the probe is for): the calls it
// looks up and their NIDs, the order it opens a port in, the level of what it hears, and what came of it. Plain C++, so the host test
// (tools/ps5/tests/test-micprobe-ps5.sh) checks them on a PC.
//
// The calls are the PS4's, which the PS5 keeps. Their shapes as the public PS4 emulator shadPS4 has them (src/core/libraries/audio/
// audioin.h); PS5SX2's ProsperoMic.cpp reads the PS5's microphone with the first three:
//   int sceAudioInOpen(int user, unsigned type, unsigned index, unsigned samples, unsigned rate, unsigned param)   a port (>= 0), or an error
//   int sceAudioInInput(int port, void* samples)   waits for the port's next block: its sample count, or an error
//   int sceAudioInClose(int port)
//   int sceAudioInHqOpen(...)                       sceAudioInOpen's parameters
//   int sceAudioInGetSilentState(int port)          why the port hears silence: bits, 0 for none
//   int sceAudioInInit(void)
// Types: 0 voice chat, 1 general, 5 voice recognition. Param 0 is signed 16-bit mono. No Sony header is used.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ps5::audio::micprobe
{
	// A call the probe looks up while the title runs: by its name (libkernel's sceKernelDlsym turns a name into the NID a module exports it
	// under), else by the NID itself. The NIDs are the name's usual hash (the host test computes each one again); the PS5 3.20 firmware's
	// export list has them.
	struct symbol
	{
		const char* name;
		const char* nid;
	};

	inline constexpr symbol open_call{"sceAudioInOpen", "5NE8Sjc7VC8"};
	inline constexpr symbol input_call{"sceAudioInInput", "LozEOU8+anM"};
	inline constexpr symbol close_call{"sceAudioInClose", "Jh6WbHhnI68"};
	inline constexpr symbol hq_open_call{"sceAudioInHqOpen", "nya-R5gDYhM"};
	inline constexpr symbol silent_state_call{"sceAudioInGetSilentState", "BohEAQ7DlUE"};
	inline constexpr symbol init_call{"sceAudioInInit", "SxQprgjttKE"};
	inline constexpr symbol sysmodule_load_call{"sceSysmoduleLoadModule", "g8cM39EUZ6o"};
	inline constexpr symbol sysmodule_load_internal_call{"sceSysmoduleLoadModuleInternal", "39iV5E1HoCk"};

	inline constexpr symbol all_calls[] = {open_call, input_call, close_call, hq_open_call, silent_state_call, init_call, sysmodule_load_call,
		sysmodule_load_internal_call};

	// The system module loader's IDs, the PS4's (OpenOrbis' public orbis/_types/sysmodule.h): libSceAudioIn itself, through the internal
	// loader (ORBIS_SYSMODULE_INTERNAL_AUDIOIN), and the voice library (ORBIS_SYSMODULE_VOICE, libSceVoice), whose voice capture is
	// libSceAudioIn's, so that loading it may bring libSceAudioIn along. Tried only when the process has the loader (TB16.5's consoles: never).
	constexpr uint32_t sysmodule_internal_audio_in = 0x80000002;
	constexpr uint32_t sysmodule_voice = 0x001A;

	// The ports tried, in PS5SX2's order: the general type, voice chat, voice recognition, at 16 kHz, then at 48 kHz. Each is opened once (and
	// closed again), and the first that opened is the one read.
	struct open_try
	{
		uint32_t type;
		uint32_t rate;
	};

	inline constexpr open_try open_tries[] = {{1, 16000}, {0, 16000}, {5, 16000}, {1, 48000}, {0, 48000}, {5, 48000}};

	constexpr uint32_t block_samples = 256;   // a port's block: the samples one sceAudioInInput gives
	constexpr uint32_t param_s16_mono = 0;
	constexpr int32_t system_user = 255;      // the system's user, which the audio output's main port opens with (ps5_sce.h)
	constexpr unsigned read_ms = 2000;        // how long a port is read
	constexpr unsigned window_ms = 250;       // the level is logged for each quarter of a second
	constexpr unsigned time_limit_ms = 10000; // the whole probe, from its thread's start

	// The level of 16-bit samples: their RMS, the lowest and the highest.
	constexpr double dbfs_floor = -120.0; // the dBFS of silence

	struct level
	{
		uint64_t samples = 0;
		double sum_squares = 0.0;
		int32_t min = 0; // 0 before the first sample
		int32_t max = 0;

		void add(const int16_t* s, size_t n)
		{
			for (size_t i = 0; s && i < n; i++)
			{
				const int32_t v = s[i];

				if (samples++ == 0)
				{
					min = v;
					max = v;
				}
				else
				{
					min = v < min ? v : min;
					max = v > max ? v : max;
				}

				sum_squares += static_cast<double>(v) * v;
			}
		}

		double rms() const
		{
			return samples ? std::sqrt(sum_squares / static_cast<double>(samples)) : 0.0;
		}

		// The largest distance from 0 (32768 for -32768).
		int32_t peak() const
		{
			const int32_t low = min < 0 ? -min : min;
			const int32_t high = max < 0 ? -max : max;
			return low > high ? low : high;
		}

		bool all_zero() const
		{
			return min == 0 && max == 0;
		}

		// The RMS against full scale (32768), in dB.
		double dbfs() const
		{
			const double r = rms();
			const double db = r > 0.0 ? 20.0 * std::log10(r / 32768.0) : dbfs_floor;
			return db < dbfs_floor ? dbfs_floor : db;
		}
	};

	// Cuts a stream of samples into windows of `size` samples (a quarter of a second at the port's rate), whatever the blocks it comes in,
	// and keeps the loudest and the quietest window's RMS. add() calls done(index, level) for each window it completes; what is left at the
	// end, shorter than a window, is in total() only.
	class level_windows
	{
	public:
		explicit level_windows(uint64_t size)
			: m_size(size ? size : 1)
		{
		}

		template <typename F>
		void add(const int16_t* s, size_t n, F&& done)
		{
			while (s && n)
			{
				const uint64_t room = m_size - m_current.samples;
				const size_t take = n < room ? n : static_cast<size_t>(room);
				m_current.add(s, take);
				m_total.add(s, take);
				s += take;
				n -= take;

				if (m_current.samples == m_size)
				{
					const double r = m_current.rms();
					m_loudest = m_count == 0 || r > m_loudest ? r : m_loudest;
					m_quietest = m_count == 0 || r < m_quietest ? r : m_quietest;
					done(m_count++, static_cast<const level&>(m_current));
					m_current = level{};
				}
			}
		}

		const level& total() const { return m_total; }
		uint64_t windows() const { return m_count; }
		double loudest_rms() const { return m_loudest; }
		double quietest_rms() const { return m_quietest; }

		// How far apart the loudest and the quietest window are, in dB (an RMS under 1 counts as 1); 0 with fewer than two windows. Talking
		// or clapping during the read moves it well above what a steady noise does.
		double swing_db() const
		{
			if (m_count < 2)
			{
				return 0.0;
			}

			const double high = m_loudest > 1.0 ? m_loudest : 1.0;
			const double low = m_quietest > 1.0 ? m_quietest : 1.0;
			return 20.0 * std::log10(high / low);
		}

	private:
		uint64_t m_size;
		level m_current;
		level m_total;
		uint64_t m_count = 0;
		double m_loudest = 0.0;
		double m_quietest = 0.0;
	};

	// sceAudioInGetSilentState's bits, as shadPS4 names them: no device, a lower priority than another user of the microphone, and a format
	// the device cannot give. Other bits are shown as they are.
	constexpr int32_t silent_no_device = 0x1;
	constexpr int32_t silent_low_priority = 0x2;
	constexpr int32_t silent_unable_format = 0x8;

	// What sceAudioInGetSilentState answered, in words: an error code, "0 (not silent)" or the bits.
	inline std::string silent_state_text(int32_t state)
	{
		char b[64];

		if (state < 0)
		{
			std::snprintf(b, sizeof(b), "error 0x%08x", static_cast<uint32_t>(state));
			return b;
		}

		if (state == 0)
		{
			return "0 (not silent)";
		}

		struct named
		{
			int32_t bit;
			const char* words;
		};

		static constexpr named names[] = {{silent_no_device, "no device"}, {silent_low_priority, "a lower priority than another user"},
			{silent_unable_format, "a format the device cannot give"}};

		std::snprintf(b, sizeof(b), "0x%x", static_cast<uint32_t>(state));
		std::string out = b;
		const char* sep = ": ";

		for (const named& n : names)
		{
			if (state & n.bit)
			{
				out += sep;
				out += n.words;
				sep = ", ";
			}
		}

		if (const int32_t other = state & ~(silent_no_device | silent_low_priority | silent_unable_format))
		{
			std::snprintf(b, sizeof(b), "%sother bits 0x%x", sep, static_cast<uint32_t>(other));
			out += b;
		}

		return out;
	}

	// What came of the probe.
	enum class outcome
	{
		no_library,   // libSceAudioIn could not be had: not in the process, and no way to load it worked
		no_functions, // a module answered for it without sceAudioInOpen and sceAudioInInput
		open_refused, // every open was refused
		no_samples,   // a port opened, but sceAudioInInput gave no samples
		no_device,    // only zeros, and the port says it has no device
		zeros,        // only zeros otherwise: the mute, or the system keeps the microphone from the title
		quiet,        // samples that are not all 0, none of them loud
		sound,        // something was heard
	};

	// A sample at least this far from 0 (-30 dBFS) is sound: talking or a clap near the controller is well above it, a quiet room's noise
	// well below.
	constexpr int32_t sound_peak = 1024;

	struct facts
	{
		bool library = false;   // libSceAudioIn was found or loaded
		bool functions = false; // sceAudioInOpen and sceAudioInInput were found
		bool opened = false;    // a port opened
		level total;            // everything read from it
		bool silent_known = false;
		int32_t silent_state = 0; // sceAudioInGetSilentState after the read, when known
	};

	inline outcome judge(const facts& f)
	{
		if (!f.library)
		{
			return outcome::no_library;
		}

		if (!f.functions)
		{
			return outcome::no_functions;
		}

		if (!f.opened)
		{
			return outcome::open_refused;
		}

		if (f.total.samples == 0)
		{
			return outcome::no_samples;
		}

		if (f.total.all_zero())
		{
			return f.silent_known && f.silent_state > 0 && (f.silent_state & silent_no_device) ? outcome::no_device : outcome::zeros;
		}

		return f.total.peak() >= sound_peak ? outcome::sound : outcome::quiet;
	}

	// The outcome's word, for the last line and the notification.
	inline const char* outcome_word(outcome o)
	{
		switch (o)
		{
		case outcome::no_library: return "NO LIBRARY";
		case outcome::no_functions: return "NO FUNCTIONS";
		case outcome::open_refused: return "OPEN REFUSED";
		case outcome::no_samples: return "NO SAMPLES";
		case outcome::no_device: return "NO MICROPHONE";
		case outcome::zeros: return "SILENCE";
		case outcome::quiet: return "QUIET";
		case outcome::sound: return "SOUND";
		}

		return "?";
	}

	// What it means for cellMic, whose capture is to be written over sceAudioIn (ps5_openal_stub.cpp).
	inline const char* outcome_meaning(outcome o)
	{
		switch (o)
		{
		case outcome::no_library:
			return "the title cannot reach libSceAudioIn (every way above failed): cellMic's capture would need the PS5SX3 Helper, which loads "
			       "system libraries by path";
		case outcome::no_functions:
			return "a module answered for libSceAudioIn without sceAudioInOpen and sceAudioInInput (the lookups above): cellMic's capture would "
			       "need the PS5SX3 Helper";
		case outcome::open_refused:
			return "the title has libSceAudioIn's calls, but every open was refused (the codes above): cellMic's capture would need the PS5SX3 "
			       "Helper";
		case outcome::no_samples:
			return "a port opened, but sceAudioInInput gave no samples (its answers above): cellMic's capture would need the PS5SX3 Helper";
		case outcome::no_device:
			return "the title's way to the microphone works, but the system says this user has none (no DualSense, or no headset on it)";
		case outcome::zeros:
			return "a port opened and gave samples, all 0: the controller's mute was on, or the system gives the title silence (the silent state "
			       "above); read again with the mute off before deciding";
		case outcome::quiet:
			return "the title reads the microphone through sceAudioIn, but only a low level came (nobody talked or clapped near it, or it is "
			       "turned down): cellMic's capture can live in the title; read again louder to be sure";
		case outcome::sound:
			return "the title hears the microphone through sceAudioIn, found while it runs: cellMic's capture can live in the title";
		}

		return "?";
	}
}
