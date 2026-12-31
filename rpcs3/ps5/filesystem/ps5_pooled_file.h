// RPCS3-PS5 (PS5SX3 TB16.3): a game file opened read-only, as an fs::file whose host descriptor the title's pool may close while it is
// idle (ps5_fd_pool.h: why, and how). lv2_file::open_raw turns every plain host file a game opens read-only into one; everything else
// (writes, the system cache in memory, split files, a disc image's files, which share one descriptor already) stays as it was.
//
// It reads with pread() at its own position; its stat and id are fstat()'s, in unix_file's form (Utilities/File.cpp), so that a savestate
// compares them with a file opened by path as before.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Utilities/File.h"
#include "Utilities/StrFmt.h"
#include "ps5/filesystem/ps5_drive_wait.h"
#include "ps5/filesystem/ps5_fd_pool.h"
#include "ps5/logging/ps5_log.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>

#include <sys/stat.h>
#include <unistd.h>

namespace ps5::fdpool
{
	class pooled_file final : public fs::file_base
	{
	public:
		pooled_file(pool& p, const std::string& path, int fd)
			: m_slot(p, path, fd)
		{
		}

		fs::stat_t get_stat() override
		{
			struct ::stat st{};
			do_fstat(st, "get_stat");

			fs::stat_t info{};
			info.is_directory = S_ISDIR(st.st_mode);
			info.is_writable = (st.st_mode & 0200) != 0; // as unix_file says it
			info.size = static_cast<u64>(st.st_size);
			info.atime = st.st_atime;
			info.mtime = st.st_mtime;
			info.ctime = info.mtime;

			if (info.atime < info.mtime)
				info.atime = info.mtime;

			return info;
		}

		bool trunc(u64) override
		{
			fs::g_tls_error = fs::error::readonly;
			return false;
		}

		u64 read(void* buffer, u64 size) override
		{
			const u64 r = read_at(m_pos, buffer, size);
			m_pos += r;
			return r;
		}

		u64 read_at(u64 offset, void* buffer, u64 count) override
		{
			u64 result = 0;
			int failed = 0; // the errno of a pread that failed (EINTR is tried again at once)

			const auto read_some = [&](int fd)
			{
				failed = 0;

				while (count)
				{
					const auto r = ::pread(fd, buffer, count, static_cast<off_t>(offset));

					if (r < 0 && errno == EINTR)
					{
						continue;
					}

					if (r < 0)
					{
						failed = errno;
						return;
					}

					if (r == 0)
					{
						break;
					}

					count -= r;
					offset += r;
					result += r;
					buffer = static_cast<u8*>(buffer) + r;
				}
			};

			io("reading", failed, read_some);
			return result;
		}

		u64 write(const void*, u64) override
		{
			fs::g_tls_error = fs::error::readonly;
			return 0;
		}

		u64 seek(s64 offset, fs::seek_mode whence) override
		{
			const s64 new_pos =
				whence == fs::seek_set ? offset :
				whence == fs::seek_cur ? offset + static_cast<s64>(m_pos) :
				whence == fs::seek_end ? offset + static_cast<s64>(size()) : -1;

			if (new_pos < 0)
			{
				fs::g_tls_error = fs::error::inval;
				return umax;
			}

			m_pos = new_pos;
			return m_pos;
		}

		u64 size() override
		{
			struct ::stat st{};
			do_fstat(st, "size");
			return static_cast<u64>(st.st_size);
		}

		fs::file_id get_id() override
		{
			struct ::stat st{};
			do_fstat(st, "get_id");

			fs::file_id id{"unix_file", {}};
			id.data.resize(sizeof(st.st_dev) + sizeof(st.st_ino));
			std::memcpy(id.data.data(), &st.st_dev, sizeof(st.st_dev));
			std::memcpy(id.data.data() + sizeof(st.st_dev), &st.st_ino, sizeof(st.st_ino));
			return id;
		}

