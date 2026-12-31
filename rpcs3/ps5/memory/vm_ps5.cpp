// RPCS3-PS5: the direct-memory backend of utils::memory_* and utils::shm (see vm_ps5.h and docs/PS5_JIT.md).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "util/vm.hpp"
#include "util/asm.hpp"
#include "ps5/memory/vm_ps5.h"
#include "ps5/memory/ps5_large_heap.h"
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/memory/ps5_direct_ledger.h"
#include "ps5/memory/ps5_heap_front.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h" // TB19.6: notify
#include "ps5/platform/ps5_sce.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#ifdef __FreeBSD__
#include <pthread_np.h>
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

#ifndef RPCS3_PLATFORM_PS5
#error "vm_ps5.cpp is the PS5 backend of util/vm.hpp; other platforms use util/vm_native.cpp"
#endif

namespace
{
	using namespace ps5;

	constexpr u64 c_page = sce::page_size;        // 16 KiB: mapping and protection granule
	constexpr u64 c_unit = sce::direct_alignment; // 64 KiB: direct-memory allocation granule
	constexpr u64 c_max_reservation = 16ull << 30; // the largest single reservation measured to work

	constexpr u64 align_up(u64 v, u64 a) { return (v + a - 1) & ~(a - 1); }
	constexpr u64 align_down(u64 v, u64 a) { return v & ~(a - 1); }

	int kernel_protection(utils::protection prot)
	{
		switch (prot)
		{
		case utils::protection::rw: return sce::prot_cpu_read | sce::prot_cpu_write;
		case utils::protection::ro: return sce::prot_cpu_read;
		case utils::protection::no: return 0;
		case utils::protection::wx: return sce::prot_cpu_read | sce::prot_cpu_write | sce::prot_cpu_exec;
		case utils::protection::rx: return sce::prot_cpu_read | sce::prot_cpu_exec;
		}

		return 0;
	}

	// Direct memory committed into a reserved range: one allocation, mapped at [va, va + size).
	struct chunk_t
	{
		s64 phys = -1;      // the direct memory of the chunk's first byte
		u64 phys_size = 0;  // what was allocated
		s64 alloc_phys = -1; // m50: where the allocation starts (phys, or with "Large Commits" the 2 MiB aligned start before it)
		u64 size = 0;
		std::vector<bool> mapped; // per 16 KiB page
		u64 mapped_pages = 0;
	};

	// A view of a shared-memory object.
	struct view_t
	{
		u64 size = 0;
		int shm = -1;
		bool arena = false; // mapped in an arena slot of its own (released with the view)
		bool owns_range = false; // try_map's: reserved for the view, freed with it
	};

	struct shm_t
	{
		s64 phys = -1;
		u64 size = 0;
		bool live = false;
		u64 phys_size = 0;  // m49: what was allocated (size, or with "Large Pages" size + 2 MiB of slack)
		s64 view_phys = -1; // m49: where the views start in it (with "Large Pages", chosen at the first view so that the view's address and
		                    // its physical address agree modulo 2 MiB: the kernel can then use 2 MiB pages; -1: not chosen yet)
	};

	struct reservation_t
	{
		u64 size = 0;
		bool arena = false;
	};

	struct arena_t
	{
		u64 base;
		u64 end;
		u64 next;
	};

	struct state_t
	{
		std::mutex mtx;
		std::map<u64, chunk_t> chunks;
		std::map<u64, view_t> views;
		std::map<u64, reservation_t> reservations;
		std::vector<shm_t> shms;
		std::vector<int> free_shms;
		std::map<u64, u64> arena_holes; // start -> size, released arena slots
		arena_t arenas[2]{
			{mem::arena_base, mem::arena_end, mem::arena_base},
			{mem::overflow_base, mem::overflow_end, mem::overflow_base},
		};

		u64 reserved_bytes = 0;
		u64 committed_bytes = 0;
		u64 shm_bytes = 0;
		u64 arena_used = 0;
		u64 failures = 0;
		u64 code_logged = 0; // reservations for JIT code that got a log line (there are hundreds in one game: only the first few do)
		u64 large_commits = 0;      // m50 "Large Commits": commits made in step with 2 MiB pages
		u64 large_commit_bytes = 0; // ... and their bytes
	};

	state_t& st()
	{
		static state_t s;
		return s;
	}

	// --- the memory operations of the last moments -------------------------------------------------------------------------
	//
	// A fixed ring that every protection, commit, decommit, reset, release and view change writes a record into (a few stores,
	// no lock), and that only a fault report reads (ps5::mem::log_fault_report): what happened to an address that then refused an
	// access. A record being written while the report reads it can show mixed fields; that is accepted for a diagnostic.
	enum class op_kind : u8
	{
		protect,
		commit,
		decommit,
		reset,
		release,
		map_view,
		unmap_view,
		repair,
	};

	struct op_record
	{
		std::atomic<u64> seq{0}; // this record's number + 1 once it is complete; 0 while it is being written
		u64 us = 0;
		u64 begin = 0;
		u64 end = 0;
		u32 tid = 0;
		op_kind kind = op_kind::protect;
		utils::protection prot = utils::protection::rw;
	};

	constexpr u32 c_ring_size = 1024;
	op_record g_ring[c_ring_size];
	std::atomic<u64> g_ring_next{0};

	// What resolve_fault() did (ps5::mem::stats has them).
	std::atomic<u64> g_fault_events{0};
	std::atomic<u64> g_fault_passed{0};     // the protection allowed the access by the time the handler looked
	std::atomic<u64> g_fault_neighbours{0}; // pages the RSX side let go of
	std::atomic<u64> g_fault_repaired{0};   // the protection was forced open
	std::atomic<u64> g_fault_unresolved{0};

	u64 now_us()
	{
		timespec t{};
		clock_gettime(CLOCK_MONOTONIC, &t);
		return static_cast<u64>(t.tv_sec) * 1'000'000 + static_cast<u64>(t.tv_nsec) / 1000;
	}

	u32 current_tid()
	{
#ifdef __FreeBSD__
		return static_cast<u32>(pthread_getthreadid_np());
#else
		return static_cast<u32>(::syscall(SYS_gettid));
#endif
	}

	void note_op(op_kind kind, u64 begin, u64 end, utils::protection prot = utils::protection::rw)
	{
		const u64 n = g_ring_next.fetch_add(1, std::memory_order_relaxed);
		op_record& r = g_ring[n % c_ring_size];
		r.seq.store(0, std::memory_order_release);
		r.us = now_us();
		r.begin = begin;
		r.end = end;
		r.tid = current_tid();
		r.kind = kind;
		r.prot = prot;
		r.seq.store(n + 1, std::memory_order_release);
	}

	const char* op_name(op_kind kind)
	{
		switch (kind)
		{
		case op_kind::protect: return "protect";
		case op_kind::commit: return "commit";
		case op_kind::decommit: return "decommit";
		case op_kind::reset: return "reset";
		case op_kind::release: return "release";
		case op_kind::map_view: return "map a view";
		case op_kind::unmap_view: return "unmap a view";
		case op_kind::repair: return "repair (fault handler)";
		}

		return "?";
	}

	const char* prot_name(utils::protection prot)
	{
		switch (prot)
		{
		case utils::protection::rw: return "read-write";
		case utils::protection::ro: return "read-only";
		case utils::protection::no: return "no access";
		case utils::protection::wx: return "read-write-execute";
		case utils::protection::rx: return "read-execute";
		}

		return "?";
	}

	// The last kernel call that failed and its code (test build 3): memory_commit's fatal error names it. 7 crash reports said "direct
	// memory exhausted?" while 10 GB of the 12 were free: the call that failed was sceKernelMprotect, error 0x8002000d (permission
	// denied), on two consoles on system software 11.590.001.
	std::atomic<s32> g_last_fail_code{0};
	std::atomic<const char*> g_last_fail_what{nullptr};

	// TB19.6: what the person is told when the console refuses executable memory (memory_commit; triage C-NO-EXEC-MEM's tell_testers)
	// Starting the game again comes first: in 1,614 of 1,940 reports of 1.0 the next start in the same process was fine. (AI-assisted)
	constexpr const char* c_exec_refused_text = "The console refused executable memory: start the game again. If it keeps happening, restart the PS5 and load the payloads (kstuff) again";

	void fail(const char* what, s64 addr, u64 size, s32 code)
	{
		g_last_fail_code.store(code);
		g_last_fail_what.store(what);
		st().failures++;
		ps5::log::error("MEM", "%s failed at 0x%llx, size 0x%llx: 0x%08x", what, static_cast<unsigned long long>(addr),
			static_cast<unsigned long long>(size), static_cast<u32>(code));
	}

	// --- kernel calls -------------------------------------------------------------------------------------------

	// Reserves [addr, addr + size) exactly, or nothing. Larger than one reservation can be: consecutive pieces.
	bool k_reserve_at(u64 addr, u64 size)
	{
		for (u64 done = 0; done < size;)
		{
			const u64 piece = std::min(size - done, c_max_reservation);
			void* at = reinterpret_cast<void*>(addr + done);
			const s32 r = sceKernelReserveVirtualRange(&at, piece, 0, c_unit);

			if (r != 0 || reinterpret_cast<u64>(at) != addr + done)
			{
				if (r == 0)
				{
					// Placed elsewhere: the hint's space is taken.
					sceKernelMunmap(at, piece);
				}

				if (done)
				{
					sceKernelMunmap(reinterpret_cast<void*>(addr), done);
				}

				return false;
			}

			done += piece;
		}

		return true;
	}

	// Lays a reservation over [addr, addr + size), replacing whatever is mapped there.
	bool k_unmap_keep_reserved(u64 addr, u64 size)
	{
		s32 r = sceKernelMunmap(reinterpret_cast<void*>(addr), size);

		if (r != 0)
		{
			fail("sceKernelMunmap", addr, size, r);
		}

		for (u64 done = 0; done < size;)
		{
			const u64 piece = std::min(size - done, c_max_reservation);
			void* at = reinterpret_cast<void*>(addr + done);
			r = sceKernelReserveVirtualRange(&at, piece, sce::map_fixed, c_page);

			if (r != 0 || reinterpret_cast<u64>(at) != addr + done)
			{
				fail("sceKernelReserveVirtualRange (fixed)", addr + done, piece, r);
				return false;
			}

			done += piece;
		}

		return true;
	}

	s64 k_allocate(u64 size, u64 alignment = c_unit)
	{
		s64 phys = -1;
		const s32 r = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, alignment, sce::direct_type_cpu, &phys);

		if (r != 0)
		{
			fail("sceKernelAllocateDirectMemory", -1, size, r);
			return -1;
		}

