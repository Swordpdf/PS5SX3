// RPCS3-PS5 (m73c): the hang watch (see ps5_hangwatch.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_hangwatch.h"

#include "ps5/logging/ps5_log.h"
#include "ps5/filesystem/ps5_fswrites.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/threading/ps5_thread.h"
#include "ps5/platform/ps5_sessionlog.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <type_traits>

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

extern "C" char __rpcs3_ps5_text_start[] __attribute__((weak));
extern "C" char __rpcs3_ps5_text_end[] __attribute__((weak));

namespace
{
	using u64 = std::uint64_t;

	constexpr unsigned c_max = 512;       // threads looked at
	constexpr unsigned c_ret = 8;         // return addresses kept per thread
	constexpr unsigned c_scan_words = 192; // stack words above RSP searched for them (fewer when the stack's top is nearer)
	constexpr unsigned c_first_frame_s = 60; // a game that has run so long without its first frame is looked at (watch_main)

	struct record
	{
		std::atomic<std::uintptr_t> handle{0};
		std::atomic<int> answered{0};
		u64 rip = 0;
		u64 rsp = 0;
		u64 ret[c_ret]{};
		unsigned nret = 0;
		u64 stack_lo = 0;
		u64 stack_hi = 0; // 0: not known
		u64 cpu0_ns = 0;
		bool cpu0 = false;
	};

	record g_records[c_max];
	ps5::thread::handle_entry g_entries[c_max];
	std::atomic<unsigned> g_armed{0}; // records the handler looks at
	u64 g_text_start = 0;
	u64 g_text_end = 0;
	bool g_installed = false;

	unsigned g_seconds = 0;
	unsigned g_test_seconds = 0;

	// m78: logs/hang.log, written without the log's lock. NFS Carbon (2026-10-07) froze with RPCS3.log and boot.log stopping in the same
	// second and no [HANG] lines: a thread that keeps the log's lock (inside a write that does not finish) would stop every thread that
	// logs, the hang watch's included. Each line of a snapshot goes to this file first.
	int g_hang_fd = -1;

	void hang_write(const char* text)
	{
		if (g_hang_fd < 0)
		{
			return;
		}

		char line[1800];
		const unsigned long long ms = ps5::log::uptime_ms();
		const int len = std::snprintf(line, sizeof(line), "[+%llu.%03llu s] %s\n", ms / 1000, ms % 1000, text);

		for (int done = 0; len > 0 && done < len;)
		{
			const ssize_t n = ::write(g_hang_fd, line + done, static_cast<size_t>(len - done));

			if (n <= 0)
			{
				break;
			}

			ps5::fswrites::count(static_cast<u64>(n));
			done += static_cast<int>(n);
		}
	}

	// A line of the hang watch: to logs/hang.log at once, and to the log as well unless its lock is held (whoever keeps it would
	// stop this thread too).
	void hlog(const char* fmt, ...)
	{
		char text[1600];
		va_list args;
		va_start(args, fmt);
		std::vsnprintf(text, sizeof(text), fmt, args);
		va_end(args);
		hang_write(text);

		if (ps5::log::lock_held_ms() < 1000)
		{
			ps5::log::info("HANG", "%s", text);
		}
	}

	void flush_if_free()
	{
		// TB7: flush() waits for a write in progress: not for one the file system has not finished for a second.
		if (ps5::log::lock_held_ms() < 1000 && ps5::log::write_busy_ms() < 1000)
		{
			ps5::log::flush();
		}
	}
	std::function<u64()> g_compile_progress; // set_compile_progress
	std::function<int()> g_held_up; // set_held_up
	std::function<u64()> g_frames;
	std::function<bool()> g_running;
	std::function<void(u64, unsigned)> g_stall_hook; // PS5SX3 TB19.2 (set_stall_hook)
	void (*g_guest_lines)(void (*line)(const char* text)) = nullptr; // set_guest_lines
	pthread_t g_thread{};
	pthread_mutex_t g_snapshot_mutex = PTHREAD_MUTEX_INITIALIZER;

	template <typename T>
	std::uintptr_t bits_of(T thread)
	{
		if constexpr (std::is_pointer_v<T>)
			return reinterpret_cast<std::uintptr_t>(thread);
		else
			return static_cast<std::uintptr_t>(thread);
	}

	template <typename T>
	T thread_of(std::uintptr_t bits)
	{
		if constexpr (std::is_pointer_v<T>)
			return reinterpret_cast<T>(bits);
		else
			return static_cast<T>(bits);
	}

