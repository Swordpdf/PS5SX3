// PS5SX3 TB23 (AI-assisted; a tester via the owner, 2026-11-21: "it would be cool if the game updated immediately to its newest version in
// the first boot so I wouldn't need to compile modules for games I didn't even know had updates"): the hand-over between the launcher and
// RPCS3's boot for a disc game's first start. Its updates wait for its disc's own data (INSDIR, PKGDIR, PS3_EXTRA), which RPCS3 installs in
// Emu::Load; the launcher sets a function here before the boot, and Load calls it right after that data went in, before it picks the
// executable ("Updates found" switches to the update's) and before anything compiles. Header only: System.cpp needs no launcher header.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <functional>
#include <mutex>
#include <string>

namespace ps5::bootupdate
{
	inline std::mutex& state_mutex()
	{
		static std::mutex m;
		return m;
	}

	inline std::function<void(const std::string&)>& state_fn()
	{
		static std::function<void(const std::string&)> fn;
		return fn;
	}

	// The launcher, before a game's boot (and with an empty function after it).
	inline void set(std::function<void(const std::string& title_id)> fn)
	{
		std::lock_guard lock(state_mutex());
		state_fn() = std::move(fn);
	}

	// Emu::Load, after a disc's own data went in at this boot: the game's updates now (returns when they are in, or nothing was to do).
	inline void run(const std::string& title_id)
	{
		std::function<void(const std::string&)> fn;

		{
			std::lock_guard lock(state_mutex());
			fn = state_fn();
		}

		if (fn)
		{
			fn(title_id);
		}
	}
}
