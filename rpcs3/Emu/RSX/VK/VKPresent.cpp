#include "stdafx.h"
#include "VKGSRender.h"
#ifdef RPCS3_PLATFORM_PS5
void ps5_draw_caches_purge(); // VKVertexBuffers.cpp (m64, m67)
#include "ps5/video/ps5_rsx_memory.h" // TB6
#include "ps5/video/ps5_chip_pieces.h"
#include "VKCommandStream.h"
#endif
#include "vkutils/buffer_object.h"
#include "vkutils/memory.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_debug_overlay.h"
#include "Emu/Cell/Modules/cellVideoOut.h"

#include "upscalers/bilinear_pass.hpp"
#include "upscalers/fsr_pass.h"
#include "upscalers/nearest_pass.hpp"
#include "upscalers/nis/nis_pass.h"   // PS5SX3 (2026-11-15): NVIDIA Image Scaling
#include "upscalers/sgsr/sgsr_pass.h" // PS5SX3 (2026-11-15): Snapdragon Game Super Resolution 1
#ifdef RPCS3_PS5_FSR4
#include "upscalers/fsr4_pass.h"
#endif
#include "util/asm.hpp"
#include "util/video_provider.h"

extern atomic_t<bool> g_user_asked_for_screenshot;
extern atomic_t<recording_mode> g_recording_mode;

#ifdef RPCS3_PLATFORM_PS5
// The PS5 profiler's GPU profile (rpcs3/ps5/video/ps5_gpuprof.cpp): the statistics of each frame the render thread has flipped.
extern void ps5_gpuprof_rsx_frame(u32 draw_calls, u32 submits, s64 setup_us, s64 vertex_upload_us, s64 texture_upload_us, s64 draw_exec_us, s64 flip_us,
	u32 vertex_cache_requests, u32 vertex_cache_misses, u32 program_lookups, u32 program_elided);
// The resolution the game's frame was rendered at and the one it is shown at (the performance overlay's "RES" line on the PS5).
extern void ps5_note_flip_resolution(u32 render_width, u32 render_height, u32 output_width, u32 output_height);
#include "ps5/video/ps5_framedump.h"
#include "ps5/video/ps5_framegen.h"
#include "ps5/video/ps5_display.h"
#include "ps5/video/ps5_latency.h"
#include "ps5/video/ps5_rsx_time.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sessionlog.h"
#include "ps5/platform/ps5_platform.h" // TB19.6: notify
#include "ps5/launcher/ps5_launcher_framegen.h"
#include "ps5/memory/vm_ps5.h" // free_direct_bytes
#include "VKCommandStream.h"

namespace
{
	// m73: frame generation's state (ps5/video/ps5_framegen.h): one renderer at a time; released by ~VKGSRender (ps5_framegen_release).
	struct ps5_framegen_state
	{
		std::unique_ptr<ps5::framegen::interpolator> fg;
		VkDevice device = VK_NULL_HANDLE;
		std::vector<VkSemaphore> acquire_semaphores; // a ring of pairs for the extra presents
		std::vector<VkSemaphore> present_semaphores;
		u32 next_semaphore = 0;
		bool active = false;
		bool reset_next = true;
		bool failed = false;   // creation failed: not tried again in this renderer
		bool busy = false;     // TB19.6: the flip is using the interpolator (ps5_framegen_drop_for_memory waits for the next relief)
		bool saved = false;    // the frame limits it changed, to put back
		bool display_held = false; // the display is as it needs it: V-Sync Full (saved_vsync: to put back) and its kind of swapchain; also through a check
		                           // and while a person's On waits for the game to run under 50
		frame_limit_type saved_limit = frame_limit_type::_auto;
		vsync_mode saved_vsync = vsync_mode::off;
		f64 saved_second_limit = 0.0; // m74: RPCS3's "Second Frame Limit", which the latency hold uses
		f64 applied_second_limit = -1.0;
		u32 applied_limit = umax; // m73b: the "Frame Generation Limit" put in the frame limit (umax: none yet)
		bool calibration_logged = false; // m73c
		bool fsr_logged = false;         // PS5SX3 2026-11-15: the frames it reads are FSR's upscale (said once)
		u64 presents = 0;
		u64 skipped = 0;

		// m73b: the pacing. The game's frames come every interval_ms (a running mean); the generated frame is presented `repeats`
		// times (FIFO: one refresh each) before the game's frame, about half of the interval.
		std::chrono::steady_clock::time_point last_flip{};
		double interval_ms = 0.0;
		u32 repeats = 1;
		u32 generated = 0; // m74: frames generated a game frame (0: not chosen yet)

		// m74: the latency: a present that waited for an image means the swapchain's queue was full (every frame shown that much later)
		bool backlog = false;
		u64 stat_waits = 0;
		double stat_wait_max = 0.0;
		u64 stat_backlog_skips = 0;

		// m73b: the [FRAMEGEN] status line every 10 s
		std::chrono::steady_clock::time_point stat_start{};
		u64 stat_flips = 0;
		u64 stat_generated = 0;
		u64 stat_presents = 0;

		// TB13.2: Auto's watch over the game's own frame rate (ps5/launcher/ps5_launcher_framegen.h), at each of its flips. TB18: the judge
		// (it starts the game without frame generation and measures it)
		ps5::launcher::auto_judge judge;
		std::chrono::steady_clock::time_point watch_last{};
		bool judge_said = false; // PS5SX3 TB19: the log said which seconds the judge takes
		bool judge_picked = false; // Auto's judge, or a person's On's (auto_judge::for_on)
	};

	frame_limit_type ps5_framegen_limit_type(u32 fps)
	{
		// m74: another rate than 30, 50 or 60 (40 for 3 frames shown for each on 120 Hz) is RPCS3's second frame limit under 60
		return fps == 30 ? frame_limit_type::_30 : fps == 50 ? frame_limit_type::_50 : frame_limit_type::_60;
	}

	bool ps5_framegen_custom_limit(u32 fps)
	{
		return fps && fps != 30 && fps != 50 && fps != 60;
	}

	// The player's own frame limit: the one frame generation put aside while its own ("Frame Generation Limit") is in use, otherwise the one in use.
	// That one the in-game menu may have changed since frame generation came on; so what goes back when it goes off is this, not saved_limit.
	frame_limit_type ps5_framegen_own_limit(const ps5_framegen_state& s)
	{
		const frame_limit_type now = g_cfg.video.frame_limit.get();
		return s.saved && s.applied_limit && s.applied_limit != umax && now == ps5_framegen_limit_type(s.applied_limit) ? s.saved_limit : now;
	}

	// The V-Sync frame generation changed goes back, unless the in-game menu changed it since.
	void ps5_framegen_put_back_vsync(const ps5_framegen_state& s)
	{
		if (g_cfg.video.vsync.get() == vsync_mode::full)
		{
			g_cfg.video.vsync.set(s.saved_vsync);
		}
	}

	ps5_framegen_state& ps5_fg()
	{
		static ps5_framegen_state s;
		return s;
	}
}

// TB19.6: VKGSRender::on_vram_exhausted (the RSX thread), when the renderer ran out of video memory: frame generation's images and buffers
// go and it stays off in this renderer (failed: the next flip puts back the frame limit and V-Sync it changed), once, with a notification,
// unless ps5.yml's "Frame Generation Off On Low Memory" is false. True when something was released.
bool ps5_framegen_drop_for_memory(VkDevice device)
{
	ps5_framegen_state& s = ps5_fg();

	if (!s.fg || s.busy || !ps5::framegen::off_on_low_memory())
	{
		return false;
	}

	vkDeviceWaitIdle(device);

	if (s.fg->ready())
	{
		vk::remove_framebuffers_with_image(s.fg->frame_image());
		vk::remove_framebuffers_with_image(s.fg->previous_image());
	}

	const u32 w = s.fg->width(), h = s.fg->height();
	s.fg->destroy();
	s.fg.reset();
	s.failed = true;

	ps5::log::warning("FRAMEGEN", "the game ran out of video memory: frame generation's %ux%u images released, frame generation off for the rest "
		"of this game (ps5.yml's Frame Generation Off On Low Memory: false keeps it)", w, h);
	ps5::sessionlog::event("frame generation turned off: the game ran out of video memory");
	ps5::platform::notify("Frame generation turned off: the game ran out of video memory");
	return true;
}

// ~VKGSRender, after the device went idle.
void ps5_framegen_release()
{
	ps5_framegen_state& s = ps5_fg();

	if (s.fg)
	{
		ps5::log::info("FRAMEGEN", "released: %llu game frames, %llu frames generated, %llu extra presents, %llu skipped",
			static_cast<unsigned long long>(s.fg->frames()), static_cast<unsigned long long>(s.fg->interpolated()),
			static_cast<unsigned long long>(s.presents), static_cast<unsigned long long>(s.skipped));
		if (s.fg->ready())
		{
			vk::remove_framebuffers_with_image(s.fg->frame_image()); // m73c: the calibration's framebuffers on its frames
			vk::remove_framebuffers_with_image(s.fg->previous_image());
		}
		s.fg->destroy();
		s.fg.reset();
	}

	ps5::latency::forget_framegen_active(); // TB11: the next renderer's first swapchain asks ps5::framegen::wanted() again

	for (VkSemaphore sem : s.acquire_semaphores) vkDestroySemaphore(s.device, sem, nullptr);
	for (VkSemaphore sem : s.present_semaphores) vkDestroySemaphore(s.device, sem, nullptr);

	if (s.saved)
	{
		g_cfg.video.frame_limit.set(ps5_framegen_own_limit(s));
		g_cfg.video.second_frame_limit.set(s.saved_second_limit);
	}

	if (s.display_held)
	{
		ps5_framegen_put_back_vsync(s);
	}

	s = {};
}
#endif

namespace
{
	VkFormat RSX_display_format_to_vk_format(u8 format)
	{
		switch (format)
		{
		default:
			rsx_log.error("Unhandled video output format 0x%x", static_cast<s32>(format));
			[[fallthrough]];
		case CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8R8G8B8:
			return VK_FORMAT_B8G8R8A8_UNORM;
		case CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8B8G8R8:
			return VK_FORMAT_R8G8B8A8_UNORM;
		case CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_R16G16B16X16_FLOAT:
			return VK_FORMAT_R16G16B16A16_SFLOAT;
		}
	}
}

bool VKGSRender::reinitialize_swapchain()
{
	m_swapchain_dims.width = m_frame->client_width();
	m_swapchain_dims.height = m_frame->client_height();

	// Reject requests to acquire new swapchain if the window is minimized
	// The NVIDIA driver will spam VK_ERROR_OUT_OF_DATE_KHR if you try to acquire an image from the swapchain and the window is minimized
	// However, any attempt to actually renew the swapchain will crash the driver with VK_ERROR_DEVICE_LOST while the window is in this state
	if (m_swapchain_dims.width == 0 || m_swapchain_dims.height == 0)
	{
		swapchain_unavailable = true;
		return false;
	}

	// NOTE: This operation will create a hard sync point
	close_and_submit_command_buffer();
	m_current_command_buffer->reset();
	m_current_command_buffer->begin();

	for (auto &ctx : m_frame_context_storage)
	{
		if (ctx.present_image == umax)
			continue;

		// Release present image by presenting it
		frame_context_cleanup(&ctx);
	}

	// NOTE: frame_context_cleanup alters the queued_frames structure.
	while (!m_queued_frames.empty())
	{
		auto& frame = m_queued_frames.front();
		if (!frame->swap_command_buffer)
		{
			// Drop it
			m_queued_frames.pop_front();
			continue;
		}

		frame_context_cleanup(frame);
	}
	ensure(m_queued_frames.empty());
#ifdef RPCS3_PLATFORM_PS5
	m_ps5_pictures.clear();
#endif

	// Drain all the queues
	vkDeviceWaitIdle(*m_device);

	// Discard the current upscaling pipeline only after the GPU is idle. This is
	// required by temporal upscalers whose context owns descriptors and history.
	m_upscaler.reset();

	// Clean the FBO caches
	for (u32 i = 0; i < m_swapchain->get_swap_image_count(); ++i)
	{
		vk::remove_framebuffers_with_image(m_swapchain->get_image(i));
	}

	// Reset frame context storage
	for (auto& ctx : m_frame_context_storage)
	{
		ctx.destroy(*m_device);
	}
	m_current_frame = nullptr;
	m_max_async_frames = 0;
	m_current_queue_index = 0;
	m_frame_context_storage.clear();

	// Rebuild swapchain. Old swapchain destruction is handled by the init_swapchain call
	if (!m_swapchain->init(m_swapchain_dims.width, m_swapchain_dims.height))
	{
		rsx_log.warning("Swapchain initialization failed. Request ignored [%dx%d]", m_swapchain_dims.width, m_swapchain_dims.height);
		swapchain_unavailable = true;
		return false;
	}

	// Re-initialize CPU frame contexts
	m_max_async_frames = m_swapchain->get_swap_image_count();
#ifdef RPCS3_PLATFORM_PS5
	m_max_async_frames = ps5::latency::frames_in_flight(m_max_async_frames, ps5::latency::swapchain_images()); // TB11: 2 (ps5_latency.h)
#endif
	m_frame_context_storage.resize(m_max_async_frames);
	for (auto& ctx : m_frame_context_storage)
	{
		ctx.init(*m_device);
	}
	m_current_queue_index = 0;
	m_current_frame = &m_frame_context_storage[0];

	// Prepare new swapchain images for use
	for (u32 i = 0; i < m_swapchain->get_swap_image_count(); ++i)
	{
		const auto target_layout = m_swapchain->get_optimal_present_layout();
		const auto target_image = m_swapchain->get_image(i);
		VkClearColorValue clear_color{};
		VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

		vk::change_image_layout(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, range);
		vkCmdClearColorImage(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_color, 1, &range);
		vk::change_image_layout(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, target_layout, range);
	}

	// Will have to block until rendering is completed
	vk::fence resize_fence(*m_device);

	// Flush the command buffer
	close_and_submit_command_buffer(&resize_fence);
	vk::wait_for_fence(&resize_fence);

	m_current_command_buffer->reset();
	m_current_command_buffer->begin();

	swapchain_unavailable = false;
	should_reinitialize_swapchain = false;
	m_vsync_mode = g_cfg.video.vsync;
	return true;
}

