// PS5SX3 title runtime: files and folders, the calls a title cannot import (only libkernel_sys has them, a module a title's process does
// not have, or no module at all) or that the console refuses in a title.
//
//   opendir, fdopendir, readdir, rewinddir, closedir, dirfd
//                        folders of our own on getdents() (libkernel): the console's libc has no dirfd(), and its DIR is not ours to
//                        read; each entry keeps the type getdents() gives, the one way a title tells a folder from a link (its
//                        lstat() fails for every path). The kernel refuses a small getdents() buffer: see c_dir_buffer
//   access               stat(): exists (F_OK, R_OK, X_OK), and the owner's write bit for W_OK
//   openat, unlinkat, fstatat, fchmodat, utimensat
//                        relative to AT_FDCWD, or to a folder opened here (its path is kept with it, checked against the folder's
//                        device and inode before use); other folders: ENOTSUP. fstatat with AT_SYMLINK_NOFOLLOW is lstat()
//   readlink             the console never tells a link: a path that exists is "not a link" (EINVAL)
//   link, symlink        ENOTSUP
//   fchown               ownership means nothing in a title: success, nothing changes
//   statvfs, fstatvfs    from the file system's statistics (libkernel's _fstatfs) where the kernel gives them to the title; where it
//                        refuses, one fixed answer for every folder that is there (fixed_statistics)
//   posix_fallocate      grows the file to the size (ftruncate): the console has no allocation call
//   getcwd               "/", the folder a title's relative paths start from, or what ps5rt_set_cwd() set
//   mkstemp, mkstemps    open(O_CREAT | O_EXCL) on names made from a random generator
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include "../ps5rt.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __FreeBSD__
#include <sys/mount.h>
#endif

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#ifdef __FreeBSD__
extern "C" int _fstatfs(int fd, struct statfs* out); // libkernel
#else
// A host build's stand-ins for the kernel's calls (tools/ps5/tests/runtime/fake_kernel.cpp): they refuse what the console's kernel refuses.
extern "C" int fake_kernel_getdents(int fd, char* buffer, int size);
extern "C" int fake_kernel_fstatvfs(int fd, struct statvfs* out);
#endif

extern "C" uint32_t ps5rt_arc4random(void);

namespace
{
	// ---- folders opened here, with their paths ------------------------------------------------------------------------------------

	constexpr unsigned c_known_folders = 256;

	struct known_folder
	{
		int fd = -1;
		dev_t dev = 0;
		ino_t ino = 0;
		char path[PATH_MAX];
	};

	pthread_mutex_t g_known_mutex = PTHREAD_MUTEX_INITIALIZER;
	known_folder g_known[c_known_folders];

	void remember_folder(int fd, const char* path)
	{
		struct stat st{};

		if (fd < 0 || !path || path[0] != '/' || std::strlen(path) >= PATH_MAX || fstat(fd, &st) != 0)
		{
			return;
		}

		pthread_mutex_lock(&g_known_mutex);
		known_folder* slot = nullptr;

		for (known_folder& k : g_known)
		{
			if (k.fd == fd || (!slot && k.fd < 0))
			{
				slot = &k;

				if (k.fd == fd)
					break;
			}
		}

		// A full table: an entry whose descriptor was closed with close() (not closedir) or now names something else is stale.
		for (unsigned i = 0; !slot && i < c_known_folders; i++)
		{
			struct stat other{};

			if (fstat(g_known[i].fd, &other) != 0 || other.st_dev != g_known[i].dev || other.st_ino != g_known[i].ino)
				slot = &g_known[i];
		}

		if (slot)
		{
			slot->fd = fd;
			slot->dev = st.st_dev;
			slot->ino = st.st_ino;
			std::strcpy(slot->path, path);
		}

		pthread_mutex_unlock(&g_known_mutex);
	}

	void forget_folder(int fd)
	{
		pthread_mutex_lock(&g_known_mutex);

		for (known_folder& k : g_known)
		{
			if (k.fd == fd)
				k.fd = -1;
		}

		pthread_mutex_unlock(&g_known_mutex);
	}

