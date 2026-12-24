#pragma once

#include "util/types.hpp"
#include "Emu/RSX/gcm_enums.h"

#include <span>

struct RsxDmaControl;

namespace rsx
{
	class thread;
	struct rsx_iomap_table;

	// RPCS3-PS5 (PS5SX3 TB19.5): upstream RPCS3 #19606 + #19820 (FIFO GET is the read pointer: the end of the block the Atomic FIFO read
	// ahead, which stops at jumps / calls / returns) for the games ps5.yml's "FIFO GET Read Pointer Games" names (Need for Speed: The Run
	// in ps5-defaults.yml); every other game keeps GET as the execution position, as in TB19.4. Set for each game before its RSX starts
	// (ps5/platform/ps5_emu_fixups.cpp), cleared by Emulator::Load; a FIFO_control takes the value it finds when it is made.
	extern bool g_fifo_get_read_pointer;

	namespace FIFO
	{
		enum internal_commands : u32
		{
			FIFO_NOP = 0xBABEF1F4,
			FIFO_EMPTY = 0xDEADF1F0,
			FIFO_BUSY = 0xBABEF1F0,
			FIFO_ERROR = 0xDEADBEEF,
			FIFO_PACKET_BEGIN = 0xF1F0,
			FIFO_DISABLED_COMMAND = 0xF1F4,
			FIFO_DRAW_BARRIER = 0xF1F8,
		};

		enum flatten_op : u32
		{
			NOTHING = 0,
			EMIT_END = 1,
			EMIT_BARRIER = 2
		};

		enum class state : u8
		{
			running = 0,
			empty = 1,    // PUT == GET
			spinning = 2, // Puller continuously jumps to self addr (synchronization technique)
			nop = 3,      // Puller is processing a NOP command
			lock_wait = 4,// Puller is processing a lock acquire
			paused = 5,   // Puller is paused externallly
		};

		enum class interrupt_hint : u8
		{
			conditional_render_eval = 1,
			zcull_sync = 2
		};

		struct register_pair
		{
			u32 reg;
			u32 value;

			void set(u32 reg, u32 val)
			{
				this->reg = reg;
				this->value = val;
			}
		};

		class flattening_helper
		{
			enum register_props : u8
			{
				none = 0,
				skip_on_match = 1,
				always_ignore = 2
			};

			enum optimization_hint : u8
			{
				unknown,
				load_low,
				load_unoptimizable,
				application_not_compatible
			};

			// Workaround for MSVC, C2248
			static constexpr u8 register_props_always_ignore = register_props::always_ignore;

			static constexpr std::array<u8, 0x10000 / 4> m_register_properties = []
			{
				constexpr std::array<std::pair<u32, u32>, 4> ignorable_ranges =
				{{
					// General
					{ NV4097_INVALIDATE_VERTEX_FILE, 3 }, // PSLight clears VERTEX_FILE[0-2]
					{ NV4097_INVALIDATE_VERTEX_CACHE_FILE, 1 },
					{ NV4097_INVALIDATE_L2, 1 },
					{ NV4097_INVALIDATE_ZCULL, 1 }
				}};

				std::array<u8, 0x10000 / 4> register_properties{};

				for (const auto& method : ignorable_ranges)
				{
					for (u32 i = 0; i < method.second; ++i)
					{
						register_properties[method.first + i] |= register_props_always_ignore;
					}
				}

				return register_properties;
			}();

			u32 deferred_primitive = 0;
			u32 draw_count = 0;
			bool in_begin_end = false;

			bool enabled = false;
			u32  num_collapsed = 0;
			optimization_hint fifo_hint = unknown;

			void reset(bool _enabled);

		public:
			flattening_helper() = default;
			~flattening_helper() = default;

			u32 get_primitive() const { return deferred_primitive; }
			bool is_enabled() const { return enabled; }

			void force_disable();
			void evaluate_performance(u32 total_draw_count);
			inline flatten_op test(register_pair& command);
		};