void VKGSRender::present(vk::frame_context_t *ctx)
{
	ensure(ctx->present_image != umax);

	// Partial CS flush
	ctx->swap_command_buffer->flush();

	if (!swapchain_unavailable)
	{
		switch (VkResult error = m_swapchain->present(ctx->present_wait_semaphore, ctx->present_image))
		{
		case VK_SUCCESS:
			break;
		case VK_SUBOPTIMAL_KHR:
#ifndef ANDROID
			should_reinitialize_swapchain = true;
#endif
			break;
		case VK_ERROR_OUT_OF_DATE_KHR:
			swapchain_unavailable = true;
			break;
		default:
			// Other errors not part of rpcs3. This can be caused by 3rd party injectors with bad code, of which we have no control over.
			// Let the application attempt to recover instead of crashing outright.
			rsx_log.error("VkPresent returned unexpected error code %lld. Will attempt to recreate the swapchain. Please disable 3rd party injector tools.", static_cast<s64>(error));
			swapchain_unavailable = true;
			break;
		}

#ifdef RPCS3_PLATFORM_PS5
		// TB11: the input's age at this present, the frames in flight (this one and those queued before it), the [GS] latency line
		ps5::latency::note_present(::size32(m_queued_frames) + 1, m_swapchain->get_swap_image_count());
		m_ps5_pictures.presented(ctx->swap_command_buffer);
#endif
	}

	// Presentation image released; reset value
	ctx->present_image = -1;
}

void VKGSRender::advance_queued_frames()
{
	// Check all other frames for completion and clear resources
	check_present_status();

	// Run video memory balancer
	m_device->rebalance_memory_type_usage();
#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 TB16: a safe point for the surface cache to drop unused targets under fatal pressure (VKRenderTargets.h, ps5_evict_allowed).
	m_rtts.ps5_evict_allowed = true;
	vk::vmm_check_memory_usage();
	if (ps5::rsxfast::on(ps5::rsxfast::rtcap))
	{
		// 2026-11-21 RSX Fast Paths "rtcap": the surface cache's budget held at every frame end (VKRenderTargets.cpp ps5_cap_to_budget)
		m_rtts.ps5_cap_to_budget();
	}
	m_rtts.ps5_evict_allowed = false;
	m_rtts.ps5_note_growth();
#else
	vk::vmm_check_memory_usage();
#endif

	// m_rtts storage is double buffered and should be safe to tag on frame boundary
	m_rtts.trim(*m_current_command_buffer, vk::vmm_determine_memory_load_severity());

	// Texture cache is also double buffered to prevent use-after-free
	m_texture_cache.on_frame_end();
	m_samplers_dirty.store(true);

	vk::remove_unused_framebuffers();

	m_vertex_cache->purge();
#ifdef RPCS3_PLATFORM_PS5
	ps5_draw_caches_purge(); // m64, m67: "RSX Fast Paths: indices, vcache" keep index arrays and several-block vertex draws for one frame (VKVertexBuffers.cpp)
#endif
	m_current_frame->tag_frame_end();

	m_queued_frames.push_back(m_current_frame);
	ensure(m_queued_frames.size() <= m_max_async_frames);

	m_current_queue_index = (m_current_queue_index + 1) % m_max_async_frames;
	m_current_frame = &m_frame_context_storage[m_current_queue_index];
	m_current_frame->flags |= frame_context_state::dirty;

	vk::advance_frame_counter();
}

