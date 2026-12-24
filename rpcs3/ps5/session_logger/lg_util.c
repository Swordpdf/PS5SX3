// RPCS3-PS5 (m80): the session logger's buffers, files and time (see lg.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "lg.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void lg_buf_add(lg_buf* b, const void* data, size_t len)
{
	if (b->failed || !len)
	{
		return;
	}

	if (b->len + len + 1 > b->cap)
	{
		size_t cap = b->cap ? b->cap : 4096;

		while (cap < b->len + len + 1)
		{
			cap *= 2;
		}

		char* p = (char*)realloc(b->p, cap);

		if (!p)
		{
			b->failed = 1;
			return;
		}

		b->p = p;
		b->cap = cap;
	}

	memcpy(b->p + b->len, data, len);
	b->len += len;
	b->p[b->len] = 0;
}

void lg_buf_str(lg_buf* b, const char* s)
{
	lg_buf_add(b, s, strlen(s));
}

void lg_buf_printf(lg_buf* b, const char* fmt, ...)
{
	char small[1024];
	va_list args;
	va_start(args, fmt);
	const int n = vsnprintf(small, sizeof(small), fmt, args);
	va_end(args);

	if (n < 0)
	{
		return;
	}

	if ((size_t)n < sizeof(small))
	{
		lg_buf_add(b, small, (size_t)n);
		return;
	}

	char* big = (char*)malloc((size_t)n + 1);

	if (!big)
	{
		b->failed = 1;
		return;
	}

	va_start(args, fmt);
	vsnprintf(big, (size_t)n + 1, fmt, args);
	va_end(args);
	lg_buf_add(b, big, (size_t)n);
	free(big);
}

void lg_buf_free(lg_buf* b)
{
	free(b->p);
	b->p = NULL;
	b->len = b->cap = 0;
	b->failed = 0;
}

long long lg_file_size(const char* path)
{
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode) ? (long long)st.st_size : -1;
}

long long lg_file_mtime(const char* path)
{
	struct stat st;
	return stat(path, &st) == 0 ? (long long)st.st_mtime : -1;
}

int lg_exists(const char* path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

static int read_range(int fd, long long offset, size_t len, lg_buf* out)
{
	char chunk[65536];

	if (lseek(fd, (off_t)offset, SEEK_SET) < 0)
	{
		return -1;
	}

	while (len)
	{
		const ssize_t n = read(fd, chunk, len < sizeof(chunk) ? len : sizeof(chunk));

		if (n < 0 && errno == EINTR)
		{
			continue;
		}

		if (n <= 0)
		{
			break;
		}

		lg_buf_add(out, chunk, (size_t)n);
		len -= (size_t)n;
	}

	return 0;
}

int lg_read_capped(const char* path, size_t cap, size_t head, lg_buf* out)
{
	const int fd = open(path, O_RDONLY);

	if (fd < 0)
	{
		return -1;
	}

	struct stat st;

	if (fstat(fd, &st) != 0)
	{
		close(fd);
		return -1;
	}

	const long long size = (long long)st.st_size;

	if (size <= (long long)cap)
	{
		read_range(fd, 0, (size_t)size, out);
	}
	else
	{
		if (head > cap / 2)
		{
			head = cap / 2;
		}

		read_range(fd, 0, head, out);
		lg_buf_printf(out, "\n[... %lld bytes left out ...]\n", size - (long long)cap);
		read_range(fd, size - (long long)(cap - head), cap - head, out);
	}

	close(fd);
	return 0;
}

int lg_read_tail(const char* path, size_t max, lg_buf* out, long long* offset)
{
	const int fd = open(path, O_RDONLY);

	if (fd < 0)
	{
		return -1;
	}

	struct stat st;

	if (fstat(fd, &st) != 0)
	{
		close(fd);
		return -1;
	}

	const long long from = (long long)st.st_size > (long long)max ? (long long)st.st_size - (long long)max : 0;
	read_range(fd, from, (size_t)((long long)st.st_size - from), out);
	close(fd);

	if (offset)
	{
		*offset = from;
	}

	return 0;
}

static int write_all(int fd, const void* data, size_t len)
{
	const char* p = (const char*)data;

	while (len)
	{
		const ssize_t n = write(fd, p, len);

		if (n < 0 && errno == EINTR)
		{
			continue;
		}

		if (n <= 0)
		{
			return -1;
		}

		p += n;
		len -= (size_t)n;
	}

	return 0;
}

int lg_write_atomic(const char* path, const void* data, size_t len)
{
	char tmp[512];
	snprintf(tmp, sizeof(tmp), "%s.part", path);
	const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);

	if (fd < 0)
	{
		return -1;
	}

	const int bad = write_all(fd, data, len);
	close(fd);

	if (bad || rename(tmp, path) != 0)
	{
		unlink(tmp);
		return -1;
	}

	return 0;
}

