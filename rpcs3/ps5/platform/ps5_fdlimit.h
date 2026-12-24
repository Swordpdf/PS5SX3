// RPCS3-PS5 (PS5SX3 TB15.3): the title's open file descriptors and their limit (RLIMIT_NOFILE).
//
// Testers' games stopped on "errno=24 Too many open files" in lv2_file::open_raw (Spyro: Dawn of the Dragon 6 s after its boot, Splinter
// Cell Trilogy on the second game of a run, Web of Shadows, Burnout Paradise, Max Payne 3, ...). Upstream's main (rpcs3.cpp) raises the
// limit on Linux and macOS only; the PS5's main (ps5_main.cpp) ran with the console's default and never said what it was. Now:
//   raise():  at the start, the limit as it is (soft and hard), the soft one raised to the hard one, and a higher hard one tried; logged.
//   count():  the descriptors open now (TB16.3: fstat() over 0 .. the limit, at most k_scan_cap, by kind, and the number the next open()
//             gets): at each game's boot and stop, so that descriptors one game leaves behind show up in the next one's report.
//   probe_capacity() (TB16.3): how many more files can be opened, once at the start: the real cap, which RLIMIT_NOFILE does not say.
// Plain POSIX, no RPCS3 or logging dependency: tools/ps5/tests/test-fdlimit-ps5.sh runs it on Linux (RPCS3_PS5_HOST: no sysctl).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef RPCS3_PS5_HOST
#include <sys/sysctl.h>
#endif

namespace ps5::fdlimit
{
	// The highest descriptor count() looks at: a scan costs one fstat() a number (about a microsecond each).
	inline constexpr long long k_scan_cap = 16384;

	// The hard limits raise() asks for, highest first, when the hard limit is below them (the kernel may refuse any of them).
	inline constexpr long long k_wanted_max[] = {65536, 32768, 16384, 8192, 4096};

	struct limits
	{
		long long cur = -1; // RLIM_INFINITY as LLONG_MAX
		long long max = -1;
		int err = 0; // getrlimit()'s errno, 0 when it answered
	};

	inline long long to_ll(rlim_t v)
	{
		return v == RLIM_INFINITY ? 0x7fffffffffffffffLL : static_cast<long long>(v);
	}

	inline limits read()
	{
		limits l;
		struct rlimit r{};

		if (::getrlimit(RLIMIT_NOFILE, &r) != 0)
		{
			l.err = errno;
			return l;
		}

		l.cur = to_ll(r.rlim_cur);
		l.max = to_ll(r.rlim_max);
		return l;
	}

	inline std::string limit_text(long long v)
	{
		return v == 0x7fffffffffffffffLL ? std::string("unlimited") : v < 0 ? std::string("?") : std::to_string(v);
	}

	// A sysctl's integer as text ("?" when there is none: the host, or the console does not answer).
	inline std::string sysctl_text([[maybe_unused]] const char* name)
	{
#ifndef RPCS3_PS5_HOST
		int value = 0;
		size_t size = sizeof(value);

		if (::sysctlbyname(name, &value, &size, nullptr, 0) == 0 && size == sizeof(value))
		{
			return std::to_string(value);
		}

		return "? (errno " + std::to_string(errno) + ")";
#else
		return "?";
#endif
	}

	struct raise_result
	{
		limits before;
		limits after;
		std::string text; // for the log: what was there, what was tried, what it is now
	};

