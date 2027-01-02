// RPCS3-PS5: the PS5 layer's part of RPCS3's configuration, applied each time RPCS3 settles it.
//
// Emulator::Init() starts every boot from the defaults and config.yml, and Load() then adds the game's own
// configuration, so what the frontend sets once at start-up does not last. Emu/System.cpp's fixup_settings() calls
// ps5_fixup_settings() after each of those steps (RPCS3_PLATFORM_PS5 only), before its own checks:
//
//   defaults -> config.yml -> the console's own defaults -> <root>/config/ps5.yml -> the game's own configuration
//            -> (PS5SX3 TB11) the settings the game needs to run -> (PS5SX3 TB9) the options chosen on the shelf, when that configuration
//            is a file of the game's own -> (PS5SX3 TB18) a Second Frame Limit that is frame generation's hold left out -> (PS5SX3) the vblank
//            rate a version of the game needs -> this build's limits
//
// The console's own defaults (apply_ps5_defaults) are the few settings whose RPCS3 default is wrong for this machine, and they are
// only defaults: ps5.yml, a game's configuration and the launcher's options for a game all come after them.
// ps5.yml is applied at the global step only, so a game's configuration still overrides it; the build's limits
// (no LLVM recompilers unless the build has them, networking off, no firmware) are applied at every step.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_game_audio.h"
#include "ps5/platform/ps5_game_language.h"
#include "ps5/platform/ps5_game_options.h"
#include "ps5/platform/ps5_title_folder_writes.h"
#include "ps5/platform/ps5_title_quirks.h"
#include "ps5/platform/ps5_fifo_get.h"
#include "ps5/platform/ps5_gowa_debug.h"
#include "ps5/launcher/ps5_launcher_framegen.h"
#ifdef LLVM_AVAILABLE
#include "ps5/platform/ps5_llvm_symbols.h"
#endif

#include "Emu/System.h"
#include "Emu/RSX/RSXFIFO.h"
#include "Emu/system_config.h"
#include "Emu/vfs_config.h"
#include "Utilities/File.h"
#include "util/yaml.hpp"

#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

LOG_CHANNEL(sys_log, "SYS");

extern const std::map<std::string_view, int> g_prx_list; // Emu/Cell/lv2/sys_prx.cpp: 0 = LLE by default

#ifdef LLVM_AVAILABLE
namespace ps5::jit
{
	namespace
	{
		bool s_llvm_unusable = false;
		std::string s_llvm_unusable_reason;
	}

	void mark_llvm_unusable(const std::string& reason)
	{
		s_llvm_unusable = true;
		s_llvm_unusable_reason = reason;
	}

	bool llvm_unusable()
	{
		return s_llvm_unusable;
	}
}
#endif

namespace
{
	// Lines for the PS5 log once per process; RPCS3's own log gets them at every boot.
	bool s_told_config = false;
	bool s_told_ppu = false;
	bool s_told_spu = false;
	bool s_told_firmware = false;
	std::string s_told_lle; // the ":lle" libraries the missing firmware turned off, as last said
	bool s_told_renderer = false;
	bool s_told_shader_mode = false;
	bool s_told_network = false;
	bool s_told_gdb = false;

	// PS5SX3 TB8: the games' language (ps5_game_language.h): what the launcher wants, and for the boot under way what the global stage left
	// System: Language at and why, so that its game stage can say what the game reads (a game's own configuration comes between the two).
	std::atomic<int> s_game_language{-1};

	// PS5SX3 TB19: "Multithreaded RSX" (ps5_game_options.h, ps5::mtrsx): what the launcher hands over before a game, read at each boot.
	std::mutex s_mtrsx_mutex;
	bool s_mtrsx_known = false;        // the launcher has said (a boot.txt line before the launcher: not)
	std::optional<bool> s_mtrsx_set;   // the value the global stage sets
	bool s_mtrsx_on = false;
	std::string s_mtrsx_from;
	int s_boot_language = -1;
	const char* s_boot_language_from = "";
	bool s_boot_language_told = true;

	// Game audio output format (ps5_game_audio.h): -1 when not started from the launcher.
	std::atomic<int> s_game_audio{-1};
	bool s_boot_audio_told = true;

	// PS5SX3 TB9: the options chosen on the shelf for the game the launcher started, which has a configuration file of its own
	// (ps5_game_options.h). Set on the launcher's thread before the game boots and read at each boot, which may be on another thread.
	std::mutex s_own_config_mutex;
	std::optional<ps5::gameoptions::over_own_config> s_own_config_options;
	bool s_required_told = false; // PS5SX3 TB11: the PS5 log has said which required settings this launch gets (once a launch)

