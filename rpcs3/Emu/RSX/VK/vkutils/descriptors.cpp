#ifdef RPCS3_PLATFORM_PS5
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/video/ps5_rsx_memory.h" // TB6: the staging arrays and the descriptor pools, counted
#include "scratch.h"                     // TB15.2: vk::null_sampler()
#include <vector>
#endif
#include "Emu/IdManager.h"
#include "descriptors.h"
#include "garbage_collector.h"
#include "util/logs.hpp"

namespace vk
{
	// Error handler callback
	extern void on_descriptor_pool_fragmentation(bool fatal);

	namespace descriptors
	{
		class dispatch_manager
		{
		public:
			inline void flush_all()
			{
				std::lock_guard lock(m_notifications_lock);

				for (auto& set : m_notification_list)
				{
					set->flush();
				}

				m_notification_list.clear();
			}

			void register_(descriptor_set* set)
			{
				std::lock_guard lock(m_notifications_lock);

				m_notification_list.push_back(set);
				// rsx_log.notice("[descriptor_manager::register] Now monitoring %u descriptor sets", m_notification_list.size());
			}

			void deregister(descriptor_set* set)
			{
				std::lock_guard lock(m_notifications_lock);

				m_notification_list.erase_if(FN(x == set));
				// rsx_log.notice("[descriptor_manager::deregister] Now monitoring %u descriptor sets", m_notification_list.size());
			}

			void destroy()
			{
				std::lock_guard lock(m_notifications_lock);
				m_notification_list.clear();
			}

			dispatch_manager() = default;

		private:
			rsx::simple_array<descriptor_set*> m_notification_list;
			std::mutex m_notifications_lock;

			dispatch_manager(const dispatch_manager&) = delete;
			dispatch_manager& operator = (const dispatch_manager&) = delete;
		};

		void init()
		{
			g_fxo->init<dispatch_manager>();
		}

		void flush()
		{
			g_fxo->get<dispatch_manager>().flush_all();
		}

		void destroy()
		{
			g_fxo->get<dispatch_manager>().destroy();
		}

		VkDescriptorSetLayout create_layout(const rsx::simple_array<VkDescriptorSetLayoutBinding>& bindings)
		{
			VkDescriptorSetLayoutCreateInfo infos = {};
			infos.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
			infos.pBindings = bindings.data();
			infos.bindingCount = ::size32(bindings);

			VkDescriptorSetLayoutBindingFlagsCreateInfo binding_infos = {};
			rsx::simple_array<VkDescriptorBindingFlags> binding_flags;

			const auto deferred_mask = g_render_device->get_descriptor_update_after_bind_support();
			binding_flags.resize(::size32(bindings));

			for (u32 i = 0; i < binding_flags.size(); ++i)
			{
				if ((1ull << bindings[i].descriptorType) & ~deferred_mask)
				{
					binding_flags[i] = 0u;
				}
				else
				{
					binding_flags[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
				}
			}

			binding_infos.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
			binding_infos.pNext = nullptr;
			binding_infos.bindingCount = ::size32(binding_flags);
			binding_infos.pBindingFlags = binding_flags.data();

			infos.pNext = &binding_infos;
			infos.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;

			VkDescriptorSetLayout result;
			CHECK_RESULT(vkCreateDescriptorSetLayout(*g_render_device, &infos, nullptr, &result));
			return result;
		}
	}

	u32 descriptor_pool::autoscaling_config_t::get_pool_size()
	{
		if (current_size < min_pool_size)
		{
			current_size = min_pool_size;
			return min_pool_size;
		}

		if (current_size >= max_pool_size)
		{
			current_size = max_pool_size;
			return max_pool_size;
		}

		// Try grow
		if ((increment_steps++) < (increment_min_steps - 1u))
		{
			return current_size;
		}

		increment_steps = 0u;
		current_size = std::min(current_size * 2u, max_pool_size);
		return current_size;
	}

