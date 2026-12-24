// RPCS3-PS5 (m49): boot.txt "mem-latency [MiB]", see ps5_memlatency.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/memory/ps5_memlatency.h"

#include "ps5/logging/ps5_log.h"
#include "ps5/memory/vm_ps5.h"
#include "util/vm.hpp"

#ifndef RPCS3_PS5_HOST
#include "ps5/platform/ps5_sce.h"
#endif

#include <algorithm>
#include <chrono>
#include <numeric>
#include <random>
#include <vector>

namespace ps5::memlatency
{
#ifdef RPCS3_PS5_HOST
	std::string run(u32)
	{
		return "mem-latency: the console's mappings only (not in the host harness)";
	}
#else
	namespace
	{
		constexpr u64 c_2m = 0x200000;

		// One element per page, the pages in a random cycle: each step is a new page, so the TLB's reach decides much of the time.
		// Returns nanoseconds per step.
		double chase(u8* base, u64 size, u64 stride, u32 steps)
		{
			const u64 count = size / stride;
			std::vector<u32> order(count);
			std::iota(order.begin(), order.end(), 0u);
			std::mt19937 rng(12345);
			std::shuffle(order.begin(), order.end(), rng);

			// A random offset inside each page (by cache lines), so the steps do not all land on one cache set.
			std::uniform_int_distribution<u64> line(0, stride / 64 - 1);
			std::vector<u64> where(count);

			for (u64 i = 0; i < count; i++)
			{
				where[i] = order[i] * stride + (stride >= 128 ? line(rng) * 64 : 0);
			}

			for (u64 i = 0; i < count; i++)
			{
				*reinterpret_cast<u64*>(base + where[i]) = reinterpret_cast<u64>(base + where[(i + 1) % count]);
			}

			// Warm up the caches and the page tables once around.
			u64 p = reinterpret_cast<u64>(base + where[0]);

			for (u64 i = 0; i < count; i++)
			{
				p = *reinterpret_cast<volatile u64*>(p);
			}

			const auto t0 = std::chrono::steady_clock::now();

			for (u32 i = 0; i < steps; i++)
			{
				p = *reinterpret_cast<volatile u64*>(p);
			}

			const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();

			if (p == 1)
			{
				ps5::log::info("MEMLAT", "(never)");
			}

			return ns / steps;
		}

		struct mapping
		{
			u8* at = nullptr;
			s64 phys = -1;
			u64 size = 0;
			void* range = nullptr;
			u64 range_size = 0;
			std::string error;
		};

		// size bytes of direct memory, 2 MiB aligned physically, mapped read-write at a 2 MiB aligned address (aligned = true) or at one
		// 64 KiB past it (false: no 2 MiB page can hold any of it).
		mapping make(u64 size, bool aligned)
		{
			mapping m;
			m.size = size;

			if (const s32 r = sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, c_2m, sce::direct_type_cpu, &m.phys); r != 0)
			{
				m.error = fmt::format("sceKernelAllocateDirectMemory(0x%x, 2 MiB aligned) = 0x%x", size, r);
				return m;
			}

			m.range_size = size + 2 * c_2m;

			if (const s32 r = sceKernelReserveVirtualRange(&m.range, m.range_size, 0, c_2m); r != 0)
			{
				m.error = fmt::format("sceKernelReserveVirtualRange(0x%x) = 0x%x", m.range_size, r);
				m.range = nullptr;
				return m;
			}

			const u64 base = (reinterpret_cast<u64>(m.range) + c_2m - 1) & ~(c_2m - 1);
			void* at = reinterpret_cast<void*>(aligned ? base : base + 0x10000);

			if (const s32 r = sceKernelMapDirectMemory(&at, size, sce::prot_cpu_read | sce::prot_cpu_write, sce::map_fixed, m.phys, aligned ? c_2m : sce::page_size); r != 0)
			{
				m.error = fmt::format("sceKernelMapDirectMemory(fixed, %s) = 0x%x", aligned ? "2 MiB aligned" : "64 KiB past 2 MiB", r);
				return m;
			}

			m.at = static_cast<u8*>(at);
			return m;
		}

