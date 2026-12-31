// RPCS3-PS5: the title's frontend services (the part of the Qt application the PS5 build replaces).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"
#include "util/atomic.hpp"

#include <functional>
#include <string>
#include <string_view>

namespace ps5::platform
{
	// Runs func on the main thread (RPCS3's call_from_main_thread): at once when called there, else queued for
	// run_main_thread_tasks. wake_up, if given, is set and notified once it ran.
	void post_to_main_thread(std::function<void()> func, atomic_t<u32>* wake_up);

	// Runs what other threads queued for the main thread. Called by the main loop.
	void run_main_thread_tasks();

	// Fills g_emu_callbacks with the PS5 frontend's implementations (Emu/emu_callbacks.h).
	void create_callbacks();

	// A notification in the corner of the screen (best effort, never blocks the caller for long).
	void notify(std::string_view text);

	// Whether the frontend was asked to leave (for example by Emulator::Quit).
	//
	// m69: also when a file "stop.txt" newer than this run appears in the title's rpcs3 folder (/app0/rpcs3/stop.txt) or in RPCS3's root:
	// the way the PC's bench tools close the title. It then leaves the way it does when the person chooses to (a game is stopped, the
	// renderer and the launcher's display close, the system service ends the title), instead of being killed while it draws, which
	// preceded console power-offs on another homebrew's console (mihawk's PS5_Proton). Looked at no more than once a second, by whichever
	// thread asks first; the file is removed when the title can, and an older one (left by a run that could not remove it) is ignored.
	bool exit_requested();
	void request_exit();

	// m69: the stop file's places, for the log ("/app0/rpcs3/stop.txt or <root>/stop.txt").
	std::string stop_file_text();

	// Flushes the logs and leaves the title through the system service; does not return.
	[[noreturn]] void exit_title(int status);

	// How much of a game's writes to a file are collected before they go to the file system, in KB (0 = each write goes at once): the
	// "Write Buffer KB" setting of ps5.yml, since the console's file system takes tens of milliseconds for a write of 32 KB. The core
	// reads it through ps5_write_buffer_bytes() when a game opens a file for writing.
	void set_write_buffer_kb(u32 kb);

	// m78: ps5.yml "SDATA Plain Opens" (default true): a game's own SDATA file that the game opens as a plain file is read decrypted,
	// unless it is named .sdat or .edat (Emu/Cell/lv2/sys_fs.cpp, ps5_read_plain_sdata).
	void set_plain_sdata(bool on);
}

// The same, for the core (Emu/Cell/lv2/sys_fs.cpp): the buffer size in bytes.
u64 ps5_write_buffer_bytes();
bool ps5_plain_sdata();