	// m38 (RPCN): what the network settings say, once per process: whether RPCS3 goes online, and which RPCN account
	// config/rpcn.yml holds (its NPID; whether a password and a token are there, never what they are).
	void tell_network()
	{
		if (std::exchange(s_told_network, true))
		{
			return;
		}

		if (g_cfg.net.net_active.get() != np_internet_status::enabled)
		{
			ps5::log::info("NET", "network: %s (Net: Internet enabled: Connected and PSN status: RPCN in ps5.yml turn RPCN on)",
				fmt::format("%s", g_cfg.net.net_active.get()).c_str());
			return;
		}

		std::string npid;
		bool have_password = false, have_token = false;
		const std::string rpcn_path = ps5::paths::config_dir() + "rpcn.yml";

		if (const fs::file f(rpcn_path); f)
		{
			const std::string text = f.to_string();

			for (usz pos = 0; pos < text.size();)
			{
				const usz end = std::min(text.find('\n', pos), text.size());
				std::string_view line(text.data() + pos, end - pos);
				pos = end + 1;

				const auto value = [&](std::string_view key) -> std::optional<std::string_view>
				{
					if (!line.starts_with(key))
					{
						return std::nullopt;
					}

					std::string_view v = line.substr(key.size());

					while (!v.empty() && (v.front() == ' ' || v.front() == '"'))
					{
						v.remove_prefix(1);
					}

					while (!v.empty() && (v.back() == ' ' || v.back() == '"' || v.back() == '\r'))
					{
						v.remove_suffix(1);
					}

					return v;
				};

				if (const auto v = value("NPID:"))
				{
					npid = std::string(*v);
				}
				else if (const auto v = value("Password:"))
				{
					have_password = !v->empty();
				}
				else if (const auto v = value("Token:"))
				{
					have_token = !v->empty();
				}
			}
		}

		ps5::log::info("NET", "network: Connected, PSN status %s, UPnP %s, DNS %s; RPCN account: %s%s%s",
			fmt::format("%s", g_cfg.net.psn_status.get()).c_str(), g_cfg.net.upnp_enabled ? "on" : "off", g_cfg.net.dns.to_string().c_str(),
			npid.empty() ? "none (config/rpcn.yml: create an account in RPCS3 on a PC and copy its rpcn.yml there)" : npid.c_str(),
			npid.empty() ? "" : (have_password ? ", password set" : ", NO password"),
			npid.empty() ? "" : (have_token ? ", token set" : ", NO token (RPCN's e-mail token)"));
	}

	// The console's own defaults. RPCS3's default shader mode draws with a shader interpreter while a game's shaders compile; the
	// interpreter's own shaders are compiled when the renderer starts, and on the console that took 415 s before the first frame
	// (m3d, GTA IV). The default here is the asynchronous recompiler alone. An interpreter is one line away: "Video: Shader Mode:
	// Async Recompiler with Shader Interpreter" in ps5.yml (and only there, see drop_shader_interpreter).
	void apply_ps5_defaults()
	{
		if (g_cfg.video.shadermode.get() == shader_mode::async_with_interpreter)
		{
			g_cfg.video.shadermode.set(shader_mode::async_recompiler);

			if (!std::exchange(s_told_shader_mode, true))
			{
				ps5::log::info("CFG", "shader mode: Async Recompiler (multi-threaded), not RPCS3's default with the shader interpreter, whose start-up compile took "
					"415 s on the console; \"Video: Shader Mode\" in ps5.yml brings the interpreter back");
			}
		}
	}

	// A shader interpreter is not a choice in Game Settings any more. Of the sessions of 1.0 with one, 131 of 364 ended in a crash or a freeze
	// (171 consoles; on the same console and game 37 %, with the background compile 10 %), the start took up to seven minutes longer, and the game
	// was not smoother. A configuration file of the game's own may still name it (RPCS3's in-game "Save custom configuration?" writes every setting):
	// the shaders compile in the background then too, unless ps5.yml asks for the interpreter. RPCS3's log says so at each boot, the PS5 log once a
	// game. (AI-assisted)
	shader_mode s_global_shader_mode = shader_mode::async_recompiler; // what the global stage left (ps5.yml's, when it names one)
	std::string s_told_interpreter;                                   // the title ID the PS5 log last said it for

