// RPCS3-PS5 (v3.9, AI-assisted, 2026-11-05): a copy into memory the GPU reads, made with streaming (non-temporal) stores.
//
// God of War: Ascension's heavy spot (BCES01741, savestate 1_6, 4K on the Pro) is held by the RSX thread, and its biggest single cost is
// the vertex copy: about 3,900 copies a frame from guest memory into the attribute ring, 3.7 ms of a 41 ms frame (the frame profiler's
// "vertex copy"; memcpy under rsx::draw_command_processor::write_vertex_data_to_memory, 8.5% of the thread in the host profile). The ring is
// RADV's host-visible coherent memory, which the CPU maps write-combined: such memory takes whole 64-byte lines in one burst, and libc's
// memcpy may write it in pieces (overlapping head and tail stores, `rep movsb`) that break the combining.
//
// stream_copy: the head up to the destination's first 64-byte boundary and the tail (under 64 bytes) by memcpy; every whole line between
// by two 32-byte unaligned loads and two 32-byte non-temporal stores; an SFENCE after the last of them. Any destination stays correct: on
// cached memory the non-temporal stores bypass the cache (and evict a line they meet there), and the SFENCE orders them before every store
// after the copy, as the plain stores memcpy makes. Source and destination must not overlap (memcpy's rule).
//
// ps5.yml "RSX Stream Copy Min Bytes" (rpcs3/Emu/RSX/RSXOffload.cpp, dma_manager::copy): the vertex array copies made on the RSX thread of
// at least this many bytes go through it; 0, the default, leaves every copy to memcpy. A Title Step may set it for one game.
// tools/ps5/tests/test-stream-copy-ps5.sh checks it against memcpy for every length up to 1,100 bytes at every alignment, and larger ones.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__AVX__)
#include <immintrin.h>
#endif

namespace ps5
{
	inline void stream_copy(void* dst, const void* src, std::size_t n)
	{
#if defined(__AVX__)
		auto d = static_cast<unsigned char*>(dst);
		auto s = static_cast<const unsigned char*>(src);

		// The bytes before the destination's first 64-byte boundary.
		const std::size_t head = (0u - reinterpret_cast<std::uintptr_t>(d)) & 63u;

		if (n < head + 64)
		{
			// Not one whole line to stream.
			std::memcpy(d, s, n);
			return;
		}

		std::memcpy(d, s, head);
		d += head;
		s += head;
		n -= head;

		for (; n >= 64; n -= 64, d += 64, s += 64)
		{
			const __m256i lo = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
			const __m256i hi = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
			_mm256_stream_si256(reinterpret_cast<__m256i*>(d), lo);
			_mm256_stream_si256(reinterpret_cast<__m256i*>(d + 32), hi);
		}

		_mm_sfence();
		std::memcpy(d, s, n);
#else
		std::memcpy(dst, src, n);
#endif
	}
}
