// RPCS3-PS5: the testing build's watermark. A large, see-through, always-on overlay in the middle of every game's picture
// that names the build ("PS5SX3 TEST BUILD 1", rpcs3/ps5/platform/ps5_testbuild.h), so a photo or a clip of a test shows
// which build it was. It is an RSX overlay like the performance overlay, but it does not depend on that overlay's setting.
// ps5.yml "Test Watermark: false" turns it off (read by ps5::watermark::set_enabled, ps5_main.cpp).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlays.h"
#include "Emu/system_config.h"
#include "ps5/platform/ps5_testbuild.h"
#include "ps5_watermark.h"

#include <atomic>

namespace
{
	std::atomic<bool> s_enabled{true};
}

namespace ps5::watermark
{
	void set_enabled(bool enabled)
	{
		s_enabled.store(enabled);
	}
} // namespace ps5::watermark

// PS5SX3_NO_WATERMARK leaves the watermark out of the build entirely: every release has it (ps5_testbuild.h, PS5SX3_RELEASE_NAMING), and a test
// build made with cmake -DRPCS3_PS5_TEST_WATERMARK=OFF.
#ifndef PS5SX3_NO_WATERMARK
namespace rsx::overlays
{
	class ps5_watermark_overlay : public overlay
	{
		label m_text;
		label m_link;

	public:
		ps5_watermark_overlay()
		{
			// The 1280x720 virtual screen; big text in the middle of the picture with the Discord link under it in smaller
			// text, the two together centred. See-through so the game stays visible behind them, over a faint dark band so
			// they read on bright scenes too.
			constexpr u16 w = 900;
			constexpr u16 h = 80;
			constexpr u16 link_h = 36;
			constexpr u16 gap = 4;
			constexpr u16 top = (virtual_height - (h + gap + link_h)) / 2;

			m_text.set_size(w, h);
			m_text.set_pos((virtual_width - w) / 2, top);
			m_text.set_font("n023055ms.ttf", 48);
			m_text.align_text(overlay_element::text_align::center);
			m_text.fore_color = {1.f, 1.f, 1.f, 0.35f};
			m_text.back_color = {0.f, 0.f, 0.f, 0.12f};
			m_text.set_text(PS5SX3_TEST_BUILD_LABEL);

			m_link.set_size(w, link_h);
			m_link.set_pos((virtual_width - w) / 2, top + h + gap);
			m_link.set_font("n023055ms.ttf", 24);
			m_link.align_text(overlay_element::text_align::center);
			m_link.fore_color = {1.f, 1.f, 1.f, 0.35f};
			m_link.back_color = {0.f, 0.f, 0.f, 0.12f};
			m_link.set_text(PS5SX3_TEST_DISCORD_TEXT);
			visible = true;
		}

		compiled_resource get_compiled() override
		{
			if (!visible)
			{
				return {};
			}

			compiled_resource result;
			result.add(m_text.get_compiled());
			result.add(m_link.get_compiled());
			return result;
		}
	};

} // namespace rsx::overlays
#endif // PS5SX3_NO_WATERMARK

// Called with the other overlays' resets when the RSX thread starts (RSXThread.cpp, on_task).
void ps5_reset_watermark_overlay()
{
#ifdef PS5SX3_NO_WATERMARK
	return;
#else
	if (!g_cfg.misc.use_native_interface)
	{
		return;
	}

	if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
	{
		auto overlay = manager->get<rsx::overlays::ps5_watermark_overlay>();

		if (s_enabled.load())
		{
			if (!overlay)
			{
				manager->create<rsx::overlays::ps5_watermark_overlay>();
			}
		}
		else if (overlay)
		{
			manager->remove<rsx::overlays::ps5_watermark_overlay>();
		}
	}
#endif
}
