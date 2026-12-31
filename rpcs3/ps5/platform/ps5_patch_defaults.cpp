// RPCS3-PS5: the patch database the title ships and the patches that are on by default (see ps5_patch_defaults.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_patch_defaults.h"
#include "ps5_patch_rows.h"

#include "ps5_sessionlog.h"
#include "ps5/platform/ps5_toast.h"
#include "ps5/platform/ps5_rpcs3_db_fetch.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/filesystem/ps5_title_files.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/launcher/ps5_launcher_framegen.h"
#ifdef HAVE_VULKAN
#include "ps5/video/ps5_framegen.h"
#endif

#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"
#include "Utilities/bin_patch.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <iterator>
#include <mutex>
#include <set>
#include <utility>
#include <sys/stat.h>

namespace
{
	std::mutex s_mutex;
	ps5::patchdefaults::plan s_plan;

	// What the last boot did, for the logs and the session report.
	struct boot_state
	{
		std::string serial;                  // the game the list was read for
		std::string logged;                  // what was last logged for it (a line is not repeated for the four files one boot loads)
		ps5::patchdefaults::list loaded;     // the list's rows for that game and for every game (PS5SX3's own merged in, with its required marks)
		std::vector<ps5::patchdefaults::row> usable; // ... the ones the plan lets be on (TB9: with the recommended patches off, the required ones)
		std::vector<ps5::patchdefaults::row> pairable; // the frame-rate ones of `loaded`, whose pairing is set when the patch is applied
		size_t from_list = 0;                // rows put into the patch configuration
		size_t left_out = 0;                 // rows left out because the person chose a setting their pairing contradicts
		bool list_there = false;
		std::set<std::string> applied;       // the frame-rate patches whose pairing is in pairing_words (hash and name)
		std::string pairing_words;           // "Unlock FPS (Vblank Rate 60 -> 120)", for the session report
		size_t shipped_added = 0;            // patches the shipped database added
		size_t shipped_duplicates = 0;       // ... repeated what the person's own files hold (not logged one by one)
		size_t shipped_replaced = 0;         // ... replaced an older patch of the person's own files
		size_t downloaded_duplicates = 0;    // PS5SX3 TB21: the same for the downloaded database (ps5_rpcs3_db_fetch.h)
		size_t downloaded_replaced = 0;
		long long shipped_ms = -1;
		bool shipped_loaded = false;
		size_t own_rows = 0;                 // rows of PS5SX3's own list (ps5sx3_patch_defaults.tsv) for the game
		size_t required_kept = 0;            // TB9: the game's own required rows put in with the recommended patches off (the session report says so)
		std::set<std::string> required_said; // TB9: the required patches whose "applied with the recommended patches off" line was logged
		bool version_said = false;           // TB9: the line that the version that runs has none of the game's own required patches was logged
		size_t required_applied = 0;         // TB13: the patches the game needs to run that were applied (its own and an SPU program's for every game)
		size_t required_at_exec = 0;         // ... their count when the last executable had loaded (ps5_patch_exec_loaded)
		bool missing_said = false;           // TB13: the person was told that the version that runs got none of the patches it needs
		std::vector<ps5::patchdefaults::row> borrowable; // TB19.4: the frame-rate rows of every game (both lists), for a disc of the same executable
		bool person_read = false;            // TB19.4: the person's patch_config.yml was read for ...
		std::set<std::string> person_off;    // ... the patches (hash and name) it turns off for this game (an entry the engine never sees for a borrowed one)
		std::set<std::string> borrowed;      // TB19.4: the frame-rate patches borrowed this boot (hash and name)
		std::set<std::string> savestate_said; // TB22: the required patches applied to a game booted from a savestate that were logged
	} s_boot;

	// PS5SX3 TB22: what the executable that loads on this thread gets (ps5_patch_load_from_savestate, set by PPUModule.cpp around its apply() calls;
	// ps5_patch_rows.h, patches_at_load). A thread's own: ppu_precompile loads other executables on its worker while the game boots.
	thread_local ps5::patchdefaults::load_patches t_load = ps5::patchdefaults::load_patches::all;

	// PS5SX3 (AI-assisted): what loads on this thread is only compiled ahead (ps5_patch_load_virtual).
	thread_local bool t_virtual = false;

	// PS5SX3 TB8: the patches applied since take_applied() was last called (the session log's "[PATCHES] applied:" line).
	std::vector<ps5::patchdefaults::applied_patch> s_applied;

	// PS5SX3: why the title's own patches could not be read at the last boot, "" when they were (the session report; apart from s_boot, which starts anew
	// when the list is read).
	std::string s_unreadable;

