// RPCS3-PS5: the screen shown when a game starts (see ps5_launcher_gameboot.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_gameboot.h"
#include "ps5_gameboot_sound.h"

#include "Emu/vfs_config.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/shelf/shelf_paint.h"
#include "ps5/shelf/shelf_render.h"
#include "ps5/shelf/shelf_thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <vector>

namespace ps5::launcher
{
	namespace
	{
#include "ps5_gameboot_wordmark.inc"

		// The wordmark as RGBA8: white, the stored alpha as its opacity.
		std::vector<uint8_t> wordmark_pixels()
		{
			std::vector<uint8_t> px(static_cast<size_t>(k_wordmark_w) * k_wordmark_h * 4, 255);
			size_t out = 0;

			for (size_t i = 0; i + 1 < sizeof(k_wordmark_rle) && out < static_cast<size_t>(k_wordmark_w) * k_wordmark_h; i += 2)
			{
				const unsigned count = k_wordmark_rle[i];
				const uint8_t value = k_wordmark_rle[i + 1];

				for (unsigned n = 0; n < count && out < static_cast<size_t>(k_wordmark_w) * k_wordmark_h; n++, out++)
				{
					px[out * 4 + 3] = value;
				}
			}

			return px;
		}

		float smooth(float t)
		{
			t = std::clamp(t, 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}

		// Seconds: black, the wordmark comes up, a shine passes over it, it goes, black again. (TB23: with a sound, the fade-out waits for
		// its end.)
		constexpr float k_in_start = 0.30f;
		constexpr float k_in_end = 1.30f;
		constexpr float k_out_start = 2.45f;
		constexpr float k_out_end = 3.20f;
		constexpr float k_total = 3.40f;

		// PS5SX3 TB23 (AI-assisted; the owner: "i want the last part of the sound where it says ps3 to play with the ps3 logo shows when a game
		// is started"): the PS3's game-start sound with the wordmark. Firmware 4.x has none (the owner's PS5 Pro's dev_flash/vsh/resource holds
		// only coldboot_stereo/multi.ac3, the power-on sound, which is not it), so it is the person's own file first:
		// PPSA99303/rpcs3/gameboot/gameboot.wav (or .ac3); else the firmware's gameboot_stereo.ac3 where a firmware still has one (early ones
		// did: the owner's copy of firmware 1.00's, a 5.1 WAV, is 0.5 s of silence and then 2.3 s of the sound, in the centre, peaking at 0.135).
		// Nothing of it is in this program. Its leading silence is skipped so that it starts with the wordmark's fade-in; a quiet one (the PS3's
		// sounds are) is brought up to a normal level; at most k_sound_max seconds of it play.
		constexpr float k_sound_max = 8.0f;
		constexpr float k_sound_peak = 0.45f; // a quieter file's loudest sample is brought to this, at most 8 times as loud (louder ones stay)

		struct boot_sound
		{
			std::vector<float> pcm; // interleaved stereo at 48 kHz
			std::string path;
		};

		boot_sound load_boot_sound()
		{
			struct candidate
			{
				std::string path;
				bool firmware;
			};

			const std::string own = ps5::paths::root() + "/gameboot/";
			const candidate candidates[] = {
				{own + "gameboot.wav", false},
				{own + "gameboot.ac3", false},
				{g_cfg_vfs.get_dev_flash() + "vsh/resource/gameboot_stereo.ac3", true},
				{g_cfg_vfs.get_dev_flash() + "vsh/resource/gameboot_multi.ac3", true},
			};

			for (const candidate& c : candidates)
			{
				const fs::file file(c.path);

				if (!file)
				{
					continue;
				}

				if (file.size() > (32u << 20))
				{
					ps5::log::warning("LAUNCHER", "game boot sound: %s is larger than 32 MB: not played", c.path.c_str());
					continue;
				}

				const std::vector<uint8_t> bytes = file.to_vector<uint8_t>();
				std::string error;
				std::vector<float> pcm = ps5::gameboot_sound::decode_sound(bytes.data(), bytes.size(), error);

				if (pcm.empty())
				{
					ps5::log::warning("LAUNCHER", "game boot sound: %s could not be played: %s", c.path.c_str(), error.c_str());
					continue;
				}

				const float peak = ps5::gameboot_sound::peak(pcm);
				const float gain = peak > 0.0f && peak < k_sound_peak ? std::min(8.0f, k_sound_peak / peak) : 1.0f;
				const float from = std::max(0.0f, ps5::gameboot_sound::onset(pcm, 0.01f) - 0.05f);
				pcm = ps5::gameboot_sound::excerpt(pcm, from, gain, 0.005f, 0.02f);
				ps5::gameboot_sound::trim(pcm, k_sound_max, 0.3f);
				ps5::log::info("LAUNCHER", "game boot sound: %s, %.2f s from %.2f s (peak %.3f, gain %.2f)", c.path.c_str(),
					static_cast<double>(ps5::gameboot_sound::seconds(pcm)), static_cast<double>(from), static_cast<double>(peak), static_cast<double>(gain));
				return {std::move(pcm), c.path};
			}

			static std::atomic<bool> s_told{false};

			if (!s_told.exchange(true))
			{
				ps5::log::info("LAUNCHER", "game boot sound: none (the firmware has no gameboot_stereo.ac3; a WAV in %sgameboot.wav plays with the screen)", own.c_str());
			}

			return {};
		}

		// The sound on an audio port of its own (the launcher's own port is closed by now), written by a thread in grains as the launcher's
		// mixer does (ps5_launcher_audio.cpp: float stereo at 48 kHz, 512 frames a call, which blocks until the last one is played).
		class sound_out
		{
		public:
			~sound_out()
			{
				finish(true);
			}

			// Plays `pcm` after `lead_seconds` of silence. False (logged) when the console gives no port or thread.
			bool start(std::vector<float> pcm, float lead_seconds)
			{
				m_pcm.assign(static_cast<size_t>(lead_seconds * static_cast<float>(ps5::gameboot_sound::k_rate)) * 2, 0.0f);
				m_pcm.insert(m_pcm.end(), pcm.begin(), pcm.end());
				sceAudioOutInit(); // (already done by the launcher's sounds: its error is ignored)
				m_port = sceAudioOutOpen(255, 0, 0, k_grain, ps5::gameboot_sound::k_rate, 4);

				if (m_port < 0)
				{
					ps5::log::warning("LAUNCHER", "game boot sound: no audio port (0x%x)", static_cast<unsigned>(m_port));
					m_port = -1;
					return false;
				}

				m_stop = false;

				if (!m_thread.start([this] { run(); }, 256u << 10))
				{
					ps5::log::warning("LAUNCHER", "game boot sound: its thread could not be started");
					sceAudioOutClose(m_port);
					m_port = -1;
					return false;
				}

				return true;
			}

			// Waits for the sound's end (it ends before the screen does; `now`: at once, as when the screen failed), then closes the port.
			void finish(bool now = false)
			{
				if (m_port < 0)
				{
					return;
				}

				if (now)
				{
					m_stop = true;
				}

				m_thread.join();
				sceAudioOutClose(m_port);
				m_port = -1;
			}

		private:
			static constexpr unsigned k_grain = 512;

			void run()
			{
				scePthreadSetprio(pthread_self(), 450); // (the launcher's mixer's: on the CPU when its grain is due)
				alignas(64) float grain[k_grain * 2];
				const size_t end = m_pcm.size() + k_grain * 2 * 2; // (and two grains of silence)

				for (size_t at = 0; at < end && !m_stop.load(std::memory_order_relaxed); at += k_grain * 2)
				{
					for (size_t i = 0; i < k_grain * 2; i++)
					{
						grain[i] = at + i < m_pcm.size() ? std::clamp(m_pcm[at + i], -1.0f, 1.0f) : 0.0f;
					}

					sceAudioOutOutput(m_port, grain);
				}
			}

			std::vector<float> m_pcm;
			int m_port = -1;
			std::atomic<bool> m_stop{false};
			shelf::worker_thread m_thread;
		};
	}

