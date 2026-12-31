// RPCS3-PS5: what killed the title, when RPCS3 does not say.
//
// RPCS3's own fatal paths (fmt::throw_exception, verify(), ensure(), a guest program's fatal fault) log a reason. Three
// ways to die do not: std::terminate (the core's handler only says "RPCS3 has abnormally terminated": an exception
// nobody caught, a noexcept function that threw, a thread object destroyed while it ran), abort() (SIGABRT, e.g. a
// failed check inside the C++ library) and the signals nothing handles (SIGBUS, SIGFPE, SIGTRAP). The handlers here
// write, to klog and boot.log,
//   - for std::terminate: the type of the exception in flight and its what(),
//   - the thread's name,
//   - the calling stack as addresses, and the address of _start: tools/ps5/symbolize-crash.py turns them into function
//     names with the unstripped build-ps5/rpcs3_ps5.elf,
//   - for a signal, also the registers of the code that was interrupted, and its stack as addresses ("ctx#" lines: the code
//     address it stopped at, then every word of its stack that points into the title's code): on the console the calling stack
//     of a handler stops at the handler, since the unwinder cannot cross the signal frame,
// and then end the title like report_fatal_error() (ps5_log_bridge.cpp) does.
//
// This file is compiled with exceptions on (rpcs3/ps5/CMakeLists.txt): what() needs a try and a catch. The rest of the
// title is built with -fno-exceptions, so an exception thrown by the C++ library passes through its frames.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_program_file.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/memory/vm_ps5.h"

#include "Utilities/Thread.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cxxabi.h>
#include <exception>
#include <fcntl.h>
#include <system_error>
#include <typeinfo>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

[[noreturn]] void report_fatal_error(std::string_view text, bool is_html = false, bool include_help_text = true);

extern "C" void _start();

namespace
{
	constexpr int max_frames = 48;

	struct backtrace_state
	{
		unsigned long long frames[max_frames];
		int count = 0;
	};

	_Unwind_Reason_Code collect_frame(struct _Unwind_Context* context, void* arg)
	{
		auto* state = static_cast<backtrace_state*>(arg);

		if (const auto ip = static_cast<unsigned long long>(_Unwind_GetIP(context)); ip && state->count < max_frames)
		{
			state->frames[state->count++] = ip;
		}

		return _URC_NO_REASON;
	}

