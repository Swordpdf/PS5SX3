// RPCS3-PS5 (m72): the RSX thread's Vulkan commands recorded by a worker thread (see ps5_vkq.h).
//
// The ring: one producer (the RSX thread) appends records at its end (wlocal) and publishes them (wpos) every eight draws; one consumer
// (the worker) replays them from rpos. All three are byte counts that only grow (their value modulo the ring's size is the place in it).
// A record is a 16-byte header (its size, what it is, the command buffer) and the command's arguments, with every array they point to
// copied behind them and the copy's pointers pointing there: the worker calls the driver's command with the record itself as its
// arguments. A record never wraps round the ring's end: a padding record fills the end first. The worker publishes what it has replayed
// every 32 records, polls the position at growing intervals when it has caught up, and sleeps (on a condition variable, at most 200 us at
// a time) after about 30 us without work. What the two threads share sits on cache lines of its own (state_t).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_vkq.h"
#include "ps5_rsx_fast.h"
#include "ps5_gpuprof.h"
#include "vk_loader.h"
#include "ps5/logging/ps5_log.h"
#include "Utilities/Thread.h"
#include "util/tsc.hpp"
#include "util/sysinfo.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>
#include <immintrin.h>
#include <pthread.h>
#ifdef __FreeBSD__
#include <pthread_np.h>
#endif

namespace ps5::vkq
{
	namespace
	{
		// --- The calling thread ---------------------------------------------------------------------------------------------------

		// Whether the calling thread is the RSX thread: its stack pointer inside the RSX thread's stack (two instructions, unlike a
		// thread_local, which is emulated TLS here: a call). (m72a tried the thread pointer at %fs:0, which reads 0 on every thread of the
		// console: vkq-test caught it.)
		inline uptr stack_pointer()
		{
			uptr sp;
			__asm__ volatile("mov %%rsp, %0" : "=r"(sp));
			return sp;
		}

		// The calling thread's stack, [lo, lo + size), as the threads library knows it; false when it does not, or when the stack pointer is
		// not inside what it says.
		bool own_stack(uptr& lo, uptr& size)
		{
			pthread_attr_t attr;

			if (pthread_attr_init(&attr) != 0)
			{
				return false;
			}

			bool ok = false;
#ifdef __FreeBSD__
			const int got = pthread_attr_get_np(pthread_self(), &attr);
#else
			const int got = pthread_getattr_np(pthread_self(), &attr);
#endif

			if (got == 0)
			{
				void* addr = nullptr;
				usz bytes = 0;

				if (pthread_attr_getstack(&attr, &addr, &bytes) == 0 && addr && bytes)
				{
					lo = reinterpret_cast<uptr>(addr);
					size = bytes;
					ok = stack_pointer() - lo < size;
				}
			}

			pthread_attr_destroy(&attr);
			return ok;
		}

		bool g_installed = false;

		// --- The driver's commands the wrappers call ----------------------------------------------------------------------------------

#define PS5_VKQ_REALS(X) \
		X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawMultiEXT) X(vkCmdDrawMultiIndexedEXT) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) \
		X(vkCmdPushConstants) X(vkCmdBindIndexBuffer) X(vkCmdBindVertexBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) \
		X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference) X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants) \
		X(vkCmdSetLineWidth) X(vkCmdSetDepthBounds) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) X(vkUpdateDescriptorSets) \
		X(vkGetDeviceProcAddr) \
		X(vkCmdBeginQuery) X(vkCmdBlitImage) X(vkCmdClearAttachments) X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdCopyBuffer) \
		X(vkCmdCopyBufferToImage) X(vkCmdCopyImage) X(vkCmdCopyImageToBuffer) X(vkCmdCopyQueryPoolResults) X(vkCmdDispatch) X(vkCmdEndQuery) \
		X(vkCmdFillBuffer) X(vkCmdPipelineBarrier) X(vkCmdResetQueryPool) X(vkCmdSetEvent) X(vkCmdUpdateBuffer) X(vkCmdWaitEvents) \
		X(vkCmdBeginConditionalRenderingEXT) X(vkCmdEndConditionalRenderingEXT) X(vkCmdInsertDebugUtilsLabelEXT) X(vkCmdSetEvent2KHR) \
		X(vkCmdWaitEvents2KHR) X(vkCmdPipelineBarrier2KHR) \
		X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) \
		X(vkDestroyCommandPool) X(vkQueueSubmit) X(vkDeviceWaitIdle) X(vkFreeDescriptorSets) X(vkResetDescriptorPool) X(vkFreeMemory) \
		X(vkDestroyBuffer) X(vkDestroyBufferView) X(vkDestroyDescriptorPool) X(vkDestroyDescriptorSetLayout) X(vkDestroyDevice) \
		X(vkDestroyEvent) X(vkDestroyFramebuffer) X(vkDestroyImage) X(vkDestroyImageView) X(vkDestroyPipeline) X(vkDestroyPipelineCache) \
		X(vkDestroyPipelineLayout) X(vkDestroyQueryPool) X(vkDestroyRenderPass) X(vkDestroySampler) X(vkDestroyShaderModule)

#define PS5_VKQ_DECLARE_REAL(Name) void* g_r_##Name = nullptr;
		PS5_VKQ_REALS(PS5_VKQ_DECLARE_REAL)
#undef PS5_VKQ_DECLARE_REAL

