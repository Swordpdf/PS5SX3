// RPCS3-PS5: thread placement on the console, and a list of the program's threads (see ps5_thread.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_thread.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"
#ifndef RPCS3_PS5_HOST
#include "ps5/platform/runtime/threads/ps5_thread_stacks.h"
#endif

#include <pthread.h>
#include <signal.h> // pthread_kill (m31, signal_listed)
#include <strings.h> // strcasecmp (pin_rule_matches)
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <map>
#include <vector>

#include <x86intrin.h>

#ifdef __FreeBSD__
#include <pthread_np.h>
#include <sched.h>
#else
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace ps5::thread
{
	std::uint64_t get_affinity()
	{
		std::uint64_t mask = 0;

		if (const int r = scePthreadGetaffinity(pthread_self(), &mask); r != 0)
		{
			ps5::log::error("THREAD", "scePthreadGetaffinity failed: 0x%08x", static_cast<unsigned>(r));
			return 0;
		}

		return mask;
	}

	bool set_affinity(std::uint64_t mask)
	{
		if (const int r = scePthreadSetaffinity(pthread_self(), mask); r != 0)
		{
			ps5::log::error("THREAD", "scePthreadSetaffinity(0x%llx) failed: 0x%08x", static_cast<unsigned long long>(mask), static_cast<unsigned>(r));
			return false;
		}

		return true;
	}

	namespace
	{
		// The list: a fixed table of plain data behind one lock, so that it works from the first thread of the program on (before any
		// constructor of this file has run) and after the last destructor: nothing here is constructed or destroyed (a std::mutex would
		// be, and a thread that ends while the program exits would lock a destroyed one).
		constexpr unsigned c_max_threads = 1024;

		struct slot
		{
			bool used;
			std::uint64_t id;
			std::uintptr_t handle; // the pthread_t (a pointer on the console, an integer in the host harness)
			char name[64];         // m24: 64, not the OS's 32: "SPU[0x2000100] PrimaryCellSpursKernel2" whole, for "Thread CPUs" rules applied later
			std::uint32_t tid;     // the kernel's ID of the thread (pthread_getthreadid_np; gettid in the host harness), 0 while not known
			std::int32_t start_priority; // its priority when it started (the console's scale), -1 if not read
			std::int8_t asked;     // what RPCS3 last asked for it with thread_ctrl::set_native_priority: +1, 0 or -1
			std::uint8_t spread;   // m28: the CPU "SPU Placement: Spread" gave this SPU thread, plus one (0: none)
		};

		pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
		slot g_slots[c_max_threads];
		std::uint64_t g_next_id = 0;
		std::uint64_t g_ended_us = 0;
		std::uint64_t g_ended_count = 0;
		std::uint64_t g_dropped = 0;

		struct lock
		{
			lock() { pthread_mutex_lock(&g_mutex); }
			~lock() { pthread_mutex_unlock(&g_mutex); }
			lock(const lock&) = delete;
			lock& operator=(const lock&) = delete;
		};

		// A pthread_t is a pointer on the console and an integer in the host harness: templates, so that the branch that does not apply is
		// not compiled.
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
		T handle_of(std::uintptr_t bits)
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

		std::uintptr_t handle_bits(pthread_t thread)
		{
			return bits_of<pthread_t>(thread);
		}

		pthread_t handle_from_bits(std::uintptr_t bits)
		{
			return handle_of<pthread_t>(bits);
		}

		slot* find_locked(std::uintptr_t handle)
		{
			for (slot& s : g_slots)
			{
				if (s.used && s.handle == handle)
				{
					return &s;
				}
			}

			return nullptr;
		}

		// The calling thread's CPU time so far, microseconds; false if the clock cannot be read.
		bool own_cpu_us(std::uint64_t& us)
		{
			timespec ts{};

			if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
			{
				return false;
			}

			us = static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec) / 1000;
			return true;
		}

		// The calling thread's ID in the kernel.
		std::uint32_t own_tid()
		{
#ifdef __FreeBSD__
			return static_cast<std::uint32_t>(pthread_getthreadid_np());
#else
			return static_cast<std::uint32_t>(::syscall(SYS_gettid));
#endif
		}

		// A thread's priority on the console's scale (256 the highest, 767 the lowest; a new thread gets 700), or -1.
		int priority_of(pthread_t thread)
		{
			int priority = -1;
			return scePthreadGetprio(thread, &priority) == 0 ? priority : -1;
		}

		// The CPU time a thread of the list has used so far. On the console by the kernel's clock of that thread: FreeBSD's
		// clock_getcpuclockid2(tid, CPUCLOCK_WHICH_TID) names it CPUCLOCK_BIT | tid, and clock_gettime reads it (kern_time.c, get_cputime()).
		// The console's pthread_getcpuclockid is no use: it answers CLOCK_THREAD_CPUTIME_ID, the clock of the thread that asks, whatever
		// thread it is asked about (up to m12 every thread in the profiler's list read the profiler's own 0.06 cores). In the host harness
		// Linux's pthread_getcpuclockid is right.
		constexpr std::uint32_t c_cpuclock_bit = 0x80000000u;

		bool read_cpu_ns(const slot& s, std::uint64_t& ns)
		{
			timespec ts{};
#ifdef RPCS3_PS5_HOST
			clockid_t clock{};

			if (pthread_getcpuclockid(handle_from_bits(s.handle), &clock) != 0 || clock_gettime(clock, &ts) != 0)
			{
				return false;
			}
#else
			if (!s.tid || clock_gettime(static_cast<clockid_t>(c_cpuclock_bit | s.tid), &ts) != 0)
			{
				return false;
			}
#endif
			ns = static_cast<std::uint64_t>(ts.tv_sec) * 1'000'000'000ull + static_cast<std::uint64_t>(ts.tv_nsec);
			return true;
		}

		slot* add_locked(std::uintptr_t handle)
		{
			if (slot* const known = find_locked(handle))
			{
				return known;
			}

			for (slot& s : g_slots)
			{
				if (!s.used)
				{
					s.used = true;
					s.id = ++g_next_id;
					s.handle = handle;
					s.name[0] = 0;
					s.tid = 0;
					s.start_priority = -1;
					s.asked = 0;
					s.spread = 0;
					return &s;
				}
			}

			g_dropped++;
			return nullptr;
		}

		void copy_name(slot& s, const char* name)
		{
			std::strncpy(s.name, name, sizeof(s.name) - 1);
			s.name[sizeof(s.name) - 1] = 0;
		}
	}

	void note_started(const char* name)
	{
		const std::uint32_t tid = own_tid();
		const int priority = priority_of(pthread_self());
		const lock guard;

		if (slot* const s = add_locked(handle_bits(pthread_self())))
		{
			s->tid = tid;

			if (s->start_priority < 0)
			{
				s->start_priority = priority;
			}

			if (name && name[0])
			{
				copy_name(*s, name);
			}
		}
	}

	namespace
	{
		std::mutex g_pin_mutex;
		std::vector<pin_rule> g_pin_rules;
		std::uint64_t g_pin_default = 0;
		std::uint64_t g_pin_usable = 0;
		std::atomic<bool> g_pin_any{false};
		std::vector<int> g_spread; // m28: "SPU Placement: Spread": the CPUs SPU threads get, one each, in this order (empty: off)

		// A CPU of g_spread that no living SPU thread holds (the first of those), or -1 (m73g: also when every one is held). Called with
		// the list's lock held.
		//
		// m73g: two SPU threads never share a CPU of the spread. Each is held to its one CPU, and an SPU thread waiting for another one
		// spins: inFamous (7 SPU threads, 6 CPUs with Spread Main) froze when its seventh, RADT5, put on CPU 0 with CellSpursKernel0, was
		// preempted inside a memory access (a range lock held) and CellSpursKernel0 then waited for that access to end without ever
		// giving the CPU up (vm::writer_lock's wait); the other SPU threads and the PPU threads waited for CellSpursKernel0, all spinning
		// (the hang watch's snapshot of 2026-10-07: RADT5 0 ms of CPU and no answer to the signal, every other one ~1000 ms). An SPU
		// thread past the spread's CPUs gets the other threads' CPUs instead, where the scheduler can move it.
		int pick_spread_cpu_locked(const std::vector<int>& cpus)
		{
			int best = -1;
			unsigned best_count = ~0u;

			for (int cpu : cpus)
			{
				unsigned count = 0;

				for (const slot& s : g_slots)
				{
					if (s.used && s.spread == cpu + 1)
					{
						count++;
					}
				}

				if (count < best_count)
				{
					best = cpu;
					best_count = count;
				}
			}

			return best_count == 0 ? best : -1;
		}
	}

	bool pin_rule_matches(const char* name, const std::string& match)
	{
		if (!name || match.empty())
		{
			return false;
		}

		if (std::strstr(name, match.c_str()))
		{
			return true;
		}

		// TB15.3: "Worker" (the Title Steps ps5-defaults.yml ships since TB1 for GTA IV and CoD MW2, and testers' own ps5.yml copied them)
		// was meant for the compile workers, "the compilers anywhere" (docs/PS5_GTA4_PERFORMANCE.md), but those name themselves "RSX.W1"
		// to "RSX.W16" (shader pipelines), "SPUW.N" (SPU LLVM) and "PPUW.1.N" (PPU LLVM): only the boot-time "SPU Worker N" / "SPRX Worker"
		// pre-compilers contain the word, and they are gone by the 60 s step. A tester's step report (TB15.2, God of War: Ascension) showed
		// only main_thread moved and the 16 RSX.W threads on Other Threads CPUs 0xaa (4 CPUs): the seconds with 8+ new pipelines fell from
		// 20.0 to 17.0 fps. So the word "Worker" (any case) also names those three groups, and every existing rule keeps working.
		if (strcasecmp(match.c_str(), "Worker") == 0)
		{
			return std::strncmp(name, "RSX.W", 5) == 0 || std::strncmp(name, "SPUW.", 5) == 0 || std::strncmp(name, "PPUW.", 5) == 0;
		}

		return false;
	}

	int dedicated_core_cpu(std::uint64_t usable)
	{
		if (usable >> 12 & 1)
		{
			return 12;
		}

		for (int cpu = 63; cpu >= 0; cpu--)
		{
			if (usable >> cpu & 1)
			{
				return cpu;
			}
		}

		return -1;
	}

	void plan_dedicated_core(std::vector<pin_rule>& rules, std::uint64_t& default_mask, std::uint64_t usable, int cpu)
	{
		if (cpu < 0 || cpu > 63)
		{
			return;
		}

		const std::uint64_t bit = std::uint64_t{1} << cpu;
		const std::uint64_t rest = (usable ? usable : 0x1fff) & ~bit;
		std::vector<pin_rule> out;
		out.push_back({"main_thread", bit});

		for (pin_rule& rule : rules)
		{
			if (rule.match == "main_thread")
			{
				continue;
			}

			const std::uint64_t mask = rule.mask & ~bit;
			out.push_back({std::move(rule.match), mask ? mask : rest});
		}

		rules = std::move(out);
		default_mask = default_mask & ~bit ? default_mask & ~bit : rest;
	}

	void note_made(std::uintptr_t handle)
	{
		if (!g_pin_any.load(std::memory_order_relaxed))
		{
			return;
		}

		const std::uint64_t own = get_affinity();

		if (!own || (own & (own - 1)))
		{
			return; // (more than one CPU: the new thread finds a free one)
		}

		std::uint64_t others = 0;

		{
			std::lock_guard guard(g_pin_mutex);
			others = (g_pin_default ? g_pin_default : g_pin_usable) & ~own;
		}

		// Only while it still has its maker's one CPU: else it ran already, named itself and went to its own.
		const pthread_t thread = handle_from_bits(handle);
		std::uint64_t now = 0;

		if (others && scePthreadGetaffinity(thread, &now) == 0 && now == own)
		{
			scePthreadSetaffinity(thread, others);
		}
	}

	namespace
	{
		// From the first placement on, the runtime's pthread_create calls note_made (the host harness has the system's).
		void watch_new_threads()
		{
#ifndef RPCS3_PS5_HOST
			ps5_thread_stacks_set_made_hook([](pthread_t thread) { note_made(handle_bits(thread)); });
#endif
		}
	}

	void set_spu_spread(std::vector<int> cpus)
	{
		watch_new_threads();
		std::lock_guard guard(g_pin_mutex);
		g_spread = std::move(cpus);
		g_pin_any = !g_pin_rules.empty() || g_pin_default != 0 || !g_spread.empty();
	}

	void set_pin_rules(std::vector<pin_rule> rules, std::uint64_t default_mask, std::uint64_t usable)
	{
		watch_new_threads();
		std::lock_guard guard(g_pin_mutex);
		g_pin_rules = std::move(rules);
		g_pin_default = default_mask;

		if (usable)
		{
			g_pin_usable = usable;
		}

		g_pin_any = !g_pin_rules.empty() || default_mask != 0 || !g_spread.empty();
	}

	std::string reapply_pins()
	{
		std::vector<pin_rule> rules;
		std::uint64_t fallback = 0;
		std::vector<int> spread;

		{
			std::lock_guard guard(g_pin_mutex);
			rules = g_pin_rules;
			fallback = g_pin_default ? g_pin_default : g_pin_usable;
			spread = g_spread;
		}

		unsigned moved = 0;
		unsigned failed = 0;
		unsigned kept = 0;
		std::string ruled;
		char buf[96];

		const lock guard;

		// m30: with the spread on, the SPU threads that no rule names get their CPUs again, by group: the biggest group of SPU threads
		// first (the name after "] " without its last digits, e.g. "PrimaryCellSpursKernel"), each group's threads by name, on the
		// spread's CPUs in order. The busiest group (GTA IV's five-SPU SPURS) so lands on the first cores, the first CCX, and a lone
		// thread of another group (its audio SPURS) after it: what h17 placed by hand (2026-10-01).
		if (!spread.empty())
		{
			struct spu_ref
			{
				std::string group;
				std::string name;
				slot* s;
			};

			std::vector<spu_ref> spus;

			for (slot& s : g_slots)
			{
				if (!s.used || std::strncmp(s.name, "SPU[", 4) != 0)
				{
					continue;
				}

				bool named_by_rule = false;

				for (const pin_rule& rule : rules)
				{
					if (pin_rule_matches(s.name, rule.match))
					{
						named_by_rule = true;
						break;
					}
				}

				if (named_by_rule)
				{
					continue;
				}

				std::string name = s.name;
				const auto space = name.find("] ");
				std::string group = space == std::string::npos ? name : name.substr(space + 2);

				while (!group.empty() && group.back() >= '0' && group.back() <= '9')
				{
					group.pop_back();
				}

				spus.push_back({std::move(group), std::move(name), &s});
			}

			std::map<std::string, unsigned> sizes;

			for (const spu_ref& r : spus)
			{
				sizes[r.group]++;
			}

			std::sort(spus.begin(), spus.end(), [&](const spu_ref& a, const spu_ref& b)
			{
				if (sizes[a.group] != sizes[b.group])
				{
					return sizes[a.group] > sizes[b.group];
				}

				return a.group != b.group ? a.group < b.group : a.name < b.name;
			});

			// m73g: past the spread's CPUs, none (pick_spread_cpu_locked)
			for (std::size_t i = 0; i < spus.size(); i++)
			{
				spus[i].s->spread = static_cast<std::uint8_t>(i < spread.size() ? spread[i] + 1 : 0);
			}
		}

		for (slot& s : g_slots)
		{
			if (!s.used || !s.name[0])
			{
				continue;
			}

			std::uint64_t mask = fallback;
			const pin_rule* matched = nullptr;

			for (const pin_rule& rule : rules)
			{
				if (pin_rule_matches(s.name, rule.match))
				{
					mask = rule.mask;
					matched = &rule;
					break;
				}
			}

			// m28: an SPU thread no rule names keeps the CPU the spread gave it (or gets one now); off: it goes back with the others.
			// m73g: one past the spread's CPUs gets none and stays with the others (the fallback).
			if (!matched && !spread.empty() && std::strncmp(s.name, "SPU[", 4) == 0)
			{
				if (!s.spread)
				{
					const int cpu = pick_spread_cpu_locked(spread);
					s.spread = static_cast<std::uint8_t>(cpu + 1);
				}

				if (s.spread)
				{
					mask = std::uint64_t{1} << (s.spread - 1);
				}
			}
			else if (spread.empty())
			{
				s.spread = 0;
			}

			if (!mask)
			{
				continue;
			}

			std::uint64_t now = 0;
			const pthread_t thread = handle_from_bits(s.handle);

			if (scePthreadGetaffinity(thread, &now) == 0 && now == mask)
			{
				kept++;
				continue;
			}

			if (scePthreadSetaffinity(thread, mask) == 0)
			{
				moved++;

				if (matched)
				{
					std::snprintf(buf, sizeof(buf), "%s\"%s\" to 0x%llx", ruled.empty() ? "" : ", ", s.name, static_cast<unsigned long long>(mask));
					ruled += buf;
				}
			}
			else
			{
				failed++;
			}
		}

		std::snprintf(buf, sizeof(buf), "%u thread(s) moved, %u already there, %u refused; the others' CPUs 0x%llx", moved, kept, failed, static_cast<unsigned long long>(fallback));
		return ruled.empty() ? std::string(buf) : std::string(buf) + "; " + ruled;
	}

	void note_name(const char* name)
	{
		if (!name)
		{
			return;
		}

		{
			const lock guard;

			if (slot* const s = find_locked(handle_bits(pthread_self())))
			{
				copy_name(*s, name);
			}
		}

		if (!g_pin_any.load(std::memory_order_relaxed))
		{
			return;
		}

		std::uint64_t mask = 0;
		std::uint64_t others = 0; // m73g: the other threads' CPUs
		const char* why = nullptr;
		std::vector<int> spread;

		{
			std::lock_guard guard(g_pin_mutex);
			mask = g_pin_default;
			others = g_pin_default ? g_pin_default : g_pin_usable;
			spread = g_spread;

			for (const pin_rule& rule : g_pin_rules)
			{
				if (pin_rule_matches(name, rule.match))
				{
					mask = rule.mask;
					why = rule.match.c_str();
					break;
				}
			}
		}

		// m28: "SPU Placement: Spread": an SPU thread that no rule names gets the CPU of g_spread that the fewest SPU threads hold.
		if (!why && !spread.empty() && std::strncmp(name, "SPU[", 4) == 0)
		{
			const lock guard;

			if (slot* const s = find_locked(handle_bits(pthread_self())))
			{
				if (!s->spread)
				{
					s->spread = static_cast<std::uint8_t>(pick_spread_cpu_locked(spread) + 1);
				}

				if (s->spread)
				{
					mask = std::uint64_t{1} << (s->spread - 1);
					why = "SPU Placement: Spread";
				}
				else
				{
					// m73g: every CPU of the spread is held: the other threads' CPUs (not the creating thread's, which may be one CPU)
					mask = others;
					why = "SPU Placement: Spread, every CPU of it held: with the other threads";
				}
			}
		}

		if (mask && get_affinity() != mask && set_affinity(mask) && why)
		{
			ps5::log::info("THREAD", "\"%s\" moved to CPUs 0x%llx (the rule \"%s\")", name, static_cast<unsigned long long>(mask), why);
		}
	}

	namespace
	{
		std::atomic<std::uint64_t> g_topology_sink{0};

		// Work that the two hardware threads of a core share badly: eight independent chains of multiplications (one multiplier per core),
		// until the TSC passes `until`. Returns how many rounds it did.
		std::uint64_t multiply_until(std::uint64_t until)
		{
			std::uint64_t a[8] = {1, 2, 3, 4, 5, 6, 7, 8};
			std::uint64_t rounds = 0;

			while (__rdtsc() < until)
			{
				for (int i = 0; i < 64; i++)
				{
					for (auto& v : a)
					{
						v = v * 6364136223846793005ull + 1442695040888963407ull;
					}
				}

				rounds++;
			}

			g_topology_sink += a[0] ^ a[1] ^ a[2] ^ a[3] ^ a[4] ^ a[5] ^ a[6] ^ a[7];
			return rounds;
		}

		// Rounds a thread on `cpu` does in `ticks`, alone (other < 0) or while a thread on `other` does the same work.
		std::uint64_t time_pair(int cpu, int other, std::uint64_t ticks)
		{
			std::atomic<int> ready{0};
			std::atomic<std::uint64_t> start{0};
			std::uint64_t measured = 0;

			const auto worker = [&](int where, bool timed)
			{
				set_affinity(1ull << where);
				ready++;

				while (!start.load())
				{
				}

				const std::uint64_t rounds = multiply_until(start.load() + ticks);

				if (timed)
				{
					measured = rounds;
				}
			};

			std::thread a(worker, cpu, true);
			std::thread b;
			int expected = 1;

			if (other >= 0)
			{
				b = std::thread(worker, other, false);
				expected = 2;
			}

			while (ready.load() < expected)
			{
				std::this_thread::yield();
			}

			// A little time for both to reach their CPUs, then go.
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			start = __rdtsc() + 20000;

			a.join();

			if (b.joinable())
			{
				b.join();
			}

			return measured;
		}
	}

	topology probe_topology(std::uint64_t usable)
	{
		topology t;
		t.sibling.assign(64, -1);

		// 20 ms of TSC ticks (the console's TSC runs at 1.596 GHz; the harness's at its own rate: the ratios are what count).
		const std::uint64_t ticks = sceKernelGetTscFrequency() / 50;

		if (!(usable & 1) || !ticks)
		{
			t.text = "CPU 0 is not usable, or no TSC frequency: no topology";
			return t;
		}

		const std::uint64_t alone = std::max<std::uint64_t>(1, time_pair(0, -1, ticks));
		int best = -1;
		double best_ratio = 2.0;
		char buf[64];
		t.text = "beside CPU 0, its work ran at:";

		for (int cpu = 1; cpu < 64; cpu++)
		{
			if (!(usable >> cpu & 1))
			{
				continue;
			}

			const double ratio = static_cast<double>(time_pair(0, cpu, ticks)) / static_cast<double>(alone);
			std::snprintf(buf, sizeof(buf), " %d %.0f%%", cpu, ratio * 100.0);
			t.text += buf;

			if (ratio < best_ratio)
			{
				best_ratio = ratio;
				best = cpu;
			}
		}

		if (best < 0 || best_ratio > 0.8)
		{
			t.text += "; no CPU slows it down much: no hardware thread pairs found";
			return t;
		}

		// The numbering, from CPU 0's sibling, checked on CPU 2.
		const bool adjacent = best == 1;
		const bool plus8 = best == 8;

		if (!adjacent && !plus8)
		{
			t.sibling[0] = best;
			t.sibling[best] = 0;
			std::snprintf(buf, sizeof(buf), "; CPU 0's sibling is %d (no known numbering)", best);
			t.text += buf;
			t.ok = true;
			return t;
		}

		const auto sibling_of = [&](int cpu) { return adjacent ? (cpu ^ 1) : ((cpu + 8) % 16); };
		const int check = sibling_of(2);
		const int other = adjacent ? 4 : 3;
		double check_ratio = 1.0;
		double other_ratio = 1.0;

		if ((usable >> 2 & 1) && (usable >> check & 1) && (usable >> other & 1))
		{
			const std::uint64_t alone2 = std::max<std::uint64_t>(1, time_pair(2, -1, ticks));
			check_ratio = static_cast<double>(time_pair(2, check, ticks)) / static_cast<double>(alone2);
			other_ratio = static_cast<double>(time_pair(2, other, ticks)) / static_cast<double>(alone2);
		}

		std::snprintf(buf, sizeof(buf), "; CPU 2 beside %d %.0f%%, beside %d %.0f%%", check, check_ratio * 100.0, other, other_ratio * 100.0);
		t.text += buf;

		if (check_ratio > 0.8 || other_ratio < 0.8)
		{
			t.text += ": the numbering does not hold beyond CPU 0";
			t.sibling[0] = best;
			t.sibling[best] = 0;
			t.ok = true;
			return t;
		}

		for (int cpu = 0; cpu < 16; cpu++)
		{
			t.sibling[cpu] = sibling_of(cpu);
		}

		t.text += adjacent ? "; hardware thread pairs are adjacent CPUs (0-1, 2-3, ...)" : "; hardware thread pairs are n and n+8";
		t.ok = true;
		return t;
	}

	void note_ending()
	{
		const lock guard;

		if (slot* const s = find_locked(handle_bits(pthread_self())))
		{
			std::uint64_t us = 0;

			if (own_cpu_us(us))
			{
				g_ended_us += us;
			}

			g_ended_count++;
			s->used = false;
		}
	}

	std::vector<thread_info> list_threads(std::uint64_t* ended_us, std::uint64_t* ended_count)
	{
		std::vector<thread_info> out;
		out.reserve(128); // before the lock: no allocation while the threads wait to start or end
		const lock guard;

		// The main thread was not made by pthread_create: it is the one that asks.
		if (slot* const self = add_locked(handle_bits(pthread_self())); self && !self->tid)
		{
			self->tid = own_tid();
		}

		for (const slot& s : g_slots)
		{
			if (!s.used)
			{
				continue;
			}

			thread_info t;
			t.id = s.id;
			t.tid = s.tid;
			std::memcpy(t.name, s.name, sizeof(t.name));

			// With the lock held: every thread in the list is alive (note_ending() waits for the lock before a thread ends).
			if (std::uint64_t ns = 0; read_cpu_ns(s, ns))
			{
				t.cpu_us = ns / 1000;
				t.cpu_known = true;
			}

			const pthread_t thread = handle_from_bits(s.handle);
			t.priority = priority_of(thread);

			if (std::uint64_t mask = 0; scePthreadGetaffinity(thread, &mask) == 0)
			{
				t.affinity = mask;
			}

			out.push_back(t);
		}

		std::sort(out.begin(), out.end(), [](const thread_info& a, const thread_info& b) { return a.id < b.id; });

		if (ended_us)
		{
			*ended_us = g_ended_us;
		}

		if (ended_count)
		{
			*ended_count = g_ended_count;
		}

		return out;
	}

	std::uint64_t dropped_threads()
	{
		const lock guard;
		return g_dropped;
	}

	bool thread_cpu_ns(std::uint64_t handle, std::uint64_t& ns)
	{
		const lock guard;

		if (const slot* const s = find_locked(static_cast<std::uintptr_t>(handle)))
		{
			return read_cpu_ns(*s, ns);
		}

		return false;
	}

	bool find_thread(const std::string& text, listed_thread& out)
	{
		if (text.empty())
		{
			return false;
		}

		const lock guard;
		const slot* found = nullptr;

		// The oldest of the threads whose name holds the text (the list's slots are reused, so their order is not the threads' order).
		for (const slot& s : g_slots)
		{
			if (s.used && s.name[0] && std::strstr(s.name, text.c_str()) && (!found || s.id < found->id))
			{
				found = &s;
			}
		}

		if (!found)
		{
			return false;
		}

		out.handle = found->handle;
		out.tid = found->tid;
		out.name = found->name;
		out.affinity = 0;

		if (std::uint64_t mask = 0; scePthreadGetaffinity(handle_from_bits(found->handle), &mask) == 0)
		{
			out.affinity = mask;
		}

		return true;
	}

	std::size_t list_handles(handle_entry* out, std::size_t max)
	{
		const lock guard;
		std::size_t n = 0;

		for (const slot& s : g_slots)
		{
			if (s.used && n < max)
			{
				out[n].handle = s.handle;
				out[n].id = s.id;
				out[n].tid = s.tid;
				std::memcpy(out[n].name, s.name, sizeof(out[n].name));
				out[n].name[sizeof(out[n].name) - 1] = '\0';
				n++;
			}
		}

		return n;
	}

	std::uint64_t affinity_of(std::uintptr_t handle)
	{
		const lock guard;

		if (find_locked(handle))
		{
			if (std::uint64_t mask = 0; scePthreadGetaffinity(handle_from_bits(handle), &mask) == 0)
			{
				return mask;
			}
		}

		return 0;
	}

	bool signal_listed(std::uintptr_t handle, int sig)
	{
		// Under the list's lock: a thread leaves the list (note_ending, which takes the lock) before it ends, so a thread found here has
		// not ended, and its pthread_t names it and no other.
		const lock guard;
		return find_locked(handle) && pthread_kill(handle_from_bits(handle), sig) == 0;
	}

	std::string check_cpu_clocks()
	{
		char buf[400];

		// The calling thread: its clock read by its ID, between two readings of its own clock, around 20 ms of work.
		slot me{};
		me.used = true;
		me.handle = handle_bits(pthread_self());
		me.tid = own_tid();

		std::uint64_t own0 = 0;
		std::uint64_t own1 = 0;
		std::uint64_t by_id0 = 0;
		std::uint64_t by_id1 = 0;
		const bool own_ok = own_cpu_us(own0);
		const bool id_ok = read_cpu_ns(me, by_id0);

		for (const std::uint64_t until = __rdtsc() + sceKernelGetTscFrequency() / 50; __rdtsc() < until;)
		{
		}

		own_cpu_us(own1);
		read_cpu_ns(me, by_id1);

		if (!id_ok)
		{
			std::snprintf(buf, sizeof(buf), "a thread's CPU clock by its ID (%u) cannot be read (errno %d): the profiler has no per-thread CPU times", me.tid, errno);
			return buf;
		}

		// Another thread that spins for 50 ms: its clock, read from here, must advance by about 50 ms while ours hardly moves.
		std::atomic<std::uint32_t> tid{0};
		std::atomic<bool> stop{false};
		std::thread busy([&]()
		{
			tid = own_tid();

			while (!stop.load())
			{
			}
		});

		while (!tid.load())
		{
			std::this_thread::yield();
		}

		slot other{};
		other.used = true;
		other.handle = handle_bits(busy.native_handle());
		other.tid = tid.load();

		std::uint64_t other0 = 0;
		std::uint64_t other1 = 0;
		std::uint64_t mine0 = 0;
		std::uint64_t mine1 = 0;
		const bool other_ok = read_cpu_ns(other, other0);
		read_cpu_ns(me, mine0);
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		read_cpu_ns(other, other1);
		read_cpu_ns(me, mine1);
		stop = true;
		busy.join();

		const double own_ms = own_ok ? static_cast<double>(own1 - own0) / 1000.0 : -1.0;
		const double id_ms = static_cast<double>(by_id1 - by_id0) / 1e6;
		const double other_ms = other_ok ? static_cast<double>(other1 - other0) / 1e6 : -1.0;
		const double mine_ms = static_cast<double>(mine1 - mine0) / 1e6;
		// The spinning thread's clock is the test. A thread's clock read by its ID leaves out the time since its last switch, while it runs (m13
		// on the console: this thread's 20 ms of work read 8.5 ms by its ID, 20.0 by its own clock; the spinning thread 48.4 ms of 50): over
		// a profiler's window of seconds that is a small error.
		const bool good = other_ok && other_ms > 25.0 && mine_ms < 10.0;

		std::snprintf(buf, sizeof(buf), "per-thread CPU clocks by thread ID: %s (a spinning thread over 50 ms: %.1f ms, this one meanwhile %.1f ms; this thread over 20 ms of work: %.1f ms by its ID, which leaves out its time since its last switch, %.1f ms by its own clock)",
			good ? "they work" : "they do NOT tell threads apart", other_ms, mine_ms, id_ms, own_ms);
		return buf;
	}

	namespace
	{
		std::atomic<int> g_scheme{static_cast<int>(priority_scheme::posix)};
		std::atomic<int> g_high{600};
		std::atomic<int> g_low{767};
		std::atomic<unsigned> g_priority_logs{0};

		// `asked` (+1, 0, -1) applied to a thread by the scheme in force; the priority it has afterwards (the console's scale), or -1.
		int apply_priority(pthread_t thread, int asked, int start_priority, int* result)
		{
			if (static_cast<priority_scheme>(g_scheme.load()) == priority_scheme::console)
			{
				const int priority = asked > 0 ? g_high.load() : asked < 0 ? g_low.load() : start_priority;

				if (priority >= 0)
				{
					const int r = scePthreadSetprio(thread, priority);

					if (result)
					{
						*result = r;
					}
				}

				return priority_of(thread);
			}

			// POSIX, as RPCS3 does it on Linux (Utilities/Thread.cpp): the policy's highest value for +1, its lowest for -1, the value it has
			// for 0 (so 0 does not undo the others).
			int policy = 0;
			sched_param param{};

			if (const int r = pthread_getschedparam(thread, &policy, &param); r != 0)
			{
				if (result)
				{
					*result = r;
				}

				return priority_of(thread);
			}

			if (asked > 0)
			{
				param.sched_priority = sched_get_priority_max(policy);
			}

			if (asked < 0)
			{
				param.sched_priority = sched_get_priority_min(policy);
			}

			const int r = pthread_setschedparam(thread, policy, &param);

			if (result)
			{
				*result = r;
			}

			return priority_of(thread);
		}
	}

	void set_native_priority(int asked)
	{
		const pthread_t self = pthread_self();
		int start = -1;
		char name[32] = "?";

		{
			const lock guard;

			if (slot* const s = find_locked(handle_bits(self)))
			{
				s->asked = static_cast<std::int8_t>(asked > 0 ? 1 : asked < 0 ? -1 : 0);
				start = s->start_priority;
				std::memcpy(name, s->name[0] ? s->name : "?", sizeof(name));
				name[sizeof(name) - 1] = 0;
			}
		}

		const int before = priority_of(self);
		int result = 0;
		const int after = apply_priority(self, asked, start, &result);

		if (g_priority_logs++ < 24)
		{
			ps5::log::info("THREAD", "\"%s\" asks for %s priority: %d -> %d (%s way, result %d)", name, asked > 0 ? "a high" : asked < 0 ? "a low" : "its normal",
				before, after, static_cast<priority_scheme>(g_scheme.load()) == priority_scheme::console ? "the console's" : "POSIX's", result);
		}
	}

	priority_scheme get_priority_scheme()
	{
		return static_cast<priority_scheme>(g_scheme.load());
	}

	std::string set_priority_scheme(priority_scheme scheme, int high, int low)
	{
		g_scheme = static_cast<int>(scheme);

		if (high >= 256 && high <= 767)
		{
			g_high = high;
		}

		if (low >= 256 && low <= 767)
		{
			g_low = low;
		}

		std::string text;
		char buf[96];
		const lock guard;

		for (slot& s : g_slots)
		{
			if (!s.used || !s.asked)
			{
				continue;
			}

			const int after = apply_priority(handle_from_bits(s.handle), s.asked, s.start_priority, nullptr);
			std::snprintf(buf, sizeof(buf), "%s\"%s\" %d", text.empty() ? "" : ", ", s.name[0] ? s.name : "?", after);
			text += buf;
		}

		std::snprintf(buf, sizeof(buf), "%s way (high %d, low %d)", scheme == priority_scheme::console ? "the console's" : "POSIX's", g_high.load(), g_low.load());
		return text.empty() ? std::string(buf) + "; no thread has asked yet" : std::string(buf) + "; the threads that asked: " + text;
	}

	std::string priority_report()
	{
		int policy = -1;
		sched_param param{};
		pthread_getschedparam(pthread_self(), &policy, &param);

		char buf[320];
		std::snprintf(buf, sizeof(buf), "this thread: policy %d, sched_priority %d, the console's priority %d; sched_get_priority_min..max: FIFO (%d) %d..%d, RR (%d) %d..%d, OTHER (%d) %d..%d",
			policy, param.sched_priority, priority_of(pthread_self()), SCHED_FIFO, sched_get_priority_min(SCHED_FIFO), sched_get_priority_max(SCHED_FIFO),
			SCHED_RR, sched_get_priority_min(SCHED_RR), sched_get_priority_max(SCHED_RR), SCHED_OTHER, sched_get_priority_min(SCHED_OTHER), sched_get_priority_max(SCHED_OTHER));
		return buf;
	}
}
