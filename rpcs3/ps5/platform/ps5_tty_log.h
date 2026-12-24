// RPCS3-PS5 (PS5SX3 TB18): TTY.log written by a thread of its own: a game thread's sys_tty_write never waits for the console's storage.
//
// sys_tty_write (Emu/Cell/lv2/sys_tty.cpp) wrote TTY.log with fs::file::write on the thread of the game that printed. TTY.log is an append
// file, whose writes the PS5SX3 Helper leaves to the title (Utilities/File.cpp), so once the console held the title's writes back (~1.3 GiB
// at full speed, then ~2 MiB a second: ps5_fswrites.h) each line waited for the console's next release of them, ~0.96 s (ps5_pad_flow.h).
// Games that print from a game thread fell to a few frames a second: Homefront (2-3 fps), 50 Cent: Blood on the Sand, Brothers in Arms,
// Hail to the Chimp, Dollar Dash, Borderlands; 50 reports in all, every stall ending on that 0.96 s grid.
//
// Now a line is a copy into a queue of 512 KiB (ps5_async_append.h: no allocation; the lines that follow each other go out in one
// write(2)), written out in order by the "TTY Writer" thread. When the queue is full the line is dropped and counted, never waited for,
// and the next line that fits comes after a note in TTY.log of how many were dropped ("[PS5SX3: 12 TTY line(s) dropped here ...]"). A
// line is one sys_tty_write call: RPCS3.log has each of them as a sys_tty_write line (its own writer is a thread with a 32 MiB buffer,
// written out up to 1 MiB at a time on the console: util/logs.cpp; a thread that logs waits for it only when that buffer is full).
//
// drain() waits (at most as long as it is told) until what was queued is in the file: at the emulator's stop (Emu/System.cpp, before the
// run's TTY is read back into RPCS3.log and the frontend reads a test program's last lines) and at the title's exit (ps5_platform.cpp,
// exit_title: a normal exit, a fatal error or signal, the stop watchdog), before the session report is made from the files. A title that
// ends without exit_title (closed from the PS button, killed) loses what was still queued, as the session log does. On a thread that a
// fatal error stopped inside write(), drain() returns at once: the locks that thread holds are never let go.
//
// writer is plain C++, for the host test tools/ps5/tests/test-async-append-ps5.sh.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/filesystem/ps5_fswrites.h"
#include "ps5/platform/ps5_async_append.h"
#include "ps5/threading/ps5_thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

#include <unistd.h>

namespace ps5::tty_log
{
	// The bytes the lines waiting may take (twice that in memory: the thread writes one buffer out while the callers fill the other).
	constexpr std::size_t c_capacity = 512 * 1024;

	// The title's writer thread: write(2), counted with the title's other writes (ps5_fswrites.h) as fs::file counted TTY.log's, and a thread
	// in the program's list.
	inline ps5::async_append::ops title_ops()
	{
		ps5::async_append::ops o;
		o.write = [](int fd, const void* data, std::size_t size) -> long
		{
			const long n = static_cast<long>(::write(fd, data, size));

			if (n > 0)
			{
				ps5::fswrites::count(static_cast<std::uint64_t>(n));
			}

			return n;
		};
		o.thread_started = [](const char* name) { ps5::thread::note_started(name); };
		o.thread_name = "TTY Writer";
		return o;
	}

	class writer
	{
	public:
		explicit writer(std::size_t capacity = c_capacity, ps5::async_append::ops o = title_ops())
			: m_queue(capacity, o)
		{
		}

		writer(const writer&) = delete;
		writer& operator=(const writer&) = delete;

		// `size` bytes for `fd` (TTY.log's descriptor), after the lines before. Never waits for the storage: false when the line was
		// dropped (the queue full), and counted for the note that goes before the next line kept.
		bool write(int fd, const void* data, std::size_t size)
		{
			if (!size)
			{
				return true;
			}

			std::lock_guard lock(m_mutex); // (the note and the line after it go in together; held for copies only)
			const holding in_write(m_holder);
			m_fd = fd;

			if ((m_unnoted_lines && !note_locked(fd)) || !m_queue.write(fd, data, size))
			{
				m_unnoted_lines++;
				m_unnoted_bytes += size;
				m_dropped_lines++;
				m_dropped_bytes += size;
				return false;
			}

			m_line_open = static_cast<const unsigned char*>(data)[size - 1] != '\n';
			return true;
		}

