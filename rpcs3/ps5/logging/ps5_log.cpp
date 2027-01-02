// RPCS3-PS5: the platform layer's own log (see ps5_log.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_log.h"
#include "ps5/filesystem/ps5_fswrites.h"
#include "ps5/platform/ps5_sce.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace
{
	// Constant-initialised state: usable from the first static constructor on.
	std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
	int g_fd = -1;
	unsigned long long g_tsc_base = 0;
	unsigned long long g_tsc_hz = 0;

	// Lines logged before the file is open, replayed into it when it opens.
	constexpr unsigned c_early_size = 64 * 1024;
	char g_early[c_early_size];
	unsigned g_early_used = 0;
	bool g_early_truncated = false;

	// Lines waiting for the file (see flush() in ps5_log.h).
	constexpr unsigned c_pending_size = 256 * 1024; // TB7: 64 KiB before; two of them (g_pending, g_writing)
	char g_pending[c_pending_size];
	unsigned g_pending_used = 0;
	std::atomic<unsigned long long> g_last_flush_ms{0}; // written under the lock; the writer thread reads it without

	// m78: since when (TSC) and by whom the lock is held, for the hang watch (ps5::log::lock_held_ms).
	std::atomic<unsigned long long> g_lock_since{0};
	std::atomic<std::uintptr_t> g_lock_owner{0};

	// TB7: the file is written OUTSIDE the lock above. A write can take seconds when the file system is slow, and every thread that
	// logs used to wait for it (TB6, Rio: the log locked for 5.5 s with the RSX thread inside a write of its error line, and four
	// shader workers spinning on the heap's lock behind a thread that logged while it held that lock). Now the lock only guards the
	// copy of a line into g_pending; the file is written by one thread at a time (g_io), from a copy of the lines (g_writing).
	std::atomic_flag g_io = ATOMIC_FLAG_INIT;
	std::atomic<unsigned long long> g_io_since{0};
	std::atomic<std::uintptr_t> g_io_owner{0};
	std::atomic<bool> g_flush_wanted{false};
	std::atomic<bool> g_has_pending{false};
	char g_writing[c_pending_size];
	unsigned g_dropped = 0; // lines that found g_pending full while the writer had not finished (klog has them); under the lock

	// The thread that writes (started with the file): the threads that log only copy lines and say when they are due, so not even the
	// thread that logged an error waits for the file system (in TB6's Rio hang that thread was the RSX thread). Without it (it did not
	// start) the thread that logs writes, as before.
	std::atomic<bool> g_writer_running{false};

	// The file is open and its writer runs: the lines that come in numbers no longer go to klog (see put_everywhere).
	std::atomic<bool> g_file_takes_lines{false};

	template <typename T>
	std::uintptr_t thread_bits(T thread)
	{
		if constexpr (std::is_pointer_v<T>)
			return reinterpret_cast<std::uintptr_t>(thread);
		else
			return static_cast<std::uintptr_t>(thread);
	}

	struct guard
	{
		guard()
		{
			while (g_lock.test_and_set(std::memory_order_acquire))
			{
				sched_yield();
			}

			g_lock_owner.store(thread_bits(pthread_self()), std::memory_order_relaxed);
			g_lock_since.store(sceKernelReadTsc() | 1, std::memory_order_release);
		}

		~guard()
		{
			g_lock_since.store(0, std::memory_order_release);
			g_lock.clear(std::memory_order_release);
		}
	};

	void write_all(int fd, const char* data, size_t size)
	{
		while (size)
		{
			const ssize_t done = ::write(fd, data, size);

			if (done <= 0)
			{
				return;
			}

			ps5::fswrites::count(static_cast<std::uint64_t>(done));
			data += done;
			size -= static_cast<size_t>(done);
		}
	}

	enum class put
	{
		kept, // in the buffer (or the early lines)
		due,  // in the buffer, and the lines kept should go to the file now (a stage line or an error, half the buffer, a second)
		full, // NOT kept: the buffer has no room (see put_line)
	};

	// Called with the lock held; writes nothing (klog is the caller's, before the lock).
	put emit(const char* line, size_t len, bool urgent)
	{
		if (g_fd >= 0)
		{
			if (g_pending_used + len > c_pending_size)
			{
				g_flush_wanted.store(true);
				return put::full;
			}

			std::memcpy(g_pending + g_pending_used, line, len);
			g_pending_used += static_cast<unsigned>(len);
			g_has_pending.store(true, std::memory_order_relaxed);

			if (urgent || ps5::log::uptime_ms() - g_last_flush_ms >= 1000 || g_pending_used >= c_pending_size / 2)
			{
				g_flush_wanted.store(true);
				return put::due;
			}
		}
		else if (g_early_used + len <= c_early_size)
		{
			std::memcpy(g_early + g_early_used, line, len);
			g_early_used += static_cast<unsigned>(len);
		}
		else
		{
			g_early_truncated = true;
		}

		return put::kept;
	}

	void take_io()
	{
		while (g_io.test_and_set(std::memory_order_acquire))
		{
			sched_yield();
		}

		g_io_owner.store(thread_bits(pthread_self()), std::memory_order_relaxed);
		g_io_since.store(sceKernelReadTsc() | 1, std::memory_order_release);
	}

	bool try_take_io()
	{
		if (g_io.test_and_set(std::memory_order_acquire))
		{
			return false;
		}

		g_io_owner.store(thread_bits(pthread_self()), std::memory_order_relaxed);
		g_io_since.store(sceKernelReadTsc() | 1, std::memory_order_release);
		return true;
	}

	void give_io()
	{
		g_io_since.store(0, std::memory_order_release);
		g_io.clear(std::memory_order_release);
	}

	// A note of the log itself, straight into the file (the writer's: g_io held) and to klog.
	void io_note(int fd, const char* fmt, ...)
	{
		char note[300];
		va_list args;
		va_start(args, fmt);
		const int n = std::vsnprintf(note, sizeof(note), fmt, args);
		va_end(args);

		if (n > 0 && static_cast<size_t>(n) < sizeof(note))
		{
			sceKernelDebugOutText(0, note);
			write_all(fd, note, static_cast<size_t>(n));
		}
	}

	// Takes the lines kept and writes them to the file, never under the lock. One thread writes at a time (g_io): wait = false gives up
	// at once when another thread is writing, which then takes these lines as well (the loop: after letting g_io go, it looks again).
	// A thread that logs on and on does not stay the writer for ever: at most four rounds, then the next line's thread goes on.
	void write_out(bool wait)
	{
		for (;;)
		{
			if (wait)
			{
				take_io();
			}
			else if (!try_take_io())
			{
				return;
			}

			for (int round = 0; round < 4; round++)
			{
				unsigned n = 0;
				unsigned dropped = 0;
				int fd = -1;
				{
					guard lock;
					g_flush_wanted.store(false);
					fd = g_fd;
					n = g_pending_used;
					std::memcpy(g_writing, g_pending, n); // 64 KiB at most: a copy under the lock, the write after it
					g_pending_used = 0;
					g_has_pending.store(false, std::memory_order_relaxed);
					dropped = g_dropped;
					g_dropped = 0;
					g_last_flush_ms = ps5::log::uptime_ms();
				}

				if (fd < 0 || (!n && !dropped))
				{
					break;
				}

				const unsigned long long t0 = sceKernelReadTsc();
				write_all(fd, g_writing, n);

				if (dropped)
				{
					io_note(fd, "[RPCS3-PS5][LOG][WARNING] %u line(s) are not in this file: the file system had not finished the write before them "
						"(klog has every line)\n", dropped);
				}

				if (const unsigned long long ms = g_tsc_hz ? (sceKernelReadTsc() - t0) * 1000 / g_tsc_hz : 0; ms >= 1000)
				{
					io_note(fd, "[RPCS3-PS5][LOG][WARNING] a write of %u bytes to this file took %llu ms: the file system was slow (no thread that logs "
						"waited for it)\n", n, ms);
				}
			}

			give_io();

			if (!g_flush_wanted.load())
			{
				return;
			}

			// Lines came while g_io was being let go (or the rounds ran out): take them, unless another thread is writing by now.
			wait = false;
		}
	}

	// Wakes the writer thread before its nap ends (a stage line or an error, or a full buffer). Not from a signal handler (try_raw).
	pthread_mutex_t g_wake_mutex = PTHREAD_MUTEX_INITIALIZER;
	pthread_cond_t g_wake_cond = PTHREAD_COND_INITIALIZER;
	bool g_wake = false; // under g_wake_mutex

	void wake_writer()
	{
		pthread_mutex_lock(&g_wake_mutex);
		g_wake = true;
		pthread_cond_signal(&g_wake_cond);
		pthread_mutex_unlock(&g_wake_mutex);
	}

	// The writer thread: when woken, or every 20 ms, the lines that are due (a stage line or an error, half the buffer, one a second old).
	void* writer_main(void*)
	{
		for (;;)
		{
			pthread_mutex_lock(&g_wake_mutex);

			if (!g_wake)
			{
				timespec until{};
				clock_gettime(CLOCK_REALTIME, &until);
				until.tv_nsec += 20'000'000;

				if (until.tv_nsec >= 1'000'000'000)
				{
					until.tv_sec++;
					until.tv_nsec -= 1'000'000'000;
				}

				pthread_cond_timedwait(&g_wake_cond, &g_wake_mutex, &until);
			}

			g_wake = false;
			pthread_mutex_unlock(&g_wake_mutex);

			if (g_flush_wanted.load() || (g_has_pending.load(std::memory_order_relaxed) && ps5::log::uptime_ms() - g_last_flush_ms >= 1000))
			{
				write_out(true);
			}
		}

		return nullptr;
	}

	void start_writer()
	{
		static std::atomic<bool> s_started{false};

		if (s_started.exchange(true))
		{
			return;
		}

		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		pthread_t thread{};
		const int rc = pthread_create(&thread, &attr, writer_main, nullptr);
		pthread_attr_destroy(&attr);
		g_writer_running.store(rc == 0);
	}

	// A line into the buffer. The thread that logs never writes the file while the writer thread runs: a stage line
	// or an error wakes it; a full buffer (a burst faster than the writer) wakes it and waits for room, at most 250 ms, and leaves the
	// line out of the file when the writer is stuck in a write the file system does not finish (the TB6 Rio case) or that time is over:
	// false then.
	bool put_line(const char* line, size_t len, bool urgent)
	{
		const unsigned long long start = ps5::log::uptime_ms();
		bool woken = false;

		for (;;)
		{
			put r;
			{
				guard lock;
				r = emit(line, len, urgent);
			}

			if (r == put::kept)
			{
				return true;
			}

			const bool writer = g_writer_running.load(std::memory_order_relaxed);

			if (r == put::due)
			{
				if (!writer)
				{
					write_out(false); // no writer thread: this one writes, never waiting for another writer
				}
				else if (urgent)
				{
					wake_writer();
				}

				return true;
			}

			if (!writer)
			{
				write_out(true); // no writer thread: this one writes, as before the writer existed
				continue;
			}

			if (ps5::log::write_busy_ms() >= 250 || ps5::log::uptime_ms() - start >= 250)
			{
				guard lock;
				g_dropped++;
				g_flush_wanted.store(true);
				return false;
			}

			if (!woken)
			{
				wake_writer();
				woken = true;
			}

			const timespec nap{0, 500'000};
			::nanosleep(&nap, nullptr);
		}
	}

	// A line to the file, and to klog when klog is true or the file does not take lines (before open_file, after close_file, no room in it).
	//
	// klog is not free. The console writes it to its serial port (230,400 baud), and the thread that calls sceKernelDebugOutText waits for
	// that inside the kernel, with its core busy: nothing for the first 128 characters (the port's own buffer), 43.4 us for each one after
	// them. In 1.0's reports, on every firmware and on PS5 and Pro alike, a game thread that logs one error after the other goes on after its
	// line's length times 43.4 us, to within 1% (Blur, GTA San Andreas, MotorStorm Pacific Rift, God of War III). So the lines that come in
	// numbers cost the game its time:
	//  - the RSX thread's latency line (355 characters) made a frame 9.7 ms longer every ten seconds, in every game;
	//  - the audio thread's two lines (712) left the port two or three grains late every ten seconds (99% of 55,517 windows, 260 consoles);
	//  - a game that looks for 1,600 files it does not have stood still for 15 s (Sleeping Dogs): the hang watch found its main thread in
	//    here and called it a freeze.
	// They go to the file alone now. (AI-assisted)
	void put_everywhere(const char* line, size_t len, bool urgent, bool klog)
	{
		klog = klog || !g_file_takes_lines.load(std::memory_order_acquire);

		if (klog)
		{
			sceKernelDebugOutText(0, line); // one line at a time; the text ends with '\n'
		}

		if (!put_line(line, len, urgent) && !klog)
		{
			sceKernelDebugOutText(0, line);
		}
	}

	constexpr char c_session_header[] = "==== RPCS3-PS5 session ====\n";

	// PS5SX3 (2026-11-22): boot.log was never rotated; on the owner's Pro it had grown to 162 MB over 640 sessions, and testers are asked
	// to send it. At the start, a file of c_rotate_at or more becomes <name>.old.log (in place of the one before) and the new file begins
	// with the old one's last whole sessions, as many as its last c_carry bytes hold (or that much of the last session's end, when that
	// session alone is longer). boot.log then holds the recent sessions and stays under Discord's 10 MB for an attachment, both files
	// together about 10 MiB at most, and the session report finds the runs before this one in boot.log or boot.old.log (lg_report.c).
	constexpr off_t c_rotate_at = off_t{4} << 20;
	constexpr size_t c_carry = size_t{1} << 20;

	struct rotation
	{
		bool moved = false;
		int error = 0;                      // rename()'s errno: the file was not moved, and is appended to as before
		unsigned long long old_bytes = 0;
		unsigned long long carried = 0;
		unsigned sessions = 0;              // whole sessions carried over
		bool partial = false;               // the end of a session longer than c_carry was carried over instead
		char old_path[512] = {};
	};

	rotation g_rotation; // open_file's, for the line it logs once the file is open

	// Moves a file of c_rotate_at or more aside; returns what of it to carry over (malloc'ed, *size bytes, ending with '\n'), or nullptr.
	char* rotate(const char* path, size_t* size)
	{
		g_rotation = {};
		*size = 0;
		struct stat st{};

		if (::stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < c_rotate_at)
		{
			return nullptr;
		}

		g_rotation.old_bytes = static_cast<unsigned long long>(st.st_size);
		const size_t len = std::strlen(path);
		const size_t stem = len > 4 && std::strcmp(path + len - 4, ".log") == 0 ? len - 4 : len;

		if (std::snprintf(g_rotation.old_path, sizeof(g_rotation.old_path), "%.*s.old.log", static_cast<int>(stem), path) >= static_cast<int>(sizeof(g_rotation.old_path)))
		{
			g_rotation.error = ENAMETOOLONG;
			return nullptr;
		}

		if (::rename(path, g_rotation.old_path) != 0)
		{
			g_rotation.error = errno;
			return nullptr;
		}

		g_rotation.moved = true;
		const int in = ::open(g_rotation.old_path, O_RDONLY);
		char* buf = in >= 0 ? static_cast<char*>(std::malloc(c_carry + 1)) : nullptr;
		size_t got = 0;

		while (buf && got < c_carry)
		{
			const ssize_t n = ::pread(in, buf + got, c_carry - got, st.st_size - static_cast<off_t>(c_carry) + static_cast<off_t>(got));

			if (n <= 0)
			{
				break;
			}

			got += static_cast<size_t>(n);
		}

		if (in >= 0)
		{
			::close(in);
		}

		// From the first session header at a line's start; without one, from the first whole line.
		const size_t hl = sizeof(c_session_header) - 1;
		const char* const end = buf ? buf + got : nullptr;
		const char* first_line = nullptr;
		const char* from = nullptr;

		for (const char* p = buf; p && p < end;)
		{
			const char* nl = static_cast<const char*>(std::memchr(p, '\n', static_cast<size_t>(end - p)));
			p = nl ? nl + 1 : end;

			if (p == end)
			{
				break;
			}

			first_line = first_line ? first_line : p;

			if (static_cast<size_t>(end - p) >= hl && std::memcmp(p, c_session_header, hl) == 0)
			{
				from = p;
				break;
			}
		}

		g_rotation.partial = !from && first_line;
		from = from ? from : first_line;

		if (!from)
		{
			std::free(buf);
			return nullptr;
		}

		for (const char* p = from; p < end; p++)
		{
			g_rotation.sessions += (p == from || p[-1] == '\n') && static_cast<size_t>(end - p) >= hl && std::memcmp(p, c_session_header, hl) == 0;
		}

		size_t n = static_cast<size_t>(end - from);
		std::memmove(buf, from, n);

		if (buf[n - 1] != '\n')
		{
			buf[n++] = '\n'; // a last line the power cut short: the new header on a line of its own
		}

		g_rotation.carried = n;
		*size = n;
		return buf;
	}

	const char* suffix_for(ps5::log::level lvl)
	{
		switch (lvl)
		{
		case ps5::log::level::warning: return "[WARNING]";
		case ps5::log::level::error: return "[ERROR]";
		case ps5::log::level::unsupported: return "[UNSUPPORTED]";
		default: return "";
		}
	}
}

namespace ps5::log
{
	unsigned long long lock_held_ms(std::uintptr_t* owner)
	{
		const unsigned long long since = g_lock_since.load(std::memory_order_acquire);

		if (owner)
		{
			*owner = g_lock_owner.load(std::memory_order_relaxed);
		}

		if (!since || !g_tsc_hz)
		{
			return 0;
		}

		const unsigned long long now = sceKernelReadTsc();
		return now > since ? (now - since) * 1000 / g_tsc_hz : 0;
	}

	unsigned long long uptime_ms()
	{
		const unsigned long long now = sceKernelReadTsc();

		if (!g_tsc_hz)
		{
			g_tsc_hz = sceKernelGetTscFrequency();
			g_tsc_base = now;
		}

		if (!g_tsc_hz)
		{
			return 0;
		}

		return (now - g_tsc_base) * 1000 / g_tsc_hz;
	}

	void vwrite(level lvl, const char* area, const char* fmt, va_list args)
	{
		char text[1536];
		std::vsnprintf(text, sizeof(text), fmt, args);

		char line[1700];
		int len = 0;

		if (lvl == level::stage)
		{
			const unsigned long long ms = uptime_ms();
			len = std::snprintf(line, sizeof(line), "[RPCS3-PS5] %s (+%llu.%03llu s)\n", text, ms / 1000, ms % 1000);
		}
		else
		{
			len = std::snprintf(line, sizeof(line), "[RPCS3-PS5][%s]%s %s\n", area ? area : "PS5", suffix_for(lvl), text);
		}

		if (len <= 0)
		{
			return;
		}

		if (static_cast<size_t>(len) >= sizeof(line))
		{
			len = sizeof(line) - 1;
			line[len - 1] = '\n';
		}

		const bool urgent = lvl == level::stage || lvl == level::error;
		put_everywhere(line, static_cast<size_t>(len), urgent, urgent);
	}

	void stage(const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		vwrite(level::stage, nullptr, fmt, args);
		va_end(args);
	}

	void info(const char* area, const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		vwrite(level::info, area, fmt, args);
		va_end(args);
	}

	void warning(const char* area, const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		vwrite(level::warning, area, fmt, args);
		va_end(args);
	}

	void error(const char* area, const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		vwrite(level::error, area, fmt, args);
		va_end(args);
	}

	void unsupported(const char* area, const char* fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		vwrite(level::unsupported, area, fmt, args);
		va_end(args);
	}

	static void formatted(const char* line, bool klog)
	{
		const size_t len = std::strlen(line);

		if (!len)
		{
			return;
		}

		if (line[len - 1] == '\n')
		{
			put_everywhere(line, len, false, klog);
			return;
		}

		char copy[1700];
		const size_t n = len < sizeof(copy) - 2 ? len : sizeof(copy) - 2;
		std::memcpy(copy, line, n);
		copy[n] = '\n';
		copy[n + 1] = '\0';
		put_everywhere(copy, n + 1, false, klog);
	}

	void raw(const char* line)
	{
		formatted(line, true);
	}

	void to_file(const char* line)
	{
		formatted(line, false);
	}

	bool try_raw(const char* line)
	{
		char copy[700];
		const size_t len = std::strlen(line);
		const size_t n = len < sizeof(copy) - 2 ? len : sizeof(copy) - 2;

		if (!n)
		{
			return true;
		}

		std::memcpy(copy, line, n);
		copy[n] = '\n';
		copy[n + 1] = '\0';

		// guard's work, without its wait.
		if (g_lock.test_and_set(std::memory_order_acquire))
		{
			return false;
		}

		g_lock_owner.store(thread_bits(pthread_self()), std::memory_order_relaxed);
		g_lock_since.store(sceKernelReadTsc() | 1, std::memory_order_release);
		const put r = emit(copy, n + 1, true);

		if (r == put::full)
		{
			g_dropped++; // never waits here (a signal handler): the file says how many were left out; klog has the line
		}

		g_lock_since.store(0, std::memory_order_release);
		g_lock.clear(std::memory_order_release);
		sceKernelDebugOutText(0, copy);

		// The writer thread takes it (and exit_title's close_file() writes what is left). Without that thread: a write now, but never
		// waiting for one in progress (the interrupted thread may be the writer, which then takes this line after its own).
		if (r != put::kept && !g_writer_running.load(std::memory_order_relaxed))
		{
			write_out(false);
		}

		return true;
	}

	bool open_file(const char* path)
	{
		size_t carried = 0;
		char* const carry = rotate(path, &carried);

		// 0666 so that the console's FTP server, which runs as another user, can read and delete it.
		const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);

		if (fd < 0)
		{
			std::free(carry);
			return false;
		}

		::fchmod(fd, 0666);

		// The lines of the file before this one first (a new file after a close), then the early lines; both locks: once, at the start.
		write_out(true);
		take_io();
		{
			guard lock;

			if (g_fd >= 0)
			{
				::close(g_fd);
			}

			g_fd = fd;

			write_all(g_fd, carry, carried); // the sessions before this one, from the file that became <name>.old.log
			write_all(g_fd, c_session_header, sizeof(c_session_header) - 1);
			write_all(g_fd, g_early, g_early_used);

			if (g_early_truncated)
			{
				static constexpr char c_cut[] = "[RPCS3-PS5][LOG][WARNING] early lines were cut: see klog for all of them\n";
				write_all(g_fd, c_cut, sizeof(c_cut) - 1);
			}

			g_early_used = 0;
			g_early_truncated = false;
		}
		give_io();
		start_writer();
		g_file_takes_lines.store(g_writer_running.load(), std::memory_order_release);
		std::free(carry);

		if (!g_writer_running.load())
		{
			ps5::log::warning("LOG", "the log's writer thread did not start: the threads that log write the file themselves");
		}

		const double old_mib = static_cast<double>(g_rotation.old_bytes) / (1 << 20);

		if (g_rotation.error)
		{
			ps5::log::warning("LOG", "%s is %.1f MiB, but it could not become %s (%s): it is appended to", path, old_mib, g_rotation.old_path, std::strerror(g_rotation.error));
		}
		else if (g_rotation.moved && g_rotation.partial)
		{
			ps5::log::info("LOG", "%s was %.1f MiB at this start: it is %s now; the last %llu KiB of its last session (longer than %zu KiB) are at the start of this file",
				path, old_mib, g_rotation.old_path, g_rotation.carried >> 10, c_carry >> 10);
		}
		else if (g_rotation.moved)
		{
			ps5::log::info("LOG", "%s was %.1f MiB at this start: it is %s now; its last %u session(s) (%llu KiB) are at the start of this file",
				path, old_mib, g_rotation.old_path, g_rotation.sessions, g_rotation.carried >> 10);
		}

		return true;
	}

	void flush()
	{
		// A thread that is the writer itself (a signal handler on it, while it writes) leaves the lines to its own write.
		if (g_io_since.load(std::memory_order_acquire) && g_io_owner.load(std::memory_order_relaxed) == thread_bits(pthread_self()))
		{
			g_flush_wanted.store(true);
			return;
		}

		g_flush_wanted.store(true);
		write_out(true);
	}

	void close_file()
	{
		g_file_takes_lines.store(false, std::memory_order_release); // every line to klog again: the title is ending

		// The lines kept and the file's end in one step, as the writer (no other thread writes to the descriptor while it closes).
		take_io();
		int fd = -1;
		unsigned n = 0;
		{
			guard lock;
			fd = g_fd;
			g_fd = -1;
			n = g_pending_used;
			std::memcpy(g_writing, g_pending, n);
			g_pending_used = 0;
			g_flush_wanted.store(false);
		}

		if (fd >= 0)
		{
			write_all(fd, g_writing, n);
			::fsync(fd);
			::close(fd);
		}

		give_io();
	}

	unsigned long long write_busy_ms(std::uintptr_t* owner)
	{
		const unsigned long long since = g_io_since.load(std::memory_order_acquire);

		if (owner)
		{
			*owner = g_io_owner.load(std::memory_order_relaxed);
		}

		if (!since || !g_tsc_hz)
		{
			return 0;
		}

		const unsigned long long now = sceKernelReadTsc();
		return now > since ? (now - since) * 1000 / g_tsc_hz : 0;
	}
}