	// PS5SX3 (AI-assisted): the title's patch database cannot be read, so the game starts without any patch of the title's (60 fps ones, and the ones a game
	// needs). 1.0 told nobody: 54 reports from 30 consoles. Two consoles' copies of PS5SX3 lack files. The other 28 have PS5SX3 on a USB drive or in another
	// folder than /data/homebrew, and the settings per game were gone too, mostly for that run only. What takes the files away is not known: the log says at
	// each start what is still there and the error of what is not. `kept`: the game gets what the launcher kept of it (ps5_title_files.h); else the person is
	// told, once a run.
	std::string say_unreadable(const std::string& path, bool kept)
	{
		const auto error_of = [](const std::string& p)
		{
			struct stat st = {};
			return ::stat(p.c_str(), &st) == 0 ? 0 : errno;
		};
		const auto words = [](int error) -> std::string
		{
			return error ? fmt::format("%s (errno %d)", std::strerror(error), error) : "there";
		};

		const std::string dir = ps5::paths::executable_dir();
		const int patches = error_of(path), program = error_of(dir + "eboot.bin");
		const std::string why = words(patches);
		ps5::log::warning("PAT", "the title's own patches cannot be read, the game starts %s: %s: %s; %sgame_configs: %s; %seboot.bin: %s; %s: %s",
			kept ? "with the ones kept in memory" : "without them", path.c_str(), why.c_str(), dir.c_str(), words(error_of(dir + "game_configs")).c_str(), dir.c_str(),
			words(program).c_str(), dir.c_str(), words(error_of(dir)).c_str());

		static std::atomic<bool> s_told = false;

		if (!kept && !s_told.exchange(true))
		{
			const bool incomplete = patches == ENOENT && !program; // PS5SX3's program is there and the file is not: not all of its folder was copied
			ps5::toast::rich_toast t;
			t.message = incomplete ? "PS5SX3's game patches are missing" : "PS5SX3 cannot read its own files";
			t.sub_message = incomplete ? "Games may freeze or stay at 30 fps. Copy PS5SX3's whole folder to the console again." :
				"Games may freeze or stay at 30 fps. Close PS5SX3 and start it again.";
			ps5::toast::post(std::move(t));
		}

		return why + (kept ? ", the ones kept in memory are used" : "");
	}

	size_t count_patches(const patch_engine::patch_map& map)
	{
		size_t n = 0;

		for (const auto& [hash, container] : map)
		{
			n += container.patch_info_map.size();
		}

		return n;
	}

	// RPCS3's setting "Video/Vblank Rate" (the sections a pairing may name are Video and Core, the keys the policy's `fps: settings` lists).
	cfg::_base* find_setting(const std::string& section, const std::string& key, cfg_root& root = g_cfg)
	{
		cfg::node* node = section == "Video" ? static_cast<cfg::node*>(&root.video) : section == "Core" ? static_cast<cfg::node*>(&root.core) : nullptr;

		if (!node)
		{
			return nullptr;
		}

		for (cfg::_base* child : node->get_nodes())
		{
			if (child->get_name() == key)
			{
				return child;
			}
		}

		return nullptr;
	}

	// PS5SX3's own patches that are on by default (game_patches/ps5sx3_patch_defaults.tsv, the patches of ps5sx3_patches.yml): the rows of a game
	// and the rows for every game, as parse() keeps them. They go after the database list's rows.
	std::vector<ps5::patchdefaults::row> own_rows_for(const std::string& serial)
	{
		const fs::file file = ps5::titlefiles::open(ps5::patchdefaults::own_list_file());

		if (!file || file.size() > (1u << 20))
		{
			return {};
		}

		return ps5::patchdefaults::parse(file.to_string(), serial).rows;
	}

	ps5::patchdefaults::game_patches read_list_for(const std::string& serial)
	{
		ps5::patchdefaults::game_patches out;
		const fs::file file = ps5::titlefiles::open(ps5::patchdefaults::list_file());

		if (!file || file.size() > (16u << 20))
		{
			return out;
		}

		ps5::patchdefaults::list found = ps5::patchdefaults::parse(file.to_string(), serial);
		out.list_there = true;
		out.database = found.database;
		ps5::patchdefaults::merge_own(found.rows, own_rows_for(serial));

		for (auto& r : found.rows)
		{
			if (r.serial == serial)
			{
				out.rows.push_back(std::move(r));
			}
		}

		return out;
	}
}

namespace ps5::patchdefaults
{
	std::string shipped_dir()
	{
		return ps5::paths::executable_dir() + "game_patches/";
	}

	std::string patch_file()
	{
		return shipped_dir() + "patch.yml";
	}

	std::string list_file()
	{
		return shipped_dir() + "patch_defaults.tsv";
	}

	std::string own_patch_file()
	{
		return shipped_dir() + "ps5sx3_patches.yml";
	}

	std::string own_list_file()
	{
		return shipped_dir() + "ps5sx3_patch_defaults.tsv";
	}

	void set_plan(const plan& p)
	{
		std::lock_guard lock(s_mutex);
		s_plan = p;
		s_boot = boot_state{}; // a new game: nothing is known about it yet
		s_unreadable.clear();
	}

	plan current_plan()
	{
		std::lock_guard lock(s_mutex);
		return s_plan;
	}

	game_patches patches_for(const std::string& serial)
	{
		return read_list_for(serial);
	}

	std::vector<pairing_note> pairings_of(const std::vector<row>& game_rows, const std::string& app_version)
	{
		std::vector<pairing_note> out;

		for (const row& r : game_rows)
		{
			if (!r.frame_rate() || r.pairing.empty() || (r.version != app_version && r.version != "All"))
			{
				continue;
			}

			const bool seen = std::any_of(out.begin(), out.end(), [&](const pairing_note& n)
			{
				return n.patch == r.name && n.version == r.version;
			});

			if (!seen)
			{
				out.push_back({r.name, r.version, r.pairing});
			}
		}

		return out;
	}

