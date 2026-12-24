// RPCS3-PS5: how precisely the console sleeps for a short time (boot.txt "sleep-probe"). See ps5_sleep_probe.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_sleep_probe.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/threading/ps5_thread.h"

#include "Utilities/Thread.h"
#include "util/asm.hpp"
#include "util/atomic.hpp"
#include "util/sysinfo.hpp"
#include "util/tsc.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sched.h>
#include <time.h>
#include <unistd.h>

#ifndef RPCS3_PS5_HOST
#include <sys/types.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#endif

namespace
{
	constexpr u64 c_lengths[] = {20, 50, 100, 200, 500, 1000, 2000, 5000};

	// One way of sleeping: sleeps for about `us` microseconds, answers 0 or the error the call gave.
	struct way
	{
		std::string name;
		std::function<int(u64 us)> sleep;
		bool loaded = false; // measured again while most CPUs are busy
	};

	struct figures
	{
		double median = 0.0;
		double p90 = 0.0;
		double most = 0.0;
		u32 errors = 0;
		int first_error = 0;
	};

	double s_tsc_per_us = 0.0;

	double now_us()
	{
		if (s_tsc_per_us > 0.0)
		{
			return static_cast<double>(utils::get_tsc()) / s_tsc_per_us;
		}

		return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1000.0;
	}

	figures measure(const way& w, u64 us, u32 count)
	{
		figures f;
		std::vector<double> took;
		took.reserve(count);

		for (u32 i = 0; i < count; i++)
		{
			const double start = now_us();
			const int err = w.sleep(us);
			const double end = now_us();

			if (err)
			{
				if (!f.errors)
				{
					f.first_error = err;
				}

				f.errors++;
			}

			took.push_back(end - start);
		}

		std::sort(took.begin(), took.end());
		f.median = took[took.size() / 2];
		f.p90 = took[std::min<usz>(took.size() - 1, took.size() * 9 / 10)];
		f.most = took.back();
		return f;
	}

	std::string describe(const std::string& name, const std::vector<std::pair<u64, figures>>& rows)
	{
		std::string text = name + ":";
		u32 errors = 0;
		int first_error = 0;

		for (usz i = 0; i < rows.size(); i++)
		{
			const auto& [us, f] = rows[i];
			text += fmt::format("%s %llu us %.0f/%.0f/%.0f", i ? "," : "", static_cast<unsigned long long>(us), f.median, f.p90, f.most);

			if (f.errors && !errors)
			{
				first_error = f.first_error;
			}

			errors += f.errors;
		}

		text += " (median/90%/longest, us)";

		if (errors)
		{
			text += fmt::format("; %u call(s) failed, the first with 0x%x", errors, static_cast<unsigned>(first_error));
		}

		return text;
	}

#ifndef RPCS3_PS5_HOST
	std::string sysctl_int(const char* name)
	{
		int value = 0;
		size_t size = sizeof(value);

		if (::sysctlbyname(name, &value, &size, nullptr, 0) != 0)
		{
			return fmt::format("%s ? (errno %d)", name, errno);
		}

		return fmt::format("%s %d", name, value);
	}

	std::string sysctl_text(const char* name)
	{
		char value[128]{};
		size_t size = sizeof(value) - 1;

		if (::sysctlbyname(name, value, &size, nullptr, 0) != 0)
		{
			return fmt::format("%s ? (errno %d)", name, errno);
		}

		return fmt::format("%s '%s'", name, value);
	}
#endif

