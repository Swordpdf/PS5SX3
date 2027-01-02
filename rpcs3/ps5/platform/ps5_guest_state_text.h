// RPCS3-PS5 (AI-assisted): the text of the lines ps5_guest_state.h writes, its reads of memory that may be gone, and which of the game's
// SPU programs an SPU runs (also for the crash dump, spu_thread::dump_misc). Without RPCS3's headers, so that a host test builds it
// (tools/ps5/tests/test-guest-state-ps5.sh). Nothing here allocates or takes a lock.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>

#include <unistd.h>

#include "ps5/video/ps5_chip_pieces.h"

namespace ps5::gueststate
{
	using u8 = std::uint8_t;
	using u32 = std::uint32_t;
	using u64 = std::uint64_t;
	using s64 = std::int64_t;

	// A line of bounded length: what does not fit is left out.
	class text
	{
		char m_text[1200];
		std::size_t m_at = 0;

	public:
		text()
		{
			m_text[0] = '\0';
		}

		__attribute__((format(printf, 2, 3))) void add(const char* fmt, ...)
		{
			va_list args;
			va_start(args, fmt);
			const int n = std::vsnprintf(m_text + m_at, sizeof(m_text) - m_at, fmt, args);
			va_end(args);

			if (n > 0)
			{
				m_at = std::min(m_at + static_cast<std::size_t>(n), sizeof(m_text) - 1);
			}
		}

		const char* c_str() const
		{
			return m_text;
		}
	};

	// Copies memory that may be gone: the kernel reads it for a pipe's write, which then fails (EFAULT) where a read in this thread would
	// fault and end the program.
	class safe_reader
	{
		int m_pipe[2]{-1, -1};

	public:
		safe_reader()
		{
			if (::pipe(m_pipe) != 0)
			{
				m_pipe[0] = m_pipe[1] = -1;
			}
		}

		~safe_reader()
		{
			if (m_pipe[0] >= 0)
			{
				::close(m_pipe[0]);
				::close(m_pipe[1]);
			}
		}

		safe_reader(const safe_reader&) = delete;
		safe_reader& operator=(const safe_reader&) = delete;

		bool read(const void* from, void* to, std::size_t size) const
		{
			for (std::size_t done = 0; done < size;)
			{
				// 512 bytes fit into every pipe: the write does not wait
				const ssize_t written = ::write(m_pipe[1], static_cast<const char*>(from) + done, std::min<std::size_t>(size - done, 512));

				if (written <= 0)
				{
					return false;
				}

				for (const std::size_t end = done + static_cast<std::size_t>(written); done < end;)
				{
					const ssize_t got = ::read(m_pipe[0], static_cast<char*>(to) + done, end - done);

					if (got <= 0)
					{
						return false;
					}

					done += static_cast<std::size_t>(got);
				}
			}

			return true;
		}
	};

	inline u32 be32(const u8* p)
	{
		return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
	}

	inline u64 be64(const u8* p)
	{
		return u64{be32(p)} << 32 | be32(p + 4);
	}

	// A name the game gave: at most size - 1 characters, only printable ones and no quotes.
	inline void copy_name(char* to, std::size_t size, const char* from, std::size_t length)
	{
		std::size_t n = 0;

		for (std::size_t i = 0; i < length && from[i] && n + 1 < size; i++)
		{
			if (from[i] >= ' ' && from[i] <= '~' && from[i] != '"')
			{
				to[n++] = from[i];
			}
		}

		to[n] = '\0';
	}

	// The lv2 object a waiting thread's first argument names.
	enum class object_kind : u8
	{
		none,
		missing, // an id of such an object, but no object has it
		lwmutex,
		mutex,
		cond,
		lwcond,
		semaphore,
		event_flag,
		event_queue,
		rwlock,
		spu_group,
	};

