// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_loading.h"
#include "ps5_xmb_draw.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/System.h"
#include "Emu/system_progress.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>

namespace ps5::loading
{
	struct settings
	{
		bool simple;
		shelf::lang language;
	};

	static std::atomic<settings> s_settings{};

	void configure(bool simple, shelf::lang language)
	{
		s_settings.store({simple, language});
	}

	bool draw_startup(rsx::overlays::compiled_resource& out, msg_dialog_source source, bool has_artwork)
	{
		const auto [simple, language] = s_settings.load();
		if (!simple || (source != msg_dialog_source::sys_progress && source != msg_dialog_source::shader_loading) || g_system_progress_stopping)
		{
			return false;
		}

		const auto* renderer = rsx::get_current_renderer();
		if (!renderer || renderer->int_flip_index)
		{
			return false;
		}

		// A file's size is counted before it finishes compiling. Skipped files may only count toward the file total.
		const u64 bytes = g_progr_ftotal_bits.load();
		const bool scanned = g_progr_ftotal.load() == g_progr_fdone.load() || (bytes && bytes == g_progr_fknown_bits.load());
		const u32 total = g_progr_ptotal.load();
		const u32 done = g_progr_pdone.load();
		const bool known = source == msg_dialog_source::sys_progress && scanned && total && done <= total && total == g_progr_ptotal.load();
		const std::string_view status = renderer->serialized ? "Loading save state…" :
			(source == msg_dialog_source::sys_progress ? "Preparing game…" : "Starting…");
		const std::string_view translated = shelf::translate(language, status);

		using namespace rsx::overlays::xmb;
		static const fonts font_set;
		canvas c(out, font_set, 1.f);
		constexpr f32 x = 290.f, y = 345.f, width = 700.f, height = 3.f;
		c.fill(0, 0, 1280, 720, 0, hex(0x0d1016, has_artwork ? 0.56f : 1.f));
		c.text(face::semibold, 29, c.fit(face::semibold, 29, Emu.GetTitle(), 1152), 64, 81, k_ink);
		c.text(face::semibold, 20, translated.empty() ? status : translated, x, y - 18, k_ink);
		c.fill(x, y, width, height, 1.5f, hex(0xffffff, 0.22f));

		f32 tip;
		if (known)
		{
			const int percent = static_cast<int>(100ull * done / total);
			c.text(face::semibold, 20, shelf::format_text(shelf::formats(language).percent, percent), x + width, y - 18, k_ink, align::right);
			tip = x + width * static_cast<f32>(done) / total;
			c.fill(x, y, tip - x, height, 1.5f, hex(0xbec0c4));
		}
		else
		{
			using namespace std::chrono;
			const auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
			const f32 t = 0.5f - 0.5f * std::cos(static_cast<f32>(ms % 5600) * (6.2831853f / 5600.f));
			tip = x + 110.f + t * (width - 110.f);
			c.fill(tip - 110.f, y, 110.f, height, 1.5f, hex(0xbec0c4));
		}

		if (tip > x + 3.f)
		{
			const f32 highlight = std::min(16.f, tip - x);
			c.glow(tip - highlight / 2.f, y + 1.5f, 5, 12, hex(0xffce88, 0.65f));
			c.fill(tip - highlight, y, highlight, height, 1.5f, k_ink);
		}

		return true;
	}
}