void VKGSRender::queue_swap_request()
{
	ensure(!m_current_frame->swap_command_buffer);
	m_current_frame->swap_command_buffer = m_current_command_buffer;

	if (m_swapchain->is_headless())
	{
		m_swapchain->end_frame(*m_current_command_buffer, m_current_frame->present_image);
		close_and_submit_command_buffer();
	}
	else
	{
		close_and_submit_command_buffer(nullptr,
			m_current_frame->acquire_signal_semaphore,
			m_current_frame->present_wait_semaphore,
			VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
	}

#ifdef RPCS3_PS5_FSR4
	// The FSR4 SDK permits another dispatch on a context only after the previous
	// one has completed. Keep this first integration deliberately conservative;
	// a future multi-context implementation can remove this hard queue sync.
	if (m_output_scaling == output_scaling_mode::fsr4)
	{
#ifdef RPCS3_PLATFORM_PS5
		const ps5::rsxtime::scope ps5_time(ps5::rsxtime::part::gpu);
#endif
		if (const VkResult result = vkQueueWaitIdle(m_device->get_graphics_queue()); result != VK_SUCCESS)
		{
			vk::die_with_error(result);
		}
	}
#endif

	// Set up a present request for this frame as well
	present(m_current_frame);

	// Grab next cb in line and make it usable
	m_current_command_buffer = m_primary_cb_list.next();
	m_current_command_buffer->reset();
	m_current_command_buffer->begin();

	// Set up new pointers for the next frame
	advance_queued_frames();
}

void VKGSRender::frame_context_cleanup(vk::frame_context_t *ctx)
{
	ensure(ctx->swap_command_buffer);

	// Perform hard swap here
	if (ctx->swap_command_buffer->wait(FRAME_PRESENT_TIMEOUT) != VK_SUCCESS)
	{
		// Lost surface/device, release swapchain
		swapchain_unavailable = true;
	}

	// Resource cleanup.
	{
		if (m_overlay_manager && m_overlay_manager->has_dirty())
		{
			auto ui_renderer = vk::get_overlay_pass<vk::ui_overlay_renderer>();
			m_overlay_manager->lock_shared();

			std::vector<u32> uids_to_dispose;
			uids_to_dispose.reserve(m_overlay_manager->get_dirty().size());

			for (const auto& view : m_overlay_manager->get_dirty())
			{
				ui_renderer->remove_temp_resources(view->uid);
				uids_to_dispose.push_back(view->uid);
			}

			m_overlay_manager->unlock_shared();
			m_overlay_manager->dispose(uids_to_dispose);
		}

		vk::get_resource_manager()->trim();

		vk::reset_global_resources();

		if (ctx->last_frame_sync_time > m_last_heap_sync_time)
		{
			m_last_heap_sync_time = ctx->last_frame_sync_time;

			// Heap cleanup; deallocates memory consumed by the frame if it is still held
			vk::data_heap_manager::restore_snapshot(ctx->heap_snapshot);
		}
	}

	ctx->swap_command_buffer = nullptr;

	// Remove from queued list
	while (!m_queued_frames.empty())
	{
		auto frame = m_queued_frames.front();
		m_queued_frames.pop_front();

		if (frame == ctx)
		{
			break;
		}
	}

	vk::advance_completed_frame_counter();
}

vk::viewable_image* VKGSRender::get_present_source(/* inout */ vk::present_surface_info* info, const rsx::avconf& avconfig)
{
	vk::viewable_image* image_to_flip = nullptr;

	// @FIXME: This entire function needs to be rewritten to go through the texture cache's "upload_texture" routine.
	// That method is not a 1:1 replacement due to handling of insets that is done differently here.

	// Check the surface store first
	const auto format_bpp = rsx::get_format_block_size_in_bytes(info->format);
	const auto overlap_info = m_rtts.get_merged_texture_memory_region(*m_current_command_buffer,
		info->address, info->width, info->height, info->pitch, format_bpp, rsx::surface_access::transfer_read);

	if (!overlap_info.empty())
	{
		const auto& section = overlap_info.back();
		auto surface = vk::as_rtt(section.surface);
		bool viable = false;

		if (section.base_address >= info->address)
		{
			const auto surface_width = surface->get_surface_width<rsx::surface_metrics::samples>();
			const auto surface_height = surface->get_surface_height<rsx::surface_metrics::samples>();

			if (section.base_address == info->address)
			{
				// Check for fit or crop
				viable = (surface_width >= info->width && surface_height >= info->height);
			}
			else
			{
				// Check for borders and letterboxing
				const u32 inset_offset = section.base_address - info->address;
				const u32 inset_y = inset_offset / info->pitch;
				const u32 inset_x = (inset_offset % info->pitch) / format_bpp;

				const u32 full_width = surface_width + inset_x + inset_x;
				const u32 full_height = surface_height + inset_y + inset_y;

				viable = (full_width == info->width && full_height == info->height);
			}

			if (viable)
			{
				image_to_flip = section.surface->get_surface(rsx::surface_access::transfer_read);

				std::tie(info->width, info->height) = rsx::apply_resolution_scale<true>(
					resolution_scaling_config,
					std::min(surface_width, info->width),
					std::min(surface_height, info->height));
			}
		}
	}
	else if (auto surface = m_texture_cache.find_texture_from_dimensions<true>(info->address, info->format);
			 surface && surface->get_width() >= info->width && surface->get_height() >= info->height)
	{
		// Hack - this should be the first location to check for output
		// The render might have been done offscreen or in software and a blit used to display
		image_to_flip = dynamic_cast<vk::viewable_image*>(surface->get_raw_texture());
	}

	// The correct output format is determined by the AV configuration set in CellVideoOutConfigure by the game.
	// 99.9% of the time, this will match the backbuffer fbo format used in rendering/compositing the output.
	// But in some cases, let's just say some devs are creative.
	const auto expected_format = RSX_display_format_to_vk_format(avconfig.format);

	if (!image_to_flip) [[ unlikely ]]
	{
		// Read from cell
		const auto range = utils::address_range32::start_length(info->address, info->pitch * info->height);
		const u32  lookup_mask = rsx::texture_upload_context::blit_engine_dst | rsx::texture_upload_context::framebuffer_storage;
		const auto overlap = m_texture_cache.find_texture_from_range<true>(range, 0, lookup_mask);

		for (const auto & section : overlap)
		{
			if (!section->is_synchronized())
			{
				section->copy_texture(*m_current_command_buffer, true);
			}
		}

		if (m_current_command_buffer->flags & vk::command_buffer::cb_has_dma_transfer)
		{
			// Submit for processing to lower hard fault penalty
			flush_command_queue();
		}

		m_texture_cache.invalidate_range(*m_current_command_buffer, range, rsx::invalidation_cause::read);
		image_to_flip = m_texture_cache.upload_image_simple(*m_current_command_buffer, expected_format, info->address, info->width, info->height, info->pitch);
	}
	else if (image_to_flip->format() != expected_format)
	{
		// Devs are being creative. Force-cast this to the proper pixel layout.
		auto dst_img = m_texture_cache.create_temporary_subresource_storage(
			RSX_FORMAT_CLASS_COLOR, expected_format, info->width, info->height, 1, 1, 1,
			VK_IMAGE_TYPE_2D, 0, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

		if (dst_img)
		{
			const areai src_rect = { 0, 0, static_cast<int>(info->width), static_cast<int>(info->height) };
			const areai dst_rect = src_rect;

			dst_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

			if (vk::formats_are_bitcast_compatible(dst_img.get(), image_to_flip))
			{
				vk::copy_image(*m_current_command_buffer, image_to_flip, dst_img.get(), src_rect, dst_rect);
			}
			else
			{
				vk::copy_image_typeless(*m_current_command_buffer, image_to_flip, dst_img.get(), src_rect, dst_rect);
			}

			image_to_flip = dst_img.get();
			m_texture_cache.dispose_reusable_image(dst_img);
		}
	}

	return image_to_flip;
}

#ifdef RPCS3_PLATFORM_PS5
// PS5SX3 (AI-assisted): a Resolution Scale (or its threshold) picked in the in-game menu while the game runs, asked at the end of every flip()
// (upstream's "Data sync" there). It waits until the slider rests (ps5/video/ps5_scale_change.h says why). Then every render target is made
// again as upstream does it, but each old one goes as soon as the new one has its picture, and every 256 MB of them the GPU is waited for, so
// that their memory is there for the next ones: at the most one set of targets and a bit, instead of the old and the new set together.
void VKGSRender::ps5_sync_resolution_scale(const rsx::surface_scaling_config_t& wanted)
{
	const u64 start_us = get_system_time();

	if (!m_ps5_scale_rest.due(wanted, this->resolution_scaling_config, start_us))
	{
		return;
	}

	const auto reclaim = [this]()
	{
		if (const auto severity = vk::vmm_determine_memory_load_severity();
			severity > rsx::problem_severity::low && m_rtts.handle_memory_pressure(*m_current_command_buffer, severity))
		{
			flush_command_queue(true);
		}
	};

	const auto target_bytes = []()
	{
		return vk::vmm_get_application_pool_usage(VMM_ALLOCATION_POOL_SURFACE_CACHE);
	};

	// First, try to reclaim any memory since the res scale upgrade is so memory intensive
	reclaim();

	const rsx::surface_scaling_config_t previous = this->resolution_scaling_config;
	const u64 bytes_before = target_bytes();
	u64 bytes_most = bytes_before;
	u32 replaced = 0, released = 0, waits = 0;
	ps5::scale_change::batch batch;

	// Then apply the change
	m_rtts.sync_scaling_config(*m_current_command_buffer, wanted, [&](vk::render_target* from, vk::render_target* to)
	{
		replaced++;
		bytes_most = std::max<u64>(bytes_most, target_bytes());

		if (from->has_refs() && !from->is_bound)
		{
			// Write Color Buffers, Write Depth Buffer: the texture cache holds it for the PS3's memory. `to` has the same picture.
			// (The current framebuffer's own targets stay as they are until the next one is set up: the draws still go to them.)
			m_texture_cache.ps5_replace_render_target(from, to);
		}

		const u64 bytes = m_rtts.ps5_release_replaced(from);
		released += !!bytes;

		if (batch.add(bytes))
		{
			// As in on_vram_exhausted: the command buffer stays the same object, sync_scaling_config goes on recording in it.
			flush_command_queue(true, true);
			g_fxo->get<vk::driver_manager_thread>().drain();
			waits++;
		}
	});

	this->resolution_scaling_config = wanted;

	// A texture unit can still point to a target that is gone: each is looked up again before its next use (m_samplers_dirty, set at every frame
	// end, does that for the units the next draw uses only).
	m_textures_dirty.fill(true);
	m_vertex_textures_dirty.fill(true);

	// Finally reclaim any unused resources
	reclaim();

	if (!replaced)
	{
		return;
	}

	ps5::log::info("RSX", "Resolution Scale %u%% -> %u%% (threshold %u -> %u): %u render target(s) made again in %.1f ms, %u of the old ones freed "
		"meanwhile (%u wait(s) for the GPU); render targets %llu MiB before, %llu at the most, %llu now; %llu MiB of direct memory free",
		previous.scale_percent, wanted.scale_percent, previous.min_scalable_dimension, wanted.min_scalable_dimension, replaced,
		(get_system_time() - start_us) / 1000., released, waits, static_cast<unsigned long long>(bytes_before / 0x100000),
		static_cast<unsigned long long>(bytes_most / 0x100000), static_cast<unsigned long long>(target_bytes() / 0x100000),
		static_cast<unsigned long long>(ps5::mem::free_direct_bytes() / 0x100000));
}
#endif

void VKGSRender::flip(const rsx::display_flip_info_t& info)
{
#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 (AI-assisted): from here on the graphics chip works on the finished picture's way to the screen (ps5/video/ps5_chip_pieces.h).
	struct screen_work
	{
		void begin(VkCommandBuffer cmd, const char* part) { vk::ps5_chip_sign(cmd, ps5::chip::g_recorder.to_screen(cmd, part)); }
		~screen_work() { ps5::chip::g_recorder.on_screen(); }
	}
	ps5_screen_work;
	ps5_screen_work.begin(*m_current_command_buffer, "scaling");

	// TB19.4: the descriptor pools of pipelines that have not drawn for a while go back (VKProgramPipeline.h).
	vk::glsl::ps5_trim_descriptor_pools();
#endif

	// Check swapchain condition/status
	if (!m_swapchain->supports_automatic_wm_reports())
	{
		if (m_swapchain_dims.width != m_frame->client_width() + 0u ||
			m_swapchain_dims.height != m_frame->client_height() + 0u)
		{
			swapchain_unavailable = true;
		}
	}

	if (m_vsync_mode != g_cfg.video.vsync)
	{
		swapchain_unavailable = true;
	}

#ifdef RPCS3_PLATFORM_PS5
	// TB11 (ps5/video/ps5_latency.h): the swapchain has the fewest images unless frame generation presents (it needs more: several presents
	// a game frame); when that changes, a new one of the other kind. (Not for the few seconds of a check: display_held.)
	{
		const bool fg_now = (ps5::framegen::wanted() || ps5_fg().display_held) && !ps5_fg().failed;
		ps5::latency::set_framegen_active(fg_now);

		if (fg_now != ps5::latency::swapchain_made_for_framegen() && !ps5::latency::swapchain_images())
		{
			should_reinitialize_swapchain = true;
		}
	}
#endif

	if (swapchain_unavailable || should_reinitialize_swapchain)
	{
		// Reinitializing the swapchain is a failable operation. However, not all failures are fatal (e.g minimized window).
		// In the worst case, we can have the driver refuse to create the swapchain while we already deleted the previous one.
		// In such scenarios, we have to retry a few times before giving up as we cannot proceed without a swapchain.
		for (int i = 0; i < 10; ++i)
		{
			if (reinitialize_swapchain() || m_current_frame)
			{
				// If m_current_frame exists, then the initialization failure is non-fatal. Proceed as usual.
				break;
			}

			if (Emu.IsStopped())
			{
				m_frame->flip(m_context);
				rsx::thread::flip(info);
				return;
			}

			std::this_thread::sleep_for(100ms);
		}
	}

	m_profiler.start();

	ensure(m_current_frame, "Invalid swapchain setup. Resizing the game window failed.");

	if (m_current_frame == &m_aux_frame_context)
	{
		m_current_frame = &m_frame_context_storage[m_current_queue_index];
		if (m_current_frame->swap_command_buffer)
		{
			// Its possible this flip request is triggered by overlays and the flip queue is in undefined state
			frame_context_cleanup(m_current_frame);
		}

		// Swap aux storage and current frame; aux storage should always be ready for use at all times
		m_current_frame->grab_resources(m_aux_frame_context);
	}
	else if (m_current_frame->swap_command_buffer)
	{
		if (info.stats.draw_calls > 0)
		{
			// This can be 'legal' if the window was being resized and no polling happened because of swapchain_unavailable flag
			rsx_log.error("Possible data corruption on frame context storage detected");
		}

		// There were no draws and back-to-back flips happened
		frame_context_cleanup(m_current_frame);
	}

	if (info.skip_frame || swapchain_unavailable)
	{
		if (!info.skip_frame)
		{
			ensure(swapchain_unavailable);

			// Perform a mini-flip here without invoking present code
			m_current_frame->swap_command_buffer = m_current_command_buffer;
			flush_command_queue(true);
			vk::advance_frame_counter();
			frame_context_cleanup(m_current_frame);
		}

		m_frame->flip(m_context);
		rsx::thread::flip(info);
		return;
	}

	u32 buffer_width = display_buffers[info.buffer].width;
	u32 buffer_height = display_buffers[info.buffer].height;
	u32 buffer_pitch = display_buffers[info.buffer].pitch;

	u32 av_format;
	const auto& avconfig = g_fxo->get<rsx::avconf>();

	if (!buffer_width)
	{
		buffer_width = avconfig.resolution_x;
		buffer_height = avconfig.resolution_y;
	}

	if (avconfig.state)
	{
		av_format = avconfig.get_compatible_gcm_format();
		if (!buffer_pitch)
			buffer_pitch = buffer_width * avconfig.get_bpp();

		const size2u video_frame_size = avconfig.video_frame_size();
		buffer_width = std::min(buffer_width, video_frame_size.width);
		buffer_height = std::min(buffer_height, video_frame_size.height);
	}
	else
	{
		av_format = CELL_GCM_TEXTURE_A8R8G8B8;
		if (!buffer_pitch)
			buffer_pitch = buffer_width * 4;
	}

	// Scan memory for required data. This is done early to optimize waiting for the driver image acquire below.
	vk::viewable_image* image_to_flip = nullptr;
	vk::viewable_image* image_to_flip2 = nullptr;

	if (info.buffer < display_buffers_count && buffer_width && buffer_height)
	{
		vk::present_surface_info present_info
		{
			.address = rsx::get_address(display_buffers[info.buffer].offset, CELL_GCM_LOCATION_LOCAL),
			.format = av_format,
			.width = buffer_width,
			.height = buffer_height,
			.pitch = buffer_pitch,
			.eye = 0
		};
		image_to_flip = get_present_source(&present_info, avconfig);

		if (avconfig.stereo_enabled) [[unlikely]]
		{
			const auto [unused, min_expected_height] = rsx::apply_resolution_scale<true>(resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, buffer_height + 30);
			if (image_to_flip->height() < min_expected_height)
			{
				// Get image for second eye
				const u32 image_offset = (buffer_height + 30) * buffer_pitch + display_buffers[info.buffer].offset;
				present_info.width = buffer_width;
				present_info.height = buffer_height;
				present_info.address = rsx::get_address(image_offset, CELL_GCM_LOCATION_LOCAL);
				present_info.eye = 1;

				image_to_flip2 = get_present_source(&present_info, avconfig);
			}
			else
			{
				// Account for possible insets
				const auto [unused2, scaled_buffer_height] = rsx::apply_resolution_scale<true>(resolution_scaling_config, RSX_SURFACE_DIMENSION_IGNORED, buffer_height);
				buffer_height = std::min<u32>(image_to_flip->height() - min_expected_height, scaled_buffer_height);
			}
		}

		buffer_width = present_info.width;
		buffer_height = present_info.height;
	}

	// The upscaler for this flip (g_cfg's Output Scaling Mode, read every flip). RPCS3-PS5 (PS5SX3, 2026-11-15): made here, before frame
	// generation reads the frame (it used to be made only for the plain path below), so that both paths scale the frame the same way.
	// "FSR 4" in a build without the FSR 4 SDK (rpcs3/ps5/CMakeLists.txt, PS5_FSR4_SDK) runs FSR 1: it used to fall to bilinear without a word
	// (TB13-TB21 reports: 475 sessions started with it, 302 of 824 in-game menu changes picked it).
	const auto select_upscaler = [this]()
	{
		const output_scaling_mode output_scaling = g_cfg.video.output_scaling.get();

		if (m_upscaler && m_output_scaling == output_scaling)
		{
			return;
		}

		m_output_scaling = output_scaling;

		if (m_output_scaling == output_scaling_mode::nearest)
		{
			m_upscaler = std::make_unique<vk::nearest_upscale_pass>();
		}
		else if (m_output_scaling == output_scaling_mode::fsr)
		{
			m_upscaler = std::make_unique<vk::fsr_upscale_pass>();
		}
		else if (m_output_scaling == output_scaling_mode::nis)
		{
			m_upscaler = std::make_unique<vk::nis_upscale_pass>();
		}
		else if (m_output_scaling == output_scaling_mode::sgsr)
		{
			m_upscaler = std::make_unique<vk::sgsr_upscale_pass>();
		}
#ifdef RPCS3_PS5_FSR4
		else if (m_output_scaling == output_scaling_mode::fsr4)
		{
			m_upscaler = std::make_unique<vk::fsr4_upscale_pass>();
		}
#elif defined(RPCS3_PLATFORM_PS5)
		else if (m_output_scaling == output_scaling_mode::fsr4)
		{
			rsx_log.warning("PS5: Output Scaling Mode \"FidelityFX Super Resolution 4\" is not in this build: FidelityFX Super Resolution 1 instead");
			m_upscaler = std::make_unique<vk::fsr_upscale_pass>();
		}
#endif
		else
		{
			m_upscaler = std::make_unique<vk::bilinear_upscale_pass>();
		}
	};

	if (info.emu_flip)
	{
		evaluate_cpu_usage_reduction_limits();
	}

#ifdef RPCS3_PLATFORM_PS5
	// m73: frame generation (ps5/video/ps5_framegen.h, ps5.yml "Frame Generation"). The frame halfway between the game's previous
	// frame and this one is presented first, then this frame as usual, with full V-Sync (FIFO: each present is shown for at least a
	// refresh, in order). m73b: the game keeps its own frame rate unless "Frame Generation Limit" holds it (m73 always held it at
	// 30), and the generated frame is presented as many times as about half of the game's frame interval takes in refreshes (once
	// at 45 or 60 fps on a 120 Hz display, twice at 30). Both settings it changes are put back when it goes off.
	if (info.emu_flip)
	{
		ps5_framegen_state& fgs = ps5_fg();
		const bool queue_ok = image_to_flip && (image_to_flip->current_queue_family == VK_QUEUE_FAMILY_IGNORED ||
			image_to_flip->current_queue_family == m_current_command_buffer->get_queue_family());
		// TB13.2: Auto's part in the run at a display below 100 Hz. TB18 (ps5/launcher/ps5_launcher_framegen.h, auto_judge): the game starts without
		// frame generation and is measured: 30 s at 30 or less by itself turns it on, 20 s at ~60 leaves it off for the run, and while it is on a
		// check now and then (sooner on a hint from the limiter's sleep, or when the game misses refreshes with it) turns it off for a few seconds.
		// TB13.2-TB17's watch went the other way (on first, off when the limiter slept 20 s) and missed games that wait for the vblank themselves.
		{
			const auto now = std::chrono::steady_clock::now();
			const double waited_ms = ps5::latency::take_limiter_wait_us() / 1000.0;
			const double dt_ms = fgs.watch_last == std::chrono::steady_clock::time_point{} ? 0.0 : std::chrono::duration<double, std::milli>(now - fgs.watch_last).count();
			fgs.watch_last = now;
			const double hz_auto = ps5::video::last_display_mode().hz;

			// The launcher decided for a display below 100 Hz, but the game got a faster one: on from here, as it would have decided for that one.
			if (hz_auto >= 100.0 && !fgs.failed && ps5::framegen::auto_switch(true))
			{
				ps5::log::info("FRAMEGEN", "%s: frame generation on: the display runs at %.2f Hz, not below 100 Hz as expected when the game started",
					ps5::framegen::chosen_on() ? "On" : "Auto", hz_auto);
			}

			// (a display rate not known yet counts as 60 Hz, as the launcher's decision counted it: Auto started the game off and must decide)
			if (ps5::framegen::auto_may_change() && hz_auto < 100.0 && !fgs.failed)
			{
				// a frame limit of 30 that holds the game without frame generation (the person's, the game's settings, Auto with a vblank rate of 30, a
				// second frame limit of 30): frame generation costs it nothing. While it is on, the limits in g_cfg are its own (Frame Generation Limit,
				// the latency hold): the person's are the saved ones.
				// PS5SX3 TB18: PS3 Native (a flip waits for the vblank the game asks for: RPCS3's config database gives it to Tales of Graces f,
				// Tekken Tag Tournament 2, Valkyria Chronicles, ...) is no limit of 30: a game may ask for every vblank (Graces f's battles run at 60,
				// its field at 30). Only with a vblank rate of 30 or less is it one. Otherwise Auto measures the game at its own PS3 rate as any other.
				// With frame generation on, RSXThread.cpp keeps PS3 Native's vblank wait and holds the flip in whole vblanks (the first vblank at or
				// after the hold's time), the time it keeps a ready flip back counted as the limiter's sleep: a game made for 30 gets frame generation
				// after 30 s and keeps its rate with it, 60 shown at its speed (the hold puts one flip off by a vblank every 10 s or so: no hint); a
				// game that asks for 60 is held at 30, one vblank of every two counted as the limiter's sleep, and the hint and the checks turn frame
				// generation off. A game that queues 2 or more frames ahead of its flips is held back a vblank at most of them and looks ready early
				// to the hint: the check finds it at 30 by itself and turns frame generation on again (about 5 checks in 15 minutes, as before TB18).
				const frame_limit_type own_limit = ps5_framegen_own_limit(fgs);
				const double own_second = fgs.active && fgs.saved ? fgs.saved_second_limit : static_cast<double>(g_cfg.video.second_frame_limit.get());
				const bool limited_to_30 = own_limit == frame_limit_type::_30 ||
					((own_limit == frame_limit_type::_auto || own_limit == frame_limit_type::_ps3) && g_cfg.video.vblank_rate.get() <= 30) ||
					(own_second >= 0.1 && own_second <= 30.5);

				using judge_t = ps5::launcher::auto_judge;
				// a person's On: the same judge with On's numbers (ps5_launcher_framegen.h, for_on), and every second counts
				const bool chosen = ps5::framegen::chosen_on();
				const char* const who = chosen ? "On" : "Auto";

				if (!std::exchange(fgs.judge_picked, true) && chosen)
				{
					fgs.judge = judge_t::for_on();
				}

				// PS5SX3 TB19: only seconds of play turn it on (the session log's word on the last second: ps5_sessionlog.h, g_last_second);
				// films, menus, loads, compiles and the first 20 s after the first frame under 50 fps pause the counts
				const u8 last = ps5::sessionlog::g_last_second.load(std::memory_order_relaxed);
				const ps5::launcher::second_kind kind = last <= 2 && !chosen ? static_cast<ps5::launcher::second_kind>(last) : ps5::launcher::second_kind::unknown;
				const bool gated = kind != ps5::launcher::second_kind::unknown;

				if (!fgs.judge_said && gated)
				{
					fgs.judge_said = true;
					ps5::log::info("FRAMEGEN", "Auto: only gameplay seconds (the game running, RPCS3's RSX thread at 0.3 cores or more, no shader, PPU or SPU "
						"compiling, 20 s or more after the first frame) turn frame generation on; films, menus, loads and compiles under 50 fps pause its "
						"counts (at 50 or more they count toward the 20 s at ~60, as before)");
				}

				const judge_t::step st = fgs.judge.add(dt_ms, waited_ms, limited_to_30, kind);
				// " (12 s of films, menus, loads or compiles in between left out)"
				const std::string left_out = st.left_out >= 1.0 ? fmt::format(" (%.0f s of films, menus, loads or compiles in between left out)", st.left_out) : std::string();
				const char* const secs = gated ? "gameplay seconds" : "s";

				switch (st.act)
				{
				case judge_t::action::turn_on:
					if (!ps5::framegen::auto_switch(true))
					{
						break;
					}

					if (st.reason == judge_t::why::capped_at_30)
					{
						ps5::log::info("FRAMEGEN", "%s: frame generation on: a frame limit of 30 holds the game at 30 fps with or without it on the %.2f Hz display", who, hz_auto);
					}
					else if (st.reason == judge_t::why::check_30)
					{
						ps5::log::info("FRAMEGEN", "%s: the check: the game ran at %.1f fps by itself%s: frame generation on again; the next check after %.0f s of play with it",
							who, st.rate, left_out.c_str(), st.next_s);
					}
					else if (chosen)
					{
						ps5::log::info("FRAMEGEN", "On: frame generation on: the game ran at %.1f fps by itself for %.0f s in a row (under 50) on the %.2f Hz display; a check "
							"after %.0f s of play with it turns it off for a few seconds to see whether the game runs at 50 or more by itself", st.rate, st.seconds,
							hz_auto, st.next_s);
					}
					else
					{
						ps5::log::info("FRAMEGEN", "Auto: frame generation on: the game ran at %.1f fps by itself for %.0f %s in a row (31.5 or less)%s on the %.2f Hz display, "
							"where frame generation shows twice its frames and costs it none; a check after %.0f s of play with it turns it off for a few seconds to see "
							"whether the game would run faster", st.rate, st.seconds, secs, left_out.c_str(), hz_auto, st.next_s);
					}

					break;
				case judge_t::action::turn_off:
					if (!ps5::framegen::auto_switch(false))
					{
						break;
					}

					ps5::log::info("FRAMEGEN", "%s: a check: frame generation off for a few seconds to see the game's own frame rate (%s)", who,
						st.reason == judge_t::why::check_missed ? fmt::format("with it the game ran at %.1f fps for %.0f s: frames of three refreshes, not two",
							st.rate, st.seconds).c_str() :
						st.reason == judge_t::why::check_hint ? "RPCS3's frame limiter slept through much of each frame for 10 s: the game may be ready faster" :
						fmt::format("frame generation has been on for %.0f s of play", st.seconds).c_str());
					break;
				case judge_t::action::end_off:
					if (!ps5::framegen::auto_off_for_run())
					{
						break;
					}

					if (st.reason == judge_t::why::check_missed_off)
					{
						ps5::log::info("FRAMEGEN", "Auto: frame generation off for this run: by itself the game ran a steady %.1f fps, with it %.1f (its frames missed the "
							"display's refreshes)", st.rate, st.with_fg);
					}
					else
					{
						ps5::log::info("FRAMEGEN", "Auto: frame generation off for this run: the game ran at %.1f fps by itself for %.0f s (50 or more)%s: on the %.2f Hz "
							"display frame generation would hold it at 30, and a game that counts its time in frames would run at half speed", st.rate, st.seconds,
							left_out.c_str(), hz_auto);
					}

					break;
				case judge_t::action::none:
					if (chosen && (st.reason == judge_t::why::check_faster || st.reason == judge_t::why::runs_at_60))
					{
						ps5::log::info("FRAMEGEN", "On: %sthe game ran at %.1f fps by itself and keeps its real frames: on the %.2f Hz display frame generation would hold it "
							"at 30 (on after %.0f s in a row under 50)", st.reason == judge_t::why::check_faster ? "the check: " : "", st.rate, hz_auto, fgs.judge.on_after());
					}
					else if (st.reason == judge_t::why::check_faster)
					{
						ps5::log::info("FRAMEGEN", "Auto: the check: the game ran at %.1f fps by itself%s: frame generation stays off (on again after 30 %s at 31.5 or less "
							"by itself)", st.rate, left_out.c_str(), secs);
					}

					break;
				}
			}
		}

		// PS5SX3 TB23 (AI-assisted; the #bugs forum, 2026-11-06: "Frame limit 120 on a 120 Hz TV with VRR draws only about 60, infinite gives
		// 119-120"): at a display of 100 Hz or more Auto turns frame generation on for every game, and its latency hold keeps the game at half
		// the display's rate. A game whose own frame limit asks for more (120, or the display's rate) gets its real frames instead: Auto leaves
		// frame generation off for the run. A choice (On in Settings or the game's row, ps5.yml, a Title Step) still wins.
		if (!fgs.saved && ps5::framegen::wanted() && ps5::framegen::set_by_auto() && ps5::video::last_display_mode().hz >= 100.0 &&
			(g_cfg.video.frame_limit.get() == frame_limit_type::_120 || g_cfg.video.frame_limit.get() == frame_limit_type::display_rate))
		{
			ps5::framegen::set_wanted(false);
			ps5::log::info("FRAMEGEN", "Auto: frame generation off for the run: the game's frame limit (%s) asks for the %.2f Hz display's real frames",
				fmt::format("%s", g_cfg.video.frame_limit.get()).c_str(), ps5::video::last_display_mode().hz);
		}

		const bool want = ps5::framegen::wanted() && !fgs.failed;
		// Auto's checks turn it off for a few seconds and mostly on again. The display stays as it is through them: a console's surface offers FIFO
		// alone and gave both kinds of swapchain the same three images (the logs of 10 consoles), so each check made that swapchain twice, the
		// device idle for it. A person's On keeps the display from the start, also while it waits for the game to run under 50. (AI-assisted)
		const bool hold_display = want || (!fgs.failed && ps5::framegen::auto_may_change() &&
			(ps5::framegen::chosen_on() || fgs.judge.state() == ps5::launcher::auto_judge::phase::checking));

		if (hold_display != fgs.display_held)
		{
			fgs.display_held = hold_display;

			if (hold_display)
			{
				fgs.saved_vsync = g_cfg.video.vsync.get();
				g_cfg.video.vsync.set(vsync_mode::full);
			}
			else
			{
				ps5_framegen_put_back_vsync(fgs);
			}
		}

		if (want != fgs.active)
		{
			fgs.active = want;
			fgs.reset_next = true;

			if (want && !fgs.saved)
			{
				fgs.saved = true;
				fgs.saved_limit = g_cfg.video.frame_limit.get();
				fgs.saved_second_limit = g_cfg.video.second_frame_limit.get();
				fgs.applied_limit = umax;
				fgs.applied_second_limit = -1.0;
			}
			else if (!want && fgs.saved)
			{
				g_cfg.video.frame_limit.set(ps5_framegen_own_limit(fgs));
				fgs.saved = false;
				g_cfg.video.second_frame_limit.set(fgs.saved_second_limit);
			}

			fgs.last_flip = {};
			fgs.interval_ms = 0.0;
			fgs.stat_start = std::chrono::steady_clock::now();
			fgs.stat_flips = fgs.stat_generated = fgs.stat_presents = 0;

			if (!want)
			{
				ps5::log::info("FRAMEGEN", "frame generation off (frame limit %s, V-Sync %s)", fmt::format("%s", g_cfg.video.frame_limit.get()).c_str(),
					fmt::format("%s", g_cfg.video.vsync.get()).c_str());
			}
		}

		// m73b: "Frame Generation Limit" (also switched in a run): 0 puts back the game's own frame limit
		if (fgs.active && fgs.saved && ps5::framegen::limit() != fgs.applied_limit)
		{
			const bool first = fgs.applied_limit == umax;
			fgs.applied_limit = ps5::framegen::limit();
			g_cfg.video.frame_limit.set(fgs.applied_limit ? ps5_framegen_limit_type(fgs.applied_limit) : fgs.saved_limit);
			fgs.interval_ms = 0.0;
			ps5::log::info("FRAMEGEN", "frame generation %s (frame limit %s%s, V-Sync %s)", first ? "on" : "limit changed",
				fmt::format("%s", g_cfg.video.frame_limit.get()).c_str(), fgs.applied_limit ? "" : ": the game's own rate",
				fmt::format("%s", g_cfg.video.vsync.get()).c_str());
		}

		// (An On that still waits gets its interpolator built here at the game's first frames, as when it was on from the start: its shaders take
		// about 0.4 s when they are not compiled yet, a hitch in the middle of the game.)
		if ((fgs.active || (fgs.display_held && !fgs.fg)) && image_to_flip && !image_to_flip2 && queue_ok && !swapchain_unavailable &&
			m_vsync_mode == vsync_mode::full)
		{
			const u32 w = m_swapchain_dims.width;
			const u32 h = m_swapchain_dims.height;

			if (!fgs.fg || fgs.fg->width() != w || fgs.fg->height() != h)
			{
				if (fgs.fg)
				{
					vkDeviceWaitIdle(*m_device);
					// m73c: the calibration's framebuffers on its frames go first
					vk::remove_framebuffers_with_image(fgs.fg->frame_image());
					vk::remove_framebuffers_with_image(fgs.fg->previous_image());
					fgs.fg->destroy();
				}
				else
				{
					fgs.fg = std::make_unique<ps5::framegen::interpolator>();
				}

				std::string error;
				const auto t0 = std::chrono::steady_clock::now();

				if (!fgs.fg->create(m_device->gpu(), *m_device, w, h, error))
				{
					ps5::log::error("FRAMEGEN", "could not start at %ux%u: %s; frame generation stays off in this game", w, h, error.c_str());
					fgs.failed = true;
					fgs.fg.reset();
				}
				else
				{
					ps5::log::info("FRAMEGEN", "ready for %ux%u in %.0f ms (display %.2f Hz; method %s)", w, h,
						std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), ps5::video::last_display_mode().hz,
						ps5::framegen::method_name(ps5::framegen::wanted_method()));
				}

				fgs.reset_next = true;

				if (fgs.acquire_semaphores.empty() && fgs.fg)
				{
					fgs.device = *m_device;
					VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};

					for (u32 i = 0; i < 16; i++)
					{
						VkSemaphore a = VK_NULL_HANDLE, p = VK_NULL_HANDLE;
						vkCreateSemaphore(*m_device, &sci, nullptr, &a);
						vkCreateSemaphore(*m_device, &sci, nullptr, &p);
						fgs.acquire_semaphores.push_back(a);
						fgs.present_semaphores.push_back(p);
					}
				}
			}

			if (fgs.active && fgs.fg && fgs.fg->ready())
			{
				// TB19.6: while this block uses the interpolator, ps5_framegen_drop_for_memory leaves it alone
				struct busy_mark
				{
					bool& flag;
					explicit busy_mark(bool& f) : flag(f) { flag = true; }
					~busy_mark() { flag = false; }
				} busy_scope(fgs.busy);

				if (vk::is_renderpass_open(*m_current_command_buffer))
				{
					close_render_pass();
				}

				ps5::framegen::interpolator& fg = *fgs.fg;
				fg.set_debug_view(ps5::framegen::debug());
				fg.prepare(*m_current_command_buffer);

				// This frame, scaled to the display as the plain path below scales it (bilinear, black borders around another aspect).
				areai area = {0, 0, s32(w), s32(h)};

				if (!g_cfg.video.stretch_to_display_area)
				{
					area = static_cast<areai>(avconfig.aspect_convert_region({buffer_width, buffer_height}, m_swapchain_dims));
				}

				const VkImageSubresourceRange color_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

				if (area.x1 || area.y1 || area.x2 != s32(w) || area.y2 != s32(h))
				{
					const VkClearColorValue black{};
					vkCmdClearColorImage(*m_current_command_buffer, fg.frame_image(), VK_IMAGE_LAYOUT_GENERAL, &black, 1, &color_range);
					VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
					mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
					vkCmdPipelineBarrier(*m_current_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
				}

				// PS5SX3 (2026-11-15): with FSR as the Output Scaling Mode the frame frame generation reads is FSR's upscale too, as the
				// plain path's frames are; it used to be a bilinear blit, so the generated frames were softer than the game's own and the
				// picture flickered between the two (TB19.8-TB21 reports: 4,307 FSR sessions below 300% had frame generation on or Auto).
				// Nearest blits with the nearest filter for the same reason.
				vk::viewable_image* fg_source = image_to_flip;
				s32 fg_source_w = s32(buffer_width), fg_source_h = s32(buffer_height);
				select_upscaler();
				const bool fg_fsr = m_output_scaling == output_scaling_mode::fsr || m_output_scaling == output_scaling_mode::fsr4 ||
					m_output_scaling == output_scaling_mode::nis || m_output_scaling == output_scaling_mode::sgsr; // (an upscaler pass of its own)
				const VkFilter fg_filter = m_output_scaling == output_scaling_mode::nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;

				// (FSR's pass decides: an upscale when the frame is smaller than the area, its sharpening alone when it is the same size, the
				// frame itself otherwise)
				if (fg_fsr && !avconfig.stereo_enabled)
				{
					VkImageBlit request = {};
					request.srcSubresource = {image_to_flip->aspect(), 0, 0, 1};
					request.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
					request.srcOffsets[1] = {s32(buffer_width), s32(buffer_height), 1};
					request.dstOffsets[1] = {area.x2 - area.x1, area.y2 - area.y1, 1};

					vk::viewable_image* upscaled = m_upscaler->scale_output(*m_current_command_buffer, image_to_flip, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, request, UPSCALE_LEFT_VIEW);

					if (upscaled && upscaled != image_to_flip)
					{
						// FSR's compute passes wrote it in GENERAL; the blit or the calibration pass below reads it (change_image_layout's
						// barrier out of GENERAL waits for transfer and colour writes only).
						VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
						mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
						mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
						vkCmdPipelineBarrier(*m_current_command_buffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
							0, 1, &mb, 0, nullptr, 0, nullptr);
						fg_source = upscaled;
						fg_source_w = area.x2 - area.x1;
						fg_source_h = area.y2 - area.y1;

						if (!fgs.fsr_logged)
						{
							fgs.fsr_logged = true;
							ps5::log::info("FRAMEGEN", "the frames it reads are FSR's upscale (%ux%u to %dx%d), as the game's own frames on screen", buffer_width, buffer_height,
								fg_source_w, fg_source_h);
						}
					}
				}

				// m73c: the frame as the plain path below puts it on screen: through RPCS3's output calibration (the game's video out
				// gamma, a limited RGB range) when that path uses it, else scaled the same way. m73b blitted it raw, so when a game
				// sets a gamma (GTA IV does) the generated frames missed the correction the game's own frames got, and every other
				// frame on screen was brighter or darker (the owner: "on gta its like the bg is flickering").
				const bool full_rgb = g_cfg.video.full_rgb_range_output.get();

				if (!full_rgb || !rsx::fcmp(avconfig.gamma, 1.f))
				{
					constexpr VkFormat format = ps5::framegen::interpolator::k_format;
					vk::change_image_layout(*m_current_command_buffer, fg.frame_image(), VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, color_range);
					const VkRenderPass pass = vk::get_renderpass(*m_device, vk::get_renderpass_key(format));
					vk::framebuffer_holder* fbo = vk::get_framebuffer(*m_device, w, h, VK_FALSE, pass, format, fg.frame_image());
					fbo->add_ref();
					rsx::simple_array<vk::viewable_image*> sources;
					sources.push_back(fg_source);
					vk::get_overlay_pass<vk::video_out_calibration_pass>()->run(*m_current_command_buffer, areau(area), fbo, sources, avconfig.gamma, !full_rgb, false, pass);
					fbo->release();
					vk::change_image_layout(*m_current_command_buffer, fg.frame_image(), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, color_range);

					if (!fgs.calibration_logged)
					{
						fgs.calibration_logged = true;
						ps5::log::info("FRAMEGEN", "the game's frames get RPCS3's output calibration (gamma %.3f, %s RGB range): the frames it reads too", static_cast<double>(avconfig.gamma.load()),
							full_rgb ? "full" : "limited");
					}
				}
				else
				{
					fg_source->push_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
					VkImageBlit scale{};
					scale.srcSubresource = {fg_source->aspect(), 0, 0, 1};
					scale.srcOffsets[1] = {fg_source_w, fg_source_h, 1};
					scale.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
					scale.dstOffsets[0] = {area.x1, area.y1, 0};
					scale.dstOffsets[1] = {area.x2, area.y2, 1};
					vkCmdBlitImage(*m_current_command_buffer, fg_source->value, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fg.frame_image(), VK_IMAGE_LAYOUT_GENERAL,
						1, &scale, fg_filter);
					fg_source->pop_layout(*m_current_command_buffer);
				}

				// m74: "Frame Generation Multiplier": the frames generated between two of the game's (2: one, 3: two, 4: three) at most:
				// as many as the game's frame interval has refreshes, less one (30 fps on 120 Hz: 3, 40: 2, 45 or 60: 1), so that each is
				// shown one refresh, evenly spaced. A game slower than the multiplier wants would otherwise get its generated frames
				// bunched together and its own frame held for the rest (x3 at 30 fps: 1/3, 2/3, 1, 1).
				{
					const u32 most = ps5::framegen::multiplier() - 1;
					const double hz_now = ps5::video::last_display_mode().hz;
					const double refreshes = (fgs.interval_ms > 0.0 && hz_now > 90.0) ? fgs.interval_ms * hz_now / 1000.0 : 0.0;
					u32 k = fgs.generated ? std::min(fgs.generated, most) : most;

					if (most <= 1 || hz_now <= 90.0)
					{
						k = 1;
					}
					else if (refreshes > 0.0)
					{
						while (k < most && refreshes >= k + 1.9) k++;
						while (k > 1 && refreshes < k + 0.8) k--;
					}

					fgs.generated = k;
					fg.set_generated(k);
				}
				ps5_screen_work.begin(*m_current_command_buffer, "frame generation");
				const bool made = fg.record(*m_current_command_buffer, fgs.reset_next);
				ps5_screen_work.begin(*m_current_command_buffer, "copies and menus");
				fgs.reset_next = false;

				// m73b: the pacing. The game's frame interval in refreshes (n); the generated frame takes about half of it: once
				// from n = 2 (60 fps on 120 Hz) to under 3.8 (45 fps is 2.67), twice from 3.8 (30 fps is 4.0) to under 5.8, three
				// times above if the swapchain has 5 images (ps5_latency.h, most_repeats), with a margin before it goes back down so that a
				// game held at 30 does not flap between 1 and 2.
				// Too many would make the presents wait for the display and slow the game down; the interval then grows less than
				// the presents need, and the count comes back down. At 60 Hz once.
				const double hz = ps5::video::last_display_mode().hz;
				const auto now = std::chrono::steady_clock::now();

				if (fgs.last_flip != std::chrono::steady_clock::time_point{})
				{
					const double dt = std::chrono::duration<double, std::milli>(now - fgs.last_flip).count();

					if (dt > 4.0 && dt < 250.0)
					{
						fgs.interval_ms = fgs.interval_ms > 0.0 ? fgs.interval_ms * 0.85 + dt * 0.15 : dt;
					}
				}

				fgs.last_flip = now;

				if (hz <= 90.0 || hz <= 0.0)
				{
					fgs.repeats = 1;
				}
				else if (fgs.interval_ms <= 0.0)
				{
					fgs.repeats = fgs.applied_limit && fgs.applied_limit <= 30 ? 2 : 1;
				}
				else
				{
					const double half = fgs.interval_ms * hz / 1000.0 / 2.0;
					const u32 most_repeats = ps5::latency::most_repeats(m_swapchain->get_swap_image_count());
					while (fgs.repeats < most_repeats && half >= fgs.repeats + 0.9) fgs.repeats++;
					while (fgs.repeats > 1 && half < fgs.repeats - 0.2) fgs.repeats--;
				}

				// m74: the latency. Where a game frame brings as many presents as it has refreshes (60 fps on a 120 Hz display: the
				// generated frame and the game's, one refresh each; 30 fps on 60 Hz), nothing is left over to drain the swapchain's queue
				// (FIFO, 4 images), so a game a hair faster than the display (60 against 59.94) fills it, and from then on every frame is
				// shown three refreshes later (25 ms at 120 Hz). Such a game is held a hair under the display's rate instead (RPCS3's
				// second frame limit): the queue stays empty, and once in a while (every 20 s or so) a refresh shows an image twice.
				// Elsewhere (30 fps on 120 Hz: 3 presents for 4 refreshes) the queue empties every frame anyway.
				if (hz > 0.0)
				{
					double cap = 0.0;
					const frame_limit_type limit_type = fgs.applied_limit ? ps5_framegen_limit_type(fgs.applied_limit) : fgs.saved_limit;

					switch (limit_type)
					{
					case frame_limit_type::_30: cap = 30.0; break;
					case frame_limit_type::_50: cap = 50.0; break;
					case frame_limit_type::_60: cap = 60.0; break;
					case frame_limit_type::_120: cap = 120.0; break;
					case frame_limit_type::display_rate: cap = hz; break;
					case frame_limit_type::_auto: cap = static_cast<double>(g_cfg.video.vblank_rate); break;
					default: cap = 0.0; break;
					}

					// TB11: RSXThread.cpp's limiter runs these at 1000/1001 with the vblank at 59.94 Hz (ps5/video/ps5_latency.h)
					if (g_cfg.video.vblank_ntsc && (limit_type == frame_limit_type::_30 || limit_type == frame_limit_type::_60 || limit_type == frame_limit_type::_120 ||
						limit_type == frame_limit_type::_auto))
					{
						cap = ps5::latency::ntsc_limit(cap);
					}

					// m74: a limit of another rate (40) is the second frame limit itself
					const bool custom = ps5_framegen_custom_limit(fgs.applied_limit);
					if (custom)
					{
						cap = fgs.applied_limit;
					}

					// the user's own second frame limit applies as RPCS3's limiter applies it (the lower of the two)
					if (fgs.saved_second_limit >= 0.1 && !custom && (cap <= 0.0 || fgs.saved_second_limit < cap))
					{
						cap = fgs.saved_second_limit;
					}

					// m74: several frames generated (the multiplier) are shown one refresh each, then the game's. No limit at all (Off,
					// Infinite, PS3 native) counts as tight: V-Sync alone would hold the game at the display and keep the queue full.
					// (PS5SX3 TB18: under the hold PS3 Native's flip still waits for its vblank, RSXThread.cpp: the first vblank at or after the hold's
					// time.)
					const double presents = fg.generated() > 1 ? fg.generated() + 1.0 : fgs.repeats + 1.0;
					const bool tight = cap <= 0.0 || hz / cap - presents < 0.25;
					const f64 held = cap > 0.0 ? std::min(hz / presents - 0.05, cap) : hz / presents - 0.05;
					const f64 want_second = tight ? held : custom ? cap : fgs.saved_second_limit;

					if (want_second != fgs.applied_second_limit)
					{
						fgs.applied_second_limit = want_second;
						g_cfg.video.second_frame_limit.set(want_second);

						if (tight)
						{
							ps5::log::info("FRAMEGEN", "latency: %.0f presents a game frame at up to %.0f fps (0: no limit) fill every refresh of %.2f Hz: the game is held at %.2f fps so that the swapchain's queue stays empty",
								presents, cap, hz, want_second);
						}
					}
				}

				fgs.stat_flips++;

				if (made)
				{
					const u32 repeats = fgs.repeats;
					const auto present_layout = m_swapchain->get_optimal_present_layout();
					fgs.stat_generated++;

					// m73e: a frame dump (ps5/video/ps5_framedump.h) takes the generated frame too, flagged, before the game's frame it
					// is shown before: the same part of the picture, scaled down the same way.
					if (ps5::framedump::want())
					{
						const u32 dump_w = ps5::framedump::width();
						const u32 dump_h = std::max<u32>(2, (dump_w * buffer_height / std::max<u32>(1, buffer_width)) & ~1u);
						const usz dump_size = usz{dump_w} * dump_h * 4;

						if (m_ps5_framedump_img && (m_ps5_framedump_img->width() != dump_w || m_ps5_framedump_img->height() != dump_h))
						{
							vk::get_resource_manager()->dispose(m_ps5_framedump_img);
						}

						if (!m_ps5_framedump_img)
						{
							m_ps5_framedump_img = std::make_unique<vk::image>(*m_device, m_device->get_memory_mapping().device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
								VK_IMAGE_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, dump_w, dump_h, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
								VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
								0, VMM_ALLOCATION_POOL_SYSTEM);
						}

						vk::buffer dump_buf(*m_device, utils::align(dump_size, 0x10000), m_device->get_memory_mapping().host_visible_coherent,
							VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, VMM_ALLOCATION_POOL_UNDEFINED);

						m_ps5_framedump_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
						VkImageBlit shrink{};
						shrink.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
						shrink.srcOffsets[0] = {area.x1, area.y1, 0};
						shrink.srcOffsets[1] = {area.x2, area.y2, 1};
						shrink.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
						shrink.dstOffsets[1] = {s32(dump_w), s32(dump_h), 1};
						vkCmdBlitImage(*m_current_command_buffer, fg.output_image(), VK_IMAGE_LAYOUT_GENERAL, m_ps5_framedump_img->value, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
							1, &shrink, VK_FILTER_LINEAR);
						m_ps5_framedump_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

						VkBufferImageCopy region{};
						region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
						region.imageSubresource.layerCount = 1;
						region.imageExtent = {dump_w, dump_h, 1};
						vk::copy_image_to_buffer(*m_current_command_buffer, m_ps5_framedump_img.get(), &dump_buf, region);

						flush_command_queue(true);
						const auto pixels = dump_buf.map(0, dump_size);
						ps5::framedump::put(pixels, dump_w, dump_h, true, true);
						dump_buf.unmap();
					}

					// m74: the queue was found full at the last present (it had to wait for an image): this frame's generated frame is
					// left out, so the queue comes down by one instead of every frame staying that much later
					// m74: several frames generated are shown one refresh each, in order (the later ones made just before their present)
					const u32 generated = fg.generated();
					const u32 shown = fgs.backlog ? 0u : generated > 1 ? generated : repeats;

					if (fgs.backlog)
					{
						fgs.backlog = false;
						fgs.stat_backlog_skips++;
					}

					for (u32 r = 0; r < shown; r++)
					{
						const u32 k = fgs.next_semaphore++ % static_cast<u32>(fgs.acquire_semaphores.size());
						const VkSemaphore acquire_sem = fgs.acquire_semaphores[k];
						const VkSemaphore present_sem = fgs.present_semaphores[k];
						u32 index = umax;
						const auto acquire_start = std::chrono::steady_clock::now();
						ps5::rsxtime::picture_wait ps5_time(m_ps5_pictures, m_swapchain->get_swap_image_count(), true);

						if (const VkResult status = m_swapchain->acquire_next_swapchain_image(acquire_sem, 100000000ull, &index);
							(status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) || index == umax)
						{
							fgs.skipped++;
							break;
						}

						ps5_time.stop();

						// The first present of the frame found no image free before a refresh: every image was queued or on screen. (A later
						// one can wait without that: with 3 frames generated, one image on screen, the game's frame's taken in advance and
						// the 3 generated ones are one more than the swapchain's 4.)
						if (const double waited = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - acquire_start).count(); r == 0 && waited > 2.0)
						{
							// PS5SX3 (AI-assisted): with more than 3 images it can also have waited for the GPU while the queue empties by itself (the game's
							// frame takes more refreshes than it brings presents): leaving out a generated frame would only make the motion uneven
							fgs.backlog = m_swapchain->get_swap_image_count() <= 3 ||
								!ps5::latency::queue_drains(fgs.interval_ms * hz / 1000.0, (generated > 1 ? generated : repeats) + 1);
							fgs.stat_waits++;
							fgs.stat_wait_max = std::max(fgs.stat_wait_max, waited);
						}

						if (generated > 1 && r > 0)
						{
							fg.interpolate_next(*m_current_command_buffer, r);
						}

						const VkImage target = m_swapchain->get_image(index);
						vk::change_image_layout(*m_current_command_buffer, target, present_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, color_range);

						VkImageBlit copy{};
						copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
						copy.srcOffsets[1] = {s32(w), s32(h), 1};
						copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
						copy.dstOffsets[1] = {s32(w), s32(h), 1};
						vkCmdBlitImage(*m_current_command_buffer, fg.output_image(), VK_IMAGE_LAYOUT_GENERAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
							1, &copy, VK_FILTER_NEAREST);

						VkImageLayout layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;

						// RPCS3's overlays (the frame rate among them) on this frame too, or they would blink.
						if (m_overlay_manager && m_overlay_manager->has_visible())
						{
							vk::change_image_layout(*m_current_command_buffer, target, layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, color_range);
							layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

							const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
							const VkRenderPass pass = vk::get_renderpass(*m_device, key);
							vk::framebuffer_holder* fbo = vk::get_framebuffer(*m_device, w, h, VK_FALSE, pass, m_swapchain->get_surface_format(), target);
							fbo->add_ref();

							auto ui_renderer = vk::get_overlay_pass<vk::ui_overlay_renderer>();
							std::lock_guard lock(*m_overlay_manager);
							const areau display_area = {0, 0, w, h};

							for (const auto& view : m_overlay_manager->get_views())
							{
								ui_renderer->run(*m_current_command_buffer, view->use_window_space ? display_area : areau(area), fbo, pass, m_texture_upload_buffer_ring_info, *view.get());
							}

							fbo->release();
						}

						vk::change_image_layout(*m_current_command_buffer, target, layout, present_layout, color_range);

						close_and_submit_command_buffer(nullptr, acquire_sem, present_sem, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);

						// m74: with "Multithreaded RSX" the submit is handed to the offload thread: it must have happened before the present
						// waits on its semaphore (and is not on the queue at the same time), as RPCS3's own present() makes sure
						m_current_command_buffer->flush();

						if (const VkResult status = m_swapchain->present(present_sem, index); status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)
						{
							fgs.skipped++;
						}

						m_ps5_pictures.presented(m_current_command_buffer, true);
						fgs.presents++;
						fgs.stat_presents++;
						m_current_command_buffer = m_primary_cb_list.next();
						m_current_command_buffer->reset();
						m_current_command_buffer->begin();
					}
				}

				fg.advance();

				// m73b: the status every 10 s: the game's frame rate, what is shown, the GPU's time for a generated frame
				const double since = std::chrono::duration<double>(now - fgs.stat_start).count();

				if (since >= 10.0)
				{
					double gpu_mean = 0.0, gpu_max = 0.0, gpu_flow = 0.0;
					u32 gpu_count = 0;
					const bool timed = fg.take_gpu_time(gpu_mean, gpu_max, gpu_count, gpu_flow);
					ps5::log::info("FRAMEGEN", "%.1f s: %.1f game frames a second, %.1f shown (x%u; the generated frame %ux, the game's frame every %.2f refreshes at %.2f Hz); GPU %s; queue: %llu waits for an image (most %.1f ms), %llu generated frames left out to shorten it",
						since, fgs.stat_flips / since, (fgs.stat_flips + fgs.stat_generated * fg.generated()) / since, fg.generated() + 1, fg.generated() > 1 ? 1u : fgs.repeats,
						fgs.interval_ms * hz / 1000.0, hz, !timed ? "not timed" :
							fmt::format("%.2f ms a generated frame (optical flow %.2f, interpolation %.2f; most %.2f, %u timed)", gpu_mean, gpu_flow, gpu_mean - gpu_flow, gpu_max, gpu_count).c_str(),
						static_cast<unsigned long long>(fgs.stat_waits), fgs.stat_wait_max, static_cast<unsigned long long>(fgs.stat_backlog_skips));
					fgs.stat_start = now;
					fgs.stat_flips = fgs.stat_generated = fgs.stat_presents = 0;
					fgs.stat_waits = fgs.stat_backlog_skips = 0;
					fgs.stat_wait_max = 0.0;
				}
			}
		}
		else if (fgs.active)
		{
			// A flip it does not take (no picture, a stereo or cross-queue one, V-Sync not yet full): the next one starts afresh.
			fgs.reset_next = true;
		}
	}
#endif

	// Prepare surface for new frame. Set no timeout here so that we wait for the next image if need be
	ensure(m_current_frame->present_image == umax);
	ensure(m_current_frame->swap_command_buffer == nullptr);

	u64 timeout = m_swapchain->get_swap_image_count() <= 2? 0ull: 100000000ull;
#ifdef RPCS3_PLATFORM_PS5
	// TB11: two images on the console (FIFO): the wait for the one on screen is a wait for the next refresh, which the driver can do
	// itself; the spin below (for a desktop driver's quirk) would keep the RSX thread busy for it. And the wait is measured: a full queue
	// makes it long.
	timeout = 100000000ull;
	const auto ps5_acquire_start = std::chrono::steady_clock::now();
	ps5::rsxtime::picture_wait ps5_time(m_ps5_pictures, m_swapchain->get_swap_image_count());
#endif
	while (VkResult status = m_swapchain->acquire_next_swapchain_image(m_current_frame->acquire_signal_semaphore, timeout, &m_current_frame->present_image))
	{
		switch (status)
		{
		case VK_TIMEOUT:
		case VK_NOT_READY:
		{
			// In some cases, after a fullscreen switch, the driver only allows N-1 images to be acquirable, where N = number of available swap images.
			// This means that any acquired images have to be released
			// before acquireNextImage can return successfully. This is despite the driver reporting 2 swap chain images available
			// This makes fullscreen performance slower than windowed performance as throughput is lowered due to losing one presentable image
			// Found on AMD Crimson 17.7.2


			// Whatever returned from status, this is now a spin
			timeout = 0ull;
			check_present_status();
			continue;
		}
		case VK_SUBOPTIMAL_KHR:
			should_reinitialize_swapchain = true;
			break;
		case VK_ERROR_OUT_OF_DATE_KHR:
			rsx_log.warning("vkAcquireNextImageKHR failed with VK_ERROR_OUT_OF_DATE_KHR. Flip request ignored until surface is recreated.");
			swapchain_unavailable = true;
			reinitialize_swapchain();
			ensure(m_current_frame, "Could not reinitialize swapchain after VK_ERROR_OUT_OF_DATE_KHR signal!");
			continue;
		default:
			vk::die_with_error(status);
		}

		if (should_reinitialize_swapchain)
		{
			// Image is valid, new swapchain will be generated later
			break;
		}
	}

	// Confirm that the driver did not silently fail
	ensure(m_current_frame->present_image != umax);
#ifdef RPCS3_PLATFORM_PS5
	ps5_time.stop();
	ps5::latency::note_acquire(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ps5_acquire_start).count());
