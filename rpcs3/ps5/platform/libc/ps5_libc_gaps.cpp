// RPCS3-PS5: libc functions RPCS3 and its libraries call that a title cannot get from the console.
//
// Either no system module exports them, or only libkernel_sys and libScePosixForWebKit do: modules a homebrew
// title's process does not have, so an import from them keeps the title from starting (PS5_RetroArch's
// docs/TROUBLESHOOTING.md). The SDK's FreeBSD headers declare them, so the callers compile.
//
// Like the payload SDK's platform layer (ps5_ names), these carry their own prefix, rpcs3_ps5_, and the title link
// binds libc's names to them (tools/ps5/link-title.sh, --defsym, kept local): a definition under libc's own name
// could lose to a stub library's, and a title may not export symbols.
//
//   accept4              wolfSSL (wc_accept_cloexec): accept, then the descriptor flags
//   syscall              Abseil's raw logging writes with syscall(SYS_write); only SYS_write is supported,
//                        anything else fails with ENOSYS and is logged
//   getpagesizes         asmjit's large-page detection: one size, the 16 KiB page, so asmjit uses no large pages
//   __cxa_thread_atexit  thread_local objects with destructors; libc++abi defines it only on Linux and Fuchsia,
//                        FreeBSD's libc does elsewhere. Forwards to __cxa_thread_atexit_impl, which the link
//                        recipe binds to the platform layer
//   pathconf             libc++'s std::filesystem::current_path (libkernel_sys only): the limits of the SDK's
//                        FreeBSD headers
//   gai_strerror         the resolver's messages (libScePosixForWebKit only)
//   in6addr_any          IPv6's wildcard address, a constant (libSceNet exports it, and it is the one thing this
//                        title would import from that module)
//   strsignal            LLVM's Support library names a signal in its crash messages ("Signal N")
//   posix_madvise        LLVM's mapped_file_region only advises (will need, don't need): a hint, answered with success
//   getpwnam_r           LLVM's "~user" path expansion: the console has no user database, so no user is found
//   fork, wait4, setsid  LLVM's Support library (sys::ExecuteAndWait, its daemon helpers) links them although the JIT never runs a
//                        program: they fail (ENOSYS, ECHILD, EPERM)
//   umask                LLVM's file creation reads it: the title keeps the mask itself (0022 at first) and no file it makes uses it
//   statfs, fstatfs      LLVM's sys::fs::is_local: statfs() answers from statvfs() (the space, the block size, the read-only flag, always
//                        "local"); fstatfs() fails (ENOSYS), which LLVM takes as "not known", and reads instead of mapping
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/logging/ps5_log.h"
#include "ps5_socket.h"

#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