	// SIGUSR2 on a thread being looked at. Async-signal-safe: no allocation, no lock, no thread_local.
	void on_signal(int, siginfo_t*, void* context)
	{
		const int saved_errno = errno;
		const std::uintptr_t self = bits_of(pthread_self());
		const unsigned n = g_armed.load(std::memory_order_acquire);

		for (unsigned i = 0; i < n; i++)
		{
			record& r = g_records[i];

			if (r.handle.load(std::memory_order_relaxed) != self)
			{
				continue;
			}

			u64 rip = 0, rsp = 0;

			if (context)
			{
				const auto* uc = static_cast<const ucontext_t*>(context);
#ifdef __FreeBSD__
				rip = static_cast<u64>(uc->uc_mcontext.mc_rip);
				rsp = static_cast<u64>(uc->uc_mcontext.mc_rsp);
#else
				rip = static_cast<u64>(uc->uc_mcontext.gregs[REG_RIP]);
				rsp = static_cast<u64>(uc->uc_mcontext.gregs[REG_RSP]);
#endif
			}

			r.rip = rip;
			r.rsp = rsp;
			r.nret = 0;

			if (rsp && g_text_end > g_text_start)
			{
				const u64 limit = (r.stack_hi && rsp >= r.stack_lo && rsp < r.stack_hi) ? std::min<u64>(r.stack_hi, rsp + 8 * c_scan_words) : rsp + 8 * 16;

				for (u64 a = rsp & ~u64{7}; a + 8 <= limit && r.nret < c_ret; a += 8)
				{
					const u64 word = *reinterpret_cast<const u64*>(a);

					if (word >= g_text_start && word < g_text_end)
					{
						r.ret[r.nret++] = word;
					}
				}
			}

			r.answered.store(1, std::memory_order_release);
			break;
		}

		errno = saved_errno;
	}

	bool install()
	{
		if (g_installed)
		{
			return true;
		}

		struct sigaction sa;
		std::memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = on_signal;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigemptyset(&sa.sa_mask);

		if (sigaction(SIGUSR2, &sa, nullptr) != 0)
		{
			ps5::log::error("HANG", "sigaction(SIGUSR2) failed: errno %d; no hang watch", errno);
			return false;
		}

		g_text_start = reinterpret_cast<u64>(__rpcs3_ps5_text_start);
		g_text_end = reinterpret_cast<u64>(__rpcs3_ps5_text_end);
		g_installed = true;
		return true;
	}

	void stack_bounds(std::uintptr_t handle, u64& lo, u64& hi)
	{
		lo = hi = 0;
		pthread_attr_t attr;
#ifdef __FreeBSD__
		if (pthread_attr_init(&attr) != 0)
			return;
		const int rc = pthread_attr_get_np(thread_of<pthread_t>(handle), &attr);
#else
		const int rc = pthread_getattr_np(thread_of<pthread_t>(handle), &attr);
		if (rc != 0)
			return;
#endif
		void* address = nullptr;
		size_t size = 0;

		if (rc == 0 && pthread_attr_getstack(&attr, &address, &size) == 0 && address && size)
		{
			lo = reinterpret_cast<u64>(address);
			hi = lo + size;
		}

		pthread_attr_destroy(&attr);
	}

	u64 now_ns()
	{
		timespec ts{};
		clock_gettime(CLOCK_MONOTONIC, &ts);
		return static_cast<u64>(ts.tv_sec) * 1000000000ull + static_cast<u64>(ts.tv_nsec);
	}

	void sleep_ms(unsigned ms)
	{
		timespec ts{static_cast<time_t>(ms / 1000), static_cast<long>((ms % 1000) * 1000000L)};
		while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
		{
		}
	}

