// RPCS3-PS5 (m59): the environment probe (ps5_env_probe.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_env_probe.h"
#include "ps5/platform/ps5_fast_clock.h"

#include "ps5/threading/ps5_thread.h"
#include "util/sysinfo.hpp"
#include "util/tsc.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <mutex>
#include <thread>
#include <vector>

#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

namespace ps5::envprobe
{
	namespace
	{
		double s_tsc_per_ns = 0;

		void calibrate()
		{
			if (const u64 f = utils::get_tsc_freq())
			{
				s_tsc_per_ns = static_cast<double>(f) / 1e9;
				return;
			}

			const auto t0 = std::chrono::steady_clock::now();
			const u64 c0 = utils::get_tsc();
			while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(20)) {}
			const u64 c1 = utils::get_tsc();
			s_tsc_per_ns = static_cast<double>(c1 - c0) / std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
		}

		double ns_of(u64 ticks)
		{
			return s_tsc_per_ns > 0 ? static_cast<double>(ticks) / s_tsc_per_ns : 0.0;
		}

		struct stats
		{
			double median = 0, p90 = 0, longest = 0;
		};

		stats summarize(std::vector<double>& v)
		{
			stats s;

			if (v.empty())
			{
				return s;
			}

			std::sort(v.begin(), v.end());
			s.median = v[v.size() / 2];
			s.p90 = v[std::min(v.size() - 1, v.size() * 9 / 10)];
			s.longest = v.back();
			return s;
		}

		// `rounds` calls of `fn`, each timed alone (for calls of a microsecond or more), less the cost of the two TSC reads.
		template <typename F>
		stats each(unsigned rounds, double tsc_cost, F&& fn)
		{
			std::vector<double> v;
			v.reserve(rounds);

			for (unsigned i = 0; i < rounds; i++)
			{
				const u64 a = utils::get_tsc();
				fn();
				const u64 b = utils::get_tsc();
				v.push_back(std::max(0.0, ns_of(b - a) - tsc_cost));
			}

			return summarize(v);
		}

		// Batches of 256 calls (for calls of a few ns), each batch's mean.
		template <typename F>
		stats batched(unsigned rounds, F&& fn)
		{
			std::vector<double> v;
			const unsigned batches = std::max(4u, rounds / 256);
			v.reserve(batches);

			for (unsigned i = 0; i < batches; i++)
			{
				const u64 a = utils::get_tsc();

				for (unsigned k = 0; k < 256; k++)
				{
					fn();
				}

				v.push_back(ns_of(utils::get_tsc() - a) / 256.0);
			}

			return summarize(v);
		}

		std::string line(const char* what, const stats& s)
		{
			return fmt::format("%s: %.0f ns median, %.0f (90%%), %.0f (longest)", what, s.median, s.p90, s.longest);
		}