		return phys;
	}

	void k_release(s64 phys, u64 size)
	{
		const s32 r = sceKernelReleaseDirectMemory(phys, size);

		if (r != 0)
		{
			fail("sceKernelReleaseDirectMemory", phys, size, r);
		}
	}

	// Maps direct memory read-write at exactly addr.
	bool k_map_fixed(u64 addr, u64 size, s64 phys, u64 alignment = c_page)
	{
		void* at = reinterpret_cast<void*>(addr);
		const s32 r = sceKernelMapDirectMemory(&at, size, sce::prot_cpu_read | sce::prot_cpu_write, sce::map_fixed, phys, alignment);

		if (r != 0 || reinterpret_cast<u64>(at) != addr)
		{
			if (r == 0)
			{
				sceKernelMunmap(at, size);
			}

			fail("sceKernelMapDirectMemory (fixed)", addr, size, r);
			return false;
		}

		return true;
	}

	// errno 13, EACCES, from sceKernelMprotect: the console does not let the title change this memory's protection. Not a shortage of memory.
	constexpr bool is_refusal(s32 code)
	{
		return (static_cast<u32>(code) & 0xffffu) == 13u;
	}

	// A request for executable memory and a question of the memory report about the program's mappings (census()) take turns: each holds this
	// lock for its one kernel call. 186 of 693 refusals of 1.0 that were read one by one came during the report's 700 or so questions about the
	// GPU window, which take 0.3 % of the time at most: such a question at the same moment seems to make the console refuse. (AI-assisted)
	std::mutex g_exec_or_question;

	// What came of the requests for executable memory so far, for the log (written with g_exec_or_question and the backend's lock held). The
	// other cause that would fit the reports is that the thread loses its core inside the call: then nearly all refused requests end on another
	// core or take much longer than the allowed ones. (AI-assisted)
	struct exec_requests_t
	{
		u64 allowed = 0;
		u64 refused = 0;
		u64 allowed_us = 0; // the time the allowed ones took together, the longest, and how many ended on another core
		u64 allowed_us_max = 0;
		u64 allowed_moved = 0;
		u64 last_us = 0; // the last one, allowed or not: its time, and the thread's core before and after it
		s32 last_core[2]{-1, -1};
	};

	exec_requests_t g_exec_requests;
	std::atomic<u32> g_exec_refused_ranges{0}; // how many ranges of memory were refused at first (ask_until_allowed())

	s32 k_protect_exec(u64 addr, u64 size, int prot)
	{
		std::lock_guard turn(g_exec_or_question);
		exec_requests_t& x = g_exec_requests;
		x.last_core[0] = sceKernelGetCurrentCpu();
		const u64 start = now_us();
		const s32 r = sceKernelMprotect(reinterpret_cast<void*>(addr), size, prot);
		x.last_us = now_us() - start;
		x.last_core[1] = sceKernelGetCurrentCpu();

		if (r != 0)
		{
			x.refused++;
			return r;
		}

		x.allowed++;
		x.allowed_us += x.last_us;
		x.allowed_us_max = std::max(x.allowed_us_max, x.last_us);
		x.allowed_moved += x.last_core[0] != x.last_core[1];
		return r;
	}

	// `refused`: where the code goes when executable memory is refused. That is not logged or counted as a failure then: the caller asks again
	// (ask_until_allowed()).
	bool k_protect(u64 addr, u64 size, int prot, s32* refused = nullptr)
	{
		const u64 fp_start = ps5::frameprof::now(); // m57: the frame profiler counts and times protection changes
		const s32 r = prot & sce::prot_cpu_exec ? k_protect_exec(addr, size, prot) : sceKernelMprotect(reinterpret_cast<void*>(addr), size, prot);
		ps5::frameprof::add_timed(ps5::frameprof::event::page_protect, fp_start);

		if (r != 0)
		{
			if (refused && (prot & sce::prot_cpu_exec) && is_refusal(r))
			{
				*refused = r;
				return false;
			}

			fail("sceKernelMprotect", addr, size, r);
			return false;
		}

		return true;
	}

	// --- arenas -------------------------------------------------------------------------------------------------

	bool outside_forbidden(u64 addr, u64 size)
	{
		const auto clash = [&](u64 b, u64 e) { return addr < e && addr + size > b; };
		return !clash(mem::gpu_window_base, mem::gpu_window_end) && !clash(mem::heap_base, mem::heap_end) &&
			!clash(mem::radv_base, mem::radv_end);
	}

	void arena_give_back(state_t& s, u64 addr, u64 size);

	// Reserves size bytes in an arena; 0 when the arenas are full.
	u64 arena_reserve(state_t& s, u64 size)
	{
		const u64 align = size >= 0x200000 ? 0x200000 : c_unit;

		// A released slot first (first fit).
		for (auto it = s.arena_holes.begin(); it != s.arena_holes.end(); ++it)
		{
			const u64 start = align_up(it->first, align);

			if (start + size > it->first + it->second)
			{
				continue;
			}

			const u64 hole = it->first, hole_size = it->second;

			if (!k_reserve_at(start, size))
			{
				continue;
			}

			s.arena_holes.erase(it);

			if (start > hole)
			{
				s.arena_holes.emplace(hole, start - hole);
			}

			if (start + size < hole + hole_size)
			{
				s.arena_holes.emplace(start + size, hole + hole_size - start - size);
			}

			return start;
		}

		for (auto& arena : s.arenas)
		{
			// Something else may hold part of an arena (nothing should): step over it a slot at a time, a bounded
			// number of times, since each attempt is a system call. What was stepped over stays available to later
			// calls: the kernel may have refused for a reason that passes (a limit rather than taken space).
			u32 attempts = 0;

			for (u64 at = align_up(arena.next, align); at + size <= arena.end && attempts < 64; attempts++)
			{
				if (k_reserve_at(at, size))
				{
					if (at != align_up(arena.next, align))
					{
						arena_give_back(s, arena.next, at - arena.next);
					}

					arena.next = at + size;
					s.arena_used += size;
					return at;
				}

				at = align_up(at + std::max(size, c_unit), align);
			}
		}

		return 0;
	}

	void arena_give_back(state_t& s, u64 addr, u64 size)
	{
		auto [it, ok] = s.arena_holes.emplace(addr, size);

		// Merge with the next hole and the previous one.
		if (auto next = std::next(it); next != s.arena_holes.end() && it->first + it->second == next->first)
		{
			it->second += next->second;
			s.arena_holes.erase(next);
		}

		if (it != s.arena_holes.begin())
		{
			auto prev = std::prev(it);

			if (prev->first + prev->second == it->first)
			{
				prev->second += it->second;
				s.arena_holes.erase(it);
			}
		}
	}

	// --- chunks and views ---------------------------------------------------------------------------------------

	// The view containing addr, or end().
	std::map<u64, view_t>::iterator find_view(state_t& s, u64 addr)
	{
		auto it = s.views.upper_bound(addr);

		if (it == s.views.begin())
		{
			return s.views.end();
		}

		--it;
		return addr < it->first + it->second.size ? it : s.views.end();
	}

	std::map<u64, chunk_t>::iterator find_chunk(state_t& s, u64 addr)
	{
		auto it = s.chunks.upper_bound(addr);

		if (it == s.chunks.begin())
		{
			return s.chunks.end();
		}

		--it;
		return addr < it->first + it->second.size ? it : s.chunks.end();
	}

	// The first chunk or view starting after addr (below limit), or limit.
	u64 next_mapping(state_t& s, u64 addr, u64 limit)
	{
		u64 next = limit;

		if (auto it = s.chunks.upper_bound(addr); it != s.chunks.end())
		{
			next = std::min(next, it->first);
		}

		if (auto it = s.views.upper_bound(addr); it != s.views.end())
		{
			next = std::min(next, it->first);
		}

		return next;
	}

	// Maps every page of [a, e) that is not mapped (read-write, zeroed). Returns false on a kernel failure.
	bool map_missing(state_t& s, u64 a, u64 e, bool large_ok = false)
	{
		for (u64 at = a; at < e;)
		{
			if (auto view = find_view(s, at); view != s.views.end())
			{
				// A shared-memory view covers it: mapped already.
				at = std::min(e, view->first + view->second.size);
				continue;
			}

			if (auto it = find_chunk(s, at); it != s.chunks.end())
			{
				chunk_t& c = it->second;
				u64 chunk_end = std::min(e, it->first + c.size);

				// Only up to the next view: the chunk's pages under a view stay the view's.
				if (auto v = s.views.upper_bound(at); v != s.views.end())
				{
					chunk_end = std::min(chunk_end, v->first);
				}

				while (at < chunk_end)
				{
					const u64 index = (at - it->first) / c_page;

					if (c.mapped[index])
					{
						at += c_page;
						continue;
					}

					// A run of unmapped pages of this chunk: map them back from its direct memory.
					u64 run_end = at;

					while (run_end < chunk_end && !c.mapped[(run_end - it->first) / c_page])
					{
						run_end += c_page;
					}

					if (!k_map_fixed(at, run_end - at, c.phys + static_cast<s64>(at - it->first)))
					{
						return false;
					}

					std::memset(reinterpret_cast<void*>(at), 0, run_end - at);

					for (u64 p = at; p < run_end; p += c_page)
					{
						c.mapped[(p - it->first) / c_page] = true;
						c.mapped_pages++;
					}

					at = run_end;
				}

				continue;
			}

			// A gap: a new chunk up to the next mapping.
			const u64 gap_end = next_mapping(s, at, e);
			const u64 size = gap_end - at;

			// m50 "Large Commits": a commit that holds a whole 2 MiB aligned block (the JIT's 2 MiB steps of code, the PPU's table of
			// compiled functions) gets 2 MiB aligned direct memory in step with its address modulo 2 MiB, and its part from the first 2 MiB
			// boundary on is mapped as 2 MiB aligned: the kernel can then use 2 MiB pages for it.
			constexpr u64 c_2m = 0x200000;
			const bool large = large_ok && align_up(at, c_2m) + c_2m <= gap_end;
			const u64 off = large ? (at & (c_2m - 1)) : 0;
			const u64 phys_size = large ? align_up(off + size, c_2m) : align_up(size, c_unit);
			const s64 alloc_phys = k_allocate(phys_size, large ? c_2m : c_unit);

			if (alloc_phys < 0)
			{
				return false;
			}

			const s64 phys = alloc_phys + static_cast<s64>(off);
			const u64 head = large ? align_up(at, c_2m) - at : size; // 0 when the commit starts on a 2 MiB boundary
			bool mapped = !head || k_map_fixed(at, head, phys);

			if (mapped && head < size && !k_map_fixed(at + head, size - head, phys + static_cast<s64>(head), c_2m))
			{
				if (head)
				{
					k_unmap_keep_reserved(at, head);
				}

				mapped = false;
			}

			if (!mapped)
			{
				k_release(alloc_phys, phys_size);
				return false;
			}

			if (large)
			{
				static u32 s_said = 0;
				s.large_commits++;
				s.large_commit_bytes += size;

				if (size >= (4u << 20) && s_said < 12)
				{
					s_said++;
					ps5::log::info("MEM", "Large Commits: 0x%llx bytes at 0x%llx (direct memory 0x%llx); %llu such commits so far, %llu MiB",
						static_cast<unsigned long long>(size), static_cast<unsigned long long>(at), static_cast<unsigned long long>(phys),
						static_cast<unsigned long long>(s.large_commits), static_cast<unsigned long long>(s.large_commit_bytes >> 20));
				}
			}

			std::memset(reinterpret_cast<void*>(at), 0, size);

			chunk_t c;
			c.phys = phys;
			c.alloc_phys = alloc_phys;
			c.phys_size = phys_size;
			c.size = size;
			c.mapped.assign(size / c_page, true);
			c.mapped_pages = size / c_page;
			s.chunks.emplace(at, std::move(c));
			s.committed_bytes += phys_size;
			at = gap_end;
		}

		return true;
	}

	// Forgets the pages of [a, e), which the caller has unmapped or mapped over: chunk pages there are no longer
	// mapped (a chunk with none left is released), and the views there are dropped. A view reaching out of [a, e)
	// is unmapped outside it too: its object would otherwise be released while part of it is still mapped.
	void forget_range(state_t& s, u64 a, u64 e)
	{
		auto it = s.chunks.upper_bound(a);

		if (it != s.chunks.begin())
		{
			--it;
		}

		while (it != s.chunks.end() && it->first < e)
		{
			chunk_t& c = it->second;
			const u64 lo = std::max(a, it->first);
			const u64 hi = std::min(e, it->first + c.size);

			for (u64 p = lo; p < hi; p += c_page)
			{
				const u64 index = (p - it->first) / c_page;

				if (c.mapped[index])
				{
					c.mapped[index] = false;
					c.mapped_pages--;
				}
			}

			if (!c.mapped_pages)
			{
				k_release(c.alloc_phys >= 0 ? c.alloc_phys : c.phys, c.phys_size);
				s.committed_bytes -= c.phys_size;
				it = s.chunks.erase(it);
				continue;
			}

			++it;
		}

		auto v = s.views.upper_bound(a);

		if (v != s.views.begin() && std::prev(v)->first + std::prev(v)->second.size > a)
		{
			--v;
		}

		while (v != s.views.end() && v->first < e)
		{
			const u64 vb = v->first;
			const u64 ve = vb + v->second.size;

			if (vb < a || ve > e)
			{
				ps5::log::warning("MEM", "range 0x%llx-0x%llx cuts through a shared-memory view at 0x%llx-0x%llx: the whole view is unmapped",
					static_cast<unsigned long long>(a), static_cast<unsigned long long>(e), static_cast<unsigned long long>(vb),
					static_cast<unsigned long long>(ve));

				if (vb < a)
				{
					k_unmap_keep_reserved(vb, a - vb);
				}

				if (ve > e)
				{
					k_unmap_keep_reserved(e, ve - e);
				}
			}

			v = s.views.erase(v);
		}
	}

	// Maps what is missing in [a, e) and applies prot; false when the kernel refused (logged).
	//
	// Nothing here may fail while the backend's lock is held: under -fno-exceptions, fmt::throw_exception and a
	// failed ensure end the calling thread without unwinding, and a lock left held would stop every thread that
	// touches memory afterwards. The public functions release the lock first, then fail.
	//
	// `refused`: as k_protect()'s. The memory stays mapped, read-write, after a refusal: a second call only asks for the protection.
	bool commit_locked(state_t& s, u64 a, u64 e, utils::protection prot, s32* refused = nullptr)
	{
		// m50 "Large Commits": which commits may be made in step with 2 MiB pages (all, those of data, or those of code).
		const u32 mode = ps5::mem::large_commits();
		const bool exec = prot == utils::protection::wx || prot == utils::protection::rx;
		const bool large_ok = mode == 1 || (mode == 2 && !exec) || (mode == 3 && exec);

		if (!map_missing(s, a, e, large_ok))
		{
			return false;
		}

		return prot == utils::protection::rw || k_protect(a, e - a, kernel_protection(prot), refused);
	}

	// How long to wait before each new pair of tries once the console has refused, in microseconds: 3 seconds in all.
	constexpr u32 c_refused_waits[]{0, 100, 1'000, 2'000, 5'000, 10'000, 20'000, 40'000, 80'000, 160'000, 320'000, 640'000, 800'000, 1'000'000};

	// Makes a protection change of [a, e), and makes it again while the console refuses to make the memory executable. `change(s32* refused)`
	// runs with `lock` held; the waits are without it, so the other threads' memory calls go on meanwhile. False when the kernel refused to
	// the end (logged).
	//
	// The refusal passes. 1.0 ended the game on the first one (C-NO-EXEC-MEM: 3,212 of its 7,378 reports with a problem, all from firmware
	// 14.x), but where another compile worker needed the same memory next, it got it in 65 of 66 reports. In 49 reports the same page was
	// refused again, up to three times: 0.3 to 41 ms after the first time where the log has times (37), and then it was allowed. So the first
	// new try comes at once, and most of the others in the first 40 ms. All of that is SPU code, which the threads share. PPU code (72% of the
	// refusals) lies in memory that only the refused thread asks for, so no report shows what a new try does there.
	//
	// Why the console refuses is not certain. Likely: the jailbreak's kernel payload looks the mapping up without the kernel's lock, and misses
	// it when another thread's call turns the kernel's tree of mappings over at that moment. The kernel's own look-up in the refused try leaves
	// the mapping at the top of that tree, where the next try finds it at once: so every wait ends in two tries. (AI-assisted)
	template <typename Change>
	bool ask_until_allowed(std::unique_lock<std::mutex>& lock, u64 a, u64 e, Change&& change)
	{
		s32 refused = 0;

		if (change(&refused))
		{
			return true;
		}

		if (!refused)
		{
			return false; // another failure, logged
		}

		const exec_requests_t& x = g_exec_requests; // (its last one is the refused one: every request is made with `lock` held)
		const u64 allowed_before = x.allowed;
		const u32 times = ++g_exec_refused_ranges;
		const s32 code = refused;
		const u64 start = now_us();
		u32 tries = 1;
		char first[160];
		std::snprintf(first, sizeof(first), "time %u of this run, after %llu requests it allowed; the first try took %llu us, core %d before it and %d after", times,
			static_cast<unsigned long long>(allowed_before), static_cast<unsigned long long>(x.last_us), x.last_core[0], x.last_core[1]);

		for (const u32 wait : c_refused_waits)
		{
			if (wait)
			{
				lock.unlock();
				sceKernelUsleep(wait);
				lock.lock();
			}

			for (int i = 0; i < 2; i++)
			{
				refused = 0;
				tries++;

				if (change(&refused))
				{
					if (times <= 20 || times % 100 == 0)
					{
						ps5::log::warning("MEM", "the console did not allow 0x%llx bytes of memory to be executable at 0x%llx at first (0x%08x), and did on try %u, "
							"%.3f ms later (%s, core %d now; it allowed %llu other requests meanwhile)", static_cast<unsigned long long>(e - a),
							static_cast<unsigned long long>(a), static_cast<u32>(code), tries, static_cast<double>(now_us() - start) / 1000, first, x.last_core[1],
							static_cast<unsigned long long>(x.allowed - allowed_before - 1));
					}

					return true;
				}

				if (!refused)
				{
					return false;
				}
			}
		}

		// No report shows such a case yet: what the kernel has there, and whether other threads were allowed meanwhile, will tell what it is.
		void* map_start = nullptr;
		void* map_end = nullptr;
		int map_prot = 0;
		const s32 known = sceKernelQueryMemoryProtection(reinterpret_cast<void*>(a), &map_start, &map_end, &map_prot);

		// SPU threads share their code memory: another one may have got this range meanwhile. Firmware 14.x lists such memory as executable;
		// older firmware does not, so nothing changes there. (AI-assisted)
		if (known == 0 && (map_prot & sce::prot_cpu_exec) && reinterpret_cast<u64>(map_start) <= a && reinterpret_cast<u64>(map_end) >= e)
		{
			ps5::log::warning("MEM", "the console refused 0x%llx bytes of executable memory at 0x%llx %u times (%s), but another thread has got it: going on",
				static_cast<unsigned long long>(e - a), static_cast<unsigned long long>(a), tries, first);
			return true;
		}

		fail("sceKernelMprotect", a, e - a, refused);
		ps5::log::error("MEM", "the console refused all %u tries in %.1f s (%s, core %d now; it allowed %llu other requests meanwhile; the kernel has %p-%p there, "
			"protection 0x%x, 0x%08x)", tries, static_cast<double>(now_us() - start) / 1e6, first, x.last_core[1], static_cast<unsigned long long>(x.allowed - allowed_before),
			map_start, map_end, static_cast<unsigned>(map_prot), static_cast<u32>(known));
		return false;
	}

	shm_t& shm_object(state_t& s, int handle)
	{
		return s.shms.at(static_cast<usz>(handle));
	}
}