	void line(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

	void line(const char* fmt, ...)
	{
		char buf[600];
		std::va_list args;
		va_start(args, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);

		char out[700];
		std::snprintf(out, sizeof(out), "[RPCS3-PS5][CRASH] %s", buf);
		ps5::log::raw(out);
	}

	// What the fault test's thread stores the value it reads in (a store the compiler cannot drop).
	volatile unsigned long long g_thread_fault_test_sink = 0;

	// The registers of interrupted code.
	struct registers
	{
		unsigned long long rip, rsp, rbp, rax, rbx, rcx, rdx, rsi, rdi, r8, r9, r10, r11, r12, r13, r14, r15, trapno, err, flags, cr2;
	};

	bool read_registers(void* uctx, registers& r)
	{
		if (!uctx)
		{
			return false;
		}

		const auto* uc = static_cast<const ucontext_t*>(uctx);

#ifdef __FreeBSD__
		const auto& m = uc->uc_mcontext;
		r.rip = m.mc_rip; r.rsp = m.mc_rsp; r.rbp = m.mc_rbp; r.rax = m.mc_rax; r.rbx = m.mc_rbx; r.rcx = m.mc_rcx; r.rdx = m.mc_rdx; r.rsi = m.mc_rsi; r.rdi = m.mc_rdi;
		r.r8 = m.mc_r8; r.r9 = m.mc_r9; r.r10 = m.mc_r10; r.r11 = m.mc_r11; r.r12 = m.mc_r12; r.r13 = m.mc_r13; r.r14 = m.mc_r14; r.r15 = m.mc_r15;
		r.trapno = static_cast<unsigned long long>(m.mc_trapno); r.err = static_cast<unsigned long long>(m.mc_err); r.flags = static_cast<unsigned long long>(m.mc_rflags);
		r.cr2 = static_cast<unsigned long long>(m.mc_addr);
#else
		const auto& g = uc->uc_mcontext.gregs;
		r.rip = g[REG_RIP]; r.rsp = g[REG_RSP]; r.rbp = g[REG_RBP]; r.rax = g[REG_RAX]; r.rbx = g[REG_RBX]; r.rcx = g[REG_RCX]; r.rdx = g[REG_RDX]; r.rsi = g[REG_RSI]; r.rdi = g[REG_RDI];
		r.r8 = g[REG_R8]; r.r9 = g[REG_R9]; r.r10 = g[REG_R10]; r.r11 = g[REG_R11]; r.r12 = g[REG_R12]; r.r13 = g[REG_R13]; r.r14 = g[REG_R14]; r.r15 = g[REG_R15];
		r.trapno = static_cast<unsigned long long>(g[REG_TRAPNO]); r.err = static_cast<unsigned long long>(g[REG_ERR]); r.flags = static_cast<unsigned long long>(g[REG_EFL]);
		r.cr2 = static_cast<unsigned long long>(g[REG_CR2]);
#endif

		return true;
	}

	// A signal's report: the registers of the interrupted code, and its stack as addresses: the place it stopped at, then the words of
	// its stack (up to 16 KiB from the stack pointer, within the mapping that holds it) that point into the title's code. Those are
	// mostly return addresses; some are stale. The fault is a SIGBUS at a data address when the protection refuses an access, and at
	// the instruction itself for a general protection fault (a jump or a load through a non-canonical pointer).
	void print_context(const siginfo_t* info, const registers& r, backtrace_state& state)
	{
		line("interrupted code: rip=0x%llx rsp=0x%llx rbp=0x%llx flags=0x%llx trap=%llu error code=0x%llx fault address=0x%llx", r.rip, r.rsp, r.rbp, r.flags, r.trapno, r.err, r.cr2);
		line("registers: rax=0x%llx rbx=0x%llx rcx=0x%llx rdx=0x%llx rsi=0x%llx rdi=0x%llx", r.rax, r.rbx, r.rcx, r.rdx, r.rsi, r.rdi);
		line("registers: r8=0x%llx r9=0x%llx r10=0x%llx r11=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx r15=0x%llx", r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15);

		if (info)
		{
			line("signal: code %d, address %p", info->si_code, info->si_addr);
		}

		state.count = 0;
		state.frames[state.count++] = r.rip;

		// The stack: only what the kernel says is one mapping, so the scan cannot fault.
		void* map_start = nullptr;
		void* map_end = nullptr;
		int prot = 0;

		if (r.rsp && sceKernelQueryMemoryProtection(reinterpret_cast<void*>(r.rsp), &map_start, &map_end, &prot) == 0 && (prot & 1))
		{
			const unsigned long long limit = std::min<unsigned long long>(r.rsp + 16384, reinterpret_cast<unsigned long long>(map_end));

			for (unsigned long long at = r.rsp & ~7ull; at + 8 <= limit && state.count < max_frames; at += 8)
			{
				const unsigned long long word = *reinterpret_cast<const unsigned long long*>(at);

				if (ps5::mem::is_title_code(reinterpret_cast<const void*>(word)))
				{
					state.frames[state.count++] = word;
				}
			}
		}
	}

	bool collect_context(const siginfo_t* info, void* uctx, backtrace_state& state)
	{
		registers r{};

		if (!read_registers(uctx, r))
		{
			return false;
		}

		print_context(info, r, state);
		return true;
	}

	// The kernel's phrase for a mapping's kind.
	void kind_text(const sce_kernel_virtual_query_info& q, char* out, size_t size)
	{
		std::snprintf(out, size, "%s%s%s%s%s", q.bits & 1 ? " flexible" : "", q.bits & 2 ? " direct" : "", q.bits & 4 ? " stack" : "", q.bits & 8 ? " pooled" : "", q.bits & 16 ? " committed" : "");
	}

	// What an address is, as the kernel tells it: the mapping that holds it (extent, protection, kind, the name it was mapped under), or,
	// if none does, the next one. "always" asks about a value that could not be an address too (a fault address).
	void describe_address(const char* what, unsigned long long a, bool always)
	{
		if (!always && (a < 0x10000 || (a >> 47) != 0))
		{
			return;
		}

		ps5_heap_stats_t heap{};
		ps5_heap_stats(&heap);

		const char* where = "";

		if (heap.range_bytes && a - heap.range_base < heap.range_bytes)
		{
			where = " (inside the title heap's range)";
		}
		else if (a >= 0x200000000ull && a < 0x300000000ull)
		{
			where = " (inside the GPU window)";
		}

		if ((a >> 47) != 0)
		{
			line("%s = 0x%llx%s: not an address the kernel can map", what, a, where);
			return;
		}

		sce_kernel_virtual_query_info q{};
		int32_t result = sceKernelVirtualQuery(reinterpret_cast<const void*>(a), 0, &q, sizeof(q));
		const bool found = result == 0;

		if (!found)
		{
			std::memset(&q, 0, sizeof(q));
			result = sceKernelVirtualQuery(reinterpret_cast<const void*>(a), 1, &q, sizeof(q));
		}

		if (result != 0)
		{
			line("%s = 0x%llx%s: not mapped, and no mapping follows (0x%08x)", what, a, where, static_cast<unsigned>(result));
			return;
		}

		char name[sizeof(q.name) + 1]{};
		std::memcpy(name, q.name, sizeof(q.name));
		char kind[80];
		kind_text(q, kind, sizeof(kind));

		line("%s = 0x%llx%s: %s [0x%llx, 0x%llx) protection 0x%x, memory type %d,%s name \"%s\"", what, a, where, found ? "mapped:" : "not mapped; the next mapping is",
			reinterpret_cast<unsigned long long>(q.start), reinterpret_cast<unsigned long long>(q.end), static_cast<unsigned>(q.protection), static_cast<int>(q.memory_type), kind, name);
	}

	// Words of memory (four to a line), if the kernel says the start is in a readable mapping.
	void dump_words(const char* what, unsigned long long from, unsigned count)
	{
		from &= ~7ull;

		void* map_start = nullptr;
		void* map_end = nullptr;
		int prot = 0;

		if (from < 0x10000 || (from >> 47) != 0 || sceKernelQueryMemoryProtection(reinterpret_cast<void*>(from), &map_start, &map_end, &prot) != 0 || !(prot & 1))
		{
			line("%s: 0x%llx is not readable memory", what, from);
			return;
		}

		const unsigned long long limit = std::min<unsigned long long>(from + count * 8ull, reinterpret_cast<unsigned long long>(map_end));

		for (unsigned long long at = from; at + 8 <= limit; at += 32)
		{
			unsigned long long w[4] = {};
			const unsigned n = static_cast<unsigned>(std::min<unsigned long long>(4, (limit - at) / 8));

			for (unsigned i = 0; i < n; i++)
			{
				w[i] = *reinterpret_cast<const unsigned long long*>(at + i * 8ull);
			}

			line("%s 0x%llx: %016llx %016llx %016llx %016llx", what, at, w[0], w[1], w[2], w[3]);
		}
	}

	// The words of memory that point into the title heap's range, one level down: 8 words at each (at most `max` of them, the first ones),
	// for the objects an LLVM instruction points to (its block, its operands array).
	void chase_heap_words(const char* what, unsigned long long from, unsigned count, const ps5_heap_stats_t& heap, unsigned max)
	{
		from &= ~7ull;

		void* map_start = nullptr;
		void* map_end = nullptr;
		int prot = 0;

		if (!heap.range_bytes || from < 0x10000 || (from >> 47) != 0 || sceKernelQueryMemoryProtection(reinterpret_cast<void*>(from), &map_start, &map_end, &prot) != 0 || !(prot & 1))
		{
			return;
		}

		const unsigned long long limit = std::min<unsigned long long>(from + count * 8ull, reinterpret_cast<unsigned long long>(map_end));
		unsigned long long seen[16];
		unsigned chased = 0;

		for (unsigned long long at = from; at + 8 <= limit && chased < max && chased < 16; at += 8)
		{
			const unsigned long long word = *reinterpret_cast<const unsigned long long*>(at);

			if (word - heap.range_base >= heap.range_bytes)
			{
				continue;
			}

			bool again = false;

			for (unsigned i = 0; i < chased; i++)
			{
				again |= seen[i] == word;
			}

			if (again)
			{
				continue;
			}

			seen[chased++] = word;
			char label[64];
			std::snprintf(label, sizeof(label), "%s word at 0x%llx points to", what, at);
			dump_words(label, word, 8);
		}
	}

	// What the words around an address are, counted: zero, pointing into the GPU window, pointing into the title heap's range, and the rest.
	// A slab that is mostly zero with one window pointer is a field somebody overwrote; a slab full of window pointers is memory nobody
	// initialised, holding what the GPU driver left in it. Half a window either side of the address, within the one mapping.
	void survey_words(const char* what, unsigned long long center, unsigned long long half_bytes, const ps5_heap_stats_t& heap)
	{
		void* map_start = nullptr;
		void* map_end = nullptr;
		int prot = 0;

		if (center < 0x10000 || (center >> 47) != 0 || sceKernelQueryMemoryProtection(reinterpret_cast<void*>(center), &map_start, &map_end, &prot) != 0 || !(prot & 1))
		{
			line("%s: 0x%llx is not readable memory", what, center);
			return;
		}

		const unsigned long long from = std::max<unsigned long long>((center - half_bytes) & ~7ull, reinterpret_cast<unsigned long long>(map_start));
		const unsigned long long to = std::min<unsigned long long>(center + half_bytes, reinterpret_cast<unsigned long long>(map_end));
		unsigned long long words = 0, zero = 0, window = 0, in_heap = 0, first_window = 0, window_at = 0;

		for (unsigned long long at = from; at + 8 <= to; at += 8)
		{
			const unsigned long long w = *reinterpret_cast<const unsigned long long*>(at);
			words++;

			if (w == 0)
			{
				zero++;
			}
			else if (w - 0x200000000ull < 0x100000000ull)
			{
				if (!window++)
				{
					first_window = w;
					window_at = at;
				}
			}
			else if (heap.range_bytes && w - heap.range_base < heap.range_bytes)
			{
				in_heap++;
			}
		}

		line("%s: the %llu words in [0x%llx, 0x%llx): %llu zero, %llu point into the GPU window, %llu into the heap's range, %llu other", what, words, from, to, zero, window, in_heap,
			words - zero - window - in_heap);

		if (window)
		{
			line("%s: the first window word is 0x%llx at 0x%llx (%lld bytes from the centre)", what, first_window, window_at, static_cast<long long>(window_at - center));
		}
	}

	// The kernel's mappings in [from, to), in address order.
	void list_mappings(const char* what, unsigned long long from, unsigned long long to, unsigned max_lines)
	{
		unsigned long long at = from;
		unsigned lines = 0;

		while (at < to && lines < max_lines)
		{
			sce_kernel_virtual_query_info q{};

			if (sceKernelVirtualQuery(reinterpret_cast<const void*>(at), 1, &q, sizeof(q)) != 0)
			{
				break;
			}

			const auto start = reinterpret_cast<unsigned long long>(q.start);
			const auto end = reinterpret_cast<unsigned long long>(q.end);

			if (start >= to || end <= at)
			{
				break;
			}

			char name[sizeof(q.name) + 1]{};
			std::memcpy(name, q.name, sizeof(q.name));
			char kind[80];
			kind_text(q, kind, sizeof(kind));

			line("%s: [0x%llx, 0x%llx) %llu KiB, protection 0x%x, memory type %d,%s name \"%s\"", what, start, end, (end - start) >> 10, static_cast<unsigned>(q.protection),
				static_cast<int>(q.memory_type), kind, name);
			lines++;
			at = end;
		}

		if (at < to && lines >= max_lines)
		{
			line("%s: more mappings follow 0x%llx", what, at);
		}
	}

	// PS5SX3: is the code that stopped in the part of the program that some consoles load as zeros (ps5_program_file.h)? Then the report
	// says so, with what the file holds there when it is read now, and the notification tells the player what helps.
	void look_at_program_file(unsigned long long rip)
	{
		void* code = nullptr;
		void* code_end = nullptr;
		int prot = 0;

		if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(&_start), &code, &code_end, &prot) != 0)
		{
			return;
		}

