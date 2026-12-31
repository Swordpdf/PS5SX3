// PS5SX3 TB11: the session log's row a second at a constant cost (ps5_sessionlog.cpp).
//
// A tester's session CSV showed the logger's own cost (row_us, on the frontend's loop) grow from 455 us to 67,629 us a second over 11
// minutes, one second taking 951 ms; another console's summary put 9,987 of 10,340 us in "the memory's calls" with a 3.1 s second. The row
// read, every second: the memory backend's counters under its lock (the lock the game's threads take for every commit and protection
// change), the direct-memory ledger's whole table (8192 entries, copied under the allocators' lock and grouped in a std::map), and two kernel
// queries that search the process's memory maps (the flexible memory free, the largest free direct block), whose cost grows with the
// mappings and which wait for the kernel's map lock while the game's threads change them. It also kept every thread that had ended with any CPU time in its table, walked at every
// row. Now: the backend's counters only when its lock is free (the last ones otherwise), the ledger's live bytes as a counter, the two kernel
// queries every 10th row (every 60th once one takes 2 ms or more), and the threads that ended folded into the 8 busiest (the summary's).
//
// Also here, for the same test: the kinds of threads, rsx_busy, and where a frame's time went (time_split).
//
// Plain C++, of RPCS3 only the TSC (util/tsc.hpp): the host test tools/ps5/tests/test-sessionlog-rows-ps5.sh writes thousands of rows through them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/video/ps5_rsx_time.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ps5::sessionlog
{
	// The kinds of threads that the CPU columns tell apart (cpu_ppu ... cpu_other).
	enum thread_kind : std::uint32_t
	{
		k_ppu,
		k_spu,
		k_rsx,
		k_compile,
		k_audio,
		k_other,
		k_count
	};

	// The compilers that work while a game runs. Their names are short: "RSX.W3" (pipelines, VKPipelineCompiler.cpp), "SPUW.2" (SPU code,
	// SPUCommonRecompiler.cpp), "PPUW.1.5" (PPU code, PPUThread.cpp); ps5_thread.cpp's pin rules know the same three. Up to 1.0 they counted as
	// RSX, SPU and PPU: cpu_compile stayed at 0.00 while a game compiled, and cpu_rsx went well over the one core that the RSX thread can use.
	// A thread that saves the pipelines made during a game ("RSX Cache Writer") belongs to them: it has work when they have.
	inline bool is_compile_worker(std::string_view name)
	{
		return name.starts_with("RSX.W") || name.starts_with("SPUW.") || name.starts_with("PPUW.") || name == "RSX Cache Writer";
	}

	inline thread_kind kind_of(std::string_view name)
	{
		constexpr auto none = std::string_view::npos;

		// A guest thread first: games name their own threads "Workers_0" and the like (The Darkness), which are not compiles.
		if (name.starts_with("PPU["))
		{
			return k_ppu;
		}

		if (name.starts_with("SPU["))
		{
			return k_spu;
		}

		if (is_compile_worker(name) || name.find("Worker") != none || name.find("ompil") != none || name.find("LLVM") != none || name.find("Decompiler") != none)
		{
			return k_compile;
		}

		if (name.starts_with("PPU"))
		{
			return k_ppu;
		}

		if (name.starts_with("SPU"))
		{
			return k_spu;
		}

		if (name.starts_with("rsx") || name.starts_with("RSX"))
		{
			return k_rsx;
		}

		if (name.find("udio") != none)
		{
			return k_audio;
		}

		return k_other;
	}

	struct thread_acc
	{
		char name[64]{};
		std::uint64_t last_us = 0;
		std::uint64_t total_us = 0; // in this session
		std::uint32_t seen = 0;     // the sample that saw it last
	};

	// The threads' CPU clocks: the live ones by id, and of those that ended only the busiest (the summary lists 8).
	class thread_table
	{
	public:
		static constexpr std::size_t k_ended_kept = 8;

		thread_acc& at(std::uint64_t id)
		{
			return m_live[id];
		}

		// After a row's reads: the threads not seen at `sample` ended; one that had CPU time goes to the ended list if it is among its busiest.
		void sweep(std::uint32_t sample)
		{
			for (auto it = m_live.begin(); it != m_live.end();)
			{
				if (it->second.seen == sample)
				{
					++it;
					continue;
				}

				if (it->second.total_us)
				{
					keep_ended(it->second);
				}

				it = m_live.erase(it);
			}
		}

		bool empty() const
		{
			return m_live.empty() && m_ended.empty();
		}

		std::size_t live() const
		{
			return m_live.size();
		}

		std::size_t ended_kept() const
		{
			return m_ended.size();
		}

		// The live ones and the busiest that ended (no thread that ended outside them can be among the busiest 8 of all).
		std::vector<const thread_acc*> all() const
		{
			std::vector<const thread_acc*> out;
			out.reserve(m_live.size() + m_ended.size());

			for (const auto& [id, t] : m_live)
			{
				out.push_back(&t);
			}

			for (const thread_acc& t : m_ended)
			{
				out.push_back(&t);
			}

			return out;
		}

	private:
		void keep_ended(const thread_acc& t)
		{
			if (m_ended.size() < k_ended_kept)
			{
				m_ended.push_back(t);
				return;
			}

			auto least = std::min_element(m_ended.begin(), m_ended.end(), [](const thread_acc& a, const thread_acc& b) { return a.total_us < b.total_us; });

			if (least->total_us < t.total_us)
			{
				*least = t;
			}
		}

		std::unordered_map<std::uint64_t, thread_acc> m_live;
		std::vector<thread_acc> m_ended;
	};

	// The rows that ask the kernel's memory queries: every `every` rows, every `slow_every` once a query took `slow_ms` or more.
	struct query_cadence
	{
		std::uint32_t every = 10;
		std::uint32_t slow_every = 60;
		double slow_ms = 2.0;
		std::uint32_t wait = 0; // rows until the next query (0: this one)
		bool slow = false;

		bool due()
		{
			if (wait)
			{
				wait--;
				return false;
			}

			wait = (slow ? slow_every : every) - 1;
			return true;
		}

		// What the query took; true the first time it was slow.
		bool took(double ms)
		{
			if (ms >= slow_ms && !slow)
			{
				slow = true;
				wait = slow_every - 1;
				return true;
			}

			return false;
		}
	};

	// PS5SX3 TB19: the rsx_busy column, the share of a row's wall time the RSX thread was not idle (an empty FIFO, a jump to self, an
	// NV406E semaphore wait: RSXThread.h ps5_publish_idle). The thread's CPU (cpu_rsx) is a full core in those waits too with "RSX Idle:
	// Yield", so it cannot say whether the RSX limits the frame rate; this can. -1 (written empty) when unknown: no RSX yet, the first row,
	// or the counter went back (a new renderer).
	struct rsx_busy_meter
	{
		std::uint64_t last_idle_us = 0;
		std::uint64_t last_wall_us = 0;
		bool have = false;
		double idle_share = -1.0; // the last row's, as published: over 1 when the frame limiter slept in a wait that counted as idle already

		// idle_us and since_us as published (ps5::rsxmem::g_counters), now_us on the same clock (get_system_time).
		double row(std::uint64_t idle_us, std::uint64_t since_us, std::uint64_t now_us)
		{
			idle_share = -1.0;

			if (!idle_us && !since_us)
			{
				have = false; // no RSX thread has published yet
				return -1.0;
			}

			const std::uint64_t idle = idle_us + (since_us && now_us > since_us ? now_us - since_us : 0);
			const bool usable = have && idle >= last_idle_us && now_us > last_wall_us;
			double busy = -1.0;

			if (usable)
			{
				const double wall = static_cast<double>(now_us - last_wall_us);
				idle_share = static_cast<double>(idle - last_idle_us) / wall;
				busy = std::clamp(1.0 - idle_share, 0.0, 1.0);
			}

			last_idle_us = idle;
			last_wall_us = now_us;
			have = true;
			return busy;
		}
	};

	// Where the RSX thread's time went (ps5/video/ps5_rsx_time.h), in the order of the CSV's columns. All but the last two are 1 together, in
	// shares of a row's time.
	enum split_part : std::uint32_t
	{
		sp_game,     // idle: the game had nothing for it to do
		sp_limit,    // the frame limit's sleep
		sp_gpu,      // it waited for the graphics chip, also for a free picture while the chip still drew
		sp_display,  // it waited for a free picture that only the screen kept, or presented one
		sp_drawing,  // what is left: its own work with the driver's, and waits for locks
		sp_shaders,  // new shaders and pipelines
		sp_textures, // texture uploads
		sp_vertices, // vertex and index uploads (from one draw in 61)
		sp_offload,  // it waited for the offload thread (Multithreaded RSX)
		sp_delay,    // Driver Wake-Up Delay
		sp_others,   // beside them: other threads waited for the graphics chip, the game's own (which keeps the RSX thread idle) or the offload thread
		sp_framegen, // of sp_gpu and sp_display: the waits for a free picture with frame generation's pictures before it
		sp_count
	};

	inline constexpr std::array<const char*, sp_count> k_split_columns{"rsx_game", "rsx_limit", "rsx_gpu", "rsx_display", "rsx_drawing", "rsx_shaders",
		"rsx_textures", "rsx_vertices", "rsx_offload", "rsx_delay", "gpu_others", "rsx_framegen"};

	struct time_split
	{
		bool known = false;    // not before the RSX thread runs, nor in the first row
		bool framegen = false; // frame generation showed pictures
		std::array<double, sp_count> of{};

		// The row's fields, k_split_columns: percent of its time, all empty when unknown, and the last one also without frame generation. Each
		// comes after a comma.
		std::string fields() const
		{
			std::string out;

			for (std::uint32_t i = 0; i < sp_count; i++)
			{
				char buf[32];
				std::snprintf(buf, sizeof(buf), known && (framegen || i != sp_framegen) ? ",%.0f" : ",", of[i] * 100.0);
				out += buf;
			}

			return out;
		}
	};

	struct time_split_meter
	{
		rsxtime::snapshot last;
		bool have = false;

		// `idle_share`: rsx_busy_meter's, of the same row.
		time_split row(double idle_share, const rsxtime::snapshot& now)
		{
			time_split s;

			if (have && idle_share >= 0.0 && now.at > last.at)
			{
				const double wall = static_cast<double>(now.at - last.at);
				double left = 1.0; // the clocks are not read at the same moment: a part takes no more than what is left
				const auto share = [&](std::uint64_t before, std::uint64_t after)
				{
					return after > before ? static_cast<double>(after - before) / wall : 0.0;
				};
				const auto take = [&](split_part to, double x)
				{
					s.of[to] = std::clamp(x, 0.0, left);
					left = std::max(0.0, left - s.of[to]);
				};
				const auto part = [&](rsxtime::part p)
				{
					return share(last.ticks[static_cast<std::uint32_t>(p)], now.ticks[static_cast<std::uint32_t>(p)]);
				};

				take(sp_limit, part(rsxtime::part::limit));
				take(sp_gpu, part(rsxtime::part::gpu));
				take(sp_display, part(rsxtime::part::display));
				take(sp_shaders, part(rsxtime::part::shaders));
				take(sp_textures, part(rsxtime::part::textures));
				take(sp_offload, part(rsxtime::part::offload));
				take(sp_delay, part(rsxtime::part::delay));
				take(sp_game, idle_share - part(rsxtime::part::limit) - share(last.in_idle, now.in_idle)); // the limiter adds its sleep to the idle time
				take(sp_vertices, part(rsxtime::part::vertices));
				s.of[sp_drawing] = left;
				s.of[sp_others] = share(last.others, now.others);
				s.of[sp_framegen] = std::min(share(last.framegen, now.framegen), s.of[sp_gpu] + s.of[sp_display]);
				s.framegen = now.generated > last.generated;
				s.known = true;
			}

			last = now;
			have = true;
			return s;
		}
	};

	// Seconds of play added up.
	struct split_sum
	{
		double seconds = 0;
		double framegen = 0; // of them: with frame generation's pictures
		double frames = 0;
		double pipelines = 0; // new ones
		std::array<double, sp_count> spent{}; // seconds

		void add(double span_s, double n, double new_pipelines, const time_split& s)
		{
			seconds += span_s;
			framegen += s.framegen ? span_s : 0.0;
			frames += n;
			pipelines += new_pipelines;

			for (std::uint32_t i = 0; i < sp_count; i++)
			{
				spent[i] += s.of[i] * span_s;
			}
		}

		void add(const split_sum& o)
		{
			seconds += o.seconds;
			framegen += o.framegen;
			frames += o.frames;
			pipelines += o.pipelines;

			for (std::uint32_t i = 0; i < sp_count; i++)
			{
				spent[i] += o.spent[i];
			}
		}

		// "16.7 ms a frame: game 6.1, limit 4.9, GPU 0.3, display 0.1, drawing 4.6, shaders 0.0, textures 0.4, vertices 0.3". Only when there is
		// something to say: offload and delay, and after the frame's parts the other threads' waits and frame generation.
		std::string text() const
		{
			constexpr std::array<const char*, sp_others> names{"game", "limit", "GPU", "display", "drawing", "shaders", "textures", "vertices", "offload",
				"delay"};
			const double ms = frames > 0 ? 1000.0 / frames : 0.0;
			char buf[96];
			std::snprintf(buf, sizeof(buf), "%.1f ms a frame:", seconds * ms);
			std::string out = buf;

			for (std::uint32_t i = 0; i < names.size(); i++)
			{
				if (i < sp_offload || spent[i] * ms >= 0.05)
				{
					std::snprintf(buf, sizeof(buf), "%s %s %.1f", i ? "," : "", names[i], spent[i] * ms);
					out += buf;
				}
			}

			if (spent[sp_others] * ms >= 0.05)
			{
				std::snprintf(buf, sizeof(buf), "; other threads waited %.1f for the GPU", spent[sp_others] * ms);
				out += buf;
			}

			if (framegen > 0)
			{
				std::snprintf(buf, sizeof(buf), "; frame generation in %.0f s, %.1f of GPU and display", framegen, spent[sp_framegen] * ms);
				out += buf;
			}

			return out;
		}
	};

	// The seconds of play by their frame rate, so that the slow ones can be told from the usual ones at the end, when the session's usual rate is
	// known: slow is under 80% of the median second's.
	class split_by_rate
	{
	public:
		static constexpr std::uint32_t k_rates = 128; // a frame a second each; 127 and more in the last one
		static constexpr double k_from_s = 30.0;      // seconds after the first frame that are left out (loading, the first pipelines)
		static constexpr double k_least_s = 30.0;     // less play than this says nothing

		// Every row of the session in its order, `at_s` its end and `pipelines` all of them so far. Counted are the seconds of play that have a frame
		// (a loading screen says nothing about one), k_from_s after the first.
		void row(double at_s, double span_s, bool running, double fps, double frames, double pipelines, const time_split& s)
		{
			const double made = std::max(0.0, pipelines - m_pipelines);
			m_pipelines = pipelines;

			if (frames <= 0)
			{
				return;
			}

			if (m_first_s < 0)
			{
				m_first_s = at_s;
			}
			else if (running && s.known && at_s - span_s >= m_first_s + k_from_s)
			{
				add(fps, span_s, frames, made, s);
			}
		}

		void add(double fps, double span_s, double frames, double new_pipelines, const time_split& s)
		{
			m_rates[std::min(k_rates - 1, static_cast<std::uint32_t>(std::max(0.0, fps)))].add(span_s, frames, new_pipelines, s);
		}

		// Two lines, the usual seconds and the slow ones; none without enough play.
		std::vector<std::string> lines() const
		{
			double all = 0, seen = 0;

			for (const split_sum& r : m_rates)
			{
				all += r.seconds;
			}

			if (all < k_least_s)
			{
				return {};
			}

			std::uint32_t median = 0;

			while ((seen += m_rates[median].seconds) < all / 2 && median < k_rates - 1)
			{
				median++;
			}

			const std::uint32_t from = static_cast<std::uint32_t>(0.8 * (median + 0.5) + 0.5); // the lowest rate that is not slow
			split_sum usual, slow;

			for (std::uint32_t i = 0; i < k_rates; i++)
			{
				(i < from ? slow : usual).add(m_rates[i]);
			}

			const auto line = [&](const char* which, const split_sum& s)
			{
				char buf[96];
				std::snprintf(buf, sizeof(buf), "RSX thread, %s %u fps):", which, from);
				std::string out = buf;

				if (s.frames <= 0)
				{
					return out + " none";
				}

				std::snprintf(buf, sizeof(buf), " %.0f s at %.1f fps: ", s.seconds, s.frames / s.seconds);
				out += buf + s.text();
				std::snprintf(buf, sizeof(buf), "; %.2f new pipelines a second", s.pipelines / s.seconds);
				return out + buf;
			};

			return {line("usual seconds (from", usual), line("slow seconds (under", slow)};
		}

	private:
		std::array<split_sum, k_rates> m_rates{};
		double m_first_s = -1; // the first row with a frame
		double m_pipelines = 0;
	};
}
