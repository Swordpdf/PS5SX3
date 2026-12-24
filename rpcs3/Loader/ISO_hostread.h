#pragma once

// PS5SX3 TB19.6: a disc image's bytes read from the host file with pread(), where a read the host refuses is a short read (the caller logs
// it and gives the game an error) instead of unix_file::read_at's fatal "Verification failed" (Utilities/File.cpp: ensure(r > 0)).
// TB19.4: three games played from an .iso on a USB stick (Mortal Kombat Komplete twice, God of War: Ascension once) ended so minutes into
// play with pread's errno 22, the same image having been read fine until then, and nothing said which offset. A failed read is tried once
// more on a descriptor opened again for it (the stick's descriptor may have gone bad, not the data); every failure is reported with its
// offset, size and errno. Plain POSIX: tools/ps5/tests/test-dkey-ps5.sh tests it on Linux.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#ifndef _WIN32

#include <cerrno>
#include <cstdint>
#include <string>

#include <fcntl.h>
#include <unistd.h>

namespace iso_hostread
{
	struct failure
	{
		int err = 0;               // errno of the read that failed
		std::uint64_t offset = 0;  // where that read was asked from (the image's offset)
		std::uint64_t size = 0;    // how much it asked for
		std::uint64_t done = 0;    // bytes read before it
		bool retried = false;      // a second descriptor was opened and tried
		int retry_err = 0;         // errno of the second try (0: it worked, or it read to the end)
	};

	// Reads up to `size` bytes at `offset` of `fd` into `buffer`; returns how many were read (fewer at the end of the file or after an
	// error). `report(const failure&)` is called once for a read that failed, after the second try.
	template <typename Report>
	std::uint64_t read(int fd, const std::string& path, std::uint64_t offset, void* buffer, std::uint64_t size, Report&& report)
	{
		auto* out = static_cast<unsigned char*>(buffer);
		std::uint64_t done = 0;

		auto read_with = [&](int with, int& err) -> bool
		{
			// true: read to the end of the request or the file; false: an error (err)
			while (done < size)
			{
				const ssize_t r = ::pread(with, out + done, static_cast<size_t>(size - done), static_cast<off_t>(offset + done));

				if (r > 0)
				{
					done += static_cast<std::uint64_t>(r);
					continue;
				}

				if (r == 0)
				{
					return true;
				}

				if (errno == EINTR)
				{
					continue;
				}

				err = errno;
				return false;
			}

			return true;
		};

		int err = 0;

		if (read_with(fd, err))
		{
			return done;
		}

		failure f;
		f.err = err;
		f.offset = offset + done;
		f.size = size - done;
		f.done = done;

		if (!path.empty())
		{
			const int again = ::open(path.c_str(), O_RDONLY);

			if (again >= 0)
			{
				f.retried = true;
				int err2 = 0;
				read_with(again, err2);
				f.retry_err = err2;
				::close(again);
			}
			else
			{
				f.retry_err = errno;
			}
		}

		report(f);
		return done;
	}
}

#endif