#endif

	// Calculate output dimensions. Done after swapchain acquisition in case it was recreated.
	areai aspect_ratio;
	if (!g_cfg.video.stretch_to_display_area)
	{
		const auto converted = avconfig.aspect_convert_region({ buffer_width, buffer_height }, m_swapchain_dims);
		aspect_ratio = static_cast<areai>(converted);
	}
	else
	{
		aspect_ratio = { 0, 0, s32(m_swapchain_dims.width), s32(m_swapchain_dims.height) };
	}

#ifdef RPCS3_PLATFORM_PS5
	if (info.emu_flip && image_to_flip)
	{
		ps5_note_flip_resolution(image_to_flip->width(), image_to_flip->height(), m_swapchain_dims.width, m_swapchain_dims.height);
	}

	// m79: the session log asks once a second for the GPU memory RPCS3's memory manager holds (ps5/platform/ps5_sessionlog.h).
	if (ps5::sessionlog::g_vram_wanted.load(std::memory_order_relaxed) && ps5::sessionlog::g_vram_wanted.exchange(false))
	{
		const auto& mapping = m_device->get_memory_mapping();
		ps5::sessionlog::note_vram(vk::vmm_get_application_memory_usage(mapping.device_local), mapping.device_local_total_bytes,
			vk::get_current_mem_allocator()->get_memory_usage());
		// TB6: and all of it, host-visible memory included, and the texture cache's and the surface store's pools (ps5/video/ps5_rsx_memory.h:
		// the session log's vk_mib, tex_mib, rtt_mib).
		ps5::rsxmem::g_counters.vk_bytes.store(vk::vmm_ps5_total_usage(), std::memory_order_relaxed);
		ps5::rsxmem::g_counters.tex_bytes.store(vk::vmm_get_application_pool_usage(vk::VMM_ALLOCATION_POOL_TEXTURE_CACHE), std::memory_order_relaxed);
		ps5::rsxmem::g_counters.rtt_bytes.store(vk::vmm_get_application_pool_usage(vk::VMM_ALLOCATION_POOL_SURFACE_CACHE), std::memory_order_relaxed);
	}