// The bounds of the title's code (buildfiles/ps5/rpcs3-ps5.ld); weak, so the host harness and the tests, which
// have no such symbols, link too.
extern "C" char __rpcs3_ps5_text_start[] __attribute__((weak));
extern "C" char __rpcs3_ps5_text_end[] __attribute__((weak));

namespace ps5::mem
{
	// m49: "Large Pages" (ps5.yml): guest memory in 2 MiB pages where the kernel can give them (ps5::mem::set_large_pages).
	static std::atomic<bool> g_large_pages{false};

	void set_large_pages(bool on)
	{
#ifndef RPCS3_PS5_HOST
		g_large_pages = on;
#else
		(void)on;
#endif
	}

	bool large_pages()
	{
		return g_large_pages.load(std::memory_order_relaxed);
	}

	// m50: "Large Commits" (ps5.yml): commits of 2 MiB or more in 2 MiB pages where the kernel can give them (0 off, 1 all, 2 data, 3 code).
	static std::atomic<u32> g_large_commits{0};

	void set_large_commits(u32 mode)
	{
#ifndef RPCS3_PS5_HOST
		g_large_commits = mode;
#else
		(void)mode;
#endif
	}

	u32 large_commits()
	{
		return g_large_commits.load(std::memory_order_relaxed);
	}