	void descriptor_pool::create(const vk::render_device& dev, const rsx::simple_array<VkDescriptorPoolSize>& pool_sizes, u32 min_sets, u32 max_sets)
	{
		m_autoscaling_config.min_pool_size = std::max(min_sets, 16u);
		m_autoscaling_config.max_pool_size = std::max(min_sets, max_sets);

		ensure(m_autoscaling_config.max_pool_size >= 16u);

		m_create_info_pool_sizes = pool_sizes;

		m_create_info.flags = dev.get_descriptor_update_after_bind_support() ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0;
		m_create_info.maxSets = max_sets;
		m_create_info.poolSizeCount = m_create_info_pool_sizes.size();
		m_create_info.pPoolSizes = m_create_info_pool_sizes.data();
		m_create_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;

		m_owner = &dev;
#ifdef RPCS3_PLATFORM_PS5
		ps5::rsxmem::g_counters.pools.fetch_add(1, std::memory_order_relaxed); // TB6
#endif
		next_subpool();
	}

	void descriptor_pool::destroy()
	{
		if (m_device_subpools.empty()) return;

#ifdef RPCS3_PLATFORM_PS5
		// TB6: the pool and its sub-pools leave the count (once: destroy() forgets the device).
		if (m_owner)
		{
			s64 handles = 0, sets = 0;

			for (const auto& pool : m_device_subpools)
			{
				if (pool.handle)
				{
					handles++;
					sets += pool.size;
				}
			}

			auto& counters = ps5::rsxmem::g_counters;
			counters.pools.fetch_sub(1, std::memory_order_relaxed);
			counters.subpools.fetch_sub(handles, std::memory_order_relaxed);
			counters.subpool_sets.fetch_sub(sets, std::memory_order_relaxed);
		}
#endif

		for (auto& pool : m_device_subpools)
		{
			vkDestroyDescriptorPool((*m_owner), pool.handle, nullptr);
			pool.handle = VK_NULL_HANDLE;
		}

		m_owner = nullptr;
	}

	void descriptor_pool::reset(u32 subpool_id, VkDescriptorPoolResetFlags flags)
	{
		std::lock_guard lock(m_subpool_lock);

		CHECK_RESULT(vkResetDescriptorPool(*m_owner, m_device_subpools[subpool_id].handle, flags));
		m_device_subpools[subpool_id].busy = VK_FALSE;
	}

	VkDescriptorSet descriptor_pool::allocate(VkDescriptorSetLayout layout, VkBool32 use_cache)
	{
#ifdef RPCS3_PLATFORM_PS5
		ps5::frameprof::add(ps5::frameprof::event::descriptor_set); // m57
#endif
		if (use_cache)
		{
			if (m_descriptor_set_cache.empty())
			{
				// For optimal cache utilization, each pool should only allocate one layout
				m_cached_layout = layout;
			}
			else if (m_cached_layout != layout)
			{
				use_cache = VK_FALSE;
			}
			else
			{
				return m_descriptor_set_cache.pop_back();
			}
		}

		if (!can_allocate(use_cache ? 4 : 1, m_current_subpool_offset))
		{
			next_subpool();
		}

		VkDescriptorSet new_descriptor_set;
		VkDescriptorSetAllocateInfo alloc_info = {};
		alloc_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		alloc_info.descriptorPool = m_current_pool_handle;
		alloc_info.descriptorSetCount = 1;
		alloc_info.pSetLayouts = &layout;

		if (use_cache)
		{
			const auto alloc_size = std::min<u32>(max_sets() - m_current_subpool_offset, max_cache_size);
			m_allocation_request_cache.resize(alloc_size);
			for (auto& layout_ : m_allocation_request_cache)
			{
				layout_ = m_cached_layout;
			}

			ensure(m_descriptor_set_cache.empty());
			alloc_info.descriptorSetCount = alloc_size;
			alloc_info.pSetLayouts = m_allocation_request_cache.data();

			m_descriptor_set_cache.resize(alloc_size);
			CHECK_RESULT(vkAllocateDescriptorSets(*m_owner, &alloc_info, m_descriptor_set_cache.data()));

			m_current_subpool_offset += alloc_size;
			new_descriptor_set = m_descriptor_set_cache.pop_back();
		}
		else
		{
			m_current_subpool_offset++;
			CHECK_RESULT(vkAllocateDescriptorSets(*m_owner, &alloc_info, &new_descriptor_set));
		}

		return new_descriptor_set;
	}