	struct object
	{
		object_kind kind = object_kind::none;
		char name[33]{};
		u32 id = 0;
		u32 owner = 0;     // lwmutex, mutex, cond (its mutex's), rwlock: the thread that has it
		u32 other = 0;     // cond and lwcond: the id of their mutex; event queue: its size
		s64 value = 0;     // semaphore: its count; event flag: the pattern; event queue: events in it; mutex: locks; lwmutex: the wake-up kept; SPU group: running threads
		s64 limit = 0;     // semaphore: the most it takes; event queue: its key; SPU group: its state
		u32 control = 0;   // lwmutex: where the game keeps it
		u32 waiting = 0;   // lwmutex: how many wait, as the game's memory says
		u32 recursive = 0; // lwmutex: likewise
		bool readable = false; // lwmutex: owner, waiting and recursive are from the game's memory
	};

	inline const char* group_state(s64 state)
	{
		// spu_group_status (Emu/Cell/lv2/sys_spu.h)
		constexpr const char* names[] = {"not initialized", "initialized", "ready", "waiting", "suspended", "waiting and suspended", "running", "stopped", "destroyed"};
		return state >= 0 && state < static_cast<s64>(std::size(names)) ? names[state] : "?";
	}

	// `owner_name`: the name of the thread in `owner`, or ""
	inline void add_object(text& out, const object& o, const char* owner_name)
	{
		const auto owner = [&](u32 free)
		{
			if (o.owner == free)
			{
				out.add(" free");
			}
			else if (o.owner == 0xfffffffdu)
			{
				out.add(" reserved for a waiting thread"); // lwmutex_reserved (sys_lwmutex.h)
			}
			else
			{
				out.add(" held by 0x%x%s%s", o.owner, *owner_name ? " " : "", owner_name);
			}
		};

		switch (o.kind)
		{
		case object_kind::none:
			return;
		case object_kind::missing:
			out.add("; no object has the id 0x%x", o.id);
			return;
		case object_kind::lwmutex:
			out.add("; lwmutex \"%s\" at 0x%x", o.name, o.control);

			if (o.readable)
			{
				owner(0xffffffffu);
				out.add(", %u waiting, locked %u more times", o.waiting, o.recursive);
			}
			else
			{
				out.add(" not readable");
			}

			out.add(", wake-up kept %lld", static_cast<long long>(o.value));
			return;
		case object_kind::mutex:
			out.add("; mutex \"%s\"", o.name);
			owner(0);
			out.add(", locked %lld more times", static_cast<long long>(o.value));
			return;
		case object_kind::cond:
			out.add("; cond \"%s\", its mutex 0x%x", o.name, o.other);
			owner(0);
			return;
		case object_kind::lwcond:
			out.add("; lwcond \"%s\", its lwmutex 0x%x", o.name, o.other);
			return;
		case object_kind::semaphore:
			out.add("; semaphore \"%s\" count %lld of %lld", o.name, static_cast<long long>(o.value), static_cast<long long>(o.limit));
			return;
		case object_kind::event_flag:
			out.add("; event flag \"%s\" pattern 0x%llx", o.name, static_cast<unsigned long long>(o.value));
			return;
		case object_kind::event_queue:
			out.add("; event queue \"%s\" key 0x%llx, %lld of %u events in it", o.name, static_cast<unsigned long long>(o.limit), static_cast<long long>(o.value), o.other);
			return;
		case object_kind::rwlock:
			out.add("; rwlock \"%s\" owner word 0x%llx", o.name, static_cast<unsigned long long>(o.value));
			return;
		case object_kind::spu_group:
			out.add("; SPU group \"%s\" %s, %lld running", o.name, group_state(o.limit), static_cast<long long>(o.value));
			return;
		}
	}

	// The different calls among a thread's last ones, the newest first.
	struct calls
	{
		static constexpr u32 max = 8;

		struct call
		{
			const char* name;
			u64 args[2];
			u64 result;
			u32 times;
		};

		call list[max];
		u32 count = 0;
		u32 others = 0;

		// From the newest call to the oldest. A call with the same first argument as a newer one only counts there.
		void note(const char* name, u64 arg0, u64 arg1, u64 result)
		{
			for (u32 i = 0; i < count; i++)
			{
				if (list[i].name == name && list[i].args[0] == arg0)
				{
					list[i].times++;
					return;
				}
			}

			if (count < max)
			{
				list[count++] = {name, {arg0, arg1}, result, 1};
			}
			else
			{
				others++;
			}
		}
	};

