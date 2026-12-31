// RPCS3-PS5: the functions code from RPCS3's LLVM recompilers may call by name, registered with LLVM.
//
// LLVM turns some of the IR RPCS3 generates into calls of C library and compiler runtime functions: exp2f and log2f
// for the PPU's vector exp2/log2 (VEXPTEFP, VLOGEFP: x86 has no instruction for them), memcpy and memset for copies
// it does not expand inline, __divti3 and the like for 128-bit arithmetic, and whatever a CPU without an
// instruction for an operation needs instead (fmaf without FMA3, floorf without SSE4.1, ...). MCJIT looks such names
// up through RTDyldMemoryManager::getSymbolAddressInProcess(), which asks llvm::sys::DynamicLibrary; on a desktop
// that ends in dlsym() over the whole process. The PS5 build's LLVM has no dlopen() (tools/ps5/build-llvm.sh,
// HAVE_DLOPEN off; the host harness's LLVM is built the same way), so what it can find are the symbols registered
// with AddSymbol(), which it searches first: the ones below. The functions RPCS3 maps itself (updateGlobalMapping:
// the PPU and SPU helpers, the syscalls) never come here.
//
// A name LLVM's code asks for that is not here gets RPCS3's "null function", which ends the program with
// "Null function: <name>" if it is ever called; Utilities/JITLLVM.cpp logs the name when that happens (PS5 build).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/platform/ps5_llvm_symbols.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "llvm/ADT/StringRef.h"
#include "llvm/PassInfo.h"
#include "llvm/PassRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/DynamicLibrary.h"
#include "llvm/Support/raw_ostream.h"
#pragma GCC diagnostic pop

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <math.h>
#include <string.h>
#include <strings.h>
#include <vector>

extern "C"
{
	// The compiler runtime's (compiler-rt's builtins in the title, where the console's libc exports them too;
	// libgcc on the host harness).
	__int128 __divti3(__int128, __int128);
	__int128 __modti3(__int128, __int128);
	unsigned __int128 __udivti3(unsigned __int128, unsigned __int128);
	unsigned __int128 __umodti3(unsigned __int128, unsigned __int128);
	__int128 __muloti4(__int128, __int128, int*);
	float __powisf2(float, int);
	double __powidf2(double, int);
	float __floattisf(__int128);
	double __floattidf(__int128);
	float __floatuntisf(unsigned __int128);
	double __floatuntidf(unsigned __int128);
	__int128 __fixsfti(float);
	__int128 __fixdfti(double);
	unsigned __int128 __fixunssfti(float);
	unsigned __int128 __fixunsdfti(double);
}

namespace
{
	// C23's roundeven, which the console's libc does not have. LLVM calls it only on a CPU without SSE4.1; here
	// (built for the PS5's Zen 2) it is ROUNDSS/ROUNDSD itself.
	float ps5_roundevenf(float x)
	{
		return __builtin_roundevenf(x);
	}

	double ps5_roundeven(double x)
	{
		return __builtin_roundeven(x);
	}

	struct llvm_symbol
	{
		const char* name;
		void* address;
	};

	// The explicit type picks the C function out of <cmath>'s overloads.
	template <typename F>
	llvm_symbol sym(const char* name, F f)
	{
		return {name, reinterpret_cast<void*>(f)};
	}

