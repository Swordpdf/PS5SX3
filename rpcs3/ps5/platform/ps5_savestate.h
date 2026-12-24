// RPCS3-PS5 (PS5SX3 TB12): the home menu's savestates that go on with the game, booted by the frontend.
//
// RPCS3's home menu continues a game after "Save Emulation State" with Emu.Restart() (the state's file booted in place, from the task that
// ends the stop), and boots "Reload Last Emulation State" with BootGame() from the menu's task. On the console that skipped what the
// frontend does around each boot (ps5_main.cpp's run_program: the game's settings and patches, the title ID a game outside dev_hdd0 needs,
// the session log, the end of the last renderer's), and the frontend's loop, which ends a game when the emulator has stopped, saw the stop
// that comes before the restart as the game's end. TB11.1's tester: the process ended about a second into the restart, while the new
// renderer started, with nothing in the logs. Here the menu stops the game, and the frontend boots the state's file the way it boots any
// game when it sees the stop: a state that cannot be booted is the shelf's "The game did not start" with RPCS3's reason, not a title
// that is gone.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <functional>
#include <string>

namespace fs
{
	class file;
}

namespace utils
{
	struct serial;
}

namespace ps5::savestate
{
	// "Save Emulation State" when the game goes on afterwards (Savestate: Suspend Emulation Savestate Mode off). Saves the state (RPCS3's
	// own Emu.Kill(false, true): a state RPCS3 cannot take leaves the game running, with its message), and once it is written the frontend
	// boots it (take_next_boot()); a save that failed while it was written ends the game, with a notification. On the main thread.
	void save_and_continue();

	// "Reload Last Emulation State" and the older ones (index 1 is the newest): stops the game, and the frontend boots that state's file.
	// False when there is no such file (the game goes on). On the main thread.
	bool reload(u32 index);

	// PS5SX3 TB13.1: why the savestate being written failed (Emulator::Kill), for the notification save_and_continue() shows. Any thread.
	void note_failure(std::string why);

	// PS5SX3: the memory a savestate's capture may take (ps5/platform/ps5_savestate_memory.h). Before the game is stopped: false when the
	// console has too little free memory to try (the [SAVE] log and a notification say so; the game goes on). Any thread.
	bool enough_memory_to_save();

	// The capture's writer for `ar` (an empty serial): RPCS3's zstd writer into `file`, held to what the console's free memory allows now,
	// and the memory of the state's first chunk (the writer reserves each next one). minimal: one compressing thread and one chunk in
	// flight, for a second try after a capture that ran out of memory anyway. The plan goes to the [SAVE] log.
	void set_state_writer(utils::serial& ar, const fs::file& file, bool minimal);

	// One try of the state's capture (Emulator::Kill's, which writes `ar` and finalizes its writer): true when it ended and the writer
	// has the whole state. False, with `why`, when a std::bad_alloc came out of it or the writer could not have memory (is_valid()); the
	// try's writer threads have ended then. The exception is caught here: this file is built with exceptions, RPCS3 without (the frames
	// in between are unwound without their destructors: their small buffers and a file or folder handle stay, until the title ends).
	bool try_capture(const std::function<void()>& capture, utils::serial& ar, std::string& why);

	// The frontend, once the emulator has stopped: the savestate to boot now, once (empty: none).
	std::string take_next_boot();

	// What the frontend boots when take_next_boot() says so: a file named *.SAVESTAT or *.SAVESTAT.zst.
	bool is_savestate_file(const std::string& path);
}