		class FIFO_control
		{
		private:
			mutable rsx::thread* m_thread;
			RsxDmaControl* m_ctrl = nullptr;
			const rsx::rsx_iomap_table* m_iotable;
			bool m_local_memory = false; // offsets are local memory offsets, not IO offsets (see translate_address)
			u32 m_fifo_pos = 0; // the execution position; GET is the read pointer with g_fifo_get_read_pointer (upstream RPCS3 #19606, see sync_get)
			bool m_get_read_pointer = false; // PS5SX3 TB19.5: g_fifo_get_read_pointer as this RSX started

			u32 m_memwatch_addr = 0;
			u32 m_memwatch_cmp = 0;

			u32 m_command_reg = 0;
			u32 m_command_inc = 0;
			u32 m_remaining_commands = 0;
			u32 m_args_ptr = 0;
			u32 m_cmd = ~0u;
			u32 m_next_cmd_entry = ~0u; // the next command header (upstream RPCS3 #19820: the read-ahead stops at FIFO control commands)

			u32 m_cache_addr = 0;
			u32 m_cache_size = 0;
			alignas(64) std::byte m_cache[8][128];
#ifdef RPCS3_PLATFORM_PS5
			u32 m_prefetch_line = 0; // m70 "RSX Fast Paths: prefetch": the last command buffer line prefetched (guest address)
#endif

		public:
			FIFO_control(rsx::thread* pctrl);
			~FIFO_control() = default;

			u32 translate_address(u32 addr) const;

			std::pair<bool, u32> fetch_u32(u32 addr);
			void invalidate_cache() { m_cache_size = 0; }

			// RPCS3-PS5 (m58, ps5.yml "RSX Fast Paths: fifo"): fetch_u32's hit path, inline: a word of the window it has already copied.
			bool cached_u32(u32 addr, u32& out) const
			{
				const u32 offset = addr - m_cache_addr;

				if (offset >= m_cache_size)
				{
					return false;
				}

				const std::byte* p = &m_cache[0][0] + offset;
				out = (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) | (static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);
				return true;
			}

			u32 get_pos() const { return m_fifo_pos; }
			bool get_is_read_pointer() const { return m_get_read_pointer; } // PS5SX3 TB19.5: upstream #19606's GET for this run
			u32 last_cmd() const { return m_cmd; }
			void sync_get() const;
			std::span<const u32> get_current_arg_ptr(u32 length_in_words) const;
			u32 get_remaining_args_count() const { return m_remaining_commands; }
			void restore_state(u32 cmd, u32 count, u32 position);
			void inc_get(bool wait);

			void set_get(u32 get, u32 spin_cmd = 0);
			void abort();

			template <bool = true>
			u32 read_put() const;

			void read(register_pair& data);
			inline bool read_unsafe(register_pair& data);

#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB19 ("RSX Fast Paths: decode", ps5/video/ps5_rsx_fast.h): read_unsafe for RSX FIFO Fetch Accuracy's atomic mode
			// with the fifo fast path on, inline: the packet's next argument when the copied window holds it (the same updates read_unsafe
			// makes then), else read_unsafe itself. `inline_reads` counts the words read here (the caller adds them to the fifo counter
			// once). Only for a caller that has checked the accuracy is not Fast (the window is not kept up to date then). A template so
			// that only the file that runs it (RSXFIFO.cpp, which defines read_unsafe) makes it.
			template <typename = void>
			bool ps5_read_unsafe_cached(register_pair& data, u64& inline_reads)
			{
				if (m_remaining_commands)
				{
					const u32 offset = m_fifo_pos + 4 - m_cache_addr;

					if (offset < m_cache_size) [[likely]]
					{
						const std::byte* p = &m_cache[0][0] + offset;
						const u32 arg = (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) | (static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);

						m_fifo_pos += 4;
						m_command_reg += m_command_inc;
						--m_remaining_commands;
						data.set(m_command_reg, arg);
						inline_reads++;
						return true;
					}
				}

				return read_unsafe(data);
			}

