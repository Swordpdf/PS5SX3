// RPCS3-PS5 (PS5SX3 TB8): the PS3's system cache in the title's memory (see ps5_memory_cache.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/filesystem/ps5_memory_cache.h"
#include "ps5/filesystem/ps5_fswrites.h"
#include "ps5/logging/ps5_log.h"

#include "Utilities/File.h"
#include "util/shared_ptr.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
	// The device's name. fs::get_virtual_device() sends a path to a device when it starts with "/vfsv0_" and has a '_' at index 29 and no
	// '/' before it; the device manager finds the device by the text between the first '_' after "/vfsv0_" and the first '/'
	// (Utilities/File.cpp): "dev_hdd1_memory_cache".
	constexpr std::string_view c_name = "/vfsv0_ps5sx3_dev_hdd1_memory_cache";
	static_assert(c_name.starts_with("/vfsv0_") && c_name[29] == '_' && c_name.find('/', 1) == std::string_view::npos);
	constexpr std::string_view c_key = c_name.substr(c_name.find('_', 7) + 1);

	constexpr u64 c_chunk = ps5::syscache::chunk_bytes;
	constexpr u64 c_page = ps5::syscache::page_bytes;
	constexpr u64 c_slab = ps5::syscache::slab_bytes;
	constexpr usz c_slab_pages = static_cast<usz>(c_slab / c_page);
	static_assert(c_slab_pages <= 0x10000); // a page's index in its slab is a u16
	constexpr u64 c_limit = ps5::syscache::limit_bytes;
	constexpr u64 c_memory_most = ps5::syscache::memory_most_bytes; // TB16: the grow headroom's bound (it was c_limit, 2 GiB then)
	constexpr u64 c_max_size = (4ull << 30) - 1; // the largest file FAT32 holds (the PS3's dev_hdd1): nothing is written or sized past it
	constexpr const char* c_spill_name = "spill.bin";

	// PS5SX3 TB9: giving memory back under the floor (give_back()).
	constexpr u64 c_give_back_slabs = 2;              // a round moves the chunks with a page in this many slabs (4 MiB)
	constexpr u64 c_give_back_headroom = 64ull << 20; // once begun, it goes on until this much over the floor is free
	constexpr u64 c_regrow_headroom = 256ull << 20;   // after it, the caches take slabs again only with this much over the floor free
	constexpr auto c_give_back_watch = std::chrono::milliseconds(250); // the thread looks this often (the console's answer's age)
	constexpr auto c_give_back_pause = std::chrono::milliseconds(20);  // and this long between rounds while there is more to give

	constexpr u64 round_page(u64 bytes)
	{
		return (bytes + c_page - 1) & ~(c_page - 1);
	}

	// The settings (configure()).
	std::atomic<u64> g_cap{0};
	std::atomic<u64> g_floor{0};
	std::atomic<u64> g_grow_headroom{0}; // TB14.4
	std::atomic<u64 (*)()> g_free_memory{nullptr};
	std::atomic<void* (*)(u64)> g_take_slab{nullptr};
	std::atomic<void (*)(void*, u64)> g_give_slab{nullptr};

	// The files' sizes (limit_bytes, 8 GiB): every file's size rounded up to 4 KiB. A write or a growth reserves its part before it changes anything.
	std::atomic<u64> g_used{0};

	// The memory (the slabs held, and the pages in use in them) and the spill file (its chunks).
	std::atomic<u64> g_memory{0};
	std::atomic<u64> g_pages{0};
	std::atomic<u64> g_spill{0};
	std::atomic<u64> g_peak_memory{0};
	std::atomic<u64> g_peak_spill{0};
	std::atomic<u64> g_slabs_taken{0};
	std::atomic<u64> g_slabs_given{0};
	std::atomic<u64> g_moved{0};
	std::atomic<u64> g_spill_written{0};
	std::atomic<u64> g_given_bytes{0};  // TB9: slabs given back under the floor, since the last summary()
	std::atomic<u64> g_given_chunks{0}; // ... and the chunks moved to the spill file for it
	std::atomic<u64> g_spill_by_helper{0};    // TB14.4: of g_spill_written, what the PS5SX3 Helper wrote, since the last summary()
	std::atomic<u64> g_spill_helper_short{0}; // TB14.4: its writes that came back short
	std::atomic<u64> g_peak_grown{0};         // TB14.4: the most held past the most (the grow headroom), since the last summary()

	// TB9: memory was given back under the floor: the caches take slabs again only with c_regrow_headroom over the floor free.
	std::atomic<bool> g_pressure{false};

	// Each reason for a chunk to go to the spill file is logged once, until the next summary().
	std::atomic<bool> g_told_cap{false};
	std::atomic<bool> g_told_floor{false};
	std::atomic<bool> g_told_regrow{false};
	std::atomic<bool> g_told_slab_error{false};
	std::atomic<bool> g_told_spill_error{false};
	std::atomic<bool> g_told_grow{false};
	std::atomic<bool> g_told_spill_helper{false};

	std::atomic<u64> g_serial{0};

	// TB9: what a chunk was last read or written at: a number that grows with every read and write of a cache file (give_back() moves the
	// chunks used longest ago).
	std::atomic<u64> g_use_clock{0};

	u64 next_use()
	{
		return g_use_clock.fetch_add(1, std::memory_order_relaxed) + 1;
	}

	// TB9: the slabs give_back() gives back from the calling thread (page_give() adds them while it is set).
	thread_local u64* t_given = nullptr;

	double mib(u64 bytes)
	{
		return static_cast<double>(bytes) / 1048576.0;
	}

	void raise_peak(std::atomic<u64>& peak, u64 value)
	{
		for (u64 seen = peak.load(); value > seen && !peak.compare_exchange_weak(seen, value);)
		{
		}
	}

	s64 now()
	{
		return static_cast<s64>(std::time(nullptr));
	}

	// `bytes` more of limit_bytes, or none (false).
	bool take_used(u64 bytes)
	{
		u64 used = g_used.load();

		do
		{
			if (used + bytes > c_limit)
			{
				return false;
			}
		}
		while (!g_used.compare_exchange_weak(used, used + bytes));

		return true;
	}

	// --- the spill file ---------------------------------------------------------------------------------------------------------
	//
	// One file for every cache file's spilled chunks, in slots of c_chunk. A slot given back is reused before the file grows; what a slot
	// held before stays in the file, so a chunk knows how much of its slot is its own (chunk::valid) and how far the slot was ever
	// written (chunk::dirty): what lies between the two is written over with zeros before a write past it makes it part of the chunk.

	struct spill_slot
	{
		u64 offset;
		u32 dirty;
	};

	std::mutex g_spill_mutex; // the members below except g_spill_fd's reads
	std::string g_spill_dir;
	std::atomic<int> g_spill_fd{-1};
	bool g_spill_refused = false;   // the file could not be made: not tried again until configure()
	u64 g_spill_next = 0;           // the first offset no slot has had yet
	std::vector<spill_slot> g_spill_free;
	u64 g_spill_slots = 0;          // slots in use

	std::string spill_path()
	{
		return g_spill_dir + c_spill_name;
	}

	// The files an earlier run left in the spill folder (g_spill_mutex held).
	void empty_spill_dir()
	{
		if (g_spill_dir.empty())
		{
			return;
		}

		if (DIR* dir = ::opendir(g_spill_dir.c_str()))
		{
			while (const dirent* e = ::readdir(dir))
			{
				const std::string name = e->d_name;
				struct stat st{};

				if (name != "." && name != ".." && ::stat((g_spill_dir + name).c_str(), &st) == 0 && S_ISREG(st.st_mode))
				{
					::unlink((g_spill_dir + name).c_str());
				}
			}

			::closedir(dir);
		}
	}

	// A slot for a chunk: its offset in the file, and how far it was written before (0 for a new one). False when the file cannot be
	// made (logged once).
	bool spill_take(u64& offset, u32& dirty)
	{
		std::lock_guard lock(g_spill_mutex);

		if (g_spill_fd.load() < 0)
		{
			if (g_spill_dir.empty() || g_spill_refused)
			{
				return false;
			}

			::mkdir(g_spill_dir.c_str(), 0777);
			const int fd = ::open(spill_path().c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);

			if (fd < 0)
			{
				g_spill_refused = true;

				if (!g_told_spill_error.exchange(true))
				{
					ps5::log::error("SYSCACHE", "the spill file %s cannot be made (%s): chunks stay in memory past the most while the floor allows",
						spill_path().c_str(), std::strerror(errno));
				}

				return false;
			}

			g_spill_fd.store(fd);
			g_spill_next = 0;
			g_spill_free.clear();
		}

		if (!g_spill_free.empty())
		{
			offset = g_spill_free.back().offset;
			dirty = g_spill_free.back().dirty;
			g_spill_free.pop_back();
		}
		else
		{
			offset = g_spill_next;
			dirty = 0;
			g_spill_next += c_chunk;
		}

		g_spill_slots++;
		return true;
	}

	// A slot back. When none is left in use the file is cut to nothing (the space goes back to the console's storage).
	void spill_give(u64 offset, u32 dirty)
	{
		std::lock_guard lock(g_spill_mutex);

		if (--g_spill_slots == 0)
		{
			if (const int fd = g_spill_fd.load(); fd >= 0 && ::ftruncate(fd, 0) != 0)
			{
				ps5::log::warning("SYSCACHE", "the spill file could not be emptied (%s)", std::strerror(errno));
			}

			g_spill_next = 0;
			g_spill_free.clear();
			return;
		}

		g_spill_free.push_back({offset, dirty});
	}

	// PS5SX3 TB14.4: the spill file's writes through the PS5SX3 Helper (fs::remote_writer, Utilities/File.h: ps5_install_writer.h's
	// title_files() while "Helper File Writes" is on and the helper answers). Once the console holds the title's writes back (each of them
	// up to a second, 0.5-2 MiB a second), a game thread that moved a chunk to the spill file waited with the cache file's lock held; the
	// helper's writes are not held back with the title's. Writes of fs::remote_writer::remote_min or more go there; what it does not write
	// (it answered short, or not in time) the title writes itself, and the helper is not asked again for 30 s. The file is the title's: it
	// is opened over there as the file the title has open (its device and inode), and its reads are the title's own.
	constexpr auto c_spill_helper_retry = std::chrono::seconds(30);
	std::shared_mutex g_spill_remote_mutex; // the three below (after g_spill_mutex when both are held)
	fs::remote_writer* g_spill_remote = nullptr;
	u64 g_spill_rfile = 0;
	std::chrono::steady_clock::time_point g_spill_remote_retry{};

	// The spill file is the title's alone from now on (and the helper asked again after `retry`).
	void spill_remote_drop(std::chrono::steady_clock::duration retry)
	{
		std::unique_lock lock(g_spill_remote_mutex);

		if (g_spill_rfile && g_spill_remote)
		{
			g_spill_remote->close(g_spill_rfile);
		}

		g_spill_rfile = 0;
		g_spill_remote = nullptr;
		g_spill_remote_retry = std::chrono::steady_clock::now() + retry;
	}

	// The helper's number for the spill file, opened there at the first write it may take; 0: the title writes.
	u64 spill_remote_file(fs::remote_writer*& remote, int fd, const std::string& path)
	{
		remote = fs::get_remote_writer();

		if (!remote)
		{
			return 0;
		}

		{
			std::shared_lock lock(g_spill_remote_mutex);

			if (g_spill_rfile && g_spill_remote == remote)
			{
				return g_spill_rfile;
			}

			if (!g_spill_rfile && std::chrono::steady_clock::now() < g_spill_remote_retry)
			{
				return 0;
			}
		}

		std::unique_lock lock(g_spill_remote_mutex);

		if (g_spill_rfile && g_spill_remote == remote)
		{
			return g_spill_rfile;
		}

		if (g_spill_rfile && g_spill_remote)
		{
			g_spill_remote->close(g_spill_rfile); // another writer now: the file is opened again with it
			g_spill_rfile = 0;
		}

		const auto now = std::chrono::steady_clock::now();

		if (now < g_spill_remote_retry)
		{
			return 0;
		}

		g_spill_remote_retry = now + c_spill_helper_retry;
		struct ::stat st{};

		if (path.empty() || !remote->covers(path) || ::fstat(fd, &st) != 0 || !st.st_ino)
		{
			return 0;
		}

		bool unknown = false; // (no flags: nothing is made over there either way)
		g_spill_rfile = remote->open(path, 0, static_cast<u64>(st.st_dev), static_cast<u64>(st.st_ino), unknown);
		g_spill_remote = g_spill_rfile ? remote : nullptr;

		if (g_spill_rfile && !g_told_spill_helper.exchange(true))
		{
			ps5::log::info("SYSCACHE", "the spill file's writes of %llu KiB or more go through the PS5SX3 Helper (%s)",
				static_cast<unsigned long long>(fs::remote_writer::remote_min >> 10), path.c_str());
		}

		return g_spill_rfile;
	}

	// The bytes from the first that the helper wrote at `at` (the rest is the caller's).
	u64 spill_remote_write(int fd, u64 at, const void* data, u64 count)
	{
		if (count < fs::remote_writer::remote_min)
		{
			return 0;
		}

		std::string path;
		{
			std::lock_guard lock(g_spill_mutex);

			if (g_spill_fd.load() != fd)
			{
				return 0;
			}

			path = spill_path();
		}

		fs::remote_writer* remote = nullptr;
		const u64 file = spill_remote_file(remote, fd, path);

		if (!file)
		{
			return 0;
		}

		u64 done = 0;
		{
			std::shared_lock lock(g_spill_remote_mutex);

			if (g_spill_rfile != file || g_spill_remote != remote)
			{
				return 0;
			}

			done = std::min(remote->write(file, at, data, count), count);
		}

		if (done < count)
		{
			g_spill_helper_short++;
			std::unique_lock lock(g_spill_remote_mutex);

			if (g_spill_rfile == file && g_spill_remote == remote)
			{
				remote->close(file);
				g_spill_rfile = 0;
				g_spill_remote = nullptr;
				g_spill_remote_retry = std::chrono::steady_clock::now() + c_spill_helper_retry;
			}
		}

		g_spill_written += done;
		g_spill_by_helper += done;
		return done;
	}

	bool spill_pwrite(u64 at, const void* data, u64 count)
	{
		const int fd = g_spill_fd.load();
		const u8* p = static_cast<const u8*>(data);

		if (const u64 by_helper = fd >= 0 ? spill_remote_write(fd, at, data, count) : 0)
		{
			p += by_helper;
			at += by_helper;
			count -= by_helper;
		}

		while (count)
		{
			const ssize_t n = ::pwrite(fd, p, count, static_cast<off_t>(at));

			if (n < 0 && errno == EINTR)
			{
				continue;
			}

			if (n <= 0)
			{
				fs::g_tls_error = n < 0 && errno != ENOSPC ? fs::error::unknown : fs::error::nospace;

				if (!g_told_spill_error.exchange(true))
				{
					ps5::log::error("SYSCACHE", "a write to the spill file failed (%s): the game's write is cut short", n < 0 ? std::strerror(errno) : "nothing written");
				}

				return false;
			}

			ps5::fswrites::count(static_cast<u64>(n));
			g_spill_written += static_cast<u64>(n);
			p += n;
			at += static_cast<u64>(n);
			count -= static_cast<u64>(n);
		}

		return true;
	}

	bool spill_pread(u64 at, void* data, u64 count)
	{
		const int fd = g_spill_fd.load();
		u8* p = static_cast<u8*>(data);

		while (count)
		{
			const ssize_t n = ::pread(fd, p, count, static_cast<off_t>(at));

			if (n < 0 && errno == EINTR)
			{
				continue;
			}

			if (n <= 0)
			{
				// Every byte a chunk counts as its own was written: a short file is an error of the storage.
				fs::g_tls_error = fs::error::unknown;

				if (!g_told_spill_error.exchange(true))
				{
					ps5::log::error("SYSCACHE", "a read of the spill file failed (%s): the game's read is cut short", n < 0 ? std::strerror(errno) : "the file is shorter");
				}

				return false;
			}

			p += n;
			at += static_cast<u64>(n);
			count -= static_cast<u64>(n);
		}

		return true;
	}

	// --- the memory ------------------------------------------------------------------------------------------------------------------
	//
	// Pages of 4 KiB in slabs of 2 MiB that the memory backend takes from the console's direct memory and gives back (ps5_memory_cache.h).
	// The most in memory and the floor count slabs, which are what the console gives; a slab goes back as soon as its last page does.

	// The floor. The console's answer can be up to a quarter of a second old (ps5::mem::free_direct_bytes), so what the caches took in
	// memory since that answer came is taken off it: the answer is trusted less, never more.
	std::mutex g_floor_mutex;
	u64 g_floor_answer = ~0ull; // the last answer
	u64 g_floor_base = 0;       // g_memory when it came

	// The answer, and the caches' memory since it came: taken (more held now than then) or given back (less held).
	struct free_answer
	{
		u64 answer = 0;
		u64 taken_since = 0;
		u64 given_since = 0;
	};

	free_answer ask_free(u64 (*ask)())
	{
		free_answer a;
		a.answer = ask();
		std::lock_guard lock(g_floor_mutex);
		const u64 held = g_memory.load();

		if (a.answer != g_floor_answer)
		{
			g_floor_answer = a.answer;
			g_floor_base = held;
		}

		a.taken_since = held > g_floor_base ? held - g_floor_base : 0;
		a.given_since = held < g_floor_base ? g_floor_base - held : 0;
		return a;
	}

	bool floor_allows(u64 more)
	{
		const auto ask = g_free_memory.load();

		if (!ask)
		{
			return true;
		}

		// Trusted less, never more: what the caches gave back since the answer is not counted here (the GPU may have it already).
		const free_answer a = ask_free(ask);
		const u64 floor = g_floor.load();
		const u64 free_now = a.answer > a.taken_since ? a.answer - a.taken_since : 0;

		// TB9: after memory was given back under the floor, slabs again only with c_regrow_headroom over it.
		if (g_pressure.load())
		{
			if (free_now < floor + c_regrow_headroom)
			{
				if (!g_told_regrow.exchange(true))
				{
					ps5::log::warning("SYSCACHE", "the caches gave memory back under the floor and take it again only with %.0f MiB of the console's direct "
						"memory free (System Cache Memory Floor MB and %.0f MiB; %.0f MiB free, %.1f MiB of caches in memory): chunks go to the spill file",
						mib(floor + c_regrow_headroom), mib(c_regrow_headroom), mib(free_now), mib(g_memory.load()));
				}

				return false;
			}

			g_pressure.store(false);
		}

		if (free_now >= floor + more)
		{
			return true;
		}

		if (!g_told_floor.exchange(true))
		{
			ps5::log::warning("SYSCACHE", "another slab would leave less than %.0f MiB of the console's direct memory free (System Cache Memory Floor MB; "
				"%.0f MiB free, %.1f MiB of caches in memory): chunks go to the spill file", mib(floor), mib(free_now), mib(g_memory.load()));
		}

		return false;
	}

	// PS5SX3 TB14.4: past the most while the console has the floor and the grow headroom free (and the caches did not give memory back under
	// the floor: g_pressure), up to memory_most_bytes (2 GiB). Only with the floor checked (free_memory set) and a headroom set.
	bool grow_allows(u64 held, u64 more)
	{
		const u64 headroom = g_grow_headroom.load();
		const auto ask = g_free_memory.load();

		if (!headroom || !ask || g_pressure.load() || held + more > c_memory_most + c_slab)
		{
			return false;
		}

		const free_answer a = ask_free(ask);
		const u64 free_now = a.answer > a.taken_since ? a.answer - a.taken_since : 0;
		return free_now >= g_floor.load() + headroom + more;
	}

	// `more` bytes of memory counted for the caches: under the most (unless past_cap: the spill file could not be had; or TB14.4 grow_allows())
	// and above the floor.
	bool take_memory(u64 more, bool past_cap)
	{
		const u64 cap = g_cap.load();
		u64 held = g_memory.load();
		bool grow = false;

		const auto at_cap = [&]
		{
			if (past_cap || grow || held + more <= cap)
			{
				return false;
			}

			if (grow_allows(held, more))
			{
				grow = true;

				if (!g_told_grow.exchange(true))
				{
					ps5::log::info("SYSCACHE", "%.1f MiB of caches in memory, the most (System Cache In Memory MB: %.0f), and the console has the floor and "
						"%.0f MiB more free (System Cache Grow Headroom MB): the caches grow on in memory while it does", mib(held), mib(cap),
						mib(g_grow_headroom.load()));
				}

				return false;
			}

			if (!g_told_cap.exchange(true))
			{
				ps5::log::warning("SYSCACHE", "%.1f MiB of caches in memory, the most (System Cache In Memory MB: %.0f%s): chunks go to the spill file",
					mib(held), mib(cap), g_grow_headroom.load() && g_free_memory.load() ? ", and the console does not have the floor and the grow headroom free" : "");
			}

			return true;
		};

		if (at_cap() || !floor_allows(more))
		{
			return false;
		}

		do
		{
			if (at_cap())
			{
				return false;
			}
		}
		while (!g_memory.compare_exchange_weak(held, held + more));

		raise_peak(g_peak_memory, held + more);

		if (held + more > cap)
		{
			raise_peak(g_peak_grown, held + more - cap);
		}

		return true;
	}

	// The slabs. A slab's pages that are not in use are in its `free` (the next one to give at the back); a slab with a page free is in
	// g_slabs_with_room, by number, and the lowest number gives first.
	struct slab
	{
		u8* base = nullptr;                   // null: this number has no slab
		void (*give)(void*, u64) = nullptr;   // what gives it back (the function of the configure() it was taken under)
		std::vector<u16> free;
	};

	std::mutex g_slab_mutex; // what follows
	std::vector<slab> g_slabs;           // by number
	std::set<u32> g_slab_numbers;        // numbers without a slab (the lowest is given to the next slab)
	std::set<u32> g_slabs_with_room;
	std::map<const u8*, u32> g_slab_at;  // a slab's number by its address

	void* heap_slab(u64 bytes)
	{
		return ::operator new(bytes, std::align_val_t{c_page}, std::nothrow);
	}

	void heap_slab_back(void* slab, u64)
	{
		::operator delete(slab, std::align_val_t{c_page});
	}

	// A page for a chunk, zeroed: from a slab with room, else from a new slab (under the most and above the floor); null when memory may
	// not, or cannot, have it.
	u8* page_take(bool past_cap)
	{
		std::lock_guard lock(g_slab_mutex);

		if (g_slabs_with_room.empty())
		{
			if (!take_memory(c_slab, past_cap))
			{
				return nullptr;
			}

			const auto take = g_take_slab.load();
			const auto give = g_give_slab.load();
			u8* const base = static_cast<u8*>(take ? take(c_slab) : heap_slab(c_slab));

			if (!base)
			{
				g_memory -= c_slab;

				if (!g_told_slab_error.exchange(true))
				{
					ps5::log::error("SYSCACHE", "the console gave no memory for a slab of 2 MiB (%.1f MiB of caches in memory): chunks go to the spill file",
						mib(g_memory.load()));
				}

				return nullptr;
			}

			u32 number = static_cast<u32>(g_slabs.size());

			if (!g_slab_numbers.empty())
			{
				number = *g_slab_numbers.begin();
				g_slab_numbers.erase(g_slab_numbers.begin());
			}
			else
			{
				g_slabs.emplace_back();
			}

			slab& s = g_slabs[number];
			s.base = base;
			s.give = take ? give : &heap_slab_back;
			s.free.resize(c_slab_pages);

			for (usz i = 0; i < c_slab_pages; i++)
			{
				s.free[i] = static_cast<u16>(c_slab_pages - 1 - i); // its first page first
			}

			g_slab_at.emplace(base, number);
			g_slabs_with_room.insert(number);
			g_slabs_taken++;
		}

		const u32 number = *g_slabs_with_room.begin();
		slab& s = g_slabs[number];
		u8* const page = s.base + static_cast<usz>(s.free.back()) * c_page;
		s.free.pop_back();

		if (s.free.empty())
		{
			g_slabs_with_room.erase(number);
		}

		g_pages += c_page;
		std::memset(page, 0, c_page);
		return page;
	}

	// A page back to its slab; the slab's last page gives the slab back to the console.
	void page_give(u8* page)
	{
		std::lock_guard lock(g_slab_mutex);
		const auto at = std::prev(g_slab_at.upper_bound(page));
		const u32 number = at->second;
		slab& s = g_slabs[number];

		if (s.free.empty())
		{
			g_slabs_with_room.insert(number);
		}

		s.free.push_back(static_cast<u16>((page - s.base) / static_cast<s64>(c_page)));
		g_pages -= c_page;

		if (s.free.size() < c_slab_pages)
		{
			return;
		}

		s.give(s.base, c_slab);
		g_slab_at.erase(at);
		g_slabs_with_room.erase(number);
		s = slab{};
		g_slab_numbers.insert(number);
		g_memory -= c_slab;
		g_slabs_given++;

		if (t_given)
		{
			*t_given += c_slab;
		}
	}

	// --- the files and folders ---------------------------------------------------------------------------------------------------

	struct chunk
	{
		std::vector<u8*> pages; // in memory: its pages by index (null, or past the end: never written, zeros)
		u64 slot = umax;        // or in the spill file at this offset
		u32 valid = 0;          // spilled: the bytes from the chunk's start that the slot holds (the rest reads as zeros)
		u32 dirty = 0;          // spilled: how far the slot was ever written
		mutable u64 used = 0;   // TB9: g_use_clock when it was last read or written (reads set it under the file's shared lock)

		bool spilled() const
		{
			return slot != umax;
		}

		void touch(u64 stamp) const
		{
			std::atomic_ref<u64>(used).store(stamp, std::memory_order_relaxed);
		}

		u64 last_use() const
		{
			return std::atomic_ref<u64>(used).load(std::memory_order_relaxed);
		}

		bool empty() const
		{
			return !spilled() && pages.empty();
		}

		// What the chunk holds goes: its pages, or its slot to the spill file.
		void drop()
		{
			if (spilled())
			{
				spill_give(slot, dirty);
				slot = umax;
				valid = 0;
				dirty = 0;
				g_spill -= c_chunk;
				return;
			}

			for (u8* page : pages)
			{
				if (page)
				{
					page_give(page);
				}
			}

			pages.clear();
			pages.shrink_to_fit();
		}

		// The chunk keeps its first `length` bytes (0 < length < c_chunk): the pages past them go, and the rest of the last one reads as zeros.
		void trim(u64 length)
		{
			if (spilled())
			{
				valid = std::min<u32>(valid, static_cast<u32>(length));
				return;
			}

			const usz keep = static_cast<usz>((length + c_page - 1) / c_page);

			for (usz p = keep; p < pages.size(); p++)
			{
				if (pages[p])
				{
					page_give(pages[p]);
				}
			}

			if (pages.size() > keep)
			{
				pages.resize(keep);
			}

			if (length % c_page && pages.size() == keep && pages[keep - 1])
			{
				std::memset(pages[keep - 1] + length % c_page, 0, c_page - length % c_page);
			}
		}

		// In memory: count bytes at `within` in and out, page by page.
		void copy_in(u64 within, const u8* in, u64 count)
		{
			for (u64 done = 0; done < count;)
			{
				const u64 at = within + done;
				const u64 n = std::min(count - done, c_page - at % c_page);
				std::memcpy(pages[static_cast<usz>(at / c_page)] + at % c_page, in + done, n);
				done += n;
			}
		}

		void copy_out(u64 within, u8* out, u64 count) const
		{
			for (u64 done = 0; done < count;)
			{
				const u64 at = within + done;
				const usz p = static_cast<usz>(at / c_page);
				const u64 n = std::min(count - done, c_page - at % c_page);

				if (p < pages.size() && pages[p])
				{
					std::memcpy(out + done, pages[p] + at % c_page, n);
				}
				else
				{
					std::memset(out + done, 0, n);
				}

				done += n;
			}
		}

		// count bytes at `within` into a spilled chunk.
		bool spill_write(u64 within, const void* data, u64 count)
		{
			// Stale bytes of the slot between the chunk's end and the write become zeros first.
			if (within > valid && valid < dirty)
			{
				const u64 stale = std::min<u64>(within, dirty) - valid;
				const std::vector<u8> zeros(stale);

				if (!spill_pwrite(slot + valid, zeros.data(), stale))
				{
					return false;
				}

				valid = static_cast<u32>(valid + stale);
			}

			if (!spill_pwrite(slot + within, data, count))
			{
				return false;
			}

			valid = std::max<u32>(valid, static_cast<u32>(within + count));
			dirty = std::max(dirty, valid);
			return true;
		}

		bool spill_read(u64 within, void* out, u64 count) const
		{
			const u64 have = within < valid ? std::min<u64>(count, valid - within) : 0;

			if (have && !spill_pread(slot + within, out, have))
			{
				return false;
			}

			std::memset(static_cast<u8*>(out) + have, 0, count - have);
			return true;
		}

		// From memory to the spill file, with what the chunk holds. False, and the chunk as it was, when the spill file cannot take it.
		bool to_spill()
		{
			u64 offset = 0;
			u32 was = 0;

			if (!spill_take(offset, was))
			{
				return false;
			}

			// TB14.4: what it holds in one write (up to its last page, a page never written as zeros), not a write a page: once the console
			// holds the title's writes back each write can take a while, and the game's thread waits here with the file's unique lock held.
			usz last = pages.size();

			while (last && !pages[last - 1])
			{
				last--;
			}

			const bool held = last != 0;
			const u64 length = static_cast<u64>(last) * c_page;

			if (held)
			{
				std::vector<u8> image(static_cast<usz>(length));

				for (usz p = 0; p < last; p++)
				{
					if (pages[p])
					{
						std::memcpy(image.data() + p * c_page, pages[p], c_page);
					}
					else
					{
						std::memset(image.data() + p * c_page, 0, c_page);
					}
				}

				if (!spill_pwrite(offset, image.data(), length))
				{
					spill_give(offset, std::max<u32>(was, static_cast<u32>(length)));
					return false;
				}
			}

			slot = offset;
			valid = static_cast<u32>(length);
			dirty = std::max<u32>(was, valid);

			for (u8* page : pages)
			{
				if (page)
				{
					page_give(page);
				}
			}

			pages.clear();
			pages.shrink_to_fit();
			g_spill += c_chunk;
			raise_peak(g_peak_spill, g_spill.load());
			g_moved += held;
			return true;
		}

		// Room for a write of [from, to) of the chunk: its pages in memory, or, once memory is short, the chunk in the spill file with what it
		// holds. The pages it takes go into `taken` (the chunk's index, the page's), so that a write that cannot be done gives them back.
		bool prepare(u64 from, u64 to, usz index, std::vector<std::pair<usz, usz>>& taken)
		{
			if (spilled())
			{
				return true;
			}

			const usz first = static_cast<usz>(from / c_page);
			const usz last = static_cast<usz>((to - 1) / c_page);

			if (pages.size() <= last)
			{
				pages.resize(last + 1);
			}

			for (usz p = first; p <= last; p++)
			{
				if (pages[p])
				{
					continue;
				}

				u8* page = page_take(false);

				if (!page)
				{
					if (to_spill())
					{
						return true;
					}

					// No spill file: memory past the most, while the floor allows.
					page = page_take(true);

					if (!page)
					{
						return false;
					}
				}

				pages[p] = page;
				taken.emplace_back(index, p);
			}

			return true;
		}
	};

	struct node;

	// TB9: the cache files alive (give_back() looks through them), a removed one that is still open included; a file takes itself out as it goes.
	std::mutex g_files_mutex;
	std::unordered_map<const node*, std::weak_ptr<node>> g_files;

	struct node
	{
		const bool is_dir;
		const u64 serial = ++g_serial;

		std::shared_mutex mutex; // what follows
		std::vector<chunk> chunks;
		u64 size = 0;
		s64 atime = now();
		s64 mtime = atime;
		s64 ctime = atime;

		explicit node(bool dir)
			: is_dir(dir)
		{
		}

		node(const node&) = delete;
		node& operator=(const node&) = delete;

		~node()
		{
			if (!is_dir)
			{
				std::lock_guard lock(g_files_mutex);
				g_files.erase(this);
			}

			drop_from(0);
			g_used -= round_page(size);
		}

		// Unique lock: the chunks from `index` on go.
		void drop_from(usz index)
		{
			for (usz i = index; i < chunks.size(); i++)
			{
				chunks[i].drop();
			}

			if (chunks.size() > index)
			{
				chunks.resize(index);
			}
		}

		// Unique lock. A growth takes its part of limit_bytes first (false and nospace when it does not fit); a shrink leaves zeros past the
		// new end, so that what a later growth adds reads as zeros.
		bool resize(u64 length)
		{
			const u64 before = round_page(size);
			const u64 after = round_page(length);

			if (after > before && !take_used(after - before))
			{
				fs::g_tls_error = fs::error::nospace;
				return false;
			}

			g_used -= before > after ? before - after : 0;

			const usz keep = static_cast<usz>((length + c_chunk - 1) / c_chunk);
			drop_from(keep);

			if (length < size && length % c_chunk && keep && chunks.size() == keep)
			{
				chunks[keep - 1].trim(length % c_chunk);
				chunks[keep - 1].touch(next_use());
			}

			size = length;
			mtime = now();
			return true;
		}

		// Shared lock. Short only when the spill file fails.
		u64 read_at(u64 offset, void* buffer, u64 count) const
		{
			if (offset >= size)
			{
				return 0;
			}

			count = std::min(count, size - offset);
			u8* out = static_cast<u8*>(buffer);
			const u64 stamp = next_use();

			for (u64 done = 0; done < count;)
			{
				const u64 at = offset + done;
				const usz index = static_cast<usz>(at / c_chunk);
				const u64 within = at % c_chunk;
				const u64 n = std::min(count - done, c_chunk - within);
				const chunk* c = index < chunks.size() ? &chunks[index] : nullptr;

				if (c)
				{
					c->touch(stamp);
				}

				if (c && c->spilled())
				{
					if (!c->spill_read(within, out + done, n))
					{
						return done;
					}
				}
				else if (c)
				{
					c->copy_out(within, out + done, n);
				}
				else
				{
					std::memset(out + done, 0, n);
				}

				done += n;
			}

			return count;
		}

		// Unique lock. A growth takes its part of limit_bytes, and every chunk the write touches gets its room (pages, or the spill file),
		// before anything is written: a write that does not fit, or finds neither memory nor the spill file, writes nothing and says the
		// device is full. Short only when the spill file fails.
		u64 write_at(u64 offset, const void* buffer, u64 count)
		{
			if (!count)
			{
				return 0;
			}

			const u64 end = offset + count;

			if (end < offset || end > c_max_size)
			{
				fs::g_tls_error = fs::error::nospace;
				return 0;
			}

			const u64 grow = end > size ? round_page(end) - round_page(size) : 0;

			if (grow && !take_used(grow))
			{
				fs::g_tls_error = fs::error::nospace;
				return 0;
			}

			const usz first = static_cast<usz>(offset / c_chunk);
			const usz last = static_cast<usz>((end - 1) / c_chunk);
			const usz old_count = chunks.size();
			chunks.resize(std::max<usz>(old_count, last + 1));
			std::vector<std::pair<usz, usz>> taken;
			std::vector<usz> fresh; // the chunks that held nothing before this write

			for (usz i = first; i <= last; i++)
			{
				if (chunks[i].empty())
				{
					fresh.push_back(i);
				}

				const u64 from = i == first ? offset % c_chunk : 0;
				const u64 to = i == last ? end - static_cast<u64>(i) * c_chunk : c_chunk;

				if (!chunks[i].prepare(from, to, i, taken))
				{
					// Neither memory nor the spill file: what this write took goes again (a chunk it moved to the spill file stays there).
					for (const auto& [ci, pi] : taken)
					{
						chunk& c = chunks[ci];

						if (!c.spilled() && pi < c.pages.size() && c.pages[pi])
						{
							page_give(c.pages[pi]);
							c.pages[pi] = nullptr;
						}
					}

					for (const usz ci : fresh)
					{
						chunks[ci].drop();
					}

					for (usz ci = first; ci <= last; ci++)
					{
						while (!chunks[ci].pages.empty() && !chunks[ci].pages.back())
						{
							chunks[ci].pages.pop_back();
						}
					}

					chunks.resize(old_count);
					g_used -= grow;
					fs::g_tls_error = fs::error::nospace;
					return 0;
				}
			}

			const u64 stamp = next_use();

			for (usz i = first; i <= last; i++)
			{
				chunks[i].touch(stamp);
			}

			const u8* in = static_cast<const u8*>(buffer);
			u64 done = 0;

			while (done < count)
			{
				const u64 at = offset + done;
				const usz index = static_cast<usz>(at / c_chunk);
				const u64 within = at % c_chunk;
				const u64 n = std::min(count - done, c_chunk - within);
				chunk& c = chunks[index];

				if (c.spilled())
				{
					if (!c.spill_write(within, in + done, n))
					{
						break;
					}
				}
				else
				{
					c.copy_in(within, in + done, n);
				}

				done += n;
			}

			const u64 new_size = std::max(size, offset + done);

			if (done < count && grow)
			{
				// The part of the growth that was not written goes back.
				g_used -= grow - (new_size > size ? round_page(new_size) - round_page(size) : 0);
			}

			size = new_size;
			mtime = now();
			return done;
		}

		fs::stat_t stat()
		{
			fs::stat_t info{};
			info.is_directory = is_dir;
			info.is_writable = true;

			std::shared_lock lock(mutex);
			info.size = is_dir ? 0 : size;
			info.atime = atime;
			info.mtime = mtime;
			info.ctime = ctime;
			return info;
		}
	};

	class memory_file final : public fs::file_base
	{
		std::shared_ptr<node> m_node;
		u64 m_pos = 0;
		const bool m_append;

	public:
		memory_file(std::shared_ptr<node> file, bool append)
			: m_node(std::move(file))
			, m_append(append)
		{
		}

		fs::stat_t get_stat() override
		{
			return m_node->stat();
		}

		void sync() override
		{
			// Nothing to write out: the spill file is scratch space that no run reads again.
		}

		bool trunc(u64 length) override
		{
			if (length > c_max_size)
			{
				fs::g_tls_error = fs::error::nospace;
				return false;
			}

			std::unique_lock lock(m_node->mutex);
			return m_node->resize(length);
		}

		u64 read(void* buffer, u64 count) override
		{
			const u64 n = read_at(m_pos, buffer, count);
			m_pos += n;
			return n;
		}

		u64 read_at(u64 offset, void* buffer, u64 count) override
		{
			std::shared_lock lock(m_node->mutex);
			return m_node->read_at(offset, buffer, count);
		}

		u64 write(const void* buffer, u64 count) override
		{
			std::unique_lock lock(m_node->mutex);

			if (m_append)
			{
				m_pos = m_node->size;
			}

			const u64 n = m_node->write_at(m_pos, buffer, count);
			m_pos += n;
			return n;
		}

		u64 seek(s64 offset, fs::seek_mode whence) override
		{
			const s64 base = whence == fs::seek_set ? 0 : whence == fs::seek_cur ? static_cast<s64>(m_pos) : static_cast<s64>(size());
			const s64 pos = base + offset;

			if (whence > fs::seek_end || pos < 0)
			{
				fs::g_tls_error = fs::error::inval;
				return -1;
			}

			m_pos = static_cast<u64>(pos);
			return m_pos;
		}

		u64 size() override
		{
			std::shared_lock lock(m_node->mutex);
			return m_node->size;
		}

		// Two handles of one file are the same file (sys_fs's savestates ask before they keep a file's contents of their own).
		fs::file_id get_id() override
		{
			fs::file_id id{"ps5_syscache_file"};
			id.data.resize(sizeof(u64));
			std::memcpy(id.data.data(), &m_node->serial, sizeof(u64));
			return id;
		}
	};

	class memory_dir final : public fs::dir_base
	{
		std::vector<fs::dir_entry> m_entries;
		usz m_pos = 0;

	public:
		explicit memory_dir(std::vector<fs::dir_entry> entries)
			: m_entries(std::move(entries))
		{
		}

		bool read(fs::dir_entry& entry) override
		{
			if (m_pos >= m_entries.size())
			{
				return false;
			}

			entry = m_entries[m_pos++];
			return true;
		}

		void rewind() override
		{
			m_pos = 0;
		}
	};

	class memory_device final : public fs::device_base
	{
		std::shared_mutex m_mutex; // the tree; a node's own lock comes after this one
		std::map<std::string, std::shared_ptr<node>> m_nodes; // by path below the device, "caches/BLES01234_X/fios"; the root is ""

		// A path below the device: no prefix, no empty or "." parts, ".." taken back.
		std::string key(std::string_view path) const
		{
			if (path.starts_with(fs_prefix))
			{
				path.remove_prefix(fs_prefix.size());
			}

			std::vector<std::string_view> parts;

			while (!path.empty())
			{
				const usz slash = path.find_first_of("/\\");
				const std::string_view part = path.substr(0, slash);
				path = slash == umax ? std::string_view{} : path.substr(slash + 1);

				if (part.empty() || part == ".")
				{
					continue;
				}

				if (part == "..")
				{
					if (!parts.empty())
					{
						parts.pop_back();
					}

					continue;
				}

				parts.push_back(part);
			}

			std::string result;

			for (const std::string_view part : parts)
			{
				if (!result.empty())
				{
					result += '/';
				}

				result += part;
			}

			return result;
		}

		static std::string parent_of(const std::string& path)
		{
			const usz slash = path.rfind('/');
			return slash == umax ? std::string{} : path.substr(0, slash);
		}

		// Under either lock.
		std::shared_ptr<node> find(const std::string& path) const
		{
			const auto it = m_nodes.find(path);
			return it == m_nodes.end() ? nullptr : it->second;
		}

		// Whether `path` can be made: its parent is a folder (noent when it is missing, notdir when it is a file).
		bool parent_ready(const std::string& path) const
		{
			const std::string parent = parent_of(path);

			if (parent.empty())
			{
				return true;
			}

			const auto found = find(parent);

			if (!found || !found->is_dir)
			{
				fs::g_tls_error = found ? fs::error::notdir : fs::error::noent;
				return false;
			}

			return true;
		}

		bool has_children(const std::string& path) const
		{
			const std::string below = path + '/';
			const auto it = m_nodes.lower_bound(below);
			return it != m_nodes.end() && it->first.starts_with(below);
		}

	public:
		explicit memory_device(std::string_view name)
		{
			fs_prefix = std::string{name};
		}

		bool stat(const std::string& path, fs::stat_t& info) override
		{
			const std::string at = key(path);
			std::shared_lock lock(m_mutex);

			if (at.empty())
			{
				info = {};
				info.is_directory = true;
				info.is_writable = true;
				return true;
			}

			const auto found = find(at);

			if (!found)
			{
				fs::g_tls_error = fs::error::noent;
				return false;
			}

			info = found->stat();
			return true;
		}

		bool statfs(const std::string& path, fs::device_stat& info) override
		{
			if (fs::stat_t ignored; !stat(path, ignored))
			{
				return false;
			}

			const u64 used = std::min<u64>(g_used.load(), c_limit);
			info.block_size = c_page;
			info.total_size = c_limit;
			info.total_free = c_limit - used;
			info.avail_free = c_limit - used;
			return true;
		}

		bool create_dir(const std::string& path) override
		{
			const std::string at = key(path);
			std::unique_lock lock(m_mutex);

			if (at.empty() || find(at))
			{
				fs::g_tls_error = fs::error::exist;
				return false;
			}

			if (!parent_ready(at))
			{
				return false;
			}

			m_nodes.emplace(at, std::make_shared<node>(true));
			return true;
		}

		bool remove_dir(const std::string& path) override
		{
			const std::string at = key(path);
			std::unique_lock lock(m_mutex);

			if (at.empty())
			{
				fs::g_tls_error = fs::error::acces;
				return false;
			}

			const auto found = find(at);

			if (!found || !found->is_dir)
			{
				fs::g_tls_error = found ? fs::error::notdir : fs::error::noent;
				return false;
			}

			if (has_children(at))
			{
				fs::g_tls_error = fs::error::notempty;
				return false;
			}

			m_nodes.erase(at);
			return true;
		}

		bool create_symlink(const std::string&) override
		{
			fs::g_tls_error = fs::error::acces;
			return false;
		}

		// Never replaces what is at `to` (fs::rename(..., false), what RPCS3 asks for on dev_hdd1): exist.
		bool rename(const std::string& from, const std::string& to) override
		{
			const std::string src = key(from);
			const std::string dst = key(to);
			std::unique_lock lock(m_mutex);
			const auto moving = find(src);

			if (src.empty() || !moving)
			{
				fs::g_tls_error = fs::error::noent;
				return false;
			}

			if (src == dst)
			{
				return true;
			}

			if (dst.empty() || dst.starts_with(src + '/'))
			{
				fs::g_tls_error = fs::error::inval;
				return false;
			}

			if (!parent_ready(dst))
			{
				return false;
			}

			if (find(dst))
			{
				fs::g_tls_error = fs::error::exist;
				return false;
			}

			// The node, and a folder's whole tree under it (its open files go on through their handles).
			std::vector<std::pair<std::string, std::shared_ptr<node>>> moved;
			moved.emplace_back(dst, moving);
			const std::string below = src + '/';
			auto it = m_nodes.lower_bound(below);
			const auto tree = it;

			for (; it != m_nodes.end() && it->first.starts_with(below); ++it)
			{
				moved.emplace_back(dst + it->first.substr(src.size()), it->second);
			}

			m_nodes.erase(tree, it);
			m_nodes.erase(src);

			for (auto& [name, item] : moved)
			{
				m_nodes.emplace(std::move(name), std::move(item));
			}

			return true;
		}

		bool remove(const std::string& path) override
		{
			const std::string at = key(path);
			std::unique_lock lock(m_mutex);
			const auto found = find(at);

			if (at.empty() || !found)
			{
				fs::g_tls_error = at.empty() ? fs::error::isdir : fs::error::noent;
				return false;
			}

			if (found->is_dir)
			{
				fs::g_tls_error = fs::error::isdir;
				return false;
			}

			// The memory goes with the last handle that is still open.
			m_nodes.erase(at);
			return true;
		}

		bool trunc(const std::string& path, u64 length) override
		{
			const std::string at = key(path);
			std::shared_lock lock(m_mutex);
			const auto found = find(at);

			if (!found || found->is_dir)
			{
				fs::g_tls_error = found ? fs::error::isdir : fs::error::noent;
				return false;
			}

			if (length > c_max_size)
			{
				fs::g_tls_error = fs::error::nospace;
				return false;
			}

			std::unique_lock file_lock(found->mutex);
			return found->resize(length);
		}

		bool utime(const std::string& path, s64 atime, s64 mtime) override
		{
			const std::string at = key(path);
			std::shared_lock lock(m_mutex);
			const auto found = find(at);

			if (!found)
			{
				fs::g_tls_error = fs::error::noent;
				return false;
			}

			std::unique_lock file_lock(found->mutex);
			found->atime = atime;
			found->mtime = mtime;
			return true;
		}

		std::unique_ptr<fs::file_base> open(const std::string& path, bs_t<fs::open_mode> mode) override
		{
			const std::string at = key(path);
			std::unique_lock lock(m_mutex);

			if (at.empty())
			{
				fs::g_tls_error = fs::error::isdir;
				return nullptr;
			}

			std::shared_ptr<node> file = find(at);

			if (!file)
			{
				if (!(mode & fs::create))
				{
					fs::g_tls_error = fs::error::noent;
					return nullptr;
				}

				if (!parent_ready(at))
				{
					return nullptr;
				}

				file = std::make_shared<node>(false);
				m_nodes.emplace(at, file);
				std::lock_guard files_lock(g_files_mutex);
				g_files.emplace(file.get(), file);
			}
			else
			{
				if (file->is_dir)
				{
					fs::g_tls_error = fs::error::isdir;
					return nullptr;
				}

				if ((mode & fs::create) && (mode & fs::excl))
				{
					fs::g_tls_error = fs::error::exist;
					return nullptr;
				}

				if ((mode & fs::trunc) && (mode & fs::write))
				{
					std::unique_lock file_lock(file->mutex);
					file->resize(0);
				}
			}

			return std::make_unique<memory_file>(std::move(file), !!(mode & fs::append));
		}

		std::unique_ptr<fs::dir_base> open_dir(const std::string& path) override
		{
			const std::string at = key(path);
			std::shared_lock lock(m_mutex);

			if (!at.empty())
			{
				const auto found = find(at);

				if (!found || !found->is_dir)
				{
					fs::g_tls_error = found ? fs::error::notdir : fs::error::noent;
					return nullptr;
				}
			}

			// What is directly in it ("." and ".." are not listed: sys_fs adds them, as for storage that does not list them).
			std::vector<fs::dir_entry> entries;
			const std::string below = at.empty() ? std::string{} : at + '/';

			for (auto it = m_nodes.lower_bound(below); it != m_nodes.end() && it->first.starts_with(below); ++it)
			{
				const std::string_view name = std::string_view(it->first).substr(below.size());

				if (name.empty() || name.find('/') != umax)
				{
					continue;
				}

				fs::dir_entry& entry = entries.emplace_back();
				static_cast<fs::stat_t&>(entry) = it->second->stat();
				entry.name = std::string{name};
			}

			return std::make_unique<memory_dir>(std::move(entries));
		}
	};

	// --- giving memory back under the floor (PS5SX3 TB9) ---------------------------------------------------------------------------
	//
	// See ps5_memory_cache.h. A round looks at every cache file's chunks in memory: the slab each page is in (from a copy of the slabs'
	// addresses: a slab taken or given back meanwhile only makes the choice a little stale) and when the chunk was last used. A slab is as
	// recent as its most recent chunk; the chunks with a page in the c_give_back_slabs slabs used longest ago go to the spill file, which
	// empties those slabs (and frees the pages the chunks had in others).

	std::vector<std::shared_ptr<node>> live_files()
	{
		std::vector<std::shared_ptr<node>> out;
		std::lock_guard lock(g_files_mutex);
		out.reserve(g_files.size());

		for (const auto& [at, file] : g_files)
		{
			if (std::shared_ptr<node> f = file.lock())
			{
				out.push_back(std::move(f));
			}
		}

		return out;
	}

	struct moved_chunk
	{
		bool moved = false;  // it is in the spill file now
		bool failed = false; // the spill file could not be had or written: the round stops
		u64 written = 0;     // bytes written to the spill file
		u64 given = 0;       // slabs it emptied, given back to the console
	};

	// Chunk `index` of `f`, which the round saw in memory last used at `used`, to the spill file if it is still there as the round saw it. Its
	// bytes are copied under the file's shared lock (up to its last page, a page never written as zeros) and written to a slot of the spill
	// file without a lock (once the console holds the title's writes back, a write takes a while: the game's reads and writes of the file go
	// on meanwhile); then, under the unique lock, the chunk switches to the slot only if nobody used it in between (the same last use, the
	// same pages): else the slot goes back and the chunk stays in memory.
	moved_chunk move_out(node& f, usz index, u64 used, std::vector<u8>& image)
	{
		moved_chunk out;
		std::vector<u8*> pages;
		u64 length = 0;
		{
			std::shared_lock lock(f.mutex);

			if (index >= f.chunks.size())
			{
				return out;
			}

			const chunk& c = f.chunks[index];

			if (c.spilled() || c.last_use() != used)
			{
				return out;
			}

			usz last = c.pages.size();

			while (last && !c.pages[last - 1])
			{
				last--;
			}

			if (!last)
			{
				return out;
			}

			pages = c.pages;
			length = last * c_page;
			image.resize(static_cast<usz>(length));

			for (usz p = 0; p < last; p++)
			{
				if (pages[p])
				{
					std::memcpy(image.data() + p * c_page, pages[p], c_page);
				}
				else
				{
					std::memset(image.data() + p * c_page, 0, c_page);
				}
			}
		}

		u64 offset = 0;
		u32 was = 0;

		if (!spill_take(offset, was))
		{
			out.failed = true;
			return out;
		}

		const u32 reach = std::max<u32>(was, static_cast<u32>(length)); // how far the slot is written after this

		if (!spill_pwrite(offset, image.data(), length))
		{
			spill_give(offset, reach);
			out.failed = true;
			return out;
		}

		out.written = length;
		std::unique_lock lock(f.mutex);
		chunk* const c = index < f.chunks.size() ? &f.chunks[index] : nullptr;

		if (!c || c->spilled() || c->last_use() != used || c->pages != pages)
		{
			lock.unlock();
			spill_give(offset, reach);
			return out;
		}

		c->slot = offset;
		c->valid = static_cast<u32>(length);
		c->dirty = reach;
		t_given = &out.given;

		for (u8* page : c->pages)
		{
			if (page)
			{
				page_give(page);
			}
		}

		t_given = nullptr;
		c->pages.clear();
		c->pages.shrink_to_fit();
		g_spill += c_chunk;
		raise_peak(g_peak_spill, g_spill.load());
		out.moved = true;
		return out;
	}

	struct round_result
	{
		u64 moved = 0;   // chunks moved to the spill file
		u64 written = 0; // bytes written to it
		u64 given = 0;   // slabs given back to the console
		bool failed = false;
	};

	// The chunks with a page in the `slabs` slabs used longest ago, to the spill file.
	round_result give_back_slabs(u64 slabs)
	{
		round_result out;
		std::vector<std::pair<const u8*, u32>> where; // the slabs by address
		usz numbers = 0;
		{
			std::lock_guard lock(g_slab_mutex);
			where.assign(g_slab_at.begin(), g_slab_at.end());
			numbers = g_slabs.size();
		}

		if (where.empty())
		{
			return out;
		}

		const std::vector<std::shared_ptr<node>> files = live_files();

		struct slab_use
		{
			bool seen = false;
			u64 newest = 0;                         // the most recent last use of a chunk with a page in it
			std::vector<std::array<u64, 3>> chunks; // those chunks: (file, chunk, its last use)
		};

		std::vector<slab_use> uses(numbers);

		for (usz fi = 0; fi < files.size(); fi++)
		{
			node& f = *files[fi];
			std::shared_lock lock(f.mutex);

			for (usz ci = 0; ci < f.chunks.size(); ci++)
			{
				const chunk& c = f.chunks[ci];

				if (c.spilled())
				{
					continue;
				}

				const u64 used = c.last_use();

				for (const u8* page : c.pages)
				{
					if (!page)
					{
						continue;
					}

					auto it = std::upper_bound(where.begin(), where.end(), page, [](const u8* p, const std::pair<const u8*, u32>& s) { return p < s.first; });

					if (it == where.begin())
					{
						continue;
					}

					--it;

					if (page >= it->first + c_slab || it->second >= numbers)
					{
						continue;
					}

					slab_use& u = uses[it->second];
					u.seen = true;
					u.newest = std::max(u.newest, used);

					// A chunk's pages in a slab are listed once (the chunk's entries are the last ones while its pages are looked at).
					if (u.chunks.empty() || u.chunks.back()[0] != fi || u.chunks.back()[1] != ci)
					{
						u.chunks.push_back({fi, ci, used});
					}
				}
			}
		}

		std::vector<std::pair<u64, usz>> order; // (the slab's newest use, its number): the oldest first
		order.reserve(where.size());

		for (usz n = 0; n < numbers; n++)
		{
			if (uses[n].seen)
			{
				order.emplace_back(uses[n].newest, n);
			}
		}

		std::sort(order.begin(), order.end());
		std::vector<u8> image;
		std::set<std::pair<u64, u64>> done;

		for (usz k = 0; k < order.size() && k < slabs && !out.failed; k++)
		{
			for (const auto& [fi, ci, used] : uses[order[k].second].chunks)
			{
				if (!done.emplace(fi, ci).second)
				{
					continue;
				}

				const moved_chunk m = move_out(*files[static_cast<usz>(fi)], static_cast<usz>(ci), used, image);
				out.moved += m.moved;
				out.written += m.written;
				out.given += m.given;

				if (m.failed)
				{
					out.failed = true;
					break;
				}
			}
		}

		return out;
	}

	// The rounds: one at a time. An episode begins when a round finds the console under the floor, and ends when one finds it with the floor
	// and c_give_back_headroom free (or nothing of the caches in memory); each begins and ends with a log line.
	std::mutex g_give_back_mutex;
	std::atomic<bool> g_giving{false};
	std::chrono::steady_clock::time_point g_giving_since{};
	round_result g_giving_done;          // what the episode did so far
	bool g_told_give_back_error = false; // the spill file failed it (told once until configure())

	void end_giving(u64 free_now, const char* why)
	{
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_giving_since).count();
		ps5::log::info("SYSCACHE", "giving memory back stopped after %.1f s (%s; %.0f MiB of the console's direct memory free): %.1f MiB given back, %llu chunk(s) "
			"moved to the spill file, %.1f MiB written to it; %s", seconds, why, mib(free_now), mib(g_giving_done.given),
			static_cast<unsigned long long>(g_giving_done.moved), mib(g_giving_done.written), ps5::syscache::held_text().c_str());
		g_giving.store(false);
	}

	// One round. True: still under the floor and chunks moved: the next round soon.
	bool give_back_round(u64& given)
	{
		given = 0;
		std::lock_guard round(g_give_back_mutex);
		const auto ask = g_free_memory.load();
		const u64 floor = g_floor.load();

		if (!ask || !floor)
		{
			g_giving.store(false);
			return false;
		}

		// Nothing to give: the console is not asked (the thread looks four times a second for as long as the title runs).
		if (!g_giving.load() && !g_memory.load())
		{
			return false;
		}

		// What the caches gave back since the console's answer counts here (they did it): without it the rounds would go on for up to a quarter
		// of a second past the need.
		const free_answer a = ask_free(ask);
		const u64 free_now = a.answer + a.given_since > a.taken_since ? a.answer + a.given_since - a.taken_since : 0;
		const u64 held = g_memory.load();

		if (!g_giving.load())
		{
			if (free_now >= floor || !held)
			{
				return false;
			}

			g_giving.store(true);
			g_giving_since = std::chrono::steady_clock::now();
			g_giving_done = {};
			g_pressure.store(true);
			ps5::log::warning("SYSCACHE", "the console's free direct memory is under the floor (%.0f MiB free, System Cache Memory Floor MB %.0f): the caches give "
				"memory back, the least recently used chunks going to the spill file, %llu MiB of slabs at a time; %s", mib(free_now), mib(floor),
				static_cast<unsigned long long>((c_give_back_slabs * c_slab) >> 20), ps5::syscache::held_text().c_str());
		}
		else if (free_now >= floor + c_give_back_headroom || !held)
		{
			end_giving(free_now, held ? "the floor and 64 MiB are free" : "nothing of the caches is left in memory");
			return false;
		}

		const round_result r = give_back_slabs(c_give_back_slabs);
		g_giving_done.moved += r.moved;
		g_giving_done.written += r.written;
		g_giving_done.given += r.given;
		g_given_bytes += r.given;
		g_given_chunks += r.moved;
		given = r.given;

		if (r.failed)
		{
			if (!std::exchange(g_told_give_back_error, true))
			{
				ps5::log::error("SYSCACHE", "the caches cannot give memory back: the spill file cannot be had or written; %s", ps5::syscache::held_text().c_str());
			}

			return false;
		}

		return r.moved > 0;
	}

	// The thread: a round every c_give_back_watch, and every c_give_back_pause while there is more to give.
	struct giver
	{
		std::mutex mutex;
		std::condition_variable wake;
		bool stop = false;
		std::thread thread;
	};

	std::mutex g_giver_mutex; // starting and stopping it
	giver* g_giver = nullptr;
	std::atomic<void (*)(const char*)> g_thread_started{nullptr};

	void giver_main(giver* g)
	{
		if (const auto started = g_thread_started.load())
		{
			started("SysCache Give Back");
		}

		std::unique_lock lock(g->mutex);

		while (!g->stop)
		{
			lock.unlock();
			u64 given = 0;
			const bool more = give_back_round(given);
			lock.lock();
			g->wake.wait_for(lock, more ? c_give_back_pause : c_give_back_watch, [g] { return g->stop; });
		}
	}

	void start_giver()
	{
		std::lock_guard lock(g_giver_mutex);

		if (!g_giver)
		{
			g_giver = new giver;
			g_giver->thread = std::thread(giver_main, g_giver);
		}
	}

	void stop_giver()
	{
		std::lock_guard lock(g_giver_mutex);

		if (!g_giver)
		{
			return;
		}

		{
			std::lock_guard g(g_giver->mutex);
			g_giver->stop = true;
		}

		g_giver->wake.notify_all();
		g_giver->thread.join();
		delete g_giver;
		g_giver = nullptr;
	}
}

