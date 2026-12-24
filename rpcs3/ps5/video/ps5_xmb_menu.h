// PS5SX3 TB8: RPCS3's in-game home menu (L1 + R1 + touch pad, the PS5's PS button) laid out as the PS3's XMB, as the design has it
// (Claude outputs/PS5SX3-XMB-design: InGame, InGameCheats, InGamePatches, InGameCheatsEmpty): a row of categories with the focused one's
// items in a column under its icon, every item's icon centred on x = 512 of 1920, and second-level pages that the XMB gives way to.
//
//   Game        Resume Game, Take Screenshot, Game Patches (the game's RPCS3 patches, a page), Restart Game, Exit Game
//               (a change that applies only as the game loads, a patch or a cheat that changes the game's code, brings "Restart the game
//               now to apply?" at once: Cross restarts as Restart Game does, Circle leaves it for the game's next start); in a Skylanders
//               game, Skylanders Portal after Game Patches (TB16.4: the emulated portal's figures, a page: ps5_skylanders_page.h)
//   Save State  RPCS3's savestate page as items: Save Emulation State (or "... And Exit" with "Suspend Emulation"), each Reload
//   Cheats      the game's Artemis / NetCheat cheats (ps5/platform/ps5_cheats_runtime.h): ON / OFF with Cross, an option's choice with
//               Left / Right, "Turn all off" last; or what to do when the game has none
//   Trophies    RPCS3's trophy list (its own dialog)
//   Friends     RPCS3's friends list (its own dialog), when RPCN is set up
//   Settings    RPCS3's in-game settings pages (Video, Audio, Input, Advanced, Overlays, Performance Overlay, Debug), each opened as a
//               second-level page with RPCS3's own controls in it
//
// What every item does is what RPCS3's home menu (Emu/RSX/Overlays/HomeMenu) does; the words are RPCS3's. Its "Start/Stop Recording"
// and "Toggle Fullscreen" are not here: the PS5 build has no recorder (ps5_gs_frame: can_consume_frame() is false) and no window. The
// menu is an overlay of the display (window space), over the whole screen whatever the game's shape, with the design's 1920 x 1080 as
// its virtual size (ps5_xmb_draw.h). Input comes on the overlay manager's input thread and the picture is made on the RSX thread: the
// RSX thread never waits for the input thread (it draws the last picture while a button is being handled), so a button whose work
// waits for the main thread (saving the settings) cannot hold up a frame.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_xmb_draw.h"

#include "Emu/Cell/ErrorCodes.h"
#include "Emu/RSX/Overlays/overlays.h"
#include "Emu/RSX/Overlays/HomeMenu/overlay_home_menu_components.h"

#include <functional>
#include <memory>
#include <string>

namespace rsx::overlays
{
	namespace xmb
	{
		// What a second-level page draws besides itself: the running game.
		struct game_info
		{
			std::string title;
			std::string serial;
			std::string version;
			const image_info_base* icon = nullptr; // its ICON0, null when it has none

			// "Killzone 2 · BCUS98116 · 01.29"
			std::string line() const;
		};

		// A second-level page (Game Patches, a settings page): the XMB gives way to it, Circle comes back.
		class page
		{
		public:
			virtual ~page() = default;

			// On the input thread, with the menu's lock held. back: Circle (to the XMB), exit: close the menu, stay: anything else.
			virtual page_navigation on_button(pad_button button, bool is_auto_repeat, u64 auto_repeat_ms) = 0;

			// On the RSX thread, with the menu's lock held; `dx` is how far right it still is while it comes in.
			virtual void draw(canvas& c, const game_info& game, f32 dx) = 0;

			virtual void update(f32 /*dt*/) {}

			// Whether it is still animating (the menu draws its picture again only while something moves or changes).
			virtual bool moving() const { return false; }

