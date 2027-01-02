// RPCS3-PS5 (AI-assisted): what the game's own threads wait for when its picture stops, for logs/hang.log.
//
// The hang watch (ps5_hangwatch.h) says where the program's threads are in RPCS3's code. In most of 1.0's freezes every one of them is where
// RPCS3 waits for the game: a PPU thread for a lock, the RSX thread for commands, the SPU threads for an event. What was missing: which thread
// of the game has the lock, what the thread that polls asks for, what the SPUs were given to do. So each snapshot of a running game ends with
//   guest RSX    the FIFO's registers and the words there, the last semaphore (what it wants, what it holds) and label
//   guest PPU    a line a thread: the system call it is in, since when, from where, the state of the object it waits for, its last calls
//   guest SPU    a line a thread: what it waits for or where it goes in the next milliseconds, its reservation (did the data change?),
//                mailboxes, MFC, the SPURS workload or task it runs
//   guest SPURS  a line an instance: which workloads want SPUs and which have some
//   guest GPU    whether the graphics chip has finished the command buffers it was given. In 123 freezes of 1.0 RPCS3 waits for the chip, for a
//                free picture or for a submit to the driver, and nothing says whether the chip is stuck or the program
//
// Made for the moment of a freeze: no allocation, no wait for a lock (the id table's is tried: a freeze can be a deadlock on it), RPCS3's
// objects are only looked at while that lock is held, the game's memory only through the kernel, which reports an error where a read of
// memory that is gone would end the program. Every line and their number are bounded.
//
// Header only, for ps5_main.cpp: it needs RPCS3's headers, which the hang watch does without (its host test).
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/platform/ps5_guest_state_text.h"

#include "Emu/System.h"
#include "Emu/IdManager.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/Cell/lv2/sys_cond.h"
#include "Emu/Cell/lv2/sys_event.h"
#include "Emu/Cell/lv2/sys_event_flag.h"
#include "Emu/Cell/lv2/sys_lwcond.h"
#include "Emu/Cell/lv2/sys_lwmutex.h"
#include "Emu/Cell/lv2/sys_mutex.h"
#include "Emu/Cell/lv2/sys_rsx.h"
#include "Emu/Cell/lv2/sys_rwlock.h"
#include "Emu/Cell/lv2/sys_semaphore.h"
#include "Emu/Cell/lv2/sys_spu.h"
#include "Emu/Cell/lv2/sys_time.h"
#include "Emu/RSX/RSXThread.h"

#include <chrono>
#include <shared_mutex>
#include <thread>

// VKCommandStream.cpp: asks g_chip's next question. Takes no lock and does not wait; false when there is nobody to ask (no Vulkan renderer).
extern bool ps5_ask_graphics_chip();

namespace ps5::gueststate::detail
{
	constexpr u32 c_max_ppu = 128;
	constexpr u32 c_max_spu = 48;
	constexpr u32 c_max_spurs = 4;
	constexpr u32 c_looks = 8; // at where an SPU is, a millisecond apart
	constexpr u32 c_chip_ms = 600; // for the graphics chip's answer (0.2 s of them pass between its two looks)

	struct ppu_copy
	{
		u32 id;
		u32 cia;
		u32 link;
		u64 sp;
		bs_t<cpu_flag> state;
		s64 asleep_us; // -1: it does not sleep
		const char* function; // the call it is in; null: it runs the game's own code
		u64 args[4];
		u64 gpr[8]; // r3-r10
		char name[32];
		object waits_for;
		calls last;
	};

	struct spu_copy
	{
		u32 id;
		u32 pc;
		u32 link;
		u32 code[2];
		u32 then[c_looks]; // the other addresses it was at in the milliseconds after
		u32 thens;
		bs_t<cpu_flag> state;
		s64 waits_us; // -1: in none of the functions that note it
		const char* function;
		u32 event_mask;
		u32 events;
		u32 reservation;
		u8 data[128]; // the reservation's, as the SPU read it
		u32 mailboxes[3]; // values in the inbound, the outbound and the outbound interrupt mailbox
		u32 signals[2];
		bool has_signal[2];
		u32 tag_mask;
		u32 queued;
		spu_mfc_cmd command;
		char name[32];
		u32 group;
		char group_name[33];
		u32 group_state;
		u32 group_running;
		spu_program program;
	};

