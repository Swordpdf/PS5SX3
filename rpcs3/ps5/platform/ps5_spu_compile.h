// RPCS3-PS5 (m42): boot.txt "spu-compile", the SPU recompiler without a game.
//
//   spu-compile <SPU cache file> [only=<key>,<key>...] [out=<file>] [cpu=<LLVM CPU>] [ir=<file>]
//
// Compiles the SPU programs of an RPCS3 SPU cache (cache/cache/<title>/<PPU module>/spu-<block size>-v1-tane.dat, which the console
// writes as a game finds its programs) with the SPU LLVM recompiler and the settings of this start (config.yml, ps5.yml: the float
// accuracy lists, "SPU Insert Lowering", "SPU Extra Passes", the block size), the way RPCS3's own cache build does: each program on a
// fake local storage, analysed again, then compiled. `only` limits it to the programs whose 12-digit key (the SPU profile's, the first
// 48 bits of the program's hash) is listed. The code of every function the recompiler made is then written to `out` (default
// <root>/logs/spu-compile.bin), for tools/ps5/spucode.py, which compares two such files. `cpu` is the LLVM CPU to compile for (the
// harness's default is the console's, znver2); `ir` also writes each program's LLVM IR as the recompiler hands it to the backend. In the
// host harness (with --llvm) this is how compiler settings get compared offline; on the console it works the same.
//
// The file: "RPS5SPC1"; u32 version (1); u32 programs read; u32 compiled; u32 failed; u32 functions; u32 reserved; char extra[256] (the
// extra passes, NUL-padded); then each function: u64 address; u32 size; u32 name length; the name; the code.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::spucompile
{
	struct result
	{
		bool ok = false;
		std::string text;
	};

	// `args` is the boot.txt line after "spu-compile". Runs on the calling thread; a few seconds to minutes for a game's cache.
	result run(const std::string& args);
}
