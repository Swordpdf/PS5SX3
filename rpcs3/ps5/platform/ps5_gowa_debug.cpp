// RPCS3-PS5 (PS5SX3 TB19.2, AI-assisted): God of War: Ascension's "PPU Trap" debug log; see ps5_gowa_debug.h (what it writes) and
// ps5_gowa_debug_core.h (the plain parts, host-tested).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_gowa_debug.h"

#include "Utilities/mutex.h"
#include "Emu/Cell/Modules/cellGcmSys.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/lv2/sys_rsx.h"
#include "Emu/Memory/vm.h"
#include "Emu/RSX/RSXThread.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/stat.h>

namespace ps5::gowa_debug
{
	namespace
	{
		struct open_file
		{
			std::string name;
			std::uint64_t t_us = 0;
		};

		struct state
		{
			std::mutex mtx;
			std::FILE* f = nullptr;
			std::unique_ptr<char[]> buf;
			options opt;
			budget bud;
			std::chrono::steady_clock::time_point t0;
			std::unique_ptr<ring> events;
			local_map lmap;
			xfer_agg agg;
			std::unordered_map<std::uint32_t, open_file> files; // the open game files, by fd
			std::uint64_t window_start_us = ~0ull;             // the first HECA275IGC open
			std::uint64_t last_snap_us = 0;
			std::uint64_t last_flush_us = 0;
			std::uint32_t triggers = 0;
			std::uint32_t traps = 0;
			std::uint32_t moves = 0;
			bool scanned = false;
			std::vector<std::uint32_t> limit_words; // where 0x0F900000 / 0xCF900000 were found
			event last_mlm;                         // the game's last MoveLocalMemory line
		};

		state& st()
		{
			static state s;
			return s;
		}