	inline void add_calls(text& out, const calls& c, u32 most)
	{
		u32 others = c.others;

		for (u32 i = 0; i < c.count; i++)
		{
			const calls::call& one = c.list[i];

			if (i >= most)
			{
				others += one.times;
				continue;
			}

			out.add("%s", i ? ", " : "; last calls: ");

			if (one.times > 1)
			{
				out.add("%u x ", one.times);
			}

			out.add("%s(0x%llx, 0x%llx) = 0x%llx", one.name ? one.name : "?", static_cast<unsigned long long>(one.args[0]),
				static_cast<unsigned long long>(one.args[1]), static_cast<unsigned long long>(one.result));
		}

		if (others)
		{
			out.add(" and %u more", others);
		}
	}

	// What an SPU instruction reads, writes or stops with, when it is one an SPU can wait in.
	inline void add_spu_instruction(text& out, u32 op)
	{
		const u32 opcode = op >> 21;

		if (opcode == 0)
		{
			out.add(" stop 0x%x", op & 0x3fff);
			return;
		}

		if (opcode != 0x00d && opcode != 0x10d) // rdch, wrch
		{
			return;
		}

		const char* channel = nullptr;

		switch ((op >> 7) & 0x7f)
		{
		case 0: channel = "SPU_RdEventStat"; break;
		case 3: channel = "SPU_RdSigNotify1"; break;
		case 4: channel = "SPU_RdSigNotify2"; break;
		case 21: channel = "MFC_Cmd"; break;
		case 23: channel = "MFC_WrTagUpdate"; break;
		case 24: channel = "MFC_RdTagStat"; break;
		case 25: channel = "MFC_RdListStallStat"; break;
		case 27: channel = "MFC_RdAtomicStat"; break;
		case 28: channel = "SPU_WrOutMbox"; break;
		case 29: channel = "SPU_RdInMbox"; break;
		case 30: channel = "SPU_WrOutIntrMbox"; break;
		default: break;
		}

		out.add(" %s %s", opcode == 0x00d ? "rdch" : "wrch", channel ? channel : "(another channel)");
	}

	// Which of the game's SPU programs a SPURS kernel runs, from its own words in local storage (SpursKernelContext and SpursTasksetContext,
	// Emu/Cell/Modules/cellSpurs.h).
	struct spu_program
	{
		u32 spurs = 0;    // its CellSpurs; 0: no SPURS kernel, or its words are overwritten
		u32 workload = 0; // the workload's id, and its program (for tasks and jobs: the module that starts them)
		u32 address = 0;
		u32 taskset = 0;  // when that is the task module: what it runs
		u32 task = 0;
		u32 elf = 0;
	};

	// `word`: gives the word at an address of local storage. `spurs`: the CellSpurs its thread was started with, or 0.
	template <typename F>
	spu_program find_spu_program(u32 spurs, F&& word)
	{
		spu_program p;

		if (!spurs || word(0x1c4) != spurs)
		{
			return p;
		}

		p.spurs = spurs;
		p.workload = word(0x1dc);
		p.address = word(0x1d4);

		// "SPURSTASK MODULE"
		if (word(0x2840) == 0x53505552 && word(0x2844) == 0x53544153 && word(0x2848) == 0x4b204d4f && word(0x284c) == 0x44554c45)
		{
			p.taskset = word(0x27bc);
			p.task = word(0x27d4);
			p.elf = word(0x2794);
		}

		return p;
	}

	inline void add_spu_program(text& out, const spu_program& p)
	{
		out.add("SPURS workload %u at 0x%x", p.workload, p.address);

		if (p.taskset)
		{
			out.add(", task %d of taskset 0x%x, its ELF at 0x%x", static_cast<int>(p.task), p.taskset, p.elf);
		}
	}

