// RPCS3-PS5: the HUD of every game: the FPS and RES box. The owner's wish (2026-10-16): "the fps and the res should be up on there at all times".
// It is RPCS3's performance overlay (Emu/RSX/Overlays/overlay_perf_metrics.cpp), built in every game whatever "Performance Overlay: Enabled"
// says (ps5_hud_counter_forced below); the setting only chooses more than FPS and RES. The small Discord mark at the bottom left that was here
// too is gone since TB26 (the owner: "remove the ads on the bottom").
//
// The developer's switch is an empty file <root>/logs/hud-off (A/B cost runs, clean footage); it is in no tester text. PS5SX3 TB11 (the owner):
// the player's, Settings > Display Settings > "In-game overlay" (ps5_hud_set_player_choice). Without a font to draw
// with (a console with no PS3 firmware, where only test programs run) it is not built: drawing text then ends the RSX thread.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlays.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5_hud.h"
#include "ps5_hud_layout.h"

#include <atomic>

namespace
{
	enum class hud_state
	{
		on,
		switched_off,
		player_off, // PS5SX3 TB11: Settings > Display Settings > In-game overlay: Off
		no_font
	};

	std::atomic<bool> s_player_on{true}; // the player's switch, as the launcher last set it

	constexpr f32 k_probe_font_pt = 9.f; // the size font_there() asks with

	bool switch_file_there()
	{
		return fs::is_file(ps5::paths::logs_dir() + ps5::hud::k_off_file);
	}

	// Whether the default font can be found at all. There is no catching a failed font lookup (the build has no exceptions: the lookup ends the
	// RSX thread), so this asks the font code's own search for a file first.
	bool font_there()
	{
		const rsx::overlays::font probe("n023055ms.ttf", k_probe_font_pt);
		return probe.has_font_file(U'd');
	}

	hud_state hud_state_now()
	{
		return switch_file_there() ? hud_state::switched_off : !s_player_on.load() ? hud_state::player_off : font_there() ? hud_state::on : hud_state::no_font;
	}
}

bool ps5_hud_counter_forced()
{
	return hud_state_now() == hud_state::on;
}

const char* ps5_hud_state_text()
{
	switch (hud_state_now())
	{
	case hud_state::on: return "on";
	case hud_state::switched_off: return "off (logs/hud-off)";
	case hud_state::player_off: return "off (Settings: In-game overlay)";
	case hud_state::no_font: return "off (no font)";
	}

	return "on";
}

void ps5_hud_set_player_choice(bool on)
{
	s_player_on = on;
}

// Called after the other overlays' resets when the RSX thread starts (RSXThread.cpp, on_task): the log's lines on what this game shows.
void ps5_report_hud()
{
	if (!g_cfg.misc.use_native_interface)
	{
		return;
	}

	const hud_state st = hud_state_now();

	if (st != hud_state::on)
	{
		ps5::log::info("HUD", "%s: the FPS and RES box is not forced in this game", ps5_hud_state_text());

		// PS5SX3 TB14.3: no font at all is not only the HUD's problem. RPCS3's own overlays (a system dialog, a message, the on-screen
		// keyboard) look for the same fonts and, with none, end the RSX thread ("Failed to initialize font for character 0x41 on codepage
		// 0"): TB14.2 had three such crashes on three consoles, 5-7 s in, every one without the PS3 firmware installed. Asked whatever turned
		// the HUD off (a switched-off HUD never looks for its font). TB15.1: overlay_fonts.cpp now falls back to the built-in Inter Regular
		// instead (Play from disc's first runs, KINGDOM HEARTS HD 1.5 ReMIX and NFS ProStreet, died 1-2 s in at the compile progress dialog).
		if (st == hud_state::no_font || !font_there())
		{
			ps5::log::warning("HUD", "no font for RPCS3's overlays: neither rpcs3/fonts/ nor the PS3 firmware's dev_flash/data/font/ holds one (is the "
				"PS3 firmware installed?): system dialogs and messages are drawn with the title's built-in Inter (Japanese, Chinese and Korean "
				"text as boxes); install the PS3 firmware (PS3UPDAT.PUP) from the shelf");
		}

		return;
	}

	const auto& perf = g_cfg.video.perf_overlay;
	const detail_level level = perf.enabled && perf.level.get() != detail_level::none ? perf.level.get() : detail_level::minimal;
	ps5::log::info("HUD", "%s: the FPS and RES box is on (%s, %s)", Emu.GetTitleID().c_str(), fmt::format("%s", level).c_str(),
		fmt::format("%s", perf.position.get()).c_str());
}