#endif

	// Blit contents to screen..
	VkImage target_image = m_swapchain->get_image(m_current_frame->present_image);
	const auto present_layout = m_swapchain->get_optimal_present_layout();

	const VkImageSubresourceRange subresource_range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
	VkImageLayout target_layout = present_layout;

	VkRenderPass single_target_pass = VK_NULL_HANDLE;
	vk::framebuffer_holder* direct_fbo = nullptr;
	rsx::simple_array<vk::viewable_image*> calibration_src;

	const bool has_overlay = (m_overlay_manager && m_overlay_manager->has_visible());
	const bool user_asked_for_screenshot = g_user_asked_for_screenshot.exchange(false);
	const bool user_is_recording = (g_recording_mode != recording_mode::stopped && m_frame->can_consume_frame());
	const bool need_media_capture = user_asked_for_screenshot || user_is_recording;

	// RPCS3-PS5: `capture` is the copy of the picture made for a screenshot or a recording: a window-space overlay (the HUD's, which is drawn into
	// the display) is laid over that picture, not over a display of another size, where the copy would show a corner of it.
	const auto render_overlays = [&](vk::framebuffer_holder* fbo, const areau& area, bool capture = false)
	{
		if (!has_overlay) return;

		// Lock to avoid modification during run-update chain
		auto ui_renderer = vk::get_overlay_pass<vk::ui_overlay_renderer>();
		std::lock_guard lock(*m_overlay_manager);

		const areau display_area = {0, 0, static_cast<u32>(m_swapchain_dims.width), static_cast<u32>(m_swapchain_dims.height)};
		for (const auto& view : m_overlay_manager->get_views())
		{
			const areau render_area = view->use_window_space && !capture ? display_area : area;
			ui_renderer->run(*m_current_command_buffer, render_area, fbo, single_target_pass, m_texture_upload_buffer_ring_info, *view.get());
		}
	};

	// WARNING: We have to do this here. We cannot touch the acquired image on the CB and then do a hard sync on it before it is submitted to the presentation engine.
	// That introduces a WRITE_AFTER_PRESENT (from the previous present) when we later try to present on a different CB
