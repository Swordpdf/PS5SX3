// RPCS3-PS5: the GPU profile. What the GPU and the driver do for a game, in the same 15-second windows as the profiler's ([PROF] lines).
//
// Three sources, all cheap enough to leave on for a whole game (ps5.yml "Profile GPU", on whenever the profiler is):
//
//   * the Vulkan layer (ps5_gpuprof_vk.cpp): RPCS3 calls Vulkan through the slots of vk_loader.cpp, so the profile puts wrappers in the
//     slots of the commands it wants. They count the commands a frame records (draws, render passes, pipeline and descriptor binds,
//     barriers, copies), time the calls that can take long (queue submit, present, waiting for the next image or a fence, pipeline and
//     shader creation, memory allocation), and write a GPU timestamp at the start and the end of every command buffer, so that the time
//     the GPU spends on each frame is known (the timestamps are read back a few frames later, never waiting for the GPU);
//   * RPCS3's own frame statistics (draw calls, submits, the time of the render thread's stages), which RPCS3 only measures while its
//     debug overlay is on: the profile turns the measuring on and sums them up (VKGSRender::flip hands them over);
//   * the time between two presents: how even the frame pacing is.
//
// This file has no Vulkan in it: the accounting (how the GPU's command buffers add up to a frame's busy time, the histograms, the report)
// is the same in every build, and boot.txt's "gpuprof-test" checks it in the host harness. The report goes to the log at the end of each
// window of the profiler (ps5_sampler.cpp calls report()).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <atomic>
#include <string>

namespace ps5::gpuprof
{
	// Commands the Vulkan layer counts. Each call adds one, a multi-draw adds one per draw it carries.
	enum class counter : u32
	{
		draws,               // vkCmdDraw
		draws_indexed,       // vkCmdDrawIndexed
		draws_multi,         // the draws inside vkCmdDrawMultiEXT and vkCmdDrawMultiIndexedEXT (RPCS3 batches with them when the driver has them)
		multi_calls,         // calls of those two
		render_passes,       // vkCmdBeginRenderPass
		dispatches,          // vkCmdDispatch
		pipeline_binds,      // vkCmdBindPipeline
		descriptor_binds,    // vkCmdBindDescriptorSets
		barriers,            // vkCmdPipelineBarrier (and the synchronization2 one)
		image_barriers,      // the image barriers inside them
		buffer_copies,       // vkCmdCopyBuffer
		image_copies,        // vkCmdCopyImage
		buffer_image_copies, // vkCmdCopyBufferToImage and vkCmdCopyImageToBuffer
		blits,               // vkCmdBlitImage
		clears,              // vkCmdClearAttachments, vkCmdClearColorImage, vkCmdClearDepthStencilImage
		fills,               // vkCmdFillBuffer
		_count
	};

	// Calls whose time the Vulkan layer takes (the CPU time from entering the call to leaving it).
	enum class call : u32
	{
		queue_submit,
		queue_present,
		acquire_image,
		wait_fences,
		device_wait_idle,
		get_query_results,
		create_graphics_pipelines,
		create_compute_pipelines,
		create_shader_module,
		allocate_memory,
		free_memory,
		flush_ranges,
		invalidate_ranges,
		begin_command_buffer,
		end_command_buffer,
		create_image,
		create_buffer,
		_count
	};

	const char* counter_name(counter c);
	const char* call_name(call c);

	// ps5.yml "Profile GPU" (and "Profile Seconds" above 0): the Vulkan layer installs its wrappers only if this is set before the first
	// Vulkan instance is made. Off, nothing is wrapped and nothing costs anything.
	void set_wanted(bool wanted);
	bool wanted();

	// Whether the profile is gathering: on while a game runs under the profiler (ps5::prof::start / stop). The shelf's own Vulkan use before and
	// after a game is not counted.
	bool active();
	void set_active(bool on);

