// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/RSX/Overlays/overlay_progress_bar.hpp"
#include "ps5/shelf/shelf_lang.h"

#include <array>
#include <atomic>
#include <memory>

namespace rsx::overlays { struct text_guard_t; }

namespace ps5::dialogs
{
	void configure(bool ps5_style, shelf::lang language);

	// Render-side state, owned by one message_dialog. The dialog continues
	// to own its input, sound, fade, callbacks, and both real progress bars.
	// Only the focus is shared: the input thread moves it, draw() reads it.
	class presenter
	{
		using resource = rsx::overlays::compiled_resource;
		using guard = rsx::overlays::text_guard_t;
		using font = rsx::overlays::font;
		using bar = rsx::overlays::progress_bar;

		struct region
		{
			std::string text;
			resource glyphs; // lines centered on x = 0, from y = 0
			font* fallback = nullptr;
			f32 top = 0, height = 0, window = 0;
			f32 extent = 0; // widest line
			u64 start = 0;

			bool read(guard& source, font* renderer, bool caption, f32 width);
			void paint(resource& out, u64 now, f32 width);
		};

		MsgDialogType m_type{};
		shelf::lang m_language{};
		u64 m_now = 0;
		resource m_chrome;
		region m_body;
		std::array<region, 2> m_captions{};
		std::array<f32, 2> m_rails{};
		f32 m_width = 0; // content width, inside the card's margins
		std::atomic<bool> m_back_focused = false; // No or Back, not Yes or OK
		bool m_drawn_focus = false; // the focus m_chrome shows

		void layout();

	public:
		static std::unique_ptr<presenter> create(msg_dialog_source source, const MsgDialogType& type, bool custom_background);
		resource draw(guard& body, std::array<guard, 2>& captions, const std::array<bar::reading, 2>& bars, font* body_font, font* caption_font);
		void update(u64 timestamp_us) { m_now = timestamp_us; }

		// Yes is on the left and No on the right. True when the focus moved.
		bool move_focus(bool right);
		bool back_focused() const { return m_back_focused; }
	};
}
