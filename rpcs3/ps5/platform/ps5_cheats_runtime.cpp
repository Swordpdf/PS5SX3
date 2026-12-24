// RPCS3-PS5 (m81): the cheats of the game that runs (see ps5_cheats_runtime.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_cheats_runtime.h"
#include "ps5_cheats.h"
#include "ps5_sessionlog.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/CPU/CPUThread.h"
#include "Emu/Cell/PPUInterpreter.h"
#include "Emu/Memory/vm.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"
#include "Utilities/StrUtil.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

extern void ppu_register_function_at(u32 addr, u32 size, ppu_intrp_func_t ptr);

namespace
{
	struct entry
	{
		ps5::cheats::cheat cheat;
		std::vector<ps5::cheats::op> ops;
		std::string made_for;   // the version its file names, when it is not the game's (ps5::cheats::made_for): no writes into the code
		bool on = false;
		bool chosen = false;    // PS5SX3 TB8: `on` is the person's choice (state.txt has it, or they changed it), not the title's default
		bool pending = true;    // runs once at the next pass (turned on, a choice changed, the game started)
		bool code_changed = false; // a write of it changed the game's code while the game ran (this boot; a cheat never puts bytes back)
		bool code_expected = false; // PS5SX3 TB8: turned on in the menu, and its plain writes land in the game's code (known before they run)
		bool boot_applied = false; // its writes went into the executable while it loaded
		u64 code_withheld = 0;  // PS5SX3 TB18.5: its writes into the game's code that were not made (made for another version; this boot)
		std::string error;      // what went wrong when it was compiled with its choices
	};

	std::mutex s_mutex;
	std::string s_title;
	std::string s_version;
	bool s_loaded = false;
	bool s_fresh = false;       // boot_writes read them for the boot that runs (started() does not read them again)
	u64 s_generation = 0;       // how many times they were read (apply() drops what it ran for a list read again meanwhile)
	u64 s_session_generation = 0; // PS5SX3 TB8: the list the open session's "[CHEATS] on:" line was written for
	std::vector<entry> s_entries;
	std::atomic<u64> s_writes{0};
	std::atomic<u64> s_missed{0};

	// The game's memory, through RPCS3's "sudo" view (every allocated page read-write, whatever the texture cache did to the normal
	// view): what a page the game can read holds, and writes into it. A write into code redoes the interpreter's cache of it.
	struct game_memory final : ps5::cheats::memory
	{
		bool code_changed = false;

		bool read(u32 address, u8* data, u32 size) override
		{
			if (!size)
			{
				return true;
			}

			if (!vm::check_addr(address, vm::page_readable, size))
			{
				return false;
			}

			std::memcpy(data, vm::g_sudo_addr + address, size);
			return true;
		}

		bool write(u32 address, const u8* data, u32 size) override
		{
			if (!size)
			{
				return true;
			}

			if (!vm::check_addr(address, vm::page_readable, size))
			{
				return false;
			}

			std::memcpy(vm::g_sudo_addr + address, data, size);

			if (size && vm::check_addr(address, vm::page_executable | vm::page_readable, size))
			{
				ppu_register_function_at(address, size, nullptr);
				code_changed = true;
			}

			return true;
		}
	};

	std::string state_file()
	{
		return ps5::cheats::folder() + "state.txt";
	}

	// A cheats folder's files of the game: <folder>*<title ID>*.ncl (or .txt), and every one of <folder><title ID>/, in name order.
	std::vector<ps5::cheats::source> sources_in(const std::string& folder, const std::string& title, bool shipped)
	{
		std::vector<ps5::cheats::source> out;

		for (const auto& e : fs::dir(folder))
		{
			if (!e.is_directory && ps5::cheats::is_game_file(e.name, title))
			{
				out.push_back({folder + e.name, e.name, shipped});
			}
		}

		for (const auto& e : fs::dir(folder + title + "/"))
		{
			if (!e.is_directory && ps5::cheats::is_cheat_file(e.name))
			{
				out.push_back({folder + title + "/" + e.name, e.name, shipped});
			}
		}

		std::sort(out.begin(), out.end(), [](const ps5::cheats::source& a, const ps5::cheats::source& b) { return a.name < b.name; });
		return out;
	}