namespace ps5::syscache
{
	void configure(const settings& s)
	{
		// TB9: a thread that gives memory back is stopped first when it is not wanted any more (it may wait for the spill file's lock below).
		if (!s.give_back || !s.free_memory)
		{
			stop_giver();
		}

		g_thread_started.store(s.thread_started);
		{
			// The settings change: an episode of giving back begins again from them.
			std::lock_guard round(g_give_back_mutex);
			g_giving.store(false);
			g_told_give_back_error = false;
		}
		g_pressure.store(false);

		g_cap.store(s.memory_bytes);
		g_floor.store(s.floor_bytes);
		g_grow_headroom.store(s.grow_headroom_bytes);
		g_told_grow.store(false);
		g_free_memory.store(s.free_memory);

		// Both, or the C++ heap's.
		g_take_slab.store(s.take_slab && s.give_slab ? s.take_slab : nullptr);
		g_give_slab.store(s.take_slab && s.give_slab ? s.give_slab : nullptr);

		bool closed = false;
		{
			std::lock_guard lock(g_spill_mutex);
			g_spill_dir = s.spill_dir;
			g_spill_refused = false;

			if (!g_spill_dir.empty() && !g_spill_dir.ends_with('/'))
			{
				g_spill_dir += '/';
			}

			// What an earlier run left (a title that was closed from the PS button, or killed, never removed its spill file).
			if (!g_spill_slots)
			{
				if (const int fd = g_spill_fd.exchange(-1); fd >= 0)
				{
					::close(fd);
				}

				empty_spill_dir();
				closed = true;
			}
		}

		// TB14.4: the helper's handle was of that file (a new one is opened with the next spill file).
		if (closed)
		{
			spill_remote_drop(std::chrono::steady_clock::duration::zero());
			g_told_spill_helper.store(false);
		}

		if (s.give_back && s.free_memory)
		{
			start_giver();
		}
	}