	// Soft limit to the hard one; then a higher hard limit (and the soft one with it), the first of k_wanted_max the kernel takes.
	inline raise_result raise()
	{
		raise_result res;
		res.before = read();

		if (res.before.err)
		{
			res.after = res.before;
			res.text = "getrlimit(RLIMIT_NOFILE) failed (errno " + std::to_string(res.before.err) + "): the limit is left as it is";
			return res;
		}

		res.text = "RLIMIT_NOFILE was " + limit_text(res.before.cur) + " (hard " + limit_text(res.before.max) + ")";

		for (long long want : k_wanted_max)
		{
			if (res.before.max >= want)
			{
				break; // the hard limit is already at least this
			}

			struct rlimit r{};
			r.rlim_cur = static_cast<rlim_t>(want);
			r.rlim_max = static_cast<rlim_t>(want);

			if (::setrlimit(RLIMIT_NOFILE, &r) == 0)
			{
				res.text += "; hard limit raised to " + std::to_string(want);
				break;
			}

			res.text += "; hard " + std::to_string(want) + " refused (errno " + std::to_string(errno) + ")";
		}

		if (const limits now = read(); !now.err && now.cur < now.max)
		{
			struct rlimit r{};
			r.rlim_cur = now.max == 0x7fffffffffffffffLL ? RLIM_INFINITY : static_cast<rlim_t>(now.max);
			r.rlim_max = r.rlim_cur;

			if (::setrlimit(RLIMIT_NOFILE, &r) != 0)
			{
				res.text += "; soft to hard (" + limit_text(now.max) + ") refused (errno " + std::to_string(errno) + ")";
			}
		}

		res.after = read();
		res.text += "; now " + limit_text(res.after.cur) + " (hard " + limit_text(res.after.max) + ")";
		return res;
	}

	// PS5SX3 TB16.3: what a descriptor is (fstat's st_mode), for the census by kind.
	enum class fd_kind
	{
		file,
		dir,
		socket,
		pipe,
		device,
		other, // kqueues, shared memory, ... (fstat answers, with a type none of the above)
	};

	struct census
	{
		int open = 0;      // descriptors open (fstat() answers for them)
		int highest = -1;  // the highest open one
		long long scanned = 0; // 0 .. scanned-1 were looked at
		long long limit = -1;  // the soft limit at the time
		int kinds[6] = {};     // open ones by fd_kind
		int unknown = 0;       // fstat() failed with something else than EBADF (counted apart: neither open nor closed for sure)
		int unknown_errno = 0; // the first such errno
		int lowest_free = -1;  // the lowest descriptor number open() hands out now (-1: the probe open failed, see lowest_free_errno)
		int lowest_free_errno = 0;
	};

	// The lowest free descriptor: the number the kernel gives the next open(), which takes the lowest free one. -1 (and errno) when
	// open() fails: with EMFILE that means none is free. `path` is a file any process may read ("/dev/null" when null).
	inline int lowest_free(const char* path = nullptr, int* err = nullptr)
	{
		const int fd = ::open(path ? path : "/dev/null", O_RDONLY | O_CLOEXEC);

		if (fd < 0)
		{
			if (err)
			{
				*err = errno;
			}

			return -1;
		}

		::close(fd);
		return fd;
	}

	// TB16.3: fstat() over 0 .. the limit (at most k_scan_cap): EBADF says closed. TB16.2 counted with fcntl(F_GETFD) and anything but
	// EBADF as open: on the console every number up to the limit came out open (13952 of 13952, at the start), as fcntl() in a title
	// answers with another error (it answers EACCES to F_SETFL on a socket, ps5_socket.cpp). An fstat() failure other than EBADF is
	// counted apart (unknown) and its errno shown.
	inline census count(const char* probe_path = nullptr)
	{
		census c;
		const limits l = read();
		c.limit = l.err ? -1 : l.cur;
		c.scanned = std::min<long long>(c.limit > 0 ? c.limit : 1024, k_scan_cap);

		for (long long fd = 0; fd < c.scanned; fd++)
		{
			struct ::stat st;

			if (::fstat(static_cast<int>(fd), &st) == 0)
			{
				c.open++;
				c.highest = static_cast<int>(fd);
				const auto m = st.st_mode & S_IFMT;
				const fd_kind k = m == S_IFREG ? fd_kind::file : m == S_IFDIR ? fd_kind::dir : m == S_IFSOCK ? fd_kind::socket :
					m == S_IFIFO ? fd_kind::pipe : (m == S_IFCHR || m == S_IFBLK) ? fd_kind::device : fd_kind::other;
				c.kinds[static_cast<int>(k)]++;
			}
			else if (errno != EBADF)
			{
				if (!c.unknown++)
				{
					c.unknown_errno = errno;
				}
			}
		}

		c.lowest_free = lowest_free(probe_path, &c.lowest_free_errno);
		return c;
	}

