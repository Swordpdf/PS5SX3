#include "stdafx.h"
#include "nv406e.h"
#include "nv47_sync.hpp"

#include "Emu/RSX/RSXThread.h"
#include "Emu/system_config.h"

#ifdef RPCS3_PLATFORM_PS5
#include "Emu/System.h"
#include "Emu/system_progress.hpp"
#include "Emu/Cell/SPUThread.h"
#include "ps5/platform/ps5_title_quirks.h"
#include "ps5/video/ps5_rsx_memory.h"
#endif

#include "context_accessors.define.h"

namespace rsx
{
	namespace nv406e
	{
#ifdef RPCS3_PLATFORM_PS5
		// RPCS3-PS5 (AI-assisted): whether a part of the running game is being compiled: SPU programs it has not run before (spu_llvm_worker,
		// SPUCommonRecompiler.cpp), or a PPU module it has just loaded.
		static bool ps5_compiling_game_code()
		{
			return spu_thread::g_spu_work_count || g_progr_pdone < g_progr_ptotal;
		}
#endif

		void set_reference(context* ctx, u32 /*reg*/, u32 arg)
		{
			RSX(ctx)->sync();

			// Write ref+get (get will be written again with the same value at command end)
			// RPCS3-PS5 (PS5SX3 TB13): GET past the SET_REFERENCE command (it was the command's own position, behind it) before REF
			// can be seen, as for labels (nv47_sync.hpp; upstream RPCS3 #19600, commit 982337435a). PS5SX3 TB19.5: for the games
			// g_fifo_get_read_pointer names (upstream #19606, RSXFIFO.h) the Atomic FIFO modes have GET at the end of the block read
			// ahead, past this command already (#19606 comments the store out), so there it stays for the Fast FIFO only.
			auto& dma = *vm::_ptr<RsxDmaControl>(RSX(ctx)->dma_address);

			if (!RSX(ctx)->fifo_ctrl->get_is_read_pointer() || !g_cfg.core.rsx_fifo_accuracy)
			{
				dma.get.store(RSX(ctx)->fifo_ctrl->get_pos() + 4);
			}

			atomic_fence_seq_cst();
			dma.ref.store(arg);
		}

