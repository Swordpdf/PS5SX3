// RPCS3-PS5 (PS5SX3 TB19.2, AI-assisted): God of War: Ascension's "PPU Trap" debug log (C-PPU-TRAP, "MoveLocalMemory dst offset error").
//
// Off unless the flag file <root>/flags/gowadebug is there (any content; or the options of ps5_gowa_debug_core.h) when a God of War:
// Ascension title boots (ps5_emu_fixups.cpp calls start()). Then <root>/logs/gowa-debug.txt (the run before's kept as gowa-debug-prev.txt)
// gets, with times from the boot:
//   - every game file the game opens and closes (sys_fs.cpp), and every TTY line (sys_tty.cpp);
//   - cellGcm's local-memory calls: tiles, Z-cull, display buffers, IO maps, cellGcmMapLocalMemory, the GCM init, sys_rsx memory;
//   - RSX transfers (NV0039 copies, NV3089 blits: RSX/NV47/HW): per second by direction (main/local), every local-to-local move, and
//     every transfer for `window` s after HECA275IGC is opened;
//   - when HECA275IGC is opened and at the trap: a summary (tiles, Z-cull, display buffers, which MiB of local memory transfers wrote,
//     the GCM labels, FIFO get/put, totals) and the words around each place in main memory that holds 0x0F900000 or 0xCF900000 (the
//     heap's limit, which the game's check loads from *(r28+8)); those places, and heap=, are snapshotted every snapms in the window;
//   - at a PPU trap (PPUThread.cpp's ppu_trap): the thread's registers, the code around the trap, the call stack, the stack's words,
//     the memory r3-r12 and r24-r31 point to (r28's struct bigger, and the pointers in it), the summary, and the last 8192 events.
// The file stops at its cap (16 MiB; each kind of line has a share, the trap dump at least 2 MiB).
//
// With the flag off, each hook is one relaxed load of a bool that is false (on()).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/platform/ps5_gowa_debug_core.h"

#include <atomic>
#include <cstdint>
#include <string_view>

class ppu_thread;

namespace ps5::gowa_debug
{
	inline std::atomic<bool> g_on{false};

	inline bool on()
	{
		return g_on.load(std::memory_order_relaxed);
	}

	// At each boot, once the title ID is known (before the game's threads run): on for God of War: Ascension with the flag file.
	void start(std::string_view title_id);

	// At the emulator's stop (Emu/System.cpp, the game's threads gone): the totals, and the file closed.
	void stop();

	void on_event(ev kind, std::uint32_t a, std::uint32_t b = 0, std::uint32_t c = 0, std::uint32_t d = 0);
	void on_transfer(ev kind, std::uint32_t src, std::uint32_t src_len, std::uint32_t dst, std::uint32_t dst_len);
	void on_fs_open(ppu_thread& ppu, std::string_view vpath, std::uint32_t fd, std::int32_t flags);
	void on_fs_close(std::uint32_t fd);
	void on_tty(ppu_thread& ppu, std::string_view text);
	void on_ppu_trap(ppu_thread& ppu);
}
