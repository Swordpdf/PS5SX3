// RPCS3-PS5: the profiler and the file system benchmark (see ps5_sampler.h).
//
// Three sources of numbers, all cheap enough to leave on for a whole game:
//
//   * hooks in the core (lv2.cpp's ppu_execute_syscall, sys_fs.cpp's read and write), each behind RPCS3_PLATFORM_PS5,
//     that count calls and time per syscall, note the syscall (and, for a file read or write, the stage) each PPU
//     thread is in, and split a file read or write into its parts;
//   * a sampler, poll(), that looks at every PPU thread and at the scheduler's queue about a hundred times a second;
//   * the process' and the threads' CPU clocks, for the host CPU each of them uses.
//
// A window of Profile Seconds ends with a report in the log ([RPCS3-PS5][PROF] lines: klog and logs/boot.log). The
// numbers to read first: "in syscall" and the stage split of sys_fs_read/sys_fs_write (a thread that spends its time in
// stage 4, waking up, waits for the scheduler, not for the disk), and "behind" in the queue column (ready to run, but
// all of the "PPU Threads" places are taken by other threads).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_sampler.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/threading/ps5_thread.h"
#include "ps5/video/ps5_gpuprof.h"
#include "ps5/platform/ps5_spu_prof.h"
#include "ps5/platform/ps5_timing.h"
#include "ps5/platform/ps5_sce.h"

#include "Emu/IdManager.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/system_utils.hpp"
#include "Emu/Memory/vm.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/lv2/sys_sync.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <unordered_map>
#include <string>
#include <vector>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <pthread.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#ifdef RPCS3_PS5_HOST
#include <dirent.h>
#endif

std::string ppu_get_syscall_name(u64 code); // Emu/Cell/lv2/lv2.cpp

namespace
{
	constexpr u32 c_syscalls = 1024;      // the size of RPCS3's syscall table
	constexpr u32 c_thread_slots = 4096;  // PPU thread ids are 0x1000000 + n: their low 12 bits
	constexpr u32 c_max_places = 8;       // "PPU Threads" is at most 8

	std::atomic<bool> s_on{false};