		void semaphore_acquire(context* ctx, u32 /*reg*/, u32 arg)
		{
			RSX(ctx)->sync_point_request.release(true);
			const u32 addr = get_address(REGS(ctx)->semaphore_offset_406e(), REGS(ctx)->semaphore_context_dma_406e());

			// Syncronization point, may be associated with memory changes without actually changing addresses
			RSX(ctx)->m_graphics_state |= rsx::pipeline_state::fragment_program_needs_rehash;

			// PS5SX3 TB19.5: upstream RPCS3 #19606 for the games g_fifo_get_read_pointer names (RSXFIFO.h); every other game as in TB19.4
			const bool get_read_pointer = RSX(ctx)->fifo_ctrl->get_is_read_pointer();

			if (get_read_pointer)
			{
				// Ensure atomic seq-cst memory ordering for FIFO GET update
				atomic_fence_seq_cst();
			}

			const auto& sema = vm::_ref<RsxSemaphore>(addr);
			const auto& atomic_sema = vm::_ref<atomic_t<RsxSemaphore>>(addr);

			RSX(ctx)->last_sema_cmd = RSX(ctx)->fifo_ctrl->get_pos() - 4;
			RSX(ctx)->last_sema_addr = addr;
#ifdef RPCS3_PLATFORM_PS5
			RSX(ctx)->ps5_sema_wanted = arg; // PS5SX3 (AI-assisted, 2026-12-31): for ps5_report_fifo_error (RSXThread.cpp)
			RSX(ctx)->ps5_sema_found = sema;
			RSX(ctx)->ps5_sema_tsc = utils::get_tsc();
#endif

			// Upstream RPCS3 #19606 no longer flushes the FIFO here (flush_fifo: GET = the execution position, and the read-ahead
			// dropped): in the Atomic FIFO modes GET stays at the end of the block read, which some games wait for (GET == PUT) before
			// they release the semaphore. PS5SX3: the Fast FIFO has no read-ahead and GET is still the execution position there, so it
			// keeps publishing it before the wait, as before #19606. Without g_fifo_get_read_pointer: flush_fifo(), as before.
			const auto publish_get = [&]()
			{
				if (!get_read_pointer)
				{
					RSX(ctx)->flush_fifo();
				}
				else if (!g_cfg.core.rsx_fifo_accuracy)
				{
					RSX(ctx)->fifo_ctrl->sync_get();
				}
			};

			if (sema == arg)
			{
				// Flip semaphore doesnt need wake-up delay
				if (addr != RSX(ctx)->label_addr + 0x10)
				{
					publish_get();
					RSX(ctx)->fifo_wake_delay(2);
				}

				return;
			}
			else
			{
				publish_get();
			}

#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB19: for the games ps5_title_quirks.h lists (Ridge Racer Unbounded), GET past the acquire command while the RSX waits
			// (flush_fifo() leaves it on the command's argument, behind it): the RSX has read the command, and the game releases the
			// semaphore only once GET == PUT ("semaphore_acquire has timed out. semaphore_address=0x60300630", then no frame; upstream RPCS3
			// #14238, fixed upstream by PR #19606's GET as the read pointer). The same step as for labels (nv47_sync.hpp). (TB19.5: not
			// with g_fifo_get_read_pointer, where #19606's GET is already past it.)
			const bool ps5_get_past = !get_read_pointer && RSX(ctx)->ctrl && RSX(ctx)->fifo_ctrl &&
				ps5::quirks::fifo_get_past_semaphore_acquire(Emu.GetTitleID());

			if (ps5_get_past)
			{
				RSX(ctx)->ctrl->get.store(RSX(ctx)->fifo_ctrl->get_pos() + 4);
				atomic_fence_seq_cst();
			}
#endif

			u64 start = get_system_time();
			u64 last_check_val = start;

			// RPCS3-PS5 (PS5SX3 TB11): what the time-out message says besides the address, so that a value that never comes (stuck) can be told
			// from one that comes late or goes past it: the value at the start and at the end of the wait, and how often it changed meanwhile
			// (MotorStorm: Pacific Rift, BCES00129/BCUS98155, times out at 0x40300480 in the testers' reports).
			const u32 first_value = sema;
			u32 last_value = first_value;
			u32 value_changes = 0;
			const u64 wait_began = start;
#ifdef RPCS3_PLATFORM_PS5
			// RPCS3-PS5 (AI-assisted): an SPU program the game has not run before runs in RPCS3's slow first stage (spu_fast) until LLVM has built
			// it, so the first job that uses many of them can take seconds before it writes the label. The RSX gave up after RPCS3's 1 s, went on
			// without the job's work, and the game stood still for good (Warhawk, LittleBigPlanet 2 and 3: the FIFO ran dry 6 to 24 ms after the
			// time-out). So in these games (ps5_title_quirks.h, waits_for_compiler) the time-out leaves the wait alone while the game's code is being compiled and for 3 s after that, up to 30 s in all
			// (the longest Driver Recovery Timeout there is). A label that does not come although nothing is being compiled is given up as before.
			constexpr u64 c_after_compile_us = 3'000'000;
			constexpr u64 c_longest_wait_us = 30'000'000;
			u64 compiled_at = 0; // when this wait last saw a compile
			ps5::rsxmem::g_counters.rsx_idle_since_us.store(start, std::memory_order_relaxed); // PS5SX3 TB19: rsx_busy (the wait is idle)
#endif

			while (sema != arg)
			{
				if (const u32 now_value = sema; now_value != last_value)
				{
					last_value = now_value;
					value_changes++;
				}

				if (RSX(ctx)->test_stopped())
				{
#ifdef RPCS3_PLATFORM_PS5
					// PS5SX3 TB19: the command runs again later: GET back on it
					if (ps5_get_past)
					{
						RSX(ctx)->flush_fifo();
					}
#endif
					RSX(ctx)->state += cpu_flag::again;
					return;
				}

				if (const auto tdr = static_cast<u64>(g_cfg.video.driver_recovery_timeout))
				{
					const u64 current = get_system_time();

					if (current - last_check_val > 20'000)
					{
						// Suspicious amnount of time has passed
						// External pause such as debuggers' pause or operating system sleep may have taken place
						// Ignore it
						start += current - last_check_val;
					}

					last_check_val = current;

#ifdef RPCS3_PLATFORM_PS5
					if (ps5_compiling_game_code() && ps5::quirks::waits_for_compiler(Emu.GetTitleID()))
					{
						compiled_at = current;
					}

					if ((current - start) > tdr && ((current - compiled_at) > c_after_compile_us || (current - start) > c_longest_wait_us))
#else
					if ((current - start) > tdr)
#endif
					{
						// If longer than driver timeout force exit
						rsx_log.error("nv406e::semaphore_acquire has timed out. semaphore_address=0x%X, expected 0x%X, value 0x%X (0x%X at the start, %u change(s) while waiting), "
							"offset 0x%X in context 0x%X, FIFO get 0x%X, waited %u ms", addr, arg, static_cast<u32>(sema), first_value, value_changes,
							REGS(ctx)->semaphore_offset_406e(), REGS(ctx)->semaphore_context_dma_406e(), RSX(ctx)->fifo_ctrl->get_pos(),
							static_cast<u32>((current - wait_began) / 1000));
						break;
					}
				}

				if (RSX(ctx)->external_interrupt_lock ||
					(RSX(ctx)->state & (cpu_flag::dbg_global_pause + cpu_flag::exit)) == cpu_flag::dbg_global_pause)
				{
					RSX(ctx)->cpu_wait({});
					continue;
				}

				RSX(ctx)->on_semaphore_acquire_wait();
#ifdef RPCS3_PLATFORM_PS5
				RSX(ctx)->ps5_idle_page_locks(wait_began, get_system_time() - wait_began); // PS5SX3 (AI-assisted, 2026-12-31): RSXThread.cpp
#endif

				// Wait until the value changes or until 100us pass.
#ifdef RPCS3_PLATFORM_PS5
				// PS5SX3 (AI-assisted): changes from the value this pass has compared. Read once more here, it could already be the one the RSX
				// waits for, and the RSX slept the 100 us through all the same.
				if (last_value != arg)
				{
					utils::spin_on_cacheline_once(atomic_sema, RsxSemaphore(last_value), 100);
				}
#else
				utils::spin_on_cacheline_once(atomic_sema, sema, 100);
#endif
			}

			RSX(ctx)->fifo_wake_delay();
			RSX(ctx)->performance_counters.idle_time += (get_system_time() - start);
#ifdef RPCS3_PLATFORM_PS5
			RSX(ctx)->ps5_idle_look = last_check_val;

			// (at most one line a second: each needs a wait longer than the time-out)
			if (const u64 waited = get_system_time() - start; compiled_at && sema == arg && waited > static_cast<u64>(g_cfg.video.driver_recovery_timeout))
			{
				rsx_log.warning("PS5: the label at 0x%X got its value 0x%X after %u ms, while the game's code was being compiled (the time-out is %u ms)",
					addr, arg, static_cast<u32>(waited / 1000), static_cast<u32>(g_cfg.video.driver_recovery_timeout / 1000));
			}

			RSX(ctx)->ps5_publish_idle(false); // PS5SX3 TB19
#endif
		}

		void semaphore_release(context* ctx, u32 reg, u32 arg)
		{
			const u32 offset = REGS(ctx)->semaphore_offset_406e();

			if (offset % 4)
			{
				rsx_log.warning("NV406E semaphore release is using unaligned semaphore, ignoring. (offset=0x%x)", offset);
				return;
			}

			const u32 ctxt = REGS(ctx)->semaphore_context_dma_406e();

			// By avoiding doing this on flip's semaphore release
			// We allow last gcm's registers reset to occur in case of a crash
			if (const bool is_flip_sema = (offset == 0x10 && ctxt == CELL_GCM_CONTEXT_DMA_SEMAPHORE_R);
				!is_flip_sema)
			{
				RSX(ctx)->sync_point_request.release(true);
			}

			const u32 addr = get_address(offset, ctxt);

			// TODO: Check if possible to write on reservations
			if (RSX(ctx)->label_addr >> 28 != addr >> 28)
			{
				rsx_log.error("NV406E semaphore unexpected address. Please report to the developers. (offset=0x%x, addr=0x%x)", offset, addr);
				RSX(ctx)->recover_fifo();
				return;
			}

			if (addr == RSX(ctx)->device_addr + 0x30 && !arg)
			{
				// HW flip synchronization related, 1 is not written without display queue command (TODO: make it behave as real hw)
				arg = 1;
			}

			util::write_gcm_label<false, true>(ctx, reg, addr, arg);
		}
	}
}