	u64 give_back()
	{
		u64 given = 0;
		give_back_round(given);
		return given;
	}

	bool enabled()
	{
		return g_cap.load() != 0;
	}

	const std::string& root()
	{
		static const std::string s_root = []
		{
			const std::string name{c_name};
			const auto device = stx::make_shared<memory_device>(name);

			if (!fs::set_virtual_device(std::string{c_key}, device) || !device->create_dir(name + "/caches"))
			{
				ps5::log::error("SYSCACHE", "the device of the caches in memory could not be made (fs error %u)", static_cast<unsigned>(fs::g_tls_error));
			}

			return name + "/caches/";
		}();

		return s_root;
	}

	counters read()
	{
		counters c;
		c.memory_bytes = g_memory.load();
		c.page_bytes = g_pages.load();
		c.spill_bytes = g_spill.load();
		c.used_bytes = g_used.load();
		c.slabs = c.memory_bytes / c_slab;
		c.peak_memory_bytes = std::max(g_peak_memory.load(), c.memory_bytes);
		c.peak_spill_bytes = std::max(g_peak_spill.load(), c.spill_bytes);
		c.slabs_taken = g_slabs_taken.load();
		c.slabs_given = g_slabs_given.load();
		c.chunks_moved = g_moved.load();
		c.spill_written_bytes = g_spill_written.load();
		c.given_back_bytes = g_given_bytes.load();
		c.given_back_chunks = g_given_chunks.load();
		c.under_floor = g_giving.load() || g_pressure.load();
		c.spill_helper_bytes = g_spill_by_helper.load();
		c.spill_helper_short = g_spill_helper_short.load();
		const u64 cap = g_cap.load();
		c.grown_bytes = std::max(g_peak_grown.load(), c.memory_bytes > cap ? c.memory_bytes - cap : 0);
		return c;
	}

