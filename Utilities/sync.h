#pragma once

/* For internal use. Don't include. */

#include "util/types.hpp"
#include "util/dyn_lib.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <ctime>
#elif __linux__
#include <sys/syscall.h>
#include <linux/futex.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#elif __APPLE__
#include <os/os_sync_wait_on_address.h>
#elif defined(RPCS3_PLATFORM_PS5)
#include <sys/types.h>
#include <sys/umtx.h>
#include <cerrno>
#include <ctime>
#endif

#ifdef _WIN32
DYNAMIC_IMPORT("ntdll.dll", NtWaitForKeyedEvent, NTSTATUS(HANDLE, PVOID Key, BOOLEAN Alertable, PLARGE_INTEGER Timeout));
DYNAMIC_IMPORT("ntdll.dll", NtReleaseKeyedEvent, NTSTATUS(HANDLE, PVOID Key, BOOLEAN Alertable, PLARGE_INTEGER Timeout));
DYNAMIC_IMPORT("ntdll.dll", NtWaitForSingleObject, NTSTATUS(HANDLE Handle, BOOLEAN Alertable, PLARGE_INTEGER Timeout));
DYNAMIC_IMPORT("ntdll.dll", NtDelayExecution, NTSTATUS(BOOLEAN Alertable, PLARGE_INTEGER DelayInterval));
DYNAMIC_IMPORT("ntdll.dll", NtWaitForAlertByThreadId, NTSTATUS(PVOID Address, PLARGE_INTEGER Timeout));
DYNAMIC_IMPORT("ntdll.dll", NtAlertThreadByThreadId, NTSTATUS(DWORD_PTR ThreadId));

constexpr NTSTATUS NTSTATUS_SUCCESS = 0;
constexpr NTSTATUS NTSTATUS_ALERTED = 0x101;
constexpr NTSTATUS NTSTATUS_TIMEOUT = 0x102;
#endif

#ifdef __linux__
#ifndef SYS_futex_waitv
#if defined(ARCH_X64) || defined(ARCH_ARM64)
#define SYS_futex_waitv 449
#endif
#endif

#ifndef FUTEX_32
#define FUTEX_32 2
#endif

#ifndef FUTEX_WAITV_MAX
#define FUTEX_WAITV_MAX 128
struct futex_waitv
{
	__u64 val;
	__u64 uaddr;
	__u32 flags;
	__u32 __reserved;
};
#endif
#else

#include <condition_variable>

enum
{
	FUTEX_PRIVATE_FLAG = 0,
	FUTEX_WAIT = 0,
	FUTEX_WAIT_PRIVATE = FUTEX_WAIT,
	FUTEX_WAKE = 1,
	FUTEX_WAKE_PRIVATE = FUTEX_WAKE,
	FUTEX_BITSET = 2,
	FUTEX_WAIT_BITSET = FUTEX_WAIT | FUTEX_BITSET,
	FUTEX_WAIT_BITSET_PRIVATE = FUTEX_WAIT_BITSET,
	FUTEX_WAKE_BITSET = FUTEX_WAKE | FUTEX_BITSET,
	FUTEX_WAKE_BITSET_PRIVATE = FUTEX_WAKE_BITSET,
};
#endif