	std::string setting_value(const std::string& path)
	{
		const size_t slash = path.find('/');

		if (slash == std::string::npos)
		{
			return {};
		}

		cfg::_base* s = find_setting(path.substr(0, slash), path.substr(slash + 1));
		return s ? s->to_string() : std::string{};
	}

	std::string setting_default(const std::string& path)
	{
		const size_t slash = path.find('/');

		if (slash == std::string::npos)
		{
			return {};
		}

		cfg::_base* s = find_setting(path.substr(0, slash), path.substr(slash + 1));
		return s ? s->def_to_string() : std::string{};
	}

	std::string session_text()
	{
		std::lock_guard lock(s_mutex);
		const std::string unreadable = s_unreadable.empty() ? "" : "; the title's own patches cannot be read: " + s_unreadable;

		if (!s_plan.on)
		{
			// TB9: and, for a game with required rows of its own, the required rows that stay on (the "[PATCHES] applied:" lines say which ran).
			return "recommended patches off (" + s_plan.words + ")" + (s_boot.required_kept ? "; required patches on: " + std::to_string(s_boot.required_kept) +
				" row(s) for " + s_boot.serial + ", " + std::to_string(s_boot.usable.size() - s_boot.required_kept) + " for every game" : std::string()) +
				(s_boot.pairing_words.empty() ? "" : "; frame-rate pairing: " + s_boot.pairing_words) + unreadable;
		}

		std::string text = "recommended patches on: " + std::to_string(s_boot.from_list) + " row(s) for " + (s_boot.serial.empty() ? "no game yet" : s_boot.serial);

		if (!s_plan.frame_rate)
		{
			text += ", frame-rate patches off (" + s_plan.words + ")";
		}

		if (!s_boot.loaded.database.empty())
		{
			text += ", patch database " + short_sha(s_boot.loaded.database);
		}

		if (!s_boot.pairing_words.empty())
		{
			text += "; frame-rate pairing: " + s_boot.pairing_words;
		}

		if (s_boot.shipped_loaded)
		{
			text += "; shipped database: " + std::to_string(s_boot.shipped_added) + " patch(es) added in " + std::to_string(s_boot.shipped_ms) + " ms";
		}

		return text + unreadable;
	}

	std::vector<applied_patch> take_applied()
	{
		std::lock_guard lock(s_mutex);
		return std::exchange(s_applied, {});
	}

	std::string applied_json(const std::vector<applied_patch>& list)
	{
		std::string out = "[";

		for (const applied_patch& p : list)
		{
			using ps5::sessionlog::quote;
			out += (out.size() > 1 ? "," : "") + std::string("{\"name\":") + quote(p.description) + ",\"hash\":" + quote(p.hash) + ",\"patch_version\":" + quote(p.patch_version) +
				",\"recommended\":" + (p.recommended ? "true" : "false") + (p.required ? ",\"required\":true" : "") + "}";
		}

		return out + "]";
	}

	bool required_now(const std::string& hash, const std::string& description)
	{
		std::lock_guard lock(s_mutex);
		const row* r = s_boot.list_there ? find_row(s_boot.loaded.rows, hash, description, Emu.GetTitleID(), Emu.GetAppVersion()) : nullptr;
		return r && r->required;
	}
}

// ---- what Utilities/bin_patch.cpp calls (declared there under RPCS3_PLATFORM_PS5, as PPUModule.cpp declares ps5_savestate_patches()) ----

void ps5_patch_defaults_fill(patch_engine::patch_map& config_map);
void ps5_append_shipped_patches(patch_engine::patch_map& map);
bool ps5_shipped_patch_quiet(const std::string& path, bool replaced);
void ps5_patch_applied(const std::string& hash, const std::string& description, const std::string& patch_version);
void ps5_patch_exec_loaded(u32 spu_images);
bool ps5_patch_borrow(const std::string& hash, const std::string& description);
void ps5_patch_load_from_savestate(bool from_savestate, bool savestate_patches);
bool ps5_patch_load_virtual(bool virtual_load);
bool ps5_patch_load_skips(const std::string& hash, const std::string& description);
void ps5_patch_in_savestate(const std::string& hash, const patch_engine::patch_info& patch, const std::function<const u8*(u32, u32)>& at);
std::vector<std::string> ps5_patch_code_lines(const patch_engine::patch_info& patch, const std::function<const u8*(u32, u32)>& at, std::vector<u32>& said);

// PS5SX3 TB22: PPUModule.cpp, around the apply() calls of an executable that loads (and of the SPU programs inside it): from a savestate without
// ps5.yml "Savestate Patches" only the rows the game needs to run go in (ps5_patch_rows.h, patches_at_load); called with false, false after.
void ps5_patch_load_from_savestate(bool from_savestate, bool savestate_patches)
{
	t_load = ps5::patchdefaults::patches_at_load(from_savestate, savestate_patches);
}

// PS5SX3 (AI-assisted): PPUModule.cpp, while a program, a module or an overlay loads: at a game's first start ppu_precompile loads the other ones of its
// folders to compile them ahead, patched as they will run. None of these patches goes into the game that runs meanwhile (ps5_patch_applied).
bool ps5_patch_load_virtual(bool virtual_load)
{
	return std::exchange(t_virtual, virtual_load);
}

