// RPCS3-PS5: the launcher's display on the console (see ps5_launcher_display.h).
//
// The sequence is the vulkan-test's (ps5/video/ps5_vulkan_selftest.cpp), which is VKGSRender's own up to the first frame: the
// instance, its devices, the swapchain (which makes the VK_KHR_display surface of ps5/video/ps5_display.cpp and the logical device),
// vk::set_current_renderer and vk::init, the swapchain's images. The launcher's renderer draws into those images.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_display.h"

#include "ps5/logging/ps5_log.h"
#include "ps5/video/ps5_display.h"

#include "Emu/RSX/display.h"
#include "Emu/RSX/VK/VulkanAPI.h"
#include "Emu/RSX/VK/VKHelpers.h"
#include "Emu/RSX/VK/vkutils/device.h"
#include "Emu/RSX/VK/vkutils/instance.h"
#include "Emu/RSX/VK/vkutils/swapchain.h"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace ps5::launcher
{
	namespace
	{
		class console_display final : public display
		{
		public:
			~console_display() override
			{
				close();
			}

			bool open(std::string& error) override
			{
				close();
				m_error.clear();

				const auto fail = [&](const std::string& text)
				{
					ps5::log::error("LAUNCHER", "the display could not be opened: %s", text.c_str());
					error = text;
					m_error = text;
					close();
					return false;
				};

				if (!m_instance.create("RPCS3-PS5 launcher"))
				{
					return fail("no Vulkan instance (vkCreateInstance failed)");
				}

				m_instance.bind();
				m_instance_open = true;

				std::vector<vk::physical_device>& gpus = m_instance.enumerate_devices();

				if (gpus.empty())
				{
					return fail("the driver lists no GPU");
				}

				m_swapchain.reset(m_instance.create_swapchain(display_handle_t{ps5_display_t{}}, gpus[0]));

				if (!m_swapchain)
				{
					return fail("no swapchain (the display surface, or the device has no queue that can present)");
				}

				m_device = const_cast<vk::render_device*>(&m_swapchain->get_device());
				vk::set_current_renderer(*m_device);
				vk::init();

				if (!m_swapchain->init(ps5::video::display_width, ps5::video::display_height))
				{
					return fail("the swapchain could not be created (see the RSX log lines above)");
				}

				const u32 count = m_swapchain->get_swap_image_count();
				m_width = m_swapchain->get_width();
				m_height = m_swapchain->get_height();
				const VkFormat format = m_swapchain->get_surface_format();

				ps5::log::info("LAUNCHER", "display: %ux%u, %u images, surface format %d, %s", m_width, m_height, count, static_cast<int>(format),
					m_swapchain->is_headless() ? "no present queue" : "present queue found");

				if (format != VK_FORMAT_B8G8R8A8_UNORM && format != VK_FORMAT_R8G8B8A8_UNORM)
				{
					// The launcher draws colours as they are to appear: an sRGB surface would brighten them.
					ps5::log::warning("LAUNCHER", "the surface format is %d, not a UNORM one: the colours may look washed out", static_cast<int>(format));
				}

				shelf::render_target target;
				target.physical_device = static_cast<VkPhysicalDevice>(gpus[0]);
				target.device = static_cast<VkDevice>(*m_device);
				target.queue_family = m_device->get_graphics_queue_family();
				target.queue = m_device->get_graphics_queue();
				target.width = m_width;
				target.height = m_height;
				target.format = format;
				target.final_layout = m_swapchain->get_optimal_present_layout();

				for (u32 i = 0; i < count; i++)
				{
					target.images.push_back(m_swapchain->get_image(i));
				}

				if (!m_renderer.init(target))
				{
					return fail("the launcher's renderer could not start: " + m_renderer.error());
				}

				// One semaphore for each frame the renderer keeps in flight for the acquire, and one for each swapchain image for the
				// present (a present's wait cannot be observed, so a semaphore is used again only with the same image).
				const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};

				for (u32 i = 0; i < m_renderer.slot_count(); i++)
				{
					VkSemaphore semaphore = VK_NULL_HANDLE;

					if (vkCreateSemaphore(target.device, &info, nullptr, &semaphore) != VK_SUCCESS)
					{
						return fail("vkCreateSemaphore failed");
					}

					m_acquired.push_back(semaphore);
				}

				for (u32 i = 0; i < count; i++)
				{
					VkSemaphore semaphore = VK_NULL_HANDLE;

					if (vkCreateSemaphore(target.device, &info, nullptr, &semaphore) != VK_SUCCESS)
					{
						return fail("vkCreateSemaphore failed");
					}

					m_rendered.push_back(semaphore);
				}

				m_open = true;
				return true;
			}

			void close() override
			{
				if (m_device)
				{
					vkDeviceWaitIdle(*m_device);
				}

				// The renderer goes first: it owns pipelines, pictures and frames on the device.
				m_renderer.shutdown();

				if (m_device)
				{
					for (const VkSemaphore semaphore : m_acquired)
					{
						vkDestroySemaphore(*m_device, semaphore, nullptr);
					}

					for (const VkSemaphore semaphore : m_rendered)
					{
						vkDestroySemaphore(*m_device, semaphore, nullptr);
					}
				}

				m_acquired.clear();
				m_rendered.clear();

				if (m_swapchain)
				{
					m_swapchain->destroy();
					m_swapchain.reset();
				}

				m_device = nullptr;

				if (m_instance_open)
				{
					m_instance.destroy();
					m_instance_open = false;
				}

				m_open = false;
			}

			bool is_open() const override
			{
				return m_open;
			}

			shelf::renderer& renderer() override
			{
				return m_renderer;
			}

			unsigned width() const override
			{
				return m_width;
			}

			unsigned height() const override
			{
				return m_height;
			}

			void set_preferred_refresh(double hz) override
			{
				ps5::video::set_preferred_refresh(hz);
			}

			double refresh_hz() const override
			{
				return ps5::video::last_display_mode().hz;
			}

			std::string describe() const override
			{
				const ps5::video::display_mode mode = ps5::video::last_display_mode();
				char text[96];
				std::snprintf(text, sizeof(text), "%u x %u at %.2f Hz", m_width ? m_width : mode.width, m_height ? m_height : mode.height, mode.hz);
				return text;
			}

			bool draw(const shelf::frame& frame) override
			{
				if (!m_open)
				{
					m_error = "the display is not open";
					return false;
				}

				u32 slot = 0;

				if (!m_renderer.begin_frame(slot))
				{
					m_error = "the renderer: " + m_renderer.error();
					return false;
				}

				u32 index = 0;
				VkResult status = m_swapchain->acquire_next_swapchain_image(m_acquired[slot], 2'000'000'000ull, &index);

				if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
				{
					m_error = fmt::format("acquiring an image failed: %d", static_cast<int>(status));
					return false;
				}

				if (!m_renderer.render(frame, index, m_acquired[slot], m_rendered[index]))
				{
					m_error = "the renderer: " + m_renderer.error();
					return false;
				}

				status = m_swapchain->present(m_rendered[index], index);

				if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
				{
					m_error = fmt::format("presenting a frame failed: %d", static_cast<int>(status));
					return false;
				}

				return true;
			}

			const std::string& error() const override
			{
				return m_error;
			}

		private:
			vk::instance m_instance;
			bool m_instance_open = false;
			std::unique_ptr<vk::swapchain_base> m_swapchain;
			vk::render_device* m_device = nullptr;
			shelf::renderer m_renderer;
			std::vector<VkSemaphore> m_acquired;
			std::vector<VkSemaphore> m_rendered;
			unsigned m_width = 0;
			unsigned m_height = 0;
			bool m_open = false;
			std::string m_error;
		};
	}

	std::unique_ptr<display> make_display()
	{
		return std::make_unique<console_display>();
	}
}
