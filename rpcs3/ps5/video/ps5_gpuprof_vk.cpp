// RPCS3-PS5: the GPU profile's Vulkan layer (see ps5_gpuprof.h).
//
// RPCS3 calls Vulkan through the jump slots of vk_loader.cpp, and fetches a few commands by name with vkGetDeviceProcAddr (the swapchain's,
// and the extensions' through VKProcTable.h). install() replaces the slots of the commands the profile wants with wrappers, and the
// vkGetDeviceProcAddr wrapper hands out wrappers for the ones fetched by name. A wrapper does its accounting and calls the driver's command
// (which it kept when it was installed).
//
// The GPU's side: a command buffer that RPCS3 begins gets a timestamp written as its first command and another as its last, into a query pool
// of the profile's own (vkCmdResetQueryPool and vkCmdWriteTimestamp, recorded by vkBeginCommandBuffer's and vkEndCommandBuffer's wrappers, so
// RPCS3's own recording does not change). vkQueueSubmit's wrapper notes which command buffers went to the GPU, and poll() (called about
// every 10 ms by the profiler's loop) reads the timestamps back, without waiting for the GPU, a few frames later.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_gpuprof_vk.h"
#include "ps5_gpuprof.h"
#include "vk_loader.h"
#include "ps5/logging/ps5_log.h"

