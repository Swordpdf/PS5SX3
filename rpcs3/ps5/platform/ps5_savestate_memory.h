// RPCS3-PS5 (PS5SX3): how much memory a savestate's capture may take on the console (Emu/System.cpp, ps5/platform/ps5_savestate.cpp).
//
// The capture writes the state through RPCS3's zstd writer (util/serialization_ext.cpp): the state goes out in chunks of 16 MiB, each one
// compressed on one of utils::get_thread_count() - 1 threads (12 on the console) and written in order. Nothing bounded what the threads
// held, and the capture feeds them as fast as it copies memory: per thread a chunk queued (a vector that grew past 16 MiB by doubling: a
// 32 MiB block), the chunk being compressed, a compress buffer of the chunk's size moved on with the result, the result waiting for the
// file, and the zstd context; 80-100 MiB a thread, about 1 GiB for twelve. GoW Ascension at 4K on the Pro, 2026-11-04: the title heap grew
// by 1.0 GiB in the first 1.4 s of the save that worked (7.5 GiB free) and by 1.2 GiB in 0.23 s of the one that did not: 1.2 GiB of direct
// memory free (RADV held 7.8 GiB at Resolution Scale 300), the capture's next 16 MiB had none, std::bad_alloc in "Emu State Capture
// Thread", and the title ended (a 57 MB temporary file left behind).
//
// The plan, made from the console's free direct memory when the capture starts: the capture may take half of what is free past
// c_reserve, at most c_max_budget; as many compressing threads as fit in that with their own buffers (c_thread_fixed) and room for a
// chunk and its result each; the chunks in flight (handed to the threads, or their results not yet in the file) held to what is left.
// The writer gets these limits (compressed_zstd_serialization_file_handler::set_write_limits). Below c_min_free the save is not tried
// at all, before the game is stopped, and the game goes on. minimal: the second try after a capture that ran out of memory anyway, one
// thread and one chunk in flight.
//
// Header only, no RPCS3: tools/ps5/tests/test-savestate-memory-ps5.sh tests it, and runs the writer with these limits.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>

namespace ps5::savestate
{
	inline constexpr std::uint64_t c_mib = std::uint64_t{1} << 20;

	// The capture's buffer, reserved again each time it hands a chunk over: the 16 MiB the serial hands over at (utils::serial::breathe),
	// the 4 MiB of file data the TAR writer adds at a time on the console (Loader/TAR.cpp), and a MiB for what comes between two breathes
	// (vm::save: at most 256 KiB of memory and its bitmap).
	inline constexpr std::uint64_t c_chunk_reserve = 21 * c_mib;

	// A compressing thread's own memory: its zstd context at level 8 (ZSTD_estimateCCtxSize(8), the test checks it is below 12 MiB) and
	// its compress buffer, ZSTD_compressBound of a chunk, kept from one chunk to the next.
	inline constexpr std::uint64_t c_zstd_context = 12 * c_mib;
	inline constexpr std::uint64_t c_thread_fixed = c_zstd_context + c_chunk_reserve + c_mib;

	// Left to everything else while the state is written (the frontend, the PS5SX3 Helper's connection, the heap's 16 MiB segments).
	inline constexpr std::uint64_t c_reserve = 128 * c_mib;

	// Less than this free and the save is refused before the game stops: the smallest capture (minimal) takes about 100 MiB.
	inline constexpr std::uint64_t c_min_free = 256 * c_mib;

	// The most a capture takes when memory is plenty (twelve threads fit: as fast as RPCS3's own writer).
	inline constexpr std::uint64_t c_max_budget = 1024 * c_mib;

	struct capture_memory_plan
	{
		std::uint64_t free_bytes = 0;    // the console's free direct memory the plan was made from
		std::uint64_t budget_bytes = 0;  // what the capture may take
		std::uint32_t threads = 1;       // compressing threads
		std::uint64_t pending_bytes = 0; // the chunks handed to them and their results not yet written, at most (the writer waits past it)
		std::uint64_t chunk_reserve = 0; // the capture's buffer, reserved again after each chunk
		bool can_save = false;           // false: too little memory to try (the game goes on)
	};

	// default_threads: the writer's own count (utils::get_thread_count() - 1).
	constexpr capture_memory_plan plan_capture_memory(std::uint64_t free_bytes, std::uint32_t default_threads, bool minimal = false)
	{
		capture_memory_plan plan{};
		plan.free_bytes = free_bytes;
		plan.chunk_reserve = c_chunk_reserve;
		plan.can_save = free_bytes >= c_min_free;

		const std::uint64_t usable = free_bytes > c_reserve ? free_bytes - c_reserve : 0;
		plan.budget_bytes = std::min<std::uint64_t>(usable / 2, c_max_budget);

		// A thread's own buffers, and a chunk and its result in flight for it
		const std::uint64_t per_thread = c_thread_fixed + 2 * c_chunk_reserve;
		const std::uint64_t most = std::max<std::uint32_t>(default_threads, 1);
		plan.threads = minimal ? 1 : static_cast<std::uint32_t>(std::clamp<std::uint64_t>(plan.budget_bytes / per_thread, 1, most));

		// What the threads' buffers and the capture's own leave of the budget, and never less than one chunk and its result
		const std::uint64_t fixed = plan.threads * c_thread_fixed + c_chunk_reserve;
		const std::uint64_t left = plan.budget_bytes > fixed ? plan.budget_bytes - fixed : 0;
		plan.pending_bytes = minimal ? 2 * c_chunk_reserve : std::max<std::uint64_t>(left, 2 * c_chunk_reserve);

		return plan;
	}

	// The most the capture holds with the plan: the threads' own buffers, the chunks in flight and the capture's buffer.
	constexpr std::uint64_t plan_peak_bytes(const capture_memory_plan& plan)
	{
		return plan.threads * c_thread_fixed + plan.pending_bytes + plan.chunk_reserve;
	}
}
