// RPCS3-PS5: the GPU profile's accounting and its report (see ps5_gpuprof.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_gpuprof.h"
#include "ps5/logging/ps5_log.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <time.h>

namespace ps5::gpuprof
{
	namespace detail
	{
		std::atomic<u64> g_counters[static_cast<usz>(counter::_count)];
		call_stat g_calls[static_cast<usz>(call::_count)];
	}

	namespace
	{
		std::atomic<bool> s_wanted{false};
		std::atomic<bool> s_active{false};
		std::atomic<void (*)()> s_poll_hook{nullptr};

		constexpr usz c_frame_ring = 64;
		constexpr usz c_runs_per_frame = 128;
		constexpr usz c_busy_buckets = 256;      // 0.25 ms each: up to 64 ms, the last bucket takes the rest
		constexpr usz c_interval_buckets = 200;  // 1 ms each, likewise

		struct run
		{
			u64 begin = 0;
			u64 end = 0;
		};

		struct frame_acc
		{
			u64 frame = ~0ull;
			u32 outstanding = 0;
			u32 runs_n = 0;
			bool closed = false;
			std::array<run, c_runs_per_frame> runs{};
		};

		struct window
		{
			u64 presents = 0;
			u64 gpu_frames = 0;
			u64 gpu_runs = 0;
			u64 lost_frames = 0;
			u64 busy_ns = 0;
			u64 busy_max = 0;
			u64 span_ns = 0;
			u64 span_max = 0;
			u64 interval_ns = 0;
			u64 interval_max = 0;
			u64 interval_n = 0;
			std::array<u32, c_busy_buckets + 1> busy_hist{};
			std::array<u32, c_interval_buckets + 1> interval_hist{};

			// The GPU's clock against the CPU's: where the first and the last command buffer of the window started (the GPU's clock, in
			// nanoseconds as the period says) and were submitted (the CPU's clock).
			bool have_first = false;
			u64 first_gpu = 0;
			u64 first_cpu = 0;
			u64 last_gpu = 0;
			u64 last_cpu = 0;

			u64 rsx_frames = 0;
			u64 rsx_draws = 0;
			u64 rsx_submits = 0;
			s64 rsx_setup = 0;
			s64 rsx_vertex = 0;
			s64 rsx_texture = 0;
			s64 rsx_draw_exec = 0;
			s64 rsx_flip = 0;
			u64 rsx_vertex_requests = 0;
			u64 rsx_vertex_misses = 0;
			u64 rsx_program_lookups = 0;
			u64 rsx_program_elided = 0;
		};

		std::mutex s_lock;
		std::atomic<u64> s_frame{0};
		std::atomic<u64> s_generation{0};
		u64 s_last_present_ns = 0;
		std::array<frame_acc, c_frame_ring> s_ring;
		window s_win;
		std::atomic<double> s_period_ns{0.0};