	bool is_title_code(const void* p)
	{
		const char* const start = __rpcs3_ps5_text_start;
		const char* const end = __rpcs3_ps5_text_end;
		const char* const at = static_cast<const char*>(p);
		return start && end && at >= start && at < end;
	}

	static bool try_get_stats(stats& out, bool wait);

	stats get_stats()
	{
		stats r{};
		try_get_stats(r, true);
		return r;
	}

	bool try_get_stats(stats& out)
	{
		return try_get_stats(out, false);
	}

	static bool try_get_stats(stats& out, bool wait)
	{
		state_t& s = st();
		std::unique_lock lock(s.mtx, std::defer_lock);

		if (wait)
		{
			lock.lock();
		}
		else if (!lock.try_lock())
		{
			return false;
		}

		stats& r = out;
		r = {};
		r.reservations = s.reservations.size();
		r.reserved_bytes = s.reserved_bytes;
		r.committed_bytes = s.committed_bytes;
		r.shm_objects = s.shms.size() - s.free_shms.size();
		r.shm_bytes = s.shm_bytes;
		r.views = s.views.size();
		r.arena_used = s.arena_used;
		r.failures = s.failures;
		r.faults = g_fault_events.load(std::memory_order_relaxed);
		r.faults_passed = g_fault_passed.load(std::memory_order_relaxed);
		r.faults_neighbours = g_fault_neighbours.load(std::memory_order_relaxed);
		r.faults_repaired = g_fault_repaired.load(std::memory_order_relaxed);
		r.faults_unresolved = g_fault_unresolved.load(std::memory_order_relaxed);
		return true;
	}

	namespace
	{
		// The direct memory the kernel has free in [begin, end), block by block: the call answers with the largest block of the range, and
		// what lies before and after that block is asked again.
		void collect_free_direct_blocks(s64 begin, s64 end, std::vector<std::pair<s64, u64>>& out)
		{
			if (end - begin < static_cast<s64>(c_unit) || out.size() >= 64)
			{
				return;
			}

			s64 start = 0;
			size_t size = 0;

			if (sceKernelAvailableDirectMemorySize(begin, end, c_unit, &start, &size) != 0 || size == 0 || start < begin || start >= end)
			{
				return;
			}

			size = std::min<u64>(size, static_cast<u64>(end - start));
			out.emplace_back(start, size);
			collect_free_direct_blocks(begin, start, out);
			collect_free_direct_blocks(start + static_cast<s64>(size), end, out);
		}

		// printf into a std::string (this file does not use RPCS3's fmt, so that the backend's host test builds without StrFmt.cpp).
		std::string text(const char* format, ...) __attribute__((format(printf, 1, 2)));

		std::string text(const char* format, ...)
		{
			char buffer[512];
			va_list args;
			va_start(args, format);
			std::vsnprintf(buffer, sizeof(buffer), format, args);
			va_end(args);
			return buffer;
		}

		std::string mib_text(u64 bytes)
		{
			return bytes >= (1u << 20) ? text("%.1f MiB", static_cast<double>(bytes) / (1u << 20)) : text("%llu KiB", static_cast<unsigned long long>(bytes >> 10));
		}

		// What the kernel says is mapped in a range, by kind: direct memory with CPU read and write access, direct memory otherwise, address
		// space that is only reserved (protection 0), and the rest (flexible memory, stacks, ...), each in bytes and in mappings.
		struct kernel_census
		{
			u64 rw_direct_bytes = 0, rw_direct_count = 0;
			u64 other_direct_bytes = 0, other_direct_count = 0;
			u64 reserved_bytes = 0, reserved_count = 0;
			u64 other_bytes = 0, other_count = 0;
			u64 largest_direct = 0; // the biggest single direct mapping
		};

		kernel_census census(u64 from, u64 to)
		{
			kernel_census c;
			u64 at = from;

			// One query per mapping; a range holds at most a few hundred (the title heap's segments and the gaps between them).
			for (unsigned i = 0; at < to && i < 4096; i++)
			{
				sce_kernel_virtual_query_info q{};
				std::unique_lock turn(g_exec_or_question); // never while another thread asks for executable memory
				const s32 r = sceKernelVirtualQuery(reinterpret_cast<const void*>(at), 1, &q, sizeof(q));
				turn.unlock();

				if (r != 0)
				{
					break;
				}

				const u64 start = reinterpret_cast<u64>(q.start);
				const u64 end = reinterpret_cast<u64>(q.end);

				if (start >= to || end <= at)
				{
					break;
				}

				const u64 bytes = std::min(end, to) - std::max(start, from);

				if (q.bits & 2)
				{
					const bool rw = (q.protection & 3) == 3;
					(rw ? c.rw_direct_bytes : c.other_direct_bytes) += bytes;
					(rw ? c.rw_direct_count : c.other_direct_count)++;
					c.largest_direct = std::max(c.largest_direct, bytes);
				}
				else if (q.protection == 0)
				{
					c.reserved_bytes += bytes;
					c.reserved_count++;
				}
				else
				{
					c.other_bytes += bytes;
					c.other_count++;
				}

				at = end;
			}

			return c;
		}

		std::string census_text(const kernel_census& c)
		{
			return text("read-write direct %s in %llu, other direct %s in %llu, reserved %s in %llu, other %s in %llu (biggest direct mapping %s)",
				mib_text(c.rw_direct_bytes).c_str(), static_cast<unsigned long long>(c.rw_direct_count), mib_text(c.other_direct_bytes).c_str(),
				static_cast<unsigned long long>(c.other_direct_count), mib_text(c.reserved_bytes).c_str(), static_cast<unsigned long long>(c.reserved_count),
				mib_text(c.other_bytes).c_str(), static_cast<unsigned long long>(c.other_count), mib_text(c.largest_direct).c_str());
		}

		// Where the direct memory that is free is, and what the program's own allocations are.
		void log_direct_detail(const char* when)
		{
			std::vector<std::pair<s64, u64>> blocks;
			collect_free_direct_blocks(0, sceKernelGetDirectMemorySize(), blocks);
			std::sort(blocks.begin(), blocks.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

			u64 free_total = 0;
			std::string list;

			for (usz i = 0; i < blocks.size(); i++)
			{
				free_total += blocks[i].second;

				if (i < 6)
				{
					list += text("%s%s at 0x%llx", i ? ", " : "", mib_text(blocks[i].second).c_str(), static_cast<unsigned long long>(blocks[i].first));
				}
			}

			ps5::log::info("MEM", "%s: direct memory free: %s in %zu block(s)%s%s%s", when, mib_text(free_total).c_str(), blocks.size(), blocks.size() >= 64 ? " or more" : "",
				list.empty() ? "" : ": ", list.c_str());

			const ps5::mem::ledger_summary ledger = ps5::mem::ledger_summarize();

			ps5::log::info("MEM", "%s: direct memory the program allocated: %llu allocation(s) alive (%s); since the start %llu made (%s), %llu release call(s) (%s)%s%s",
				when, static_cast<unsigned long long>(ledger.live_count), mib_text(ledger.live_bytes).c_str(), static_cast<unsigned long long>(ledger.made_count),
				mib_text(ledger.made_bytes).c_str(), static_cast<unsigned long long>(ledger.released_count), mib_text(ledger.released_bytes).c_str(),
				ledger.unknown_released_bytes ? text("; %s released that the ledger did not hold", mib_text(ledger.unknown_released_bytes).c_str()).c_str() : "",
				ledger.dropped ? text("; %llu did not fit in the ledger", static_cast<unsigned long long>(ledger.dropped)).c_str() : "");

			// By the place that allocated, the biggest first; the address is where the allocating call returns to, and _start's address is what
			// turns it into the unstripped ELF's own (tools/ps5/symbolize-crash.py does that for a crash report).
			std::string by_caller;

			for (usz i = 0; i < ledger.groups.size() && i < 12; i++)
			{
				const ps5::mem::ledger_group& g = ledger.groups[i];
				by_caller += text("%s0x%llx: %llu x, %s", i ? "; " : "", static_cast<unsigned long long>(g.caller), static_cast<unsigned long long>(g.count), mib_text(g.bytes).c_str());
			}

			if (!by_caller.empty())
			{
				ps5::log::info("MEM", "%s: alive by the caller of the allocation (_start = 0x%llx): %s%s", when, static_cast<unsigned long long>(ps5::mem::ledger_entry_address()),
					by_caller.c_str(), ledger.groups.size() > 12 ? text("; and %zu more place(s)", ledger.groups.size() - 12).c_str() : "");
			}
		}
	}

	u64 free_direct_bytes()
	{
		static std::atomic<u64> s_bytes{0};
		static std::atomic<u64> s_asked_ms{0}; // uptime_ms() + 1 when the kernel was last asked; 0: never

		const u64 now_ms = ps5::log::uptime_ms() + 1;

		if (const u64 asked = s_asked_ms.load(std::memory_order_acquire); asked && now_ms - asked < 250)
		{
			return s_bytes.load(std::memory_order_relaxed);
		}

		// The free blocks one by one (the largest block alone says nothing of the rest); two threads asking at once both ask, which is harmless.
		std::vector<std::pair<s64, u64>> blocks;
		collect_free_direct_blocks(0, sceKernelGetDirectMemorySize(), blocks);
		u64 bytes = 0;

		for (const auto& block : blocks)
		{
			bytes += block.second;
		}

		s_bytes.store(bytes, std::memory_order_relaxed);
		s_asked_ms.store(now_ms, std::memory_order_release);
		return bytes;
	}