// apply(): whether a patch that is on stays out of the executable that loads on this thread (a savestate's: not one of the required rows).
bool ps5_patch_load_skips(const std::string& hash, const std::string& description)
{
	if (t_load == ps5::patchdefaults::load_patches::all)
	{
		return false;
	}

	std::lock_guard lock(s_mutex);
	const ps5::patchdefaults::row* listed = s_boot.list_there ? ps5::patchdefaults::find_row(s_boot.usable, hash, description, Emu.GetTitleID(),
		Emu.GetAppVersion()) : nullptr;
	return !ps5::patchdefaults::applies_at_load(t_load, listed);
}

// PS5SX3 (AI-assisted): apply(), for a patch that is on and stays out of a savestate's executable (above); `at` reads the game's memory as it was saved.
// One that the game was saved with is in it and counts as applied: a frame-rate patch needs its settings as at any other start, and RPCS3 reads the
// game's configuration anew at this one too. 1.0 left them out: GTA V and Deadpool went on at 30 fps or less, with Vblank Rate 60, once a state was saved
// or loaded (saving one starts the game again from it). Runs that kept 120 had it in the game's file, where a Save of the in-game menu had put it.
void ps5_patch_in_savestate(const std::string& hash, const patch_engine::patch_info& patch, const std::function<const u8*(u32, u32)>& at)
{
	if (!ps5::patchdefaults::in_memory(patch, at))
	{
		return; // saved without it (or it cannot be told: ps5_patch_rows.h)
	}

	{
		std::lock_guard lock(s_mutex);

		// The start this one goes on from set them, and they are gone with its configuration.
		if (s_boot.applied.contains(hash + "\n" + patch.description))
		{
			s_boot.applied.clear();
			s_boot.pairing_words.clear();
		}
	}

	ps5::log::info("PAT", "booted from a savestate: its memory has the patch \"%s\"", patch.description.c_str());
	ps5_patch_applied(hash, patch.description, patch.patch_version);
}

// PS5SX3 (AI-assisted): apply(), before it writes the patches of a program: its code at the places they change (ps5_patch_rows.h, code_lines).
std::vector<std::string> ps5_patch_code_lines(const patch_engine::patch_info& patch, const std::function<const u8*(u32, u32)>& at, std::vector<u32>& said)
{
	return ps5::patchdefaults::code_lines(patch, at, said);
}