	void descriptor_pool::next_subpool()
	{
		if (m_current_subpool_index != umax)
		{
			// Enqueue release using gc
			auto release_func = [subpool_index=m_current_subpool_index, this]()
			{
				this->reset(subpool_index, 0);
			};

			auto cleanup_obj = std::make_unique<gc_callback_t>(release_func);
			vk::get_gc()->dispose(cleanup_obj);
		}

		m_current_subpool_offset = 0;
		m_current_subpool_index = umax;

		const int max_retries = 2;
		int retries = max_retries;

		do
		{
			// Happy path - maybe we have a free subpool
			{
				reader_lock lock(m_subpool_lock);

				for (u32 index = 0; index < m_device_subpools.size(); ++index)
				{
					if (!m_device_subpools[index].busy)
					{
						m_current_subpool_index = index;
						m_device_subpools[m_current_subpool_index].busy = VK_TRUE;
						m_current_pool_handle = m_device_subpools[m_current_subpool_index].handle;
						break;
					}
				}

				if (m_current_subpool_index != umax)
				{
					return;
				}
			}

			const auto [result, subpool] = new_subpool();
			if (result != VK_SUCCESS)
			{
				if (retries-- && (result == VK_ERROR_FRAGMENTATION_EXT))
				{
					rsx_log.warning("Descriptor pool creation failed with fragmentation error. Will attempt to recover.");
					vk::on_descriptor_pool_fragmentation(!retries);
					continue;
				}

				vk::die_with_error(result);
				fmt::throw_exception("Unreachable");
			}

			// New subpool created successfully
			std::lock_guard lock(m_subpool_lock);

#ifdef RPCS3_PLATFORM_PS5
			{
				auto& counters = ps5::rsxmem::g_counters; // TB6
				counters.subpools.fetch_add(1, std::memory_order_relaxed);
				counters.subpool_sets.fetch_add(m_autoscaling_config.current_size, std::memory_order_relaxed);
				counters.subpools_made.fetch_add(1, std::memory_order_relaxed);
			}
#endif

			m_device_subpools.push_back(
			{
				.handle = subpool,
				.size = m_autoscaling_config.current_size,
				.busy = VK_TRUE
			});

			m_current_subpool_index = m_device_subpools.size() - 1;
			m_current_pool_handle = m_device_subpools[m_current_subpool_index].handle;

		} while (m_current_subpool_index == umax);
	}

	std::pair<VkResult, VkDescriptorPool> descriptor_pool::new_subpool()
	{
		// Try autoscaling
		const auto prev_scaling_config = m_autoscaling_config;
		const u32 set_count = m_autoscaling_config.get_pool_size();

		// Configure request using current pool size
		auto descriptor_pool_sizes = m_create_info_pool_sizes.map([set_count](const VkDescriptorPoolSize& pool_size_info)
		{
			auto ret = pool_size_info;
			ret.descriptorCount *= set_count;
			return ret;
		});

		m_create_info.maxSets = set_count;
		m_create_info.poolSizeCount = descriptor_pool_sizes.size();
		m_create_info.pPoolSizes = descriptor_pool_sizes.data();

		VkDescriptorPool subpool = VK_NULL_HANDLE;
		VkResult result = vkCreateDescriptorPool(*m_owner, &m_create_info, nullptr, &subpool);

		if (result != VK_SUCCESS)
		{
			// Roll back autoscaling
			m_autoscaling_config = prev_scaling_config;
		}

		// Cleanup
		m_create_info.pPoolSizes = nullptr;
		m_create_info.poolSizeCount = 0;

		return { result, subpool };
	}

	descriptor_set::descriptor_set(VkDescriptorSet set)
	{
		flush();
		m_handle = set;
	}

	descriptor_set::~descriptor_set()
	{
		if (m_update_after_bind_mask)
		{
			g_fxo->get<descriptors::dispatch_manager>().deregister(this);
		}

#ifdef RPCS3_PLATFORM_PS5
		if (m_in_use)
		{
			// TB6: its staging arrays go with it.
			auto& counters = ps5::rsxmem::g_counters;
			counters.staging_sets.fetch_sub(1, std::memory_order_relaxed);
			counters.staging_bytes.fetch_sub(static_cast<s64>(m_ps5_staging_bytes), std::memory_order_relaxed);
		}
#endif
	}

