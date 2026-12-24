// RPCS3-PS5 (PS5SX3 TB14.4): appends to files that the caller never waits for: a queue of fixed size and a thread that writes it out.
//
// The session log (ps5_sessionlog.cpp) wrote its rows and lines with write(2) on the frontend's loop. Once the console holds the title's
// writes back each write can take a second (Call of Duty: Black Ops, TB14.2: "the file 21641 us avg (most 949484)", ~0.9 s a row from
// the minute the spill file of the system cache slowed down), and the loop's other work (the hang watch's clock, the TTY, the log's
// flush) waited with it. Here a write is a copy into the queue under a mutex, with no allocation (the hang watch writes while a hung thread
// may hold the allocator's lock); the thread writes the queue out in order, a close of a descriptor after the writes queued before it (so
// that its number is not reused under them). When the queue is full a write is dropped whole and counted: the writer is behind the
// storage, and the caller never waits for it. drain() waits (at most as long as it is told) until everything queued is written: the end
// of a session, before its files are read again.
//
// PS5SX3 TB18: TTY.log goes through a queue of its own too (ps5_tty_log.h). The writes of one file that follow each other in the queue now
// go out in one write(2): a write(2) costs a title about 3.3 ms whatever its size (ps5_install_writer.h), and once the console holds the
// title's writes back each one waits for its next release, ~0.96 s (ps5_pad_flow.h), so a queue of a hundred lines took a hundred
// seconds to write out. The thread's name is the user's (ops::thread_name).
//
// The thread is started at the first write or close (TTY.log's: on the game thread that printed, its writer's lock held too) with
// pthread_create, which returns an error where std::thread throws one: the title is built with -fno-exceptions, nothing could catch it, and
// a console with no thread or stack to give ended in std::terminate on that thread with its locks held (exit_title's drain(), from the
// fatal error on that same thread, then waited for them for ever). Now the record stays queued and the next write or close tries again
// (counts::start_failures).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <utility>

#include <cerrno>
#include <pthread.h>
#include <unistd.h>

namespace ps5::async_append
{
	struct ops
	{
		long (*write)(int fd, const void* data, std::size_t size) = nullptr; // null: write(2)
		int (*close)(int fd) = nullptr;                                      // null: close(2)
		void (*thread_started)(const char* name) = nullptr;
		const char* thread_name = "Session Log Writer";
	};

	class queue
	{
	public:
		// `capacity` bytes for the writes waiting (each takes 8 more); closes always have room.
		explicit queue(std::size_t capacity = 512 * 1024, ops o = {})
			: m_cap(capacity)
			, m_ops(o)
		{
			// Two buffers: the callers fill one while the thread writes the other out. A close's record has room past the capacity.
			m_fill.reset(new unsigned char[m_cap + c_close_room]);
			m_out.reset(new unsigned char[m_cap + c_close_room]);
		}

		queue(const queue&) = delete;
		queue& operator=(const queue&) = delete;

		~queue()
		{
			bool started = false;
			{
				std::lock_guard lock(m_mutex);
				m_stop = true;
				started = m_started;
			}

			m_wake.notify_all();

			if (started)
			{
				::pthread_join(m_thread, nullptr);
			}
		}

		// `size` bytes for `fd`, after what was queued before. False when they were dropped (the queue full, or fd < 0).
		bool write(int fd, const void* data, std::size_t size)
		{
			if (fd < 0)
			{
				return false;
			}

			if (!size)
			{
				return true;
			}

			{
				std::lock_guard lock(m_mutex);

				if (m_used + c_head + size > m_cap)
				{
					m_dropped_writes++;
					m_dropped_bytes += size;
					return false;
				}

				put_locked(fd, static_cast<std::uint32_t>(size), data);
				m_queued_bytes += size;
				start_locked();
			}

			m_wake.notify_one();
			return true;
		}

		// fd closed after the writes queued for it so far (never here: see above).
		void close(int fd)
		{
			if (fd < 0)
			{
				return;
			}

			{
				std::lock_guard lock(m_mutex);

				if (m_used + c_head > m_cap + c_close_room)
				{
					// Very many closes in a row with the writer stuck: the descriptor stays open (closing it here could let its number be
					// reused under the writes queued for it).
					m_dropped_closes++;
				}
				else
				{
					put_locked(fd, c_close_mark, nullptr);
					start_locked();
				}
			}

			m_wake.notify_one();
		}

		// Waits until everything queued before the call is written (or `max` passed): true when it was.
		bool drain(std::chrono::milliseconds max)
		{
			std::unique_lock lock(m_mutex);
			const std::uint64_t target = m_enqueued;
			return m_done_cv.wait_for(lock, max, [&] { return m_written >= target; });
		}

		struct counts
		{
			std::uint64_t queued_bytes = 0;   // handed to the queue
			std::uint64_t written_bytes = 0;  // written to the files
			std::uint64_t dropped_writes = 0; // dropped (the queue full)
			std::uint64_t dropped_bytes = 0;
			std::uint64_t dropped_closes = 0; // closes not made (the room for them full): those descriptors stay open
			std::uint64_t failed_writes = 0;  // write(2) calls refused by the file system (TB18: one may have held several writes of a file)
			std::uint64_t failed_bytes = 0;   // ... what they had left to write (not in the files)
			int last_error = 0;               // ... the errno of the last one
			std::uint64_t start_failures = 0; // the thread could not be started (the next write or close tried again)
			std::uint64_t longest_us = 0;     // the longest write(2) the thread waited for
			std::size_t waiting = 0;          // bytes in the queue now (not yet taken by the thread)
		};

