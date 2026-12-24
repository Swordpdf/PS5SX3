// RPCS3-PS5 (m57): the frame profiler (ps5_frameprof.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_frameprof.h"

#include "Emu/RSX/gcm_printing.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/threading/ps5_thread.h"
#include "Utilities/File.h"
#include "util/sysinfo.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <ctime>
#include <mutex>
#include <numeric>

namespace ps5::frameprof
{
	bool g_on = false;
	bool g_targets = false;

	namespace
	{
		constexpr u32 c_events = static_cast<u32>(event::count);
		constexpr usz c_ring = 36000; // ten minutes at 60 fps

		struct alignas(64) slot
		{
			std::atomic<u64> count{0};
			std::atomic<u64> ticks{0};
		};

		std::array<slot, c_events> s_slots;

		struct frame_rec
		{
			u64 tsc = 0;
			float ms = 0;          // since the previous flip
			float rsx_busy_ms = 0; // ms less the RSX thread's idle time in the frame
			float rsx_cpu_ms = -1; // the RSX thread's CPU time in the frame (-1: not read)
			float ppu_cpu_ms = -1; // the main PPU thread's
			u32 draws = 0;
			u32 submits = 0;
			u32 vertex_requests = 0;
			u32 vertex_misses = 0;
			u32 window = 0;        // m60: the report window (a new one at each test mode switch)
			std::array<u32, c_events> counts{};
			std::array<float, c_events> ev_ms{};
		};

		settings s_settings;
		double s_tsc_per_ms = 0;      // the frames' and the events' clock (the TSC's rate; selftest() scripts its own)
		double s_real_tsc_per_ms = 0; // the TSC's rate, always (for what the profiler itself takes)
		std::string s_cost;

		// The RSX thread's (flip) and the loop's (start, finish) state, under s_mutex where they meet.
		std::mutex s_mutex;
		bool s_started = false;
		std::string s_title = "game";
		u32 s_runs = 0;
		std::vector<frame_rec> s_ring;
		usz s_total = 0;         // frames recorded in this run (the ring holds the last c_ring)
		usz s_window_first = 0;  // the first frame (by s_total) of the report window
		u64 s_window_tsc = 0;
		std::string s_window_name; // m60: the test mode in force (mark()), "" before any
		u32 s_window_no = 0;       // m60: the window's number (frame_rec::window)
		std::array<u64, c_events> s_last_count{};
		std::array<u64, c_events> s_last_ticks{};
		u64 s_last_tsc = 0;
		u64 s_last_idle_us = 0;
		u64 s_last_rsx_cpu_ns = 0;
		u64 s_last_ppu_cpu_ns = 0;
		std::uintptr_t s_ppu_handle = 0;
		bool s_ppu_looked = false;
		u32 s_ppu_look_wait = 0; // flips until the next look for the main PPU thread (while it is not there)
		u64 s_self_ticks = 0;    // what flip() took in the window (real TSC ticks)
		std::vector<std::string> s_reports;

		// m70 "Frame Profile Targets": draws by render target. The RSX thread adds to the running totals (no lock: one writer, and a report
		// reading a count a draw old is no harm); each window's report takes what was added since the last one (under s_mutex).
		struct target_entry
		{
			u64 a = 0;     // the color target's address | the depth target's << 32
			u64 b = 0;     // width | height << 16 | color format << 32 | depth format << 40 | color written << 48 | depth written << 49 | 1 << 63 (taken)
			u64 draws = 0; // running total
			u64 ticks = 0; // the RSX thread's time from the draw before to this one (TSC; gaps over 200 us left out), running total
			std::array<u64, static_cast<u32>(draw_phase::count)> phase{}; // the parts of its draws (TSC), running totals
		};

		constexpr u32 c_targets = 256;
		std::array<target_entry, c_targets> s_targets{};
		std::array<u64, c_targets> s_target_mark{}; // the totals at the last report that listed them
		u64 s_target_full = 0;                      // draws whose target found no room in the table (running total)
		u64 s_target_full_mark = 0;
		std::array<u64, c_targets> s_target_ticks_mark{};
		u64 s_target_last_tsc = 0;                  // the TSC at the last draw (the RSX thread's)
		constexpr u32 c_phases = static_cast<u32>(draw_phase::count);
		std::array<std::array<u64, c_phases>, c_targets> s_target_phase_mark{};
		u32 s_phase_entry = c_targets;              // the target the draw in progress goes to (c_targets: none)
		u64 s_phase_tsc = 0;                        // the end of the draw's last part

		// m70: methods by register (running totals, the RSX thread's), and how many changed nothing.
		constexpr u32 c_regs = 0x4000;
		std::array<u64, c_regs> s_method_count{};
		std::array<u64, c_regs> s_method_same{};
		std::array<u64, c_regs> s_method_count_mark{};
		std::array<u64, c_regs> s_method_same_mark{};

		u64 rsx_thread_cpu_ns()
		{
			timespec ts{};

			if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
			{
				return 0;
			}

			return static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);
		}

		double ms_of(u64 ticks)
		{
			return s_tsc_per_ms > 0 ? static_cast<double>(ticks) / s_tsc_per_ms : 0.0;
		}