	void* watch_main(void*)
	{
		ps5::thread::scoped_thread listed("PS5 hang watch");
		u64 last = 0;
		unsigned still = 0;
		unsigned zero_still = 0; // PS5SX3 TB23: seconds of a run that has flipped no frame yet (for the stall hook)
		unsigned zero_quiet = 0; // of these, the ones in which nothing was compiled
		bool zero_reported = false;
		bool reported = false;
		unsigned since_first = 0;
		bool tested = false;

		// RPCS3-PS5 (AI-assisted): a game that loads a library or another of its programs for the first time stands still while RPCS3 compiles it:
		// 54 of 1.0's freeze reports (46 consoles; FIFA World Cup 14, Portal 2 9) hold no other stop. The stop ends with the compiler, so its
		// seconds do not count, unless the compiler finishes nothing for three minutes (one module of Burnout Crash takes 115 to 128 s).
		// The compiler is not always what the game waits for: in 45 of 47 such stops threads of the game were ready to run, and the thread
		// that loaded the library kept their turn (sys_prx.cpp, sys_overlay.cpp). So the line says how many threads get none.
		constexpr unsigned c_compiler_stuck_s = 180;
		unsigned quiet = 0;          // the seconds of `still` that count
		u64 compiled = 0;            // g_compile_progress' last answer
		unsigned compiled_still = 0; // for how many seconds it has been the same
		unsigned compiled_first = 0; // for how many seconds something has been compiled for a game without a picture yet
		bool compiler_said = false;  // this stop has its line that the game waits for the compiler
		unsigned long long compiler_since = 0; // the wait of the last such line began then (uptime, ms); 0 once its end is in the log

		bool lock_reported = false;

		for (;;)
		{
			sleep_ms(1000);

			// m78: the log's lock held for seconds stops every thread that logs, with or without frames to show it.
			std::uintptr_t owner = 0;

			if (const unsigned long long held = ps5::log::lock_held_ms(&owner); held >= 5000 && !lock_reported)
			{
				lock_reported = true;
				char why[160];
				std::snprintf(why, sizeof(why), "the log has been locked for %llu ms by thread 0x%llx (every thread that logs waits for it)", held,
					static_cast<unsigned long long>(owner));
				ps5::hangwatch::snapshot(why);
			}
			else if (held < 1000)
			{
				lock_reported = false;
			}

			const bool running = g_running && g_running();
			const u64 frames = g_frames ? g_frames() : 0;

			const u64 progress = g_compile_progress ? g_compile_progress() : 0;
			compiled_still = progress && progress == compiled ? compiled_still + 1 : 0;
			compiled = progress;
			const bool compiling = progress && compiled_still < c_compiler_stuck_s;

			// A game that is compiled before its first picture does not run yet (702 of 1.0's reports, 551 consoles, end after 30 s or more of it)
			compiled_first = compiling && !frames ? compiled_first + 1 : 0;

			if (compiled_first == g_seconds)
			{
				compiler_since = ps5::log::uptime_ms() - compiled_first * 1000ull;
				hlog("the game waits for RPCS3's compiler (no picture yet): no freeze, so no snapshot");
			}

			// The end is written only when the game starts or goes on. A wait without one ended with the game, and the report says so (lg_report.c).
			if (compiler_since && running && (frames ? frames > last : !progress))
			{
				const unsigned long long waited = (ps5::log::uptime_ms() - compiler_since) / 1000;
				compiler_since = 0;
				hlog("RPCS3's compiler is waited for no more: the game %s after %llu s", frames ? "goes on" : "starts", waited);
			}

			if (g_test_seconds && !tested && running && frames)
			{
				if (++since_first >= g_test_seconds)
				{
					tested = true;
					char why[96];
					std::snprintf(why, sizeof(why), "a test %u s after the first frame (Hang Watch Test Seconds; %llu frames)", since_first,
						static_cast<unsigned long long>(frames));
					ps5::hangwatch::snapshot(why);
					continue;
				}
			}

			if (!running || frames == 0 || frames != last)
			{
				if ((reported || zero_reported) && running && frames != last)
				{
					hlog("frames again (%llu flipped) after the stall", static_cast<unsigned long long>(frames));
				}

				last = frames;
				still = 0;
				reported = false;

				if (running && frames == 0)
				{
					// RPCS3-PS5 (AI-assisted): a game that never shows its first picture was not looked at. In 1.0's reports 276 starts on 146
					// consoles ran for a minute or more without one (81 games, 55 times Blur), and 202 of them were filed like games somebody
					// had simply closed. A first start compiles for minutes: such seconds do not count. Of 31,999 starts that did show a
					// picture, 99.9 % needed at most 57 s besides.
					if (!compiling && ++zero_quiet == c_first_frame_s)
					{
						zero_reported = true;
						char why[128];
						std::snprintf(why, sizeof(why), "no frame flipped for %u s (the game runs; 0 frames so far)", zero_quiet);
						ps5::hangwatch::snapshot(why);
					}

					// PS5SX3 TB23: a run with no frame yet: its seconds go to the stall hook too (frames 0; ps5_title_quirks.h start_stall_restart
					// restarts only a restarted start, after 90 s)
					zero_still++;

					if (g_stall_hook)
					{
						g_stall_hook(0, zero_still);
					}
				}
				else
				{
					zero_still = 0;
					zero_quiet = 0;
					zero_reported = false;
				}

				continue;
			}

			if (++still == 1)
			{
				quiet = 0;
				compiler_said = false;
			}

			quiet = compiling ? 0 : quiet + 1;

			if (compiling && still >= g_seconds && !reported && !compiler_said)
			{
				compiler_said = true;
				compiler_since = ps5::log::uptime_ms() - still * 1000ull;
				const int held_up = g_held_up ? g_held_up() : -1;
				char turns[80] = "";

				if (held_up >= 0)
				{
					std::snprintf(turns, sizeof(turns), "; %d of its threads are ready but get no turn", held_up);
				}

				hlog("the game waits for RPCS3's compiler (no new frame for %u s, %llu so far%s): no freeze, so no snapshot", still,
					static_cast<unsigned long long>(frames), turns);
			}

			if (quiet >= g_seconds && !reported)
			{
				reported = true;
				char why[128];
				std::snprintf(why, sizeof(why), "no frame flipped for %u s (the game runs; %llu frames so far)", still, static_cast<unsigned long long>(frames));
				ps5::hangwatch::snapshot(why);
			}

			if (g_stall_hook)
			{
				g_stall_hook(frames, still);
			}
		}

		return nullptr;
	}
}

