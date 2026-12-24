// RPCS3-PS5: a ledger of the program's direct-memory allocations (see ps5_direct_ledger.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_direct_ledger.h"

#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <map>

extern "C" void _start();

namespace ps5::mem
{
	namespace
	{
		// A fixed table of plain data behind a statically initialised lock: it works from the first allocation of the program to the last
		// release and never allocates memory itself (it is called from inside the memory backend and from the GPU driver).
		constexpr unsigned c_slots = 8192;

		struct entry
		{
			bool used;
			std::int64_t start;
			std::uint64_t length;
			std::uint64_t caller;
		};

		pthread_mutex_t g_mutex = PTHREAD_MUTEX_INITIALIZER;
		entry g_entries[c_slots];
		std::uint64_t g_made_count = 0;
		std::uint64_t g_made_bytes = 0;
		std::uint64_t g_released_count = 0;
		std::uint64_t g_released_bytes = 0;
		std::uint64_t g_unknown_released_bytes = 0;
		std::uint64_t g_dropped = 0;
		std::atomic<std::uint64_t> g_live_bytes{0}; // TB11: the entries' lengths together, changed under the lock

		struct lock
		{
			lock() { pthread_mutex_lock(&g_mutex); }
			~lock() { pthread_mutex_unlock(&g_mutex); }
			lock(const lock&) = delete;
			lock& operator=(const lock&) = delete;
		};

		entry* free_slot_locked()
		{
			for (entry& e : g_entries)
			{
				if (!e.used)
				{
					return &e;
				}
			}

			return nullptr;
		}

		void add_entry(std::int64_t start, std::uint64_t length, std::uint64_t caller)
		{
			const lock guard;
			g_made_count++;
			g_made_bytes += length;

			if (entry* const e = free_slot_locked())
			{
				*e = {true, start, length, caller};
				g_live_bytes.fetch_add(length, std::memory_order_relaxed);
			}
			else
			{
				g_dropped++;
			}
		}

		// A release gives back a range: whole allocations, or (if the kernel allows it) a part of one, or parts of several.
		void remove_range(std::int64_t start, std::uint64_t length)
		{
			const lock guard;
			g_released_count++;

			const std::int64_t r_begin = start;
			const std::int64_t r_end = start + static_cast<std::int64_t>(length);
			std::uint64_t known = 0;

			for (entry& e : g_entries)
			{
				if (!e.used)
				{
					continue;
				}

				const std::int64_t e_begin = e.start;
				const std::int64_t e_end = e.start + static_cast<std::int64_t>(e.length);

				if (r_end <= e_begin || r_begin >= e_end)
				{
					continue;
				}

				const std::int64_t cut_begin = std::max(r_begin, e_begin);
				const std::int64_t cut_end = std::min(r_end, e_end);
				known += static_cast<std::uint64_t>(cut_end - cut_begin);

				if (cut_begin == e_begin && cut_end == e_end)
				{
					e.used = false;
				}
				else if (cut_begin == e_begin)
				{
					e.start = cut_end;
					e.length = static_cast<std::uint64_t>(e_end - cut_end);
				}
				else if (cut_end == e_end)
				{
					e.length = static_cast<std::uint64_t>(cut_begin - e_begin);
				}
				else
				{
					// The middle of an allocation: the front stays here, the back is a new entry.
					const std::uint64_t caller = e.caller;
					e.length = static_cast<std::uint64_t>(cut_begin - e_begin);

					if (entry* const back = free_slot_locked())
					{
						*back = {true, cut_end, static_cast<std::uint64_t>(e_end - cut_end), caller};
					}
					else
					{
						g_dropped++;
						g_live_bytes.fetch_sub(static_cast<std::uint64_t>(e_end - cut_end), std::memory_order_relaxed); // the back is no longer counted
					}
				}
			}

			g_released_bytes += known;
			g_live_bytes.fetch_sub(known, std::memory_order_relaxed);
			g_unknown_released_bytes += length - known;
		}
	}

	void ledger_note_allocation(std::int64_t start, std::uint64_t length, std::uint64_t caller)
	{
		add_entry(start, length, caller);
	}

	void ledger_note_release(std::int64_t start, std::uint64_t length)
	{
		remove_range(start, length);
	}

	ledger_summary ledger_summarize()
	{
		ledger_summary out;

		// A copy of the table, made under the lock; the grouping (which allocates) is done after it.
		std::vector<entry> snapshot(c_slots);
		{
			const lock guard;
			std::memcpy(snapshot.data(), g_entries, sizeof(g_entries));
			out.made_count = g_made_count;
			out.made_bytes = g_made_bytes;
			out.released_count = g_released_count;
			out.released_bytes = g_released_bytes;
			out.unknown_released_bytes = g_unknown_released_bytes;
			out.dropped = g_dropped;
		}

		std::map<std::uint64_t, ledger_group> groups;

		for (const entry& e : snapshot)
		{
			if (!e.used)
			{
				continue;
			}

			out.live_count++;
			out.live_bytes += e.length;
			ledger_group& g = groups[e.caller];
			g.caller = e.caller;
			g.count++;
			g.bytes += e.length;
		}

		for (const auto& [caller, g] : groups)
		{
			out.groups.push_back(g);
		}

		std::sort(out.groups.begin(), out.groups.end(), [](const ledger_group& a, const ledger_group& b) { return a.bytes > b.bytes; });
		return out;
	}

	std::uint64_t ledger_live_bytes()
	{
		return g_live_bytes.load(std::memory_order_relaxed);
	}

	std::uint64_t ledger_entry_address()
	{
		return reinterpret_cast<std::uint64_t>(&_start);
	}
}

// The linker's --wrap: every allocation of the program's own code arrives here, and the real function is __real_<name>.
extern "C"
{
	std::int32_t __real_sceKernelAllocateDirectMemory(std::int64_t search_start, std::int64_t search_end, std::size_t length, std::size_t alignment, int memory_type, std::int64_t* physical_start);
	std::int32_t __real_sceKernelReleaseDirectMemory(std::int64_t start, std::size_t length);

	// (ps5.yml "Large Heap" asked for 2 MiB alignment here until the clean-licence build; the title heap asks for it itself now.)
	std::int32_t __wrap_sceKernelAllocateDirectMemory(std::int64_t search_start, std::int64_t search_end, std::size_t length, std::size_t alignment, int memory_type, std::int64_t* physical_start)
	{
		const std::int32_t result = __real_sceKernelAllocateDirectMemory(search_start, search_end, length, alignment, memory_type, physical_start);

		if (result == 0 && physical_start)
		{
			ps5::mem::ledger_note_allocation(*physical_start, length, reinterpret_cast<std::uint64_t>(__builtin_return_address(0)));
		}

		return result;
	}

	std::int32_t __wrap_sceKernelReleaseDirectMemory(std::int64_t start, std::size_t length)
	{
		const std::int32_t result = __real_sceKernelReleaseDirectMemory(start, length);

		if (result == 0)
		{
			ps5::mem::ledger_note_release(start, length);
		}

		return result;
	}
}
