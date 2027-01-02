// RPCS3-PS5: which SPU programs use the SPUs' time, and the float accuracy each program is compiled with.
//
// GTA IV needs "SPU XFloat Accuracy: Accurate" for its ground's collision (m7; with Approximate the car falls through the city: m10b), and
// with Accurate its sound chops in gameplay because the SPU programs that mix it no longer run in real time (with Approximate the sound is
// clean: m10b). RPCS3 has one accuracy for every SPU program; its LLVM recompiler compiles each program on its own, at every boot. So:
//
//   - the profile: while a game runs under the profiler (ps5.yml "Profile Seconds"), every one of the profiler's samples (about 100 a second) looks at every SPU thread
//     and notes the program it is in (the block hash the compiled code stores when Core "SPU Profiler" is on: the program's hash in the
//     high 48 bits) or that it waits. Each profiler window gets "[SPUPROF]" lines: how busy each SPU thread was and in which programs, and
//     the programs that took the most SPU time, with their entry, size and the accuracy they were compiled with.
//   - the lists: ps5.yml "SPU Approximate Programs" and "SPU Accurate Programs" (programs named by the 12 hex digits the profile prints, or
//     a prefix of them down to one digit; blanks or commas between) are compiled with that accuracy whatever "SPU XFloat Accuracy" says;
//     a program in both lists is Approximate. Short prefixes split the programs into halves, quarters ... to find by bisection which ones
//     a game needs Accurate (GTA IV's ground: "8 9 a b c d e f" in the Approximate list leaves the programs whose name starts 0 to 7 Accurate).
//     m23: "SPU Inaccurate Programs", a third list, compiles its programs with RPCS3's Inaccurate floats (plain host floats: no NaN masks
//     on the multiplies, the fastest); it wins over the other two.
//     AI-assisted (God of War: Ascension, 2026-11-04): "SPU Relaxed Programs", a fourth, compiles its programs with RPCS3's Relaxed floats
//     (no zero masks on the multiplies, no clamps, and the reciprocal and square-root estimates with FI as the host's RCPPS / RSQRTPS,
//     whose results vary by CPU). Inaccurate does not match FREST + FI or FRSQEST + FI as one estimate and is slower than Approximate in
//     GoW's EDGE jobs; Relaxed for its programs 0-d took the heavy spot from 46.7 to 51.9 fps on the owner's PS5 Pro. It comes after
//     Inaccurate and before the other two, so that a game's prefixes can be Approximate and some of their programs Relaxed.
//     m54: an entry "<title ID>:<name or prefix>" ("NPEB00882:8") holds only while that game runs: GTA IV's short prefixes made half of
//     every other game's programs Approximate too, and inFamous needs Accurate floats (its enemies disappear without).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

enum class xfloat_accuracy;

namespace ps5::spuprof
{
	// The lists (ps5.yml); returns what it understood, for the log.
	std::string set_lists(const std::string& approximate, const std::string& accurate, const std::string& inaccurate = {}, const std::string& relaxed = {});

	// The profile runs from start() to stop() (the profiler's own start and stop, during a game); sample() takes one look at every SPU thread
	// (the profiler's poll calls it with each of its own samples, about 100 times a second).
	void start();
	void stop();
	void sample();

	// The window's lines (the profiler's report calls it), and a fresh window.
	void report(double wall_seconds, bool last);
}

// The hooks rpcs3/Emu/Cell/SPULLVMRecompiler.cpp calls for every program it compiles: the accuracy to compile it with, and the program's
// entry, size and accuracy for the profile's table.
xfloat_accuracy ps5_spu_xfloat(u64 hash_start, u32 entry, xfloat_accuracy configured);
void ps5_spu_compiled(u64 hash_start, u32 entry, u32 size, u32 xfloat);