	void descriptor_set::init(VkDescriptorSet new_set)
	{
		if (!m_in_use) [[unlikely]]
		{
			m_image_info_pool.reserve(m_pool_size);
			m_buffer_view_pool.reserve(m_pool_size);
			m_buffer_info_pool.reserve(m_pool_size);

			m_in_use = true;
			m_update_after_bind_mask = g_render_device->get_descriptor_update_after_bind_support();

#ifdef RPCS3_PLATFORM_PS5
			ps5::rsxmem::g_counters.staging_sets.fetch_add(1, std::memory_order_relaxed); // TB6
			ps5_count_staging();
#endif
		}
		else if (m_push_type_mask & ~m_update_after_bind_mask)
		{
			flush();
		}

		m_handle = new_set;
	}

	void descriptor_set::swap(descriptor_set& other)
	{
		const auto other_handle = other.m_handle;
		other.flush();
		other.m_handle = m_handle;
		init(other_handle);
	}

	descriptor_set& descriptor_set::operator = (VkDescriptorSet set)
	{
		init(set);
		return *this;
	}

	VkDescriptorSet* descriptor_set::ptr()
	{
		if (!m_in_use) [[likely]]
		{
			init(m_handle);
		}

		return &m_handle;
	}

	void descriptor_set::push(const VkBufferView& buffer_view, VkDescriptorType type, u32 binding)
	{
		m_push_type_mask |= (1ull << type);
		m_buffer_view_pool.push_back(buffer_view);
		m_pending_writes.emplace_back(
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,    // sType
			nullptr,                                   // pNext
			m_handle,                                  // dstSet
			binding,                                   // dstBinding
			0,                                         // dstArrayElement
			1,                                         // descriptorCount
			type,                                      // descriptorType
			nullptr,                                   // pImageInfo
			nullptr,                                   // pBufferInfo
			&m_buffer_view_pool.back()                 // pTexelBufferView
		);
	}

	void descriptor_set::push(const VkDescriptorBufferInfo& buffer_info, VkDescriptorType type, u32 binding)
	{
		m_push_type_mask |= (1ull << type);
		m_buffer_info_pool.push_back(buffer_info);
		m_pending_writes.emplace_back(
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,    // sType
			nullptr,                                   // pNext
			m_handle,                                  // dstSet
			binding,                                   // dstBinding
			0,                                         // dstArrayElement
			1,                                         // descriptorCount
			type,                                      // descriptorType
			nullptr,                                   // pImageInfo
			&m_buffer_info_pool.back(),                // pBufferInfo
			nullptr                                    // pTexelBufferView
		);
	}

	void descriptor_set::push(const VkDescriptorImageInfo& image_info, VkDescriptorType type, u32 binding)
	{
		m_push_type_mask |= (1ull << type);
		m_image_info_pool.push_back(image_info);
		m_pending_writes.emplace_back(
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,    // sType
			nullptr,                                   // pNext
			m_handle,                                  // dstSet
			binding,                                   // dstBinding
			0,                                         // dstArrayElement
			1,                                         // descriptorCount
			type,                                      // descriptorType
			&m_image_info_pool.back(),                 // pImageInfo
			nullptr,                                   // pBufferInfo
			nullptr                                    // pTexelBufferView
		);
	}

	void descriptor_set::push(const VkDescriptorImageInfo* image_info, u32 count, VkDescriptorType type, u32 binding)
	{
		VkWriteDescriptorSet writer =
		{
			VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,    // sType
			nullptr,                                   // pNext
			m_handle,                                  // dstSet
			binding,                                   // dstBinding
			0,                                         // dstArrayElement
			count,                                     // descriptorCount
			type,                                      // descriptorType
			image_info,                                // pImageInfo
			nullptr,                                   // pBufferInfo
			nullptr                                    // pTexelBufferView
		};
		vkUpdateDescriptorSets(*g_render_device, 1, &writer, 0, nullptr);
	}

	void descriptor_set::push(const rsx::simple_array<VkCopyDescriptorSet>& copy_cmd, u32 type_mask)
	{
		m_push_type_mask |= type_mask;
		m_pending_copies += copy_cmd;
	}

	void descriptor_set::push(const rsx::simple_array<VkWriteDescriptorSet>& write_cmds, u32 type_mask)
	{
		m_push_type_mask |= type_mask;
		m_pending_writes += write_cmds;
	}

	void descriptor_set::push(const descriptor_set_dynamic_offset_t& offset)
	{
		ensure(offset.location >= 0 && offset.location <= 16);
		while (m_dynamic_offsets.size() < (static_cast<u32>(offset.location) + 1u))
		{
			m_dynamic_offsets.push_back(0);
		}

		m_dynamic_offsets[offset.location] = offset.value;
	}