	// The path of `name` relative to the folder `dirfd`, into out. False (errno set) when it cannot be told.
	bool resolve_at(int dirfd, const char* name, char (&out)[PATH_MAX])
	{
		if (!name)
		{
			errno = EFAULT;
			return false;
		}

		if (name[0] == '/' || dirfd == AT_FDCWD)
		{
			if (std::strlen(name) >= PATH_MAX)
			{
				errno = ENAMETOOLONG;
				return false;
			}

			std::strcpy(out, name);
			return true;
		}

		struct stat st{};

		if (fstat(dirfd, &st) != 0)
		{
			return false; // EBADF
		}

		if (!S_ISDIR(st.st_mode))
		{
			errno = ENOTDIR;
			return false;
		}

		bool found = false;
		pthread_mutex_lock(&g_known_mutex);

		for (const known_folder& k : g_known)
		{
			if (k.fd == dirfd && k.dev == st.st_dev && k.ino == st.st_ino)
			{
				const size_t base = std::strlen(k.path);
				const size_t length = std::strlen(name);

				if (base + 1 + length < PATH_MAX)
				{
					std::memcpy(out, k.path, base);
					size_t at = base;

					if (at == 0 || out[at - 1] != '/')
						out[at++] = '/';

					std::memcpy(out + at, name, length + 1);
					found = true;
				}

				break;
			}
		}

		pthread_mutex_unlock(&g_known_mutex);

		if (!found)
		{
			errno = ENOTSUP;
		}

		return found;
	}

	// ---- DIR ----------------------------------------------------------------------------------------------------------------------

	// What getdents() is given to fill. The console's kernel refuses (EINVAL) a buffer smaller than the file system wants, and 64 KiB is what its
	// file systems take (PORTING_NOTES.md, "Files"). TB25 gave 16 KiB: every folder read as empty, so no game showed. A buffer that is refused
	// is doubled, up to 1 MiB, for a drive with larger blocks.
	constexpr size_t c_dir_buffer = 65536;
	constexpr size_t c_dir_buffer_max = 1048576;

	struct folder
	{
		int fd = -1;
		size_t size = 0; // the buffer's: none until the first entry is asked for (a folder is often opened only to see that it opens)
		size_t used = 0; // bytes of entries in it
		size_t next = 0; // where the next entry starts
		char* buffer = nullptr;
		dirent entry{};
	};

	DIR* make_dir(int fd)
	{
		folder* const f = new (std::nothrow) folder;

		if (!f)
		{
			errno = ENOMEM;
			return nullptr;
		}

		f->fd = fd;
		return reinterpret_cast<DIR*>(f);
	}

	folder* of(DIR* d)
	{
		return reinterpret_cast<folder*>(d);
	}

	// The folder's next entries into its buffer: how many bytes, 0 at the end, -1 (errno) when the kernel refuses.
	int read_entries(folder* f)
	{
		for (size_t size = f->size ? f->size : c_dir_buffer;; size *= 2)
		{
			if (size != f->size)
			{
				char* const larger = static_cast<char*>(std::malloc(size));

				if (!larger)
				{
					errno = ENOMEM;
					return -1;
				}

				std::free(f->buffer);
				f->buffer = larger;
				f->size = size;
			}

#ifdef __FreeBSD__
			const int got = getdents(f->fd, f->buffer, static_cast<int>(f->size));
#else
			const int got = fake_kernel_getdents(f->fd, f->buffer, static_cast<int>(f->size));
#endif

			if (got >= 0 || errno != EINVAL || f->size >= c_dir_buffer_max)
			{
				return got;
			}
		}
	}

	// ---- file system statistics ---------------------------------------------------------------------------------------------------

