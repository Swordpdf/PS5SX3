// RPCS3-PS5 (PS5SX3 TB9): the checks of the PPU recompiler's object cache (cache/cache/<serial>/ppu-<hash>-<file>/*.obj.gz, written by
// Utilities/JITLLVM.cpp's ObjectCache), so that a damaged cache file costs a recompile of its module and never ends the title.
//
// Why: in a TB8 report (Minecraft: PlayStation 3 Edition BLES01976) the title ended at both starts the
// report holds with "LLVM Emergency Exit Invoked: 'Incompatible object format!'", each time while loading module #159 of 168 from the cache.
// The cached file was not a gzip stream from its first bytes (most likely zeros: what a disk holds where the data of a write never landed,
// when a run did not end cleanly). RPCS3's unzip() then returns its whole output buffer, which it fills with zeros before it starts, instead
// of nothing; LLVM reads a buffer that begins with two zero bytes as a COFF object of an unknown machine with no sections (llvm::identify_magic),
// so jit_compiler::check() took it for a good cached object, and RuntimeDyld, which had loaded ELF objects before it, called report_fatal_error()
// on it. Nothing deleted the file, so every start ended the same way. (tools/ps5/tests/test-jit-cache-ps5.sh shows it with LLVM's MCJIT.)
//
// So a cached object reaches LLVM only when it is whole: one gzip stream from its signature to its trailer (zlib checks the CRC-32 and the
// length there), nothing after it, holding a relocatable ELF object of 64 bits, little-endian, for this CPU, whose header, section header
// table and every section lie inside it. Anything else is logged, deleted, and its module compiled again as if it had never been cached.
// The temporary files of writes that never finished (fs::pending_file names them "＄<name>.<number>.tmp" beside <name>; a title closed or
// killed in the middle of a write leaves them) are removed once a run, when they are older than the run.
//
// Plain C++, zlib and POSIX, without RPCS3's core, so tools/ps5/tests/test-jit-cache-ps5.sh can test it on the host.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace ps5::jit_cache
{
	// ELF's numbers (e_machine) for the CPUs the recompilers make code for.
	constexpr std::uint16_t elf_machine_x86_64 = 62;
	constexpr std::uint16_t elf_machine_aarch64 = 183;

	// The most a cached object may decompress to: far above what a module part makes (ppu_initialize cuts the parts at about 100 KiB of
	// PPU code), so only a damaged stream reaches it, and it is refused before the title asks for more memory than this.
	constexpr std::size_t max_object_size = std::size_t{1} << 30;

	// Decompresses `size` bytes holding one gzip stream (what RPCS3's zip() writes) into `out`. True only when the stream is whole: gzip's
	// signature, every block, and the trailer's CRC-32 and length (zlib checks both), with no byte after it. Otherwise false, `out` empty,
	// and `why` says what is wrong in a few words.
	bool gunzip_whole(const void* src, std::size_t size, std::vector<std::uint8_t>& out, std::string& why);

	// Why `size` bytes are not a whole relocatable ELF object of 64 bits, little-endian, for `machine`: the header, the section header table,
	// every section's bytes, a section name table, and a symbol table with its string table must be where the header says, inside the data.
	// "" when nothing is wrong.
	std::string object_problem(const void* data, std::size_t size, std::uint16_t machine);

	// A cached object, as ObjectCache::load() reads it: `path` + ".gz" first, then `path` itself (an uncompressed object; RPCS3 no longer
	// writes those).
	struct cached_object
	{
		std::vector<std::uint8_t> bytes; // the object, when it is good
		std::string file;                // the file that was read; "" when neither is there (the module was never compiled)
		std::string problem;             // why the file was refused; "" when it is good or when there is none
		bool removed = false;            // the refused file was deleted
		std::string remove_error;        // why it could not be deleted
	};

	// Reads and checks the cached object of `path`; a refused file is deleted, so that the module is compiled and written again. An object that
	// keep_object() keeps is given when it has no file; `file` is then "<path>.gz (in memory)".
	cached_object read_cached_object(const std::string& path, std::uint16_t machine);

	// PS5SX3: the objects that got no file (the storage is full, above all) are kept in memory, as their file would have been, until the linker has
	// taken them. ppu_initialize compiles every part of a PS3 module first and then loads each from its file; with one missing the whole module is left
	// to the interpreter, which players see as a black screen. At most max_kept_bytes: past that an object is not kept (false), as before.
	// (AI-assisted)
	constexpr std::size_t max_kept_bytes = std::size_t{128} << 20;

	bool keep_object(const std::string& path, std::vector<std::uint8_t> gz); // `path` without ".gz", as read_cached_object() takes it
	void forget_object(const std::string& path);                             // the linker has it (or it has its file)
	void forget_objects();                                                    // the game is over
	std::size_t kept_bytes();

	// Deletes `file`; false and `error` set when it cannot.
	bool remove_file(const std::string& file, std::string& error);

	// "＄<name>.<number>.tmp" with ".obj" in <name>: an object's temporary file (Utilities/File.cpp's fs::generate_neighboring_path).
	bool is_temporary_name(const std::string& name);

	struct tidy_result
	{
		unsigned removed = 0;     // temporary files deleted
		unsigned kept = 0;        // temporary files that are this run's own (not older than it), left alone
		unsigned failed = 0;      // temporary files that could not be deleted
		std::uint64_t bytes = 0;  // what the deleted ones held
	};

	// Deletes the objects' temporary files in `dir` (not in its subfolders) that were last written before `started`: a run's own unfinished
	// writes are newer than its start, so only those of a run that ended in the middle of a write go.
	tidy_result remove_stale_temporaries(const std::string& dir, std::time_t started);

	// When this run started (this file's static initialisation).
	std::time_t run_started();

	// remove_stale_temporaries(dir, run_started()) the first time a run asks for `dir`; nothing the next times.
	tidy_result tidy_once(const std::string& dir);
}
