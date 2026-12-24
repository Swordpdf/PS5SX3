// PS5SX3 TB18: the PPU's single-precision loads and stores of a NaN, bit for bit (tools/ps5/tests/test-single-nan-ps5.sh).
//
// The PPU's floating-point registers hold doubles: lfs, lfsu, lfsx and lfsux widen the word they load to a double, stfs, stfsu, stfsx and
// stfsux narrow the register to the word they store. For a NaN both only move bits (PowerPC Book I, "Floating-Point Load Instructions" and
// "Floating-Point Store Instructions"): the load keeps the sign, gives exponent 0x7ff and puts the word's 23 fraction bits at the top of the
// double's 52; the store takes the sign, exponent 0xff and the top 23 fraction bits back. No exception, no quieting: a signalling NaN (the
// fraction's top bit clear) stays one, and any word loaded with lfs and stored with stfs comes back as it was. The x86 conversions RPCS3
// does them with (cvtss2sd and cvtsd2ss; LLVM's fpext and fptrunc) set the quiet bit instead, so a word in 0x7f800001-0x7fbfffff or
// 0xff800001-0xffbfffff copied through a float register changes. Call of Duty Classic's third mission (dawnville) does not load ("COM
// ERROR - Max number of disconnected paths exceeded", upstream RPCS3 #14261), as its Xbox 360 release did not on Xenia until Xenia Canary
// PR #1055 kept the bit through its single/double conversions.
//
// "PPU Exact Single NaN Loads and Stores" (Emu/system_config.h, off by default; the game's shipped configuration turns it on) converts a
// NaN with the functions below in the interpreter (Emu/Cell/PPUInterpreter.cpp) and with the same bits in the recompiler's code
// (Emu/Cell/PPUTranslator.cpp, SetFprFromSingle and GetFprAsSingle). Every other value is converted as before, denormals and RPCS3's
// DAZ/FTZ setting included. A double NaN whose top 23 fraction bits are all 0 (only a signalling NaN loaded as a double can be one) is
// stored as the infinity of its sign, as on the PPU, which takes the bits as they are; x86 would store a quiet NaN.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <bit>
#include <cstdint>

namespace ps5::single_nan
{
	// A single-precision word that is a NaN: exponent 0xff, a fraction that is not 0.
	constexpr bool is_nan_word(std::uint32_t word)
	{
		return (word & 0x7fffffffu) > 0x7f800000u;
	}

	// A double that is a NaN: exponent 0x7ff, a fraction that is not 0.
	constexpr bool is_nan_double(std::uint64_t bits)
	{
		return (bits & 0x7fffffffffffffffull) > 0x7ff0000000000000ull;
	}

	// lfs of a NaN word: the register's bits (sign, exponent 0x7ff, the word's fraction shifted up by 29; the quiet bit as it was).
	constexpr std::uint64_t load_nan(std::uint32_t word)
	{
		return (std::uint64_t{word & 0x80000000u} << 32) | 0x7ff0000000000000ull | (std::uint64_t{word & 0x007fffffu} << 29);
	}

	// stfs of a NaN register: the word's bits (sign, exponent 0xff, the top 23 bits of the fraction; the quiet bit as it was).
	constexpr std::uint32_t store_nan(std::uint64_t bits)
	{
		return static_cast<std::uint32_t>((bits >> 32) & 0x80000000u) | 0x7f800000u | static_cast<std::uint32_t>((bits >> 29) & 0x007fffffu);
	}

	// The register lfs gives for a word: a NaN by its bits, any other value as the host converts it.
	inline double load_single(float value)
	{
		const std::uint32_t word = std::bit_cast<std::uint32_t>(value);
		return is_nan_word(word) ? std::bit_cast<double>(load_nan(word)) : static_cast<double>(value);
	}

	// The word stfs stores for a register: a NaN by its bits, any other value as the host converts it.
	inline float store_single(double value)
	{
		const std::uint64_t bits = std::bit_cast<std::uint64_t>(value);
		return is_nan_double(bits) ? std::bit_cast<float>(store_nan(bits)) : static_cast<float>(value);
	}
}
