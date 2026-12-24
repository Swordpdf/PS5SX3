// RPCS3-PS5: what the console says about the file systems the title's files are on (the m3d run showed that the cost of a write
// depends on where it goes: every 32 KB write to the title's folder took tens of milliseconds, and nothing told which file system that
// is). A title gets statvfs() only: the block sizes, the space, the read-only flag and an id that tells whether two places are on the
// same file system. The calls that would name the type and the mount flags and count the synchronous and asynchronous reads and
// writes of a mount (statfs(), getfsstat()) are in libkernel_sys, which a title's process does not have; the counters below are
// there for a build that could read them and are empty on the console.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::fsinfo
{
	// A mount's counters of the reads and writes it has done since it was mounted (the kernel keeps them, a title cannot read them).
	struct counters
	{
		bool ok = false; // false where the system does not have them (the console, the host harness) or the path is not there
		unsigned long long sync_writes = 0;
		unsigned long long async_writes = 0;
		unsigned long long sync_reads = 0;
		unsigned long long async_reads = 0;
	};

	// The counters of the mount that holds `path`.
	counters read_counters(const std::string& path);

	// "sync +2048, async +0" for the writes between two looks ("" when the system has no counters).
	std::string write_kinds(const counters& before, const counters& after);

	// A line of text about the file system that holds `path`: its id, block sizes, size and free space, read-only or not; or why the
	// system cannot say. Empty when the path does not exist and `even_if_missing` is false.
	std::string describe(const std::string& path, bool even_if_missing = true);

	// The free bytes of the file system that holds `path`, or -1.
	long long free_bytes(const std::string& path);

	// PS5SX3 TB26: what a folder lists (the first 1000 entries): whether it can be listed, and whether its entries can be asked about, the two
	// things fs::dir needs. A folder that reads as empty because the system refuses is told from an empty one.
	struct listing
	{
		int error = 0;   // errno of opendir() or readdir(), 0 when it listed to the end
		int raw = 0;     // with "." and ".."
		int entries = 0; // without them
		int known = 0;   // of those, the ones fstatat() answers for
	};

	listing list_folder(const std::string& path);

	// Why the listing is not to be trusted, or empty.
	std::string listing_problem(const listing& l);

	// The title's places and the usual places of games, one [FS] line each: the root, dev_hdd0, the games and cache folders, /data,
	// /user, /app0, the temp folder, USB and extended storage. Then one line with how many entries each of them lists, and an error for
	// one that does not list.
	void log_paths();

	// The file systems of the console, one [FS] line each. A title cannot read the mount table (getmntinfo() and getfsstat() are in a
	// module a title's process does not have), so this asks statvfs() about the usual places, from the root to the USB drives, and
	// tells each file system once.
	void log_mounts();
}