namespace ps5::hangwatch
{
	void set_compile_progress(std::function<std::uint64_t()> progress)
	{
		g_compile_progress = std::move(progress);
	}

	void set_held_up(std::function<int()> count)
	{
		g_held_up = std::move(count);
	}

	void set_stall_hook(std::function<void(std::uint64_t frames, unsigned still)> hook)
	{
		g_stall_hook = std::move(hook);
	}

	void set_guest_lines(void (*write)(void (*line)(const char* text)))
	{
		g_guest_lines = write;
	}

	void start(unsigned seconds, std::function<std::uint64_t()> frames, std::function<bool()> running, unsigned test_seconds)
	{
		if (!seconds || g_seconds || !install())
		{
			return;
		}

		g_seconds = seconds;
		g_test_seconds = test_seconds;
		g_frames = std::move(frames);
		g_running = std::move(running);

		if (const int rc = pthread_create(&g_thread, nullptr, watch_main, nullptr); rc != 0)
		{
			ps5::log::error("HANG", "the hang watch's thread could not start: %d", rc);
			g_seconds = 0;
			return;
		}

		pthread_detach(g_thread);

		// m78: the snapshots also go to logs/hang.log (started afresh when it passed 4 MB).
		const std::string hang_path = ps5::paths::logs_dir() + "hang.log";
		struct stat st{};
		const bool big = ::stat(hang_path.c_str(), &st) == 0 && st.st_size > 4 * 1024 * 1024;
		g_hang_fd = ::open(hang_path.c_str(), O_WRONLY | O_CREAT | O_APPEND | (big ? O_TRUNC : 0), 0666);
		char header[96];
		std::snprintf(header, sizeof(header), "==== hang watch on (a new run of the title, pid %d)", static_cast<int>(::getpid()));
		hang_write(header);

		ps5::log::info("HANG", "hang watch on: a running game that flips no frame for %u s, or a log locked for 5 s, gets its threads written to the log ([HANG]) and to %s",
			seconds, hang_path.c_str());
	}

