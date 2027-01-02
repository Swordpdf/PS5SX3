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

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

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
		double waited = 0;         // image::read(): the seconds until the drive was back, or was given up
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

	// PS5SX3: an image's host file, read by every file a game has open in the image through one descriptor, and opened again when that one fails.
	//
	// The console powers a USB drive off in rest mode. After the wake its descriptors answer EIO for good, and the path opens again a few seconds
	// later, when the drive is back. The files of a game's folder wait for that (ps5/filesystem/ps5_pooled_file.h); an image's reads tried the
	// path once, right away: the game got a read error and stopped there, and once the drive was back every read still went to the dead
	// descriptor first and opened the image again. Here a read whose drive went away waits for it, goes on where it stopped, and the reads
	// after it use the new descriptor.
	class image
	{
	public:
		// Takes `fd`, open for reading on `path`. `most`: how long a read waits for the drive; 30 s of it at the most while the path opens and only the
		// reading fails.
		image(int fd, std::string path, std::chrono::milliseconds most = std::chrono::seconds(30))
			: m_path(std::move(path))
			, m_most(most)
			, m_current(std::make_shared<descriptor>(fd))
		{
		}

		// As read() above. `keep_waiting()` is asked before every pause while the drive is away, and before waiting for another thread that waits: false
		// ends the read there.
		template <typename KeepWaiting, typename Report>
		std::uint64_t read(std::uint64_t offset, void* buffer, std::uint64_t size, KeepWaiting&& keep_waiting, Report&& report)
		{
			std::shared_ptr<const descriptor> used = current();
			failure f;
			std::uint64_t done = 0;

			if (used->fd >= 0)
			{
				done = iso_hostread::read(used->fd, {}, offset, buffer, size, [&](const failure& first) { f = first; });

				if (!f.err)
				{
					return done;
				}
			}
			else
			{
				f = {.err = ENXIO, .offset = offset, .size = size}; // (closed below: its drive is away)
			}

			// The descriptor that failed; a thread that waits does not keep it open
			std::weak_ptr<const descriptor> dead = std::exchange(used, nullptr);

			{
				// One thread opens the image again, and waits for its drive; the others wait for what it finds
				std::unique_lock lock(m_reopening, std::try_to_lock);

				if (!lock)
				{
					if (!keep_waiting())
					{
						f.retry_err = EBUSY; // (not tried: another thread is at it)
						report(f);
						return done;
					}

					lock.lock();
				}

				const auto start = std::chrono::steady_clock::now();
				auto back = start; // when the path began to open again
				bool opened = true;

				for (unsigned tries = 0;; tries++)
				{
					if (used = current(); used->fd < 0 || used == dead.lock())
					{
						// The failed one is closed also when the path does not open: the PS5 may not put a drive back in its place while a file of it is
						// open (a guess; it answers nothing any more in any case)
						const int fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC);
						f.retried = fd >= 0;
						f.retry_err = fd >= 0 ? 0 : errno;
						used = std::make_shared<descriptor>(fd);
						std::shared_ptr<const descriptor> old; // (closed after the lock)
						std::lock_guard change(m_mutex);
						old = std::exchange(m_current, used);
					}

					if (used->fd >= 0)
					{
						f.retried = true;
						f.retry_err = 0;
						done += iso_hostread::read(used->fd, {}, offset + done, static_cast<unsigned char*>(buffer) + done, size - done,
							[&](const failure& again) { f.retry_err = again.err; });

						if (!f.retry_err)
						{
							m_gave_up = false;
							break;
						}
					}

					dead = std::exchange(used, nullptr);

					// Away: the path does not open, or it does and the device still answers as one that is gone. Any other error is the answer. A
					// wait that was for nothing (the drive was taken out, or it does not read there) is not made again until the image reads.
					const bool away = !f.retried || f.retry_err == EIO || f.retry_err == ENXIO || f.retry_err == ENODEV;
					const auto now = std::chrono::steady_clock::now();

					if (f.retried && !opened)
					{
						back = now;
					}

					opened = f.retried;

					if (!away || m_gave_up || !keep_waiting())
					{
						break;
					}

					if (opened ? now - back >= std::min<std::chrono::milliseconds>(m_most, std::chrono::seconds(30)) : now - start >= m_most)
					{
						m_gave_up = true;
						break;
					}

					std::this_thread::sleep_for(std::chrono::milliseconds(tries < 4 ? 50u << tries : 1000u));
				}

				f.waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			}

			report(f);
			return done;
		}

	private:
		// Closed when the last read on it ends. -1: the path did not open at the last try
		struct descriptor
		{
			const int fd;

			explicit descriptor(int with)
				: fd(with)
			{
			}

			~descriptor()
			{
				if (fd >= 0)
				{
					::close(fd);
				}
			}

			descriptor(const descriptor&) = delete;
			descriptor& operator=(const descriptor&) = delete;
		};

		std::shared_ptr<const descriptor> current() const
		{
			std::lock_guard lock(m_mutex);
			return m_current;
		}

		const std::string m_path;
		const std::chrono::milliseconds m_most;
		mutable std::mutex m_mutex; // m_current
		std::shared_ptr<const descriptor> m_current;
		std::mutex m_reopening; // the one that opens the image again, and m_gave_up
		bool m_gave_up = false;
	};
}

#endif
