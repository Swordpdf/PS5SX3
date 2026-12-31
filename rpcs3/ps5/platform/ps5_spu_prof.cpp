// RPCS3-PS5: which SPU programs use the SPUs' time, and the float accuracy each program is compiled with. See ps5_spu_prof.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_spu_prof.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/system_config.h"
#include "Emu/System.h"
#include "Emu/IdManager.h"
#include "Emu/Cell/SPUThread.h"

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
	// A program's name in the profile and the lists: the high 48 bits of the hash RPCS3's recompiler names it by (the compiled code stores
	// them, with the block's address in the low 16 bits, as spu_thread::block_hash).
	u64 key_of(u64 hash) { return hash >> 16; }

	std::string key_text(u64 key) { return fmt::format("%012llx", static_cast<unsigned long long>(key)); }

	struct program_info
	{
		u32 entry = 0;
		u32 size = 0;
		u32 xfloat = 0;
		u32 compiles = 0;
	};

	std::mutex s_lists_mutex;
	std::vector<std::string> s_approximate; // prefixes (lower-case hex)
	std::vector<std::string> s_accurate;
	std::vector<std::string> s_inaccurate; // m23: wins over the other two
	std::vector<std::string> s_relaxed;    // AI-assisted (GoW Ascension): RPCS3's Relaxed floats; after Inaccurate, before the other two

	std::mutex s_programs_mutex;
	std::unordered_map<u64, program_info> s_programs; // by key
	u64 s_overridden = 0;

	// The sampler's window: samples by SPU thread and by program.
	struct thread_row
	{
		std::string name;
		u64 samples = 0;
		u64 busy = 0;    // running a program (a block hash stored)
		u64 waiting = 0; // waiting (cpu_flag::wait)
		u64 unknown = 0; // running, but no block hash (Core "SPU Profiler" off, or not yet in compiled code)
		std::unordered_map<u64, u64> programs;
	};

	std::mutex s_window_mutex;
	std::unordered_map<u32, thread_row> s_threads; // by lv2 id
	std::unordered_map<u64, u64> s_program_samples;
	u64 s_rounds = 0;

	std::atomic<bool> s_run{false};

	const char* accuracy_name(u32 xfloat)
	{
		switch (static_cast<xfloat_accuracy>(xfloat))
		{
		case xfloat_accuracy::accurate: return "Accurate";
		case xfloat_accuracy::approximate: return "Approximate";
		case xfloat_accuracy::relaxed: return "Relaxed";
		case xfloat_accuracy::inaccurate: return "Inaccurate";
		}

		return "?";
	}

	std::vector<std::string> parse_list(const std::string& text, std::string& refused)
	{
		std::vector<std::string> out;
		std::string word;

		const auto flush = [&]()
		{
			if (word.empty())
			{
				return;
			}

			// m54: "NPEB00882:8" names a program (or a prefix) of that game only: a prefix as short as one digit matches half of every
			// game's programs, and another game may need the floats Accurate (inFamous: enemies disappear without).
			std::string title;

			if (const usz colon = word.find(':'); colon != umax)
			{
				title = word.substr(0, colon);
				word = word.substr(colon + 1);

				bool ok = title.size() == 9;

				for (char& c : title)
				{
					c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
					ok = ok && std::isalnum(static_cast<unsigned char>(c));
				}

				if (!ok)
				{
					refused += (refused.empty() ? "" : ", ") + title + ":" + word;
					word.clear();
					return;
				}
			}

			std::string clean;

			for (char c : word)
			{
				if (c >= 'A' && c <= 'F')
				{
					c = static_cast<char>(c - 'A' + 'a');
				}

				if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))
				{
					clean += c;
				}
				else
				{
					clean.clear();
					break;
				}
			}

			if (clean.size() >= 1 && clean.size() <= 12)
			{
				out.push_back(title.empty() ? clean : title + ":" + clean);
			}
			else
			{
				refused += (refused.empty() ? "" : ", ") + word;
			}

			word.clear();
		};

		for (const char c : text)
		{
			if (c == ' ' || c == ',' || c == '\t' || c == '\n' || c == ';' || c == '[' || c == ']' || c == '"')
			{
				flush();
			}
			else
			{
				word += c;
			}
		}

		flush();
		return out;
	}

	// An entry is a prefix of the program's name, or (m54) "<title ID>:<prefix>" for one game's programs only.
	bool listed(const std::vector<std::string>& list, const std::string& key, const std::string& title)
	{
		return std::any_of(list.begin(), list.end(), [&](const std::string& entry)
		{
			std::string_view prefix = entry;

			if (const usz colon = entry.find(':'); colon != umax)
			{
				if (std::string_view(entry).substr(0, colon) != title)
				{
					return false;
				}

				prefix = std::string_view(entry).substr(colon + 1);
			}

			return key.compare(0, prefix.size(), prefix) == 0;
		});
	}

	void sample_round()
	{
		std::lock_guard lock(s_window_mutex);
		s_rounds++;

		idm::select<named_thread<spu_thread>>([&](u32 id, named_thread<spu_thread>& spu)
		{
			const auto state = +spu.state;

			if (::is_stopped(state) || ::is_paused(state))
			{
				return;
			}

			thread_row& row = s_threads[id];

			if (row.name.empty())
			{
				const auto name = spu.spu_tname.load();
				row.name = fmt::format("SPU[0x%07x] %s", spu.lv2_id, name ? *name : std::string("?"));
			}

			row.samples++;

			if (state & cpu_flag::wait)
			{
				row.waiting++;
				return;
			}

			const u64 hash = atomic_storage<u64>::load(spu.block_hash);

			if (!hash)
			{
				row.unknown++;
				return;
			}

			const u64 key = key_of(hash);
			row.busy++;
			row.programs[key]++;
			s_program_samples[key]++;
		});
	}

	std::string program_text(u64 key)
	{
		std::lock_guard lock(s_programs_mutex);

		if (const auto found = s_programs.find(key); found != s_programs.end())
		{
			return fmt::format("%s (entry 0x%05x, %u bytes, %s)", key_text(key), found->second.entry, found->second.size, accuracy_name(found->second.xfloat));
		}

		return key_text(key) + " (not compiled in this run)";
	}
}

