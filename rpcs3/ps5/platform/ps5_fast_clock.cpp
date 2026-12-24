// RPCS3-PS5 (m61): "Fast Clock" (ps5_fast_clock.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/platform/ps5_fast_clock.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#include <x86intrin.h>

#ifdef RPCS3_PS5_HOST
// The host harness links without --wrap: the kernel's clock is the system's.
namespace
{
	int real_clock_gettime(clockid_t id, timespec* ts)
	{
		return ::clock_gettime(id, ts);
	}
}
#else
#include "ps5/platform/ps5_sce.h"

extern "C" int __real_clock_gettime(clockid_t id, struct timespec* ts);

namespace
{
	int real_clock_gettime(clockid_t id, timespec* ts)
	{
		return __real_clock_gettime(id, ts);
	}
}
#endif

namespace
{
	using u64 = std::uint64_t;
	using s64 = std::int64_t;

	// What the fast clock counts from: at TSC `tsc` it read `ns`; the kernel's clock read `kernel_ns` then (the same, unless the fast
	// clock was ahead and kept its own); `mult` is ns per tick in 24.40 fixed point.
	struct anchor
	{
		u64 tsc;
		u64 ns;
		u64 kernel_ns;
		u64 mult;
		double tsc_hz;
	};

	// Anchors are written in a ring (by set() and check(), under s_mutex) and read without a lock: a reader holds one for nanoseconds,
	// and an anchor is rewritten only 256 anchors later (at one check every 10 s, 40 minutes).
	std::array<anchor, 256> s_anchors{};
	std::atomic<const anchor*> s_anchor{nullptr};
	std::atomic<bool> s_on{false};
	std::mutex s_mutex;
	unsigned s_next = 0;

	// After the fast clock is turned off: the kernel's clock may be behind what the fast clock last said, so CLOCK_MONOTONIC answers no less
	// than this until the kernel's passes it (0: no floor).
	std::atomic<u64> s_floor_ns{0};

