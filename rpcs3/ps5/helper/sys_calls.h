/* PS5SX3 Helper, version 32: the system calls whose failure the payload SDK's C library does not tell.
 *
 * Its openat(), mkdirat(), fstatat(), renameat(), unlinkat(), dup(), link() and statfs() are bare ("mov $number, %rax; syscall; ret"). The
 * console's kernel answers a call that failed with the carry flag set and the errno in %rax, so they return that errno as if it were the
 * result, and errno itself stays what it was. "< 0" never saw a failure: a folder that was not there was "opened" as descriptor 2 (ENOENT),
 * a file in it as 20 (ENOTDIR) or 9 (EBADF), and closing those closed what had these numbers: another connection, another file. In 1.0 the
 * write service failed so in every move of the game data to a drive without a PS5SX3 folder, and it never made that folder.
 * The calls below look at the flag: -1 and errno, as these functions are described. (AI-assisted)
 *
 * A source that calls one of them includes this after the system's headers. open(), mkdir(), rename(), unlink(), fstat() and the others
 * this program uses come from the console's libkernel (imports-allowed.txt), which tells its failures.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_SYS_CALLS_H
#define PS5SX3_SYS_CALLS_H

#if !defined(__linux__) /* (the host tests: Linux's own functions) */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

static inline long sc_call(long number, long a, long b, long c, long d) {
    long r = number;
    unsigned char failed;
    register long fourth __asm__("r10") = d;
    __asm__ volatile("syscall\n\tsetc %1"
                     : "+a"(r), "=q"(failed), "+d"(c), "+r"(fourth)
                     : "D"(a), "S"(b)
                     : "rcx", "r8", "r9", "r11", "cc", "memory");
    if (failed) {
        errno = (int)r;
        return -1;
    }
    return r;
}

static inline int sc_openat(int dir, const char *path, int flags, mode_t mode) { return (int)sc_call(SYS_openat, dir, (long)path, flags, mode); }
static inline int sc_mkdirat(int dir, const char *path, mode_t mode) { return (int)sc_call(SYS_mkdirat, dir, (long)path, mode, 0); }
static inline int sc_fstatat(int dir, const char *path, struct stat *st, int flags) { return (int)sc_call(SYS_fstatat, dir, (long)path, (long)st, flags); }
static inline int sc_renameat(int from_dir, const char *from, int to_dir, const char *to) {
    return (int)sc_call(SYS_renameat, from_dir, (long)from, to_dir, (long)to);
}
static inline int sc_unlinkat(int dir, const char *path, int flags) { return (int)sc_call(SYS_unlinkat, dir, (long)path, flags, 0); }
static inline int sc_dup(int fd) { return (int)sc_call(SYS_dup, fd, 0, 0, 0); }
static inline int sc_link(const char *from, const char *to) { return (int)sc_call(SYS_link, (long)from, (long)to, 0, 0); }
static inline int sc_statfs(const char *path, struct statfs *fs) { return (int)sc_call(SYS_statfs, (long)path, (long)fs, 0, 0); }

#define SC_OPENAT(dir, path, flags, mode, ...) sc_openat(dir, path, flags, mode)
#define openat(...) SC_OPENAT(__VA_ARGS__, 0, 0) /* (the mode is left out where nothing is created) */
#define mkdirat(dir, path, mode) sc_mkdirat(dir, path, mode)
#define fstatat(dir, path, st, flags) sc_fstatat(dir, path, st, flags)
#define renameat(from_dir, from, to_dir, to) sc_renameat(from_dir, from, to_dir, to)
#define unlinkat(dir, path, flags) sc_unlinkat(dir, path, flags)
#define dup(fd) sc_dup(fd)
#define link(from, to) sc_link(from, to)
#define statfs(path, fs) sc_statfs(path, fs)
#endif

#endif
