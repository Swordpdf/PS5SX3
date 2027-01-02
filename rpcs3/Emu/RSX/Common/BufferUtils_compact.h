#pragma once

// PS5SX3: upstream RPCS3's file (84da73b, 016a38d, 8016326) without its ARM versions, which this program does not build.
// For BufferUtils.cpp, which defines AVX2_FUNC and the byte swap masks.

namespace
{
	template <usz Bytes, usz Lanes>
	constexpr auto make_compress_table()
	{
		std::array<std::array<u8, 16>, 1u << Lanes> table{};

		for (usz mask = 0; mask < table.size(); ++mask)
		{
			table[mask].fill(0xff);
			usz out = 0;

			for (usz lane = 0; lane < Lanes; ++lane)
			{
				if (mask & (1u << lane))
				{
					for (usz byte = 0; byte < Bytes; ++byte)
					{
						table[mask][out++] = static_cast<u8>(lane * Bytes + byte);
					}
				}
			}
		}

		return table;
	}

	alignas(64) constexpr auto s_compress_u16 = make_compress_table<2, 8>();

	alignas(64) constexpr auto s_compress_u32_avx2 = []
	{
		std::array<std::array<u32, 8>, 256> table{};

		for (u32 mask = 0; mask < 256; ++mask)
		{
			u32 out = 0;

			for (u32 lane = 0; lane < 8; ++lane)
			{
				if (mask & (1u << lane))
				{
					table[mask][out++] = lane;
				}
			}
		}

		return table;
	}();

	template <typename T>
	AVX2_FUNC std::tuple<T, T, u32> upload_swapped_avx2_skip_restart(std::span<to_be_t<const T>> src, std::span<T> dst, T restart_index)
	{
		const u32 count = ::size32(src);
		u32 i = 0;
		u32 written = 0;
		auto min = _mm256_set1_epi32(-1);
		auto max = _mm256_setzero_si256();
		const auto swap = _mm256_broadcastsi128_si256(sizeof(T) == 2 ? s_bswap_u16_mask : s_bswap_u32_mask);
		const auto restart = sizeof(T) == 2 ? _mm256_set1_epi16(restart_index) : _mm256_set1_epi32(restart_index);
		constexpr u32 lanes = 32 / sizeof(T);

		for (; count - i >= lanes; i += lanes)
		{
			const auto raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src.data() + i));
			const auto value = _mm256_shuffle_epi8(raw, swap);

			if constexpr (sizeof(T) == 2)
			{
				const auto removed = _mm256_cmpeq_epi16(value, restart);
				min = _mm256_min_epu16(min, _mm256_or_si256(value, removed));
				max = _mm256_max_epu16(max, _mm256_andnot_si256(removed, value));
				const auto lo_mask = _mm256_castsi256_si128(removed);
				const auto hi_mask = _mm256_extracti128_si256(removed, 1);
				const u32 mask = static_cast<u32>(~_mm_movemask_epi8(_mm_packs_epi16(lo_mask, hi_mask))) & 0xffff;
				const u32 lo = mask & 255;
				const u32 hi = mask >> 8;
				const auto a = _mm_shuffle_epi8(_mm256_castsi256_si128(value), _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_compress_u16[lo].data())));
				const auto b = _mm_shuffle_epi8(_mm256_extracti128_si256(value, 1), _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_compress_u16[hi].data())));
				_mm_storeu_si128(utils::bless<__m128i>(dst.data() + written), a);
				written += std::popcount(lo);
				_mm_storeu_si128(utils::bless<__m128i>(dst.data() + written), b);
				written += std::popcount(hi);
			}
			else
			{
				const auto removed = _mm256_cmpeq_epi32(value, restart);
				min = _mm256_min_epu32(min, _mm256_or_si256(value, removed));
				max = _mm256_max_epu32(max, _mm256_andnot_si256(removed, value));
				const u32 mask = static_cast<u32>(~_mm256_movemask_ps(_mm256_castsi256_ps(removed))) & 255;
				const auto indices = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_compress_u32_avx2[mask].data()));
				const auto packed = _mm256_permutevar8x32_epi32(value, indices);
				_mm256_storeu_si256(reinterpret_cast<__m256i*>(dst.data() + written), packed);
				written += std::popcount(mask);
			}
		}

		T min_index, max_index;
		if constexpr (sizeof(T) == 2)
		{
			const auto min128 = _mm_min_epu16(_mm256_castsi256_si128(min), _mm256_extracti128_si256(min, 1));
			const auto max128 = _mm_max_epu16(_mm256_castsi256_si128(max), _mm256_extracti128_si256(max, 1));
			min_index = static_cast<T>(_mm_cvtsi128_si32(_mm_minpos_epu16(min128)));
			max_index = static_cast<T>(~_mm_cvtsi128_si32(_mm_minpos_epu16(_mm_xor_si128(max128, _mm_set1_epi32(-1)))));
		}
		else
		{
			auto min128 = _mm_min_epu32(_mm256_castsi256_si128(min), _mm256_extracti128_si256(min, 1));
			auto max128 = _mm_max_epu32(_mm256_castsi256_si128(max), _mm256_extracti128_si256(max, 1));
			min128 = _mm_min_epu32(min128, _mm_shuffle_epi32(min128, _MM_SHUFFLE(1, 0, 3, 2)));
			max128 = _mm_max_epu32(max128, _mm_shuffle_epi32(max128, _MM_SHUFFLE(1, 0, 3, 2)));
			min128 = _mm_min_epu32(min128, _mm_shuffle_epi32(min128, _MM_SHUFFLE(2, 3, 0, 1)));
			max128 = _mm_max_epu32(max128, _mm_shuffle_epi32(max128, _MM_SHUFFLE(2, 3, 0, 1)));
			min_index = static_cast<T>(_mm_cvtsi128_si32(min128));
			max_index = static_cast<T>(_mm_cvtsi128_si32(max128));
		}

		for (; i < count; ++i)
		{
			const T value = src[i];
			if (value != restart_index)
			{
				min_index = std::min(min_index, value);
				max_index = std::max(max_index, value);
				dst[written++] = value;
			}
		}

		return {min_index, max_index, written};
	}
} // namespace
