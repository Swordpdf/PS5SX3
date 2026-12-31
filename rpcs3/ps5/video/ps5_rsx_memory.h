// RPCS3-PS5 (TB6, AI-assisted): what the Vulkan renderer holds in memory, counted where it is made and freed, for the [MEM] heartbeat line
// (ps5_main.cpp), the session log's columns and its summary (ps5/platform/ps5_sessionlog.h).
//
// Why: the title heap (the payload SDK's malloc, direct memory mapped whole: nothing is committed lazily on the console) grew without end
// in every game. In TB5's reports it grew 0.77 MiB for every new mapping in the GPU's 32-bit window (the in-session slope, R^2 0.98 over
// 177 sessions), and a pipeline's two descriptor pools are two such mappings, made when it first draws. Each vk::glsl::program has a vertex and
// a fragment descriptor table (VKProgramBuffer.h links the game's pipelines with SEPARATE_SHADER_OBJECTS), and each table's
// vk::descriptor_set reserved 16384 + 64 entries of three staging arrays at its first use (vkutils/descriptors.cpp init(): 24 + 8 + 24
// bytes an entry, 0.88 MiB a set, 1.76 MiB a pipeline), kept until the game ends: a game that has drawn with 3000 pipelines held 5 GiB in
// them. A PC never notices (the untouched pages of a big malloc cost nothing there). vkutils/descriptors.h reserves 256 + 64 on the PS5
// now (17.5 KiB a set), and vk::glsl::shader drops its GLSL and SPIR-V once the module is made. These counters let the next reports show it:
//
//   [RPCS3-PS5][MEM] heartbeat (running), 5310 frames flipped: renderer: 2510 pipelines (2604 made); descriptor staging 5013 sets,
//       85.7 MiB (12 early flushes, 0 grown); descriptor pools 5013 (5371 sub-pools for 113264 sets, 5498 made); RADV buffers 3021.4 MiB;
//       RPCS3's Vulkan memory 2510.2 MiB (texture cache 610.0, render targets 1210.5)
//   the session CSV's last columns: pipelines, desc_staging_mib, desc_subpools, radv_mib, vk_mib, tex_mib, rtt_mib
//   the session's summary: "summary: the renderer at the most: ...; from a minute after the first frame on the title heap grew X MiB
//       while N pipelines were made (K KiB a pipeline)" (before the fix: about 1800 KiB a pipeline)
//
// pipelines: vk::glsl::program objects alive (the game's pipelines in the program cache, and RPCS3's own few: overlays, compute passes,
// the shader interpreter); descriptor staging: the sets whose staging arrays exist and those arrays' bytes; early flushes: commits that
// wrote the set's pending descriptor writes first so that the commit fits in the arrays (descriptor_set::ps5_make_room); descriptor pools:
// vk::descriptor_pool objects, their VkDescriptorPool sub-pools and the sets those can hold (each sub-pool is a RADV buffer in the 32-bit
// window); RADV buffers: the direct memory of every buffer RADV-PS5's winsys made (radv_ps5_allocated_bytes: RPCS3's images and buffers,
// the descriptor pools, the shader arenas, ...); RPCS3's Vulkan memory: all that RPCS3's own accounting (vk::vmm) holds over every
// memory type, read at the flip the session log asks (VKPresent.cpp), and of it the texture cache's and the surface store's (render
// targets) pools. RADV buffers less RPCS3's Vulkan memory is the driver's own (and the allocator's unused room in its blocks).
//
// The counters are relaxed atomics, touched where the objects are made and freed (a pipeline, a set's first use, a descriptor pool) and at
// an early flush, never on every draw. They do not need the Vulkan renderer: without it (the host harness) everything reads 0.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

// RADV-PS5's winsys (src/amd/vulkan/winsys/ps5/radv_ps5_bo.c): the direct memory its buffers hold (imported and sparse ones excepted).
// Weak: a link without RADV (the host harness) has none, and the address is then null.
extern "C" std::uint64_t radv_ps5_allocated_bytes __attribute__((weak));

// TB7 (tools/ps5/radv/0002-radv-ps5-memory-by-kind.patch): the same by kind, and the buffers of each kind (the kinds: k_radv_kind_names).
// Weak too: an archive without the patch (and the host harness) has none.
extern "C" std::uint64_t radv_ps5_allocated_by_kind[] __attribute__((weak));
extern "C" std::uint64_t radv_ps5_buffers_by_kind[] __attribute__((weak));

