// RPCS3-PS5 (PS5SX3 TB11): a cache file left out because the console's storage is full (fs::cache_writes, Utilities/File.h).
//
// The shader cache, the PPU recompiler's objects and the SPU cache are only there to make the next start faster: a file of theirs that
// does not fit is removed (or, for the SPU cache, cut back to what it held) and the game goes on. The PS5 log says so once a run with the
// first file, the person gets one notification ("storage full: caches are not saved"), and RPCS3's log names every file (the caller's
// channel). A TB10 GTA IV run ended on ENOSPC in fs::file's write while writing a cache.
//
// PS5SX3: tell_player(): a file that is not a cache's and did not fit either: a game's save, its data, its trophies. The game gets the error a
// PS3 gives it and goes on; without a word from PS5SX3 the person would look for the reason in the game. (AI-assisted)
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"

#include <atomic>
#include <chrono>
#include <string>

namespace ps5::cachefull
{
	// `what`: "shader cache", "PPU cache", "SPU cache"; `path`: the file left out.
	inline void tell(const char* what, const std::string& path)
	{
		static std::atomic<bool> s_told{false};

		if (s_told.exchange(true))
		{
			return;
		}

		ps5::log::warning("FS", "the storage is full: %s file %s left out, and so are the caches' files from now on while it stays full (the game goes on)",
			what, path.c_str());
		ps5::platform::notify("PS5SX3: storage full: caches are not saved (the game goes on; free some space)");
	}

	// `what` for the person: "the game was not saved"; `path`: the file or folder that did not fit. A game may try again and again (an automatic
	// save): one notification a minute.
	inline void tell_player(const char* what, const std::string& path)
	{
		using clock = std::chrono::steady_clock;
		static std::atomic<clock::rep> s_next{0};

		ps5::log::warning("FS", "the storage is full: %s could not be written (%s; the game goes on)", path.c_str(), what);

		const clock::rep now = clock::now().time_since_epoch().count();
		clock::rep next = s_next.load();

		if ((!next || now >= next) && s_next.compare_exchange_strong(next, now + clock::duration(std::chrono::minutes(1)).count()))
		{
			ps5::platform::notify(std::string("PS5SX3: the storage is full: ") + what + ". Free some space.");
		}
	}
}