		double real_ms_of(u64 ticks)
		{
			return s_real_tsc_per_ms > 0 ? static_cast<double>(ticks) / s_real_tsc_per_ms : 0.0;
		}

		// The name a report of the current window goes by: "last 30 s", or "last 30 s (mode 2/5 B)" while a test mode is in force.
		std::string periodic_name()
		{
			return s_window_name.empty() ? fmt::format("last %u s", s_settings.report_seconds) : fmt::format("last %u s (mode %s)", s_settings.report_seconds, s_window_name);
		}

		const frame_rec& at(usz index)
		{
			return s_ring[index % c_ring];
		}

		// The value at fraction p (0..1) of sorted values.
		double percentile(const std::vector<float>& sorted, double p)
		{
			if (sorted.empty())
			{
				return 0;
			}

			const usz i = std::min<usz>(sorted.size() - 1, static_cast<usz>(std::ceil(p * static_cast<double>(sorted.size())) - 1));
			return sorted[i];
		}

		// The average frame rate over the slowest fraction of frames (sorted ascending): "1% low".
		double low_fps(const std::vector<float>& sorted, double fraction)
		{
			if (sorted.empty())
			{
				return 0;
			}

			const usz n = std::max<usz>(1, static_cast<usz>(static_cast<double>(sorted.size()) * fraction));
			double sum = 0;

			for (usz i = sorted.size() - n; i < sorted.size(); i++)
			{
				sum += sorted[i];
			}

			return sum > 0 ? 1000.0 * static_cast<double>(n) / sum : 0;
		}

		std::string frame_text(usz index)
		{
			const frame_rec& r = at(index);
			std::string text = fmt::format("#%llu %.1f ms (RSX busy %.1f", static_cast<unsigned long long>(index), r.ms, r.rsx_busy_ms);

			if (r.rsx_cpu_ms >= 0)
			{
				text += fmt::format(", RSX CPU %.1f", r.rsx_cpu_ms);
			}

			if (r.ppu_cpu_ms >= 0)
			{
				text += fmt::format(", PPU CPU %.1f", r.ppu_cpu_ms);
			}

			text += fmt::format("; %u draws", r.draws);

			for (u32 e = 0; e < c_events; e++)
			{
				if (r.counts[e])
				{
					text += fmt::format(", %s %u", event_name(static_cast<event>(e)), r.counts[e]);

					if (r.ev_ms[e] >= 0.05f)
					{
						text += fmt::format(" (%.1f ms)", r.ev_ms[e]);
					}
				}
			}

			return text + ")";
		}

		// The report of frames [first, last): under s_mutex.
		// m70: the draws by render target since the last call: the eight targets with the most draws a frame (`frames` frames).
		std::string targets_text(usz frames)
		{
			struct row
			{
				u64 a, b, draws, ticks;
				std::array<u64, c_phases> phase;
			};

			std::vector<row> rows;
			u64 all = 0;
			u64 all_ticks = 0;

			for (u32 i = 0; i < c_targets; i++)
			{
				const target_entry& e = s_targets[i];
				const u64 total = e.draws;
				const u64 d = total - s_target_mark[i];
				s_target_mark[i] = total;
				const u64 ticks = e.ticks;
				const u64 dt = ticks - s_target_ticks_mark[i];
				s_target_ticks_mark[i] = ticks;

				std::array<u64, c_phases> dp{};

				for (u32 k = 0; k < c_phases; k++)
				{
					dp[k] = e.phase[k] - s_target_phase_mark[i][k];
					s_target_phase_mark[i][k] = e.phase[k];
				}

				if (d && (e.b >> 63))
				{
					rows.push_back({e.a, e.b, d, dt, dp});
					all += d;
					all_ticks += dt;
				}
			}

			const u64 full = s_target_full - s_target_full_mark;
			s_target_full_mark = s_target_full;
			all += full;

			if (!all || !frames)
			{
				return {};
			}

			std::sort(rows.begin(), rows.end(), [](const row& x, const row& y) { return x.draws > y.draws; });
			const double fn = static_cast<double>(frames);
			std::string text = fmt::format("%.0f draws a frame to %zu target(s), %.2f ms of the RSX thread's from draw to draw", static_cast<double>(all) / fn, rows.size(),
				real_ms_of(all_ticks) / fn);

			for (usz k = 0; k < std::min<usz>(8, rows.size()); k++)
			{
				const row& r = rows[k];
				const u32 color = static_cast<u32>(r.a), zeta = static_cast<u32>(r.a >> 32);
				const u32 w = r.b & 0xffff, h = (r.b >> 16) & 0xffff, cf = (r.b >> 32) & 0xff, zf = (r.b >> 40) & 0xff;
				const bool cw = (r.b >> 48) & 1, zw = (r.b >> 49) & 1;
				std::string what;

				if (color && zeta)
				{
					what = fmt::format("color 0x%08x (format %u%s) + depth 0x%08x (format %u%s)", color, cf, cw ? "" : ", not written", zeta, zf, zw ? "" : ", not written");
				}
				else if (zeta)
				{
					what = fmt::format("depth only 0x%08x (format %u%s)", zeta, zf, zw ? "" : ", not written");
				}
				else
				{
					what = fmt::format("color only 0x%08x (format %u%s)", color, cf, cw ? "" : ", not written");
				}

				text += fmt::format("; %ux%u %s: %.0f (%.1f%%), %.2f ms (%.2f us a draw", w, h, what, static_cast<double>(r.draws) / fn,
					100.0 * static_cast<double>(r.draws) / static_cast<double>(all), real_ms_of(r.ticks) / fn, real_ms_of(r.ticks) * 1000.0 / static_cast<double>(r.draws));

				if (k < 3)
				{
					// The parts of a draw (us a draw) for the three targets with the most draws; "between": the rest of the time from draw to
					// draw (the methods before the draw, the previous draw's own tail).
					static constexpr const char* names[] = {"setup", "textures", "program", "env", "bind", "geo layout", "geo upload", "geo env", "geo bind",
						"geo draw", "geo rest", "tail"};
					static_assert(std::size(names) == c_phases);
					u64 parts = 0;

					for (u32 q = 0; q < c_phases; q++)
					{
						parts += r.phase[q];
						text += fmt::format("%s %s %.2f", q ? "," : ":", names[q], real_ms_of(r.phase[q]) * 1000.0 / static_cast<double>(r.draws));
					}

					text += fmt::format(", between %.2f", r.ticks > parts ? real_ms_of(r.ticks - parts) * 1000.0 / static_cast<double>(r.draws) : 0.0);
				}

				text += ")";
			}

			if (full)
			{
				text += fmt::format("; no room in the table: %.0f", static_cast<double>(full) / fn);
			}

			return text;
		}

