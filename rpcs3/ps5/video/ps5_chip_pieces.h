// PS5SX3 (AI-assisted): where the graphics chip stands, for the report of a freeze in which it does not come back.
//
// The driver only says that a command buffer is not finished, and one holds up to thousands of draws. So the chip itself leaves a number in memory
// as it goes (VK_AMD_buffer_marker): that of the last piece of its work it has finished. A piece is
//   - the start of a drawing command buffer, so that one the chip never began with can be told from one it is stuck in;
//   - a single draw of the game, when nothing was ever drawn with its pipeline (its programs and their state) before;
//   - else up to 64 draws or 4 drawing passes, with what RPCS3 copies and converts between them;
//   - the finished picture's way to the screen (scaling, frame generation, menus) and the rest of a command buffer.
// What the last 1,024 pieces hold is kept here (0.1 MB), and the hang watch's line "guest GPU at" says what is in the one the chip stands in
// (add_place in ps5/platform/ps5_guest_state_text.h). In 1.0 45 freezes with the usual shader mode (38 consoles) end with a chip that does not
// come back, 15 of them in Resident Evil 6, most in the same scene, and nothing in their reports says at what.
//
// The cost: the graphics thread counts a draw and compares its program with the last one's; at the end of a piece it adds one packet of 8 words,
// whose number the chip writes once everything before it is done. Nothing waits for it, and nobody reads it while the game runs.
//
// Without RPCS3's headers, for the host test (tools/ps5/tests/test-guest-state-ps5.sh).
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <iterator>

namespace ps5::chip
{
	using u8 = std::uint8_t;
	using u16 = std::uint16_t;
	using u32 = std::uint32_t;
	using u64 = std::uint64_t;

	// One of the game's vertex programs with one of its fragment programs: their numbers in RPCS3.log's "Add program" lines, 0 for both when RPCS3
	// has not recompiled them. `interpreted`: the shader interpreter drew for them, so the chip runs its shader and not theirs.
	struct program
	{
		u32 vertex = 0;
		u32 fragment = 0;
		bool interpreted = false;
	};

	// The names of their files in the shader cache
	struct program_files
	{
		u64 vertex = 0;
		u64 fragment = 0;
	};

	struct piece
	{
		u32 number = 0;    // the chip writes it when it has finished the piece
		u32 start = 0;     // the number of its command buffer's start (its own for the start itself)
		bool last = false; // of its command buffer
		const char* screen = nullptr; // the finished picture's way to the screen: which part of it (a constant text)
		bool first_draw = false; // nothing was ever drawn with its pipeline before: `files` are those of programs[0]

		u32 passes = 0; // that ended in it
		u32 draws = 0;  // the game's
		u32 jobs = 0;   // compute jobs

		u16 width = 0; // where the game drew last
		u16 height = 0;
		u8 targets = 0; // colour targets
		u8 colour = 0;  // the RSX's numbers: rsx::surface_color_format and
		u8 depth = 0;   // rsx::surface_depth_format2, 0 without
		u8 samples = 0;

		u32 changes = 0;     // how often the program changed ...
		program programs[4]; // ... and the last ones (a ring: the newest is changes - 1)
		program_files files;
	};

	struct place
	{
		bool known = false;  // the chip leaves its numbers
		bool inside = false; // one was seen before the chip had finished its command buffer: they are not kept back until then
		bool kept = false;   // `at` is what the chip stands in
		u32 finished = 0;    // the last piece it finished
		u32 given = 0;       // the last piece of the last command buffer that was closed (its submit may still be under way)
		u32 last = 0;        // the last piece of the command buffer `at` belongs to
		piece at;
	};

	// Written by the graphics thread; another thread may come by with a command buffer of its own, which is told by the buffer the game is drawn
	// into. A function that returns a number ended a piece, and the chip has to write that number (vk::ps5_chip_sign); 0: the piece goes on.
	class recorder
	{
		static constexpr u32 c_pieces = 1024;
		static constexpr u32 c_draws = 64;
		static constexpr u32 c_passes = 4;

		std::array<piece, c_pieces> m_pieces{};
		piece* m_now = nullptr; // from the first reset() on
		const void* m_pipeline = nullptr; // the last draw's; nullptr when the next one has to be looked at in any case
		const char* m_screen = nullptr;

		std::atomic<const void*> m_buffer{nullptr}; // the one the game is drawn into
		std::atomic<u32> m_given{0};
		std::atomic<bool> m_inside{false};
		std::atomic<const volatile u32*> m_sign{nullptr}; // where the chip writes

		u32 next()
		{
			const u32 number = m_now->number;
			const u32 start = m_now->start;

			m_now = &m_pieces[(number + 1) % c_pieces];
			*m_now = {};
			m_now->number = number + 1;
			m_now->start = start;
			m_now->screen = m_screen;
			m_pipeline = nullptr;
			return number;
		}