// load_config(): the list's patches for the running game, put in before the person's own patch_config.yml is read over them. PS5SX3 TB9: with the
// recommended patches off, the rows the game needs to run (plan::required), which the person's file can still turn off one by one.
void ps5_patch_defaults_fill(patch_engine::patch_map& config_map)
{
	std::lock_guard lock(s_mutex);
	const std::string serial = Emu.GetTitleID();

	if ((!s_plan.on && !s_plan.required) || serial.empty())
	{
		if (!s_plan.on && s_boot.logged != "off")
		{
			s_boot.logged = "off";
			ps5::log::info("PAT", "recommended patches: off (%s)", s_plan.words.c_str());
		}

		return;
	}

	if (s_boot.serial != serial)
	{
		s_boot = boot_state{};
		s_boot.serial = serial;
		const std::string path = ps5::patchdefaults::list_file();
		const fs::file file = ps5::titlefiles::open(path);

		if (file && file.size() <= (16u << 20))
		{
			s_boot.loaded = ps5::patchdefaults::parse(file.to_string(), serial);
			s_boot.list_there = true;

			// PS5SX3's own patches that are on by default, after the database's (the list's counts stay the database list's own); TB9: a row of
			// it for one of the database's patches marks that row required.
			const std::vector<ps5::patchdefaults::row> own = own_rows_for(serial);
			s_boot.own_rows = own.size();
			ps5::patchdefaults::merge_own(s_boot.loaded.rows, own);
			// config/no-fps-defaults.txt: the frame-rate patches and their settings are one thing, both are left out. TB9: with the recommended
			// patches off only the required rows go in (never a frame-rate row). PS5SX3: one that the person's own switch turns on still brings its
			// settings (ps5_patch_applied), so the rows with a pairing are the list's, whatever the plan says.
			s_boot.usable = ps5::patchdefaults::plan_rows(s_boot.loaded.rows, s_plan.on, s_plan.frame_rate, s_plan.required);
			s_boot.pairable = ps5::patchdefaults::pairable_rows(s_boot.loaded.rows);

			// TB19.4: every game's frame-rate rows, for a disc of the same executable the database does not list (ps5_patch_borrow).
			if (s_plan.on && s_plan.frame_rate)
			{
				std::vector<ps5::patchdefaults::row> all = ps5::patchdefaults::parse(file.to_string()).rows;
				const std::vector<ps5::patchdefaults::row> own_all = own_rows_for("");
				all.insert(all.end(), own_all.begin(), own_all.end());

				for (ps5::patchdefaults::row& r : all)
				{
					if (r.frame_rate() && r.serial != "All")
					{
						s_boot.borrowable.push_back(std::move(r));
					}
				}
			}
		}
	}

	if (!s_boot.list_there)
	{
		if (s_boot.logged != "nolist")
		{
			s_boot.logged = "nolist";

			if (s_plan.on)
			{
				ps5::log::info("PAT", "recommended patches: on for %s, but the title has no %s: none", serial.c_str(), ps5::patchdefaults::list_file().c_str());
			}
			else
			{
				ps5::log::info("PAT", "recommended patches: off (%s)", s_plan.words.c_str());
			}
		}

		return;
	}

	std::vector<const ps5::patchdefaults::row*> left_out;
	s_boot.from_list = ps5::patchdefaults::fill(config_map, s_boot.usable, s_plan.chosen, &left_out);
	s_boot.left_out = left_out.size();

	if (!s_plan.on)
	{
		// TB9: the same line as before for a game without required rows of its own (the ones for every game are SPU programs' patches, which apply
		// only to the game whose programs they are), and for one with some, which stay on: its reports with the switch off then say what it still got.
		if (s_boot.logged != "off")
		{
			s_boot.logged = "off";
			const ps5::patchdefaults::summary sum = ps5::patchdefaults::summarize(s_boot.usable, serial);
			s_boot.required_kept = sum.rows;

			if (!sum.rows)
			{
				ps5::log::info("PAT", "recommended patches: off (%s)", s_plan.words.c_str());
			}
			else
			{
				ps5::log::info("PAT", "recommended patches: off (%s); required patches stay on: %zu row(s) for %s (%s), %zu for every game (only your own switch for "
					"one in patch_config.yml turns it off)", s_plan.words.c_str(), sum.rows, serial.c_str(), fmt::merge(sum.names, ", ").c_str(), s_boot.usable.size() - sum.rows);
			}
		}

		return;
	}

	if (s_boot.logged != "on")
	{
		s_boot.logged = "on";
		const ps5::patchdefaults::summary sum = ps5::patchdefaults::summarize(s_boot.usable, serial);
		std::vector<std::string> shown = sum.fps_names; // the frame-rate patches first
		shown.insert(shown.end(), sum.names.begin(), sum.names.end());
		std::string names;

		for (size_t i = 0; i < shown.size() && i < 12; i++)
		{
			names += (names.empty() ? "" : ", ") + shown[i];
		}

		ps5::log::info("PAT", "recommended patches: %zu row(s) for %s (%zu patch(es): %s%s), %zu for every game; the list was made from patch database %s",
			sum.rows, serial.c_str(), shown.size(), names.empty() ? "none" : names.c_str(), shown.size() > 12 ? ", ..." : "",
			s_boot.usable.size() - sum.rows, s_boot.loaded.database.empty() ? "(unknown)" : ps5::patchdefaults::short_sha(s_boot.loaded.database).c_str());

		for (const ps5::patchdefaults::row* r : left_out)
		{
			std::string why;

			for (const ps5::patchdefaults::setting& s : r->pairing)
			{
				const auto it = s_plan.chosen.find(s.path());

				if (it != s_plan.chosen.end() && it->second != s.value)
				{
					why += (why.empty() ? "" : ", ") + s.key + " " + s.value + " (you chose, or the game requires, " + it->second + ")";
				}
			}

			ps5::log::info("PAT", "recommended patch \"%s\" (%s) stays off: it needs %s, and a patch is not run without its settings", r->name.c_str(), r->version.c_str(), why.c_str());
		}

		if (s_boot.loaded.declared && s_boot.loaded.declared != s_boot.loaded.total)
		{
			ps5::log::warning("PAT", "recommended patches: the list says %zu rows and holds %zu", s_boot.loaded.declared, s_boot.loaded.total);
		}

		if (s_boot.loaded.bad)
		{
			ps5::log::warning("PAT", "recommended patches: %zu line(s) of the list are not rows and were skipped", s_boot.loaded.bad);
		}
	}
}

