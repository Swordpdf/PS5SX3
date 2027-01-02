#include "device.h"
#include "memory.h"

#include "Emu/RSX/Utils/algorithm.hpp"
#include "Emu/system_config.h"
#ifdef RPCS3_PLATFORM_PS5
#include "ps5/memory/vm_ps5.h"
#endif

namespace vk
{
#ifdef RPCS3_PLATFORM_PS5
	bool is_uninterruptible(); // VKHelpers.h
#endif

	// PS5SX3 TB19.6: which failed allocation gets the memory-pressure relief and one more try. RPCS3 does that for
	// VK_ERROR_OUT_OF_DEVICE_MEMORY only; RADV on the PS5 answers VK_ERROR_INITIALIZATION_FAILED when the kernel refuses the allocation's
	// mapping into the GPU window, and every C-RSX-VRAM report TB18.7-TB19.4 died on that error at the first failure with direct memory
	// at 3.5-4.5 of 12 GB (3D Dot Game Heroes, Rio: RADV holding 628 descriptor pool allocations and 642 kernel mappings, RPCS3 87 pools).
	static bool recoverable_alloc_error(VkResult error_code)
	{
#ifdef RPCS3_PLATFORM_PS5
		if (is_uninterruptible())
		{
			// PS5SX3 (AI-assisted): a texture is half uploaded or a pipeline half made: nothing can be given back now, and VKGSRender::on_vram_exhausted would
			// end the game with "Verification failed (object: 0x0)" (5 of 1.0's reports), which names neither the memory nor what wanted it.
			// It ends all the same, but with "Out of video memory" and the line below; a caller that can do without gets its null.
			return false;
		}

		return error_code == VK_ERROR_OUT_OF_DEVICE_MEMORY || error_code == VK_ERROR_INITIALIZATION_FAILED ||
			error_code == VK_ERROR_OUT_OF_HOST_MEMORY;
#else
		return error_code == VK_ERROR_OUT_OF_DEVICE_MEMORY;
#endif
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 (AI-assisted): an allocation failed for good: what it was for, what RPCS3 holds, how much of the allocator's blocks is in use, and what
	// the console has free. 1.0's line had the size alone, so that its reports could not tell whether the memory was gone, in pieces that were too
	// small, or held by blocks that are mostly empty.
	static void log_failed_allocation(VmaAllocator allocator, const memory_allocation_request& request, VkResult error_code)
	{
		static atomic_t<u32> s_lines{0};

		if (!request.throw_on_fail && s_lines++ >= 20)
		{
			return; // the caller goes on without it, and may ask again at every draw
		}

		VmaTotalStatistics statistics{};
		vmaCalculateStatistics(allocator, &statistics);
		const VmaDetailedStatistics& blocks = statistics.total;

		const char* const kind =
			request.pool == VMM_ALLOCATION_POOL_SYSTEM ? "a buffer" :
			request.pool == VMM_ALLOCATION_POOL_SURFACE_CACHE ? "a render target" :
			request.pool == VMM_ALLOCATION_POOL_TEXTURE_CACHE ? "a texture" :
			request.pool == VMM_ALLOCATION_POOL_SCRATCH ? "a scratch image or buffer" : "something else";

		const auto held = [](vmm_allocation_pool pool)
		{
			return vmm_get_application_pool_usage(pool) / 0x100000;
		};

		rsx_log.error("Video memory: an allocation of %llu bytes failed with 0x%x %s (%s; RPCS3 holds %lluM: render targets %lluM, textures %lluM, buffers %lluM, scratch %lluM; "
			"the allocator's %u blocks have %lluM, %lluM of it in use, the rest in %u pieces of %lluM at most; the console's largest free block has %lluM, all of them about %lluM)",
			request.size, static_cast<u32>(error_code), is_uninterruptible() ? "in the middle of a texture's upload or a pipeline's making, where nothing can be given back" :
			"after the memory-pressure relief", kind, vmm_ps5_total_usage() / 0x100000, held(VMM_ALLOCATION_POOL_SURFACE_CACHE), held(VMM_ALLOCATION_POOL_TEXTURE_CACHE),
			held(VMM_ALLOCATION_POOL_SYSTEM), held(VMM_ALLOCATION_POOL_SCRATCH), blocks.statistics.blockCount, blocks.statistics.blockBytes / 0x100000,
			blocks.statistics.allocationBytes / 0x100000, blocks.unusedRangeCount, blocks.unusedRangeSizeMax / 0x100000, ps5::mem::largest_free_direct_block() / 0x100000,
			ps5::mem::free_direct_bytes() / 0x100000);
	}
#endif

	memory_type_info::memory_type_info(u32 index, u64 size)
	{
		push(index, size);
	}
	void memory_type_info::push(u32 index, u64 size)
	{
		type_ids.push_back(index);
		type_sizes.push_back(size);
	}

	memory_type_info::const_iterator memory_type_info::begin() const
	{
		return type_ids.data();
	}

	memory_type_info::const_iterator memory_type_info::end() const
	{
		return type_ids.data() + type_ids.size();
	}

	u32 memory_type_info::first() const
	{
		ensure(!type_ids.empty());
		return type_ids.front();
	}

	size_t memory_type_info::count() const
	{
		return type_ids.size();
	}

	u64 memory_type_info::total_bytes() const
	{
		u64 result = 0;
		for (const auto& size : type_sizes)
		{
			result += size;
		}
		return result;
	}

	memory_type_info::operator bool() const
	{
		return !type_ids.empty();
	}

	bool memory_type_info::operator == (const memory_type_info& other) const
	{
		if (type_ids.size() != other.type_ids.size())
		{
			return false;
		}

		switch (type_ids.size())
		{
		case 1:
			return type_ids[0] == other.type_ids[0];
		case 2:
			return ((type_ids[0] == other.type_ids[0] && type_ids[1] == other.type_ids[1]) ||
					(type_ids[0] == other.type_ids[1] && type_ids[1] == other.type_ids[0]));
		default:
			for (const auto& id : other.type_ids)
			{
				if (std::find(type_ids.begin(), type_ids.end(), id) == type_ids.end())
				{
					return false;
				}
			}
			return true;
		}
	}

	memory_type_info memory_type_info::get(const render_device& dev, u32 access_flags, u32 type_mask) const
	{
		memory_type_info result{};
		for (size_t i = 0; i < type_ids.size(); ++i)
		{
			if (type_mask & (1 << type_ids[i]))
			{
				result.push(type_ids[i], type_sizes[i]);
			}
		}

		if (!result)
		{
			u32 type;
			if (dev.get_compatible_memory_type(type_mask, access_flags, &type))
			{
				result = { type, 0ull };
			}
		}

		return result;
	}

	void memory_type_info::rebalance()
	{
		// Re-order indices with the least used one first.
		// This will avoid constant pressure on the memory budget in low memory systems.

		if (type_ids.size() <= 1)
		{
			// Nothing to do
			return;
		}

		std::vector<std::pair<u32, u64>> free_memory_map;
		const auto num_types = type_ids.size();
		u64 last_free = UINT64_MAX;
		bool to_reorder = false;

		for (u32 i = 0; i < num_types; ++i)
		{
			const auto heap_size = type_sizes[i];
			const auto type_id = type_ids[i];
			ensure(heap_size > 0);

			const u64 used_mem = vmm_get_application_memory_usage({ type_id, 0ull });
			const u64 free_mem = (used_mem >= heap_size) ? 0ull : (heap_size - used_mem);

			to_reorder |= (free_mem > last_free);
			last_free = free_mem;

			free_memory_map.push_back({ i, free_mem });
		}

		if (!to_reorder) [[likely]]
		{
			return;
		}

		ensure(free_memory_map.size() == num_types);
		std::sort(free_memory_map.begin(), free_memory_map.end(), FN(x.second > y.second));

		std::vector<u32> new_type_ids(num_types);
		std::vector<u64> new_type_sizes(num_types);

		for (u32 i = 0; i < num_types; ++i)
		{
			const u32 ref = free_memory_map[i].first;
			new_type_ids[i] = type_ids[ref];
			new_type_sizes[i] = type_sizes[ref];
		}

		type_ids = new_type_ids;
		type_sizes = new_type_sizes;

		rsx_log.warning("Rebalanced memory types successfully");
	}

	mem_allocator_base::mem_allocator_base(const vk::render_device& dev, VkPhysicalDevice /*pdev*/)
		: m_device(dev), m_allocation_flags(0)
	{}

	mem_allocator_vma::mem_allocator_vma(const vk::render_device& dev, VkPhysicalDevice pdev, VkInstance inst)
		: mem_allocator_base(dev, pdev)
	{
		// Initialize stats pool
		std::fill(stats.begin(), stats.end(), VmaBudget{});

		VmaAllocatorCreateInfo allocatorInfo = {};
		allocatorInfo.physicalDevice = pdev;
		allocatorInfo.device = dev;
		allocatorInfo.instance = inst;
		allocatorInfo.vulkanApiVersion = VK_API_VERSION_1_2;

		std::vector<VkDeviceSize> heap_limits;
		const auto vram_allocation_limit = g_cfg.video.vk.vram_allocation_limit * 0x100000ull;
		if (vram_allocation_limit < dev.get_memory_mapping().device_local_total_bytes)
		{
			VkPhysicalDeviceMemoryProperties memory_properties;
			vkGetPhysicalDeviceMemoryProperties(pdev, &memory_properties);
			for (u32 i = 0; i < memory_properties.memoryHeapCount; ++i)
			{
				const u64 max_sz = (memory_properties.memoryHeaps[i].flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
					? vram_allocation_limit
					: VK_WHOLE_SIZE;

				heap_limits.push_back(max_sz);
			}
			allocatorInfo.pHeapSizeLimit = heap_limits.data();
		}

		CHECK_RESULT(vmaCreateAllocator(&allocatorInfo, &m_allocator));

		// Allow fastest possible allocation on start
		set_fastest_allocation_flags();

#ifdef RPCS3_PLATFORM_PS5
		// PS5SX3 (AI-assisted): render targets get blocks of their own. They come and go by the gigabyte (God of War: Ascension, GTA IV, Resistance), and
		// a few small textures left in the same blocks kept nearly all of that memory from going back to the console: each of 1.0's 28 reports
		// of video memory running out had 0.4 to 5.3 GB (half of them more than 2.4 GB) reserved in blocks but unused in the minute before. A
		// pool takes no memory before its first target, and gives a target larger than half a block memory of its own, as the common blocks do.
		for (const auto& type : dev.get_memory_mapping().device_local)
		{
			VmaPoolCreateInfo pool_info = {};
			pool_info.memoryTypeIndex = type;

			if (vmaCreatePool(m_allocator, &pool_info, &m_ps5_target_pools[type]) != VK_SUCCESS)
			{
				m_ps5_target_pools[type] = VK_NULL_HANDLE; // the common blocks, as in upstream
			}
		}
#endif

		// Determine the rebar heap. We will exclude it from stats
		const auto& memory_map = dev.get_memory_mapping();
		if (memory_map.device_bar_total_bytes !=
			memory_map.device_local_total_bytes)
		{
			for (u32 i = 0; i < ::size32(memory_map.heaps); ++i)
			{
				const auto& heap = memory_map.heaps[i];
				if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
					heap.size == memory_map.device_bar_total_bytes)
				{
					m_rebar_heap_idx = i;
					break;
				}
			}
		}
	}

	void mem_allocator_vma::destroy()
	{
#ifdef RPCS3_PLATFORM_PS5
		for (auto& pool : m_ps5_target_pools)
		{
			if (pool)
			{
				vmaDestroyPool(m_allocator, pool);
				pool = VK_NULL_HANDLE;
			}
		}
#endif
		vmaDestroyAllocator(m_allocator);
	}

	mem_allocator_vk::mem_handle_t mem_allocator_vma::alloc(const memory_allocation_request& request)
	{
		VmaAllocation vma_alloc;
		VkMemoryRequirements mem_req = {};
		VmaAllocationCreateInfo create_info = {};
		VkResult error_code = VK_ERROR_UNKNOWN;

		auto do_vma_alloc = [&]() -> std::tuple<VkResult, u32>
		{
			for (const auto& memory_type_index : *request.memory_type)
			{
				mem_req.memoryTypeBits = 1u << memory_type_index;
				mem_req.size = rsx::align2(request.size, request.alignment);
				mem_req.alignment = request.alignment;
				create_info.memoryTypeBits = 1u << memory_type_index;
				create_info.flags = m_allocation_flags;
#ifdef RPCS3_PLATFORM_PS5
				create_info.pool = request.pool == VMM_ALLOCATION_POOL_SURFACE_CACHE ? m_ps5_target_pools[memory_type_index] : VK_NULL_HANDLE;
#endif

				error_code = vmaAllocateMemory(m_allocator, &mem_req, &create_info, &vma_alloc, nullptr);
				if (error_code == VK_SUCCESS)
				{
					return { VK_SUCCESS, memory_type_index };
				}
			}

			return { error_code, ~0u };
		};

		// On successful allocation, simply tag the transaction and carry on.
		{
			const auto [status, type] = do_vma_alloc();
			if (status == VK_SUCCESS)
			{
				vmm_notify_memory_allocated(vma_alloc, type, request.size, request.pool);
				return vma_alloc;
			}
		}

		if (request.recover_vmem_on_fail)
		{
			const auto severity = (request.throw_on_fail) ? rsx::problem_severity::fatal : rsx::problem_severity::severe;
			if (recoverable_alloc_error(error_code) &&
				vmm_handle_memory_pressure(severity))
			{
				// Out of memory. Try again.
				const auto [status, type] = do_vma_alloc();
				if (status == VK_SUCCESS)
				{
					rsx_log.warning("Renderer ran out of video memory but successfully recovered (error 0x%x).", static_cast<u32>(error_code));
					vmm_notify_memory_allocated(vma_alloc, type, request.size, request.pool);
					return vma_alloc;
				}
			}
#ifdef RPCS3_PLATFORM_PS5
			// TB19.6: a second round at fatal severity (its full sync and GC pass destroy what the first round handed to the GC, the
			// descriptor pools among it), then the last try.
			if (severity < rsx::problem_severity::fatal && recoverable_alloc_error(error_code) &&
				vmm_handle_memory_pressure(rsx::problem_severity::fatal))
			{
				const auto [status, type] = do_vma_alloc();
				if (status == VK_SUCCESS)
				{
					rsx_log.warning("Renderer ran out of video memory but recovered after a second round (error 0x%x).", static_cast<u32>(error_code));
					vmm_notify_memory_allocated(vma_alloc, type, request.size, request.pool);
					return vma_alloc;
				}
			}
			log_failed_allocation(m_allocator, request, error_code);
#endif
		}

		if (!request.throw_on_fail)
		{
			return VK_NULL_HANDLE;
		}

		die_with_error(error_code);
		fmt::throw_exception("Unreachable! Error_code=0x%x", static_cast<u32>(error_code));
	}

	void mem_allocator_vma::free(mem_handle_t mem_handle)
	{
		vmm_notify_memory_freed(mem_handle);
		vmaFreeMemory(m_allocator, static_cast<VmaAllocation>(mem_handle));
	}

	void* mem_allocator_vma::map(mem_handle_t mem_handle, u64 offset, u64 /*size*/)
	{
		void* data = nullptr;

		CHECK_RESULT(vmaMapMemory(m_allocator, static_cast<VmaAllocation>(mem_handle), &data));

		// Add offset
		data = static_cast<u8*>(data) + offset;
		return data;
	}

	void mem_allocator_vma::unmap(mem_handle_t mem_handle)
	{
		vmaUnmapMemory(m_allocator, static_cast<VmaAllocation>(mem_handle));
	}

	VkDeviceMemory mem_allocator_vma::get_vk_device_memory(mem_handle_t mem_handle)
	{
		if (!mem_handle)
		{
			return VK_NULL_HANDLE;
		}

		VmaAllocationInfo alloc_info;
		vmaGetAllocationInfo(m_allocator, static_cast<VmaAllocation>(mem_handle), &alloc_info);
		return alloc_info.deviceMemory;
	}

	u64 mem_allocator_vma::get_vk_device_memory_offset(mem_handle_t mem_handle)
	{
		VmaAllocationInfo alloc_info;

		vmaGetAllocationInfo(m_allocator, static_cast<VmaAllocation>(mem_handle), &alloc_info);
		return alloc_info.offset;
	}

	f32 mem_allocator_vma::get_memory_usage()
	{
		vmaGetHeapBudgets(m_allocator, stats.data());

		// Filter out the Re-BAR heap
		if (::size32(stats) > m_rebar_heap_idx)
		{
			stats[m_rebar_heap_idx].budget = 0;
		}

		float max_usage = 0.f;
		for (const auto& info : stats)
		{
			if (!info.budget)
			{
				break;
			}

			const float this_usage = (info.usage * 100.f) / info.budget;
			max_usage = std::max(max_usage, this_usage);
		}

		return max_usage;
	}

	void mem_allocator_vma::set_safest_allocation_flags()
	{
		m_allocation_flags = VMA_ALLOCATION_CREATE_STRATEGY_BEST_FIT_BIT;
	}

	void mem_allocator_vma::set_fastest_allocation_flags()
	{
#ifdef RPCS3_PLATFORM_PS5
		// PS5SX3 (AI-assisted): the fastest strategy puts every new object into the emptiest block, so that no block ever gets empty and goes back to
		// the console. The best fit fills the fullest block first and takes the same time (0.2 us either way in the host test).
		m_allocation_flags = VMA_ALLOCATION_CREATE_STRATEGY_BEST_FIT_BIT;
#else
		m_allocation_flags = VMA_ALLOCATION_CREATE_STRATEGY_MIN_TIME_BIT;
#endif
	}

	mem_allocator_vk::mem_handle_t mem_allocator_vk::alloc(const memory_allocation_request& request)
	{
		VkResult error_code = VK_ERROR_UNKNOWN;
		VkDeviceMemory memory;

		VkMemoryAllocateInfo info = {};
		info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		info.allocationSize = request.size;

		auto do_vk_alloc = [&]() -> std::tuple<VkResult, u32>
		{
			for (const auto& memory_type_index : *request.memory_type)
			{
				info.memoryTypeIndex = memory_type_index;
				error_code = vkAllocateMemory(m_device, &info, nullptr, &memory);
				if (error_code == VK_SUCCESS)
				{
					return { error_code, memory_type_index };
				}
			}

			return { error_code, ~0u };
		};

		{
			const auto [status, type] = do_vk_alloc();
			if (status == VK_SUCCESS)
			{
				vmm_notify_memory_allocated(memory, type, request.size, request.pool);
				return memory;
			}
		}

		if (request.recover_vmem_on_fail)
		{
			const auto severity = (request.throw_on_fail) ? rsx::problem_severity::fatal : rsx::problem_severity::severe;
			if (recoverable_alloc_error(error_code) &&
				vmm_handle_memory_pressure(severity))
			{
				// Out of memory. Try again.
				const auto [status, type] = do_vk_alloc();
				if (status == VK_SUCCESS)
				{
					rsx_log.warning("Renderer ran out of video memory but successfully recovered (error 0x%x).", static_cast<u32>(error_code));
					vmm_notify_memory_allocated(memory, type, request.size, request.pool);
					return memory;
				}
			}
#ifdef RPCS3_PLATFORM_PS5
			// TB19.6: as in mem_allocator_vma::alloc, a second round at fatal severity before the last try
			if (severity < rsx::problem_severity::fatal && recoverable_alloc_error(error_code) &&
				vmm_handle_memory_pressure(rsx::problem_severity::fatal))
			{
				const auto [status, type] = do_vk_alloc();
				if (status == VK_SUCCESS)
				{
					rsx_log.warning("Renderer ran out of video memory but recovered after a second round (error 0x%x).", static_cast<u32>(error_code));
					vmm_notify_memory_allocated(memory, type, request.size, request.pool);
					return memory;
				}
			}
			rsx_log.error("Video memory: an allocation of %llu bytes failed with 0x%x after the memory-pressure relief", request.size, static_cast<u32>(error_code));
#endif
		}

		if (!request.throw_on_fail)
		{
			return VK_NULL_HANDLE;
		}

		die_with_error(error_code);
		fmt::throw_exception("Unreachable! Error_code=0x%x", static_cast<u32>(error_code));
	}

	void mem_allocator_vk::free(mem_handle_t mem_handle)
	{
		vmm_notify_memory_freed(mem_handle);
		vkFreeMemory(m_device, static_cast<VkDeviceMemory>(mem_handle), nullptr);
	}

	void* mem_allocator_vk::map(mem_handle_t mem_handle, u64 offset, u64 size)
	{
		void* data = nullptr;
		CHECK_RESULT(vkMapMemory(m_device, static_cast<VkDeviceMemory>(mem_handle), offset, std::max<u64>(size, 1u), 0, &data));
		return data;
	}

	void mem_allocator_vk::unmap(mem_handle_t mem_handle)
	{
		vkUnmapMemory(m_device, static_cast<VkDeviceMemory>(mem_handle));
	}

	VkDeviceMemory mem_allocator_vk::get_vk_device_memory(mem_handle_t mem_handle)
	{
		return static_cast<VkDeviceMemory>(mem_handle);
	}

	u64 mem_allocator_vk::get_vk_device_memory_offset(mem_handle_t /*mem_handle*/)
	{
		return 0;
	}

	f32 mem_allocator_vk::get_memory_usage()
	{
		return 0.f;
	}

	mem_allocator_base* get_current_mem_allocator()
	{
		return g_render_device->get_allocator();
	}

	memory_block::memory_block(VkDevice dev, const memory_allocation_request& alloc_request)
		: m_device(dev), m_size(alloc_request.size)
	{
		m_mem_allocator = get_current_mem_allocator();
		m_mem_handle    = m_mem_allocator->alloc(alloc_request);
	}

	memory_block::~memory_block()
	{
		if (m_mem_allocator && m_mem_handle)
		{
			m_mem_allocator->free(m_mem_handle);
		}
	}

	memory_block_host::memory_block_host(VkDevice dev, void* host_pointer, u64 size, const memory_type_info& memory_type) :
		m_device(dev), m_mem_handle(VK_NULL_HANDLE), m_host_pointer(host_pointer)
	{
		VkMemoryAllocateInfo alloc_info{};
		VkImportMemoryHostPointerInfoEXT import_info{};

		alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		alloc_info.memoryTypeIndex = memory_type.first();
		alloc_info.allocationSize = size;
		alloc_info.pNext = &import_info;

		import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
		import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
		import_info.pHostPointer = host_pointer;

		CHECK_RESULT(vkAllocateMemory(m_device, &alloc_info, nullptr, &m_mem_handle));
	}

	memory_block_host::~memory_block_host()
	{
		vkFreeMemory(m_device, m_mem_handle, nullptr);
	}

	VkDeviceMemory memory_block_host::get_vk_device_memory()
	{
		return m_mem_handle;
	}

	u64 memory_block_host::get_vk_device_memory_offset()
	{
		return 0ull;
	}

	void* memory_block_host::map(u64 offset, u64 /*size*/)
	{
		return reinterpret_cast<char*>(m_host_pointer) + offset;
	}

	void memory_block_host::unmap()
	{
		// NOP
	}

	VkDeviceMemory memory_block::get_vk_device_memory()
	{
		return m_mem_allocator->get_vk_device_memory(m_mem_handle);
	}

	u64 memory_block::get_vk_device_memory_offset()
	{
		return m_mem_allocator->get_vk_device_memory_offset(m_mem_handle);
	}

	u64 memory_block::size() const
	{
		return m_size;
	}

	void* memory_block::map(u64 offset, u64 size)
	{
		return m_mem_allocator->map(m_mem_handle, offset, size);
	}

	void memory_block::unmap()
	{
		m_mem_allocator->unmap(m_mem_handle);
	}
}