	// The entry's codes with its choices (under s_mutex).
	void compile(entry& e)
	{
		e.error.clear();

		if (!ps5::cheats::compile(e.cheat, e.ops, e.error))
		{
			e.ops.clear();
		}
	}

	// PS5SX3 TB18.5: whether bytes of the game's memory are code (an executable page: the instructions, and the read-only data the
	// executable keeps with them), for run()'s `keep_out` of an entry made for another version of the game.
	bool in_code(u32 address, u32 size)
	{
		return vm::check_addr(address, vm::page_executable | vm::page_readable, std::max<u32>(size, 1));
	}

	// Whether the entry's plain writes are at addresses of the game's code, before they run (s_mutex held).
	bool lands_in_code(const entry& e)
	{
		if (!ps5::cheats::plain_writes(e.ops))
		{
			return false;
		}

		return std::any_of(e.ops.begin(), e.ops.end(), [](const ps5::cheats::op& o)
		{
			return in_code(o.address, static_cast<u32>(std::max<usz>(o.bytes.size(), 1)));
		});
	}

	// Whether the entry's plain writes go into the game's code (an executable page), before they run: the menu offers the restart that
	// applies them at once, also while the emulator is paused under it and the writes wait (s_mutex held). TB18.5: never for an entry
	// made for another version, whose writes into the code are not made (a restart would not make them either).
	bool writes_into_code(const entry& e)
	{
		return e.made_for.empty() && lands_in_code(e);
	}

	// An entry for the session log's lines, which tools read (docs/PS5_CHEATS.md, "Logs"):
	// {"file":"...","name":"...","source":"shipped"|"own"[,"by":"default"|"chosen"][,"on":true|false][,"choices":["..."]]}.
	std::string json_of(const entry& e, bool with_by, bool with_on)
	{
		using ps5::sessionlog::quote;
		std::string out = "{\"file\":" + quote(e.cheat.file) + ",\"name\":" + quote(e.cheat.name) + ",\"source\":\"" + (e.cheat.shipped ? "shipped" : "own") + "\"";

		if (with_by)
		{
			out += std::string(",\"by\":\"") + (e.chosen ? "chosen" : "default") + "\"";
		}

		if (with_on)
		{
			out += std::string(",\"on\":") + (e.on ? "true" : "false");
		}

		if (!e.cheat.options.empty())
		{
			out += ",\"choices\":[";

			for (usz i = 0; i < e.cheat.options.size(); i++)
			{
				const ps5::cheats::option& o = e.cheat.options[i];
				out += (i ? "," : "") + quote(o.labels.empty() ? std::string() : o.labels[std::min(o.selected, o.labels.size() - 1)]);
			}

			out += "]";
		}

		return out + "}";
	}

	// PS5SX3 TB8: the open session's line of what is on, once for each list read (a boot, a restart from the home menu; s_mutex held):
	// "[CHEATS] on: [<entry>, ...]", "[]" when nothing is.
	void log_session_state()
	{
		if (s_title.empty() || s_session_generation == s_generation || !ps5::sessionlog::g_on.load())
		{
			return;
		}

		s_session_generation = s_generation;
		std::string list;

		for (const entry& e : s_entries)
		{
			if (e.on)
			{
				list += (list.empty() ? "" : ",") + json_of(e, true, false);
			}
		}

		ps5::sessionlog::event_text("[CHEATS] on: [" + list + "]");
	}

