// RPCS3-PS5 (v3.9, AI-assisted, 2026-11-05): ps5.yml "Fast System Time", the arithmetic (rpcs3/Emu/Cell/lv2/sys_time.cpp's
// get_system_time uses it; tools/ps5/tests/test-stream-copy-ps5.sh tests these very functions).
//
// RPCS3 turns the TSC into microseconds with three 64-bit divisions (exact_us below). fast_us does it with one 64x64->128-bit multiply by
// mul = ceil(2^64 * 10^6 / freq) and keeps the high 64 bits. Because mul is at least the exact ratio, fast_us is never below exact_us; the
// excess is tsc * (mul - 2^64 * 10^6 / freq) / 2^64 < tsc / 2^64 us, so fast_us is exact_us or exact_us + 1, the latter only when the exact
// value is within that excess below the next microsecond (under 2^-14 us while the TSC is under 2^50). fast_us grows with the TSC
// (monotonic) and, being never behind, can be switched on while the clock runs without stepping it back (switching it off could).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace ps5::fasttime
{
	// ceil(2^64 * 10^6 / freq); 0 (the divisions stay) for a frequency of 10^6 or less, where the ratio would not fit in 64 bits.
	constexpr std::uint64_t mul(std::uint64_t freq)
	{
		if (freq <= 1000000)
		{
			return 0;
		}

		const unsigned __int128 num = static_cast<unsigned __int128>(1000000) << 64;
		return static_cast<std::uint64_t>((num + (freq - 1)) / freq);
	}

	constexpr std::uint64_t fast_us(std::uint64_t tsc, std::uint64_t mul)
	{
		return static_cast<std::uint64_t>((static_cast<unsigned __int128>(tsc) * mul) >> 64);
	}

	// RPCS3's own (non-MSVC) formula, for the comparisons.
	constexpr std::uint64_t exact_us(std::uint64_t tsc, std::uint64_t freq)
	{
		return tsc / freq * 1000000ull + tsc % freq * 1000000ull / freq;
	}
}
