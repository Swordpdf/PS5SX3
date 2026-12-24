// RPCS3-PS5: Vulkan without a loader (see vk_loader.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "vk_loader.h"
#include "ps5/logging/ps5_log.h"
#include "ps5_gpuprof_vk.h"
#include "ps5_vkq.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ps5::vk_loader
{
	namespace
	{
		// vk_entry_points.cpp lays the "missing" stubs 16 bytes apart.
		constexpr unsigned missing_stub_size = 16;

		std::atomic<unsigned> g_bound{0};

		void* missing_stub(unsigned index)
		{
			return const_cast<char*>(ps5_vk_missing_stubs) + static_cast<std::size_t>(missing_stub_size) * index;
		}

		// Before an instance exists every slot is on its "missing" stub, so a command called too early names itself
		// instead of jumping to nothing. (entry_count is a constant, so this is safe from any static initialiser.)
		struct slot_initialiser
		{
			slot_initialiser()
			{
				for (unsigned i = 0; i < entry_count; i++)
				{
					ps5_vk_slots[i] = missing_stub(i);
				}
			}
		};

		const slot_initialiser g_slot_initialiser;
	}

	void bind(VkInstance instance)
	{
		unsigned found = 0;
		std::string missing;

		for (unsigned i = 0; i < entry_count; i++)
		{
			const PFN_vkVoidFunction command = vk_icdGetInstanceProcAddr(instance, entry_names[i]);

			if (command)
			{
				found++;
			}
			else
			{
				if (missing.size() < 600)
				{
					missing += ' ';
					missing += entry_names[i];
				}
			}

			__atomic_store_n(&ps5_vk_slots[i], command ? reinterpret_cast<void*>(command) : missing_stub(i), __ATOMIC_RELEASE);
		}

		g_bound.store(found, std::memory_order_relaxed);

		// The GPU profile wraps some of the commands (if ps5.yml wants it), over what was just bound.
		ps5::gpuprof::install(instance);

		// m72: the RSX thread's per-draw commands recorded by a worker ("RSX Fast Paths: vkq"; not with the GPU profile).
		ps5::vkq::install(instance);

		if (missing.empty())
		{
			ps5::log::info("VK", "all %u Vulkan commands RPCS3 calls are bound to the driver", found);
		}
		else
		{
			// Not an error by itself: the ones of core versions above the instance's, and of extensions it did not
			// enable, are not offered, and RPCS3 does not call them. Calling one stops the title, naming it.
			ps5::log::info("VK", "%u of %u Vulkan commands bound to the driver; not offered by it:%s", found, entry_count, missing.c_str());
		}
	}

	unsigned bound_count()
	{
		return g_bound.load(std::memory_order_relaxed);
	}

	int find(const char* name)
	{
		for (unsigned i = 0; i < entry_count; i++)
		{
			if (std::strcmp(entry_names[i], name) == 0)
			{
				return static_cast<int>(i);
			}
		}

		return -1;
	}

	void* current(unsigned index)
	{
		if (index >= entry_count)
		{
			return nullptr;
		}

		void* const target = __atomic_load_n(&ps5_vk_slots[index], __ATOMIC_ACQUIRE);
		return target == missing_stub(index) ? nullptr : target;
	}

	void set(unsigned index, void* function)
	{
		if (index < entry_count && function)
		{
			__atomic_store_n(&ps5_vk_slots[index], function, __ATOMIC_RELEASE);
		}
	}
}

extern "C"
{
	[[noreturn]] void ps5_vk_missing(unsigned index)
	{
		ps5::log::error("VK", "the driver does not offer %s, which RPCS3 called: stopping the title",
			index < ps5::vk_loader::entry_count ? ps5::vk_loader::entry_names[index] : "a command that is not in the table");
		ps5::log::flush();
		std::abort();
	}

	// The commands that run before an instance exists: the driver's own, found with a null instance.
	VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* create_info, const VkAllocationCallbacks* allocator, VkInstance* instance)
	{
		const auto create = reinterpret_cast<PFN_vkCreateInstance>(vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));

		if (!create)
		{
			ps5::log::error("VK", "the driver does not offer vkCreateInstance: is RADV-PS5 linked in?");
			return VK_ERROR_INITIALIZATION_FAILED;
		}

		const VkResult result = create(create_info, allocator, instance);

		if (result == VK_SUCCESS)
		{
			ps5::vk_loader::bind(*instance);
		}

		return result;
	}

	VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceExtensionProperties(const char* layer_name, uint32_t* count, VkExtensionProperties* properties)
	{
		const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
		return enumerate ? enumerate(layer_name, count, properties) : VK_ERROR_INITIALIZATION_FAILED;
	}

	VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceLayerProperties(uint32_t* count, VkLayerProperties* properties)
	{
		const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceLayerProperties>(vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceLayerProperties"));

		if (!enumerate)
		{
			// No layers: there is no loader to find any.
			*count = 0;
			return VK_SUCCESS;
		}

		return enumerate(count, properties);
	}

	VKAPI_ATTR VkResult VKAPI_CALL vkEnumerateInstanceVersion(uint32_t* api_version)
	{
		const auto version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));

		if (!version)
		{
			// A driver without it is a Vulkan 1.0 one.
			*api_version = VK_API_VERSION_1_0;
			return VK_SUCCESS;
		}

		return version(api_version);
	}

	// The instance argument is passed through as it is; RPCS3 gives an instance, or null for the global commands.
	VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char* name)
	{
		return vk_icdGetInstanceProcAddr(instance, name);
	}
}