		counts read() const
		{
			std::lock_guard lock(m_mutex);
			counts c;
			c.queued_bytes = m_queued_bytes;
			c.written_bytes = m_written_bytes.load();
			c.dropped_writes = m_dropped_writes;
			c.dropped_bytes = m_dropped_bytes;
			c.dropped_closes = m_dropped_closes;
			c.failed_writes = m_failed_writes.load();
			c.failed_bytes = m_failed_bytes.load();
			c.last_error = m_last_error.load();
			c.start_failures = m_start_failures;
			c.longest_us = m_longest_us.load();
			c.waiting = m_used;
			return c;
		}

	private:
		static constexpr std::uint32_t c_close_mark = 0xffffffffu;
		static constexpr std::size_t c_head = 8;
		static constexpr std::size_t c_close_room = 64 * c_head;

		void put_locked(int fd, std::uint32_t size, const void* data)
		{
			const std::int32_t f = fd;
			std::memcpy(m_fill.get() + m_used, &f, 4);
			std::memcpy(m_fill.get() + m_used + 4, &size, 4);
			m_used += c_head;

			if (size != c_close_mark)
			{
				std::memcpy(m_fill.get() + m_used, data, size);
				m_used += size;
			}

			m_enqueued++;
		}

		void start_locked()
		{
			if (!m_started)
			{
				// TB18: pthread_create, not std::thread (above): on an error the record stays queued and the next write or close tries again.
				if (::pthread_create(&m_thread, nullptr, &queue::entry, this) == 0)
				{
					m_started = true;
				}
				else
				{
					m_start_failures++;
				}
			}
		}

		static void* entry(void* self)
		{
			static_cast<queue*>(self)->run();
			return nullptr;
		}

		long do_write(int fd, const void* data, std::size_t size)
		{
			return m_ops.write ? m_ops.write(fd, data, size) : static_cast<long>(::write(fd, data, size));
		}

		void write_all(int fd, const unsigned char* data, std::size_t size)
		{
			while (size)
			{
				const auto t0 = std::chrono::steady_clock::now();
				const long n = do_write(fd, data, size);
				const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());

				for (std::uint64_t seen = m_longest_us.load(); us > seen && !m_longest_us.compare_exchange_weak(seen, us);)
				{
				}

				if (n < 0 && errno == EINTR)
				{
					continue;
				}

				if (n <= 0)
				{
					// (TB18: the rest of a joined write is lost with it: a file the file system refuses, full or gone, refuses the next too)
					m_last_error = n < 0 ? errno : 0;
					m_failed_bytes += size;
					m_failed_writes++;
					return;
				}

				m_written_bytes += static_cast<std::uint64_t>(n);
				data += n;
				size -= static_cast<std::size_t>(n);
			}
		}

		void run()
		{
			if (m_ops.thread_started)
			{
				m_ops.thread_started(m_ops.thread_name);
			}

			std::unique_lock lock(m_mutex);

			while (true)
			{
				m_wake.wait(lock, [&] { return m_stop || m_used; });

				if (!m_used)
				{
					return; // stopping with nothing left
				}

				std::swap(m_fill, m_out);
				const std::size_t n = std::exchange(m_used, 0);
				const std::uint64_t records = m_enqueued;
				lock.unlock();

				for (std::size_t at = 0; at < n;)
				{
					std::int32_t fd = 0;
					std::uint32_t size = 0;
					std::memcpy(&fd, m_out.get() + at, 4);
					std::memcpy(&size, m_out.get() + at + 4, 4);
					at += c_head;

					if (size == c_close_mark)
					{
						m_ops.close ? m_ops.close(fd) : ::close(fd);
						continue;
					}

					// TB18: the writes for the same file that come next join this one in place (their data moves down over the heads between
					// them) and go out with it in one write(2). A close, or another file's write, ends the run.
					unsigned char* const data = m_out.get() + at;
					std::size_t joined = size;
					at += size;

					while (at < n)
					{
						std::int32_t next_fd = 0;
						std::uint32_t next_size = 0;
						std::memcpy(&next_fd, m_out.get() + at, 4);
						std::memcpy(&next_size, m_out.get() + at + 4, 4);

						if (next_fd != fd || next_size == c_close_mark)
						{
							break;
						}

						std::memmove(data + joined, m_out.get() + at + c_head, next_size);
						joined += next_size;
						at += c_head + next_size;
					}

					write_all(fd, data, joined);
				}

				lock.lock();
				m_written = records;
				m_done_cv.notify_all();
			}
		}

		const std::size_t m_cap;
		const ops m_ops;
		mutable std::mutex m_mutex;
		std::condition_variable m_wake;
		std::condition_variable m_done_cv;
		std::unique_ptr<unsigned char[]> m_fill; // under m_mutex
		std::unique_ptr<unsigned char[]> m_out;  // the thread's while it writes
		std::size_t m_used = 0;
		std::uint64_t m_enqueued = 0; // records queued so far
		std::uint64_t m_written = 0;  // ... and written (or closed) so far
		bool m_started = false; // m_thread runs
		bool m_stop = false;
		std::uint64_t m_queued_bytes = 0;
		std::uint64_t m_dropped_writes = 0;
		std::uint64_t m_dropped_bytes = 0;
		std::uint64_t m_dropped_closes = 0;
		std::uint64_t m_start_failures = 0;
		std::atomic<std::uint64_t> m_written_bytes{0};
		std::atomic<std::uint64_t> m_failed_writes{0};
		std::atomic<std::uint64_t> m_failed_bytes{0};
		std::atomic<int> m_last_error{0};
		std::atomic<std::uint64_t> m_longest_us{0};
		pthread_t m_thread{}; // (once m_started)
	};
}
