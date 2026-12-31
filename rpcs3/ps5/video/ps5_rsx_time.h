// PS5SX3 (AI-assisted, 2026-12-31): where the RSX (graphics) thread's time goes, for the session log's rows, minutes and summary
// (ps5/platform/ps5_sessionlog.cpp; the sums are made in ps5_sessionlog_rows.h).
//
// Why: a report of 1.0 says how long the RSX thread had something to do (rsx_busy), not what. It waits for the graphics chip with a spin
// at a readback, an occlusion query and most fences, which is CPU time like its own work: in 42% of the play below 27 fps nobody could say
// which of the two it was.
//
// Each place where the thread waits, or does rare long work, times itself with a scope. What no scope took is idle time
// (ps5_rsx_memory.h, rsx_idle_us) or the thread's own work ("drawing"; a lock it waits for is in it, and cpu_rsx is lower then). A scope
// inside another one takes its time out of the outer one's, so that nothing is counted twice.
//
// Handing over the command buffers (VKCommandStream.cpp) is the thread's own work as well: the driver copies them. It can block there: for a
// moment while the chip is busy (0.2-0.3 ms at 4K, ps5_rsx_fast.h), and most likely for tens of ms on a lock in the sudden drops of God of War:
// Ascension and Blur (1.0), where the thread slept without an older picture to wait for. So when it sleeps (cpu_rsx well under rsx_busy), gpu and
// display mean the chip and the screen, and drawing means the driver or a lock. The parts:
//   limit     the frame limiter's sleep, frame generation's hold with it (RSXThread.cpp, handle_emu_flip). Not PS3 Native's: a flip that
//             waits for its vblank there leaves the thread free, so that wait is idle time (1% of the play with 1.0)
//   gpu       the graphics chip: fences, readbacks, occlusion queries that are not ready, FSR4's wait for the queue, and a free picture to draw
//             into while the chip still draws (picture_wait below; vkutils/sync.cpp, VKQueryPool.cpp, VKPresent.cpp)
//   display   a free picture that only the screen keeps (picture_wait), and presenting (VKPresent.cpp, vkutils/swapchain.cpp)
//   shaders   new shaders translated, which is always done on this thread, and pipelines compiled on it (VKProgramBuffer.h,
//             VKProgramPipeline.cpp)
//   textures  vk::upload_image (VKTexture.cpp)
//   vertices  a draw's vertices and indices, upload_vertex_data (VKVertexBuffers.cpp): one draw in 61 is timed and counts for all 61
//   offload   with Multithreaded RSX: the offload thread has not caught up (RSXOffload.cpp, vk::fence::wait_flush)
//   delay     "Driver Wake-Up Delay": the sleep that a game's settings ask for whenever the thread goes on after a wait (RSXThread.cpp,
//             fifo_wake_delay)
//
// Idle time is a wait for the game, for whatever reason: its PPU and SPU threads are not ready, or it waits for a vblank itself.
// Two more numbers stand beside the parts:
//   others    the wait for the graphics chip on any other thread: one of the game's that reads what the chip has drawn (the RSX thread is
//             idle meanwhile, so it looks like a wait for the game and is one for the chip), and with Multithreaded RSX the offload thread,
//             which hands over the command buffers
//   framegen  the waits for a free picture with one of frame generation's before it (picture_wait). They are in gpu and display too. Its
//             pictures take refreshes of the screen: a game that is slow only because of them has its lost time here
//
// Cost: two reads of the TSC (10 ns each on the console) and a few relaxed loads and stores for a scope, a handful of them a frame, and a
// counter for each draw. The most draws known (inFamous, 18,000 a frame) make that about 20 us a frame, less than 0.1%.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/tsc.hpp"
#include "ps5/video/ps5_rsx_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <utility>

#include <pthread.h>

namespace ps5::rsxtime
{
	enum class part : std::uint32_t
	{
		none, // the thread's own work, or idle
		limit,
		gpu,
		display,
		shaders,
		textures,
		vertices,
		offload,
		delay,
		count
	};

	inline constexpr std::uint32_t k_parts = static_cast<std::uint32_t>(part::count);
	inline constexpr std::uint32_t k_vertex_every = 61; // a prime: no pattern of the game's draws falls in step with it

	inline constexpr std::uint32_t k_part_bits = 4; // of counters::open; the TSC keeps the other 60, enough for years
	inline constexpr std::uint64_t k_part_mask = (1u << k_part_bits) - 1;

	static_assert(k_parts <= k_part_mask + 1);

	// Running totals in TSC ticks. All but `others` have one writer, the RSX thread.
	struct counters
	{
		std::atomic<std::uintptr_t> thread{0};                   // the RSX thread
		std::array<std::atomic<std::uint64_t>, k_parts> ticks{}; // the scopes that ended
		std::atomic<std::uint64_t> in_idle{0};                   // of them: inside a stretch that rsx_idle_us counts as idle too
		std::atomic<std::uint64_t> open{0};                      // the scope that runs: its start, and its part in the lowest bits (0: none)
		std::atomic<std::uint64_t> framegen{0};                  // the waits for a picture that ended, with frame generation's before them
		std::atomic<std::uint64_t> generated{0};                 // (not ticks) the pictures frame generation presented
		alignas(64) std::atomic<std::uint64_t> others{0};        // (written by any thread: a cache line of its own)
	};

