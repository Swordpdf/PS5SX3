// RPCS3-PS5 (m72), ps5.yml "RSX Fast Paths: vkq": the RSX thread's Vulkan commands recorded by a thread of their own.
//
// The RSX thread is the frame's limit in the heavy games (inFamous: about 15,000 draws a frame, every millisecond of the frame its own
// CPU work), and about an eighth of its time is RADV recording its commands (host profile ifH6 at the inFamous rooftop: 13.4%, mostly
// radv_CmdDrawIndexed, radv_emit_all_graphics_states and the descriptor and constant uploads behind them). With vkq the commands it
// records for each draw are copied into a ring instead (with whatever their arguments point to), and a worker thread records them into
// the command buffer, in order, while the RSX thread goes on to the next draw.
//
// Over vk_loader.cpp's slots (after the GPU profile's wrappers, if any), install() puts:
//   queued   the per-draw commands: vkCmdDraw, vkCmdDrawIndexed, vkCmdDrawMulti(Indexed)EXT, vkCmdBindPipeline, vkCmdBindDescriptorSets,
//            vkCmdPushConstants, vkCmdBindIndexBuffer, vkCmdBindVertexBuffers, the dynamic state (viewport, scissor, stencil, depth bias
//            and bounds, blend constants, line width), vkCmdBeginRenderPass and vkCmdEndRenderPass, vkCmdPipelineBarrier,
//            vkCmdClearAttachments and vkCmdDispatch (m72d: the drains they caused cost more than vkq saved), and vkUpdateDescriptorSets
//            (not a command, but the sets it writes are bound by queued commands: it is queued with them, in order)
//   drained  every other command recorded into a command buffer, and whatever ends, submits, resets or frees a command buffer or
//            destroys or frees an object a queued command may name: these wait until the worker has recorded everything queued before
//            them, then run on the calling thread
//   direct   the rest (creating objects, allocating descriptor sets, memory, queries of properties, fences, presenting): nothing queued
//            depends on them
// A queued command is queued only when the RSX thread calls it while vkq is on; any other thread, or the RSX thread with vkq off, waits
// for the queue to be empty and calls the driver itself (so switching vkq off in a test mode is safe at any time). The commands RPCS3
// fetches by name (vkGetDeviceProcAddr: the multi-draw, synchronization2, conditional rendering and debug label ones) are handed out as
// wrappers of the same kinds. A command whose arguments vkq does not know how to copy (a pNext chain it does not expect) is drained and
// run directly instead.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vulkan/vulkan_core.h>

namespace ps5::vkq
{
	// ps5.yml "Vulkan Command Worker" (default false), decided before the first instance: without it nothing is wrapped (RSX Fast Paths
	// "vkq" does nothing, and the other commands pay nothing for vkq).
	void set_wanted(bool wanted);

	// Puts the wrappers into the slots (vk_loader::bind calls it after every bind, over the GPU profile's wrappers). Only when wanted, and
	// without the GPU profile (with it, nothing is wrapped and vkq stays off).
	void install(VkInstance instance);

	// The RSX thread, before it records anything (VKGSRender::on_init_thread): the one thread whose commands are queued. Starts the worker.
	void set_producer_thread();

	// Waits until the worker has recorded everything queued so far (from any thread; returns at once when nothing is queued).
	void drain();

	// Whether the wrappers are in place (and so whether "vkq" in RSX Fast Paths can do anything).
	bool installed();

	// Counts for the log: commands queued and drained, waits, the worker's time.
	std::string stats_text();

	// boot.txt "vkq-test": the ring, the copies and the replay against fake commands on this thread and the worker (no Vulkan needed).
	struct test_result
	{
		bool ok = false;
		std::string text;
	};

	test_result selftest();
}
