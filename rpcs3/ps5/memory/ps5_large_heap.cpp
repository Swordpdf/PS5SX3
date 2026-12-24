// PS5SX3 (ps5sx3-tod-rsx round 2): ps5.yml "Large Heap", see ps5_large_heap.h. Since the clean-licence build (2026-12-04) the 2 MiB placement
// is the title heap's own (rpcs3/ps5/platform/runtime/heap/ps5_title_heap.cpp); here are the switch, the probe and the [MEM] text.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_large_heap.h"

#include "ps5/logging/ps5_log.h"

#ifndef RPCS3_PS5_HOST
#include "ps5/platform/runtime/heap/ps5_title_heap.h"
#endif

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <random>
#include <vector>

namespace ps5::mem
{
	namespace
	{
		std::string text(const char* format, ...) __attribute__((format(printf, 1, 2)));

		std::string text(const char* format, ...)
		{
			char buffer[512];
			va_list args;
			va_start(args, format);
			std::vsnprintf(buffer, sizeof(buffer), format, args);
			va_end(args);
			return buffer;
		}

		std::string mib(std::uint64_t bytes)
		{
			return text("%.1f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
		}

#ifndef RPCS3_PS5_HOST
		// A random cycle through the 16 KiB pages of a block, one cache line in each, chased with dependent loads: nanoseconds a step.
		// 8,192 pages (128 MiB) are four times what the TLB holds of 16 KiB pages and 64 of 2 MiB pages; the lines themselves (512 KiB)
		// stay in the caches, so the difference is the page walks.
		double chase(std::uint8_t* base, std::uint64_t size)
		{
			constexpr std::uint64_t c_stride = 0x4000;
			const std::uint64_t count = size / c_stride;
			std::vector<std::uint32_t> order(count);
			std::iota(order.begin(), order.end(), 0u);
			std::mt19937 rng(12345);
			std::shuffle(order.begin(), order.end(), rng);
			std::uniform_int_distribution<std::uint64_t> line(0, c_stride / 64 - 1);
			std::vector<std::uint64_t> where(count);

			for (std::uint64_t i = 0; i < count; i++)
			{
				where[i] = order[i] * c_stride + line(rng) * 64;
			}

			for (std::uint64_t i = 0; i < count; i++)
			{
				*reinterpret_cast<std::uint64_t*>(base + where[i]) = reinterpret_cast<std::uint64_t>(base + where[(i + 1) % count]);
			}

			std::uint64_t p = reinterpret_cast<std::uint64_t>(base + where[0]);

			for (std::uint64_t i = 0; i < count * 2; i++)
			{
				p = *reinterpret_cast<volatile std::uint64_t*>(p);
			}

			constexpr std::uint32_t c_steps = 1u << 20;
			const auto t0 = std::chrono::steady_clock::now();

			for (std::uint32_t i = 0; i < c_steps; i++)
			{
				p = *reinterpret_cast<volatile std::uint64_t*>(p);
			}

			const auto t1 = std::chrono::steady_clock::now();
			__asm__ volatile("" : : "r"(p));
			return std::chrono::duration<double, std::nano>(t1 - t0).count() / c_steps;
		}

		// Two blocks of the heap's own (allocations past dlmalloc's 32 MiB mmap threshold get a segment each): one made with the switch on,
		// then one with it off (16 KiB pages). Both are given back after.
		std::string probe()
		{
			constexpr std::size_t c_block = std::size_t{128} << 20;
			const std::uint64_t large_before = large_heap_stats().large_segments;
			auto* const large = static_cast<std::uint8_t*>(std::malloc(c_block));
			const bool large_mapped = large_heap_stats().large_segments != large_before;
			ps5_title_heap_set_large_pages(false);
			auto* const small = static_cast<std::uint8_t*>(std::malloc(c_block));
			ps5_title_heap_set_large_pages(true);

			if (!small || !large)
			{
				std::free(small);
				std::free(large);
				return "probe: the heap refused a 128 MiB block";
			}

			const double ns_small = chase(small, c_block - 0x10000);
			const double ns_large = chase(large, c_block - 0x10000);
			const std::string out = text("probe: random 16 KiB pages of 128 MiB blocks, %.1f ns a step in 64 KiB aligned segments (%p), %.1f ns in a 2 MiB aligned one (%p%s)",
				ns_small, static_cast<void*>(small), ns_large, static_cast<void*>(large), large_mapped ? "" : ": NOT mapped in 2 MiB pages");
			std::free(small);
			std::free(large);
			return out;
		}
#endif
	}

	void set_large_heap(bool on)
	{
#ifdef RPCS3_PS5_HOST
		if (on)
		{
			ps5::log::info("MEM", "Large Heap: the console's heap only (not in the host harness)");
		}
#else
		if (!on)
		{
			ps5::log::info("MEM", "Large Heap: false (the title heap in 16 KiB pages)");
			return;
		}

		ps5_title_heap_set_large_pages(true);
		ps5::log::info("MEM", "Large Heap: true (the title heap's new segments in 2 MiB pages); %s", probe().c_str());
#endif
	}

	bool large_heap()
	{
#ifdef RPCS3_PS5_HOST
		return false;
#else
		return ps5_title_heap_large_pages();
#endif
	}

	large_heap_counts large_heap_stats()
	{
		large_heap_counts c;
#ifndef RPCS3_PS5_HOST
		ps5_title_heap_large_counts h{};
		ps5_title_heap_get_large_counts(&h);
		c.large_segments = h.large_segments;
		c.large_bytes = h.large_bytes;
		c.small_segments = h.small_segments;
		c.small_bytes = h.small_bytes;
		c.rounded = h.rounded;
		c.rounded_extra = h.rounded_extra;
		c.refused = h.refused;
#endif
		return c;
	}

	std::string large_heap_text()
	{
		if (!large_heap())
		{
			return {};
		}

		const large_heap_counts c = large_heap_stats();
		return text("Large Heap: %llu segment(s) mapped in 2 MiB pages (%s), %llu not (%s); %llu request(s) rounded up to 2 MiB (+%s); %llu refused by the kernel",
			static_cast<unsigned long long>(c.large_segments), mib(c.large_bytes).c_str(), static_cast<unsigned long long>(c.small_segments), mib(c.small_bytes).c_str(),
			static_cast<unsigned long long>(c.rounded), mib(c.rounded_extra).c_str(), static_cast<unsigned long long>(c.refused));
	}
}
