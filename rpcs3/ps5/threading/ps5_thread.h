// RPCS3-PS5: thread placement on the console, and a list of the program's threads.
//
// The console refuses FreeBSD's cpuset_t affinity calls (ERANGE); its own scePthreadSetaffinity and
// scePthreadGetaffinity take a 64-bit CPU mask. A title runs on CPUs 0-12 of the 16 the CPU has.
//
// The console gives a title no list of its own threads (sysctl kern.proc.pid answers ENOENT), so the program keeps one. The threads
// put themselves in it: RPCS3's own thread start (thread_base::initialize in Utilities/Thread.cpp), the naming of a thread
// (thread_base::set_name) and its end (thread_base::finalize) call note_started, note_name and note_ending, and so do the few threads
// the program makes without thread_base (the log writer, the shelf's workers). A thread that a library makes (RADV's, FFmpeg's, the
// console's own) is not in the list; the profiler shows what the list does not account for. (A link-time wrap of pthread_create was
// tried first: the SDK's platform layer, which puts every thread's stack in direct memory, already wraps it.)
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps5::thread
{
	// The calling thread's CPU mask, or 0 when the console does not answer.
	std::uint64_t get_affinity();

	// Moves the calling thread to the CPUs in mask. False (and a log line) on failure.
	bool set_affinity(std::uint64_t mask);

	// The calling thread starts: it is in the list from here on, under name (may be null: it names itself later, or stays unnamed). A
	// second call from the same thread only renames it.
	void note_started(const char* name = nullptr);

	// The calling thread is named (thread_base::set_name). A thread that is not in the list is not added.
	void note_name(const char* name);

	// The calling thread has just made the thread `handle` (its pthread_t): once a placement below is set, the runtime's pthread_create calls this
	// for every thread, libraries' too (platform/runtime/threads/ps5_thread_stacks.h). A new thread gets its maker's CPUs, and the title's threads
	// all have one FIFO priority or a higher one: none hands its CPU to an equal before it waits. So a thread made by one that is alone on a CPU
	// (the game's main_thread with "Dedicated PPU core" or its Title Steps; the RSX thread, which makes the VBlank thread) did not run before its
	// maker slept, not even as far as note_name, which moves it. It goes to the other threads' CPUs at once instead. PS5SX3 (AI-assisted).
	void note_made(std::uintptr_t handle);

	// The calling thread is about to end: it leaves the list (before it ends, so that nobody asks the clock of a thread that is gone),
	// its CPU time goes into the total of the ended threads. Nothing happens for a thread that is not in the list.
	void note_ending();

	// A thread in the list for as long as the object lives: a local object at the top of a thread function.
	class scoped_thread
	{
	public:
		explicit scoped_thread(const char* name) { note_started(name); }
		~scoped_thread() { note_ending(); }
		scoped_thread(const scoped_thread&) = delete;
		scoped_thread& operator=(const scoped_thread&) = delete;
	};

	// One thread of the program.
	struct thread_info
	{
		std::uint64_t id = 0;         // 1, 2, 3 ... in the order the threads started (1 is the main thread if it started first or was the first to ask)
		char name[64]{};              // as the thread named itself (RPCS3's thread_base::set_name), or "" if it did not
		std::uint64_t cpu_us = 0;     // CPU time it has used so far (user and system), microseconds; 0 if its clock cannot be read
		bool cpu_known = false;       // cpu_us is a reading
		std::uint32_t tid = 0;        // the kernel's ID of the thread, 0 if not known
		int priority = -1;            // its priority on the console's scale (256 the highest, 767 the lowest, 700 a new thread's), -1 if not read
		std::uint64_t affinity = 0;   // its CPU mask, 0 if not read
	};

	// The CPU time (user and system, ns) of the thread in the list whose pthread_t is `handle` (thread_base::get_native_id()); false when it is
	// not in the list or its clock cannot be read. On the console a thread's clock is the kernel's clock named by the thread's ID: the console's
	// pthread_getcpuclockid answers the clock of the thread that asks, whatever thread it is asked about.
	bool thread_cpu_ns(std::uint64_t handle, std::uint64_t& ns);

	// Whether those clocks tell threads apart (for the log; about 70 ms): the calling thread's clock by its ID against its own clock, and a
	// spinning thread's against the calling one's.
	std::string check_cpu_clocks();

	// m31, for the host profiler (ps5/platform/ps5_hostprof.h): the oldest thread of the list whose name holds `text`.
	struct listed_thread
	{
		std::uintptr_t handle = 0;  // its pthread_t, as thread_cpu_ns takes it
		std::uint32_t tid = 0;      // the kernel's ID, 0 if not known
		std::uint64_t affinity = 0; // its CPU mask, 0 if the console did not answer
		std::string name;
	};

	bool find_thread(const std::string& text, listed_thread& out);

	// m73c, for the hang watch (ps5/platform/ps5_hangwatch.h): every thread of the list (up to `max`) into the caller's `out`, without
	// allocating or asking the kernel anything (a hang may hold the allocator's or the kernel's locks); not sorted. Returns how many.
	struct handle_entry
	{
		std::uintptr_t handle;
		std::uint64_t id;
		std::uint32_t tid;
		char name[64];
	};

	std::size_t list_handles(handle_entry* out, std::size_t max);

	// The CPU mask of the listed thread whose pthread_t is `handle`: 0 when it is not in the list (any more) or the console does not answer.
	std::uint64_t affinity_of(std::uintptr_t handle);

	// pthread_kill(`handle`, `sig`) while the thread is in the list, under the list's lock, so that it cannot end in between: a thread
	// leaves the list before it ends. False when it is not in the list, or pthread_kill failed.
	bool signal_listed(std::uintptr_t handle, int sig);

	// Priorities. RPCS3 raises a few threads (the RSX thread, cellAudio's, rsxaudio's) and lowers its compilers with
	// thread_ctrl::set_native_priority(+1 / -1, and 0 afterwards), which calls set_native_priority here on the console. POSIX's way (what
	// RPCS3 does on Linux) gives +1 the highest value of the thread's policy (sched_get_priority_max) and -1 the lowest; the console numbers
	// its priorities the other way round (256 is the highest, 767 the lowest, a new thread gets 700), so on the console that way may well
	// give the RSX thread the lowest priority there is. The console's way: +1 gets `high`, -1 `low`, 0 the priority the thread started with.
	enum class priority_scheme
	{
		posix,
		console,
	};

	void set_native_priority(int asked); // for the calling thread
	priority_scheme get_priority_scheme();

	// Sets the way and applies it at once to every thread that has asked for a priority; returns what it did, for the log.
	std::string set_priority_scheme(priority_scheme scheme, int high, int low);

	// The calling thread's policy and priorities, and the POSIX range of each policy: what POSIX's way does on the console.
	std::string priority_report();

	// The threads that exist now, oldest first. ended_us and ended_count (when given) get the CPU time all the threads that have ended used, and how many they were.
	// The calling thread is added to the list if it is not in it (the main thread is not made by pthread_create).
	std::vector<thread_info> list_threads(std::uint64_t* ended_us = nullptr, std::uint64_t* ended_count = nullptr);

	// How many threads did not fit in the list (it has room for c_max_threads at once).
	std::uint64_t dropped_threads();

	// Placement by name (ps5.yml "Thread CPUs", or the core "Audio SPU Core" chooses): when a thread names itself (note_name), the first
	// rule whose text is part of its name moves it to the rule's CPUs; a named thread no rule matches moves to default_mask (0: stays where
	// it is). Threads named before the rules were set keep their CPUs.
	struct pin_rule
	{
		std::string match;
		std::uint64_t mask = 0;
	};

	// Whether a rule's text names a thread: a part of its name. TB15.3: the text "Worker" (any case) also names the compile workers, whose
	// names do not contain it: "RSX.W<n>" (shader pipelines), "SPUW.<n>" (SPU LLVM) and "PPUW.<m>.<n>" (PPU LLVM).
	bool pin_rule_matches(const char* name, const std::string& match);

	void set_pin_rules(std::vector<pin_rule> rules, std::uint64_t default_mask, std::uint64_t usable = 0);

	// PS5SX3 TB19: "Dedicated PPU core" (ps5/launcher/ps5_launcher_switches.h). The CPU the game's main PPU thread gets to itself: CPU 12 when the
	// title has it, else the highest CPU of `usable` (-1: none). Why 12: a title runs on CPUs 0-12 of the 16 (usable 0x1fff), and the hardware
	// threads of a core are adjacent CPUs (0-1, 2-3, ... 10-11, 12-13: probe_topology measures it; "SPU Placement: Spread" is built on it). CPU 12's
	// sibling, 13, is not the title's, so no thread of ours can share its core: one CPU set aside costs one CPU, not a whole core (CPU 10 with
	// 11 kept free, as "Spread Main" does, costs two). God of War: Ascension's Title Steps measured it (TB18.8, a tester's PS5 Pro): main_thread
	// alone on 12, where it had shared its core with an SPU thread 88 % of the time, ran ahead at every SPU load. The SPU spread never uses 12
	// (its CPUs are the first of each whole core, 0 to 10).
	int dedicated_core_cpu(std::uint64_t usable);

	// The rules and the other threads' mask with the dedicated core: "main_thread" first with `cpu` alone (a "main_thread" rule of ps5.yml or a
	// step gives way), and `cpu` taken out of every other rule's mask and of `default_mask` (0, where the console puts them, becomes `usable`
	// without it; a mask that was `cpu` alone, such as the spread's "rsx::thread" on 12, becomes `usable` without it as well). The compile
	// workers' "Worker" 0x1fff becomes 0xfff, and a thread no rule names (the "RSX Offloader" of Multithreaded RSX among them) goes to
	// default_mask, never to `cpu`.
	void plan_dedicated_core(std::vector<pin_rule>& rules, std::uint64_t& default_mask, std::uint64_t usable, int cpu);

	// m28, ps5.yml "SPU Placement: Spread": an SPU thread ("SPU[...") that no rule names gets a CPU of `cpus` to itself, the one the
	// fewest living SPU threads hold (the first of those), kept while it lives; reapply_pins leaves it there. Empty: off.
	void set_spu_spread(std::vector<int> cpus);

	// The rules applied now to every named thread in the list (a change while a game runs): a thread that no rule matches goes to
	// default_mask, or to all of `usable` (the last one given to set_pin_rules) when default_mask is 0. Returns what it did, for the log.
	std::string reapply_pins();

	// Which CPUs are the two hardware threads of one core. A thread doing multiplications on CPU 0 is timed alone, then beside the same
	// work on each other CPU of `usable`: beside its sibling it slows down by about half, beside any other CPU hardly at all. The numbering
	// (adjacent pairs 0-1, 2-3 ..., or n and n+8) follows from CPU 0's sibling and is checked on CPU 2. About 0.3 s.
	struct topology
	{
		bool ok = false;
		std::vector<int> sibling; // by CPU (64 entries): its sibling, or -1 when not known
		std::string text;         // what was measured, for the log
	};

	topology probe_topology(std::uint64_t usable);
}
