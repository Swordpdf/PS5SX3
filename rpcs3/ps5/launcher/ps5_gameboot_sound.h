// RPCS3-PS5 (PS5SX3 TB23, AI-assisted; the owner: "i want the last part of the sound where it says ps3 to play with the ps3 logo shows when
// a game is started", then "From the firmware"): the PS3's game-start sound as the game boot screen plays it (ps5_launcher_gameboot.cpp).
// The sound is the firmware's own, dev_flash/vsh/resource/gameboot_stereo.ac3 from the PS3 system update the person installed: nothing
// of it is in this program. This part turns the file's AC3 into what the launcher's audio port takes (FFmpeg's AC3 decoder, which
// tools/ps5/build-ffmpeg.sh adds to RPCS3's set) and cuts the part that plays. FFmpeg and the standard library only:
// tools/ps5/tests/test-gameboot-sound-ps5.sh tests it on the host, with AC3 made there by FFmpeg's own encoder.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ps5::gameboot_sound
{
	// The launcher's audio: interleaved float stereo at 48 kHz (shelf::k_sound_rate, the port ps5_launcher_audio.cpp opens).
	inline constexpr unsigned k_rate = 48000;

	// An AC3 stream (a .ac3 file's bytes) as interleaved stereo at 48 kHz: more channels are mixed down to two (the decoder's own downmix,
	// else ITU's), one is put on both, another rate is resampled. Frames the decoder refuses are skipped. Empty, with `error` saying why,
	// when nothing could be decoded.
	std::vector<float> decode_ac3(const uint8_t* data, size_t size, std::string& error);

	// A WAV file (RIFF: PCM of 8, 16, 24 or 32 bits, or 32-bit float) as interleaved stereo at 48 kHz, as decode_ac3 does: the person's own
	// game-start sound (PPSA99303/rpcs3/gameboot/gameboot.wav). More than two channels are mixed down by their speakers (the channel mask,
	// else the WAV order for their count: 5.1 is FL FR FC LFE BL BR): the centre and the surrounds at -3 dB on both sides, the LFE left out,
	// scaled down when the mix would clip (the PS3 1.00 firmware's gameboot sound is 5.1 with the sound in the centre). Empty, with `error`
	// saying why, when it is no such WAV.
	std::vector<float> decode_wav(const uint8_t* data, size_t size, std::string& error);

	// A WAV (it begins "RIFF"), else AC3.
	std::vector<float> decode_sound(const uint8_t* data, size_t size, std::string& error);

	// The part that plays: from `from_seconds` to the end, `gain` times as loud, faded in over `fade_in` and out over `fade_out` seconds (no
	// click where it is cut). Empty when `from_seconds` is at or past the end.
	std::vector<float> excerpt(const std::vector<float>& stereo, float from_seconds, float gain, float fade_in, float fade_out);

	// At most `max_seconds` of it, its new end faded out over `fade_out` seconds (left as it is when it is shorter).
	void trim(std::vector<float>& stereo, float max_seconds, float fade_out);

	// The loudest sample's level (0 to 1 for a clip that does not clip).
	float peak(const std::vector<float>& stereo);

	// Where the sound starts: the first sample at `relative` (0.01: -40 dB) of the peak or louder, in seconds; 0 for silence.
	float onset(const std::vector<float>& stereo, float relative);

	// Seconds of interleaved stereo at k_rate.
	inline float seconds(const std::vector<float>& stereo)
	{
		return static_cast<float>(stereo.size() / 2) / static_cast<float>(k_rate);
	}
}