// m34: ps5.yml "SPU Insert Lowering" (Select, the default, or Stack: LLVM's own). With Select the SPU recompiler compiles an insertion into
// a 128-bit integer vector at a variable index as a compare and a blend instead of a trip through the stack (SPULLVMRecompiler.cpp); the
// count of those goes to the log with the SPU profile's lines.
namespace ps5::spuprof
{
	void set_insert_select(bool on);
	u64 insert_rewrites();
}
bool ps5_spu_insert_select();
void ps5_spu_insert_rewritten(u64 count);

// m42: ps5.yml "SPU Extra Passes" (empty, the default: none), LLVM function passes in LLVM's textual pipeline syntax
// ("instcombine,vector-combine") that the SPU recompiler runs on every function of a program after RPCS3's own five (EarlyCSE,
// SimplifyCFG, DSE, LICM, ADCE) and before m34's rewrite, with the JIT's target machine for their costs (SPULLVMRecompiler.cpp). The
// count of functions they ran on goes to the log with m34's.
namespace ps5::spuprof
{
	void set_extra_passes(const std::string& pipeline);
	u64 extra_pass_functions();
}
const std::string& ps5_spu_extra_passes();
void ps5_spu_extra_passes_ran(u64 functions);

// m42: ps5.yml "SPU Narrow Stores" (true or false, the default). An SPU program stores a byte, halfword, word or doubleword as a quadword
// load, an insertion and a quadword store; with true, when nothing between the load and the store can write memory, the recompiler stores
// only the element (SPULLVMRecompiler.cpp, ps5_narrow_ls_stores). The count goes to the log with m34's.
namespace ps5::spuprof
{
	void set_narrow_stores(bool on);
	u64 narrowed_stores();
}
bool ps5_spu_narrow_stores();
void ps5_spu_narrowed(u64 count);

// m42: boot.txt "spu-compile ... ir=<file>" (ps5_spu_compile.h): while a path is set, the SPU recompiler appends each program's IR to it.
namespace ps5::spuprof
{
	void set_ir_dump(const std::string& path);
}
bool ps5_spu_ir_wanted(); // a path is set: only then is a program written out as text (upstream RPCS3 2aed37824)
void ps5_spu_ir_dump(const std::string& text);

// m35: ps5.yml "SPU Fast Returns" (true or false, the default). In RPCS3's Safe block size (the default) the code after an SPU call is a
// program of its own, so every return goes through the dispatcher, an ubertrampoline and that program's main function, which checks its
// code: in GTA IV that entry was 17% of the SPU threads' time, and 1,660 of its programs spent more time entering than running. With
// true, each call leaves its return address and a patch point of its own in RPCS3's stack mirror, and the return jumps to the patch
// point, which (once bound) checks the 16 bytes at the return address and enters the program's entry chunk directly
// (SPUCommonRecompiler.cpp, SPULLVMRecompiler.cpp). The counts of patch points bound and not go to the log.
namespace ps5::spuprof
{
	void set_fast_returns(bool on);
	u64 returns_bound();
	u64 returns_unbound();
}
bool ps5_spu_fast_returns();
void ps5_spu_return_resolved(bool bound);

// m36: ps5.yml "SPU Float Check" (true or false, the default), a diagnostic. In the programs compiled with Approximate or Inaccurate floats,
// every float instruction (FA, FS, FM, FMA, FNMS, FMS, FI, FREST, FRSQEST, FRDS) gets a counter of the results that held an infinity or a
// NaN in a lane (SPULLVMRecompiler.cpp, set_vr). The real SPU has neither: its floats saturate and every bit pattern is a number. So those are
// where the host's floats and the SPU's part, the suspects behind GTA IV's vertices that spike off for a frame. Every 30 s and at the end
// of a game, the log lists the programs and the instructions that made the most.
namespace ps5::spuprof
{
	void set_float_check(bool on);
	void float_check_report(bool last);
}
bool ps5_spu_float_check();
u64* ps5_spu_float_slot(u64 hash_start, u32 entry, u32 pos, const char* op);