	inline counters g_counters;

	inline std::uintptr_t this_thread()
	{
		return std::bit_cast<std::uintptr_t>(pthread_self());
	}

	// The RSX thread, when it starts.
	inline void thread_started()
	{
		g_counters.open.store(0, std::memory_order_relaxed);
		g_counters.thread.store(this_thread(), std::memory_order_relaxed);
	}

	inline bool idle_open()
	{
		return ps5::rsxmem::g_counters.rsx_idle_since_us.load(std::memory_order_relaxed) != 0;
	}

	// For the counters that only the RSX thread writes.
	inline void add(std::atomic<std::uint64_t>& to, std::uint64_t n)
	{
		to.store(to.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
	}

	inline part part_of(std::uint64_t open)
	{
		return static_cast<part>(open & k_part_mask);
	}

	// The RSX thread: from `now` on its time is `p`'s. What it was before, for the end of the scope.
	inline part change(part p, std::uint64_t now)
	{
		counters& c = g_counters;
		const std::uint64_t open = c.open.load(std::memory_order_relaxed);
		const part before = part_of(open);

		if (const std::uint64_t start = open >> k_part_bits; before != part::none && now > start)
		{
			add(c.ticks[static_cast<std::uint32_t>(before)], now - start);

			if (idle_open())
			{
				add(c.in_idle, now - start);
			}
		}

		c.open.store(p == part::none ? 0 : now << k_part_bits | static_cast<std::uint64_t>(p), std::memory_order_relaxed);
		return before;
	}

	// The time until the end of the block is `p`'s, on the RSX thread. Nothing on any other thread, or when `on` is false.
	class scope
	{
	public:
		explicit scope(part p, bool on = true)
			: m_on(on && g_counters.thread.load(std::memory_order_relaxed) == this_thread())
			, m_before(m_on ? change(p, utils::get_tsc()) : part::none)
		{
		}

		~scope()
		{
			stop();
		}

		// Before the end of the block.
		void stop()
		{
			if (std::exchange(m_on, false))
			{
				change(m_before, utils::get_tsc());
			}
		}

		// Its time is `p`'s after all, from its start on. (A row that was written meanwhile shows the first part; the next one makes no negative
		// time of it.)
		void was(part p)
		{
			if (m_on)
			{
				std::atomic<std::uint64_t>& open = g_counters.open;
				open.store((open.load(std::memory_order_relaxed) & ~k_part_mask) | static_cast<std::uint64_t>(p), std::memory_order_relaxed);
			}
		}

		scope(const scope&) = delete;
		scope& operator=(const scope&) = delete;

		bool on() const
		{
			return m_on;
		}

	private:
		bool m_on;
		const part m_before;
	};

	// A wait for the graphics chip on any thread: `gpu` on the RSX thread, `others` elsewhere. With part::none it is the RSX thread's own work.
	class gpu_wait
	{
	public:
		explicit gpu_wait(part p = part::gpu)
			: m_rsx(p)
			, m_start(m_rsx.on() ? 0 : utils::get_tsc())
		{
		}

		~gpu_wait()
		{
			if (m_start)
			{
				g_counters.others.fetch_add(utils::get_tsc() - m_start, std::memory_order_relaxed);
			}
		}

		gpu_wait(const gpu_wait&) = delete;
		gpu_wait& operator=(const gpu_wait&) = delete;

	private:
		const scope m_rsx;
		const std::uint64_t m_start;
	};

	// A draw's vertices and indices. The caller is the RSX thread: not checked.
	class vertex_scope
	{
	public:
		vertex_scope()
			: m_on(--s_left == 0)
			, m_before(m_on ? change(part::vertices, utils::get_tsc()) : part::none)
		{
			if (m_on)
			{
				s_left = k_vertex_every;
			}
		}

		~vertex_scope()
		{
			if (m_on)
			{
				change(m_before, utils::get_tsc());
			}
		}

		vertex_scope(const vertex_scope&) = delete;
		vertex_scope& operator=(const vertex_scope&) = delete;

	private:
		static inline std::uint32_t s_left = k_vertex_every;
		const bool m_on;
		const part m_before;
	};

	// The pictures presented last. `command_buffer` is vk::command_buffer_chunk: ps5_finished() says whether the chip has finished it, and a new
	// reset_id that it was used again since (it was finished then). Never poke(): it deletes what waited for the buffer, in a flip with generated
	// pictures the picture that is about to be shown. The RSX thread only.
	template <typename command_buffer>
	class picture_queue
	{
	public:
		// The picture `cb` draws was presented. `generated`: one of frame generation's, which come before the game's own in a flip.
		void presented(command_buffer* cb, bool generated = false)
		{
			m_last[m_count++ % k_kept] = {cb, cb->reset_id, generated};

			if (generated)
			{
				add(g_counters.generated, 1);
			}
		}

		// A new swapchain.
		void clear()
		{
			m_count = 0;
		}

		// Has the chip finished the picture presented `back` pictures ago (1: the newest)? True when there is none.
		bool finished(std::uint32_t back) const
		{
			if (!back || back > known())
			{
				return true;
			}

			const picture& it = m_last[(m_count - back) % k_kept];
			return it.cb->reset_id != it.id || it.cb->ps5_finished();
		}

		// Is one of the last `n` pictures frame generation's?
		bool generated(std::uint32_t n) const
		{
			for (std::uint32_t back = std::min(n, known()); back; back--)
			{
				if (m_last[(m_count - back) % k_kept].generated)
				{
					return true;
				}
			}

			return false;
		}

	private:
		struct picture
		{
			command_buffer* cb = nullptr;
			std::uint64_t id = 0; // the command buffer's reset_id then
			bool generated = false;
		};

		static constexpr std::uint32_t k_kept = 8;

		std::uint32_t known() const
		{
			return std::min(m_count, k_kept);
		}

		std::array<picture, k_kept> m_last{};
		std::uint32_t m_count = 0;
	};

	// The wait for a free picture. One of the swapchain's `pictures` is on the screen, and one comes free when the screen goes on to the oldest of
	// the (pictures - 1) presented last.
	//   1. The chip has not finished that one when the wait begins: a wait for the chip.
	//   2. It has, and the screen goes on at its next refresh. That costs the game nothing as long as the chip draws the newest one meanwhile: when
	//      it still does at the end of the wait, the chip is what limits the game. Otherwise the chip had nothing to do: a wait for the screen.
	// Without frame generation only 2. decides: with two frames in flight, flip() has waited for that picture before it comes here. In the later
	// waits of a flip (frame generation presents its pictures before the game's) only 1. does: the chip was given the newest one a moment ago.
	template <typename command_buffer>
	class picture_wait
	{
	public:
		// `generated`: for a picture of frame generation's.
		picture_wait(const picture_queue<command_buffer>& queue, std::uint32_t pictures, bool generated = false)
			: m_queue(queue)
			, m_framegen(generated || queue.generated(pictures))
			, m_for_screen(queue.finished(pictures - 1))
			, m_start(utils::get_tsc())
			, m_scope(m_for_screen ? part::display : part::gpu)
		{
		}

		~picture_wait()
		{
			stop();
		}

		// Before the end of the block.
		void stop()
		{
			if (!m_scope.on())
			{
				return;
			}

			if (m_for_screen && !m_queue.generated(1) && !m_queue.finished(1))
			{
				m_scope.was(part::gpu);
			}

			m_scope.stop();

			if (m_framegen)
			{
				add(g_counters.framegen, utils::get_tsc() - m_start);
			}
		}

		picture_wait(const picture_wait&) = delete;
		picture_wait& operator=(const picture_wait&) = delete;

	private:
		const picture_queue<command_buffer>& m_queue;
		const bool m_framegen;
		const bool m_for_screen;
		const std::uint64_t m_start;
		scope m_scope;
	};

	struct snapshot
	{
		std::uint64_t at = 0; // the TSC
		std::array<std::uint64_t, k_parts> ticks{};
		std::uint64_t in_idle = 0;
		std::uint64_t others = 0;
		std::uint64_t framegen = 0;
		std::uint64_t generated = 0;
	};

	// The totals at `now`, for the session log's row once a second. The scope that runs is in them, so that a long wait shows in the second it
	// passes in (and a wait that never ends in every second from then on).
	inline snapshot read(std::uint64_t now)
	{
		const counters& c = g_counters;
		const std::uint64_t open = c.open.load(std::memory_order_relaxed);
		snapshot s;
		s.at = now;

		for (std::uint32_t i = 0; i < k_parts; i++)
		{
			s.ticks[i] = c.ticks[i].load(std::memory_order_relaxed);
		}

		s.in_idle = c.in_idle.load(std::memory_order_relaxed);
		s.others = c.others.load(std::memory_order_relaxed);
		s.framegen = c.framegen.load(std::memory_order_relaxed);
		s.generated = c.generated.load(std::memory_order_relaxed);
		s.ticks[static_cast<std::uint32_t>(part::vertices)] *= k_vertex_every;

		// Not when it ended during the reads (the next row has it), nor a draw's vertices (one that is timed stands for 61).
		if (const part p = part_of(open); p != part::none && p != part::vertices && now > open >> k_part_bits &&
			c.open.load(std::memory_order_relaxed) == open)
		{
			const std::uint64_t so_far = now - (open >> k_part_bits);
			s.ticks[static_cast<std::uint32_t>(p)] += so_far;
			s.in_idle += idle_open() ? so_far : 0;
		}

		return s;
	}
}
