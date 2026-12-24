// RPCS3-PS5: the Vulkan self-test (see ps5_vulkan_selftest.h).
//
// The sequence is VKGSRender's own, up to the first frame: vk::instance::create and bind, the physical devices, the
// swapchain (which makes the VK_KHR_display surface of ps5_display.cpp and the logical device), vk::set_current_renderer
// and vk::init, the swapchain's images. Each frame then acquires an image, clears it to a colour with a transfer command
// and presents it. Every step logs, so a failure names the step.
//
// With "bench" the device is also asked what it is (ps5_gpu_probe.cpp: gpu_probe_info, right after it is made), and after the colour
// frames it is measured (gpu_probe_bench: compute, memory and a 4K compute pass), and 4K frames are presented under load: a compute
// pass writes every pixel, doing 0, 32, 128, 512 and 2048 rounds of arithmetic each, and the copy into the swapchain's image follows;
// the frame rate at each level says what the display path and the GPU do together.
//
// The commands go to the queue with vkQueueSubmit and a fence of this file's own: vk::queue_submit (VKCommandStream.cpp)
// counts the frame in the RSX renderer's statistics and offloads to the RSX's DMA manager, and there is no RSX here.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_vulkan_selftest.h"
#include "ps5_display.h"
#include "ps5_gpu_probe.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_sce.h"

#include "Emu/RSX/display.h"
#include "Emu/RSX/VK/VulkanAPI.h"
#include "Emu/RSX/VK/VKHelpers.h"
#include "Emu/RSX/VK/vkutils/commands.h"
#include "Emu/RSX/VK/vkutils/device.h"
#include "Emu/RSX/VK/vkutils/instance.h"
#include "Emu/RSX/VK/vkutils/swapchain.h"
#include "Emu/RSX/VK/vkutils/sync.h"