	u64 largest_free_direct_block()
	{
		s64 start = 0;
		size_t bytes = 0;
		return sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), c_unit, &start, &bytes) == 0 ? bytes : 0;
	}

	void* take_cache_slab(u64 bytes)
	{
		void* const slab = utils::memory_reserve(bytes);

		if (!slab)
		{
			return nullptr;
		}

		// memory_commit()'s work, but a refusal is an answer here (memory_commit() ends the title).
		const u64 a = reinterpret_cast<u64>(slab);
		const u64 e = a + align_up(bytes, c_page);
		state_t& s = st();
		note_op(op_kind::commit, a, e);
		std::unique_lock lock(s.mtx);

		if (commit_locked(s, a, e, utils::protection::rw))
		{
			return slab;
		}

		lock.unlock();
		utils::memory_release(slab, bytes);
		return nullptr;
	}

	void give_cache_slab(void* slab, u64 bytes)
	{
		// The mapping, its direct memory (forget_range releases a chunk with no page left mapped) and the address range.
		utils::memory_release(slab, bytes);
	}

	void log_report(const char* when, bool detail)
	{
		const stats r = get_stats();

		size_t flexible_free = 0, flexible_total = 0;
		sceKernelAvailableFlexibleMemorySize(&flexible_free);
		sceKernelConfiguredFlexibleMemorySize(&flexible_total);

		const s64 direct_total = sceKernelGetDirectMemorySize();
		s64 largest_start = 0;
		size_t largest = 0;
		sceKernelAvailableDirectMemorySize(0, direct_total, c_unit, &largest_start, &largest);

		ps5::log::info("MEM", "%s: direct %llu MiB total, largest free block %llu MiB; flexible %llu of %llu MiB free; "
			"RPCS3 holds %llu reservations (%llu MiB), %llu MiB committed, %llu shm objects (%llu MiB), %llu views; "
			"%llu kernel failures",
			when, static_cast<unsigned long long>(direct_total >> 20), static_cast<unsigned long long>(largest >> 20),
			static_cast<unsigned long long>(flexible_free >> 20), static_cast<unsigned long long>(flexible_total >> 20),
			static_cast<unsigned long long>(r.reservations), static_cast<unsigned long long>(r.reserved_bytes >> 20),
			static_cast<unsigned long long>(r.committed_bytes >> 20), static_cast<unsigned long long>(r.shm_objects),
			static_cast<unsigned long long>(r.shm_bytes >> 20), static_cast<unsigned long long>(r.views),
			static_cast<unsigned long long>(r.failures));

		// The title heap (the payload SDK's malloc, in direct memory): where its range is, what it holds, and how many allocations it could
		// not serve, which went to libc's own heap in the GPU window's neighbourhood instead.
		ps5_heap_stats_t heap{};
		ps5_heap_stats(&heap);
		ps5::log::info("MEM", "%s: title heap: %s%s mapped in %llu segment(s) (peak %s), %llu arena(s); %llu allocation(s) were served by libc's heap instead",
			when, heap.range_bytes ? text("range 0x%llx (%llu GiB); ", static_cast<unsigned long long>(heap.range_base), static_cast<unsigned long long>(heap.range_bytes >> 30)).c_str() : "no range; ",
			mib_text(heap.mapped_bytes).c_str(), static_cast<unsigned long long>(heap.segments), mib_text(heap.peak_bytes).c_str(), static_cast<unsigned long long>(heap.arenas),
			static_cast<unsigned long long>(heap.libc_fallbacks));

		// Round 2: ps5.yml "Large Heap" (ps5_large_heap.h): the heap's segments in 2 MiB pages and the ones that could not be.
		if (const std::string large = ps5::mem::large_heap_text(); !large.empty())
		{
			ps5::log::info("MEM", "%s: %s", when, large.c_str());
		}

		// TB16.2: the heap's front (ps5_heap_front.cpp): the threads' caches of small blocks, and the arenas it gives the threads that allocate
		// the most. A first boot's compiles should be served mostly from the caches, on arenas of their own.
		ps5_heap_front_stats_t front{};
		ps5_heap_front_stats(&front);
		if (front.caches || front.hits || front.misses)
		{
			const unsigned long long small = front.hits + front.misses;
			ps5::log::info("MEM", "%s: title heap front: %u thread cache(s) hold %s; %llu of %llu small allocation(s) served from them (%.1f%%); %llu block(s) given back (%llu one at a time); "
				"%u arena(s) of its own made, %u held; %llu double free(s) ignored",
				when, front.caches, mib_text(front.cached_bytes).c_str(), front.hits, small, small ? 100.0 * static_cast<double>(front.hits) / static_cast<double>(small) : 0.0,
				front.flushed, front.flushed_single, front.arenas_made, front.arenas_bound, front.double_frees);
		}

		// What the kernel itself says about the title heap's range and the GPU window: the heap's own counter and the kernel's mappings must
		// agree, and the window holds the driver's buffers; a difference between two reports says when something else took hold of the heap.
		if (heap.range_bytes)
		{
			ps5::log::info("MEM", "%s: kernel mappings in the heap range: %s; the heap counts %s in %llu segment(s)", when, census_text(census(heap.range_base, heap.range_base + heap.range_bytes)).c_str(),
				mib_text(heap.mapped_bytes).c_str(), static_cast<unsigned long long>(heap.segments));
		}

		ps5::log::info("MEM", "%s: kernel mappings in the GPU window: %s", when, census_text(census(gpu_window_base, gpu_window_end)).c_str());

		if (r.faults)
		{
			ps5::log::info("MEM", "%s: %llu access faults in guest memory reached the backend: %llu passed once the kernel allowed them, %llu let go of neighbouring pages by the RSX side, %llu repaired, %llu unresolved",
				when, static_cast<unsigned long long>(r.faults), static_cast<unsigned long long>(r.faults_passed), static_cast<unsigned long long>(r.faults_neighbours),
				static_cast<unsigned long long>(r.faults_repaired), static_cast<unsigned long long>(r.faults_unresolved));
		}

		if (detail)
		{
			std::unique_lock turn(g_exec_or_question);
			const exec_requests_t x = g_exec_requests;
			turn.unlock();
			ps5::log::info("MEM", "%s: executable memory: %llu request(s) allowed, in %.1f us on average and %llu us at most, %llu of them ended on another core; %llu refused, for %u range(s) of memory",
				when, static_cast<unsigned long long>(x.allowed), static_cast<double>(x.allowed_us) / static_cast<double>(std::max<u64>(1, x.allowed)),
				static_cast<unsigned long long>(x.allowed_us_max), static_cast<unsigned long long>(x.allowed_moved), static_cast<unsigned long long>(x.refused),
				g_exec_refused_ranges.load());

			log_direct_detail(when);
		}
	}

	dirt_result survey_fresh_memory(u64 total_bytes)
	{
		constexpr u64 block = 128ull << 20;
		constexpr u64 margin = 1024ull << 20;

		const auto started = std::chrono::steady_clock::now();
		std::vector<void*> held;
		dirt_result dirt{};

		ps5_heap_stats_t heap{};
		ps5_heap_stats(&heap);

		// All the blocks are held until the end, so that each is other memory than the one before it.
		while ((held.size() + 1) * block <= total_bytes)
		{
			s64 largest_start = 0;
			size_t largest = 0;

			if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), c_unit, &largest_start, &largest) != 0 || largest < block + margin)
			{
				break;
			}

			void* const memory = std::malloc(block);

			if (!memory)
			{
				break;
			}

			held.push_back(memory);

			// Not the allocator's own words at either end.
			const u64* words = reinterpret_cast<const u64*>(static_cast<const char*>(memory) + 64);
			const u64 count = (block - 128) / 8;

			for (u64 i = 0; i < count; i++)
			{
				const u64 w = words[i];

				if (w == 0)
				{
					dirt.zero++;
				}
				else if (w - gpu_window_base < gpu_window_end - gpu_window_base)
				{
					if (!dirt.window++)
					{
						dirt.first_window_value = w;
						dirt.first_window_offset = 64 + i * 8;
					}
				}
				else if (heap.range_bytes && w - heap.range_base < heap.range_bytes)
				{
					dirt.in_heap++;
				}
				else
				{
					dirt.other++;
				}
			}

			dirt.words += count;
		}

		for (void* const memory : held)
		{
			std::free(memory);
		}

		dirt.blocks = held.size();
		dirt.bytes = held.size() * block;
		dirt.milliseconds = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
		return dirt;
	}

	void log_dirt(const char* when, const dirt_result& dirt)
	{
		if (!dirt.words)
		{
			ps5::log::info("MEM", "%s: fresh memory: none could be looked at", when);
			return;
		}

		ps5::log::info("MEM", "%s: fresh memory: %llu MiB in %llu block(s), %llu ms: of %llu words %.3f%% are zero, %llu (%.3f%%) point into the GPU window, %llu into the heap's range, %llu are other%s",
			when, static_cast<unsigned long long>(dirt.bytes >> 20), static_cast<unsigned long long>(dirt.blocks), static_cast<unsigned long long>(dirt.milliseconds),
			static_cast<unsigned long long>(dirt.words), 100.0 * static_cast<double>(dirt.zero) / static_cast<double>(dirt.words), static_cast<unsigned long long>(dirt.window),
			100.0 * static_cast<double>(dirt.window) / static_cast<double>(dirt.words), static_cast<unsigned long long>(dirt.in_heap), static_cast<unsigned long long>(dirt.other),
			dirt.window ? text("; the first window pointer is 0x%llx, %llu bytes into its block", static_cast<unsigned long long>(dirt.first_window_value),
				static_cast<unsigned long long>(dirt.first_window_offset)).c_str() : "");
	}

	scrub_result scrub_free_direct(u64 max_bytes)
	{
		constexpr u64 chunk = 256ull << 20;
		constexpr u64 margin = 1024ull << 20; // left free while the pieces are held, for what the title needs meanwhile

		const auto started = std::chrono::steady_clock::now();
		std::vector<void*> held;

		while ((held.size() + 1) * chunk <= max_bytes)
		{
			s64 largest_start = 0;
			size_t largest = 0;

			if (sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), c_unit, &largest_start, &largest) != 0 || largest < chunk + margin)
			{
				break;
			}

			void* const pointer = utils::memory_reserve(chunk, false);

			if (!pointer)
			{
				break;
			}

			utils::memory_commit(pointer, chunk);
			held.push_back(pointer);
		}

		for (void* const pointer : held)
		{
			utils::memory_release(pointer, chunk);
		}

		scrub_result result{};
		result.bytes = held.size() * chunk;
		result.chunks = held.size();
		result.milliseconds = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
		return result;
	}

	namespace
	{
		// What the kernel says about an address: the protection of the mapping that holds it (sce::prot_cpu_* bits) and that
		// mapping's extent. False when nothing is mapped there.
		bool query_protection(u64 address, u64* start, u64* end, int* prot)
		{
			void* map_start = nullptr;
			void* map_end = nullptr;
			int bits = 0;

			if (sceKernelQueryMemoryProtection(reinterpret_cast<void*>(address), &map_start, &map_end, &bits) != 0)
			{
				return false;
			}

			if (start)
			{
				*start = reinterpret_cast<u64>(map_start);
			}

			if (end)
			{
				*end = reinterpret_cast<u64>(map_end);
			}

			if (prot)
			{
				*prot = bits;
			}

			return true;
		}

		// Whether the backend has the 16 KiB page at `granule` mapped (a view of a shared memory object, or a page of a chunk).
		bool mapped_by_backend(state_t& s, u64 granule)
		{
			if (find_view(s, granule) != s.views.end())
			{
				return true;
			}

			if (const auto it = find_chunk(s, granule); it != s.chunks.end())
			{
				return it->second.mapped[(granule - it->first) / c_page];
			}

			return false;
		}

		// A thread that faults at the same page again and again is not helped by another retry. There is no thread_local here (this
		// runs inside a signal handler): a small table by thread id, where a collision only makes the count less exact.
		struct repeat_slot
		{
			std::atomic<u32> tid{0};
			std::atomic<u32> count{0};
			std::atomic<u64> page{0};
			std::atomic<u64> us{0};
		};

		repeat_slot g_repeats[64];

		// m32: a fault counts as a repeat when it comes shortly after the end of the last one's handling (the retry) on the same thread and
		// page. A retry the console keeps refusing faults again within microseconds; GTA IV's RSX thread, though, faults legitimately once a
		// frame (17 ms apart) on the 16 KiB its FIFO shares with a page the texture cache protects and unprotects every frame, and with the
		// old rule (seven within 500 ms of each other's start) a run of those ended the thread: p3 on 2026-10-01, four crashes 76 to 95 s
		// into the game ("read at 0x1050300430 again (7 times in a row on thread ...): giving up").
		//
		// 1.0 still ended threads that were fine, with seven repeats of up to 5 ms: Ratchet & Clank: A Crack in Time keeps its SPURS lock lines
		// next to the occlusion results, which the RSX thread protects every frame. Every retry had passed, but logging the first 40 faults
		// takes several threads most of a frame, so the next frame's fault came 0.5 to 5 ms after the retry, seven times in a row (17 crashes
		// of 11 consoles). Hence the shorter window, and a number that only an access the console really refuses reaches: well within a second.
		constexpr u64 c_repeat_window_us = 1'000;
		constexpr u32 c_max_repeats = 2'000;

		// " (the same page on this thread 16700 us after the last fault's retry, 1 in a row)", for the log (no allocation: a signal handler).
		const char* fmt_gap(char (&buf)[128], u64 gap, u32 repeats)
		{
			std::snprintf(buf, sizeof(buf), " (the same page on this thread %llu us after the last fault's retry, %u in a row)", static_cast<unsigned long long>(gap), repeats);
			return buf;
		}
	}

	bool is_unreadable_code(const void* p)
	{
		if (is_title_code(p))
		{
			return true;
		}

#ifdef RPCS3_PS5_HOST
		return false;
#else
		int prot = 0;
		return query_protection(reinterpret_cast<u64>(p), nullptr, nullptr, &prot) && (prot & sce::prot_cpu_exec) && !(prot & sce::prot_cpu_read);
#endif
	}

	fault_outcome resolve_fault(u64 host, bool is_write, fault_neighbour_fn neighbour, void* context)
	{
		const int need = is_write ? sce::prot_cpu_write : sce::prot_cpu_read;
		const u64 now = now_us();
		const u32 tid = current_tid();
		const u64 page = host & ~u64{0xfff};
		repeat_slot& slot = g_repeats[tid % (sizeof(g_repeats) / sizeof(g_repeats[0]))];
		u32 repeats = 1;
		const bool same = slot.tid.load(std::memory_order_relaxed) == tid && slot.page.load(std::memory_order_relaxed) == page;
		const u64 last = slot.us.load(std::memory_order_relaxed);
		const u64 gap = same && now >= last ? now - last : ~u64{0}; // since the last fault's handling ended on this thread at this page

		if (gap < c_repeat_window_us)
		{
			repeats = slot.count.load(std::memory_order_relaxed) + 1;
		}

		slot.tid.store(tid, std::memory_order_relaxed);
		slot.page.store(page, std::memory_order_relaxed);
		slot.us.store(now, std::memory_order_relaxed);
		slot.count.store(repeats, std::memory_order_relaxed);

		// The time the handling ends (the retry, or giving up) is what the next fault of this thread at this page is measured from.
		const auto finish = [&slot](fault_outcome outcome)
		{
			slot.us.store(now_us(), std::memory_order_relaxed);
			return outcome;
		};

		const u64 event = g_fault_events.fetch_add(1, std::memory_order_relaxed) + 1;
		const bool verbose = event <= 40 || event % 500 == 0;

		if (repeats > c_max_repeats)
		{
			g_fault_unresolved.fetch_add(1, std::memory_order_relaxed);
			ps5::log::error("MEM", "fault %llu: %s at 0x%llx again (%u times in a row on thread %u, each within 1 ms of the last retry; this one %llu us after it): giving up",
				static_cast<unsigned long long>(event), is_write ? "write" : "read", static_cast<unsigned long long>(host), repeats, tid, static_cast<unsigned long long>(gap));
			return finish(fault_outcome::unresolved);
		}

		// A range is unmapped for a moment between the two calls that replace a mapping, and a protection change can be under way on
		// another thread: give it a short while (2 ms) to end before judging.
		u64 map_start = 0, map_end = 0;
		int prot = 0;
		bool known = false;

		for (int i = 0; i < 40 && !known; i++)
		{
			known = query_protection(host, &map_start, &map_end, &prot);

			if (!known)
			{
				sceKernelUsleep(50);
			}
		}

		if (!known)
		{
			g_fault_unresolved.fetch_add(1, std::memory_order_relaxed);
			ps5::log::error("MEM", "fault %llu: %s at 0x%llx: nothing is mapped there (the kernel has no mapping, after 2 ms)", static_cast<unsigned long long>(event),
				is_write ? "write" : "read", static_cast<unsigned long long>(host));
			return finish(fault_outcome::unresolved);
		}

		if ((prot & need) == need)
		{
			g_fault_passed.fetch_add(1, std::memory_order_relaxed);
			char gap_text[128];

			// Harmless and frequent (the RSX side's pages), and a log line takes milliseconds: fewer of these than of the others.
			if (event <= 10 || event % 500 == 0)
			{
				ps5::log::warning("MEM", "fault %llu: %s at 0x%llx: the kernel allows it now (mapping 0x%llx-0x%llx, protection 0x%x): a protection was changing; retrying%s",
					static_cast<unsigned long long>(event), is_write ? "write" : "read", static_cast<unsigned long long>(host),
					static_cast<unsigned long long>(map_start), static_cast<unsigned long long>(map_end), static_cast<unsigned>(prot),
					gap == ~u64{0} ? "" : fmt_gap(gap_text, gap, repeats));
			}

			return finish(fault_outcome::retry);
		}

		// The kernel refuses what RPCS3's tables allow. The protection unit here is 16 KiB: first let the RSX side let go of what it
		// protected on the pages next to this one (its handlers already declined this page), which re-protects the 16 KiB.
		const u64 granule = host & ~(c_page - 1);
		unsigned released = 0;

		if (neighbour)
		{
			for (u64 at = granule; at < granule + c_page; at += 0x1000)
			{
				if ((at >> 12) != (host >> 12) && neighbour(context, at, is_write))
				{
					released++;
				}
			}

			if (released)
			{
				g_fault_neighbours.fetch_add(released, std::memory_order_relaxed);
				int now_prot = 0;

				if (query_protection(host, nullptr, nullptr, &now_prot) && (now_prot & need) == need)
				{
					if (verbose)
					{
						ps5::log::warning("MEM", "fault %llu: %s at 0x%llx: the RSX side let go of %u neighbouring page(s) of the same 16 KiB; retrying",
							static_cast<unsigned long long>(event), is_write ? "write" : "read", static_cast<unsigned long long>(host), released);
					}

					return finish(fault_outcome::retry);
				}
			}
		}

		// Nobody claimed the protection: force the 16 KiB open (the alternative is ending the thread).
		state_t& s = st();
		std::unique_lock lock(s.mtx, std::try_to_lock);

		for (int i = 0; !lock.owns_lock() && i < 200; i++)
		{
			sceKernelUsleep(50);
			static_cast<void>(lock.try_lock());
		}

		if (!lock.owns_lock() || !mapped_by_backend(s, granule))
		{
			g_fault_unresolved.fetch_add(1, std::memory_order_relaxed);
			ps5::log::error("MEM", "fault %llu: %s at 0x%llx: the kernel protection is 0x%x (mapping 0x%llx-0x%llx) and the backend %s: cannot repair it",
				static_cast<unsigned long long>(event), is_write ? "write" : "read", static_cast<unsigned long long>(host), static_cast<unsigned>(prot),
				static_cast<unsigned long long>(map_start), static_cast<unsigned long long>(map_end),
				lock.owns_lock() ? "has no mapping there" : "is busy (its lock is held, maybe by this thread)");
			return finish(fault_outcome::unresolved);
		}

		note_op(op_kind::repair, granule, granule + c_page, utils::protection::rw);
		const bool ok = k_protect(granule, c_page, kernel_protection(utils::protection::rw));
		lock.unlock();

		if (!ok)
		{
			g_fault_unresolved.fetch_add(1, std::memory_order_relaxed);
			return finish(fault_outcome::unresolved);
		}

		g_fault_repaired.fetch_add(1, std::memory_order_relaxed);

		if (verbose)
		{
			ps5::log::warning("MEM", "fault %llu: %s at 0x%llx: the kernel protection was 0x%x (mapping 0x%llx-0x%llx) where RPCS3 allows it and no RSX protection is there: "
				"opened 0x%llx-0x%llx to read and write; retrying", static_cast<unsigned long long>(event), is_write ? "write" : "read", static_cast<unsigned long long>(host),
				static_cast<unsigned>(prot), static_cast<unsigned long long>(map_start), static_cast<unsigned long long>(map_end),
				static_cast<unsigned long long>(granule), static_cast<unsigned long long>(granule + c_page));
		}

		return finish(fault_outcome::retry);
	}

	void log_fault_report(u64 host, bool is_write)
	{
		u64 map_start = 0, map_end = 0;
		int prot = 0;
		const bool known = query_protection(host, &map_start, &map_end, &prot);

		if (known)
		{
			ps5::log::error("MEM", "fault report: %s at 0x%llx: the kernel has a mapping 0x%llx-0x%llx with protection 0x%x (read %s, write %s, execute %s)",
				is_write ? "write" : "read", static_cast<unsigned long long>(host), static_cast<unsigned long long>(map_start), static_cast<unsigned long long>(map_end),
				static_cast<unsigned>(prot), prot & sce::prot_cpu_read ? "yes" : "no", prot & sce::prot_cpu_write ? "yes" : "no", prot & sce::prot_cpu_exec ? "yes" : "no");
		}
		else
		{
			ps5::log::error("MEM", "fault report: %s at 0x%llx: the kernel has no mapping there", is_write ? "write" : "read", static_cast<unsigned long long>(host));
		}

		{
			state_t& s = st();
			std::unique_lock lock(s.mtx, std::try_to_lock);

			if (lock.owns_lock())
			{
				const u64 granule = host & ~(c_page - 1);
				const auto view = find_view(s, granule);
				const auto chunk = find_chunk(s, granule);

				ps5::log::error("MEM", "  the backend: %s", view != s.views.end()
					? "a view of a shared memory object covers the 16 KiB"
					: chunk != s.chunks.end() && chunk->second.mapped[(granule - chunk->first) / c_page] ? "a committed chunk covers the 16 KiB" : "nothing of its own is mapped there");
			}
			else
			{
				ps5::log::error("MEM", "  the backend: busy (its lock is held)");
			}
		}

		ps5::log::error("MEM", "  faults handled so far: %llu (%llu passed once the kernel allowed them, %llu neighbouring pages let go by the RSX side, %llu repaired, %llu unresolved)",
			static_cast<unsigned long long>(g_fault_events.load()), static_cast<unsigned long long>(g_fault_passed.load()), static_cast<unsigned long long>(g_fault_neighbours.load()),
			static_cast<unsigned long long>(g_fault_repaired.load()), static_cast<unsigned long long>(g_fault_unresolved.load()));

		// The memory operations that touched this address's neighbourhood (128 KiB each way), oldest first.
		struct entry
		{
			u64 seq = 0;
			u64 us = 0;
			u64 begin = 0;
			u64 end = 0;
			u32 tid = 0;
			op_kind kind = op_kind::protect;
			utils::protection prot = utils::protection::rw;
		};

		std::vector<entry> near;
		const u64 lo = host > 0x20000 ? host - 0x20000 : 0;
		const u64 hi = host + 0x20000;

		for (op_record& r : g_ring)
		{
			const u64 before = r.seq.load(std::memory_order_acquire);

			if (!before)
			{
				continue;
			}

			entry e;
			e.us = r.us;
			e.begin = r.begin;
			e.end = r.end;
			e.tid = r.tid;
			e.kind = r.kind;
			e.prot = r.prot;

			if (r.seq.load(std::memory_order_acquire) != before || e.end <= lo || e.begin >= hi)
			{
				continue;
			}

			e.seq = before;
			near.push_back(e);
		}

		std::sort(near.begin(), near.end(), [](const entry& a, const entry& b) { return a.seq < b.seq; });

		const u64 now = now_us();
		const size_t first = near.size() > 40 ? near.size() - 40 : 0;
		ps5::log::error("MEM", "  memory operations within 128 KiB of it, oldest first (%zu of %zu shown; the log holds the last %u operations of all):", near.size() - first, near.size(), c_ring_size);

		for (size_t i = first; i < near.size(); i++)
		{
			const entry& r = near[i];
			ps5::log::error("MEM", "    %8.3f s ago, thread %u: %s 0x%llx-0x%llx%s%s", static_cast<double>(now - r.us) / 1e6, r.tid, op_name(r.kind), static_cast<unsigned long long>(r.begin),
				static_cast<unsigned long long>(r.end), r.kind == op_kind::protect || r.kind == op_kind::commit || r.kind == op_kind::reset || r.kind == op_kind::map_view || r.kind == op_kind::repair ? ", " : "",
				r.kind == op_kind::protect || r.kind == op_kind::commit || r.kind == op_kind::reset || r.kind == op_kind::map_view || r.kind == op_kind::repair ? prot_name(r.prot) : "");
		}
	}
}

