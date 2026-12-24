// RPCS3-PS5: a sampling profiler of the host code a few chosen threads run (m31). See ps5_hostprof.h.
//
// The file (little-endian, read by tools/ps5/hostprof.py):
//   header:  char magic[8] "RPS5HPF1"; u32 version (1); u32 threads; u64 text_start, text_end (the title's code); u64 start (the address
//            of _start: the title is position independent); u64 tsc_hz; u32 period_us; u32 seconds; u32 libs; u32 reserved;
//   libs:    `libs` of { char name[24]; u64 address; }: where some of the console's library functions are;
//   threads: `threads` of { char name[64]; char text[64]; u64 affinity; u64 samples, sent, idle, lost, moves; u32 tid; u32 gone; };
//   samples: each thread's `samples` of { u64 rip; u64 ret[2]; u32 delay (TSC ticks / 16 from the send to the handler); u32 flags; }.
// Version 2 (m33) adds, after the samples:
//   "JIT1"; u32 functions; u64 announced; u64 dropped; u64 unnamed (samples outside the title and the libraries that no announced
//            function holds); then `functions` of { u64 address; u64 size; u64 samples; char name[128]; }: the functions the recompilers
//            announced (ps5_jitmap.h) that hold at least one sample, the most sampled first;
//   "COD1"; u32 dumps; then `dumps` of { u64 address; u32 size; u32 reserved; then `size` bytes }: the machine code of the hottest of
//            them (at most 48, 256 KiB each, 8 MiB in all), for tools/ps5/hostprof.py's disassembly.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_hostprof.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_jitmap.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/threading/ps5_thread.h"

#include "Utilities/File.h"
#include "Utilities/Thread.h"
#include "util/sysinfo.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <x86intrin.h>

#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

// The bounds of the title's code (buildfiles/ps5/rpcs3-ps5.ld; weak: the host harness has no such symbols), and the entry point, by whose
// address tools/ps5/hostprof.py finds where the position-independent title was loaded.
extern "C" char __rpcs3_ps5_text_start[] __attribute__((weak));
extern "C" char __rpcs3_ps5_text_end[] __attribute__((weak));
extern "C" void _start();

#ifndef __FreeBSD__
// The host harness: the linker's own bounds of the executable's code (the start of the image and the end of .text).
extern "C" char __executable_start[] __attribute__((weak));
extern "C" char etext[] __attribute__((weak));
#endif

namespace
{
	constexpr u32 c_max_targets = 4;
	constexpr u32 c_scan_words = 64;       // stack words above RSP looked at for return addresses into the title's code
	constexpr u32 c_scan_words_blind = 16; // ... when the thread's stack bounds are not known
	constexpr u64 c_late_us = 200;         // a sample whose signal took longer than this to arrive is "late"

	struct sample
	{
		u64 rip;
		u64 ret[2]; // the first two return addresses into the title's code above RSP, 0 if none
		u32 delay;  // TSC ticks / 16 from the sampler's send to the handler (saturated)
		u32 flags;  // 1: the stack's bounds were not known (a shorter scan)
	};

	static_assert(sizeof(sample) == 32);

	// A pthread_t is a pointer on the console and an integer in the host harness.
	template <typename T>
	std::uintptr_t bits_of(T thread)
	{
		if constexpr (std::is_pointer_v<T>)
		{
			return reinterpret_cast<std::uintptr_t>(thread);
		}
		else
		{
			return static_cast<std::uintptr_t>(thread);
		}
	}

	template <typename T>
	T thread_of(std::uintptr_t bits)
	{
		if constexpr (std::is_pointer_v<T>)
		{
			return reinterpret_cast<T>(bits);
		}
		else
		{
			return static_cast<T>(bits);
		}
	}

	// One profiled thread. The handler (on that thread) writes its samples; its sampler thread sends the signals and keeps the counters.
	struct target
	{
		std::atomic<std::uintptr_t> handle{0}; // the handler takes the samples of the thread whose pthread_t this is; 0: none
		std::atomic<u64> sent_tsc{0};
		sample* samples = nullptr;
		u32 capacity = 0;
		std::atomic<u32> count{0};
		std::atomic<u32> lost{0}; // the buffer was full
		u64 stack_lo = 0;
		u64 stack_hi = 0; // 0: not known

		// The sampler's (read after it is joined).
		u64 sent = 0;
		u64 idle = 0;
		u64 moves = 0;
		bool gone = false; // the thread left the list (it ended)

		std::uintptr_t thread = 0; // its pthread_t, as the list knows it
		u64 affinity = 0;
		u32 tid = 0;
		char name[64]{};
		char text[64]{};
		pthread_t sampler{};
		bool sampler_started = false;
		std::unique_ptr<sample[]> storage;
	};