#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace ps5::video
{
	namespace
	{
		struct rgb
		{
			float r, g, b;
		};

		// Red, green and blue for a second each (a swapped channel order shows), then a slow sweep through the hues.
		rgb colour_at(double seconds)
		{
			if (seconds < 1.0)
			{
				return {1.f, 0.f, 0.f};
			}

			if (seconds < 2.0)
			{
				return {0.f, 1.f, 0.f};
			}

			if (seconds < 3.0)
			{
				return {0.f, 0.f, 1.f};
			}

			const double hue = std::fmod((seconds - 3.0) / 6.0, 1.0) * 6.0;
			const float x = static_cast<float>(1.0 - std::fabs(std::fmod(hue, 2.0) - 1.0));

			switch (static_cast<int>(hue))
			{
			case 0: return {1.f, x, 0.f};
			case 1: return {x, 1.f, 0.f};
			case 2: return {0.f, 1.f, x};
			case 3: return {0.f, x, 1.f};
			case 4: return {x, 0.f, 1.f};
			default: return {1.f, 0.f, x};
			}
		}

		void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
			VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage)
		{
			VkImageMemoryBarrier barrier{};
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.srcAccessMask = src_access;
			barrier.dstAccessMask = dst_access;
			barrier.oldLayout = from;
			barrier.newLayout = to;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.image = image;
			barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
			vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
		}

		const char* result_name(VkResult result)
		{
			switch (result)
			{
			case VK_SUCCESS: return "VK_SUCCESS";
			case VK_NOT_READY: return "VK_NOT_READY";
			case VK_TIMEOUT: return "VK_TIMEOUT";
			case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
			case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
			case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
			case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
			case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
			case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
			case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
			default: return "another VkResult";
			}
		}
	}

	vulkan_test_result vulkan_self_test(unsigned seconds, bool bench)
	{
		const auto fail = [](const std::string& text)
		{
			ps5::log::error("VK", "self-test stopped: %s", text.c_str());
			return vulkan_test_result{false, text};
		};

		ps5::log::stage("vulkan-test: %u s of plain colour frames on the display%s", seconds,
			bench ? ", then the GPU bench, then 4K frames under load (a compute pass into every pixel, at growing cost)" : "");

		vk::instance instance;

		if (!instance.create("RPCS3-PS5 vulkan-test"))
		{
			return fail("no Vulkan instance (vkCreateInstance failed)");
		}

		instance.bind();
		ps5::log::info("VK", "instance created");

		std::vector<vk::physical_device>& gpus = instance.enumerate_devices();

		if (gpus.empty())
		{
			return fail("the driver lists no GPU");
		}

		ps5::log::info("VK", "%zu GPU(s); using \"%s\"", gpus.size(), gpus[0].get_name().c_str());

		// The surface (VideoOut as a display), the queues, the logical device.
		std::unique_ptr<vk::swapchain_base> swapchain(instance.create_swapchain(display_handle_t{ps5_display_t{}}, gpus[0]));

		if (!swapchain)
		{
			return fail("no swapchain (the display surface, or the device has no queue that can present)");
		}

		vk::render_device* device = const_cast<vk::render_device*>(&swapchain->get_device());
		vk::set_current_renderer(*device);
		vk::init();
		ps5::log::info("VK", "device created, surface format %d, %s", static_cast<int>(swapchain->get_surface_format()),
			swapchain->is_headless() ? "no present queue" : "present queue found");

		const VkPhysicalDevice physical = gpus[0];

		// What the GPU is: queries only, and the compute unit count, the memory and the extensions are what the port's plans need.
		gpu_probe_info(physical);

		if (!swapchain->init(display_width, display_height))
		{
			swapchain->destroy();
			return fail("the swapchain could not be created (see the RSX log lines above)");
		}

		const u32 count = swapchain->get_swap_image_count();
		ps5::log::info("VK", "swapchain: %u images", count);

		vulkan_test_result result;
		u64 frames = 0;
		std::string colour_text;
		std::string bench_text;
		std::string load_text;

		{
			vk::command_pool pool;
			pool.create(*device, device->get_graphics_queue_family());

			vk::command_buffer cb;
			cb.create(pool);

			// One semaphore per frame in flight for the acquire, one per swapchain image for the present (a present's wait on
			// its semaphore cannot be observed, so the semaphore is reused only with the same image).
			std::vector<std::unique_ptr<vk::semaphore>> acquired;
			std::vector<std::unique_ptr<vk::semaphore>> rendered;

			for (u32 i = 0; i < count; i++)
			{
				acquired.push_back(std::make_unique<vk::semaphore>(*device));
				rendered.push_back(std::make_unique<vk::semaphore>(*device));
			}

			// Signalled: the first frame finds nothing to wait for.
			VkFence fence = VK_NULL_HANDLE;
			std::string stopped;

			{
				VkFenceCreateInfo info{};
				info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
				info.flags = VK_FENCE_CREATE_SIGNALED_BIT;

				if (const VkResult created = vkCreateFence(*device, &info, nullptr, &fence); created != VK_SUCCESS)
				{
					stopped = fmt::format("vkCreateFence failed: %s (%d)", result_name(created), static_cast<int>(created));
				}
			}

			struct phase_result
			{
				u64 frames = 0;
				double seconds = 0.0;
			};

			// One phase of frames, for `limit_seconds`: acquire an image, `draw(commands, image, seconds into the phase, frame in the
			// phase)` records what goes into it (it is in TRANSFER_DST_OPTIMAL there), then submit and present.
			const auto run_frames = [&](const char* label, double limit_seconds, const auto& draw) -> phase_result
			{
				phase_result phase;
				const auto start = std::chrono::steady_clock::now();
				auto window_start = start;
				u64 window_frames = 0;

				while (stopped.empty() && phase.seconds < limit_seconds && !ps5::platform::exit_requested())
				{
					const u32 slot = static_cast<u32>(frames % count);
					u32 index = 0;

					VkResult status = swapchain->acquire_next_swapchain_image(*acquired[slot], 2'000'000'000ull, &index);

					if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
					{
						stopped = fmt::format("acquiring an image failed after %llu frame(s): %s (%d)", static_cast<unsigned long long>(frames), result_name(status), static_cast<int>(status));
						break;
					}

					const VkImage image = swapchain->get_image(index);
					const VkImageLayout present_layout = swapchain->get_optimal_present_layout();

					// The command buffer is recorded again only after the last frame's commands have run.
					status = vkWaitForFences(*device, 1, &fence, VK_TRUE, 2'000'000'000ull);

					if (status != VK_SUCCESS)
					{
						stopped = fmt::format("waiting for the last frame's commands failed after %llu frame(s): %s (%d)", static_cast<unsigned long long>(frames), result_name(status), static_cast<int>(status));
						break;
					}

					vkResetFences(*device, 1, &fence);
					vkResetCommandBuffer(cb, 0);

					cb.begin();
					image_barrier(cb, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
						VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
					draw(static_cast<VkCommandBuffer>(cb), image, phase.seconds, phase.frames);
					image_barrier(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, present_layout, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
						VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
					cb.end();

					const VkCommandBuffer commands = cb;
					const VkSemaphore wait_semaphore = *acquired[slot];
					const VkSemaphore signal_semaphore = *rendered[index];
					const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;

					VkSubmitInfo submit{};
					submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
					submit.waitSemaphoreCount = 1;
					submit.pWaitSemaphores = &wait_semaphore;
					submit.pWaitDstStageMask = &wait_stage;
					submit.commandBufferCount = 1;
					submit.pCommandBuffers = &commands;
					submit.signalSemaphoreCount = 1;
					submit.pSignalSemaphores = &signal_semaphore;

					status = vkQueueSubmit(device->get_graphics_queue(), 1, &submit, fence);

					if (status != VK_SUCCESS)
					{
						stopped = fmt::format("submitting frame %llu failed: %s (%d)", static_cast<unsigned long long>(frames), result_name(status), static_cast<int>(status));
						break;
					}

					status = swapchain->present(signal_semaphore, index);

					if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
					{
						stopped = fmt::format("presenting frame %llu failed: %s (%d)", static_cast<unsigned long long>(frames), result_name(status), static_cast<int>(status));
						break;
					}

					frames++;
					phase.frames++;
					window_frames++;

					const auto now = std::chrono::steady_clock::now();
					phase.seconds = std::chrono::duration<double>(now - start).count();

					if (frames == 1)
					{
						// The launch splash (pic1.dds) is drawn above the title's own frames until it is hidden (ps5_gs_frame does the
						// same after the game's first frame).
						const s32 hidden = sceSystemServiceHideSplashScreen();
						ps5::log::stage("vulkan-test: first frame presented after %.2f s; splash screen hidden (0x%08x)", phase.seconds, static_cast<u32>(hidden));
					}

					if (std::chrono::duration<double>(now - window_start).count() >= 1.0)
					{
						const double window = std::chrono::duration<double>(now - window_start).count();
						ps5::log::info("VK", "%s: %llu frames in %.2f s: %.1f fps", label, static_cast<unsigned long long>(window_frames), window, window_frames / window);
						window_frames = 0;
						window_start = now;
					}
				}

				return phase;
			};

			// Phase 1: plain colours (red, green and blue, then a sweep).
			const phase_result colours = run_frames("colours", static_cast<double>(seconds),
				[&](VkCommandBuffer commands, VkImage image, double t, u64)
				{
					const rgb colour = colour_at(t);
					const VkClearColorValue value{{colour.r, colour.g, colour.b, 1.f}};
					const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
					vkCmdClearColorImage(commands, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
				});

			colour_text = fmt::format("%llu frames in %.1f s (%.1f fps)", static_cast<unsigned long long>(colours.frames), colours.seconds,
				colours.seconds > 0.0 ? colours.frames / colours.seconds : 0.0);

			// Phase 2: the GPU's own numbers (compute and memory, no presenting), and phase 3: 4K frames with a compute pass into every
			// pixel at growing cost, to see how many the display path takes a second.
			if (bench && stopped.empty() && !ps5::platform::exit_requested())
			{
				vkDeviceWaitIdle(*device);

				const gpu_probe_result probe = gpu_probe_bench(physical, *device, device->get_graphics_queue(), device->get_graphics_queue_family(), false);
				bench_text = probe.text;

				frame_load load;
				std::string load_error;

				if (!load.create(physical, *device, display_width, display_height, load_error))
				{
					ps5::log::error("VK", "the 4K load frames are not possible: %s", load_error.c_str());
					load_text = "4K load frames not possible: " + load_error;
				}
				else
				{
					ps5::log::stage("vulkan-test: 4K frames under load (a compute pass into every pixel: 0, 32, 128, 512 and 2048 rounds of arithmetic a pixel, 2 s each)");

					for (const unsigned level : {0u, 32u, 128u, 512u, 2048u})
					{
						if (!stopped.empty() || ps5::platform::exit_requested())
						{
							break;
						}

						const std::string label = fmt::format("4K, %u rounds", level);
						const phase_result phase = run_frames(label.c_str(), 2.0,
							[&](VkCommandBuffer commands, VkImage image, double, u64 n)
							{
								load.record(commands, image, level, static_cast<unsigned>(n));
							});

						const double fps = phase.seconds > 0.0 ? phase.frames / phase.seconds : 0.0;
						ps5::log::info("VK", "4K frames with %u rounds of arithmetic a pixel: %llu frames in %.2f s: %.1f fps", level, static_cast<unsigned long long>(phase.frames), phase.seconds, fps);
						load_text += fmt::format("%s%u rounds %.1f fps", load_text.empty() ? "" : ", ", level, fps);
					}
				}

				// The frames' commands are done before the load's objects go.
				vkDeviceWaitIdle(*device);
				load.destroy();
			}

			// Everything the frames used goes before the device does.
			vkDeviceWaitIdle(*device);

			if (fence != VK_NULL_HANDLE)
			{
				vkDestroyFence(*device, fence, nullptr);
			}

			rendered.clear();
			acquired.clear();
			cb.destroy();
			pool.destroy();

			if (!stopped.empty())
			{
				result.text = stopped;
			}
			else
			{
				result.ok = frames > 0;
				result.text = colour_text;

				if (!bench_text.empty())
				{
					result.text += "; GPU: " + bench_text;
				}

				if (!load_text.empty())
				{
					result.text += "; 4K under load: " + load_text;
				}
			}
		}

		swapchain->destroy();
		swapchain.reset();
		instance.destroy();

		if (result.ok)
		{
			ps5::log::stage("vulkan-test passed: %s", result.text.c_str());
		}
		else
		{
			ps5::log::error("VK", "self-test failed: %s", result.text.c_str());
		}

		return result;
	}
}