		// m70: the methods since the last call: the 24 sent most a frame (`frames` frames), with the share that changed nothing.
		std::string methods_text(usz frames)
		{
			struct row
			{
				u32 reg;
				u64 count, same;
			};

			std::vector<row> rows;
			u64 all = 0, all_same = 0;

			for (u32 r = 0; r < c_regs; r++)
			{
				const u64 c = s_method_count[r], sm = s_method_same[r];
				const u64 dc = c - s_method_count_mark[r], ds = sm - s_method_same_mark[r];
				s_method_count_mark[r] = c;
				s_method_same_mark[r] = sm;

				if (dc)
				{
					rows.push_back({r, dc, ds});
					all += dc;
					all_same += ds;
				}
			}

			if (!all || !frames)
			{
				return {};
			}

			std::sort(rows.begin(), rows.end(), [](const row& x, const row& y) { return x.count > y.count; });
			const double fn = static_cast<double>(frames);
			std::string text = fmt::format("%.0f a frame (%.0f%% changed nothing), %zu registers", static_cast<double>(all) / fn,
				100.0 * static_cast<double>(all_same) / static_cast<double>(all), rows.size());
			std::string name;

			for (usz k = 0; k < std::min<usz>(24, rows.size()); k++)
			{
				const row& r = rows[k];
				const auto [prefix, found] = rsx::get_method_name(r.reg, name);
				text += fmt::format("; %s %.0f (%.0f%% same)", found.empty() ? std::string_view(name) : found, static_cast<double>(r.count) / fn,
					100.0 * static_cast<double>(r.same) / static_cast<double>(r.count));
			}

			return text;
		}