namespace utils
{
	long get_page_size()
	{
		return static_cast<long>(c_page);
	}

	void* memory_reserve(usz size, void* use_addr, [[maybe_unused]] bool is_memory_mapping, [[maybe_unused]] bool can_be_jit)
	{
		const u64 addr = reinterpret_cast<u64>(use_addr);

		if (!size || addr % c_unit)
		{
			return nullptr;
		}

		const u64 rounded = align_up(size, c_page);
		state_t& s = st();
		std::lock_guard lock(s.mtx);

		if (addr)
		{
			if (!outside_forbidden(addr, rounded))
			{
				// RPCS3 never needs these ranges; the GPU driver, the heap and RADV do.
				return nullptr;
			}

			if (!k_reserve_at(addr, rounded))
			{
				return nullptr;
			}

			s.reservations.emplace(addr, reservation_t{rounded, false});
			s.reserved_bytes += rounded;

			if (rounded >= (256u << 20))
			{
				ps5::log::info("MEM", "reserved 0x%llx-0x%llx (%llu MiB)", static_cast<unsigned long long>(addr),
					static_cast<unsigned long long>(addr + rounded), static_cast<unsigned long long>(rounded >> 20));
			}

			return use_addr;
		}

		const u64 at = arena_reserve(s, rounded);

		if (!at)
		{
			ps5::log::error("MEM", "the address arenas are full: no room for 0x%llx bytes (%zu reservations hold %llu MiB of the %llu MiB the arenas have)",
				static_cast<unsigned long long>(rounded), s.reservations.size(), static_cast<unsigned long long>(s.reserved_bytes >> 20),
				static_cast<unsigned long long>(((mem::arena_end - mem::arena_base) + (mem::overflow_end - mem::overflow_base)) >> 20));
			s.failures++;
			return nullptr;
		}

		s.reservations.emplace(at, reservation_t{rounded, true});
		s.reserved_bytes += rounded;

		// The JIT's blocks (768 MiB each, one per compiled module part) are many: the first ones are logged, the heartbeat has the count.
		if (rounded >= (256u << 20) && (!can_be_jit || s.code_logged++ < 4))
		{
			ps5::log::info("MEM", "reserved 0x%llx-0x%llx (%llu MiB) in the arena%s", static_cast<unsigned long long>(at),
				static_cast<unsigned long long>(at + rounded), static_cast<unsigned long long>(rounded >> 20), can_be_jit ? " for code" : "");
		}

		return reinterpret_cast<void*>(at);
	}

