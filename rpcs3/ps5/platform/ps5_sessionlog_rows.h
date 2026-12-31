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
// Plain C++, no RPCS3 dependency: the host test tools/ps5/tests/test-sessionlog-rows-ps5.sh writes thousands of rows through them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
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

		// idle_us and since_us as published (ps5::rsxmem::g_counters), now_us on the same clock (get_system_time).
		double row(std::uint64_t idle_us, std::uint64_t since_us, std::uint64_t now_us)
		{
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
				busy = std::clamp(1.0 - static_cast<double>(idle - last_idle_us) / wall, 0.0, 1.0);
			}

			last_idle_us = idle;
			last_wall_us = now_us;
			have = true;
			return busy;
		}
	};
}