		void report(usz first, usz last, double seconds, const char* what, std::vector<std::string>& out, bool with_targets = false)
		{
			if (s_total > c_ring && first < s_total - c_ring)
			{
				first = s_total - c_ring;
			}

			const usz n = last > first ? last - first : 0;

			if (!n)
			{
				out.push_back(fmt::format("%s: no frame", what));
				return;
			}

			std::vector<float> ms;
			ms.reserve(n);
			double sum_ms = 0, sum_busy = 0, sum_rsx_cpu = 0, sum_ppu_cpu = 0;
			usz rsx_cpu_n = 0, ppu_cpu_n = 0;
			std::vector<float> busy;
			busy.reserve(n);
			u64 draws = 0, submits = 0, vreq = 0, vmiss = 0;
			std::array<u64, c_events> counts{};
			std::array<double, c_events> ev_ms{};
			std::array<u32, c_events> ev_max{};
			std::vector<usz> slow;

			for (usz i = first; i < last; i++)
			{
				const frame_rec& r = at(i);
				ms.push_back(r.ms);
				busy.push_back(r.rsx_busy_ms);
				sum_ms += r.ms;
				sum_busy += r.rsx_busy_ms;

				if (r.rsx_cpu_ms >= 0)
				{
					sum_rsx_cpu += r.rsx_cpu_ms;
					rsx_cpu_n++;
				}

				if (r.ppu_cpu_ms >= 0)
				{
					sum_ppu_cpu += r.ppu_cpu_ms;
					ppu_cpu_n++;
				}

				draws += r.draws;
				submits += r.submits;
				vreq += r.vertex_requests;
				vmiss += r.vertex_misses;

				for (u32 e = 0; e < c_events; e++)
				{
					counts[e] += r.counts[e];
					ev_ms[e] += r.ev_ms[e];
					ev_max[e] = std::max(ev_max[e], r.counts[e]);
				}

				if (r.ms >= static_cast<float>(s_settings.slow_ms))
				{
					slow.push_back(i);
				}
			}

			std::sort(ms.begin(), ms.end());
			std::sort(busy.begin(), busy.end());
			const double fn = static_cast<double>(n);

			out.push_back(fmt::format("%s: %llu frames in %.1f s, %.1f fps; frame ms: average %.2f, median %.2f, 90%% %.2f, 99%% %.2f, 99.9%% %.2f, longest %.2f; "
				"1%% low %.1f fps, 0.1%% low %.1f fps", what, static_cast<unsigned long long>(n), seconds, seconds > 0 ? fn / seconds : 0.0, sum_ms / fn,
				percentile(ms, 0.5), percentile(ms, 0.9), percentile(ms, 0.99), percentile(ms, 0.999), ms.back(), low_fps(ms, 0.01), low_fps(ms, 0.001)));

			std::string threads = fmt::format("RSX thread busy %.2f ms a frame (%.0f%%; 99%% %.2f)", sum_busy / fn, sum_ms > 0 ? 100.0 * sum_busy / sum_ms : 0.0,
				percentile(busy, 0.99));

			if (rsx_cpu_n)
			{
				threads += fmt::format(", its CPU %.2f ms", sum_rsx_cpu / static_cast<double>(rsx_cpu_n));
			}

			if (ppu_cpu_n)
			{
				threads += fmt::format("; main PPU thread CPU %.2f ms a frame", sum_ppu_cpu / static_cast<double>(ppu_cpu_n));
			}

			threads += fmt::format("; %.0f draws and %.2f submits a frame", static_cast<double>(draws) / fn, static_cast<double>(submits) / fn);

			if (vreq)
			{
				threads += fmt::format("; vertex cache %.0f%% hits of %.0f a frame", 100.0 * static_cast<double>(vreq - std::min(vreq, vmiss)) / static_cast<double>(vreq),
					static_cast<double>(vreq) / fn);
			}

			out.push_back(fmt::format("%s: %s", what, threads));

			std::string events;

			for (u32 e = 0; e < c_events; e++)
			{
				if (!counts[e])
				{
					continue;
				}

				events += fmt::format("%s%s %.2f (most %u)", events.empty() ? "" : ", ", event_name(static_cast<event>(e)), static_cast<double>(counts[e]) / fn, ev_max[e]);

				if (ev_ms[e] > 0)
				{
					events += fmt::format(" %.3f ms", ev_ms[e] / fn);
				}
			}

			out.push_back(fmt::format("%s: a frame on average: %s", what, events.empty() ? "no event" : events.c_str()));

			if (!slow.empty())
			{
				// The slowest first, at most 8.
				std::sort(slow.begin(), slow.end(), [](usz a, usz b) { return at(a).ms > at(b).ms; });
				std::string list;

				for (usz k = 0; k < std::min<usz>(8, slow.size()); k++)
				{
					list += (k ? "; " : "") + frame_text(slow[k]);
				}

				out.push_back(fmt::format("%s: %llu frame(s) of %u ms or more, the slowest: %s", what, static_cast<unsigned long long>(slow.size()), s_settings.slow_ms, list));
			}

			if (with_targets && g_targets)
			{
				if (const std::string t = targets_text(n); !t.empty())
				{
					out.push_back(fmt::format("%s: draws by target: %s", what, t));
				}

				if (const std::string t = methods_text(n); !t.empty())
				{
					out.push_back(fmt::format("%s: methods: %s", what, t));
				}
			}
		}
	}

	void note_target_slow(u32 color, u32 zeta, u16 width, u16 height, u8 color_format, u8 depth_format, bool color_writes, bool depth_writes)
	{
		const u64 a = color | (u64{zeta} << 32);
		const u64 b = width | (u64{height} << 16) | (u64{color_format} << 32) | (u64{depth_format} << 40) | (u64{color_writes} << 48) |
			(u64{depth_writes} << 49) | (1ull << 63);
		u32 i = static_cast<u32>(((a ^ (b * 0x9e3779b97f4a7c15ull)) * 0xff51afd7ed558ccdull) >> 56);
		const u64 now = utils::get_tsc();
		const u64 gap = now - s_target_last_tsc;
		s_target_last_tsc = now;
		const u64 ticks = gap < static_cast<u64>(s_real_tsc_per_ms * 0.2) ? gap : 0;

		for (u32 probe = 0; probe < 32; probe++, i = (i + 1) % c_targets)
		{
			target_entry& e = s_targets[i];

			if (e.b == b && e.a == a)
			{
				e.draws++;
				e.ticks += ticks;
				s_phase_entry = i;
				s_phase_tsc = now;
				return;
			}

			if (!e.b)
			{
				e.a = a;
				e.b = b;
				e.draws++;
				e.ticks += ticks;
				s_phase_entry = i;
				s_phase_tsc = now;
				return;
			}
		}

		s_target_full++;
		s_phase_entry = c_targets;
	}

	void note_phase_slow(draw_phase p)
	{
		const u64 now = utils::get_tsc();

		if (s_phase_entry < c_targets)
		{
			s_targets[s_phase_entry].phase[static_cast<u32>(p)] += now - s_phase_tsc;
		}

		s_phase_tsc = now;

		if (p == draw_phase::tail)
		{
			s_phase_entry = c_targets;
		}
	}

	void note_method_slow(u32 reg, bool same)
	{
		if (reg < c_regs)
		{
			s_method_count[reg]++;
			s_method_same[reg] += same;
		}
	}

	const char* event_name(event e)
	{
		switch (e)
		{
		case event::vk_submit: return "vk submit";
		case event::fence_wait: return "fence wait";
		case event::query_read: return "query read";
		case event::pipeline_build: return "pipeline build";
		case event::render_pass: return "render pass";
		case event::image_barrier: return "image barrier";
		case event::texture_upload: return "texture upload";
		case event::descriptor_set: return "descriptor set";
		case event::guest_fault: return "guest fault";
		case event::page_protect: return "page protect";
		case event::vertex_copy: return "vertex copy";
		case event::vertex_bytes: return "vertex bytes";
		case event::count: break;
		}

		return "?";
	}

	void add_slow(event e, u64 count, u64 tsc_ticks)
	{
		slot& s = s_slots[static_cast<u32>(e)];
		s.count.fetch_add(count, std::memory_order_relaxed);

		if (tsc_ticks)
		{
			s.ticks.fetch_add(tsc_ticks, std::memory_order_relaxed);
		}
	}

	void configure(const settings& s)
	{
		s_settings = s;
		s_settings.report_seconds = std::clamp<u32>(s.report_seconds ? s.report_seconds : 30, 1, 3600);

		if (!s.on)
		{
			g_on = false;
			g_targets = false;
			return;
		}

		// The TSC's rate: RPCS3's own measure, or against the steady clock over 20 ms.
		const u64 freq = utils::get_tsc_freq();

		if (freq)
		{
			s_tsc_per_ms = static_cast<double>(freq) / 1000.0;
		}
		else
		{
			const auto t0 = std::chrono::steady_clock::now();
			const u64 c0 = utils::get_tsc();
			while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(20)) {}
			const u64 c1 = utils::get_tsc();
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			s_tsc_per_ms = static_cast<double>(c1 - c0) / ms;
		}

		s_real_tsc_per_ms = s_tsc_per_ms;

		// What the profiler costs: a TSC read, and an event's count (a relaxed atomic add on a line of its own).
		constexpr u32 rounds = 200000;
		std::atomic<u64> scratch{0};
		u64 sink = 0;
		const u64 a0 = utils::get_tsc();

		for (u32 i = 0; i < rounds; i++)
		{
			sink += utils::get_tsc();
		}

		const u64 a1 = utils::get_tsc();

		for (u32 i = 0; i < rounds; i++)
		{
			scratch.fetch_add(1, std::memory_order_relaxed);
		}

		const u64 a2 = utils::get_tsc();
		const double tsc_ns = real_ms_of(a1 - a0) * 1e6 / rounds;
		const double add_ns = real_ms_of(a2 - a1) * 1e6 / rounds;
		s_cost = fmt::format("a TSC read %.1f ns, an event's count %.1f ns (TSC %.1f MHz%s)", tsc_ns, add_ns, s_tsc_per_ms / 1000.0, sink == 1 ? "" : "");

		g_on = true;
		g_targets = s.targets;
	}

	const settings& get()
	{
		return s_settings;
	}

	std::string self_cost()
	{
		return s_cost;
	}

	void start(const std::string& title)
	{
		{
			// m70: the targets' counts start from here for this run's first window.
			std::lock_guard lock(s_mutex);

			for (u32 k = 0; k < c_targets; k++)
			{
				s_target_mark[k] = s_targets[k].draws;
				s_target_ticks_mark[k] = s_targets[k].ticks;
				s_target_phase_mark[k] = s_targets[k].phase;
			}

			s_method_count_mark = s_method_count;
			s_method_same_mark = s_method_same;

			s_target_full_mark = s_target_full;
		}

		if (!g_on)
		{
			return;
		}

		std::lock_guard lock(s_mutex);
		s_title = title.empty() ? "game" : title;
		s_runs++;
		s_ring.assign(c_ring, frame_rec{});
		s_total = 0;
		s_window_first = 0;
		s_window_tsc = 0;
		s_window_name.clear();
		s_window_no = 0;
		s_last_tsc = 0;
		s_last_idle_us = 0;
		s_last_rsx_cpu_ns = 0;
		s_last_ppu_cpu_ns = 0;
		s_ppu_handle = 0;
		s_ppu_looked = false;
		s_ppu_look_wait = 0;
		s_self_ticks = 0;
		s_reports.clear();

		for (u32 e = 0; e < c_events; e++)
		{
			s_last_count[e] = s_slots[e].count.load(std::memory_order_relaxed);
			s_last_ticks[e] = s_slots[e].ticks.load(std::memory_order_relaxed);
		}

		s_started = true;
	}

	namespace
	{
		// A flip at time t0 (on the frames' clock); c0: the real TSC when the flip began (what the profiler takes is counted from it).
		void flip_at(const rsx_frame& f, u64 t0, u64 c0);
	}

	void flip(const rsx_frame& f)
	{
		if (!g_on)
		{
			return;
		}

		const u64 t0 = utils::get_tsc();
		flip_at(f, t0, t0);
	}

	namespace
	{
		void flip_at(const rsx_frame& f, u64 t0, u64 c0)
		{
			std::lock_guard lock(s_mutex);

			if (!s_started)
			{
				return;
			}

			std::array<u64, c_events> count{}, ticks{};

			for (u32 e = 0; e < c_events; e++)
			{
				count[e] = s_slots[e].count.load(std::memory_order_relaxed);
				ticks[e] = s_slots[e].ticks.load(std::memory_order_relaxed);
			}

			u64 rsx_cpu = 0, ppu_cpu = 0;
			bool have_ppu = false;

			if (s_settings.threads)
			{
				rsx_cpu = rsx_thread_cpu_ns();

				if (!s_ppu_looked && !s_ppu_look_wait--)
				{
					// The game's main PPU thread ("PPU[0x1000000] main_thread"), once it exists (looked for every 30 flips until then).
					ps5::thread::listed_thread t;
					s_ppu_look_wait = 30;

					if (ps5::thread::find_thread("main_thread", t))
					{
						s_ppu_handle = t.handle;
						s_ppu_looked = true;
					}
				}

				if (s_ppu_handle)
				{
					have_ppu = ps5::thread::thread_cpu_ns(s_ppu_handle, ppu_cpu);
				}
			}

			if (!s_last_tsc)
			{
				// The first flip only starts the clock.
				s_last_tsc = t0;
				s_window_tsc = t0;
				s_last_idle_us = f.idle_us;
				s_last_rsx_cpu_ns = rsx_cpu;
				s_last_ppu_cpu_ns = ppu_cpu;
				s_last_count = count;
				s_last_ticks = ticks;
				return;
			}

			frame_rec& r = s_ring[s_total % c_ring];
			r = frame_rec{};
			r.tsc = t0;
			r.ms = static_cast<float>(ms_of(t0 - s_last_tsc));
			const double idle_ms = static_cast<double>(f.idle_us >= s_last_idle_us ? f.idle_us - s_last_idle_us : 0) / 1000.0;
			r.rsx_busy_ms = static_cast<float>(std::max(0.0, static_cast<double>(r.ms) - idle_ms));
			r.rsx_cpu_ms = s_settings.threads && rsx_cpu && s_last_rsx_cpu_ns ? static_cast<float>(static_cast<double>(rsx_cpu - s_last_rsx_cpu_ns) / 1e6) : -1.f;
			r.ppu_cpu_ms = have_ppu && s_last_ppu_cpu_ns ? static_cast<float>(static_cast<double>(ppu_cpu - s_last_ppu_cpu_ns) / 1e6) : -1.f;
			r.draws = f.draws;
			r.submits = f.submits;
			r.vertex_requests = f.vertex_requests;
			r.vertex_misses = f.vertex_misses;
			r.window = s_window_no;

			for (u32 e = 0; e < c_events; e++)
			{
				r.counts[e] = static_cast<u32>(std::min<u64>(count[e] - s_last_count[e], UINT32_MAX));
				r.ev_ms[e] = static_cast<float>(ms_of(ticks[e] - s_last_ticks[e]));
			}

			s_total++;
			s_last_tsc = t0;
			s_last_idle_us = f.idle_us;
			s_last_rsx_cpu_ns = rsx_cpu;
			s_last_ppu_cpu_ns = have_ppu ? ppu_cpu : 0;
			s_last_count = count;
			s_last_ticks = ticks;

			const double window_ms = ms_of(t0 - s_window_tsc);

			if (window_ms >= 1000.0 * s_settings.report_seconds)
			{
				const usz frames = s_total - s_window_first;
				const std::string name = periodic_name();
				report(s_window_first, s_total, window_ms / 1000.0, name.c_str(), s_reports, true);
				s_reports.push_back(fmt::format("%s: the frame profiler took %.1f us a frame (%s)", name,
					frames ? real_ms_of(s_self_ticks) * 1000.0 / static_cast<double>(frames) : 0.0, s_cost));
				s_window_first = s_total;
				s_window_tsc = t0;
				s_self_ticks = 0;
			}

			s_self_ticks += utils::get_tsc() - c0;
		}
	}

	void mark(const std::string& name)
	{
		if (!g_on)
		{
			return;
		}

		std::lock_guard lock(s_mutex);

		// The frames of the mode that ends now are a window of their own (from the window's first flip to the last one).
		if (s_started && s_last_tsc && s_total > s_window_first)
		{
			const std::string what = s_window_name.empty() ? fmt::format("before the first switch (window %u)", s_window_no)
				: fmt::format("mode %s (window %u)", s_window_name, s_window_no);
			report(s_window_first, s_total, ms_of(s_last_tsc - s_window_tsc) / 1000.0, what.c_str(), s_reports, true);
			s_window_first = s_total;
			s_window_tsc = s_last_tsc;
			s_self_ticks = 0;
			s_window_no++;
		}

		s_window_name = name;
	}

	std::vector<std::string> take_reports()
	{
		std::lock_guard lock(s_mutex);
		return std::exchange(s_reports, {});
	}

	std::vector<std::string> finish()
	{
		std::vector<std::string> out;

		if (!g_on)
		{
			return out;
		}

		std::lock_guard lock(s_mutex);

		if (!s_started)
		{
			return out;
		}

		s_started = false;
		out = std::exchange(s_reports, {});

		if (!s_total)
		{
			out.push_back("the game ended before its second frame: no frame recorded");
			return out;
		}

		// m60: the last test mode's frames, as their own window.
		if (!s_window_name.empty() && s_last_tsc && s_total > s_window_first)
		{
			report(s_window_first, s_total, ms_of(s_last_tsc - s_window_tsc) / 1000.0, fmt::format("mode %s (window %u)", s_window_name, s_window_no).c_str(), out, true);
		}

		const usz first = s_total > c_ring ? s_total - c_ring : 0;
		double seconds = 0;

		for (usz i = first; i < s_total; i++)
		{
			seconds += at(i).ms / 1000.0;
		}

		report(first, s_total, seconds, first ? "the last ten minutes" : "the whole run", out);

		if (s_settings.csv)
		{
			const std::string path = ps5::paths::logs_dir() + fmt::format("frameprof-%s-%u.csv", s_title, s_runs);
			std::string text = "frame,window,ms,rsx_busy_ms,rsx_cpu_ms,ppu_cpu_ms,draws,submits,vertex_requests,vertex_misses";

			for (u32 e = 0; e < c_events; e++)
			{
				std::string name = event_name(static_cast<event>(e));
				std::replace(name.begin(), name.end(), ' ', '_');
				text += fmt::format(",%s,%s_ms", name, name);
			}

			text += '\n';

			for (usz i = first; i < s_total; i++)
			{
				const frame_rec& r = at(i);
				text += fmt::format("%llu,%u,%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%u", static_cast<unsigned long long>(i), r.window, r.ms, r.rsx_busy_ms, r.rsx_cpu_ms, r.ppu_cpu_ms,
					r.draws, r.submits, r.vertex_requests, r.vertex_misses);

				for (u32 e = 0; e < c_events; e++)
				{
					text += fmt::format(",%u,%.3f", r.counts[e], r.ev_ms[e]);
				}

				text += '\n';
			}

			if (fs::write_file(path, fs::rewrite, text))
			{
				out.push_back(fmt::format("%llu frames -> %s", static_cast<unsigned long long>(s_total - first), path));
			}
			else
			{
				out.push_back(fmt::format("cannot write %s (%s)", path, fs::g_tls_error));
			}
		}

		return out;
	}

	test_result selftest()
	{
		test_result result;
		const settings saved = s_settings;
		const bool saved_on = g_on;
		std::vector<std::string> failures;

		const auto has = [](const std::vector<std::string>& lines, const std::string& text) -> bool
		{
			return std::any_of(lines.begin(), lines.end(), [&](const std::string& l) { return l.find(text) != umax; });
		};

		// The script: 600 frames on a clock of 1 tick a nanosecond. 590 of 16 ms, 9 of 34 ms (frames 59, 119, ... 539) and one of
		// 106 ms (frame 300); the RSX thread idle 4 ms in each; 1000 draws, 2 submits, 500 vertex requests (50 missed) and 3 submits of
		// 0.25 ms each in every frame. A report every 5 s.
		settings s;
		s.on = true;
		s.report_seconds = 5;
		s.slow_ms = 25;
		s.threads = false;
		s.csv = true;
		configure(s);
		const double real_rate = s_tsc_per_ms;
		s_tsc_per_ms = 1'000'000.0;
		start("frameprof-test");

		u64 t = 1'000'000'000'000ull;
		rsx_frame f;
		f.draws = 1000;
		f.submits = 2;
		f.vertex_requests = 500;
		f.vertex_misses = 50;
		flip_at(f, t, utils::get_tsc());

		for (u32 i = 0; i < 600; i++)
		{
			const u64 ms = i == 300 ? 106 : (i % 60 == 59 && i < 540 ? 34 : 16);

			for (u32 k = 0; k < 3; k++)
			{
				add_slow(event::vk_submit, 1, 250'000);
			}

			t += ms * 1'000'000;
			f.idle_us += 4000;
			flip_at(f, t, utils::get_tsc());
		}

		const std::vector<std::string> periodic = take_reports();
		const std::vector<std::string> end = finish();
		s_tsc_per_ms = real_rate;

		// 9852 ms in all: 60.9 fps; the slowest 1% (6 frames: 106 + 5 x 34 = 276 ms) 21.7 fps, the slowest 0.1% (the 106) 9.4 fps.
		const char* const want_end[] = {
			"the whole run: 600 frames in 9.9 s, 60.9 fps; frame ms: average 16.42, median 16.00, 90% 16.00, 99% 34.00, 99.9% 106.00, longest 106.00; "
				"1% low 21.7 fps, 0.1% low 9.4 fps",
			"the whole run: RSX thread busy 12.42 ms a frame (76%; 99% 30.00); 1000 draws and 2.00 submits a frame; vertex cache 90% hits of 500 a frame",
			"the whole run: a frame on average: vk submit 3.00 (most 3) 0.750 ms",
			"the whole run: 10 frame(s) of 25 ms or more, the slowest: #300 106.0 ms (RSX busy 102.0; 1000 draws, vk submit 3",
			"600 frames -> ",
		};

		for (const char* w : want_end)
		{
			if (!has(end, w))
			{
				failures.push_back(fmt::format("missing \"%s\"", w));
			}
		}

		// The periodic report: once, when 5 s had passed (at the end of frame 301: 5012 ms).
		const auto periodic_count = std::count_if(periodic.begin(), periodic.end(), [](const std::string& l) { return l.starts_with("last 5 s: ") && l.find(" frames in ") != umax; });

		if (periodic_count != 1 || !has(periodic, "last 5 s: 302 frames in 5.0 s") || !has(periodic, "last 5 s: the frame profiler took "))
		{
			failures.push_back(fmt::format("the periodic report is not one of 302 frames in 5.0 s (%u report line(s): %s)", static_cast<u32>(periodic.size()),
				periodic.empty() ? std::string("none") : periodic.front()));
		}

		// The CSV: a header and the 600 frames.
		const std::string csv = ps5::paths::logs_dir() + fmt::format("frameprof-frameprof-test-%u.csv", s_runs);
		std::string text;

		if (fs::file in{csv}; in)
		{
			text = in.to_string();
		}

		const auto csv_lines = std::count(text.begin(), text.end(), '\n');

		if (csv_lines != 601 || !text.starts_with("frame,window,ms,rsx_busy_ms,") || text.find("\n300,0,106.000,102.000,") == umax)
		{
			failures.push_back(fmt::format("the CSV %s has %d line(s), not 601 with frame 300 at 106 ms", csv, static_cast<int>(csv_lines)));
		}

		// m60: test mode windows. Mode "A" (named before any frame), 10 frames of 20 ms, a switch to "B", 10 frames of 10 ms, the end.
		{
			settings s2 = s;
			s2.csv = false;
			s2.report_seconds = 3600;
			configure(s2);
			s_tsc_per_ms = 1'000'000.0;
			start("frameprof-test-modes");
			mark("A");
			u64 tm = 2'000'000'000'000ull;
			flip_at(rsx_frame{}, tm, utils::get_tsc());

			for (u32 i = 0; i < 10; i++)
			{
				tm += 20'000'000;
				flip_at(rsx_frame{}, tm, utils::get_tsc());
			}

			mark("B");

			for (u32 i = 0; i < 10; i++)
			{
				tm += 10'000'000;
				flip_at(rsx_frame{}, tm, utils::get_tsc());
			}

			std::vector<std::string> lines = take_reports();

			for (std::string& l : finish())
			{
				lines.push_back(std::move(l));
			}

			s_tsc_per_ms = real_rate;

			const char* const want_modes[] = {
				"mode A (window 0): 10 frames in 0.2 s, 50.0 fps; frame ms: average 20.00, median 20.00",
				"mode B (window 1): 10 frames in 0.1 s, 100.0 fps; frame ms: average 10.00, median 10.00",
				"the whole run: 20 frames in 0.3 s, 66.7 fps; frame ms: average 15.00",
			};

			for (const char* w : want_modes)
			{
				if (!has(lines, w))
				{
					failures.push_back(fmt::format("missing \"%s\"", w));
				}
			}
		}

		// What it costs on this machine: counting with the profiler off and on, and a flip (without and with the two CPU clock reads).
		constexpr u32 adds = 1'000'000;
		g_on = false;
		u64 a = utils::get_tsc();

		for (u32 i = 0; i < adds; i++)
		{
			add(event::render_pass);
		}

		const double off_ns = real_ms_of(utils::get_tsc() - a) * 1e6 / adds;
		g_on = true;
		a = utils::get_tsc();

		for (u32 i = 0; i < adds; i++)
		{
			add(event::render_pass);
		}

		const double on_ns = real_ms_of(utils::get_tsc() - a) * 1e6 / adds;

		const auto flip_cost = [](bool threads, u32 flips) -> double
		{
			s_settings.threads = threads;
			s_settings.csv = false;
			s_settings.report_seconds = 3600;
			start("frameprof-cost");
			const u64 b = utils::get_tsc();

			for (u32 i = 0; i < flips; i++)
			{
				flip(rsx_frame{});
			}

			const double us = real_ms_of(utils::get_tsc() - b) * 1000.0 / flips;
			finish();
			return us;
		};

		const double flip_us = flip_cost(false, 20000);
		const double flip_threads_us = flip_cost(true, 2000);

		// Back as it was.
		configure(saved);
		g_on = saved_on && saved.on;
		s_runs = 0;

		result.ok = failures.empty();
		const std::string costs = fmt::format("an event counted: %.1f ns with the profiler off, %.1f ns on; a flip %.2f us, %.2f us with the CPU clocks (%s)", off_ns,
			on_ns, flip_us, flip_threads_us, s_cost);

		if (result.ok)
		{
			result.text = "600 scripted frames gave the expected percentiles, lows, busy time, events, slow frames, periodic report, CSV and test mode windows; " + costs;
		}
		else
		{
			result.text = fmt::format("%u check(s) failed: ", static_cast<u32>(failures.size()));

			for (usz i = 0; i < failures.size(); i++)
			{
				result.text += (i ? "; " : "") + failures[i];
			}

			result.text += "; whole-run report: ";

			for (usz i = 0; i < end.size(); i++)
			{
				result.text += (i ? " | " : "") + end[i];
			}
		}

		return result;
	}
}