	// Built on first use: no static initialisation order to care about (JITLLVM.cpp registers them from its own).
	const std::vector<llvm_symbol>& llvm_symbols()
	{
		static const std::vector<llvm_symbol> s_symbols = []
		{
			using f_f = float (*)(float);
			using d_d = double (*)(double);
			using f_ff = float (*)(float, float);
			using d_dd = double (*)(double, double);
			using f_fff = float (*)(float, float, float);
			using d_ddd = double (*)(double, double, double);
			using f_fi = float (*)(float, int);
			using d_di = double (*)(double, int);
			using f_fpi = float (*)(float, int*);
			using d_dpi = double (*)(double, int*);
			using l_f = long (*)(float);
			using l_d = long (*)(double);
			using ll_f = long long (*)(float);
			using ll_d = long long (*)(double);

			return std::vector<llvm_symbol>{
				// Memory
				sym<void* (*)(void*, const void*, std::size_t)>("memcpy", ::memcpy),
				sym<void* (*)(void*, const void*, std::size_t)>("memmove", ::memmove),
				sym<void* (*)(void*, int, std::size_t)>("memset", ::memset),
				sym<int (*)(const void*, const void*, std::size_t)>("memcmp", ::memcmp),
				sym<int (*)(const void*, const void*, std::size_t)>("bcmp", ::bcmp),

				// Floating point (float, then double)
				sym<f_ff>("fmodf", ::fmodf), sym<d_dd>("fmod", ::fmod),
				sym<f_f>("exp2f", ::exp2f), sym<d_d>("exp2", ::exp2),
				sym<f_f>("log2f", ::log2f), sym<d_d>("log2", ::log2),
				sym<f_ff>("powf", ::powf), sym<d_dd>("pow", ::pow),
				sym<f_f>("expf", ::expf), sym<d_d>("exp", ::exp),
				sym<f_f>("logf", ::logf), sym<d_d>("log", ::log),
				sym<f_f>("log10f", ::log10f), sym<d_d>("log10", ::log10),
				sym<f_fi>("ldexpf", ::ldexpf), sym<d_di>("ldexp", ::ldexp),
				sym<f_fpi>("frexpf", ::frexpf), sym<d_dpi>("frexp", ::frexp),
				sym<f_f>("floorf", ::floorf), sym<d_d>("floor", ::floor),
				sym<f_f>("ceilf", ::ceilf), sym<d_d>("ceil", ::ceil),
				sym<f_f>("truncf", ::truncf), sym<d_d>("trunc", ::trunc),
				sym<f_f>("roundf", ::roundf), sym<d_d>("round", ::round),
				sym<f_f>("rintf", ::rintf), sym<d_d>("rint", ::rint),
				sym<f_f>("nearbyintf", ::nearbyintf), sym<d_d>("nearbyint", ::nearbyint),
				sym<f_f>("roundevenf", ps5_roundevenf), sym<d_d>("roundeven", ps5_roundeven),
				sym<f_f>("sqrtf", ::sqrtf), sym<d_d>("sqrt", ::sqrt),
				sym<f_fff>("fmaf", ::fmaf), sym<d_ddd>("fma", ::fma),
				sym<f_ff>("fminf", ::fminf), sym<d_dd>("fmin", ::fmin),
				sym<f_ff>("fmaxf", ::fmaxf), sym<d_dd>("fmax", ::fmax),
				sym<l_f>("lroundf", ::lroundf), sym<l_d>("lround", ::lround),
				sym<ll_f>("llroundf", ::llroundf), sym<ll_d>("llround", ::llround),
				sym<l_f>("lrintf", ::lrintf), sym<l_d>("lrint", ::lrint),
				sym<ll_f>("llrintf", ::llrintf), sym<ll_d>("llrint", ::llrint),

				// 128-bit integers, integer powers
				sym("__divti3", __divti3), sym("__modti3", __modti3),
				sym("__udivti3", __udivti3), sym("__umodti3", __umodti3),
				sym("__muloti4", __muloti4),
				sym("__powisf2", __powisf2), sym("__powidf2", __powidf2),
				sym("__floattisf", __floattisf), sym("__floattidf", __floattidf),
				sym("__floatuntisf", __floatuntisf), sym("__floatuntidf", __floatuntidf),
				sym("__fixsfti", __fixsfti), sym("__fixdfti", __fixdfti),
				sym("__fixunssfti", __fixunssfti), sym("__fixunsdfti", __fixunsdfti),
			};
		}();

		return s_symbols;
	}
}

