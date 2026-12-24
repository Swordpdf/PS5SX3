#pragma once

// PS5SX3 (AI-assisted, 2026-11-04): ps5.yml PS5 "SPU Reservation Commit" and its [RSV] counters.
// With Core "Accurate SPU Reservations" on, RPCS3 commits every SPU PUTLLC that changes data under vm::writer_lock, which stops every
// running PPU thread and waits for its acknowledgement (Emu/Memory/vm.cpp): ~4% of each busy SPURS kernel in God of War: Ascension and
// GTA IV, and a stop of the main PPU thread per commit.
//   Lock   RPCS3's.
//   CAS16  a PUTLLC whose change is confined to one 16-byte block of a line commits with CMPXCHG16B under the line's reservation lock
//          and the SPU's range lock, without stopping the PPU threads: the full 128-byte check, the CMPXCHG16B from the value GETLLAR
//          read, then a check of the other 7 blocks. How it differs from Lock:
//          1. A plain store (PPU, SPU DMA; the RSX is kept out in both modes with "Accurate RSX reservation access") to another block
//             of the line between the first check and the CMPXCHG16B (tens of ns, more if the SPU thread is interrupted there) goes
//             unseen and the PUTLLC succeeds where Lock would fail it. RPCS3's own PPU stwcx. never checks the rest of the line at all.
//             In a store-kick / check-idle handshake that can lose a wakeup, so: the after-check counts such a store ("another block
//             moved"), and every line that shows a plain store (a failed check, a failed CMPXCHG16B, a moved block, a failed check under
//             the lock, an SPU waiting on the line that sees its data change while its time does not) is demoted: its commits take the
//             lock for the rest of the program. A store usually shows in the far longer time between GETLLAR and the check first, so a
//             line rarely meets the window before it is demoted. The first 32 demotions are logged with their reason, the line, the
//             SPU's pc and the blocks that changed. The commit is never undone (an undo can revert a later store of the same value).
//             A plain store of several blocks at once can also leave a line that no order of the two gives: with Accurate SPU DMA off an
//             SPU thread's DMA PUT over two or more blocks of the line (a 128-byte one, for instance; a raw SPU's MFC proxy PUT whatever
//             that setting), with Accurate Cache Line Stores off a PPU dcbz (atomic per line on a Cell, and under Lock, whose writer_lock
//             drains range locks and stops the PPUs; with those options on they take the line's reservation and cannot meet the
//             commit). When it writes the committed block with the bytes the check read before the CMPXCHG16B and changes another block
//             after the check read it, the line ends with the committed block new and the rest the store's. The after-check sees that
//             (and demotes the line) only if a block the store changed has landed by the time it reads that block; otherwise the commit
//             counts as a clean one (v3.8 review).
//          2. A commit can land between two instructions of a running PPU block, as on a Cell; Lock lands them only between blocks.
//          PUTLLUC (v3.7: see below), a PUTLLUC tried as a PUTLLC, two or more changed blocks, "PPU Reservation Priority Over SPUs" and
//          a global vm::writer_lock keep the lock.
// v3.3 (diagnostics, to find who makes the plain stores): every logged demotion and "another block moved" event also names the block
// the SPU was committing and the first block that changed, with its 16 bytes as GETLLAR read them and as they were then; and
// "SPU Reservation PUT Watch" (ps5.yml, diagnostic) counts RPCS3's plain SPU DMA PUTs (accurate DMA off) into a demoted line, by line and
// SPU pc, and samples the lock path's failed checks on demoted lines (what changed), logged at the end of the program (v3.4: "time not 0"
// was no filter: the reservation table's 512 slots are shared by every line with the same address bits 7-15).
// v3.5, per game (God of War: Ascension's plain stores were all PPU stores, none an SPU DMA PUT):
//   "SPU Reservation SPURS HLE Titles": "<TITLE> ...": cellSpurs' functions that Sony's libsre implements with plain stores into the
//     SPURS control lines (SetPriorities, ReadyCountStore, AddWorkload, ...) run as RPCS3's own, reservation-aware versions, as upstream
//     does whenever Accurate SPU Reservations is off (cellSpurs.cpp, MFF_FORCED_HLE): those lines then see no plain stores.
//   "SPU Reservation Lock Lines": "<TITLE>:<line> ...": lines a game writes with its own plain PPU stores (job queues) start demoted, from
//     the program's first PUTLLC in CAS16 mode on, so the window case never meets them.
//   Measured on God of War: Ascension (2026-11-04, alternating 165 s runs): Lock 45.4-45.7 fps, CAS16 + both lists 46.8-46.9 (one 49.2
//   from a lucky thread placement), Lock + HLE 45.5-45.6; with main_thread pinned to CPU 11, Lock 45.5-45.6 and CAS16 + Lock Lines
//   46.7-46.9. The HLE list costs and gains nothing there (the last writer of its SPURS line 0 is an RSX report into the workload flag,
//   which rsx::reservation_lock already keeps out of the window); the Lock Lines took the "another block moved" events to 0 at the
//   same speed (one more job-queue line, 0x009abe00, showed up once and was added).
// "SPU Reservation Inaccurate One-Block Lock" (diagnostic): with Accurate SPU Reservations off, do_putllc's one-block commits take
// vm::writer_lock as upstream's did before its 2026-09-24 lock-free commit (083859b94); the other inaccurate shortcuts stay.
// v3.7 "SPU Reservation PUTLLUC CAS16" (with CAS16 mode): an SPU PUTLLUC (an unconditional 128-byte store) whose data differs from the line
// in one block commits that block by CMPXCHG16B from the value the check read, under the line's reservation (do_cell_atomic_128_store
// holds its unique lock) and the SPU's range lock, without vm::writer_lock (RPCS3 already skips the lock when the data is the line's).
// A PUTLLUC cannot fail, so a plain store into another block after the check is only ordered after it (the line ends as if that store
// came last); just a thread that sees that store and then reads the committed block inside the window can tell. Such a store shows in
// the after-check ("another block moved", a PUTLLUC); one into the committed block fails the CMPXCHG16B before anything is written and
// the lock path writes the line. Both demote the line; demoted lines, a global writer_lock, "PPU Reservation Priority Over SPUs" and
// two or more changed blocks keep the lock. A plain store of several blocks at once (those of 1. above) that writes the committed block
// with the bytes the check read (seen) before the CMPXCHG16B and changes another block after the check read it leaves a line that
// neither order gives (the committed block the PUTLLUC's, the store's other blocks as it wrote them); the after-check sees it, and
// demotes the line, only if that other block has landed by the time it reads it. A PUTLLUC with a reservation on its line (and no
// lost-reservation event pending) is first tried as a PUTLLC (do_putlluc) and counted in the PUTLLC line (a changed block under
// writer_lock: "CAS16 never takes"); with Accurate SPU DMA and Accurate Cache Line Stores on, every aligned 128-byte line of an SPU DMA
// PUT (any size, list elements too) takes this path and counts as a PUTLLUC. "SPU Reservation PUTLLUC Watch" (diagnostic): of the
// PUTLLUCs under writer_lock, those that changed one block, those whose line met a plain store while they waited for the lock, and their
// busiest (line, SPU pc) pairs with the blocks they changed (at the end of the program); its bookkeeping runs inside the writer_lock stop
// it measures (and inside each PUTLLUC's timed wait when "SPU Reservation Stats Seconds" is set).
// v3.8 (the v3.7 review): both CAS16 commits take their range lock with cas16_range_lock below (the host test runs the same code): the
// range is published, then a global writer_lock that came after their gate, or a page that is not readable, sends the commit to the
// lock path (which waits for the lock and yields, and writes an unreadable page as Lock mode does) instead of range_lock_internal,
// which spins without yielding, and can call check_state, while this thread holds the line's reservation.
// SPDX-License-Identifier: GPL-2.0-only

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace ps5::rsv
{
	enum : std::uint32_t { mode_lock = 0, mode_cas16 = 1 };

	// The switches, read by SPU threads on every PUTLLC (relaxed), written by the frontend: a line of their own
	struct alignas(128) switches
	{
		std::atomic<std::uint32_t> mode{mode_lock};          // "SPU Reservation Commit"
		std::atomic<std::uint32_t> report_seconds{0};        // "SPU Reservation Stats Seconds": an [RSV] line that often (0: a switch, the end);
		                                                     // not 0 also times the writer_lock waits
		std::atomic<bool> inaccurate_one_block_lock{false};  // "SPU Reservation Inaccurate One-Block Lock"
		std::atomic<bool> put_watch{false};                  // "SPU Reservation PUT Watch" (v3.3, diagnostic)
		std::atomic<bool> putlluc_cas16{false};              // "SPU Reservation PUTLLUC CAS16" (v3.7): one-block PUTLLUCs too, in CAS16 mode
		std::atomic<bool> putlluc_watch{false};              // "SPU Reservation PUTLLUC Watch" (v3.7, diagnostic)
		std::atomic<std::uint64_t> tsc_hz{0};                // the TSC rate the frontend uses (RPCS3's calibration or the kernel's)
	};

	inline switches g_switches{};

	inline const char* mode_name(std::uint32_t mode) { return mode == mode_cas16 ? "CAS16" : "Lock"; }

	inline bool parse_mode(const std::string& text, std::uint32_t& mode)
	{
		if (text == "Lock" || text == "lock") { mode = mode_lock; return true; }
		if (text == "CAS16" || text == "cas16") { mode = mode_cas16; return true; }
		return false;
	}

	// Bit i set: 16-byte block i of the two 128-byte lines differs
	inline std::uint32_t diff_mask(const void* a, const void* b)
	{
		const auto* x = static_cast<const unsigned char*>(a);
		const auto* y = static_cast<const unsigned char*>(b);
		std::uint32_t mask = 0;

		for (unsigned i = 0; i < 8; i++)
		{
			std::uint64_t p[2], q[2];
			std::memcpy(p, x + i * 16, 16);
			std::memcpy(q, y + i * 16, 16);
			mask |= ((p[0] ^ q[0]) | (p[1] ^ q[1])) ? 1u << i : 0u;
		}

		return mask;
	}

	// LOCK CMPXCHG16B on 16-byte aligned memory (the instruction atomic_storage<u128>::compare_exchange uses); on failure cmp receives
	// what was there, read atomically. A full barrier for the CPU and, by the "memory" clobber, for the compiler.
	inline bool cas16(void* dst, std::uint64_t (&cmp)[2], const std::uint64_t (&exch)[2])
	{
		bool ok;
		__asm__ volatile("lock cmpxchg16b %1"
			: "=@ccz"(ok), "+m"(*static_cast<unsigned __int128*>(dst)), "+a"(cmp[0]), "+d"(cmp[1])
			: "b"(exch[0]), "c"(exch[1])
			: "memory");
		return ok;
	}

	enum class putllc_result : unsigned
	{
		done,         // committed
		check_failed, // the line no longer held what GETLLAR read (a plain store: the time had not moved): the PUTLLC fails
		block_failed, // the block changed between the check and the CMPXCHG16B (a plain store): the PUTLLC fails
		moved,        // committed, and another block changed after the check (in the window or just after the CMPXCHG16B)
	};

	// The CAS16 PUTLLC of a change confined to block pos. The caller holds the line's reservation (the unique lock, taken while the time
	// was GETLLAR's), so no atomic writer runs; only plain stores race. moved: the other blocks that changed after the check.
	[[gnu::always_inline]] inline putllc_result putllc_one_block(void* line, const void* rdata, const void* to_write, unsigned pos, std::uint32_t& moved)
	{
		moved = 0;

		if (diff_mask(line, rdata))
		{
			return putllc_result::check_failed;
		}

		std::uint64_t cmp[2], exch[2];
		std::memcpy(cmp, static_cast<const unsigned char*>(rdata) + pos * 16, 16);
		std::memcpy(exch, static_cast<const unsigned char*>(to_write) + pos * 16, 16);

		if (!cas16(static_cast<unsigned char*>(line) + pos * 16, cmp, exch))
		{
			return putllc_result::block_failed;
		}

		moved = diff_mask(line, rdata) & ~(1u << pos);
		return moved ? putllc_result::moved : putllc_result::done;
	}

	// v3.7 "SPU Reservation PUTLLUC CAS16": the one block in which a PUTLLUC's data differs from the line, with that block as read (seen),
	// or 8 when no block or several differ; mask: the blocks that differed
	inline unsigned putlluc_check(const void* line, const void* to_write, std::uint64_t (&seen)[2], std::uint32_t& mask)
	{
		mask = diff_mask(line, to_write);

		if (!mask || (mask & (mask - 1)))
		{
			return 8;
		}

		const unsigned pos = static_cast<unsigned>(std::countr_zero(mask));
		std::memcpy(seen, static_cast<const unsigned char*>(line) + pos * 16, 16);
		return pos;
	}

	enum class putlluc_result : unsigned
	{
		done,         // committed
		block_failed, // the block no longer held what the check read (a plain store): nothing is written, the caller takes the lock
		moved,        // committed, and another block no longer holds the PUTLLUC's bytes (a plain store after the check)
	};

	// v3.7: the CAS16 PUTLLUC of a change confined to block pos, from that block as the check read it. The caller holds the line's
	// reservation (the unique lock with the put flag), so no atomic writer runs; only plain stores race. moved: the other blocks that no
	// longer hold to_write's bytes after the commit (a one-block store into one of them after the check is ordered after this PUTLLUC; a
	// store of several blocks may not be, see the header).
	[[gnu::always_inline]] inline putlluc_result putlluc_one_block(void* line, const void* to_write, unsigned pos, const std::uint64_t (&seen)[2], std::uint32_t& moved)
	{
		std::uint64_t cmp[2] = {seen[0], seen[1]}, exch[2];
		std::memcpy(exch, static_cast<const unsigned char*>(to_write) + pos * 16, 16);
		moved = 0;

		if (!cas16(static_cast<unsigned char*>(line) + pos * 16, cmp, exch))
		{
			return putlluc_result::block_failed;
		}

		moved = diff_mask(line, to_write) & ~(1u << pos);
		return moved ? putlluc_result::moved : putlluc_result::done;
	}

	// v3.8: the range lock of a CAS16 commit: vm::range_lock<128>'s publish-then-check without its slow path. slot.store must be a full
	// barrier before bits is read (RPCS3's atomic_t::store is an XCHG, as vm::range_lock relies on): then either this thread reads the
	// exclusive word as a global writer_lock's (every bit set) and backs off, or a global holder that drains ranges afterwards
	// (_lock_main_range_lock) sees the published one and waits for its release. An exclusive range on this line (writer_lock with a range
	// lock) is only taken under the line's reservation, which the caller holds, so it can only be the tail of a writer that has already
	// stored and released the reservation. readable: the page check (vm::check_addr); between: a hook between the two steps (the host
	// test's; nothing in SPUThread.cpp). True: held, the caller releases it; false: released, the caller takes the lock path.
	template <class Slot, class Bits, class Readable, class Between>
	[[gnu::always_inline]] inline bool cas16_range_lock(Slot& slot, const Bits& bits, std::uint32_t addr, Readable&& readable, Between&& between)
	{
		slot.store(addr | std::uint64_t{128} << 32);
		between();

		if (bits.load() == ~std::uint64_t{0} || !readable(addr))
		{
			slot.release(0);
			return false;
		}

		return true;
	}

	// Demoted lines: 2048 sets of 2, tagged (line >> 7) | bit 31; written on the rare paths, read (relaxed) per one-block CAS16 commit.
	// A lost entry (both ways taken, or two demotions racing) only means that line is demoted again at its next plain store; evictions
	// are counted.
	inline std::atomic<std::uint32_t> g_demoted[4096]{};
	inline std::atomic<std::uint32_t> g_demote_evictions{0};

	inline unsigned demote_set(std::uint32_t addr) { return ((addr >> 7) * 0x9E3779B1u >> 21) << 1; }

	// v3.6: bit 30 of an entry pins it (a line from "SPU Reservation Lock Lines"): demoted() ignores the bit, eviction never takes it
	constexpr std::uint32_t demote_pinned = 0x40000000u;

	inline bool demoted(std::uint32_t addr)
	{
		const unsigned i = demote_set(addr);
		const std::uint32_t tag = (addr >> 7) | 0x80000000u;
		return (g_demoted[i].load(std::memory_order_relaxed) & ~demote_pinned) == tag || (g_demoted[i + 1].load(std::memory_order_relaxed) & ~demote_pinned) == tag;
	}

	// True when this call demoted the line; pin: an entry eviction never takes (v3.6)
	inline bool demote(std::uint32_t addr, bool pin = false)
	{
		const unsigned i = demote_set(addr);
		const std::uint32_t tag = (addr >> 7) | 0x80000000u;
		const std::uint32_t entry = pin ? tag | demote_pinned : tag;

		for (unsigned w = 0; w < 2; w++)
		{
			std::uint32_t old = g_demoted[i + w].load(std::memory_order_relaxed);

			if ((old & ~demote_pinned) == tag)
			{
				if (pin && old == tag)
				{
					g_demoted[i + w].compare_exchange_strong(old, entry, std::memory_order_relaxed); // pin a line that was demoted already
				}

				return false; // already demoted
			}

			if (!old)
			{
				if (g_demoted[i + w].compare_exchange_strong(old, entry, std::memory_order_relaxed))
				{
					return true;
				}

				if ((old & ~demote_pinned) == tag)
				{
					return false; // another SPU demoted it just now
				}
			}
		}

		// Both ways hold other lines: this one takes an unpinned way (way 0's entry moves to way 1 when way 1 is not pinned either); with
		// both pinned it is not kept (it is demoted again at its next plain store)
		g_demote_evictions.fetch_add(1, std::memory_order_relaxed);
		const std::uint32_t w0 = g_demoted[i].load(std::memory_order_relaxed), w1 = g_demoted[i + 1].load(std::memory_order_relaxed);

		if (!(w0 & demote_pinned) && !(w1 & demote_pinned))
		{
			g_demoted[i + 1].store(g_demoted[i].exchange(entry, std::memory_order_relaxed), std::memory_order_relaxed);
		}
		else if (!(w1 & demote_pinned))
		{
			g_demoted[i + 1].store(entry, std::memory_order_relaxed);
		}
		else if (!(w0 & demote_pinned))
		{
			g_demoted[i].store(entry, std::memory_order_relaxed);
		}
		else
		{
			return false;
		}

		return true;
	}

	// v3.5: ps5.yml's per-game lists, written by the frontend before a game boots (read at module init and by the program's first CAS16
	// PUTLLC), and what they did this program
	inline std::string g_spurs_hle_titles;                   // "SPU Reservation SPURS HLE Titles": "<TITLE> ..."
	inline std::string g_lock_lines;                         // "SPU Reservation Lock Lines": "<TITLE>:<line> ..."
	inline std::atomic<bool> g_spurs_hle_active{false};      // the booted game got the HLE functions with Accurate SPU Reservations on
	inline std::atomic<std::uint32_t> g_predemote_state{0};  // 0 not yet, 1 being done, 2 done (reset with each program)
	inline std::atomic<std::uint32_t> g_predemoted{0};       // lines the list demoted this program
	inline std::atomic<std::uint32_t> g_predemote_listed{0}; // v3.6: the list's tokens for this title (valid or not)

	// v3.6: titles compare upper-cased (the other per-title lists do so)
	inline std::string upper(std::string s)
	{
		for (char& c : s)
		{
			c = c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
		}

		return s;
	}

	// The next token of a list (blanks, tabs or commas between tokens) from pos; empty at the end
	inline std::string list_token(const std::string& list, std::size_t& pos)
	{
		const auto sep = [](char c) { return c == ' ' || c == '\t' || c == ',' || c == '\n' || c == '\r'; };

		while (pos < list.size() && sep(list[pos]))
		{
			pos++;
		}

		const std::size_t start = pos;

		while (pos < list.size() && !sep(list[pos]))
		{
			pos++;
		}

		return list.substr(start, pos - start);
	}

	inline bool title_listed(const std::string& list, const std::string& title)
	{
		if (title.empty())
		{
			return false;
		}

		const std::string want = upper(title);
		std::size_t pos = 0;

		for (std::string t = list_token(list, pos); !t.empty(); t = list_token(list, pos))
		{
			if (upper(t) == want)
			{
				return true;
			}
		}

		return false;
	}

	// Demotes the lines g_lock_lines lists for this title ("<TITLE>:<hex address>", 0x optional; the line holding the address); the count
	// of lines it demoted
	inline std::uint32_t predemote(const std::string& title, std::uint32_t* listed = nullptr)
	{
		std::uint32_t n = 0, mine = 0;
		const std::string want = upper(title);
		std::size_t pos = 0;

		for (std::string t = list_token(g_lock_lines, pos); !t.empty(); t = list_token(g_lock_lines, pos))
		{
			const std::size_t colon = t.find(':');

			if (colon == std::string::npos || colon == 0 || upper(t.substr(0, colon)) != want)
			{
				continue;
			}

			mine++;

			if (colon + 1 >= t.size())
			{
				continue;
			}

			char* end = nullptr;
			const unsigned long long addr = std::strtoull(t.c_str() + colon + 1, &end, 16);

			if (end && *end == '\0' && addr <= 0xffffffffull && demote(static_cast<std::uint32_t>(addr) & ~127u, true))
			{
				n++;
			}
		}

		if (listed)
		{
			*listed = mine;
		}

		return n;
	}

	// The program's first PUTLLC in CAS16 mode: one SPU demotes the listed lines, the others wait the microseconds that takes
	inline void predemote_once(const std::string& title)
	{
		std::uint32_t state = 0;

		if (g_predemote_state.compare_exchange_strong(state, 1, std::memory_order_acq_rel))
		{
			std::uint32_t listed = 0;
			g_predemoted.store(predemote(title, &listed), std::memory_order_relaxed);
			g_predemote_listed.store(listed, std::memory_order_relaxed);
			g_predemote_state.store(2, std::memory_order_release);
			return;
		}

		while (g_predemote_state.load(std::memory_order_acquire) != 2)
		{
			__builtin_ia32_pause();
		}
	}

	// Why a line was demoted, for the log; why_spurs_line marks the SPU's own SPURS control line (its instance's first two lines)
	enum : std::uint32_t { why_check = 1, why_block = 2, why_moved = 3, why_lock = 4, why_waiter = 5, why_putlluc_block = 6, why_putlluc_moved = 7,
		why_spurs_line = 0x100 };

	inline const char* why_name(std::uint32_t why)
	{
		switch (why & 0xff)
		{
		case why_check: return "the 128-byte check failed";
		case why_block: return "the committed block changed before its CMPXCHG16B";
		case why_moved: return "another block moved in the window or just after the commit";
		case why_lock: return "the check under writer_lock failed";
		case why_waiter: return "an SPU waiting on the line saw its data change while its time did not";
		case why_putlluc_block: return "a PUTLLUC's block changed between its check and its CMPXCHG16B (it took the lock)";
		case why_putlluc_moved: return "another block moved while a PUTLLUC committed";
		default: return "?";
		}
	}

	// The first 32 demotions of a program: the line, the SPU's pc, why, and the blocks that differed from what GETLLAR read. why is
	// written last and is never 0 for an entry.
	struct demotion_event { std::atomic<std::uint32_t> addr{0}, pc{0}, mask{0}, why{0}; };
	inline demotion_event g_demotion_events[32]{};
	inline std::atomic<std::uint32_t> g_demotion_count{0};

	// v3.3 (diagnostic): what changed, beside each logged demotion and window event: the block the SPU was committing (8: not known, as
	// for the waiter or a multi-block commit), the first block that differed, and its 16 bytes as GETLLAR read them ("was") and as they
	// were when it was seen ("now"). Written before the entry's last field (release), read after it (acquire).
	struct change_detail { std::uint32_t commit = 8, block = 8; bool bytes = false; unsigned char was[16]{}, now[16]{}; };
	inline change_detail g_demotion_details[32]{};

	inline void note_change(change_detail& d, std::uint32_t commit, std::uint32_t mask, const void* was_line, const void* now_line)
	{
		d.commit = commit < 8 ? commit : 8;
		d.block = mask & 0xff ? static_cast<std::uint32_t>(std::countr_zero(mask & 0xff)) : 8;
		d.bytes = was_line && now_line && d.block < 8;

		if (d.bytes)
		{
			std::memcpy(d.was, static_cast<const unsigned char*>(was_line) + d.block * 16, 16);
			std::memcpy(d.now, static_cast<const unsigned char*>(now_line) + d.block * 16, 16);
		}
	}

	// " (committing block c); block b was <hex> now <hex>" for the log, or "" without details
	inline std::string change_text(const change_detail& d)
	{
		std::string out;
		char buf[160];

		if (d.commit < 8)
		{
			std::snprintf(buf, sizeof(buf), "; the SPU was committing block %u", d.commit);
			out += buf;
		}

		if (d.bytes)
		{
			std::snprintf(buf, sizeof(buf), "; block %u was ", d.block);
			out += buf;

			for (unsigned i = 0; i < 16; i++)
			{
				std::snprintf(buf, sizeof(buf), "%02x%s", d.was[i], i % 4 == 3 && i < 15 ? " " : "");
				out += buf;
			}

			out += ", now ";

			for (unsigned i = 0; i < 16; i++)
			{
				std::snprintf(buf, sizeof(buf), "%02x%s", d.now[i], i % 4 == 3 && i < 15 ? " " : "");
				out += buf;
			}
		}

		return out;
	}

	inline void note_demotion(std::uint32_t addr, std::uint32_t pc, std::uint32_t why, std::uint32_t mask, std::uint32_t commit = 8, const void* was_line = nullptr,
		const void* now_line = nullptr)
	{
		if (const std::uint32_t i = g_demotion_count.fetch_add(1, std::memory_order_relaxed); i < 32)
		{
			note_change(g_demotion_details[i], commit, mask, was_line, now_line);
			g_demotion_events[i].addr.store(addr, std::memory_order_relaxed);
			g_demotion_events[i].pc.store(pc, std::memory_order_relaxed);
			g_demotion_events[i].mask.store(mask, std::memory_order_relaxed);
			g_demotion_events[i].why.store(why, std::memory_order_release);
		}
	}

	// The [RSV] counters: one block per SPU thread, by its vm::g_range_lock_set slot (0-63), written only by that thread (relaxed load +
	// store: no lock prefix, no emulated TLS), summed racily by the frontend
	enum stat : unsigned
	{
		putllc_same,         // unchanged data written back (accurate mode's check)
		putllc_cas,          // CAS16: committed
		putllc_cas_check,    // CAS16: the check failed (a plain store): the PUTLLC failed
		putllc_cas_block,    // CAS16: the block changed after the check (a plain store): the PUTLLC failed
		putllc_cas_moved,    // CAS16: committed, another block moved in the window or just after
		putllc_demoted,      // CAS16 mode: a one-block change on a demoted line, to the lock
		putllc_global,       // CAS16 mode: a one-block change while a global vm::writer_lock was held, to the lock
		putllc_lock1,        // one block changed, committed under vm::writer_lock (a commit CAS16 could take: Lock mode, a demoted line, ...)
		putllc_lock1_other,  // one block changed, under vm::writer_lock, one CAS16 never takes (a PUTLLUC tried as a PUTLLC, the PPU priority)
		putllc_lockn,        // two or more blocks changed, under vm::writer_lock
		putllc_lock_fail,    //   ... under the lock the line had changed: PUTLLC failed
		putllc_fail_time,    // the reservation time had moved before any lock (or the unchanged write-back failed)
		putllc_fail_busy,    // another writer held the reservation
		putlluc_lock,        // PUTLLUC under vm::writer_lock
		wlock_count,         // vm::writer_lock taken by an SPU commit
		wlock_ticks,         // TSC ticks spent getting it
		wlock_slow,          // ... of which over 100 us
		lines_demoted,       // lines this SPU demoted
		spurs_lines_demoted, // ... its own SPURS control lines (spurs_addr, +0x80)
		put_rsv_line,        // v3.4 PUT Watch: a plain SPU DMA PUT into a demoted line
		put_demoted_line,    // v3.4 PUT Watch: the lock path's failed checks on a demoted line (a plain store came between GETLLAR and the lock)
		putlluc_one,         // v3.7 PUTLLUC Watch: of putlluc_lock, the PUTLLUCs that changed one block
		putlluc_waited,      // v3.7 PUTLLUC Watch: of putlluc_lock, the ones whose line changed while they waited for writer_lock (a plain store)
		putlluc_cas,         // v3.7 PUTLLUC CAS16: committed by CMPXCHG16B
		putlluc_cas_block,   // v3.7 PUTLLUC CAS16: the block changed between the check and the CMPXCHG16B (a plain store): to the lock, demoted
		putlluc_cas_moved,   // v3.7 PUTLLUC CAS16: committed, another block changed after the check (a plain store): demoted
		putlluc_demoted,     // v3.7 PUTLLUC CAS16 on: a PUTLLUC on a demoted line, to the lock
		putlluc_global,      // v3.7 PUTLLUC CAS16 on: a PUTLLUC while a global vm::writer_lock was held, to the lock
		stat_count
	};

	struct alignas(128) slot
	{
		std::atomic<std::uint64_t> v[stat_count]{};
		std::atomic<std::uint64_t> wlock_max{}; // the longest writer_lock wait, TSC ticks
	};

	inline slot g_stats[64]{};

	inline void count(unsigned index, stat s, std::uint64_t n = 1)
	{
		std::atomic<std::uint64_t>& c = g_stats[index & 63].v[s];
		c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
	}

	// One writer_lock wait of `ticks` (tsc_hz 0 when unknown: nothing then counts as slow)
	inline void count_wlock(unsigned index, std::uint64_t ticks, std::uint64_t tsc_hz)
	{
		slot& s = g_stats[index & 63];
		count(index, wlock_count);
		count(index, wlock_ticks, ticks);

		if (tsc_hz && ticks * 10000 > tsc_hz)
		{
			count(index, wlock_slow);
		}

		if (ticks > s.wlock_max.load(std::memory_order_relaxed))
		{
			s.wlock_max.store(ticks, std::memory_order_relaxed);
		}
	}

	// The first 16 "another block moved" events of a program, for the frontend's log: the line, the SPU's pc, the committed block and
	// the blocks that moved. mask is written last and is never 0 for an event.
	struct window_event { std::atomic<std::uint32_t> addr{0}, pc{0}, block{0}, mask{0}; };
	inline window_event g_window_events[16]{};
	inline std::atomic<std::uint32_t> g_window_count{0};
	inline change_detail g_window_details[16]{};

	inline void note_window(std::uint32_t addr, std::uint32_t pc, std::uint32_t block, std::uint32_t mask, const void* was_line = nullptr, const void* now_line = nullptr)
	{
		if (const std::uint32_t i = g_window_count.fetch_add(1, std::memory_order_relaxed); i < 16)
		{
			note_change(g_window_details[i], block, mask, was_line, now_line);
			g_window_events[i].addr.store(addr, std::memory_order_relaxed);
			g_window_events[i].pc.store(pc, std::memory_order_relaxed);
			g_window_events[i].block.store(block, std::memory_order_relaxed);
			g_window_events[i].mask.store(mask, std::memory_order_release);
		}
	}

	// v3.3 PUT Watch: plain SPU DMA PUTs into a line the reservations use, by line and SPU pc: the first 32 pairs, each with the offset and
	// size of its first PUT, a count, and how many came while the line was demoted. addr is written last (| 1: a used entry is never 0).
	// Two SPUs adding the same new pair at once can make two entries; that only splits a count.
	struct put_event { std::atomic<std::uint32_t> addr{0}, pc{0}, off_size{0}, count{0}, demoted{0}; };
	inline put_event g_put_events[32]{};
	inline std::atomic<std::uint32_t> g_put_count{0}; // entries claimed (past 32: pairs that found no entry)
	inline std::atomic<std::uint64_t> g_put_total{0}, g_put_unlisted{0};

	// v3.4: the lock path's failed checks on demoted lines, the first 32 with what changed (the plain stores' pattern)
	struct lockfail_event { std::atomic<std::uint32_t> addr{0}, pc{0}; change_detail d{}; };
	inline lockfail_event g_lockfail_events[32]{};
	inline std::atomic<std::uint32_t> g_lockfail_count{0};

	inline void note_lockfail(std::uint32_t addr, std::uint32_t pc, std::uint32_t mask, std::uint32_t commit, const void* was_line, const void* now_line)
	{
		if (const std::uint32_t i = g_lockfail_count.fetch_add(1, std::memory_order_relaxed); i < 32)
		{
			note_change(g_lockfail_events[i].d, commit, mask, was_line, now_line);
			g_lockfail_events[i].pc.store(pc, std::memory_order_relaxed);
			g_lockfail_events[i].addr.store(addr | 1, std::memory_order_release);
		}
	}

	inline void note_put(std::uint32_t addr, std::uint32_t pc, std::uint32_t offset, std::uint32_t size, bool demoted_line)
	{
		g_put_total.fetch_add(1, std::memory_order_relaxed);
		const std::uint32_t n = std::min<std::uint32_t>(g_put_count.load(std::memory_order_relaxed), 32);

		for (std::uint32_t i = 0; i < n; i++)
		{
			put_event& e = g_put_events[i];

			if (e.addr.load(std::memory_order_acquire) == (addr | 1) && e.pc.load(std::memory_order_relaxed) == pc)
			{
				e.count.fetch_add(1, std::memory_order_relaxed);

				if (demoted_line)
				{
					e.demoted.fetch_add(1, std::memory_order_relaxed);
				}

				return;
			}
		}

		if (const std::uint32_t i = g_put_count.fetch_add(1, std::memory_order_relaxed); i < 32)
		{
			put_event& e = g_put_events[i];
			e.pc.store(pc, std::memory_order_relaxed);
			e.off_size.store(offset << 16 | (size & 0xffff), std::memory_order_relaxed);
			e.count.store(1, std::memory_order_relaxed);
			e.demoted.store(demoted_line ? 1 : 0, std::memory_order_relaxed);
			e.addr.store(addr | 1, std::memory_order_release);
		}
		else
		{
			g_put_unlisted.fetch_add(1, std::memory_order_relaxed);
		}
	}

	// v3.7 PUTLLUC Watch: per SPU slot (vm::g_range_lock_set), the first 16 (line, SPU pc) pairs of its PUTLLUCs under vm::writer_lock, with
	// how many changed one block, the blocks they changed and how many met a plain store while waiting; later pairs only count in other.
	// Written only by the slot's SPU thread (relaxed load + store, n last), read by the frontend at the end of a program.
	struct putlluc_site
	{
		std::atomic<std::uint32_t> addr{0}, pc{0}, blocks{0}, flags{0}; // flags: 1 the SPU's SPURS control line, 2 demoted when last seen
		std::atomic<std::uint64_t> n{0}, one{0}, waited{0};
	};

	struct alignas(128) putlluc_slot
	{
		putlluc_site e[16]{};
		std::atomic<std::uint64_t> other{0};
	};

	inline putlluc_slot g_putlluc_sites[64]{};

	inline void add1(std::atomic<std::uint64_t>& c) { c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }

	inline void note_putlluc(unsigned index, std::uint32_t addr, std::uint32_t pc, std::uint32_t mask, bool waited, std::uint32_t flags)
	{
		putlluc_slot& s = g_putlluc_sites[index & 63];

		for (putlluc_site& e : s.e)
		{
			const std::uint64_t n = e.n.load(std::memory_order_relaxed);

			if (n && (e.addr.load(std::memory_order_relaxed) != addr || e.pc.load(std::memory_order_relaxed) != pc))
			{
				continue;
			}

			if (!n)
			{
				e.addr.store(addr, std::memory_order_relaxed);
				e.pc.store(pc, std::memory_order_relaxed);
				e.blocks.store(0, std::memory_order_relaxed);
				e.one.store(0, std::memory_order_relaxed);
				e.waited.store(0, std::memory_order_relaxed);
			}

			e.blocks.store(e.blocks.load(std::memory_order_relaxed) | (mask & 0xff), std::memory_order_relaxed);
			e.flags.store(flags, std::memory_order_relaxed);

			if (mask && !(mask & (mask - 1)))
			{
				add1(e.one);
			}

			if (waited)
			{
				add1(e.waited);
			}

			e.n.store(n + 1, std::memory_order_release);
			return;
		}

		add1(s.other);
	}

	struct totals { std::uint64_t v[stat_count]{}; std::uint64_t wlock_max = 0; };

	inline totals sum()
	{
		totals t;

		for (const slot& s : g_stats)
		{
			for (unsigned i = 0; i < stat_count; i++)
			{
				t.v[i] += s.v[i].load(std::memory_order_relaxed);
			}

			if (const std::uint64_t m = s.wlock_max.load(std::memory_order_relaxed); m > t.wlock_max)
			{
				t.wlock_max = m;
			}
		}

		return t;
	}

	// Between two sums: rates per second for the frequent things, counts for the rare ones. "Can take" is the share of changing PUTLLCs
	// CAS16 could take off vm::writer_lock if no line were demoted; "took" is the share it did take.
	inline std::string text(const totals& a, const totals& b, double seconds, double tsc_hz)
	{
		const auto n = [&](stat s) { return static_cast<double>(b.v[s] - a.v[s]); };
		const auto r = [&](stat s) { return seconds > 0 ? n(s) / seconds : 0.0; };
		const double cas = n(putllc_cas) + n(putllc_cas_check) + n(putllc_cas_block) + n(putllc_cas_moved);
		const double all = cas + n(putllc_lock1) + n(putllc_lock1_other) + n(putllc_lockn);
		const double lock_commits = n(putllc_lock1) + n(putllc_lock1_other) + n(putllc_lockn) + n(putlluc_lock); // one SPU writer_lock each
		const double timed = n(wlock_count); // the waits timed (only while "SPU Reservation Stats Seconds" is set)
		const double us = tsc_hz > 0 ? 1e6 / tsc_hz : 0.0;
		char waits[192];
		char puts[160] = "";

		if (n(put_rsv_line) || n(put_demoted_line))
		{
			// short: the console log cuts lines past about 1 KiB
			std::snprintf(puts, sizeof(puts), ". PUTs %.0f/s, lock fails %.0f/s on demoted lines", r(put_rsv_line), r(put_demoted_line));
		}

		if (timed > 0)
		{
			std::snprintf(waits, sizeof(waits), "%.2f us each, %.1f ms/s, longest %.0f us so far in this program", n(wlock_ticks) / timed * us,
				seconds > 0 ? n(wlock_ticks) * us / 1e3 / seconds * (lock_commits / timed) : 0.0, static_cast<double>(b.wlock_max) * us);
		}
		else
		{
			std::snprintf(waits, sizeof(waits), "waits not timed (SPU Reservation Stats Seconds 0)");
		}

		char buf[1536];
		std::snprintf(buf, sizeof(buf), "%s, %.0f s. PUTLLC/s: unchanged %.0f; CAS16 %.0f; lock one-block %.0f (CAS16 never takes %.0f of them), multi-block %.0f; "
			"failed: before any lock (time %.0f, busy %.0f), under the lock %.0f. PUTLLUC/s %.0f. writer_lock %.0f/s, %s. "
			"Counts in these %.0f s: CAS16 failed check %.0f, failed block %.0f, another block moved %.0f; to the lock on a demoted line %.0f, during a global "
			"lock %.0f; writer_lock waits over 100 us %.0f; lines demoted %.0f (SPURS control lines %.0f). Demotion table evictions this program %u. "
			"Share of changing PUTLLCs CAS16 can take %.0f%%, took %.0f%%%s",
			mode_name(g_switches.mode.load(std::memory_order_relaxed)), seconds, r(putllc_same), r(putllc_cas) + r(putllc_cas_moved), r(putllc_lock1) + r(putllc_lock1_other),
			r(putllc_lock1_other), r(putllc_lockn), r(putllc_fail_time), r(putllc_fail_busy), r(putllc_lock_fail), r(putlluc_lock) + r(putlluc_cas) + r(putlluc_cas_moved),
			seconds > 0 ? lock_commits / seconds : 0.0, waits, seconds,
			n(putllc_cas_check), n(putllc_cas_block), n(putllc_cas_moved), n(putllc_demoted), n(putllc_global), n(wlock_slow),
			n(lines_demoted) + n(spurs_lines_demoted), n(spurs_lines_demoted), g_demote_evictions.load(std::memory_order_relaxed),
			all > 0 ? (cas + n(putllc_lock1)) * 100 / all : 0.0, all > 0 ? cas * 100 / all : 0.0, puts);
		return buf;
	}

	// v3.7: the PUTLLUC line beside the [RSV] line, between two sums (empty while neither "SPU Reservation PUTLLUC CAS16" nor its Watch
	// counted anything); its own line: the console log cuts lines past about 1 KiB
	inline std::string putlluc_text(const totals& a, const totals& b, double seconds)
	{
		const auto n = [&](stat s) { return static_cast<double>(b.v[s] - a.v[s]); };
		const auto r = [&](stat s) { return seconds > 0 ? n(s) / seconds : 0.0; };

		const bool watch_on = g_switches.putlluc_watch.load(std::memory_order_relaxed);

		if (!(n(putlluc_one) + n(putlluc_waited) + n(putlluc_cas) + n(putlluc_cas_block) + n(putlluc_cas_moved) + n(putlluc_demoted) + n(putlluc_global)) &&
			!(watch_on && n(putlluc_lock)))
		{
			return {};
		}

		char watch[160] = "";

		if (watch_on)
		{
			std::snprintf(watch, sizeof(watch), " (one block %.0f, %.0f%% of them; a plain store while waiting %.0f)", r(putlluc_one),
				n(putlluc_lock) > 0 ? n(putlluc_one) * 100 / n(putlluc_lock) : 0.0, r(putlluc_waited));
		}

		char buf[512];
		std::snprintf(buf, sizeof(buf), "PUTLLUC/s: CAS16 %.0f, under writer_lock %.0f%s. Counts in these %.0f s: CAS16 block changed %.0f, another block moved %.0f; "
			"to the lock on a demoted line %.0f, during a global lock %.0f", r(putlluc_cas) + r(putlluc_cas_moved), r(putlluc_lock), watch, seconds, n(putlluc_cas_block),
			n(putlluc_cas_moved), n(putlluc_demoted), n(putlluc_global));
		return buf;
	}

	// The frontend's [RSV] lines (one thread: ps5_main.cpp's game loop, its steps and test modes)
	struct reporter
	{
		totals start{}, last{};
		std::uint64_t start_tsc = 0, last_tsc = 0;
		std::uint32_t events_printed = 0, demotions_printed = 0;
		bool switched = false; // the mode changed during this program
		bool hle_printed = false, lock_lines_printed = false; // v3.5: the per-game lists' lines, once each
		std::string putlluc_line; // v3.7: the PUTLLUC line of the last poll() or finish() that returned one (empty: none)

		// The line since the last one once "SPU Reservation Stats Seconds" have passed, or now with force (a switch, the end); empty when
		// nothing was counted. A program's first call only starts the count.
		std::string poll(std::uint64_t tsc, double tsc_hz, bool force, const char* label)
		{
			putlluc_line.clear();

			if (!last_tsc)
			{
				start = last = sum();
				start_tsc = last_tsc = tsc;
				return {};
			}

			const double seconds = static_cast<double>(tsc - last_tsc) / tsc_hz;
			const std::uint32_t every = g_switches.report_seconds.load(std::memory_order_relaxed);

			if (!force && (!every || seconds < every))
			{
				return {};
			}

			const totals now = sum();
			std::string out = std::memcmp(&now, &last, sizeof(now)) ? std::string(label) + " " + text(last, now, seconds, tsc_hz) : std::string();
			const std::string pl = out.empty() ? std::string() : putlluc_text(last, now, seconds);
			putlluc_line = pl.empty() ? pl : std::string(label) + " " + pl;
			last = now;
			last_tsc = tsc;
			return out;
		}

		// The "another block moved" events not logged yet, a line each
		std::string events()
		{
			std::string out;
			const std::uint32_t n = g_window_count.load(std::memory_order_relaxed);

			for (; events_printed < n && events_printed < 16; events_printed++)
			{
				const window_event& e = g_window_events[events_printed];
				const std::uint32_t mask = e.mask.load(std::memory_order_acquire);

				if (!mask)
				{
					break; // still being written
				}

				char buf[256];
				const std::uint32_t block = e.block.load(std::memory_order_relaxed); // | 0x10: a PUTLLUC's (v3.7)
				std::snprintf(buf, sizeof(buf), "%sanother block moved %u of %u: line 0x%08x, SPU pc 0x%05x, %scommitted block %u, moved blocks 0x%02x (the line is "
					"demoted)", out.empty() ? "" : "\n", events_printed + 1, n, e.addr.load(std::memory_order_relaxed), e.pc.load(std::memory_order_relaxed),
					block & 0x10 ? "a PUTLLUC, " : "", block & 7, mask);
				out += buf;

				if (const change_detail& d = g_window_details[events_printed]; d.bytes)
				{
					change_detail shown = d;
					shown.commit = 8; // the line already names the committed block
					out += change_text(shown);
				}
			}

			return out;
		}

		// The demotions not logged yet, a line each (first, once: what the per-game lists did)
		std::string demotions()
		{
			std::string out;
			const std::uint32_t n = g_demotion_count.load(std::memory_order_relaxed);

			if (!hle_printed && g_spurs_hle_active.load(std::memory_order_relaxed))
			{
				out += "this game: cellSpurs' plain-store functions run as RPCS3's own (SPU Reservation SPURS HLE Titles)";
				hle_printed = true;
			}

			if (!lock_lines_printed && g_predemote_state.load(std::memory_order_acquire) == 2)
			{
				lock_lines_printed = true;

				if (const std::uint32_t listed = g_predemote_listed.load(std::memory_order_relaxed))
				{
					char buf[192];
					std::snprintf(buf, sizeof(buf), "%sthis game: %u line(s) demoted from the start (SPU Reservation Lock Lines: %u entr%s for it%s)",
						out.empty() ? "" : "\n", g_predemoted.load(std::memory_order_relaxed), listed, listed == 1 ? "y" : "ies",
						g_predemoted.load(std::memory_order_relaxed) ? "" : ", none valid: <TITLE>:<hex address>");
					out += buf;
				}
			}

			for (; demotions_printed < n && demotions_printed < 32; demotions_printed++)
			{
				const demotion_event& e = g_demotion_events[demotions_printed];
				const std::uint32_t why = e.why.load(std::memory_order_acquire);

				if (!why)
				{
					break; // still being written
				}

				char buf[352];
				std::snprintf(buf, sizeof(buf), "%sline demoted %u of %u: line 0x%08x%s, SPU pc 0x%05x, %s 0x%02x: %s",
					out.empty() ? "" : "\n", demotions_printed + 1, n, e.addr.load(std::memory_order_relaxed), why & why_spurs_line ? " (the SPU's SPURS control line)" : "",
					e.pc.load(std::memory_order_relaxed), (why & 0xff) == why_putlluc_block || (why & 0xff) == why_putlluc_moved ? "blocks a PUTLLUC saw change" :
					"blocks that differed from GETLLAR's copy",
					e.mask.load(std::memory_order_relaxed), why_name(why));
				out += buf;
				out += change_text(g_demotion_details[demotions_printed]);
			}

			return out;
		}

		// The whole program's line (by the mode at the end; "switched" when the mode changed during the program)
		std::string finish(std::uint64_t tsc, double tsc_hz)
		{
			const totals now = sum();
			std::string out = last_tsc && std::memcmp(&now, &start, sizeof(now)) ? std::string(switched ? "the whole run (the mode was switched during it): " : "the whole run: ") +
				text(start, now, static_cast<double>(tsc - start_tsc) / tsc_hz, tsc_hz) : std::string();
			const std::string pl = out.empty() ? std::string() : putlluc_text(start, now, static_cast<double>(tsc - start_tsc) / tsc_hz);
			putlluc_line = pl.empty() ? pl : std::string(switched ? "the whole run (the mode was switched during it): " : "the whole run: ") + pl;
			last_tsc = 0;
			return out;
		}

		// v3.4 PUT Watch: the totals, the pairs seen (a line each with their counts) and the lock path's failed checks on demoted lines (at
		// the end of a program)
		std::string put_summary()
		{
			std::string out;
			const std::uint32_t n = g_put_count.load(std::memory_order_relaxed);

			if (g_switches.put_watch.load(std::memory_order_relaxed))
			{
				const totals t = sum();
				char head[256];
				std::snprintf(head, sizeof(head), "PUT Watch totals: %llu plain SPU DMA PUT(s) into demoted lines (%llu not listed below), %llu failed check(s) under "
					"the lock on demoted lines", static_cast<unsigned long long>(g_put_total.load(std::memory_order_relaxed)),
					static_cast<unsigned long long>(g_put_unlisted.load(std::memory_order_relaxed)), static_cast<unsigned long long>(t.v[put_demoted_line]));
				out += head;
			}

			for (std::uint32_t i = 0; i < n && i < 32; i++)
			{
				const put_event& e = g_put_events[i];
				const std::uint32_t addr = e.addr.load(std::memory_order_acquire);

				if (!addr)
				{
					continue; // still being written
				}

				const std::uint32_t os = e.off_size.load(std::memory_order_relaxed);
				char buf[256];
				std::snprintf(buf, sizeof(buf), "%sPUT Watch %u of %u: line 0x%08x, SPU pc 0x%05x, first PUT at offset 0x%02x size 0x%x; %u PUT(s), %u while the line was "
					"demoted", out.empty() ? "" : "\n", i + 1, std::min<std::uint32_t>(n, 32), addr & ~1u, e.pc.load(std::memory_order_relaxed), os >> 16, os & 0xffff,
					e.count.load(std::memory_order_relaxed), e.demoted.load(std::memory_order_relaxed));
				out += buf;
			}

			const std::uint32_t f = g_lockfail_count.load(std::memory_order_relaxed);

			for (std::uint32_t i = 0; i < f && i < 32; i++)
			{
				const lockfail_event& e = g_lockfail_events[i];
				const std::uint32_t addr = e.addr.load(std::memory_order_acquire);

				if (!addr)
				{
					continue;
				}

				char buf[160];
				std::snprintf(buf, sizeof(buf), "%sfailed check under the lock %u of %u: line 0x%08x, SPU pc 0x%05x", out.empty() ? "" : "\n", i + 1, f, addr & ~1u,
					e.pc.load(std::memory_order_relaxed));
				out += buf;
				out += change_text(e.d);
			}

			return out;
		}

		// v3.7 PUTLLUC Watch: the totals and the busiest (line, SPU pc) pairs of the PUTLLUCs under writer_lock, a line each (at the end of
		// a program)
		std::string putlluc_summary()
		{
			if (!g_switches.putlluc_watch.load(std::memory_order_relaxed))
			{
				return {};
			}

			struct row { std::uint32_t addr, pc, blocks, flags; std::uint64_t n, one, waited; };
			std::vector<row> rows;
			std::uint64_t other = 0;

			for (const putlluc_slot& s : g_putlluc_sites)
			{
				other += s.other.load(std::memory_order_relaxed);

				for (const putlluc_site& e : s.e)
				{
					const std::uint64_t n = e.n.load(std::memory_order_acquire);

					if (!n)
					{
						continue;
					}

					const std::uint32_t addr = e.addr.load(std::memory_order_relaxed), pc = e.pc.load(std::memory_order_relaxed);
					auto it = std::find_if(rows.begin(), rows.end(), [&](const row& x) { return x.addr == addr && x.pc == pc; });

					if (it == rows.end())
					{
						rows.push_back(row{addr, pc, 0, 0, 0, 0, 0});
						it = rows.end() - 1;
					}

					it->n += n;
					it->one += e.one.load(std::memory_order_relaxed);
					it->waited += e.waited.load(std::memory_order_relaxed);
					it->blocks |= e.blocks.load(std::memory_order_relaxed);
					it->flags |= e.flags.load(std::memory_order_relaxed);
				}
			}

			std::stable_sort(rows.begin(), rows.end(), [](const row& x, const row& y) { return x.n > y.n; });
			std::uint64_t listed = 0, one = 0, waited = 0;

			for (const row& x : rows)
			{
				listed += x.n;
				one += x.one;
				waited += x.waited;
			}

			char buf[320];
			std::snprintf(buf, sizeof(buf), "PUTLLUC Watch totals: %llu under writer_lock in the site tables (%llu more not listed), %llu (%.0f%%) changed one block, %llu met "
				"a plain store while waiting; %zu (line, SPU pc) pairs", static_cast<unsigned long long>(listed), static_cast<unsigned long long>(other),
				static_cast<unsigned long long>(one), listed ? static_cast<double>(one) * 100 / static_cast<double>(listed) : 0.0, static_cast<unsigned long long>(waited),
				rows.size());
			std::string out = buf;

			for (std::size_t i = 0; i < rows.size() && i < 16; i++)
			{
				const row& x = rows[i];
				std::snprintf(buf, sizeof(buf), "\nPUTLLUC site %zu of %zu: line 0x%08x%s%s, SPU pc 0x%05x: %llu (%.0f%% one block), blocks changed 0x%02x, %llu met a plain "
					"store while waiting", i + 1, rows.size(), x.addr, x.flags & 1 ? " (the SPU's SPURS control line)" : "", x.flags & 2 ? " (demoted)" : "", x.pc,
					static_cast<unsigned long long>(x.n), static_cast<double>(x.one) * 100 / static_cast<double>(x.n), x.blocks, static_cast<unsigned long long>(x.waited));
				out += buf;
			}

			return out;
		}

		// Before a program starts (no SPU thread runs): new events, demotions and longest waits
		void reset()
		{
			for (put_event& e : g_put_events)
			{
				e.addr.store(0, std::memory_order_relaxed);
			}

			for (lockfail_event& e : g_lockfail_events)
			{
				e.addr.store(0, std::memory_order_relaxed);
			}

			for (putlluc_slot& s : g_putlluc_sites)
			{
				for (putlluc_site& e : s.e)
				{
					e.n.store(0, std::memory_order_relaxed);
				}

				s.other.store(0, std::memory_order_relaxed);
			}

			putlluc_line.clear();

			g_predemote_state.store(0, std::memory_order_relaxed);
			g_predemoted.store(0, std::memory_order_relaxed);
			g_predemote_listed.store(0, std::memory_order_relaxed);
			hle_printed = false;
			lock_lines_printed = false;
			g_put_count.store(0, std::memory_order_relaxed);
			g_put_total.store(0, std::memory_order_relaxed);
			g_put_unlisted.store(0, std::memory_order_relaxed);
			g_lockfail_count.store(0, std::memory_order_relaxed);

			for (window_event& e : g_window_events)
			{
				e.mask.store(0, std::memory_order_relaxed);
			}

			for (demotion_event& e : g_demotion_events)
			{
				e.why.store(0, std::memory_order_relaxed);
			}

			for (std::atomic<std::uint32_t>& d : g_demoted)
			{
				d.store(0, std::memory_order_relaxed);
			}

			for (slot& s : g_stats)
			{
				s.wlock_max.store(0, std::memory_order_relaxed);
			}

			g_window_count.store(0, std::memory_order_relaxed);
			g_demotion_count.store(0, std::memory_order_relaxed);
			g_demote_evictions.store(0, std::memory_order_relaxed);
			events_printed = 0;
			demotions_printed = 0;
			switched = false;
			last_tsc = 0;
		}
	};
}
