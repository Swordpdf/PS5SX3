// PS5SX3 TB19: a limit on lines that repeat in RPCS3.log (util/logs.cpp, logs::message::broadcast; tools/ps5/tests/test-log-repeat-ps5.sh).
//
// A Force Unleashed report's RPCS3.log holds about 2.34 million "sys_fs: sys_fs_fstat(fd=3, ...)" warnings from one thread in 85 s: the log
// filled up to its size cap with them and the part of the session after that (the gameplay) was never written. So a line of one call site
// (one channel and level, one format string: the key is their addresses, no text is compared) is written at most per_second times a second;
// the rest of that second is dropped, and the first line of that call site in a later second is preceded by one line that says how many were
// dropped ("12345 more of: <format> (rate-limited)"). Error lines have a higher limit (errors_per_second); fatal and "always" ones are never
// limited: the caller does not ask.
//
// Cheap on the hot path: a fixed table of slots found by a hash of the key, a few relaxed atomics, no lock, no allocation. A key whose slots
// are all taken by other keys is never limited. The counts are what all threads logged together.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace ps5::logrepeat
{
	constexpr std::uint32_t per_second = 200; // lines of one call site written in one second
	constexpr std::uint32_t errors_per_second = 1000; // the same for error lines: more than one thread could write while each went to klog too
	constexpr std::size_t slot_count = 1024;  // call sites tracked at once (a power of two)
	constexpr std::size_t probe_count = 8;    // slots a key may take, from its hash on

	struct verdict
	{
		bool keep = true;               // write this line
		std::uint64_t dropped_before = 0; // lines of this key dropped in earlier seconds, to be said in one line before this one
	};

	class limiter
	{
		struct slot
		{
			std::atomic<std::uintptr_t> key{0};
			std::atomic<std::uint64_t> window{0}; // the second (high 40 bits) and the lines counted in it (low 24 bits)
			std::atomic<std::uint64_t> dropped{0};
		};

		static constexpr std::uint64_t count_bits = 24;
		static constexpr std::uint64_t count_mask = (std::uint64_t{1} << count_bits) - 1;

		slot m_slots[slot_count];

		static std::size_t hash(std::uintptr_t key)
		{
			std::uint64_t h = static_cast<std::uint64_t>(key);
			h ^= h >> 33;
			h *= 0xff51afd7ed558ccdull;
			h ^= h >> 33;
			return static_cast<std::size_t>(h);
		}

		slot* find(std::uintptr_t key)
		{
			const std::size_t start = hash(key);

			for (std::size_t i = 0; i < probe_count; i++)
			{
				slot& s = m_slots[(start + i) & (slot_count - 1)];
				std::uintptr_t now = s.key.load(std::memory_order_relaxed);

				if (now == key)
				{
					return &s;
				}

				if (now == 0 && s.key.compare_exchange_strong(now, key, std::memory_order_relaxed))
				{
					return &s;
				}

				if (now == key) // (another thread took it for the same key)
				{
					return &s;
				}
			}

			return nullptr;
		}

	public:
		// key: the call site (never 0); second: the time in whole seconds (any monotonic count); limit: the lines kept in one second.
		verdict admit(std::uintptr_t key, std::uint64_t second, std::uint32_t limit = per_second)
		{
			slot* const s = key ? find(key) : nullptr;

			if (!s)
			{
				return {};
			}

			std::uint64_t w = s->window.load(std::memory_order_relaxed);

			while ((w >> count_bits) != second)
			{
				// The first line of a new second: the count starts again, and what the earlier seconds dropped is said now.
				if (s->window.compare_exchange_weak(w, (second << count_bits) | 1, std::memory_order_relaxed))
				{
					return {true, s->dropped.exchange(0, std::memory_order_relaxed)};
				}
			}

			// (over the limit: counted no more, so that the count never runs into the second's bits)
			if ((w & count_mask) >= limit)
			{
				s->dropped.fetch_add(1, std::memory_order_relaxed);
				return {false, 0};
			}

			const std::uint64_t counted = (s->window.fetch_add(1, std::memory_order_relaxed) & count_mask) + 1;

			if (counted <= limit)
			{
				return {};
			}

			s->dropped.fetch_add(1, std::memory_order_relaxed);
			return {false, 0};
		}
	};
}