#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ps5::gpuprof
{
	namespace
	{
		constexpr u32 c_pool_queries = 4096;   // two per command buffer: 2048 command buffers between a timestamp's writing and its reuse
		constexpr u64 c_give_up_ns = 2'000'000'000ull;

		// A command buffer resets its two queries when it runs (the reset is recorded at its start), so between its submission and its start the
		// queries still hold their previous use's results, with their availability: a read in that time takes timestamps that are a turn of the
		// ring old (m9 on the console: the frame's first-to-last span averaged 850 ms, up to 46 s, while its busy time was 1.8 ms). A command
		// buffer's start before the last one taken by more than this is such a read, and is read again later.
		constexpr u64 c_stale_ns = 50'000'000ull;
		constexpr u32 c_none = ~0u;

		// The driver's own commands that the profile calls (not through the slots, which hold wrappers).
		struct driver_fns
		{
			PFN_vkCreateQueryPool create_pool = nullptr;
			PFN_vkDestroyQueryPool destroy_pool = nullptr;
			PFN_vkCmdResetQueryPool cmd_reset = nullptr;
			PFN_vkCmdWriteTimestamp cmd_write = nullptr;
			PFN_vkGetQueryPoolResults get_results = nullptr;
			PFN_vkGetPhysicalDeviceProperties get_properties = nullptr;
			PFN_vkGetPhysicalDeviceQueueFamilyProperties get_families = nullptr;

			bool complete() const
			{
				return create_pool && destroy_pool && cmd_reset && cmd_write && get_results && get_properties && get_families;
			}
		};

		driver_fns g_driver;

		struct device_rec
		{
			VkDevice device = VK_NULL_HANDLE;
			VkQueryPool pool = VK_NULL_HANDLE;
			double period_ns = 0.0;
			u32 next = 0;
			std::vector<u32> family_bits;   // timestamp valid bits, by queue family
			std::vector<bool> family_usable; // a queue family that does graphics or compute: the ones a reset of a query pool may be recorded for
			bool timestamps_ok = false;
			u64 last_begin_ns = 0; // the start of the last command buffer whose timestamps were taken: see poll_results()
			bool have_last = false;
			u64 stale_reads = 0;   // results that were a slot's previous use (see poll_results())
		};

		struct pool_rec
		{
			device_rec* dev = nullptr;
			u32 family = 0;
		};

		struct cb_rec
		{
			device_rec* dev = nullptr;
			u32 family = 0;
			bool primary = true;
			u32 slot = c_none; // the first of the two queries of its current recording, or none
		};

		struct pending_run
		{
			device_rec* dev = nullptr;
			u32 slot = 0;
			u32 family = 0;
			u64 frame = 0;
			u64 submit_ns = 0;
			u64 generation = 0; // of the accounting when it was submitted: results of an earlier game's frames are not counted
		};

		std::mutex g_lock;
		std::unordered_map<VkDevice, std::unique_ptr<device_rec>> g_devices;
		std::unordered_map<VkCommandPool, pool_rec> g_pools;
		std::unordered_map<VkCommandBuffer, cb_rec> g_cbs;
		std::deque<pending_run> g_pending;
		bool g_disabled = false;
		u32 g_logged_runs = 0;
		u64 g_submitted_total = 0;
		u64 g_reported_total = 0;
		bool g_installed = false;

		struct reals_t
		{
			void* vkCreateDevice = nullptr;
			void* vkDestroyDevice = nullptr;
			void* vkCreateCommandPool = nullptr;
			void* vkAllocateCommandBuffers = nullptr;
			void* vkBeginCommandBuffer = nullptr;
			void* vkEndCommandBuffer = nullptr;
			void* vkQueueSubmit = nullptr;
			void* vkQueuePresentKHR = nullptr;
			void* vkGetDeviceProcAddr = nullptr;
			void* vkCmdPipelineBarrier = nullptr;
			void* vkCmdDrawMultiEXT = nullptr;
			void* vkCmdDrawMultiIndexedEXT = nullptr;
			void* vkCmdPipelineBarrier2KHR = nullptr;
		};

		reals_t g_real;

#define PS5_REAL(Name) reinterpret_cast<PFN_##Name>(g_real.Name)

		// ---- Devices, command pools, command buffers ----

		void device_created(VkPhysicalDevice physical, VkDevice device)
		{
			if (!g_driver.complete() || !device)
			{
				return;
			}

			auto rec = std::make_unique<device_rec>();
			rec->device = device;

			VkPhysicalDeviceProperties props{};
			g_driver.get_properties(physical, &props);
			rec->period_ns = static_cast<double>(props.limits.timestampPeriod);

			u32 families = 0;
			g_driver.get_families(physical, &families, nullptr);
			std::vector<VkQueueFamilyProperties> family_props(families);

			if (families)
			{
				g_driver.get_families(physical, &families, family_props.data());
			}

			std::string summary;

			for (u32 i = 0; i < families; i++)
			{
				rec->family_bits.push_back(family_props[i].timestampValidBits);
				rec->family_usable.push_back((family_props[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) && family_props[i].timestampValidBits > 0);
				summary += (i ? ", " : "") + std::to_string(i) + (rec->family_usable.back() ? ": " + std::to_string(family_props[i].timestampValidBits) + " bits" : std::string(": no timestamps"));
			}

			VkQueryPoolCreateInfo info{};
			info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
			info.queryType = VK_QUERY_TYPE_TIMESTAMP;
			info.queryCount = c_pool_queries;
			const VkResult made = g_driver.create_pool(device, &info, nullptr, &rec->pool);
			rec->timestamps_ok = made == VK_SUCCESS && rec->pool && rec->period_ns > 0.0;

			ps5::log::info("GPUPROF", "device %p: timestamp period %.3f ns; queue families %s; query pool of %u %s (%d)", static_cast<void*>(device), rec->period_ns,
				summary.c_str(), c_pool_queries, rec->timestamps_ok ? "made: command buffers get timestamps" : "not made: the GPU's time is not measured", static_cast<int>(made));

			if (rec->timestamps_ok)
			{
				set_timestamp_period(rec->period_ns);
			}

			std::lock_guard lock(g_lock);
			g_devices[device] = std::move(rec);
		}

		void device_destroyed(VkDevice device)
		{
			if (!device)
			{
				return;
			}

			std::lock_guard lock(g_lock);
			const auto it = g_devices.find(device);

			if (it == g_devices.end())
			{
				return;
			}

			device_rec* const dev = it->second.get();

			for (auto p = g_pending.begin(); p != g_pending.end();)
			{
				if (p->dev == dev)
				{
					if (p->generation == generation())
					{
						gpu_dropped(p->frame);
					}

					p = g_pending.erase(p);
				}
				else
				{
					++p;
				}
			}

			for (auto c = g_cbs.begin(); c != g_cbs.end();)
			{
				c = c->second.dev == dev ? g_cbs.erase(c) : std::next(c);
			}

			for (auto p = g_pools.begin(); p != g_pools.end();)
			{
				p = p->second.dev == dev ? g_pools.erase(p) : std::next(p);
			}

			if (dev->pool && g_driver.destroy_pool)
			{
				g_driver.destroy_pool(device, dev->pool, nullptr);
			}

			g_devices.erase(it);
		}

		void pool_created(VkDevice device, VkCommandPool pool, u32 family)
		{
			std::lock_guard lock(g_lock);
			const auto it = g_devices.find(device);

			if (it != g_devices.end())
			{
				g_pools[pool] = {it->second.get(), family};
			}
		}

		void buffers_allocated(VkCommandPool pool, VkCommandBufferLevel level, uint32_t count, const VkCommandBuffer* buffers)
		{
			std::lock_guard lock(g_lock);
			const auto it = g_pools.find(pool);

			if (it == g_pools.end())
			{
				return;
			}

			for (uint32_t i = 0; i < count; i++)
			{
				g_cbs[buffers[i]] = {it->second.dev, it->second.family, level == VK_COMMAND_BUFFER_LEVEL_PRIMARY, c_none};
			}
		}

		// The recording of a command buffer has begun: the timestamps of its run take two queries of the ring.
		void recording_begun(VkCommandBuffer cb)
		{
			VkQueryPool pool;
			u32 slot;

			{
				std::lock_guard lock(g_lock);
				const auto it = g_cbs.find(cb);

				if (it == g_cbs.end())
				{
					return;
				}

				cb_rec& c = it->second;
				device_rec* const d = c.dev;
				c.slot = c_none;

				if (g_disabled || !d || !d->timestamps_ok || !c.primary || c.family >= d->family_usable.size() || !d->family_usable[c.family])
				{
					return;
				}

				slot = d->next;
				d->next = (d->next + 2) % c_pool_queries;
				c.slot = slot;
				pool = d->pool;
			}

			g_driver.cmd_reset(cb, pool, slot, 2);
			g_driver.cmd_write(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, slot);
		}

		void recording_ending(VkCommandBuffer cb)
		{
			VkQueryPool pool;
			u32 slot;

			{
				std::lock_guard lock(g_lock);
				const auto it = g_cbs.find(cb);

				if (it == g_cbs.end() || it->second.slot == c_none || !it->second.dev)
				{
					return;
				}

				pool = it->second.dev->pool;
				slot = it->second.slot;
			}

			g_driver.cmd_write(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, slot + 1);
		}

		void recording_failed(VkCommandBuffer cb)
		{
			std::lock_guard lock(g_lock);
			const auto it = g_cbs.find(cb);

			if (it != g_cbs.end())
			{
				it->second.slot = c_none;
			}
		}

		void buffers_submitted(const VkSubmitInfo* submits, uint32_t count, u64 cpu_ns)
		{
			if (!submits)
			{
				return;
			}

			std::lock_guard lock(g_lock);
			const u64 frame = current_frame();
			const u64 gen = generation();

			for (uint32_t i = 0; i < count; i++)
			{
				for (uint32_t j = 0; j < submits[i].commandBufferCount; j++)
				{
					const auto it = g_cbs.find(submits[i].pCommandBuffers[j]);

					if (it == g_cbs.end() || it->second.slot == c_none || !it->second.dev)
					{
						continue;
					}

					g_pending.push_back({it->second.dev, it->second.slot, it->second.family, frame, cpu_ns, gen});
					gpu_submitted(frame);
					g_submitted_total++;
					it->second.slot = c_none;
				}
			}

			// A ring of 2048 command buffers: what is older than a quarter of it is given up before its queries are written again.
			while (g_pending.size() > c_pool_queries / 4)
			{
				if (g_pending.front().generation == gen)
				{
					gpu_dropped(g_pending.front().frame);
				}

				g_pending.pop_front();
			}
		}

		// Reads the timestamps of the command buffers that have finished (oldest first, stopping at the first that has not). Never waits.
		void poll_results()
		{
			std::lock_guard lock(g_lock);

			if (g_pending.empty() || !g_driver.complete())
			{
				return;
			}

			const u64 now = now_ns();
			const u64 gen = generation();

			for (int budget = 256; budget > 0 && !g_pending.empty(); budget--)
			{
				const pending_run& p = g_pending.front();

				if (p.generation != gen)
				{
					g_pending.pop_front(); // a command buffer of an earlier game's frames
					continue;
				}

				u64 data[4] = {};
				const VkResult status = g_driver.get_results(p.dev->device, p.dev->pool, p.slot, 2, sizeof(data), data, 16,
					VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);

				if (status < 0)
				{
					ps5::log::error("GPUPROF", "vkGetQueryPoolResults failed (%d): the GPU timestamps are switched off", static_cast<int>(status));
					g_disabled = true;

					for (const pending_run& q : g_pending)
					{
						if (q.generation == gen)
						{
							gpu_dropped(q.frame);
						}
					}

					g_pending.clear();
					return;
				}

				if (data[1] != 0 && data[3] != 0)
				{
					const u32 bits = p.family < p.dev->family_bits.size() ? p.dev->family_bits[p.family] : 64;
					const u64 mask = bits >= 64 ? ~0ull : ((1ull << bits) - 1);
					const u64 t0 = data[0] & mask;
					const u64 t1 = data[2] & mask;
					const double period = p.dev->period_ns;
					const u64 begin_ns = static_cast<u64>(static_cast<double>(t0) * period);
					const u64 duration_ns = static_cast<u64>(static_cast<double>((t1 - t0) & mask) * period);

					if (p.dev->have_last && begin_ns + c_stale_ns < p.dev->last_begin_ns)
					{
						// The slot's previous use: this command buffer has not run yet.
						p.dev->stale_reads++;

						if (now - p.submit_ns > c_give_up_ns)
						{
							gpu_dropped(p.frame);
							g_pending.pop_front();
							continue;
						}

						break;
					}

					p.dev->last_begin_ns = std::max(p.dev->last_begin_ns, begin_ns);
					p.dev->have_last = true;

					if (g_logged_runs < 3)
					{
						g_logged_runs++;
						ps5::log::info("GPUPROF", "the first command buffers' timestamps: begin %llu ticks, run %llu ticks = %.1f us (period %.3f ns), submitted %.1f ms before the read",
							static_cast<unsigned long long>(t0), static_cast<unsigned long long>((t1 - t0) & mask), static_cast<double>(duration_ns) / 1e3, period,
							static_cast<double>(now - p.submit_ns) / 1e6);
					}

					gpu_ran(p.frame, begin_ns, begin_ns + duration_ns, p.submit_ns);
					g_reported_total++;
					g_pending.pop_front();
					continue;
				}

				if (now - p.submit_ns > c_give_up_ns)
				{
					gpu_dropped(p.frame);
					g_pending.pop_front();
					continue;
				}

				break;
			}
		}

		// ---- Wrappers that count or time and nothing else ----

		template <counter Id, typename Fn>
		struct counted;

		template <counter Id, typename R, typename... A>
		struct counted<Id, R (*)(A...)>
		{
			static inline void* real = nullptr;

			static R call(A... args)
			{
				if (active())
				{
					count(Id);
				}

				return reinterpret_cast<R (*)(A...)>(real)(args...);
			}
		};

		template <call Id, typename Fn>
		struct timed;

		template <call Id, typename R, typename... A>
		struct timed<Id, R (*)(A...)>
		{
			static inline void* real = nullptr;

			static R call(A... args)
			{
				const auto fn = reinterpret_cast<R (*)(A...)>(real);

				if (!active())
				{
					return fn(args...);
				}

				const u64 t0 = now_ns();

				if constexpr (std::is_void_v<R>)
				{
					fn(args...);
					note_call(Id, now_ns() - t0);
				}
				else
				{
					const R result = fn(args...);
					note_call(Id, now_ns() - t0);
					return result;
				}
			}
		};

		// ---- Wrappers with work of their own ----

		VKAPI_ATTR VkResult VKAPI_CALL w_vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* device)
		{
			const VkResult result = PS5_REAL(vkCreateDevice)(physical, info, allocator, device);

			if (result == VK_SUCCESS && device)
			{
				device_created(physical, *device);
			}

			return result;
		}

		VKAPI_ATTR void VKAPI_CALL w_vkDestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
		{
			device_destroyed(device);
			PS5_REAL(vkDestroyDevice)(device, allocator);
		}

		VKAPI_ATTR VkResult VKAPI_CALL w_vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* info, const VkAllocationCallbacks* allocator, VkCommandPool* pool)
		{
			const VkResult result = PS5_REAL(vkCreateCommandPool)(device, info, allocator, pool);

			if (result == VK_SUCCESS && info && pool)
			{
				pool_created(device, *pool, info->queueFamilyIndex);
			}

			return result;
		}

		VKAPI_ATTR VkResult VKAPI_CALL w_vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* info, VkCommandBuffer* buffers)
		{
			const VkResult result = PS5_REAL(vkAllocateCommandBuffers)(device, info, buffers);

			if (result == VK_SUCCESS && info && buffers)
			{
				buffers_allocated(info->commandPool, info->level, info->commandBufferCount, buffers);
			}

			return result;
		}

		VKAPI_ATTR VkResult VKAPI_CALL w_vkBeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* info)
		{
			if (!active())
			{
				return PS5_REAL(vkBeginCommandBuffer)(cb, info);
			}

			const u64 t0 = now_ns();
			const VkResult result = PS5_REAL(vkBeginCommandBuffer)(cb, info);

			if (result == VK_SUCCESS)
			{
				recording_begun(cb);
			}

			note_call(call::begin_command_buffer, now_ns() - t0);
			return result;
		}

		VKAPI_ATTR VkResult VKAPI_CALL w_vkEndCommandBuffer(VkCommandBuffer cb)
		{
			const u64 t0 = active() ? now_ns() : 0;
			recording_ending(cb);
			const VkResult result = PS5_REAL(vkEndCommandBuffer)(cb);

			if (result != VK_SUCCESS)
			{
				recording_failed(cb);
			}

			if (t0)
			{
				note_call(call::end_command_buffer, now_ns() - t0);
			}

			return result;
		}

		VKAPI_ATTR VkResult VKAPI_CALL w_vkQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence)
		{
			if (!active())
			{
				return PS5_REAL(vkQueueSubmit)(queue, count, submits, fence);
			}

			const u64 t0 = now_ns();
			buffers_submitted(submits, count, t0);
			const VkResult result = PS5_REAL(vkQueueSubmit)(queue, count, submits, fence);
			note_call(call::queue_submit, now_ns() - t0);
			return result;
		}

		VKAPI_ATTR VkResult VKAPI_CALL w_vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info)
		{
			if (!active())
			{
				return PS5_REAL(vkQueuePresentKHR)(queue, info);
			}

			const u64 t0 = now_ns();
			const VkResult result = PS5_REAL(vkQueuePresentKHR)(queue, info);
			const u64 t1 = now_ns();
			note_call(call::queue_present, t1 - t0);
			frame_presented(t1);
			return result;
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags,
			uint32_t memory_count, const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count,
			const VkImageMemoryBarrier* images)
		{
			if (active())
			{
				count(counter::barriers);
				count(counter::image_barriers, image_count);
			}

			PS5_REAL(vkCmdPipelineBarrier)(cb, src, dst, flags, memory_count, memory, buffer_count, buffers, image_count, images);
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdPipelineBarrier2KHR(VkCommandBuffer cb, const VkDependencyInfo* dependency)
		{
			if (active())
			{
				count(counter::barriers);

				if (dependency)
				{
					count(counter::image_barriers, dependency->imageMemoryBarrierCount);
				}
			}

			PS5_REAL(vkCmdPipelineBarrier2KHR)(cb, dependency);
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawMultiEXT(VkCommandBuffer cb, uint32_t draw_count, const VkMultiDrawInfoEXT* draws, uint32_t instances, uint32_t first_instance,
			uint32_t stride)
		{
			if (active())
			{
				count(counter::multi_calls);
				count(counter::draws_multi, draw_count);
			}

			PS5_REAL(vkCmdDrawMultiEXT)(cb, draw_count, draws, instances, first_instance, stride);
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawMultiIndexedEXT(VkCommandBuffer cb, uint32_t draw_count, const VkMultiDrawIndexedInfoEXT* draws, uint32_t instances,
			uint32_t first_instance, uint32_t stride, const int32_t* vertex_offset)
		{
			if (active())
			{
				count(counter::multi_calls);
				count(counter::draws_multi, draw_count);
			}

			PS5_REAL(vkCmdDrawMultiIndexedEXT)(cb, draw_count, draws, instances, first_instance, stride, vertex_offset);
		}

		// What the wrappers replace: by the commands' slots (the ones RPCS3 links against), and by name for vkGetDeviceProcAddr (the ones it fetches).
		struct wrap_entry
		{
			const char* name;
			void* wrapper;
			void** real;
			bool by_name;
		};

		template <typename W>
		wrap_entry slot_entry(const char* name, bool by_name = false)
		{
			return {name, reinterpret_cast<void*>(&W::call), &W::real, by_name};
		}

		const std::vector<wrap_entry>& table();

		VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL w_vkGetDeviceProcAddr(VkDevice device, const char* name)
		{
			const PFN_vkVoidFunction found = PS5_REAL(vkGetDeviceProcAddr)(device, name);

			if (!found || !name)
			{
				return found;
			}

			for (const wrap_entry& e : table())
			{
				if (e.by_name && std::strcmp(e.name, name) == 0)
				{
					if (reinterpret_cast<void*>(found) != e.wrapper)
					{
						*e.real = reinterpret_cast<void*>(found);
					}

					return reinterpret_cast<PFN_vkVoidFunction>(e.wrapper);
				}
			}

			return found;
		}

		const std::vector<wrap_entry>& table()
		{
			using namespace std::string_literals;

			static const std::vector<wrap_entry> t = {
				// The work of their own.
				{"vkCreateDevice", reinterpret_cast<void*>(&w_vkCreateDevice), &g_real.vkCreateDevice, false},
				{"vkDestroyDevice", reinterpret_cast<void*>(&w_vkDestroyDevice), &g_real.vkDestroyDevice, false},
				{"vkCreateCommandPool", reinterpret_cast<void*>(&w_vkCreateCommandPool), &g_real.vkCreateCommandPool, false},
				{"vkAllocateCommandBuffers", reinterpret_cast<void*>(&w_vkAllocateCommandBuffers), &g_real.vkAllocateCommandBuffers, false},
				{"vkBeginCommandBuffer", reinterpret_cast<void*>(&w_vkBeginCommandBuffer), &g_real.vkBeginCommandBuffer, false},
				{"vkEndCommandBuffer", reinterpret_cast<void*>(&w_vkEndCommandBuffer), &g_real.vkEndCommandBuffer, false},
				{"vkQueueSubmit", reinterpret_cast<void*>(&w_vkQueueSubmit), &g_real.vkQueueSubmit, false},
				{"vkQueuePresentKHR", reinterpret_cast<void*>(&w_vkQueuePresentKHR), &g_real.vkQueuePresentKHR, true},
				{"vkGetDeviceProcAddr", reinterpret_cast<void*>(&w_vkGetDeviceProcAddr), &g_real.vkGetDeviceProcAddr, false},
				{"vkCmdPipelineBarrier", reinterpret_cast<void*>(&w_vkCmdPipelineBarrier), &g_real.vkCmdPipelineBarrier, false},
				{"vkCmdPipelineBarrier2KHR", reinterpret_cast<void*>(&w_vkCmdPipelineBarrier2KHR), &g_real.vkCmdPipelineBarrier2KHR, true},
				{"vkCmdDrawMultiEXT", reinterpret_cast<void*>(&w_vkCmdDrawMultiEXT), &g_real.vkCmdDrawMultiEXT, true},
				{"vkCmdDrawMultiIndexedEXT", reinterpret_cast<void*>(&w_vkCmdDrawMultiIndexedEXT), &g_real.vkCmdDrawMultiIndexedEXT, true},

				// Counted.
				slot_entry<counted<counter::draws, PFN_vkCmdDraw>>("vkCmdDraw"),
				slot_entry<counted<counter::draws_indexed, PFN_vkCmdDrawIndexed>>("vkCmdDrawIndexed"),
				slot_entry<counted<counter::render_passes, PFN_vkCmdBeginRenderPass>>("vkCmdBeginRenderPass"),
				slot_entry<counted<counter::dispatches, PFN_vkCmdDispatch>>("vkCmdDispatch"),
				slot_entry<counted<counter::pipeline_binds, PFN_vkCmdBindPipeline>>("vkCmdBindPipeline"),
				slot_entry<counted<counter::descriptor_binds, PFN_vkCmdBindDescriptorSets>>("vkCmdBindDescriptorSets"),
				slot_entry<counted<counter::buffer_copies, PFN_vkCmdCopyBuffer>>("vkCmdCopyBuffer"),
				slot_entry<counted<counter::image_copies, PFN_vkCmdCopyImage>>("vkCmdCopyImage"),
				slot_entry<counted<counter::buffer_image_copies, PFN_vkCmdCopyBufferToImage>>("vkCmdCopyBufferToImage"),
				slot_entry<counted<counter::buffer_image_copies, PFN_vkCmdCopyImageToBuffer>>("vkCmdCopyImageToBuffer"),
				slot_entry<counted<counter::blits, PFN_vkCmdBlitImage>>("vkCmdBlitImage"),
				slot_entry<counted<counter::clears, PFN_vkCmdClearAttachments>>("vkCmdClearAttachments"),
				slot_entry<counted<counter::clears, PFN_vkCmdClearColorImage>>("vkCmdClearColorImage"),
				slot_entry<counted<counter::clears, PFN_vkCmdClearDepthStencilImage>>("vkCmdClearDepthStencilImage"),
				slot_entry<counted<counter::fills, PFN_vkCmdFillBuffer>>("vkCmdFillBuffer"),

				// Timed.
				slot_entry<timed<call::acquire_image, PFN_vkAcquireNextImageKHR>>("vkAcquireNextImageKHR", true),
				slot_entry<timed<call::wait_fences, PFN_vkWaitForFences>>("vkWaitForFences"),
				slot_entry<timed<call::device_wait_idle, PFN_vkDeviceWaitIdle>>("vkDeviceWaitIdle"),
				slot_entry<timed<call::get_query_results, PFN_vkGetQueryPoolResults>>("vkGetQueryPoolResults"),
				slot_entry<timed<call::create_graphics_pipelines, PFN_vkCreateGraphicsPipelines>>("vkCreateGraphicsPipelines"),
				slot_entry<timed<call::create_compute_pipelines, PFN_vkCreateComputePipelines>>("vkCreateComputePipelines"),
				slot_entry<timed<call::create_shader_module, PFN_vkCreateShaderModule>>("vkCreateShaderModule"),
				slot_entry<timed<call::allocate_memory, PFN_vkAllocateMemory>>("vkAllocateMemory"),
				slot_entry<timed<call::free_memory, PFN_vkFreeMemory>>("vkFreeMemory"),
				slot_entry<timed<call::flush_ranges, PFN_vkFlushMappedMemoryRanges>>("vkFlushMappedMemoryRanges"),
				slot_entry<timed<call::invalidate_ranges, PFN_vkInvalidateMappedMemoryRanges>>("vkInvalidateMappedMemoryRanges"),
				slot_entry<timed<call::create_image, PFN_vkCreateImage>>("vkCreateImage"),
				slot_entry<timed<call::create_buffer, PFN_vkCreateBuffer>>("vkCreateBuffer"),
			};

			return t;
		}
	}

	void install(VkInstance instance)
	{
		if (!wanted() || !instance)
		{
			return;
		}

		const auto fetch = [&](const char* name) { return vk_icdGetInstanceProcAddr(instance, name); };

		driver_fns d;
		d.create_pool = reinterpret_cast<PFN_vkCreateQueryPool>(fetch("vkCreateQueryPool"));
		d.destroy_pool = reinterpret_cast<PFN_vkDestroyQueryPool>(fetch("vkDestroyQueryPool"));
		d.cmd_reset = reinterpret_cast<PFN_vkCmdResetQueryPool>(fetch("vkCmdResetQueryPool"));
		d.cmd_write = reinterpret_cast<PFN_vkCmdWriteTimestamp>(fetch("vkCmdWriteTimestamp"));
		d.get_results = reinterpret_cast<PFN_vkGetQueryPoolResults>(fetch("vkGetQueryPoolResults"));
		d.get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(fetch("vkGetPhysicalDeviceProperties"));
		d.get_families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(fetch("vkGetPhysicalDeviceQueueFamilyProperties"));

		if (!d.complete())
		{
			ps5::log::warning("GPUPROF", "the driver lacks a command the GPU timestamps need: the GPU's time is not measured (the commands are still counted)");
		}

		g_driver = d;
		set_poll_hook(&poll_results);

		unsigned wrapped = 0;
		std::string names;

		for (const wrap_entry& e : table())
		{
			const int index = ps5::vk_loader::find(e.name);

			if (index < 0)
			{
				continue; // fetched by name only (or not at all)
			}

			void* const current = ps5::vk_loader::current(static_cast<unsigned>(index));

			if (!current || current == e.wrapper)
			{
				continue; // the driver has no such command, or it is wrapped already
			}

			*e.real = current;
			ps5::vk_loader::set(static_cast<unsigned>(index), e.wrapper);
			wrapped++;
		}

		g_installed = true;
		ps5::log::info("GPUPROF", "the GPU profile wraps %u Vulkan commands in their slots (and hands out wrappers for %s when RPCS3 fetches them by name); GPU timestamps %s",
			wrapped, "vkQueuePresentKHR, vkAcquireNextImageKHR, vkCmdDrawMultiEXT, vkCmdDrawMultiIndexedEXT, vkCmdPipelineBarrier2KHR", d.complete() ? "are on" : "are off");
	}
}
