// RPCS3-PS5 (PS5SX3, AI-assisted): what a game's SPURS instances do with their SPUs, and the switches that let a workload onto SPUs the
// game keeps it off. See ps5_spurs_tune.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_spurs_tune.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/IdManager.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/lv2/sys_spu.h"
#include "Emu/Cell/Modules/cellSpurs.h"
#include "Emu/Memory/vm_reservation.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace
{
	using clock_type = std::chrono::steady_clock;

	constexpr std::string_view k_group_suffix = "CellSpursKernelGroup";

	// The counts at the start of CellSpurs (cellSpurs.h): ready counts 0x00, ready counts 16-31 or requested idle SPUs 0x10, contention
	// 0x20, max contention 0x50, flags1 0x74, nSpus 0x76, wklState1 0x80, wklEnabled 0xB0.
	constexpr u32 k_head = 0xC0;

	// A switch's entry: an instance's name prefix ("" for any) and a workload (-1 for any); the ready floor's "at least".
	struct rule
	{
		std::string prefix;
		s32 wid = -1;
		u32 at_least = 0;
	};

	// One workload's looks in the window.
	struct wkl_window
	{
		u64 looks = 0;
		u64 sum_cur = 0;
		u64 sum_ready = 0;
		u64 sum_idle = 0;
		u64 on_any = 0;
		u64 wanted_more = 0;        // the kernel's own test passed: a ready (SPURS1: ready + requested idle) count over the contention
		u64 wanted_more_at_max = 0; // ... while the workload sat at its max contention
	};

	struct instance
	{
		u32 addr = 0;
		u32 group = 0;
		std::string prefix; // the group's name without "CellSpursKernelGroup"
		u8 nspus = 0;
		u8 flags1 = 0;
		bool kernel2 = false; // SF1_32_WORKLOADS: 4-bit contentions, the second ready counts for workloads 16-31
		bool gone = false;
		u64 looks = 0;
		u64 sum_in_workloads = 0; // SPUs in a workload, summed over the looks
		std::array<wkl_window, CELL_SPURS_MAX_WORKLOAD2> wkl{};
		u64 fill_writes = 0;
		u64 floor_raises = 0;
		std::string last_table; // the priorities and max contentions last logged
	};

	std::mutex s_mutex;
	std::vector<rule> s_fill;
	std::vector<rule> s_floor;
	u32 s_look_seconds = 0;
	std::vector<instance> s_instances;
	clock_type::time_point s_next_scan{};
	clock_type::time_point s_next_second{};
	clock_type::time_point s_next_lines{};
	clock_type::time_point s_window_start{};
	bool s_running = false;

	bool matches(const rule& r, const instance& inst, u32 wid)
	{
		return (r.prefix.empty() || r.prefix == inst.prefix) && (r.wid < 0 || static_cast<u32>(r.wid) == wid);
	}

	// "Big:3 *:*" (and "Big:3:4" with an "at least"); blanks or commas between entries.
	std::vector<rule> parse_rules(const std::string& text, bool with_count, std::string& understood)
	{
		std::vector<rule> out;
		std::string refused;
		std::string item;

		auto take = [&]()
		{
			if (item.empty())
			{
				return;
			}

			std::vector<std::string> parts;
			usz from = 0;

			for (usz at; (at = item.find(':', from)) != umax; from = at + 1)
			{
				parts.push_back(item.substr(from, at - from));
			}

			parts.push_back(item.substr(from));
			rule r;
			bool ok = parts.size() == (with_count ? 3u : 2u) && !parts[0].empty() && !parts[1].empty();

			if (ok)
			{
				r.prefix = parts[0] == "*" ? std::string() : parts[0];

				if (parts[1] != "*")
				{
					ok = std::all_of(parts[1].begin(), parts[1].end(), [](char c) { return c >= '0' && c <= '9'; }) && parts[1].size() <= 2;
					r.wid = ok ? std::stoi(parts[1]) : -1;
					ok = ok && r.wid < static_cast<s32>(CELL_SPURS_MAX_WORKLOAD2);
				}

				if (ok && with_count)
				{
					ok = parts[2].size() == 1 && parts[2][0] >= '1' && parts[2][0] <= '8';
					r.at_least = ok ? static_cast<u32>(parts[2][0] - '0') : 0;
				}
			}

			if (ok)
			{
				understood += (understood.empty() ? "" : ", ") + fmt::format("%s workload %s%s", r.prefix.empty() ? "any instance" : ("\"" + r.prefix + "\"").c_str(),
					r.wid < 0 ? "any" : std::to_string(r.wid).c_str(), with_count ? fmt::format(" from a ready count of %u", r.at_least).c_str() : "");
				out.push_back(std::move(r));
			}
			else
			{
				refused += (refused.empty() ? "" : " ") + item;
			}

			item.clear();
		};

		for (const char c : text)
		{
			if (c == ' ' || c == ',' || c == '\t')
			{
				take();
			}
			else
			{
				item += c;
			}
		}

		take();

		if (understood.empty())
		{
			understood = "off";
		}

		if (!refused.empty())
		{
			understood += fmt::format(" (not understood: %s; the form is <prefix or *>:<workload or *>%s)", refused, with_count ? ":<at least, 1-8>" : "");
		}

		return out;
	}

	// The game's SPURS instances, from the SPU thread groups (rpcs3qt/kernel_explorer.cpp's way); kept ones keep their windows.
	void scan()
	{
		struct candidate
		{
			u32 group;
			std::string prefix;
			u32 threads;
			u64 arg;
			bool same;
		};

		std::vector<candidate> found;

		idm::select<lv2_spu_group>([&](u32 id, lv2_spu_group& tg)
		{
			if (!tg.name.ends_with(k_group_suffix))
			{
				return;
			}

			candidate c{id, tg.name.substr(0, tg.name.size() - k_group_suffix.size()), 0, 0, true};

			for (const auto& thread : tg.threads)
			{
				if (thread)
				{
					const u64 arg = tg.args[thread->index][1];
					c.same = c.same && (c.threads == 0 || arg == c.arg);
					c.arg = arg;
					c.threads++;
				}
			}

			if (c.threads && c.same)
			{
				found.push_back(std::move(c));
			}
		});

		for (const candidate& c : found)
		{
			if (c.arg >= u32{umax} || c.arg % 0x80 || !vm::check_addr(static_cast<u32>(c.arg), vm::page_readable, 0x1000))
			{
				continue;
			}

			const u32 addr = static_cast<u32>(c.arg);
			const u8* head = vm::get_super_ptr<u8>(addr);
			const u8 flags1 = head[0x74];
			const u8 nspus = head[0x76];
			const u32 tg = *vm::get_super_ptr<u32>(addr + 0xD30);

			if (tg != c.group || nspus != c.threads || nspus > CELL_SPURS_MAX_SPU || ((flags1 & SF1_32_WORKLOADS) && !vm::check_addr(addr, vm::page_readable, 0x2000)))
			{
				continue;
			}

			if (std::none_of(s_instances.begin(), s_instances.end(), [&](const instance& i) { return i.addr == addr && i.group == c.group && !i.gone; }))
			{
				instance inst;
				inst.addr = addr;
				inst.group = c.group;
				inst.prefix = c.prefix;
				inst.nspus = nspus;
				inst.flags1 = flags1;
				inst.kernel2 = (flags1 & SF1_32_WORKLOADS) != 0;
				ps5::log::info("SPURS", "instance \"%s\" at 0x%x: SPU thread group 0x%x, %u SPUs, SPURS kernel %u (flags1 0x%02x)", inst.prefix.c_str(), addr, c.group,
					static_cast<unsigned>(nspus), inst.kernel2 ? 2u : 1u, static_cast<unsigned>(flags1));
				s_instances.push_back(std::move(inst));
			}
		}
	}

	struct counts
	{
		u32 cur = 0;
		u32 max = 0;
		u32 ready = 0;
		u32 idle = 0;
		bool wanted = false;
	};

	counts read_counts(const instance& inst, const u8* head, u32 wid)
	{
		counts c;
		const u32 j = wid & 0xf;

		if (inst.kernel2)
		{
			const bool hi = wid >= CELL_SPURS_MAX_WORKLOAD;
			c.cur = hi ? head[0x20 + j] >> 4 : head[0x20 + j] & 0xf;
			c.max = hi ? head[0x50 + j] >> 4 : head[0x50 + j] & 0xf;
			c.ready = hi ? head[0x10 + j] : head[0x00 + j];
			c.wanted = c.ready > c.cur;
		}
		else
		{
			c.cur = head[0x20 + j];
			c.max = head[0x50 + j];
			c.ready = std::min<u32>(head[0x00 + j], CELL_SPURS_MAX_SPU);
			c.idle = std::min<u32>(head[0x10 + j], CELL_SPURS_MAX_SPU);
			c.wanted = c.ready != 0 && c.ready + c.idle > c.cur;
		}

		return c;
	}

	u32 enabled_mask(const u8* head)
	{
		return u32{head[0xB0]} << 24 | u32{head[0xB1]} << 16 | u32{head[0xB2]} << 8 | head[0xB3];
	}

	u32 workloads(const instance& inst)
	{
		return inst.kernel2 ? CELL_SPURS_MAX_WORKLOAD2 : CELL_SPURS_MAX_WORKLOAD;
	}

	// One look at an instance's counts; the ready floor acts here.
	void look(instance& inst)
	{
		alignas(16) u8 head[k_head];

		if (!vm::check_addr(inst.addr, vm::page_readable, k_head))
		{
			inst.gone = true;
			return;
		}

		std::memcpy(head, vm::get_super_ptr<u8>(inst.addr), k_head);
		const u32 enabled = enabled_mask(head);
		u32 in_workloads = 0;

		for (u32 wid = 0; wid < workloads(inst); wid++)
		{
			if (!(enabled & (0x80000000u >> wid)))
			{
				continue;
			}

			const counts c = read_counts(inst, head, wid);
			wkl_window& w = inst.wkl[wid];
			w.looks++;
			w.sum_cur += c.cur;
			w.sum_ready += c.ready;
			w.sum_idle += c.idle;
			w.on_any += c.cur > 0;
			w.wanted_more += c.wanted;
			w.wanted_more_at_max += c.wanted && c.cur >= c.max;
			in_workloads += c.cur;

			for (const rule& r : s_floor)
			{
				if (matches(r, inst, wid) && c.ready >= r.at_least && c.ready < inst.nspus)
				{
					vm::ptr<CellSpurs> spurs{};
					spurs.set(inst.addr);
					const u8 target = inst.nspus;
					const u32 at_least = r.at_least;
					bool raised = false;

					vm::atomic_op(spurs->readyCount(wid), [&](u8& v)
					{
						raised = v >= at_least && v < target;
						v = raised ? target : v;
					});

					inst.floor_raises += raised;
					break;
				}
			}
		}

		inst.looks++;
		inst.sum_in_workloads += in_workloads;
	}

	// Once a second: the fill's priorities and max contentions, written again when the game has set its own.
	void fill(instance& inst)
	{
		if (s_fill.empty() || inst.gone || !vm::check_addr(inst.addr, vm::page_readable, inst.kernel2 ? 0x2000 : 0x1000))
		{
			return;
		}

		vm::ptr<CellSpurs> spurs{};
		spurs.set(inst.addr);
		const u32 enabled = spurs->wklEnabled.load();
		bool written = false;

		for (u32 wid = 0; wid < workloads(inst); wid++)
		{
			if (!(enabled & (0x80000000u >> wid)) || std::none_of(s_fill.begin(), s_fill.end(), [&](const rule& r) { return matches(r, inst, wid); }))
			{
				continue;
			}

			auto& info = spurs->wklInfo(wid);
			std::array<u8, 8> prio = std::bit_cast<std::array<u8, 8>>(info.prio64.load());
			bool changed = false;

			for (u32 spu = 0; spu < inst.nspus; spu++)
			{
				if (prio[spu] == 0)
				{
					prio[spu] = CELL_SPURS_MAX_PRIORITY - 1;
					changed = true;
				}
			}

			if (changed)
			{
				vm::light_op(info.prio64, [&](atomic_t<u64>& v) { v.release(std::bit_cast<u64>(prio)); });
				written = true;
			}

			const bool hi = inst.kernel2 && wid >= CELL_SPURS_MAX_WORKLOAD;
			const u8 now = spurs->wklMaxContention[wid & 0xf].load();
			const u32 max = hi ? now >> 4 : inst.kernel2 ? now & 0xf : now;

			if (max < inst.nspus)
			{
				const u8 n = inst.nspus;

				vm::atomic_op(spurs->wklMaxContention[wid & 0xf], [&](u8& v)
				{
					v = hi ? static_cast<u8>((v & 0x0f) | n << 4) : inst.kernel2 ? static_cast<u8>((v & 0xf0) | n) : n;
				});

				written = true;
			}
		}

		if (written)
		{
			vm::light_op(spurs->sysSrvMsgUpdateWorkload, [](atomic_t<u8>& v) { v.release(0xff); });
			vm::light_op(spurs->sysSrvMessage, [](atomic_t<u8>& v) { v.release(0xff); });
			inst.fill_writes++;
		}
	}

	std::string guest_text(u32 addr)
	{
		std::string out;

		for (u32 i = 0; addr && i < 31 && vm::check_addr(addr + i); i++)
		{
			const char c = static_cast<char>(*vm::get_super_ptr<u8>(addr + i));

			if (!c)
			{
				break;
			}

			out += std::isprint(static_cast<unsigned char>(c)) ? c : '?';
		}

		return out;
	}

	// The window's lines: the instance, then each workload that was enabled in it.
	void lines(instance& inst, double seconds, bool last)
	{
		if (!inst.looks)
		{
			return;
		}

		auto copy = std::make_unique<CellSpurs>();
		vm::ptr<CellSpurs> spurs{};
		spurs.set(inst.addr);
		const bool have = !inst.gone && spurs.try_read(*copy);
		const double looks = static_cast<double>(inst.looks);

		ps5::log::info("SPURS", "%s\"%s\" at 0x%x, %.1f s, %llu looks: %u SPUs, in a workload %.2f on average (%.2f in none); fill %s (%llu write(s)), "
			"ready floor %s (%llu raise(s))", last ? "last window: " : "", inst.prefix.c_str(), inst.addr, seconds, static_cast<unsigned long long>(inst.looks),
			static_cast<unsigned>(inst.nspus), inst.sum_in_workloads / looks, inst.nspus - inst.sum_in_workloads / looks, s_fill.empty() ? "off" : "on",
			static_cast<unsigned long long>(inst.fill_writes), s_floor.empty() ? "off" : "on", static_cast<unsigned long long>(inst.floor_raises));

		std::string table;

		for (u32 wid = 0; wid < workloads(inst); wid++)
		{
			const wkl_window& w = inst.wkl[wid];

			if (!w.looks)
			{
				continue;
			}

			std::string prio = "?";
			std::string name;
			u32 max = 0;
			u32 module = 0;
			u32 size = 0;
			u32 unique = 0;

			if (have)
			{
				const auto& info = copy->wklInfo(wid);
				prio.clear();

				for (u32 spu = 0; spu < inst.nspus; spu++)
				{
					prio += fmt::format("%s%u", spu ? " " : "", static_cast<unsigned>(info.priority[spu]));
				}

				const auto& n = copy->wklName(wid);
				name = guest_text(static_cast<u32>(n.nameClass.addr())) + "/" + guest_text(static_cast<u32>(n.nameInstance.addr()));
				const u8 m = copy->wklMaxContention[wid & 0xf].load();
				max = inst.kernel2 ? (wid >= CELL_SPURS_MAX_WORKLOAD ? m >> 4 : m & 0xf) : m;
				module = static_cast<u32>(info.addr.addr());
				size = info.size;
				unique = info.uniqueId.load();
			}

			table += fmt::format("%u:%s/%u;", wid, prio, max);
			const double n = static_cast<double>(w.looks);

			ps5::log::info("SPURS", "  workload %2u \"%s\": priorities %s, max contention %u: on %.2f SPUs on average (on one or more %.0f%%), ready count %.2f%s; "
				"wanted more SPUs %.0f%% of the looks (%.0f%% at its max contention); module 0x%x (%u bytes, unique %u)", wid, name.c_str(), prio.c_str(), max,
				w.sum_cur / n, 100.0 * w.on_any / n, w.sum_ready / n, inst.kernel2 ? "" : fmt::format(" + idle SPUs asked %.2f", w.sum_idle / n).c_str(),
				100.0 * w.wanted_more / n, 100.0 * w.wanted_more_at_max / n, module, size, unique);
		}

		if (!table.empty() && table != inst.last_table && !inst.last_table.empty())
		{
			ps5::log::info("SPURS", "  \"%s\": priorities or max contentions changed since the last window", inst.prefix.c_str());
		}

		inst.last_table = table;
		inst.looks = 0;
		inst.sum_in_workloads = 0;
		inst.wkl = {};
	}
}