	u64 now_ns()
	{
		return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	void raise_max(std::atomic<u64>& target, u64 value)
	{
		u64 seen = target.load(std::memory_order_relaxed);

		while (value > seen && !target.compare_exchange_weak(seen, value, std::memory_order_relaxed))
		{
		}
	}

	// Written by the PPU threads (through the hooks below), read by poll().
	struct syscall_counter
	{
		std::atomic<u64> calls{0};
		std::atomic<u64> nanos{0};
		std::atomic<u64> longest{0}; // taken (and reset) by each report
	};

	struct fs_counter
	{
		std::atomic<u64> calls{0};
		std::atomic<u64> requested{0};
		std::atomic<u64> done{0};
		std::atomic<u64> sleep_ns{0}; // lv2_obj::sleep at the start
		std::atomic<u64> lock_ns{0};  // waiting for the mount point's mutex
		std::atomic<u64> host_ns{0};  // the host's read or write
		std::atomic<u64> wake_ns{0};  // ppu.check_state(): getting a place to run in again
		std::atomic<u64> longest_lock{0};
		std::atomic<u64> longest_host{0};
		std::atomic<u64> longest_wake{0};
	};

	syscall_counter s_syscalls[c_syscalls];
	fs_counter s_fs[2]; // 0 = read, 1 = write
	std::atomic<u16> s_current[c_thread_slots]; // syscall + 1, 0 = none
	std::atomic<u8> s_stage[c_thread_slots];    // 0 none, 1 entering, 2 mount mutex, 3 host read/write, 4 waking up

	// m25, the sync profile: who waits on which lv2 object and who posts it. Each wait or post syscall on an object (semaphores, event
	// flags, mutexes, lightweight mutexes and conditions, conditions, event queues and ports) is counted by thread, syscall and object id
	// in a small open-addressed table; sys_timer_usleep by thread, and the time it asked for in buckets (the "object" is the bucket).
	// A window's report names the waits that took the most thread time and, for each, the threads that posted to that object.
	std::atomic<u64> s_arg[c_thread_slots]; // r3 at the syscall's start (the object id; r3 is the result afterwards)

	struct sync_entry
	{
		std::atomic<u64> key{0}; // 0 = empty; else 1 << 63 | object << 22 | code << 12 | thread slot
		std::atomic<u64> calls{0};
		std::atomic<u64> nanos{0};
	};

	constexpr u32 c_sync_entries = 8192;
	sync_entry s_sync[c_sync_entries];
	std::atomic<u64> s_sync_dropped{0};

	bool sync_code(u64 code)
	{
		switch (code)
		{
		case 85: case 87: // sys_event_flag_wait, _set
		case 92: case 94: // sys_semaphore_wait, _post
		case 97: case 98: // _sys_lwmutex_lock, _unlock
		case 102: case 104: // sys_mutex_lock, _unlock
		case 107: case 108: case 109: case 110: // sys_cond_wait, _signal, _signal_all, _signal_to
		case 113: case 115: case 116: // _sys_lwcond_queue_wait, _signal, _signal_all
		case 130: case 138: // sys_event_queue_receive, sys_event_port_send
		case 141: // sys_timer_usleep
			return true;
		default:
			return false;
		}
	}

	// The usleep buckets: under 20, 50, 100, 200, 500, 1000, 2000 us, and more.
	u32 usleep_bucket(u64 us)
	{
		constexpr u64 limits[] = {20, 50, 100, 200, 500, 1000, 2000};
		u32 b = 0;

		while (b < 7 && us >= limits[b])
		{
			b++;
		}

		return b;
	}

	const char* usleep_bucket_text(u32 b)
	{
		constexpr const char* names[] = {"<20us", "<50us", "<100us", "<200us", "<500us", "<1ms", "<2ms", ">=2ms"};
		return b < 8 ? names[b] : "?";
	}

	// m26: where the usleeps come from. Each (thread, return address) of a sys_timer_usleep is counted; the first call from a place keeps
	// the guest code around it (24 words from 64 bytes before the return address) and the thread's r14 to r31, so that the polling loop
	// and the address it polls can be read from the log.
	struct caller_entry
	{
		std::atomic<u64> key{0}; // 0 = empty; else 1 << 63 | return address << 12 | thread slot
		std::atomic<u64> calls{0};
		std::atomic<bool> ready{false};
		std::atomic<bool> shown{false};
		u32 code[24]{};
		u64 gpr[18]{}; // r14 .. r31
		u64 asked = 0; // r3 of that first call: the microseconds asked
		u32 cia = 0;   // m27: where the sc is (a loop that polls with an inline syscall: its own code, not the caller's)
		u32 sc_code[40]{}; // m27: 32 words before the sc and 8 from it
		u64 low_gpr[14]{}; // m27: r0 .. r13 at the sc
	};

	constexpr u32 c_callers = 1024;
	caller_entry s_callers[c_callers];

	void caller_count(u32 slot, ppu_thread& ppu)
	{
		const u32 lr = static_cast<u32>(ppu.lr);
		const u64 key = (u64{1} << 63) | (u64{lr} << 12) | (slot & 0xfff);
		u64 h = key * 0x9E3779B97F4A7C15ull;

		for (u32 probe = 0; probe < 16; probe++)
		{
			caller_entry& e = s_callers[(h >> 40) % c_callers];
			u64 seen = e.key.load(std::memory_order_relaxed);
			bool mine = false;

			if (seen == 0 && e.key.compare_exchange_strong(seen, key, std::memory_order_acq_rel))
			{
				seen = key;
				mine = true;
			}

			if (seen == key)
			{
				if (mine)
				{
					for (u32 i = 0; i < 24; i++)
					{
						const u32 addr = lr - 64 + i * 4;
						e.code[i] = vm::check_addr(addr, vm::page_readable, 4) ? static_cast<u32>(vm::read32(addr)) : 0;
					}

					for (u32 r = 0; r < 18; r++)
					{
						e.gpr[r] = ppu.gpr[14 + r];
					}

					e.asked = ppu.gpr[3];
					e.cia = ppu.cia;

					for (u32 i = 0; i < 40; i++)
					{
						const u32 addr = ppu.cia - 128 + i * 4;
						e.sc_code[i] = vm::check_addr(addr, vm::page_readable, 4) ? static_cast<u32>(vm::read32(addr)) : 0;
					}

					for (u32 r = 0; r < 14; r++)
					{
						e.low_gpr[r] = ppu.gpr[r];
					}

					e.ready.store(true, std::memory_order_release);
				}

				e.calls.fetch_add(1, std::memory_order_relaxed);
				return;
			}

			h += 0x632BE59BD9B4E019ull;
		}
	}

	void sync_count(u32 slot, u64 code, u64 object, u64 ns)
	{
		const u64 key = (u64{1} << 63) | ((object & 0xffffffffull) << 22) | ((code & 0x3ff) << 12) | (slot & 0xfff);
		u64 h = key * 0x9E3779B97F4A7C15ull;

		for (u32 probe = 0; probe < 32; probe++)
		{
			sync_entry& e = s_sync[(h >> 40) % c_sync_entries];
			u64 seen = e.key.load(std::memory_order_relaxed);

			if (seen == 0)
			{
				if (e.key.compare_exchange_strong(seen, key, std::memory_order_relaxed))
				{
					seen = key;
				}
			}

			if (seen == key)
			{
				e.calls.fetch_add(1, std::memory_order_relaxed);
				e.nanos.fetch_add(ns, std::memory_order_relaxed);
				return;
			}

			h += 0x632BE59BD9B4E019ull;
		}

		s_sync_dropped.fetch_add(1, std::memory_order_relaxed);
	}

	// Plain copies of the counters, for the difference over a window.
	struct fs_totals
	{
		u64 calls = 0, requested = 0, done = 0, sleep_ns = 0, lock_ns = 0, host_ns = 0, wake_ns = 0;
	};

	fs_totals read_fs(u32 op)
	{
		const fs_counter& c = s_fs[op];
		return {c.calls.load(), c.requested.load(), c.done.load(), c.sleep_ns.load(), c.lock_ns.load(), c.host_ns.load(), c.wake_ns.load()};
	}

	// What poll() collects for a PPU thread in the current window.
	struct thread_stats
	{
		std::string name;
		s32 prio = 0;
		u64 samples = 0;
		u64 running = 0, waiting = 0, suspended = 0, both = 0, stopped = 0; // by the state flags
		u64 in_slot = 0, behind = 0, out = 0;                              // by the scheduler's queue
		u64 in_syscall = 0;
		std::map<u32, std::array<u64, 5>> syscalls; // syscall -> samples by stage
		std::map<u32, u64> hot;                     // cia -> samples running there
		u64 cpu_ns = 0;
		u64 cpu_reads = 0; // samples with a readable CPU clock (0: "n/a" in the report)
	};

	// One OS thread of this process: as the kernel lists it in the host harness (/proc/self/task), and on the console, which gives a title
	// no such list (sysctl kern.proc.pid answers ENOENT: m3e to m3g), as the program's own list has it (ps5::thread::list_threads(): the
	// threads made through pthread_create; the threads the console's own libraries made for the title are not in it).
	struct os_thread
	{
		u64 tid = 0;
		std::string name;
		u64 runtime_us = 0;   // CPU time so far, user and system
		int cpu = -1;         // the CPU it is on, or was last on (-1: not known; the program's own list does not say)
		bool running = false; // on a CPU at this moment
		int priority = -1;    // the program's own list: its priority on the console's scale (-1: not read)
		u64 affinity = 0;     // ... and its CPU mask (0: not read)
	};

	// What the looks at the kernel's thread list found for one OS thread in a window.
	struct os_seen
	{
		std::string name;
		u64 looks = 0;
		u64 running = 0;         // looks that found it on a CPU
		std::map<int, u64> cpus; // CPU -> looks that found it running there
	};

	struct window
	{
		u64 started_ns = 0;
		u64 samples = 0;
		std::map<u32, thread_stats> ppu;
		std::map<u32, u64> holders[c_max_places]; // per place: thread id -> samples
		u64 empty[c_max_places]{};
		u64 queue_total = 0;
		u64 spu_cpu_ns = 0;
		u64 spu_cpu_reads = 0;
		u32 spu_threads = 0;
		u64 last_ns = 0;             // when, and with which process CPU, the last sample of the window was taken: the last, partial
		double last_process_cpu = -1; // window ends there, not when the emulator has finished stopping
		double last_process_clock = -1;
		std::vector<os_thread> os_last; // the kernel's list of this process' threads at the last look (every 250 ms), and when
		u64 os_last_ns = 0;
		std::map<u64, os_seen> os_looks; // per OS thread (its id): where the looks found it
	};

	u32 s_report_seconds = 0;
	u64 s_next_report_ns = 0;
	window s_win;
	u64 s_prev_calls[c_syscalls]{};
	u64 s_prev_nanos[c_syscalls]{};
	fs_totals s_prev_fs[2];
	double s_prev_process_cpu = 0;
	double s_prev_process_clock = 0;
	std::map<u64, u64> s_os_prev_runtime; // OS thread id -> its CPU microseconds at the end of the last window
	u64 s_os_prev_ns = 0;                 // when that was
	u64 s_next_os_look_ns = 0;
	bool s_told_os_error = false;
	std::map<u32, std::string> s_names; // thread id -> name, kept across windows for the slot holders
	std::map<u32, u64> s_prev_cpu;      // thread id -> the CPU clock of its OS thread at the last look

	double timeval_seconds(const timeval& tv)
	{
		return static_cast<double>(tv.tv_sec) + static_cast<double>(tv.tv_usec) / 1e6;
	}

	// CPU seconds all the process' threads have used so far (user and system); -1 if the system cannot say. From getrusage(): the
	// process' CPU clock (below) told the console's kernel's story of "1.00 cores" in every window of the m3d run.
	double process_cpu_seconds()
	{
		rusage usage{};

		if (getrusage(RUSAGE_SELF, &usage) != 0)
		{
			return -1.0;
		}

		return timeval_seconds(usage.ru_utime) + timeval_seconds(usage.ru_stime);
	}

	// The same by CLOCK_PROCESS_CPUTIME_ID, kept only to be shown beside the other numbers: which of them is right on the console is
	// what the report's "CPU by ..." line settles.
	double process_clock_seconds()
	{
		timespec ts{};

		if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
		{
			return -1.0;
		}

		return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
	}

	std::string s_os_threads_error; // why the list is unavailable, once known

	u64 s_os_ended_us = 0; // the CPU time of all the threads that have ended, and how many they were (the program's own list only)
	u64 s_os_ended_count = 0;

	// Where the list of OS threads comes from: the kernel's (the host harness: /proc/self/task; it says which CPU each thread is on), or
	// the program's own (the console, and the harness when PS5_PROFILE_OWN_THREAD_LIST is set, to test it with RPCS3's real threads).
	bool s_os_list_from_kernel = false;

#ifdef RPCS3_PS5_HOST
	bool read_os_threads_kernel(std::vector<os_thread>& out)
	{
		out.clear();

		DIR* const dir = opendir("/proc/self/task");

		if (!dir)
		{
			s_os_threads_error = std::string("/proc/self/task: ") + std::strerror(errno);
			return false;
		}

		const double ticks = static_cast<double>(std::max<long>(sysconf(_SC_CLK_TCK), 1));

		while (const dirent* const entry = readdir(dir))
		{
			if (entry->d_name[0] < '0' || entry->d_name[0] > '9')
			{
				continue;
			}

			char path[96];
			std::snprintf(path, sizeof(path), "/proc/self/task/%s/stat", entry->d_name);

			FILE* const file = std::fopen(path, "r");

			if (!file)
			{
				continue; // the thread ended
			}

			char line[2048];
			const usz n = std::fread(line, 1, sizeof(line) - 1, file);
			std::fclose(file);
			line[n] = 0;

			// "tid (name) S ppid ...": the name may hold spaces and brackets, so what follows is found from the last bracket.
			const char* const open = std::strchr(line, '(');
			const char* const close = std::strrchr(line, ')');

			if (!open || !close || close < open)
			{
				continue;
			}

			os_thread t;
			t.tid = std::strtoull(entry->d_name, nullptr, 10);
			t.name.assign(open + 1, close);

			std::vector<std::string> fields; // field 3 (the state) first
			const char* p = close + 1;

			while (*p)
			{
				while (*p == ' ')
				{
					p++;
				}

				const char* const begin = p;

				while (*p && *p != ' ' && *p != '\n')
				{
					p++;
				}

				if (p > begin)
				{
					fields.emplace_back(begin, p);
				}
				else
				{
					break;
				}
			}

			if (fields.size() < 37) // through field 39, the processor
			{
				continue;
			}

			t.running = fields[0] == "R";
			t.runtime_us = static_cast<u64>((std::strtod(fields[11].c_str(), nullptr) + std::strtod(fields[12].c_str(), nullptr)) * 1e6 / ticks); // fields 14 and 15
			t.cpu = std::atoi(fields[36].c_str());                                                                                                   // field 39
			out.push_back(std::move(t));
		}

		closedir(dir);
		return !out.empty();
	}
#endif

	// The program's own list of the threads it made (ps5_thread.cpp), with their CPU clocks: what the console has, which gives a title no
	// list of its threads. The threads of the console's own libraries are not in it: "CPU by their times" against "by getrusage" in the
	// report says how many cores they use.
	bool read_os_threads_own(std::vector<os_thread>& out)
	{
		out.clear();

		u64 ended_us = 0;
		u64 ended_count = 0;

		for (const ps5::thread::thread_info& info : ps5::thread::list_threads(&ended_us, &ended_count))
		{
			os_thread t;
			t.tid = info.id;
			t.name = info.name[0] ? std::string(info.name) : fmt::format("thread %llu", static_cast<unsigned long long>(info.id));
			t.runtime_us = info.cpu_us;
			t.priority = info.priority;
			t.affinity = info.affinity;
			out.push_back(std::move(t));
		}

		s_os_ended_us = ended_us;
		s_os_ended_count = ended_count;

		if (out.empty())
		{
			s_os_threads_error = "the program's own thread list is empty";
			return false;
		}

		return true;
	}

	bool read_os_threads(std::vector<os_thread>& out)
	{
#ifdef RPCS3_PS5_HOST
		if (s_os_list_from_kernel)
		{
			return read_os_threads_kernel(out);
		}
#endif

		return read_os_threads_own(out);
	}

	// The host CPU time an OS thread has used since the last look (0 the first time); false if its CPU clock cannot be
	// read: the OS thread has ended (a game thread that died of a fatal error, whose RPCS3 state still says it runs), or
	// the system has no CPU clocks for threads. RPCS3's own thread_ctrl::get_cycles is not used: in that case it returns
	// the total so far, not a difference.
	bool thread_cpu_delta(u32 id, u64 native_id, u64& delta)
	{
		delta = 0;

		if (!native_id)
		{
			return false;
		}

		// By the program's thread list (ps5_thread.h): on the console pthread_getcpuclockid answers the asking thread's own clock.
		u64 ns = 0;

		if (!ps5::thread::thread_cpu_ns(native_id, ns))
		{
			return false;
		}

		u64& before = s_prev_cpu[id];

		if (before && ns >= before)
		{
			delta = ns - before;
		}

		before = ns;
		return true;
	}

	// "0.97" (CPU cores), or "n/a" for a number that could not be measured.
	std::string cores_text(bool known, double cores)
	{
		return known ? fmt::format("%.2f", cores) : std::string("n/a");
	}

	double percent(u64 part, u64 whole)
	{
		return whole ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
	}

	std::string thread_label(u32 id)
	{
		const auto it = s_names.find(id);
		return fmt::format("0x%07x \"%s\"", id, it != s_names.end() ? it->second : std::string{});
	}

	// A look at the kernel's list of this process' threads: their CPU time, and which of them are on a CPU (and which one) right now.
	void os_look()
	{
		std::vector<os_thread> threads;
		const u64 t = now_ns();

		if (!read_os_threads(threads))
		{
			if (!std::exchange(s_told_os_error, true))
			{
				ps5::log::info("PROF", "the thread list is not available (%s): the report has no per-OS-thread lines", s_os_threads_error.c_str());
			}

			return;
		}

		for (const os_thread& th : threads)
		{
			os_seen& seen = s_win.os_looks[th.tid];
			seen.name = th.name;
			seen.looks++;

			if (th.running)
			{
				seen.running++;
				seen.cpus[th.cpu]++;
			}
		}

		s_win.os_last = std::move(threads);
		s_win.os_last_ns = t;
	}

	void sample_once()
	{
		s_win.samples++;
		s_win.last_ns = now_ns();
		s_win.last_process_cpu = process_cpu_seconds();
		s_win.last_process_clock = process_clock_seconds();

		if (s_win.last_ns >= s_next_os_look_ns)
		{
			s_next_os_look_ns = s_win.last_ns + 250'000'000ull;
			os_look();
		}

		// The scheduler's queue: the first "PPU Threads" of it may run.
		u32 queue[64];
		const u32 queued = lv2_obj::ps5_run_queue(queue, 64);
		const u32 places = std::min<u32>(static_cast<u32>(g_cfg.core.ppu_threads.get()), c_max_places);
		s_win.queue_total += queued;

		for (u32 place = 0; place < places; place++)
		{
			if (place < queued)
			{
				s_win.holders[place][queue[place]]++;
			}
			else
			{
				s_win.empty[place]++;
			}
		}

		idm::select<named_thread<ppu_thread>>([&](u32 id, named_thread<ppu_thread>& thread)
		{
			thread_stats& t = s_win.ppu[id];
			t.samples++;

			if (t.samples == 1 || t.name.empty())
			{
				if (const auto name = thread.ppu_tname.load())
				{
					t.name = *name;
					s_names[id] = t.name;
				}
			}

			t.prio = thread.prio.load().prio;

			const bs_t<cpu_flag> state = thread.state.load();
			const bool stopped = is_stopped(state);
			const bool wait = state.test(+cpu_flag::wait);
			const bool suspend = state.test(+cpu_flag::suspend);

			if (stopped)
			{
				t.stopped++;
			}
			else if (wait && suspend)
			{
				t.both++;
			}
			else if (wait)
			{
				t.waiting++;
			}
			else if (suspend)
			{
				t.suspended++;
			}
			else
			{
				t.running++;

				if (const u32 cia = thread.cia; cia && (t.hot.size() < 4096 || t.hot.contains(cia)))
				{
					t.hot[cia]++;
				}
			}

			// Where the scheduler's queue has it.
			const u32* const end = queue + queued;
			const u32* const at = std::find(static_cast<const u32*>(queue), end, id);

			if (at == end)
			{
				t.out++;
			}
			else if (static_cast<u32>(at - queue) < places)
			{
				t.in_slot++;
			}
			else
			{
				t.behind++;
			}

			// The syscall it is in, and the stage of a file read or write.
			if (const u32 current = s_current[id & (c_thread_slots - 1)].load(std::memory_order_relaxed))
			{
				t.in_syscall++;
				t.syscalls[current - 1][std::min<u32>(s_stage[id & (c_thread_slots - 1)].load(std::memory_order_relaxed), 4)]++;
			}

			// Host CPU time since the last look (0 the first time).
			if (!stopped)
			{
				u64 delta = 0;

				if (thread_cpu_delta(id, thread_ctrl::get_native_id(thread), delta))
				{
					t.cpu_ns += delta;
					t.cpu_reads++;
				}
			}
		});

		idm::select<named_thread<spu_thread>>([&](u32 id, named_thread<spu_thread>& thread)
		{
			s_win.spu_threads++;

			if (!is_stopped(thread.state.load()))
			{
				u64 delta = 0;

				if (thread_cpu_delta(id, thread_ctrl::get_native_id(thread), delta))
				{
					s_win.spu_cpu_ns += delta;
					s_win.spu_cpu_reads++;
				}
			}
		});
	}

	std::string syscall_share(u32 code, const std::array<u64, 5>& stages, u64 samples)
	{
		u64 total = 0;

		for (const u64 n : stages)
		{
			total += n;
		}

		std::string text = fmt::format("%s %.0f%%", ppu_get_syscall_name(code), percent(total, samples));

		// Only a file read or write has stages: entering (1), the mount point's mutex (2), the host's read or write
		// (3), waking up (4).
		if (stages[1] + stages[2] + stages[3] + stages[4])
		{
			text += fmt::format(" [enter %.0f%%, mutex %.0f%%, host I/O %.0f%%, wake up %.0f%%]", percent(stages[1], samples), percent(stages[2], samples),
				percent(stages[3], samples), percent(stages[4], samples));
		}

		return text;
	}

	// The OS threads in the window: which ones used CPU (in the host harness also on which CPUs they were found running: the kernel's
	// list says, the program's own list on the console does not). It is the only place that shows how the emulator's ~50 threads (the
	// RSX thread, the PPU and SPU threads, the shader compilers, the audio and file threads) use the console's CPUs, and the "CPU by
	// ..." numbers show which of the ways to measure a process' CPU time the console's kernel gets right; on the console the
	// difference between "by their times" and "by getrusage" is the CPU time of the threads that are not in the program's list.
	void report_os_threads(double rusage_cores, double clock_cores)
	{
		if (s_win.os_last.empty())
		{
			return;
		}

		const double os_wall = static_cast<double>(s_win.os_last_ns - s_os_prev_ns) / 1e9;
		const bool primed = !s_os_prev_runtime.empty() && os_wall > 0.05;

		if (primed)
		{
			struct row
			{
				u64 delta_us;
				const os_thread* thread;
			};

			std::vector<row> rows;
			u64 total_us = 0;
			u32 running_now = 0;

			for (const os_thread& th : s_win.os_last)
			{
				const auto before = s_os_prev_runtime.find(th.tid);
				const u64 delta = before == s_os_prev_runtime.end() ? th.runtime_us : th.runtime_us >= before->second ? th.runtime_us - before->second : 0;
				total_us += delta;
				running_now += th.running ? 1 : 0;
				rows.push_back({delta, &th});
			}

			std::sort(rows.begin(), rows.end(), [](const row& a, const row& b) { return a.delta_us > b.delta_us; });

			const double listed_cores = static_cast<double>(total_us) / 1e6 / os_wall;

			if (s_os_list_from_kernel)
			{
				ps5::log::info("PROF", "  OS threads: %zu in the kernel's list, %u on a CPU at the last look; CPU by their times %.2f cores, by getrusage %s, by the process clock %s",
					rows.size(), running_now, listed_cores, cores_text(rusage_cores >= 0.0, rusage_cores).c_str(), cores_text(clock_cores >= 0.0, clock_cores).c_str());
			}
			else
			{
				ps5::log::info("PROF", "  OS threads: %zu in the program's own list (%llu ended so far, %.1f CPU s in all); CPU by their times %.2f cores, by getrusage %s, by the process clock %s",
					rows.size(), static_cast<unsigned long long>(s_os_ended_count), static_cast<double>(s_os_ended_us) / 1e6, listed_cores,
					cores_text(rusage_cores >= 0.0, rusage_cores).c_str(), cores_text(clock_cores >= 0.0, clock_cores).c_str());

				if (rusage_cores >= 0.0 && rusage_cores - listed_cores >= 0.05)
				{
					ps5::log::info("PROF", "    %.2f cores are in threads that are not in the list (made by the console's own libraries, or ended in the window)", rusage_cores - listed_cores);
				}
			}

			usz shown = 0;
			u64 rest_us = 0;

			for (const row& r : rows)
			{
				const double cores = static_cast<double>(r.delta_us) / 1e6 / os_wall;

				if (cores < 0.02 || shown >= 20)
				{
					rest_us += r.delta_us;
					continue;
				}

				shown++;
				const os_seen& seen = s_win.os_looks[r.thread->tid];

				// The CPUs it was found on, the ones it was on most first.
				std::vector<std::pair<u64, int>> cpus;

				for (const auto& [cpu, n] : seen.cpus)
				{
					cpus.emplace_back(n, cpu);
				}

				std::sort(cpus.begin(), cpus.end(), std::greater<>());

				std::string where;

				for (usz i = 0; i < cpus.size() && i < 4; i++)
				{
					where += fmt::format("%s%d (%.0f%%)", i ? ", " : "", cpus[i].second, percent(cpus[i].first, seen.running));
				}

				if (s_os_list_from_kernel)
				{
					ps5::log::info("PROF", "    %.2f cores  \"%s\" (id %llu): on a CPU at %.0f%% of %llu looks%s%s", cores, r.thread->name.c_str(),
						static_cast<unsigned long long>(r.thread->tid), percent(seen.running, seen.looks), static_cast<unsigned long long>(seen.looks),
						where.empty() ? "" : "; CPUs ", where.c_str());
				}
				else
				{
					ps5::log::info("PROF", "    %.2f cores  \"%s\" (id %llu, priority %d, CPUs 0x%llx)", cores, r.thread->name.c_str(), static_cast<unsigned long long>(r.thread->tid),
						r.thread->priority, static_cast<unsigned long long>(r.thread->affinity));
				}
			}

			if (rest_us)
			{
				ps5::log::info("PROF", "    %.2f cores in the other threads", static_cast<double>(rest_us) / 1e6 / os_wall);
			}
		}

		s_os_prev_runtime.clear();

		for (const os_thread& th : s_win.os_last)
		{
			s_os_prev_runtime[th.tid] = th.runtime_us;
		}

		s_os_prev_ns = s_win.os_last_ns;
	}

	// m25: the sync profile's window (see s_sync). The waits that took the most thread time, each with the threads that posted to its
	// object in the window; then the usleeps by thread and the time asked.
	std::unordered_map<u64, std::pair<u64, u64>> s_sync_prev; // key -> calls, nanos at the last report
	std::unordered_map<u64, u64> s_callers_prev; // m26: caller key -> calls at the last report

	const char* sync_name(u32 code)
	{
		switch (code)
		{
		case 85: return "event_flag_wait";
		case 87: return "event_flag_set";
		case 92: return "sem_wait";
		case 94: return "sem_post";
		case 97: return "lwmutex_lock";
		case 98: return "lwmutex_unlock";
		case 102: return "mutex_lock";
		case 104: return "mutex_unlock";
		case 107: return "cond_wait";
		case 108: return "cond_signal";
		case 109: return "cond_signal_all";
		case 110: return "cond_signal_to";
		case 113: return "lwcond_wait";
		case 115: return "lwcond_signal";
		case 116: return "lwcond_signal_all";
		case 130: return "eq_receive";
		case 138: return "port_send";
		case 141: return "usleep";
		default: return "?";
		}
	}

	// The syscalls that post to what a wait syscall waits on (0: none of ours).
	bool sync_posts_to(u32 wait_code, u32 code)
	{
		switch (wait_code)
		{
		case 85: return code == 87;
		case 92: return code == 94;
		case 97: return code == 98;
		case 102: return code == 104;
		case 107: return code == 108 || code == 109 || code == 110;
		case 113: return code == 115 || code == 116;
		default: return false;
		}
	}

	void report_sync(double wall)
	{
		struct row
		{
			u32 slot, code;
			u64 object, calls, nanos;
		};

		std::vector<row> rows;

		for (sync_entry& e : s_sync)
		{
			const u64 key = e.key.load(std::memory_order_relaxed);

			if (!key)
			{
				continue;
			}

			const u64 calls = e.calls.load(std::memory_order_relaxed);
			const u64 nanos = e.nanos.load(std::memory_order_relaxed);
			auto& prev = s_sync_prev[key];

			if (calls != prev.first)
			{
				rows.push_back({static_cast<u32>(key & 0xfff), static_cast<u32>((key >> 12) & 0x3ff), (key >> 22) & 0xffffffffull, calls - prev.first, nanos - prev.second});
			}

			prev = {calls, nanos};
		}

		if (rows.empty())
		{
			return;
		}

		const auto label = [](u32 slot)
		{
			return thread_label(0x1000000u | slot);
		};

		std::vector<row> waits;

		for (const row& r : rows)
		{
			if (r.code != 141 && !sync_posts_to(r.code, r.code) && (r.code == 85 || r.code == 92 || r.code == 97 || r.code == 102 || r.code == 107 || r.code == 113 || r.code == 130))
			{
				waits.push_back(r);
			}
		}

		std::sort(waits.begin(), waits.end(), [](const row& a, const row& b) { return a.nanos > b.nanos; });

		for (usz i = 0; i < waits.size() && i < 10; i++)
		{
			const row& w = waits[i];
			std::string posters;

			for (const row& r : rows)
			{
				if (r.object == w.object && sync_posts_to(w.code, r.code))
				{
					posters += fmt::format("%s%s %.0f/s", posters.empty() ? "" : ", ", label(r.slot), static_cast<double>(r.calls) / wall);
				}
			}

			ps5::log::info("PROF", "  sync: %s %s 0x%x: %.0f%% of its time, %.0f calls/s of %.0f us; posted by %s", label(w.slot).c_str(), sync_name(w.code), static_cast<u32>(w.object),
				static_cast<double>(w.nanos) / 1e7 / wall, static_cast<double>(w.calls) / wall, static_cast<double>(w.nanos) / 1e3 / static_cast<double>(std::max<u64>(w.calls, 1)),
				posters.empty() ? (w.code == 130 ? "an event port, the RSX or an SPU (not counted here)" : "no PPU thread in the window") : posters.c_str());
		}

		// The usleeps: by thread, the share of its time and the time asked.
		std::map<u32, std::vector<row>> sleeps;

		for (const row& r : rows)
		{
			if (r.code == 141)
			{
				sleeps[r.slot].push_back(r);
			}
		}

		std::vector<std::pair<u64, u32>> order;

		for (const auto& [slot, list] : sleeps)
		{
			u64 total = 0;

			for (const row& r : list)
			{
				total += r.nanos;
			}

			order.emplace_back(total, slot);
		}

		std::sort(order.begin(), order.end(), std::greater<>());

		for (usz i = 0; i < order.size() && i < 6; i++)
		{
			std::vector<row>& list = sleeps[order[i].second];
			std::sort(list.begin(), list.end(), [](const row& a, const row& b) { return a.object < b.object; });
			std::string text;

			for (const row& r : list)
			{
				text += fmt::format("%s%s %.0f/s took %.0f us", text.empty() ? "" : "; ", usleep_bucket_text(static_cast<u32>(r.object)), static_cast<double>(r.calls) / wall,
					static_cast<double>(r.nanos) / 1e3 / static_cast<double>(std::max<u64>(r.calls, 1)));
			}

			ps5::log::info("PROF", "  usleep: %s %.0f%% of its time: asked %s", label(order[i].second).c_str(), static_cast<double>(order[i].first) / 1e7 / wall, text.c_str());
		}

		// m26: the places the usleeps come from, the busiest first; the code and registers once per place.
		struct caller_row
		{
			caller_entry* e;
			u64 calls;
		};

		std::vector<caller_row> callers;

		for (caller_entry& e : s_callers)
		{
			const u64 key = e.key.load(std::memory_order_relaxed);

			if (!key || !e.ready.load(std::memory_order_acquire))
			{
				continue;
			}

			const u64 calls = e.calls.load(std::memory_order_relaxed);
			auto& prev = s_callers_prev[key];

			if (calls != prev)
			{
				callers.push_back({&e, calls - prev});
			}

			prev = calls;
		}

		std::sort(callers.begin(), callers.end(), [](const caller_row& a, const caller_row& b) { return a.calls > b.calls; });

		for (usz i = 0; i < callers.size() && i < 8; i++)
		{
			caller_entry& e = *callers[i].e;
			const u64 key = e.key.load(std::memory_order_relaxed);
			const u32 lr = static_cast<u32>(key >> 12);
			ps5::log::info("PROF", "  usleep from: %s at 0x%08x %.0f/s (first asked %llu us)", label(static_cast<u32>(key & 0xfff)).c_str(), lr,
				static_cast<double>(callers[i].calls) / wall, static_cast<unsigned long long>(e.asked));

			if (!e.shown.exchange(true))
			{
				std::string code;
				std::string regs;

				for (u32 w = 0; w < 24; w++)
				{
					code += fmt::format("%s%08x", w ? " " : "", e.code[w]);
				}

				for (u32 r = 0; r < 18; r++)
				{
					regs += fmt::format("%sr%u=%llx", r ? " " : "", 14 + r, static_cast<unsigned long long>(e.gpr[r]));
				}

				ps5::log::info("PROF", "    code from 0x%08x: %s", lr - 64, code.c_str());
				ps5::log::info("PROF", "    %s", regs.c_str());

				std::string sc_code;
				std::string low;

				for (u32 w = 0; w < 40; w++)
				{
					sc_code += fmt::format("%s%08x", w ? " " : "", e.sc_code[w]);
				}

				for (u32 r = 0; r < 14; r++)
				{
					low += fmt::format("%sr%u=%llx", r ? " " : "", r, static_cast<unsigned long long>(e.low_gpr[r]));
				}

				ps5::log::info("PROF", "    the sc at 0x%08x; code from 0x%08x: %s", e.cia, e.cia - 128, sc_code.c_str());
				ps5::log::info("PROF", "    %s", low.c_str());
			}
		}

		if (const u64 dropped = s_sync_dropped.exchange(0))
		{
			ps5::log::info("PROF", "  sync: %llu calls not counted (the table is full)", static_cast<unsigned long long>(dropped));
		}
	}

	void report(bool last)
	{
		const u64 now = now_ns();
		const bool at_last_sample = last && s_win.last_ns != 0;
		const double wall = static_cast<double>((at_last_sample ? s_win.last_ns : now) - s_win.started_ns) / 1e9;

		if (wall <= 0.05 || s_win.samples == 0)
		{
			return;
		}

		const double process_cpu = at_last_sample ? s_win.last_process_cpu : process_cpu_seconds();
		const bool process_cpu_known = process_cpu >= 0.0 && s_prev_process_cpu >= 0.0;

		u64 ppu_cpu_ns = 0;
		u64 ppu_cpu_reads = 0;

		for (const auto& [id, t] : s_win.ppu)
		{
			ppu_cpu_ns += t.cpu_ns;
			ppu_cpu_reads += t.cpu_reads;
		}

		const unsigned spu_threads = static_cast<unsigned>((s_win.spu_threads + s_win.samples / 2) / std::max<u64>(s_win.samples, 1));
		const double rusage_cores = process_cpu_known ? (process_cpu - s_prev_process_cpu) / wall : -1.0;

		ps5::log::info("PROF", "%swindow %.1f s, %llu samples (PPU Threads %u, Sleep Timers Accuracy %s): process CPU %s cores; PPU threads %s; %u SPU threads %s; run queue %.1f long on average",
			last ? "last " : "", wall, static_cast<unsigned long long>(s_win.samples), static_cast<u32>(g_cfg.core.ppu_threads.get()),
			fmt::format("%s", g_cfg.core.sleep_timers_accuracy.get()).c_str(), cores_text(process_cpu_known, rusage_cores).c_str(),
			cores_text(ppu_cpu_reads != 0, static_cast<double>(ppu_cpu_ns) / 1e9 / wall).c_str(), spu_threads,
			cores_text(spu_threads == 0 || s_win.spu_cpu_reads != 0, static_cast<double>(s_win.spu_cpu_ns) / 1e9 / wall).c_str(), static_cast<double>(s_win.queue_total) / static_cast<double>(s_win.samples));

		const double clock_cpu = at_last_sample ? s_win.last_process_clock : process_clock_seconds();
		const double clock_cores = clock_cpu >= 0.0 && s_prev_process_clock >= 0.0 ? (clock_cpu - s_prev_process_clock) / wall : -1.0;
		s_prev_process_cpu = process_cpu;
		s_prev_process_clock = clock_cpu;

		report_os_threads(rusage_cores, clock_cores);

		// m22: the clock of the sampler's core while the game runs (ps5_timing.h; about 3 ms of its time once a window).
		ps5::log::info("PROF", "  clock: %.0f MHz on CPU %d (a chain of adds; 3500 is the normal clock, 3850 the Pro's High CPU Frequency Mode)",
			ps5::timing::probe_core_mhz(), sceKernelGetCurrentCpu());

		// m69: the mode the system put the CPU in, and its temperature (ps5_timing.h).
		ps5::log::info("PROF", "  power: %s", ps5::timing::power_text().c_str());

		// Which threads held the places (the first "PPU Threads" of the queue).
		const u32 places = std::min<u32>(static_cast<u32>(g_cfg.core.ppu_threads.get()), c_max_places);

		for (u32 place = 0; place < places; place++)
		{
			std::vector<std::pair<u64, u32>> order;

			for (const auto& [id, n] : s_win.holders[place])
			{
				order.emplace_back(n, id);
			}

			std::sort(order.begin(), order.end(), std::greater<>());

			std::string text = fmt::format("%.0f%% empty", percent(s_win.empty[place], s_win.samples));

			for (usz i = 0; i < order.size() && i < 4; i++)
			{
				text += fmt::format("; %.0f%% %s", percent(order[i].first, s_win.samples), thread_label(order[i].second));
			}

			ps5::log::info("PROF", "  place %u: %s", place, text.c_str());
		}

		// The syscalls that took the most thread time.
		struct row
		{
			u64 calls, nanos, longest;
			u32 code;
		};

		std::vector<row> rows;

		for (u32 code = 0; code < c_syscalls; code++)
		{
			const u64 calls = s_syscalls[code].calls.load();
			const u64 nanos = s_syscalls[code].nanos.load();
			const u64 longest = s_syscalls[code].longest.exchange(0);

			if (calls != s_prev_calls[code])
			{
				rows.push_back({calls - s_prev_calls[code], nanos - s_prev_nanos[code], longest, code});
				s_prev_calls[code] = calls;
				s_prev_nanos[code] = nanos;
			}
		}

		std::sort(rows.begin(), rows.end(), [](const row& a, const row& b) { return a.nanos > b.nanos; });

		for (usz i = 0; i < rows.size() && i < 8; i++)
		{
			const row& r = rows[i];
			ps5::log::info("PROF", "  syscall %-28s %7.0f calls/s, %8.1f us each, longest %7.1f ms, %4.2f threads' worth of time", ppu_get_syscall_name(r.code).c_str(),
				static_cast<double>(r.calls) / wall, static_cast<double>(r.nanos) / 1e3 / static_cast<double>(std::max<u64>(r.calls, 1)), static_cast<double>(r.longest) / 1e6,
				static_cast<double>(r.nanos) / 1e9 / wall);
		}

		report_sync(wall);

		// File reads and writes: throughput, and where a call's time goes.
		for (u32 op = 0; op < 2; op++)
		{
			const fs_totals now_fs = read_fs(op);
			const fs_totals& before = s_prev_fs[op];
			const u64 calls = now_fs.calls - before.calls;

			if (calls)
			{
				const auto avg_us = [&](u64 a, u64 b) { return static_cast<double>(a - b) / 1e3 / static_cast<double>(calls); };

				ps5::log::info("PROF", "  fs %s: %.0f calls/s, %.2f MB/s (%.1f KB asked per call); per call: enter %.0f us, mutex %.0f us, host I/O %.0f us, wake up %.0f us; longest mutex %.1f ms, host I/O %.1f ms, wake up %.1f ms",
					op ? "write" : "read", static_cast<double>(calls) / wall, static_cast<double>(now_fs.done - before.done) / 1048576.0 / wall,
					static_cast<double>(now_fs.requested - before.requested) / 1024.0 / static_cast<double>(calls), avg_us(now_fs.sleep_ns, before.sleep_ns), avg_us(now_fs.lock_ns, before.lock_ns),
					avg_us(now_fs.host_ns, before.host_ns), avg_us(now_fs.wake_ns, before.wake_ns), static_cast<double>(s_fs[op].longest_lock.exchange(0)) / 1e6,
					static_cast<double>(s_fs[op].longest_host.exchange(0)) / 1e6, static_cast<double>(s_fs[op].longest_wake.exchange(0)) / 1e6);
			}

			s_prev_fs[op] = now_fs;
		}

		// The threads, busiest first.
		std::vector<std::pair<u64, u32>> order;

		for (const auto& [id, t] : s_win.ppu)
		{
			order.emplace_back(t.cpu_ns + t.in_syscall * 1'000'000ull, id); // CPU, or (without a CPU clock) the time in syscalls
		}

		std::sort(order.begin(), order.end(), std::greater<>());

		u32 hot_reports = 0;

		for (usz i = 0; i < order.size() && i < 14; i++)
		{
			const thread_stats& t = s_win.ppu[order[i].second];
			const u64 n = t.samples;

			if (t.cpu_ns / 1e9 / wall < 0.005 && percent(t.in_syscall, n) < 20.0 && percent(t.running, n) < 5.0)
			{
				continue;
			}

			const std::string cpu = t.cpu_reads ? fmt::format("%.0f%%", 100.0 * static_cast<double>(t.cpu_ns) / 1e9 / wall) : std::string("n/a");

			std::string line = fmt::format("  %s prio %d: cpu %s; run %.0f%% wait %.0f%% suspended %.0f%% both %.0f%% stopped %.0f%%; queue: has a place %.0f%%, behind %.0f%%, out %.0f%%; in a syscall %.0f%%",
				thread_label(order[i].second), t.prio, cpu.c_str(), percent(t.running, n), percent(t.waiting, n), percent(t.suspended, n), percent(t.both, n),
				percent(t.stopped, n), percent(t.in_slot, n), percent(t.behind, n), percent(t.out, n), percent(t.in_syscall, n));

			std::vector<std::pair<u64, u32>> by_syscall;

			for (const auto& [code, stages] : t.syscalls)
			{
				u64 total = 0;

				for (const u64 s : stages)
				{
					total += s;
				}

				by_syscall.emplace_back(total, code);
			}

			std::sort(by_syscall.begin(), by_syscall.end(), std::greater<>());

			for (usz k = 0; k < by_syscall.size() && k < 3; k++)
			{
				line += (k ? ", " : ": ") + syscall_share(by_syscall[k].second, t.syscalls.at(by_syscall[k].second), n);
			}

			ps5::log::info("PROF", "%s", line.c_str());

			// A thread that runs guest code most of the time: where. The words are the PPC instructions around the
			// address, as they are in memory (big-endian), for a disassembler.
			if (percent(t.running, n) >= 30.0 && hot_reports < 3)
			{
				hot_reports++;

				std::vector<std::pair<u64, u32>> hot;

				for (const auto& [cia, count] : t.hot)
				{
					hot.emplace_back(count, cia);
				}

				std::sort(hot.begin(), hot.end(), std::greater<>());

				for (usz k = 0; k < hot.size() && k < 2; k++)
				{
					const u32 from = (hot[k].second & ~3u) - 24;
					std::string words;

					if (vm::check_addr(from, vm::page_readable, 64))
					{
						for (u32 w = 0; w < 16; w++)
						{
							words += fmt::format(" %08x", static_cast<u32>(vm::read32(from + w * 4)));
						}
					}
					else
					{
						words = " (not readable)";
					}

					ps5::log::info("PROF", "    hot %.0f%% at 0x%08x; code from 0x%08x:%s", percent(hot[k].first, n), hot[k].second, from, words.c_str());
				}
			}
		}

		// What the GPU and the driver did in the same window (video/ps5_gpuprof.cpp; nothing unless ps5.yml wants it: "Profile GPU").
		ps5::gpuprof::report(wall);

		// Which SPU programs the SPUs ran (platform/ps5_spu_prof.cpp).
		ps5::spuprof::report(wall, last);

		ps5::log::flush();

		// The next window.
		s_win = window{};
		s_win.started_ns = now;
	}
}

// The hooks of the core (declared where they are called: lv2.cpp, sys_fs.cpp).
u64 ps5_prof_begin(ppu_thread& ppu, u64 code)
{
	if (!s_on.load(std::memory_order_relaxed))
	{
		return 0;
	}

	const u32 slot = ppu.id & (c_thread_slots - 1);
	s_current[slot].store(static_cast<u16>(code + 1), std::memory_order_relaxed);
	s_stage[slot].store(1, std::memory_order_relaxed);
	s_arg[slot].store(ppu.gpr[3], std::memory_order_relaxed);

	if (code == 141)
	{
		caller_count(slot, ppu);
	}

	return now_ns();
}

void ps5_prof_end(ppu_thread& ppu, u64 code, u64 began)
{
	// Off (as in every game but a profiled one), ps5_prof_begin wrote nothing, so there is nothing to clear: the threads' slots share cache
	// lines, and a store here after every syscall passed those lines between the cores of all the threads that make syscalls. (AI-assisted)
	if (!began)
	{
		return;
	}

	const u32 slot = ppu.id & (c_thread_slots - 1);
	s_current[slot].store(0, std::memory_order_relaxed);
	s_stage[slot].store(0, std::memory_order_relaxed);

	const u64 ns = now_ns() - began;
	syscall_counter& c = s_syscalls[code];
	c.calls.fetch_add(1, std::memory_order_relaxed);
	c.nanos.fetch_add(ns, std::memory_order_relaxed);
	raise_max(c.longest, ns);

	if (sync_code(code))
	{
		const u64 arg = s_arg[slot].load(std::memory_order_relaxed);
		sync_count(slot, code, code == 141 ? usleep_bucket(arg) : arg, ns);
	}
}

u64 ps5_prof_clock()
{
	return s_on.load(std::memory_order_relaxed) ? now_ns() : 0;
}

void ps5_prof_stage(ppu_thread& ppu, u32 stage)
{
	if (s_on.load(std::memory_order_relaxed))
	{
		s_stage[ppu.id & (c_thread_slots - 1)].store(static_cast<u8>(stage), std::memory_order_relaxed);
	}
}

void ps5_prof_fs(u32 op, u64 requested, u64 done, u64 t0, u64 t1, u64 t2, u64 t3)
{
	if (!t0 || op > 1)
	{
		return;
	}

	const u64 t4 = now_ns();
	fs_counter& c = s_fs[op];
	c.calls.fetch_add(1, std::memory_order_relaxed);
	c.requested.fetch_add(requested, std::memory_order_relaxed);
	c.done.fetch_add(done, std::memory_order_relaxed);
	c.sleep_ns.fetch_add(t1 - t0, std::memory_order_relaxed);
	c.lock_ns.fetch_add(t2 - t1, std::memory_order_relaxed);
	c.host_ns.fetch_add(t3 - t2, std::memory_order_relaxed);
	c.wake_ns.fetch_add(t4 - t3, std::memory_order_relaxed);
	raise_max(c.longest_lock, t2 - t1);
	raise_max(c.longest_host, t3 - t2);
	raise_max(c.longest_wake, t4 - t3);
}

namespace ps5::prof
{
	void start(u32 report_seconds)
	{
		if (report_seconds == 0 || s_on.load())
		{
			return;
		}

		for (u32 i = 0; i < c_syscalls; i++)
		{
			s_syscalls[i].calls = 0;
			s_syscalls[i].nanos = 0;
			s_syscalls[i].longest = 0;
			s_prev_calls[i] = 0;
			s_prev_nanos[i] = 0;
		}

		for (u32 op = 0; op < 2; op++)
		{
			s_fs[op].calls = 0;
			s_fs[op].requested = 0;
			s_fs[op].done = 0;
			s_fs[op].sleep_ns = 0;
			s_fs[op].lock_ns = 0;
			s_fs[op].host_ns = 0;
			s_fs[op].wake_ns = 0;
			s_fs[op].longest_lock = 0;
			s_fs[op].longest_host = 0;
			s_fs[op].longest_wake = 0;
			s_prev_fs[op] = fs_totals{};
		}

		for (u32 i = 0; i < c_thread_slots; i++)
		{
			s_current[i] = 0;
			s_stage[i] = 0;
		}

		s_prev_process_cpu = process_cpu_seconds();
		s_prev_process_clock = process_clock_seconds();

		// The OS threads' CPU times as they are now, so that the first window counts only its own time.
		s_os_prev_runtime.clear();
		s_os_prev_ns = 0;
		s_next_os_look_ns = 0;
		s_told_os_error = false;
#ifdef RPCS3_PS5_HOST
		s_os_list_from_kernel = std::getenv("PS5_PROFILE_OWN_THREAD_LIST") == nullptr;
#else
		s_os_list_from_kernel = false;
#endif

		if (std::vector<os_thread> threads; read_os_threads(threads))
		{
			for (const os_thread& th : threads)
			{
				s_os_prev_runtime[th.tid] = th.runtime_us;
			}

			s_os_prev_ns = now_ns();
			if (s_os_list_from_kernel)
			{
				ps5::log::info("PROF", "the kernel lists %zu OS thread(s) of this process; each report says which ones used CPU and on which CPUs", threads.size());
			}
			else
			{
				ps5::log::info("PROF", "the program's own list has %zu thread(s) so far (the console gives a title no list of its threads); each report says which ones used CPU", threads.size());
			}
		}
		else
		{
			s_told_os_error = true;
			ps5::log::info("PROF", "the thread list is not available (%s): the report has no per-OS-thread lines", s_os_threads_error.c_str());
		}

		// Once per run of the title: whether the per-thread CPU clocks tell threads apart, and what the priorities are (ps5_thread.h).
		if (static bool told = false; !std::exchange(told, true))
		{
			ps5::log::info("PROF", "%s", ps5::thread::check_cpu_clocks().c_str());
			ps5::log::info("PROF", "priorities: %s", ps5::thread::priority_report().c_str());
		}

		s_names.clear();
		s_prev_cpu.clear();
		s_win = window{};
		s_win.started_ns = now_ns();
		s_report_seconds = report_seconds;
		s_next_report_ns = s_win.started_ns + static_cast<u64>(report_seconds) * 1'000'000'000ull;

		ps5::log::info("PROF", "profiler on, a report every %u s: PPU Threads %u, Sleep Timers Accuracy %s, Max CPU Preempt Count %u, PPU decoder %s, SPU decoder %s", report_seconds,
			static_cast<u32>(g_cfg.core.ppu_threads.get()), fmt::format("%s", g_cfg.core.sleep_timers_accuracy.get()).c_str(), static_cast<u32>(g_cfg.core.max_cpu_preempt_count_per_frame.get()),
			fmt::format("%s", g_cfg.core.ppu_decoder.get()).c_str(), fmt::format("%s", g_cfg.core.spu_decoder.get()).c_str());

		// The GPU profile counts from here (the game's own Vulkan use; the shelf's before it is not counted).
		ps5::gpuprof::reset_all();
		ps5::gpuprof::set_active(true);

		// The SPU profile's sampler (platform/ps5_spu_prof.cpp).
		ps5::spuprof::start();

		s_on.store(true);
	}