	inline std::string census_text(const census& c)
	{
		std::string text = std::to_string(c.open) + " open file descriptors (highest " + std::to_string(c.highest) + ") of a limit of " + limit_text(c.limit);
		text += ": " + std::to_string(c.kinds[0]) + " file(s), " + std::to_string(c.kinds[1]) + " folder(s), " + std::to_string(c.kinds[2]) + " socket(s), " +
			std::to_string(c.kinds[3]) + " pipe(s), " + std::to_string(c.kinds[4]) + " device(s), " + std::to_string(c.kinds[5]) + " other";

		if (c.limit > c.scanned)
		{
			text += " (" + std::to_string(c.scanned) + " looked at)";
		}

		if (c.unknown)
		{
			text += "; " + std::to_string(c.unknown) + " number(s) fstat() answered errno " + std::to_string(c.unknown_errno) + " for";
		}

		text += c.lowest_free >= 0 ? "; the next open() gets " + std::to_string(c.lowest_free) :
			"; the probe open() failed (errno " + std::to_string(c.lowest_free_errno) + ")";
		return text;
	}

	inline std::string census_text()
	{
		return census_text(count());
	}

	// TB16.3: how many more files the title can open now: `path` (a regular file) opened again and again until open() fails or `most`
	// are open, then all closed. The kernel's real cap is what is open now plus `opened` when `err` is EMFILE: RLIMIT_NOFILE said 13952 on
	// the console while the games stopped at ~256 (Spyro: Dawn of the Dragon held 229 files of its own when the 230th failed, in every
	// build from TB3 to TB16.2). Once, at the start: `most` opens of a file take a few ms.
	struct capacity
	{
		int opened = 0;    // opens that worked
		int first_fd = -1; // the first and the last descriptor they got
		int last_fd = -1;
		int err = 0;       // the errno that ended it (0: `most` reached)
	};

	inline capacity probe_capacity(const char* path, int most = 2048)
	{
		capacity cap;
		std::vector<int> fds;
		fds.reserve(static_cast<size_t>(most));

		while (cap.opened < most)
		{
			const int fd = ::open(path, O_RDONLY | O_CLOEXEC);

			if (fd < 0)
			{
				cap.err = errno;
				break;
			}

			if (cap.first_fd < 0)
			{
				cap.first_fd = fd;
			}

			cap.last_fd = fd;
			cap.opened++;
			fds.push_back(fd);
		}

		for (int fd : fds)
		{
			::close(fd);
		}

		return cap;
	}

	inline int capacity_total(const capacity& cap, int open_before);

	inline std::string capacity_text(const capacity& cap, int open_before)
	{
		std::string text = std::to_string(cap.opened) + " more open()s of one file worked (descriptors " + std::to_string(cap.first_fd) + " .. " +
			std::to_string(cap.last_fd) + ")";

		if (cap.err)
		{
			text += ", then errno " + std::to_string(cap.err) + ": the title can hold about " + std::to_string(capacity_total(cap, open_before)) + " descriptors";
		}
		else
		{
			text += ", no failure: the title can hold at least " + std::to_string(open_before + cap.opened);
		}

		return text;
	}

	// The cap (descriptors the title can hold in all), or -1 when the probe did not find one. open() hands out the lowest free number, so
	// the last one the probe got, plus one, is a cap too: the smaller of the two is taken (should count() be fooled as fcntl() was).
	inline int capacity_total(const capacity& cap, int open_before)
	{
		if (cap.err != EMFILE && cap.err != ENFILE)
		{
			return -1;
		}

		const int counted = open_before + cap.opened;
		return cap.last_fd >= 0 ? std::min(counted, cap.last_fd + 1) : counted;
	}
}