	void drop_shader_interpreter()
	{
		const shader_mode mode = g_cfg.video.shadermode.get();

		if ((mode != shader_mode::async_with_interpreter && mode != shader_mode::interpreter_only) || mode == s_global_shader_mode)
		{
			return;
		}

		g_cfg.video.shadermode.set(shader_mode::async_recompiler);
		sys_log.warning("PS5: Shader Mode '%s' in the game's configuration (%s) is not used, it freezes games on the console: '%s'", mode, g_cfg.name, shader_mode::async_recompiler);

		if (const std::string& title_id = Emu.GetTitleID(); std::exchange(s_told_interpreter, title_id) != title_id)
		{
			ps5::log::warning("CFG", "the shader interpreter in %s's own configuration file is not used: it freezes games on the console. Shaders compile in the background "
				"(\"Video: Shader Mode\" in ps5.yml brings it back for every game)", title_id.c_str());
		}
	}

	// SPU Block Size Giga is not a choice in Game Settings any more either. Giga alone turns the routines of an SPU program into functions called the
	// usual way, which hand-written ones do not follow ("frameless call", "bad fallthrough" in RPCS3's log). Of the sessions of 1.0 with it 47 of 87
	// ended in a crash or a freeze (on the same console and game 50 %, with Safe or Mega 16 %), also from the second one on, and none was faster.
	// RPCS3's own settings per game never name it. One in a configuration file of the game's own runs as Safe, RPCS3's default, unless ps5.yml asks
	// for Giga. (AI-assisted)
	spu_block_size_type s_global_spu_block_size = spu_block_size_type::safe; // what the global stage left
	std::string s_told_giga;                                                 // the title ID the PS5 log last said it for

	void drop_spu_giga_blocks()
	{
		if (g_cfg.core.spu_block_size.get() != spu_block_size_type::giga || s_global_spu_block_size == spu_block_size_type::giga)
		{
			return;
		}

		g_cfg.core.spu_block_size.set(spu_block_size_type::safe);
		sys_log.warning("PS5: SPU Block Size '%s' in the game's configuration (%s) is not used, games crash with it: '%s'", spu_block_size_type::giga, g_cfg.name, spu_block_size_type::safe);

		if (const std::string& title_id = Emu.GetTitleID(); std::exchange(s_told_giga, title_id) != title_id)
		{
			ps5::log::warning("CFG", "SPU Block Size Giga in %s's own configuration file is not used: games crash with it. It runs with Safe "
				"(\"Core: SPU Block Size\" in ps5.yml brings Giga back for every game)", title_id.c_str());
		}
	}

	void apply_ps5_yml()
	{
		const std::string path = ps5::paths::ps5_config_file();
		const fs::file file(path);

		if (!file)
		{
			if (!std::exchange(s_told_config, true))
			{
				ps5::log::info("CFG", "no %s: RPCS3's own configuration is used as is", path.c_str());
			}

			return;
		}

		// Keys RPCS3 does not know, such as the frontend's own "PS5" section, are left alone.
		if (!g_cfg.from_string(file.to_string()))
		{
			ps5::log::error("CFG", "%s could not be applied (see RPCS3.log)", path.c_str());
			sys_log.error("Failed to apply the PS5 configuration: %s", path);
			return;
		}

		sys_log.notice("Applied the PS5 configuration: %s", path);

		if (!std::exchange(s_told_config, true))
		{
			ps5::log::info("CFG", "applied %s over config.yml (again at every boot)", path.c_str());
		}
	}

	// The renderer the frontend chose ("Renderer:" in ps5.yml's PS5 section; ps5_main.cpp hands it to
	// Emu.SetDefaultRenderer()) is the renderer of the global configuration. config.yml keeps the "Video: Renderer:" of
	// the last boot that saved it, so one written by a Null-renderer build would keep every later boot on the Null
	// renderer whatever ps5.yml says (2026-09-29: the Vulkan self-test passed, and GTA IV still booted with "renderer
	// Null"). A game's own configuration comes after this and can still name another.
	void apply_frontend_renderer()
	{
		const video_renderer wanted = Emu.GetDefaultRenderer();

		if (g_cfg.video.renderer == wanted || !Emu.GetSupportedRenderers().contains(wanted))
		{
			return;
		}

		const video_renderer before = g_cfg.video.renderer;
		sys_log.notice("The renderer of the PS5 frontend, '%s', replaces the '%s' of config.yml", wanted, before);
		g_cfg.video.renderer.set(wanted);

		if (!std::exchange(s_told_renderer, true))
		{
			ps5::log::info("CFG", "renderer %s from the frontend's setting (config.yml said %s)", fmt::format("%s", wanted).c_str(),
				fmt::format("%s", before).c_str());
		}
	}