		// Waits until the lines queued before the call are written (or `max` passed): true when they were. Lines dropped since the last note
		// get theirs first (the file ends with it when nothing came after them): when the queue has no room for it, once the lines before
		// it are written out.
		bool drain(std::chrono::milliseconds max)
		{
			if (m_holder.load(std::memory_order_relaxed) == std::this_thread::get_id())
			{
				return false; // a fatal error stopped this thread in write(): the locks it holds there are never let go (m_holder)
			}

			const auto until = std::chrono::steady_clock::now() + max;
			const auto left = [&]
			{
				return std::max(std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()), std::chrono::milliseconds(0));
			};

			if (!note_pending() && !m_queue.drain(left()))
			{
				return false;
			}

			note_pending();
			return m_queue.drain(left());
		}

		struct counts
		{
			std::uint64_t dropped_lines = 0; // lines dropped so far (the queue full)
			std::uint64_t dropped_bytes = 0;
			std::uint64_t notes = 0;         // notes of them in the file
			ps5::async_append::queue::counts queue;
		};

		counts read() const
		{
			counts c;
			{
				std::lock_guard lock(m_mutex);
				c.dropped_lines = m_dropped_lines;
				c.dropped_bytes = m_dropped_bytes;
				c.notes = m_notes;
			}

			c.queue = m_queue.read();
			return c;
		}

	private:
		// The note of the lines dropped since the last one, if there are any: false while it is still to be made (no room for it, or another
		// thread holds the lock: one that a fatal error stopped in it, say; drain() never waits for the lock).
		bool note_pending()
		{
			std::unique_lock lock(m_mutex, std::try_to_lock);
			return lock.owns_lock() && (!m_unnoted_lines || m_fd < 0 || note_locked(m_fd));
		}

		bool note_locked(int fd)
		{
			char note[192];
			const int n = std::snprintf(note, sizeof(note), "%s[PS5SX3: %llu TTY line(s) dropped here (%llu bytes): the writer was behind the console's storage]\n",
				m_line_open ? "\n" : "", static_cast<unsigned long long>(m_unnoted_lines), static_cast<unsigned long long>(m_unnoted_bytes));

			if (n <= 0 || !m_queue.write(fd, note, std::min(static_cast<std::size_t>(n), sizeof(note) - 1)))
			{
				return false;
			}

			m_unnoted_lines = 0;
			m_unnoted_bytes = 0;
			m_line_open = false;
			m_notes++;
			return true;
		}

		// The thread in write() with m_mutex held, while it is there. A fatal error that stops it there (std::terminate, which does not
		// unwind; a signal) comes to exit_title on that same thread with this lock and the queue's still held: its drain() returns at once
		// instead of waiting for them for ever. (Not a thread_local: the console allocates those at a thread's first use, ps5_emutls.cpp,
		// and drain() allocates nothing: the exit may be a fatal error about memory.)
		struct holding
		{
			std::atomic<std::thread::id>& holder;

			explicit holding(std::atomic<std::thread::id>& h)
				: holder(h)
			{
				holder.store(std::this_thread::get_id(), std::memory_order_relaxed);
			}

			~holding()
			{
				holder.store(std::thread::id(), std::memory_order_relaxed);
			}

			holding(const holding&) = delete;
			holding& operator=(const holding&) = delete;
		};

		mutable std::mutex m_mutex;
		std::atomic<std::thread::id> m_holder{};
		std::uint64_t m_unnoted_lines = 0; // dropped since the last note
		std::uint64_t m_unnoted_bytes = 0;
		std::uint64_t m_dropped_lines = 0;
		std::uint64_t m_dropped_bytes = 0;
		std::uint64_t m_notes = 0;
		bool m_line_open = false; // the last line kept did not end with a line break (a note then starts on a line of its own)
		int m_fd = -1;            // the last line's file
		ps5::async_append::queue m_queue;
	};

	namespace detail
	{
		inline std::atomic<writer*> g_writer{nullptr}; // set when the first line made it
	}

	// TTY.log's writer, made at the first line and never destroyed (exit_title drains it while the program ends).
	inline writer& global()
	{
		static writer* const s_writer = []
		{
			writer* const w = new writer();
			detail::g_writer.store(w);
			return w;
		}();

		return *s_writer;
	}

	// A sys_tty_write's bytes for TTY.log (its descriptor `fd`): false when dropped.
	inline bool write(int fd, const void* data, std::size_t size)
	{
		return global().write(fd, data, size);
	}

	// True at once when no line was ever written (nothing is made here: the exit may be a fatal error about memory).
	inline bool drain(std::chrono::milliseconds max)
	{
		writer* const w = detail::g_writer.load();
		return !w || w->drain(max);
	}

	inline writer::counts read()
	{
		writer* const w = detail::g_writer.load();
		return w ? w->read() : writer::counts{};
	}
}
