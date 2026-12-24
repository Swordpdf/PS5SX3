// RPCS3-PS5: the HUD of every game, for the testers' reports and the owner's wish (2026-10-16): "the fps and the res should be up on there at
// all times" (video/ps5_hud.cpp; its text in video/ps5_hud_layout.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

// Says in the log what a game's HUD shows, and warns when there is no font to draw with. Emu/RSX/RSXThread.cpp calls it after the overlays'
// resets. Does nothing without the native interface (the Null renderer has no overlays).
void ps5_report_hud();

// Whether the performance overlay (the FPS and RES box) is built even where "Performance Overlay: Enabled" is off, which is the case in
// every game: Emu/RSX/Overlays/overlay_perf_metrics.cpp asks. False when the developer's file logs/hud-off is there, when the player turned
// the in-game overlay off (PS5SX3 TB11, below), or when there is no font to draw it with (drawing text without one ends the RSX thread, as it always did).
bool ps5_hud_counter_forced();

// "on", "off (logs/hud-off)", "off (Settings: In-game overlay)" or "off (no font)": the boot log's and the session log's word for it.
const char* ps5_hud_state_text();

// PS5SX3 TB11 (the owner): the player's switch, Settings > Display Settings > "In-game overlay" (On, the default, or Off). The launcher sets it
// before each game it starts (ps5/launcher/ps5_launcher.cpp); it is read when the game's RSX thread starts, as logs/hud-off is. Off: the
// FPS and RES box is not forced (RPCS3's "Performance Overlay" setting decides, a game's own configuration's included). logs/hud-off still turns
// it off whatever the switch says.
void ps5_hud_set_player_choice(bool on);
