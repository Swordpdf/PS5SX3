#pragma once

#include <util/types.hpp>
#include "Emu/RSX/RSXThread.h"
#include "Emu/RSX/Host/MM.h"
#include "Emu/system_config.h"

#include "context_accessors.define.h"

namespace rsx
{
	namespace util
	{
		// RPCS3-PS5 (PS5SX3 TB13): FIFO GET past the label's command before the label can be seen. The RSX has read that command
		// when it writes the label, so a program that sees the label must find GET past it; RPCS3 published GET only at the end of the
		// packet, after the label. Ratchet & Clank Future (Tools of Destruction, BCES00052/BCUS98127; the other Future games too) ends
		// every frame with: write a label as the last command before PUT, wait for it on the PPU, read GET once, then spin until
		// PUT == that GET. A GET read between the label and the end of the packet is behind PUT forever: the PPU main thread spins at
		// 100% in its own code, the RSX sits on an empty FIFO, no frame comes (the testers' TB10/TB11 freezes, hang.log). Upstream
		// RPCS3 issue #19600 (hardware test: GET is never behind a visible label, NV406E/NV4097 labels and NV406E REF alike).
		// PS5SX3 TB19.5: for the games g_fifo_get_read_pointer names (upstream PR #19606, RSXFIFO.h) the Atomic FIFO modes publish GET at the end of the block read ahead whenever it
		// is refilled (RSXFIFO.cpp, sync_get), which already holds the label's command and its argument: GET is past the label before
		// the method runs, and storing the label's own position + 4 here would move GET back. So the store (upstream commit 982337435a,
		// which #19606 dropped for its fence) stays for the Fast FIFO only, where GET is still the execution position; the fence (as in
		// #19606) and the values for the FIFO-empty report are kept for every mode.
		static inline void publish_fifo_get_before_label(context* ctx, u32 address, u32 data)
		{
			auto* const rsx = RSX(ctx);

			if (!rsx->ctrl || !rsx->fifo_ctrl)
			{
				if (g_fifo_get_read_pointer)
				{
					// Ensure atomic seq-cst memory ordering for FIFO GET updates (upstream #19606)
					atomic_fence_seq_cst();
				}

				return;
			}

			const u32 post_get = rsx->fifo_ctrl->get_pos() + 4;
			const u32 old_get = rsx->ctrl->get;

			if (!rsx->fifo_ctrl->get_is_read_pointer() || !g_cfg.core.rsx_fifo_accuracy)
			{
				rsx->ctrl->get.store(post_get);
			}

			// Before the label: x86 keeps stores in order; the fence keeps the compiler from moving the label's store above GET's.
			atomic_fence_seq_cst();

			// For the FIFO-empty diagnostic in run_FIFO (RSXFIFO.cpp).
			rsx->last_label_fifo_pos = post_get - 4;
			rsx->last_label_addr = address;
			rsx->last_label_value = data;
			rsx->last_label_get_before = old_get;
		}

		template <bool FlushDMA, bool FlushPipe>
		static void write_gcm_label(context* ctx, u32 type, u32 address, u32 data)
		{
			publish_fifo_get_before_label(ctx, address, data);

			const bool is_flip_sema = (address == (RSX(ctx)->label_addr + 0x10) || address == (RSX(ctx)->device_addr + 0x30));
			if (!is_flip_sema)
			{
				// First, queue the GPU work. If it flushes the queue for us, the following routines will be faster.
				const bool handled = RSX(ctx)->get_backend_config().supports_host_gpu_labels && RSX(ctx)->release_GCM_label(type, address, data);

				if (vm::_ref<RsxSemaphore>(address) == data)
				{
					// It's a no-op to write the same value (although there is a delay in real-hw so it's more accurate to allow GPU label in this case)
					// There is no possible way for the guest to know that the label has been processed so we can skip MM sync here.
					return;
				}

				if constexpr (FlushDMA || FlushPipe)
				{
					if constexpr (FlushDMA)
					{
						// Release op must be acoompanied by MM flush.
						// FlushPipe implicitly does a MM flush but FlushDMA does not. Trigger the flush here
						rsx::mm_flush();

						// If the backend handled the request, this call will basically be a NOP
						g_fxo->get<rsx::dma_manager>().sync();
					}

					if constexpr (FlushPipe)
					{
						// Syncronization point, may be associated with memory changes without actually changing addresses
						RSX(ctx)->m_graphics_state |= rsx::pipeline_state::fragment_program_needs_rehash;

						// Manually flush the pipeline.
						// It is possible to stream report writes using the host GPU, but that generates too much submit traffic.
						RSX(ctx)->sync();
					}
				}

				if (handled)
				{
					// Backend will handle it, nothing to write.
					return;
				}
			}

			vm::write<atomic_t<RsxSemaphore>>(address, data);
		}
	}
}

#include "context_accessors.undef.h"