			// How often a held Left / Right repeats on this page (RPCS3's sliders step every 10 ms).
			virtual u64 repeat_ms(pad_button /*button*/) const { return user_interface::m_auto_repeat_ms_interval_default; }

			// PS5SX3 TB8: the page is opened (one page object serves every visit while the menu is open).
			virtual void on_open() {}

			// ... and left with Circle: what the person changed on it that applies only when the game starts again, in a line for the menu's
			// "Restart the game now to apply?" ("" when nothing: no question).
			virtual std::string restart_reason() const { return {}; }
		};

		// One row of a category's column.
		struct item
		{
			enum class kind : u8
			{
				action,   // Cross does `act`
				page,     // Cross opens `open`
				cheat,    // a cheat (`index` of ps5::cheats::rows()): ON / OFF with Cross, its first option's choice with Left / Right
				option,   // its option `option` (the second and on): "Choice N"
				all_off,  // "Turn all off"
				info,     // nothing to do: what the category would have and why it has not (the design's InGameCheatsEmpty)
			};

			kind k = kind::action;
			std::string title;
			std::string sub;     // the line under the focused one (info: its first paragraph)
			std::string more;    // info: its second paragraph
			icon ic = icon::none;
			usz index = 0;
			usz option = 0;
			std::function<page_navigation()> act;
			std::shared_ptr<page> open;
		};

		// A hint at the bottom of the screen: a button's PromptFont glyph (xmb::button) or keys drawn as the launcher draws a shoulder
		// button's ("L1", "R1", "Touch"), then what it does.
		struct hint
		{
			const char* glyph = nullptr;
			std::vector<std::string> keys;
			std::string words;
		};

		// The second-level page's frame the design gives every one (InGamePatches): its header (the game's picture or an icon, the title,
		// the line under it) at (180, 120); the hints along the bottom from `x`.
		void draw_page_header(canvas& c, const game_info& game, icon ic, std::string_view title, std::string_view sub, f32 dx);
		void draw_hints(canvas& c, f32 x, const std::vector<hint>& hints);

		// Text placed as CSS places a line box of font size `em` whose top is `top` (Inter's metrics): its baseline.
		constexpr f32 baseline_in_box(f32 top, f32 em) { return top + k_ascent * em; }
	}

	class ps5_xmb_menu final : public user_interface
	{
	public:
		ps5_xmb_menu();
		~ps5_xmb_menu() override;

		void update(u64 timestamp_us) override;
		void on_button_pressed(pad_button button_press, bool is_auto_repeat) override;
		compiled_resource get_compiled() override;

		// The design's screen, laid over the whole display.
		u16 get_virtual_width() const override { return 1920; }
		u16 get_virtual_height() const override { return 1080; }
		void set_render_viewport(u16 width, u16 height) override;

		error_code show(std::function<void(s32 status)> on_close);

		// The host harness (tools/ps5/host/run-tests.sh "in-game menu"): a menu made for the running game, not shown, after `buttons` (one
		// character each: < > ^ v for Left Right Up Down, x o for Cross Circle; "c<category name>/" goes Right until that category is
		// focused) with every animation settled; `use` gets its draw commands at `display_height` and what it shows in words, while the
		// menu (and the pictures the commands name) still exists. The button handling is the real one.
		static void ps5_test_frame(const std::string& buttons, u16 display_height, const std::function<void(const compiled_resource&, const std::string&)>& use);

		struct impl;

	private:
		std::unique_ptr<impl> m;
	};
}

#ifdef RPCS3_PS5_HOST
namespace ps5::xmbshots
{
	// The host harness (PS5_XMB_SHOTS=<folder>, run-tests.sh "in-game menu"): pictures of the menu for the running game in several states,
	// drawn without a GPU by a copy of the overlay shader's arithmetic (ps5_xmb_shots.cpp), into <folder>/<state>.png, with an [XMBSHOT]
	// log line for each that says what it shows.
	void run(const std::string& folder);
}
#endif
