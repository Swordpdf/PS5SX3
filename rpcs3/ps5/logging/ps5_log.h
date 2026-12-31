// RPCS3-PS5: the platform layer's own log.
//
// Every line goes to the console's kernel log (klog, read with a klog client on port 3232) at once until
// <root>/logs/boot.log is open. From then on boot.log has every line, and klog only those a failure is read from:
// stages, the port's own errors, RPCS3's fatal errors and the crash reports. A line to klog holds the thread that
// logs for about 43 us a character (the console's serial port; ps5_log.cpp, put_everywhere). It depends on nothing
// but libc and libkernel, so it works during static initialisation, before RPCS3's own logger exists, and from a
// crash handler's last moments. Lines carry the "[RPCS3-PS5]" prefix and an area tag, e.g. "[RPCS3-PS5][MEM][ERROR] ...".
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

#include <cstdarg>
#include <string>

namespace ps5::log
{
	enum class level
	{
		stage,       // "[RPCS3-PS5] <text>": start-up and shutdown milestones
		info,        // "[RPCS3-PS5][AREA] <text>"
		warning,     // "[RPCS3-PS5][AREA][WARNING] <text>"
		error,       // "[RPCS3-PS5][AREA][ERROR] <text>"
		unsupported, // "[RPCS3-PS5][AREA][UNSUPPORTED] <text>": a path the port does not implement yet
	};

	void vwrite(level lvl, const char* area, const char* fmt, va_list args);

	[[gnu::format(printf, 1, 2)]] void stage(const char* fmt, ...);
	[[gnu::format(printf, 2, 3)]] void info(const char* area, const char* fmt, ...);
	[[gnu::format(printf, 2, 3)]] void warning(const char* area, const char* fmt, ...);
	[[gnu::format(printf, 2, 3)]] void error(const char* area, const char* fmt, ...);
	[[gnu::format(printf, 2, 3)]] void unsupported(const char* area, const char* fmt, ...);

	// Writes a line that is already formatted (no prefix added), to klog and the file.
	void raw(const char* line);

	// The same for lines that come in numbers: to the file, and to klog only when the file does not take lines.
	void to_file(const char* line);

	// The same, but only if the log's lock is free at once: false, and nothing written, if a thread holds it. For a signal handler that
	// goes on afterwards (ps5_crash.cpp): the thread it interrupted may be the one holding the lock, and waiting for it would never end.
	bool try_raw(const char* line);

	// Starts writing to a file (append). Lines logged before are written to it first, as far as they were kept.
	// PS5SX3 (2026-11-22): a file of 4 MiB or more becomes <name>.old.log first (in place of the one before), and the new file begins with
	// its last whole sessions, as many as its last 1 MiB holds (ps5_log.cpp, rotate()).
	bool open_file(const char* path);

	// Writes the lines kept for the file. Lines reach the file in batches (a write costs milliseconds on the
	// console): at every stage line and error, and otherwise at most a second after they were logged, when the
	// next line comes or flush() is called.
	// TB7: no thread that logs waits for the file: a line is copied under the log's lock and written after it, by one thread at a
	// time (the first that finds lines to write). flush() waits for a write in progress (not when its own thread is that writer).
	// When the file system does not finish a write while 64 KiB more lines come, the further ones are left out of the file (the
	// file then says how many; klog has them).
	void flush();

	// Flushes and closes the file; klog output continues.
	void close_file();

	// Milliseconds since the process started (TSC-based; valid from the first call on).
	unsigned long long uptime_ms();

	// m78: how long the log's lock has been held, in milliseconds (0 when it is free), and by which thread (its pthread_t's bits). A
	// thread that logs waits for the lock, so one that keeps it stops every thread that logs: the hang watch looks (ps5_hangwatch.cpp)
	// and then writes to its own file. (TB7: the lock is held for a copy only, no longer through a write to the file.)
	unsigned long long lock_held_ms(std::uintptr_t* owner = nullptr);

	// TB7: how long the thread that writes the file has been inside its write, in milliseconds (0 when no write is in progress), and
	// which thread that is. Nothing that logs waits for it; flush() does, so the hang watch asks first.
	unsigned long long write_busy_ms(std::uintptr_t* owner = nullptr);

