// RPCS3-PS5: the console's picture output as a Vulkan surface (see ps5_display.h).
//
// The sequence is the standard one for a screen without a window system (what vkcube --display does): the physical
// device's displays, one display's modes, the planes and which of them can show the display, then
// vkCreateDisplayPlaneSurfaceKHR. RADV-PS5 answers with the one VideoOut display (see its wsi_common_videoout.c).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_display.h"
#include "ps5/logging/ps5_log.h"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace ps5::video
{
	namespace
	{
		std::atomic<double> g_preferred_hz{0.0};
		std::atomic<unsigned> g_last_width{0};
		std::atomic<unsigned> g_last_height{0};
		std::atomic<double> g_last_hz{0.0};
		std::atomic<unsigned> g_last_offered{0};
		std::mutex g_rates_mutex;
		std::vector<double> g_rates; // the refresh rates of the largest size, as the display listed them for the last surface

		// Lower is better: the distance from the preferred rate, or (none preferred) the rate itself, negated.
		double refresh_score(double hz, double preferred)
		{
			return preferred > 0.0 ? std::fabs(hz - preferred) - hz * 1e-6 : -hz;
		}
	}

	void set_preferred_refresh(double hz)
	{
		g_preferred_hz = hz > 0.0 ? hz : 0.0;
	}

	display_mode last_display_mode()
	{
		return {g_last_width, g_last_height, g_last_hz, g_last_offered};
	}

	double next_refresh_hz()
	{
		const double preferred = g_preferred_hz;
		std::lock_guard lock(g_rates_mutex);
		const auto best = std::min_element(g_rates.begin(), g_rates.end(), [&](double a, double b)
		{
			return refresh_score(a, preferred) < refresh_score(b, preferred);
		});
		return best == g_rates.end() ? 0.0 : *best;
	}

	VkSurfaceKHR create_display_surface(VkInstance instance, VkPhysicalDevice gpu)
	{
		// The display.
		uint32_t count = 0;

		if (vkGetPhysicalDeviceDisplayPropertiesKHR(gpu, &count, nullptr) != VK_SUCCESS || count == 0)
		{
			ps5::log::error("VK", "the driver offers no display (VK_KHR_display)");
			return VK_NULL_HANDLE;
		}

		std::vector<VkDisplayPropertiesKHR> displays(count);

		if (vkGetPhysicalDeviceDisplayPropertiesKHR(gpu, &count, displays.data()) < 0 || count == 0)
		{
			ps5::log::error("VK", "listing the displays failed");
			return VK_NULL_HANDLE;
		}

		const VkDisplayPropertiesKHR& display_properties = displays[0];
		const VkDisplayKHR display = display_properties.display;

		ps5::log::info("VK", "display \"%s\": %ux%u physical resolution, %u display(s) offered",
			display_properties.displayName ? display_properties.displayName : "?",
			display_properties.physicalResolution.width, display_properties.physicalResolution.height, count);

		// The mode: the largest, then the one nearest to the preferred refresh rate (the fastest when there is none).
		count = 0;

		if (vkGetDisplayModePropertiesKHR(gpu, display, &count, nullptr) != VK_SUCCESS || count == 0)
		{
			ps5::log::error("VK", "the display has no modes");
			return VK_NULL_HANDLE;
		}

		std::vector<VkDisplayModePropertiesKHR> modes(count);

		if (vkGetDisplayModePropertiesKHR(gpu, display, &count, modes.data()) < 0 || count == 0)
		{
			ps5::log::error("VK", "listing the display's modes failed");
			return VK_NULL_HANDLE;
		}

		modes.resize(count);

		for (uint32_t i = 0; i < count && i < 24; i++)
		{
			ps5::log::info("VK", "  mode %u: %ux%u at %.2f Hz", i, modes[i].parameters.visibleRegion.width, modes[i].parameters.visibleRegion.height,
				modes[i].parameters.refreshRate / 1000.0);
		}

		const auto area_of = [](const VkDisplayModePropertiesKHR& m)
		{
			return static_cast<uint64_t>(m.parameters.visibleRegion.width) * m.parameters.visibleRegion.height;
		};

		uint64_t largest = 0;

		for (const VkDisplayModePropertiesKHR& m : modes)
		{
			largest = std::max(largest, area_of(m));
		}

		const double preferred = g_preferred_hz;
		const VkDisplayModePropertiesKHR* best = nullptr;
		double best_score = 0.0;
		std::vector<double> rates;

		for (const VkDisplayModePropertiesKHR& m : modes)
		{
			if (area_of(m) != largest)
			{
				continue;
			}

			const double hz = m.parameters.refreshRate / 1000.0;
			const double score = refresh_score(hz, preferred);
			rates.push_back(hz);

			if (!best || score < best_score)
			{
				best = &m;
				best_score = score;
			}
		}

		const VkDisplayModeKHR mode = best->displayMode;
		const VkExtent2D extent = best->parameters.visibleRegion;

		ps5::log::info("VK", "display mode: %ux%u at %.2f Hz (%u mode(s) offered%s)", extent.width, extent.height,
			best->parameters.refreshRate / 1000.0, count, preferred > 0.0 ? ", a refresh rate near the preferred one wanted" : "");

		g_last_width = extent.width;
		g_last_height = extent.height;
		g_last_hz = best->parameters.refreshRate / 1000.0;
		g_last_offered = count;

		{
			std::lock_guard lock(g_rates_mutex);
			g_rates = std::move(rates);
		}

		// The plane: the first that can show this display, preferring one that already does.
		count = 0;

		if (vkGetPhysicalDeviceDisplayPlanePropertiesKHR(gpu, &count, nullptr) != VK_SUCCESS || count == 0)
		{
			ps5::log::error("VK", "the driver offers no display plane");
			return VK_NULL_HANDLE;
		}

		std::vector<VkDisplayPlanePropertiesKHR> planes(count);

		if (vkGetPhysicalDeviceDisplayPlanePropertiesKHR(gpu, &count, planes.data()) < 0 || count == 0)
		{
			ps5::log::error("VK", "listing the display planes failed");
			return VK_NULL_HANDLE;
		}

		planes.resize(count);

		uint32_t plane_index = UINT32_MAX;

		for (uint32_t i = 0; i < count; i++)
		{
			uint32_t supported_count = 0;

			if (vkGetDisplayPlaneSupportedDisplaysKHR(gpu, i, &supported_count, nullptr) != VK_SUCCESS || supported_count == 0)
			{
				continue;
			}

			std::vector<VkDisplayKHR> supported(supported_count);

			if (vkGetDisplayPlaneSupportedDisplaysKHR(gpu, i, &supported_count, supported.data()) < 0)
			{
				continue;
			}

			supported.resize(supported_count);

			if (std::find(supported.begin(), supported.end(), display) == supported.end())
			{
				continue;
			}

			// One that shows this display already wins; otherwise the first that can.
			if (plane_index == UINT32_MAX || planes[i].currentDisplay == display)
			{
				plane_index = i;

				if (planes[i].currentDisplay == display)
				{
					break;
				}
			}
		}

		if (plane_index == UINT32_MAX)
		{
			ps5::log::error("VK", "no display plane can show the display");
			return VK_NULL_HANDLE;
		}

		// Opaque: RPCS3 draws every pixel, and the plane has no other layer below it.
		VkDisplayPlaneAlphaFlagBitsKHR alpha = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
		VkDisplayPlaneCapabilitiesKHR capabilities{};

		if (vkGetDisplayPlaneCapabilitiesKHR(gpu, mode, plane_index, &capabilities) == VK_SUCCESS && !(capabilities.supportedAlpha & alpha))
		{
			ps5::log::warning("VK", "the plane does not list opaque alpha (supported: 0x%x): asking for it anyway", static_cast<unsigned>(capabilities.supportedAlpha));
		}

		VkDisplaySurfaceCreateInfoKHR info{};
		info.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
		info.displayMode = mode;
		info.planeIndex = plane_index;
		info.planeStackIndex = planes[plane_index].currentStackIndex;
		info.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
		info.globalAlpha = 1.0f;
		info.alphaMode = alpha;
		info.imageExtent = extent;

		VkSurfaceKHR surface = VK_NULL_HANDLE;
		const VkResult result = vkCreateDisplayPlaneSurfaceKHR(instance, &info, nullptr, &surface);

		if (result != VK_SUCCESS)
		{
			ps5::log::error("VK", "vkCreateDisplayPlaneSurfaceKHR failed: %d", static_cast<int>(result));
			return VK_NULL_HANDLE;
		}

		ps5::log::info("VK", "display surface on plane %u (stack %u)", plane_index, info.planeStackIndex);
		return surface;
	}
}
