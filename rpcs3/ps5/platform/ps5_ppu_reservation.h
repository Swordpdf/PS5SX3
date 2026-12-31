// PS5SX3 TB19: the reservation time a PPU lwarx/ldarx starts from after the PPU's own successful stwcx./stdcx. on the same 128-byte line
// (tools/ps5/tests/test-ppu-reservation-ps5.sh).
//
// Upstream RPCS3 #16907 (Metal Gear Solid 4, 2025-03) "caches" the reservation of a successful conditional store: the next lwarx/ldarx on
// the same line keeps the PPU's reservation time instead of reading the line's. As merged (and as cfe1eca18 left it) the time it keeps is
// the one from BEFORE that store, while the store itself moved the line's time on by 128. So the next conditional store on the line always
// fails, once, whatever any other thread did. cellSpursAddUrgentCommand (libsre, LLE) walks the job chain's 4 urgent-command slots with
// one lwarx/stdcx. pair a slot, stores every slot back and starts over from slot 0 on any failure: with the forced failure it can never get
// past a full slot 0. The queue is one command deep, and while slot 0 waits for the SPU the PPU stores to the line without a pause, which
// breaks every reservation the job chain's SPU takes on it to pop the command. Sportsfriends (NPEB01996/NPUB31524) never gets past its
// first frame on the PS5: its main thread spins in cellSpursAddUrgentCommand (ppu_ldarx at the top of the stack, ~1000 ms a second) and
// CellSpursKernel0 in spu_thread::get_ch_value (~990 ms) for minutes. Upstream #17787 (Fallout 3/New Vegas lose half their frame rate
// since #16907) is the same forced failure.
//
// What the cache is for stays: the 4 slot operations act as one transaction. The time kept is the one the PPU's own store left on the line
// (rtime + 128, every successful path moves it by exactly 128), so the next conditional store succeeds when no other thread or SPU stored
// to the line in between and fails when one did: an SPU pop between two slot operations still restarts the walk from slot 0, as #16907
// meant. A lwarx/ldarx on another line drops the cache, so a time from one line is never used on another. Not tested on MGS4 (BLUS30109
// and the other releases; #6514 was its freeze): watch its reports.
//
// Not for ever, though: Star Wars: The Force Unleashed II has a loop that needs a store to fail. Its thread that tells PSN what the player
// does swaps two message buffers with "lwarx; xori 1; stwcx." and goes round again after a store that succeeded, while it holds the lock
// main_thread needs for the next message. With the time kept as above every store succeeds, so it goes round until another thread's store
// happens to move the line's time, or for good. Of 75 starts in the reports of 1.0 that lasted long enough to tell, 47 froze, in 27 the
// loading film never ended and one went on (27 consoles); 32 of the 33 freeze reports name this thread as the owner of the lock. How often
// it goes round is chance: the first message came from buffer 0 in 20 starts and from buffer 1 in 18, the second one from the same buffer
// again in 17 of 33. (The branch after the stwcx. is not in these reports. But samples right after a successful store are, and in all 43
// stall lines the thread's last state check was at the start of this one block, so nothing else takes part in the loop. The log line of
// ppu_lose_reservation in PPUThread.cpp shows the branch.)
//
// So a reservation counts as lost after own_stores_max successful stores in a row to one word by one thread, with no other reservation in
// between: it keeps the time from before the last store, as upstream does every time, and the next conditional store fails, once. The
// architecture lets a conditional store fail at any time, so a program has to cope with it. What ends the loop on a PS3 is not known: in
// upstream's closed PR #20070 a console lost none of 100000 pairs of ldarx/stdcx. on one doubleword, 1 of 100000 on two doublewords of a
// line, and 9 with two more instructions in between. The number is odd, so that the loop above leaves its buffers swapped, and small
// enough for nobody to notice (about half a millisecond on a PC). (AI-assisted)
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace ps5::ppu_reservation
{
	// The line's time after the PPU's own successful conditional store that started from rtime (the line was locked from rtime on).
	constexpr std::uint64_t time_after_own_store(std::uint64_t rtime)
	{
		return rtime + 128;
	}

	// A lwarx/ldarx at addr that may keep the time of the PPU's last successful conditional store (cached_addr: its address, 0 for none).
	constexpr bool keeps_own_store_time(std::uint32_t addr, std::uint32_t cached_addr)
	{
		return cached_addr != 0 && (addr & ~127u) == (cached_addr & ~127u);
	}

	// So many of a thread's conditional stores in a row may succeed on one word before its next reservation there counts as lost.
	constexpr std::uint32_t own_stores_max = 10'001;

	// The thread's successful conditional stores in a row to the word at addr, with the one that just succeeded (cached_addr as above: the
	// address of the one before it; before: the number up to that one).
	constexpr std::uint32_t own_stores_in_a_row(std::uint32_t addr, std::uint32_t cached_addr, std::uint32_t before)
	{
		return addr == cached_addr ? before + 1 : 1;
	}

	// A lwarx/ldarx that keeps the time of the PPU's own store: does its reservation count as lost instead?
	constexpr bool counts_as_lost(std::uint32_t own_stores)
	{
		return own_stores >= own_stores_max;
	}

	// The time it keeps then: the one from before that store. The line's time is past it for good, so the next conditional store fails.
	constexpr std::uint64_t time_when_lost(std::uint64_t rtime)
	{
		return rtime - 128;
	}
}