	void descriptor_set::on_bind()
	{
		if (!m_push_type_mask)
		{
			ensure(m_pending_writes.empty());
			return;
		}

		// We have queued writes
		if ((m_push_type_mask & ~m_update_after_bind_mask) ||
			(m_pending_writes.size() >= max_cache_size) ||
			storage_cache_pressure())
		{
			flush();
			return;
		}

		// Register for async flush
		ensure(m_update_after_bind_mask);
		g_fxo->get<descriptors::dispatch_manager>().register_(this);
	}

	void descriptor_set::bind(const vk::command_buffer& cmd, VkPipelineBindPoint bind_point, VkPipelineLayout layout)
	{
		// Notify
		on_bind();

		VkDescriptorSet sets[1] = { m_handle };
		cmd.bind_descriptor_sets(sets, m_dynamic_offsets, bind_point, layout);
	}

	void descriptor_set::flush()
	{
		if (!m_push_type_mask)
		{
			return;
		}

		std::lock_guard lock(m_storage_lock);

#ifdef RPCS3_PLATFORM_PS5
		// TB15.2: no sampler write goes to the driver with VK_NULL_HANDLE (see ps5_null_samplers below).
		std::vector<VkDescriptorImageInfo> ps5_fixed;
		ps5_null_samplers(m_pending_writes, ps5_fixed);
#endif

		const auto num_writes = ::size32(m_pending_writes);
		const auto num_copies = ::size32(m_pending_copies);
		vkUpdateDescriptorSets(*g_render_device, num_writes, m_pending_writes.data(), num_copies, m_pending_copies.data());

		m_storage_cache_id++;

		m_push_type_mask = 0;
		m_pending_writes.clear();
		m_pending_copies.clear();
		m_image_info_pool.clear();
		m_buffer_info_pool.clear();
		m_buffer_view_pool.clear();
	}

#ifdef RPCS3_PLATFORM_PS5
	// TB15.2: Condemned 2 (BLUS30115, TB15) ended in RADV's radv_write_sampler_descriptor (radv_descriptors.h:188, read of sampler->state
	// at 0x78 of a null radv_sampler), called by radv_UpdateDescriptorSets from dispatch_manager::flush_all() at a command buffer's submit:
	// a COMBINED_IMAGE_SAMPLER write whose VkDescriptorImageInfo had sampler VK_NULL_HANDLE. RPCS3 never uses immutable samplers, so the
	// driver reads the handle as it is; a desktop driver may let it pass, RADV does not. Before the writes go: such a write gets a copy of
	// its image infos in `fixed` (the staging arrays are not written: an entry may be shared by a cached template) with vk::null_sampler()
	// in place of the null handle, and the binding is logged (once per binding) so that whoever left it null can be found.
	void descriptor_set::ps5_null_samplers(rsx::simple_array<WriteDescriptorSetT>& writes, std::vector<VkDescriptorImageInfo>& fixed)
	{
		const auto takes_sampler = [](VkDescriptorType type)
		{
			return type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || type == VK_DESCRIPTOR_TYPE_SAMPLER;
		};

		const auto has_null = [](const VkWriteDescriptorSet& w)
		{
			for (u32 j = 0; j < w.descriptorCount; j++)
			{
				if (w.pImageInfo[j].sampler == VK_NULL_HANDLE)
				{
					return true;
				}
			}

			return false;
		};

		usz needed = 0;

		for (const auto& w : writes)
		{
			if (takes_sampler(w.descriptorType) && w.pImageInfo && has_null(w)) [[unlikely]]
			{
				needed += w.descriptorCount;
			}
		}

		if (!needed) [[likely]]
		{
			return;
		}

		// (reserved once: the writes point into it, it must not move)
		fixed.reserve(needed);
		const VkSampler replacement = vk::null_sampler();

		for (auto& w : writes)
		{
			if (!takes_sampler(w.descriptorType) || !w.pImageInfo || !has_null(w))
			{
				continue;
			}

			static atomic_t<u32> s_logged_mask = 0; // bindings 0-31 (higher ones share a bit)
			const u32 bit = 1u << (w.dstBinding % 32);

			if (!(s_logged_mask.fetch_or(bit) & bit))
			{
				rsx_log.error("[PS5SX3] Descriptor write with a null sampler (binding %u, %u descriptor(s), type %d, view 0x%llx): the null sampler used instead",
					w.dstBinding, w.descriptorCount, static_cast<int>(w.descriptorType), reinterpret_cast<u64>(w.pImageInfo[0].imageView));
			}

			const usz first = fixed.size();

			for (u32 j = 0; j < w.descriptorCount; j++)
			{
				VkDescriptorImageInfo info = w.pImageInfo[j];

				if (info.sampler == VK_NULL_HANDLE)
				{
					info.sampler = replacement;
				}

				fixed.push_back(info);
			}

			w.pImageInfo = fixed.data() + first;
		}
	}