namespace ps5::jit
{
	std::size_t register_llvm_symbols()
	{
		static const std::size_t s_count = []
		{
			for (const llvm_symbol& s : llvm_symbols())
			{
				llvm::sys::DynamicLibrary::AddSymbol(s.name, s.address);
			}

			return llvm_symbols().size();
		}();

		return s_count;
	}

	bool set_llvm_options(const std::string& text, std::string& error)
	{
		std::vector<std::string> words;

		for (std::size_t i = 0; i < text.size();)
		{
			while (i < text.size() && (text[i] == ' ' || text[i] == '\t'))
			{
				i++;
			}

			const std::size_t start = i;

			while (i < text.size() && text[i] != ' ' && text[i] != '\t')
			{
				i++;
			}

			if (i > start)
			{
				words.emplace_back(text.substr(start, i - start));
			}
		}

		if (words.empty())
		{
			return true;
		}

		std::vector<const char*> argv{"rpcs3-ps5"};

		for (const std::string& w : words)
		{
			argv.push_back(w.c_str());
		}

		std::string said;
		llvm::raw_string_ostream os(said);
		const bool ok = llvm::cl::ParseCommandLineOptions(static_cast<int>(argv.size()), argv.data(), "", &os);
		os.flush();
		error = said;
		return ok;
	}
}

#ifndef RPCS3_PS5_HOST

// PS5SX3: LLVM's pass registry, asked without its lock.
//
// Before nearly every step of compiling a function LLVM asks its one global registry what the pass is called (FunctionPass::skipFunction(),
// for -opt-bisect, which nobody sets here), and the registry answers under a reader/writer lock. libc++'s std::shared_mutex is a mutex and two
// condition variables, so its readers wait for each other too, in the kernel. With 13 threads compiling a game's PPU modules, 7 to 12 of them
// stood in that lock in every report of 1.0 that shows them (32 reports, 9 games; none with at most 6 threads), and the same module took 2.1
// times as long as in the games that compile with 8 threads: 13 threads got less done than 8.
//
// The registry only grows: a PassInfo is registered once and lives until the program ends. So what it said once is kept here, in a table that
// is read without a lock. The title's link sends every call of PassRegistry::getPassInfo(const void*) here (tools/ps5/link-title.sh, --wrap);
// the host harness links without it. (AI-assisted)
extern "C" const llvm::PassInfo* __real__ZNK4llvm12PassRegistry11getPassInfoEPKv(const llvm::PassRegistry* registry, const void* id);

extern "C" const llvm::PassInfo* __wrap__ZNK4llvm12PassRegistry11getPassInfoEPKv(const llvm::PassRegistry* registry, const void* id)
{
	// Open addressing; an entry stays where it was put. LLVM has a few hundred passes for x86, so nearly all are found at the first look.
	constexpr unsigned c_bits = 12;
	constexpr std::size_t c_size = std::size_t{1} << c_bits;
	static constinit std::atomic<const llvm::PassInfo*> s_known[c_size]{};

	const std::size_t first = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(id) * 0x9e3779b97f4a7c15ull) >> (64 - c_bits));

	// The table is the global registry's (LLVM makes no other)
	for (std::size_t i = 0; i < 16 && registry == llvm::PassRegistry::getPassRegistry(); i++)
	{
		std::atomic<const llvm::PassInfo*>& slot = s_known[(first + i) % c_size];

		if (const llvm::PassInfo* info = slot.load(std::memory_order_acquire))
		{
			if (info->getTypeInfo() == id)
			{
				return info;
			}

			continue;
		}

		const llvm::PassInfo* info = __real__ZNK4llvm12PassRegistry11getPassInfoEPKv(registry, id);

		// "Not registered" is not kept, the pass can come later. When another thread took the slot first, the next question finds a place.
		if (const llvm::PassInfo* none = nullptr; info)
		{
			slot.compare_exchange_strong(none, info, std::memory_order_release, std::memory_order_relaxed);
		}

		return info;
	}

	return __real__ZNK4llvm12PassRegistry11getPassInfoEPKv(registry, id);
}

#endif