	// PS5SX3 TB8: the language the launcher wants for the game (Settings > System Settings > Game language), after ps5.yml: unless ps5.yml sets
	// System: Language itself. The game's own configuration file comes after this and wins as it does for any setting.
	void apply_game_language()
	{
		const int cell = s_game_language.load();

		if (cell < 0)
		{
			return; // not a boot of the launcher's: RPCS3's own configuration
		}

		std::string yml;

		if (ps5::gamelang::ps5_yml_language(yml))
		{
			s_boot_language_from = "ps5.yml's System: Language";
		}
		else
		{
			g_cfg.sys.language.set(static_cast<CellSysutilLang>(cell));
			s_boot_language_from = "the shelf's Game language";
		}

		s_boot_language = static_cast<int>(g_cfg.sys.language.get());
		s_boot_language_told = false;
	}

	// PS5SX3 TB19: Multithreaded RSX as the launcher decided, after ps5.yml (the game's configuration file comes after this and wins).
	void apply_multithreaded_rsx()
	{
		std::lock_guard lock(s_mtrsx_mutex);

		if (s_mtrsx_set)
		{
			g_cfg.video.multithreaded_rsx.set(*s_mtrsx_set);
		}
	}

	// ... and at the game's stage, once a boot: what the game reads.
	void tell_game_language()
	{
		if (s_game_language.load() < 0 || std::exchange(s_boot_language_told, true))
		{
			return;
		}

		const int now = static_cast<int>(g_cfg.sys.language.get());
		const std::string name = ps5::gamelang::language_name(now);
		const char* from = now != s_boot_language ? "the game's own configuration file" : s_boot_language_from;
		ps5::log::info("CFG", "game language for this boot: %s (%s)", name.c_str(), from);
		sys_log.notice("PS5 game language: %s (%s)", name, from);
	}

	// The launcher's Game audio output, applied before ps5.yml so ps5.yml and the game's own config override it naturally.
	void apply_game_audio()
	{
		const int fmt = s_game_audio.load();

		if (fmt < 0)
		{
			return;
		}

		g_cfg.audio.format.set(static_cast<audio_format>(fmt));
		s_boot_audio_told = false;
	}

	void tell_game_audio()
	{
		const int wanted = s_game_audio.load();

		if (wanted < 0 || std::exchange(s_boot_audio_told, true))
		{
			return;
		}

		const audio_format now = g_cfg.audio.format.get();
		const std::string name = fmt::format("%s", now);
		const char* from = static_cast<int>(now) != wanted ? "configuration override" : "Settings > Sound Settings";
		ps5::log::info("CFG", "game audio format for this boot: %s (%s)", name.c_str(), from);
		sys_log.notice("PS5 game audio format: %s (%s)", name, from);
	}

	// PS5SX3 TB9: at the game's stage, which comes right after RPCS3 applied the game's configuration file: the options the person chose on the
	// shelf for a game whose file is its own (ps5_game_options.h) go over that file, at each boot of the launch, and RPCS3's log says so each
	// time (before its "Used configuration"). The settings are a configuration's text, applied the way RPCS3 applies any configuration (a key
	// it does not hold is left as it is); each library entry replaces the list's entries for its library. The build's limits come after this
	// (without the PS3 firmware an ":lle" library still runs as RPCS3's own version).
	// PS5SX3 TB11: before them, the settings the game needs to run (the title's "# required" lines, shelf_merge.h), over whatever configuration
	// the boot read: a file of the game's own (God of War: Ascension's 30 s Driver Recovery Timeout, which a saved configuration with RPCS3's 1 s
	// took away in TB10) or the launcher's, whose recommended settings may be off. RPCS3's log says so at each boot, the PS5 log once a launch.
	void apply_options_over_own_config()
	{
		std::optional<ps5::gameoptions::over_own_config> wanted;
		bool tell_required = false;
		{
			std::lock_guard lock(s_own_config_mutex);
			wanted = s_own_config_options;
			tell_required = !std::exchange(s_required_told, true);
		}

		if (!wanted)
		{
			return;
		}

		if (!wanted->required.empty())
		{
			if (g_cfg.from_string(wanted->required))
			{
				sys_log.notice("PS5: settings %s needs to run, applied over its configuration (%s): %s", wanted->title_id, g_cfg.name, wanted->required_words);

				if (tell_required)
				{
					ps5::log::info("CFG", "settings %s needs to run, over its configuration (a file of the game's own too): %s", wanted->title_id.c_str(),
						wanted->required_words.c_str());
				}
			}
			else
			{
				sys_log.error("PS5: the settings %s needs to run could not be applied (%s): %s", wanted->title_id, g_cfg.name, wanted->required);

				if (tell_required)
				{
					ps5::log::error("CFG", "the settings %s needs to run could not be applied (see RPCS3.log)", wanted->title_id.c_str());
				}
			}
		}

		if (wanted->settings.empty() && wanted->libraries.empty())
		{
			return; // (no options chosen for a file of the game's own)
		}

		const bool settings_applied = wanted->settings.empty() || g_cfg.from_string(wanted->settings);

		if (!wanted->libraries.empty())
		{
			g_cfg.core.libraries_control.set_set(ps5::gameoptions::libraries_over(g_cfg.core.libraries_control.get_set(), wanted->libraries));
		}

		if (!settings_applied)
		{
			sys_log.error("PS5: the options chosen on the shelf for %s could not be applied over the game's own configuration (%s): %s", wanted->title_id, g_cfg.name,
				wanted->settings);
			ps5::log::error("CFG", "the options chosen on the shelf for %s could not be applied over the game's own configuration file (see RPCS3.log)",
				wanted->title_id.c_str());
			return;
		}

		sys_log.notice("PS5: options chosen on the shelf for %s, applied over the game's own configuration file (%s): %s", wanted->title_id, g_cfg.name, wanted->words);
	}

