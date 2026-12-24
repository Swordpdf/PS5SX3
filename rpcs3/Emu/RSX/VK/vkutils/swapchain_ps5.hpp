#pragma once

#include "swapchain_core.h"

#ifdef RPCS3_PLATFORM_PS5
#include "ps5/video/ps5_display.h"
#endif

namespace vk
{
#if defined(RPCS3_PLATFORM_PS5)
	// The console has no window system and no software present path: RADV-PS5 presents through VideoOut, offered
	// as a VK_KHR_display display (ps5/video/ps5_display.cpp). The native (software) swapchain is never taken:
	// the driver's queue can present. It exists because instance::create_swapchain names it.
	using swapchain_PS5 = native_swapchain_base;
	using swapchain_NATIVE = swapchain_PS5;

	[[maybe_unused]] static
	VkSurfaceKHR make_WSI_surface(VkInstance vk_instance, display_handle_t /*window_handle*/, WSI_config* config)
	{
		// A display surface needs the physical device (its displays), which the config carries.
		return ensure(ps5::video::create_display_surface(vk_instance, config->physical_device), "Failed to initialize the Vulkan display surface (VideoOut)");
	}
#endif
}