	void snapshot(const char* why)
	{
		if (!install())
		{
			return;
		}

		pthread_mutex_lock(&g_snapshot_mutex);
		const std::uintptr_t self = bits_of(pthread_self());

		// m79: the game's session log says when (it writes without a lock, as this file does).
		ps5::sessionlog::event("hang watch: %s (the threads are in logs/hang.log)", why);

		// 1. Where each thread is: a signal each, answered by the handler on the thread (or not: then it is inside the kernel).
		g_armed.store(0, std::memory_order_release);
		const std::size_t listed = ps5::thread::list_handles(g_entries, c_max);
		unsigned n = 0;

		for (std::size_t i = 0; i < listed; i++)
		{
			if (g_entries[i].handle == self)
			{
				continue;
			}

			record& r = g_records[n];
			r.handle.store(g_entries[i].handle, std::memory_order_relaxed);
			r.answered.store(0, std::memory_order_relaxed);
			r.rip = r.rsp = 0;
			r.nret = 0;
			stack_bounds(g_entries[i].handle, r.stack_lo, r.stack_hi);
			g_entries[n] = g_entries[i];
			n++;
		}

		g_armed.store(n, std::memory_order_release);
		unsigned sent = 0;

		for (unsigned i = 0; i < n; i++)
		{
			sent += ps5::thread::signal_listed(g_records[i].handle.load(std::memory_order_relaxed), SIGUSR2) ? 1 : 0;
		}

		const u64 until = now_ns() + 500'000'000ull;
		unsigned answered = 0;

		while (now_ns() < until)
		{
			answered = 0;

			for (unsigned i = 0; i < n; i++)
			{
				answered += g_records[i].answered.load(std::memory_order_acquire);
			}

			if (answered == n)
			{
				break;
			}

			sleep_ms(10);
		}

		g_armed.store(0, std::memory_order_release); // a late answer finds nothing to write to

		hlog("%s: %u threads in the program's list, %u signalled, %u answered (one that does not is inside the kernel, in a lock or a wait it cannot leave, or gets no CPU: held to one that another thread keeps busy); text 0x%llx-0x%llx",
			why, n, sent, answered, static_cast<unsigned long long>(g_text_start), static_cast<unsigned long long>(g_text_end));

		for (unsigned i = 0; i < n; i++)
		{
			const record& r = g_records[i];
			const auto& e = g_entries[i];

			if (!r.answered.load(std::memory_order_acquire))
			{
				hlog("  #%llu tid %u %-40s NO ANSWER", static_cast<unsigned long long>(e.id), e.tid, e.name);
				continue;
			}

			char rets[c_ret * 20 + 1];
			int at = 0;
			rets[0] = '\0';

			for (unsigned k = 0; k < r.nret && at < static_cast<int>(sizeof(rets)) - 20; k++)
			{
				at += std::snprintf(rets + at, sizeof(rets) - at, " 0x%llx", static_cast<unsigned long long>(r.ret[k]));
			}

			hlog("  #%llu tid %u %-40s rip 0x%llx%s; callers%s", static_cast<unsigned long long>(e.id), e.tid, e.name,
				static_cast<unsigned long long>(r.rip), (r.rip >= g_text_start && r.rip < g_text_end) ? " (title)" : "", at ? rets : " none found");
		}

		flush_if_free();

		// 2. CPU time over a second (kernel calls: after the addresses are in the log, in case these hang too).
		for (unsigned i = 0; i < n; i++)
		{
			u64 ns = 0;
			g_records[i].cpu0 = ps5::thread::thread_cpu_ns(g_entries[i].handle, ns);
			g_records[i].cpu0_ns = ns;
		}

		sleep_ms(1000);
		char line[900];
		int at = 0;
		unsigned busy = 0;

		for (unsigned i = 0; i < n; i++)
		{
			u64 ns = 0;

			if (!g_records[i].cpu0 || !ps5::thread::thread_cpu_ns(g_entries[i].handle, ns) || ns < g_records[i].cpu0_ns)
			{
				continue;
			}

			const u64 ms = (ns - g_records[i].cpu0_ns) / 1000000ull;

			if (ms >= 5)
			{
				busy++;
				char entry[120];
				const int w = std::snprintf(entry, sizeof(entry), "#%llu %s %llu ms", static_cast<unsigned long long>(g_entries[i].id), g_entries[i].name,
					static_cast<unsigned long long>(ms));

				if (w <= 0)
				{
					continue;
				}

				if (at && at + 2 + w >= static_cast<int>(sizeof(line)))
				{
					hlog("  CPU in the next second: %s", line);
					at = 0;
					line[0] = '\0';
				}

				at += std::snprintf(line + at, sizeof(line) - at, "%s%s", at ? ", " : "", entry);
			}
		}

		hlog("  CPU in the next second (threads with 5 ms or more: %u): %s", busy, at ? line : "none");

		// 3. The game's side, last: all of the above is in the file by then. In hang.log only: a report has it, and boot.log's lines also go out
		// through the console's serial port, which up to 184 lines of 1.2 KB would hold this thread's seconds up for.
		if (g_guest_lines)
		{
			g_guest_lines(hang_write);
		}

		flush_if_free();
		pthread_mutex_unlock(&g_snapshot_mutex);
	}
}