	void memory_commit(void* pointer, usz size, protection prot)
	{
		if (!size)
		{
			return;
		}

		const u64 a = align_down(reinterpret_cast<u64>(pointer), c_page);
		const u64 e = align_up(reinterpret_cast<u64>(pointer) + size, c_page);
		state_t& s = st();
		note_op(op_kind::commit, a, e, prot);
		std::unique_lock lock(s.mtx);

		if (!ask_until_allowed(lock, a, e, [&](s32* refused) { return commit_locked(s, a, e, prot, refused); }))
		{
			lock.unlock();
			const s32 code = g_last_fail_code.load();
			const char* what = g_last_fail_what.load();

			if (what && std::string_view(what) == "sceKernelMprotect" && is_refusal(code))
			{
				// Not a shortage of memory, and it did not pass (ask_until_allowed()).
				// PS5SX3 TB19.6: the person is told (once a run), and the reason comes first in the fatal text, the part the session's
				// Ended line and the crash pop-up keep (C-NO-EXEC-MEM: 39 TB19.4 crashes on 2 consoles whose start-up JIT test had passed).
				static std::atomic<bool> s_told{false};

				if (!s_told.exchange(true))
				{
					ps5::log::error("MEM", "%s (sceKernelMprotect 0x%08x on 0x%llx bytes at 0x%llx)", c_exec_refused_text, static_cast<u32>(code),
						static_cast<unsigned long long>(e - a), static_cast<unsigned long long>(a));
					ps5::platform::notify(c_exec_refused_text);
				}

				fmt::throw_exception("The console refused executable memory: start the game again. If it keeps happening, restart the PS5 and load the payloads (kstuff) again. "
					"(PS5: committing 0x%x bytes at 0x%x failed: sceKernelMprotect, 0x%08x, permission denied; memory is not short)", e - a, a, static_cast<u32>(code));
			}

			fmt::throw_exception("PS5: committing 0x%x bytes at 0x%x failed (%s 0x%08x; see the [MEM] errors; direct memory exhausted?)", e - a, a, what ? what : "no kernel call failed", static_cast<u32>(code));
		}
	}

	void memory_decommit(void* pointer, usz size, [[maybe_unused]] bool can_be_jit)
	{
		if (!size)
		{
			return;
		}

		const u64 a = align_down(reinterpret_cast<u64>(pointer), c_page);
		const u64 e = align_up(reinterpret_cast<u64>(pointer) + size, c_page);
		state_t& s = st();
		note_op(op_kind::decommit, a, e);
		std::unique_lock lock(s.mtx);
		const bool ok = k_unmap_keep_reserved(a, e - a);
		forget_range(s, a, e);
		lock.unlock();
		ensure(ok);
	}

	void memory_reset(void* pointer, usz size, protection prot, [[maybe_unused]] bool can_be_jit)
	{
		if (!size)
		{
			return;
		}

		const u64 a = align_down(reinterpret_cast<u64>(pointer), c_page);
		const u64 e = align_up(reinterpret_cast<u64>(pointer) + size, c_page);
		state_t& s = st();
		note_op(op_kind::reset, a, e, prot);
		std::unique_lock lock(s.mtx);
		bool ok = k_unmap_keep_reserved(a, e - a);
		forget_range(s, a, e);
		ok = ok && ask_until_allowed(lock, a, e, [&](s32* refused) { return commit_locked(s, a, e, prot, refused); });
		lock.unlock();

		if (!ok)
		{
			fmt::throw_exception("PS5: resetting 0x%x bytes at 0x%x failed (see the [MEM] errors)", e - a, a);
		}
	}

	void memory_release(void* pointer, usz size)
	{
		if (!size)
		{
			return;
		}

		const u64 a = reinterpret_cast<u64>(pointer);
		const u64 e = align_up(a + size, c_page);
		state_t& s = st();
		note_op(op_kind::release, a, e);
		std::lock_guard lock(s.mtx);

		if (const s32 r = sceKernelMunmap(pointer, e - a); r != 0)
		{
			fail("sceKernelMunmap (release)", a, e - a, r);
		}

		forget_range(s, a, e);

		for (auto it = s.reservations.lower_bound(a); it != s.reservations.end() && it->first < e;)
		{
			s.reserved_bytes -= it->second.size;

			if (it->second.arena)
			{
				arena_give_back(s, it->first, it->second.size);
			}

			it = s.reservations.erase(it);
		}
	}

	void memory_protect(void* pointer, usz size, protection prot)
	{
		if (!size)
		{
			return;
		}

		const u64 a = align_down(reinterpret_cast<u64>(pointer), c_page);
		const u64 e = align_up(reinterpret_cast<u64>(pointer) + size, c_page);
		state_t& s = st();
		note_op(op_kind::protect, a, e, prot);
		std::unique_lock lock(s.mtx);

		// On Linux a protection change makes reserved memory usable; here that needs a commit.
		const bool ok = ask_until_allowed(lock, a, e, [&](s32* refused) { return map_missing(s, a, e) && k_protect(a, e - a, kernel_protection(prot), refused); });
		lock.unlock();

		if (!ok)
		{
			fmt::throw_exception("PS5: protecting 0x%x bytes at 0x%x (%d) failed (see the [MEM] errors)", e - a, a, static_cast<int>(prot));
		}
	}