inline int futex(volatile void* uaddr, int futex_op, uint val, const timespec* timeout = nullptr, [[maybe_unused]] uint mask = 0)
{
#ifdef __linux__
	return syscall(SYS_futex, uaddr, futex_op, static_cast<int>(val), timeout, nullptr, static_cast<int>(mask));
#elif __APPLE__
	switch (futex_op)
	{
	case FUTEX_WAIT_PRIVATE:
	case FUTEX_WAIT_BITSET_PRIVATE:
	{
		if (timeout)
		{
			const uint64_t nsec = timeout->tv_nsec + timeout->tv_sec * 1000000000ull;
			return os_sync_wait_on_address_with_timeout(const_cast<void*>(uaddr), static_cast<uint64_t>(val), sizeof(uint), OS_SYNC_WAIT_ON_ADDRESS_NONE, OS_CLOCK_MACH_ABSOLUTE_TIME, nsec);
		}
		else
		{
			return os_sync_wait_on_address(const_cast<void*>(uaddr), static_cast<uint64_t>(val), sizeof(uint), OS_SYNC_WAIT_ON_ADDRESS_NONE);
		}
	}

	case FUTEX_WAKE_PRIVATE:
	case FUTEX_WAKE_BITSET_PRIVATE:
	{
		for (;;)
		{
			int ret = 0;
			if (val == INT32_MAX)
			{
				ret = os_sync_wake_by_address_all(const_cast<void*>(uaddr), sizeof(uint), OS_SYNC_WAKE_BY_ADDRESS_NONE);
			}
			else if (val-- >= 0)
			{
				ret = os_sync_wake_by_address_any(const_cast<void*>(uaddr), sizeof(uint), OS_SYNC_WAKE_BY_ADDRESS_NONE);
			}
			if (val <= 0 || val == INT32_MAX || (ret < 0 && errno == ENOENT))
			{
				return ret;
			}
		}
	}
	}
	errno = EINVAL;
	return -1;
#elif defined(RPCS3_PLATFORM_PS5)
	// RPCS3-PS5 (TB15.3): the console's kernel is FreeBSD's, whose _umtx_op waits on and wakes a private 32-bit word as Linux's
	// private futex does (libkernel exports it to titles). Up to TB15.2 the atomic wait engine (rpcs3/util/atomic.cpp) used its
	// USE_STD branch on the console instead: a std::mutex and std::condition_variable per waiter, so every wake-up was a mutex lock
	// and unlock plus pthread_cond_broadcast, which is _umtx_op(UMTX_OP_CV_BROADCAST) on the kernel's condition variable. Midnight
	// Club LA's SPU threads were inside that call for 8-25 % of their time on a CPU (ripwatch, TB15.2), and in system calls for
	// 56-66 % in a busy minute. UMTX_OP_WAKE_PRIVATE takes the wait queue's lock only; CV_BROADCAST also marks the queue busy, as the
	// waiter's UMTX_OP_CV_WAIT does, which the SPU threads' timed reservation waits enter and leave every 100 us.
	switch (futex_op)
	{
	case FUTEX_WAIT_PRIVATE:
	{
		// Returns at once when the word no longer holds val, as futex() does (FreeBSD returns 0 there, Linux EAGAIN: the callers
		// look at the word again either way). The timeout is relative, on the monotonic clock.
		::_umtx_time ut{};
		void* size = nullptr;
		void* ptime = nullptr;

		if (timeout)
		{
			ut._timeout = *timeout;
			ut._flags = 0;
			ut._clockid = CLOCK_MONOTONIC;
			size = reinterpret_cast<void*>(sizeof(ut));
			ptime = &ut;
		}

		return ::_umtx_op(const_cast<void*>(uaddr), UMTX_OP_WAIT_UINT_PRIVATE, val, size, ptime);
	}
	case FUTEX_WAKE_PRIVATE:
	{
		return ::_umtx_op(const_cast<void*>(uaddr), UMTX_OP_WAKE_PRIVATE, val, nullptr, nullptr);
	}
	}

	// The bitset operations have no FreeBSD counterpart; nothing here uses them (atomic.cpp waits on and wakes whole words).
	errno = EINVAL;
	return -1;
#else
	static struct futex_manager
	{
		struct waiter
		{
			uint val;
			uint mask;
			std::condition_variable cv;
		};

		struct bucket_t
		{
			std::mutex mutex;
			std::unordered_multimap<volatile void*, waiter*> map;
		};

		// Not a power of 2 on purpose (for alignment optimiations)
		bucket_t bucks[63];

		int operator()(volatile void* uaddr, int futex_op, uint val, const timespec* timeout, uint mask)
		{
			auto& bucket = bucks[(reinterpret_cast<u64>(uaddr) / 8) % std::size(bucks)];
			auto& mutex = bucket.mutex;
			auto& map = bucket.map;

			std::unique_lock lock(mutex);

			switch (futex_op)
			{
			case FUTEX_WAIT_PRIVATE:
			{
				mask = -1;
				[[fallthrough]];
			}
			case FUTEX_WAIT_BITSET_PRIVATE:
			{
				if (*reinterpret_cast<volatile uint*>(uaddr) != val)
				{
					errno = EAGAIN;
					return -1;
				}

				waiter rec;
				rec.val = val;
				rec.mask = mask;

				// Announce the waiter
				map.emplace(uaddr, &rec);

				int res = 0;

				if (!timeout)
				{
					rec.cv.wait(lock, FN(!rec.mask));
				}
				else if (futex_op == FUTEX_WAIT)
				{
					const auto nsec = std::chrono::nanoseconds(timeout->tv_nsec + timeout->tv_sec * 1000000000ull);

					if (!rec.cv.wait_for(lock, nsec, FN(!rec.mask)))
					{
						res = -1;
						errno = ETIMEDOUT;

						// Cleanup
						for (auto range = map.equal_range(uaddr); range.first != range.second; range.first++)
						{
							if (range.first->second == &rec)
							{
								map.erase(range.first);
								break;
							}
						}
					}
				}
				else
				{
					// TODO: absolute timeout
				}

				return res;
			}

			case FUTEX_WAKE_PRIVATE:
			{
				mask = -1;
				[[fallthrough]];
			}
			case FUTEX_WAKE_BITSET_PRIVATE:
			{
				int res = 0;

				for (auto range = map.equal_range(uaddr); val && range.first != range.second; range.first++)
				{
					auto& entry = *range.first->second;

					if (entry.mask & mask)
					{
						entry.mask = 0;
						entry.cv.notify_one();
						res++;
						val--;
					}
				}

				if (res)
				{
					// Cleanup
					for (auto range = map.equal_range(uaddr); range.first != range.second;)
					{
						if (range.first->second->mask == 0)
						{
							map.erase(range.first);
							range = map.equal_range(uaddr);
							continue;
						}

						range.first++;
					}
				}

				return res;
			}
			}

			errno = EINVAL;
			return -1;
		}
	} g_futex;

	return g_futex(uaddr, futex_op, val, timeout, mask);
#endif
}
