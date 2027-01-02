#include "stdafx.h"
#ifdef RPCS3_PLATFORM_PS5
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/video/ps5_rsx_time.h"
#endif
#include "VKCommandStream.h"
#include "VKResourceManager.h"
#include "vkutils/descriptors.h"
#include "vkutils/sync.h"

#include "Emu/IdManager.h"
#include "Emu/RSX/RSXOffload.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/system_config.h"

#ifdef RPCS3_PLATFORM_PS5
#include "VKGSRender.h"
#include "ps5/platform/ps5_guest_state_text.h"
#include "ps5/video/ps5_chip_pieces.h"
#include "ps5/video/ps5_vkq.h"
#endif

namespace vk
{
	// global submit guard to prevent race condition on queue submit
	shared_mutex g_submit_mutex;

	void acquire_global_submit_lock()
	{
		g_submit_mutex.lock();
	}

	void release_global_submit_lock()
	{
		g_submit_mutex.unlock();
	}

	FORCE_INLINE
	static void queue_submit_impl(const queue_submit_t& submit_info)
	{
		ensure(submit_info.pfence);
#ifdef RPCS3_PLATFORM_PS5
		const ps5::rsxtime::gpu_wait ps5_time(ps5::rsxtime::part::none); // the RSX thread's own work; `others` on the offload thread
#endif
		acquire_global_submit_lock();
		VkSubmitInfo info
		{
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.pNext = nullptr,
			.waitSemaphoreCount = submit_info.wait_semaphores_count,
			.pWaitSemaphores = submit_info.wait_semaphores.data(),
			.pWaitDstStageMask = submit_info.wait_stages.data(),
			.commandBufferCount = 1,
			.pCommandBuffers = &submit_info.commands,
			.signalSemaphoreCount = submit_info.signal_semaphores_count,
			.pSignalSemaphores = submit_info.signal_semaphores.data()
		};

#ifdef RPCS3_PLATFORM_PS5
		const u64 fp_start = ps5::frameprof::now();
#endif
		vkQueueSubmit(submit_info.queue, 1, &info, submit_info.pfence->handle);
#ifdef RPCS3_PLATFORM_PS5
		ps5::frameprof::add_timed(ps5::frameprof::event::vk_submit, fp_start); // m57
#endif
		release_global_submit_lock();

		// Signal fence
		submit_info.pfence->signal_flushed();
	}

	void queue_submit(const queue_submit_t& submit_info, VkBool32 flush)
	{
		rsx::get_current_renderer()->get_stats().submit_count++;

		// Access to this method must be externally synchronized.
		// Offloader is guaranteed to never call this for async flushes.
		vk::descriptors::flush();

		if (!flush && g_cfg.video.multithreaded_rsx)
		{
			auto packet = new queue_submit_t(submit_info);
			g_fxo->get<rsx::dma_manager>().backend_ctrl(rctrl_queue_submit, packet);
		}
		else
		{
			queue_submit_impl(submit_info);
		}
	}

	void queue_submit(const queue_submit_t* packet)
	{
		// Flush-only version used by asynchronous submit processing (MTRSX)
		queue_submit_impl(*packet);
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 (AI-assisted): the memory the graphics chip leaves its numbers in (ps5/video/ps5_chip_pieces.h)
	static std::unique_ptr<vk::buffer> g_ps5_chip_memory;

	void ps5_chip_start(const vk::render_device& dev)
	{
		// Not with the Vulkan Command Worker: it records the graphics thread's commands on a thread of its own, and does not know this one
		if (_vkCmdWriteBufferMarkerAMD && !ps5::vkq::installed())
		{
			g_ps5_chip_memory = std::make_unique<vk::buffer>(dev, 4096, dev.get_memory_mapping().host_visible_coherent, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
				VK_BUFFER_USAGE_TRANSFER_DST_BIT, 0, VMM_ALLOCATION_POOL_SYSTEM);
			ps5::chip::g_recorder.reset(static_cast<volatile u32*>(g_ps5_chip_memory->map(0, VK_WHOLE_SIZE)));
		}
	}

	void ps5_chip_stop()
	{
		ps5::chip::g_recorder.reset(nullptr);

		if (g_ps5_chip_memory)
		{
			g_ps5_chip_memory->unmap();
			g_ps5_chip_memory.reset();
		}
	}

	void ps5_chip_sign(VkCommandBuffer cmd, u32 number)
	{
		if (number)
		{
			_vkCmdWriteBufferMarkerAMD(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ps5_chip_memory->value, 0, number);
		}
	}
#endif

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 (AI-assisted): has the graphics chip finished what it was given? The hang watch asks when a game's picture stops
	// (ps5/platform/ps5_guest_state.h). The driver is asked here, because it may not answer while another thread's submit does not come back.
	static void ps5_answer_hang_watch()
	{
		ps5::gueststate::chip_question& chip = ps5::gueststate::g_chip;
		const u32 question = chip.asked;

		if (question == chip.answered)
		{
			return;
		}

		if (const auto render = dynamic_cast<VKGSRender*>(rsx::get_current_renderer()))
		{
			for (u32 look = 0; look < 2; look++)
			{
				chip.drawing[look] = render->ps5_drawing_work();
				chip.copying[look] = render->ps5_copying_work();

				if (look == 0 && (chip.drawing[0].unfinished || chip.copying[0].unfinished))
				{
					thread_ctrl::wait_for(200'000);
				}
			}

			chip.answered = question;
		}
	}

	void driver_manager_t::ps5_ask()
	{
		ps5::gueststate::g_chip.asked++;
		m_wake_event++;
		m_wake_event.notify_one();
	}
#endif

	void driver_manager_t::operator()()
	{
		while (thread_ctrl::state() != thread_state::aborting)
		{
			const auto wake_token = m_wake_event.observe();
			const auto last_eid = m_last_completed_eid.load();

			if (auto eid = m_eid_ctr.load(); eid != last_eid)
			{
				vk::get_resource_manager()->eid_completed(eid);

				m_last_completed_eid.store(eid);
				m_completed_signal++;
				m_completed_signal.notify_all();
			}

#ifdef RPCS3_PLATFORM_PS5
			ps5_answer_hang_watch();
#endif
			thread_ctrl::wait_on(m_wake_event, wake_token);
		}
	}

	void driver_manager_t::notify_completed(u64 eid)
	{
		m_eid_ctr.atomic_op([eid](u64& value)
		{
			value = std::max(value, eid);
		});

		m_wake_event++;
		m_wake_event.notify_one();
	}

	void driver_manager_t::drain()
	{
		const u64 target_eid = m_eid_ctr.load(); //<- Last request at time of calling

		// Now, we spam queue wake until our EID is reached
		while (true)
		{
			const u32 completion_token = m_completed_signal.observe();
			if (m_last_completed_eid.load() >= target_eid)
			{
				// Abort, watermark reached.
				break;
			}

			if (thread_ctrl::state() == thread_state::aborting)
			{
				// Abort, emulation state changed.
				break;
			}

			// Wake the worker thread.
			m_wake_event++;
			m_wake_event.notify_one();

			// Wait for worker thread.
			thread_ctrl::wait_on(m_completed_signal, completion_token);
		}
	}
}

#ifdef RPCS3_PLATFORM_PS5
bool ps5_ask_graphics_chip()
{
	const auto manager = g_fxo->try_get<vk::driver_manager_thread>();

	if (manager)
	{
		manager->ps5_ask();
	}

	return manager != nullptr;
}
#endif
