// RPCS3-PS5: the direct-memory backend of utils::memory_* and utils::shm (util/vm.hpp).
//
// The design is in docs/PS5_JIT.md. util/vm_native.cpp is not compiled for the PS5; vm_ps5.cpp defines the same
// functions on the console's kernel interface:
//
// - reservations are sceKernelReserveVirtualRange ranges, at the address asked for or in the RPCS3 arena below,
//   never without an address (an unplaced mapping would land in the GPU driver's 32-bit window);
// - commits map direct memory read-write at a fixed address, zeroed, then apply the protection
//   (read-write-execute through sceKernelMprotect, which the console grants a title for direct memory);
// - shared-memory objects are direct-memory allocations with any number of fixed views.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace ps5::mem
{
	// Address plan (docs/PS5_JIT.md). Guest memory starts at guest_base.
	constexpr std::uint64_t guest_base = 0x10'0000'0000;

	// Reservations made without an address come from here, then from the overflow arena.
	constexpr std::uint64_t arena_base = 0x16'0000'0000;
	constexpr std::uint64_t arena_end = 0x20'0000'0000;
	constexpr std::uint64_t overflow_base = 0x24'0000'0000;
	constexpr std::uint64_t overflow_end = 0x40'0000'0000;

	// Ranges no reservation of RPCS3's may touch.
	constexpr std::uint64_t gpu_window_base = 0x2'0000'0000;
	constexpr std::uint64_t gpu_window_end = 0x3'0000'0000;
	constexpr std::uint64_t heap_base = 0x20'0000'0000;
	constexpr std::uint64_t heap_end = 0x24'0000'0000;
	constexpr std::uint64_t radv_base = 0x40'0000'0000;
	constexpr std::uint64_t radv_end = 0x80'0000'0000;

	struct stats
	{
		std::uint64_t reservations;
		std::uint64_t reserved_bytes;
		std::uint64_t committed_bytes;  // direct memory held by commits
		std::uint64_t shm_objects;
		std::uint64_t shm_bytes;        // direct memory held by shared-memory objects
		std::uint64_t views;
		std::uint64_t arena_used;       // bytes handed out from the arenas (including freed-and-reused holes)
		std::uint64_t failures;         // kernel calls that failed
		std::uint64_t faults;           // resolve_fault() calls (below)
		std::uint64_t faults_passed;    //   the kernel allowed the access by the time the handler looked
		std::uint64_t faults_neighbours;//   4 KiB pages the RSX side let go of on the same 16 KiB
		std::uint64_t faults_repaired;  //   the protection was forced open
		std::uint64_t faults_unresolved;//   nothing could be done
	};

	stats get_stats();

	// PS5SX3 TB11: get_stats() without waiting: false (and `out` untouched) while the backend's lock is held, for the session log's row a
	// second, which waited behind the memory calls of the game's threads on the frontend's loop.
	bool try_get_stats(stats& out);

	// PS5SX3 TB8: the direct memory the kernel has free, all its free blocks together (at most 64 of them are counted, so the answer is never
	// more than what is free), in bytes. The kernel is asked at most every 250 ms; meanwhile the last answer comes back. The system cache in
	// memory asks before each slab it takes (ps5/filesystem/ps5_memory_cache.h, "System Cache Memory Floor MB").
	std::uint64_t free_direct_bytes();

	// PS5SX3 (AI-assisted): the largest free block of direct memory at this moment, in bytes. A large GPU buffer takes one block of its whole size,
	// however much free_direct_bytes() finds in smaller ones. The kernel is asked every time, and with most of the memory in use its answer has
	// taken up to 4 ms: not a question for every frame.
	std::uint64_t largest_free_direct_block();

	// PS5SX3 TB8: memory of the system cache's own (ps5/filesystem/ps5_memory_cache.h), a slab at a time: an address range of the arenas
	// committed in one piece (one allocation of direct memory, zeroed, as memory_commit() makes it), or null when the console refuses (the
	// refusal is logged as any other, and the title goes on, where memory_commit() would end it). give_cache_slab() releases the range: its
	// direct memory goes back to the kernel at once, for the guest memory and the GPU as much as for malloc.
	void* take_cache_slab(std::uint64_t bytes);
	void give_cache_slab(void* slab, std::uint64_t bytes);

	// One log line with the backend's numbers and the console's direct and flexible pools; with detail, also where the direct memory that is
	// free is (the blocks the kernel has: the largest block alone cannot tell "3.7 GiB is taken" from "3.7 GiB is free but cut off from the
	// rest by one small allocation") and what the program's own allocations are (ps5_direct_ledger.h), by the place that made them.
	void log_report(const char* when, bool detail = false);

	// What scrub_free_direct did: the direct memory it zeroed, in how many pieces, and how long it took.
	struct scrub_result
	{
		std::uint64_t bytes;
		std::uint64_t chunks;
		std::uint64_t milliseconds;
	};

	// The kernel gives direct memory back with what it held before (the GPU driver's buffers, the last title's data), and the memory of
	// a fresh process is expected to be zero: this commits the free direct memory in pieces (the backend zeroes what it commits), up to
	// max_bytes and leaving about a GiB free, and gives it all back. boot.txt's "scrub-direct" runs it, to find out whether leftover data
	// is what a title trips over.
	scrub_result scrub_free_direct(std::uint64_t max_bytes);

	// What fresh heap memory holds. Blocks of 128 MiB are taken from malloc (on the console each is a new segment of the title heap, which
	// maps direct memory and does not clear it), read as 8-byte words and given back; up to total_bytes and while the direct memory has
	// a block and a GiB to spare. Words: zero, pointing into the GPU window (0x2'0000'0000 to 0x3'0000'0000), pointing into the title
	// heap's range, other non-zero.
	struct dirt_result
	{
		std::uint64_t bytes;
		std::uint64_t blocks;
		std::uint64_t words;
		std::uint64_t zero;
		std::uint64_t window;
		std::uint64_t in_heap;
		std::uint64_t other;
		std::uint64_t first_window_value;  // the first pointer into the window that was found
		std::uint64_t first_window_offset; // and its offset in its block
		std::uint64_t milliseconds;
	};

	dirt_result survey_fresh_memory(std::uint64_t total_bytes);

	// One log line ("[MEM] <when>: ...") with a survey's numbers.
	void log_dirt(const char* when, const dirt_result& dirt);

	// Whether p is inside the title's own code. That segment is execute-only on the console: the fault handler
	// cannot read an instruction there (Utilities/Thread.cpp). Always false in the host harness.
	bool is_title_code(const void* p);

	// m49: ps5.yml "Large Pages": guest memory in 2 MiB pages where the kernel can give them. Shared memory objects of 2 MiB or more get 2 MiB
	// aligned direct memory and views that agree with it modulo 2 MiB, and the main memory block (vm.cpp) stays read-write in the host while
	// RPCS3 allocates and frees in it (any protection change smaller than 2 MiB splits the kernel's 2 MiB pages for good: the m49 probe,
	// 47 ns against 145 ns a dependent load over 512 MiB). Set once, before the game's memory is made. Always false in the host harness.
	void set_large_pages(bool on);
	bool large_pages();

	// m50: ps5.yml "Large Commits": a commit that holds a whole 2 MiB aligned block (the JIT's code, which it then commits 2 MiB at a time:
	// code_commit_unit(), and the PPU's table of compiled functions, 2 bytes for each byte of the game's code) gets direct memory in step
	// with its address modulo 2 MiB, so that the kernel can use 2 MiB pages for it. Set once, before anything is committed. Always false
	// in the host harness. 0: off; 1: all such commits; 2: those of data only (not executable); 3: those of code only.
	void set_large_commits(std::uint32_t mode);
	std::uint32_t large_commits();

	// PS5SX3 PR #2: the unit the JIT commits its executable memory in (Utilities/JITASM.cpp, JITLLVM.cpp): 64 KiB, the direct-memory
	// granule, or 2 MiB while "Large Commits" covers code (true or Code), so that such commits can still have 2 MiB pages.
	inline std::uint64_t code_commit_unit()
	{
		const std::uint32_t mode = large_commits();
		return mode == 1 || mode == 3 ? 0x200000 : 0x10000;
	}

	// m48: whether the code at p cannot be read: the title's own code, or a system library's (their text is execute-only too). An access
	// violation by libSceLibcInternal's memcpy (the RSX thread copying vertex data) made the fault handler read that instruction, which
	// faulted inside the handler, and the console ended the title without a word in RPCS3's log. Always is_title_code(p) in the harness.
	bool is_unreadable_code(const void* p);

	// --- faults in guest memory that RPCS3's own handlers did not take -----------------------------------------------------------
	//
	// The fault handler (Utilities/Thread.cpp) calls resolve_fault() for an access to guest memory that RPCS3's tables allow
	// (vm::check_addr) but the hardware refused, and which the RSX handlers (texture cache, ZCULL) did not claim. On other
	// platforms RPCS3 retries such an access and it passes, because the page was being re-protected by another thread at the
	// moment (a protection change is atomic there). Here:
	//   - the console's protection unit is 16 KiB and so is RPCS3's here (utils::get_page_size()), but pages another thread protects
	//     for the RSX side can still make a neighbour in the same 16 KiB refuse an access that RPCS3 considers legal (nothing in m3g's
	//     runs showed this: 0 neighbours let go);
	//   - the backend replaces mappings in two calls (unmap, then reserve again), so the range is unmapped for a moment;
	//   - what m3g's one repaired fault fits (GTA IV, RSX's report area, no neighbours, no unmapped window): two threads fault on the
	//     same locked unit of ZCULL's reports at nearly the same moment. RSXZCULL.cpp's first handler sets its "accessed" flag and only
	//     then takes the lock and unprotects; the second one finds the flag set and answers "already faulted", and the other platforms'
	//     tail simply retries the instruction until the first thread has finished. This handler retries too, and repairs a protection
	//     that is still wrong afterwards. Not traced thread by thread.
	// The title's own code (the interpreters, the HLE functions, the RSX thread) cannot be decoded and stepped over by the
	// handler (it is execute-only), so an access that is not made to succeed ends the thread.

	enum class fault_outcome
	{
		retry,      // repeat the access: it now passes, or the protection was repaired
		unresolved, // nothing more can be done here
	};

	// Called for each 4 KiB page next to the faulting one on the same 16 KiB, so that the RSX side can let go of the pages it
	// protected there (true: it did). The pages are host addresses.
	using fault_neighbour_fn = bool (*)(void* context, std::uint64_t host_page, bool is_write);

	fault_outcome resolve_fault(std::uint64_t host_address, bool is_write, fault_neighbour_fn neighbour, void* context);

	// The report of a fault that stayed unresolved: what the kernel says about the address, what the backend knows of it, and the
	// memory operations of the last moments near it (protections, commits, views), to boot.log and klog.
	void log_fault_report(std::uint64_t host_address, bool is_write);
}