	// What the kernel says about its clock and scheduler, and the resolution clock_getres() gives.
	std::string clock_facts()
	{
		std::string text;
		timespec res{};

		if (::clock_getres(CLOCK_MONOTONIC, &res) == 0)
		{
			text += fmt::format("clock_getres(MONOTONIC) %lld ns", static_cast<long long>(res.tv_sec) * 1'000'000'000ll + res.tv_nsec);
		}
		else
		{
			text += fmt::format("clock_getres(MONOTONIC) failed (errno %d)", errno);
		}

		text += fmt::format("; sysconf(_SC_CLK_TCK) %ld", ::sysconf(_SC_CLK_TCK));

#ifndef RPCS3_PS5_HOST
		clockinfo info{};
		size_t size = sizeof(info);

		if (::sysctlbyname("kern.clockrate", &info, &size, nullptr, 0) == 0)
		{
			text += fmt::format("; kern.clockrate: hz %d, tick %d us, stathz %d, profhz %d", info.hz, info.tick, info.stathz, info.profhz);
		}
		else
		{
			text += fmt::format("; kern.clockrate ? (errno %d)", errno);
		}

		for (const char* name : {"kern.hz", "kern.eventtimer.periodic", "kern.eventtimer.idletick", "kern.timecounter.alloweddeviation",
			"kern.sched.quantum", "kern.sched.slice", "kern.sched.preempt_thresh"})
		{
			text += "; " + sysctl_int(name);
		}

		for (const char* name : {"kern.eventtimer.timer", "kern.timecounter.hardware", "kern.sched.name"})
		{
			text += "; " + sysctl_text(name);
		}
#else
		text += "; (the host harness: no kernel facts)";
#endif

		return text;
	}

	struct probe_state
	{
		std::vector<way> ways;
		std::vector<std::string> lines;
		std::string summary;
		u32 working = 0;
	};

	void run_probe(probe_state& state, unsigned rounds)
	{
		const u32 short_count = rounds;
		const u32 long_count = std::max(3u, rounds / 2);

		// The ways of sleeping. The condition variable's is what RPCS3's atomic waits used on the console up to TB15.2
		// (rpcs3/util/atomic.cpp, USE_STD); since TB15.3 they wait in _umtx_op (USE_FUTEX, Utilities/sync.h), which the
		// "thread_ctrl::wait_on" line measures: every lv2 timed wait and thread_ctrl::wait_for ends in it.
		std::mutex cv_mutex;
		std::condition_variable cv;
		atomic_t<u32> never_changes{0};

		sce_kernel_equeue queue = nullptr;
		const int32_t queue_made = sceKernelCreateEqueue(&queue, "RPCS3 sleep probe");

		auto& ways = state.ways;
		ways.push_back({"nanosleep", [](u64 us)
		{
			timespec ts{static_cast<time_t>(us / 1'000'000), static_cast<long>(us % 1'000'000 * 1000)};
			return ::nanosleep(&ts, nullptr) == 0 ? 0 : errno;
		}, true});
		ways.push_back({"usleep", [](u64 us) { return ::usleep(static_cast<useconds_t>(us)) == 0 ? 0 : errno; }});
		ways.push_back({"sceKernelUsleep", [](u64 us) { return sceKernelUsleep(static_cast<uint32_t>(us)); }, true});
		ways.push_back({"sceKernelNanosleep", [](u64 us)
		{
			const sce_kernel_timespec ts{static_cast<int64_t>(us / 1'000'000), static_cast<int64_t>(us % 1'000'000 * 1000)};
			return sceKernelNanosleep(&ts, nullptr);
		}});
		ways.push_back({"std::this_thread::sleep_for", [](u64 us) { std::this_thread::sleep_for(std::chrono::microseconds(us)); return 0; }});
		ways.push_back({"condition_variable::wait_for", [&](u64 us)
		{
			std::unique_lock lock(cv_mutex);
			cv.wait_for(lock, std::chrono::microseconds(us));
			return 0;
		}, true});
		ways.push_back({"thread_ctrl::wait_for (cellAudio's)", [](u64 us) { thread_ctrl::wait_for(us); return 0; }, true});
		ways.push_back({"thread_ctrl::wait_on (lv2's timed waits)", [&](u64 us) { thread_ctrl::wait_on(never_changes, 0, us); return 0; }});

		if (queue_made == 0)
		{
			ways.push_back({"equeue HR timer", [queue](u64 us)
			{
				sce_kernel_timespec ts{static_cast<int64_t>(us / 1'000'000), static_cast<int64_t>(us % 1'000'000 * 1000)};

				if (const int32_t err = sceKernelAddHRTimerEvent(queue, 1, &ts, nullptr))
				{
					return static_cast<int>(err);
				}

				// Bounded (50 ms over the time asked): a timer that never fires must not hold the probe.
				sce_kernel_event event{};
				int out = 0;
				uint32_t limit = static_cast<uint32_t>(us + 50'000);
				const int32_t err = sceKernelWaitEqueue(queue, &event, 1, &out, &limit);
				return err ? static_cast<int>(err) : (out == 1 ? 0 : -1);
			}, true});
			ways.push_back({"equeue wait timeout", [queue](u64 us)
			{
				sce_kernel_event event{};
				int out = 0;
				uint32_t timeout = static_cast<uint32_t>(us);
				const int32_t err = sceKernelWaitEqueue(queue, &event, 1, &out, &timeout);
				return err == static_cast<int32_t>(0x8002003cu) ? 0 : (err ? static_cast<int>(err) : -1);
			}});
		}
		else
		{
			state.lines.push_back(fmt::format("sceKernelCreateEqueue failed with 0x%x: no equeue timers measured", static_cast<unsigned>(queue_made)));
		}

#ifndef RPCS3_PS5_HOST
		const int kq = ::kqueue();

		if (kq >= 0)
		{
			ways.push_back({"kevent EVFILT_TIMER (us)", [kq](u64 us)
			{
				struct kevent change;
				struct kevent event;
				EV_SET(&change, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS, static_cast<intptr_t>(us), nullptr);
				// Bounded (50 ms over): a kernel that read the time in milliseconds would otherwise hold the probe for minutes.
				timespec limit{0, static_cast<long>((us + 50'000) * 1000)};
				const int n = ::kevent(kq, &change, 1, &event, 1, &limit);

				if (n == 0)
				{
					// Timed out: the timer is still armed; take it off so that the next round starts clean.
					struct kevent remove;
					EV_SET(&remove, 1, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
					::kevent(kq, &remove, 1, nullptr, 0, nullptr);
					return ETIMEDOUT;
				}

				return n == 1 ? 0 : (n < 0 ? errno : -1);
			}});
			ways.push_back({"kevent timeout", [kq](u64 us)
			{
				struct kevent event;
				timespec ts{static_cast<time_t>(us / 1'000'000), static_cast<long>(us % 1'000'000 * 1000)};
				const int n = ::kevent(kq, nullptr, 0, &event, 1, &ts);
				return n == 0 ? 0 : (n < 0 ? errno : -1);
			}});
		}
		else
		{
			state.lines.push_back(fmt::format("kqueue() failed (errno %d): no kevent timers measured", errno));
		}
#endif

		// Idle.
		for (const way& w : ways)
		{
			std::vector<std::pair<u64, figures>> rows;
			u32 errors = 0;

			for (const u64 us : c_lengths)
			{
				rows.emplace_back(us, measure(w, us, us >= 1000 ? long_count : short_count));
				errors += rows.back().second.errors;
			}

			if (errors < rows.size() * short_count / 2)
			{
				state.working++;
			}

			state.lines.push_back(describe(w.name, rows));

			// The one number most of the story is in: what a sleep of 100 us takes.
			for (const auto& [us, f] : rows)
			{
				if (us == 100)
				{
					state.summary += fmt::format("%s%s %.0f", state.summary.empty() ? "" : ", ", w.name.c_str(), f.median);
				}
			}
		}

		// What a yield costs: RPCS3's lv2 spins with it (or with MWAITX) through every sleep under its quantum.
		{
			constexpr u32 yields = 2000;
			const double start = now_us();

			for (u32 i = 0; i < yields; i++)
			{
				std::this_thread::yield();
			}

			const double each = (now_us() - start) / yields;
			state.lines.push_back(fmt::format("a yield (sched_yield) takes %.2f us; RPCS3's lv2 spins through sleeps under 500 us with %s (has_appropriate_um_wait %s, "
				"MWAITX %s, WAITPKG %s, %u threads)", each, utils::has_appropriate_um_wait() ? "MWAITX/TPAUSE" : "yields",
				utils::has_appropriate_um_wait() ? "yes" : "no", utils::has_waitx() ? "yes" : "no", utils::has_waitpkg() ? "yes" : "no",
				utils::get_thread_count()));
		}

		// Loaded: most CPUs spin, as in GTA IV's city (8 to 9 cores busy).
		{
			const int hardware = static_cast<int>(std::thread::hardware_concurrency());
			const int busy_count = std::clamp(hardware - 3, 1, 10);
			std::atomic<bool> stop{false};
			std::vector<std::thread> busy;

			for (int i = 0; i < busy_count; i++)
			{
				busy.emplace_back([&stop]()
				{
					while (!stop.load(std::memory_order_relaxed))
					{
						utils::busy_wait(300);
					}
				});
			}

			for (const way& w : ways)
			{
				if (!w.loaded)
				{
					continue;
				}

				std::vector<std::pair<u64, figures>> rows;

				for (const u64 us : {u64{100}, u64{1000}})
				{
					rows.emplace_back(us, measure(w, us, short_count));
				}

				state.lines.push_back(describe(fmt::format("with %d CPUs busy: %s", busy_count, w.name), rows));
			}

			stop = true;

			for (std::thread& t : busy)
			{
				t.join();
			}
		}

		if (queue_made == 0)
		{
			sceKernelDeleteEqueue(queue);
		}

#ifndef RPCS3_PS5_HOST
		if (kq >= 0)
		{
			::close(kq);
		}
#endif
	}
}

namespace ps5::timing
{
	probe_result sleep_probe(unsigned rounds)
	{
		rounds = std::clamp(rounds, 5u, 200u);

		if (const u64 freq = utils::get_tsc_freq())
		{
			s_tsc_per_us = static_cast<double>(freq) / 1e6;
		}

		ps5::log::info("SLEEP", "sleep-probe: %u sleeps of each length from 20 us to 5 ms (half as many from 1 ms), each way of sleeping idle, then some "
			"with most CPUs busy; the TSC runs at %.3f MHz", rounds, s_tsc_per_us);
		ps5::log::info("SLEEP", "the clock: %s", clock_facts().c_str());

		probe_state state;
		const double start = now_us();

		named_thread worker("Sleep Probe", [&]()
		{
			run_probe(state, rounds);
		});

		worker();

		for (const std::string& line : state.lines)
		{
			ps5::log::info("SLEEP", "%s", line.c_str());
		}

		probe_result result;
		result.ok = state.working > 0;
		result.text = fmt::format("%u of %zu ways of sleeping worked, %.1f s; a sleep of 100 us took (median, us): %s", state.working, state.ways.size(),
			(now_us() - start) / 1e6, state.summary.c_str());
		return result;
	}
}

namespace
{
	// m29: one way of handing a token over: the waiting side and the waking side.
	enum class wake_way
	{
		rpcs3_atomic,
		condvar,
		spin,
	};

	const char* wake_way_name(wake_way way)
	{
		switch (way)
		{
		case wake_way::rpcs3_atomic: return "RPCS3 atomic wait";
		case wake_way::condvar: return "condition variable";
		case wake_way::spin: return "spin";
		}

		return "?";
	}

	struct wake_channel
	{
		atomic_t<u32> token{0}; // 0: the pinger's turn is over, waiting for the ponger; the pinger writes odd numbers, the ponger even ones
		std::mutex mutex;
		std::condition_variable cv;
	};

	// Waits until channel.token == want, the given way.
	void wake_wait(wake_channel& c, wake_way way, u32 want)
	{
		switch (way)
		{
		case wake_way::rpcs3_atomic:
			for (u32 v = c.token.load(); v != want; v = c.token.load())
			{
				c.token.wait(v);
			}
			return;
		case wake_way::condvar:
		{
			std::unique_lock lock(c.mutex);
			c.cv.wait(lock, [&] { return c.token.load() == want; });
			return;
		}
		case wake_way::spin:
			while (c.token.load() != want)
			{
				utils::pause();
			}
			return;
		}
	}

	void wake_set(wake_channel& c, wake_way way, u32 value)
	{
		switch (way)
		{
		case wake_way::rpcs3_atomic:
			c.token.store(value);
			c.token.notify_one();
			return;
		case wake_way::condvar:
		{
			{
				std::lock_guard lock(c.mutex);
				c.token.store(value);
			}

			c.cv.notify_one();
			return;
		}
		case wake_way::spin:
			c.token.store(value);
			return;
		}
	}

	// One measurement: `rounds` round trips between the calling thread (pinned to cpu_a) and a new thread (pinned to cpu_b). Returns the
	// one-way hand-off times in us, sorted.
	std::vector<double> wake_measure(wake_way way, int cpu_a, int cpu_b, unsigned rounds)
	{
		wake_channel c;
		const double tsc_us = static_cast<double>(utils::get_tsc_freq()) / 1e6;
		std::vector<double> times;
		times.reserve(rounds);
		const u64 old_mask = ps5::thread::get_affinity();
		ps5::thread::set_affinity(u64{1} << cpu_a);

		std::thread pong([&]()
		{
			ps5::thread::set_affinity(u64{1} << cpu_b);

			for (u32 i = 0; i < rounds; i++)
			{
				wake_wait(c, way, 2 * i + 1);
				wake_set(c, way, 2 * i + 2);
			}
		});

		std::this_thread::sleep_for(std::chrono::milliseconds(2)); // the ponger is waiting

		for (u32 i = 0; i < rounds; i++)
		{
			const u64 t0 = utils::get_tsc();
			wake_set(c, way, 2 * i + 1);
			wake_wait(c, way, 2 * i + 2);
			const u64 t1 = utils::get_tsc();
			times.push_back(static_cast<double>(t1 - t0) / tsc_us / 2.0);

			if (way != wake_way::spin && (i & 15) == 15)
			{
				std::this_thread::sleep_for(std::chrono::microseconds(200)); // let the other side really fall asleep now and then
			}
		}

		pong.join();
		ps5::thread::set_affinity(old_mask);
		std::sort(times.begin(), times.end());
		return times;
	}
}

namespace ps5::timing
{
	probe_result wake_probe(unsigned rounds)
	{
		rounds = std::clamp(rounds, 100u, 20000u);
		probe_result result;
		std::string summary;

		struct pair_
		{
			const char* name;
			int a, b;
		};

		const pair_ pairs[] = {{"two cores (CPU 0 and 2)", 0, 2}, {"one core's two threads (CPU 0 and 1)", 0, 1}};

		// In a thread of RPCS3's kind, as the sleep probe (RPCS3's atomic wait is at home there).
		named_thread worker("Wake Probe", [&]()
		{
			for (const pair_& pr : pairs)
			{
				for (wake_way way : {wake_way::rpcs3_atomic, wake_way::condvar, wake_way::spin})
				{
					const std::vector<double> t = wake_measure(way, pr.a, pr.b, rounds);

					if (t.empty())
					{
						continue;
					}

					const double med = t[t.size() / 2];
					const double p90 = t[t.size() * 9 / 10];
					const double worst = t.back();
					ps5::log::info("WAKE", "%s, %s: a hand-off took %.1f us (median), %.1f (90%%), %.1f (longest), %u rounds", wake_way_name(way), pr.name, med, p90, worst, rounds);
					summary += fmt::format("%s%s/%s %.1f us", summary.empty() ? "" : ", ", wake_way_name(way), pr.a + 1 == pr.b ? "SMT" : "cores", med);
				}
			}
		});

		worker();

		result.ok = !summary.empty();
		result.text = "median hand-off: " + summary;
		return result;
	}
}