		// A frame whose commands have all reported and that has been presented: its busy time is the union of the commands' spans (command buffers
		// overlap on the GPU when the next one starts while the last one's work drains), its span runs from the first start to the last end.
		void finalize(frame_acc& f)
		{
			if (f.runs_n)
			{
				std::sort(f.runs.begin(), f.runs.begin() + f.runs_n, [](const run& a, const run& b) { return a.begin < b.begin; });

				u64 busy = 0;
				u64 cur_begin = f.runs[0].begin;
				u64 cur_end = f.runs[0].end;
				u64 last_end = cur_end;

				for (u32 i = 1; i < f.runs_n; i++)
				{
					last_end = std::max(last_end, f.runs[i].end);

					if (f.runs[i].begin <= cur_end)
					{
						cur_end = std::max(cur_end, f.runs[i].end);
					}
					else
					{
						busy += cur_end - cur_begin;
						cur_begin = f.runs[i].begin;
						cur_end = f.runs[i].end;
					}
				}

				busy += cur_end - cur_begin;
				const u64 span = last_end > f.runs[0].begin ? last_end - f.runs[0].begin : 0;

				s_win.gpu_frames++;
				s_win.busy_ns += busy;
				s_win.busy_max = std::max(s_win.busy_max, busy);
				s_win.span_ns += span;
				s_win.span_max = std::max(s_win.span_max, span);
				s_win.busy_hist[std::min<u64>(busy / 250'000, c_busy_buckets)]++;
			}

			f.frame = ~0ull;
			f.outstanding = 0;
			f.runs_n = 0;
			f.closed = false;
		}

		void try_finalize(frame_acc& f)
		{
			if (f.closed && f.outstanding == 0)
			{
				finalize(f);
			}
		}

		// The accumulator of a frame; a slot that still holds an older frame's unfinished business loses it (the ring is 64 frames deep).
		frame_acc& slot_for(u64 frame)
		{
			frame_acc& f = s_ring[frame % c_frame_ring];

			if (f.frame != frame)
			{
				if (f.frame != ~0ull && (f.outstanding || f.runs_n))
				{
					s_win.lost_frames++;
				}

				f = frame_acc{};
				f.frame = frame;
			}

			return f;
		}

		// The value at a percentile of a histogram whose buckets are `step` wide: the upper edge of the bucket that holds it. The report caps it at the
		// worst value seen (m9's first console window printed a median of 0.25 ms beside a worst of 0.21: the bucket's edge, not a value).
		template <usz N>
		double percentile(const std::array<u32, N>& hist, u64 total, double p, double step)
		{
			if (!total)
			{
				return 0.0;
			}

			const u64 rank = static_cast<u64>(std::ceil(static_cast<double>(total) * p));
			u64 seen = 0;

			for (usz i = 0; i < N; i++)
			{
				seen += hist[i];

				if (seen >= rank)
				{
					return static_cast<double>(i + 1) * step;
				}
			}

			return static_cast<double>(N) * step;
		}

		struct call_copy
		{
			u64 calls = 0;
			u64 nanos = 0;
			u64 worst = 0;
		};

		std::vector<std::string> build_report(const window& w, const u64* counters, const call_copy* calls, double wall, double period_ns)
		{
			std::vector<std::string> lines;

			if (wall < 0.05)
			{
				wall = 0.05;
			}

			const double interval_avg_ms = w.interval_n ? static_cast<double>(w.interval_ns) / static_cast<double>(w.interval_n) / 1e6 : 0.0;

			if (w.presents)
			{
				u64 over40 = 0;
				u64 over60 = 0;

				for (usz i = 40; i <= c_interval_buckets; i++)
				{
					over40 += w.interval_hist[i];

					if (i >= 60)
					{
						over60 += w.interval_hist[i];
					}
				}

				lines.push_back(fmt::format("GPU: %llu frames presented in %.1f s (%.1f per s); time between presents: avg %.1f ms, median %.0f, 95%% under %.0f, worst %.0f; "
					"%llu over 40 ms, %llu over 60 ms",
					static_cast<unsigned long long>(w.presents), wall, static_cast<double>(w.presents) / wall, interval_avg_ms,
					std::min(percentile(w.interval_hist, w.interval_n, 0.5, 1.0), static_cast<double>(w.interval_max) / 1e6),
					std::min(percentile(w.interval_hist, w.interval_n, 0.95, 1.0), static_cast<double>(w.interval_max) / 1e6),
					static_cast<double>(w.interval_max) / 1e6, static_cast<unsigned long long>(over40), static_cast<unsigned long long>(over60)));
			}

			if (w.gpu_frames)
			{
				const double frames = static_cast<double>(w.gpu_frames);
				const double busy_avg_ms = static_cast<double>(w.busy_ns) / frames / 1e6;
				const double span_avg_ms = static_cast<double>(w.span_ns) / frames / 1e6;
				const double share = interval_avg_ms > 0.0 ? busy_avg_ms / interval_avg_ms * 100.0 : 0.0;
				double ratio = 0.0;

				if (w.have_first && w.last_cpu > w.first_cpu + 1'000'000'000ull)
				{
					ratio = static_cast<double>(w.last_gpu - w.first_gpu) / static_cast<double>(w.last_cpu - w.first_cpu);
				}

				lines.push_back(fmt::format("GPU: the GPU ran commands for %.2f ms of a frame on average (%llu frames; median %.2f, 95%% under %.2f, worst %.2f), %.0f%% of the time between presents; "
					"first command's start to last one's end %.2f ms (worst %.2f); %.1f command buffers a frame; GPU clock / CPU clock %s (timestamp period %.3f ns)",
					busy_avg_ms, static_cast<unsigned long long>(w.gpu_frames),
					std::min(percentile(w.busy_hist, w.gpu_frames, 0.5, 0.25), static_cast<double>(w.busy_max) / 1e6),
					std::min(percentile(w.busy_hist, w.gpu_frames, 0.95, 0.25), static_cast<double>(w.busy_max) / 1e6),
					static_cast<double>(w.busy_max) / 1e6, share, span_avg_ms,
					static_cast<double>(w.span_max) / 1e6, static_cast<double>(w.gpu_runs) / frames,
					ratio > 0.0 ? fmt::format("%.3f", ratio).c_str() : "n/a", period_ns));
			}
			else if (w.presents > 10)
			{
				lines.push_back(fmt::format("GPU: no GPU timestamps came back in this window (%llu command buffers reported, %llu frames lost)",
					static_cast<unsigned long long>(w.gpu_runs), static_cast<unsigned long long>(w.lost_frames)));
			}

			const double per = w.presents ? static_cast<double>(w.presents) : 1.0;
			const auto c = [&](counter id) { return static_cast<double>(counters[static_cast<usz>(id)]) / per; };
			const double draws_all = c(counter::draws) + c(counter::draws_indexed) + c(counter::draws_multi);

			if (draws_all > 0.0 || c(counter::render_passes) > 0.0 || c(counter::dispatches) > 0.0)
			{
				lines.push_back(fmt::format("GPU: per %s: %.0f draws (%.0f plain, %.0f indexed, %.0f inside %.0f multi-draw calls), %.0f render passes, %.0f dispatches, "
					"%.0f pipeline binds, %.0f descriptor set binds, %.0f barriers (%.0f image barriers), copies %.0f buffer / %.0f image / %.0f buffer-image, "
					"%.0f blits, %.0f clears, %.0f fills",
					w.presents ? "frame" : "window", draws_all, c(counter::draws), c(counter::draws_indexed), c(counter::draws_multi), c(counter::multi_calls),
					c(counter::render_passes), c(counter::dispatches), c(counter::pipeline_binds), c(counter::descriptor_binds), c(counter::barriers),
					c(counter::image_barriers), c(counter::buffer_copies), c(counter::image_copies), c(counter::buffer_image_copies), c(counter::blits),
					c(counter::clears), c(counter::fills)));
			}

			// The calls that took the most CPU time, each with how often it was called, its average and its worst.
			std::vector<usz> order;

			for (usz i = 0; i < static_cast<usz>(call::_count); i++)
			{
				if (calls[i].calls)
				{
					order.push_back(i);
				}
			}

			std::sort(order.begin(), order.end(), [&](usz a, usz b) { return calls[a].nanos > calls[b].nanos; });

			for (usz k = 0; k < order.size() && k < 7; k++)
			{
				const call_copy& s = calls[order[k]];

				if (static_cast<double>(s.nanos) / 1e9 / wall < 0.0005 && k >= 3)
				{
					break;
				}

				lines.push_back(fmt::format("GPU:   %-26s %7.0f calls/s %9.3f ms each  worst %8.2f ms  %.3f threads' worth of time",
					call_name(static_cast<call>(order[k])), static_cast<double>(s.calls) / wall,
					static_cast<double>(s.nanos) / static_cast<double>(s.calls) / 1e6, static_cast<double>(s.worst) / 1e6, static_cast<double>(s.nanos) / 1e9 / wall));
			}

			if (w.rsx_frames)
			{
				const double n = static_cast<double>(w.rsx_frames);
				const auto ms = [&](s64 us) { return static_cast<double>(us) / n / 1000.0; };
				const auto pct = [](u64 part, u64 whole) { return whole ? static_cast<double>(part) * 100.0 / static_cast<double>(whole) : 0.0; };

				lines.push_back(fmt::format("GPU: RSX thread, per frame over %llu frames: %.0f draw calls, %.1f submits; setup %.2f ms, vertex upload %.2f ms, texture upload %.2f ms, "
					"draw execution %.2f ms, submit and flip %.2f ms; vertex cache hits %.0f%%, program cache lookups skipped %.0f%%",
					static_cast<unsigned long long>(w.rsx_frames), static_cast<double>(w.rsx_draws) / n, static_cast<double>(w.rsx_submits) / n, ms(w.rsx_setup),
					ms(w.rsx_vertex), ms(w.rsx_texture), ms(w.rsx_draw_exec), ms(w.rsx_flip),
					pct(w.rsx_vertex_requests - w.rsx_vertex_misses, w.rsx_vertex_requests), pct(w.rsx_program_elided, w.rsx_program_lookups)));
			}

			if (w.lost_frames && w.gpu_frames)
			{
				lines.push_back(fmt::format("GPU: %llu frame(s) lost their command buffers' results (more than 64 frames behind)", static_cast<unsigned long long>(w.lost_frames)));
			}

			return lines;
		}

		void read_calls(call_copy* out, bool reset)
		{
			for (usz i = 0; i < static_cast<usz>(call::_count); i++)
			{
				detail::call_stat& s = detail::g_calls[i];

				if (reset)
				{
					out[i] = {s.calls.exchange(0), s.nanos.exchange(0), s.worst.exchange(0)};
				}
				else
				{
					out[i] = {s.calls.load(), s.nanos.load(), s.worst.load()};
				}
			}
		}
	}

	const char* counter_name(counter c)
	{
		static constexpr const char* names[] = {"draws", "draws_indexed", "draws_multi", "multi_calls", "render_passes", "dispatches", "pipeline_binds",
			"descriptor_binds", "barriers", "image_barriers", "buffer_copies", "image_copies", "buffer_image_copies", "blits", "clears", "fills"};
		static_assert(std::size(names) == static_cast<usz>(counter::_count));
		return static_cast<usz>(c) < std::size(names) ? names[static_cast<usz>(c)] : "?";
	}

	const char* call_name(call c)
	{
		static constexpr const char* names[] = {"vkQueueSubmit", "vkQueuePresentKHR", "vkAcquireNextImageKHR", "vkWaitForFences", "vkDeviceWaitIdle",
			"vkGetQueryPoolResults", "vkCreateGraphicsPipelines", "vkCreateComputePipelines", "vkCreateShaderModule", "vkAllocateMemory", "vkFreeMemory",
			"vkFlushMappedMemoryRanges", "vkInvalidateMappedMemoryRanges", "vkBeginCommandBuffer", "vkEndCommandBuffer", "vkCreateImage", "vkCreateBuffer"};
		static_assert(std::size(names) == static_cast<usz>(call::_count));
		return static_cast<usz>(c) < std::size(names) ? names[static_cast<usz>(c)] : "?";
	}

	void set_wanted(bool want)
	{
		s_wanted.store(want, std::memory_order_relaxed);
	}

	bool wanted()
	{
		return s_wanted.load(std::memory_order_relaxed);
	}

	bool active()
	{
		return s_active.load(std::memory_order_relaxed);
	}

	void set_active(bool on)
	{
		if (on && !wanted())
		{
			return;
		}

		s_active.store(on, std::memory_order_relaxed);
	}

	bool rsx_timing()
	{
		return active();
	}

	u64 now_ns()
	{
		timespec ts{};
		clock_gettime(CLOCK_MONOTONIC, &ts);
		return static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);
	}

	void note_call(call c, u64 ns)
	{
		detail::call_stat& s = detail::g_calls[static_cast<usz>(c)];
		s.calls.fetch_add(1, std::memory_order_relaxed);
		s.nanos.fetch_add(ns, std::memory_order_relaxed);

		u64 seen = s.worst.load(std::memory_order_relaxed);

		while (ns > seen && !s.worst.compare_exchange_weak(seen, ns, std::memory_order_relaxed))
		{
		}
	}

	u64 current_frame()
	{
		return s_frame.load(std::memory_order_relaxed);
	}

	u64 generation()
	{
		return s_generation.load(std::memory_order_relaxed);
	}

	void gpu_submitted(u64 frame)
	{
		std::lock_guard lock(s_lock);
		frame_acc& f = slot_for(frame);
		f.outstanding++;

		// The present of this frame has happened already (another thread submitted after it, or this call raced it).
		if (frame < s_frame.load(std::memory_order_relaxed))
		{
			f.closed = true;
		}
	}

	void gpu_ran(u64 frame, u64 begin_ns, u64 end_ns, u64 submit_cpu_ns)
	{
		std::lock_guard lock(s_lock);
		s_win.gpu_runs++;

		if (!s_win.have_first)
		{
			s_win.have_first = true;
			s_win.first_gpu = begin_ns;
			s_win.first_cpu = submit_cpu_ns;
		}

		s_win.last_gpu = begin_ns;
		s_win.last_cpu = submit_cpu_ns;

		frame_acc& f = s_ring[frame % c_frame_ring];

		if (f.frame != frame)
		{
			return; // its frame was overwritten: counted as lost
		}

		if (f.runs_n < c_runs_per_frame)
		{
			f.runs[f.runs_n++] = {begin_ns, std::max(begin_ns, end_ns)};
		}

		if (f.outstanding)
		{
			f.outstanding--;
		}

		try_finalize(f);
	}

	void gpu_dropped(u64 frame)
	{
		std::lock_guard lock(s_lock);
		frame_acc& f = s_ring[frame % c_frame_ring];

		if (f.frame != frame)
		{
			return;
		}

		if (f.outstanding)
		{
			f.outstanding--;
		}

		try_finalize(f);
	}

	void frame_presented(u64 cpu_ns)
	{
		std::lock_guard lock(s_lock);
		const u64 ended = s_frame.fetch_add(1, std::memory_order_relaxed);
		s_win.presents++;

		if (s_last_present_ns && cpu_ns > s_last_present_ns)
		{
			const u64 dt = cpu_ns - s_last_present_ns;
			s_win.interval_ns += dt;
			s_win.interval_n++;
			s_win.interval_max = std::max(s_win.interval_max, dt);
			s_win.interval_hist[std::min<u64>(dt / 1'000'000, c_interval_buckets)]++;
		}

		s_last_present_ns = cpu_ns;

		frame_acc& f = s_ring[ended % c_frame_ring];

		if (f.frame == ended)
		{
			f.closed = true;
			try_finalize(f);
		}
	}

	void set_timestamp_period(double ns)
	{
		s_period_ns.store(ns, std::memory_order_relaxed);
	}

	void note_rsx_frame(const rsx_frame& frame)
	{
		std::lock_guard lock(s_lock);
		s_win.rsx_frames++;
		s_win.rsx_draws += frame.draw_calls;
		s_win.rsx_submits += frame.submits;
		s_win.rsx_setup += frame.setup_us;
		s_win.rsx_vertex += frame.vertex_upload_us;
		s_win.rsx_texture += frame.texture_upload_us;
		s_win.rsx_draw_exec += frame.draw_exec_us;
		s_win.rsx_flip += frame.flip_us;
		s_win.rsx_vertex_requests += frame.vertex_cache_requests;
		s_win.rsx_vertex_misses += frame.vertex_cache_misses;
		s_win.rsx_program_lookups += frame.program_lookups;
		s_win.rsx_program_elided += frame.program_elided;
	}

	void set_poll_hook(void (*hook)())
	{
		s_poll_hook.store(hook, std::memory_order_relaxed);
	}

	void poll()
	{
		if (void (*const hook)() = s_poll_hook.load(std::memory_order_relaxed))
		{
			hook();
		}
	}

	void report(double wall_seconds)
	{
		if (!wanted())
		{
			return;
		}

		window w;
		u64 counters[static_cast<usz>(counter::_count)];
		call_copy calls[static_cast<usz>(call::_count)];

		{
			std::lock_guard lock(s_lock);
			w = s_win;
			s_win = window{};
		}

		for (usz i = 0; i < static_cast<usz>(counter::_count); i++)
		{
			counters[i] = detail::g_counters[i].exchange(0);
		}

		read_calls(calls, true);

		for (const std::string& line : build_report(w, counters, calls, wall_seconds, s_period_ns.load(std::memory_order_relaxed)))
		{
			ps5::log::info("PROF", "%s", line.c_str());
		}
	}

	window_numbers peek_window()
	{
		std::lock_guard lock(s_lock);
		window_numbers n;
		n.presents = s_win.presents;
		n.gpu_frames = s_win.gpu_frames;
		n.gpu_runs = s_win.gpu_runs;
		n.lost_frames = s_win.lost_frames;

		if (s_win.gpu_frames)
		{
			n.busy_avg_ms = static_cast<double>(s_win.busy_ns) / static_cast<double>(s_win.gpu_frames) / 1e6;
			n.span_avg_ms = static_cast<double>(s_win.span_ns) / static_cast<double>(s_win.gpu_frames) / 1e6;
		}

		n.busy_max_ms = static_cast<double>(s_win.busy_max) / 1e6;

		if (s_win.interval_n)
		{
			n.interval_avg_ms = static_cast<double>(s_win.interval_ns) / static_cast<double>(s_win.interval_n) / 1e6;
		}

		n.interval_max_ms = static_cast<double>(s_win.interval_max) / 1e6;

		if (s_win.have_first && s_win.last_cpu > s_win.first_cpu)
		{
			n.clock_ratio = static_cast<double>(s_win.last_gpu - s_win.first_gpu) / static_cast<double>(s_win.last_cpu - s_win.first_cpu);
		}

		n.rsx_frames = s_win.rsx_frames;
		return n;
	}

	void reset_all()
	{
		std::lock_guard lock(s_lock);
		s_win = window{};
		s_last_present_ns = 0;

		for (frame_acc& f : s_ring)
		{
			f = frame_acc{};
		}

		s_frame.store(0, std::memory_order_relaxed);
		s_generation.fetch_add(1, std::memory_order_relaxed);

		for (auto& c : detail::g_counters)
		{
			c.store(0);
		}

		for (auto& s : detail::g_calls)
		{
			s.calls.store(0);
			s.nanos.store(0);
			s.worst.store(0);
		}
	}

	test_result selftest()
	{
		test_result result;
		std::vector<std::string> problems;

		const auto check = [&](bool ok, const std::string& what)
		{
			if (!ok)
			{
				problems.push_back(what);
			}
		};

		const auto near = [](double a, double b, double tolerance) { return std::fabs(a - b) <= tolerance; };

		reset_all();
		set_timestamp_period(10.0);

		// A: a hundred frames, 33.333 ms apart. Each has three command buffers: [0.2, 4.2] ms and [4.0, 6.0] (they overlap by 0.2) and [9.0, 12.0]
		// (after a gap of 3 ms): the GPU was busy for 8.8 ms of the 11.8 ms from the first start to the last end. The results come back in
		// another order in every other frame, and some after the present.
		constexpr u64 pitch = 33'333'333;
		constexpr u64 gpu_base = 5'000'000'000'000ull; // the GPU's clock has its own origin
		constexpr u64 cpu_base = 1'000'000'000ull;
		const u64 first_frame = current_frame();

		for (u64 k = 0; k < 100; k++)
		{
			const u64 frame = current_frame();
			const u64 g = gpu_base + k * pitch;
			const u64 cpu = cpu_base + k * pitch;
			const run runs[3] = {{g + 200'000, g + 4'200'000}, {g + 4'000'000, g + 6'000'000}, {g + 9'000'000, g + 12'000'000}};
			check(frame == first_frame + k, "the frame counter does not follow the presents");

			for (int i = 0; i < 3; i++)
			{
				gpu_submitted(frame);
			}

			const int order_even[3] = {2, 0, 1};
			const int order_odd[3] = {0, 1, 2};
			const int* order = (k % 2) ? order_odd : order_even;

			if (k % 3 == 0)
			{
				// Results before the present.
				for (int i = 0; i < 3; i++)
				{
					gpu_ran(frame, runs[order[i]].begin, runs[order[i]].end, cpu);
				}

				frame_presented(cpu + 14'000'000);
			}
			else
			{
				// The present first; the last result finishes the frame.
				frame_presented(cpu + 14'000'000);

				for (int i = 0; i < 3; i++)
				{
					gpu_ran(frame, runs[order[i]].begin, runs[order[i]].end, cpu);
				}
			}
		}

		{
			const window_numbers n = peek_window();
			check(n.presents == 100, fmt::format("A: %llu presents, wanted 100", static_cast<unsigned long long>(n.presents)));
			check(n.gpu_frames == 100, fmt::format("A: %llu frames with GPU time, wanted 100", static_cast<unsigned long long>(n.gpu_frames)));
			check(n.gpu_runs == 300, fmt::format("A: %llu command buffers, wanted 300", static_cast<unsigned long long>(n.gpu_runs)));
			check(near(n.busy_avg_ms, 8.8, 0.001), fmt::format("A: busy %.4f ms, wanted 8.8 (the overlap counted once)", n.busy_avg_ms));
			check(near(n.busy_max_ms, 8.8, 0.001), fmt::format("A: busiest frame %.4f ms, wanted 8.8", n.busy_max_ms));
			check(near(n.span_avg_ms, 11.8, 0.001), fmt::format("A: span %.4f ms, wanted 11.8", n.span_avg_ms));
			check(near(n.interval_avg_ms, 33.333, 0.01), fmt::format("A: presents %.4f ms apart, wanted 33.333", n.interval_avg_ms));
			check(near(n.clock_ratio, 1.0, 0.001), fmt::format("A: clock ratio %.5f, wanted 1", n.clock_ratio));
			check(n.lost_frames == 0, "A: frames lost");
		}

		// B: a frame whose command buffers never come back (the submit failed, or the GPU hung) must not stay open for ever, and is not a
		// frame with GPU time.
		{
			const window_numbers before = peek_window();
			const u64 frame = current_frame();
			gpu_submitted(frame);
			gpu_submitted(frame);
			frame_presented(cpu_base + 200 * pitch);
			gpu_dropped(frame);
			gpu_dropped(frame);
			const window_numbers after = peek_window();
			check(after.gpu_frames == before.gpu_frames, "B: a frame of dropped command buffers counted as a frame with GPU time");
			check(after.presents == before.presents + 1, "B: the present was not counted");
		}

		// C: a frame with no command buffers at all (a present with nothing drawn) is only a present.
		{
			const window_numbers before = peek_window();
			frame_presented(cpu_base + 201 * pitch);
			const window_numbers after = peek_window();
			check(after.gpu_frames == before.gpu_frames && after.presents == before.presents + 1, "C: an empty frame");
		}

		// D: a frame that stays open for more than the ring's 64 frames is given up (its slot is wanted by a newer frame).
		{
			const window_numbers before = peek_window();
			const u64 frame = current_frame();
			gpu_submitted(frame);

			for (int i = 0; i < 70; i++)
			{
				frame_presented(cpu_base + (300 + static_cast<u64>(i)) * pitch);
			}

			gpu_submitted(frame + 64); // a command buffer of a frame 64 later wants the slot (the ring is 64 frames deep): `frame` is given up
			gpu_ran(frame, gpu_base, gpu_base + 1000, cpu_base); // arrives far too late: ignored
			const window_numbers after = peek_window();
			check(after.lost_frames == before.lost_frames + 1, fmt::format("D: %llu frames lost, wanted %llu", static_cast<unsigned long long>(after.lost_frames),
				static_cast<unsigned long long>(before.lost_frames + 1)));
			check(after.gpu_frames == before.gpu_frames, "D: a late result made a frame");
		}

		// E: the counters, the timed calls and the report.
		{
			count(counter::draws, 100);
			count(counter::draws_indexed, 1800);
			count(counter::draws_multi, 4000);
			count(counter::multi_calls, 40);
			count(counter::render_passes, 214);
			count(counter::barriers, 380);
			count(counter::image_barriers, 512);

			for (int i = 0; i < 5; i++)
			{
				note_call(call::queue_submit, 200'000 + static_cast<u64>(i) * 50'000);
			}

			note_call(call::acquire_image, 12'000'000);

			rsx_frame frame;
			frame.draw_calls = 1850;
			frame.submits = 3;
			frame.setup_us = 3100;
			frame.vertex_upload_us = 900;
			frame.texture_upload_us = 1400;
			frame.draw_exec_us = 5900;
			frame.flip_us = 12400;
			frame.vertex_cache_requests = 1000;
			frame.vertex_cache_misses = 360;
			frame.program_lookups = 500;
			frame.program_elided = 355;
			note_rsx_frame(frame);
			note_rsx_frame(frame);

			window w;
			{
				std::lock_guard lock(s_lock);
				w = s_win;
			}

			u64 counters[static_cast<usz>(counter::_count)];
			call_copy calls[static_cast<usz>(call::_count)];

			for (usz i = 0; i < static_cast<usz>(counter::_count); i++)
			{
				counters[i] = detail::g_counters[i].load();
			}

			read_calls(calls, false);
			const std::vector<std::string> lines = build_report(w, counters, calls, 3.3, 10.0);

			std::string all;

			for (const std::string& line : lines)
			{
				all += line;
				all += '\n';
			}

			const auto has = [&](const char* text) { return all.find(text) != std::string::npos; };
			check(has("frames presented"), "E: no pacing line");
			check(has("the GPU ran commands for 8.80 ms of a frame"), "E: the busy time is not 8.80 ms in the report: " + all);
			check(has("vkQueueSubmit") && has("vkAcquireNextImageKHR"), "E: the timed calls are missing from the report");
			check(has("RSX thread, per frame over 2 frames"), "E: no RSX line");
			check(has("setup 3.10 ms") && has("draw execution 5.90 ms"), "E: the RSX stage times are wrong in the report");
			check(has("vertex cache hits 64%") && has("program cache lookups skipped 71%"), "E: the RSX cache ratios are wrong in the report");
			check(has("barriers (512 image barriers)") || has("image barriers"), "E: the barriers are missing");
		}

		// F: a clock that runs at the wrong rate shows in the ratio (a period off by a factor of two).
		{
			reset_all();

			for (u64 k = 0; k < 50; k++)
			{
				const u64 frame = current_frame();
				gpu_submitted(frame);
				gpu_ran(frame, gpu_base + k * pitch * 2, gpu_base + k * pitch * 2 + 1'000'000, cpu_base + k * pitch);
				frame_presented(cpu_base + k * pitch + 14'000'000);
			}

			const window_numbers n = peek_window();
			check(near(n.clock_ratio, 2.0, 0.01), fmt::format("F: clock ratio %.4f, wanted 2", n.clock_ratio));
		}

		reset_all();

		if (problems.empty())
		{
			result.ok = true;
			result.text = "the GPU profile's accounting passed: 100 frames of overlapping and gaping command buffers in both orders, frames without results, an empty frame, "
				"a frame lost off the ring, the counters, the call timings, the RSX line and a clock at the wrong rate";
		}
		else
		{
			result.text = problems.front();

			for (usz i = 1; i < problems.size() && i < 4; i++)
			{
				result.text += "; " + problems[i];
			}
		}

		return result;
	}
}

// The hooks of the core (declared where they are called: RSXThread.cpp, VKPresent.cpp), like the profiler's in ps5_sampler.cpp.
bool ps5_gpuprof_rsx_timing()
{
	return ps5::gpuprof::rsx_timing();
}

void ps5_gpuprof_rsx_frame(u32 draw_calls, u32 submits, s64 setup_us, s64 vertex_upload_us, s64 texture_upload_us, s64 draw_exec_us, s64 flip_us,
	u32 vertex_cache_requests, u32 vertex_cache_misses, u32 program_lookups, u32 program_elided)
{
	if (!ps5::gpuprof::active())
	{
		return;
	}

	ps5::gpuprof::rsx_frame frame;
	frame.draw_calls = draw_calls;
	frame.submits = submits;
	frame.setup_us = setup_us;
	frame.vertex_upload_us = vertex_upload_us;
	frame.texture_upload_us = texture_upload_us;
	frame.draw_exec_us = draw_exec_us;
	frame.flip_us = flip_us;
	frame.vertex_cache_requests = vertex_cache_requests;
	frame.vertex_cache_misses = vertex_cache_misses;
	frame.program_lookups = program_lookups;
	frame.program_elided = program_elided;
	ps5::gpuprof::note_rsx_frame(frame);
}

// The last flip's resolutions (VKPresent.cpp), for the performance overlay's "RES" line (overlay_perf_metrics.cpp): 16 bits each, packed.
namespace
{
	std::atomic<u64> s_flip_resolution{0};
}

void ps5_note_flip_resolution(u32 render_width, u32 render_height, u32 output_width, u32 output_height)
{
	const auto clip = [](u32 v) { return static_cast<u64>(std::min<u32>(v, 0xffff)); };
	s_flip_resolution.store(clip(render_width) | clip(render_height) << 16 | clip(output_width) << 32 | clip(output_height) << 48, std::memory_order_relaxed);
}

std::string ps5_flip_resolution_text()
{
	const u64 v = s_flip_resolution.load(std::memory_order_relaxed);

	if (!v)
	{
		return "-";
	}

	return fmt::format("%ux%u > %ux%u", static_cast<u32>(v & 0xffff), static_cast<u32>(v >> 16 & 0xffff), static_cast<u32>(v >> 32 & 0xffff), static_cast<u32>(v >> 48 & 0xffff));
}
