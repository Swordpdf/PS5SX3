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

	static void draw_notice(rsx::overlays::compiled_resource& out, rsx::overlays::xmb::canvas& c, shelf::lang language)
	{
		using namespace rsx::overlays::xmb;
		constexpr std::string_view notice = "Do not turn off your PS5 or close PS5SX3.";
		const auto translated = shelf::translate(language, notice);
		const auto text = translated.empty() ? notice : translated;
		// Never accept canvas::wrap's shortened last line for a safety message.
		auto lines = c.wrap(face::medium, 20, text, 900, text.size());
		std::string full;
		for (const auto& line : lines)
		{
			if (!full.empty())
			{
				full += ' ';
			}
			full += line;
		}
		if (full != text || lines.empty() || lines.size() > 4)
		{
			lines = {std::string(notice)};
		}

		f32 width = 0;
		for (const auto& line : lines)
		{
			width = std::max(width, c.measure(face::medium, 20, line));
		}

		const f32 left = 640.f - (width + 38.f) / 2.f;
		const f32 top = 448.f - 13.f * static_cast<f32>(lines.size());
		c.fill(left - 20, top - 12, width + 78, 2 * (448 - top) + 24, 12, hex(0x0d1016, 0.65f));

		// A 24-unit ring and diagonal without an extra symbol font.
		const f32 cx = left + 12.f;
		c.ring(cx, 448, 24, 2, k_ink);
		auto& slash = out.draw_commands.emplace_back();
		slash.config.color = {k_ink.r, k_ink.g, k_ink.b, k_ink.a};
		slash.config.disable_vertex_snap = true;
		slash.verts.resize(4);
		slash.verts[0].vec4(cx - 8.5f, 441, 0, 0);
		slash.verts[1].vec4(cx - 7, 439.5f, 0, 0);
		slash.verts[2].vec4(cx + 7, 456.5f, 0, 0);
		slash.verts[3].vec4(cx + 8.5f, 455, 0, 0);

		f32 baseline = top + 20;
		for (const auto& line : lines)
		{
			c.text(face::medium, 20, line, left + 38 + width / 2, baseline, k_ink, align::center);
			baseline += 26;
		}
	}

	presentation draw_progress(rsx::overlays::compiled_resource& out, msg_dialog_source source, unsigned bars, bool has_artwork)
	{
		const auto [simple, language] = s_settings.load();
		if (!simple || (source != msg_dialog_source::sys_progress && source != msg_dialog_source::shader_loading))
		{
			return presentation::legacy;
		}

		// The terminal view can reuse a compile dialog, even in a game loaded from a state.
		// Only this accepted stop reason means saving. It has no byte total or animation.
		const auto stop = g_system_progress_stopping.load();
		const bool saving = stop == stop_state_continuous_savestate && source == msg_dialog_source::sys_progress && bars == 1;
		const auto* renderer = rsx::get_current_renderer();
		if (!renderer || (!saving && (stop != stop_state_disabled || renderer->int_flip_index)))
		{
			return presentation::legacy;
		}

		const std::string_view status = saving ? "Saving game state…" : renderer->serialized ? "Loading save state…" :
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

		if (saving)
		{
			draw_notice(out, c, language);
			return presentation::saving;
		}

		// A file's size is counted before it finishes compiling. Skipped files may only count toward the file total.
		const u64 bytes = g_progr_ftotal_bits.load();
		const bool scanned = g_progr_ftotal.load() == g_progr_fdone.load() || (bytes && bytes == g_progr_fknown_bits.load());
		const u32 total = g_progr_ptotal.load();
		const u32 done = g_progr_pdone.load();
		const bool known = source == msg_dialog_source::sys_progress && scanned && total && done <= total && total == g_progr_ptotal.load();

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

		return presentation::startup;
	}
}
