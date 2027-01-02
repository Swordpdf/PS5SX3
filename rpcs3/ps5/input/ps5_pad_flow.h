// PS5SX3 TB12: the pad's way from the console to the game, kept free of file writes, and measured.
//
// TB7 to TB11.1 (testers: inFamous, Killzone 3, MotorStorm: Pacific Rift): every button stayed held about 2 s after it was let go, a
// half-second stick sweep went on moving for about 2 s, a light touch of a stick walked. Not a queue of pad states: the console's
// scePadReadState gives the latest state and cellPad hands the game the pad's current one. The pad thread itself stopped: the pad
// recorder (ps5_pad_service.cpp) wrote each line of logs/pad-record.txt and fflush()ed it on the pad thread, between the read of a
// state and the moment RPCS3's pad got it. Since TB7 RPCS3's folder is the title's own (/data/homebrew/PPSA99303/rpcs3, before it was
// /data/rpcs3), and a write the title makes there can take up to about 960 ms (a game's data install there runs at 0.44 MB/s, file
// times in steps of about 0.96 s; a title's writes are fast until it has written its share, ~1.3 GiB, and slow after: TB10's Mortal
// Kombat was fine for ten minutes, then presses stuck about a second, while games that fill their caches at boot had it from the start).
// The recorder writes when a button is let go and when a stick or trigger leaves one of its five
// positions: the release, and every step of a sweep, held the pad thread for up to a second while the game kept the state from before
// (pad-record.txt of the inFamous report: ten states that lasted 959 to 961 ms, others 1686, 1842, 1920, 2109 and 2231 ms, and
// stick changes of different axes ending together after a ~0.9 s gap). A light touch walked because the pad stayed at the touch's
// value through such a stall; the deadzone is RPCS3's own (40 of 255, anti-deadzone 13 %, as Input/dualsense_pad_handler.cpp).
//
// Now the recorder's lines go to a writer thread of their own (record_writer): the pad thread hands over a string and never waits for
// the file. A [PAD] line every 10 s counts the pad samples read, the states the game read (cellPadGetData), the longest gap between two
// reads, the age of the state the game got (from its scePadReadState) and the recorder's queue.
//
// Plain C++ (no RPCS3 header) for the host test tools/ps5/tests/test-pad-flow-ps5.sh.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace ps5::input
{
	// RPCS3's stick deadzone for a DualSense (Input/dualsense_pad_handler.cpp, init_config): the test checks that the two agree.
	constexpr unsigned stick_deadzone = 40;           // of 255
	constexpr double stick_anti_deadzone_share = 0.13; // 13 % of thumb_max

	// A stick axis (0 to 255, about 128 in the middle) as the handler's two key values (0 to 255 each way), as the DualSense handler does.
	inline unsigned stick_key_negative(std::uint8_t v)
	{
		return static_cast<unsigned>(std::clamp((127.5f - v) * 2.0f, 0.0f, 255.0f));
	}

	inline unsigned stick_key_positive(std::uint8_t v)
	{
		return static_cast<unsigned>(std::clamp((v - 127.5f) * 2.0f, 0.0f, 255.0f));
	}

	// The pad recorder's file, written on a thread of its own. post() takes a line and returns at once; the sink (open, write, flush) runs on
	// the writer thread, as slow as the file system makes it. Lines beyond max_pending_bytes are dropped (counted), never waited for.
	class record_writer
	{
	public:
		using sink_type = std::function<void(const std::string& chunk)>;

		explicit record_writer(sink_type sink, std::size_t max_pending_bytes = 256 * 1024)
			: m_sink(std::move(sink))
			, m_max_bytes(max_pending_bytes)
			, m_thread([this] { run(); })
		{
		}

		record_writer(const record_writer&) = delete;
		record_writer& operator=(const record_writer&) = delete;

		// Writes what is queued and ends the thread.
		~record_writer()
		{
			{
				std::lock_guard lock(m_mutex);
				m_stop = true;
			}

			m_cv.notify_one();
			m_thread.join();
		}

		// From the pad thread: never waits for the file.
		bool post(std::string line)
		{
			{
				std::lock_guard lock(m_mutex);

				if (m_pending.size() + line.size() > m_max_bytes)
				{
					m_dropped++;
					return false;
				}

				m_pending += line;
				m_pending_lines++;
				m_max_lines = std::max(m_max_lines, m_pending_lines);
			}

			m_cv.notify_one();
			return true;
		}

		// The most lines waiting at once since the last call (the [PAD] line's window), and the lines dropped so far.
		std::size_t take_max_pending_lines()
		{
			std::lock_guard lock(m_mutex);
			return std::exchange(m_max_lines, m_pending_lines);
		}

		std::uint64_t dropped() const
		{
			std::lock_guard lock(m_mutex);
			return m_dropped;
		}

		// For the test: waits until everything posted has gone to the sink.
		void drain()
		{
			std::unique_lock lock(m_mutex);
			m_idle_cv.wait(lock, [this] { return m_pending.empty() && !m_writing; });
		}

	private:
		void run()
		{
			std::unique_lock lock(m_mutex);

			while (true)
			{
				m_cv.wait(lock, [this] { return m_stop || !m_pending.empty(); });

				if (m_pending.empty())
				{
					break; // m_stop, nothing left
				}

				std::string chunk;
				chunk.swap(m_pending);
				m_pending_lines = 0;
				m_writing = true;
				lock.unlock();
				m_sink(chunk);
				lock.lock();
				m_writing = false;

				if (m_pending.empty())
				{
					m_idle_cv.notify_all();
				}
			}

			m_idle_cv.notify_all();
		}

		sink_type m_sink;
		const std::size_t m_max_bytes;
		mutable std::mutex m_mutex;
		std::condition_variable m_cv;
		std::condition_variable m_idle_cv;
		std::string m_pending;
		std::size_t m_pending_lines = 0;
		std::size_t m_max_lines = 0;
		std::uint64_t m_dropped = 0;
		bool m_writing = false;
		bool m_stop = false;
		std::thread m_thread; // last: starts once the members above exist
	};

	// PS5SX3 TB13.1: the pad script's file (pad-script.txt), looked at by a thread of its own. Up to TB13 the pad thread itself stat()ed it
	// every 2 s (apply_script, ps5_pad_service.cpp), and on the PS5 fs::get_stat() first writes out every game file's buffered writes
	// (fs::flush_buffered_writes, Utilities/File.cpp): it takes the registry's lock and each such file's write lock, so the pad thread
	// waited for a game write in progress, or made one itself. Once the title has written its share (~1.3 GiB, then ~0.96 s a call and
	// ~0.5 MiB/s) that is a pad frozen for about a second now and then, a while into a game (Mortal Kombat after 5 to 10 minutes: a press
	// held 1 to 2 s, the next ones lost). The [PAD] lines of TB12/TB12.1/TB13 (712 reports with a session table): read gaps of 300 ms or
	// more peak at 940-980 ms (44 windows there, about 10 in each 40 ms bin around), the age of the state the game got the same.
	// Now check() runs on the watcher's thread every `period`; the pad thread only copies a pointer (current()) under a lock that is held
	// for nothing longer than such a copy. check() returns the new contents when the file changed, nullptr when it did not.
	template <typename Contents>
	class file_watcher
	{
	public:
		using contents_ptr = std::shared_ptr<const Contents>;
		using check_type = std::function<contents_ptr()>;

		file_watcher(check_type check, std::chrono::milliseconds period)
			: m_check(std::move(check))
			, m_period(period)
			, m_thread([this] { run(); })
		{
		}

		file_watcher(const file_watcher&) = delete;
		file_watcher& operator=(const file_watcher&) = delete;

		~file_watcher()
		{
			{
				std::lock_guard lock(m_wake_mutex);
				m_stop = true;
			}

			m_cv.notify_one();
			m_thread.join();
		}

		// From the pad thread: never waits for the file. `generation` counts the loads (0: none yet).
		contents_ptr current(std::uint64_t* generation = nullptr) const
		{
			std::lock_guard lock(m_mutex);

			if (generation)
			{
				*generation = m_generation;
			}

			return m_contents;
		}

		// For the test: how many checks have run.
		std::uint64_t checks() const
		{
			return m_checks.load();
		}

	private:
		void run()
		{
			std::unique_lock wake(m_wake_mutex);

			while (!m_stop)
			{
				wake.unlock();
				contents_ptr next = m_check(); // the slow part, on this thread only
				m_checks++;

				if (next)
				{
					std::lock_guard lock(m_mutex);
					m_contents = std::move(next);
					m_generation++;
				}

				wake.lock();
				m_cv.wait_for(wake, m_period, [this] { return m_stop; });
			}
		}

		check_type m_check;
		const std::chrono::milliseconds m_period;
		mutable std::mutex m_mutex; // m_contents, m_generation
		contents_ptr m_contents;
		std::uint64_t m_generation = 0;
		std::atomic<std::uint64_t> m_checks{0};
		std::mutex m_wake_mutex; // m_stop
		std::condition_variable m_cv;
		bool m_stop = false;
		std::thread m_thread; // last: starts once the members above exist
	};

	// Ten seconds of the pad's flow (slot 0 / port 0): what the [PAD] line says.
	struct flow_window
	{
		std::uint64_t reads = 0;          // samples read from the console (scePadReadState)
		// After 1.0 (AI-assisted): of these, the ones the console's own menu had (the game goes on behind it and gets an untouched pad). God of
		// War: Ascension and Blur fall from 30 to 3-15 fps for minutes in 1.0's reports, all with an untouched controller and a slowed GPU: most
		// likely that menu lies over the game then. This count says it, so that such time is not taken for slow play.
		std::uint64_t menu_reads = 0;
		std::uint64_t delivered = 0;      // states the game read (cellPadGetData and its kin)
		std::uint64_t last_read_ms = 0;
		std::uint64_t read_gap_max_ms = 0; // the longest time between two reads: a stalled pad thread shows here
		std::uint64_t age_sum_ms = 0;      // at each delivery: now - the read time of the state the pad holds
		std::uint64_t age_max_ms = 0;
		std::uint64_t aged = 0;            // deliveries with a known age

		void add_read(std::uint64_t now_ms, bool system_menu = false)
		{
			if (last_read_ms && now_ms >= last_read_ms)
			{
				read_gap_max_ms = std::max(read_gap_max_ms, now_ms - last_read_ms);
			}

			last_read_ms = now_ms;
			reads++;
			menu_reads += system_menu ? 1 : 0;
		}

		// `read_ms` 0: no state read yet.
		void add_delivery(std::uint64_t now_ms, std::uint64_t read_ms)
		{
			delivered++;

			if (read_ms && now_ms >= read_ms)
			{
				const std::uint64_t age = now_ms - read_ms;
				age_sum_ms += age;
				age_max_ms = std::max(age_max_ms, age);
				aged++;
			}
		}

		double age_avg_ms() const
		{
			return aged ? static_cast<double>(age_sum_ms) / static_cast<double>(aged) : 0.0;
		}

		// A new window that keeps the time of the last read (the next gap is measured across the boundary).
		flow_window next() const
		{
			flow_window w;
			w.last_read_ms = last_read_ms;
			return w;
		}
	};
}