// apply(): a patch was applied. A frame-rate patch of the list brings its settings, each time a program with it is loaded to run: RPCS3 reads the
// configuration anew before every one (a program the game starts, Restart Game), so they are the game's own again by then. PS5SX3 TB8: every patch
// is kept for the session log's "[PATCHES] applied:" line (take_applied).
//
// PS5SX3 (AI-assisted): up to 1.0 they were set once for a start from the shelf, and a program that was only compiled ahead used that up. Resistance:
// Fall of Man's campaign, a program of its own, then ran its "Unlock FPS" with Vblank Rate 60, as every game with such a patch did after Restart Game:
// at 30 fps in 66 of 67 such boots of 1.0's reports (58 consoles).
void ps5_patch_applied(const std::string& hash, const std::string& description, const std::string& patch_version)
{
	if (t_virtual)
	{
		return; // (its patches count when it is loaded to run)
	}

	std::lock_guard lock(s_mutex);
	const std::string serial = Emu.GetTitleID();
	const std::string version = Emu.GetAppVersion(); // (the executable's that is loading: an update's, and again after a game starts another one)
	// The row the plan put in for it: one of the recommended patches, or with them off one the game needs to run.
	const ps5::patchdefaults::row* listed = s_boot.list_there ? ps5::patchdefaults::find_row(s_boot.usable, hash, description, serial, version) : nullptr;

	if (s_applied.size() < 1000)
	{
		s_applied.push_back({hash, description, patch_version, s_plan.on && listed, listed && listed->required});
	}

#ifdef HAVE_VULKAN
	// TB13.2: a frame-rate patch makes the game run at 60 (or more): frame generation's Auto (on at a display below 100 Hz) would hold it at 30, and
	// a patch's fixed 1/60 s step then runs the game at half speed (Splatterhouse). Off for the run (ps5/launcher/ps5_launcher_framegen.h).
	if (ps5::launcher::frame_rate_patch(listed ? std::string_view(listed->kind) : std::string_view(), description) && ps5::framegen::auto_off_for_run())
	{
		ps5::log::info("FRAMEGEN", "Auto: frame generation off for this run: the frame-rate patch \"%s\" was applied (%s %s): the game runs at 60 fps or more "
			"with it, where frame generation on a display under 100 Hz would hold it at 30 (half speed for a game that counts its time in frames)",
			description.c_str(), serial.c_str(), version.c_str());
	}
#endif

	if (listed && listed->required)
	{
		s_boot.required_applied++;

		// TB22: said once per boot and patch for a game booted from a savestate (ps5_patch_load_skips let only the required rows in).
		if (t_load == ps5::patchdefaults::load_patches::required && s_boot.savestate_said.insert(hash + "\n" + description).second)
		{
			ps5::log::info("PAT", "booted from a savestate: required patch \"%s\" applied (%s %s); without ps5.yml Savestate Patches only the patches "
				"the game needs to run go into a savestate's memory (one made before they shipped, or with them off, has none of them)",
				description.c_str(), serial.c_str(), version.c_str());
		}

		// TB9: said once per boot and patch, so that a report of a run with the game's switch off shows what it still got.
		if (!s_plan.on && s_boot.required_said.insert(hash + "\n" + description).second)
		{
			ps5::log::info("PAT", "required patch \"%s\" applied (%s %s) with the recommended patches off (%s): the game does not run without it", description.c_str(),
				serial.c_str(), version.c_str(), s_plan.words.c_str());
		}

		// A required patch for every game (an SPU program's) was applied, and the game's own required patches are for other versions than this
		// one: God of War: Ascension's discs at 01.00, whose executables have no Disable MLAA in RPCS3's database, only the SPU programs' one.
		// The game's update has them: said once a boot (the version is the executable's that loads, so an update booted instead says nothing).
		const std::vector<std::string> versions = ps5::patchdefaults::required_versions(s_boot.loaded.rows, serial);

		if (!s_boot.version_said && !versions.empty() && std::find(versions.begin(), versions.end(), version) == versions.end() &&
			std::find(versions.begin(), versions.end(), "All") == versions.end())
		{
			s_boot.version_said = true;
			ps5::log::warning("PAT", "%s %s: this version has none of the game's own required patches (they are for %s; RPCS3's patch database has none for "
				"this executable): it may hang; the game's update has them", serial.c_str(), version.c_str(), fmt::merge(versions, ", ").c_str());

			// PS5SX3 TB22: and on the screen, not only in the log (ps5_patch_rows.h, old_version_note: God of War: Ascension 01.00-01.11, where its
			// eviction guard is not). post() only queues, so it is fine under the lock.
			const ps5::patchdefaults::version_note note = ps5::patchdefaults::old_version_note(Emu.GetTitle(), version, versions);

			if (!note.message.empty())
			{
				ps5::toast::rich_toast t;
				t.message = note.message;
				t.sub_message = note.sub_message;
				ps5::toast::post(std::move(t));
				ps5::log::info("PAT", "told the player: \"%s\" / \"%s\"", note.message.c_str(), note.sub_message.c_str());
			}
		}
	}

	if (!s_boot.list_there || s_boot.pairable.empty())
	{
		return;
	}

	const ps5::patchdefaults::row* r = ps5::patchdefaults::find_row(s_boot.pairable, hash, description, serial, version);

	if (!r)
	{
		return;
	}

	// PS5SX3 (AI-assisted): with the recommended settings (or the frame-rate patches) off, only the person's own switch put the patch in. Without its
	// settings it does nothing: 1.0's reports have 36 such sessions on 11 consoles with Vblank Rate 60, most of them at 30 fps. The settings are the
	// person's own too, then: a value that is not RPCS3's default stays.
	const bool own_choice = !s_plan.on || !s_plan.frame_rate;
	std::string words;

	for (const ps5::patchdefaults::setting& s : r->pairing)
	{
		cfg::_base* node = find_setting(s.section, s.key);

		if (!node)
		{
			ps5::log::warning("PAT", "frame-rate patch \"%s\": RPCS3 has no setting %s (the patch is applied without it)", description.c_str(), s.path().c_str());
			continue;
		}

		const std::string before = node->to_string();
		std::string line = s.key + " ";

		if (const auto chosen = s_plan.chosen.find(s.path()); chosen != s_plan.chosen.end())
		{
			// What the person chose in the options sheet wins over the pairing.
			line += before + " (kept: you chose, or the game requires, " + chosen->second + ")";
		}
		else if (before == s.value)
		{
			line += s.value + " (as before)";
		}
		else if (own_choice && before != node->def_to_string())
		{
			line += before + " (kept: the game's own, the recommended settings are off)";
		}
		else if (!node->from_string(s.value) || node->to_string() != s.value)
		{
			node->from_string(before);
			line += before + " (could not be set to " + s.value + ")";
			ps5::log::warning("PAT", "frame-rate patch \"%s\": %s could not be set to %s", description.c_str(), s.path().c_str(), s.value.c_str());
		}
		else
		{
			line += before + " -> " + s.value;

			// PS5SX3 (AI-assisted): the in-game menu compares with g_backup_cfg, what the game started with, and this is part of it. Without it the
			// menu's Discard took the patch's setting away (Vblank Rate 60 again: 30 fps until the game's next start), and its Save wrote it into the
			// game's file as the person's own change, where it stays when the patch is turned off (57 of 77 reports of 1.0 with such a save).
			if (cfg::_base* start = find_setting(s.section, s.key, g_backup_cfg))
			{
				start->from_string(s.value);
			}
		}

		words += (words.empty() ? "" : "; ") + line;
	}

	if (s_boot.applied.insert(hash + "\n" + description).second)
	{
		s_boot.pairing_words += (s_boot.pairing_words.empty() ? "" : " | ") + description + " (" + words + ")";
	}

	ps5::log::info("PAT", "frame-rate patch \"%s\" applied (%s %s): settings %s", description.c_str(), serial.c_str(), version.c_str(), words.c_str());
}