	// state.txt keeps the person's choices of every game (ps5::cheats::write_state; s_mutex held).
	void save_state()
	{
		std::string text;

		if (fs::file f{state_file()})
		{
			text = f.to_string();
		}

		std::vector<ps5::cheats::saved> lines;

		for (const entry& e : s_entries)
		{
			if (ps5::cheats::keeps_line(e.cheat, {e.on, e.chosen}))
			{
				lines.push_back(ps5::cheats::line_of(e.cheat, e.on));
			}
		}

		if (!fs::write_file(state_file(), fs::rewrite, ps5::cheats::write_state(text, s_title, lines)))
		{
			ps5::log::warning("CHEATS", "cannot write %s (%s)", state_file().c_str(), fmt::format("%s", fs::g_tls_error).c_str());
		}
	}

	void load(const std::string& title, const std::string& version)
	{
		s_entries.clear();
		s_generation++;
		s_title = title;
		s_version = version;
		s_loaded = true;

		if (title.empty())
		{
			return;
		}

		// The person's files (<root>/cheats/), and the title's own (cheats/ next to eboot.bin) that are made for this version of the game.
		std::vector<ps5::cheats::source> shipped;

		for (ps5::cheats::source& s : sources_in(ps5::cheats::shipped_folder(), title, true))
		{
			if (!ps5::cheats::shipped_file_applies(s.name, version))
			{
				ps5::log::info("CHEATS", "%s (the title's own): made for version %s, the game is %s: not read", s.name.c_str(),
					ps5::cheats::version_in(s.name.substr(0, s.name.rfind('.'))).c_str(), version.empty() ? "of no version" : version.c_str());
				continue;
			}

			shipped.push_back(std::move(s));
		}

		std::vector<std::string> replaced;
		const std::vector<ps5::cheats::source> files = ps5::cheats::merge_sources(sources_in(ps5::cheats::folder(), title, false), shipped, replaced);

		for (const std::string& name : replaced)
		{
			ps5::log::info("CHEATS", "%s: your own file of that name in %s is read instead of the title's", name.c_str(), ps5::cheats::folder().c_str());
		}

		// The title's list of its entries that are on by default.
		std::vector<ps5::cheats::entry_key> defaults;

		if (!shipped.empty())
		{
			if (fs::file f{ps5::cheats::shipped_folder() + "on_by_default.tsv"}; f && f.size() <= 1024 * 1024)
			{
				std::vector<std::string> warnings;
				defaults = ps5::cheats::parse_defaults(f.to_string(), warnings);

				for (const std::string& w : warnings)
				{
					ps5::log::warning("CHEATS", "%s", w.c_str());
				}
			}
		}

		for (const ps5::cheats::source& src : files)
		{
			fs::file f(src.path);

			if (!f)
			{
				ps5::log::warning("CHEATS", "cannot read %s", src.path.c_str());
				continue;
			}

			std::vector<ps5::cheats::cheat> list;
			std::vector<std::string> warnings;
			ps5::cheats::parse(f.size() > 4 * 1024 * 1024 ? std::string{} : f.to_string(), src.name, list, warnings);

			for (const std::string& w : warnings)
			{
				ps5::log::warning("CHEATS", "%s", w.c_str());
			}

			usz by_default = 0;

			if (src.shipped)
			{
				for (const std::string& missing : ps5::cheats::mark_shipped(list, src.name, defaults))
				{
					ps5::log::warning("CHEATS", "on_by_default.tsv names \"%s\" of %s, which has no entry of that name", missing.c_str(), src.name.c_str());
				}

				by_default = static_cast<usz>(std::count_if(list.begin(), list.end(), [](const ps5::cheats::cheat& c) { return c.default_on; }));
			}

			// (A file the title ships is read only for its own version: shipped_file_applies.) TB18.5: a file of the person's made for
			// another version: its entries write nothing into the game's code (ps5::cheats::made_for).
			const std::string made_for = ps5::cheats::made_for(src.name, version, src.shipped);
			ps5::log::info("CHEATS", "%s: %zu entr%s%s%s", src.name.c_str(), list.size(), list.size() == 1 ? "y" : "ies",
				!made_for.empty() ? fmt::format(" (made for version %s, the game is %s: no writes into the game's code)", made_for, version).c_str() : "",
				src.shipped ? fmt::format(" (the title's own, %zu on by default)", by_default).c_str() : "");

			for (ps5::cheats::cheat& c : list)
			{
				entry& e = s_entries.emplace_back();
				e.cheat = std::move(c);
				e.made_for = made_for;
			}
		}

		// What is on: the person's choices (state.txt), and for the rest the title's defaults.
		std::vector<ps5::cheats::saved> lines;

		if (fs::file f{state_file()})
		{
			lines = ps5::cheats::parse_state(f.to_string(), title);
		}

		usz on = 0, by_default = 0;

		for (entry& e : s_entries)
		{
			const ps5::cheats::status st = ps5::cheats::restore(e.cheat, lines);
			e.on = st.on;
			e.chosen = st.chosen;
			compile(e);
			on += e.on;
			by_default += e.on && !e.chosen;
		}

		if (!s_entries.empty())
		{
			ps5::log::info("CHEATS", "%s %s: %zu cheat(s), %zu on%s (L1 + R1 + touch pad: the home menu's Cheats page)", title.c_str(), version.c_str(), s_entries.size(), on,
				by_default ? fmt::format(" (%zu by the title's default)", by_default).c_str() : "");
		}
	}
}