	// PS5SX3 TB18: a "Second Frame Limit" that is frame generation's own hold (ps5::launcher::framegen_hold_limit: 29.92 at 59.94 Hz), which a
	// save of the game's configuration kept while frame generation held the game, is not used: with it the game ran at 29.92 fps with frame
	// generation off too (a TB17.4 tester: PlayStation All-Stars Battle Royale at half speed). When frame generation is on it sets its hold
	// again by itself. RPCS3's log says so at each boot, the PS5 log once a game.
	std::string s_told_second_limit; // the title ID the PS5 log last said it for

	void drop_framegen_second_limit()
	{
		const double limit = g_cfg.video.second_frame_limit.get();

		if (!ps5::launcher::framegen_hold_limit(limit))
		{
			return;
		}

		g_cfg.video.second_frame_limit.set(0.0);
		sys_log.warning("PS5: Second Frame Limit %.2f is frame generation's own hold, saved in the game's configuration (%s) while it ran: not used (0)", limit, g_cfg.name);

		if (const std::string& title_id = Emu.GetTitleID(); std::exchange(s_told_second_limit, title_id) != title_id)
		{
			ps5::log::warning("CFG", "Second Frame Limit %.2f in %s's configuration is frame generation's own hold (saved from the home menu while it ran): "
				"not used, the game runs at its own rate (the game's Restore recommended settings puts that file aside)", limit, title_id.c_str());
		}
	}

	// PS5SX3 (AI-assisted): a version of a game that stops for good at the PS3's 60 Hz vblank gets the rate it needs (ps5_title_quirks.h,
	// vblank_rate_needed: Battlefield 3 without its update). A rate the person chose stays. The frame limit Auto follows the vblank, so it would be
	// no limit any more: 60 then, as in Need for Speed: The Run's configuration. A disc game with an update comes here twice in one start, first
	// with the disc's version, then with the update's and the settings read anew: only the version that runs decides. Not in what the home menu saves
	// (Emu/System.cpp keeps its copy of the settings, which a save compares with, after this).
	void raise_vblank_rate()
	{
		const unsigned rate = ps5::quirks::vblank_rate_needed(Emu.GetTitleID(), Emu.GetAppVersion());

		if (!rate || g_cfg.video.vblank_rate.get() != g_cfg.video.vblank_rate.def)
		{
			return;
		}

		g_cfg.video.vblank_rate.set(rate);

		if (g_cfg.video.frame_limit.get() == frame_limit_type::_auto)
		{
			g_cfg.video.frame_limit.set(frame_limit_type::_60);
		}

		sys_log.warning("PS5: Vblank Rate %u for %s version %s, which stops for good in its first scenes at %d Hz (its latest update runs without this); frame limit %s",
			rate, Emu.GetTitleID(), Emu.GetAppVersion(), g_cfg.video.vblank_rate.def, g_cfg.video.frame_limit.get());
	}
}

namespace ps5::gameoptions
{
	void set_wanted(const over_own_config& wanted)
	{
		std::lock_guard lock(s_own_config_mutex);
		s_required_told = false;

		if (wanted.required.empty() && wanted.settings.empty() && wanted.libraries.empty())
		{
			s_own_config_options.reset();
			return;
		}

		s_own_config_options = wanted;
	}