	void stop()
	{
		if (!s_on.load())
		{
			return;
		}

		report(true);
		ps5::gpuprof::set_active(false);
		ps5::spuprof::stop();
		s_on.store(false);
	}

	bool enabled()
	{
		return s_on.load(std::memory_order_relaxed);
	}

	void cut(const std::string& why)
	{
		if (!s_on.load(std::memory_order_relaxed))
		{
			return;
		}

		// A window just begun (the first mode, applied as the game starts) has nothing to report: it goes on under the new settings.
		if (s_win.samples < 20)
		{
			return;
		}

		ps5::log::info("PROF", "the window ends early: %s", why.c_str());
		report(false);
		s_next_report_ns = now_ns() + static_cast<u64>(s_report_seconds) * 1'000'000'000ull;
	}

	void poll()
	{
		if (!s_on.load(std::memory_order_relaxed))
		{
			return;
		}

		ps5::gpuprof::poll(); // reads the timestamps of the command buffers that have finished
		sample_once();
		ps5::spuprof::sample(); // which SPU program each SPU thread runs

		if (now_ns() >= s_next_report_ns)
		{
			report(false);
			s_next_report_ns = now_ns() + static_cast<u64>(s_report_seconds) * 1'000'000'000ull;
		}
	}

	namespace
	{
		double mb_per_second(u64 bytes, u64 ns)
		{
			return ns ? static_cast<double>(bytes) * 1e9 / static_cast<double>(ns) / 1048576.0 : 0.0;
		}