// PS5SX3 TB19.4: apply(), for a patch of the running executable whose entry does not list the game at all (no title of it names the serial, nor
// "All"): whether to run it anyway, because the list turns that patch on for another disc of the very same executable (ps5_patch_rows.h,
// borrow_row). Only frame-rate patches, only with the recommended patches and their frame-rate part on, and never when the person's own
// patch_config.yml turns the patch off for this game. The row is added to the boot's rows under this game's serial and version, so the pairing
// is set when the engine applies it (ps5_patch_applied), as for a row of its own.
bool ps5_patch_borrow(const std::string& hash, const std::string& description)
{
	std::lock_guard lock(s_mutex);

	if (!s_plan.on || !s_plan.frame_rate || !s_boot.list_there || s_boot.borrowable.empty())
	{
		return false;
	}

	const std::string serial = Emu.GetTitleID();
	const std::string version = Emu.GetAppVersion();

	if (serial.empty() || serial != s_boot.serial)
	{
		return false;
	}

	const ps5::patchdefaults::row* from = ps5::patchdefaults::borrow_row(s_boot.borrowable, hash, description, version, s_plan.chosen);

	if (!from)
	{
		return false;
	}

	if (!s_boot.person_read)
	{
		// The engine reads the person's file only for the serials a patch's entry lists: an entry of theirs for this game is read here.
		s_boot.person_read = true;
		const std::string path = patch_engine::get_patch_config_path();

		if (fs::file f{path}; f && f.size() <= (16u << 20))
		{
			const auto [root, error] = yaml_load(f.to_string());

			if (error.empty() && root.IsMap())
			{
				for (const auto by_hash : root)
				{
					for (const auto by_name : by_hash.second)
					{
						for (const auto by_title : by_name.second)
						{
							const YAML::Node versions = by_title.second.IsMap() ? by_title.second[serial] : YAML::Node();

							if (!versions || !versions.IsMap())
							{
								continue;
							}

							for (const auto by_version : versions)
							{
								const YAML::Node v = by_version.second;
								const bool on = v.IsMap() ? (v[patch_key::enabled] ? v[patch_key::enabled].as<bool>(false) : false) : v.as<bool>(false);

								if (!on)
								{
									s_boot.person_off.insert(by_hash.first.Scalar() + "\n" + by_name.first.Scalar());
								}
							}
						}
					}
				}
			}
		}
	}

	const std::string key = hash + "\n" + description;

	if (s_boot.person_off.count(key))
	{
		if (s_boot.borrowed.insert(key).second)
		{
			ps5::log::info("PAT", "frame-rate patch \"%s\" (%s) is not borrowed for %s %s: your patch_config.yml turns it off for this game", description.c_str(),
				hash.c_str(), serial.c_str(), version.c_str());
		}

		return false;
	}

	ps5::patchdefaults::row mine = *from;
	mine.serial = serial;
	mine.version = version;

	if (s_boot.borrowed.insert(key).second)
	{
		ps5::log::info("PAT", "frame-rate patch \"%s\" borrowed for %s %s from the list's row for %s %s (%s): the same executable (%s); RPCS3's patch database "
			"lists the patch for other discs only", description.c_str(), serial.c_str(), version.c_str(), from->serial.c_str(), from->version.c_str(),
			from->title.c_str(), hash.c_str());
		s_boot.usable.push_back(mine);

		if (!mine.pairing.empty())
		{
			s_boot.pairable.push_back(mine);
		}
	}

	return true;
}

