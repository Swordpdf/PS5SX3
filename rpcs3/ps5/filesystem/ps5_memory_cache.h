// RPCS3-PS5 (PS5SX3 TB8): the PS3's system cache (dev_hdd1, Emu/Cell/Modules/cellSysCache.cpp) kept in the title's memory.
//
// A game copies what it reads from its disc into its system cache, to read it back faster than a PS3's Blu-ray drive could. On the
// console that copy is a stream of small writes: God of War: Ascension (EU, a 15-minute TB7 session) wrote about 10,900 times and
// synced about 1,290 times, 255 writes a second right after its first frame, and drew frames of 0.7 to 3 s. The console lets a title
// write about 1.3 GiB at full speed and then about 2 MiB a second (the allowance refills while the title does not write), and RPCS3
// empties a game's system cache when the game stops, so every session pays for the whole cache again and the game waits on its own
// cache. Here the disc is a folder on the same storage, so the copy saves no reading time; in memory it costs no write at all.
//
// The caches are a virtual device (fs::device_base): cellSysCache keeps them in root() and mounts /dev_hdd1 on one of its folders. Folders
// and files as on storage. A file's bytes are in chunks of 256 KiB, each in memory or in the spill file (below); a chunk in memory holds
// only what was written into it, in pages of 4 KiB (a page never written reads as zeros and takes nothing), so a file of 1 KiB costs 4 KiB.
// A file removed or renamed while it is open goes on through its handles, as on the PS3, and its memory goes with its last handle; a
// folder is renamed with everything in it; a rename does not replace what is there (RPCS3 asks storage for the same). At most 8 GiB in
// all (limit_bytes), counted as a file system counts it: each file's size rounded up to 4 KiB, wherever its bytes are. A write or a growth
// that would go past it changes nothing and fails with nospace. A file's size costs nothing by itself: a growth (truncate, or a write past
// the end) only counts; memory and the spill file are used by what is written, and what was never written reads as zeros.
//
// PS5SX3 TB16, Rock Band 3 (BLUS30463, every run of TB15.2 and TB16): at its start it sizes its caches with truncate, hdcache_6.ark to
// 1.24 GiB, hdcache_5.ark 454 MiB, hdcache_3.ark 400 MiB and four small ones, 2.16 GiB together; with 2 GiB in all the growth of
// hdcache_3.ark failed with nospace, which sys_fs_truncate made a fatal error 20 s in. A PS3 lets it, and so does RPCS3 on a PC (the
// host's truncate; cellFsGetFreeSize on dev_hdd1 is sys_fs_disk_free's fixed 2 GB there and here, not this device's statfs), so the 2 GiB is no longer the most the files' sizes take: the memory the caches may take past "System Cache In Memory MB"
// stays at most memory_most_bytes (2 GiB), and what does not fit in memory goes to the spill file as before.
//
// The pages come from slabs of 2 MiB of the console's direct memory, which the memory backend takes and gives back (ps5::mem::take_cache_slab,
// give_cache_slab), not from malloc: a slab goes back to the console as soon as its last page is given back, so a cache that goes (at the
// next game's boot, for one) leaves its memory to that game's guest memory and to the GPU. A page goes to the slab with the lowest number
// that has room, so that the last slabs empty first. The title heap (platform/runtime/heap: dlmalloc) would keep the memory instead: an allocation gets
// a segment of its own there only from 32 MiB up, and only when no free block can serve it; everything smaller shares the 16 MiB segments
// of the allocating thread's arena, which go back to the kernel only when trimming an arena's top happens to cut whole segments (a trim
// that releases nothing turns trimming off for that arena) or when a sweep, run after some 4,000 frees of larger blocks, finds a segment
// other than the arena's first wholly free.
//
// ps5.yml, PS5 section (ps5_main.cpp):
//   System Cache In Memory MB: 1024     the most the caches keep in memory (their slabs); 0 keeps them on storage, as before
//   System Cache Memory Floor MB: 2048  a slab is taken only while the console's free direct memory stays at least this much; under it the
//                                       caches give memory back (below). TB8's 1024 left God of War: Ascension's GPU driver, which grows to
//                                       about 4 GB, too little: two TB8 crashes with "direct memory full" held 546 and 1024 MiB of cache.
// A chunk that may not be in memory goes to the spill file (<root>/cache/syscache-spill/, not under dev_hdd1, which a game can list); a
// chunk that is in memory when it cannot grow there goes to the spill file with what it holds. The game meets no error that storage would
// not have given it, only slower writes once memory is short. The spill file is shared by every cache file (one descriptor, whatever the
// number of files), its space is given back with the chunks and reused, it is cut to nothing when no chunk is left in it, and the folder is
// emptied when the title starts.
//
// PS5SX3 TB9, giving memory back: when the console's free direct memory falls under the floor (the GPU's memory grows while the game runs),
// a thread of the caches moves chunks from memory to the spill file, the least recently used first, a few MiB at a time, until the console
// has the floor and 64 MiB more free: a slab is as recent as the most recently read or written chunk with a page in it, and every chunk with
// a page in the slab used longest ago goes, so that the slab empties and goes back to the console. A chunk's bytes are copied under its
// file's shared lock and written to the spill file without a lock (the console holds a title's writes back to about 2 MiB a second once it
// has written about 1.3 GiB); the chunk switches to the spill file only if nobody used it meanwhile. After that the caches take memory again
// only with 256 MiB over the floor free, so that they do not take back at once what they gave.
//
// PS5SX3 TB14.4, Call of Duty: Black Ops (TB14.2, 326 s): its cache grew to 1.2 GiB in four minutes, 1024 MiB in memory and 199 MiB in
// the spill file, with 7 GiB of the console's direct memory free. Every chunk that had to grow past the most went to the spill file with
// what it held, written page by page by the game's thread under the file's unique lock; once the console held the title's writes back
// (from ~100 MiB of writes in that run: the session log's own writes took ~0.9 s each from then on) the spill file took 1.5 MiB a second,
// the game's threads that used the cache file waited, and the frames were 0.9-1.8 s, then nothing for 3-8 s three times (17 s). Now:
// - past the most, the caches keep growing in memory while the console keeps the floor and grow_headroom_bytes more free ("System Cache
//   Grow Headroom MB", 1024 by default: 3 GiB free with the floor's 2048; 0: never past the most), up to memory_most_bytes; under the floor the
//   thread gives memory back as before;
// - a chunk goes to the spill file in one write of what it holds, not a write a page;
// - the spill file's writes of 64 KiB or more go through the PS5SX3 Helper when the title's files do (fs::remote_writer, Utilities/File.h;
//   ps5_install_writer.h title_files()): the helper's writes are not held back with the title's. What it does not write, the title does.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>

