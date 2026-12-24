// RPCS3-PS5: the LLVM self-test of the PS5 frontend (builds with the LLVM recompilers, RPCS3_PS5_LLVM).
//
// Compiles one small function with RPCS3's own jit_compiler, once with each of its memory managers (the PPU
// recompiler's, which reserves 768 MiB in the RPCS3 arena for good, and the SPU recompiler's, which allocates from
// the JIT runtime), and runs it. The function calls what LLVM's code needs from outside on this platform: memcpy
// (a copy of a length only known when it runs), exp2f (x86 has no instruction for it) and __divti3 (a 128-bit
// division), all found through the symbols ps5_llvm_symbols.cpp registers. So a pass says that LLVM generates code
// for this CPU, that the code runs in the memory the backend commits, and that its calls into the title resolve.
//
// Compiled without RTTI, like the rest of RPCS3's LLVM users (LLVM is built without it).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/platform/ps5_llvm_symbols.h"

#include "util/types.hpp"
#include "Utilities/StrFmt.h"
#include "Utilities/JIT.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wstrict-aliasing"
#pragma GCC diagnostic ignored "-Wredundant-decls"
#pragma GCC diagnostic ignored "-Wmissing-noreturn"
#include "llvm/ExecutionEngine/ExecutionEngine.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/TargetParser/Triple.h"
#pragma GCC diagnostic pop

#include <cmath>
#include <cstring>
#include <memory>

namespace
{
	using selftest_fn = s64 (*)(void* dst, const void* src, s64 n, float x);

	constexpr const char* c_name = "ps5_llvm_selftest";

	// s64 f(dst, src, n, x) { memcpy(dst, src, n); return (s64)exp2f(x) + (s64)((((i128)n << 64) / (n + 5)) >> 32); }
	std::unique_ptr<llvm::Module> make_module(jit_compiler& jit, const std::string& triple)
	{
		llvm::LLVMContext& ctx = jit.get_context();
		auto module = std::make_unique<llvm::Module>(c_name, ctx);
		module->setTargetTriple(llvm::Triple(triple));
		module->setDataLayout(jit.get_engine().getDataLayout());

		llvm::IRBuilder<> ir(ctx);
		llvm::Type* const i64 = ir.getInt64Ty();
		llvm::Type* const i128 = ir.getInt128Ty();
		llvm::Type* const f32 = ir.getFloatTy();
		llvm::Type* const ptr = ir.getPtrTy();

		llvm::Function* const f = llvm::Function::Create(llvm::FunctionType::get(i64, {ptr, ptr, i64, f32}, false),
			llvm::Function::ExternalLinkage, c_name, module.get());
		ir.SetInsertPoint(llvm::BasicBlock::Create(ctx, "entry", f));

		llvm::Value* const dst = f->getArg(0);
		llvm::Value* const src = f->getArg(1);
		llvm::Value* const n = f->getArg(2);
		llvm::Value* const x = f->getArg(3);

		ir.CreateMemCpy(dst, llvm::MaybeAlign(1), src, llvm::MaybeAlign(1), n);
		llvm::Value* const e = ir.CreateFPToSI(ir.CreateUnaryIntrinsic(llvm::Intrinsic::exp2, x), i64);
		llvm::Value* const big = ir.CreateShl(ir.CreateSExt(n, i128), 64);
		llvm::Value* const q = ir.CreateSDiv(big, ir.CreateSExt(ir.CreateAdd(n, ir.getInt64(5)), i128));
		llvm::Value* const qi = ir.CreateTrunc(ir.CreateAShr(q, 32), i64);
		ir.CreateRet(ir.CreateAdd(e, qi));
		return module;
	}

	// One compile and run; appends to report.
	bool run_one(const char* what, u32 flags, const std::string& triple, std::string& report)
	{
		jit_compiler jit({}, jit_compiler::cpu(""), flags);
		std::string error;

		if (!jit.try_add(make_module(jit, triple), error) || !jit.try_fin(error))
		{
			fmt::append(report, "%s: LLVM failed: %s; ", what, error);
			return false;
		}

		const auto f = reinterpret_cast<selftest_fn>(jit.get(c_name));

		if (!f)
		{
			fmt::append(report, "%s: no address for the function; ", what);
			return false;
		}

		// The same computation in C++ (the title's own exp2f and __int128 division).
		volatile float x = 10.0f;
		const s64 n = 24;
		char src[32] = "RPCS3-PS5 LLVM self-test copy";
		char dst[32]{};
		const __int128 q = (static_cast<__int128>(n) << 64) / (n + 5);
		const s64 expected = static_cast<s64>(std::exp2f(x)) + static_cast<s64>(q >> 32);

		const s64 got = f(dst, src, n, x);
		const bool copied = std::memcmp(dst, src, n) == 0 && dst[n] == '\0';

		fmt::append(report, "%s: f() = %d (expected %d), copy %s, code at %p; ", what, got, expected, copied ? "ok" : "WRONG",
			reinterpret_cast<const void*>(f));
		return got == expected && copied;
	}
}

namespace ps5::jit
{
	bool llvm_self_test(std::string& report)
	{
		report.clear();
		fmt::append(report, "CPU '%s', triples %s / %s, %u functions for LLVM's code; ", jit_compiler::cpu(""),
			jit_compiler::triple1(), jit_compiler::triple2(), register_llvm_symbols());

		// 0x1 with no link table: the PPU recompiler's memory manager (MemoryManager1); 0: the SPU recompiler's
		// (MemoryManager2, jit_runtime). Utilities/JITLLVM.cpp, jit_compiler::jit_compiler.
		const bool ppu = run_one("PPU memory manager", 0x1, jit_compiler::triple1(), report);
		const bool spu = run_one("SPU memory manager", 0x0, jit_compiler::triple2(), report);

		if (!report.empty() && report.ends_with("; "))
		{
			report.resize(report.size() - 2);
		}

		return ppu && spu;
	}
}
