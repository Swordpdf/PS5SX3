// PS5SX3 title runtime: the rest of the libc functions a title cannot import (no module a title's process has exports them).
//
//   qsort_r                     FreeBSD's argument order (the context before the comparison, which takes it first): Mesa's NIR and
//                               shader cache database call it so (util_qsort_adapter). A heap sort: no recursion, no allocation
//   __xuname                    uname(): FreeBSD, 11.0, amd64 (the kernel the console's is derived from)
//   times                       the process's CPU time (getrusage) and a monotonic clock, in clock ticks
//   gmtime_r, localtime_r       the console's libc has only gmtime() and localtime(): UTC computed here; local time is localtime()'s,
//                               copied under a lock
//   arc4random(_buf, _uniform)  the CPU's RDRAND, checked; a counter-based generator where it fails (libc++'s random_device)
//   openlog                     nothing (no system log for a title)
//   popen, pclose               no programs can be started: ENOSYS, ECHILD
//   dladdr                      every address in the title is the title's own file, /app0/eboot.bin (Mesa's shader cache keys on it)
//   getpwuid_r                  no user database: no entry
//   __cxa_thread_atexit_impl    destructors of a thread's thread_local objects, run when it ends (a pthread key destructor, newest first)
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include <dlfcn.h>
#include <pthread.h>
#include <pwd.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__)
#include <cpuid.h>
#endif

extern "C"
{
	// The title's code (the linker script: rpcs3/ps5/platform/runtime/ps5rt.ld).
	extern const char __ps5rt_image_start[] __attribute__((weak));
	extern const char __ps5rt_image_end[] __attribute__((weak));
}

namespace
{
	// ---- sorting ------------------------------------------------------------------------------------------------------------------

	void swap_bytes(char* a, char* b, size_t size)
	{
		while (size--)
		{
			const char t = *a;
			*a++ = *b;
			*b++ = t;
		}
	}

	using compare_r = int (*)(void*, const void*, const void*);

	void sift_down(char* base, size_t root, size_t count, size_t size, void* context, compare_r compare)
	{
		for (;;)
		{
			size_t child = 2 * root + 1;

			if (child >= count)
				return;

			if (child + 1 < count && compare(context, base + child * size, base + (child + 1) * size) < 0)
				child++;

			if (compare(context, base + root * size, base + child * size) >= 0)
				return;

			swap_bytes(base + root * size, base + child * size, size);
			root = child;
		}
	}

	// ---- random numbers -----------------------------------------------------------------------------------------------------------

	std::atomic<uint64_t> g_fallback_state{0};

	uint64_t splitmix64()
	{
		uint64_t z = g_fallback_state.fetch_add(0x9e3779b97f4a7c15ull, std::memory_order_relaxed) + 0x9e3779b97f4a7c15ull;
		z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
		z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
		return z ^ (z >> 31);
	}

	int g_rdrand = -1; // -1 not known yet, 0 no, 1 yes

	bool rdrand64(uint64_t& out)
	{
#if defined(__x86_64__)
		if (g_rdrand < 0)
		{
			unsigned a = 0, b = 0, c = 0, d = 0;
			g_rdrand = __get_cpuid(1, &a, &b, &c, &d) && (c & (1u << 30)) ? 1 : 0;

			// Seed the fallback either way: the time stamp counter and an address.
			uint32_t lo, hi;
			__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
			g_fallback_state.store((uint64_t{hi} << 32 | lo) ^ reinterpret_cast<uintptr_t>(&g_fallback_state), std::memory_order_relaxed);
		}

		if (g_rdrand == 1)
		{
			for (int tries = 0; tries < 10; tries++)
			{
				uint64_t value;
				unsigned char ok;
				__asm__ volatile("rdrand %0; setc %1" : "=r"(value), "=qm"(ok));

				// (Some Zen 2 firmware returned all ones with success set: such a value is not taken.)
				if (ok && value != ~uint64_t{0} && value != 0)
				{
					out = value;
					return true;
				}
			}
		}
#endif
		return false;
	}