	target g_targets[c_max_targets];
	std::atomic<u32> g_target_count{0}; // targets the handler looks at
	u32 g_targets_used = 0;             // targets of the last profile (its samples stay for last_summary)
	u64 g_text_start = 0;
	u64 g_text_end = 0;

	std::atomic<bool> g_stop{false};
	std::atomic<bool> g_running{false};
	std::mutex g_api_mutex; // start, stop
	pthread_t g_control{};
	bool g_control_started = false;
	ps5::hostprof::options g_options;
	std::string g_path;
	std::chrono::steady_clock::time_point g_started;
	u64 g_tsc_hz = 0;
	std::atomic<u64> g_stall_ticks{0}; // "Host Profile Stall Us" in TSC ticks (0: none)

	// The handler's check of the context's layout, once: a signal to the calling thread, whose stack pointer must be near a local.
	std::atomic<std::uintptr_t> g_calibration_thread{0};
	std::atomic<u64> g_calibration_rsp{0};
	std::atomic<u64> g_calibration_rip{0};
	bool g_handler_installed = false;
	bool g_layout_ok = false; // the check found the stack pointer where it should be

	bool read_context(const void* context, u64& rip, u64& rsp)
	{
		if (!context)
		{
			return false;
		}

		const auto* uc = static_cast<const ucontext_t*>(context);
#ifdef __FreeBSD__
		// The SDK's ucontext_t has the console's layout (48 bytes more than FreeBSD's before the registers: machine/ucontext.h).
		rip = static_cast<u64>(uc->uc_mcontext.mc_rip);
		rsp = static_cast<u64>(uc->uc_mcontext.mc_rsp);
#else
		rip = static_cast<u64>(uc->uc_mcontext.gregs[REG_RIP]);
		rsp = static_cast<u64>(uc->uc_mcontext.gregs[REG_RSP]);
#endif
		return true;
	}

	// SIGPROF, on the interrupted thread. Async-signal-safe: no thread_local (emulated TLS may allocate), no locks, no allocation.
	void on_sigprof(int, siginfo_t*, void* context)
	{
		const int saved_errno = errno;
		const std::uintptr_t self = bits_of(pthread_self());
		u64 rip = 0;
		u64 rsp = 0;

		if (!read_context(context, rip, rsp))
		{
			errno = saved_errno;
			return;
		}

		if (self == g_calibration_thread.load(std::memory_order_relaxed))
		{
			g_calibration_rip.store(rip, std::memory_order_relaxed);
			g_calibration_rsp.store(rsp, std::memory_order_release);
			errno = saved_errno;
			return;
		}

		const u32 n = g_target_count.load(std::memory_order_acquire);

		for (u32 i = 0; i < n; i++)
		{
			target& t = g_targets[i];

			if (t.handle.load(std::memory_order_relaxed) != self)
			{
				continue;
			}

			const u32 at = t.count.load(std::memory_order_relaxed);

			if (at >= t.capacity)
			{
				t.lost.fetch_add(1, std::memory_order_relaxed);
				break;
			}

			sample& s = t.samples[at];
			s.rip = rip;
			s.ret[0] = 0;
			s.ret[1] = 0;
			s.flags = 0;

			const u64 now = __rdtsc();
			const u64 sent = t.sent_tsc.load(std::memory_order_relaxed);
			const u64 ticks = sent && now > sent ? (now - sent) >> 4 : 0;
			s.delay = static_cast<u32>(std::min<u64>(ticks, 0xffffffffu));

			// The callers in the title's code: the first words above the stack pointer that point into it (some may be stale).
			if (rsp && g_text_end > g_text_start)
			{
				u64 limit = 0;

				if (t.stack_hi && rsp >= t.stack_lo && rsp < t.stack_hi)
				{
					limit = std::min<u64>(t.stack_hi, rsp + 8 * c_scan_words);
				}
				else if (!t.stack_hi)
				{
					limit = rsp + 8 * c_scan_words_blind;
					s.flags |= 1;
				}

				u32 found = 0;

				for (u64 a = rsp & ~u64{7}; a + 8 <= limit && found < 2; a += 8)
				{
					const u64 word = *reinterpret_cast<const u64*>(a);

					if (word >= g_text_start && word < g_text_end)
					{
						s.ret[found++] = word;
					}
				}
			}

			t.count.store(at + 1, std::memory_order_release);

			// AI-assisted (2026-11-04): "Host Profile Stall Us": the thread loses that long here (a TSC busy wait, async-signal-safe)
			if (const u64 stall = g_stall_ticks.load(std::memory_order_relaxed))
			{
				const u64 until = __rdtsc() + stall;

				while (__rdtsc() < until)
				{
					_mm_pause();
				}
			}

			break;
		}

		errno = saved_errno;
	}

