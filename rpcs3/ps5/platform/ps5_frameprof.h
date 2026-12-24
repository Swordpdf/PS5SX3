// RPCS3-PS5 (m57): the frame profiler. One record per frame the game flips, with what the frame took and what happened in it, so that a
// frame rate is judged by its slow frames and not only by its average (a 16 ms average with a 40 ms frame every second is no 60 fps).
//
// ps5.yml, PS5 section:
//   Frame Profile: true          on (off by default; costs about a microsecond a frame, see self_cost())
//   Frame Profile Seconds: 30    a report in the log that often while a game runs, and one when it ends
//   Frame Profile Slow Ms: 25    frames at least this long are listed one by one in the report (with what happened in them)
//   Frame Profile Threads: true  also the CPU time of the RSX thread and of the game's main PPU thread in each frame (two kernel calls a frame)
//   Frame Profile CSV: true      every frame of the run in logs/frameprof-<title>-<n>.csv when the game ends
//
// What a frame record holds: the time since the last flip (TSC), the RSX thread's busy time (the frame less RPCS3's own count of the RSX
// thread's idle time), draws and submits (RPCS3's frame statistics), the vertex cache's requests and misses, and counts (and, for the
// timed ones, the time spent) of events counted where they happen, on any thread:
//   vk_submit       vkQueueSubmit (VKCommandStream.cpp), timed
//   fence_wait      a CPU wait for the GPU (vk::wait_for_fence), timed
//   query_read      vkGetQueryPoolResults for an occlusion query (VKQueryPool.cpp), timed: RADV reads the clock in each call
//   pipeline_build  vkCreateGraphicsPipelines / vkCreateComputePipelines (VKProgramPipeline.cpp), timed: a shader compile
//   render_pass     vk::begin_renderpass
//   image_barrier   vk::insert_image_memory_barrier
//   texture_upload  vk::upload_image (VKTexture.cpp), timed
//   descriptor_set  a descriptor set taken from a pool (vkutils/descriptors.cpp)
//   guest_fault     an access violation in guest memory (Utilities/Thread.cpp): the texture cache's and ZCULL's protections, mostly
//   page_protect    sceKernelMprotect on guest memory (ps5/memory/vm_ps5.cpp), timed
//   vertex_copy     (m67) a draw's vertices copied from guest memory into the attribute ring (VKVertexBuffers.cpp), timed
//   vertex_bytes    (v3.9) the bytes those copies wrote, counted, not timed: with vertex_copy's time, the rate the copy reaches
//
// The report: frames and fps, frame time (average, median, 90th, 99th and 99.9th percentiles, the longest), the "1% low" and "0.1% low"
// frame rates (the average rate over the slowest 1% and 0.1% of frames), the RSX thread's busy and CPU time, the main PPU thread's CPU time,
// each event per frame, the slow frames one by one, and what the profiler itself cost. With test modes (m60) each mode's frames get their
// own report at the switch, so an A/B in one run reads off directly (a "Frame Profile Seconds" longer than "Test Mode Seconds" leaves only
// those).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"
#include "util/tsc.hpp"

#include <string>
#include <vector>

namespace ps5::frameprof
{
	struct settings
	{
		bool on = false;
		u32 report_seconds = 30;
		u32 slow_ms = 25;
		bool threads = true;
		bool csv = true;
		bool targets = false; // m70 "Frame Profile Targets": draws by the render target they go to (note_target)
	};

	// At start-up, before a game boots.
	void configure(const settings& s);
	const settings& get();

	enum class event : u32
	{
		vk_submit,
		fence_wait,
		query_read,
		pipeline_build,
		render_pass,
		image_barrier,
		texture_upload,
		descriptor_set,
		guest_fault,
		page_protect,
		vertex_copy,
		vertex_bytes,
		count
	};

	const char* event_name(event e);

	// Set once by configure(); read without ordering by the counting sites.
	extern bool g_on;

	void add_slow(event e, u64 count, u64 tsc_ticks);

	// The counting sites: an event (and the TSC ticks it took, for the timed ones). A load and a branch when the profiler is off.
	inline void add(event e, u64 count = 1, u64 tsc_ticks = 0)
	{
		if (g_on) [[unlikely]]
		{
			add_slow(e, count, tsc_ticks);
		}
	}

	// m70 "Frame Profile Targets: true": every draw counted by the render target it goes to (VKDraw.cpp, VKGSRender::end, on the RSX thread:
	// the first color target's address, the depth target's, the size, the formats and whether color and depth are written). Each window's
	// report then lists the targets that took the most draws a frame: a frame of 15,000 draws read as its passes (a shadow map is a depth
	// target with no color written). Off: a load and a branch a draw.
	extern bool g_targets;