		// One phase of the benchmark: step(position) does one block and returns how many bytes it moved (0 ends the phase).
		struct phase_result
		{
			u64 bytes = 0;
			u64 ns = 0;
			double mbps() const { return mb_per_second(bytes, ns); }
		};

		phase_result run_phase(const char* name, u64 total, u32 limit_seconds, const std::function<u64(u64)>& step)
		{
			constexpr u64 chunk = 32ull << 20;
			const u64 limit_ns = static_cast<u64>(limit_seconds) * 1'000'000'000ull; // a slow disk must not hold the boot for minutes

			const u64 begin = now_ns();
			u64 chunk_begin = begin;
			u64 done = 0;
			u64 chunk_done = 0;

			while (done < total && !ps5::platform::exit_requested())
			{
				if (now_ns() - begin >= limit_ns)
				{
					ps5::log::info("FSBENCH", "  %s: stopped after %u s", name, limit_seconds);
					break;
				}

				const u64 got = step(done);

				if (!got)
				{
					break;
				}

				done += got;
				chunk_done += got;

				if (chunk_done >= chunk)
				{
					const u64 t = now_ns();
					ps5::log::info("FSBENCH", "  %s: %llu MB done, the last 32 MB at %.1f MB/s", name, static_cast<unsigned long long>(done >> 20), mb_per_second(chunk_done, t - chunk_begin));
					chunk_begin = t;
					chunk_done = 0;
				}
			}

			phase_result result{done, now_ns() - begin};
			ps5::log::info("FSBENCH", "%s: %llu MB in %.2f s = %.1f MB/s", name, static_cast<unsigned long long>(done >> 20), static_cast<double>(result.ns) / 1e9, result.mbps());
			return result;
		}