		void drop(mapping& m)
		{
			if (m.at)
			{
				sceKernelMunmap(m.at, m.size);
			}

			if (m.range)
			{
				sceKernelMunmap(m.range, m.range_size);
			}

			if (m.phys >= 0)
			{
				sceKernelReleaseDirectMemory(m.phys, m.size);
			}

			m = mapping{};
		}
	}

	std::string run(u32 mib)
	{
		const u64 size = u64{std::clamp<u32>(mib, 16, 2048)} << 20;
		std::string text;
		const auto add = [&](const std::string& part)
		{
			text = text.empty() ? part : text + "; " + part;
			ps5::log::info("MEMLAT", "%s", part.c_str());
		};

		// The mappings, then (m49b) what RPCS3 does to guest memory after mapping it: everything to no access, then the allocations back to
		// read-write piece by piece (does the kernel keep, or rebuild, its 2 MiB pages?).
		struct variant
		{
			const char* name;
			bool aligned;
			u64 piece; // 0: no protection changes; 1: back to read-write in one call; else that many bytes at a time
		};

		static constexpr variant variants[] =
		{
			{"misaligned (64 KiB past 2 MiB)", false, 0},
			{"2 MiB aligned", true, 0},
			{"2 MiB aligned, then no access, then read-write in one call", true, 1},
			{"2 MiB aligned, then no access, then read-write 1 MiB at a time", true, 1u << 20},
			{"2 MiB aligned, then no access, then read-write 64 KiB at a time", true, 0x10000},
		};

		for (const variant& v : variants)
		{
			mapping m = make(size, v.aligned);

			if (!m.at)
			{
				add(fmt::format("%s: %s", v.name, m.error));
				drop(m);
				continue;
			}

			if (v.piece)
			{
				sceKernelMprotect(m.at, size, 0);
				const u64 piece = v.piece == 1 ? size : v.piece;

				for (u64 at = 0; at < size; at += piece)
				{
					sceKernelMprotect(m.at + at, piece, sce::prot_cpu_read | sce::prot_cpu_write);
				}
			}

			const double small = chase(m.at, 16u << 20, 0x4000, 4'000'000);
			const double big_4k = chase(m.at, size, 0x1000, 4'000'000);
			const double big_16k = chase(m.at, size, 0x4000, 4'000'000);
			add(fmt::format("%s (%u MiB at %p): %.1f ns a step in 16 MiB, %.1f ns over %u MiB page by page (4 KiB), %.1f ns by 16 KiB pages",
				v.name, static_cast<u32>(size >> 20), m.at, small, big_4k, static_cast<u32>(size >> 20), big_16k));
			drop(m);
		}

		// m50: the way guest memory is really made: a utils::shm (with "Large Pages", 2 MiB aligned direct memory with slack) viewed 64 KiB
		// past a 2 MiB boundary, as RPCS3 views its main memory block (0x10000).
		{
			void* range = nullptr;
			const u64 range_size = size + 2 * c_2m;

			if (const s32 r = sceKernelReserveVirtualRange(&range, range_size, 0, c_2m); r != 0)
			{
				add(fmt::format("utils::shm view: sceKernelReserveVirtualRange(0x%x) = 0x%x", range_size, r));
			}
			else
			{
				const u64 at = ((reinterpret_cast<u64>(range) + c_2m - 1) & ~(c_2m - 1)) + 0x10000;

				{
					utils::shm obj(size - 0x10000);
					u8* const view = obj.map(reinterpret_cast<void*>(at), utils::protection::rw);

					if (!view)
					{
						add("utils::shm view: the mapping failed (see the [MEM] lines)");
					}
					else
					{
						const double small = chase(view, 16u << 20, 0x4000, 4'000'000);
						const double big_16k = chase(view, size - 0x10000 - 0x4000, 0x4000, 4'000'000);
						add(fmt::format("utils::shm view 64 KiB past 2 MiB, Large Pages %s (%u MiB at %p): %.1f ns a step in 16 MiB, %.1f ns by 16 KiB pages",
							ps5::mem::large_pages() ? "on" : "off", static_cast<u32>(size >> 20), view, small, big_16k));
						obj.unmap(view);
					}
				}

				sceKernelMunmap(range, range_size);
			}
		}

		return text;
	}
#endif
}