	struct rsx_copy
	{
		bool have;
		u32 put, get, ref; // the game's memory: 0 when it cannot be read
		u32 position;
		u32 get_at; // where in the game's memory
		u32 semaphore_command;
		u32 semaphore_command_at;
		u32 semaphore;
		u32 label, label_value;
		u64 flips;
		bs_t<cpu_flag> state;
	};

	// Too much for the watch's stack, and an allocation could wait for the freeze's own lock
	inline ppu_copy g_ppu[c_max_ppu];
	inline spu_copy g_spu[c_max_spu];
	inline spurs g_spurs[c_max_spurs];
	inline rsx_copy g_rsx;
	inline u32 g_ppus, g_spus, g_spurses;
	inline u32 g_left_out;
	inline u32 g_resting_spus; // of groups that do not run
	inline chip::place g_place; // what the graphics chip stands in

	inline bool read_game(const safe_reader& reader, u64 address, void* to, u32 size)
	{
		return address && !(address >> 32) && vm::check_addr(address, vm::page_readable, size) && reader.read(vm::g_sudo_addr + address, to, size);
	}

	inline void copy_object_name(object& o, u64 name)
	{
		char text[sizeof(name)];
		std::memcpy(text, &name, sizeof(name));
		copy_name(o.name, sizeof(o.name), text, sizeof(text));
	}