	// RPCS3 measures the time of the render thread's stages only while this is true (VKGSRender's m_profiler).
	bool rsx_timing();

	// The clock of the timings (nanoseconds, monotonic).
	u64 now_ns();

	// ---- Counting and timing calls (any thread) ----

	namespace detail
	{
		struct call_stat
		{
			std::atomic<u64> calls{0};
			std::atomic<u64> nanos{0};
			std::atomic<u64> worst{0};
		};

		extern std::atomic<u64> g_counters[static_cast<usz>(counter::_count)];
		extern call_stat g_calls[static_cast<usz>(call::_count)];
	}

	inline void count(counter c, u64 n = 1)
	{
		detail::g_counters[static_cast<usz>(c)].fetch_add(n, std::memory_order_relaxed);
	}

	void note_call(call c, u64 ns);

	// ---- The GPU's side: command buffers and frames ----
	//
	// A frame is what lies between two presents. The Vulkan layer tells the profile when a command buffer has been handed to a queue
	// (gpu_submitted), and later, when its timestamps can be read, when it ran (gpu_ran, in nanoseconds of the GPU's clock) or that they never
	// came (gpu_dropped). A frame's GPU time is complete when it has been presented and all its command buffers have reported.

	// The number of frames presented so far: the frame a command buffer handed to a queue now belongs to.
	u64 current_frame();

	// Changes whenever reset_all() empties the accounting (a new game starts counting): a command buffer that was submitted in an earlier
	// generation is given up without being counted.
	u64 generation();

	void gpu_submitted(u64 frame);
	void gpu_ran(u64 frame, u64 begin_ns, u64 end_ns, u64 submit_cpu_ns);
	void gpu_dropped(u64 frame);

	// The frame ended: a present was handed to the queue at `cpu_ns` (now_ns()).
	void frame_presented(u64 cpu_ns);

	// What the GPU timestamps said about the clock: its period in nanoseconds, for the report.
	void set_timestamp_period(double ns);

	// ---- RPCS3's own frame statistics (VKGSRender::flip) ----
	struct rsx_frame
	{
		u32 draw_calls = 0;
		u32 submits = 0;
		s64 setup_us = 0;
		s64 vertex_upload_us = 0;
		s64 texture_upload_us = 0;
		s64 draw_exec_us = 0;
		s64 flip_us = 0;
		u32 vertex_cache_requests = 0;
		u32 vertex_cache_misses = 0;
		u32 program_lookups = 0;
		u32 program_elided = 0;
	};

	void note_rsx_frame(const rsx_frame& frame);

	// ---- The report ----

	// Something the Vulkan layer wants done about every 10 ms from the profiler's loop (reading the GPU's timestamps).
	void set_poll_hook(void (*hook)());
	void poll();

	// Writes the window's lines to the log ([RPCS3-PS5][PROF] GPU ...) and starts the next window. `wall_seconds` is the window's length.
	void report(double wall_seconds);

	// What a window holds, for the tests.
	struct window_numbers
	{
		u64 presents = 0;
		u64 gpu_frames = 0;       // frames whose GPU time is complete
		u64 gpu_runs = 0;         // command buffers that reported
		double busy_avg_ms = 0.0; // the union of the command buffers' time spans, averaged over the frames
		double busy_max_ms = 0.0;
		double span_avg_ms = 0.0; // the first command buffer's start to the last one's end
		double interval_avg_ms = 0.0;
		double interval_max_ms = 0.0;
		double clock_ratio = 0.0;
		u64 rsx_frames = 0;
		u64 lost_frames = 0;
	};

	window_numbers peek_window();

	// Empties the window and the counters (the tests start from nothing).
	void reset_all();

	struct test_result
	{
		bool ok = false;
		std::string text;
	};

	// boot.txt's "gpuprof-test": feeds the accounting a scripted run of frames (command buffers that overlap, leave gaps, come back out of
	// order, never come back, a frame presented before its results) and checks the numbers and the report.
	test_result selftest();
}