	// The TSC, read after every earlier instruction has completed (RDTSCP, or LFENCE and RDTSC where the CPU has no RDTSCP): a time stamp
	// another thread published and this thread loaded is then never later than the clock this thread reads next, as with the kernel's call.
	const bool s_rdtscp = []()
	{
		unsigned a = 0, b = 0, c = 0, d = 0;
		__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0u));
		return (d >> 27) & 1;
	}();

	inline u64 tsc_now()
	{
		if (s_rdtscp) [[likely]]
		{
			unsigned aux;
			return __rdtscp(&aux);
		}

		_mm_lfence();
		return __rdtsc();
	}

	u64 kernel_ns()
	{
		timespec ts{};
		real_clock_gettime(CLOCK_MONOTONIC, &ts);
		return static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);
	}

	// The kernel's clock and the TSC at the same moment: the closest of 16 reads between two TSC reads.
	void sample(u64& tsc, u64& ns)
	{
		u64 best = ~0ull;

		for (int i = 0; i < 16; i++)
		{
			const u64 a = tsc_now();
			const u64 k = kernel_ns();
			const u64 b = tsc_now();

			if (b - a < best)
			{
				best = b - a;
				tsc = a + (b - a) / 2;
				ns = k;
			}
		}
	}

	u64 mult_of(double tsc_hz)
	{
		return static_cast<u64>(1e9 * static_cast<double>(1ull << 40) / tsc_hz);
	}

	u64 ns_at(const anchor* a, u64 tsc)
	{
		if (tsc <= a->tsc)
		{
			return a->ns;
		}

		return a->ns + static_cast<u64>((static_cast<unsigned __int128>(tsc - a->tsc) * a->mult) >> 40);
	}

	// Under s_mutex.
	const anchor* publish(const anchor& v)
	{
		anchor& slot = s_anchors[s_next++ % s_anchors.size()];
		slot = v;
		s_anchor.store(&slot, std::memory_order_release);
		return &slot;
	}

	// The TSC's rate: the console's word for it; the host harness measures it against the kernel's clock (50 ms).
	double tsc_rate()
	{
#ifdef RPCS3_PS5_HOST
		u64 t0 = 0, k0 = 0, t1 = 0, k1 = 0;
		sample(t0, k0);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		sample(t1, k1);
		return k1 > k0 ? static_cast<double>(t1 - t0) * 1e9 / static_cast<double>(k1 - k0) : 0.0;
#else
		return static_cast<double>(sceKernelGetTscFrequency());
#endif
	}

	// Under s_mutex: the first anchor.
	const anchor* first_anchor()
	{
		if (const anchor* a = s_anchor.load(std::memory_order_acquire))
		{
			return a;
		}

		const double hz = tsc_rate();

		if (hz <= 0)
		{
			return nullptr;
		}

		anchor v{};
		sample(v.tsc, v.ns);
		v.kernel_ns = v.ns;
		v.tsc_hz = hz;
		v.mult = mult_of(hz);
		return publish(v);
	}

	u64 s_checks = 0;
	s64 s_worst_drift = 0;

	// The fast clock now: the TSC read against the anchor in force after it was read (an anchor published meanwhile is used instead, so a
	// thread never computes a time from an anchor older than its TSC read).
	u64 fast_ns(const anchor* a)
	{
		u64 t = tsc_now();
		_mm_lfence();

		for (const anchor* b; (b = s_anchor.load(std::memory_order_acquire)) != a;)
		{
			a = b;
			t = tsc_now();
			_mm_lfence();
		}

		return ns_at(a, t);
	}

	void to_timespec(u64 ns, timespec* ts)
	{
		ts->tv_sec = static_cast<time_t>(ns / 1'000'000'000ull);
		ts->tv_nsec = static_cast<long>(ns % 1'000'000'000ull);
	}
}

extern "C" int __wrap_clock_gettime(clockid_t id, struct timespec* ts)
{
	if (id == CLOCK_MONOTONIC && ts) [[likely]]
	{
		if (s_on.load(std::memory_order_acquire)) [[likely]]
		{
			if (const anchor* a = s_anchor.load(std::memory_order_acquire))
			{
				to_timespec(fast_ns(a), ts);
				return 0;
			}
		}
		else if (const u64 floor = s_floor_ns.load(std::memory_order_relaxed)) [[unlikely]]
		{
			// Just turned off: the kernel's clock, but never less than the fast clock's last word.
			const int r = real_clock_gettime(id, ts);

			if (r == 0)
			{
				const u64 k = static_cast<u64>(ts->tv_sec) * 1'000'000'000ull + static_cast<u64>(ts->tv_nsec);

				if (k < floor)
				{
					to_timespec(floor, ts);
				}
				else
				{
					u64 expected = floor;
					s_floor_ns.compare_exchange_strong(expected, 0, std::memory_order_relaxed);
				}
			}

			return r;
		}
	}

	return real_clock_gettime(id, ts);
}

namespace ps5::fastclock
{
	void set(bool on)
	{
		std::lock_guard lock(s_mutex);

		if (on == s_on.load(std::memory_order_relaxed))
		{
			return;
		}

		if (on)
		{
			// A fresh anchor at the kernel's clock now (never below a floor the last switch-off left), with the best rate known: an older
			// anchor's line is not extrapolated over the time the fast clock was off.
			const anchor* old = s_anchor.load(std::memory_order_acquire);
			const double hz = old ? old->tsc_hz : tsc_rate();

			if (hz <= 0)
			{
				return;
			}

			anchor v{};
			sample(v.tsc, v.kernel_ns);
			v.ns = std::max(v.kernel_ns, s_floor_ns.load(std::memory_order_relaxed));
			v.tsc_hz = hz;
			v.mult = mult_of(hz);
			publish(v);
			s_on.store(true, std::memory_order_release);
			s_floor_ns.store(0, std::memory_order_relaxed);
			return;
		}

		// Back to the kernel's clock, which may be behind what the fast clock said last: until it passes that (with 200 us for a reader caught
		// between its check of the switch and its TSC read), CLOCK_MONOTONIC answers no less.
		s_on.store(false, std::memory_order_release);

		if (const anchor* a = s_anchor.load(std::memory_order_acquire))
		{
			s_floor_ns.store(ns_at(a, tsc_now()) + 200'000, std::memory_order_relaxed);
		}
	}

	bool on()
	{
		return s_on.load(std::memory_order_relaxed);
	}

	int kernel_clock_gettime(clockid_t id, timespec* ts)
	{
		return real_clock_gettime(id, ts);
	}

	u64 now_ns()
	{
		const anchor* a = s_anchor.load(std::memory_order_acquire);

		if (!a)
		{
			std::lock_guard lock(s_mutex);
			a = first_anchor();
		}

		return a ? fast_ns(a) : kernel_ns();
	}

	std::string check()
	{
		if (!on())
		{
			return {};
		}

		std::lock_guard lock(s_mutex);
		const anchor* a = s_anchor.load(std::memory_order_acquire);

		if (!a)
		{
			return {};
		}

		u64 t = 0, k = 0;
		sample(t, k);
		const u64 ours = ns_at(a, t);
		const s64 drift = static_cast<s64>(ours - k);
		const double seconds = static_cast<double>(k - a->kernel_ns) / 1e9;
		s_checks++;

		if (std::abs(drift) > std::abs(s_worst_drift))
		{
			s_worst_drift = drift;
		}

		char text[256];
		std::snprintf(text, sizeof(text), "fast clock %+.1f us from the kernel's after %.1f s (TSC %.4f MHz)", static_cast<double>(drift) / 1000.0, seconds,
			a->tsc_hz / 1e6);

		// Over 5 s or more the two clocks give the TSC's rate as the kernel counts it. The anchor then moves (it never goes back): forward to
		// the kernel's clock when that is ahead; when the fast clock is ahead it keeps its value and runs slower for a while (by at most
		// 50 ppm, enough to give up a lead of up to 500 us in the next 10 s), so the lead does not build up from one check to the next.
		if (seconds >= 5.0 && (std::abs(drift) > 20'000 || seconds >= 60.0))
		{
			double hz = static_cast<double>(t - a->tsc) * 1e9 / static_cast<double>(k - a->kernel_ns);

			// A rate off by more than 0.1% is a bad sample (a preempted read), not the TSC: keep the old one.
			if (std::abs(hz / a->tsc_hz - 1.0) > 0.001)
			{
				hz = a->tsc_hz;
			}

			const double run_hz = drift > 0 ? hz * (1.0 + std::min(static_cast<double>(drift) / 10e9, 50e-6)) : hz;

			// Anchored at the TSC read just before it is published, at or above the old line there.
			anchor v{};
			v.tsc = tsc_now();
			v.kernel_ns = k + static_cast<u64>(static_cast<double>(v.tsc - t) * 1e9 / hz);
			v.ns = std::max(v.kernel_ns, ns_at(a, v.tsc));
			v.tsc_hz = hz;
			v.mult = mult_of(run_hz);
			publish(v);
			std::snprintf(text + std::char_traits<char>::length(text), sizeof(text) - std::char_traits<char>::length(text), "; anchor moved%s",
				drift > 0 ? " (the fast clock runs slower until the lead is gone)" : "");
		}

		return text;
	}

	test_result selftest()
	{
		test_result r;
		const bool was_on = on();
		set(true);

		if (!s_anchor.load(std::memory_order_acquire))
		{
			r.text = "no TSC rate: the fast clock cannot start";
			set(was_on);
			return r;
		}

		// The fast clock against the kernel's: a fast read between two kernel reads, 2000 times; the difference from the kernel reads'
		// midpoint, less half their gap.
		double worst_us = 0;

		for (int i = 0; i < 2000; i++)
		{
			const u64 k1 = kernel_ns();
			timespec ts{};
			__wrap_clock_gettime(CLOCK_MONOTONIC, &ts);
			const u64 k2 = kernel_ns();
			const u64 f = static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);
			const double mid = (static_cast<double>(k1) + static_cast<double>(k2)) / 2.0;
			const double off = std::max(0.0, std::abs(static_cast<double>(f) - mid) - static_cast<double>(k2 - k1) / 2.0);
			worst_us = std::max(worst_us, off / 1000.0);
		}

		// Steps back: two threads read it 500,000 times each; each publishes its last read, and the other's next read may not be
		// earlier than a value published before it read.
		std::atomic<u64> published[2]{};
		std::atomic<u64> back{0};

		const auto reader = [&](int self)
		{
			u64 last = 0;

			for (int i = 0; i < 500'000; i++)
			{
				const u64 other = published[self ^ 1].load(std::memory_order_acquire);
				timespec ts{};
				__wrap_clock_gettime(CLOCK_MONOTONIC, &ts);
				const u64 v = static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);

				if (v < last || v < other)
				{
					back.fetch_add(1, std::memory_order_relaxed);
				}

				last = v;
				published[self].store(v, std::memory_order_release);
			}
		};

		std::thread t1(reader, 0), t2(reader, 1);
		t1.join();
		t2.join();

		// Switched off and on 200 times while two threads read it: no step back either (the floor a switch-off leaves, the fresh anchor of
		// a switch-on).
		std::atomic<bool> stop{false};
		std::atomic<u64> back_toggle{0};
		std::atomic<u64> toggle_reads{0};

		const auto toggle_reader = [&]()
		{
			u64 last = 0, reads = 0;

			while (!stop.load(std::memory_order_relaxed))
			{
				timespec ts{};
				__wrap_clock_gettime(CLOCK_MONOTONIC, &ts);
				const u64 v = static_cast<u64>(ts.tv_sec) * 1'000'000'000ull + static_cast<u64>(ts.tv_nsec);

				if (v < last)
				{
					back_toggle.fetch_add(1, std::memory_order_relaxed);
				}

				last = v;
				reads++;
			}

			toggle_reads.fetch_add(reads, std::memory_order_relaxed);
		};

		std::thread t3(toggle_reader), t4(toggle_reader);

		for (int i = 0; i < 200; i++)
		{
			set(i % 2 != 0);
			std::this_thread::sleep_for(std::chrono::microseconds(500));
		}

		set(true);
		stop = true;
		t3.join();
		t4.join();

		// What a read costs: the fast clock, and the kernel's.
		constexpr int reads = 200'000;
		timespec ts{};
		u64 sink = 0;
		const u64 k0 = kernel_ns();

		for (int i = 0; i < reads; i++)
		{
			__wrap_clock_gettime(CLOCK_MONOTONIC, &ts);
			sink += static_cast<u64>(ts.tv_nsec);
		}

		const u64 k1 = kernel_ns();
		const double fast_read_ns = static_cast<double>(k1 - k0) / reads;
		const u64 k2 = kernel_ns();

		for (int i = 0; i < reads / 10; i++)
		{
			real_clock_gettime(CLOCK_MONOTONIC, &ts);
			sink += static_cast<u64>(ts.tv_nsec);
		}

		const double kernel_ns_each = static_cast<double>(kernel_ns() - k2) / (reads / 10);

		const std::string drift = check();
		set(was_on);

		r.ok = worst_us < 100.0 && back.load() == 0 && back_toggle.load() == 0;
		char text[512];
		std::snprintf(text, sizeof(text), "a read %.1f ns (the kernel's %.1f ns); at most %.2f us from the kernel's clock in 2000 reads; %llu step(s) back in "
			"1,000,000 reads on 2 threads, %llu in %llu reads while it was switched off and on 200 times; %s%s", fast_read_ns, kernel_ns_each, worst_us,
			static_cast<unsigned long long>(back.load()), static_cast<unsigned long long>(back_toggle.load()), static_cast<unsigned long long>(toggle_reads.load()),
			drift.c_str(), sink == 1 ? " " : "");
		r.text = text;
		return r;
	}
}