	// The lv2 object `id` names, if it is of a kind a thread waits for. With the id table's lock held.
	inline object look_at_object(u64 id64)
	{
		object o;

		if (id64 >> 32)
		{
			return o;
		}

		const u32 id = o.id = static_cast<u32>(id64);
		o.kind = object_kind::missing;

		switch (id >> 24)
		{
		case lv2_lwmutex::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_lwmutex>(id))
			{
				o.kind = object_kind::lwmutex;
				o.control = p->control.addr();
				o.value = p->lv2_control.raw().signaled;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_mutex::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_mutex>(id))
			{
				o.kind = object_kind::mutex;
				o.owner = p->control.raw().owner;
				o.value = p->lock_count;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_cond::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_cond>(id))
			{
				o.kind = object_kind::cond;
				o.other = p->mtx_id;
				o.owner = p->mutex ? +p->mutex->control.raw().owner : 0;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_lwcond::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_lwcond>(id))
			{
				o.kind = object_kind::lwcond;
				o.other = p->lwid;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_sema::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_sema>(id))
			{
				o.kind = object_kind::semaphore;
				o.value = p->val;
				o.limit = p->max;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_event_flag::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_event_flag>(id))
			{
				o.kind = object_kind::event_flag;
				o.value = p->pattern;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_event_queue::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_event_queue>(id))
			{
				o.kind = object_kind::event_queue;
				o.value = p->events.size();
				o.other = p->size;
				o.limit = p->key;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_rwlock::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_obj, lv2_rwlock>(id))
			{
				o.kind = object_kind::rwlock;
				o.value = p->owner;
				copy_object_name(o, p->name);
			}
			return o;
		case lv2_spu_group::id_base >> 24:
			if (const auto p = idm::check_unlocked<lv2_spu_group>(id))
			{
				o.kind = object_kind::spu_group;
				o.value = p->running;
				o.limit = p->run_state.load();
				copy_name(o.name, sizeof(o.name), p->name.c_str(), p->name.size());
				return o;
			}
			[[fallthrough]]; // these ids look like addresses of the game's memory
		default:
			o.kind = object_kind::none;
			return o;
		}
	}

	inline void copy_ppu(ppu_thread& ppu)
	{
		if (g_ppus >= c_max_ppu)
		{
			g_left_out++;
			return;
		}

		ppu_copy& c = g_ppu[g_ppus++] = {};
		c.id = ppu.id;
		c.cia = ppu.cia;
		c.link = static_cast<u32>(ppu.lr);
		c.sp = ppu.gpr[1];
		c.state = +ppu.state;
		c.function = ppu.current_function;

		// 0 while it runs, and when it was woken (lv2_obj::sleep, schedule_all)
		const u64 since = ppu.start_time;
		c.asleep_us = since ? static_cast<s64>(get_guest_system_time() - since) : -1;

		std::copy_n(ppu.syscall_args, std::size(c.args), c.args);
		std::copy_n(ppu.gpr + 3, std::size(c.gpr), c.gpr);

		if (const auto name = ppu.ppu_tname.load())
		{
			copy_name(c.name, sizeof(c.name), name->c_str(), name->size());
		}

		if (c.function)
		{
			c.waits_for = look_at_object(c.args[0]);
		}

		// The ring is written by the thread itself, which may be running: a line may then mix two calls, and nothing worse
		const auto& ring = ppu.syscall_history;

		if (const usz size = ring.data.size())
		{
			const u64 end = ring.index;

			for (u64 i = 1; i <= end && i <= size && i <= 64; i++)
			{
				const auto& call = ring.data[(end - i) % size];
				c.last.note(call.func_name, call.args[0], call.args[1], call.error);
			}
		}
	}

	inline void copy_spu(const safe_reader& reader, spu_thread& spu)
	{
		const lv2_spu_group* const group = spu.group;
		const u32 group_state = group ? static_cast<u32>(group->run_state.load()) : SPU_THREAD_GROUP_STATUS_RUNNING;

		if (group_state != SPU_THREAD_GROUP_STATUS_RUNNING && group_state != SPU_THREAD_GROUP_STATUS_WAITING && group_state != SPU_THREAD_GROUP_STATUS_SUSPENDED &&
			group_state != SPU_THREAD_GROUP_STATUS_WAITING_AND_SUSPENDED && group_state != SPU_THREAD_GROUP_STATUS_READY)
		{
			g_resting_spus++;
			return;
		}

		if (g_spus >= c_max_spu)
		{
			g_left_out++;
			return;
		}

		spu_copy& c = g_spu[g_spus++] = {};
		c.id = spu.lv2_id;
		c.pc = spu.pc & 0x3fffc;
		c.link = spu.gpr[0]._u32[3];
		c.state = +spu.state;

		const u64 since = spu.start_time;
		c.waits_us = since ? static_cast<s64>(get_system_time() - since) : -1;
		c.function = spu.current_func;

		const auto events = spu.ch_events.load();
		c.event_mask = static_cast<u32>(events.mask);
		c.events = static_cast<u32>(events.events);
		c.reservation = spu.raddr;
		std::memcpy(c.data, spu.rdata, sizeof(c.data));
		c.mailboxes[0] = spu.ch_in_mbox.get_count();
		c.mailboxes[1] = spu.ch_out_mbox.get_count();
		c.mailboxes[2] = spu.ch_out_intr_mbox.get_count();
		c.signals[0] = spu.ch_snr1.get_value();
		c.signals[1] = spu.ch_snr2.get_value();
		c.has_signal[0] = spu.ch_snr1.get_count() != 0;
		c.has_signal[1] = spu.ch_snr2.get_count() != 0;
		c.tag_mask = spu.ch_tag_mask;
		c.queued = spu.mfc_size;
		c.command = spu.ch_mfc_cmd;

		if (const auto name = spu.spu_tname.load())
		{
			copy_name(c.name, sizeof(c.name), name->c_str(), name->size());
		}

		// Local storage stays mapped while the thread is in the id table (~spu_thread); read with the same care all the same
		const auto local = [&](u32 address) -> u32
		{
			u8 bytes[4];
			return reader.read(spu.ls + address, bytes, sizeof(bytes)) ? be32(bytes) : 0;
		};

		c.code[0] = local(c.pc);
		c.code[1] = local((c.pc + 4) & 0x3fffc);

		if (!group)
		{
			return;
		}

		c.group = group->id;
		c.group_state = group_state;
		c.group_running = group->running;
		copy_name(c.group_name, sizeof(c.group_name), group->name.c_str(), group->name.size());

		// A SPURS kernel's second argument is its CellSpurs, and its own copy of that address and what it runs are in local storage
		// (SpursKernelContext, cellSpurs.h)
		if (!group->name.ends_with("CellSpursKernelGroup"sv) || spu.index >= group->args.size())
		{
			return;
		}

		const u32 instance = static_cast<u32>(group->args[spu.index][1]);
		c.program = find_spu_program(instance, local);

		for (u32 i = 0; i < g_spurses; i++)
		{
			if (g_spurs[i].address == instance)
			{
				return;
			}
		}

		if (instance && g_spurses < c_max_spurs)
		{
			spurs& s = g_spurs[g_spurses++] = {};
			s.address = instance;
			s.group = group->id;
		}
	}

	// Where it goes in the next milliseconds: a wait stays where it is, a loop comes back to the same few addresses
	inline void look_again(const spu_thread& spu)
	{
		const u32 pc = spu.pc & 0x3fffc;

		for (u32 i = 0; i < g_spus; i++)
		{
			spu_copy& c = g_spu[i];

			if (c.id == spu.lv2_id)
			{
				if (pc != c.pc && c.thens < c_looks && std::find(c.then, c.then + c.thens, pc) == c.then + c.thens)
				{
					c.then[c.thens++] = pc;
				}

				return;
			}
		}
	}

	inline void copy_rsx(const safe_reader& reader)
	{
		g_rsx = {};

		const rsx::thread* const render = rsx::get_current_renderer();

		if (!render || !render->ctrl)
		{
			return;
		}

		const auto word = [&](const auto& at) -> u32
		{
			u8 bytes[4];
			return reader.read(std::addressof(at), bytes, sizeof(bytes)) ? be32(bytes) : 0;
		};

		g_rsx.have = true;
		g_rsx.put = word(render->ctrl->put);
		g_rsx.get = word(render->ctrl->get);
		g_rsx.ref = word(render->ctrl->ref);
		g_rsx.position = render->fifo_ctrl ? render->fifo_ctrl->get_pos() : 0;
		g_rsx.get_at = render->iomap_table.get_addr(g_rsx.get);
		g_rsx.semaphore_command = render->last_sema_cmd;
		g_rsx.semaphore_command_at = render->iomap_table.get_addr(render->last_sema_cmd);
		g_rsx.semaphore = render->last_sema_addr;
		g_rsx.label = render->last_label_addr;
		g_rsx.label_value = render->last_label_value;
		g_rsx.flips = render->int_flip_index;
		g_rsx.state = +render->state;
	}

	inline void add_state(text& out, bs_t<cpu_flag> state)
	{
		constexpr struct
		{
			cpu_flag flag;
			const char* name;
		}
		names[] =
		{
			{cpu_flag::stop, "stop"},
			{cpu_flag::exit, "exit"},
			{cpu_flag::wait, "wait"},
			{cpu_flag::pause, "pause"},
			{cpu_flag::suspend, "suspend"},
			{cpu_flag::again, "again"},
			{cpu_flag::signal, "signal"},
			{cpu_flag::memory, "memory"},
			{cpu_flag::pending, "pending"},
			{cpu_flag::yield, "yield"},
			{cpu_flag::preempt, "preempt"},
			{cpu_flag::dbg_global_pause, "emulation paused"},
			{cpu_flag::dbg_pause, "paused"},
		};

		const char* between = "; state ";

		for (const auto& one : names)
		{
			if (state & one.flag)
			{
				out.add("%s%s", between, one.name);
				between = "+";
			}
		}
	}

	inline const char* name_of(u32 ppu)
	{
		for (u32 i = 0; i < g_ppus; i++)
		{
			if (g_ppu[i].id == ppu)
			{
				return g_ppu[i].name;
			}
		}

		return "";
	}

	inline void add_words(text& out, const safe_reader& reader, u32 address, u32 count)
	{
		for (u32 i = 0; i < count; i++)
		{
			u8 bytes[4];

			if (!read_game(reader, address + i * 4, bytes, sizeof(bytes)))
			{
				out.add(" ?");
				return;
			}

			out.add(" %08x", be32(bytes));
		}
	}

	inline void write_rsx(void (*line)(const char*), const safe_reader& reader)
	{
		const rsx_copy& c = g_rsx;

		if (!c.have)
		{
			return;
		}

		text out;
		out.add("  guest RSX: GET 0x%x, PUT 0x%x, REF 0x%x, at 0x%x in the FIFO; the words from GET", c.get, c.put, c.ref, c.position);
		add_words(out, reader, c.get_at, 4);

		if (c.semaphore)
		{
			out.add("; the last semaphore acquire at 0x%x on 0x%x wants", c.semaphore_command, c.semaphore);
			add_words(out, reader, c.semaphore_command_at + 4, 1);
			out.add(", holds");
			add_words(out, reader, c.semaphore, 1);
		}

		if (c.label)
		{
			out.add("; the last label 0x%x = 0x%x, holds", c.label, c.label_value);
			add_words(out, reader, c.label, 1);
		}

		add_state(out, c.state);
		out.add("; %llu flips", static_cast<unsigned long long>(c.flips));
		line(out.c_str());
	}

	inline void write_ppu(void (*line)(const char*), const safe_reader& reader, ppu_copy& c)
	{
		text out;
		out.add("  guest PPU 0x%x %s:", c.id, c.name);

		if (c.function)
		{
			out.add(" in %s(0x%llx, 0x%llx, 0x%llx, 0x%llx)", c.function, static_cast<unsigned long long>(c.args[0]), static_cast<unsigned long long>(c.args[1]),
				static_cast<unsigned long long>(c.args[2]), static_cast<unsigned long long>(c.args[3]));
		}
		else
		{
			out.add(" in the game's code at 0x%x:", c.cia);
			add_words(out, reader, c.cia, 4);
			out.add(", r3-r10");

			for (const u64 value : c.gpr)
			{
				out.add(" %llx", static_cast<unsigned long long>(value));
			}
		}

		if (c.asleep_us >= 0)
		{
			out.add(" for %.1f s", static_cast<double>(c.asleep_us) / 1e6);
		}

		// The guest stack's back chain: a frame starts with the caller's stack pointer, and the caller's frame has the return address at 16
		out.add("; LR 0x%x, callers", c.link);

		for (u64 sp = c.sp, i = 0; i < 6; i++)
		{
			u8 bytes[8];

			if (sp % 8 || !read_game(reader, sp, bytes, sizeof(bytes)))
			{
				break;
			}

			const u64 up = be64(bytes);

			if (up <= sp || up % 8 || !read_game(reader, up + 16, bytes, sizeof(bytes)))
			{
				break;
			}

			out.add(" 0x%x", be32(bytes + 4));
			sp = up;
		}

		if (object& o = c.waits_for; o.kind != object_kind::none)
		{
			u8 lock[16];

			if (o.kind == object_kind::lwmutex && read_game(reader, o.control, lock, sizeof(lock)))
			{
				o.owner = be32(lock);
				o.waiting = be32(lock + 4);
				o.recursive = be32(lock + 12);
				o.readable = true;
			}

			add_object(out, o, name_of(o.owner));
		}

		add_state(out, c.state);

		// What a thread that polls asks for is in its last calls. One that has slept for a while: only what it did before
		add_calls(out, c.last, c.asleep_us > 1'000'000 ? 2 : calls::max);
		line(out.c_str());
	}

	inline void write_spu(void (*line)(const char*), const safe_reader& reader, const spu_copy& c)
	{
		text out;
		out.add("  guest SPU 0x%x %s", c.id, c.name);

		if (c.group)
		{
			out.add(" (group 0x%x %s, %s, %u running)", c.group, c.group_name, group_state(c.group_state), c.group_running);
		}

		out.add(": at 0x%05x", c.pc);
		add_spu_instruction(out, c.code[0]);
		out.add(" [%08x %08x]", c.code[0], c.code[1]);

		for (u32 i = 0; i < c.thens; i++)
		{
			out.add("%s 0x%05x", i ? "" : ", then at", c.then[i]);
		}

		out.add(", LR 0x%05x", c.link);

		if (c.waits_us >= 0 && c.function)
		{
			out.add(", in %s for %.1f s", c.function, static_cast<double>(c.waits_us) / 1e6);
		}

		out.add("; events 0x%x of mask 0x%x", c.events, c.event_mask);

		if (c.reservation)
		{
			u8 now[128];
			out.add("; reservation 0x%x, its data %s", c.reservation, !read_game(reader, c.reservation, now, sizeof(now)) ? "not readable" :
				std::memcmp(now, c.data, sizeof(now)) ? "CHANGED since the SPU read it" : "as the SPU read it");
		}

		out.add("; mailboxes in %u, out %u, out interrupt %u", c.mailboxes[0], c.mailboxes[1], c.mailboxes[2]);

		for (u32 i = 0; i < 2; i++)
		{
			if (c.has_signal[i])
			{
				out.add("; signal %u 0x%x", i + 1, c.signals[i]);
			}
		}

		out.add("; the last MFC command 0x%02x, size 0x%x, 0x%05x <> 0x%x, %u queued, tag mask 0x%x", static_cast<u32>(c.command.cmd), static_cast<u32>(c.command.size),
			c.command.lsa, c.command.eal, c.queued, c.tag_mask);

		if (c.program.spurs)
		{
			out.add("; ");
			add_spu_program(out, c.program);
		}

		add_state(out, c.state);
		line(out.c_str());
	}

	inline void write_spurs(void (*line)(const char*), const safe_reader& reader, spurs& s)
	{
		u8 bytes[4];

		// 0xD30: the id of its SPU thread group
		if (!read_game(reader, s.address, s.head, sizeof(s.head)) || !read_game(reader, s.address + 0xd30, bytes, sizeof(bytes)) || be32(bytes) != s.group)
		{
			return;
		}

		for (u32 w = 0; w < 32; w++)
		{
			// WorkloadInfo: 32 bytes each, from 0xB00 and, for 16 to 31, from 0x1000; the program's address is the first doubleword
			if (read_game(reader, u64{s.address} + (w < 16 ? 0xb00 : 0xe00) + w * 32 + 4, bytes, sizeof(bytes)))
			{
				s.program[w] = be32(bytes);
			}
		}

		text out;
		out.add("  guest ");
		add_spurs(out, s);
		line(out.c_str());
	}

	inline void write_chip(void (*line)(const char*), const safe_reader& reader)
	{
		for (u32 ms = 0; g_chip.answered != g_chip.asked && ms < c_chip_ms; ms++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}

		text out;
		out.add("  guest GPU: ");

		if (g_chip.answered == g_chip.asked)
		{
			add_chip(out, g_chip);
		}
		else
		{
			out.add("no answer within %.1f s: the thread that asks the driver (Vulkan Driver Manager) does not come back either", c_chip_ms / 1000.);
		}

		line(out.c_str());

		// The numbers the chip leaves lie in memory: no driver has to be asked for them
		text at;
		at.add("  guest GPU at: ");
		add_place(at, g_place);

		if (u32 now = 0; g_place.known && reader.read(const_cast<const u32*>(chip::g_recorder.sign()), &now, sizeof(now)))
		{
			at.add("; by now %u more", now - g_place.finished);
		}

		line(at.c_str());
	}
}