// append_title_patches(): the shipped database, after the person's own files.
void ps5_append_shipped_patches(patch_engine::patch_map& map)
{
	const std::string path = ps5::patchdefaults::patch_file();
	const fs::file database = ps5::titlefiles::open(path);
	const std::string unreadable = database && fs::is_file(path) ? std::string() : say_unreadable(path, !!database);

	{
		std::lock_guard lock(s_mutex);
		s_unreadable = unreadable;

		if (!database)
		{
			return;
		}

		s_boot.shipped_duplicates = 0;
		s_boot.shipped_replaced = 0;
		s_boot.downloaded_duplicates = 0;
		s_boot.downloaded_replaced = 0;
	}

	// PS5SX3 TB21 (AI-assisted): RPCS3's patch database as System Update > Download patches and settings saved it (ps5_rpcs3_db_fetch.h),
	// after the person's own files and before the one the title ships: a newer version of a patch replaces the shipped one (the engine keeps
	// the higher Patch Version, and the earlier file on a tie), the person's files still win, and PS5SX3's own patches, loaded last, win
	// where theirs is higher. Patches only it has are off until the Patches page turns them on (the recommended list is the title's).
	if (const std::string downloaded = ps5::rpcs3db::downloaded_patch_file(); fs::is_file(downloaded))
	{
		const size_t dl_before = count_patches(map);
		const bool dl_ok = patch_engine::load(map, downloaded);
		std::lock_guard lock(s_mutex);
		ps5::log::info("PAT", "downloaded patch database %s: %zu patch(es) added, %zu already in your own patch files (yours are kept), %zu newer than yours (used instead)%s",
			downloaded.c_str(), count_patches(map) - dl_before, s_boot.downloaded_duplicates, s_boot.downloaded_replaced, dl_ok ? "" : "; the file has errors (see RPCS3.log)");
	}

	const size_t before = count_patches(map);
	const auto start = std::chrono::steady_clock::now();
	const bool ok = patch_engine::load(map, path, database.to_string());
	const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
	const size_t after = count_patches(map);

	// PS5SX3's own patches (the ones RPCS3's database does not have, game_patches/ps5sx3_patches.yml), after the database. A few: logged as
	// RPCS3 logs any patch file.
	const std::string own = ps5::patchdefaults::own_patch_file();
	const fs::file own_file = ps5::titlefiles::open(own);
	const bool own_ok = !own_file || patch_engine::load(map, own, own_file.to_string());
	const size_t own_added = count_patches(map) - after;

	std::lock_guard lock(s_mutex);
	s_boot.shipped_loaded = true;
	s_boot.shipped_ms = ms;
	s_boot.shipped_added = after - before;
	ps5::log::info("PAT", "shipped patch database %s: %zu patch(es) added, %zu already in your own patch files (yours are kept), %zu newer than yours (used instead), %lld ms%s",
		path.c_str(), s_boot.shipped_added, s_boot.shipped_duplicates, s_boot.shipped_replaced, ms, ok ? "" : "; the file has errors (see RPCS3.log)");

	if (own_file)
	{
		ps5::log::info("PAT", "PS5SX3's own patches %s: %zu patch(es) added%s", own.c_str(), own_added, own_ok ? "" : "; the file has errors (see RPCS3.log)");
	}
}

// load(): true for the shipped database, which is not logged patch by patch ("A higher or equal patch version already exists" up to 2,218 times).
bool ps5_shipped_patch_quiet(const std::string& path, bool replaced)
{
	// PS5SX3 TB21: the downloaded database too (as many patches as the shipped one), counted apart
	if (path == ps5::rpcs3db::downloaded_patch_file())
	{
		std::lock_guard lock(s_mutex);
		(replaced ? s_boot.downloaded_replaced : s_boot.downloaded_duplicates)++;
		return true;
	}

	if (path != ps5::patchdefaults::patch_file())
	{
		return false;
	}

	std::lock_guard lock(s_mutex);
	(replaced ? s_boot.shipped_replaced : s_boot.shipped_duplicates)++;
	return true;
}

// PS5SX3 TB13: PPUModule.cpp's ppu_load_exec, once the game's executable and the SPU programs inside it are patched (not for ppu_precompile's
// virtual loads). A version of a game with required patches of its own that got none of them, nor an SPU program's one, stops early (God of War:
// Ascension's updates whose MLAA program no patch matches hung in 49 of 61 sessions): the log and a notification say so and name the versions
// that have them, once a boot. An update's EBOOT.BIN that only starts the real executable carries no SPU program and is passed over.
void ps5_patch_exec_loaded(u32 spu_images)
{
	std::vector<std::string> versions;
	std::string serial, version;

	{
		std::lock_guard lock(s_mutex);
		const size_t applied = s_boot.required_applied - s_boot.required_at_exec;
		s_boot.required_at_exec = s_boot.required_applied;

		if (!s_boot.list_there || s_boot.missing_said || (!s_plan.on && !s_plan.required))
		{
			return;
		}

		serial = Emu.GetTitleID();
		version = Emu.GetAppVersion();
		versions = ps5::patchdefaults::missing_required(s_boot.loaded.rows, serial, version, applied, spu_images);

		if (versions.empty())
		{
			return;
		}

		s_boot.missing_said = true;
	}

	const std::string have = fmt::merge(versions, ", ");
	ps5::log::warning("PAT", "%s %s: none of the patches the game needs to run matched this version (they are for %s, and no SPU program's patch "
		"applied): it is likely to stop at its first scenes; the game's latest update (%s) has them", serial.c_str(), version.c_str(), have.c_str(),
		versions.back().c_str());

	ps5::toast::rich_toast t;
	t.message = Emu.GetTitle() + " " + version + ": no patch for this version";
	t.sub_message = "It needs a patch that only " + have + " have, and may stop early. Install the game's update " + versions.back() + ".";
	ps5::toast::post(std::move(t));
}