		const int fd = ::open("/app0/eboot.bin", O_RDONLY);

		if (fd < 0)
		{
			return;
		}

		static unsigned char s_block[ps5::program_file::hole_bytes]; // (not on the stack of a thread that has just faulted)
		const auto head = ::pread(fd, s_block, 4096, 0);
		const auto place = ps5::program_file::find_code(s_block, head > 0 ? static_cast<std::size_t>(head) : 0);
		const auto got = place.has_hole_range() ? ::pread(fd, s_block, sizeof(s_block), static_cast<off_t>(ps5::program_file::hole_at)) : 0;
		::close(fd);

		const long long at = place.in_file(rip - reinterpret_cast<unsigned long long>(code));
		const unsigned zero = got > 0 ? ps5::program_file::zero_pieces(s_block, static_cast<std::size_t>(got)) : 0;

		if (!ps5::program_file::in_hole(at) && !zero)
		{
			return;
		}

		line("the program file: the console most likely loaded zeros for part of eboot.bin, after its first 64 MiB (seen where PS5SX3 runs from an image or a drive); "
			"the code that stopped is at %lld of the file; read now, %u of the %lld pieces of 4 KiB there are zeros", at, zero, static_cast<long long>(got) / 4096);
		ps5::log::set_player_text("PS5SX3 did not load completely. Start it again. If this comes back, install PS5SX3 as a folder in /data/homebrew/PPSA99303, not as an image or on a USB drive.");
	}

	// The report: what happened (one line), the thread and the calling stack (or, from a signal, the interrupted code's).
	void write_report(const char* what, const siginfo_t* info = nullptr, void* uctx = nullptr)
	{
		line("%s", what);
		line("thread \"%s\" (id %llu)", thread_ctrl::get_name().c_str(), static_cast<unsigned long long>(thread_ctrl::get_tid()));

		backtrace_state context;
		const bool have_context = collect_context(info, uctx, context);

		backtrace_state state;
		_Unwind_Backtrace(collect_frame, &state);

		line("stack (tools/ps5/symbolize-crash.py names the addresses; _start = 0x%llx here)", reinterpret_cast<unsigned long long>(&_start));

		for (int i = 0; i < state.count; i++)
		{
			line("#%d 0x%llx", i, state.frames[i]);
		}

		if (have_context)
		{
			for (int i = 0; i < context.count; i++)
			{
				line("ctx#%d 0x%llx", i, context.frames[i]);
			}
		}

		// Memory at this moment (a failed allocation or thread stack would show here).
		ps5::mem::log_report("at the crash");
	}

	// The type of the exception in flight ("std::system_error"), or an empty string if there is none.
	std::string exception_type()
	{
		const std::type_info* type = abi::__cxa_current_exception_type();

		if (!type)
		{
			return {};
		}

		std::string name = type->name();
		int status = 0;

		if (char* demangled = abi::__cxa_demangle(type->name(), nullptr, nullptr, &status); demangled && status == 0)
		{
			name = demangled;
			std::free(demangled);
		}

		return name;
	}

	// what() of the exception in flight. It needs the C++ unwinder to find this function's catch, so it comes last: if the
	// unwinder cannot (and std::terminate runs again), the report is complete without it.
	std::atomic<bool> s_reading_message{false};

	std::string exception_message()
	{
		s_reading_message = true;

		try
		{
			throw;
		}
		catch (const std::exception& e)
		{
			s_reading_message = false;
			return e.what();
		}
		catch (...)
		{
			s_reading_message = false;
			return {};
		}
	}

	// std::terminate: RPCS3's handler (Utilities/Thread.cpp) is replaced by this one.
	[[noreturn]] void terminate_handler()
	{
		static std::atomic<bool> s_reporting{false};

		if (s_reporting.exchange(true))
		{
			// std::terminate again: inside the report, most likely while reading what() (the unwinder found no catch).
			if (s_reading_message)
			{
				line("what() could not be read: the C++ unwinder found no handler in the report's own frame");
			}

			ps5::platform::exit_title(1);
		}

		const std::string type = exception_type();
		const std::string summary = type.empty() ? std::string("std::terminate was called, with no exception in flight")
		                                         : "uncaught exception " + type;
		write_report(summary.c_str());

		std::string message;

		if (!type.empty())
		{
			message = exception_message();

			if (!message.empty())
			{
				line("what(): %s", message.c_str());
			}
		}

		report_fatal_error("RPCS3 terminated: " + summary + (message.empty() ? "" : ": " + message));
	}

	[[noreturn]] void signal_handler(int sig, siginfo_t* info, void* uctx)
	{
		static std::atomic<bool> s_reporting{false};

		if (s_reporting.exchange(true))
		{
			ps5::platform::exit_title(1);
		}

		const char* name = sig == SIGABRT ? "SIGABRT (abort())" : sig == SIGBUS ? "SIGBUS" : sig == SIGFPE ? "SIGFPE" : sig == SIGTRAP ? "SIGTRAP" : "a signal";
		char summary[160];

		if (sig == SIGABRT || !info)
		{
			std::snprintf(summary, sizeof(summary), "%s (signal %d)", name, sig);
		}
		else
		{
			std::snprintf(summary, sizeof(summary), "%s (signal %d) at address %p", name, sig, info->si_addr);
		}

		write_report(summary, info, uctx);
		report_fatal_error(std::string("RPCS3 was killed by ") + summary);
	}

	// A trace trap: the single-step flag (TF) was on in the thread's flags and fired after one instruction. A debugger that is attached
	// takes that signal before the title sees it, so one that reaches this handler is a flag nobody wants any more, left on by a debugger
	// that let go of the title (homebrew that attaches to programs as they start). TB5: twice the title died at its start with "SIGTRAP
	// at address 8000004ec" (si_code 2, right after a system call instruction in libkernel), once just after the log had been held for
	// 5.9 s (the process stopped while it was attached). The flag is cleared in the interrupted context and the thread goes on, with a
	// line in the log when the log is free. A flag that keeps coming back ends the title as before after so many.
	bool skip_trace_trap(const siginfo_t* info, void* uctx)
	{
		constexpr int trap_trace = 2; // TRAP_TRACE in <sys/signal.h>, on the console and on Linux
		constexpr unsigned long long trace_flag = 0x100; // TF in rflags
		static std::atomic<unsigned> s_skipped{0};

		registers r{};

		if (!info || info->si_code != trap_trace || !read_registers(uctx, r))
		{
			return false;
		}

		const unsigned count = s_skipped.fetch_add(1) + 1;

		if (count > 100)
		{
			return false;
		}

		// PS5SX3 TB16.2: the word at the stack pointer, which the system call's `ret` takes as its way back. One tester's console died at
		// every start 0.9 s in, right after such a trap at 0x8000004ec: the registers were those of an mmap call (rdi 0, rsi 0x8000, rdx 3,
		// rcx 0x1002, r8 -1, r9 0) the title never made, made on the main thread by something outside it while that thread was in the middle
		// of a function (ps5_firmware.cpp install_if_present), and the `ret` took a word of that function's data for an address. When the
		// word is not in code there is no way back for the thread: the title ends here with the SIGTRAP report instead of jumping into it.
		unsigned long long ret_word = 0;
		bool ret_readable = false;
		bool ret_is_code = false;

		{
			void* map_start = nullptr;
			void* map_end = nullptr;
			int prot = 0;
			const auto in = [&](unsigned long long a) { return a >= reinterpret_cast<unsigned long long>(map_start) && a < reinterpret_cast<unsigned long long>(map_end); };

			if (r.rsp >= 0x10000 && (r.rsp >> 47) == 0 && (r.rsp & 7) == 0 && sceKernelQueryMemoryProtection(reinterpret_cast<void*>(r.rsp), &map_start, &map_end, &prot) == 0 &&
				in(r.rsp) && in(r.rsp + 7) && (prot & 1))
			{
				ret_word = *reinterpret_cast<const unsigned long long*>(r.rsp);
				ret_readable = true;
			}

			if (ret_readable && ret_word >= 0x10000 && (ret_word >> 47) == 0 && sceKernelQueryMemoryProtection(reinterpret_cast<void*>(ret_word), &map_start, &map_end, &prot) == 0 &&
				in(ret_word) && (prot & 4))
			{
				ret_is_code = true;
			}
		}

		if (count <= 3)
		{
			char text[400];
			std::snprintf(text, sizeof(text), "[RPCS3-PS5][TRAP] trace trap %u: rax=0x%llx rdi=0x%llx rsi=0x%llx rdx=0x%llx r10=0x%llx rcx=0x%llx r8=0x%llx r9=0x%llx rsp=0x%llx, "
				"the word there %s0x%llx%s", count, r.rax, r.rdi, r.rsi, r.rdx, r.r10, r.rcx, r.r8, r.r9, r.rsp, ret_readable ? "" : "(not readable) ", ret_word,
				!ret_readable ? "" : ret_is_code ? " (in code: a way back)" : " (not in code: no way back)");
			ps5::log::try_raw(text);
		}

		if (ret_readable && !ret_is_code)
		{
			ps5::log::try_raw("[RPCS3-PS5][TRAP] the trace trap is not skipped: the thread's return address is not in code. A program outside the title (a payload "
				"that hooks titles as they start) most likely made a call on this thread and did not take the trap it set; start the title without that payload");
			ps5::log::set_player_text("Another program on this PS5 (a payload) broke into PS5SX3 while it started. Start PS5SX3 again. If this comes back, start it without that payload.");
			return false;
		}

		auto* uc = static_cast<ucontext_t*>(uctx);
#ifdef __FreeBSD__
		uc->uc_mcontext.mc_rflags &= ~static_cast<decltype(uc->uc_mcontext.mc_rflags)>(trace_flag);
#else
		uc->uc_mcontext.gregs[REG_EFL] &= ~static_cast<greg_t>(trace_flag);
#endif

		if (count <= 3)
		{
			char text[300];
			std::snprintf(text, sizeof(text), "[RPCS3-PS5][TRAP] a trace trap at 0x%llx (thread %llu, flags 0x%llx) was skipped: no debugger takes it, so the "
				"single-step flag is cleared and the thread goes on (%u so far; _start = 0x%llx here)", r.rip, static_cast<unsigned long long>(thread_ctrl::get_tid()),
				r.flags, count, reinterpret_cast<unsigned long long>(&_start));
			ps5::log::try_raw(text);
		}

		return true;
	}

	void trap_handler(int sig, siginfo_t* info, void* uctx)
	{
		if (skip_trace_trap(info, uctx))
		{
			return;
		}

		signal_handler(sig, info, uctx);
	}
}