namespace ps5::gueststate
{
	// The lines of the game that runs now (none when none does), each given to `line`. For one thread at a time: the hang watch's snapshot.
	inline void write(void (*line)(const char* text))
	{
		using namespace detail;

		if (!Emu.IsRunning())
		{
			return;
		}

		std::shared_lock ids(id_manager::g_mutex, std::try_to_lock);

		for (u32 tries = 0; !ids && tries < 250; tries++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			ids.try_lock();
		}

		if (!ids)
		{
			line("  guest: another thread keeps the id table locked (or waits for it: the threads above in id_manager or idm), so what the game's threads wait for cannot be read");
			return;
		}

		// Emulator::Kill sets the state and then passes through this lock before it takes the game down: a game that still runs here stays
		// until the lock is given back
		if (!Emu.IsRunning())
		{
			return;
		}

		const safe_reader reader;
		g_ppus = g_spus = g_spurses = g_left_out = g_resting_spus = 0;
		copy_rsx(reader);
		idm::select<named_thread<ppu_thread>>([](u32, named_thread<ppu_thread>& ppu) { copy_ppu(ppu); }, idm::unlocked);
		idm::select<named_thread<spu_thread>>([&](u32, named_thread<spu_thread>& spu) { copy_spu(reader, spu); }, idm::unlocked);
		const bool asked = ps5_ask_graphics_chip();
		g_place = chip::g_recorder.look();

		for (u32 i = 0; i < c_looks && g_spus; i++)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
			idm::select<named_thread<spu_thread>>([](u32, named_thread<spu_thread>& spu) { look_again(spu); }, idm::unlocked);
		}

		ids.unlock();

		write_rsx(line, reader);

		for (u32 i = 0; i < g_ppus; i++)
		{
			write_ppu(line, reader, g_ppu[i]);
		}

		for (u32 i = 0; i < g_spus; i++)
		{
			write_spu(line, reader, g_spu[i]);
		}

		for (u32 i = 0; i < g_spurses; i++)
		{
			write_spurs(line, reader, g_spurs[i]);
		}

		if (g_left_out || g_resting_spus)
		{
			text out;
			out.add("  guest: not listed: %u SPU threads of groups that do not run, %u threads too many", g_resting_spus, g_left_out);
			line(out.c_str());
		}

		if (asked)
		{
			write_chip(line, reader);
		}
	}
}
