// RPCS3-PS5: what the title creates stays reachable over FTP.
//
// A title runs as its own user and the console's FTP server as another, so a file or folder the title makes is
// reachable over FTP only through the bits it grants everyone; the process umask takes write access away from
// them (PS5_RetroArch measured "550 Permission denied" on its own saves). The umask cannot simply be cleared:
// umask() is exported only by libkernel_sys, which a title's process does not have. Users manage /data/rpcs3
// over FTP (games, firmware, saves, logs), so the title link wraps open, fopen and mkdir (tools/ps5/link-title.sh)
// and these give what they create the bits the umask removed: 0666 for files, 0777 for folders. Only permission
// bits change, and only on the title's own files: a change the kernel refuses is ignored.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include <cstdarg>
#include <cstdio>

#include <fcntl.h>
#include <sys/stat.h>

extern "C"
{
	int __real_open(const char* path, int flags, ...);
	FILE* __real_fopen(const char* path, const char* mode);
	int __real_mkdir(const char* path, mode_t mode);
}

namespace
{
	constexpr mode_t c_file_bits = 0666;
	constexpr mode_t c_folder_bits = 0777;

	void widen_fd(int fd)
	{
		struct stat info{};

		if (fd >= 0 && ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && (info.st_mode & c_file_bits) != c_file_bits)
		{
			::fchmod(fd, (info.st_mode & 07777) | c_file_bits);
		}
	}

	bool may_create(const char* mode)
	{
		for (const char* m = mode; m && *m; m++)
		{
			if (*m == 'w' || *m == 'a')
			{
				return true;
			}
		}

		return false;
	}
}

extern "C"
{
	int __wrap_open(const char* path, int flags, ...)
	{
		mode_t mode = 0;

		if (flags & O_CREAT)
		{
			va_list args;
			va_start(args, flags);
			mode = static_cast<mode_t>(va_arg(args, int));
			va_end(args);
		}

		const int fd = __real_open(path, flags, mode | ((flags & O_CREAT) ? c_file_bits : 0));

		if (flags & O_CREAT)
		{
			widen_fd(fd);
		}

		return fd;
	}

	FILE* __wrap_fopen(const char* path, const char* mode)
	{
		FILE* const f = __real_fopen(path, mode);

		if (f && may_create(mode))
		{
			widen_fd(::fileno(f));
		}

		return f;
	}

	int __wrap_mkdir(const char* path, mode_t mode)
	{
		const int r = __real_mkdir(path, mode | c_folder_bits);

		if (r == 0)
		{
			::chmod(path, c_folder_bits);
		}

		return r;
	}
}
