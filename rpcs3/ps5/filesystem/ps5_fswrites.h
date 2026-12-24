// RPCS3-PS5 (PS5SX3 TB8): the bytes the title writes to the console's storage, all files together.
//
// The console lets a title write about 1.3 GiB at full speed and then about 2 MiB a second (the allowance refills while the title does not
// write), so what a game writes decides when its writes, and everything that waits for them, slow down. The session log shows it a second
// at a time (ps5_sessionlog.h: written_kib, written_total_mib).
//
// Counted where a write reaches the kernel: RPCS3's files (Utilities/File.cpp: fs::file's writes, its write buffer when it is emptied, its
// gathered writes, fs::copy_file), the system cache's spill file (ps5_memory_cache.cpp; the cache's files in memory are not storage) and
// the PS5 layer's own logs (boot.log, the session logs, hang.log). Not counted: what the Vulkan driver writes itself (Mesa's shader disk
// cache, through libc), the launcher's small state files, the file-system self-test's files.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cstdint>

namespace ps5::fswrites
{
	// One counter for the whole process (an inline variable: one object, whichever library includes this).
	inline std::atomic<std::uint64_t> g_bytes{0};

	// `bytes` reached the kernel in a write.
	inline void count(std::uint64_t bytes)
	{
		g_bytes.fetch_add(bytes, std::memory_order_relaxed);
	}

	// Everything counted since the title started.
	inline std::uint64_t total()
	{
		return g_bytes.load(std::memory_order_relaxed);
	}

	// PS5SX3 TB12: the bytes of the title's own files (fs::file) that the PS5SX3 Helper wrote for it (fs::remote_writer, Utilities/File.h;
	// ps5_install_writer.h, title_files()): written to the storage, but not by the title, so not in total() and not slowed down with it.
	inline std::atomic<std::uint64_t> g_helper_bytes{0};

	inline void count_helper(std::uint64_t bytes)
	{
		g_helper_bytes.fetch_add(bytes, std::memory_order_relaxed);
	}

	inline std::uint64_t helper_total()
	{
		return g_helper_bytes.load(std::memory_order_relaxed);
	}
}