namespace ps5::spuprof
{
	std::string set_lists(const std::string& approximate, const std::string& accurate, const std::string& inaccurate, const std::string& relaxed)
	{
		std::string refused;
		std::vector<std::string> a = parse_list(approximate, refused);
		std::vector<std::string> b = parse_list(accurate, refused);
		std::vector<std::string> c = parse_list(inaccurate, refused);
		std::vector<std::string> d = parse_list(relaxed, refused);

		std::string text = fmt::format("%zu program(s) compiled with Approximate floats, %zu with Accurate ones, %zu with Inaccurate ones, %zu with Relaxed ones whatever "
			"\"SPU XFloat Accuracy\" says", a.size(), b.size(), c.size(), d.size());

		if (!refused.empty())
		{
			text += "; not a program's hex name or a prefix of one (1 to 12 hex digits): " + refused;
		}

		std::lock_guard lock(s_lists_mutex);
		s_approximate = std::move(a);
		s_accurate = std::move(b);
		s_inaccurate = std::move(c);
		s_relaxed = std::move(d);
		return text;
	}

	void start()
	{
		if (s_run.exchange(true))
		{
			return;
		}

		{
			std::lock_guard lock(s_window_mutex);
			s_threads.clear();
			s_program_samples.clear();
			s_rounds = 0;
		}

		ps5::log::info("SPUPROF", "the SPU profile is on: a look at every SPU thread with each of the profiler's samples (about 100 a second); %s", g_cfg.core.spu_prof ?
			"Core \"SPU Profiler\" is on, so the compiled code says which program runs" :
			"Core \"SPU Profiler\" is off: only busy and waiting can be told apart, not the programs (turn it on in ps5.yml's Core section)");
	}

	void stop()
	{
		s_run = false;
	}