		std::uint64_t now_us(const state& s)
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - s.t0).count());
		}

		bool file_there(const std::string& p)
		{
			struct stat sb{};
			return ::stat(p.c_str(), &sb) == 0 && S_ISREG(sb.st_mode);
		}

		void put_note(state& s, std::string text)
		{
			if (!s.f)
			{
				return;
			}

			if (text.size() > k_note_bytes)
			{
				text.resize(k_note_bytes - 1);
				text += '\n';
			}

			s.bud.note(text.size());
			std::fwrite(text.data(), 1, text.size(), s.f);
		}

		void put(state& s, cat c, std::string_view text)
		{
			if (!s.f || text.empty())
			{
				return;
			}

			if (s.bud.take(c, text.size()))
			{
				std::fwrite(text.data(), 1, text.size(), s.f);
			}
			else if (s.bud.first_drop(c))
			{
				put_note(s, fmt::format("[gowa-debug: the '%s' lines reached their share of the %u MiB cap: no more of them; the trap dump still has room]\n",
					k_cat_names[static_cast<std::size_t>(c)], static_cast<u32>(s.opt.cap_bytes >> 20)));
			}
		}

		std::string thread_name(ppu_thread& ppu)
		{
			const auto name = ppu.ppu_tname.load();
			return name ? *name : std::string("?");
		}

		// `n` bytes of guest memory at `addr` as words, or a line that says it is not readable.
		std::string guest_words(u32 addr, u32 n)
		{
			addr &= ~3u;

			if (!addr || !vm::check_addr(addr, vm::page_readable, n))
			{
				return fmt::format("    0x%08x: (not readable)\n", addr);
			}

			std::vector<u8> bytes(n);
			std::memcpy(bytes.data(), vm::base(addr), n);
			return word_dump(addr, bytes.data(), n);
		}

		bool readable_data(u64 v)
		{
			// Main memory and the other user areas (not the stacks at 0xD0000000, nor local memory: its words say little here).
			return v >= 0x10000 && v < 0x40000000 && vm::check_addr(static_cast<u32>(v), vm::page_readable, 4);
		}

		// Every aligned word in the user areas that holds the heap's limit (0x0F900000 as an offset, 0xCF900000 as an address).
		void scan_limit_words(state& s, std::string& out)
		{
			if (!s.opt.scan || s.scanned)
			{
				return;
			}

			s.scanned = true;
			const auto t = std::chrono::steady_clock::now();
			std::size_t found = 0;
			std::vector<u32> where;

			auto scan = [&](u32 addr, u32 n)
			{
				const auto* p = static_cast<const std::uint8_t*>(vm::base(addr));
				found += find_be32(p, n, addr, k_game_local_size, where, 64);
				found += find_be32(p, n, addr, k_local_base + k_game_local_size, where, 64);
			};

			for (u32 chunk = 0x10000; chunk < 0x40000000; chunk += 0x10000)
			{
				if (vm::check_addr(chunk, vm::page_readable, 0x10000))
				{
					scan(chunk, 0x10000);
					continue;
				}

				for (u32 page = chunk; page < chunk + 0x10000; page += 0x1000)
				{
					if (vm::check_addr(page, vm::page_readable, 0x1000))
					{
						scan(page, 0x1000);
					}
				}
			}

			std::sort(where.begin(), where.end());
			s.limit_words.assign(where.begin(), where.begin() + std::min<std::size_t>(where.size(), 16));
			const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
			out += fmt::format("  limit words (0x0f900000 / 0xcf900000) in 0x00010000-0x3fffffff: %u found in %d ms (first 64 listed, the first 16 "
				"snapshotted from now on)\n", static_cast<u32>(found), static_cast<s32>(ms));

			for (const u32 a : where)
			{
				out += fmt::format("   at 0x%08x:\n", a);
				out += guest_words(a >= 0x10010 ? a - 0x10 : a, 0x40);
			}
		}

		void snapshot(state& s, const char* why, std::uint64_t t)
		{
			std::string out = fmt::format("%s snapshot (%s)\n", time_text(t), why);

			if (s.opt.heap_addr)
			{
				out += fmt::format("  heap= 0x%08x:\n", s.opt.heap_addr);
				out += guest_words(s.opt.heap_addr, s.opt.heap_len);
			}

			for (const u32 a : s.limit_words)
			{
				out += fmt::format("  limit word 0x%08x:\n", a);
				out += guest_words(a >= 0x10010 ? a - 0x10 : a, 0x40);
			}

			s.last_snap_us = t;

			if (s.opt.heap_addr || !s.limit_words.empty())
			{
				put(s, cat::snap, out);
			}
		}

		std::string summary_text(state& s, const char* why, std::uint64_t t)
		{
			std::string o = fmt::format("%s ===== summary (%s) =====\n", time_text(t), why);

			if (const auto* gcm = g_fxo->try_get<gcm_config>())
			{
				o += fmt::format("  gcm: local_addr=0x%08x local_size=0x%08x reserved_io=0x%x\n", gcm->local_addr, gcm->local_size, gcm->reserved_size.load());
			}

			if (rsx::thread* r = rsx::get_current_renderer())
			{
				o += fmt::format("  rsx: local_mem_size=0x%08x flips=%llu vblanks=%llu", r->local_mem_size, r->int_flip_index, r->vblank_count.load());

				if (r->ctrl)
				{
					const u32 get = r->ctrl->get;
					const u32 put = r->ctrl->put;
					o += fmt::format(" fifo get=0x%08x put=0x%08x", get, put);
				}

				o += "\n  tiles (index loc offset..end size pitch comp bank bound):\n";

				for (u32 i = 0; i < std::size(r->tiles); i++)
				{
					const GcmTileInfo& tl = r->tiles[i];

					if (tl.size || tl.bound)
					{
						o += fmt::format("    %2u %u 0x%08x..0x%08x 0x%08x %6u %u %u %u\n", i, tl.location, tl.offset, tl.offset + tl.size, tl.size, tl.pitch,
							tl.comp, tl.bank, tl.bound ? 1 : 0);
					}
				}

				o += "  zculls (index offset width height bound):\n";

				for (u32 i = 0; i < std::size(r->zculls); i++)
				{
					const GcmZcullInfo& z = r->zculls[i];

					if (z.bound || z.width)
					{
						o += fmt::format("    %u 0x%08x %u %u %u\n", i, z.offset, z.width, z.height, z.bound ? 1 : 0);
					}
				}

				o += "  display buffers (id offset pitch width height):\n";

				for (u32 i = 0; i < std::min<u32>(r->display_buffers_count, 8); i++)
				{
					const RsxDisplayInfo& d = r->display_buffers[i];
					o += fmt::format("    %u 0x%08x %u %u %u\n", i, u32{d.offset}, u32{d.pitch}, u32{d.width}, u32{d.height});
				}

				// The GCM labels (the game's fences): the first word of each of the 256, the ones that are not 0.
				if (r->label_addr && vm::check_addr(r->label_addr, vm::page_readable, 0x1000))
				{
					o += "  labels (index=value, non-zero):";
					u32 shown = 0;

					for (u32 i = 0; i < 256; i++)
					{
						const u32 v = *vm::get_super_ptr<u32>(r->label_addr + i * 0x10);

						if (v)
						{
							o += fmt::format("%s%u=0x%x", shown++ % 8 ? " " : "\n   ", i, v);
						}
					}

					o += "\n";
				}
			}

			o += "  local memory written by RSX transfers, by MiB:\n";
			o += s.lmap.text(static_cast<std::uint32_t>(t / 1000));
			o += fmt::format("  transfers since boot: M->L %llu (%llu KiB), L->L %llu (%llu KiB), L->M %llu (%llu KiB), M->M %llu (%llu KiB); events %llu\n",
				s.agg.total_n[0], s.agg.total_bytes[0] >> 10, s.agg.total_n[1], s.agg.total_bytes[1] >> 10, s.agg.total_n[2], s.agg.total_bytes[2] >> 10,
				s.agg.total_n[3], s.agg.total_bytes[3] >> 10, s.events ? s.events->total() : 0);

			o += "  game files open now:";

			for (const auto& [fd, file] : s.files)
			{
				o += fmt::format(" %s(fd %u, %s)", file.name, fd, time_text(file.t_us));
			}

			o += "\n";
			return o;
		}

		// Every hook's housekeeping, under the lock: the file flushed every 2 s, and the snapshots in the window.
		void tick(state& s, std::uint64_t t)
		{
			if (s.window_start_us != ~0ull && t - s.window_start_us <= std::uint64_t{s.opt.window_s} * 1000000 &&
				t - s.last_snap_us >= std::uint64_t{s.opt.snap_ms} * 1000)
			{
				snapshot(s, "window", t);
			}

			if (t - s.last_flush_us >= 2000000)
			{
				s.last_flush_us = t;
				std::fflush(s.f);
			}
		}

		void push(state& s, const event& e)
		{
			if (s.events)
			{
				s.events->push(e);
			}
		}
	}

	void start(std::string_view title_id)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		g_on = false;

		if (s.f)
		{
			std::fclose(s.f);
			s.f = nullptr;
		}

		std::string flag_path;

		for (const std::string& p : flag_paths(ps5::paths::root()))
		{
			if (file_there(p))
			{
				flag_path = p;
				break;
			}
		}

		if (flag_path.empty())
		{
			return;
		}

		std::string content;

		if (std::FILE* ff = std::fopen(flag_path.c_str(), "rb"))
		{
			char b[4096];
			const std::size_t n = std::fread(b, 1, sizeof(b), ff);
			content.assign(b, n);
			std::fclose(ff);
		}

		const options opt = parse_options(content);

		if (!should_enable(true, opt, title_id))
		{
			ps5::log::info("GOWADBG", "%s is there, but %s is not God of War: Ascension: no debug log", flag_path.c_str(), std::string(title_id).c_str());
			return;
		}

		const std::string path = ps5::paths::logs_dir() + std::string(k_log_name);
		std::rename(path.c_str(), (ps5::paths::logs_dir() + std::string(k_prev_log_name)).c_str());
		s.f = std::fopen(path.c_str(), "wb");

		if (!s.f)
		{
			ps5::log::error("GOWADBG", "could not open %s: no debug log", path.c_str());
			return;
		}

		s.buf = std::make_unique<char[]>(256 * 1024);
		std::setvbuf(s.f, s.buf.get(), _IOFBF, 256 * 1024);

		s.opt = opt;
		s.bud = budget(opt.cap_bytes);
		s.t0 = std::chrono::steady_clock::now();
		s.events = std::make_unique<ring>();
		s.lmap = {};
		s.agg = {};
		s.files.clear();
		s.window_start_us = ~0ull;
		s.last_snap_us = s.last_flush_us = 0;
		s.triggers = s.traps = s.moves = 0;
		s.scanned = false;
		s.limit_words.clear();
		s.last_mlm = {};

		std::string head = fmt::format("gowa-debug (PS5SX3 TB19.2): %s [%s] app %s, executable %s\n", Emu.GetTitle(), std::string(title_id),
			Emu.GetAppVersion(), Emu.GetExecutableHash());
		head += fmt::format("flag %s: capmb=%u window=%u snapms=%u heap=0x%x heaplen=0x%x scan=%u anytitle=%u", flag_path, static_cast<u32>(opt.cap_bytes >> 20),
			opt.window_s, opt.snap_ms, opt.heap_addr, opt.heap_len, opt.scan ? 1 : 0, opt.any_title ? 1 : 0);

		for (const std::string& b : opt.bad)
		{
			head += fmt::format(" (not understood: '%s')", b);
		}

		head += fmt::format("\nsettings: PPU %s, SPU %s, SPU block %s, stub PPU traps %d, frame limit %s, resolution scale %d%%\n",
			g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_cfg.core.spu_block_size.get(), static_cast<s32>(g_cfg.core.stub_ppu_traps),
			g_cfg.video.frame_limit.get(), static_cast<s32>(g_cfg.video.resolution_scale_percent));
		head += "times are seconds from the boot; L+0x... is an offset in RSX local memory (0xC0000000 + offset); the game's limit is L+0x0f900000\n";
		put(s, cat::head, head);
		std::fflush(s.f);

		g_on = true;
		ps5::log::warning("GOWADBG", "God of War: Ascension debug log on (%s): %s", flag_path.c_str(), path.c_str());
	}

	void stop()
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!g_on.exchange(false) || !s.f)
		{
			return;
		}

		std::string line;

		if (s.agg.flush(line))
		{
			put(s, cat::agg, line);
		}

		std::string drops;

		for (std::size_t i = 0; i < k_categories; i++)
		{
			if (s.bud.dropped(static_cast<cat>(i)))
			{
				drops += fmt::format(" %s=%llu", k_cat_names[i], s.bud.dropped(static_cast<cat>(i)));
			}
		}

		put_note(s, fmt::format("%s stop: %llu bytes, %u traps, %u HECA275IGC opens; lines left out:%s\n", time_text(now_us(s)), s.bud.total(), s.traps, s.triggers,
			drops.empty() ? " none" : drops.c_str()));
		std::fclose(s.f);
		s.f = nullptr;
		s.events.reset();
		s.files.clear();
	}

	void on_event(ev kind, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!s.f)
		{
			return;
		}

		event e;
		e.t_us = now_us(s);
		e.kind = kind;
		e.a = a, e.b = b, e.c = c, e.d = d;
		push(s, e);
		put(s, cat::gcm, event_text(e) + "\n");
		tick(s, e.t_us);
	}

	void on_transfer(ev kind, std::uint32_t src, std::uint32_t src_len, std::uint32_t dst, std::uint32_t dst_len)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!s.f)
		{
			return;
		}

		event e;
		e.t_us = now_us(s);
		e.kind = kind;
		e.a = src, e.b = src_len, e.c = dst, e.d = dst_len;
		push(s, e);

		const int dir = direction(src, dst);
		const std::uint32_t local_end = in_local(dst) ? dst - k_local_base + dst_len : 0;

		if (in_local(dst))
		{
			s.lmap.add(dst - k_local_base, dst_len, static_cast<std::uint32_t>(e.t_us / 1000));
		}

		std::string line;

		if (s.agg.add(e.t_us / 1000000, dir, dst_len, local_end, line))
		{
			put(s, cat::agg, line);
		}

		if (dir == 1)
		{
			s.moves++;
			put(s, cat::move, event_text(e) + " (move)\n");
		}
		else if (s.window_start_us != ~0ull && e.t_us - s.window_start_us <= std::uint64_t{s.opt.window_s} * 1000000)
		{
			put(s, cat::xfer, event_text(e) + "\n");
		}

		tick(s, e.t_us);
	}

	void on_fs_open(ppu_thread& ppu, std::string_view vpath, std::uint32_t fd, std::int32_t flags)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!s.f)
		{
			return;
		}

		event e;
		e.t_us = now_us(s);
		e.kind = ev::fs_open;
		e.a = fd, e.b = static_cast<std::uint32_t>(flags), e.c = static_cast<std::uint32_t>(ppu.lr);
		set_name(e, vpath);
		push(s, e);

		if (s.files.size() < 4096)
		{
			s.files[fd] = {e.name, e.t_us};
		}

		put(s, cat::fs, fmt::format("%s fs_open fd=%u flags=0%o lr=0x%08x thread='%s' %s%s\n", time_text(e.t_us), fd, flags, static_cast<u32>(ppu.lr), thread_name(ppu),
			std::string(vpath), is_heca(vpath) ? "  [HECA]" : ""));

		if (is_trigger(vpath))
		{
			s.triggers++;

			if (s.window_start_us == ~0ull)
			{
				s.window_start_us = e.t_us;
			}

			std::string out = summary_text(s, "HECA275IGC opened", e.t_us);
			scan_limit_words(s, out);
			out += fmt::format("  the last %u events before it:\n", 512);
			s.events->for_last(512, [&](const event& x) { out += "   " + event_text(x) + "\n"; });
			put(s, cat::summary, out);
			snapshot(s, "HECA275IGC opened", e.t_us);
			std::fflush(s.f);
		}
		else if (is_heca(vpath) && s.window_start_us != ~0ull)
		{
			snapshot(s, e.name, e.t_us);
		}

		tick(s, e.t_us);
	}

	void on_fs_close(std::uint32_t fd)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!s.f)
		{
			return;
		}

		const auto it = s.files.find(fd);

		if (it == s.files.end())
		{
			return;
		}

		event e;
		e.t_us = now_us(s);
		e.kind = ev::fs_close;
		e.a = fd;
		e.b = static_cast<std::uint32_t>((e.t_us - it->second.t_us) / 1000);
		set_name(e, it->second.name);
		s.files.erase(it);
		push(s, e);
		put(s, cat::fs, event_text(e) + "\n");
		tick(s, e.t_us);
	}

	void on_tty(ppu_thread& ppu, std::string_view text)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!s.f)
		{
			return;
		}

		const std::uint64_t t = now_us(s);
		std::string_view shown = text.substr(0, 300);

		while (!shown.empty() && (shown.back() == '\n' || shown.back() == '\r'))
		{
			shown.remove_suffix(1);
		}

		put(s, cat::tty, fmt::format("%s tty [%s] %s\n", time_text(t), thread_name(ppu), std::string(shown)));

		if (std::uint32_t dst = 0, size = 0; parse_mlm(text, dst, size))
		{
			event e;
			e.t_us = t;
			e.kind = ev::tty_mlm;
			e.a = dst, e.b = size, e.c = dst + size;
			e.d = dst + size > k_game_local_size ? dst + size - k_game_local_size : 0;
			push(s, e);
			s.last_mlm = e;
			put(s, cat::trap, event_text(e) + "\n");
			std::fflush(s.f);
		}

		tick(s, t);
	}

	void on_ppu_trap(ppu_thread& ppu)
	{
		state& s = st();
		std::lock_guard lock(s.mtx);

		if (!s.f || ++s.traps > 3)
		{
			return;
		}

		const std::uint64_t t = now_us(s);
		std::string o = fmt::format("\n%s ===== PPU TRAP #%u: thread '%s' (id 0x%x) cia=0x%08x lr=0x%08x ctr=0x%08x cr=0x%08x xer so=%u ov=%u ca=%u =====\n",
			time_text(t), s.traps, thread_name(ppu), ppu.id, ppu.cia, static_cast<u32>(ppu.lr), static_cast<u32>(ppu.ctr), ppu.cr.pack(), ppu.xer.so ? 1 : 0,
			ppu.xer.ov ? 1 : 0, ppu.xer.ca ? 1 : 0);

		if (s.last_mlm.kind == ev::tty_mlm)
		{
			o += fmt::format("  the game's last MoveLocalMemory line (%s s before): dst=L+0x%08x size=0x%x end=L+0x%08x past the limit by 0x%x (%u KiB)\n",
				time_text(t - s.last_mlm.t_us).substr(2), s.last_mlm.a, s.last_mlm.b, s.last_mlm.c, s.last_mlm.d, s.last_mlm.d >> 10);
		}

		o += "  registers:";

		for (u32 i = 0; i < 32; i++)
		{
			o += fmt::format("%sr%-2u=%016llx", i % 4 ? "  " : "\n    ", i, ppu.gpr[i]);
		}

		o += "\n  code around the trap (cia-0x80 .. cia+0x20):\n";
		o += guest_words(ppu.cia - 0x80, 0xa0);

		o += "  call stack (return address, stack pointer):\n";

		for (const auto& [ret, sp] : ppu.dump_callstack_list())
		{
			o += fmt::format("    0x%08x  sp=0x%08x\n", ret, sp);
		}

		o += fmt::format("  stack from r1=0x%08x:\n", static_cast<u32>(ppu.gpr[1]));
		o += guest_words(static_cast<u32>(ppu.gpr[1]), 0x400);

		// r28: the heap the check reads its limit from (*(r28+8)); then the pointers in its first 0x80 bytes, one level down.
		const u64 r28 = ppu.gpr[28];
		o += fmt::format("  r28 (the heap; limit = *(r28+8)) 0x%08x - 0x40:\n", static_cast<u32>(r28));

		if (readable_data(r28))
		{
			o += guest_words(static_cast<u32>(r28) - 0x40, 0x240);

			if (vm::check_addr(static_cast<u32>(r28), vm::page_readable, 0x80))
			{
				u32 shown = 0;

				for (u32 off = 0; off < 0x80 && shown < 12; off += 4)
				{
					const u32 p = *vm::get_super_ptr<u32>(static_cast<u32>(r28) + off);

					if (p != static_cast<u32>(r28) && readable_data(p))
					{
						shown++;
						o += fmt::format("   *(r28+0x%02x) = 0x%08x:\n", off, p);
						o += guest_words(p, 0x80);
					}
				}
			}
		}
		else
		{
			o += "    (not readable)\n";
		}

		// What the other argument and saved registers point to.
		std::vector<u32> done{static_cast<u32>(r28)};

		for (const u32 i : {3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 24u, 25u, 26u, 27u, 29u, 30u, 31u})
		{
			const u64 v = ppu.gpr[i];

			if (readable_data(v) && std::find(done.begin(), done.end(), static_cast<u32>(v)) == done.end())
			{
				done.push_back(static_cast<u32>(v));
				o += fmt::format("  r%u -> 0x%08x:\n", i, static_cast<u32>(v));
				o += guest_words(static_cast<u32>(v), 0x100);
			}
		}

		scan_limit_words(s, o);

		for (const u32 a : s.limit_words)
		{
			if (readable_data(r28) && a == static_cast<u32>(r28) + 8)
			{
				o += fmt::format("  limit word 0x%08x is r28+8: in the runs that do not trap, its snapshots are this heap\n", a);
			}
		}

		put(s, cat::trap, o);
		snapshot(s, "trap", t);
		std::string tail = summary_text(s, "trap", t);
		tail += fmt::format("  the last %u events (of %llu):\n", static_cast<u32>(s.events->size()), s.events->total());
		s.events->for_last(k_ring, [&](const event& x) { tail += "   " + event_text(x) + "\n"; });
		tail += fmt::format("%s ===== end of trap #%u =====\n", time_text(now_us(s)), s.traps);
		put(s, cat::trap, tail);
		std::fflush(s.f);
	}
}