			// PS5SX3 ps5sx3-tod-rsx round 4 ("RSX Fast Paths: fmulti", ps5/video/ps5_rsx_fast.h): read()'s common path, inline, for the
			// next packet's header when run_FIFO goes on with it: no argument left of the last packet, no memwatch, the header and its
			// first argument inside the copied window, a method header (not a jump, call, return or error) with at least one argument.
			// Then the same updates read() makes (m_cmd, the next entry, the packet's register, increment and count, the position past
			// the header) and the first argument into `data`; `inline_reads` gets the two words read() counts. False otherwise: the
			// caller reads it with read(). For a caller that has checked RSX FIFO Fetch Accuracy is Atomic and the fifo path is on.
			template <typename = void>
			bool ps5_read_header_cached(register_pair& data, u64& inline_reads)
			{
				if (m_remaining_commands || m_memwatch_addr)
				{
					return false;
				}

				const u32 offset = m_fifo_pos - m_cache_addr;

				if (offset >= m_cache_size || m_cache_size - offset < 8)
				{
					return false;
				}

				const std::byte* const p = &m_cache[0][0] + offset;
				const u32 cmd = (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) | (static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);
				const u32 count = (cmd >> 18) & 0x7ff;

				if ((cmd & RSX_METHOD_NON_METHOD_CMD_MASK) || !count)
				{
					return false;
				}

				m_cmd = cmd;
				m_next_cmd_entry = m_fifo_pos + count * 4 + 4;

				if (count > 1)
				{
					m_command_reg = cmd & 0xfffc;
					m_command_inc = ((cmd & RSX_METHOD_NON_INCREMENT_CMD_MASK) == RSX_METHOD_NON_INCREMENT_CMD) ? 0 : 4;
					m_remaining_commands = count - 1;
				}

				m_fifo_pos += 4;
				const u32 arg = (static_cast<u32>(p[4]) << 24) | (static_cast<u32>(p[5]) << 16) | (static_cast<u32>(p[6]) << 8) | static_cast<u32>(p[7]);
				data.set(cmd & 0xfffc, arg);
				inline_reads += 2;
				return true;
			}

			// PS5SX3 ps5sx3-tod-rsx round 3 ("RSX Fast Paths: fpack", ps5/video/ps5_rsx_fast.h): after a word whose register has no method,
			// the packet's following words of such registers, in one loop that keeps the read position, the register and the count in
			// locals (run_FIFO's loop stores and reloads them through memory every word). What each word does is what run_FIFO does for
			// it: the register gets the value, and a register whose value changed adds its state_signals bits (gathered in `signals`).
			// It stops before a word whose register has a method, one outside the copied window, the packet's end, or the register
			// `stop_reg` and the `stop_count` registers from `stop_first` (run_FIFO passes the index array's and the vertex arrays'
			// registers while "aprefetch" looks at them); `latch` gets the last word's old value, as decode leaves it. Returns the words
			// it took (read as ps5_read_unsafe_cached would have).
			template <typename Method>
			u32 ps5_run_plain_words(u32* registers, u32& latch, u32& signals, const Method* methods, const u32* state_signals, u32 stop_reg, u32 stop_first, u32 stop_count)
			{
				u32 remaining = m_remaining_commands;
				u32 pos = m_fifo_pos;
				u32 command_reg = m_command_reg;
				const u32 inc = m_command_inc;
				const u32 cache_addr = m_cache_addr;
				const u32 cache_size = m_cache_size;
				const std::byte* const cache = &m_cache[0][0];
				u32 done = 0;
				u32 sig = 0;
				u32 old = 0;

				while (remaining)
				{
					const u32 offset = pos + 4 - cache_addr;

					if (offset >= cache_size)
					{
						break;
					}

					const u32 next_reg = command_reg + inc;
					const u32 reg = (next_reg & 0xffff) >> 2;

					if (methods[reg] || reg == stop_reg || reg - stop_first < stop_count)
					{
						break;
					}

					const std::byte* const p = cache + offset;
					const u32 value = (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) | (static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);
					old = registers[reg];
					registers[reg] = value;
					sig |= old != value ? state_signals[reg] : 0u;
					pos += 4;
					command_reg = next_reg;
					--remaining;
					++done;
				}

				if (done)
				{
					m_fifo_pos = pos;
					m_command_reg = command_reg;
					m_remaining_commands = remaining;
					latch = old;
					signals |= sig;
				}

				return done;
			}
#endif
			bool skip_methods(u32 count);
		};
	}
}