	// An SPU that runs into empty memory stops there (stop 0): where the zeros around `pc` start and end, and the two instructions before them,
	// which tell whether a program ran off its end or jumped there. Nothing when there is something at `pc`.
	template <typename F>
	void add_empty_memory(text& out, u32 pc, F&& word)
	{
		constexpr u32 last_word = 0x3fffc;
		u32 from = pc & last_word, to = from;

		if (word(from))
		{
			return;
		}

		while (from && !word(from - 4))
		{
			from -= 4;
		}

		while (to < last_word && !word(to + 4))
		{
			to += 4;
		}

		out.add("nothing but zeros from 0x%05x to 0x%05x", from, to + 3);

		if (from >= 8)
		{
			out.add(", before them %08x %08x", word(from - 8), word(from - 4));
		}
	}

	// A SPURS instance: the first 256 bytes of its CellSpurs (Emu/Cell/Modules/cellSpurs.h) and where each workload's program is.
	struct spurs
	{
		u32 address = 0;
		u32 group = 0;
		u8 head[0x100]{};
		u32 program[32]{};
	};

	inline void add_spurs(text& out, const spurs& s)
	{
		const u8* h = s.head;
		const bool two = (h[0x74] & 0x40) != 0; // SF1_32_WORKLOADS: SPURS2's kernel, which packs the counts of workloads 0-15 and 16-31 into one byte
		const u32 enabled = be32(h + 0xb0);

		out.add("SPURS 0x%x (SPU group 0x%x, %u SPUs, idle ones 0x%02x, kernel %u): workloads enabled 0x%08x, signalled 0x%04x%04x, message 0x%02x, flag 0x%x of workload %u",
			s.address, s.group, h[0x76], h[0x73], two ? 2u : 1u, enabled, be32(h + 0x70) >> 16, be32(h + 0x78) >> 16, h[0x72], be32(h + 0x6c), h[0x77]);

		u32 idle = 0;

		for (u32 w = 0; w < (two ? 32u : 16u); w++)
		{
			if (!(enabled & (0x80000000u >> w)))
			{
				continue;
			}

			const u32 i = w & 15;
			const bool high = w >= 16;
			const auto packed = [&](u32 at) -> u32 { return two ? (high ? h[at + i] >> 4 : h[at + i] & 15) : h[at + i]; };
			const u32 ready = h[(high ? 0x10 : 0x00) + i];
			const u32 wants_idle = two ? 0 : h[0x10 + i];
			const u32 on = packed(0x20);
			const u32 pending = packed(0x30);
			const bool signalled = (be32(h + (high ? 0x78 : 0x70)) & (0x80000000u >> i)) != 0;

			if (!ready && !wants_idle && !on && !pending && !signalled)
			{
				idle |= 0x80000000u >> w;
				continue;
			}

			out.add("; #%u at 0x%x wants %u", w, s.program[w], ready);

			if (wants_idle)
			{
				out.add("+%u", wants_idle);
			}

			out.add(", has %u of %u SPUs, %u coming%s, state %u", on, packed(0x50), pending, signalled ? ", signalled" : "", h[(high ? 0xd0 : 0x80) + i]);
		}

		out.add("; with nothing to do 0x%08x", idle);
	}

	// How far the graphics chip is with a command buffer, as its fence says.
	enum class buffer_state : u8
	{
		unused,
		not_given,  // it waits for the thread that submits, or the driver's submit has not come back with it
		unfinished,
		finished,   // and RPCS3 has not noticed yet
	};

	struct chip_work
	{
		u32 not_given = 0;
		u32 unfinished = 0;
		u32 finished = 0;
		u32 oldest = 0; // the oldest unfinished one: how many were begun after it
	};

	// `state(i)`: of the i-th last begun of `count` command buffers.
	template <typename F>
	chip_work look_at_buffers(u32 count, F&& state)
	{
		chip_work work;

		for (u32 i = 0; i < count; i++)
		{
			switch (state(i))
			{
			case buffer_state::unused:
				break;
			case buffer_state::not_given:
				work.not_given++;
				break;
			case buffer_state::unfinished:
				work.unfinished++;
				work.oldest = i;
				break;
			case buffer_state::finished:
				work.finished++;
				break;
			}
		}

		return work;
	}