#ifdef RPCS3_PLATFORM_PS5
	// RPCS3-PS5: after a savestate's boot the image to flip can still belong to another queue family (the upload of the restored
	// surfaces); copying it here on the graphics queue fails push_layout's check and ends the RSX thread. That frame is not captured.
	const bool capture_ok = !image_to_flip || image_to_flip->current_queue_family == VK_QUEUE_FAMILY_IGNORED ||
		image_to_flip->current_queue_family == m_current_command_buffer->get_queue_family();
#else
	constexpr bool capture_ok = true;
#endif

	if (image_to_flip && need_media_capture && capture_ok)
	{
		const usz sshot_size = buffer_height * buffer_width * 4;

		vk::buffer sshot_vkbuf(*m_device, utils::align(sshot_size, 0x100000), m_device->get_memory_mapping().host_visible_coherent,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, VMM_ALLOCATION_POOL_UNDEFINED);

		VkBufferImageCopy copy_info{};
		copy_info.bufferOffset = 0;
		copy_info.bufferRowLength = 0;
		copy_info.bufferImageHeight = 0;
		copy_info.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		copy_info.imageSubresource.baseArrayLayer = 0;
		copy_info.imageSubresource.layerCount = 1;
		copy_info.imageSubresource.mipLevel = 0;
		copy_info.imageOffset.x = 0;
		copy_info.imageOffset.y = 0;
		copy_info.imageOffset.z = 0;
		copy_info.imageExtent.width = buffer_width;
		copy_info.imageExtent.height = buffer_height;
		copy_info.imageExtent.depth = 1;

		vk::image* image_to_copy = image_to_flip;

		if (g_cfg.video.record_with_overlays && has_overlay)
		{
			const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
			single_target_pass = vk::get_renderpass(*m_device, key);
			ensure(single_target_pass != VK_NULL_HANDLE);

			if (m_overlay_recording_img)
			{
				// Validate
				if (m_overlay_recording_img->format() != image_to_flip->format() ||
					m_overlay_recording_img->width() != image_to_flip->width() ||
					m_overlay_recording_img->height() != image_to_flip->height())
				{
					// Dispose correctly
					vk::remove_framebuffers_with_image(m_overlay_recording_img.get());
					vk::get_resource_manager()->dispose(m_overlay_recording_img);
				}
			}

			if (!m_overlay_recording_img)
			{
				m_overlay_recording_img = std::make_unique<vk::image>(*m_device, m_device->get_memory_mapping().device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
					VK_IMAGE_TYPE_2D, image_to_flip->format(), image_to_flip->width(), image_to_flip->height(), 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
					VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
					0, VMM_ALLOCATION_POOL_SYSTEM);
			}

			m_overlay_recording_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
			image_to_flip->push_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

			const areai rect = areai(0, 0, buffer_width, buffer_height);
			vk::copy_image(*m_current_command_buffer, image_to_flip, m_overlay_recording_img.get(), rect, rect);

			image_to_flip->pop_layout(*m_current_command_buffer);
			m_overlay_recording_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

			vk::framebuffer_holder* sshot_fbo = vk::get_framebuffer(*m_device, buffer_width, buffer_height, VK_FALSE, single_target_pass, { m_overlay_recording_img.get() });
			sshot_fbo->add_ref();
			render_overlays(sshot_fbo, areau(rect), true);
			sshot_fbo->release();

			image_to_copy = m_overlay_recording_img.get();
		}

		image_to_copy->push_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		vk::copy_image_to_buffer(*m_current_command_buffer, image_to_copy, &sshot_vkbuf, copy_info);
		image_to_copy->pop_layout(*m_current_command_buffer);

		flush_command_queue(true);
		const auto src = sshot_vkbuf.map(0, sshot_size);
		std::vector<u8> sshot_frame(sshot_size);
		memcpy(sshot_frame.data(), src, sshot_size);
		sshot_vkbuf.unmap();

		const bool is_bgra = image_to_copy->format() == VK_FORMAT_B8G8R8A8_UNORM;

		if (user_asked_for_screenshot)
		{
			m_frame->take_screenshot(std::move(sshot_frame), buffer_width, buffer_height, is_bgra);
		}
		else
		{
			m_frame->present_frame(std::move(sshot_frame), buffer_width * 4, buffer_width, buffer_height, is_bgra);
		}
	}

