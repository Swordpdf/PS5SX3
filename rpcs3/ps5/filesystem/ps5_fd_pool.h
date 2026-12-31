// RPCS3-PS5 (PS5SX3 TB16.3): read-only game files whose host descriptors the title may close while they are idle.
//
// "errno=24 Too many open files": RPCS3 holds one host descriptor for every file a game has open (lv2_file's fs::file), and the console
// lets a title hold only about 256 descriptors whatever RLIMIT_NOFILE says (13952). Spyro: Dawn of the Dragon opens all its ~230 music
// streams (USRDIR/MUSIC/<n>/STRA<nn>.RWS) at once and keeps them: its 229th open file was the last, in every report from TB3 to TB16.2
// (the guest's fd 231), and the other games that stopped there stopped at the same count (guest fd 228..231). A PS3 game may hold 255
// (lv2's own limit, CELL_EMFILE to the game), so the title cannot give each its own descriptor.
//
// A slot is one such file: its path and, while the pool lets it, its descriptor. The pool keeps at most cap() descriptors open for its
// slots; past that, opening or touching a slot closes the descriptor of the slot used longest ago (that is not in use). A slot whose
// descriptor was closed opens its path again at its next use. shed() closes idle descriptors at once, for an open elsewhere that failed
// with EMFILE. The files are read with pread() (a slot has no file position of its own; the caller keeps it).
//
// Locks: a slot's mutex, then the pool's; the pool only try_locks a slot's mutex (and never the caller's own), so no order is reversed.
// Plain POSIX, no RPCS3 dependency: tools/ps5/tests/test-fdpool-ps5.sh runs it on Linux with a low RLIMIT_NOFILE.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace ps5::fdpool
{
	class pool;

	class slot
	{
	public:
		// Takes `fd` (open for reading on `path`; -1: opened at the first use).
		slot(pool& p, std::string path, int fd);
		~slot();

		slot(const slot&) = delete;
		slot& operator=(const slot&) = delete;

		// f(fd) with the descriptor open (opened again when the pool closed it). False, errno set, when it cannot be opened.
		template <typename F>
		bool with_fd(F&& f);

		// PS5SX3 TB21 (AI-assisted): closes the descriptor now (one whose device went away: a USB drive the console powered off in rest mode
		// answers EIO); the next with_fd opens the path again. Not from inside with_fd's f (the slot's mutex is held there).
		void drop();

		const std::string& path() const
		{
			return m_path;
		}

	private:
		friend class pool;

		pool& m_pool;
		const std::string m_path;
		std::mutex m_mutex; // m_fd, and the descriptor's use
		int m_fd = -1;

		// The pool's list (most recently used first), under the pool's mutex and m_mutex both.
		slot* m_prev = nullptr;
		slot* m_next = nullptr;
		bool m_linked = false;
	};

	struct stats
	{
		std::size_t cap = 0;
		std::size_t open = 0;         // descriptors the slots hold now
		std::size_t slots = 0;        // slots alive
		std::size_t most_open = 0;    // the most held at once
		std::size_t most_slots = 0;   // the most slots alive at once
		std::uint64_t reopens = 0;    // descriptors opened again after the pool closed them
		std::uint64_t evictions = 0;  // descriptors closed for the cap
		std::uint64_t shed = 0;       // descriptors closed by shed()
		std::uint64_t reopen_failures = 0;
		int last_errno = 0;           // the last failed reopen's
		std::uint64_t drops = 0;      // PS5SX3 TB21: descriptors closed by slot::drop() (a read failed on them)
	};

	class pool
	{
	public:
		explicit pool(std::size_t cap = 96)
			: m_cap(cap ? cap : 1)
		{
		}

		pool(const pool&) = delete;
		pool& operator=(const pool&) = delete;

		void set_cap(std::size_t cap)
		{
			std::lock_guard lock(m_mutex);
			m_cap = cap ? cap : 1;
			evict_locked(nullptr, m_cap);
		}

		std::size_t cap() const
		{
			std::lock_guard lock(m_mutex);
			return m_cap;
		}

		// Closes up to `n` descriptors of idle slots (the least recently used first): an open elsewhere failed with EMFILE. Returns how
		// many it closed. Never touches `except` (the caller's own slot, whose mutex it holds).
		std::size_t shed(std::size_t n, slot* except = nullptr)
		{
			std::lock_guard lock(m_mutex);
			const std::size_t before = m_open;
			evict_locked(except, m_open > n ? m_open - n : 0);
			const std::size_t closed = before - m_open;
			m_stats.shed += closed;
			m_stats.evictions -= closed; // counted as shed, not as evictions for the cap
			return closed;
		}

		// PS5SX3 (AI-assisted, 2026-12-31): closes every descriptor that is not in use right now, as slot::drop() does: a drive went away. Those of other
		// drives open again at their next use, as after the cap.
		void drop_idle()
		{
			std::lock_guard lock(m_mutex);
			const std::size_t before = m_open;
			evict_locked(nullptr, 0);
			m_stats.drops += before - m_open;
			m_stats.evictions -= before - m_open; // counted as drops, not as evictions for the cap
		}

		stats get_stats() const
		{
			std::lock_guard lock(m_mutex);
			stats s = m_stats;
			s.cap = m_cap;
			s.open = m_open;
			s.slots = m_slots;
			return s;
		}

		std::string stats_text() const
		{
			const stats s = get_stats();
			std::string text = std::to_string(s.open) + " of " + std::to_string(s.slots) + " game file(s) hold a descriptor (cap " + std::to_string(s.cap) +
				"; most " + std::to_string(s.most_open) + " descriptors, " + std::to_string(s.most_slots) + " files); " + std::to_string(s.evictions) +
				" closed for the cap, " + std::to_string(s.shed) + " shed for an EMFILE, " + std::to_string(s.reopens) + " opened again";

			if (s.reopen_failures)
			{
				text += ", " + std::to_string(s.reopen_failures) + " could not be opened again (errno " + std::to_string(s.last_errno) + ")";
			}

			if (s.drops)
			{
				text += ", " + std::to_string(s.drops) + " closed after a failed read";
			}

			return text;
		}

	private:
		friend class slot;

		void slot_born()
		{
			std::lock_guard lock(m_mutex);
			m_slots++;
			m_stats.most_slots = std::max(m_stats.most_slots, m_slots);
		}

		void slot_gone(slot* s)
		{
			std::lock_guard lock(m_mutex);
			m_slots--;

			if (s->m_linked)
			{
				unlink_locked(s);
			}
		}

		// s->m_mutex is held by the caller (slot::drop), which closes the descriptor next.
		void dropped(slot* s)
		{
			std::lock_guard lock(m_mutex);

			if (s->m_linked)
			{
				unlink_locked(s);
			}

			m_stats.drops++;
		}

		// s->m_mutex is held by the caller; s holds a descriptor (new or not).
		void touch(slot* s, bool reopened)
		{
			std::lock_guard lock(m_mutex);

			if (reopened)
			{
				m_stats.reopens++;
			}

			if (s->m_linked)
			{
				if (m_head == s)
				{
					return;
				}

				unlink_locked(s);
			}

			s->m_prev = nullptr;
			s->m_next = m_head;

			if (m_head)
			{
				m_head->m_prev = s;
			}

			m_head = s;

			if (!m_tail)
			{
				m_tail = s;
			}

			s->m_linked = true;
			m_open++;
			m_stats.most_open = std::max(m_stats.most_open, m_open);
			evict_locked(s, m_cap);
		}

		void reopen_failed(int err)
		{
			std::lock_guard lock(m_mutex);
			m_stats.reopen_failures++;
			m_stats.last_errno = err;
		}

		void unlink_locked(slot* s)
		{
			(s->m_prev ? s->m_prev->m_next : m_head) = s->m_next;
			(s->m_next ? s->m_next->m_prev : m_tail) = s->m_prev;
			s->m_prev = s->m_next = nullptr;
			s->m_linked = false;
			m_open--;
		}

		// Closes the least recently used idle descriptors until at most `keep` are open (busy slots and `except` are skipped).
		void evict_locked(slot* except, std::size_t keep)
		{
			for (slot* s = m_tail; s && m_open > keep;)
			{
				slot* const prev = s->m_prev;

				if (s != except && s->m_mutex.try_lock())
				{
					unlink_locked(s);
					::close(s->m_fd);
					s->m_fd = -1;
					s->m_mutex.unlock();
					m_stats.evictions++;
				}

				s = prev;
			}
		}

		mutable std::mutex m_mutex;
		std::size_t m_cap;
		std::size_t m_open = 0;
		std::size_t m_slots = 0;
		slot* m_head = nullptr;
		slot* m_tail = nullptr;
		stats m_stats{};
	};

	inline slot::slot(pool& p, std::string path, int fd)
		: m_pool(p)
		, m_path(std::move(path))
	{
		m_pool.slot_born();

		if (fd >= 0)
		{
			std::lock_guard lock(m_mutex);
			m_fd = fd;
			m_pool.touch(this, false);
		}
	}

	inline slot::~slot()
	{
		std::lock_guard lock(m_mutex);
		m_pool.slot_gone(this);

		if (m_fd >= 0)
		{
			::close(m_fd);
			m_fd = -1;
		}
	}

	inline void slot::drop()
	{
		std::lock_guard lock(m_mutex);

		if (m_fd >= 0)
		{
			m_pool.dropped(this);
			::close(m_fd);
			m_fd = -1;
		}
	}

	template <typename F>
	bool slot::with_fd(F&& f)
	{
		std::lock_guard lock(m_mutex);
		bool reopened = false;

		if (m_fd < 0)
		{
			m_fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC);

			if (m_fd < 0 && (errno == EMFILE || errno == ENFILE) && m_pool.shed(8, this))
			{
				m_fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC);
			}

			if (m_fd < 0)
			{
				const int err = errno;
				m_pool.reopen_failed(err);
				errno = err;
				return false;
			}

			reopened = true;
		}

		m_pool.touch(this, reopened);
		f(m_fd);
		return true;
	}

	// The title's pool for game files (lv2_file::open_raw); its cap is set at the start from the descriptors the title can hold.
	inline pool& global()
	{
		static pool s_pool;
		return s_pool;
	}

	// For an open elsewhere that failed with EMFILE: closes some idle game-file descriptors. Returns how many.
	inline std::size_t shed_global(std::size_t n = 16)
	{
		return global().shed(n);
	}
}