	bool memory_lock(void*, usz)
	{
		// Direct memory is never paged out.
		return true;
	}

	void* memory_map_fd(native_handle, usz size, protection)
	{
		ps5::log::unsupported("MEM", "memory_map_fd (0x%llx bytes): file mappings are not implemented on the PS5", static_cast<unsigned long long>(size));
		return nullptr;
	}

	shm::shm(u64 size, u32 flags)
		: m_flags(flags)
		, m_size(utils::align(size, 0x10000))
	{
		state_t& s = st();
		std::unique_lock lock(s.mtx);

		// m49: with "Large Pages" an object of 2 MiB or more gets 2 MiB aligned direct memory with 2 MiB of slack, so that its first view can
		// start at the physical address that agrees with the view's address modulo 2 MiB (see shm_t::view_phys).
		constexpr u64 c_2m = 0x200000;
		const bool large = ps5::mem::large_pages() && m_size >= c_2m;
		const u64 phys_size = large ? m_size + c_2m : m_size;
		const s64 phys = k_allocate(phys_size, large ? c_2m : c_unit);

		if (phys < 0)
		{
			lock.unlock();
			fmt::throw_exception("PS5: no direct memory for a 0x%x-byte shared memory object", m_size);
		}

		// Direct memory arrives holding what it last held: clear it through a temporary view.
		const u64 at = arena_reserve(s, phys_size);

		if (!at || !k_map_fixed(at, phys_size, phys))
		{
			if (at)
			{
				sceKernelMunmap(reinterpret_cast<void*>(at), phys_size);
				arena_give_back(s, at, phys_size);
			}

			k_release(phys, phys_size);
			lock.unlock();
			fmt::throw_exception("PS5: no address space to clear a 0x%x-byte shared memory object", m_size);
		}

		std::memset(reinterpret_cast<void*>(at), 0, phys_size);
		sceKernelMunmap(reinterpret_cast<void*>(at), phys_size);
		arena_give_back(s, at, phys_size);

		int handle;

		if (!s.free_shms.empty())
		{
			handle = s.free_shms.back();
			s.free_shms.pop_back();
		}
		else
		{
			handle = static_cast<int>(s.shms.size());
			s.shms.emplace_back();
		}

		s.shms[handle] = shm_t{phys, m_size, true, phys_size, large ? -1 : phys};
		s.shm_bytes += phys_size;
		m_file = handle;
	}

	shm::shm(u64 size, const std::string&)
		: shm(size, 0)
	{
		// The sparse-file storage of other platforms is never needed: direct memory is the storage.
	}

	shm::~shm()
	{
		this->unmap_self();

		state_t& s = st();
		std::lock_guard lock(s.mtx);

		// Views still mapped would keep pointing at memory given back to the kernel: remove them first.
		for (auto it = s.views.begin(); it != s.views.end();)
		{
			if (it->second.shm != m_file)
			{
				++it;
				continue;
			}

			ps5::log::warning("MEM", "shared memory object destroyed while mapped at 0x%llx", static_cast<unsigned long long>(it->first));
			k_unmap_keep_reserved(it->first, it->second.size);
			it = s.views.erase(it);
		}

		shm_t& obj = shm_object(s, m_file);
		k_release(obj.phys, obj.phys_size);
		s.shm_bytes -= obj.phys_size;
		obj = shm_t{};
		s.free_shms.push_back(m_file);
	}

	u8* shm::map(void* ptr, protection prot, bool cow) const
	{
		if (cow)
		{
			ps5::log::unsupported("MEM", "copy-on-write view of a shared memory object (0x%llx bytes)", static_cast<unsigned long long>(m_size));
			return nullptr;
		}

		state_t& s = st();
		std::lock_guard lock(s.mtx);

		u64 target = reinterpret_cast<u64>(ptr) & ~u64{0xffff};
		bool arena = false;

		if (target)
		{
			note_op(op_kind::map_view, target, target + m_size, prot);
		}

		if (!target)
		{
			target = arena_reserve(s, m_size);

			if (!target)
			{
				return nullptr;
			}

			arena = true;
		}

		shm_t& obj = shm_object(s, m_file);
		const bool large = obj.phys_size != obj.size;

		if (obj.view_phys < 0)
		{
			// m49: the first view chooses where the views start in the object's memory: at the address that agrees with this view's
			// address modulo 2 MiB. RPCS3 maps an object at the same guest address in its main and its sudo range (both 4 GiB aligned), so
			// both views agree with it, and the kernel can map their 2 MiB aligned parts with 2 MiB pages.
			obj.view_phys = obj.phys + static_cast<s64>(target & 0x1fffff);
		}

		// m49: a view that agrees with its memory modulo 2 MiB but starts between two 2 MiB boundaries (the main memory block starts at
		// 0x10000) is mapped in two parts: up to the first boundary, then the rest, which the kernel is told is 2 MiB aligned. Each part is
		// told the largest power of two (16 KiB to 2 MiB) that divides both its address and its physical address.
		const auto map_part = [&](u64 at, u64 size, s64 phys)
		{
			const u64 bits = at | static_cast<u64>(phys);
			return k_map_fixed(at, size, phys, large ? std::clamp<u64>(bits & (0 - bits), c_page, 0x200000) : c_page);
		};

		u64 head = m_size;

		if (large && (target & 0x1fffff) && ((target ^ static_cast<u64>(obj.view_phys)) & 0x1fffff) == 0)
		{
			head = std::min<u64>(0x200000 - (target & 0x1fffff), m_size);
		}

		bool mapped = map_part(target, head, obj.view_phys);

		if (mapped && head < m_size && !map_part(target + head, m_size - head, obj.view_phys + static_cast<s64>(head)))
		{
			// The rest failed: take the first part back too (its range reserved again unless it was the arena's).
			if (!arena)
			{
				k_unmap_keep_reserved(target, head);
			}

			mapped = false;
		}

		if (mapped && large && m_size >= (16u << 20))
		{
			ps5::log::info("MEM", "Large Pages: a 0x%llx-byte view at 0x%llx (direct memory 0x%llx%s)", static_cast<unsigned long long>(m_size),
				static_cast<unsigned long long>(target), static_cast<unsigned long long>(obj.view_phys),
				((target ^ static_cast<u64>(obj.view_phys)) & 0x1fffff) ? ", not in step modulo 2 MiB: small pages" : "");
		}

		if (!mapped)
		{
			if (arena)
			{
				sceKernelMunmap(reinterpret_cast<void*>(target), m_size);
				arena_give_back(s, target, m_size);
			}

			return nullptr;
		}

		if (prot != protection::rw && !k_protect(target, m_size, kernel_protection(prot)))
		{
			// The mapping replaced what was there; undo it and forget what it replaced.
			if (arena)
			{
				sceKernelMunmap(reinterpret_cast<void*>(target), m_size);
				arena_give_back(s, target, m_size);
			}
			else
			{
				k_unmap_keep_reserved(target, m_size);
				forget_range(s, target, target + m_size);
			}

			return nullptr;
		}

		// A view replaces whatever chunk pages were committed there.
		forget_range(s, target, target + m_size);
		s.views[target] = view_t{m_size, m_file, arena};
		return reinterpret_cast<u8*>(target);
	}

	u8* shm::try_map(void* ptr, protection prot, bool cow) const
	{
		const u64 target = reinterpret_cast<u64>(ensure(reinterpret_cast<u8*>(reinterpret_cast<u64>(ptr) & -0x10000)));

		{
			state_t& s = st();
			std::lock_guard lock(s.mtx);

			// Only a free range: reserve it at the address, so the view cannot land on someone else's memory.
			if (!outside_forbidden(target, m_size) || !k_reserve_at(target, m_size))
			{
				return nullptr;
			}
		}

		if (u8* result = this->map(reinterpret_cast<void*>(target), prot, cow))
		{
			state_t& s = st();
			std::lock_guard lock(s.mtx);

			if (auto it = s.views.find(target); it != s.views.end())
			{
				it->second.owns_range = true;
			}

			return result;
		}

		sceKernelMunmap(reinterpret_cast<void*>(target), m_size);
		return nullptr;
	}

	std::pair<u8*, std::string> shm::map_critical(void* ptr, protection prot, bool cow)
	{
		const auto target = reinterpret_cast<u8*>(reinterpret_cast<u64>(ptr) & -0x10000);

		if (u8* mapped = this->map(target, prot, cow))
		{
			return {mapped, {}};
		}

		return {nullptr, "PS5: mapping direct memory failed (see the [MEM] lines of boot.log)"};
	}

	u8* shm::map_self(protection prot)
	{
		void* ptr = m_ptr;

		for (void* mapped = nullptr; !ptr;)
		{
			if (!mapped)
			{
				mapped = this->map(nullptr, prot);

				if (!mapped)
				{
					// No address space or the kernel refused: callers handle null (vm.cpp reports "map_self()").
					return static_cast<u8*>(m_ptr.load());
				}
			}

			if (m_ptr.compare_exchange(ptr, mapped))
			{
				ptr = mapped;
			}
			else if (ptr)
			{
				ensure(ptr != mapped);
				this->unmap(mapped);
			}
		}

		return static_cast<u8*>(ptr);
	}

	void shm::unmap(void* ptr) const
	{
		const u64 target = reinterpret_cast<u64>(ptr);
		state_t& s = st();
		std::lock_guard lock(s.mtx);

		const auto it = s.views.find(target);

		if (it == s.views.end() || it->second.shm != m_file)
		{
			// Not a view of this object (any more): whatever is mapped there now is someone else's.
			ps5::log::warning("MEM", "unmap of 0x%llx: no view of this shared memory object is there", static_cast<unsigned long long>(target));
			return;
		}

		const bool arena = it->second.arena;
		const bool owns_range = it->second.owns_range;
		note_op(op_kind::unmap_view, target, target + m_size);
		s.views.erase(it);

		if (arena)
		{
			sceKernelMunmap(ptr, m_size);
			arena_give_back(s, target, m_size);
		}
		else if (owns_range)
		{
			// try_map's view: the range was reserved for it alone, so it is freed as a whole.
			sceKernelMunmap(ptr, m_size);
		}
		else
		{
			// Inside a reservation of RPCS3's: the hole stays reserved.
			k_unmap_keep_reserved(target, m_size);
		}
	}

	void shm::unmap_critical(void* ptr)
	{
		this->unmap(reinterpret_cast<u8*>(reinterpret_cast<u64>(ptr) & -0x10000));
	}

	void shm::unmap_self()
	{
		if (auto ptr = m_ptr.exchange(nullptr))
		{
			this->unmap(ptr);
		}
	}
}