		// The biggest disc image in the games folder, or an empty string.
		std::string biggest_iso()
		{
			std::string best;
			u64 best_size = 0;

			for (const auto& entry : fs::dir(ps5::paths::games_dir()))
			{
				if (entry.is_directory || entry.size <= best_size)
				{
					continue;
				}

				std::string lower = entry.name;
				std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

				if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".iso") == 0)
				{
					best = ps5::paths::games_dir() + entry.name;
					best_size = entry.size;
				}
			}

			return best;
		}
	}

	bench_result fs_bench(u32 megabytes)
	{
		megabytes = std::clamp<u32>(megabytes, 32, 4096);
		const u64 total = static_cast<u64>(megabytes) << 20;
		const std::string tmp = rpcs3::utils::get_hdd0_dir() + "ps5-fs-bench.tmp";

		ps5::log::info("FSBENCH", "start: %u MB per test, file %s", megabytes, tmp.c_str());

		std::vector<u8> block(1u << 20);

		for (usz i = 0; i < block.size(); i++)
		{
			block[i] = static_cast<u8>((i * 2654435761ull) >> 24);
		}

		std::string text;
		const auto add = [&](const char* name, const phase_result& r)
		{
			text += fmt::format("%s%s %.1f MB/s", text.empty() ? "" : ", ", name, r.mbps());
		};

		{
			fs::file file(tmp, fs::rewrite);

			if (!file)
			{
				return {false, fmt::format("cannot create %s: %s", tmp, fs::g_tls_error)};
			}

			add("write 32K", run_phase("write, 32 KB blocks", total, 30, [&](u64) { return file.write(block.data(), 32 * 1024); }));

			const u64 sync_begin = now_ns();
			file.sync();
			ps5::log::info("FSBENCH", "sync after the write: %.1f ms", static_cast<double>(now_ns() - sync_begin) / 1e6);
		}

		{
			fs::file file(tmp);

			if (file)
			{
				add("read 32K", run_phase("read back, 32 KB blocks", total, 10, [&](u64) { return file.read(block.data(), 32 * 1024); }));
			}
		}

		if (const std::string iso_path = biggest_iso(); !iso_path.empty())
		{
			fs::file iso(iso_path);

			if (iso && iso.size() > total * 4)
			{
				ps5::log::info("FSBENCH", "disc image %s, %llu MB", iso_path.c_str(), static_cast<unsigned long long>(iso.size() >> 20));

				iso.seek(iso.size() / 4 & ~0xFFFFFull);
				add("iso 32K", run_phase("disc image read, 32 KB blocks", total, 10, [&](u64) { return iso.read(block.data(), 32 * 1024); }));

				iso.seek(iso.size() / 2 & ~0xFFFFFull);
				add("iso 1M", run_phase("disc image read, 1 MB blocks", total, 10, [&](u64) { return iso.read(block.data(), block.size()); }));

				// The installer's pattern: a read from the disc image, then a write to the hard disk, block by block.
				iso.seek(iso.size() * 3 / 4 & ~0xFFFFFull);
				fs::file out(tmp, fs::rewrite);

				if (out)
				{
					add("copy 32K", run_phase("copy disc image to hdd0, 32 KB blocks", total, 20, [&](u64)
					{
						const u64 got = iso.read(block.data(), 32 * 1024);
						return got ? out.write(block.data(), got) : 0;
					}));
				}
			}
			else
			{
				ps5::log::info("FSBENCH", "no disc image bigger than %llu MB in %s: the disc tests are skipped", static_cast<unsigned long long>((total * 4) >> 20), ps5::paths::games_dir().c_str());
			}
		}

		fs::remove_file(tmp);
		ps5::log::info("FSBENCH", "done: %s", text.c_str());
		return {true, text};
	}
}