	void clear()
	{
		std::lock_guard lock(s_own_config_mutex);
		s_own_config_options.reset();
	}
}

namespace ps5::platform
{
	namespace
	{
		std::mutex s_title_folder_writes_mutex;
		std::set<std::string> s_title_folder_writes_titles; // ps5.yml's Title Folder Writes, under s_title_folder_writes_mutex
	}

	void set_title_folder_writes_titles(const std::set<std::string>& titles)
	{
		std::lock_guard lock(s_title_folder_writes_mutex);
		s_title_folder_writes_titles = titles;
	}

	void apply_title_folder_writes(const std::string& title_id)
	{
		bool listed = false;
		{
			std::lock_guard lock(s_title_folder_writes_mutex);
			// ("*" is the word "all" in the list: every game, the shipped value since TB18.9)
			listed = !title_id.empty() && (s_title_folder_writes_titles.contains(title_id) || s_title_folder_writes_titles.contains("*"));
		}

		// (The game stage can run twice in one boot: the line once, when it turns on. Emulator::Kill and Load turn it off.)
		const bool was = fs::title_folder_writes();
		fs::set_title_folder_writes(listed);

		if (listed && !was)
		{
			const std::string text = title_folder_writes_text(title_id, fs::get_remote_writer() != nullptr);
			sys_log.notice("PS5: %s", text);
			ps5::log::info("FS", "%s", text.c_str());
		}
	}
}

namespace ps5::platform
{
	namespace
	{
		std::mutex s_fifo_get_mutex;
		std::set<std::string> s_fifo_get_titles; // ps5.yml's FIFO GET Read Pointer Games, under s_fifo_get_mutex
	}

	void set_fifo_get_read_pointer_titles(const std::set<std::string>& titles)
	{
		std::lock_guard lock(s_fifo_get_mutex);
		s_fifo_get_titles = titles;
	}

	void apply_fifo_get_read_pointer(const std::string& title_id)
	{
		bool listed = false;
		bool every_game = false;
		{
			std::lock_guard lock(s_fifo_get_mutex);
			listed = fifo_get_read_pointer_for(s_fifo_get_titles, title_id);
			every_game = s_fifo_get_titles.contains("*");
		}

		// (The game stage can run twice in one boot: the line once. Emulator::Load and Kill turn it off; the RSX takes it when it starts.)
		const bool was = rsx::g_fifo_get_read_pointer;
		rsx::g_fifo_get_read_pointer = listed;

		if (listed && !was)
		{
			const std::string text = fifo_get_read_pointer_text(title_id, every_game);
			sys_log.notice("PS5: %s", text);
			ps5::log::info("RSX", "%s", text.c_str());
		}
	}
}

namespace ps5::mtrsx
{
	void set_wanted(std::optional<bool> set, bool on, const std::string& from)
	{
		std::lock_guard lock(s_mtrsx_mutex);
		s_mtrsx_known = true;
		s_mtrsx_set = set;
		s_mtrsx_on = on;
		s_mtrsx_from = from;
	}

	std::string session_text()
	{
		const bool now = g_cfg.video.multithreaded_rsx.get();
		const char* const word = now ? "on" : "off";
		std::lock_guard lock(s_mtrsx_mutex);

		if (!s_mtrsx_known)
		{
			return fmt::format("%s (RPCS3's configuration)", word);
		}

		if (s_mtrsx_set && *s_mtrsx_set != now)
		{
			return fmt::format("%s (the game's own configuration)", word); // a file the launcher did not see set it (a restart's, a disc's executable)
		}

		if (!s_mtrsx_set && now != s_mtrsx_on)
		{
			return fmt::format("%s (RPCS3's configuration: ps5.yml's Video or the game's file)", word);
		}

		return fmt::format("%s (%s)", word, s_mtrsx_from);
	}

	bool sets_multithreaded_rsx(const std::string& yaml_text, bool& value)
	{
		auto [root, error] = yaml_load(yaml_text);

		if (!error.empty() || !root.IsMap())
		{
			return false;
		}

		const YAML::Node video = root["Video"];

		if (!video || !video.IsMap())
		{
			return false;
		}

		const YAML::Node node = video["Multithreaded RSX"];

		if (!node || !node.IsScalar())
		{
			return false;
		}

		const std::string& v = node.Scalar();

		if (v == "true" || v == "false")
		{
			value = v == "true";
			return true;
		}

		return false;
	}
}

namespace ps5::gamelang
{
	void set_wanted(int cell_language)
	{
		s_game_language = cell_language >= 0 && cell_language <= 19 ? cell_language : -1;
	}

