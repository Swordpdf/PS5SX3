// RPCS3-PS5: the screen shown when a game starts: the PS3's own "PLAYSTATION 3" wordmark on black, fading in with a shine passing over it and
// fading out, before the display is let go of and the game is booted. The picture is the one in the PS3's firmware (see
// tools/ps5/make-gameboot-wordmark.py); it is part of this program, nothing is read at run time. PS5SX3 TB23: and the PS3's game-start
// sound with it, read from the firmware the person installed (dev_flash/vsh/resource/gameboot_stereo.ac3; ps5_gameboot_sound.h), on an
// audio port of its own; the screen lasts as long as the sound.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_launcher_display.h"
#include "ps5/shelf/shelf_text.h"

namespace ps5::launcher
{
	// True when the screen is turned off by the person (a file named no-boot-screen.txt in the config folder).
	bool game_boot_screen_disabled();

	// Plays the screen on the open display for about three seconds (TB23: or as long as the sound). False when drawing failed (the caller
	// closes the display and goes on). `splash_hidden` is set once the first frame is shown and the console's launch splash has been taken
	// away. TB23: `with_sound` (the interface's sounds are on, Settings > Sound Settings) plays the firmware's game-start sound with it,
	// unless the flag file nobootsound is in PPSA99303/rpcs3/flags/ or the firmware has none.
	bool play_game_boot_screen(display& disp, shelf::text_atlas& atlas, bool& splash_hidden, bool with_sound);
}