namespace ps5::cheats
{
	std::string folder()
	{
		return ps5::paths::root() + "/cheats/";
	}

	std::string shipped_folder()
	{
#ifdef RPCS3_PS5_HOST
		// The host harness's title folder is not /app0: run-tests.sh names one (tools/ps5/host/run-tests.sh, "shipped cheats").
		if (const char* dir = std::getenv("PS5_SHIPPED_CHEATS"); dir && *dir)
		{
			const std::string d = dir;
			return d.ends_with('/') ? d : d + "/";
		}
#endif
		return ps5::paths::executable_dir() + "cheats/";
	}

	usz set_game(const std::string& title, const std::string& version, bool reload)
	{
		std::lock_guard lock(s_mutex);

		if (reload || !s_loaded || title != s_title || version != s_version)
		{
			fs::create_path(folder());
			load(title, version);
		}

		log_session_state();
		return s_entries.size();
	}

	usz started(const std::string& title, const std::string& version)
	{
		bool fresh = false;

		{
			std::lock_guard lock(s_mutex);
			fresh = std::exchange(s_fresh, false) && s_title == title && s_version == version;
		}

		return set_game(title, version, !fresh);
	}

	// rows() with s_mutex held.
	static std::vector<row> rows_held()
	{
		std::vector<row> out;
		const bool llvm = g_cfg.core.ppu_decoder == ppu_decoder_type::llvm;

		for (const entry& e : s_entries)
		{
			row& r = out.emplace_back();
			r.title = e.cheat.name;
			r.on = e.on;
			r.constant = e.cheat.constant;
			r.file = e.cheat.file;
			r.shipped = e.cheat.shipped;
			r.recommended = e.cheat.shipped && e.cheat.default_on;

			const bool plain = plain_writes(e.ops);
			r.restart = needs_restart(e.on, plain, e.on ? e.code_changed || e.code_expected : e.code_changed, e.boot_applied, llvm);

			for (const option& o : e.cheat.options)
			{
				r.choices.push_back(o.labels[std::min(o.selected, o.labels.size() - 1)]);
			}

			std::vector<std::string> notes;

			if (!e.error.empty())
			{
				notes.push_back(e.error);
			}

			if (r.restart)
			{
				notes.push_back(e.on ? "Restart the game to apply (it changes the game's code)" : "Restart the game to take it out (it changed the game's code)");
			}
			else if (e.on && e.code_changed && !plain && llvm)
			{
				// A find and replace, or a write through a pointer: not made while the executable loads, so a restart does not help either.
				notes.push_back("It changed code the game had compiled already: it may not take effect (an RPCS3 patch does)");
			}

			if (!e.made_for.empty())
			{
				// TB18.5: what it would write into the game's code is not written (ps5::cheats::made_for).
				notes.push_back("Made for version " + e.made_for + (e.code_withheld || lands_in_code(e) ?
					": its changes to the game's code are left out (the code of " + (s_version.empty() ? std::string("this version") : s_version) + " is elsewhere)" : std::string{}));
			}

			if (r.recommended)
			{
				notes.push_back(!e.on ? "PS5SX3's recommended tuning: turned off (your choice is kept)" : e.chosen ? "PS5SX3's recommended tuning" : "PS5SX3's recommended tuning: on by default");
			}

			if (!e.cheat.note.empty())
			{
				notes.push_back(e.cheat.note);
			}

			r.note = fmt::merge(notes, " - ");
		}

		return out;
	}