#ifdef RPCS3_PLATFORM_PS5
	// m52: a frame dump (ps5/video/ps5_framedump.h): the game's picture scaled down on the GPU and read back, as the screenshot above does
	// (before RPCS3's overlays, and here for the same reason: not on the acquired image).
	// Only the game's own flips, and only an image this queue may use now: m52's first run ended in push_layout's queue family check
	// at a flip during the savestate's load (the frame skipped is logged; the burst goes on with the next one).
	const bool ps5_dump_queue_ok = image_to_flip && (image_to_flip->current_queue_family == VK_QUEUE_FAMILY_IGNORED ||
		image_to_flip->current_queue_family == m_current_command_buffer->get_queue_family());

	if (image_to_flip && info.emu_flip && ps5::framedump::want() && !ps5_dump_queue_ok)
	{
		static u32 s_said = 0;

		if (s_said++ < 4)
		{
			rsx_log.error("PS5 frame dump: a frame skipped: its image belongs to queue family %u, this command buffer to %u",
				image_to_flip->current_queue_family, m_current_command_buffer->get_queue_family());
		}
	}

	if (image_to_flip && info.emu_flip && ps5::framedump::want() && ps5_dump_queue_ok)
	{
		const u32 dump_w = ps5::framedump::width();
		const u32 dump_h = std::max<u32>(2, (dump_w * buffer_height / std::max<u32>(1, buffer_width)) & ~1u);
		const usz dump_size = usz{dump_w} * dump_h * 4;

		if (m_ps5_framedump_img && (m_ps5_framedump_img->width() != dump_w || m_ps5_framedump_img->height() != dump_h))
		{
			vk::get_resource_manager()->dispose(m_ps5_framedump_img);
		}

		if (!m_ps5_framedump_img)
		{
			m_ps5_framedump_img = std::make_unique<vk::image>(*m_device, m_device->get_memory_mapping().device_local, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				VK_IMAGE_TYPE_2D, VK_FORMAT_B8G8R8A8_UNORM, dump_w, dump_h, 1, 1, 1, VK_SAMPLE_COUNT_1_BIT,
				VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
				0, VMM_ALLOCATION_POOL_SYSTEM);
		}

		vk::buffer dump_buf(*m_device, utils::align(dump_size, 0x10000), m_device->get_memory_mapping().host_visible_coherent,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, VMM_ALLOCATION_POOL_UNDEFINED);

		m_ps5_framedump_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
		image_to_flip->push_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
		vk::copy_scaled_image(*m_current_command_buffer, image_to_flip, m_ps5_framedump_img.get(),
			areai{0, 0, static_cast<s32>(buffer_width), static_cast<s32>(buffer_height)}, areai{0, 0, static_cast<s32>(dump_w), static_cast<s32>(dump_h)},
			{}, false, VK_FILTER_LINEAR);
		image_to_flip->pop_layout(*m_current_command_buffer);
		m_ps5_framedump_img->change_layout(*m_current_command_buffer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

		VkBufferImageCopy region{};
		region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		region.imageSubresource.layerCount = 1;
		region.imageExtent = {dump_w, dump_h, 1};
		vk::copy_image_to_buffer(*m_current_command_buffer, m_ps5_framedump_img.get(), &dump_buf, region);

		flush_command_queue(true);
		const auto src = dump_buf.map(0, dump_size);
		ps5::framedump::put(src, dump_w, dump_h, true);
		dump_buf.unmap();
	}
#endif

	if (!image_to_flip || aspect_ratio.x1 || aspect_ratio.y1)
	{
		// Clear the window background to black
		VkClearColorValue clear_black {};
		vk::change_image_layout(*m_current_command_buffer, target_image, present_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, subresource_range);
		vkCmdClearColorImage(*m_current_command_buffer, target_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_black, 1, &subresource_range);

		// Prevent WAW on transfer writes
		vk::insert_image_memory_barrier(
			*m_current_command_buffer,
			target_image,
			target_layout,
			target_layout,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_PIPELINE_STAGE_TRANSFER_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT,
			VK_ACCESS_TRANSFER_WRITE_BIT,
			subresource_range
		);

		target_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	}

	select_upscaler();

	if (image_to_flip)
	{
		const bool use_full_rgb_range_output = g_cfg.video.full_rgb_range_output.get();

		if (!use_full_rgb_range_output || !rsx::fcmp(avconfig.gamma, 1.f) || avconfig.stereo_enabled) [[unlikely]]
		{
			if (image_to_flip) calibration_src.push_back(image_to_flip);
			if (image_to_flip2) calibration_src.push_back(image_to_flip2);

			if ((m_output_scaling == output_scaling_mode::fsr || m_output_scaling == output_scaling_mode::fsr4 || m_output_scaling == output_scaling_mode::nis ||
				m_output_scaling == output_scaling_mode::sgsr) && !avconfig.stereo_enabled) // 3D will be implemented later (PS5SX3: NIS, SGSR as FSR)
			{
				// Run upscaling pass before the rest of the output effects pipeline
				// This can be done with all upscalers but we already get bilinear upscaling for free if we just out the filters directly
				VkImageBlit request = {};
				request.srcSubresource = { image_to_flip->aspect(), 0, 0, 1 };
				request.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
				request.srcOffsets[0] = { 0, 0, 0 };
				request.srcOffsets[1] = { s32(buffer_width), s32(buffer_height), 1 };
				request.dstOffsets[0] = { 0, 0, 0 };
				request.dstOffsets[1] = { aspect_ratio.width(), aspect_ratio.height(), 1 };

				for (unsigned i = 0; i < calibration_src.size(); ++i)
				{
					const rsx::flags32_t mode = (i == 0) ? UPSCALE_LEFT_VIEW : UPSCALE_RIGHT_VIEW;
					calibration_src[i] = m_upscaler->scale_output(*m_current_command_buffer, calibration_src[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, request, mode);
				}
			}

			vk::change_image_layout(*m_current_command_buffer, target_image, target_layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, subresource_range);
			target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

			const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
			single_target_pass = vk::get_renderpass(*m_device, key);
			ensure(single_target_pass != VK_NULL_HANDLE);

			direct_fbo = vk::get_framebuffer(*m_device, m_swapchain_dims.width, m_swapchain_dims.height, VK_FALSE, single_target_pass, m_swapchain->get_surface_format(), target_image);
			direct_fbo->add_ref();

			vk::get_overlay_pass<vk::video_out_calibration_pass>()->run(
				*m_current_command_buffer, areau(aspect_ratio), direct_fbo, calibration_src,
				avconfig.gamma, !use_full_rgb_range_output, avconfig.stereo_enabled, single_target_pass);

			direct_fbo->release();
		}
		else
		{
			// Do raw transfer here as there is no image object associated with textures owned by the driver (TODO)
			VkImageBlit rgn = {};
			rgn.srcSubresource = { image_to_flip->aspect(), 0, 0, 1 };
			rgn.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
			rgn.srcOffsets[0] = { 0, 0, 0 };
			rgn.srcOffsets[1] = { s32(buffer_width), s32(buffer_height), 1 };
			rgn.dstOffsets[0] = { aspect_ratio.x1, aspect_ratio.y1, 0 };
			rgn.dstOffsets[1] = { aspect_ratio.x2, aspect_ratio.y2, 1 };

			if (target_layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
			{
				vk::change_image_layout(*m_current_command_buffer, target_image, target_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, subresource_range);
				target_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			}

			m_upscaler->scale_output(*m_current_command_buffer, image_to_flip, target_image, target_layout, rgn, UPSCALE_AND_COMMIT | UPSCALE_DEFAULT_VIEW);
		}
	}

	if (g_cfg.video.debug_overlay || has_overlay)
	{
		if (target_layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
		{
			// Change the image layout whilst setting up a dependency on waiting for the blit op to finish before we start writing
			VkImageMemoryBarrier barrier = {};
			barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
			barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
			barrier.oldLayout = target_layout;
			barrier.image = target_image;
			barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
			barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.subresourceRange = subresource_range;
			vkCmdPipelineBarrier(*m_current_command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_DEPENDENCY_BY_REGION_BIT, 0, nullptr, 0, nullptr, 1, &barrier);

			target_layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}

		if (!direct_fbo)
		{
			const auto key = vk::get_renderpass_key(m_swapchain->get_surface_format());
			single_target_pass = vk::get_renderpass(*m_device, key);
			ensure(single_target_pass != VK_NULL_HANDLE);

			direct_fbo = vk::get_framebuffer(*m_device, m_swapchain_dims.width, m_swapchain_dims.height, VK_FALSE, single_target_pass, m_swapchain->get_surface_format(), target_image);
		}

		direct_fbo->add_ref();

		render_overlays(direct_fbo, areau(aspect_ratio));

		if (g_cfg.video.debug_overlay)
		{
			const auto num_dirty_textures = m_texture_cache.get_unreleased_textures_count();
			const auto texture_memory_size = m_texture_cache.get_texture_memory_in_use() / (1024 * 1024);
			const auto tmp_texture_memory_size = m_texture_cache.get_temporary_memory_in_use() / (1024 * 1024);
			const auto num_flushes = m_texture_cache.get_num_flush_requests();
			const auto num_mispredict = m_texture_cache.get_num_cache_mispredictions();
			const auto num_speculate = m_texture_cache.get_num_cache_speculative_writes();
			const auto num_misses = m_texture_cache.get_num_cache_misses();
			const auto num_unavoidable = m_texture_cache.get_num_unavoidable_hard_faults();
			const auto cache_miss_ratio = static_cast<u32>(ceil(m_texture_cache.get_cache_miss_ratio() * 100));
			const auto num_texture_upload = m_texture_cache.get_texture_upload_calls_this_frame();
			const auto num_texture_upload_miss = m_texture_cache.get_texture_upload_misses_this_frame();
			const auto texture_upload_miss_ratio = m_texture_cache.get_texture_upload_miss_percentage();
			const auto texture_copies_ellided = m_texture_cache.get_texture_copies_ellided_this_frame();
			const auto vertex_cache_hit_count = (info.stats.vertex_cache_request_count - info.stats.vertex_cache_miss_count);
			const auto vertex_cache_hit_ratio = info.stats.vertex_cache_request_count
				? (vertex_cache_hit_count * 100) / info.stats.vertex_cache_request_count
				: 0;
			const auto program_cache_lookups = info.stats.program_cache_lookups_total;
			const auto program_cache_ellided = info.stats.program_cache_lookups_ellided;
			const auto program_cache_ellision_rate = program_cache_lookups
				? (program_cache_ellided * 100) / program_cache_lookups
				: 0;

			rsx::overlays::set_debug_overlay_text(fmt::format(
				"Internal Resolution:      %s\n"
				"RSX Load:                 %3d%%\n"
				"draw calls: %17d\n"
				"submits: %20d\n"
				"draw call setup: %12dus\n"
				"vertex upload time: %9dus\n"
				"texture upload time: %8dus\n"
				"draw call execution: %8dus\n"
				"submit and flip: %12dus\n"
				"Unreleased textures: %8d\n"
				"Texture cache memory: %7dM\n"
				"Temporary texture memory: %3dM\n"
				"Flush requests: %13d  = %2d (%3d%%) hard faults, %2d unavoidable, %2d misprediction(s), %2d speculation(s)\n"
				"Texture uploads: %12u (%u from CPU - %02u%%, %u copies avoided)\n"
				"Vertex cache hits: %10u/%u (%u%%)\n"
				"Program cache lookup ellision: %u/%u (%u%%)",
				info.stats.framebuffer_stats.to_string(resolution_scaling_config, !backend_config.supports_hw_msaa),
				get_load(), info.stats.draw_calls, info.stats.submit_count, info.stats.setup_time, info.stats.vertex_upload_time,
				info.stats.textures_upload_time, info.stats.draw_exec_time, info.stats.flip_time,
				num_dirty_textures, texture_memory_size, tmp_texture_memory_size,
				num_flushes, num_misses, cache_miss_ratio, num_unavoidable, num_mispredict, num_speculate,
				num_texture_upload, num_texture_upload_miss, texture_upload_miss_ratio, texture_copies_ellided,
				vertex_cache_hit_count, info.stats.vertex_cache_request_count, vertex_cache_hit_ratio,
				program_cache_ellided, program_cache_lookups, program_cache_ellision_rate)
			);
		}

		direct_fbo->release();
	}

	if (target_layout != present_layout)
	{
		vk::change_image_layout(*m_current_command_buffer, target_image, target_layout, present_layout, subresource_range);
	}

	queue_swap_request();

	m_frame_stats.flip_time = m_profiler.duration();

#ifdef RPCS3_PLATFORM_PS5
	if (info.emu_flip)
	{
		ps5_gpuprof_rsx_frame(info.stats.draw_calls, info.stats.submit_count, info.stats.setup_time, info.stats.vertex_upload_time, info.stats.textures_upload_time,
			info.stats.draw_exec_time, m_frame_stats.flip_time, info.stats.vertex_cache_request_count, info.stats.vertex_cache_miss_count,
			info.stats.program_cache_lookups_total, info.stats.program_cache_lookups_ellided);
	}
#endif

	m_frame->flip(m_context);
	rsx::thread::flip(info);

	// Data sync
	const rsx::surface_scaling_config_t active_res_scaling_config =
	{
		.scale_percent = static_cast<u16>(g_cfg.video.resolution_scale_percent),
		.min_scalable_dimension = static_cast<u16>(g_cfg.video.min_scalable_dimension),
	};
	if (m_draw_fbo && active_res_scaling_config != this->resolution_scaling_config)
	{
		// PS5SX3 (AI-assisted): the current framebuffer is made of the surfaces that are replaced below. A game that goes on drawing to the same target
		// never set up another one (prepare_rtts: ignore_change): it drew into the old surfaces, and when these were freed a few frames later the
		// framebuffer went with them (~drawable_surface_t), still in use. Beginning a render pass with it wrote into freed memory, and the next
		// allocation of that size crashed. Without a framebuffer the next draw or clear sets one up.
		m_draw_fbo->release();
		m_draw_fbo = nullptr;

		// The texture units too: m_samplers_dirty only reaches those that the next draw uses, the others would keep pointing to the old surfaces.
		m_textures_dirty.fill(true);
		m_vertex_textures_dirty.fill(true);
	}

#ifdef RPCS3_PLATFORM_PS5
	ps5_sync_resolution_scale(active_res_scaling_config); // above
#else
	if (active_res_scaling_config != this->resolution_scaling_config)
	{
		// First, try to reclaim any memory since the res scale upgrade is so memory intensive
		if (const auto severity = vk::vmm_determine_memory_load_severity();
			severity > rsx::problem_severity::low && m_rtts.handle_memory_pressure(*m_current_command_buffer, severity))
		{
			flush_command_queue(true);
		}

		// Then apply the change
		m_rtts.sync_scaling_config(*m_current_command_buffer, active_res_scaling_config);
		this->resolution_scaling_config = active_res_scaling_config;

		// Finally reclaim any unused resources
		if (const auto severity = vk::vmm_determine_memory_load_severity();
			severity > rsx::problem_severity::low && m_rtts.handle_memory_pressure(*m_current_command_buffer, severity))
		{
			flush_command_queue(true);
		}
	}
#endif
}