namespace ps5::spurs
{
	std::string set_fill(const std::string& text)
	{
		std::lock_guard lock(s_mutex);
		std::string understood;
		s_fill = parse_rules(text, false, understood);
		return understood;
	}

	std::string set_ready_floor(const std::string& text)
	{
		std::lock_guard lock(s_mutex);
		std::string understood;
		s_floor = parse_rules(text, true, understood);
		return understood;
	}

	void set_look_seconds(u32 seconds)
	{
		std::lock_guard lock(s_mutex);
		s_look_seconds = seconds;
	}

	void poll()
	{
		std::lock_guard lock(s_mutex);
		const auto now = clock_type::now();

		if (!s_running)
		{
			s_running = true;
			s_next_scan = now;
			s_next_second = now + std::chrono::seconds(1);
			s_window_start = now;
			s_next_lines = now + std::chrono::seconds(s_look_seconds ? s_look_seconds : 15);
		}

		if (now >= s_next_scan)
		{
			s_next_scan = now + std::chrono::seconds(2);
			scan();
		}

		for (instance& inst : s_instances)
		{
			if (!inst.gone)
			{
				look(inst);
			}
		}

		if (now >= s_next_second)
		{
			s_next_second = now + std::chrono::seconds(1);

			for (instance& inst : s_instances)
			{
				fill(inst);
			}
		}

		if (now >= s_next_lines)
		{
			const double seconds = std::chrono::duration<double>(now - s_window_start).count();
			s_window_start = now;
			s_next_lines = now + std::chrono::seconds(s_look_seconds ? s_look_seconds : 15);

			for (instance& inst : s_instances)
			{
				if (s_look_seconds)
				{
					lines(inst, seconds, false);
				}
				else
				{
					inst.looks = 0;
					inst.sum_in_workloads = 0;
					inst.wkl = {};
				}
			}

			std::erase_if(s_instances, [](const instance& inst) { return inst.gone; });
		}
	}

	void finish()
	{
		std::lock_guard lock(s_mutex);

		if (s_running && s_look_seconds)
		{
			const double seconds = std::chrono::duration<double>(clock_type::now() - s_window_start).count();

			for (instance& inst : s_instances)
			{
				lines(inst, seconds, true);
			}
		}

		s_instances.clear();
		s_fill.clear();
		s_floor.clear();
		s_look_seconds = 0;
		s_running = false;
	}
}
