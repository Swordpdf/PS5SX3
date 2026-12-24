// RPCS3-PS5: precise short sleeps in place of RPCS3's spinning. See ps5_timing.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_timing.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/threading/ps5_thread.h"

#include "Utilities/Thread.h"
#include "util/sysinfo.hpp"
#include "util/tsc.hpp"
#include "util/asm.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <time.h>

#ifndef RPCS3_PS5_HOST
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace
{
	std::atomic<ps5::timing::sleep_way> s_way{ps5::timing::sleep_way::spin};
	std::atomic<bool> s_precise_usleep{false};
	std::atomic<bool> s_precise_audio{false};
	std::atomic<u32> s_rsx_idle{0};             // ps5::timing::rsx_idle
	std::atomic<u32> s_rsx_sleep_after{500};    // us of an idle stretch before the RSX thread sleeps (Sleep)
	std::atomic<u32> s_rsx_sleep_us{100};       // each sleep (Sleep)

	// The event queue of a thread that sleeps with the high-resolution timer: made at its first sleep, gone with the thread.
	struct thread_queue
	{
		sce_kernel_equeue queue = nullptr;
		bool failed = false;

		~thread_queue()
		{
			if (queue)
			{
				sceKernelDeleteEqueue(queue);
			}
		}
	};

	thread_local thread_queue t_queue;

	bool sleep_hr_timer(u64 usec)
	{
		if (!t_queue.queue && !t_queue.failed)
		{
			if (sceKernelCreateEqueue(&t_queue.queue, "RPCS3 sleep") != 0)
			{
				t_queue.queue = nullptr;
				t_queue.failed = true;
			}
		}

		if (!t_queue.queue)
		{
			return false;
		}

		sce_kernel_timespec ts{static_cast<int64_t>(usec / 1'000'000), static_cast<int64_t>(usec % 1'000'000 * 1000)};

		if (sceKernelAddHRTimerEvent(t_queue.queue, 1, &ts, nullptr) != 0)
		{
			return false;
		}

		// Bounded: a timer that never fires (a kernel that does not know the call as documented) must not hold the thread. A wait that
		// runs out gives the way up for this thread, which then sleeps with nanosleep.
		sce_kernel_event event{};
		int out = 0;
		uint32_t limit = static_cast<uint32_t>(std::min<u64>(usec + 50'000, 0xffff'ffffu));

		if (sceKernelWaitEqueue(t_queue.queue, &event, 1, &out, &limit) != 0 || out != 1)
		{
			t_queue.failed = true;
			sceKernelDeleteEqueue(t_queue.queue);
			t_queue.queue = nullptr;
			return false;
		}

		return true;
	}

	void sleep_with(ps5::timing::sleep_way way, u64 usec)
	{
		switch (way)
		{
		case ps5::timing::sleep_way::nanosleep:
		{
			timespec ts{static_cast<time_t>(usec / 1'000'000), static_cast<long>(usec % 1'000'000 * 1000)};
			::nanosleep(&ts, nullptr);
			return;
		}
		case ps5::timing::sleep_way::kernel_usleep:
			sceKernelUsleep(static_cast<uint32_t>(std::min<u64>(usec, 0xffff'ffffu)));
			return;
		case ps5::timing::sleep_way::hr_timer:
			if (sleep_hr_timer(usec))
			{
				return;
			}

			// No event queue for this thread: nanosleep does it.
			sleep_with(ps5::timing::sleep_way::nanosleep, usec);
			return;
		case ps5::timing::sleep_way::spin:
			break;
		}

		thread_ctrl::wait_for(usec);
	}

	double now_us()
	{
		static const double tsc_per_us = static_cast<double>(utils::get_tsc_freq()) / 1e6;

		if (tsc_per_us > 0.0)
		{
			return static_cast<double>(utils::get_tsc()) / tsc_per_us;
		}

		return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) / 1000.0;
	}

	// The median of what `count` sleeps of `usec` with `way` took, in us.
	double median_sleep(ps5::timing::sleep_way way, u64 usec, u32 count)
	{
		std::vector<double> took;

		for (u32 i = 0; i < count; i++)
		{
			const double start = now_us();
			sleep_with(way, usec);
			took.push_back(now_us() - start);
		}

		std::sort(took.begin(), took.end());
		return took[took.size() / 2];
	}
}

namespace ps5::timing
{
	const char* way_name(sleep_way way)
	{
		switch (way)
		{
		case sleep_way::spin: return "Spin";
		case sleep_way::nanosleep: return "Nanosleep";
		case sleep_way::kernel_usleep: return "Kernel Usleep";
		case sleep_way::hr_timer: return "HR Timer";
		}

		return "?";
	}

	bool parse_way(const std::string& text, sleep_way& way, bool& automatic)
	{
		std::string lower;

		for (const char c : text)
		{
			if (c != ' ' && c != '_' && c != '-')
			{
				lower += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
			}
		}

		automatic = false;

		if (lower == "auto")
		{
			automatic = true;
			return true;
		}

		if (lower == "spin") { way = sleep_way::spin; return true; }
		if (lower == "nanosleep") { way = sleep_way::nanosleep; return true; }
		if (lower == "kernelusleep" || lower == "scekernelusleep") { way = sleep_way::kernel_usleep; return true; }
		if (lower == "hrtimer") { way = sleep_way::hr_timer; return true; }
		return false;
	}

	sleep_way calibrate()
	{
		struct candidate
		{
			sleep_way way;
			double at_100 = 0.0;
			double at_1000 = 0.0;
		};

		std::vector<candidate> candidates{{sleep_way::nanosleep}, {sleep_way::kernel_usleep}, {sleep_way::hr_timer}};
		std::string text;

		for (candidate& c : candidates)
		{
			c.at_100 = median_sleep(c.way, 100, 15);
			c.at_1000 = median_sleep(c.way, 1000, 7);
			text += fmt::format("%s%s: 100 us took %.0f, 1 ms took %.0f", text.empty() ? "" : "; ", way_name(c.way), c.at_100, c.at_1000);
		}

		// The best: the least overshoot, the 100 us sleep weighing most (most of a game's sleeps are that short).
		const auto score = [](const candidate& c) { return (c.at_100 - 100.0) * 2.0 + (c.at_1000 - 1000.0); };
		const candidate best = *std::min_element(candidates.begin(), candidates.end(), [&](const candidate& a, const candidate& b) { return score(a) < score(b); });
		const sleep_way chosen = best.at_100 <= 350.0 ? best.way : sleep_way::spin;

		ps5::log::info("SLEEP", "Sleep Way Auto: %s (median of what the sleeps took, us); chosen: %s%s", text.c_str(), way_name(chosen),
			chosen == sleep_way::spin ? " (none sleeps 100 us within 250 us: RPCS3 keeps spinning)" : "");
		return chosen;
	}

	void set_way(sleep_way way)
	{
		s_way = way;
	}

	sleep_way way()
	{
		return s_way.load(std::memory_order_relaxed);
	}

	void set_precise_usleep(bool on)
	{
		s_precise_usleep = on;
	}

	bool precise_usleep()
	{
		return s_precise_usleep.load(std::memory_order_relaxed) && way() != sleep_way::spin;
	}

	void set_precise_audio_waits(bool on)
	{
		s_precise_audio = on;
	}

	bool precise_audio_waits()
	{
		return s_precise_audio.load(std::memory_order_relaxed) && way() != sleep_way::spin;
	}

	void sleep(u64 usec)
	{
		sleep_with(way(), usec);
	}

	const char* rsx_idle_name(rsx_idle mode)
	{
		switch (mode)
		{
		case rsx_idle::yield: return "Yield";
		case rsx_idle::pause: return "Pause";
		case rsx_idle::sleep: return "Sleep";
		}

		return "?";
	}

	bool parse_rsx_idle(const std::string& text, rsx_idle& mode)
	{
		std::string t;

		for (const char c : text)
		{
			t += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
		}

		if (t == "yield")
		{
			mode = rsx_idle::yield;
			return true;
		}

		if (t == "pause")
		{
			mode = rsx_idle::pause;
			return true;
		}

		if (t == "sleep")
		{
			mode = rsx_idle::sleep;
			return true;
		}

		return false;
	}

	void set_rsx_idle(rsx_idle mode, u32 sleep_after_us, u32 sleep_us)
	{
		s_rsx_sleep_after = sleep_after_us;
		s_rsx_sleep_us = std::max<u32>(sleep_us, 1);
		s_rsx_idle = static_cast<u32>(mode);
	}

	std::string rsx_idle_text()
	{
		const rsx_idle mode = static_cast<rsx_idle>(s_rsx_idle.load());

		if (mode != rsx_idle::sleep)
		{
			return rsx_idle_name(mode);
		}

		return std::string("Sleep after ") + std::to_string(s_rsx_sleep_after.load()) + " us, " + std::to_string(s_rsx_sleep_us.load()) + " us";
	}
}

bool ps5_precise_usleep()
{
	return ps5::timing::precise_usleep();
}

bool ps5_precise_audio_waits()
{
	return ps5::timing::precise_audio_waits();
}

void ps5_precise_sleep(u64 usec)
{
	ps5::timing::sleep(usec);
}

double ps5::timing::probe_core_mhz(u32 runs, u32 adds)
{
	static const double tsc_hz = static_cast<double>(utils::get_tsc_freq());
	double best = 0.0;
	adds &= ~7u;

	for (u32 r = 0; r < runs && adds; r++)
	{
		u64 x = 0;
		const u64 t0 = utils::get_tsc();

		for (u32 i = 0; i < adds; i += 8)
		{
			// Eight adds on one register: each waits for the one before it (one cycle); the loop's own count and branch run beside them.
			__asm__ volatile("add $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0\n\tadd $1, %0" : "+r"(x));
		}

		const u64 t1 = utils::get_tsc();

		if (t1 > t0 && tsc_hz > 0.0)
		{
			best = std::max(best, static_cast<double>(adds) / (static_cast<double>(t1 - t0) / tsc_hz) / 1e6);
		}
	}

	return best;
}

std::string ps5::timing::probe_cpus_text(u32 cpus)
{
	const u64 old_mask = ps5::thread::get_affinity();
	std::string text;

	for (u32 cpu = 0; cpu < cpus && cpu < 64; cpu++)
	{
		if (!ps5::thread::set_affinity(u64{1} << cpu))
		{
			text += fmt::format("%sCPU %u not allowed", text.empty() ? "" : ", ", cpu);
			continue;
		}

		std::this_thread::yield(); // be on it
		text += fmt::format("%sCPU %u %.0f", text.empty() ? "" : ", ", cpu, probe_core_mhz());
	}

	ps5::thread::set_affinity(old_mask);
	return text;
}

// m70: "Usleep Rules". The hook runs on every guest usleep (thousands a second), so the running title's rules sit in a fixed table of
// atomics: a reader takes the count, then the entries; a writer (the frontend's loop, at a game's start or a step) clears the count,
// rewrites the entries and sets the count again. A usleep that races a rewrite may sleep the old or the new time once; nothing worse.
namespace
{
	constexpr u32 c_usleep_rules = 16;

	struct usleep_slot
	{
		std::atomic<u64> lr_asked{0}; // lr << 32 | asked (asked < 2^32)
		std::atomic<u64> to{0};
		std::atomic<u64> hits{0};
	};

	usleep_slot s_usleep_slots[c_usleep_rules];
	std::atomic<u32> s_usleep_count{0};
	std::mutex s_usleep_mutex;                         // the writers
	std::vector<ps5::timing::usleep_rule> s_usleep_all; // every title's rules, under the mutex
	std::string s_usleep_title;                         // the title whose rules are in the table, under the mutex

	void usleep_rebuild()
	{
		s_usleep_count.store(0, std::memory_order_release);
		u32 n = 0;

		for (const auto& rule : s_usleep_all)
		{
			if (n < c_usleep_rules && !s_usleep_title.empty() && rule.title == s_usleep_title)
			{
				s_usleep_slots[n].lr_asked.store(u64{rule.lr} << 32 | (rule.asked & 0xffffffffu), std::memory_order_relaxed);
				s_usleep_slots[n].to.store(rule.to, std::memory_order_relaxed);
				s_usleep_slots[n].hits.store(0, std::memory_order_relaxed);
				n++;
			}
		}

		s_usleep_count.store(n, std::memory_order_release);
	}
}

bool ps5::timing::parse_usleep_rule(const std::string& text, usleep_rule& out, std::string& error)
{
	std::vector<std::string> words;
	std::string word;

	for (char c : text + ' ')
	{
		if (c == ' ' || c == '\t' || c == ',')
		{
			if (!word.empty())
			{
				words.push_back(std::move(word));
				word.clear();
			}
		}
		else
		{
			word += c;
		}
	}

	if (words.size() != 4)
	{
		error = "four words are needed: <title ID> <return address> <microseconds asked, 0 for any> <microseconds slept>";
		return false;
	}

	std::string title = words[0];
	bool ok = title.size() == 9;

	for (char& c : title)
	{
		c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		ok = ok && std::isalnum(static_cast<unsigned char>(c));
	}

	if (!ok)
	{
		error = "the title ID must be 9 letters and digits";
		return false;
	}

	const auto number = [](const std::string& w, u64 max, u64& v) -> bool
	{
		char* end = nullptr;
		const unsigned long long n = std::strtoull(w.c_str(), &end, 0);
		v = n;
		return end && !*end && n <= max;
	};

	u64 lr = 0, asked = 0, to = 0;

	if (!number(words[1], 0xffffffffull, lr) || !lr || lr % 4)
	{
		error = "the return address must be a PPU code address (a multiple of 4, e.g. 0x0033864c)";
		return false;
	}

	if (!number(words[2], 0xffffffffull, asked) || !number(words[3], 10'000'000, to))
	{
		error = "the times must be numbers of microseconds (at most 10 s slept)";
		return false;
	}

	out.title = std::move(title);
	out.lr = static_cast<u32>(lr);
	out.asked = asked;
	out.to = to;
	return true;
}

void ps5::timing::set_usleep_rules(const std::vector<usleep_rule>& rules)
{
	std::lock_guard lock(s_usleep_mutex);
	s_usleep_all = rules;
	usleep_rebuild();
}

void ps5::timing::set_usleep_title(const std::string& title)
{
	std::lock_guard lock(s_usleep_mutex);

	if (s_usleep_title != title)
	{
		s_usleep_title = title;
		usleep_rebuild();
	}
}

std::string ps5::timing::usleep_rules_text()
{
	std::lock_guard lock(s_usleep_mutex);
	std::string text;
	const u32 n = s_usleep_count.load(std::memory_order_acquire);

	for (u32 i = 0; i < n; i++)
	{
		const u64 la = s_usleep_slots[i].lr_asked.load(std::memory_order_relaxed);
		const u32 asked = static_cast<u32>(la);
		text += fmt::format("%s%s 0x%08x %s -> %llu us (%llu times)", text.empty() ? "" : "; ", s_usleep_title, static_cast<u32>(la >> 32),
			asked ? fmt::format("%u us", asked) : std::string("any time"), static_cast<unsigned long long>(s_usleep_slots[i].to.load(std::memory_order_relaxed)),
			static_cast<unsigned long long>(s_usleep_slots[i].hits.load(std::memory_order_relaxed)));
	}

	return text;
}

u64 ps5::timing::apply_usleep_rules(u32 lr, u64 usec)
{
	const u32 n = s_usleep_count.load(std::memory_order_acquire);

	for (u32 i = 0; i < n; i++)
	{
		const u64 la = s_usleep_slots[i].lr_asked.load(std::memory_order_relaxed);

		if (static_cast<u32>(la >> 32) == lr && (static_cast<u32>(la) == 0 || static_cast<u32>(la) == usec))
		{
			s_usleep_slots[i].hits.fetch_add(1, std::memory_order_relaxed);
			return s_usleep_slots[i].to.load(std::memory_order_relaxed);
		}
	}

	return usec;
}

bool ps5::timing::usleep_rules_selftest(std::string& text)
{
	std::vector<usleep_rule> saved_rules;
	std::string saved_title;

	{
		std::lock_guard lock(s_usleep_mutex);
		saved_rules = s_usleep_all;
		saved_title = s_usleep_title;
	}

	u32 checks = 0;
	std::string failed;
	const auto check = [&](bool ok, const char* what)
	{
		checks++;

		if (!ok)
		{
			failed += (failed.empty() ? "" : "; ") + std::string(what);
		}
	};

	usleep_rule r;
	std::string error;
	check(parse_usleep_rule("blus30377 0x0033864c 1000 100", r, error) && r.title == "BLUS30377" && r.lr == 0x0033864c && r.asked == 1000 && r.to == 100, "a rule (title in capitals)");
	check(parse_usleep_rule("NPEA00252, 0x100, 0, 0", r, error) && r.asked == 0 && r.to == 0, "commas, any time, a yield");
	check(!parse_usleep_rule("BLUS3037 0x0033864c 1000 100", r, error), "an 8-letter title refused");
	check(!parse_usleep_rule("BLUS30377 0x0033864d 1000 100", r, error), "an odd address refused");
	check(!parse_usleep_rule("BLUS30377 0x0033864c 1000", r, error), "three words refused");
	check(!parse_usleep_rule("BLUS30377 0x0033864c 1000 20000000", r, error), "over 10 s refused");
	check(!parse_usleep_rule("BLUS30377 0x0033864c 1e3 100", r, error), "not a number refused");

	set_usleep_rules({{"BLUS30377", 0x0033864c, 1000, 100}, {"BLUS30377", 0x100, 0, 0}, {"NPEA00252", 0x0033864c, 1000, 7}});
	set_usleep_title({});
	check(apply_usleep_rules(0x0033864c, 1000) == 1000, "no game: no rule");
	set_usleep_title("BLUS30377");
	check(apply_usleep_rules(0x0033864c, 1000) == 100, "the place and the time asked");
	check(apply_usleep_rules(0x0033864c, 500) == 500, "another time asked");
	check(apply_usleep_rules(0x100, 12345) == 0, "any time asked");
	check(apply_usleep_rules(0x104, 1000) == 1000, "another place");
	check(usleep_rules_text().find("0x0033864c 1000 us -> 100 us (1 times)") != std::string::npos, "the count");
	set_usleep_title("NPEA00252");
	check(apply_usleep_rules(0x0033864c, 1000) == 7 && apply_usleep_rules(0x100, 5) == 5, "another game's rules");
	set_usleep_rules({});
	check(apply_usleep_rules(0x0033864c, 1000) == 1000, "no rules");

	set_usleep_rules(saved_rules);
	set_usleep_title(saved_title);
	text = failed.empty() ? fmt::format("%u checks", checks) : fmt::format("%u checks, failed: %s", checks, failed);
	return failed.empty();
}

u64 ps5_usleep_rule(u32 lr, u64 usec)
{
	return ps5::timing::apply_usleep_rules(lr, usec);
}

std::string ps5::timing::power_text()
{
#ifdef RPCS3_PS5_HOST
	return "not on a console";
#else
	std::string text;

	// libkernel's sceKernelGetCpumode and sceKernelGetCpumodeGame (firmware 11.40, read from their code) are these two sysctls, each a
	// 4-byte integer.
	for (const char* name : {"kern.cpumode", "kern.cpumode_game"})
	{
		int value = 0;
		size_t size = sizeof(value);
		text += text.empty() ? "" : ", ";
		text += ::sysctlbyname(name, &value, &size, nullptr, 0) == 0 ? fmt::format("%s %d", name, value) : fmt::format("%s ? (errno %d)", name, errno);
	}

	// libkernel's sceKernelGetCpuTemperature (the same): open("/dev/sbi", O_RDONLY), ioctl 0x4004a501 (_IOR, 4 bytes out), close.
	if (const int fd = ::open("/dev/sbi", O_RDONLY); fd >= 0)
	{
		u32 value = 0;
		const int r = ::ioctl(fd, 0x4004a501, &value);
		const int error = errno;
		::close(fd);
		text += r == 0 ? fmt::format(", CPU temperature %u", value) : fmt::format(", CPU temperature ? (errno %d)", error);
	}
	else
	{
		text += fmt::format(", /dev/sbi ? (errno %d)", errno);
	}

	return text;
#endif
}

void ps5_rsx_idle(u64 idle_us)
{
	using ps5::timing::rsx_idle;

	switch (static_cast<rsx_idle>(s_rsx_idle.load(std::memory_order_relaxed)))
	{
	case rsx_idle::yield:
		std::this_thread::yield();
		return;
	case rsx_idle::pause:
		break;
	case rsx_idle::sleep:
		if (idle_us >= s_rsx_sleep_after.load(std::memory_order_relaxed))
		{
			ps5::timing::sleep(s_rsx_sleep_us.load(std::memory_order_relaxed));
			return;
		}

		break;
	}

	for (int i = 0; i < 16; i++)
	{
		utils::pause();
	}
}
