// RPCS3-PS5: the GPU probe. What the console's GPU and its driver are, and how fast they are at the things a 4K PS3 game asks
// of them, measured with plain Vulkan compute (no RSX involved): boot.txt's "vulkan-test [seconds] [bench]" runs it on the device
// the Vulkan renderer's own code creates (the proven path to the display), and the host harness's "gpu-probe [bench]" runs it on
// the system's Vulkan device (SwiftShader) to check the probe itself.
//
// Everything is logged as "[GPU]" lines (klog, boot.log); the results also come back as one line for the notification.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <vulkan/vulkan_core.h>

#include <memory>
#include <string>

namespace ps5::video
{
	struct gpu_probe_result
	{
		bool ok = false;
		std::string text; // one line: what it found, or where it stopped
	};

	// Logs what the device is: its properties and driver, the AMD shader core (compute units), subgroups, the memory heaps and
	// types, the queues, the limits RPCS3's renderer cares about, the core features, the formats and the extensions. Queries only.
	void gpu_probe_info(VkPhysicalDevice physical);

	// The timed tests, on a device and queue of the caller's: arithmetic throughput (fp32 fused multiply-adds), memory bandwidth (fill,
	// copy, a copy shader, and the paths between the CPU and the GPU), and a 4K frame's worth of per-pixel work in a compute pass at
	// growing cost per pixel, whose output is read back and checked. Every submission is a fraction of a second. `quick` uses small
	// sizes (for a software Vulkan device; the numbers of a run like that mean nothing).
	gpu_probe_result gpu_probe_bench(VkPhysicalDevice physical, VkDevice device, VkQueue queue, unsigned family, bool quick);

	// Makes an instance and a device of its own (the first physical device, one queue of the first family that has graphics or
	// compute) and runs the probe on it: the info, then the tests when `bench`.
	gpu_probe_result gpu_probe_standalone(bool bench);

	// The vulkan-test's 4K frames under load: a compute pass writes every pixel of a 3840x2160 storage image, doing `level` rounds of
	// arithmetic per pixel, and the copy to the swapchain's image follows. Recorded into a command buffer the caller owns, between
	// the barriers that move the target image into and out of TRANSFER_DST_OPTIMAL.
	class frame_load
	{
	public:
		frame_load();
		~frame_load();

		frame_load(const frame_load&) = delete;
		frame_load& operator=(const frame_load&) = delete;

		bool create(VkPhysicalDevice physical, VkDevice device, unsigned width, unsigned height, std::string& error);
		void record(VkCommandBuffer cb, VkImage target, unsigned level, unsigned frame);
		void destroy();

	private:
		struct impl;
		std::unique_ptr<impl> m;
	};
}