	void sample()
	{
		// On the thread that serves the emulator's main-thread queue (the profiler's poll), where the emulator's objects cannot vanish under
		// it: a thread of its own crashed in the host harness when a program ended by itself and RPCS3 cleared its ID manager meanwhile.
		if (s_run.load(std::memory_order_relaxed))
		{
			sample_round();
		}
	}

	void report(double wall_seconds, bool last)
	{
		std::unordered_map<u32, thread_row> threads;
		std::unordered_map<u64, u64> programs;
		u64 rounds = 0;

		{
			std::lock_guard lock(s_window_mutex);
			threads.swap(s_threads);
			programs.swap(s_program_samples);
			rounds = s_rounds;
			s_rounds = 0;
		}

		if (!rounds || threads.empty())
		{
			return;
		}

		const double per_round = 1.0 / static_cast<double>(rounds);
		std::vector<std::pair<u32, const thread_row*>> order;

		for (const auto& [id, row] : threads)
		{
			order.emplace_back(id, &row);
		}

		std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.second->busy > b.second->busy; });

		ps5::log::info("SPUPROF", "%s%.1f s, %llu looks at %zu SPU thread(s): busy in all %.2f SPUs", last ? "last window: " : "", wall_seconds,
			static_cast<unsigned long long>(rounds), threads.size(),
			[&]() { double busy = 0.0; for (const auto& [id, row] : threads) busy += static_cast<double>(row.busy + row.unknown) * per_round; return busy; }());

		for (const auto& [id, row] : order)
		{
			std::vector<std::pair<u64, u64>> top(row->programs.begin(), row->programs.end());
			std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

			std::string text;

			for (usz i = 0; i < std::min<usz>(top.size(), 4); i++)
			{
				text += fmt::format("%s%s %.0f%%", i ? ", " : "", key_text(top[i].first), 100.0 * static_cast<double>(top[i].second) * per_round);
			}

			ps5::log::info("SPUPROF", "  %s: busy %.0f%%, waiting %.0f%%%s%s%s", row->name.c_str(), 100.0 * static_cast<double>(row->busy) * per_round,
				100.0 * static_cast<double>(row->waiting) * per_round, row->unknown ? fmt::format(", running without a program's name %.0f%%", 100.0 * static_cast<double>(row->unknown) * per_round).c_str() : "",
				text.empty() ? "" : "; in ", text.c_str());
		}

		std::vector<std::pair<u64, u64>> top(programs.begin(), programs.end());
		std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

		for (usz i = 0; i < std::min<usz>(top.size(), 16); i++)
		{
			// On which threads it ran.
			std::string where;

			for (const auto& [id, row] : order)
			{
				if (const auto found = row->programs.find(top[i].first); found != row->programs.end() && found->second)
				{
					where += fmt::format("%s0x%07x %.0f%%", where.empty() ? "" : ", ", id, 100.0 * static_cast<double>(found->second) * per_round);
				}
			}

			ps5::log::info("SPUPROF", "  #%zu %s: %.2f SPUs (%s)", i + 1, program_text(top[i].first).c_str(), static_cast<double>(top[i].second) * per_round, where.c_str());
		}
	}
}

xfloat_accuracy ps5_spu_xfloat(u64 hash_start, u32 entry, xfloat_accuracy configured)
{
	const std::string key = key_text(key_of(hash_start));
	const std::string title = Emu.GetTitleID(); // m54: for the entries that name a game
	xfloat_accuracy chosen = configured;

	{
		std::lock_guard lock(s_lists_mutex);

		if (listed(s_inaccurate, key, title))
		{
			chosen = xfloat_accuracy::inaccurate;
		}
		else if (listed(s_relaxed, key, title))
		{
			chosen = xfloat_accuracy::relaxed;
		}
		else if (listed(s_approximate, key, title))
		{
			chosen = xfloat_accuracy::approximate;
		}
		else if (listed(s_accurate, key, title))
		{
			chosen = xfloat_accuracy::accurate;
		}
	}

	if (chosen != configured)
	{
		std::lock_guard lock(s_programs_mutex);

		if (s_overridden++ < 64)
		{
			ps5::log::info("SPUPROF", "program %s at 0x%05x compiled with %s floats (the list in ps5.yml)", key.c_str(), entry, accuracy_name(static_cast<u32>(chosen)));
		}
	}

	return chosen;
}