	void note_target_slow(u32 color, u32 zeta, u16 width, u16 height, u8 color_format, u8 depth_format, bool color_writes, bool depth_writes);

	inline void note_target(u32 color, u32 zeta, u16 width, u16 height, u8 color_format, u8 depth_format, bool color_writes, bool depth_writes)
	{
		if (g_targets) [[unlikely]]
		{
			note_target_slow(color, zeta, width, height, color_format, depth_format, color_writes, depth_writes);
		}
	}

	// m70: with "Frame Profile Targets", the RSX thread's time in each part of a draw (VKDraw.cpp, VKGSRender::end), added to the draw's
	// target (the one note_target named last): each part ends where note_phase names it, timed from the end of the part before (the
	// first from note_target).
	enum class draw_phase : u32
	{
		setup,    // the pipeline's analysis (analyse_current_rsx_pipeline)
		textures, // load_texture_env: the texture cache's lookups and uploads
		program,  // load_program: the shaders and the pipeline
		env,      // load_program_env: constants and the vertex and fragment environment
		bind,     // barriers and bind_texture_env
		geo_layout, // emit_geometry: the vertex inputs' analysis
		geo_upload, // emit_geometry: upload_vertex_data (indices and vertices into their rings)
		geo_env,    // emit_geometry: occlusion queries, update_vertex_env, the vertex buffers' descriptors
		geo_bind,   // emit_geometry: the render pass, the pipeline and descriptor sets (m_program->bind), dynamic state
		geo_draw,   // emit_geometry: the index buffer and the vkCmdDraw* calls
		geometry, // what is left of the draw loop around emit_geometry
		tail,     // the rest (rsx::thread::end)
		count
	};

	void note_phase_slow(draw_phase p);

	inline void note_phase(draw_phase p)
	{
		if (g_targets) [[unlikely]]
		{
			note_phase_slow(p);
		}
	}

	// m70: with "Frame Profile Targets", also every method the RSX thread runs (RSXFIFO.cpp, run_FIFO), counted by register, and whether
	// it changed the register's value: each window's report lists the methods sent most a frame and how many of them changed nothing.
	void note_method_slow(u32 reg, bool same);

	inline void note_method(u32 reg, bool same)
	{
		if (g_targets) [[unlikely]]
		{
			note_method_slow(reg, same);
		}
	}

	// The TSC now, or 0 when the profiler is off (so that a site times itself only when it is on).
	inline u64 now()
	{
		return g_on ? utils::get_tsc() : 0;
	}

	// A timed event: the ticks since `start` (from now()).
	inline void add_timed(event e, u64 start)
	{
		if (g_on && start) [[unlikely]]
		{
			add_slow(e, 1, utils::get_tsc() - start);
		}
	}

	// The RSX thread at each flip of the game's frame (rsx::thread::flip in RSXThread.cpp, which every renderer's flip but the null one
	// calls), with RPCS3's frame statistics.
	struct rsx_frame
	{
		u32 draws = 0;
		u32 submits = 0;
		u32 vertex_requests = 0;
		u32 vertex_misses = 0;
		u64 idle_us = 0; // the RSX thread's idle time so far (rsx::thread::performance_counters.idle_time, a running total)
	};

	void flip(const rsx_frame& f);

	// The loop that serves the game: a game booted (its title names the CSV file); the report lines made since the last call (the RSX
	// thread makes them, the loop logs them: the log's writes may block); a game ended (the last report and the CSV, written here).
	void start(const std::string& title);
	std::vector<std::string> take_reports();
	std::vector<std::string> finish();

	// m60: a test mode (ps5_main.cpp's apply_test_mode) switched to `name`: the frames since the last switch get a report of their own, named
	// after the mode that was in force ("mode 2/5 B (window 3)"), and the periodic reports carry the new mode's name. The last mode's frames
	// are reported at the end. The CSV's "window" column numbers the windows.
	void mark(const std::string& name);

	// What the profiler costs: a TSC read and an event's count, measured at configure().
	std::string self_cost();

	// boot.txt "frameprof-test": a scripted run of 600 frames (with a clock of its own) through the accounting, checked against the numbers
	// it must give (percentiles, lows, busy time, events, the slow frames, the CSV), then what counting and a flip cost on this machine.
	// Leaves the profiler as it found it.
	struct test_result
	{
		bool ok = false;
		std::string text;
	};

	test_result selftest();
}