	// The kernel keeps the statistics from a title (EPERM for every folder in TB25). What asks for them then gets one fixed answer for every
	// folder: 64 GB in all with 16 GB free, blocks of 32 KiB, writable, names up to 255 bytes, and file system id 0, by which PS5SX3's own
	// code knows that these are not the drive's numbers (ps5_fsinfo.cpp, ps5_hdd0.cpp; the PS5SX3 Helper measures the drives).
	void fixed_statistics(struct statvfs* out)
	{
		constexpr unsigned long c_block = 32768;
		*out = {};
		out->f_bsize = c_block;
		out->f_frsize = c_block;
		out->f_blocks = (64ull << 30) / c_block;
		out->f_bfree = (16ull << 30) / c_block;
		out->f_bavail = out->f_bfree;
		out->f_files = 1u << 20;
		out->f_ffree = 1u << 19;
		out->f_favail = out->f_ffree;
		out->f_namemax = 255;
	}

	bool refused(int error)
	{
		return error == EPERM || error == EACCES || error == ENOSYS || error == EOPNOTSUPP;
	}

	char g_cwd[PATH_MAX] = "/";
	pthread_mutex_t g_cwd_mutex = PTHREAD_MUTEX_INITIALIZER;
}

extern "C"
{
	void ps5rt_set_cwd(const char* path)
	{
		if (path && path[0] == '/' && std::strlen(path) < PATH_MAX)
		{
			pthread_mutex_lock(&g_cwd_mutex);
			std::strcpy(g_cwd, path);
			pthread_mutex_unlock(&g_cwd_mutex);
		}
	}

	char* ps5rt_getcwd(char* out, size_t size)
	{
		pthread_mutex_lock(&g_cwd_mutex);
		const size_t length = std::strlen(g_cwd);

		if (!out)
		{
			size = size ? size : length + 1;
			out = static_cast<char*>(std::malloc(size));

			if (!out)
			{
				pthread_mutex_unlock(&g_cwd_mutex);
				errno = ENOMEM;
				return nullptr;
			}
		}
		else if (size == 0)
		{
			pthread_mutex_unlock(&g_cwd_mutex);
			errno = EINVAL;
			return nullptr;
		}

		if (length + 1 > size)
		{
			pthread_mutex_unlock(&g_cwd_mutex);
			errno = ERANGE;
			return nullptr;
		}

		std::memcpy(out, g_cwd, length + 1);
		pthread_mutex_unlock(&g_cwd_mutex);
		return out;
	}

	// ---- folders ------------------------------------------------------------------------------------------------------------------

	DIR* ps5rt_fdopendir(int fd)
	{
		struct stat st{};

		if (fstat(fd, &st) != 0)
		{
			return nullptr;
		}

		if (!S_ISDIR(st.st_mode))
		{
			errno = ENOTDIR;
			return nullptr;
		}

		return make_dir(fd);
	}

	DIR* ps5rt_opendir(const char* path)
	{
		const int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (fd < 0)
		{
			return nullptr;
		}

		DIR* const d = ps5rt_fdopendir(fd);

		if (!d)
		{
			const int error = errno;
			close(fd);
			errno = error;
			return nullptr;
		}

		if (path[0] == '/')
		{
			remember_folder(fd, path);
		}

		return d;
	}

	dirent* ps5rt_readdir(DIR* d)
	{
		folder* const f = of(d);

		for (;;)
		{
			if (f->next >= f->used)
			{
				const int got = read_entries(f);

				if (got <= 0)
				{
					return nullptr; // the end (errno untouched), or the error getdents() set
				}

				f->used = static_cast<size_t>(got);
				f->next = 0;
			}

			const dirent* const raw = reinterpret_cast<const dirent*>(f->buffer + f->next);

			if (raw->d_reclen == 0 || f->next + raw->d_reclen > f->used)
			{
				f->next = f->used; // a broken record: read on
				continue;
			}

			f->next += raw->d_reclen;

			if (raw->d_fileno == 0)
			{
				continue; // a deleted entry
			}

			std::memcpy(&f->entry, raw, std::min<size_t>(raw->d_reclen, sizeof(f->entry)));
			f->entry.d_name[sizeof(f->entry.d_name) - 1] = '\0';
			return &f->entry;
		}
	}

	void ps5rt_rewinddir(DIR* d)
	{
		folder* const f = of(d);
		lseek(f->fd, 0, SEEK_SET);
		f->used = 0;
		f->next = 0;
	}

	int ps5rt_dirfd(DIR* d)
	{
		return of(d)->fd;
	}

	int ps5rt_closedir(DIR* d)
	{
		if (!d)
		{
			errno = EBADF;
			return -1;
		}

		const int fd = of(d)->fd;
		forget_folder(fd);
		std::free(of(d)->buffer);
		delete of(d);
		return close(fd);
	}

	// ---- paths relative to a folder -----------------------------------------------------------------------------------------------

	int ps5rt_openat(int dirfd, const char* name, int flags, ...)
	{
		mode_t mode = 0;

		if (flags & O_CREAT)
		{
			va_list args;
			va_start(args, flags);
			mode = static_cast<mode_t>(va_arg(args, int));
			va_end(args);
		}

		char path[PATH_MAX];

		if (!resolve_at(dirfd, name, path))
		{
			return -1;
		}

		const int fd = open(path, flags, mode);

		if (fd >= 0 && (flags & O_DIRECTORY) && path[0] == '/')
		{
			remember_folder(fd, path);
		}

		return fd;
	}

	int ps5rt_unlinkat(int dirfd, const char* name, int flags)
	{
		char path[PATH_MAX];

		if (!resolve_at(dirfd, name, path))
		{
			return -1;
		}

		return (flags & AT_REMOVEDIR) ? rmdir(path) : unlink(path);
	}

	int ps5rt_fstatat(int dirfd, const char* name, struct stat* out, int flags)
	{
		char path[PATH_MAX];

		if (!resolve_at(dirfd, name, path))
		{
			return -1;
		}

		return (flags & AT_SYMLINK_NOFOLLOW) ? lstat(path, out) : stat(path, out);
	}

	int ps5rt_fchmodat(int dirfd, const char* name, mode_t mode, int)
	{
		char path[PATH_MAX];

		if (!resolve_at(dirfd, name, path))
		{
			return -1;
		}

		return chmod(path, mode);
	}

	int ps5rt_utimensat(int dirfd, const char* name, const timespec times[2], int)
	{
		char path[PATH_MAX];

		if (!resolve_at(dirfd, name, path))
		{
			return -1;
		}

		if (!times)
		{
			return utimes(path, nullptr);
		}

		struct stat st{};
		timeval tv[2];
		const bool need_old = times[0].tv_nsec == UTIME_OMIT || times[1].tv_nsec == UTIME_OMIT;

		if (need_old && stat(path, &st) != 0)
		{
			return -1;
		}

		timeval now{};
		gettimeofday(&now, nullptr);

		for (int i = 0; i < 2; i++)
		{
			if (times[i].tv_nsec == UTIME_NOW)
			{
				tv[i] = now;
			}
			else if (times[i].tv_nsec == UTIME_OMIT)
			{
				const timespec& old = i == 0 ? st.st_atim : st.st_mtim;
				tv[i] = {old.tv_sec, static_cast<suseconds_t>(old.tv_nsec / 1000)};
			}
			else
			{
				tv[i] = {times[i].tv_sec, static_cast<suseconds_t>(times[i].tv_nsec / 1000)};
			}
		}

		return utimes(path, tv);
	}

	// ---- links, owners, access ----------------------------------------------------------------------------------------------------

	int ps5rt_access(const char* path, int mode)
	{
		struct stat st{};

		if (stat(path, &st) != 0)
		{
			return -1;
		}

		if ((mode & W_OK) && !(st.st_mode & S_IWUSR))
		{
			errno = EACCES;
			return -1;
		}

		return 0;
	}

	ssize_t ps5rt_readlink(const char* path, char*, size_t)
	{
		struct stat st{};

		if (stat(path, &st) == 0)
		{
			errno = EINVAL;
		}

		return -1;
	}

	int ps5rt_link(const char*, const char*)
	{
		errno = ENOTSUP;
		return -1;
	}

	int ps5rt_symlink(const char*, const char*)
	{
		errno = ENOTSUP;
		return -1;
	}

	int ps5rt_fchown(int fd, uid_t, gid_t)
	{
		struct stat st{};
		return fstat(fd, &st);
	}

	// ---- space --------------------------------------------------------------------------------------------------------------------

	int ps5rt_fstatvfs(int fd, struct statvfs* out)
	{
#ifdef __FreeBSD__
		struct statfs fs{};

		if (_fstatfs(fd, &fs) != 0)
		{
			if (!refused(errno))
			{
				return -1;
			}

			fixed_statistics(out);
			return 0;
		}

		*out = {};
		out->f_bavail = fs.f_bavail > 0 ? static_cast<fsblkcnt_t>(fs.f_bavail) : 0;
		out->f_bfree = fs.f_bfree;
		out->f_blocks = fs.f_blocks;
		out->f_favail = fs.f_ffree > 0 ? static_cast<fsfilcnt_t>(fs.f_ffree) : 0;
		out->f_ffree = out->f_favail;
		out->f_files = fs.f_files;
		out->f_bsize = fs.f_bsize;
		out->f_frsize = fs.f_bsize;
		out->f_fsid = static_cast<unsigned long>(static_cast<uint32_t>(fs.f_fsid.val[0])) | (static_cast<unsigned long>(static_cast<uint32_t>(fs.f_fsid.val[1])) << 32);
		out->f_namemax = fs.f_namemax;
		out->f_flag = ((fs.f_flags & MNT_RDONLY) ? ST_RDONLY : 0) | ((fs.f_flags & MNT_NOSUID) ? ST_NOSUID : 0);
		return 0;
#else
		if (fake_kernel_fstatvfs(fd, out) != 0)
		{
			if (!refused(errno))
			{
				return -1;
			}

			fixed_statistics(out);
		}

		return 0;
#endif
	}

	int ps5rt_statvfs(const char* path, struct statvfs* out)
	{
		struct stat st{};

		if (stat(path, &st) != 0)
		{
			return -1; // not there
		}

		const int fd = open(path, O_RDONLY | O_CLOEXEC);

		if (fd < 0)
		{
			if (!refused(errno))
			{
				return -1;
			}

			fixed_statistics(out); // (there, and not for a title to open)
			return 0;
		}

		const int result = ps5rt_fstatvfs(fd, out);
		const int error = errno;
		close(fd);
		errno = error;
		return result;
	}

	int ps5rt_posix_fallocate(int fd, off_t offset, off_t length)
	{
		if (offset < 0 || length <= 0)
		{
			return EINVAL;
		}

		struct stat st{};

		if (fstat(fd, &st) != 0)
		{
			return errno;
		}

		if (!S_ISREG(st.st_mode))
		{
			return ENODEV;
		}

		const off_t end = offset + length;

		if (st.st_size >= end)
		{
			return 0;
		}

		return ftruncate(fd, end) == 0 ? 0 : errno;
	}

	// ---- temporary files ----------------------------------------------------------------------------------------------------------

	int ps5rt_mkstemps(char* pattern, int suffix_length)
	{
		const size_t length = pattern ? std::strlen(pattern) : 0;

		if (suffix_length < 0 || length < static_cast<size_t>(suffix_length) + 6)
		{
			errno = EINVAL;
			return -1;
		}

		char* const x = pattern + length - suffix_length - 6;

		for (int i = 0; i < 6; i++)
		{
			if (x[i] != 'X')
			{
				errno = EINVAL;
				return -1;
			}
		}

		static const char c_letters[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";

		for (int attempt = 0; attempt < 1000; attempt++)
		{
			for (int i = 0; i < 6; i++)
			{
				x[i] = c_letters[ps5rt_arc4random() % (sizeof(c_letters) - 1)];
			}

			const int fd = open(pattern, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);

			if (fd >= 0 || errno != EEXIST)
			{
				return fd;
			}
		}

		errno = EEXIST;
		return -1;
	}

	int ps5rt_mkstemp(char* pattern)
	{
		return ps5rt_mkstemps(pattern, 0);
	}
}