	int wanted()
	{
		return s_game_language.load();
	}

	bool sets_language(const std::string& yaml_text, std::string& value)
	{
		auto [root, error] = yaml_load(yaml_text);

		if (!error.empty() || !root.IsMap())
		{
			return false;
		}

		const YAML::Node system = root["System"];

		if (!system || !system.IsMap())
		{
			return false;
		}

		const YAML::Node language = system["Language"];

		if (!language || !language.IsScalar() || language.Scalar().empty())
		{
			return false;
		}

		value = language.Scalar();
		return true;
	}

	bool ps5_yml_language(std::string& value)
	{
		const fs::file file(ps5::paths::ps5_config_file());
		return file && sets_language(file.to_string(), value);
	}

	std::string language_name(int cell_language)
	{
		return fmt::format("%s", static_cast<CellSysutilLang>(cell_language));
	}
}

namespace ps5::gameaudio
{
	void set_wanted(std::string_view setting)
	{
		if (setting.empty())
		{
			s_game_audio = -1;
		}
		else if (setting == "5.1")
		{
			s_game_audio = static_cast<int>(audio_format::surround_5_1);
		}
		else if (setting == "7.1")
		{
			s_game_audio = static_cast<int>(audio_format::surround_7_1);
		}
		else
		{
			s_game_audio = static_cast<int>(audio_format::stereo);
		}
	}
}