namespace ps5::rsxmem
{
	struct counters
	{
		std::atomic<std::int64_t> pipelines{0};         // vk::glsl::program objects alive (VKProgramPipeline.cpp)
		std::atomic<std::uint64_t> pipelines_made{0};   // made since the title started
		std::atomic<std::int64_t> staging_sets{0};      // descriptor sets whose staging arrays exist (vkutils/descriptors.cpp)
		std::atomic<std::int64_t> staging_bytes{0};     // the bytes those arrays reserve
		std::atomic<std::uint64_t> staging_flushes{0};  // commits that wrote the pending writes first, to fit (ps5_make_room)
		std::atomic<std::uint64_t> staging_grows{0};    // arrays made bigger for a commit larger than them (none expected)
		std::atomic<std::int64_t> pools{0};             // vk::descriptor_pool objects alive
		std::atomic<std::int64_t> subpools{0};          // their VkDescriptorPool objects
		std::atomic<std::int64_t> subpool_sets{0};      // the descriptor sets those can hold
		std::atomic<std::uint64_t> subpools_made{0};    // VkDescriptorPool objects made since the title started
		// PS5SX3 TB19: the RSX thread's idle time (empty FIFO, jump to self, NV406E semaphore waits) in microseconds since the renderer
		// started, and the start (get_system_time) of the wait still open (0: none); rsx::thread::ps5_publish_idle. The session log's
		// rsx_busy = 1 - idle / wall over each row: the RSX thread's CPU (cpu_rsx) is a full core while it yields or spins on nothing.
		std::atomic<std::uint64_t> rsx_idle_us{0};
		std::atomic<std::uint64_t> rsx_idle_since_us{0};
		// PS5SX3 (AI-assisted, 2026-12-31): the page locks of render targets the RSX thread carried out while it waited for the game, the waits that
		// had any, and those in which the game then read such a page (rsx::thread::ps5_idle_page_locks).
		std::atomic<std::uint64_t> idle_locks{0};
		std::atomic<std::uint64_t> idle_lock_waits{0};
		std::atomic<std::uint64_t> idle_lock_reads{0};
		std::atomic<std::uint64_t> vk_bytes{0};         // all of RPCS3's Vulkan memory (vk::vmm, every memory type), at the last flip asked
		std::atomic<std::uint64_t> tex_bytes{0};        // ... of it the texture cache's pool
		std::atomic<std::uint64_t> rtt_bytes{0};        // ... and the surface store's (render targets, depth buffers)
		std::atomic<std::uint32_t> host_labels{0};      // TB16.5: host-sync labels alive (vk::event, host domain; vkutils/sync.cpp)
		std::atomic<std::uint32_t> host_labels_peak{0}; // ... the most alive at once
		std::atomic<std::uint32_t> host_label_chunks{0}; // ... the 64 KiB buffers holding them (16384 labels each)
	};

	inline counters g_counters;

	// The direct memory of RADV-PS5's buffers now (0 without RADV).
	inline std::uint64_t radv_bytes()
	{
		return &radv_ps5_allocated_bytes ? __atomic_load_n(&radv_ps5_allocated_bytes, __ATOMIC_RELAXED) : 0;
	}

	// TB7: RADV-PS5's buffers by kind (RADV's priority, and whether the buffer is in the 32-bit window), in the winsys's order. The
	// application's kind is RPCS3's own Vulkan memory as the driver sees it; the rest is the driver's (TB6: 2.3 to 3.4 GB of it in God of
	// War: Ascension, unexplained, while other games kept a few hundred MiB).
	inline constexpr int k_radv_kinds = 7;
	inline constexpr const char* k_radv_kind_names[k_radv_kinds] = {"application", "query pools", "descriptor pools", "uploads and fences",
		"shader arenas", "scratch and command streams", "other"};

	// "; RADV by kind: application 486.2 MiB (120), ..." (empty without the patched winsys).
	inline std::string radv_kinds_text()
	{
		if (!&radv_ps5_allocated_by_kind || !&radv_ps5_buffers_by_kind)
		{
			return {};
		}

		std::string out = "; RADV by kind:";

		for (int i = 0; i < k_radv_kinds; i++)
		{
			char part[96];
			const std::uint64_t bytes = __atomic_load_n(&radv_ps5_allocated_by_kind[i], __ATOMIC_RELAXED);
			const std::uint64_t count = __atomic_load_n(&radv_ps5_buffers_by_kind[i], __ATOMIC_RELAXED);
			std::snprintf(part, sizeof(part), "%s %s %.1f MiB (%llu)", i ? "," : "", k_radv_kind_names[i], static_cast<double>(bytes) / 1048576.0,
				static_cast<unsigned long long>(count));
			out += part;
		}

		return out;
	}