namespace ps5::syscache
{
	constexpr u64 chunk_bytes = 256 * 1024; // a spill slot, and the most a chunk holds in memory
	constexpr u64 page_bytes = 4096;        // the memory a chunk takes at a time
	constexpr u64 slab_bytes = 2ull << 20;  // the memory taken from the console at a time (512 pages)
	constexpr u64 limit_bytes = 8ull << 30; // the files' sizes together, rounded up to 4 KiB each (TB16: 2 GiB before, Rock Band 3 sizes 2.16 GiB)
	constexpr u64 memory_most_bytes = 2ull << 30; // the most the caches hold in memory, past the setting too (TB14.4's grow headroom)

	struct settings
	{
		u64 memory_bytes = 0;    // "System Cache In Memory MB": the most in memory (slabs); 0: off (cellSysCache keeps its caches on storage)
		u64 floor_bytes = 0;     // "System Cache Memory Floor MB"
		u64 grow_headroom_bytes = 0; // TB14.4 "System Cache Grow Headroom MB": past memory_bytes while free_memory() is the floor and this much
		                             // more (and the floor is checked: free_memory set); 0: never past memory_bytes
		std::string spill_dir;   // the spill file's folder, a folder of its own (emptied here); "": nothing can spill
		u64 (*free_memory)() = nullptr; // the console's free direct memory (ps5::mem::free_direct_bytes); null: the floor is not checked

		// Where the slabs come from and go back to (ps5::mem::take_cache_slab, give_cache_slab): slab_bytes of memory, or null when none can be
		// had. Null: the C++ heap. A slab goes back through the function it came from, whatever a later configure() says.
		void* (*take_slab)(u64 bytes) = nullptr;
		void (*give_slab)(void* slab, u64 bytes) = nullptr;

		// PS5SX3 TB9: a thread gives memory back while free_memory() is under the floor (give_back() every quarter of a second, and every 20 ms
		// while there is more to give). false: no thread (give_back() is still there to call), and a running one stops (configure() waits for it).
		bool give_back = false;

		// Called by that thread as it starts, with its name (the title puts it in the program's thread list); null: nothing.
		void (*thread_started)(const char* name) = nullptr;
	};

	// At start-up, before a game boots. Empties spill_dir (what an earlier run left there) unless a chunk is in the spill file now.
	void configure(const settings& s);

	// PS5SX3 TB9: one round of giving memory back (see above): when free_memory() says the console is under the floor (or the round before
	// began giving and it is not yet 64 MiB over it), the chunks with a page in the two slabs used longest ago go to the spill file. Returns
	// the memory given back to the console (slabs); 0 when there was nothing to do.
	u64 give_back();

	// The caches are kept here (the setting is not 0).
	bool enabled();

	// "<device>/caches/": the folder cellSysCache keeps its caches in while enabled() (the device is made at the first call).
	const std::string& root();

	struct counters
	{
		u64 memory_bytes = 0;        // the slabs held now: the console's memory the caches take
		u64 page_bytes = 0;          // of it, the pages in use
		u64 spill_bytes = 0;         // chunks in the spill file now (256 KiB each)
		u64 used_bytes = 0;          // what counts against limit_bytes: the files' sizes, each rounded up to 4 KiB
		u64 slabs = 0;               // slabs held now
		u64 peak_memory_bytes = 0;   // the most in memory since the last summary()
		u64 peak_spill_bytes = 0;    // the most in the spill file since then
		u64 slabs_taken = 0;         // slabs taken from the console since then
		u64 slabs_given = 0;         // slabs given back to it since then
		u64 chunks_moved = 0;        // chunks that went from memory to the spill file since then
		u64 spill_written_bytes = 0; // written to the spill file since then (storage writes)
		u64 given_back_bytes = 0;    // TB9: slabs given back to the console under the floor (give_back()) since then
		u64 given_back_chunks = 0;   // TB9: chunks moved to the spill file for that since then
		bool under_floor = false;    // TB9: giving memory back now, or the caches wait for 256 MiB over the floor before they take memory again
		u64 spill_helper_bytes = 0;  // TB14.4: of spill_written_bytes, what the PS5SX3 Helper wrote since the last summary()
		u64 spill_helper_short = 0;  // TB14.4: its writes that came back short since then (the title wrote the rest)
		u64 grown_bytes = 0;         // TB14.4: the most held past memory_bytes (grow_headroom_bytes) since then
	};

	counters read();

	// One SYSCACHE line: what happened (a cache removed, kept), the counters since the last summary (which start again from now on), and the
	// slabs held. The lines about chunks going to the spill file are written again after it.
	void summary(const char* what);

	// "12.0 MiB in memory (6 slabs, 11.2 MiB in use), 0.0 MiB in the spill file": what the caches hold now.
	std::string held_text();
}