	private:
		// f(fd), which leaves an errno or 0 in `failed`, on the open file. One whose drive went away is opened again for it, for as long as ps5_drive_wait.h
		// says. Returns with less than was asked for only when the game is being stopped.
		template <typename F>
		void io(const char* what, int& failed, F&& f)
		{
			bool opened = m_slot.with_fd(f);

			if (opened && !failed)
			{
				return;
			}

			if (!opened)
			{
				failed = errno;
				const std::string drive = drivewait::drive_of(m_slot.path());

				if (drive.empty() || (failed == ENOENT && !drivewait::errno_of(drive)))
				{
					// The file was there when the game opened it; its descriptor was closed for the cap and cannot be opened again. (Not a lost drive's.)
					fmt::throw_exception("PS5: game file %s could not be opened again for %s (errno %d; %s)", m_slot.path(), what, failed, global().stats_text());
				}
			}

			// PS5SX3 TB21 (AI-assisted, the owner: "All three"): this was ensure(r >= 0), as unix_file has it: "Verification failed" in
			// sys_fs_read, errno 5. TB19.8 + TB20: 14 such ends, every game on a USB drive (/mnt/usb0), sessions of 5 to 14 hours, and the log
			// silent for hours right before (2:47 -> 7:56, CPU 0%): the console went to rest mode with the game running, powered the drive off,
			// and its descriptors answer EIO after the wake. A descriptor whose device went away is closed and the path opened again (the drive
			// comes back under the same name); the read goes on where it stopped. Any other error, or no drive by then, ends the title with words
			// that say so instead of the check.
			// (not EBADF: a descriptor number that is not ours any more may be another file's now, and drop() would close that one)
			const auto device_gone = [](int e) { return e == EIO || e == ENXIO || e == ENODEV; };

			if (opened && !device_gone(failed))
			{
				fmt::throw_exception("PS5: %s game file %s failed (errno %d: %s; %s)", what, m_slot.path(), failed, std::strerror(failed), global().stats_text());
			}

			ps5::log::warning("FS", "%s %s failed (errno %d: %s): its drive may have gone away (rest mode?); opening it again", what, m_slot.path().c_str(),
				failed, std::strerror(failed));

			// PS5SX3 (AI-assisted, 2026-12-31): a drive that is not there is waited for longer than the 30 s, and the player is told (ps5_drive_wait.h).
			drivewait::notice wait;
			int last = failed;
			unsigned tries = 0;

			while (wait.goes_on(opened))
			{
				if (drivewait::g_hooks.stopping())
				{
					return;
				}

				wait.tick(m_slot.path());
				m_slot.drop();

				if (!opened)
				{
					// The game's other files are closed too, and open again at their next use: the PS5 may not put a drive back in its place while files
					// of it are open (a guess; these answer nothing any more in any case).
					global().drop_idle();
				}

				std::this_thread::sleep_for(std::chrono::milliseconds(tries < 4 ? (50u << tries) : 1000u)); // 50, 100, 200, 400 ms, then 1 s
				tries++;

				if (opened = m_slot.with_fd(f); opened)
				{
					if (!failed)
					{
						wait.back();
						ps5::log::info("FS", "%s opened again and read after %u attempt(s), %.1f s: the drive is back", m_slot.path().c_str(), tries, wait.seconds());
						return;
					}

					last = failed;

					if (!device_gone(failed))
					{
						break;
					}
				}
				else
				{
					last = errno; // (not there yet: the drive is still coming back)
				}
			}

			drivewait::g_given_up = true;
			fmt::throw_exception("PS5: game file %s could not be read any more (errno %d: %s; %u attempt(s) in %.0f s). The drive it is on went away: "
				"was the console put in rest mode with the game running from USB? (%s)", m_slot.path(), last, std::strerror(last), tries, wait.seconds(),
				global().stats_text());
		}

		void do_fstat(struct ::stat& st, const char* what)
		{
			int failed = 0;
			io(what, failed, [&](int fd) { failed = ::fstat(fd, &st) == 0 ? 0 : errno; });
		}

		slot m_slot;
		u64 m_pos = 0;
	};

	// `file` (just opened read-only on `path`) as a pooled file, when it is a plain host file: its descriptor goes to the slot. Anything
	// else (no descriptor of its own, not a regular file) is left as it is.
	inline void make_pooled(fs::file& file, const std::string& path, pool& p = global())
	{
		const int fd = file ? file.get_handle() : -1;
		struct ::stat st{};

		if (fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
		{
			return;
		}

		file.release_handle(); // the descriptor is the slot's now (unix_file::release() leaves it open)
		file.reset(std::make_unique<pooled_file>(p, path, fd));
	}
}