void ps5_fixup_settings(bool global_stage)
{
	if (global_stage)
	{
		apply_ps5_defaults();
		apply_game_audio();
		apply_ps5_yml();
		s_global_shader_mode = g_cfg.video.shadermode.get();
		s_global_spu_block_size = g_cfg.core.spu_block_size.get();
		apply_frontend_renderer();
		apply_game_language();
		apply_multithreaded_rsx(); // PS5SX3 TB19
	}
	else
	{
		ps5::platform::apply_title_folder_writes(Emu.GetTitleID()); // PS5SX3 TB18.9: ps5.yml's Title Folder Writes (ps5_title_folder_writes.h)
		ps5::platform::apply_fifo_get_read_pointer(Emu.GetTitleID()); // PS5SX3 TB19.5: ps5.yml's FIFO GET Read Pointer Games (ps5_fifo_get.h)
		apply_options_over_own_config(); // PS5SX3 TB9: the shelf's choices over a configuration file of the game's own
		drop_shader_interpreter(); // (AI-assisted) a shader interpreter, kept by a save while Game Settings still offered it
		drop_spu_giga_blocks(); // (AI-assisted) and SPU Block Size Giga
		drop_framegen_second_limit(); // PS5SX3 TB18: frame generation's hold, kept by a save while it ran
		raise_vblank_rate(); // PS5SX3: Battlefield 3 without its update (ps5_title_quirks.h)
		tell_game_language();
		tell_game_audio();
		ps5::gowa_debug::start(Emu.GetTitleID()); // PS5SX3 TB19.2: God of War: Ascension's trap debug log, with flags/gowadebug only (ps5_gowa_debug.h)
	}

	// The LLVM recompilers are off: not in this build (they are with RPCS3_PS5_LLVM), or in it but the frontend's self-test failed on this
	// console (ps5::jit::mark_llvm_unusable). The defaults name them, and without them a PPU thread would have no code to run.
#ifdef LLVM_AVAILABLE
	const bool llvm_off = ps5::jit::llvm_unusable();
	const char* const llvm_off_why = "its self-test failed on this console";
#else
	constexpr bool llvm_off = true;
	constexpr const char* llvm_off_why = "it is not in this build";
#endif

	if (llvm_off)
	{
		if (g_cfg.core.ppu_decoder == ppu_decoder_type::llvm)
		{
			sys_log.warning("The setting '%s' names the LLVM recompiler, which is off in this run (%s): using '%s'.",
				g_cfg.core.ppu_decoder.get_name(), llvm_off_why, ppu_decoder_type::_static);
			g_cfg.core.ppu_decoder.set(ppu_decoder_type::_static);

			if (!std::exchange(s_told_ppu, true))
			{
				ps5::log::warning("CFG", "PPU decoder: the LLVM recompiler is off in this run (%s); using the interpreter", llvm_off_why);
			}
		}

		if (g_cfg.core.spu_decoder == spu_decoder_type::llvm)
		{
			sys_log.warning("The setting '%s' names the LLVM recompiler, which is off in this run (%s): using '%s'.",
				g_cfg.core.spu_decoder.get_name(), llvm_off_why, spu_decoder_type::asmjit);
			g_cfg.core.spu_decoder.set(spu_decoder_type::asmjit);

			if (!std::exchange(s_told_spu, true))
			{
				ps5::log::warning("CFG", "SPU decoder: the LLVM recompiler is off in this run (%s); using the ASMJIT recompiler", llvm_off_why);
			}
		}

		// PS5SX3 TB12: the dynamic SPU interpreter is code LLVM writes at boot (spu_cache::initialize, "Built the interpreter"); without LLVM
		// there is none, so the static one, which needs no LLVM, runs the game the same way (game_configs: Star Ocean: The Last Hope).
		if (g_cfg.core.spu_decoder == spu_decoder_type::dynamic)
		{
			sys_log.warning("The setting '%s' names the dynamic interpreter, which LLVM builds and LLVM is off in this run (%s): using '%s'.",
				g_cfg.core.spu_decoder.get_name(), llvm_off_why, spu_decoder_type::_static);
			g_cfg.core.spu_decoder.set(spu_decoder_type::_static);
			ps5::log::warning("CFG", "SPU decoder: LLVM is off in this run (%s); using the static SPU interpreter instead of the dynamic one", llvm_off_why);
		}
	}

	// Audio: "Cubeb" (the default) plays on the console's audio output (ps5/audio/ps5_audio_backend.h, chosen in ps5_callbacks.cpp) and
	// "Null" stays silent: nothing to correct here. (Until 2026-09-30 this forced Null: cellAudio takes its Null paths from the setting,
	// and a Null backend behind another setting reports no channel layout, which ended the cellAudio thread with "Unsupported layout 0"
	// in the host harness. A backend that opens its port reports its layout.)

	// Networking: RPCS3's own settings decide (until m38 this forced them off; buildfiles/cmake/PS5.cmake).
	tell_network();

	// m39: RPCS3's GDB server stays off. It listens on 127.0.0.1:2345 by default; until m38 the platform's getaddrinfo refused
	// that address and the server never started, but with m38's resolver it listens, and its accept() did not return on the
	// console: stopping a game then waited for that thread ("Thread [GDB Server] is too sleepy", "the emulator did not stop
	// within 10 seconds") and the title left instead of going back to the shelf. Nothing debugs over it on the console.
	if (!g_cfg.misc.gdb_server.to_string().empty())
	{
		g_cfg.misc.gdb_server.from_string("");

		if (!std::exchange(s_told_gdb, true))
		{
			ps5::log::info("CFG", "GDB server: off (its listening thread could not be stopped on the console)");
		}
	}

	// No PS3 firmware (it can only come from the user): RPCS3 refuses to boot a program that would load a firmware
	// library (Emulator::Load, firmware_missing). Until it is installed, every firmware library runs as RPCS3's own
	// HLE implementation. That is enough for homebrew test programs (milestone 2); games need the firmware.
	const std::string liblv2 = g_cfg_vfs.get_dev_flash() + "sys/external/liblv2.sprx";

	if (!fs::is_file(liblv2))
	{
		std::set<std::string> libs = g_cfg.core.libraries_control.get_set();
		usz changed = 0;
		std::string asked_lle; // the libraries a configuration asked to load as the firmware's code (the launcher's "Firmware libraries" does)

		for (const auto& [name, hle_by_default] : g_prx_list)
		{
			const std::string lib(name);
			const bool was_lle = libs.erase(lib + ":lle") != 0;

			if (was_lle)
			{
				asked_lle += (asked_lle.empty() ? "" : ", ") + lib;
			}

			if (was_lle || (!hle_by_default && !libs.contains(lib + ":hle")))
			{
				libs.emplace(lib + ":hle");
				changed++;
			}
		}

		if (changed)
		{
			g_cfg.core.libraries_control.set_set(std::move(libs));
			sys_log.warning("No PS3 firmware (%s): %u firmware libraries set to HLE for this boot.", liblv2, changed);
		}

		// What the person chose is kept in the configuration files (the YAML is not touched); only this boot runs it as the built-in version.
		if (!asked_lle.empty() && s_told_lle != asked_lle)
		{
			s_told_lle = asked_lle;
			ps5::log::warning("FW", "no PS3 firmware: %s, set to load as the firmware's code (LLE), run as RPCS3's own version (HLE) in this run", asked_lle.c_str());
		}

		if (!std::exchange(s_told_firmware, true))
		{
			ps5::log::unsupported("FW", "no PS3 firmware installed: the firmware libraries run as RPCS3's HLE, which is "
				"enough for test programs; games need the firmware (a PS3UPDAT.PUP you provide)");
		}
	}
}