extern "C"
{
	int __cxa_thread_atexit_impl(void (*destructor)(void*), void* object, void* dso_handle);

	extern const struct in6_addr rpcs3_ps5_in6addr_any;
	const struct in6_addr rpcs3_ps5_in6addr_any = IN6ADDR_ANY_INIT;

	int rpcs3_ps5_accept4(int s, struct sockaddr* __restrict address, socklen_t* __restrict length, int flags)
	{
		if (flags & ~(SOCK_CLOEXEC | SOCK_NONBLOCK))
		{
			errno = EINVAL;
			return -1;
		}

		const int fd = accept(s, address, length);

		if (fd < 0)
		{
			return fd;
		}

		if ((flags & SOCK_CLOEXEC) && fcntl(fd, F_SETFD, FD_CLOEXEC) == -1)
		{
			const int error = errno;
			close(fd);
			errno = error;
			return -1;
		}

		if (flags & SOCK_NONBLOCK)
		{
			// m41: fcntl(F_SETFL, O_NONBLOCK) on a socket answers EACCES in a title (ps5_socket.cpp)
			if (rpcs3_ps5_set_socket_nonblocking(fd) < 0)
			{
				const int error = errno;
				close(fd);
				errno = error;
				return -1;
			}
		}

		return fd;
	}

	int rpcs3_ps5_syscall(int number, ...)
	{
		va_list args;
		va_start(args, number);

		if (number == SYS_write)
		{
			const int fd = va_arg(args, int);
			const void* buffer = va_arg(args, const void*);
			const size_t size = va_arg(args, size_t);
			va_end(args);
			return static_cast<int>(write(fd, buffer, size));
		}

		va_end(args);
		ps5::log::unsupported("LIBC", "syscall(%d): only SYS_write is supported", number);
		errno = ENOSYS;
		return -1;
	}

	int rpcs3_ps5_getpagesizes(size_t* sizes, int count)
	{
		if (count < 0 || (!sizes && count != 0))
		{
			errno = EINVAL;
			return -1;
		}

		if (!sizes)
		{
			return 1;
		}

		if (count >= 1)
		{
			sizes[0] = 0x4000;
			return 1;
		}

		return 0;
	}

	int rpcs3_ps5___cxa_thread_atexit(void (*destructor)(void*), void* object, void* dso_handle)
	{
		return __cxa_thread_atexit_impl(destructor, object, dso_handle);
	}

	long rpcs3_ps5_pathconf(const char* path, int name)
	{
		if (!path)
		{
			errno = EFAULT;
			return -1;
		}

		switch (name)
		{
		case _PC_PATH_MAX: return PATH_MAX;
		case _PC_NAME_MAX: return NAME_MAX;
		default: break;
		}

		ps5::log::unsupported("LIBC", "pathconf(\"%s\", %d): only _PC_PATH_MAX and _PC_NAME_MAX are answered", path, name);
		errno = EINVAL;
		return -1;
	}

	char* rpcs3_ps5_strsignal(int signal)
	{
		static char text[32]; // like the C library's, one buffer: the text only goes into a crash message
		std::snprintf(text, sizeof(text), "Signal %d", signal);
		return text;
	}

	int rpcs3_ps5_posix_madvise(void*, size_t, int)
	{
		return 0;
	}

	int rpcs3_ps5_getpwnam_r(const char*, struct passwd*, char*, size_t, struct passwd** result)
	{
		if (result)
		{
			*result = nullptr;
		}

		return 0;
	}

	pid_t rpcs3_ps5_fork()
	{
		errno = ENOSYS;
		return -1;
	}

	pid_t rpcs3_ps5_wait4(pid_t, int*, int, struct rusage*)
	{
		errno = ECHILD;
		return -1;
	}

	pid_t rpcs3_ps5_setsid()
	{
		errno = EPERM;
		return -1;
	}

	mode_t rpcs3_ps5_umask(mode_t mask)
	{
		static mode_t current = 022; // the process's own mask: nothing else in the title reads it
		const mode_t old = current;
		current = mask & 0777;
		return old;
	}

	int rpcs3_ps5_statfs(const char* path, struct statfs* out)
	{
		if (!path || !out)
		{
			errno = EFAULT;
			return -1;
		}

		struct statvfs sv;

		if (statvfs(path, &sv) != 0)
		{
			return -1; // statvfs() has set errno
		}

		std::memset(out, 0, sizeof(*out));
		out->f_bsize = sv.f_bsize;
		out->f_iosize = sv.f_bsize;
		out->f_blocks = sv.f_blocks;
		out->f_bfree = sv.f_bfree;
		out->f_bavail = sv.f_bavail;
		out->f_files = sv.f_files;
		out->f_ffree = sv.f_ffree;
		out->f_flags = MNT_LOCAL | ((sv.f_flag & ST_RDONLY) ? MNT_RDONLY : 0);
		return 0;
	}

	int rpcs3_ps5_fstatfs(int, struct statfs*)
	{
		errno = ENOSYS; // no path to ask statvfs() about
		return -1;
	}

	const char* rpcs3_ps5_gai_strerror(int code)
	{
		switch (code)
		{
		case 0: return "Success";
#ifdef EAI_ADDRFAMILY
		case EAI_ADDRFAMILY: return "Address family for hostname not supported";
#endif
		case EAI_AGAIN: return "Temporary failure in name resolution";
		case EAI_BADFLAGS: return "Invalid value for ai_flags";
		case EAI_FAIL: return "Non-recoverable failure in name resolution";
		case EAI_FAMILY: return "ai_family not supported";
		case EAI_MEMORY: return "Memory allocation failure";
#ifdef EAI_NODATA
		case EAI_NODATA: return "No address associated with hostname";
#endif
		case EAI_NONAME: return "hostname nor servname provided, or not known";
		case EAI_SERVICE: return "servname not supported for ai_socktype";
		case EAI_SOCKTYPE: return "ai_socktype not supported";
		case EAI_SYSTEM: return "System error returned in errno";
		case EAI_BADHINTS: return "Invalid value for hints";
		case EAI_PROTOCOL: return "Resolved protocol is unknown";
		case EAI_OVERFLOW: return "Argument buffer overflow";
		default: return "Unknown error";
		}
	}
}
