// RPCS3-PS5 (PS5SX3 TB13.1): the sysutil callbacks a savestate finds still queued for the game.
//
// sysutil_cb_manager::save() cannot write a queued callback (a std::function) into the state, and RPCS3 checked the queue was empty there
// (ensure(!registered)). The home menu's own commands broke that: the menu closes after "Save Emulation State" has stopped the game's threads,
// so BGMPLAYBACK_STOP, SYSTEM_MENU_CLOSE and DRAWING_END were queued with nothing left to read them (TB13 tester, inFamous BCES00609: the
// capture thread's fatal "Verification failed" at cellSysutil.cpp sysutil_cb_manager::save, then the process died). The home menu's
// commands are left out of the state, and the state records whether the game last saw the menu open: the state's flag ShouldCloseMenu
// (Emulator::Kill) sends the close commands again two seconds after the state is booted, as RPCS3 does for a state saved with the menu open.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <span>

namespace sysutil_savestate
{
	enum class menu_cmd : u8
	{
		none,  // not one of the home menu's commands
		open,  // DRAWING_BEGIN, SYSTEM_MENU_OPEN, BGMPLAYBACK_PLAY (send_open_home_menu_cmds)
		close, // BGMPLAYBACK_STOP, SYSTEM_MENU_CLOSE, DRAWING_END (send_close_home_menu_cmds)
	};

	constexpr menu_cmd classify(u64 status)
	{
		switch (status)
		{
		case 0x0121: // CELL_SYSUTIL_DRAWING_BEGIN
		case 0x0131: // CELL_SYSUTIL_SYSTEM_MENU_OPEN
		case 0x0141: // CELL_SYSUTIL_BGMPLAYBACK_PLAY
			return menu_cmd::open;
		case 0x0122: // CELL_SYSUTIL_DRAWING_END
		case 0x0132: // CELL_SYSUTIL_SYSTEM_MENU_CLOSE
		case 0x0142: // CELL_SYSUTIL_BGMPLAYBACK_STOP
			return menu_cmd::close;
		default:
			return menu_cmd::none;
		}
	}

	// One queued callback: the system command it carries (umax: a callback of another kind, a dialog's result for one), and whether it is
	// still to be called (a callback the game unregistered since is skipped by cellSysutilCheckCallback anyway).
	struct pending
	{
		u64 system_cmd = umax;
		bool active = true;
	};

	struct verdict
	{
		bool can_save = true;     // only the home menu's commands (or dropped callbacks) are queued
		usz others = 0;           // callbacks of other kinds still to be delivered (can_save is false then)
		usz menu_cmds = 0;        // the home menu's commands left out of the state
		bool menu_open_known = false; // the game's view of the menu follows from the queue (else the menu status stays as it is)
		bool menu_open_for_game = false;
	};

	// The queue in delivery order. The game saw the menu commands before the first queued one of them: when that one is a close command,
	// the game last saw the menu open; when it is an open command, the game last saw it closed.
	constexpr verdict check(std::span<const pending> queue)
	{
		verdict v{};

		for (const pending& p : queue)
		{
			if (!p.active)
			{
				continue;
			}

			if (p.system_cmd == umax)
			{
				v.others++;
				v.can_save = false;
				continue;
			}

			const menu_cmd kind = classify(p.system_cmd);

			if (kind == menu_cmd::none)
			{
				v.others++;
				v.can_save = false;
				continue;
			}

			if (!v.menu_open_known)
			{
				v.menu_open_known = true;
				v.menu_open_for_game = kind == menu_cmd::close;
			}

			v.menu_cmds++;
		}

		return v;
	}
}
