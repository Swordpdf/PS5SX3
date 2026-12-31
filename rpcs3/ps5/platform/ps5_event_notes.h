#pragma once

// PS5SX3 (AI-assisted, 2026-12-31): what came into an event queue, and which of the game's objects the thread that waits at it holds, for the
// FIFO-empty report (rsx::thread::ps5_report_long_empty_fifo in RSXThread.cpp; collected by sys_event_ps5_wait_lines in sys_event.cpp; test:
// tools/ps5/tests/test-event-notes-ps5.sh).
//
// In 85 freezes of 1.0 (63 consoles, 31 games; Saints Row 2, PAIN, Assassin's Creed Brotherhood, Heavenly Sword ...) the main thread waits for
// an event, in 84 of them until the game is closed. A report could not tell whether nobody sent it, whether the queue was full (only the
// sender learns of that), or whether the thread got it, went on too early and now waits for one more. The last events with their senders and
// times tell these apart, and the memory that the thread's registers point to has the game's own side of it: a semaphore's count, a queue of
// jobs.
//
// SPDX-License-Identifier: GPL-2.0-only

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ps5
{
	// One in each lv2_event_queue, written under its mutex
	struct event_notes
	{
		struct note
		{
			std::uint64_t us = 0; // when it was sent
			std::uint64_t data1 = 0;
			std::uint32_t sender = 0; // the thread's id; 0: none of the game's (a timer, the RSX's own thread ...)
			bool refused = false;
		};

		std::array<note, 4> last{};
		std::uint32_t taken = 0;   // by the queue or by a thread that waited
		std::uint32_t refused = 0; // the queue was full

		void add(std::uint64_t us, std::uint32_t sender, std::uint64_t data1, bool was_refused)
		{
			last[(taken + refused) % last.size()] = {us, data1, sender, was_refused};
			(was_refused ? refused : taken)++;
		}

		// "37 events and 0 refused; the last, ms before now: 6012.9 SPU[0x2000001] 0x1, 6015.0 PPU[0x1000000] 0x0 refused"
		std::string text(std::uint64_t now) const
		{
			char buf[128];
			std::snprintf(buf, sizeof(buf), "%u events and %u refused", taken, refused);
			std::string out = buf;

			const std::uint32_t all = taken + refused;

			for (std::uint32_t i = 0; i < all && i < last.size(); i++)
			{
				const note& n = last[(all - 1 - i) % last.size()];
				const char* const kind = n.sender >> 24 == 1 ? "PPU" : n.sender >> 24 == 2 ? "SPU" : "RPCS3";

				std::snprintf(buf, sizeof(buf), "%s %.1f %s[0x%x] 0x%llx%s", i ? "," : "; the last, ms before now:", static_cast<double>(static_cast<std::int64_t>(now - n.us)) / 1000.,
					kind, n.sender, static_cast<unsigned long long>(n.data1), n.refused ? " refused" : "");
				out += buf;
			}

			return out;
		}
	};

	constexpr std::size_t c_objects = 16;

	// Where the objects may be that a waiting PPU thread holds: the registers a call keeps, r31 to r14, then what the two innermost functions
	// saved of their callers' r31 to r28 (at the top of their stack frames). Each address once, only where 32 bytes can be read.
	template <typename Readable, typename Read64>
	std::vector<std::uint32_t> objects_held(const std::uint64_t* gpr, Readable&& readable, Read64&& read64)
	{
		std::vector<std::uint32_t> found;

		const auto look = [&](std::uint64_t value)
		{
			const auto address = static_cast<std::uint32_t>(value);

			if (value >> 32 == 0 && value >= 0x10000 && value % 4 == 0 && found.size() < c_objects && std::find(found.begin(), found.end(), address) == found.end() && readable(address, 32))
			{
				found.push_back(address);
			}
		};

		for (unsigned i = 31; i >= 14; i--)
		{
			look(gpr[i]);
		}

		std::uint64_t sp = gpr[1];

		for (unsigned frame = 0; frame < 2; frame++)
		{
			if (sp >> 32 || sp % 8 || !readable(static_cast<std::uint32_t>(sp), 8))
			{
				break;
			}

			const std::uint64_t caller = read64(static_cast<std::uint32_t>(sp));

			// A frame is at least 112 bytes
			if (caller >> 32 || caller % 8 || caller < sp + 112 || !readable(static_cast<std::uint32_t>(caller - 32), 32))
			{
				break;
			}

			for (std::uint32_t i = 1; i <= 4; i++)
			{
				look(read64(static_cast<std::uint32_t>(caller - i * 8)));
			}

			sp = caller;
		}

		return found;
	}
}