		// One cache line bounced between this thread (on cpu_a) and another (on cpu_b): the round trip's half, `rounds` times.
		stats bounce(int cpu_a, int cpu_b, unsigned rounds)
		{
			alignas(64) static std::atomic<u32> token{0};
			token = 0;
			std::atomic<bool> ready{false};
			const u64 old_mask = ps5::thread::get_affinity();

			std::thread other([&]()
			{
				ps5::thread::set_affinity(u64{1} << cpu_b);
				ready = true;

				for (u32 i = 0; i < rounds; i++)
				{
					while (token.load(std::memory_order_acquire) != 2 * i + 1) {}
					token.store(2 * i + 2, std::memory_order_release);
				}
			});

			ps5::thread::set_affinity(u64{1} << cpu_a);

			while (!ready) {}

			std::vector<double> v;
			v.reserve(rounds);

			for (u32 i = 0; i < rounds; i++)
			{
				const u64 a = utils::get_tsc();
				token.store(2 * i + 1, std::memory_order_release);
				while (token.load(std::memory_order_acquire) != 2 * i + 2) {}
				v.push_back(ns_of(utils::get_tsc() - a) / 2.0);
			}

			other.join();
			ps5::thread::set_affinity(old_mask);
			return summarize(v);
		}
	}

	result run(unsigned rounds)
	{
		rounds = std::clamp(rounds, 100u, 100000u);
		result r;
		calibrate();

		// The TSC read itself (subtracted from the single-call timings).
		u64 sink = 0;
		const stats tsc = batched(rounds * 16, [&]() { sink += utils::get_tsc(); });
		r.lines.push_back(line("a TSC read", tsc) + fmt::format(" (TSC %.1f MHz)", s_tsc_per_ns * 1000.0));
		const double tsc_cost = tsc.median;

		timespec ts{};
		// The kernel's clock whatever ps5.yml's "Fast Clock" says (m61), and the fast clock's read beside it.
		const stats mono = each(rounds, tsc_cost, [&]() { ps5::fastclock::kernel_clock_gettime(CLOCK_MONOTONIC, &ts); });
		r.lines.push_back(line("clock_gettime(CLOCK_MONOTONIC), the kernel's", mono));
		sink += ps5::fastclock::now_ns(); // the anchor is taken here, not in the first batch
		const stats fast = batched(rounds * 4, [&]() { sink += ps5::fastclock::now_ns(); });
		r.lines.push_back(line("the fast clock's CLOCK_MONOTONIC (TSC; ps5.yml Fast Clock)", fast));
		const stats cpuclk = each(rounds, tsc_cost, [&]() { clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts); });
		r.lines.push_back(line("clock_gettime(CLOCK_THREAD_CPUTIME_ID)", cpuclk));
		const stats pid = each(rounds, tsc_cost, [&]() { sink += static_cast<u64>(getpid()); });
		r.lines.push_back(line("getpid", pid));
		const stats yield = each(rounds, tsc_cost, [&]() { sched_yield(); });
		r.lines.push_back(line("sched_yield", yield));
		const stats nap = each(std::max(100u, rounds / 4), tsc_cost, [&]() { timespec z{0, 0}; nanosleep(&z, nullptr); });
		r.lines.push_back(line("nanosleep(0)", nap));

		std::mutex m;
		const stats mutex = batched(rounds * 4, [&]() { m.lock(); m.unlock(); });
		r.lines.push_back(line("an uncontended mutex (lock and unlock)", mutex));

		// mprotect of one 16 KiB page, read-write to read-only and back (one call timed each way).
		stats protect{};
		constexpr usz page = 16384;
		void* const area = mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (area != MAP_FAILED)
		{
			u8* const p = reinterpret_cast<u8*>((reinterpret_cast<uptr>(area) + page - 1) & ~(page - 1));
			p[0] = 1;
			bool ro = false;
			protect = each(std::max(100u, rounds / 4), tsc_cost, [&]()
			{
				mprotect(p, page, ro ? (PROT_READ | PROT_WRITE) : PROT_READ);
				ro = !ro;
			});

			mprotect(p, page, PROT_READ | PROT_WRITE);
			munmap(area, page * 2);
			r.lines.push_back(line("mprotect of a 16 KiB page", protect));
		}
		else
		{
			r.lines.push_back("mprotect of a 16 KiB page: mmap failed");
		}

		// A cache line between two threads: one core's two threads, two cores of the first CCX, the two CCXs.
		const u64 mask = ps5::thread::get_affinity();
		const unsigned bounces = std::max(200u, rounds / 4);
		std::string bounce_text;

		struct pair_
		{
			const char* name;
			int a, b;
		};

		for (const pair_& pr : {pair_{"one core's two threads (CPUs 2, 3)", 2, 3}, pair_{"two cores of one CCX (CPUs 2, 4)", 2, 4}, pair_{"two CCXs (CPUs 2, 10)", 2, 10}})
		{
			if (!(mask & (u64{1} << pr.a)) || !(mask & (u64{1} << pr.b)))
			{
				r.lines.push_back(fmt::format("a cache line between %s: not allowed here (mask 0x%llx)", pr.name, static_cast<unsigned long long>(mask)));
				continue;
			}

			const stats b = bounce(pr.a, pr.b, bounces);
			r.lines.push_back(line(fmt::format("a cache line between %s, one way", pr.name).c_str(), b));
			bounce_text += fmt::format("%s%.0f", bounce_text.empty() ? "" : "/", b.median);
		}

		// Copy bandwidth beyond the L3: 16 MiB, five times (the first run warms the pages).
		constexpr usz copy_size = 16u << 20;
		std::vector<u8> src(copy_size, 1), dst(copy_size, 0);
		std::memcpy(dst.data(), src.data(), copy_size);
		double best_gbs = 0;

		for (int i = 0; i < 5; i++)
		{
			src[static_cast<usz>(i) * 4096] = static_cast<u8>(i + 2); // a different source each time
			const u64 a = utils::get_tsc();
			std::memcpy(dst.data(), src.data(), copy_size);
			// The copy's result counts as read: the compiler may not drop or shorten it.
			__asm__ volatile("" : : "r"(dst.data()), "r"(src.data()) : "memory");
			const double ns = ns_of(utils::get_tsc() - a);
			best_gbs = std::max(best_gbs, ns > 0 ? static_cast<double>(copy_size) / ns : 0.0);
		}

		r.lines.push_back(fmt::format("memcpy of 16 MiB: %.1f GB/s (best of 5)%s", best_gbs, dst[copy_size / 2] == 1 && sink != 1 ? "" : " (?)"));

		r.ok = true;
		r.summary = fmt::format("getpid %.2f us, clock_gettime %.2f us (fast clock %.0f ns), thread clock %.2f us, yield %.2f us, mprotect %.2f us, mutex %.0f ns, "
			"line SMT/CCX/cross %s ns, memcpy %.1f GB/s", pid.median / 1000.0, mono.median / 1000.0, fast.median, cpuclk.median / 1000.0, yield.median / 1000.0,
			protect.median / 1000.0, mutex.median, bounce_text.empty() ? "-" : bounce_text.c_str(), best_gbs);
		return r;
	}
}
