// RPCS3-PS5: the GPU probe (see ps5_gpu_probe.h).
//
// Plain Vulkan: nothing here uses RPCS3's renderer classes, so the same code runs on the console (through the commands
// vk_entry_points.cpp binds to RADV-PS5) and in the host harness (the system's Vulkan). The first step that fails ends a test with a
// message that names it and the others go on; a submission that does not finish (a hung GPU) or a lost device ends everything, and
// the objects it used are left alone (destroying them would wait for the GPU too).
//
// The timing is the CPU's clock around a submission and its fence. Each timed submission holds enough work to take about 60 ms
// (`per_repeat` grows the repeat count until it does), so that the cost of the submission itself does not show, and the best of
// three runs is taken (the first also pays for the clocks' rise). No submission is meant to take more than a fraction of a second.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_gpu_probe.h"
#include "ps5/logging/ps5_log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ps5::video
{
	namespace
	{
		// The probe's compute shaders (rpcs3/ps5/video/probe_shaders/*.comp, compiled by tools/ps5/shelf/build-shaders.sh).
#include "ps5_probe_shaders.inc"

		constexpr const char* c_tag = "GPU";
		constexpr u32 c_none = 0xffffffffu;
		constexpr u64 c_fence_timeout_ns = 10'000'000'000ull; // a submission that takes longer is a hung GPU

		using clock_type = std::chrono::steady_clock;

		double seconds_between(clock_type::time_point from, clock_type::time_point to)
		{
			return std::chrono::duration<double>(to - from).count();
		}

		// Set when a submission did not finish or the device was lost: nothing touches the device after that.
		bool g_dead = false;

		// Tells the compiler that the memory behind `pointer` is used from here on (a copy into it, or out of it, is not dead code).
		inline void keep_memory(void* pointer)
		{
			asm volatile("" : : "r"(pointer) : "memory");
		}

		const char* result_name(VkResult result)
		{
			switch (result)
			{
			case VK_SUCCESS: return "VK_SUCCESS";
			case VK_NOT_READY: return "VK_NOT_READY";
			case VK_TIMEOUT: return "VK_TIMEOUT";
			case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
			case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
			case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
			case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
			case VK_ERROR_MEMORY_MAP_FAILED: return "VK_ERROR_MEMORY_MAP_FAILED";
			case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
			case VK_ERROR_TOO_MANY_OBJECTS: return "VK_ERROR_TOO_MANY_OBJECTS";
			case VK_ERROR_FORMAT_NOT_SUPPORTED: return "VK_ERROR_FORMAT_NOT_SUPPORTED";
			case VK_ERROR_FRAGMENTED_POOL: return "VK_ERROR_FRAGMENTED_POOL";
			case VK_ERROR_OUT_OF_POOL_MEMORY: return "VK_ERROR_OUT_OF_POOL_MEMORY";
			default: return "another VkResult";
			}
		}

		std::string version_text(u32 version)
		{
			return fmt::format("%u.%u.%u", version >> 22, (version >> 12) & 0x3ffu, version & 0xfffu);
		}

		// A list of words as lines of at most about 170 characters, the first line starting with `label`.
		void log_words(const std::string& label, const std::vector<std::string>& words)
		{
			std::string line = label;

			for (const std::string& word : words)
			{
				if (!line.empty() && line.size() + 1 + word.size() > 170)
				{
					ps5::log::info(c_tag, "%s", line.c_str());
					line = "   ";
				}

				line += ' ';
				line += word;
			}

			if (!line.empty())
			{
				ps5::log::info(c_tag, "%s", line.c_str());
			}
		}

		bool has_word(const std::vector<std::string>& words, const char* word)
		{
			return std::find(words.begin(), words.end(), word) != words.end();
		}

		std::vector<std::string> device_extensions(VkPhysicalDevice physical)
		{
			u32 count = 0;
			vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, nullptr);

			std::vector<VkExtensionProperties> list(count);

			if (count)
			{
				vkEnumerateDeviceExtensionProperties(physical, nullptr, &count, list.data());
			}

			std::vector<std::string> names;

			for (u32 i = 0; i < count && i < list.size(); i++)
			{
				names.emplace_back(list[i].extensionName);
			}

			std::sort(names.begin(), names.end());
			return names;
		}

		// vkGetPhysicalDeviceProperties2 with the structures of the driver's version and extensions chained on.
		struct properties_chain
		{
			VkPhysicalDeviceProperties2 base{};
			VkPhysicalDeviceDriverProperties driver{};
			VkPhysicalDeviceSubgroupProperties subgroup{};
			VkPhysicalDeviceMaintenance3Properties maintenance3{};
			VkPhysicalDeviceShaderCorePropertiesAMD core{};
			VkPhysicalDeviceShaderCoreProperties2AMD core2{};
			VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_memory{};
			bool have_driver = false;
			bool have_subgroup = false;
			bool have_maintenance3 = false;
			bool have_core = false;
			bool have_core2 = false;
			bool have_host_memory = false;

			void query(VkPhysicalDevice physical, u32 api, const std::vector<std::string>& extensions)
			{
				void** tail = &base.pNext;

				const auto add = [&](auto& structure, VkStructureType type)
				{
					structure.sType = type;
					*tail = &structure;
					tail = &structure.pNext;
				};

				base.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;

				if (api >= VK_API_VERSION_1_2 || has_word(extensions, "VK_KHR_driver_properties"))
				{
					add(driver, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES);
					have_driver = true;
				}

				if (api >= VK_API_VERSION_1_1)
				{
					add(subgroup, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES);
					add(maintenance3, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES);
					have_subgroup = have_maintenance3 = true;
				}

				if (has_word(extensions, "VK_AMD_shader_core_properties"))
				{
					add(core, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_AMD);
					have_core = true;
				}

				if (has_word(extensions, "VK_AMD_shader_core_properties2"))
				{
					add(core2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_CORE_PROPERTIES_2_AMD);
					have_core2 = true;
				}

				if (has_word(extensions, "VK_EXT_external_memory_host"))
				{
					add(host_memory, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT);
					have_host_memory = true;
				}

				if (api >= VK_API_VERSION_1_1)
				{
					vkGetPhysicalDeviceProperties2(physical, &base);
				}
				else
				{
					have_driver = have_subgroup = have_maintenance3 = have_core = have_core2 = have_host_memory = false;
				}
			}

			// Compute units by the AMD shader core properties (0 when the driver does not give them).
			u32 compute_units() const
			{
				return have_core ? core.shaderEngineCount * core.shaderArraysPerEngineCount * core.computeUnitsPerShaderArray : 0;
			}
		};

		const char* vendor_name(u32 id)
		{
			switch (id)
			{
			case 0x1002: return "AMD";
			case 0x10de: return "NVIDIA";
			case 0x8086: return "Intel";
			case 0x1ae0: return "Google";
			case 0x10005: return "Mesa";
			default: return "unknown vendor";
			}
		}

		const char* device_type_name(VkPhysicalDeviceType type)
		{
			switch (type)
			{
			case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated GPU";
			case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete GPU";
			case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual GPU";
			case VK_PHYSICAL_DEVICE_TYPE_CPU: return "software";
			default: return "other type";
			}
		}

		std::string memory_flags_text(VkMemoryPropertyFlags flags)
		{
			static constexpr struct
			{
				VkMemoryPropertyFlags bit;
				const char* name;
			} c_names[] = {
				{VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, "device-local"},
				{VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, "host-visible"},
				{VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, "host-coherent"},
				{VK_MEMORY_PROPERTY_HOST_CACHED_BIT, "host-cached"},
				{VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT, "lazy"},
				{VK_MEMORY_PROPERTY_PROTECTED_BIT, "protected"},
				{0x40, "amd-device-coherent"},
				{0x80, "amd-device-uncached"},
			};

			std::string text;

			for (const auto& entry : c_names)
			{
				if (flags & entry.bit)
				{
					text += text.empty() ? "" : "+";
					text += entry.name;
				}
			}

			return text.empty() ? "plain" : text;
		}

		constexpr const char* c_feature_names[] = {
			"robustBufferAccess", "fullDrawIndexUint32", "imageCubeArray", "independentBlend", "geometryShader", "tessellationShader",
			"sampleRateShading", "dualSrcBlend", "logicOp", "multiDrawIndirect", "drawIndirectFirstInstance", "depthClamp", "depthBiasClamp",
			"fillModeNonSolid", "depthBounds", "wideLines", "largePoints", "alphaToOne", "multiViewport", "samplerAnisotropy",
			"textureCompressionETC2", "textureCompressionASTC_LDR", "textureCompressionBC", "occlusionQueryPrecise", "pipelineStatisticsQuery",
			"vertexPipelineStoresAndAtomics", "fragmentStoresAndAtomics", "shaderTessellationAndGeometryPointSize", "shaderImageGatherExtended",
			"shaderStorageImageExtendedFormats", "shaderStorageImageMultisample", "shaderStorageImageReadWithoutFormat",
			"shaderStorageImageWriteWithoutFormat", "shaderUniformBufferArrayDynamicIndexing", "shaderSampledImageArrayDynamicIndexing",
			"shaderStorageBufferArrayDynamicIndexing", "shaderStorageImageArrayDynamicIndexing", "shaderClipDistance", "shaderCullDistance",
			"shaderFloat64", "shaderInt64", "shaderInt16", "shaderResourceResidency", "shaderResourceMinLod", "sparseBinding",
			"sparseResidencyBuffer", "sparseResidencyImage2D", "sparseResidencyImage3D", "sparseResidency2Samples", "sparseResidency4Samples",
			"sparseResidency8Samples", "sparseResidency16Samples", "sparseResidencyAliased", "variableMultisampleRate", "inheritedQueries"};

		static_assert(sizeof(c_feature_names) / sizeof(c_feature_names[0]) * sizeof(VkBool32) == sizeof(VkPhysicalDeviceFeatures));

		struct format_entry
		{
			const char* name;
			VkFormat format;
		};

		// The formats RPCS3's renderer (and a 4K output) lean on.
		constexpr format_entry c_formats[] = {
			{"R8", VK_FORMAT_R8_UNORM},
			{"R8G8", VK_FORMAT_R8G8_UNORM},
			{"R8G8B8A8", VK_FORMAT_R8G8B8A8_UNORM},
			{"B8G8R8A8", VK_FORMAT_B8G8R8A8_UNORM},
			{"B8G8R8A8_SRGB", VK_FORMAT_B8G8R8A8_SRGB},
			{"R5G6B5", VK_FORMAT_R5G6B5_UNORM_PACK16},
			{"A1R5G5B5", VK_FORMAT_A1R5G5B5_UNORM_PACK16},
			{"A2B10G10R10", VK_FORMAT_A2B10G10R10_UNORM_PACK32},
			{"R16", VK_FORMAT_R16_UNORM},
			{"R16_SFLOAT", VK_FORMAT_R16_SFLOAT},
			{"R16G16B16A16_SFLOAT", VK_FORMAT_R16G16B16A16_SFLOAT},
			{"R32_SFLOAT", VK_FORMAT_R32_SFLOAT},
			{"R32G32B32A32_SFLOAT", VK_FORMAT_R32G32B32A32_SFLOAT},
			{"D16", VK_FORMAT_D16_UNORM},
			{"D24_S8", VK_FORMAT_D24_UNORM_S8_UINT},
			{"D32_S8", VK_FORMAT_D32_SFLOAT_S8_UINT},
			{"D32", VK_FORMAT_D32_SFLOAT},
			{"X8_D24", VK_FORMAT_X8_D24_UNORM_PACK32},
			{"BC1", VK_FORMAT_BC1_RGBA_UNORM_BLOCK},
			{"BC2", VK_FORMAT_BC2_UNORM_BLOCK},
			{"BC3", VK_FORMAT_BC3_UNORM_BLOCK},
			{"BC7", VK_FORMAT_BC7_UNORM_BLOCK},
		};

		std::string format_flags_text(VkFormatFeatureFlags features)
		{
			static constexpr struct
			{
				VkFormatFeatureFlags bit;
				char letter;
			} c_letters[] = {
				{VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, 'S'},
				{VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, 'F'},
				{VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, 'W'},
				{VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, 'C'},
				{VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT, 'B'},
				{VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT, 'D'},
				{VK_FORMAT_FEATURE_BLIT_SRC_BIT, 'b'},
				{VK_FORMAT_FEATURE_BLIT_DST_BIT, 'd'},
			};

			std::string text;

			for (const auto& entry : c_letters)
			{
				if (features & entry.bit)
				{
					text += entry.letter;
				}
			}

			return text.empty() ? "-" : text;
		}

		// ------------------------------------------------------------------------------------------------------------------------
		// Objects for the timed tests.

		// What a resource needs from the device, and the first failure's text.
		struct env
		{
			VkPhysicalDevice physical = VK_NULL_HANDLE;
			VkDevice device = VK_NULL_HANDLE;
			VkPhysicalDeviceMemoryProperties memory{};
			std::string error;

			bool check(VkResult result, const char* what)
			{
				if (result == VK_SUCCESS)
				{
					return true;
				}

				if (result == VK_ERROR_DEVICE_LOST)
				{
					g_dead = true;
				}

				if (error.empty())
				{
					error = fmt::format("%s failed: %s (%d)", what, result_name(result), static_cast<int>(result));
				}

				return false;
			}
		};

		// An env with a queue, a command buffer and a fence: what a timed submission needs.
		struct context : env
		{
			VkQueue queue = VK_NULL_HANDLE;
			u32 family = 0;
			VkCommandPool pool = VK_NULL_HANDLE;
			VkCommandBuffer cb = VK_NULL_HANDLE;
			VkFence fence = VK_NULL_HANDLE;

			bool ok() const
			{
				return error.empty() && !g_dead;
			}

			bool create(VkPhysicalDevice physical_device, VkDevice logical_device, VkQueue queue_handle, u32 queue_family)
			{
				physical = physical_device;
				device = logical_device;
				queue = queue_handle;
				family = queue_family;
				vkGetPhysicalDeviceMemoryProperties(physical, &memory);

				VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
				pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
				pool_info.queueFamilyIndex = family;

				if (!check(vkCreateCommandPool(device, &pool_info, nullptr, &pool), "vkCreateCommandPool"))
				{
					return false;
				}

				VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
				alloc.commandPool = pool;
				alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
				alloc.commandBufferCount = 1;

				if (!check(vkAllocateCommandBuffers(device, &alloc, &cb), "vkAllocateCommandBuffers"))
				{
					return false;
				}

				VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
				return check(vkCreateFence(device, &fence_info, nullptr, &fence), "vkCreateFence");
			}

			void destroy()
			{
				if (!g_dead && device)
				{
					if (fence)
					{
						vkDestroyFence(device, fence, nullptr);
					}

					if (pool)
					{
						vkDestroyCommandPool(device, pool, nullptr); // frees the command buffer
					}
				}

				fence = VK_NULL_HANDLE;
				pool = VK_NULL_HANDLE;
				cb = VK_NULL_HANDLE;
			}
		};

		// Records with `record(cb)`, submits, waits, and returns the seconds from the submit to the fence (negative on a failure,
		// which is in context::error).
		template <typename F>
		double timed_submit(context& ctx, F&& record)
		{
			if (!ctx.ok())
			{
				return -1.0;
			}

			if (!ctx.check(vkResetCommandBuffer(ctx.cb, 0), "vkResetCommandBuffer"))
			{
				return -1.0;
			}

			VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
			begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;

			if (!ctx.check(vkBeginCommandBuffer(ctx.cb, &begin), "vkBeginCommandBuffer"))
			{
				return -1.0;
			}

			record(ctx.cb);

			if (!ctx.check(vkEndCommandBuffer(ctx.cb), "vkEndCommandBuffer") || !ctx.check(vkResetFences(ctx.device, 1, &ctx.fence), "vkResetFences"))
			{
				return -1.0;
			}

			VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
			submit.commandBufferCount = 1;
			submit.pCommandBuffers = &ctx.cb;

			const auto start = clock_type::now();

			if (!ctx.check(vkQueueSubmit(ctx.queue, 1, &submit, ctx.fence), "vkQueueSubmit"))
			{
				return -1.0;
			}

			const VkResult waited = vkWaitForFences(ctx.device, 1, &ctx.fence, VK_TRUE, c_fence_timeout_ns);
			const auto end = clock_type::now();

			if (waited == VK_TIMEOUT)
			{
				g_dead = true;
				ctx.error = "a submission did not finish within 10 s (the GPU is hung?)";
				return -1.0;
			}

			if (!ctx.check(waited, "vkWaitForFences"))
			{
				return -1.0;
			}

			return seconds_between(start, end);
		}

		// `record(cb, n)` records n repeats of a piece of work. n grows until one submission takes about `target_s`; the best of three
		// runs at that n, divided by n, is returned (negative on a failure).
		template <typename F>
		double per_repeat(context& ctx, F&& record, double target_s, u32 max_n)
		{
			u32 n = 2;
			double t = timed_submit(ctx, [&](VkCommandBuffer cb) { record(cb, n); });

			// The first run pays for the pipeline's first use and the clocks' rise: it only sizes the next.
			for (int step = 0; step < 8 && t >= 0.0 && t < target_s * 0.5 && n < max_n; step++)
			{
				const double scale = std::clamp(target_s / std::max(t, 1e-6), 2.0, 32.0);
				n = static_cast<u32>(std::min(static_cast<double>(max_n), std::ceil(static_cast<double>(n) * scale)));
				t = timed_submit(ctx, [&](VkCommandBuffer cb) { record(cb, n); });
			}

			if (t < 0.0)
			{
				return -1.0;
			}

			double best = t;

			for (int run = 0; run < 2; run++)
			{
				const double again = timed_submit(ctx, [&](VkCommandBuffer cb) { record(cb, n); });

				if (again < 0.0)
				{
					return -1.0;
				}

				best = std::min(best, again);
			}

			return best / static_cast<double>(n);
		}

		u32 find_memory_type(const VkPhysicalDeviceMemoryProperties& memory, u32 allowed_bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
		{
			for (u32 i = 0; i < memory.memoryTypeCount; i++)
			{
				const VkMemoryPropertyFlags flags = memory.memoryTypes[i].propertyFlags;

				if ((allowed_bits & (1u << i)) && (flags & want) == want && (flags & avoid) == 0)
				{
					return i;
				}
			}

			return c_none;
		}

		struct buffer
		{
			VkDevice device = VK_NULL_HANDLE;
			VkBuffer handle = VK_NULL_HANDLE;
			VkDeviceMemory memory = VK_NULL_HANDLE;
			VkDeviceSize size = 0;
			void* mapped = nullptr;
			u32 type = c_none;

			buffer() = default;
			buffer(const buffer&) = delete;
			buffer& operator=(const buffer&) = delete;

			~buffer()
			{
				destroy();
			}

			void destroy()
			{
				if (!g_dead && device)
				{
					if (mapped)
					{
						vkUnmapMemory(device, memory);
					}

					if (handle)
					{
						vkDestroyBuffer(device, handle, nullptr);
					}

					if (memory)
					{
						vkFreeMemory(device, memory, nullptr);
					}
				}

				handle = VK_NULL_HANDLE;
				memory = VK_NULL_HANDLE;
				mapped = nullptr;
				size = 0;
			}
		};

		// A buffer in a memory type with the flags `want` and none of `avoid`, or (`exact_type`) in that type. Maps it when asked.
		bool make_buffer(env& e, buffer& out, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid, bool map, u32 exact_type = c_none)
		{
			out.device = e.device;

			VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
			info.size = size;
			info.usage = usage;
			info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

			if (!e.check(vkCreateBuffer(e.device, &info, nullptr, &out.handle), "vkCreateBuffer"))
			{
				return false;
			}

			VkMemoryRequirements requirements{};
			vkGetBufferMemoryRequirements(e.device, out.handle, &requirements);

			u32 type = exact_type;

			if (type == c_none)
			{
				type = find_memory_type(e.memory, requirements.memoryTypeBits, want, avoid);
			}
			else if (!(requirements.memoryTypeBits & (1u << type)))
			{
				type = c_none;
			}

			if (type == c_none)
			{
				e.error = fmt::format("no memory type for a %llu byte buffer (wanted flags 0x%x)", static_cast<unsigned long long>(size), static_cast<u32>(want));
				return false;
			}

			VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
			alloc.allocationSize = requirements.size;
			alloc.memoryTypeIndex = type;

			if (!e.check(vkAllocateMemory(e.device, &alloc, nullptr, &out.memory), "vkAllocateMemory") ||
				!e.check(vkBindBufferMemory(e.device, out.handle, out.memory, 0), "vkBindBufferMemory"))
			{
				return false;
			}

			out.size = size;
			out.type = type;

			if (map && !e.check(vkMapMemory(e.device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped), "vkMapMemory"))
			{
				return false;
			}

			return true;
		}

		// Device memory that the host cannot see when there is such (the GPU's own), else any device-local, else anything.
		bool make_device_buffer(env& e, buffer& out, VkDeviceSize size, VkBufferUsageFlags usage)
		{
			if (make_buffer(e, out, size, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, false))
			{
				return true;
			}

			out.destroy();
			e.error.clear();

			if (make_buffer(e, out, size, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false))
			{
				return true;
			}

			out.destroy();
			e.error.clear();
			return make_buffer(e, out, size, usage, 0, 0, false);
		}

		struct compute_pipeline
		{
			VkDevice device = VK_NULL_HANDLE;
			VkShaderModule module = VK_NULL_HANDLE;
			VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
			VkPipelineLayout layout = VK_NULL_HANDLE;
			VkPipeline pipeline = VK_NULL_HANDLE;
			VkDescriptorPool pool = VK_NULL_HANDLE;
			VkDescriptorSet set = VK_NULL_HANDLE;
			double compile_ms = 0.0;

			compute_pipeline() = default;
			compute_pipeline(const compute_pipeline&) = delete;
			compute_pipeline& operator=(const compute_pipeline&) = delete;

			~compute_pipeline()
			{
				destroy();
			}

			void destroy()
			{
				if (!g_dead && device)
				{
					if (pipeline)
					{
						vkDestroyPipeline(device, pipeline, nullptr);
					}

					if (layout)
					{
						vkDestroyPipelineLayout(device, layout, nullptr);
					}

					if (pool)
					{
						vkDestroyDescriptorPool(device, pool, nullptr); // frees the set
					}

					if (set_layout)
					{
						vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
					}

					if (module)
					{
						vkDestroyShaderModule(device, module, nullptr);
					}
				}

				pipeline = VK_NULL_HANDLE;
				layout = VK_NULL_HANDLE;
				pool = VK_NULL_HANDLE;
				set_layout = VK_NULL_HANDLE;
				module = VK_NULL_HANDLE;
				set = VK_NULL_HANDLE;
			}

			// One descriptor set of `bindings` descriptors of one type (storage buffers, or one storage image), a push constant
			// block of `push_bytes`, and the shader's "main".
			bool create(env& e, const u32* spirv, usz spirv_bytes, VkDescriptorType type, u32 bindings, u32 push_bytes)
			{
				device = e.device;

				VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
				module_info.codeSize = spirv_bytes;
				module_info.pCode = spirv;

				if (!e.check(vkCreateShaderModule(device, &module_info, nullptr, &module), "vkCreateShaderModule"))
				{
					return false;
				}

				std::vector<VkDescriptorSetLayoutBinding> binding_list(bindings);

				for (u32 i = 0; i < bindings; i++)
				{
					binding_list[i] = {};
					binding_list[i].binding = i;
					binding_list[i].descriptorType = type;
					binding_list[i].descriptorCount = 1;
					binding_list[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
				}

				VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
				set_info.bindingCount = bindings;
				set_info.pBindings = binding_list.data();

				if (!e.check(vkCreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout), "vkCreateDescriptorSetLayout"))
				{
					return false;
				}

				VkPushConstantRange range{};
				range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
				range.offset = 0;
				range.size = push_bytes;

				VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
				layout_info.setLayoutCount = 1;
				layout_info.pSetLayouts = &set_layout;
				layout_info.pushConstantRangeCount = 1;
				layout_info.pPushConstantRanges = &range;

				if (!e.check(vkCreatePipelineLayout(device, &layout_info, nullptr, &layout), "vkCreatePipelineLayout"))
				{
					return false;
				}

				VkComputePipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
				pipeline_info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
				pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
				pipeline_info.stage.module = module;
				pipeline_info.stage.pName = "main";
				pipeline_info.layout = layout;

				const auto start = clock_type::now();

				if (!e.check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, nullptr, &pipeline), "vkCreateComputePipelines"))
				{
					return false;
				}

				compile_ms = seconds_between(start, clock_type::now()) * 1000.0;

				VkDescriptorPoolSize pool_size{};
				pool_size.type = type;
				pool_size.descriptorCount = bindings;

				VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
				pool_info.maxSets = 1;
				pool_info.poolSizeCount = 1;
				pool_info.pPoolSizes = &pool_size;

				if (!e.check(vkCreateDescriptorPool(device, &pool_info, nullptr, &pool), "vkCreateDescriptorPool"))
				{
					return false;
				}

				VkDescriptorSetAllocateInfo set_alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
				set_alloc.descriptorPool = pool;
				set_alloc.descriptorSetCount = 1;
				set_alloc.pSetLayouts = &set_layout;
				return e.check(vkAllocateDescriptorSets(device, &set_alloc, &set), "vkAllocateDescriptorSets");
			}

			void bind_buffers(const std::vector<VkBuffer>& buffers)
			{
				std::vector<VkDescriptorBufferInfo> infos(buffers.size());
				std::vector<VkWriteDescriptorSet> writes(buffers.size());

				for (usz i = 0; i < buffers.size(); i++)
				{
					infos[i] = {};
					infos[i].buffer = buffers[i];
					infos[i].offset = 0;
					infos[i].range = VK_WHOLE_SIZE;

					writes[i] = {};
					writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
					writes[i].dstSet = set;
					writes[i].dstBinding = static_cast<u32>(i);
					writes[i].descriptorCount = 1;
					writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
					writes[i].pBufferInfo = &infos[i];
				}

				vkUpdateDescriptorSets(device, static_cast<u32>(writes.size()), writes.data(), 0, nullptr);
			}

			void bind_image(VkImageView view)
			{
				VkDescriptorImageInfo info{};
				info.imageView = view;
				info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

				VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
				write.dstSet = set;
				write.dstBinding = 0;
				write.descriptorCount = 1;
				write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
				write.pImageInfo = &info;
				vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
			}

			void begin(VkCommandBuffer cb) const
			{
				vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
				vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
			}

			void push(VkCommandBuffer cb, const void* data, u32 bytes) const
			{
				vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, bytes, data);
			}
		};

		void compute_barrier(VkCommandBuffer cb)
		{
			VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
			barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
			vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
		}

		void transfer_barrier(VkCommandBuffer cb)
		{
			VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
			vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
		}

		struct alu_push
		{
			u32 iterations;
			float seed;
		};

		struct pixel_push
		{
			u32 iterations;
			u32 frame;
		};

		// A storage image of the output's size, the pixel shader over it, and what it takes to put the image in a command buffer.
		struct pixel_pass
		{
			VkDevice device = VK_NULL_HANDLE;
			u32 width = 0;
			u32 height = 0;
			VkImage image = VK_NULL_HANDLE;
			VkDeviceMemory memory = VK_NULL_HANDLE;
			VkImageView view = VK_NULL_HANDLE;
			compute_pipeline pipe;
			bool fresh = true; // not used yet: the image's layout is still UNDEFINED

			pixel_pass() = default;
			pixel_pass(const pixel_pass&) = delete;
			pixel_pass& operator=(const pixel_pass&) = delete;

			~pixel_pass()
			{
				destroy();
			}

			void destroy()
			{
				pipe.destroy();

				if (!g_dead && device)
				{
					if (view)
					{
						vkDestroyImageView(device, view, nullptr);
					}

					if (image)
					{
						vkDestroyImage(device, image, nullptr);
					}

					if (memory)
					{
						vkFreeMemory(device, memory, nullptr);
					}
				}

				view = VK_NULL_HANDLE;
				image = VK_NULL_HANDLE;
				memory = VK_NULL_HANDLE;
				fresh = true;
			}

			bool create(env& e, u32 w, u32 h)
			{
				device = e.device;
				width = w;
				height = h;

				VkFormatProperties format_properties{};
				vkGetPhysicalDeviceFormatProperties(e.physical, VK_FORMAT_R8G8B8A8_UNORM, &format_properties);

				if (!(format_properties.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
				{
					e.error = "R8G8B8A8_UNORM cannot be a storage image on this device";
					return false;
				}

				VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
				info.imageType = VK_IMAGE_TYPE_2D;
				info.format = VK_FORMAT_R8G8B8A8_UNORM;
				info.extent = {w, h, 1};
				info.mipLevels = 1;
				info.arrayLayers = 1;
				info.samples = VK_SAMPLE_COUNT_1_BIT;
				info.tiling = VK_IMAGE_TILING_OPTIMAL;
				info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
				info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
				info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

				if (!e.check(vkCreateImage(device, &info, nullptr, &image), "vkCreateImage"))
				{
					return false;
				}

				VkMemoryRequirements requirements{};
				vkGetImageMemoryRequirements(device, image, &requirements);

				u32 type = find_memory_type(e.memory, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);

				if (type == c_none)
				{
					type = find_memory_type(e.memory, requirements.memoryTypeBits, 0, 0);
				}

				if (type == c_none)
				{
					e.error = "no memory type for the storage image";
					return false;
				}

				VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
				alloc.allocationSize = requirements.size;
				alloc.memoryTypeIndex = type;

				if (!e.check(vkAllocateMemory(device, &alloc, nullptr, &memory), "vkAllocateMemory (image)") ||
					!e.check(vkBindImageMemory(device, image, memory, 0), "vkBindImageMemory"))
				{
					return false;
				}

				VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
				view_info.image = image;
				view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
				view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
				view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

				if (!e.check(vkCreateImageView(device, &view_info, nullptr, &view), "vkCreateImageView"))
				{
					return false;
				}

				if (!pipe.create(e, probe_spv_probe_pixels_comp, sizeof(probe_spv_probe_pixels_comp), VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, sizeof(pixel_push)))
				{
					return false;
				}

				pipe.bind_image(view);
				return true;
			}

			// The pass: `level` rounds of arithmetic per pixel, then the barrier that makes the pixels readable by the transfer
			// stage (copies out of the image).
			void record(VkCommandBuffer cb, u32 level, u32 frame)
			{
				VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
				barrier.srcAccessMask = fresh ? 0 : VK_ACCESS_TRANSFER_READ_BIT;
				barrier.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				barrier.oldLayout = fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
				barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
				barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
				barrier.image = image;
				barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
				vkCmdPipelineBarrier(cb, fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
					0, nullptr, 0, nullptr, 1, &barrier);
				fresh = false;

				pipe.begin(cb);
				const pixel_push push{level, frame};
				pipe.push(cb, &push, sizeof(push));
				vkCmdDispatch(cb, (width + 15) / 16, (height + 15) / 16, 1);

				barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
				barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
				vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
			}
		};

		// ------------------------------------------------------------------------------------------------------------------------
		// The tests.

		struct report
		{
			bool quick = false;
			u32 compute_units = 0;
			double tflops = 0.0;
			double fill_gbs = 0.0;
			double copy_gbs = 0.0; // bytes copied a second (twice that crosses the memory)
			double shader_gbs = 0.0; // the same for the copy shader
			double cpu_write_gbs = 0.0;
			double cpu_read_gbs = 0.0;
			std::vector<std::pair<u32, double>> pass_ms; // rounds per pixel, milliseconds per 4K frame
			int pass_check = -1;                         // -1 not done, 0 wrong pixels, 1 right
			std::vector<std::string> stopped;            // tests that ended early, and why
		};

		double target_seconds(const report& rep)
		{
			return rep.quick ? 0.01 : 0.06;
		}

		void test_alu(context& ctx, report& rep)
		{
			const u32 invocations = rep.quick ? (1u << 14) : (1u << 20);
			const u32 groups = invocations / 256;
			const u32 iterations = rep.quick ? 32 : 1024;

			buffer out;
			compute_pipeline pipe;

			if (!make_device_buffer(ctx, out, static_cast<VkDeviceSize>(invocations) * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
				!pipe.create(ctx, probe_spv_probe_alu_comp, sizeof(probe_spv_probe_alu_comp), VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, sizeof(alu_push)))
			{
				return;
			}

			pipe.bind_buffers({out.handle});
			ps5::log::info(c_tag, "ALU shader: compiled in %.1f ms", pipe.compile_ms);

			const double per = per_repeat(
				ctx,
				[&](VkCommandBuffer cb, u32 n)
				{
					pipe.begin(cb);

					for (u32 i = 0; i < n; i++)
					{
						const alu_push push{iterations, 0.5f + 0.001f * static_cast<float>(i & 15)};
						pipe.push(cb, &push, sizeof(push));
						vkCmdDispatch(cb, groups, 1, 1);
						compute_barrier(cb);
					}
				},
				target_seconds(rep), 512);

			if (per <= 0.0)
			{
				return;
			}

			const double flops = static_cast<double>(invocations) * static_cast<double>(iterations) * 32.0;
			rep.tflops = flops / per / 1e12;

			std::string implied;

			if (rep.compute_units)
			{
				// 64 lanes a compute unit, two flops a lane a clock (RDNA and GCN alike).
				implied = fmt::format(", which is %.2f GHz on %u compute units", rep.tflops * 1e12 / (rep.compute_units * 128.0) / 1e9, rep.compute_units);
			}

			ps5::log::info(c_tag, "ALU: %.2f TFLOPs of fp32 fused multiply-adds (%u threads x %u rounds of 16 chains, %.2f ms a dispatch)%s", rep.tflops,
				invocations, iterations, per * 1000.0, implied.c_str());
		}

		void test_memory(context& ctx, report& rep)
		{
			const VkDeviceSize bytes = rep.quick ? (8ull << 20) : (128ull << 20);
			const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

			buffer a;
			buffer b;
			compute_pipeline pipe;

			if (!make_device_buffer(ctx, a, bytes, usage) || !make_device_buffer(ctx, b, bytes, usage) ||
				!pipe.create(ctx, probe_spv_probe_mem_comp, sizeof(probe_spv_probe_mem_comp), VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, 4))
			{
				return;
			}

			pipe.bind_buffers({a.handle, b.handle});
			ps5::log::info(c_tag, "memory: two %llu MB buffers in memory type %u (%s), copy shader compiled in %.1f ms", static_cast<unsigned long long>(bytes >> 20), a.type,
				memory_flags_text(ctx.memory.memoryTypes[a.type].propertyFlags).c_str(), pipe.compile_ms);

			// Both buffers get written once first: nothing is measured on memory the GPU has not touched.
			timed_submit(ctx,
				[&](VkCommandBuffer cb)
				{
					vkCmdFillBuffer(cb, a.handle, 0, bytes, 0x3f800000u);
					transfer_barrier(cb);
					vkCmdFillBuffer(cb, b.handle, 0, bytes, 0x3f800000u);
				});

			const double fill = per_repeat(
				ctx,
				[&](VkCommandBuffer cb, u32 n)
				{
					for (u32 i = 0; i < n; i++)
					{
						vkCmdFillBuffer(cb, b.handle, 0, bytes, 0x3f800000u + i);
						transfer_barrier(cb);
					}
				},
				target_seconds(rep), 512);

			if (fill > 0.0)
			{
				rep.fill_gbs = static_cast<double>(bytes) / fill / 1e9;
			}

			const double copy = per_repeat(
				ctx,
				[&](VkCommandBuffer cb, u32 n)
				{
					VkBufferCopy region{};
					region.size = bytes;

					for (u32 i = 0; i < n; i++)
					{
						vkCmdCopyBuffer(cb, a.handle, b.handle, 1, &region);
						transfer_barrier(cb);
					}
				},
				target_seconds(rep), 512);

			if (copy > 0.0)
			{
				rep.copy_gbs = static_cast<double>(bytes) / copy / 1e9;
			}

			const u32 vectors = static_cast<u32>(bytes / 16);
			const u32 groups = (vectors + 255) / 256;

			const double shader = per_repeat(
				ctx,
				[&](VkCommandBuffer cb, u32 n)
				{
					pipe.begin(cb);
					pipe.push(cb, &vectors, sizeof(vectors));

					for (u32 i = 0; i < n; i++)
					{
						vkCmdDispatch(cb, groups, 1, 1);
						compute_barrier(cb);
					}
				},
				target_seconds(rep), 512);

			if (shader > 0.0)
			{
				rep.shader_gbs = static_cast<double>(bytes) / shader / 1e9;
			}

			if (ctx.ok())
			{
				ps5::log::info(c_tag, "memory: fill %.0f GB/s written; copy %.0f GB/s copied (%.0f GB/s crossing the memory, read + write); copy shader %.0f GB/s copied (%.0f crossing)",
					rep.fill_gbs, rep.copy_gbs, rep.copy_gbs * 2.0, rep.shader_gbs, rep.shader_gbs * 2.0);
			}
		}

		// The memory the CPU can map: how fast it writes and reads it, and how fast the GPU copies to and from it (the paths the
		// renderer's upload heaps and read-backs take).
		void test_host_paths(context& ctx, report& rep)
		{
			const VkDeviceSize bytes = rep.quick ? (4ull << 20) : (64ull << 20);
			const VkDeviceSize read_bytes = std::min<VkDeviceSize>(bytes, 16ull << 20);
			const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

			buffer device_side;

			if (!make_device_buffer(ctx, device_side, bytes, usage))
			{
				return;
			}

			std::vector<u8> cpu(static_cast<usz>(bytes), 0x5a);
			std::vector<VkMemoryPropertyFlags> seen;
			bool have_upload_heap = false;

			for (u32 type = 0; type < ctx.memory.memoryTypeCount && seen.size() < 3 && ctx.ok(); type++)
			{
				const VkMemoryPropertyFlags flags = ctx.memory.memoryTypes[type].propertyFlags;

				if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) || std::find(seen.begin(), seen.end(), flags) != seen.end())
				{
					continue;
				}

				seen.push_back(flags);

				buffer host;

				if (!make_buffer(ctx, host, bytes, usage, 0, 0, true, type))
				{
					rep.stopped.push_back(fmt::format("host-visible type %u: %s", type, ctx.error.c_str()));

					if (!g_dead)
					{
						ctx.error.clear();
					}

					continue;
				}

				double write_best = 1e9;
				double read_best = 1e9;

				for (int run = 0; run < 3; run++)
				{
					const auto t0 = clock_type::now();
					std::memcpy(host.mapped, cpu.data(), static_cast<usz>(bytes));
					keep_memory(host.mapped); // the copy is what is timed: it cannot be dropped or postponed
					write_best = std::min(write_best, seconds_between(t0, clock_type::now()));
				}

				for (int run = 0; run < 2; run++)
				{
					const auto t0 = clock_type::now();
					std::memcpy(cpu.data(), host.mapped, static_cast<usz>(read_bytes));
					keep_memory(cpu.data());
					read_best = std::min(read_best, seconds_between(t0, clock_type::now()));
				}

				const double write_gbs = static_cast<double>(bytes) / write_best / 1e9;
				const double read_gbs = static_cast<double>(read_bytes) / read_best / 1e9;

				VkBufferCopy region{};
				region.size = bytes;

				const double down = per_repeat(
					ctx,
					[&](VkCommandBuffer cb, u32 n)
					{
						for (u32 i = 0; i < n; i++)
						{
							vkCmdCopyBuffer(cb, device_side.handle, host.handle, 1, &region);
							transfer_barrier(cb);
						}
					},
					target_seconds(rep), 256);

				const double up = per_repeat(
					ctx,
					[&](VkCommandBuffer cb, u32 n)
					{
						for (u32 i = 0; i < n; i++)
						{
							vkCmdCopyBuffer(cb, host.handle, device_side.handle, 1, &region);
							transfer_barrier(cb);
						}
					},
					target_seconds(rep), 256);

				if (!ctx.ok())
				{
					break;
				}

				ps5::log::info(c_tag, "host-visible memory type %u (%s), %llu MB: CPU writes %.2f GB/s, CPU reads %.2f GB/s, GPU copies out to it %.1f GB/s and in from it %.1f GB/s", type,
					memory_flags_text(flags).c_str(), static_cast<unsigned long long>(bytes >> 20), write_gbs, read_gbs, static_cast<double>(bytes) / down / 1e9,
					static_cast<double>(bytes) / up / 1e9);

				// The summary line quotes the first type that is not the GPU's own memory (the renderer's upload heap), else the first.
				const bool upload_heap = !(flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

				if (rep.cpu_write_gbs == 0.0 || (upload_heap && !have_upload_heap))
				{
					rep.cpu_write_gbs = write_gbs;
					rep.cpu_read_gbs = read_gbs;
					have_upload_heap = have_upload_heap || upload_heap;
				}
			}
		}

		void test_pass(context& ctx, report& rep)
		{
			const u32 width = rep.quick ? 960 : 3840;
			const u32 height = rep.quick ? 540 : 2160;

			pixel_pass pass;

			if (!pass.create(ctx, width, height))
			{
				return;
			}

			ps5::log::info(c_tag, "%ux%u compute pass: shader compiled in %.1f ms", width, height, pass.pipe.compile_ms);

			const std::vector<u32> levels = rep.quick ? std::vector<u32>{0, 8, 32} : std::vector<u32>{0, 8, 32, 128, 512, 2048};
			std::string line = fmt::format("%ux%u RGBA8 compute pass, milliseconds a frame at N rounds of arithmetic a pixel (6 flops a round):", width, height);

			for (const u32 level : levels)
			{
				const double per = per_repeat(
					ctx,
					[&](VkCommandBuffer cb, u32 n)
					{
						for (u32 i = 0; i < n; i++)
						{
							pass.record(cb, level, i);
						}
					},
					target_seconds(rep), 4096);

				if (per <= 0.0)
				{
					break;
				}

				rep.pass_ms.emplace_back(level, per * 1000.0);
				line += fmt::format(" %u: %.2f", level, per * 1000.0);
			}

			ps5::log::info(c_tag, "%s", line.c_str());

			if (rep.pass_ms.empty() || !ctx.ok())
			{
				return;
			}

			// The pixels are read back and compared with what the shader's arithmetic gives for a few positions (0 rounds, frame 3).
			buffer readback;
			const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;
			bool have_readback = make_buffer(ctx, readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);

			if (!have_readback)
			{
				readback.destroy();
				ctx.error.clear();
				have_readback = make_buffer(ctx, readback, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, true);
			}

			if (!have_readback)
			{
				return;
			}

			timed_submit(ctx,
				[&](VkCommandBuffer cb)
				{
					pass.record(cb, 0, 3);

					VkBufferImageCopy region{};
					region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
					region.imageExtent = {width, height, 1};
					vkCmdCopyImageToBuffer(cb, pass.image, VK_IMAGE_LAYOUT_GENERAL, readback.handle, 1, &region);

					VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
					barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
					vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
				});

			if (!ctx.ok())
			{
				return;
			}

			if (!(ctx.memory.memoryTypes[readback.type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
			{
				VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
				range.memory = readback.memory;
				range.offset = 0;
				range.size = VK_WHOLE_SIZE;
				vkInvalidateMappedMemoryRanges(ctx.device, 1, &range);
			}

			const u8* pixels = static_cast<const u8*>(readback.mapped);
			const std::pair<u32, u32> samples[] = {{0, 0}, {width - 1, height - 1}, {width / 2, height / 2}, {width / 3, height - 7}, {width - 5, 3}, {17, height / 4}};
			u32 wrong = 0;

			for (const auto& [x, y] : samples)
			{
				const u8* p = pixels + (static_cast<usz>(y) * width + x) * 4;
				const double expected[4] = {255.0 * x / width, 255.0 * y / height, 3.0, 255.0};

				for (int channel = 0; channel < 4; channel++)
				{
					if (std::fabs(static_cast<double>(p[channel]) - expected[channel]) > 1.01)
					{
						wrong++;
					}
				}
			}

			rep.pass_check = wrong == 0 ? 1 : 0;
			ps5::log::info(c_tag, "compute pass read back and checked at %zu positions: %s", std::size(samples), wrong == 0 ? "every value as the shader's arithmetic gives it" : "WRONG VALUES");

			if (wrong)
			{
				ps5::log::error(c_tag, "%u wrong channel values (first pixel: %u %u %u %u)", wrong, pixels[0], pixels[1], pixels[2], pixels[3]);
			}
		}

		template <typename F>
		void run_test(context& ctx, report& rep, const char* name, F&& test)
		{
			if (g_dead)
			{
				return;
			}

			ctx.error.clear();
			test(ctx, rep);

			if (!ctx.error.empty())
			{
				ps5::log::error(c_tag, "%s stopped: %s", name, ctx.error.c_str());
				rep.stopped.push_back(std::string(name) + ": " + ctx.error);
			}
		}
	}

	// ----------------------------------------------------------------------------------------------------------------------------
	// The public functions.

	void gpu_probe_info(VkPhysicalDevice physical)
	{
		VkPhysicalDeviceProperties props{};
		vkGetPhysicalDeviceProperties(physical, &props);

		const std::vector<std::string> extensions = device_extensions(physical);
		properties_chain chain;
		chain.query(physical, props.apiVersion, extensions);

		ps5::log::info(c_tag, "device \"%s\": %s, %s (0x%04x), device id 0x%04x, Vulkan %s, driver version 0x%08x", props.deviceName, device_type_name(props.deviceType),
			vendor_name(props.vendorID), props.vendorID, props.deviceID, version_text(props.apiVersion).c_str(), props.driverVersion);

		if (chain.have_driver)
		{
			ps5::log::info(c_tag, "driver: \"%s\" \"%s\" (id %d), conformance %u.%u.%u.%u", chain.driver.driverName, chain.driver.driverInfo, static_cast<int>(chain.driver.driverID),
				static_cast<u32>(chain.driver.conformanceVersion.major), static_cast<u32>(chain.driver.conformanceVersion.minor), static_cast<u32>(chain.driver.conformanceVersion.subminor),
				static_cast<u32>(chain.driver.conformanceVersion.patch));
		}

		if (chain.have_core)
		{
			const auto& c = chain.core;
			ps5::log::info(c_tag, "shader core: %u engines x %u arrays x %u compute units = %u CUs; %u SIMDs a CU, %u waves a SIMD, wave size %u, subgroup size %u", c.shaderEngineCount,
				c.shaderArraysPerEngineCount, c.computeUnitsPerShaderArray, chain.compute_units(), c.simdPerComputeUnit, c.wavefrontsPerSimd, c.wavefrontSize, chain.subgroup.subgroupSize);
			ps5::log::info(c_tag, "shader core: VGPRs a SIMD %u (allocation %u to %u, granularity %u), SGPRs a SIMD %u (allocation %u to %u, granularity %u)", c.vgprsPerSimd,
				c.minVgprAllocation, c.maxVgprAllocation, c.vgprAllocationGranularity, c.sgprsPerSimd, c.minSgprAllocation, c.maxSgprAllocation, c.sgprAllocationGranularity);
		}
		else
		{
			ps5::log::info(c_tag, "shader core: the driver does not offer VK_AMD_shader_core_properties (no compute unit count)");
		}

		if (chain.have_core2)
		{
			ps5::log::info(c_tag, "shader core 2: %u active compute units (features 0x%x)", chain.core2.activeComputeUnitCount, static_cast<u32>(chain.core2.shaderCoreFeatures));
		}

		if (chain.have_subgroup)
		{
			const auto& s = chain.subgroup;
			ps5::log::info(c_tag, "subgroups: size %u, stages 0x%x, operations 0x%x (basic 1, vote 2, arithmetic 4, ballot 8, shuffle 0x10, relative 0x20, clustered 0x40, quad 0x80), quad in all stages %u",
				s.subgroupSize, static_cast<u32>(s.supportedStages), static_cast<u32>(s.supportedOperations), static_cast<u32>(s.quadOperationsInAllStages));
		}

		if (chain.have_maintenance3)
		{
			ps5::log::info(c_tag, "allocations: at most %llu MB each, %u descriptors a set", static_cast<unsigned long long>(chain.maintenance3.maxMemoryAllocationSize >> 20),
				chain.maintenance3.maxPerSetDescriptors);
		}

		if (chain.have_host_memory)
		{
			ps5::log::info(c_tag, "host pointer import (VK_EXT_external_memory_host): alignment %llu", static_cast<unsigned long long>(chain.host_memory.minImportedHostPointerAlignment));
		}

		// Memory.
		VkPhysicalDeviceMemoryProperties memory{};
		vkGetPhysicalDeviceMemoryProperties(physical, &memory);

		for (u32 i = 0; i < memory.memoryHeapCount; i++)
		{
			ps5::log::info(c_tag, "memory heap %u: %.2f GiB%s", i, static_cast<double>(memory.memoryHeaps[i].size) / 1073741824.0,
				(memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? ", device-local" : "");
		}

		for (u32 i = 0; i < memory.memoryTypeCount; i++)
		{
			ps5::log::info(c_tag, "memory type %u: heap %u, %s", i, memory.memoryTypes[i].heapIndex, memory_flags_text(memory.memoryTypes[i].propertyFlags).c_str());
		}

		// Queues.
		u32 families = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, nullptr);
		std::vector<VkQueueFamilyProperties> queue_list(families);

		if (families)
		{
			vkGetPhysicalDeviceQueueFamilyProperties(physical, &families, queue_list.data());
		}

		for (u32 i = 0; i < families && i < queue_list.size(); i++)
		{
			const VkQueueFamilyProperties& q = queue_list[i];
			ps5::log::info(c_tag, "queue family %u: %u queue(s):%s%s%s%s, timestamps %u bits, transfer granularity %u x %u x %u", i, q.queueCount, (q.queueFlags & VK_QUEUE_GRAPHICS_BIT) ? " graphics" : "",
				(q.queueFlags & VK_QUEUE_COMPUTE_BIT) ? " compute" : "", (q.queueFlags & VK_QUEUE_TRANSFER_BIT) ? " transfer" : "", (q.queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) ? " sparse" : "",
				q.timestampValidBits, q.minImageTransferGranularity.width, q.minImageTransferGranularity.height, q.minImageTransferGranularity.depth);
		}

		// Limits.
		const VkPhysicalDeviceLimits& l = props.limits;
		ps5::log::info(c_tag, "limits: image 2D %u, framebuffer %u x %u, colour attachments %u, anisotropy %.0f, uniform range %u, storage range %u, push constants %u B, descriptor sets %u",
			l.maxImageDimension2D, l.maxFramebufferWidth, l.maxFramebufferHeight, l.maxColorAttachments, static_cast<double>(l.maxSamplerAnisotropy), l.maxUniformBufferRange,
			l.maxStorageBufferRange, l.maxPushConstantsSize, l.maxBoundDescriptorSets);
		ps5::log::info(c_tag, "limits: compute shared memory %u KB, workgroup %u x %u x %u (%u invocations), dispatch %u x %u x %u, timestamp period %.3f ns, timestamps on compute and graphics %u",
			l.maxComputeSharedMemorySize >> 10, l.maxComputeWorkGroupSize[0], l.maxComputeWorkGroupSize[1], l.maxComputeWorkGroupSize[2], l.maxComputeWorkGroupInvocations,
			l.maxComputeWorkGroupCount[0], l.maxComputeWorkGroupCount[1], l.maxComputeWorkGroupCount[2], static_cast<double>(l.timestampPeriod), static_cast<u32>(l.timestampComputeAndGraphics));
		ps5::log::info(c_tag, "limits: alignments: uniform offset %llu, storage offset %llu, texel buffer offset %llu, buffer copy offset %llu, mapped memory %llu, non-coherent atom %llu",
			static_cast<unsigned long long>(l.minUniformBufferOffsetAlignment), static_cast<unsigned long long>(l.minStorageBufferOffsetAlignment),
			static_cast<unsigned long long>(l.minTexelBufferOffsetAlignment), static_cast<unsigned long long>(l.optimalBufferCopyOffsetAlignment),
			static_cast<unsigned long long>(l.minMemoryMapAlignment), static_cast<unsigned long long>(l.nonCoherentAtomSize));

		// Core features.
		VkPhysicalDeviceFeatures features{};
		vkGetPhysicalDeviceFeatures(physical, &features);

		const VkBool32* flags = reinterpret_cast<const VkBool32*>(&features);
		std::vector<std::string> on;
		std::vector<std::string> off;

		for (usz i = 0; i < std::size(c_feature_names); i++)
		{
			(flags[i] ? on : off).emplace_back(c_feature_names[i]);
		}

		log_words(fmt::format("features (%u of %u): on:", static_cast<u32>(on.size()), static_cast<u32>(std::size(c_feature_names))), on);
		log_words("features off:", off);

		// Formats.
		std::vector<std::string> formats;

		for (const format_entry& entry : c_formats)
		{
			VkFormatProperties format_properties{};
			vkGetPhysicalDeviceFormatProperties(physical, entry.format, &format_properties);
			formats.push_back(std::string(entry.name) + "=" + format_flags_text(format_properties.optimalTilingFeatures));
		}

		log_words("formats (optimal tiling; S sampled, F filtered, W storage, C colour, B blend, D depth/stencil, b blit source, d blit target):", formats);

		// Extensions.
		log_words(fmt::format("%u device extensions:", static_cast<u32>(extensions.size())), extensions);
	}

	gpu_probe_result gpu_probe_bench(VkPhysicalDevice physical, VkDevice device, VkQueue queue, unsigned family, bool quick)
	{
		gpu_probe_result result;

		if (g_dead)
		{
			result.text = "the GPU did not answer earlier: no tests";
			return result;
		}

		context ctx;
		report rep;
		rep.quick = quick;

		if (!ctx.create(physical, device, queue, family))
		{
			result.text = ctx.error;
			ps5::log::error(c_tag, "the bench could not start: %s", result.text.c_str());
			ctx.destroy();
			return result;
		}

		{
			const std::vector<std::string> extensions = device_extensions(physical);
			VkPhysicalDeviceProperties props{};
			vkGetPhysicalDeviceProperties(physical, &props);
			properties_chain chain;
			chain.query(physical, props.apiVersion, extensions);
			rep.compute_units = chain.compute_units();
		}

		ps5::log::stage("GPU bench%s: compute and memory tests, every submission a fraction of a second", quick ? " (quick: small sizes)" : "");

		run_test(ctx, rep, "ALU test", test_alu);
		run_test(ctx, rep, "memory test", test_memory);
		run_test(ctx, rep, "host-visible memory test", test_host_paths);
		run_test(ctx, rep, "compute pass test", test_pass);

		if (!g_dead)
		{
			vkDeviceWaitIdle(device);
		}

		ctx.destroy();

		std::string text;

		if (rep.tflops > 0.0)
		{
			text += fmt::format("ALU %.2f TFLOPs", rep.tflops);

			if (rep.compute_units)
			{
				text += fmt::format(" on %u CUs", rep.compute_units);
			}
		}

		if (rep.copy_gbs > 0.0)
		{
			text += fmt::format("%smemory: fill %.0f, copy %.0f, shader %.0f GB/s", text.empty() ? "" : "; ", rep.fill_gbs, rep.copy_gbs, rep.shader_gbs);
		}

		if (rep.cpu_write_gbs > 0.0)
		{
			text += fmt::format("%sCPU to GPU-visible memory %.1f GB/s", text.empty() ? "" : "; ", rep.cpu_write_gbs);
		}

		if (!rep.pass_ms.empty())
		{
			text += fmt::format("%s%s pass ms:", text.empty() ? "" : "; ", quick ? "540p" : "4K");

			for (const auto& [level, ms] : rep.pass_ms)
			{
				text += fmt::format(" %u=%.2f", level, ms);
			}

			text += rep.pass_check == 1 ? " (checked)" : rep.pass_check == 0 ? " (WRONG PIXELS)" : "";
		}

		for (const std::string& stopped : rep.stopped)
		{
			text += (text.empty() ? "" : "; ") + stopped;
		}

		result.ok = rep.tflops > 0.0 && rep.pass_check != 0 && rep.stopped.empty();
		result.text = text.empty() ? "nothing measured" : text;
		ps5::log::stage("GPU bench done: %s", result.text.c_str());
		return result;
	}

	gpu_probe_result gpu_probe_standalone(bool bench)
	{
		gpu_probe_result result;

		const auto fail = [&](const std::string& text)
		{
			ps5::log::error(c_tag, "gpu-probe stopped: %s", text.c_str());
			result.ok = false;
			result.text = text;
			return result;
		};

		VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
		app.pApplicationName = "RPCS3-PS5 gpu-probe";
		app.apiVersion = VK_API_VERSION_1_2;
		VkInstanceCreateInfo instance_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
		instance_info.pApplicationInfo = &app;

		VkInstance instance = VK_NULL_HANDLE;

		if (vkCreateInstance(&instance_info, nullptr, &instance) != VK_SUCCESS)
		{
			return fail("vkCreateInstance failed (no Vulkan driver)");
		}

		u32 count = 0;
		vkEnumeratePhysicalDevices(instance, &count, nullptr);

		if (!count)
		{
			vkDestroyInstance(instance, nullptr);
			return fail("the driver lists no GPU");
		}

		std::vector<VkPhysicalDevice> devices(count);
		vkEnumeratePhysicalDevices(instance, &count, devices.data());
		const VkPhysicalDevice physical = devices[0];

		u32 family_count = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, nullptr);
		std::vector<VkQueueFamilyProperties> families(family_count);
		vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families.data());
		u32 family = c_none;

		for (u32 i = 0; i < family_count; i++)
		{
			if (families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
			{
				family = i;
				break;
			}
		}

		if (family == c_none)
		{
			vkDestroyInstance(instance, nullptr);
			return fail("the device has no queue family with graphics or compute");
		}

		const float priority = 1.0f;
		VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
		queue_info.queueFamilyIndex = family;
		queue_info.queueCount = 1;
		queue_info.pQueuePriorities = &priority;
		VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
		device_info.queueCreateInfoCount = 1;
		device_info.pQueueCreateInfos = &queue_info;

		VkDevice device = VK_NULL_HANDLE;

		if (vkCreateDevice(physical, &device_info, nullptr, &device) != VK_SUCCESS)
		{
			vkDestroyInstance(instance, nullptr);
			return fail("vkCreateDevice failed");
		}

		VkQueue queue = VK_NULL_HANDLE;
		vkGetDeviceQueue(device, family, 0, &queue);

		gpu_probe_info(physical);

		if (bench)
		{
#ifdef RPCS3_PS5_HOST
			constexpr bool quick = true; // a software device: small sizes
#else
			constexpr bool quick = false;
#endif
			result = gpu_probe_bench(physical, device, queue, family, quick);
		}
		else
		{
			result.ok = true;
			result.text = "device information logged";
		}

		if (!g_dead)
		{
			vkDeviceWaitIdle(device);
			vkDestroyDevice(device, nullptr);
			vkDestroyInstance(instance, nullptr);
		}

		return result;
	}

	// ----------------------------------------------------------------------------------------------------------------------------
	// The frames under load.

	struct frame_load::impl
	{
		env e;
		pixel_pass pass;
	};

	frame_load::frame_load()
		: m(std::make_unique<impl>())
	{
	}

	frame_load::~frame_load()
	{
		destroy();
	}

	bool frame_load::create(VkPhysicalDevice physical, VkDevice device, unsigned width, unsigned height, std::string& error)
	{
		destroy();
		m->e = env{};
		m->e.physical = physical;
		m->e.device = device;
		vkGetPhysicalDeviceMemoryProperties(physical, &m->e.memory);

		if (!m->pass.create(m->e, width, height))
		{
			error = m->e.error;
			m->pass.destroy();
			return false;
		}

		return true;
	}

	void frame_load::record(VkCommandBuffer cb, VkImage target, unsigned level, unsigned frame)
	{
		m->pass.record(cb, level, frame);

		VkImageCopy region{};
		region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.extent = {m->pass.width, m->pass.height, 1};
		vkCmdCopyImage(cb, m->pass.image, VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	}

	void frame_load::destroy()
	{
		if (m)
		{
			m->pass.destroy();
		}
	}
}