void ps5_spu_compiled(u64 hash_start, u32 entry, u32 size, u32 xfloat)
{
	std::lock_guard lock(s_programs_mutex);
	program_info& info = s_programs[key_of(hash_start)];
	info.entry = entry;
	info.size = size;
	info.xfloat = xfloat;
	info.compiles++;
}

// m34: the lowering of an insertion at a variable index (ps5_spu_prof.h).
namespace
{
	std::atomic<bool> s_insert_select{true};
	std::atomic<u64> s_insert_rewrites{0};
}

namespace ps5::spuprof
{
	void set_insert_select(bool on)
	{
		s_insert_select = on;
	}

	u64 insert_rewrites()
	{
		return s_insert_rewrites.load();
	}
}

bool ps5_spu_insert_select()
{
	return s_insert_select.load();
}

void ps5_spu_insert_rewritten(u64 count)
{
	s_insert_rewrites += count;
}

// m42: the extra LLVM passes (ps5_spu_prof.h).
namespace
{
	std::string s_extra_passes; // set once at the start, before any program compiles
	std::atomic<u64> s_extra_pass_functions{0};
}

namespace ps5::spuprof
{
	void set_extra_passes(const std::string& pipeline)
	{
		s_extra_passes = pipeline;
	}

	u64 extra_pass_functions()
	{
		return s_extra_pass_functions.load();
	}
}

const std::string& ps5_spu_extra_passes()
{
	return s_extra_passes;
}

void ps5_spu_extra_passes_ran(u64 functions)
{
	s_extra_pass_functions += functions;
}

// m42: the element stores (ps5_spu_prof.h).
namespace
{
	std::atomic<bool> s_narrow_stores{false};
	std::atomic<u64> s_narrowed{0};
}

namespace ps5::spuprof
{
	void set_narrow_stores(bool on)
	{
		s_narrow_stores = on;
	}

	u64 narrowed_stores()
	{
		return s_narrowed.load();
	}
}

bool ps5_spu_narrow_stores()
{
	return s_narrow_stores.load(std::memory_order_relaxed);
}

void ps5_spu_narrowed(u64 count)
{
	s_narrowed += count;
}

// m42: the IR dump of boot.txt's "spu-compile" (ps5_spu_prof.h).
namespace
{
	std::mutex s_ir_mutex;
	std::string s_ir_path;
	std::atomic<bool> s_ir_wanted{false}; // s_ir_path is set
}

namespace ps5::spuprof
{
	void set_ir_dump(const std::string& path)
	{
		std::lock_guard lock(s_ir_mutex);
		s_ir_path = path;
		s_ir_wanted = !path.empty();
	}
}

bool ps5_spu_ir_wanted()
{
	return s_ir_wanted.load(std::memory_order_relaxed);
}

void ps5_spu_ir_dump(const std::string& text)
{
	std::lock_guard lock(s_ir_mutex);

	if (!s_ir_path.empty())
	{
		fs::write_file(s_ir_path, fs::write + fs::create + fs::append, text);
	}
}

// m35: fast returns (ps5_spu_prof.h).
namespace
{
	std::atomic<bool> s_fast_returns{false};
	std::atomic<u64> s_returns_bound{0};
	std::atomic<u64> s_returns_unbound{0};
}

namespace ps5::spuprof
{
	void set_fast_returns(bool on)
	{
		s_fast_returns = on;
	}

	u64 returns_bound()
	{
		return s_returns_bound.load();
	}

	u64 returns_unbound()
	{
		return s_returns_unbound.load();
	}
}

bool ps5_spu_fast_returns()
{
	return s_fast_returns.load(std::memory_order_relaxed);
}

