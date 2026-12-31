#include "stdafx.h"

#include "Emu/System.h"
#include "RSXFIFO.h"
#include "RSXThread.h"
#include "Capture/rsx_capture.h"
#include "Core/RSXReservationLock.hpp"
#include "Emu/Memory/vm_reservation.h"
#ifdef RPCS3_PLATFORM_PS5
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/video/ps5_rsx_fast.h"
#endif
#include "Emu/Cell/lv2/sys_rsx.h"
#include "NV47/HW/context.h"

#include "util/asm.hpp"

#include <thread>
#ifdef RPCS3_PLATFORM_PS5
#include <immintrin.h>
#endif

#ifdef RPCS3_PLATFORM_PS5
// What the RSX thread does while its FIFO is empty: ps5.yml "RSX Idle" (rpcs3/ps5/platform/ps5_timing.h).
void ps5_rsx_idle(u64 idle_us);
#endif

using spu_rdata_t = std::byte[128];

extern void mov_rdata(spu_rdata_t& _dst, const spu_rdata_t& _src);
extern bool cmp_rdata(const spu_rdata_t& _lhs, const spu_rdata_t& _rhs);

namespace rsx
{
	bool g_fifo_get_read_pointer = false; // PS5SX3 TB19.5 (RSXFIFO.h)

	namespace FIFO
	{
		FIFO_control::FIFO_control(::rsx::thread* pctrl)
		{
			m_thread = pctrl;
			m_ctrl = pctrl->ctrl;
			m_iotable = &pctrl->iomap_table;
			m_get_read_pointer = g_fifo_get_read_pointer; // PS5SX3 TB19.5 (RSXFIFO.h)

			if (m_get_read_pointer)
			{
				rsx_log.notice("PS5: FIFO GET = read pointer (upstream RPCS3 #19606 with #19820) for this game");
			}

			// libgcm can keep the command buffer in local memory instead of an IO-mapped area of main memory: the firmware's
			// initialisation variant that is not given a buffer to map (GTA IV v1.00 calls it) asks for that with this bit of
			// the system mode, and everything in the FIFO (get, put, jump and call targets) is then an offset into local memory.
			m_local_memory = pctrl->driver_info && !!(vm::_ref<RsxDriverInfo>(pctrl->driver_info).systemModeFlags & SYS_RSX_SYSTEM_MODE_LOCAL_COMMAND_BUFFER);

			if (m_local_memory)
			{
				rsx_log.warning("FIFO: the command buffer is in local memory (system mode 0x%x)", vm::_ref<RsxDriverInfo>(pctrl->driver_info).systemModeFlags);
			}
		}

		u32 FIFO_control::translate_address(u32 address) const
		{
			if (m_local_memory)
			{
				return address < m_thread->local_mem_size ? rsx::constants::local_mem_base + address : umax;
			}

			return m_iotable->get_addr(address);
		}

		void FIFO_control::sync_get() const
		{
			// Upstream RPCS3 #19606 (elad335): GET is the read pointer, not the execution pointer. With the Atomic FIFO's read-ahead
			// it is the end of the block read (up to PUT, and since #19820 up to the next FIFO control command); otherwise the
			// execution position, as before.
			// PS5SX3 TB19.5: only for the games g_fifo_get_read_pointer names; every other game publishes the execution position, as before.
			if (m_get_read_pointer && m_fifo_pos - m_cache_addr <= m_cache_size)
			{
				// Atomic FIFO only path
				m_ctrl->get.release(m_cache_addr + m_cache_size);
			}
			else
			{
				m_ctrl->get.release(m_fifo_pos);
			}
		}