	void summary(const char* what)
	{
		const counters c = read();
		g_peak_memory.store(c.memory_bytes);
		g_peak_spill.store(c.spill_bytes);
		g_slabs_taken.store(0);
		g_slabs_given.store(0);
		g_moved.store(0);
		g_spill_written.store(0);
		g_given_bytes.store(0);
		g_given_chunks.store(0);
		g_spill_by_helper.store(0);
		g_spill_helper_short.store(0);
		g_peak_grown.store(c.memory_bytes > g_cap.load() ? c.memory_bytes - g_cap.load() : 0);
		g_told_cap.store(false);
		g_told_grow.store(false);
		g_told_floor.store(false);
		g_told_regrow.store(false);
		g_told_slab_error.store(false);

		ps5::log::info("SYSCACHE", "%s: at the most %.1f MiB in memory and %.1f MiB in the spill file; slabs of 2 MiB: %llu taken from the console, %llu given "
			"back, %llu held now (%.1f MiB in use in them); %llu chunk(s) went from memory to the spill file, %.1f MiB written to it; under the floor, "
			"%.1f MiB given back (%llu chunk(s) moved)", what, mib(c.peak_memory_bytes), mib(c.peak_spill_bytes), static_cast<unsigned long long>(c.slabs_taken),
			static_cast<unsigned long long>(c.slabs_given), static_cast<unsigned long long>(c.slabs), mib(c.page_bytes),
			static_cast<unsigned long long>(c.chunks_moved), mib(c.spill_written_bytes), mib(c.given_back_bytes), static_cast<unsigned long long>(c.given_back_chunks));

		// TB14.4
		if (c.grown_bytes || c.spill_helper_bytes || c.spill_helper_short)
		{
			ps5::log::info("SYSCACHE", "%s: at the most %.1f MiB past System Cache In Memory MB (System Cache Grow Headroom MB); of the spill file's writes, "
				"%.1f MiB by the PS5SX3 Helper (%llu of its writes came back short: the title wrote the rest)", what, mib(c.grown_bytes), mib(c.spill_helper_bytes),
				static_cast<unsigned long long>(c.spill_helper_short));
		}
	}

	std::string held_text()
	{
		char text[128];
		std::snprintf(text, sizeof(text), "%.1f MiB in memory (%llu slab(s), %.1f MiB in use), %.1f MiB in the spill file", mib(g_memory.load()),
			static_cast<unsigned long long>(g_memory.load() / c_slab), mib(g_pages.load()), mib(g_spill.load()));
		return text;
	}
}