	// TB6 (descriptors.h): the staging arrays are 256 + 64 entries now, so a commit that stores more than what is left in one of them would make
	// it move (simple_array grows by reallocating) while the pending writes, and the descriptor table's template, point into it. Before the
	// commit stores anything: when it might not fit, what is pending is written now; flush() empties the arrays and changes cache_id(), so the
	// commit stores every slot again from the start of each array.
	void descriptor_set::ps5_make_room(u32 entries)
	{
		const auto fits = [this, entries]()
		{
			return m_image_info_pool.size() + entries <= m_image_info_pool.capacity() &&
				m_buffer_info_pool.size() + entries <= m_buffer_info_pool.capacity() &&
				m_buffer_view_pool.size() + entries <= m_buffer_view_pool.capacity();
		};

		if (fits()) [[likely]]
		{
			return;
		}

		flush();
		ps5::rsxmem::g_counters.staging_flushes.fetch_add(1, std::memory_order_relaxed);

		if (fits()) [[likely]]
		{
			return;
		}

		// Still no room: one commit holds more descriptors than the arrays (none of RPCS3's layouts has more than about 70), or (never seen)
		// entries were stored without a pending write. Nothing pending points into the arrays now (flush() left none), and the change of
		// cache_id() keeps the descriptor table from using its template's old pointers: the arrays can be emptied and made bigger.
		std::lock_guard lock(m_storage_lock);
		m_image_info_pool.clear();
		m_buffer_info_pool.clear();
		m_buffer_view_pool.clear();
		m_image_info_pool.reserve(std::max<u32>(entries, m_image_info_pool.capacity()));
		m_buffer_info_pool.reserve(std::max<u32>(entries, m_buffer_info_pool.capacity()));
		m_buffer_view_pool.reserve(std::max<u32>(entries, m_buffer_view_pool.capacity()));
		m_storage_cache_id++;
		ps5::rsxmem::g_counters.staging_grows.fetch_add(1, std::memory_order_relaxed);
		ps5_count_staging();
	}

	void descriptor_set::ps5_release()
	{
		flush();

		if (m_update_after_bind_mask)
		{
			g_fxo->get<descriptors::dispatch_manager>().deregister(this);
			m_update_after_bind_mask = 0;
		}

		std::lock_guard lock(m_storage_lock);

		if (m_in_use)
		{
			auto& counters = ps5::rsxmem::g_counters;
			counters.staging_sets.fetch_sub(1, std::memory_order_relaxed);
			counters.staging_bytes.fetch_sub(static_cast<s64>(m_ps5_staging_bytes), std::memory_order_relaxed);
			m_ps5_staging_bytes = 0;
		}

		// Moving an empty array in frees the heap storage (simple_array keeps a small local buffer of its own).
		m_image_info_pool = {};
		m_buffer_info_pool = {};
		m_buffer_view_pool = {};
		m_pending_writes = {};
		m_pending_copies = {};
		m_push_type_mask = 0;
		m_in_use = false;
		m_handle = VK_NULL_HANDLE;
		m_storage_cache_id++;
	}

	void descriptor_set::ps5_count_staging()
	{
		const u64 bytes = u64{m_image_info_pool.capacity()} * sizeof(VkDescriptorImageInfo) + u64{m_buffer_info_pool.capacity()} * sizeof(VkDescriptorBufferInfo) +
			u64{m_buffer_view_pool.capacity()} * sizeof(VkBufferView);
		ps5::rsxmem::g_counters.staging_bytes.fetch_add(static_cast<s64>(bytes) - static_cast<s64>(m_ps5_staging_bytes), std::memory_order_relaxed);
		m_ps5_staging_bytes = bytes;
	}
#endif
}
