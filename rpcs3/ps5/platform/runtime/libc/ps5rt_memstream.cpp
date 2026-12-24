// PS5SX3 title runtime: open_memstream, which the console's libc lacks (Mesa's u_memstream: RADV's shader and hang dumps, NIR printing).
//
// The console's libc cannot make a stream on functions of our own (no funopen or fopencookie), so the stream is a file: a temporary file
// in the title's temporary folder (TMPDIR, or what ps5rt_set_temp_folder() set), removed from its folder at once, opened with fdopen().
// What was written is published as POSIX asks, at fflush() and fclose() (the linker's --wrap of both): the file's bytes are read into a
// buffer from malloc, NUL-terminated, *buffer and *size set (size: the stream's position). The caller frees the buffer after fclose().
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include "../ps5rt.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C"
{
	int __real_fclose(FILE* stream);
	int __real_fflush(FILE* stream);
	int ps5rt_mkstemp(char* pattern);
}

namespace
{
	constexpr unsigned c_streams = 64;

	struct memstream
	{
		FILE* stream;
		char** buffer;
		size_t* size;
	};

	pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
	memstream g_streams[c_streams];
	std::atomic<unsigned> g_open{0};

	char g_temp[PATH_MAX] = "/data";

	// The file's bytes into *buffer (under the lock). False when they could not be read (the old buffer stays).
	bool publish(const memstream& m)
	{
		const off_t position = ftello(m.stream);
		const int fd = fileno(m.stream);
		struct stat st{};

		if (position < 0 || fd < 0 || fstat(fd, &st) != 0)
		{
			return false;
		}

		const size_t length = static_cast<size_t>(st.st_size);
		char* const data = static_cast<char*>(std::realloc(*m.buffer, length + 1));

		if (!data)
		{
			return false;
		}

		*m.buffer = data;
		size_t done = 0;

		while (done < length)
		{
			const ssize_t n = pread(fd, data + done, length - done, static_cast<off_t>(done));

			if (n <= 0)
			{
				break;
			}

			done += static_cast<size_t>(n);
		}

		data[done] = '\0';
		*m.size = static_cast<size_t>(position) < done ? static_cast<size_t>(position) : done;
		return true;
	}

	memstream* find(FILE* stream)
	{
		for (memstream& m : g_streams)
		{
			if (m.stream == stream)
				return &m;
		}

		return nullptr;
	}
}

extern "C"
{
	void ps5rt_set_temp_folder(const char* path)
	{
		if (path && path[0] == '/' && std::strlen(path) + 16 < PATH_MAX)
		{
			pthread_mutex_lock(&g_mutex);
			std::strcpy(g_temp, path);
			pthread_mutex_unlock(&g_mutex);
		}
	}

	FILE* ps5rt_open_memstream(char** buffer, size_t* size)
	{
		if (!buffer || !size)
		{
			errno = EINVAL;
			return nullptr;
		}

		char pattern[PATH_MAX];
		const char* const env = std::getenv("TMPDIR");
		pthread_mutex_lock(&g_mutex);
		std::snprintf(pattern, sizeof(pattern), "%s/.memstream-XXXXXX", env && env[0] == '/' ? env : g_temp);
		pthread_mutex_unlock(&g_mutex);

		const int fd = ps5rt_mkstemp(pattern);

		if (fd < 0)
		{
			return nullptr;
		}

		unlink(pattern);
		FILE* const stream = fdopen(fd, "w+");

		if (!stream)
		{
			const int error = errno;
			close(fd);
			errno = error;
			return nullptr;
		}

		*buffer = static_cast<char*>(std::calloc(1, 1));
		*size = 0;

		pthread_mutex_lock(&g_mutex);
		memstream* const slot = find(nullptr);

		if (slot)
		{
			*slot = {stream, buffer, size};
			g_open.fetch_add(1, std::memory_order_release);
		}

		pthread_mutex_unlock(&g_mutex);

		if (!slot)
		{
			__real_fclose(stream);
			std::free(*buffer);
			*buffer = nullptr;
			errno = EMFILE;
			return nullptr;
		}

		return stream;
	}

	int __wrap_fflush(FILE* stream)
	{
		const int result = __real_fflush(stream);

		if (g_open.load(std::memory_order_acquire) == 0)
		{
			return result;
		}

		pthread_mutex_lock(&g_mutex);

		for (memstream& m : g_streams)
		{
			if (m.stream && (!stream || m.stream == stream))
			{
				if (stream == nullptr)
				{
					__real_fflush(m.stream);
				}

				publish(m);
			}
		}

		pthread_mutex_unlock(&g_mutex);
		return result;
	}

	int __wrap_fclose(FILE* stream)
	{
		if (stream && g_open.load(std::memory_order_acquire) != 0)
		{
			pthread_mutex_lock(&g_mutex);

			if (memstream* const m = find(stream))
			{
				__real_fflush(stream);
				publish(*m);
				*m = {};
				g_open.fetch_sub(1, std::memory_order_release);
			}

			pthread_mutex_unlock(&g_mutex);
		}

		return __real_fclose(stream);
	}
}