		void FIFO_control::restore_state(u32 cmd, u32 count, u32 position)
		{
			// Upstream RPCS3 #19606: the savestate keeps the execution position (rsx version 4), as GET can be ahead of it
			m_cmd = cmd;
			m_command_inc = ((m_cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
			m_remaining_commands = count;
			// PS5SX3 TB19.5: without g_fifo_get_read_pointer GET is the execution position and the state is restored from it, as before
			// #19606 (thread::on_task calls this then only for a state saved inside a packet).
			m_fifo_pos = m_get_read_pointer ? position - (count ? 4 : 0) : m_ctrl->get - 4;
			m_args_ptr = translate_address(m_fifo_pos);
			m_command_reg = (m_cmd & 0xffff) + m_command_inc * (((m_cmd >> 18) - count) & 0x7ff) - m_command_inc;

			// Upstream #19820 has m_fifo_pos + count * 4: for a state saved inside a packet (count = the arguments left + 1, position
			// = the argument run again) that is the last argument, one word early (noted in #19820's review). The next header comes
			// after the count arguments that start one word past m_fifo_pos.
			m_next_cmd_entry = m_fifo_pos + (count ? count * 4 + 4 : 0);
		}

		void FIFO_control::inc_get(bool wait)
		{
			m_fifo_pos += 4;

			if ((!m_get_read_pointer || !m_cache_size) && wait && read_put<false>() == m_fifo_pos)
			{
				// NOTE: Only supposed to be invoked to wait for a single arg on command[0] (4 bytes)
				// Wait for put to allow us to procceed execution
				sync_get();
				invalidate_cache();

				while (read_put() == m_fifo_pos && !Emu.IsStopped())
				{
					m_thread->cpu_wait({});
				}
			}
		}

		template <bool Full>
		inline u32 FIFO_control::read_put() const
		{
			if constexpr (!Full)
			{
				return m_ctrl->put & ~3;
			}
			else
			{
				if (u32 put = m_ctrl->put; (put & 3) == 0) [[likely]]
				{
					return put;
				}

				return m_ctrl->put.and_fetch(~3);
			}
		}


		std::pair<bool, u32> FIFO_control::fetch_u32(u32 addr)
		{
			if (addr - m_cache_addr >= m_cache_size)
			{
				const u32 put = read_put();

				if (put == addr)
				{
					return {false, FIFO_EMPTY};
				}

				m_cache_addr = addr & -128;

				const u32 addr1 = translate_address(m_cache_addr);

				if (addr1 == umax)
				{
					m_cache_size = 0;
					return {false, FIFO_ERROR};
				}

				// PS5SX3 TB25: the read-ahead's walk below (it only decides where the cache, and so GET, stops) starts at the next command
				// header, which must lie in [m_fifo_pos, m_fifo_pos + 8192) or the walk reads outside m_cache (the ensure further down; it ended
				// Need for Speed: The Run, TB24.1: 3 reports on 3 consoles, 2 of them right after an "Invalid RSX method"). A FIFO recovery
				// inside a packet (invalid_method -> recover_fifo -> set_get(restore_point)) leaves the header at restore_point, and run_FIFO's
				// packet loop then steps m_fifo_pos one word past it (read_unsafe with no arguments left); a malformed command leaves it at
				// umax. The commands themselves are decoded from m_fifo_pos either way: the walk starts there too.
				if (m_get_read_pointer && (m_next_cmd_entry < m_fifo_pos || m_next_cmd_entry - m_fifo_pos >= 8192))
				{
					static atomic_t<u32> s_resynced = 0;

					if (s_resynced++ < 10)
					{
						rsx_log.warning("FIFO: the next command header (0x%x) is not ahead of the read position (0x%x) after a recovery: it starts at 0x%x", m_next_cmd_entry, m_fifo_pos, addr);
					}

					m_next_cmd_entry = addr;
				}

				if (m_get_read_pointer && addr == m_next_cmd_entry)
				{
					if (u32 cmd = vm::read32(addr1 | (addr & 127)); cmd & RSX_METHOD_NON_METHOD_CMD_MASK)
					{
						// FIFO control commands (including invalid)
						// No GET update here (upstream RPCS3 #19820)
						m_cache_addr = addr;
						m_cache_size = 4;
						return {true, cmd};
					}
				}

				m_cache_size = std::min<u32>((put | 0x7f) - m_cache_addr, u32{sizeof(m_cache)} - 1) + 1;

				if (0x100000 - (m_cache_addr & 0xfffff) < m_cache_size)
				{
					// Check if memory layout changes in the next 1MB page boundary
					if ((addr1 >> 20) + 1 != (translate_address(m_cache_addr + 0x100000) >> 20))
					{
						// Trim cache as needed if memory layout changes
						m_cache_size = 0x100000 - (m_cache_addr & 0xfffff);
					}
				}

				// Make mask of cache lines to fetch
				u8 to_fetch = static_cast<u8>((1u << (m_cache_size / 128)) - 1);

				if (addr < put && put < m_cache_addr + m_cache_size)
				{
					// Adjust to knownly-prepared FIFO buffer bounds
					m_cache_size = put - m_cache_addr;
				}

				// Atomic FIFO debug options
				const bool force_cache_fill = g_cfg.core.rsx_fifo_accuracy == rsx_fifo_mode::atomic_ordered;
				const bool strict_fetch_ordering = g_cfg.core.rsx_fifo_accuracy >= rsx_fifo_mode::atomic_ordered;

				rsx::reservation_lock<true, 1> rsx_lock(addr1, m_cache_size, true);
				const auto src = vm::_ptr<spu_rdata_t>(addr1);

				u64 start_time = 0;
				u32 bytes_read = 0;

				u32 fifo_code_path = m_next_cmd_entry;
				ensure(!m_get_read_pointer || (m_next_cmd_entry >= m_fifo_pos && m_next_cmd_entry < m_fifo_pos + 8192));

				// Find the next set bit after every iteration
				for (int i = 0;; i = (std::countr_zero<u32>(std::rotl<u8>(to_fetch, 0 - i - 1)) + i + 1) % 8)
				{
					// If a reservation is being updated, try to load another
					const auto& res = vm::reservation_acquire(addr1 + i * 128);
					const u64 time0 = res;

					if (!(time0 & 127))
					{
						mov_rdata(m_cache[i], src[i]);

						if (time0 == res && cmp_rdata(m_cache[i], src[i]))
						{
							// The fetch of the cache line content has been successful, unset its bit
							to_fetch &= ~(1u << i);

							if (m_get_read_pointer && (to_fetch & ((1u << i) - 1)) == 0)
							{
								// Upstream RPCS3 #19820: the read-ahead (and so GET) stops at the first FIFO control command (jump, call,
								// return or an invalid command) on the command path through the lines read so far
								const u32 highest_clear = std::min<u32>(m_cache_size, to_fetch ? std::bit_width<u8>(to_fetch & ~(to_fetch - 1)) * 128 - 128 : bytes_read + 128);

								ensure(highest_clear <= 1024);

								const u32 high_addr = m_cache_addr + highest_clear;

								while (fifo_code_path < high_addr)
								{
									const auto cmd = read_from_ptr_unsafe<be_t<u32>>(+m_cache[0], fifo_code_path - m_cache_addr);

									if (cmd & RSX_METHOD_NON_METHOD_CMD_MASK) [[unlikely]]
									{
										// FIFO control commands (including invalid)
										fifo_code_path += 4;
										break;
									}

									const u32 count = (cmd >> 18) & 0x7ff;
									fifo_code_path += count * 4 + 4;
								}

								if (fifo_code_path < high_addr)
								{
									// Cache trimmed due to FIFO control command
									m_cache_size = std::max<u32>(fifo_code_path, addr + 4) - m_cache_addr;
									break;
								}
							}

							if (!to_fetch)
							{
								break;
							}

							bytes_read += 128;
							continue;
						}
					}

					if (!start_time)
					{
						if (bytes_read >= 256 && !force_cache_fill)
						{
							// Cut our losses if we have something to work with.
							// This is the first time falling out of the reservation loop above, so we have clean data with no holes.
							m_cache_size = bytes_read;
							break;
						}

						start_time = get_system_time();
					}

					auto now = get_system_time();
					if (now - start_time >= 50u)
					{
						if (m_thread->is_stopped())
						{
							return {};
						}

						m_thread->cpu_wait({});

						const auto then = std::exchange(now, get_system_time());
						start_time = now;
						m_thread->performance_counters.idle_time += now - then;
					}
					else
					{
						busy_wait(200);
					}

					if (strict_fetch_ordering)
					{
						i = (i - 1) % 8;
					}
				}

				if (m_get_read_pointer)
				{
					// Update FIFO GET (upstream RPCS3 #19606: the end of the block read)
					sync_get();
					atomic_fence_seq_cst();
				}
			}

			ensure(!m_get_read_pointer || addr < m_cache_addr + m_cache_size);
			const auto ret = read_from_ptr_unsafe<be_t<u32>>(+m_cache[0], addr - m_cache_addr);
			return {true, ret};
		}

		void FIFO_control::set_get(u32 get, u32 spin_cmd)
		{
			invalidate_cache();

			m_thread->last_code_jump = m_fifo_pos;
			m_next_cmd_entry = get;

			// (PS5SX3 TB19.5: without g_fifo_get_read_pointer GET is the execution position, as before #19606)
			if (spin_cmd && (m_get_read_pointer ? m_fifo_pos : +m_ctrl->get) == get)
			{
				m_memwatch_addr = get;
				m_memwatch_cmp = spin_cmd;

				if (m_get_read_pointer)
				{
					m_ctrl->get.release(get);
				}

				return;
			}

			// Update ctrl registers
			m_ctrl->get.release(m_fifo_pos = get);
			m_remaining_commands = 0;
		}

		std::span<const u32> FIFO_control::get_current_arg_ptr(u32 length_in_words) const
		{
			if (!length_in_words)
			{
				// This means the caller is doing something stupid
				rsx_log.error("Invalid access to FIFO args data, requested length = 0");
				return {};
			}

			if (g_cfg.core.rsx_fifo_accuracy)
			{
				// Return a pointer to the cache storage with confined access
				const u32 cache_offset_in_words = (m_fifo_pos - m_cache_addr) / 4;
				const u32 cache_size_in_words = m_cache_size / 4;
				return {reinterpret_cast<const u32*>(&m_cache) + cache_offset_in_words, cache_size_in_words - cache_offset_in_words};
			}

			// Return a raw pointer to contiguous memory
			constexpr u32 _1M = 0x100000;
			const u32 size = length_in_words * sizeof(u32);
			const u32 from = translate_address(m_fifo_pos);

			for (u32 remaining = size, addr = m_fifo_pos, ptr = from; remaining > 0;)
			{
				const u32 next_block = utils::align(addr + 1, _1M);
				const u32 available = (next_block - addr);
				if (remaining <= available)
				{
					return { static_cast<const u32*>(vm::base(from)), length_in_words };
				}

				remaining -= available;
				const u32 next_ptr = translate_address(next_block);
				if (next_ptr != (ptr + available))
				{
					return { static_cast<const u32*>(vm::base(from)), (size - remaining) / sizeof(u32)};
				}

				ptr = next_ptr;
				addr = next_block;
			}

			fmt::throw_exception("Unreachable");
		}

		bool FIFO_control::read_unsafe(register_pair& data)
		{
			// Fast read with no processing, only safe inside a PACKET_BEGIN+count block
			if (m_remaining_commands)
			{
				bool ok{};
				u32 arg = 0;

				// Upstream RPCS3 #19606: the position moves before the fetch, so that a refill publishes GET from the word read
				m_fifo_pos += 4;

				if (g_cfg.core.rsx_fifo_accuracy) [[ unlikely ]]
				{
#ifdef RPCS3_PLATFORM_PS5
					if (ps5::rsxfast::on(ps5::rsxfast::fifo) && cached_u32(m_fifo_pos, arg))
					{
						ok = true;
						ps5::rsxfast::stats().fifo_inline++;
					}
					else
#endif
					std::tie(ok, arg) = fetch_u32(m_fifo_pos);

					if (!ok)
					{
						if (arg == FIFO_ERROR)
						{
							m_thread->recover_fifo();
						}
						else
						{
							m_fifo_pos -= 4;
						}

						return false;
					}
				}
				else
				{
					if (m_fifo_pos == read_put<false>())
					{
						m_fifo_pos -= 4;
						return false;
					}

					m_args_ptr += 4;
					arg = vm::read32(m_args_ptr);
#ifdef RPCS3_PLATFORM_PS5
					// m70 "RSX Fast Paths: prefetch": a long run of arguments (transform constants, say) crossing into a new line.
					if (!(m_args_ptr & 63) && ps5::rsxfast::on(ps5::rsxfast::prefetch))
					{
						const u32 line = m_args_ptr + 512;

						if (line != m_prefetch_line && (line >> 20) == (m_args_ptr >> 20))
						{
							m_prefetch_line = line;
							_mm_prefetch(reinterpret_cast<const char*>(vm::g_base_addr + line), _MM_HINT_T0);
						}
					}
#endif
				}

				m_command_reg += m_command_inc;

				--m_remaining_commands;

				data.set(m_command_reg, arg);
				return true;
			}

			// PS5SX3 (AI-assisted, 2026-12-31): from the packet's last argument on to the next header. Not when set_get() has put the position on a
			// header while the packet ran (a method's recover_fifo(), a GET the game set): the step then went one word past the restore point, and
			// the retry ran that header's argument as a command. 1.0's reports: WWE '13 with the restore point 0x6b4f65c and the first retry at
			// 0x6b4f660; Resistance with an argument 1, a jump to 0, and "RET found without corresponding CALL" (0x98c) in every second retry.
			if (m_fifo_pos != m_next_cmd_entry)
			{
				m_fifo_pos += 4;
			}

			return false;
		}

		// Optimization for methods which can be batched together
		// Beware, can be easily misused
		bool FIFO_control::skip_methods(u32 count)
		{
			if (m_remaining_commands > count)
			{
				m_command_reg += m_command_inc * count;
				m_remaining_commands -= count;
				m_fifo_pos += 4 * count;
				m_args_ptr += 4 * count;
				return true;
			}

			m_fifo_pos += 4 * m_remaining_commands;
			m_remaining_commands = 0;
			return false;
		}

		void FIFO_control::abort()
		{
			m_remaining_commands = 0;
		}

		void FIFO_control::read(register_pair& data)
		{
			if (m_remaining_commands)
			{
				// Previous block aborted to wait for PUT pointer
				if (!read_unsafe(data))
				{
					// failed reads leave data unchanged
					// (upstream RPCS3 #19713, 2026-10-04: run_FIFO went on with a stale or uninitialised command)
					data.reg = FIFO_EMPTY;
				}

				return;
			}

			if (m_memwatch_addr)
			{
				if (m_fifo_pos == m_memwatch_addr)
				{
					if (const u32 addr = translate_address(m_memwatch_addr); addr + 1)
					{
						if (vm::read32(addr) == m_memwatch_cmp)
						{
							// Still spinning in place
							data.reg = FIFO_EMPTY;
							return;
						}
					}
				}

				m_memwatch_addr = 0;
				m_memwatch_cmp = 0;
			}

			if (!g_cfg.core.rsx_fifo_accuracy) [[ likely ]]
			{
				const u32 put = read_put();

				if (put == m_fifo_pos)
				{
					// Nothing to do
					data.reg = FIFO_EMPTY;
					return;
				}

				if (const u32 addr = translate_address(m_fifo_pos); addr + 1)
				{
					m_cmd = vm::read32(addr);
#ifdef RPCS3_PLATFORM_PS5
					// m70 "RSX Fast Paths: prefetch": the command buffer 512 bytes ahead, a line at a time, within the same 1 MB of IO space.
					if (ps5::rsxfast::on(ps5::rsxfast::prefetch))
					{
						const u32 line = (addr + 512) & ~63u;

						if (line != m_prefetch_line && (line >> 20) == (addr >> 20))
						{
							m_prefetch_line = line;
							_mm_prefetch(reinterpret_cast<const char*>(vm::g_base_addr + line), _MM_HINT_T0);
						}
					}
#endif
				}
				else
				{
					data.reg = FIFO_ERROR;
					return;
				}
			}
			else
			{
#ifdef RPCS3_PLATFORM_PS5
				if (u32 word; ps5::rsxfast::on(ps5::rsxfast::fifo) && cached_u32(m_fifo_pos, word))
				{
					m_cmd = word;
					ps5::rsxfast::stats().fifo_inline++;
				}
				else
#endif
				if (auto [ok, arg] = fetch_u32(m_fifo_pos); ok)
				{
					m_cmd = arg;
				}
				else
				{
					data.reg = arg;
					return;
				}
			}

			if (m_cmd & RSX_METHOD_NON_METHOD_CMD_MASK) [[unlikely]]
			{
				m_next_cmd_entry = umax;

				if ((m_cmd & RSX_METHOD_OLD_JUMP_CMD_MASK) == RSX_METHOD_OLD_JUMP_CMD ||
					(m_cmd & RSX_METHOD_NEW_JUMP_CMD_MASK) == RSX_METHOD_NEW_JUMP_CMD ||
					(m_cmd & RSX_METHOD_CALL_CMD_MASK) == RSX_METHOD_CALL_CMD ||
					(m_cmd & RSX_METHOD_RETURN_MASK) == RSX_METHOD_RETURN_CMD)
				{
					// Flow control, stop reading
					data.reg = m_cmd;
					return;
				}

				// Malformed command, optional recovery
				data.reg = FIFO_ERROR;
				return;
			}

			ensure(!m_remaining_commands);
			const u32 count = (m_cmd >> 18) & 0x7ff;

			m_next_cmd_entry = m_fifo_pos + count * 4 + 4;

			if (!count)
			{
				m_fifo_pos += 4;
				sync_get();
				data.reg = FIFO_NOP;
				return;
			}

			if (count > 1)
			{
				// Set up readback parameters
				m_command_reg = m_cmd & 0xfffc;
				m_command_inc = ((m_cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
				m_remaining_commands = count - 1;
			}

			if (g_cfg.core.rsx_fifo_accuracy)
			{
				m_fifo_pos += 4;

#ifdef RPCS3_PLATFORM_PS5
				if (u32 word; ps5::rsxfast::on(ps5::rsxfast::fifo) && cached_u32(m_fifo_pos, word))
				{
					ps5::rsxfast::stats().fifo_inline++;
					data.set(m_cmd & 0xfffc, word);
					return;
				}
#endif

				auto [ok, arg] = fetch_u32(m_fifo_pos);

				if (!ok)
				{
					// Optional recovery
					if (arg == FIFO_ERROR)
					{
						data.reg = FIFO_ERROR;
					}
					else
					{
						// Rewind to the header so read_unsafe() resumes from the first argument
						// (it pre-increments both the FIFO position and the method register)
						data.reg = FIFO_EMPTY;
						m_fifo_pos -= 4;
						m_command_inc = ((m_cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
						m_command_reg = (m_cmd & 0xfffc) - m_command_inc;
						m_remaining_commands++;
					}

					return;
				}

				data.set(m_cmd & 0xfffc, arg);
				return;
			}

			inc_get(true); // Wait for data block to become available

			// Validate the args ptr if the command attempts to read from it
			m_args_ptr = translate_address(m_fifo_pos);
			if (m_args_ptr == umax) [[unlikely]]
			{
				// Optional recovery
				data.reg = FIFO_ERROR;
				return;
			}

			data.set(m_cmd & 0xfffc, vm::read32(m_args_ptr));
		}

		void flattening_helper::reset(bool _enabled)
		{
			enabled = _enabled;
			num_collapsed = 0;
			in_begin_end = false;
		}

		void flattening_helper::force_disable()
		{
			if (enabled)
			{
				rsx_log.warning("FIFO optimizations have been disabled as the application is not compatible with per-frame analysis");

				reset(false);
				fifo_hint = optimization_hint::application_not_compatible;
			}
		}

		void flattening_helper::evaluate_performance(u32 total_draw_count)
		{
			if (!enabled)
			{
				if (fifo_hint == optimization_hint::application_not_compatible)
				{
					// Not compatible, do nothing
					return;
				}

				if (total_draw_count <= 2000)
				{
					// Low draw call pressure
					fifo_hint = optimization_hint::load_low;
					return;
				}

				if (fifo_hint == optimization_hint::load_unoptimizable)
				{
					// Nope, wait for stats to change
					return;
				}
			}

			if (enabled)
			{
				// Currently activated. Check if there is any benefit
				if (num_collapsed < 500)
				{
					// Not worth it, disable
					enabled = false;
					fifo_hint = load_unoptimizable;
				}

				u32 real_total = total_draw_count + num_collapsed;
				if (real_total <= 2000)
				{
					// Low total number of draws submitted, no need to keep trying for now
					enabled = false;
					fifo_hint = load_low;
				}

				reset(enabled);
			}
			else
			{
				// Not enabled, check if we should try enabling
				ensure(total_draw_count > 2000);
				if (fifo_hint != load_unoptimizable)
				{
					// If its set to unoptimizable, we already tried and it did not work
					// If it resets to load low (usually after some kind of loading screen) we can try again
					ensure(in_begin_end == false); // "Incorrect initial state"
					ensure(num_collapsed == 0);
					enabled = true;
				}
			}
		}

		flatten_op flattening_helper::test(register_pair& command)
		{
			u32 flush_cmd = ~0u;
			switch (const u32 reg = (command.reg >> 2))
			{
			case NV4097_SET_BEGIN_END:
			{
				in_begin_end = !!command.value;

				if (command.value)
				{
					// This is a BEGIN call
					if (!deferred_primitive) [[likely]]
					{
						// New primitive block
						deferred_primitive = command.value;
					}
					else if (deferred_primitive == command.value)
					{
						// Same primitive can be chanined; do nothing
						command.reg = FIFO_DISABLED_COMMAND;
					}
					else
					{
						// Primitive command has changed!
						// Flush
						flush_cmd = command.value;
					}
				}
				else if (deferred_primitive)
				{
					command.reg = FIFO_DRAW_BARRIER;
					draw_count++;
				}
				else
				{
					rsx_log.error("Fifo flattener misalignment, disable FIFO reordering and report to developers");
					in_begin_end = false;
					flush_cmd = 0u;
				}

				break;
			}
			case NV4097_DRAW_ARRAYS:
			case NV4097_DRAW_INDEX_ARRAY:
			{
				// TODO: Check type
				break;
			}
			default:
			{
				if (draw_count) [[unlikely]]
				{
					if (m_register_properties[reg] & register_props::always_ignore) [[unlikely]]
					{
						// Always ignore
						command.reg = FIFO_DISABLED_COMMAND;
					}
					else
					{
						// Flush
						flush_cmd = (in_begin_end) ? deferred_primitive : 0u;
					}
				}
				else
				{
					// Nothing to do
					return NOTHING;
				}

				break;
			}
			}

			if (flush_cmd != ~0u)
			{
				num_collapsed += draw_count? (draw_count - 1) : 0;
				draw_count = 0;
				deferred_primitive = flush_cmd;

				return in_begin_end ? EMIT_BARRIER : EMIT_END;
			}

			return NOTHING;
		}
	}

	void thread::run_FIFO()
	{
#ifdef RPCS3_PLATFORM_PS5
		// PS5SX3 TB19 "RSX Fast Paths: decode" (ps5/video/ps5_rsx_fast.h): the packet's words read and stored inline, counted once.
		const bool ps5_decode = ps5::rsxfast::on(ps5::rsxfast::decode) && ps5::rsxfast::on(ps5::rsxfast::fifo) && !!g_cfg.core.rsx_fifo_accuracy;
		// Round 3 "RSX Fast Paths: fpack" (with decode): runs of words whose registers have no method, in FIFO_control::ps5_run_plain_words.
		// Not while a frame capture, the flattener or "Frame Profile Targets" look at every word.
		const bool ps5_fpack = ps5_decode && ps5::rsxfast::on(ps5::rsxfast::fpack) && !m_flattener.is_enabled() && !ps5::frameprof::g_targets;
		const bool ps5_fpack_arrays = ps5::rsxfast::on(ps5::rsxfast::aprefetch);
		// Round 4 "RSX Fast Paths: fmulti" (with decode): after a packet, the next one here instead of a return to the thread's loop
		// (RSXThread.cpp on_task), its header read inline where it can be (FIFO_control::ps5_read_header_cached), while the loop would
		// have nothing else to do before it: the thread's state clear, no pause lock, sync point request or interrupt bit, and not the
		// packet before which the loop runs its local tasks (every 64th, m_cycles_counter, which goes on counting here).
		const bool ps5_fmulti = ps5_decode && ps5::rsxfast::on(ps5::rsxfast::fmulti);
		bool ps5_next_packet = false;

		for (;;)
		{
		u64 ps5_inline_reads = 0;
		u64 ps5_fpack_words = 0;
#endif
		FIFO::register_pair command;
#ifdef RPCS3_PLATFORM_PS5
		const u32 ps5_position = fifo_ctrl->get_pos();

		if (!ps5_next_packet || !fifo_ctrl->ps5_read_header_cached(command, ps5_inline_reads))
#endif
		fifo_ctrl->read(command);
		const auto cmd = command.reg;

#ifdef RPCS3_PLATFORM_PS5
		// PS5SX3 (AI-assisted), Ridge Racer 7: directly behind the wait at a frame's end (last_sema_cmd is the wait's first argument) stands the
		// jump into the next frame. If the RSX comes to it so late that the game has built another frame over it, the RSX goes there all the same
		// (ps5_title_quirks.h frame_end_jumps), as on a PS3, whose RSX has read the jump long before.
		if (ps5_frame_end && cmd != FIFO::FIFO_EMPTY && ps5_position == last_sema_cmd + 8 && last_sema_addr == label_addr + ps5::quirks::k_frame_end_label) [[unlikely]]
		{
			const u32 put = ctrl->put & ~3, word = fifo_ctrl->last_cmd();

			if (const u32 next = ps5_frame_end->next(ps5_position, put, word); next != ps5::quirks::frame_end_jumps::none)
			{
				if (ps5_frame_end_lost++ < 20)
				{
					ps5::log::warning("RSX", "the jump at the end of a frame (0x%x) was overwritten with 0x%x when the RSX came to it, %llu us after it had last looked for work: on with the next frame at 0x%x (PUT 0x%x)",
						ps5_position, word, static_cast<unsigned long long>(get_system_time() - ps5_idle_look), next, put);
				}

				last_known_code_start = next;
				fifo_ctrl->set_get(next);
				return;
			}

			if (ps5_frame_end->known() && !std::exchange(ps5_frame_end_told, true))
			{
				ps5::log::info("RSX", "the frames' two command buffers begin at 0x%x and 0x%x: known, a jump between them that is overwritten is made good",
					ps5_frame_end->buffer[0], ps5_frame_end->buffer[1]);
			}
		}
#endif

		if (cmd & (0xffff0000 | RSX_METHOD_NON_METHOD_CMD_MASK)) [[unlikely]]
		{
			// Check for special FIFO commands
			switch (cmd)
			{
			case FIFO::FIFO_NOP:
			{
				if (performance_counters.state == FIFO::state::running)
				{
					performance_counters.FIFO_idle_timestamp = get_system_time();
					performance_counters.state = FIFO::state::nop;
#ifdef RPCS3_PLATFORM_PS5
					ps5_publish_idle(true); // PS5SX3 TB19: rsx_busy (an empty-FIFO stretch may begin with a NOP)
#endif
				}

				return;
			}
			case FIFO::FIFO_EMPTY:
			{
				if (performance_counters.state == FIFO::state::running)
				{
					performance_counters.FIFO_idle_timestamp = get_system_time();
					performance_counters.state = FIFO::state::empty;
#ifdef RPCS3_PLATFORM_PS5
					ps5_idle_look = performance_counters.FIFO_idle_timestamp;
					ps5_publish_idle(true); // PS5SX3 TB19: rsx_busy (an empty-FIFO stretch begins)
#endif
				}
				else
				{
#ifdef RPCS3_PLATFORM_PS5
					// Yield (upstream), a burst of PAUSE, or a short sleep once idle long enough: ps5.yml "RSX Idle" (ps5/platform/ps5_timing.h).
					ps5_idle_look = get_system_time();
					const u64 idle_us = ps5_idle_look - performance_counters.FIFO_idle_timestamp;

					// TB13: once per idle stretch of 6 s or more, what the FIFO and the PPU threads look like (RSXThread.cpp).
					if (idle_us >= 6'000'000 && ps5_empty_fifo_reported != performance_counters.FIFO_idle_timestamp) [[unlikely]]
					{
						ps5_empty_fifo_reported = performance_counters.FIFO_idle_timestamp;
						ps5_report_long_empty_fifo(idle_us);
					}

					ps5_idle_page_locks(performance_counters.FIFO_idle_timestamp, idle_us); // PS5SX3 (AI-assisted, 2026-12-31): RSXThread.cpp
					ps5_rsx_idle(idle_us);
#else
					std::this_thread::yield();
#endif
				}

				return;
			}
			case FIFO::FIFO_BUSY:
			{
				// Do something else
				return;
			}
			case FIFO::FIFO_ERROR:
			{
				rsx_log.error("FIFO error: possible desync event (last cmd = 0x%x)", get_fifo_cmd());
				recover_fifo();
				return;
			}
			}

			// Check for flow control
			if (bit_set<2> jump_type; jump_type
				.set_unsafe(0, (cmd & RSX_METHOD_OLD_JUMP_CMD_MASK) == RSX_METHOD_OLD_JUMP_CMD)
				.set_unsafe(1, (cmd & RSX_METHOD_NEW_JUMP_CMD_MASK) == RSX_METHOD_NEW_JUMP_CMD)
				.any())
			{
				const u32 offs = cmd & (jump_type.test_unsafe(0) ? RSX_METHOD_OLD_JUMP_OFFSET_MASK : RSX_METHOD_NEW_JUMP_OFFSET_MASK);
				if (offs == fifo_ctrl->get_pos())
				{
					//Jump to self. Often preceded by NOP
					if (performance_counters.state == FIFO::state::running)
					{
						performance_counters.FIFO_idle_timestamp = get_system_time();
						sync_point_request.release(true);
#ifdef RPCS3_PLATFORM_PS5
						ps5_publish_idle(true); // PS5SX3 TB19: rsx_busy (a jump-to-self stretch begins)
#endif
					}
#ifdef RPCS3_PLATFORM_PS5
					else
					{
						// PS5SX3 (AI-assisted, 2026-12-31): RSXThread.cpp
						ps5_idle_page_locks(performance_counters.FIFO_idle_timestamp, get_system_time() - performance_counters.FIFO_idle_timestamp);
					}
#endif

					performance_counters.state = FIFO::state::spinning;
				}
				else
				{
					last_known_code_start = offs;
				}

				//rsx_log.warning("rsx jump(0x%x) #addr=0x%x, cmd=0x%x, get=0x%x, put=0x%x", offs, m_ioAddress + get, cmd, get, put);
				fifo_ctrl->set_get(offs, cmd);
				return;
			}
			if ((cmd & RSX_METHOD_CALL_CMD_MASK) == RSX_METHOD_CALL_CMD)
			{
				if (fifo_ret_addr != RSX_CALL_STACK_EMPTY)
				{
					// Only one layer is allowed in the call stack.
					rsx_log.error("FIFO: CALL found inside a subroutine (last cmd = 0x%x)", get_fifo_cmd());
					recover_fifo();
					return;
				}

				const u32 offs = cmd & RSX_METHOD_CALL_OFFSET_MASK;
				fifo_ret_addr = fifo_ctrl->get_pos() + 4;
				fifo_ctrl->set_get(offs);
				last_known_code_start = offs;
				return;
			}
			if ((cmd & RSX_METHOD_RETURN_MASK) == RSX_METHOD_RETURN_CMD)
			{
				if (fifo_ret_addr == RSX_CALL_STACK_EMPTY)
				{
					rsx_log.error("FIFO: RET found without corresponding CALL (last cmd = 0x%x)", get_fifo_cmd());
					recover_fifo();
					return;
				}

				// Optimize returning to another CALL
				if ((ctrl->put & ~3) != fifo_ret_addr)
				{
					if (u32 addr = fifo_ctrl->translate_address(fifo_ret_addr); addr != umax)
					{
						const u32 cmd0 = vm::read32(addr);

						// Check for missing step flags, in case the user is single-stepping in the debugger
						if ((cmd0 & RSX_METHOD_CALL_CMD_MASK) == RSX_METHOD_CALL_CMD && cpu_flag::dbg_step - state)
						{
							fifo_ctrl->set_get(cmd0 & RSX_METHOD_CALL_OFFSET_MASK);
							last_known_code_start = ctrl->get;
							fifo_ret_addr += 4;
							return;
						}
					}
				}

				fifo_ctrl->set_get(std::exchange(fifo_ret_addr, RSX_CALL_STACK_EMPTY));
				last_known_code_start = fifo_ctrl->get_pos();
				return;
			}

			// If we reached here, this is likely an error
			fmt::throw_exception("Unexpected command 0x%x (last cmd: 0x%x)", cmd, fifo_ctrl->last_cmd());
		}

		if (const auto state = performance_counters.state;
			state != FIFO::state::running)
		{
			performance_counters.state = FIFO::state::running;

			// Hack: Delay FIFO wake-up according to setting
			// NOTE: The typical spin setup is a NOP followed by a jump-to-self
			// NOTE: There is a small delay when the jump address is dynamically edited by cell
			if (state != FIFO::state::nop)
			{
				fifo_wake_delay();
			}

			// Update performance counters with time spent in idle mode
			performance_counters.idle_time += (get_system_time() - performance_counters.FIFO_idle_timestamp);
#ifdef RPCS3_PLATFORM_PS5
			ps5_publish_idle(false); // PS5SX3 TB19: the session log's rsx_busy column (ps5/video/ps5_rsx_memory.h)
#endif
		}

		do
		{
			if (capture_current_frame) [[unlikely]]
			{
				const u32 reg = (command.reg & 0xfffc) >> 2;
				const u32 value = command.value;

				frame_debug.command_queue.emplace_back(reg, value);

				if (!(reg == NV406E_SET_REFERENCE || reg == NV406E_SEMAPHORE_RELEASE || reg == NV406E_SEMAPHORE_ACQUIRE))
				{
					// todo: handle nv406e methods better?, do we care about call/jumps?
					rsx::frame_capture_data::replay_command replay_cmd;
					replay_cmd.rsx_command = std::make_pair((reg << 2) | (1u << 18), value);

					auto& commands = frame_capture.replay_commands;
					commands.push_back(replay_cmd);

					switch (reg)
					{
					case NV3089_IMAGE_IN:
						capture::capture_image_in(this, commands.back());
						break;
					case NV0039_BUFFER_NOTIFY:
						capture::capture_buffer_notify(this, commands.back());
						break;
					default:
					{
						static constexpr std::array<std::pair<u32, u32>, 3> ranges
						{{
							{NV308A_COLOR, 0x700},
							{NV4097_SET_TRANSFORM_PROGRAM, 32},
							{NV4097_SET_TRANSFORM_CONSTANT, 32}
						}};

						// Use legacy logic - enqueue leading command with count
						// Then enqueue each command arg alone with a no-op command
						for (const auto& range : ranges)
						{
							if (reg >= range.first && reg < range.first + range.second)
							{
								const u32 remaining = std::min<u32>(fifo_ctrl->get_remaining_args_count() + 1,
									(fifo_ctrl->last_cmd() & RSX_METHOD_NON_INCREMENT_CMD_MASK) ? -1 : (range.first + range.second) - reg);

								commands.back().rsx_command.first = (fifo_ctrl->last_cmd() & RSX_METHOD_NON_INCREMENT_CMD_MASK) | (reg << 2) | (remaining << 18);

								for (u32 i = 1; i < remaining && fifo_ctrl->get_pos() + i * 4 != (ctrl->put & ~3); i++)
								{
									replay_cmd.rsx_command = std::make_pair(0, vm::read32(fifo_ctrl->translate_address(fifo_ctrl->get_pos()) + (i * 4)));

									commands.push_back(replay_cmd);
								}

								break;
							}
						}

						break;
					}
					}
				}
			}

			if (m_flattener.is_enabled()) [[unlikely]]
			{
				switch(m_flattener.test(command))
				{
				case FIFO::NOTHING:
				{
					break;
				}
				case FIFO::EMIT_END:
				{
					// Emit end command to close existing scope
					AUDIT(in_begin_end);
					methods[NV4097_SET_BEGIN_END](m_ctx, NV4097_SET_BEGIN_END, 0);
					break;
				}
				case FIFO::EMIT_BARRIER:
				{
					AUDIT(in_begin_end);
					methods[NV4097_SET_BEGIN_END](m_ctx, NV4097_SET_BEGIN_END, 0);
					methods[NV4097_SET_BEGIN_END](m_ctx, NV4097_SET_BEGIN_END, m_flattener.get_primitive());
					break;
				}
				default:
				{
					fmt::throw_exception("Unreachable");
				}
				}

				if (command.reg == FIFO::FIFO_DISABLED_COMMAND)
				{
					// Optimized away
					continue;
				}
			}

			const u32 reg = (command.reg & 0xffff) >> 2;
			const u32 value = command.value;

#ifdef RPCS3_PLATFORM_PS5
			if (ps5_decode)
			{
				// rsx_state::decode, inline (TB19 decode)
				rsx::rsx_state& regs = *m_ctx->register_state;
				regs.latch = std::exchange(regs.registers[reg], value);
			}
			else
#endif
			m_ctx->register_state->decode(reg, value);
#ifdef RPCS3_PLATFORM_PS5
			ps5::frameprof::note_method(reg, m_ctx->register_state->latch == value); // m70 "Frame Profile Targets"

			// m70 "RSX Fast Paths: prefetch": the draw's index array, as soon as its range is known: its first two lines and the places the
			// index fingerprint (VKVertexBuffers.cpp) reads. (m71: the arrays' starts below are "aprefetch".)
			if ((reg == NV4097_SET_INDEX_ARRAY_DMA || (reg >= NV4097_SET_VERTEX_DATA_ARRAY_OFFSET && reg < NV4097_SET_VERTEX_DATA_ARRAY_OFFSET + 16)) &&
				ps5::rsxfast::on(ps5::rsxfast::aprefetch))
			{
				// The index array's start as soon as its address and location are set (most draws read it from its first index), and a
				// vertex array's start as soon as its offset is (the vertex caches' fingerprints read the first vertices).
				const auto& regs = *m_ctx->register_state;
				u32 offset, location;

				if (reg == NV4097_SET_INDEX_ARRAY_DMA)
				{
					offset = regs.index_array_address();
					location = regs.index_array_location();
				}
				else
				{
					offset = value & 0x7fffffff;
					location = value >> 31;
				}

				const u32 base = location == CELL_GCM_LOCATION_LOCAL ? rsx::constants::local_mem_base + offset : iomap_table.get_addr(offset);

				if (base != umax)
				{
					_mm_prefetch(reinterpret_cast<const char*>(vm::g_base_addr + base), _MM_HINT_T0);
				}
			}
			else if (reg == NV4097_DRAW_INDEX_ARRAY && ps5::rsxfast::on(ps5::rsxfast::prefetch))
			{
				const auto& regs = *m_ctx->register_state;
				const u32 type_size = regs.index_type() == rsx::index_array_type::u32 ? 4 : 2;
				const u32 first = value & 0xffffff;
				const u32 bytes = ((value >> 24) + 1) * type_size;
				const u32 offset = regs.index_array_address() + first * type_size;
				const u8 location = regs.index_array_location();
				const u32 base = location == CELL_GCM_LOCATION_LOCAL ? rsx::constants::local_mem_base + offset : iomap_table.get_addr(offset);

				if (base != umax && bytes >= 8)
				{
					const char* p = reinterpret_cast<const char*>(vm::g_base_addr + base);
					_mm_prefetch(p, _MM_HINT_T0);
					_mm_prefetch(p + 64, _MM_HINT_T0);
					_mm_prefetch(p + bytes / 3, _MM_HINT_T0);
					_mm_prefetch(p + bytes / 3 * 2, _MM_HINT_T0);
					_mm_prefetch(p + bytes - 8, _MM_HINT_T0);
				}
			}
#endif

			if (auto method = methods[reg])
			{
				method(m_ctx, reg, value);

				if (state & cpu_flag::again)
				{
					m_ctx->register_state->decode(reg, m_ctx->register_state->latch);
					break;
				}
			}
			else
			{
				if (m_ctx->register_state->latch != value)
				{
					// Something changed, set signal flags if any specified
					m_graphics_state |= state_signals[reg];
				}

#ifdef RPCS3_PLATFORM_PS5
				// "fpack": the packet's following words of registers without a method, in one loop (RSXFIFO.h).
				if (ps5_fpack && !capture_current_frame)
				{
					rsx::rsx_state& regs = *m_ctx->register_state;
					u32 signals = 0;

					if (const u32 taken = fifo_ctrl->ps5_run_plain_words(regs.registers.data(), regs.latch, signals, methods.data(), state_signals.data(),
						ps5_fpack_arrays ? static_cast<u32>(NV4097_SET_INDEX_ARRAY_DMA) : ~0u, ps5_fpack_arrays ? static_cast<u32>(NV4097_SET_VERTEX_DATA_ARRAY_OFFSET) : ~0u, ps5_fpack_arrays ? 16u : 0u))
					{
						m_graphics_state |= signals;
						ps5_inline_reads += taken;
						ps5_fpack_words += taken;
					}
				}
#endif
			}
		}
#ifdef RPCS3_PLATFORM_PS5
		while (ps5_decode ? fifo_ctrl->ps5_read_unsafe_cached(command, ps5_inline_reads) : fifo_ctrl->read_unsafe(command));

		if (ps5_inline_reads)
		{
			ps5::rsxfast::stats().fifo_inline += ps5_inline_reads;
		}

		if (ps5_fpack_words)
		{
			ps5::rsxfast::stats().fpack_words += ps5_fpack_words;
		}
#else
		while (fifo_ctrl->read_unsafe(command));
#endif

		fifo_ctrl->sync_get();

#ifdef RPCS3_PLATFORM_PS5
		// "fmulti": the next packet here, if the thread's loop would do nothing but call run_FIFO again (see above).
		if (!ps5_fmulti)
		{
			return;
		}

		auto& c = ps5::rsxfast::stats();

		if (state)
		{
			c.fm_stop_state++; // the loop's test_stopped() looks at it (a pause, a stop, a method's "again")
			return;
		}

		if (external_interrupt_lock || sync_point_request || m_eng_interrupt_mask)
		{
			c.fm_stop_irq++;
			return;
		}

		if ((m_cycles_counter & 63) == 0)
		{
			c.fm_stop_tasks++; // the loop's local tasks come before this packet
			return;
		}

		m_cycles_counter++;
		c.fm_packets++;
		ps5_next_packet = true;
		}
#endif
	}
}