	// RPCS3's own logger, as the listener of ps5_log_bridge.cpp sees it: the first fatal-level message since
	// clear_rpcs3_fatal(), as "[channel] first line", or an empty string. A thread that dies on a fatal error does not
	// stop the emulator, so the frontend asks.
	std::string rpcs3_first_fatal();
	void clear_rpcs3_fatal();

	// PS5SX3 TB15.3: the emulator stopped a run (Emulator::Kill's on_stop: a game's end, and the stop inside a restart in place, the
	// home menu's Restart Game or a game that boots another executable): the fatal error of that run is forgotten, so the run that
	// boots next in the same watch loop of ps5_main.cpp's run_program starts without it, and the count of stopped runs goes up (the
	// loop sees a restart in place by it). Returns the forgotten fatal error, "" for none. TB13.1's tester: Formula One Championship
	// Edition's audio thread crashed while the game shut down for the home menu's Restart Game; the restarted game ran, and the old
	// fatal error stopped it 5 s later, before its first frame.
	std::string forget_rpcs3_fatal_at_stop();
	unsigned long long rpcs3_runs_stopped();

	// PS5SX3 (AI-assisted, 2026-12-31): the game was asked to exit (the home menu's Exit Game and Restart Game: Emulator::GracefulShutdown) and
	// ends itself now. A fatal error from here to the stop is its clean-up failing: a game's thread still reads memory that another one has
	// given back, say. The person is leaving anyway, so it stays in both logs, but rpcs3_first_fatal() does not have it: no crash message, no
	// five seconds of a still picture before the shelf is back, no crash in the report.
	void rpcs3_exit_requested();

	// What killed the title when RPCS3 says nothing (ps5_crash.cpp): std::terminate with the exception's type and what(),
	// and SIGABRT, SIGBUS, SIGFPE and SIGTRAP, each with the calling stack as addresses (tools/ps5/symbolize-crash.py). A trace
	// trap (the single-step flag left on by a debugger that let go of the title) is not fatal: it is skipped and logged.
	void attach_crash_reporter();

	// A thread that took a fatal access fault (RPCS3's fault handler, Utilities/Thread.cpp, calls it before it logs the fault): the
	// registers, the stack as addresses, what the kernel says each address in a register is, the memory around the walking register, the
	// title heap's counters and the memory report, to klog and boot.log. The siginfo_t and the ucontext_t of the handler.
	void report_thread_fault(const void* siginfo, void* ucontext);

	// PS5SX3: a thread ends on a fatal error the program raised itself (a check that failed, fmt::throw_exception: thread_ctrl's
	// emergency_exit, Utilities/Thread.cpp, calls it after it logged the error): its calling stack as addresses, to klog and boot.log,
	// for the first few of a run. Without it a report only names the check ("Verification failed ... VKTexture.cpp:136"), and most
	// checks can be reached in several ways.
	void report_fatal_callers();

	// PS5SX3: what the notification says when the title stops, in the player's words, instead of the fault's address: set by the crash
	// report when it knows the cause and what helps (a string literal: a signal handler sets it). nullptr: nothing better is known.
	void set_player_text(const char* text);
	const char* player_text();

	// A thread of RPCS3's own kind reads an address nothing maps, so that RPCS3's fault handler writes the thread fault report (boot.txt's
	// "fault-test" line, and the host harness's check of the report); the thread ends on the fatal error and this returns.
	void thread_fault_test();

	// Sets the single-step flag on this thread, as a debugger that let go of the title can leave it (boot.txt's "trace-test" line, and the
	// host harness's check): the trace trap that follows is skipped with a line in the log, and this returns.
	void trace_trap_test();

	// Ends the title the way boot.txt's "crash-test <what>" line says, to see that report: "terminate" (std::terminate),
	// "throw" (an exception nobody catches), "abort" (abort()) or "bus" (SIGBUS, with the interrupted code's registers and stack).
	[[noreturn]] void crash_test(const std::string& what);
}