#define REAL(Name) reinterpret_cast<PFN_##Name>(g_r_##Name)

		// --- The ring ---------------------------------------------------------------------------------------------------------------------

		// m72c: 1 MiB (m72b's 8 MiB came round to each line long after the caches had let it go: every record line was a miss to write).
		constexpr u64 c_ring_bytes = 1ull << 20;
		constexpr u64 c_ring_mask = c_ring_bytes - 1;
		constexpr u32 c_largest_record = 64u << 10; // a command that would need more is run directly instead

		enum op : u16
		{
			op_pad,
			op_draw,
			op_draw_indexed,
			op_draw_multi,
			op_draw_multi_indexed,
			op_bind_pipeline,
			op_bind_sets,
			op_push_constants,
			op_bind_index,
			op_bind_vertex,
			op_viewport,
			op_scissor,
			op_stencil_compare,
			op_stencil_write,
			op_stencil_reference,
			op_depth_bias,
			op_blend_constants,
			op_line_width,
			op_depth_bounds,
			op_begin_pass,
			op_end_pass,
			op_update_sets,
			op_barrier,       // m72d
			op_clear_attachments,
			op_dispatch,
			op_copy_image,    // m72e
			op_copy_buffer_to_image,
			op_copy_image_to_buffer,
			op_copy_buffer,
			op_blit_image,
			op_fill_buffer,
			op_update_buffer,
			op_clear_color_image,
			op_clear_depth_image,
			op_begin_query,
			op_end_query,
			op_reset_query_pool,
			op_copy_query_results,
			op_test, // selftest()
		};

		struct alignas(16) rec
		{
			u32 size; // the whole record (header, arguments, copies), a multiple of 16
			u16 code;
			u16 flags;
			VkCommandBuffer cb;
		};

		static_assert(sizeof(rec) == 16);

		// Everything the two threads share, a cache line for each writer (m72b's globals were packed by the linker: the worker's counts and
		// sleep flag shared lines with the producer's position, and every record waited for a line held by the worker's core, on the other
		// CCX: 8% of the RSX thread in vkCmdPushConstants' wrapper alone). Reached through a pointer that is not constant, so that the
		// compiler keeps the object whole (a global struct of its own was split into separate globals and lost its padding).
		struct state_t
		{
			// Set once (read by every thread's wrappers).
			u8* ring = nullptr;
			uptr producer_lo = 0;   // the RSX thread's stack (size 0: none yet, no thread is the producer)
			uptr producer_size = 0;
			std::atomic<bool> usable{false}; // installed, the worker started, and no command fetched by name that vkq does not know

			// The producer's own.
			alignas(64) u64 wlocal = 0;   // the end of what it wrote
			u64 rpos_seen = 0;            // rpos when it last looked (the room it knows of)
			u32 unpublished_draws = 0;    // draws written since the last publish
			u64 queued = 0;               // records queued
			u64 queued_bytes = 0;
			u64 fallback = 0;             // queued commands vkq could not copy (run directly after a drain)
			u64 ring_full = 0;            // times it waited for room
			u64 publishes = 0;

			// Published end (the producer writes, at most every few draws).
			alignas(64) std::atomic<u64> wpos{0};

			// Replayed end (the worker writes, every 32 records).
			alignas(64) std::atomic<u64> rpos{0};

			// The worker's sleep flag.
			alignas(64) std::atomic<bool> sleeping{false};

			// The worker's counts.
			alignas(64) std::atomic<u64> worker_records{0};
			std::atomic<u64> worker_ticks{0};
			std::atomic<u64> worker_batches{0};

			// Any thread's counts.
			alignas(64) std::atomic<u64> direct{0};      // queued commands called directly while vkq is on (another thread)
			std::atomic<u64> drains{0};                  // drains that had to wait
			std::atomic<u64> drain_ticks{0};             // and their time (TSC)

			alignas(64) char tail[1] = {};
		};

		state_t g_state_storage;
		state_t* g_s = &g_state_storage;

		std::unique_ptr<u8[]> g_ring_storage;
		std::mutex g_mutex;
		std::condition_variable g_wake;

		inline bool on_producer()
		{
			const state_t& s = *g_s;
			return stack_pointer() - s.producer_lo < s.producer_size;
		}

		// Which drained command waited, how often (for the log: what keeps the RSX thread waiting for the worker).
		struct drain_site
		{
			void** key = nullptr; // the drained command's real-function slot (g_r_*)
			const char* name = nullptr;
			std::atomic<u64> waits{0};
		};

		constexpr u32 c_drain_sites = 64;
		drain_site g_drain_sites[c_drain_sites];
		u32 g_drain_site_count = 0; // filled by install(), before any wrapper runs

		void add_drain_site(void** key, const char* name)
		{
			for (u32 i = 0; i < g_drain_site_count; i++)
			{
				if (g_drain_sites[i].key == key)
				{
					return;
				}
			}

			if (g_drain_site_count < c_drain_sites)
			{
				g_drain_sites[g_drain_site_count].key = key;
				g_drain_sites[g_drain_site_count].name = name;
				g_drain_site_count++;
			}
		}

		u32 drain_site_of(void** key)
		{
			for (u32 i = 0; i < g_drain_site_count; i++)
			{
				if (g_drain_sites[i].key == key)
				{
					return i;
				}
			}

			return c_drain_sites;
		}

		void wake_worker()
		{
			std::lock_guard lock(g_mutex);
			g_wake.notify_one();
		}

		// What the producer wrote becomes the worker's to record (and the worker is woken if it sleeps). The producer only.
		inline void publish()
		{
			state_t& s = *g_s;
			s.unpublished_draws = 0;

			if (s.wpos.load(std::memory_order_relaxed) != s.wlocal)
			{
				s.publishes++;
				s.wpos.store(s.wlocal, std::memory_order_release);

				if (s.sleeping.load(std::memory_order_relaxed)) [[unlikely]]
				{
					wake_worker();
				}
			}
		}

		// Waits until the worker has recorded up to `target` (a published position). `site` names the command that waits (for the log).
		void drain_to(u64 target, u32 site)
		{
			state_t& s = *g_s;

			if (s.rpos.load(std::memory_order_acquire) >= target)
			{
				return;
			}

			const u64 start = utils::get_tsc();

			if (s.sleeping.load(std::memory_order_seq_cst))
			{
				wake_worker();
			}

			for (u32 spins = 1; s.rpos.load(std::memory_order_acquire) < target; spins++)
			{
				_mm_pause();

				if ((spins & 0xffff) == 0 && s.sleeping.load(std::memory_order_seq_cst))
				{
					wake_worker();
				}
			}

			s.drains.fetch_add(1, std::memory_order_relaxed);
			s.drain_ticks.fetch_add(utils::get_tsc() - start, std::memory_order_relaxed);

			if (site < c_drain_sites)
			{
				g_drain_sites[site].waits.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// Everything queued recorded: on the producer, what it has not published yet too; on another thread, what is published (the
		// producer publishes before anything that could need its records, and other threads only destroy what the GPU is done with).
		void drain_here(u32 site)
		{
			if (on_producer())
			{
				publish();
			}

			drain_to(g_s->wpos.load(std::memory_order_acquire), site);
		}

		// Before a queued command runs directly (vkq off, or another thread): whatever is queued first.
		inline void before_direct()
		{
			state_t& s = *g_s;
			const u64 w = s.wpos.load(std::memory_order_acquire);

			if (s.rpos.load(std::memory_order_acquire) != w || (on_producer() && s.wlocal != w)) [[unlikely]]
			{
				drain_here(c_drain_sites);
			}
		}

		// A queued command called directly: counted only while vkq is on (another thread's), so that a mode without vkq pays nothing for it.
		inline void count_direct()
		{
			if (ps5::rsxfast::on(ps5::rsxfast::vkq)) [[unlikely]]
			{
				g_s->direct.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// Whether a queued command called now is queued: vkq on, usable, and the RSX thread calling.
		inline bool queue_here()
		{
			return on_producer() && ps5::rsxfast::on(ps5::rsxfast::vkq) && g_s->usable.load(std::memory_order_relaxed);
		}

		// Room for `bytes` (a multiple of 16) at the ring's end, contiguous; returns where the record starts. The producer only. The worker's
		// position is read only when the room the producer knew of runs out.
		u8* reserve(u32 bytes)
		{
			state_t& s = *g_s;
			u64 at = s.wlocal & c_ring_mask;
			const u64 need = at + bytes > c_ring_bytes ? (c_ring_bytes - at) + bytes : bytes;

			if (s.wlocal + need - s.rpos_seen > c_ring_bytes) [[unlikely]]
			{
				s.rpos_seen = s.rpos.load(std::memory_order_acquire);

				if (s.wlocal + need - s.rpos_seen > c_ring_bytes)
				{
					s.ring_full++;
					publish();
					wake_worker();

					while (s.wlocal + need - (s.rpos_seen = s.rpos.load(std::memory_order_acquire)) > c_ring_bytes)
					{
						_mm_pause();
					}
				}
			}

			if (at + bytes > c_ring_bytes)
			{
				// The end of the ring is too short: a padding record over it.
				rec* pad = reinterpret_cast<rec*>(s.ring + at);
				pad->size = static_cast<u32>(c_ring_bytes - at);
				pad->code = op_pad;
				pad->flags = 0;
				pad->cb = VK_NULL_HANDLE;
				s.wlocal += pad->size;
				at = 0;
			}

			return s.ring + at;
		}

		// The record at the ring's end is written. Published every 8 draws (m72c; m72b published every record, and the worker, polling the
		// position, took its line away from the producer each time), or when 64 KiB wait.
		inline void commit(u32 bytes, bool draw)
		{
			state_t& s = *g_s;
			s.wlocal += bytes;
			s.queued++;
			s.queued_bytes += bytes;

			if ((draw && ++s.unpublished_draws >= 8) || s.wlocal - s.wpos.load(std::memory_order_relaxed) >= (64u << 10))
			{
				publish();
			}
		}

		constexpr u32 align16(usz n)
		{
			return static_cast<u32>((n + 15) & ~usz{15});
		}

		// A record being written: its header, its arguments `T` and `extra` bytes of copies after them (each taken 16-byte aligned).
		template <typename T>
		struct writer
		{
			u8* base = nullptr;
			u32 size = 0;
			u32 used = 0;

			T* args() const
			{
				return reinterpret_cast<T*>(base + sizeof(rec));
			}

			template <typename E>
			E* take(usz count)
			{
				E* p = reinterpret_cast<E*>(base + used);
				used += align16(sizeof(E) * count);
				return p;
			}

			void done()
			{
				commit(size, false);
			}

			void done_draw()
			{
				commit(size, true);
			}
		};

		template <typename T>
		writer<T> begin_record(op code, VkCommandBuffer cb, usz extra)
		{
			writer<T> w;
			w.size = align16(sizeof(rec) + sizeof(T)) + align16(extra);
			w.base = reserve(w.size);
			w.used = align16(sizeof(rec) + sizeof(T));
			rec* h = reinterpret_cast<rec*>(w.base);
			h->size = w.size;
			h->code = code;
			h->flags = 0;
			h->cb = cb;
			return w;
		}

		// --- The arguments ------------------------------------------------------------------------------------------------------------------

		struct a_draw
		{
			u32 vertex_count, instance_count, first_vertex, first_instance;
		};

		struct a_draw_indexed
		{
			u32 index_count, instance_count, first_index;
			s32 vertex_offset;
			u32 first_instance;
		};

		struct a_draw_multi
		{
			u32 count, instance_count, first_instance;
			VkMultiDrawInfoEXT* info;
		};

		struct a_draw_multi_indexed
		{
			u32 count, instance_count, first_instance;
			s32 vertex_offset;
			bool has_offset;
			VkMultiDrawIndexedInfoEXT* info;
		};

		struct a_bind_pipeline
		{
			VkPipelineBindPoint point;
			VkPipeline pipeline;
		};

		struct a_bind_sets
		{
			VkPipelineBindPoint point;
			VkPipelineLayout layout;
			u32 first, count, dynamic_count;
			VkDescriptorSet* sets;
			u32* offsets;
		};

		struct a_push
		{
			VkPipelineLayout layout;
			VkShaderStageFlags stages;
			u32 offset, size;
			void* values;
		};

		struct a_bind_index
		{
			VkBuffer buffer;
			VkDeviceSize offset;
			VkIndexType type;
		};

		struct a_bind_vertex
		{
			u32 first, count;
			VkBuffer* buffers;
			VkDeviceSize* offsets;
		};

		struct a_viewport
		{
			u32 first, count;
			VkViewport* viewports;
		};

		struct a_scissor
		{
			u32 first, count;
			VkRect2D* rects;
		};

		struct a_stencil
		{
			VkStencilFaceFlags faces;
			u32 value;
		};

		struct a_depth_bias
		{
			float constant, clamp, slope;
		};

		struct a_blend
		{
			float c[4];
		};

		struct a_float
		{
			float v;
		};

		struct a_depth_bounds
		{
			float min, max;
		};

		struct a_begin_pass
		{
			VkRenderPassBeginInfo info; // its pClearValues point behind it
			VkSubpassContents contents;
		};

		struct a_update
		{
			u32 write_count, copy_count;
			VkWriteDescriptorSet* writes; // their arrays point behind them
			VkCopyDescriptorSet* copies;
		};

		struct a_barrier
		{
			VkPipelineStageFlags src, dst;
			VkDependencyFlags dependencies;
			u32 memory_count, buffer_count, image_count;
			VkMemoryBarrier* memory;
			VkBufferMemoryBarrier* buffers;
			VkImageMemoryBarrier* images;
		};

		struct a_clear_attachments
		{
			u32 attachment_count, rect_count;
			VkClearAttachment* attachments;
			VkClearRect* rects;
		};

		struct a_dispatch
		{
			u32 x, y, z;
		};

		// m72e: the copies, clears and queries (m72d waited for the worker before each: about 15 image copies a frame at the rooftop).
		struct a_copy_image
		{
			VkImage src;
			VkImageLayout src_layout;
			VkImage dst;
			VkImageLayout dst_layout;
			u32 count;
			VkImageCopy* regions;
		};

		struct a_buffer_image
		{
			VkBuffer buffer;
			VkImage image;
			VkImageLayout layout;
			u32 count;
			VkBufferImageCopy* regions;
		};

		struct a_copy_buffer
		{
			VkBuffer src, dst;
			u32 count;
			VkBufferCopy* regions;
		};

		struct a_blit
		{
			VkImage src;
			VkImageLayout src_layout;
			VkImage dst;
			VkImageLayout dst_layout;
			u32 count;
			VkFilter filter;
			VkImageBlit* regions;
		};

		struct a_fill
		{
			VkBuffer dst;
			VkDeviceSize offset, size;
			u32 data;
		};

		struct a_update_buffer
		{
			VkBuffer dst;
			VkDeviceSize offset, size;
			void* data;
		};

		struct a_clear_image
		{
			VkImage image;
			VkImageLayout layout;
			union
			{
				VkClearColorValue color;
				VkClearDepthStencilValue depth;
			};
			u32 count;
			VkImageSubresourceRange* ranges;
		};

		struct a_query
		{
			VkQueryPool pool;
			u32 query, count;
			VkQueryControlFlags flags;
		};

		struct a_copy_query
		{
			VkQueryPool pool;
			u32 first, count;
			VkBuffer dst;
			VkDeviceSize offset, stride;
			VkQueryResultFlags flags;
		};

		struct a_test
		{
			u32 value;
			u32 bytes;
			u8* data;
		};

		// selftest(): what the worker saw.
		std::vector<u32>* g_test_log = nullptr;

		// --- The worker -----------------------------------------------------------------------------------------------------------------------

		void replay(const rec& h)
		{
			const u8* const p = reinterpret_cast<const u8*>(&h) + sizeof(rec);

			switch (h.code)
			{
			case op_pad:
				break;
			case op_draw:
			{
				const auto& a = *reinterpret_cast<const a_draw*>(p);
				REAL(vkCmdDraw)(h.cb, a.vertex_count, a.instance_count, a.first_vertex, a.first_instance);
				break;
			}
			case op_draw_indexed:
			{
				const auto& a = *reinterpret_cast<const a_draw_indexed*>(p);
				REAL(vkCmdDrawIndexed)(h.cb, a.index_count, a.instance_count, a.first_index, a.vertex_offset, a.first_instance);
				break;
			}
			case op_draw_multi:
			{
				const auto& a = *reinterpret_cast<const a_draw_multi*>(p);
				REAL(vkCmdDrawMultiEXT)(h.cb, a.count, a.info, a.instance_count, a.first_instance, sizeof(VkMultiDrawInfoEXT));
				break;
			}
			case op_draw_multi_indexed:
			{
				const auto& a = *reinterpret_cast<const a_draw_multi_indexed*>(p);
				REAL(vkCmdDrawMultiIndexedEXT)(h.cb, a.count, a.info, a.instance_count, a.first_instance, sizeof(VkMultiDrawIndexedInfoEXT),
					a.has_offset ? &a.vertex_offset : nullptr);
				break;
			}
			case op_bind_pipeline:
			{
				const auto& a = *reinterpret_cast<const a_bind_pipeline*>(p);
				REAL(vkCmdBindPipeline)(h.cb, a.point, a.pipeline);
				break;
			}
			case op_bind_sets:
			{
				const auto& a = *reinterpret_cast<const a_bind_sets*>(p);
				REAL(vkCmdBindDescriptorSets)(h.cb, a.point, a.layout, a.first, a.count, a.sets, a.dynamic_count, a.offsets);
				break;
			}
			case op_push_constants:
			{
				const auto& a = *reinterpret_cast<const a_push*>(p);
				REAL(vkCmdPushConstants)(h.cb, a.layout, a.stages, a.offset, a.size, a.values);
				break;
			}
			case op_bind_index:
			{
				const auto& a = *reinterpret_cast<const a_bind_index*>(p);
				REAL(vkCmdBindIndexBuffer)(h.cb, a.buffer, a.offset, a.type);
				break;
			}
			case op_bind_vertex:
			{
				const auto& a = *reinterpret_cast<const a_bind_vertex*>(p);
				REAL(vkCmdBindVertexBuffers)(h.cb, a.first, a.count, a.buffers, a.offsets);
				break;
			}
			case op_viewport:
			{
				const auto& a = *reinterpret_cast<const a_viewport*>(p);
				REAL(vkCmdSetViewport)(h.cb, a.first, a.count, a.viewports);
				break;
			}
			case op_scissor:
			{
				const auto& a = *reinterpret_cast<const a_scissor*>(p);
				REAL(vkCmdSetScissor)(h.cb, a.first, a.count, a.rects);
				break;
			}
			case op_stencil_compare:
			{
				const auto& a = *reinterpret_cast<const a_stencil*>(p);
				REAL(vkCmdSetStencilCompareMask)(h.cb, a.faces, a.value);
				break;
			}
			case op_stencil_write:
			{
				const auto& a = *reinterpret_cast<const a_stencil*>(p);
				REAL(vkCmdSetStencilWriteMask)(h.cb, a.faces, a.value);
				break;
			}
			case op_stencil_reference:
			{
				const auto& a = *reinterpret_cast<const a_stencil*>(p);
				REAL(vkCmdSetStencilReference)(h.cb, a.faces, a.value);
				break;
			}
			case op_depth_bias:
			{
				const auto& a = *reinterpret_cast<const a_depth_bias*>(p);
				REAL(vkCmdSetDepthBias)(h.cb, a.constant, a.clamp, a.slope);
				break;
			}
			case op_blend_constants:
			{
				const auto& a = *reinterpret_cast<const a_blend*>(p);
				REAL(vkCmdSetBlendConstants)(h.cb, a.c);
				break;
			}
			case op_line_width:
			{
				REAL(vkCmdSetLineWidth)(h.cb, reinterpret_cast<const a_float*>(p)->v);
				break;
			}
			case op_depth_bounds:
			{
				const auto& a = *reinterpret_cast<const a_depth_bounds*>(p);
				REAL(vkCmdSetDepthBounds)(h.cb, a.min, a.max);
				break;
			}
			case op_begin_pass:
			{
				const auto& a = *reinterpret_cast<const a_begin_pass*>(p);
				REAL(vkCmdBeginRenderPass)(h.cb, &a.info, a.contents);
				break;
			}
			case op_end_pass:
			{
				REAL(vkCmdEndRenderPass)(h.cb);
				break;
			}
			case op_update_sets:
			{
				const auto& a = *reinterpret_cast<const a_update*>(p);
				REAL(vkUpdateDescriptorSets)(reinterpret_cast<VkDevice>(h.cb), a.write_count, a.writes, a.copy_count, a.copies);
				break;
			}
			case op_barrier:
			{
				const auto& a = *reinterpret_cast<const a_barrier*>(p);
				REAL(vkCmdPipelineBarrier)(h.cb, a.src, a.dst, a.dependencies, a.memory_count, a.memory, a.buffer_count, a.buffers, a.image_count, a.images);
				break;
			}
			case op_clear_attachments:
			{
				const auto& a = *reinterpret_cast<const a_clear_attachments*>(p);
				REAL(vkCmdClearAttachments)(h.cb, a.attachment_count, a.attachments, a.rect_count, a.rects);
				break;
			}
			case op_dispatch:
			{
				const auto& a = *reinterpret_cast<const a_dispatch*>(p);
				REAL(vkCmdDispatch)(h.cb, a.x, a.y, a.z);
				break;
			}
			case op_copy_image:
			{
				const auto& a = *reinterpret_cast<const a_copy_image*>(p);
				REAL(vkCmdCopyImage)(h.cb, a.src, a.src_layout, a.dst, a.dst_layout, a.count, a.regions);
				break;
			}
			case op_copy_buffer_to_image:
			{
				const auto& a = *reinterpret_cast<const a_buffer_image*>(p);
				REAL(vkCmdCopyBufferToImage)(h.cb, a.buffer, a.image, a.layout, a.count, a.regions);
				break;
			}
			case op_copy_image_to_buffer:
			{
				const auto& a = *reinterpret_cast<const a_buffer_image*>(p);
				REAL(vkCmdCopyImageToBuffer)(h.cb, a.image, a.layout, a.buffer, a.count, a.regions);
				break;
			}
			case op_copy_buffer:
			{
				const auto& a = *reinterpret_cast<const a_copy_buffer*>(p);
				REAL(vkCmdCopyBuffer)(h.cb, a.src, a.dst, a.count, a.regions);
				break;
			}
			case op_blit_image:
			{
				const auto& a = *reinterpret_cast<const a_blit*>(p);
				REAL(vkCmdBlitImage)(h.cb, a.src, a.src_layout, a.dst, a.dst_layout, a.count, a.regions, a.filter);
				break;
			}
			case op_fill_buffer:
			{
				const auto& a = *reinterpret_cast<const a_fill*>(p);
				REAL(vkCmdFillBuffer)(h.cb, a.dst, a.offset, a.size, a.data);
				break;
			}
			case op_update_buffer:
			{
				const auto& a = *reinterpret_cast<const a_update_buffer*>(p);
				REAL(vkCmdUpdateBuffer)(h.cb, a.dst, a.offset, a.size, a.data);
				break;
			}
			case op_clear_color_image:
			{
				const auto& a = *reinterpret_cast<const a_clear_image*>(p);
				REAL(vkCmdClearColorImage)(h.cb, a.image, a.layout, &a.color, a.count, a.ranges);
				break;
			}
			case op_clear_depth_image:
			{
				const auto& a = *reinterpret_cast<const a_clear_image*>(p);
				REAL(vkCmdClearDepthStencilImage)(h.cb, a.image, a.layout, &a.depth, a.count, a.ranges);
				break;
			}
			case op_begin_query:
			{
				const auto& a = *reinterpret_cast<const a_query*>(p);
				REAL(vkCmdBeginQuery)(h.cb, a.pool, a.query, a.flags);
				break;
			}
			case op_end_query:
			{
				const auto& a = *reinterpret_cast<const a_query*>(p);
				REAL(vkCmdEndQuery)(h.cb, a.pool, a.query);
				break;
			}
			case op_reset_query_pool:
			{
				const auto& a = *reinterpret_cast<const a_query*>(p);
				REAL(vkCmdResetQueryPool)(h.cb, a.pool, a.query, a.count);
				break;
			}
			case op_copy_query_results:
			{
				const auto& a = *reinterpret_cast<const a_copy_query*>(p);
				REAL(vkCmdCopyQueryPoolResults)(h.cb, a.pool, a.first, a.count, a.dst, a.offset, a.stride, a.flags);
				break;
			}
			case op_test:
			{
				const auto& a = *reinterpret_cast<const a_test*>(p);
				u32 sum = a.value;

				for (u32 i = 0; i < a.bytes; i++)
				{
					sum = sum * 31 + a.data[i];
				}

				if (g_test_log)
				{
					g_test_log->push_back(sum);
				}

				break;
			}
			default:
				ps5::log::error("VKQ", "unknown record %u in the ring", h.code);
				break;
			}
		}

		struct worker_body
		{
			static constexpr auto thread_name = "RSX VK Recorder"sv;

			void operator()()
			{
				// m72e: the RSX thread's own priority ("High Priority" with the console's way): a drain waits for this thread, so the scheduler
				// must not leave it waiting behind others.
				thread_ctrl::set_native_priority(1);

				state_t& s = *g_s;
				u64 r = s.rpos.load(std::memory_order_relaxed);
				bool slept = false; // m72f: after a sleep with no work, sleep again without the spin (m72e spun 2 ms after every 200 us timeout)

				while (thread_ctrl::state() != thread_state::aborting)
				{
					u64 w = s.wpos.load(std::memory_order_acquire);

					if (r == w && slept)
					{
						s.sleeping.store(true, std::memory_order_seq_cst);

						if (s.wpos.load(std::memory_order_seq_cst) == r)
						{
							std::unique_lock lock(g_mutex);
							g_wake.wait_for(lock, std::chrono::microseconds(200), [&] { return s.wpos.load(std::memory_order_acquire) != r; });
						}

						s.sleeping.store(false, std::memory_order_relaxed);
						continue;
					}

					if (r == w)
					{
						// Nothing: look again now and then for a while (the producer publishes every few draws), then sleep. The position is read
						// at longer and longer intervals (up to about a microsecond), so that its line stays with the producer. m72e: for 2 ms (m72d's
						// 30 us let it fall asleep between the RSX thread's bursts, and a drain then waited for it to wake: 0.4 ms on average).
						const u64 freq = utils::get_tsc_freq();
						const u64 until = utils::get_tsc() + (freq ? freq / 500 : 3200000); // about 2 ms
						u32 wait = 4;

						while ((w = s.wpos.load(std::memory_order_acquire)) == r && utils::get_tsc() < until)
						{
							for (u32 i = 0; i < wait; i++)
							{
								_mm_pause();
							}

							wait = std::min<u32>(wait * 2, 64);
						}

						if (w == r)
						{
							s.sleeping.store(true, std::memory_order_seq_cst);

							if (s.wpos.load(std::memory_order_seq_cst) == r)
							{
								std::unique_lock lock(g_mutex);
								g_wake.wait_for(lock, std::chrono::microseconds(200), [&] { return s.wpos.load(std::memory_order_acquire) != r; });
							}

							s.sleeping.store(false, std::memory_order_relaxed);
							slept = true;
						}

						continue;
					}

					slept = false;
					const u64 start = utils::get_tsc();
					u32 n = 0;

					while (r != w)
					{
						const rec& h = *reinterpret_cast<const rec*>(s.ring + (r & c_ring_mask));
						replay(h);
						r += h.size;

						if ((++n & 31) == 0)
						{
							s.rpos.store(r, std::memory_order_release);
						}
					}

					s.rpos.store(r, std::memory_order_release);
					s.worker_records.fetch_add(n, std::memory_order_relaxed);
					s.worker_ticks.fetch_add(utils::get_tsc() - start, std::memory_order_relaxed);
					s.worker_batches.fetch_add(1, std::memory_order_relaxed);
				}
			}
		};

		named_thread<worker_body>* g_worker = nullptr;

		void make_ring()
		{
			if (!g_s->ring)
			{
				g_ring_storage = std::make_unique<u8[]>(c_ring_bytes + 64);
				g_s->ring = reinterpret_cast<u8*>((reinterpret_cast<uptr>(g_ring_storage.get()) + 63) & ~uptr{63});
			}
		}

		void start_worker()
		{
			make_ring();

			if (!g_worker)
			{
				// Never destroyed: it sleeps when there is nothing to record, and a later game's renderer uses it again.
				g_worker = new named_thread<worker_body>();
			}
		}

		// --- The queued commands ----------------------------------------------------------------------------------------------------------

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDraw(VkCommandBuffer cb, u32 vertex_count, u32 instance_count, u32 first_vertex, u32 first_instance)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdDraw)(cb, vertex_count, instance_count, first_vertex, first_instance);
			}

			auto w = begin_record<a_draw>(op_draw, cb, 0);
			*w.args() = {vertex_count, instance_count, first_vertex, first_instance};
			w.done_draw();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawIndexed(VkCommandBuffer cb, u32 index_count, u32 instance_count, u32 first_index, s32 vertex_offset, u32 first_instance)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdDrawIndexed)(cb, index_count, instance_count, first_index, vertex_offset, first_instance);
			}

			auto w = begin_record<a_draw_indexed>(op_draw_indexed, cb, 0);
			*w.args() = {index_count, instance_count, first_index, vertex_offset, first_instance};
			w.done_draw();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawMultiEXT(VkCommandBuffer cb, u32 count, const VkMultiDrawInfoEXT* info, u32 instance_count, u32 first_instance, u32 stride)
		{
			if (!queue_here() || sizeof(VkMultiDrawInfoEXT) * count > c_largest_record)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdDrawMultiEXT)(cb, count, info, instance_count, first_instance, stride);
			}

			auto w = begin_record<a_draw_multi>(op_draw_multi, cb, sizeof(VkMultiDrawInfoEXT) * count);
			a_draw_multi& a = *w.args();
			a = {count, instance_count, first_instance, w.template take<VkMultiDrawInfoEXT>(count)};

			for (u32 i = 0; i < count; i++)
			{
				std::memcpy(&a.info[i], reinterpret_cast<const u8*>(info) + static_cast<usz>(stride) * i, sizeof(VkMultiDrawInfoEXT));
			}

			w.done_draw();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDrawMultiIndexedEXT(VkCommandBuffer cb, u32 count, const VkMultiDrawIndexedInfoEXT* info, u32 instance_count,
			u32 first_instance, u32 stride, const s32* vertex_offset)
		{
			if (!queue_here() || sizeof(VkMultiDrawIndexedInfoEXT) * count > c_largest_record)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdDrawMultiIndexedEXT)(cb, count, info, instance_count, first_instance, stride, vertex_offset);
			}

			auto w = begin_record<a_draw_multi_indexed>(op_draw_multi_indexed, cb, sizeof(VkMultiDrawIndexedInfoEXT) * count);
			a_draw_multi_indexed& a = *w.args();
			a = {count, instance_count, first_instance, vertex_offset ? *vertex_offset : 0, vertex_offset != nullptr, w.template take<VkMultiDrawIndexedInfoEXT>(count)};

			for (u32 i = 0; i < count; i++)
			{
				std::memcpy(&a.info[i], reinterpret_cast<const u8*>(info) + static_cast<usz>(stride) * i, sizeof(VkMultiDrawIndexedInfoEXT));
			}

			w.done_draw();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipeline pipeline)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdBindPipeline)(cb, point, pipeline);
			}

			auto w = begin_record<a_bind_pipeline>(op_bind_pipeline, cb, 0);
			*w.args() = {point, pipeline};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint point, VkPipelineLayout layout, u32 first,
			u32 count, const VkDescriptorSet* sets, u32 dynamic_count, const u32* offsets)
		{
			if (!queue_here() || count > 64 || dynamic_count > 1024)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdBindDescriptorSets)(cb, point, layout, first, count, sets, dynamic_count, offsets);
			}

			auto w = begin_record<a_bind_sets>(op_bind_sets, cb, align16(sizeof(VkDescriptorSet) * count) + align16(sizeof(u32) * dynamic_count));
			a_bind_sets& a = *w.args();
			a = {point, layout, first, count, dynamic_count, w.template take<VkDescriptorSet>(count), nullptr};
			a.offsets = dynamic_count ? w.template take<u32>(dynamic_count) : nullptr;
			std::memcpy(a.sets, sets, sizeof(VkDescriptorSet) * count);

			if (dynamic_count)
			{
				std::memcpy(a.offsets, offsets, sizeof(u32) * dynamic_count);
			}

			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags stages, u32 offset, u32 size, const void* values)
		{
			if (!queue_here() || size > 4096)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdPushConstants)(cb, layout, stages, offset, size, values);
			}

			auto w = begin_record<a_push>(op_push_constants, cb, size);
			a_push& a = *w.args();
			a = {layout, stages, offset, size, w.template take<u8>(size)};
			std::memcpy(a.values, values, size);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdBindIndexBuffer)(cb, buffer, offset, type);
			}

			auto w = begin_record<a_bind_index>(op_bind_index, cb, 0);
			*w.args() = {buffer, offset, type};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBindVertexBuffers(VkCommandBuffer cb, u32 first, u32 count, const VkBuffer* buffers, const VkDeviceSize* offsets)
		{
			if (!queue_here() || count > 64)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdBindVertexBuffers)(cb, first, count, buffers, offsets);
			}

			auto w = begin_record<a_bind_vertex>(op_bind_vertex, cb, align16(sizeof(VkBuffer) * count) + align16(sizeof(VkDeviceSize) * count));
			a_bind_vertex& a = *w.args();
			a = {first, count, w.template take<VkBuffer>(count), nullptr};
			a.offsets = w.template take<VkDeviceSize>(count);
			std::memcpy(a.buffers, buffers, sizeof(VkBuffer) * count);
			std::memcpy(a.offsets, offsets, sizeof(VkDeviceSize) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdSetViewport(VkCommandBuffer cb, u32 first, u32 count, const VkViewport* viewports)
		{
			if (!queue_here() || count > 64)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdSetViewport)(cb, first, count, viewports);
			}

			auto w = begin_record<a_viewport>(op_viewport, cb, sizeof(VkViewport) * count);
			a_viewport& a = *w.args();
			a = {first, count, w.template take<VkViewport>(count)};
			std::memcpy(a.viewports, viewports, sizeof(VkViewport) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdSetScissor(VkCommandBuffer cb, u32 first, u32 count, const VkRect2D* rects)
		{
			if (!queue_here() || count > 64)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdSetScissor)(cb, first, count, rects);
			}

			auto w = begin_record<a_scissor>(op_scissor, cb, sizeof(VkRect2D) * count);
			a_scissor& a = *w.args();
			a = {first, count, w.template take<VkRect2D>(count)};
			std::memcpy(a.rects, rects, sizeof(VkRect2D) * count);
			w.done();
		}

		template <op Code, void** Real>
		VKAPI_ATTR void VKAPI_CALL w_stencil(VkCommandBuffer cb, VkStencilFaceFlags faces, u32 value)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return reinterpret_cast<PFN_vkCmdSetStencilReference>(*Real)(cb, faces, value);
			}

			auto w = begin_record<a_stencil>(Code, cb, 0);
			*w.args() = {faces, value};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdSetDepthBias(VkCommandBuffer cb, float constant, float clamp, float slope)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdSetDepthBias)(cb, constant, clamp, slope);
			}

			auto w = begin_record<a_depth_bias>(op_depth_bias, cb, 0);
			*w.args() = {constant, clamp, slope};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdSetBlendConstants(VkCommandBuffer cb, const float constants[4])
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdSetBlendConstants)(cb, constants);
			}

			auto w = begin_record<a_blend>(op_blend_constants, cb, 0);
			std::memcpy(w.args()->c, constants, sizeof(float) * 4);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdSetLineWidth(VkCommandBuffer cb, float width)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdSetLineWidth)(cb, width);
			}

			auto w = begin_record<a_float>(op_line_width, cb, 0);
			w.args()->v = width;
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdSetDepthBounds(VkCommandBuffer cb, float min, float max)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdSetDepthBounds)(cb, min, max);
			}

			auto w = begin_record<a_depth_bounds>(op_depth_bounds, cb, 0);
			*w.args() = {min, max};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* info, VkSubpassContents contents)
		{
			if (!queue_here() || info->pNext || info->clearValueCount > 64)
			{
				queue_here() ? void(g_s->fallback++) : count_direct();
				before_direct();
				return REAL(vkCmdBeginRenderPass)(cb, info, contents);
			}

			auto w = begin_record<a_begin_pass>(op_begin_pass, cb, sizeof(VkClearValue) * info->clearValueCount);
			a_begin_pass& a = *w.args();
			a.info = *info;
			a.contents = contents;

			if (info->clearValueCount)
			{
				VkClearValue* clear = w.template take<VkClearValue>(info->clearValueCount);
				std::memcpy(clear, info->pClearValues, sizeof(VkClearValue) * info->clearValueCount);
				a.info.pClearValues = clear;
			}
			else
			{
				a.info.pClearValues = nullptr;
			}

			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdEndRenderPass(VkCommandBuffer cb)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdEndRenderPass)(cb);
			}

			auto w = begin_record<a_float>(op_end_pass, cb, 0);
			w.done();
		}

		// m72d: the commands that kept the RSX thread waiting most in m72c's drains (at the inFamous rooftop, of about 170 drains a frame:
		// pipeline barriers 145, attachment clears 13, dispatches 2), queued like the per-draw ones.
		VKAPI_ATTR void VKAPI_CALL w_vkCmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags dependencies,
			u32 memory_count, const VkMemoryBarrier* memory, u32 buffer_count, const VkBufferMemoryBarrier* buffers, u32 image_count, const VkImageMemoryBarrier* images)
		{
			bool copyable = queue_here() && memory_count <= 64 && buffer_count <= 256 && image_count <= 256;

			for (u32 i = 0; copyable && i < memory_count; i++)
			{
				copyable = !memory[i].pNext;
			}

			for (u32 i = 0; copyable && i < buffer_count; i++)
			{
				copyable = !buffers[i].pNext;
			}

			for (u32 i = 0; copyable && i < image_count; i++)
			{
				copyable = !images[i].pNext;
			}

			if (!copyable)
			{
				queue_here() ? void(g_s->fallback++) : count_direct();
				before_direct();
				return REAL(vkCmdPipelineBarrier)(cb, src, dst, dependencies, memory_count, memory, buffer_count, buffers, image_count, images);
			}

			auto w = begin_record<a_barrier>(op_barrier, cb, align16(sizeof(VkMemoryBarrier) * memory_count) + align16(sizeof(VkBufferMemoryBarrier) * buffer_count) +
				align16(sizeof(VkImageMemoryBarrier) * image_count));
			a_barrier& a = *w.args();
			a = {src, dst, dependencies, memory_count, buffer_count, image_count, nullptr, nullptr, nullptr};

			if (memory_count)
			{
				a.memory = w.template take<VkMemoryBarrier>(memory_count);
				std::memcpy(a.memory, memory, sizeof(VkMemoryBarrier) * memory_count);
			}

			if (buffer_count)
			{
				a.buffers = w.template take<VkBufferMemoryBarrier>(buffer_count);
				std::memcpy(a.buffers, buffers, sizeof(VkBufferMemoryBarrier) * buffer_count);
			}

			if (image_count)
			{
				a.images = w.template take<VkImageMemoryBarrier>(image_count);
				std::memcpy(a.images, images, sizeof(VkImageMemoryBarrier) * image_count);
			}

			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdClearAttachments(VkCommandBuffer cb, u32 attachment_count, const VkClearAttachment* attachments, u32 rect_count, const VkClearRect* rects)
		{
			if (!queue_here() || attachment_count > 64 || rect_count > 256)
			{
				count_direct();
				before_direct();
				return REAL(vkCmdClearAttachments)(cb, attachment_count, attachments, rect_count, rects);
			}

			auto w = begin_record<a_clear_attachments>(op_clear_attachments, cb, align16(sizeof(VkClearAttachment) * attachment_count) + align16(sizeof(VkClearRect) * rect_count));
			a_clear_attachments& a = *w.args();
			a = {attachment_count, rect_count, w.template take<VkClearAttachment>(attachment_count), nullptr};
			a.rects = w.template take<VkClearRect>(rect_count);
			std::memcpy(a.attachments, attachments, sizeof(VkClearAttachment) * attachment_count);
			std::memcpy(a.rects, rects, sizeof(VkClearRect) * rect_count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdDispatch(VkCommandBuffer cb, u32 x, u32 y, u32 z)
		{
			if (!queue_here())
			{
				count_direct();
				before_direct();
				return REAL(vkCmdDispatch)(cb, x, y, z);
			}

			auto w = begin_record<a_dispatch>(op_dispatch, cb, 0);
			*w.args() = {x, y, z};
			w.done();
		}

		// m72e: copies, clears and queries. A direct call (vkq off, another thread, too many regions) waits for the queue first.
#define PS5_VKQ_DIRECT_IF(cond, Name, ...) \
			if (!queue_here() || (cond)) \
			{ \
				count_direct(); \
				before_direct(); \
				return REAL(Name)(__VA_ARGS__); \
			}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout, u32 count, const VkImageCopy* regions)
		{
			PS5_VKQ_DIRECT_IF(count > 256, vkCmdCopyImage, cb, src, src_layout, dst, dst_layout, count, regions)
			auto w = begin_record<a_copy_image>(op_copy_image, cb, sizeof(VkImageCopy) * count);
			a_copy_image& a = *w.args();
			a = {src, src_layout, dst, dst_layout, count, w.template take<VkImageCopy>(count)};
			std::memcpy(a.regions, regions, sizeof(VkImageCopy) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout layout, u32 count, const VkBufferImageCopy* regions)
		{
			PS5_VKQ_DIRECT_IF(count > 256, vkCmdCopyBufferToImage, cb, src, dst, layout, count, regions)
			auto w = begin_record<a_buffer_image>(op_copy_buffer_to_image, cb, sizeof(VkBufferImageCopy) * count);
			a_buffer_image& a = *w.args();
			a = {src, dst, layout, count, w.template take<VkBufferImageCopy>(count)};
			std::memcpy(a.regions, regions, sizeof(VkBufferImageCopy) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src, VkImageLayout layout, VkBuffer dst, u32 count, const VkBufferImageCopy* regions)
		{
			PS5_VKQ_DIRECT_IF(count > 256, vkCmdCopyImageToBuffer, cb, src, layout, dst, count, regions)
			auto w = begin_record<a_buffer_image>(op_copy_image_to_buffer, cb, sizeof(VkBufferImageCopy) * count);
			a_buffer_image& a = *w.args();
			a = {dst, src, layout, count, w.template take<VkBufferImageCopy>(count)};
			std::memcpy(a.regions, regions, sizeof(VkBufferImageCopy) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyBuffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, u32 count, const VkBufferCopy* regions)
		{
			PS5_VKQ_DIRECT_IF(count > 1024, vkCmdCopyBuffer, cb, src, dst, count, regions)
			auto w = begin_record<a_copy_buffer>(op_copy_buffer, cb, sizeof(VkBufferCopy) * count);
			a_copy_buffer& a = *w.args();
			a = {src, dst, count, w.template take<VkBufferCopy>(count)};
			std::memcpy(a.regions, regions, sizeof(VkBufferCopy) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBlitImage(VkCommandBuffer cb, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout, u32 count,
			const VkImageBlit* regions, VkFilter filter)
		{
			PS5_VKQ_DIRECT_IF(count > 256, vkCmdBlitImage, cb, src, src_layout, dst, dst_layout, count, regions, filter)
			auto w = begin_record<a_blit>(op_blit_image, cb, sizeof(VkImageBlit) * count);
			a_blit& a = *w.args();
			a = {src, src_layout, dst, dst_layout, count, filter, w.template take<VkImageBlit>(count)};
			std::memcpy(a.regions, regions, sizeof(VkImageBlit) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdFillBuffer(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize offset, VkDeviceSize size, u32 data)
		{
			PS5_VKQ_DIRECT_IF(false, vkCmdFillBuffer, cb, dst, offset, size, data)
			auto w = begin_record<a_fill>(op_fill_buffer, cb, 0);
			*w.args() = {dst, offset, size, data};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdUpdateBuffer(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize offset, VkDeviceSize size, const void* data)
		{
			PS5_VKQ_DIRECT_IF(size > 16384, vkCmdUpdateBuffer, cb, dst, offset, size, data)
			auto w = begin_record<a_update_buffer>(op_update_buffer, cb, static_cast<usz>(size));
			a_update_buffer& a = *w.args();
			a = {dst, offset, size, w.template take<u8>(static_cast<usz>(size))};
			std::memcpy(a.data, data, static_cast<usz>(size));
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdClearColorImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearColorValue* color, u32 count,
			const VkImageSubresourceRange* ranges)
		{
			PS5_VKQ_DIRECT_IF(count > 256, vkCmdClearColorImage, cb, image, layout, color, count, ranges)
			auto w = begin_record<a_clear_image>(op_clear_color_image, cb, sizeof(VkImageSubresourceRange) * count);
			a_clear_image& a = *w.args();
			a.image = image;
			a.layout = layout;
			a.color = *color;
			a.count = count;
			a.ranges = w.template take<VkImageSubresourceRange>(count);
			std::memcpy(a.ranges, ranges, sizeof(VkImageSubresourceRange) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdClearDepthStencilImage(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value,
			u32 count, const VkImageSubresourceRange* ranges)
		{
			PS5_VKQ_DIRECT_IF(count > 256, vkCmdClearDepthStencilImage, cb, image, layout, value, count, ranges)
			auto w = begin_record<a_clear_image>(op_clear_depth_image, cb, sizeof(VkImageSubresourceRange) * count);
			a_clear_image& a = *w.args();
			a.image = image;
			a.layout = layout;
			a.depth = *value;
			a.count = count;
			a.ranges = w.template take<VkImageSubresourceRange>(count);
			std::memcpy(a.ranges, ranges, sizeof(VkImageSubresourceRange) * count);
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdBeginQuery(VkCommandBuffer cb, VkQueryPool pool, u32 query, VkQueryControlFlags flags)
		{
			PS5_VKQ_DIRECT_IF(false, vkCmdBeginQuery, cb, pool, query, flags)
			auto w = begin_record<a_query>(op_begin_query, cb, 0);
			*w.args() = {pool, query, 0, flags};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdEndQuery(VkCommandBuffer cb, VkQueryPool pool, u32 query)
		{
			PS5_VKQ_DIRECT_IF(false, vkCmdEndQuery, cb, pool, query)
			auto w = begin_record<a_query>(op_end_query, cb, 0);
			*w.args() = {pool, query, 0, 0};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdResetQueryPool(VkCommandBuffer cb, VkQueryPool pool, u32 first, u32 count)
		{
			PS5_VKQ_DIRECT_IF(false, vkCmdResetQueryPool, cb, pool, first, count)
			auto w = begin_record<a_query>(op_reset_query_pool, cb, 0);
			*w.args() = {pool, first, count, 0};
			w.done();
		}

		VKAPI_ATTR void VKAPI_CALL w_vkCmdCopyQueryPoolResults(VkCommandBuffer cb, VkQueryPool pool, u32 first, u32 count, VkBuffer dst, VkDeviceSize offset,
			VkDeviceSize stride, VkQueryResultFlags flags)
		{
			PS5_VKQ_DIRECT_IF(false, vkCmdCopyQueryPoolResults, cb, pool, first, count, dst, offset, stride, flags)
			auto w = begin_record<a_copy_query>(op_copy_query_results, cb, 0);
			*w.args() = {pool, first, count, dst, offset, stride, flags};
			w.done();
		}

#undef PS5_VKQ_DIRECT_IF

		// The array a descriptor write points to, by type: images, buffers or texel buffer views (0: a kind vkq does not copy).
		usz write_array_bytes(const VkWriteDescriptorSet& wr, int& kind)
		{
			switch (wr.descriptorType)
			{
			case VK_DESCRIPTOR_TYPE_SAMPLER:
			case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
			case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
			case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
			case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
				kind = 1;
				return sizeof(VkDescriptorImageInfo) * wr.descriptorCount;
			case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
			case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
			case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
			case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
				kind = 2;
				return sizeof(VkDescriptorBufferInfo) * wr.descriptorCount;
			case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
			case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
				kind = 3;
				return sizeof(VkBufferView) * wr.descriptorCount;
			default:
				kind = 0;
				return 0;
			}
		}

		VKAPI_ATTR void VKAPI_CALL w_vkUpdateDescriptorSets(VkDevice device, u32 write_count, const VkWriteDescriptorSet* writes, u32 copy_count, const VkCopyDescriptorSet* copies)
		{
			bool copyable = queue_here() && write_count <= 256 && copy_count <= 256;
			usz extra = align16(sizeof(VkWriteDescriptorSet) * write_count) + align16(sizeof(VkCopyDescriptorSet) * copy_count);

			for (u32 i = 0; copyable && i < write_count; i++)
			{
				int kind = 0;
				const usz bytes = write_array_bytes(writes[i], kind);
				copyable = kind != 0 && !writes[i].pNext;
				extra += align16(bytes);
			}

			for (u32 i = 0; copyable && i < copy_count; i++)
			{
				copyable = !copies[i].pNext;
			}

			if (!copyable || extra > c_largest_record)
			{
				queue_here() ? void(g_s->fallback++) : count_direct();
				before_direct();
				return REAL(vkUpdateDescriptorSets)(device, write_count, writes, copy_count, copies);
			}

			// The device rides in the header's command buffer field.
			auto w = begin_record<a_update>(op_update_sets, reinterpret_cast<VkCommandBuffer>(device), extra);
			a_update& a = *w.args();
			a = {write_count, copy_count, write_count ? w.template take<VkWriteDescriptorSet>(write_count) : nullptr, nullptr};
			a.copies = copy_count ? w.template take<VkCopyDescriptorSet>(copy_count) : nullptr;

			for (u32 i = 0; i < write_count; i++)
			{
				VkWriteDescriptorSet& wr = a.writes[i];
				wr = writes[i];
				int kind = 0;
				const usz bytes = write_array_bytes(wr, kind);
				wr.pImageInfo = nullptr;
				wr.pBufferInfo = nullptr;
				wr.pTexelBufferView = nullptr;

				switch (kind)
				{
				case 1:
				{
					auto* dst = w.template take<VkDescriptorImageInfo>(wr.descriptorCount);
					std::memcpy(dst, writes[i].pImageInfo, bytes);
					wr.pImageInfo = dst;
					break;
				}
				case 2:
				{
					auto* dst = w.template take<VkDescriptorBufferInfo>(wr.descriptorCount);
					std::memcpy(dst, writes[i].pBufferInfo, bytes);
					wr.pBufferInfo = dst;
					break;
				}
				default:
				{
					auto* dst = w.template take<VkBufferView>(wr.descriptorCount);
					std::memcpy(dst, writes[i].pTexelBufferView, bytes);
					wr.pTexelBufferView = dst;
					break;
				}
				}
			}

			if (copy_count)
			{
				std::memcpy(a.copies, copies, sizeof(VkCopyDescriptorSet) * copy_count);
			}

			w.done();
		}

		// --- The drained commands ---------------------------------------------------------------------------------------------------------

		template <void** Real, typename F>
		struct drained;

		template <void** Real, typename R, typename... A>
		struct drained<Real, R (*)(A...)>
		{
			static R VKAPI_CALL call(A... a)
			{
				static const u32 site = drain_site_of(Real);
				drain_here(site);
				return reinterpret_cast<R (*)(A...)>(*Real)(a...);
			}
		};

#define PS5_VKQ_DRAINED(Name) reinterpret_cast<void*>(&drained<&g_r_##Name, PFN_##Name>::call)

		// --- The table ------------------------------------------------------------------------------------------------------------------------

		struct wrap_entry
		{
			const char* name;
			void* wrapper;
			void** real;
			bool by_name; // fetched with vkGetDeviceProcAddr, not linked against (no slot)
		};

		VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL w_vkGetDeviceProcAddr(VkDevice device, const char* name);

#define PS5_VKQ_SLOT(Name, Wrapper) {#Name, reinterpret_cast<void*>(Wrapper), &g_r_##Name, false}
#define PS5_VKQ_NAMED(Name, Wrapper) {#Name, reinterpret_cast<void*>(Wrapper), &g_r_##Name, true}

		const std::vector<wrap_entry>& table()
		{
			static const std::vector<wrap_entry> t = {
				// Queued.
				PS5_VKQ_SLOT(vkCmdDraw, &w_vkCmdDraw),
				PS5_VKQ_SLOT(vkCmdDrawIndexed, &w_vkCmdDrawIndexed),
				PS5_VKQ_NAMED(vkCmdDrawMultiEXT, &w_vkCmdDrawMultiEXT),
				PS5_VKQ_NAMED(vkCmdDrawMultiIndexedEXT, &w_vkCmdDrawMultiIndexedEXT),
				PS5_VKQ_SLOT(vkCmdBindPipeline, &w_vkCmdBindPipeline),
				PS5_VKQ_SLOT(vkCmdBindDescriptorSets, &w_vkCmdBindDescriptorSets),
				PS5_VKQ_SLOT(vkCmdPushConstants, &w_vkCmdPushConstants),
				PS5_VKQ_SLOT(vkCmdBindIndexBuffer, &w_vkCmdBindIndexBuffer),
				PS5_VKQ_SLOT(vkCmdBindVertexBuffers, &w_vkCmdBindVertexBuffers),
				PS5_VKQ_SLOT(vkCmdSetViewport, &w_vkCmdSetViewport),
				PS5_VKQ_SLOT(vkCmdSetScissor, &w_vkCmdSetScissor),
				PS5_VKQ_SLOT(vkCmdSetStencilCompareMask, (&w_stencil<op_stencil_compare, &g_r_vkCmdSetStencilCompareMask>)),
				PS5_VKQ_SLOT(vkCmdSetStencilWriteMask, (&w_stencil<op_stencil_write, &g_r_vkCmdSetStencilWriteMask>)),
				PS5_VKQ_SLOT(vkCmdSetStencilReference, (&w_stencil<op_stencil_reference, &g_r_vkCmdSetStencilReference>)),
				PS5_VKQ_SLOT(vkCmdSetDepthBias, &w_vkCmdSetDepthBias),
				PS5_VKQ_SLOT(vkCmdSetBlendConstants, &w_vkCmdSetBlendConstants),
				PS5_VKQ_SLOT(vkCmdSetLineWidth, &w_vkCmdSetLineWidth),
				PS5_VKQ_SLOT(vkCmdSetDepthBounds, &w_vkCmdSetDepthBounds),
				PS5_VKQ_SLOT(vkCmdBeginRenderPass, &w_vkCmdBeginRenderPass),
				PS5_VKQ_SLOT(vkCmdEndRenderPass, &w_vkCmdEndRenderPass),
				PS5_VKQ_SLOT(vkUpdateDescriptorSets, &w_vkUpdateDescriptorSets),

				// The extensions' commands, handed out by name.
				PS5_VKQ_SLOT(vkGetDeviceProcAddr, &w_vkGetDeviceProcAddr),

				// Drained: the other commands recorded into a command buffer.
				PS5_VKQ_SLOT(vkCmdBeginQuery, &w_vkCmdBeginQuery),
				PS5_VKQ_SLOT(vkCmdBlitImage, &w_vkCmdBlitImage),
				PS5_VKQ_SLOT(vkCmdClearAttachments, &w_vkCmdClearAttachments),
				PS5_VKQ_SLOT(vkCmdClearColorImage, &w_vkCmdClearColorImage),
				PS5_VKQ_SLOT(vkCmdClearDepthStencilImage, &w_vkCmdClearDepthStencilImage),
				PS5_VKQ_SLOT(vkCmdCopyBuffer, &w_vkCmdCopyBuffer),
				PS5_VKQ_SLOT(vkCmdCopyBufferToImage, &w_vkCmdCopyBufferToImage),
				PS5_VKQ_SLOT(vkCmdCopyImage, &w_vkCmdCopyImage),
				PS5_VKQ_SLOT(vkCmdCopyImageToBuffer, &w_vkCmdCopyImageToBuffer),
				PS5_VKQ_SLOT(vkCmdCopyQueryPoolResults, &w_vkCmdCopyQueryPoolResults),
				PS5_VKQ_SLOT(vkCmdDispatch, &w_vkCmdDispatch),
				PS5_VKQ_SLOT(vkCmdEndQuery, &w_vkCmdEndQuery),
				PS5_VKQ_SLOT(vkCmdFillBuffer, &w_vkCmdFillBuffer),
				PS5_VKQ_SLOT(vkCmdPipelineBarrier, &w_vkCmdPipelineBarrier),
				PS5_VKQ_SLOT(vkCmdResetQueryPool, &w_vkCmdResetQueryPool),
				PS5_VKQ_SLOT(vkCmdSetEvent, PS5_VKQ_DRAINED(vkCmdSetEvent)),
				PS5_VKQ_SLOT(vkCmdUpdateBuffer, &w_vkCmdUpdateBuffer),
				PS5_VKQ_SLOT(vkCmdWaitEvents, PS5_VKQ_DRAINED(vkCmdWaitEvents)),
				PS5_VKQ_NAMED(vkCmdBeginConditionalRenderingEXT, PS5_VKQ_DRAINED(vkCmdBeginConditionalRenderingEXT)),
				PS5_VKQ_NAMED(vkCmdEndConditionalRenderingEXT, PS5_VKQ_DRAINED(vkCmdEndConditionalRenderingEXT)),
				PS5_VKQ_NAMED(vkCmdInsertDebugUtilsLabelEXT, PS5_VKQ_DRAINED(vkCmdInsertDebugUtilsLabelEXT)),
				PS5_VKQ_NAMED(vkCmdSetEvent2KHR, PS5_VKQ_DRAINED(vkCmdSetEvent2KHR)),
				PS5_VKQ_NAMED(vkCmdWaitEvents2KHR, PS5_VKQ_DRAINED(vkCmdWaitEvents2KHR)),
				PS5_VKQ_NAMED(vkCmdPipelineBarrier2KHR, PS5_VKQ_DRAINED(vkCmdPipelineBarrier2KHR)),

				// Drained: what ends, submits, resets or frees a command buffer, or destroys or frees what a queued command may name.
				PS5_VKQ_SLOT(vkBeginCommandBuffer, PS5_VKQ_DRAINED(vkBeginCommandBuffer)),
				PS5_VKQ_SLOT(vkEndCommandBuffer, PS5_VKQ_DRAINED(vkEndCommandBuffer)),
				PS5_VKQ_SLOT(vkResetCommandBuffer, PS5_VKQ_DRAINED(vkResetCommandBuffer)),
				PS5_VKQ_SLOT(vkAllocateCommandBuffers, PS5_VKQ_DRAINED(vkAllocateCommandBuffers)),
				PS5_VKQ_SLOT(vkFreeCommandBuffers, PS5_VKQ_DRAINED(vkFreeCommandBuffers)),
				PS5_VKQ_SLOT(vkDestroyCommandPool, PS5_VKQ_DRAINED(vkDestroyCommandPool)),
				PS5_VKQ_SLOT(vkQueueSubmit, PS5_VKQ_DRAINED(vkQueueSubmit)),
				PS5_VKQ_SLOT(vkDeviceWaitIdle, PS5_VKQ_DRAINED(vkDeviceWaitIdle)),
				PS5_VKQ_SLOT(vkFreeDescriptorSets, PS5_VKQ_DRAINED(vkFreeDescriptorSets)),
				PS5_VKQ_SLOT(vkResetDescriptorPool, PS5_VKQ_DRAINED(vkResetDescriptorPool)),
				PS5_VKQ_SLOT(vkFreeMemory, PS5_VKQ_DRAINED(vkFreeMemory)),
				PS5_VKQ_SLOT(vkDestroyBuffer, PS5_VKQ_DRAINED(vkDestroyBuffer)),
				PS5_VKQ_SLOT(vkDestroyBufferView, PS5_VKQ_DRAINED(vkDestroyBufferView)),
				PS5_VKQ_SLOT(vkDestroyDescriptorPool, PS5_VKQ_DRAINED(vkDestroyDescriptorPool)),
				PS5_VKQ_SLOT(vkDestroyDescriptorSetLayout, PS5_VKQ_DRAINED(vkDestroyDescriptorSetLayout)),
				PS5_VKQ_SLOT(vkDestroyDevice, PS5_VKQ_DRAINED(vkDestroyDevice)),
				PS5_VKQ_SLOT(vkDestroyEvent, PS5_VKQ_DRAINED(vkDestroyEvent)),
				PS5_VKQ_SLOT(vkDestroyFramebuffer, PS5_VKQ_DRAINED(vkDestroyFramebuffer)),
				PS5_VKQ_SLOT(vkDestroyImage, PS5_VKQ_DRAINED(vkDestroyImage)),
				PS5_VKQ_SLOT(vkDestroyImageView, PS5_VKQ_DRAINED(vkDestroyImageView)),
				PS5_VKQ_SLOT(vkDestroyPipeline, PS5_VKQ_DRAINED(vkDestroyPipeline)),
				PS5_VKQ_SLOT(vkDestroyPipelineCache, PS5_VKQ_DRAINED(vkDestroyPipelineCache)),
				PS5_VKQ_SLOT(vkDestroyPipelineLayout, PS5_VKQ_DRAINED(vkDestroyPipelineLayout)),
				PS5_VKQ_SLOT(vkDestroyQueryPool, PS5_VKQ_DRAINED(vkDestroyQueryPool)),
				PS5_VKQ_SLOT(vkDestroyRenderPass, PS5_VKQ_DRAINED(vkDestroyRenderPass)),
				PS5_VKQ_SLOT(vkDestroySampler, PS5_VKQ_DRAINED(vkDestroySampler)),
				PS5_VKQ_SLOT(vkDestroyShaderModule, PS5_VKQ_DRAINED(vkDestroyShaderModule)),
			};

			return t;
		}

		// The commands RPCS3 fetches by name: their wrappers (the driver's own kept to call through). A command buffer command vkq does not
		// know is handed out as it is, and vkq stays off from then on (calling it while records wait would race with the worker).
		bool g_unknown_fetched = false;

		VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL w_vkGetDeviceProcAddr(VkDevice device, const char* name)
		{
			const PFN_vkVoidFunction found = REAL(vkGetDeviceProcAddr)(device, name);

			if (!found || !name)
			{
				return found;
			}

			for (const wrap_entry& e : table())
			{
				if (std::strcmp(e.name, name) == 0 && e.wrapper != reinterpret_cast<void*>(&w_vkGetDeviceProcAddr))
				{
					if (reinterpret_cast<void*>(found) != e.wrapper)
					{
						*e.real = reinterpret_cast<void*>(found);
					}

					return reinterpret_cast<PFN_vkVoidFunction>(e.wrapper);
				}
			}

			if (std::strncmp(name, "vkCmd", 5) == 0 && !g_unknown_fetched)
			{
				g_unknown_fetched = true;
				g_s->usable.store(false, std::memory_order_relaxed);
				ps5::log::warning("VKQ", "RPCS3 fetched %s, a command vkq does not wrap: vkq stays off (its records could race with it)", name);
			}

			return found;
		}
	}

	namespace
	{
		bool g_wanted = false;
	}

	void set_wanted(bool wanted)
	{
		g_wanted = wanted;
	}

	void install(VkInstance instance)
	{
		if (!instance || !g_wanted)
		{
			return;
		}

		if (ps5::gpuprof::wanted())
		{
			ps5::log::info("VKQ", "the GPU profile wraps the Vulkan commands: vkq is not installed (RSX Fast Paths \"vkq\" does nothing in this run)");
			return;
		}

		unsigned wrapped = 0;

		for (const wrap_entry& e : table())
		{
			add_drain_site(e.real, e.name); // named for the log (only the drained commands ever wait)

			if (e.by_name)
			{
				continue; // handed out by w_vkGetDeviceProcAddr
			}

			const int index = ps5::vk_loader::find(e.name);

			if (index < 0)
			{
				continue;
			}

			void* const current = ps5::vk_loader::current(static_cast<unsigned>(index));

			if (!current || current == e.wrapper)
			{
				continue;
			}

			*e.real = current;
			ps5::vk_loader::set(static_cast<unsigned>(index), e.wrapper);
			wrapped++;
		}

		g_installed = true;
		ps5::log::info("VKQ", "vkq wraps %u Vulkan commands in their slots (and the multi-draw, synchronization2, conditional rendering and debug label "
			"commands RPCS3 fetches by name): with \"vkq\" in RSX Fast Paths the RSX thread's per-draw commands are recorded by a worker thread", wrapped);
	}

	void set_producer_thread()
	{
		if (!g_installed)
		{
			return;
		}

		drain();

		uptr lo = 0, size = 0;

		if (!own_stack(lo, size))
		{
			g_s->usable.store(false, std::memory_order_release);
			g_s->producer_size = 0;
			ps5::log::error("VKQ", "the threads library does not tell the RSX thread's stack: vkq stays off");
			return;
		}

		start_worker();
		g_s->producer_size = 0;
		std::atomic_thread_fence(std::memory_order_seq_cst);
		g_s->producer_lo = lo;
		g_s->producer_size = size;
		g_s->usable.store(!g_unknown_fetched, std::memory_order_release);
		ps5::log::info("VKQ", "the RSX thread (stack 0x%llx, %llu KiB) queues its per-draw commands while \"vkq\" is on; the worker \"RSX VK Recorder\" records them",
			static_cast<unsigned long long>(lo), static_cast<unsigned long long>(size >> 10));
	}

	void drain()
	{
		drain_here(c_drain_sites);
	}

	bool installed()
	{
		return g_installed && !g_unknown_fetched;
	}

	std::string stats_text()
	{
		const state_t& st = *g_s;
		using ull = unsigned long long;
		const double ms = 1000.0 / static_cast<double>(utils::get_tsc_freq() ? utils::get_tsc_freq() : 1);
		std::string text = fmt::format("vkq: %llu records queued (%llu MiB, published %llu times), %llu replayed by the worker in %llu batches, %.0f ms; %llu called "
			"directly by other threads, %llu not copied; %llu drains that waited (%.1f ms), ring full %llu times", static_cast<ull>(st.queued),
			static_cast<ull>(st.queued_bytes >> 20), static_cast<ull>(st.publishes), static_cast<ull>(st.worker_records.load()),
			static_cast<ull>(st.worker_batches.load()), static_cast<double>(st.worker_ticks.load()) * ms, static_cast<ull>(st.direct.load()),
			static_cast<ull>(st.fallback), static_cast<ull>(st.drains.load()), static_cast<double>(st.drain_ticks.load()) * ms, static_cast<ull>(st.ring_full));

		std::string sites;

		for (u32 i = 0; i < g_drain_site_count; i++)
		{
			if (const u64 waits = g_drain_sites[i].waits.load())
			{
				sites += fmt::format("%s%s %llu", sites.empty() ? "" : ", ", g_drain_sites[i].name, static_cast<ull>(waits));
			}
		}

		if (!sites.empty())
		{
			text += "; waits by command: " + sites;
		}

		return text;
	}

	test_result selftest()
	{
		test_result result;
		std::vector<u32> log;
		std::vector<u32> want;

		// The stack check: this thread's stack holds its stack pointer, and another thread's stack pointer lies outside it.
		uptr lo = 0, size = 0;
		uptr other_sp = 0;
		bool other_ok = false;
		uptr other_lo = 0, other_size = 0;
		const bool mine_ok = own_stack(lo, size);
		std::thread([&] { other_sp = stack_pointer(); other_ok = own_stack(other_lo, other_size); }).join();

		if (!mine_ok || !other_ok || other_sp - lo < size || stack_pointer() - other_lo < other_size)
		{
			result.text = fmt::format("vkq-test: the stack check does not tell threads apart (this stack 0x%llx +0x%llx %s, another thread's 0x%llx +0x%llx %s, its "
				"stack pointer 0x%llx): vkq would queue the wrong thread's commands", static_cast<unsigned long long>(lo), static_cast<unsigned long long>(size),
				mine_ok ? "ok" : "unknown", static_cast<unsigned long long>(other_lo), static_cast<unsigned long long>(other_size), other_ok ? "ok" : "unknown",
				static_cast<unsigned long long>(other_sp));
			return result;
		}

		if (g_s->wpos.load() != g_s->rpos.load() || g_s->wlocal != g_s->wpos.load())
		{
			result.text = "vkq-test: records are waiting in the ring (a renderer is running): not tested";
			return result;
		}

		start_worker();
		g_test_log = &log;

		// Records of every size up to 9 KiB, enough to come round the 8 MiB ring a few times, with a drain now and then.
		u32 seed = 12345;
		std::vector<u8> data(16384);
		const u64 start_pos = g_s->wlocal;

		for (u32 i = 0; i < 6000; i++)
		{
			seed = seed * 1103515245 + 12345;
			const u32 bytes = (seed >> 8) % 9000;

			for (u32 j = 0; j < bytes; j++)
			{
				data[j] = static_cast<u8>(seed >> (j % 24));
			}

			u32 sum = i;

			for (u32 j = 0; j < bytes; j++)
			{
				sum = sum * 31 + data[j];
			}

			want.push_back(sum);

			auto w = begin_record<a_test>(op_test, VK_NULL_HANDLE, bytes);
			a_test& a = *w.args();
			a = {i, bytes, w.template take<u8>(bytes)};
			std::memcpy(a.data, data.data(), bytes);
			w.done();

			if (i % 997 == 0)
			{
				publish();
				drain();

				if (log.size() != i + 1)
				{
					break;
				}
			}
		}

		publish();
		drain();
		g_test_log = nullptr;

		const u64 moved = g_s->wlocal - start_pos;
		result.ok = log == want;
		result.text = fmt::format("vkq-test: %s: %u records (%.1f MiB, %.1f turns of the ring) replayed %s by the worker; stacks 0x%llx (%llu KiB) and 0x%llx (%llu KiB) "
			"tell the threads apart", result.ok ? "passed" : "FAILED", static_cast<unsigned>(want.size()), static_cast<double>(moved) / (1 << 20),
			static_cast<double>(moved) / static_cast<double>(c_ring_bytes), log.size() == want.size() ? (result.ok ? "in order and intact" : "but changed") : "not all",
			static_cast<unsigned long long>(lo), static_cast<unsigned long long>(size >> 10), static_cast<unsigned long long>(other_lo),
			static_cast<unsigned long long>(other_size >> 10));
		return result;
	}
}