	std::vector<row> rows()
	{
		std::lock_guard lock(s_mutex);
		return rows_held();
	}

	bool try_rows(std::vector<row>& out)
	{
		std::unique_lock lock(s_mutex, std::try_to_lock);

		if (!lock)
		{
			return false;
		}

		out = rows_held();
		return true;
	}

	std::string game()
	{
		std::lock_guard lock(s_mutex);
		return s_title;
	}

	void toggle(usz index)
	{
		std::lock_guard lock(s_mutex);

		if (index >= s_entries.size())
		{
			return;
		}

		entry& e = s_entries[index];
		e.on = !e.on;
		e.chosen = true;
		e.pending = e.on;
		e.code_expected = e.on && writes_into_code(e);
		ps5::log::info("CHEATS", "\"%s\" (%s) %s", e.cheat.name.c_str(), e.cheat.file.c_str(), e.on ? "on" : "off");
		ps5::sessionlog::event_text(std::string("[CHEATS] turned ") + (e.on ? "on" : "off") + ": " + json_of(e, false, false));
		save_state();
	}

	void choose(usz index, usz option, int step)
	{
		std::lock_guard lock(s_mutex);

		if (index >= s_entries.size() || option >= s_entries[index].cheat.options.size())
		{
			return;
		}

		entry& e = s_entries[index];
		ps5::cheats::option& o = e.cheat.options[option];
		const usz n = o.values.size();
		o.selected = (o.selected + n + (step < 0 ? n - 1 : 1)) % n;
		compile(e);
		e.pending = e.on;
		e.chosen = true;
		e.code_expected = e.on && writes_into_code(e);
		ps5::log::info("CHEATS", "\"%s\": %s", e.cheat.name.c_str(), title_of(e.cheat).c_str());
		ps5::sessionlog::event_text("[CHEATS] choice: " + json_of(e, false, true));
		save_state();
	}

	void all_off()
	{
		std::lock_guard lock(s_mutex);
		std::string list;

		for (entry& e : s_entries)
		{
			if (e.on)
			{
				list += (list.empty() ? "" : ",") + json_of(e, false, false);
			}

			// (Also the ones the title turns on by default: their "off" is kept, so they stay off at the next start.)
			e.on = false;
			e.chosen = true;
			e.pending = false;
			e.code_expected = false;
		}

		ps5::log::info("CHEATS", "all off");
		ps5::sessionlog::event_text("[CHEATS] all off: [" + list + "]");
		save_state();
	}