namespace ps5::log
{
	static std::atomic<const char*> s_player_text{nullptr};

	void set_player_text(const char* text)
	{
		s_player_text = text;
	}

	const char* player_text()
	{
		return s_player_text;
	}

	void report_thread_fault(const void* info_ptr, void* uctx)
	{
		static std::atomic<unsigned> s_reports{0};
		static std::atomic<bool> s_listed{false};

		const unsigned number = s_reports.fetch_add(1) + 1;
		const bool first = !s_listed.exchange(true);
		const auto* info = static_cast<const siginfo_t*>(info_ptr);

		registers r{};

		if (!read_registers(uctx, r))
		{
			return;
		}

		line("thread fault report %u: thread \"%s\" (id %llu), %llu ms after the start", number, thread_ctrl::get_name().c_str(),
			static_cast<unsigned long long>(thread_ctrl::get_tid()), ps5::log::uptime_ms());

		backtrace_state context;
		print_context(info, r, context);
		line("stack (tools/ps5/symbolize-crash.py names the addresses; _start = 0x%llx here)", reinterpret_cast<unsigned long long>(&_start));

		for (int i = 0; i < context.count; i++)
		{
			line("ctx#%d 0x%llx", i, context.frames[i]);
		}

		if (first)
		{
			look_at_program_file(r.rip);
		}

		// What the addresses in the registers are, as the kernel and the title's heap see them: a pointer into memory that is not there any
		// more, or into memory that was never the heap's, says what kind of bug this is.
		describe_address("fault address", r.cr2, true);
		describe_address("rax", r.rax, false);
		describe_address("rbx", r.rbx, false);
		describe_address("rcx", r.rcx, false);
		describe_address("rdx", r.rdx, false);
		describe_address("rsi", r.rsi, false);
		describe_address("rdi", r.rdi, false);
		describe_address("r8", r.r8, false);
		describe_address("r9", r.r9, false);
		describe_address("r10", r.r10, false);
		describe_address("r11", r.r11, false);
		describe_address("r12", r.r12, false);
		describe_address("r13", r.r13, false);
		describe_address("r14", r.r14, false);
		describe_address("r15", r.r15, false);
		describe_address("rsp", r.rsp, false);

		// The memory around the register that walks an array (LLVM's loop over an instruction's memory operands keeps its position in rcx),
		// and the one that starts it.
		dump_words("around rcx-8", r.rcx - 8 - 0x50, 24);
		dump_words("at rdx", r.rdx, 8);

		// Registers that hold pointers into the title heap's range: the objects LLVM was working on (the instruction, its basic block, the
		// machine function) are heap memory, so their words say what was written over them. At most eight registers.
		ps5_heap_stats_t heap{};
		ps5_heap_stats(&heap);

		// One level down from the words around rcx-8: what the instruction's own fields (its block, its operands) point to.
		chase_heap_words("around rcx-8", r.rcx - 8 - 0x50, 24, heap, 6);

		// How much of the memory around the instruction looks like the bad value: 32 KiB either side of rcx.
		survey_words("around rcx (32 KiB either side)", r.rcx, 32768, heap);

		// The bad value (rax: the pointer the loop loaded) and the fault address are in the GPU window; if the same low 32 bits at the title
		// heap's base hold objects, the heap's own pointers were changed on their way (a sign of a wrong base, not of stray data).
		if (heap.range_bytes && r.rax - 0x200000000ull < 0x100000000ull)
		{
			dump_words("the heap's words at the same offset as rax", heap.range_base + (r.rax - 0x200000000ull), 12);
		}

		dump_words("at rax", r.rax, 8);

		{
			const struct { const char* name; unsigned long long value; } candidates[] = {
				{"rbx", r.rbx}, {"r12", r.r12}, {"r13", r.r13}, {"r14", r.r14}, {"r15", r.r15}, {"rsi", r.rsi}, {"rdi", r.rdi},
				{"r8", r.r8}, {"r9", r.r9}, {"r10", r.r10}, {"r11", r.r11}, {"rax", r.rax}, {"rdx", r.rdx}, {"rbp", r.rbp},
			};

			unsigned dumped = 0;

			for (const auto& c : candidates)
			{
				if (dumped < 8 && heap.range_bytes && c.value - heap.range_base < heap.range_bytes)
				{
					dump_words(c.name, c.value, 12);
					dumped++;
				}
			}
		}

		// The raw stack: the objects the functions in the stack keep in their frames.
		dump_words("stack", r.rsp, 32);

		if (first)
		{
			// Once: what the kernel has mapped in the console's GPU window, where the bad address of the first report lies, and in the title
			// heap's range (its segments, and what lies between them).
			list_mappings("window", 0x200000000ull, 0x300000000ull, 80);

			if (heap.range_bytes)
			{
				list_mappings("heap range", heap.range_base, heap.range_base + heap.range_bytes, 160);
			}
		}

		ps5::mem::log_fault_report(r.cr2, false);
		ps5::mem::log_report("at the thread fault", first);
	}