		bool is_drawn_into(const void* buffer) const
		{
			return buffer && m_buffer.load(std::memory_order_relaxed) == buffer;
		}

		static u32 read(const volatile u32* sign)
		{
			return __atomic_load_n(sign, __ATOMIC_RELAXED);
		}

		// Do the numbers arrive while the chip works on a command buffer, or only once it has finished it? Until one of the first kind was seen.
		void check_inside(const volatile u32* sign)
		{
			if (!m_inside.load(std::memory_order_relaxed))
			{
				const u32 number = read(sign);
				const piece& seen = m_pieces[number % c_pieces];
				m_inside.store(number && seen.number == number && !seen.last, std::memory_order_relaxed);
			}
		}

	public:
		// A renderer begins (with the memory the chip writes to) or ends (nullptr).
		void reset(volatile u32* sign)
		{
			m_sign.store(nullptr, std::memory_order_release);
			m_buffer.store(nullptr, std::memory_order_relaxed);
			m_pieces.fill({});
			m_now = &m_pieces[1];
			m_now->number = 1;
			m_pipeline = nullptr;
			m_screen = nullptr;
			m_given.store(0, std::memory_order_release);
			m_inside.store(false, std::memory_order_relaxed);

			if (sign)
			{
				*sign = 0;
				m_sign.store(sign, std::memory_order_release);
			}
		}

		u32 begin_buffer(const void* buffer)
		{
			const volatile u32* const at = sign();

			if (!at)
			{
				return 0;
			}

			check_inside(at);
			m_buffer.store(buffer, std::memory_order_relaxed);
			m_now->start = m_now->number;
			return next();
		}

		u32 end_buffer(const void* buffer)
		{
			if (!is_drawn_into(buffer))
			{
				return 0;
			}

			check_inside(sign());
			m_buffer.store(nullptr, std::memory_order_relaxed);
			m_now->last = true;

			const u32 number = next();
			m_given.store(number, std::memory_order_release);
			return number;
		}

		// A draw of the game with the pipeline `with` follows. True: split() and use() have to be told about it, else it is counted.
		bool draw(const void* with)
		{
			if (m_pipeline == with && m_now->draws < c_draws)
			{
				m_now->draws++;
				return false;
			}

			return m_buffer.load(std::memory_order_relaxed) != nullptr;
		}

		// `first`: nothing was ever drawn with its pipeline before, so it gets a piece of its own.
		u32 split(bool first)
		{
			return m_now->first_draw || m_now->draws >= c_draws || (first && (m_now->draws || m_now->passes || m_now->jobs)) ? next() : 0;
		}

		piece& use(const void* with, const program& what, const program_files* first)
		{
			m_now->draws++;
			m_now->programs[m_now->changes++ % std::size(m_now->programs)] = what;
			m_pipeline = with;

			if (first)
			{
				m_now->first_draw = true;
				m_now->files = *first;
				m_pipeline = nullptr;
			}

			return *m_now;
		}

		// A drawing pass is about to end in `buffer`.
		u32 end_pass(const void* buffer)
		{
			if (!is_drawn_into(buffer))
			{
				return 0;
			}

			m_pipeline = nullptr;
			return ++m_now->passes >= c_passes || m_now->first_draw ? next() : 0;
		}

		void job(const void* buffer)
		{
			if (is_drawn_into(buffer))
			{
				m_now->jobs++;
			}
		}

		// The game's picture is finished, what follows in `buffer` is `part` of its way to the screen ...
		u32 to_screen(const void* buffer, const char* part)
		{
			m_screen = part;
			return is_drawn_into(buffer) ? next() : 0;
		}

		// ... which ends here.
		void on_screen()
		{
			m_screen = nullptr;

			if (m_now)
			{
				m_now->screen = nullptr;
			}
		}

		// Where the chip writes. The memory goes with the renderer.
		const volatile u32* sign() const
		{
			return m_sign.load(std::memory_order_acquire);
		}

		// From any thread, while the renderer stays. The pieces of a closed command buffer do not change any more, until the graphics thread is
		// 1,024 pieces further.
		place look() const
		{
			place result;
			const volatile u32* const at = sign();

			if (!at)
			{
				return result;
			}

			result.known = true;
			result.inside = m_inside.load(std::memory_order_relaxed);
			result.given = m_given.load(std::memory_order_acquire);
			result.finished = read(at);

			if (result.finished < result.given)
			{
				result.last = result.finished + 1;
				result.at = m_pieces[result.last % c_pieces];
				result.kept = result.at.number == result.last;

				while (result.kept && result.last < result.given && m_pieces[(result.last + 1) % c_pieces].start == result.at.start)
				{
					result.last++;
				}
			}

			return result;
		}
	};

	inline recorder g_recorder;
}
