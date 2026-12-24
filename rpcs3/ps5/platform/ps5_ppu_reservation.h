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
}