	void apply()
	{
		// An entry turned on (or with a new choice) runs once with the game's threads held (no thread frees or moves the memory it
		// reads, a find and replace sees no half-written code), as Artemis' writes do when it attaches; the constant ones run again
		// on every pass after that, as the freezes do (ps5_memtools.cpp), without holding anything.
		struct first_run
		{
			usz index = 0;
			std::vector<op> ops;
			std::string title;
			std::string made_for;   // TB18.5: its file's other version: nothing written into the game's code (in_code)
			run_result result;
			bool code_changed = false;
		};

		std::vector<first_run> firsts;
		u64 generation = 0;

		{
			std::lock_guard lock(s_mutex);

			if (s_entries.empty())
			{
				return;
			}

			// Only while the game runs (not while it starts, stops or is paused). The home menu pauses the emulator only with "Pause
			// Emulation During Home Menu" (off by default), so an entry turned on there usually runs at once, with the menu still open:
			// what keeps that from hanging is that s_mutex is not held across suspend_all below (the console's first run held it; the
			// menu's input thread waited for it inside page_state::read(), and the RSX thread, drawing the page, for the input thread).
			if (Emu.IsRunning())
			{
				for (usz i = 0; i < s_entries.size(); i++)
				{
					entry& e = s_entries[i];

					if (e.on && e.pending && !e.ops.empty())
					{
						e.pending = false;
						firsts.push_back({i, e.ops, title_of(e.cheat), e.made_for});
					}
				}
			}

			generation = s_generation;
		}

		if (!firsts.empty())
		{
			const auto run_firsts = [&]()
			{
				for (first_run& f : firsts)
				{
					game_memory mem;
					f.result = run(f.ops, mem, true, f.made_for.empty() ? nullptr : std::function<bool(u32, u32)>(in_code));
					f.code_changed = mem.code_changed;
				}
			};

			// Only codes that read the game's memory need its threads held (a pointer, a condition, a copy, a find and replace, a
			// read-modify-write): plain writes at fixed addresses are what a constant entry makes on every pass without holding
			// anything. suspend_all runs on the frontend's main thread, the one that also runs every BlockingCallFromMainThread: a CPU
			// thread waiting in one of those (without cpu_flag::wait) would never be held, and the title would hang.
			const bool hold = std::any_of(firsts.begin(), firsts.end(), [](const first_run& f)
			{
				return std::any_of(f.ops.begin(), f.ops.end(), [](const op& o)
				{
					return (o.type == '0' && o.arg != 0) || o.type == '6' || o.type == 'A' || o.type == 'B' || o.type == 'D' || o.type == 'E' || o.type == 'F';
				});
			});

			if (hold)
			{
				// Without s_mutex held: the menu's thread may ask for the list while the game's threads are held.
				cpu_thread::suspend_all<0>(nullptr, {}, run_firsts);
			}
			else
			{
				run_firsts();
			}

			std::lock_guard lock(s_mutex);

			for (const first_run& f : firsts)
			{
				// (The game's cheats were read again in between: the result belongs to a list that is gone.)
				if (generation == s_generation && f.index < s_entries.size())
				{
					s_entries[f.index].code_changed |= f.code_changed;
					s_entries[f.index].code_withheld += f.result.withheld;
				}

				s_writes.fetch_add(f.result.writes, std::memory_order_relaxed);
				s_missed.fetch_add(f.result.missed, std::memory_order_relaxed);
				ps5::log::info("CHEATS", "\"%s\": %llu write(s)%s%s%s", f.title.c_str(), static_cast<unsigned long long>(f.result.writes),
					f.result.missed ? fmt::format(", %llu where no memory is (yet)", static_cast<unsigned long long>(f.result.missed)).c_str() : "",
					f.code_changed ? ", the game's code changed" : "",
					f.result.withheld ? fmt::format(", %llu into the game's code not made (made for version %s, the game is %s)",
						static_cast<unsigned long long>(f.result.withheld), f.made_for, s_version).c_str() : "");
			}
		}

		std::lock_guard lock(s_mutex);
		game_memory mem;

		for (entry& e : s_entries)
		{
			if (e.on && !e.pending && e.cheat.constant && !e.ops.empty())
			{
				mem.code_changed = false;
				const run_result r = run(e.ops, mem, false, e.made_for.empty() ? nullptr : std::function<bool(u32, u32)>(in_code));
				e.code_changed |= mem.code_changed;
				s_writes.fetch_add(r.writes, std::memory_order_relaxed);
				s_missed.fetch_add(r.missed, std::memory_order_relaxed);
			}
		}
	}

