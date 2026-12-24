// RPCS3-PS5: the functions code from RPCS3's LLVM recompilers may call by name (see ps5_llvm_symbols.cpp), and the
// frontend's LLVM self-test (ps5_llvm_selftest.cpp). Both are in builds with the LLVM recompilers only.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <string>

namespace ps5::jit
{
	// Registers them with LLVM (llvm::sys::DynamicLibrary::AddSymbol), once; Utilities/JITLLVM.cpp calls it before
	// the first jit_compiler. Returns how many there are.
	std::size_t register_llvm_symbols();

	// Compiles and runs a function that calls memcpy, exp2f and __divti3, with the PPU's and the SPU's memory
	// managers. True when both give the right result; report says what ran where (CPU, triples, results).
	bool llvm_self_test(std::string& report);

	// main() calls this when llvm_self_test() failed: the LLVM recompilers stay out of the run (ps5_fixup_settings() puts the interpreter and
	// the ASMJIT recompiler in their place, as in a build without LLVM) and the title goes on. reason is for the log. Defined in
	// ps5_emu_fixups.cpp.
	void mark_llvm_unusable(const std::string& reason);
	bool llvm_unusable();

	// m48: ps5.yml "LLVM Options": command-line options for the LLVM that compiles the PPU and SPU code (e.g. "-misched=ilpmin
	// -split-spill-mode=speed"), handed to llvm::cl::ParseCommandLineOptions once, before the first game compiles. Empty text: nothing.
	// Returns false (with LLVM's words in `error`) when LLVM refused them; the options before the bad one may already be in force.
	bool set_llvm_options(const std::string& text, std::string& error);
}