	// The hang watch's question to the graphics chip, and the answer. RPCS3's thread for finished command buffers (vk::driver_manager_t) asks the
	// driver: a call into the driver may not come back while another thread's submit does not, and the watch has to go on.
	struct chip_question
	{
		std::atomic<u32> asked{0};    // the number of the last question ...
		std::atomic<u32> answered{0}; // ... and of the last one that was answered; what is below belongs to it
		chip_work drawing[2];         // at once and, when something was unfinished, 0.2 s later
		chip_work copying[2];
	};

	inline chip_question g_chip;

	inline void add_chip_work(text& out, const char* what, const chip_work& work)
	{
		out.add("%s %u not finished by the chip", what, work.unfinished);

		if (work.unfinished)
		{
			out.add(" (%u begun after the oldest of them)", work.oldest);
		}

		out.add(", %u finished, %u not given to it", work.finished, work.not_given);
	}

	inline void add_chip(text& out, const chip_question& chip)
	{
		add_chip_work(out, "command buffers: drawing", chip.drawing[0]);
		add_chip_work(out, "; copying", chip.copying[0]);

		if (chip.drawing[0].unfinished || chip.copying[0].unfinished)
		{
			out.add("; 0.2 s later %u (%u) and %u (%u) not finished", chip.drawing[1].unfinished, chip.drawing[1].oldest, chip.copying[1].unfinished, chip.copying[1].oldest);
		}
	}

	// "12/34"; "12/34 (interpreted)" when the shader interpreter drew for them, and without their numbers only that.
	inline void add_programs(text& out, const chip::program& what)
	{
		if (what.vertex || what.fragment || !what.interpreted)
		{
			out.add("%u/%u%s", what.vertex, what.fragment, what.interpreted ? " (interpreted)" : "");
			return;
		}

		out.add("(interpreted)");
	}

	// What the chip stands in (ps5/video/ps5_chip_pieces.h says what a piece is).
	inline void add_place(text& out, const chip::place& place)
	{
		const chip::piece& at = place.at;

		if (!place.known)
		{
			out.add("not known: the driver has no buffer markers, or the Vulkan Command Worker is on");
			return;
		}

		if (place.finished >= place.given)
		{
			out.add("the chip has finished all %u pieces of drawing work recorded for it", place.given);
			return;
		}

		out.add("the chip has finished %u of the %u pieces of drawing work recorded for it", place.finished, place.given);

		if (!place.inside)
		{
			out.add(" (its numbers may come late: none was ever seen from inside of a command buffer)");
		}

		if (!place.kept)
		{
			out.add("; what the next one was is not kept any more");
			return;
		}

		if (at.number == at.start)
		{
			out.add("; it has not begun with the command buffer that comes next (%u pieces)", place.last - at.start + 1);
			return;
		}

		out.add("; it stands in piece %u of %u of a command buffer", at.number - at.start + 1, place.last - at.start + 1);

		if (at.screen)
		{
			out.add(", on the finished picture's way to the screen (%s)", at.screen);
		}

		out.add(": %u draws, %u passes ended, %u compute jobs", at.draws, at.passes, at.jobs);

		if (at.changes)
		{
			out.add("; drawn last to %ux%u, %u colour targets of format %u, depth format %u, %u samples; ", at.width, at.height, at.targets, at.colour, at.depth, at.samples);

			if (at.first_draw && at.programs[0].interpreted)
			{
				out.add("the first draw ever with this pipeline of the shader interpreter, for program ");
				add_programs(out, at.programs[0]);
				return;
			}

			if (at.first_draw)
			{
				out.add("the first draw ever with this pipeline of program %u/%u (%llX.vp, %llX.fp)", at.programs[0].vertex, at.programs[0].fragment,
					static_cast<unsigned long long>(at.files.vertex), static_cast<unsigned long long>(at.files.fragment));
				return;
			}

			const u32 kept = std::size(at.programs);
			out.add("its last programs of %u:", at.changes);

			for (u32 i = at.changes; i > 0 && at.changes - i < kept; i--)
			{
				out.add(" ");
				add_programs(out, at.programs[(i - 1) % kept]);
			}
		}
	}
}