	void report_fatal_callers()
	{
		static std::atomic<unsigned> s_reports{0};

		if (s_reports.fetch_add(1) >= 4)
		{
			return;
		}

		backtrace_state state;
		_Unwind_Backtrace(collect_frame, &state);

		// Written as fatal lines, not with line(): "[RPCS3-PS5][CRASH]" makes a run a crash (session_logger/lg_report.c), and a thread can end
		// this way while the player closes the game. "[CRASH] ctx#" is what the tools that read the reports take a stack from.
		char out[400];
		std::snprintf(out, sizeof(out), "[RPCS3-PS5][SIG][FATAL][CRASH] callers of the fatal error: thread \"%s\" (id %llu), %llu ms after the start "
			"(tools/ps5/symbolize-crash.py names the addresses; _start = 0x%llx here)", thread_ctrl::get_name().c_str(),
			static_cast<unsigned long long>(thread_ctrl::get_tid()), ps5::log::uptime_ms(), reinterpret_cast<unsigned long long>(&_start));
		ps5::log::raw(out);

		for (int i = 0; i < state.count; i++)
		{
			std::snprintf(out, sizeof(out), "[RPCS3-PS5][SIG][FATAL][CRASH] ctx#%d 0x%llx", i, state.frames[i]);
			ps5::log::raw(out);
		}
	}