	bool install_handler()
	{
		if (g_handler_installed)
		{
			return g_layout_ok;
		}

		// Installed for good: a SIGPROF still on its way after a profile must not meet the default action (the end of the process).
		struct sigaction sa;
		std::memset(&sa, 0, sizeof(sa));
		sa.sa_sigaction = on_sigprof;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigemptyset(&sa.sa_mask);

		if (sigaction(SIGPROF, &sa, nullptr) != 0)
		{
			ps5::log::error("HOSTPROF", "sigaction(SIGPROF) failed: errno %d; no profile", errno);
			return false;
		}

		g_handler_installed = true;

		// The context's layout: a signal to this thread; the stack pointer the handler reads must be near a local of this function.
		volatile int here = 0;
		const u64 local = reinterpret_cast<u64>(&here);
		g_calibration_rsp.store(0);
		g_calibration_thread.store(bits_of(pthread_self()));
		const int rc = pthread_kill(pthread_self(), SIGPROF);

		for (int i = 0; i < 100 && !g_calibration_rsp.load(std::memory_order_acquire); i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		g_calibration_thread.store(0);
		const u64 rsp = g_calibration_rsp.load(std::memory_order_acquire);
		const u64 distance = rsp > local ? rsp - local : local - rsp;
		ps5::log::info("HOSTPROF", "context check: a signal to this thread (pthread_kill rc %d) read rsp 0x%llx, %llu bytes from a local of the sender, rip 0x%llx: %s", rc,
			static_cast<unsigned long long>(rsp), static_cast<unsigned long long>(distance), static_cast<unsigned long long>(g_calibration_rip.load()),
			rsp && distance < (1u << 16) ? "the layout is right" : "WRONG: the samples' addresses would be garbage, so no profile");
		g_layout_ok = rsp && distance < (1u << 16);
		return g_layout_ok;
	}

	// The thread's stack, for the handler's scan (0, 0: not known).
	void stack_bounds(std::uintptr_t handle, u64& lo, u64& hi)
	{
		lo = 0;
		hi = 0;
		pthread_attr_t attr;
#ifdef __FreeBSD__
		if (pthread_attr_init(&attr) != 0)
		{
			return;
		}

		const int rc = pthread_attr_get_np(thread_of<pthread_t>(handle), &attr);
#else
		const int rc = pthread_getattr_np(thread_of<pthread_t>(handle), &attr);

		if (rc != 0)
		{
			return;
		}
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

	void* sampler_main(void* arg)
	{
		target& t = *static_cast<target*>(arg);
		const std::uintptr_t handle = t.thread;

		// On the thread's CPUs, at the console's highest priority: the sampler's wake-up preempts the thread there, and the signal is
		// delivered as the thread resumes, at the instruction it was interrupted at.
		scePthreadSetprio(pthread_self(), 256);
		u64 mask = t.affinity;

		if (mask)
		{
			scePthreadSetaffinity(pthread_self(), mask);
		}

		const u64 period_ns = u64{g_options.period_us} * 1000;
		u64 last_cpu = 0;

		if (!ps5::thread::thread_cpu_ns(handle, last_cpu))
		{
			t.gone = true;
			return nullptr;
		}

		auto last = std::chrono::steady_clock::now();
		u32 tick = 0;

		while (!g_stop.load(std::memory_order_relaxed))
		{
			timespec ts{};
			ts.tv_sec = static_cast<time_t>(period_ns / 1'000'000'000);
			ts.tv_nsec = static_cast<long>(period_ns % 1'000'000'000);
			nanosleep(&ts, nullptr);

			if ((++tick & 255) == 0)
			{
				// The thread may have been moved (a test mode, a step, the spread's late part).
				if (const u64 now_mask = ps5::thread::affinity_of(handle); now_mask && now_mask != mask)
				{
					mask = now_mask;
					scePthreadSetaffinity(pthread_self(), mask);
					t.moves++;
				}
			}

			u64 cpu = 0;

			if (!ps5::thread::thread_cpu_ns(handle, cpu))
			{
				t.gone = true;
				break;
			}

			const auto now = std::chrono::steady_clock::now();
			const u64 elapsed = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
			const bool busy = cpu >= last_cpu && cpu - last_cpu >= elapsed / 4;
			last_cpu = cpu;
			last = now;

			if (!busy)
			{
				// Mostly waiting: a signal would only interrupt a wait.
				t.idle++;
				continue;
			}

			t.sent_tsc.store(__rdtsc(), std::memory_order_relaxed);

			if (!ps5::thread::signal_listed(handle, SIGPROF))
			{
				t.gone = true;
				break;
			}

			t.sent++;
		}

		return nullptr;
	}

	struct lib_function
	{
		const char* name;
		u64 address;
	};

	// Where some of the console's library functions are, for the file (the analysis names library code by the nearest one below) and to
	// tell library code from the recompilers' in the summary.
	std::vector<lib_function> lib_functions()
	{
		return {
			{"pthread_getspecific", reinterpret_cast<u64>(&pthread_getspecific)},
			{"pthread_setspecific", reinterpret_cast<u64>(&pthread_setspecific)},
			{"pthread_mutex_lock", reinterpret_cast<u64>(&pthread_mutex_lock)},
			{"pthread_mutex_unlock", reinterpret_cast<u64>(&pthread_mutex_unlock)},
			{"pthread_cond_wait", reinterpret_cast<u64>(&pthread_cond_wait)},
			{"pthread_cond_timedwait", reinterpret_cast<u64>(&pthread_cond_timedwait)},
			{"pthread_cond_signal", reinterpret_cast<u64>(&pthread_cond_signal)},
			{"pthread_cond_broadcast", reinterpret_cast<u64>(&pthread_cond_broadcast)},
			{"pthread_self", reinterpret_cast<u64>(&pthread_self)},
			{"pthread_kill", reinterpret_cast<u64>(&pthread_kill)},
			{"nanosleep", reinterpret_cast<u64>(&nanosleep)},
			{"sched_yield", reinterpret_cast<u64>(&sched_yield)},
			{"clock_gettime", reinterpret_cast<u64>(&clock_gettime)},
			{"memcpy", reinterpret_cast<u64>(&std::memcpy)},
			{"memmove", reinterpret_cast<u64>(&std::memmove)},
			{"memset", reinterpret_cast<u64>(&std::memset)},
			{"memcmp", reinterpret_cast<u64>(&std::memcmp)},
			{"malloc", reinterpret_cast<u64>(&std::malloc)},
			{"free", reinterpret_cast<u64>(&std::free)},
			{"scePthreadSetaffinity", reinterpret_cast<u64>(&scePthreadSetaffinity)},
		};
	}

	// The console's libraries: around the library functions above that are not in the title's code (a stub there is not the function).
	void lib_range(const std::vector<lib_function>& libs, u64& lo, u64& hi)
	{
		lo = ~u64{0};
		hi = 0;

		for (const lib_function& f : libs)
		{
			if (f.address && !(f.address >= g_text_start && f.address < g_text_end))
			{
				lo = std::min(lo, f.address);
				hi = std::max(hi, f.address);
			}
		}

		if (hi)
		{
			lo = lo > (u64{64} << 20) ? lo - (u64{64} << 20) : 0;
			hi += u64{64} << 20;
		}
		else
		{
			lo = 0;
		}
	}

	template <typename T>
	void put(std::vector<char>& out, const T& value)
	{
		const char* p = reinterpret_cast<const char*>(&value);
		out.insert(out.end(), p, p + sizeof(T));
	}

	void put_text(std::vector<char>& out, const char* text, usz size)
	{
		std::vector<char> field(size, 0);
		std::strncpy(field.data(), text, size - 1);
		out.insert(out.end(), field.begin(), field.end());
	}

	// m33: copies [address, address + size) without reading it directly: the kernel reads it for a pipe's write, so code that is
	// gone (a temporary JIT gives its memory back) or not readable gives EFAULT instead of a fault in this thread.
	bool copy_code(u64 address, u64 size, std::vector<char>& out)
	{
		int fds[2];

		if (::pipe(fds) != 0)
		{
			return false;
		}

		std::vector<char> buf(size);
		bool ok = true;

		for (u64 done = 0; done < size && ok;)
		{
			const usz chunk = static_cast<usz>(std::min<u64>(4096, size - done));
			const ssize_t w = ::write(fds[1], reinterpret_cast<const void*>(address + done), chunk);

			if (w <= 0)
			{
				ok = false;
				break;
			}

			usz got = 0;

			while (got < static_cast<usz>(w))
			{
				const ssize_t r = ::read(fds[0], buf.data() + done + got, static_cast<usz>(w) - got);

				if (r <= 0)
				{
					ok = false;
					break;
				}

				got += static_cast<usz>(r);
			}

			done += static_cast<u64>(w);
		}

		::close(fds[0]);
		::close(fds[1]);

		if (ok)
		{
			out.insert(out.end(), buf.begin(), buf.end());
		}

		return ok;
	}

	// m33: the functions the recompilers announced that hold samples, and the code of the hottest (the file's JIT1 and COD1 sections).
	void append_jit(std::vector<char>& out, u32 targets)
	{
		u64 lib_lo = 0;
		u64 lib_hi = 0;
		lib_range(lib_functions(), lib_lo, lib_hi);
		const std::vector<ps5::jitmap::entry> map = ps5::jitmap::snapshot();
		std::vector<u64> hits(map.size(), 0);
		u64 unnamed = 0;
		u64 total = 0;

		// The newest announced function that holds `rip` (the map is sorted by address, equal addresses newest first).
		const auto find = [&map](u64 rip) -> std::ptrdiff_t
		{
			auto it = std::upper_bound(map.begin(), map.end(), rip, [](u64 v, const ps5::jitmap::entry& e) { return v < e.address; });
			std::ptrdiff_t best = -1;
			u64 best_seq = 0;

			for (int k = 0; k < 64 && it != map.begin(); k++)
			{
				--it;

				if (rip < it->address + it->size && it->seq >= best_seq)
				{
					best = it - map.begin();
					best_seq = it->seq;
				}
			}

			return best;
		};

		for (u32 i = 0; i < targets; i++)
		{
			const target& t = g_targets[i];
			const u32 n = t.count.load();

			for (u32 j = 0; j < n; j++)
			{
				const u64 rip = t.samples[j].rip;

				if ((rip >= g_text_start && rip < g_text_end) || (lib_hi && rip >= lib_lo && rip < lib_hi))
				{
					continue;
				}

				total++;

				if (const std::ptrdiff_t at = find(rip); at >= 0)
				{
					hits[static_cast<usz>(at)]++;
				}
				else
				{
					unnamed++;
				}
			}
		}

		std::vector<usz> used;

		for (usz i = 0; i < hits.size(); i++)
		{
			if (hits[i])
			{
				used.push_back(i);
			}
		}

		std::sort(used.begin(), used.end(), [&hits](usz a, usz b) { return hits[a] > hits[b]; });

		out.insert(out.end(), {'J', 'I', 'T', '1'});
		put<u32>(out, static_cast<u32>(used.size()));
		put<u64>(out, ps5::jitmap::count());
		put<u64>(out, ps5::jitmap::dropped());
		put<u64>(out, unnamed);

		for (const usz i : used)
		{
			put<u64>(out, map[i].address);
			put<u64>(out, map[i].size);
			put<u64>(out, hits[i]);
			put_text(out, map[i].name.c_str(), 128);
		}

		// The code of the hottest functions.
		std::vector<char> dumps;
		u32 dumped = 0;
		u32 failed = 0;
		u64 bytes = 0;

		for (const usz i : used)
		{
			if (dumped >= g_options.code_functions || bytes >= (u64{g_options.code_mb} << 20))
			{
				break;
			}

			const u64 size = std::min<u64>(map[i].size, u64{256} << 10);
			std::vector<char> code;

			if (!copy_code(map[i].address, size, code))
			{
				failed++;
				continue;
			}

			put<u64>(dumps, map[i].address);
			put<u32>(dumps, static_cast<u32>(size));
			put<u32>(dumps, 0);
			dumps.insert(dumps.end(), code.begin(), code.end());
			dumped++;
			bytes += size;
		}

		out.insert(out.end(), {'C', 'O', 'D', '1'});
		put<u32>(out, dumped);
		out.insert(out.end(), dumps.begin(), dumps.end());

		ps5::log::info("HOSTPROF", "the recompilers announced %llu function(s) (%llu did not fit the map); %llu sample(s) in their code: %llu in %zu of them, %llu in "
			"none; the code of %u dumped (%llu KiB), %u not readable", static_cast<unsigned long long>(ps5::jitmap::count()),
			static_cast<unsigned long long>(ps5::jitmap::dropped()), static_cast<unsigned long long>(total), static_cast<unsigned long long>(total - unnamed),
			used.size(), static_cast<unsigned long long>(unnamed), dumped, static_cast<unsigned long long>(bytes >> 10), failed);
	}

	bool write_file(const std::string& path, u32 targets)
	{
		const std::vector<lib_function> libs = lib_functions();
		std::vector<char> out;
		out.insert(out.end(), {'R', 'P', 'S', '5', 'H', 'P', 'F', '1'});
		put<u32>(out, 2);
		put<u32>(out, targets);
		put<u64>(out, g_text_start);
		put<u64>(out, g_text_end);
		put<u64>(out, reinterpret_cast<u64>(&_start));
		put<u64>(out, g_tsc_hz);
		put<u32>(out, g_options.period_us);
		put<u32>(out, g_options.seconds);
		put<u32>(out, static_cast<u32>(libs.size()));
		put<u32>(out, 0);

		for (const lib_function& f : libs)
		{
			put_text(out, f.name, 24);
			put<u64>(out, f.address);
		}

		for (u32 i = 0; i < targets; i++)
		{
			const target& t = g_targets[i];
			put_text(out, t.name, 64);
			put_text(out, t.text, 64);
			put<u64>(out, t.affinity);
			put<u64>(out, t.count.load());
			put<u64>(out, t.sent);
			put<u64>(out, t.idle);
			put<u64>(out, t.lost.load());
			put<u64>(out, t.moves);
			put<u32>(out, t.tid);
			put<u32>(out, t.gone ? 1 : 0);
		}

		for (u32 i = 0; i < targets; i++)
		{
			const target& t = g_targets[i];
			const char* p = reinterpret_cast<const char*>(t.samples);
			out.insert(out.end(), p, p + sizeof(sample) * t.count.load());
		}

		append_jit(out, targets);

		std::FILE* f = std::fopen(path.c_str(), "wb");

		if (!f)
		{
			ps5::log::error("HOSTPROF", "%s: cannot write (errno %d)", path.c_str(), errno);
			return false;
		}

		const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
		const bool closed = std::fclose(f) == 0;

		if (!ok || !closed)
		{
			ps5::log::error("HOSTPROF", "%s: the write failed (errno %d)", path.c_str(), errno);
			return false;
		}

		ps5::log::info("HOSTPROF", "%s: %zu bytes (tools/ps5/hostprof.py names the addresses with the unstripped ELF of this build)", path.c_str(), out.size());
		return true;
	}

	double percent(u64 part, u64 whole)
	{
		return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
	}

	ps5::hostprof::thread_summary summarize(const target& t, u64 lib_lo, u64 lib_hi, u64 range_start, u64 range_end)
	{
		ps5::hostprof::thread_summary s;
		s.name = t.name;
		s.samples = t.count.load();
		s.sent = t.sent;
		s.idle = t.idle;
		const u64 late_ticks = g_tsc_hz ? g_tsc_hz / 1'000'000 * c_late_us / 16 : ~u64{0};

		for (u64 i = 0; i < s.samples; i++)
		{
			const sample& x = t.samples[i];
			s.late += x.delay > late_ticks;

			if (x.rip >= g_text_start && x.rip < g_text_end)
			{
				s.in_title++;
			}
			else if (lib_hi && x.rip >= lib_lo && x.rip < lib_hi)
			{
				s.in_libs++;
			}
			else
			{
				s.elsewhere++;
			}

			s.in_range += range_end > range_start && x.rip >= range_start && x.rip < range_end;
		}

		return s;
	}

	void* control_main(void*)
	{
		const u32 n = g_targets_used;

		for (u32 i = 0; i < n; i++)
		{
			target& t = g_targets[i];
			t.sampler_started = pthread_create(&t.sampler, nullptr, sampler_main, &t) == 0;

			if (!t.sampler_started)
			{
				ps5::log::error("HOSTPROF", "the sampler of \"%s\" did not start", t.name);
			}
		}

		const auto deadline = g_started + std::chrono::seconds(g_options.seconds);

		while (!g_stop.load() && std::chrono::steady_clock::now() < deadline)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}

		g_stop.store(true);

		for (u32 i = 0; i < n; i++)
		{
			if (g_targets[i].sampler_started)
			{
				pthread_join(g_targets[i].sampler, nullptr);
				g_targets[i].sampler_started = false;
			}
		}

		// The last signals land; then the handler takes no more samples.
		std::this_thread::sleep_for(std::chrono::milliseconds(5));

		for (u32 i = 0; i < n; i++)
		{
			g_targets[i].handle.store(0);
		}

		g_target_count.store(0);
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_started).count();
		u64 lib_lo = 0;
		u64 lib_hi = 0;
		lib_range(lib_functions(), lib_lo, lib_hi);
		ps5::log::info("HOSTPROF", "profile over after %.1f s (a sample every %u us when the thread ran; the libraries at 0x%llx-0x%llx):", seconds, g_options.period_us,
			static_cast<unsigned long long>(lib_lo), static_cast<unsigned long long>(lib_hi));

		for (u32 i = 0; i < n; i++)
		{
			const target& t = g_targets[i];
			const ps5::hostprof::thread_summary s = summarize(t, lib_lo, lib_hi, 0, 0);
			ps5::log::info("HOSTPROF", "  \"%s\" (CPUs 0x%llx%s): %llu samples of %llu signals, %llu periods idle, %llu late (over %llu us), %u lost%s: title code %.1f%%, "
				"libraries %.1f%%, elsewhere (the recompilers' code) %.1f%%", t.name, static_cast<unsigned long long>(t.affinity), t.moves ? ", moved" : "",
				static_cast<unsigned long long>(s.samples), static_cast<unsigned long long>(s.sent), static_cast<unsigned long long>(s.idle),
				static_cast<unsigned long long>(s.late), static_cast<unsigned long long>(c_late_us), t.lost.load(), t.gone ? ", the thread ended" : "",
				percent(s.in_title, s.samples), percent(s.in_libs, s.samples), percent(s.elsewhere, s.samples));
		}

		write_file(g_path, n);
		ps5::log::flush();
		g_running.store(false);
		return nullptr;
	}

	void join_control_locked()
	{
		if (g_control_started)
		{
			pthread_join(g_control, nullptr);
			g_control_started = false;
		}
	}

	std::string trim(const std::string& text)
	{
		const usz first = text.find_first_not_of(" \t\"'");

		if (first == umax)
		{
			return {};
		}

		const usz last = text.find_last_not_of(" \t\"'");
		return text.substr(first, last - first + 1);
	}

	// The self-test's spinning: in this function only (its first 256 bytes hold the loop).
	[[gnu::noinline]] void spin_for_test(const std::atomic<bool>& quit, std::atomic<u64>& sink)
	{
		u64 x = 1;

		while (!quit.load(std::memory_order_relaxed))
		{
			for (u32 i = 0; i < 1000; i++)
			{
				x = x * 6364136223846793005ull + 1442695040888963407ull;
			}

			sink.store(x, std::memory_order_relaxed);
		}
	}
}

namespace ps5::hostprof
{
	std::vector<std::string> parse_threads(const std::string& text)
	{
		std::vector<std::string> out;
		usz at = 0;

		while (at <= text.size())
		{
			const usz comma = text.find(',', at);
			const std::string part = trim(text.substr(at, comma == umax ? umax : comma - at));

			if (!part.empty())
			{
				out.push_back(part);
			}

			if (comma == umax)
			{
				break;
			}

			at = comma + 1;
		}

		return out;
	}

	bool start(const options& opts, const std::string& path)
	{
		std::lock_guard lock(g_api_mutex);

		if (g_running.load())
		{
			ps5::log::error("HOSTPROF", "a profile is running; this one does not start");
			return false;
		}

		join_control_locked();

		if (!install_handler())
		{
			return false;
		}

		g_text_start = reinterpret_cast<u64>(__rpcs3_ps5_text_start);
		g_text_end = reinterpret_cast<u64>(__rpcs3_ps5_text_end);
#ifndef __FreeBSD__
		if (!g_text_start || !g_text_end)
		{
			g_text_start = reinterpret_cast<u64>(__executable_start);
			g_text_end = reinterpret_cast<u64>(etext);
		}
#endif
		g_tsc_hz = utils::get_tsc_freq();
		g_options = opts;
		g_options.seconds = std::clamp<u32>(g_options.seconds, 1, 600);
		g_options.period_us = std::clamp<u32>(g_options.period_us, 200, 100'000);
		g_options.stall_us = std::min<u32>(g_options.stall_us, 900);
		g_stall_ticks.store(g_tsc_hz / 1'000'000 * g_options.stall_us, std::memory_order_relaxed);
		g_path = path;
		g_targets_used = 0;

		const u64 per_thread = u64{g_options.seconds} * 1'000'000 / g_options.period_us + 64;
		std::string found;

		for (const std::string& text : opts.threads)
		{
			if (g_targets_used == c_max_targets)
			{
				ps5::log::warning("HOSTPROF", "at most %u threads: \"%s\" is not profiled", c_max_targets, text.c_str());
				continue;
			}

			ps5::thread::listed_thread thread;

			if (!ps5::thread::find_thread(text, thread))
			{
				ps5::log::warning("HOSTPROF", "no thread's name holds \"%s\"", text.c_str());
				continue;
			}

			target& t = g_targets[g_targets_used++];
			t.handle.store(0);
			t.sent_tsc.store(0);
			t.capacity = static_cast<u32>(per_thread);
			t.storage = std::make_unique<sample[]>(t.capacity);
			t.samples = t.storage.get();
			t.count.store(0);
			t.lost.store(0);
			t.sent = 0;
			t.idle = 0;
			t.moves = 0;
			t.gone = false;
			t.thread = thread.handle;
			t.affinity = thread.affinity;
			t.tid = thread.tid;
			std::strncpy(t.name, thread.name.c_str(), sizeof(t.name) - 1);
			t.name[sizeof(t.name) - 1] = 0;
			std::strncpy(t.text, text.c_str(), sizeof(t.text) - 1);
			t.text[sizeof(t.text) - 1] = 0;
			stack_bounds(thread.handle, t.stack_lo, t.stack_hi);
			found += fmt::format("%s\"%s\" (CPUs 0x%llx, stack %s)", found.empty() ? "" : ", ", t.name, static_cast<unsigned long long>(t.affinity),
				t.stack_hi ? fmt::format("%u KiB", static_cast<u32>((t.stack_hi - t.stack_lo) >> 10)).c_str() : "not known");
		}

		if (!g_targets_used)
		{
			ps5::log::error("HOSTPROF", "none of the threads asked for is in the program's list: no profile");
			return false;
		}

		// The handler looks at the targets from here on.
		for (u32 i = 0; i < g_targets_used; i++)
		{
			g_targets[i].handle.store(g_targets[i].thread);
		}

		g_target_count.store(g_targets_used, std::memory_order_release);
		g_stop.store(false);
		g_running.store(true);
		g_started = std::chrono::steady_clock::now();
		ps5::log::info("HOSTPROF", "profiling %s for %u s, a sample every %u us; the title's code at 0x%llx-0x%llx, _start at 0x%llx, TSC %llu Hz", found.c_str(),
			g_options.seconds, g_options.period_us, static_cast<unsigned long long>(g_text_start), static_cast<unsigned long long>(g_text_end),
			static_cast<unsigned long long>(reinterpret_cast<u64>(&_start)), static_cast<unsigned long long>(g_tsc_hz));

		if (g_options.stall_us)
		{
			ps5::log::info("HOSTPROF", "Host Profile Stall Us %u: each sample's handler busy-waits that long (the thread loses about %.1f%% of its running time)",
				g_options.stall_us, 100.0 * g_options.stall_us / g_options.period_us);
		}

		if (pthread_create(&g_control, nullptr, control_main, nullptr) != 0)
		{
			ps5::log::error("HOSTPROF", "the profiler's thread did not start");
			g_target_count.store(0);

			for (u32 i = 0; i < g_targets_used; i++)
			{
				g_targets[i].handle.store(0);
			}

			g_running.store(false);
			return false;
		}

		g_control_started = true;
		return true;
	}

	bool running()
	{
		return g_running.load();
	}

	void stop()
	{
		std::lock_guard lock(g_api_mutex);

		if (g_control_started)
		{
			g_stop.store(true);
			join_control_locked();
		}
	}

	std::vector<thread_summary> last_summary(u64 range_start, u64 range_end)
	{
		std::lock_guard lock(g_api_mutex);
		std::vector<thread_summary> out;

		if (g_running.load())
		{
			return out;
		}

		u64 lib_lo = 0;
		u64 lib_hi = 0;
		lib_range(lib_functions(), lib_lo, lib_hi);

		for (u32 i = 0; i < g_targets_used; i++)
		{
			out.push_back(summarize(g_targets[i], lib_lo, lib_hi, range_start, range_end));
		}

		return out;
	}

	test_result selftest(const std::string& path)
	{
		test_result result;
		std::atomic<bool> quit{false};
		std::atomic<u64> sink{0};
		std::atomic<int> spinner_cpu{-1};

		named_thread spinner("Hostprof Spin", [&]()
		{
			// One CPU: the sampler follows the thread there, and its wake-up preempts it.
			const u64 usable = ps5::thread::get_affinity();
			int cpu = 0;

			for (int c : {2, 4, 6, 0, 1, 3})
			{
				if (usable >> c & 1)
				{
					cpu = c;
					break;
				}
			}

			ps5::thread::set_affinity(u64{1} << cpu);
			spinner_cpu.store(cpu);
			spin_for_test(quit, sink);
		});

		named_thread sleeper("Hostprof Sleep", [&]()
		{
			while (!quit.load())
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
		});

		ps5::thread::listed_thread probe;

		for (int i = 0; i < 200 && (spinner_cpu.load() < 0 || !ps5::thread::find_thread("Hostprof Spin", probe) || !ps5::thread::find_thread("Hostprof Sleep", probe)); i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}

		options o;
		o.threads = {"Hostprof Spin", "Hostprof Sleep"};
		o.seconds = 1;
		o.period_us = 1000;
		const bool started = start(o, path);

		for (int i = 0; started && i < 500 && running(); i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}

		stop();
		quit.store(true);
		spinner();
		sleeper();

		if (!started)
		{
			result.text = "the profile did not start";
			return result;
		}

		const u64 fn = reinterpret_cast<u64>(&spin_for_test);
		const std::vector<thread_summary> sums = last_summary(fn, fn + 256);
		const thread_summary* spin = nullptr;
		const thread_summary* sleep = nullptr;

		for (const thread_summary& s : sums)
		{
			if (s.name.find("Hostprof Spin") != umax)
			{
				spin = &s;
			}
			else if (s.name.find("Hostprof Sleep") != umax)
			{
				sleep = &s;
			}
		}

		const bool file_ok = fs::is_file(path) && fs::file(path).size() > 64;
		const bool spin_ok = spin && spin->samples >= 300 && spin->in_range * 10 >= spin->samples * 8;
		const bool sleep_ok = sleep && sleep->samples * 10 <= (spin ? spin->samples : 0) && sleep->idle >= 300;
		result.ok = spin_ok && sleep_ok && file_ok;
		result.text = fmt::format("spinner on CPU %d: %llu samples of %llu signals, %llu in its function, %llu late; sleeper: %llu samples, %llu periods idle; file %s",
			spinner_cpu.load(), spin ? static_cast<unsigned long long>(spin->samples) : 0ull, spin ? static_cast<unsigned long long>(spin->sent) : 0ull,
			spin ? static_cast<unsigned long long>(spin->in_range) : 0ull, spin ? static_cast<unsigned long long>(spin->late) : 0ull,
			sleep ? static_cast<unsigned long long>(sleep->samples) : 0ull, sleep ? static_cast<unsigned long long>(sleep->idle) : 0ull, file_ok ? "written" : "MISSING");
		return result;
	}
}