	uint64_t random64()
	{
		uint64_t value;
		return rdrand64(value) ? value : splitmix64();
	}

	// ---- thread_local destructors -------------------------------------------------------------------------------------------------

	struct tls_destructor
	{
		void (*destructor)(void*);
		void* object;
		tls_destructor* next;
	};

	pthread_once_t g_tls_once = PTHREAD_ONCE_INIT;
	pthread_key_t g_tls_key;
	bool g_tls_key_ok = false;

	void run_tls_destructors(void* value)
	{
		// Newest first, one at a time: a destructor may register more (a thread_local first used by another's destructor), and those run
		// next, as glibc's do. The key holds the rest of the list meanwhile and is empty at the end.
		auto* head = static_cast<tls_destructor*>(value);

		while (head)
		{
			pthread_setspecific(g_tls_key, head->next);
			head->destructor(head->object);
			std::free(head);
			head = static_cast<tls_destructor*>(pthread_getspecific(g_tls_key));
		}
	}

	void make_tls_key()
	{
		g_tls_key_ok = pthread_key_create(&g_tls_key, run_tls_destructors) == 0;
	}

	pthread_mutex_t g_localtime_mutex = PTHREAD_MUTEX_INITIALIZER;
}

extern "C"
{
	void ps5rt_qsort_r(void* base, size_t count, size_t size, void* context, compare_r compare)
	{
		if (count < 2 || size == 0)
			return;

		char* const b = static_cast<char*>(base);

		for (size_t i = count / 2; i-- > 0;)
			sift_down(b, i, count, size, context, compare);

		for (size_t end = count - 1; end > 0; end--)
		{
			swap_bytes(b, b + end * size, size);
			sift_down(b, 0, end, size, context, compare);
		}
	}

	int ps5rt___xuname(int field_size, void* out)
	{
		if (!out || field_size <= 0)
		{
			errno = EFAULT;
			return -1;
		}

		static const char* const c_fields[] = {"FreeBSD", "ps5", "11.0-PS5", "PS5SX3 title", "amd64"};
		char* const fields = static_cast<char*>(out);

		for (int i = 0; i < 5; i++)
		{
			std::snprintf(fields + static_cast<size_t>(i) * static_cast<size_t>(field_size), static_cast<size_t>(field_size), "%s", c_fields[i]);
		}

		return 0;
	}

	clock_t ps5rt_times(struct tms* out)
	{
		static long ticks = 0;

		if (ticks <= 0)
		{
			ticks = sysconf(_SC_CLK_TCK);

			if (ticks <= 0)
				ticks = 128;
		}

		const auto to_ticks = [](const timeval& t) { return static_cast<clock_t>(t.tv_sec * ticks + t.tv_usec * ticks / 1000000); };

		if (out)
		{
			rusage self{};
			getrusage(RUSAGE_SELF, &self);
			out->tms_utime = to_ticks(self.ru_utime);
			out->tms_stime = to_ticks(self.ru_stime);
			out->tms_cutime = 0;
			out->tms_cstime = 0;
		}

		timespec now{};
		clock_gettime(CLOCK_MONOTONIC, &now);
		return static_cast<clock_t>(now.tv_sec * ticks + now.tv_nsec / (1000000000 / ticks));
	}

	struct tm* ps5rt_gmtime_r(const time_t* when, struct tm* out)
	{
		if (!when || !out)
		{
			errno = EFAULT;
			return nullptr;
		}

		const int64_t t = *when;
		int64_t days = t / 86400;
		int64_t seconds = t % 86400;

		if (seconds < 0)
		{
			seconds += 86400;
			days--;
		}

		// The civil date of a day count (days since 1970-01-01), in 400-year eras of 146,097 days that start on 1 March.
		const int64_t z = days + 719468;
		const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
		const int64_t doe = z - era * 146097;
		const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
		const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
		const int64_t mp = (5 * doy + 2) / 153;
		const int64_t day = doy - (153 * mp + 2) / 5 + 1;
		const int64_t month = mp < 10 ? mp + 3 : mp - 9;
		const int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);

		if (year - 1900 > INT32_MAX || year - 1900 < INT32_MIN)
		{
			errno = EOVERFLOW;
			return nullptr;
		}

		const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
		static const int c_before_month[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};

		*out = {};
		out->tm_sec = static_cast<int>(seconds % 60);
		out->tm_min = static_cast<int>(seconds / 60 % 60);
		out->tm_hour = static_cast<int>(seconds / 3600);
		out->tm_mday = static_cast<int>(day);
		out->tm_mon = static_cast<int>(month - 1);
		out->tm_year = static_cast<int>(year - 1900);
		out->tm_wday = static_cast<int>(((days % 7) + 11) % 7); // 1970-01-01 was a Thursday
		out->tm_yday = c_before_month[month - 1] + static_cast<int>(day) - 1 + (leap && month > 2 ? 1 : 0);
		out->tm_isdst = 0;
#ifdef __FreeBSD__
		out->tm_gmtoff = 0;
		out->tm_zone = const_cast<char*>("UTC");
#endif
		return out;
	}

	struct tm* ps5rt_localtime_r(const time_t* when, struct tm* out)
	{
		if (!when || !out)
		{
			errno = EFAULT;
			return nullptr;
		}

		pthread_mutex_lock(&g_localtime_mutex);
		const struct tm* const local = localtime(when);

		if (local)
		{
			*out = *local;
		}

		pthread_mutex_unlock(&g_localtime_mutex);
		return local ? out : ps5rt_gmtime_r(when, out);
	}

	uint32_t ps5rt_arc4random(void)
	{
		return static_cast<uint32_t>(random64() >> 16);
	}

	void ps5rt_arc4random_buf(void* out, size_t size)
	{
		auto* bytes = static_cast<unsigned char*>(out);

		while (size)
		{
			const uint64_t value = random64();
			const size_t n = size < sizeof(value) ? size : sizeof(value);
			std::memcpy(bytes, &value, n);
			bytes += n;
			size -= n;
		}
	}

	uint32_t ps5rt_arc4random_uniform(uint32_t bound)
	{
		if (bound < 2)
			return 0;

		// Values below 2^32 mod bound would make the low results likelier: drawn again.
		const uint32_t floor = static_cast<uint32_t>(-bound) % bound;

		for (;;)
		{
			const uint32_t value = ps5rt_arc4random();

			if (value >= floor)
				return value % bound;
		}
	}

	void ps5rt_openlog(const char*, int, int)
	{
	}

	FILE* ps5rt_popen(const char*, const char*)
	{
		errno = ENOSYS;
		return nullptr;
	}

	int ps5rt_pclose(FILE*)
	{
		errno = ECHILD;
		return -1;
	}

	int ps5rt_dladdr(const void* address, Dl_info* info)
	{
		const char* const a = static_cast<const char*>(address);

		if (!info || !__ps5rt_image_start || !__ps5rt_image_end || a < __ps5rt_image_start || a >= __ps5rt_image_end)
		{
			return 0;
		}

		info->dli_fname = "/app0/eboot.bin";
		info->dli_fbase = const_cast<char*>(__ps5rt_image_start);
		info->dli_sname = nullptr;
		info->dli_saddr = nullptr;
		return 1;
	}

	int ps5rt_getpwuid_r(uid_t, struct passwd*, char*, size_t, struct passwd** result)
	{
		if (result)
			*result = nullptr;
		return 0;
	}

	int ps5rt___cxa_thread_atexit_impl(void (*destructor)(void*), void* object, void*)
	{
		pthread_once(&g_tls_once, make_tls_key);

		if (!g_tls_key_ok)
		{
			return -1;
		}

		auto* const entry = static_cast<tls_destructor*>(std::malloc(sizeof(tls_destructor)));

		if (!entry)
		{
			return -1;
		}

		entry->destructor = destructor;
		entry->object = object;
		entry->next = static_cast<tls_destructor*>(pthread_getspecific(g_tls_key));
		pthread_setspecific(g_tls_key, entry);
		return 0;
	}
}