	void attach_crash_reporter()
	{
		// RPCS3's static initialisation sets its own terminate handler before main; this replaces it.
		std::set_terminate(terminate_handler);

		struct ::sigaction sa;
		std::memset(&sa, 0, sizeof(sa));
		sa.sa_flags = SA_SIGINFO;
		sigemptyset(&sa.sa_mask);
		sa.sa_sigaction = signal_handler;

		for (const int sig : {SIGABRT, SIGBUS, SIGFPE, SIGTRAP})
		{
			sa.sa_sigaction = sig == SIGTRAP ? trap_handler : signal_handler;

			if (::sigaction(sig, &sa, nullptr) != 0)
			{
				ps5::log::warning("CRASH", "cannot handle signal %d", sig);
			}
		}
	}

	void trace_trap_test()
	{
		ps5::log::stage("trace test: the single-step flag is set on this thread, as a debugger that let go of the title can leave it");

		// TF on: the instruction after popfq runs, then the trace trap.
		__asm__ volatile("pushfq; orq $0x100, (%%rsp); popfq; nop" ::: "memory", "cc");

		ps5::log::stage("trace test: the thread went on after the trace trap");
	}

	void thread_fault_test()
	{
		ps5::log::stage("fault test: a thread of RPCS3's own kind reads an address nothing maps");

		{
			// RPCS3's fault handler takes it (Utilities/Thread.cpp), writes the thread fault report and ends the thread on the fatal
			// error; the process goes on. The address is far above anything the console or the harness maps.
			named_thread test("Fault Test", []
			{
				const volatile unsigned long long* const bad = reinterpret_cast<const volatile unsigned long long*>(0x100000000000ull);
				g_thread_fault_test_sink = *bad;
			});
		}

		ps5::log::stage("fault test: the thread has ended");
	}

	[[noreturn]] void crash_test(const std::string& what)
	{
		ps5::log::stage("crash test \"%s\": this ends the title on purpose", what.c_str());

		if (what == "throw")
		{
			// An exception nobody catches, from the C++ library's own throw (as a failing mutex or an allocation would).
			throw std::system_error(std::make_error_code(std::errc::invalid_argument), "crash test");
		}

		if (what == "abort")
		{
			std::abort();
		}

		if (what == "bus")
		{
			// A signal that carries the interrupted code's registers and stack ("interrupted code" and "ctx#" lines of the report).
			std::raise(SIGBUS);
		}

		std::terminate();
	}
}