	std::string summary()
	{
		std::lock_guard lock(s_mutex);

		if (s_entries.empty())
		{
			return {};
		}

		usz on = 0, constant = 0;

		for (const entry& e : s_entries)
		{
			on += e.on;
			constant += e.on && e.cheat.constant;
		}

		const u64 writes = s_writes.exchange(0);
		const u64 missed = s_missed.exchange(0);

		// Nothing written and nothing missed (no entry on, or the constant ones' values already there): no line.
		if (!writes && !missed)
		{
			return {};
		}

		return fmt::format("%zu on of %zu (%zu constant), %llu write(s), %llu missed", on, s_entries.size(), constant,
			static_cast<unsigned long long>(writes), static_cast<unsigned long long>(missed));
	}

	void boot_writes(std::vector<u32>& applied, const std::function<u8*(u32, u32)>& translate, const std::function<bool(u32, u32)>& is_code)
	{
		// A new boot: the files are read again (one may have been added since), and every entry that is on runs once more.
		set_game(Emu.GetTitleID(), Emu.GetAppVersion(), true);
		std::lock_guard lock(s_mutex);
		s_fresh = true;

		// The executable as it lies in memory before it runs: only its code segments are written (the game's data is not set up yet,
		// the passes of the loop write it once the game runs).
		struct image_memory final : memory
		{
			const std::function<u8*(u32, u32)>& translate;
			const std::function<bool(u32, u32)>& is_code;
			std::vector<u32>& applied;
			u64 words = 0;

			image_memory(const std::function<u8*(u32, u32)>& t, const std::function<bool(u32, u32)>& c, std::vector<u32>& a)
				: translate(t), is_code(c), applied(a)
			{
			}

			bool read(u32 address, u8* data, u32 size) override
			{
				u8* const p = size && is_code(address, size) ? translate(address, size) : nullptr;

				if (!p)
				{
					return false;
				}

				std::memcpy(data, p, size);
				return true;
			}

			bool write(u32 address, const u8* data, u32 size) override
			{
				u8* const p = size && is_code(address, size) ? translate(address, size) : nullptr;

				if (!p)
				{
					return false;
				}

				std::memcpy(p, data, size);

				for (u64 a = address & ~3u; a < u64{address} + size; a += 4)
				{
					applied.push_back(static_cast<u32>(a));
					words++;
				}

				return true;
			}
		};

		image_memory image(translate, is_code, applied);

		for (entry& e : s_entries)
		{
			// Only the entries made of plain writes: a pointer, a condition or a copy reads the game's data, which is not there yet.
			// (An entry on by the title's default is on here too, unless the person turned it off.)
			if (!e.on || !plain_writes(e.ops))
			{
				continue;
			}

			// TB18.5: an entry made for another version writes nothing here (its addresses are that version's code: ps5::cheats::made_for).
			const run_result r = run(e.ops, image, true, e.made_for.empty() ? nullptr : is_code);
			e.code_withheld = r.withheld;

			if (r.writes)
			{
				e.boot_applied = true;
				ps5::log::info("CHEATS", "\"%s\": %llu write(s) into the game's code before it runs", title_of(e.cheat).c_str(), static_cast<unsigned long long>(r.writes));
			}

			if (r.withheld)
			{
				ps5::log::warning("CHEATS", "\"%s\" (%s): made for version %s, the game is %s: its %llu write(s) into the game's code are not made (that "
					"version's code is elsewhere in this one: they would change other instructions)", title_of(e.cheat).c_str(), e.cheat.file.c_str(),
					e.made_for.c_str(), s_version.c_str(), static_cast<unsigned long long>(r.withheld));
			}
		}

		std::sort(applied.begin(), applied.end());
	}
}