	bool game_boot_screen_disabled()
	{
		return fs::is_file(ps5::paths::config_dir() + "no-boot-screen.txt");
	}

	bool play_game_boot_screen(display& disp, shelf::text_atlas& atlas, bool& splash_hidden, bool with_sound)
	{
		const std::vector<uint8_t> px = wordmark_pixels();
		shelf::texture* tex = disp.renderer().create_texture(k_wordmark_w, k_wordmark_h, VK_FORMAT_R8G8B8A8_UNORM, px.data());

		if (!tex)
		{
			ps5::log::warning("LAUNCHER", "the game boot screen's picture could not be made: %s", disp.renderer().error().c_str());
			return false;
		}

		// TB23: the sound, and the screen as long as it: the wordmark fades out as the sound ends.
		boot_sound sound;

		if (with_sound && !fs::is_file(ps5::paths::root() + "/flags/nobootsound"))
		{
			sound = load_boot_sound();
		}

		const float sound_end = sound.pcm.empty() ? 0.0f : k_in_start + ps5::gameboot_sound::seconds(sound.pcm);
		const float out_end = std::max(k_out_end, sound_end + 0.10f);
		const float out_start = out_end - (k_out_end - k_out_start);
		const float total = out_end + (k_total - k_out_end);
		sound_out player;

		if (!sound.pcm.empty())
		{
			player.start(std::move(sound.pcm), k_in_start);
		}

		shelf::painter painter(atlas);
		const auto t0 = std::chrono::steady_clock::now();
		bool ok = true;

		for (;;)
		{
			const float t = std::chrono::duration<float>(std::chrono::steady_clock::now() - t0).count();

			if (t >= total)
			{
				break;
			}

			const float fade_in = smooth((t - k_in_start) / (k_in_end - k_in_start));
			const float fade_out = 1.0f - smooth((t - out_start) / (out_end - out_start));
			const float alpha = fade_in * fade_out;
			// A slow drift outwards while it is there, and the shine: the letters come up a little dim and the light passes over them.
			const float grow = 1.0f + 0.035f * smooth((t - k_in_start) / (out_end - k_in_start));
			const float shine_pos = -1.0f + 3.0f * smooth((t - 1.0f) / 1.5f);
			const float base = 0.62f + 0.25f * smooth((t - k_in_start) / (k_in_end - k_in_start));

			painter.begin(static_cast<float>(disp.width()), static_cast<float>(disp.height()));

			const float w = 1120.0f * grow;
			const float h = w * static_cast<float>(k_wordmark_h) / static_cast<float>(k_wordmark_w);
			const shelf::rect r{painter.width() * 0.5f - w * 0.5f, painter.height() * 0.5f - h * 0.5f, w, h};
			painter.picture(tex, r, 0.0f, shelf::color(base, base, base, alpha), shelf::color(1.0f, 1.0f, 1.0f, 0.55f * alpha), shine_pos);

			shelf::frame frame;
			frame.bg.exposure = 0.0f; // black: nothing of the shelf's background
			frame.bg.accent[3] = 0.0f;
			frame.bg.scrim[0] = frame.bg.scrim[1] = frame.bg.scrim[2] = frame.bg.scrim[3] = 0.0f;
			frame.bg.dim = 0.0f;
			frame.ui = &painter;
			frame.atlas = &atlas;

			if (!disp.draw(frame))
			{
				ps5::log::warning("LAUNCHER", "the game boot screen stopped: %s", disp.error().c_str());
				ok = false;
				break;
			}

			if (!splash_hidden)
			{
				// The launch splash is drawn above the title's frames until it is hidden.
				splash_hidden = true;
				const int32_t hidden = sceSystemServiceHideSplashScreen();
				ps5::log::stage("launcher: game boot screen: first frame presented; splash screen hidden (0x%08x)", static_cast<unsigned>(hidden));
			}
		}

		player.finish(!ok);
		disp.renderer().wait_idle();
		disp.renderer().destroy_texture(tex);
		return ok;
	}
}