	struct snapshot
	{
		std::int64_t pipelines = 0;
		std::uint64_t pipelines_made = 0;
		std::int64_t staging_sets = 0;
		std::int64_t staging_bytes = 0;
		std::uint64_t staging_flushes = 0;
		std::uint64_t staging_grows = 0;
		std::int64_t pools = 0;
		std::int64_t subpools = 0;
		std::int64_t subpool_sets = 0;
		std::uint64_t subpools_made = 0;
		std::uint64_t vk_bytes = 0;
		std::uint64_t tex_bytes = 0;
		std::uint64_t rtt_bytes = 0;
		std::uint64_t radv_bytes = 0;
		std::uint32_t host_labels = 0;
		std::uint32_t host_labels_peak = 0;
		std::uint32_t host_label_chunks = 0;
	};

	inline snapshot read()
	{
		const counters& c = g_counters;
		snapshot s;
		s.pipelines = c.pipelines.load(std::memory_order_relaxed);
		s.pipelines_made = c.pipelines_made.load(std::memory_order_relaxed);
		s.staging_sets = c.staging_sets.load(std::memory_order_relaxed);
		s.staging_bytes = c.staging_bytes.load(std::memory_order_relaxed);
		s.staging_flushes = c.staging_flushes.load(std::memory_order_relaxed);
		s.staging_grows = c.staging_grows.load(std::memory_order_relaxed);
		s.pools = c.pools.load(std::memory_order_relaxed);
		s.subpools = c.subpools.load(std::memory_order_relaxed);
		s.subpool_sets = c.subpool_sets.load(std::memory_order_relaxed);
		s.subpools_made = c.subpools_made.load(std::memory_order_relaxed);
		s.vk_bytes = c.vk_bytes.load(std::memory_order_relaxed);
		s.tex_bytes = c.tex_bytes.load(std::memory_order_relaxed);
		s.rtt_bytes = c.rtt_bytes.load(std::memory_order_relaxed);
		s.radv_bytes = radv_bytes();
		s.host_labels = c.host_labels.load(std::memory_order_relaxed);
		s.host_labels_peak = c.host_labels_peak.load(std::memory_order_relaxed);
		s.host_label_chunks = c.host_label_chunks.load(std::memory_order_relaxed);
		return s;
	}

	inline double mib(std::int64_t bytes)
	{
		return static_cast<double>(bytes) / 1048576.0;
	}

	// The renderer is gone (after the program): its own numbers came from its flips, and there are none now.
	inline void renderer_gone()
	{
		g_counters.vk_bytes.store(0, std::memory_order_relaxed);
		g_counters.tex_bytes.store(0, std::memory_order_relaxed);
		g_counters.rtt_bytes.store(0, std::memory_order_relaxed);
	}

	// The heartbeat's line (after "renderer: ").
	inline std::string text(const snapshot& s)
	{
		char buf[512];
		const int n = std::snprintf(buf, sizeof(buf), "%lld pipelines (%llu made); descriptor staging %lld sets, %.1f MiB (%llu early flushes, %llu grown); "
			"descriptor pools %lld (%lld sub-pools for %lld sets, %llu made); RADV buffers %.1f MiB; RPCS3's Vulkan memory %.1f MiB (texture cache %.1f, "
			"render targets %.1f)",
			static_cast<long long>(s.pipelines), static_cast<unsigned long long>(s.pipelines_made), static_cast<long long>(s.staging_sets), mib(s.staging_bytes),
			static_cast<unsigned long long>(s.staging_flushes), static_cast<unsigned long long>(s.staging_grows), static_cast<long long>(s.pools),
			static_cast<long long>(s.subpools), static_cast<long long>(s.subpool_sets), static_cast<unsigned long long>(s.subpools_made),
			mib(static_cast<std::int64_t>(s.radv_bytes)), mib(static_cast<std::int64_t>(s.vk_bytes)), mib(static_cast<std::int64_t>(s.tex_bytes)),
			mib(static_cast<std::int64_t>(s.rtt_bytes)));
		std::string out = std::string(buf, n < 0 ? 0 : std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(buf) - 1)) + radv_kinds_text();

		// TB16.5: the texture cache's readback events as labels in shared buffers instead of a RADV buffer each (vkutils/sync.cpp)
		if (s.host_label_chunks)
		{
			char labels[128];
			std::snprintf(labels, sizeof(labels), "; host sync labels %u alive (at most %u, %u buffer(s))", s.host_labels, s.host_labels_peak,
				s.host_label_chunks);
			out += labels;
		}

		return out;
	}

	inline std::string text()
	{
		return text(read());
	}
}
