// RPCS3-PS5: the launcher's sounds on the console's audio output. The mix comes from shelf/shelf_sound (the interface's sounds over the
// background music of shelf/shelf_ambience); the output is the one the PS5SX2 port's frontend opens (float stereo at 48 kHz on the
// system's main port, in 512-frame grains since TB8), written by a thread of its own that mixes a grain at a time. The port is closed when
// the launcher hands the console to a game, after the music and the sounds have faded out.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <memory>

namespace ps5::launcher
{
	class sound_player
	{
	public:
		sound_player();
		~sound_player();

		sound_player(const sound_player&) = delete;
		sound_player& operator=(const sound_player&) = delete;

		// Opens the port and starts the mixer; the music, if it is on, fades in from silence. False (the reason is logged) when the console
		// refuses; play() then does nothing.
		bool start();
		// The music and the sounds fade out (a third of a second), then the port is closed.
		void stop();
		bool running() const;

		// Plays the sound `index` (a shelf::ui::sound) over what is playing.
		void play(int index);

		// The background music: 0 off, 1 low, 2 medium (Settings > Sound Settings). It fades in and out on its own.
		void set_music(int level);

	private:
		struct impl;
		std::unique_ptr<impl> m_impl;
	};
}