int lg_append(const char* path, const void* data, size_t len)
{
	const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);

	if (fd < 0)
	{
		return -1;
	}

	const int bad = write_all(fd, data, len);
	close(fd);
	return bad;
}

static int by_name(const void* a, const void* b)
{
	return strcmp((const char*)a, (const char*)b);
}

int lg_list(const char* dir, const char* prefix, const char* suffix, char (*names)[128], int max, int* count)
{
	*count = 0;
	DIR* d = opendir(dir);

	if (!d)
	{
		return -1;
	}

	const size_t pl = strlen(prefix), sl = strlen(suffix);
	struct dirent* e;

	while ((e = readdir(d)) && *count < max)
	{
		const size_t nl = strlen(e->d_name);

		if (nl >= 128 || nl < pl + sl || strncmp(e->d_name, prefix, pl) != 0 || strcmp(e->d_name + nl - sl, suffix) != 0)
		{
			continue;
		}

		memcpy(names[*count], e->d_name, nl + 1);
		(*count)++;
	}

	closedir(d);
	qsort(names, (size_t)*count, 128, by_name);
	return 0;
}

int lg_lock(const char* path)
{
	const int fd = open(path, O_RDWR | O_CREAT, 0666);

	if (fd < 0)
	{
		return -2;
	}

	if (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		const int busy = errno == EWOULDBLOCK || errno == EAGAIN;
		close(fd);
		return busy ? -1 : -2;
	}

	return fd;
}

void lg_unlock(int fd)
{
	if (fd >= 0)
	{
		flock(fd, LOCK_UN);
		close(fd);
	}
}

long long lg_now(void)
{
	return (long long)time(NULL);
}

void lg_utc(long long t, char* out, size_t size)
{
	const time_t tt = (time_t)t;
	struct tm tm;

	if (!t || !gmtime_r(&tt, &tm) || !strftime(out, size, "%Y-%m-%d %H:%M:%S", &tm))
	{
		snprintf(out, size, "unknown");
	}
}

void lg_stamp(long long t, char* out, size_t size)
{
	const time_t tt = (time_t)t;
	struct tm tm;

	if (!gmtime_r(&tt, &tm) || !strftime(out, size, "%Y%m%d-%H%M%S", &tm))
	{
		snprintf(out, size, "00000000-000000");
	}
}

void lg_sleep_ms(unsigned ms)
{
	struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};

	while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
	{
	}
}

void lg_log(const char* fmt, ...)
{
	char line[1200], when[32];
	lg_utc(lg_now(), when, sizeof(when));
	int n = snprintf(line, sizeof(line), "%s UTC %s", when, g_lg.in_title ? "(title) " : "");
	va_list args;
	va_start(args, fmt);
	vsnprintf(line + n, sizeof(line) - (size_t)n - 1, fmt, args);
	va_end(args);
	lg_plat_log_line(line + n);
	n = (int)strlen(line);
	line[n] = '\n';

	char path[512], old[512];
	lg_path(path, sizeof(path), "logger.log");

	// Kept small: at 512 KB it becomes logger.1.log.
	if (lg_file_size(path) > 512 * 1024)
	{
		lg_path(old, sizeof(old), "logger.1.log");
		rename(path, old);
	}

	lg_append(path, line, (size_t)n + 1);
}

const char* lg_find_line(const char* text, size_t len, const char* needle)
{
	const size_t nl = strlen(needle);

	if (!text || nl == 0 || len < nl)
	{
		return NULL;
	}

	for (const char* p = text; p + nl <= text + len; p++)
	{
		p = (const char*)memchr(p, needle[0], (size_t)(text + len - p));

		if (!p || p + nl > text + len)
		{
			return NULL;
		}

		if (memcmp(p, needle, nl) == 0)
		{
			return p;
		}
	}

	return NULL;
}

void lg_line_at(const char* text, size_t len, const char* at, char* out, size_t size)
{
	const char* start = at;
	const char* end = at;

	while (start > text && start[-1] != '\n')
	{
		start--;
	}

	while (end < text + len && *end != '\n' && *end != '\r')
	{
		end++;
	}

	while (start < end && (*start == ' ' || *start == '\t'))
	{
		start++;
	}

	size_t n = (size_t)(end - start);

	if (n >= size)
	{
		n = size - 1;
	}

	memcpy(out, start, n);
	out[n] = 0;
}