void ps5_spu_return_resolved(bool bound)
{
	(bound ? s_returns_bound : s_returns_unbound).fetch_add(1, std::memory_order_relaxed);
}

// m36: the float check (ps5_spu_prof.h).
namespace
{
	std::atomic<bool> s_float_check{false};

	struct float_site
	{
		u64 count = 0; // added to by the compiled code, not atomically (an estimate when threads share a program)
		u64 hash = 0;
		u32 entry = 0;
		u32 pos = 0;
		const char* op = "";
		u64 reported = 0; // the count at the last report
	};

	std::mutex s_float_mutex;
	std::deque<float_site> s_float_sites; // a deque: the compiled code holds pointers to the counts
	u64 s_float_total = 0;
}

namespace ps5::spuprof
{
	void set_float_check(bool on)
	{
		s_float_check = on;
	}

	void float_check_report(bool last)
	{
		struct site_delta
		{
			u64 delta;
			u64 total;
			u64 key;
			u32 entry;
			u32 pos;
			const char* op;
		};

		std::vector<site_delta> deltas;
		usz watched = 0;

		{
			std::lock_guard lock(s_float_mutex);
			watched = s_float_sites.size();

			for (float_site& site : s_float_sites)
			{
				const u64 now = atomic_storage<u64>::load(site.count);

				if (now != site.reported)
				{
					deltas.push_back({now - site.reported, now, key_of(site.hash), site.entry, site.pos, site.op});
					site.reported = now;
				}
			}
		}

		if (!s_float_check.load())
		{
			return;
		}

		const char* const window = last ? "in the game" : "in the last 30 s";

		if (deltas.empty())
		{
			ps5::log::info("FLOATCHK", "m36: no infinity or NaN from an Approximate or Inaccurate float instruction %s (%zu instruction(s) watched)", window, watched);
			return;
		}

		// By program
		std::unordered_map<u64, std::pair<u64, u32>> by_program; // key -> (results, instructions)
		u64 all = 0;

		for (const site_delta& d : deltas)
		{
			auto& p = by_program[d.key];
			p.first += d.delta;
			p.second++;
			all += d.delta;
		}

		s_float_total += all;

		std::vector<std::pair<u64, std::pair<u64, u32>>> programs(by_program.begin(), by_program.end());
		std::sort(programs.begin(), programs.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
		std::sort(deltas.begin(), deltas.end(), [](const site_delta& a, const site_delta& b) { return a.delta > b.delta; });

		ps5::log::info("FLOATCHK", "m36: %llu result(s) with an infinity or a NaN %s, from %zu instruction(s) in %zu program(s) (%zu watched; %llu in all so far)",
			static_cast<unsigned long long>(all), window, deltas.size(), programs.size(), watched, static_cast<unsigned long long>(s_float_total));

		for (usz i = 0; i < programs.size() && i < 12; i++)
		{
			ps5::log::info("FLOATCHK", "  program %s: %llu result(s), %u instruction(s)", program_text(programs[i].first).c_str(),
				static_cast<unsigned long long>(programs[i].second.first), programs[i].second.second);
		}

		for (usz i = 0; i < deltas.size() && i < 16; i++)
		{
			ps5::log::info("FLOATCHK", "  %s at 0x%05x (program %s, entry 0x%05x): %llu (%llu so far)", deltas[i].op, deltas[i].pos, key_text(deltas[i].key).c_str(),
				deltas[i].entry, static_cast<unsigned long long>(deltas[i].delta), static_cast<unsigned long long>(deltas[i].total));
		}
	}
}

bool ps5_spu_float_check()
{
	return s_float_check.load(std::memory_order_relaxed);
}

u64* ps5_spu_float_slot(u64 hash_start, u32 entry, u32 pos, const char* op)
{
	std::lock_guard lock(s_float_mutex);

	if (s_float_sites.size() >= (usz{1} << 21))
	{
		return nullptr;
	}

	float_site& site = s_float_sites.emplace_back();
	site.hash = hash_start;
	site.entry = entry;
	site.pos = pos;
	site.op = op;
	return &site.count;
}
