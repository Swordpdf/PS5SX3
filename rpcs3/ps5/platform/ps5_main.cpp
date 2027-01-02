// RPCS3-PS5: main() of the PS5 title (milestones 1 and 2, see PORTING_STATUS.md).
//
// Brings RPCS3's core up without Qt and reports every stage to klog and <root>/logs/boot.log:
//
//   files -> logs -> memory report -> JIT self-test -> [LLVM self-test] -> thread self-test -> Emu.Init()
//         -> boot.txt or idle -> exit
//
// With a <root>/boot.txt, each program it names is booted in turn (Null renderer, or, in a build with
// RPCS3_PS5_VULKAN and with "Renderer: Vulkan" in the "PS5" section of <root>/config/ps5.yml, the Vulkan renderer
// on the screen; PPU interpreter and SPU ASMJIT, or with the LLVM recompilers in the build (RPCS3_PS5_LLVM)
// RPCS3's defaults, the LLVM ones), its output
// (the TTY, and the text files it writes in its game folder) is copied to the log and shown as notifications on the
// console's screen ("PS3 says: Hello world from PS3"), and it gets "Boot Seconds" (default 60, from the "PS5"
// section of <root>/config/ps5.yml) to finish before it is stopped. A last notification says how many ran to the
// end. A line that starts with "game " names a game instead (a folder, an .iso, or an EBOOT.BIN; a console path or
// one relative to <root>): it gets "Game Seconds" (default 600), and the title reports its progress as
// notifications, since the Null renderer shows no picture: when it booted, when it first flipped a frame, and how
// many frames a second it flips after that (every "Progress Seconds", default 20). A line "vulkan-test [seconds] [bench]"
// (builds with RPCS3_PS5_VULKAN) puts plain colour frames on the screen through RADV-PS5 instead, to prove the path to
// the display (ps5_vulkan_selftest.cpp; with "bench" it also logs what the GPU is, measures it and presents 4K frames
// under load: ps5_gpu_probe.cpp), and "fs-bench [MB]" measures the hard disk and the disc image without a
// game (ps5_sampler.cpp, which also holds the profiler that "Profile Seconds" turns on for a game). "Steps" in the
// "PS5" section change RPCS3's settings at chosen seconds of a game's run (config_step). Without a
// boot.txt, a build with the Vulkan renderer runs the launcher (ps5/launcher: the library of games on the display, the
// controller to choose one, and back to the library when the game is over; "Launcher: false" in the "PS5" section turns
// it off). Otherwise the main-thread task queue runs for "Idle Seconds" (default 20). The title then leaves through the
// system service.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/audio/ps5_audio_backend.h"
#include "ps5/audio/ps5_mic_probe.h" // PS5SX3 TB18.5: flag micprobe
#include "ps5/input/ps5_input_guard.h" // PS5SX3 TB18.1: "Input Guard Until DRM Check"
#include "ps5/platform/ps5_title_folder_writes.h" // PS5SX3 TB18.9: "Title Folder Writes"
#include "ps5/platform/ps5_fifo_get.h" // PS5SX3 TB19.5: "FIFO GET Read Pointer Games"
#include "ps5/input/ps5_pad_probe.h"
#include "ps5/launcher/ps5_launcher.h"
#include "ps5/launcher/ps5_launcher_framegen.h" // parse_title_list
#include "ps5/launcher/ps5_launcher_gamedata.h"
#include "ps5/launcher/ps5_launcher_switches.h" // PS5SX3 TB19: Dedicated PPU core
#include "ps5/platform/ps5_game_options.h" // PS5SX3 TB19: Multithreaded RSX (ps5::mtrsx)
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_own_files.h"
#include "ps5/platform/ps5_yml_defaults.h"
#include "ps5/platform/ps5_yml_retire.h"
#include "ps5/platform/ps5_firmware.h"
#include "ps5/platform/ps5_hostprof.h"
#include "ps5/platform/ps5_guest_state.h"
#include "ps5/platform/ps5_hangwatch.h"
#include "ps5/platform/ps5_jit_cache.h"
#include "ps5/platform/ps5_stop_rules.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_llvm_symbols.h"
#include "ps5/memory/ps5_memlatency.h"
#include "ps5/platform/ps5_sampler.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/platform/ps5_sleep_probe.h"
#include "ps5/platform/ps5_env_probe.h"
#include "ps5/platform/ps5_console_fw.h" // the exact firmware, for the logs
#include "ps5/platform/ps5_spu_compile.h"
#include "ps5/platform/ps5_memtools.h"
#include "ps5/platform/ps5_cheats_runtime.h"
#include "ps5/platform/ps5_patch_defaults.h"
#include "ps5/platform/ps5_patch_menu.h"
#ifdef RPCS3_PS5_HOST
#include "ps5/video/ps5_xmb_menu.h"
#endif
#include "ps5/platform/ps5_timing.h"
#include "ps5/platform/ps5_spu_prof.h"
#include "ps5/platform/ps5_spurs_tune.h"
#include "ps5/platform/ps5_rsv_commit.h"
#include "ps5/platform/ps5_test_modes.h"
#include "ps5/platform/ps5_testbuild.h"
#include "ps5/platform/ps5_session_report.h"
#include "ps5/video/ps5_hud.h"
#include "ps5/video/ps5_hud_layout.h"
#include "ps5/platform/ps5_toast.h"
#include "ps5/platform/ps5_trophies.h"
#include "ps5/input/ps5_pad_service.h"
#include "ps5/input/ps5_usb_pad_handler.h" // TB23: set_button_map
#include "ps5/filesystem/ps5_disc_play.h"
#include "ps5/filesystem/ps5_fsinfo.h"
#include "ps5/filesystem/ps5_hdd0.h"
#include "ps5/filesystem/ps5_memory_cache.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/platform/runtime/ps5rt.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_fdlimit.h"
#include "ps5/filesystem/ps5_fd_pool.h"
#include "ps5/memory/vm_ps5.h"
#include "ps5/memory/ps5_large_heap.h"
#include "ps5/video/ps5_rsx_memory.h" // TB6: the renderer's memory in the [MEM] reports
#include "ps5/video/ps5_framedump.h"
#include "ps5/video/ps5_latency.h" // TB11: "Swapchain Images", "Match Display Refresh"
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/platform/ps5_sessionlog.h"
#include "ps5/platform/ps5_title_quirks.h" // PS5SX3 TB19.2: the start-stall restart
#include "ps5/platform/ps5_savestate.h"
#include "ps5/platform/ps5_fast_clock.h"
#include "ps5/video/ps5_rsx_fast.h"

#include <atomic>

// m70: rpcs3/Emu/RSX/RSXOffload.cpp, ps5.yml "RSX Offload Min Bytes".
extern std::atomic<u32> g_ps5_rsx_offload_min_bytes;
// v3.9 (AI-assisted, 2026-11-05): rpcs3/Emu/RSX/RSXOffload.cpp, ps5.yml "RSX Stream Copy Min Bytes" (ps5/platform/ps5_stream_copy.h), and
// rpcs3/Emu/Cell/lv2/sys_time.cpp, ps5.yml "Fast System Time" (returns the multiplier, 0 when off).
extern std::atomic<u32> g_ps5_rsx_stream_copy_min_bytes;
u64 ps5_set_fast_system_time(bool on);
#include "ps5/threading/ps5_thread.h"
#include "ps5/video/ps5_gpuprof.h"
#ifdef PS5_GPUPROF_VK_TEST
#include "ps5/video/ps5_gpuprof_vk_test.h"
#endif
#ifdef HAVE_VULKAN
#include "ps5/video/ps5_vulkan_selftest.h"
#include "ps5/video/ps5_gs_frame.h"
#include "ps5/video/ps5_vkq.h"
#include "ps5/video/ps5_framegen.h"
#include "ps5/video/ps5_display.h"
#endif
#ifdef PS5_LAUNCHER
#include "ps5/video/ps5_gpu_probe.h"
#endif

#include "Emu/System.h"
#include "Emu/emu_callbacks.h"
#include "Loader/ISO.h"
#include "Emu/system_config.h"
#include "Emu/system_progress.hpp"
#include "Emu/system_utils.hpp"
#include "Emu/Memory/vm.h"
#include "Emu/Cell/lv2/sys_sync.h" // lv2_obj::ps5_threads_without_turn (AI-assisted)
#include "Emu/RSX/RSXThread.h"
#include "Emu/VFS.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"
#include "Utilities/JIT.h"
#include "Utilities/deferred_op.hpp"
#include "util/logs.hpp"
#include "util/sysinfo.hpp"
#include "util/tsc.hpp"
#include "util/yaml.hpp"
#include "rpcs3_version.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

LOG_CHANNEL(sys_log, "SYS");

namespace ps5::log
{
	void attach_rpcs3_logger(); // ps5_log_bridge.cpp
}

// m56: ps5.yml "Savestate Patches" (rpcs3/Emu/Cell/PPUModule.cpp asks when a game boots from a savestate).
static std::atomic<bool> s_savestate_patches{false};

bool ps5_savestate_patches()
{
	return s_savestate_patches.load(std::memory_order_relaxed);
}

// m76: RPCS3's frame capture request (rpcs3/Emu/RSX/RSXThread.cpp; the Qt frontend's Alt+C sets it).
extern atomic_t<bool> g_user_asked_for_frame_capture;

// m62: ps5.yml "SPU Reservation Waiter" (rpcs3/Emu/Cell/SPUThread.cpp).
extern std::atomic<bool> g_ps5_spu_reservation_waiter;

// m78: boot.txt "sdata-check <file>": what a plain open of the file reads in a game's folder (Emu/Cell/lv2/sys_fs.cpp).
std::string ps5_sdata_check(const std::string& local_path);

namespace
{
	using namespace std::chrono_literals;

	// A change of RPCS3's configuration while a game runs (an entry of "Steps" in the PS5 section of ps5.yml):
	//
	//   PS5:
	//     Steps:
	//       - After Seconds: 150
	//         Set:
	//           Core:
	//             PPU Threads: 4
	//
	// "Set" holds settings with the keys and values of config.yml; they are applied over the configuration the game
	// booted with, "After Seconds" into its run. Meant for finding out which setting cures a game's problem in one
	// run: the profiler's reports (ps5_sampler.cpp) before and after a step show what it changed.
	struct config_step
	{
		u32 after_seconds = 0;
		std::string yaml; // the "Set" map as YAML text
		std::string what; // the same on one line ("Core/PPU Threads = 4"), for the log and the notification
	};

	// A test mode (ps5/platform/ps5_test_modes.h): settings the person playing switches to with two fingers on the touch pad.
	//
	//   PS5:
	//     Test Modes:
	//       - Name: "A: as m12"
	//         Set:
	//           Core:
	//             Sleep Timers Accuracy: Usleep Only
	//       - Name: "B: usleep sleeps"
	//         Set:
	//           Core:
	//             Sleep Timers Accuracy: As Host
	//
	// "Set" is a step's (a "PS5" map in it holds the frontend's switches that may change while a game runs). The first mode is applied
	// when the game starts; each mode should name every setting any mode changes, since a mode is applied over the one before it.
	struct test_mode
	{
		std::string name;
		config_step set;
	};

	// "Audio SPU Core": where the audio's SPU thread (GTA IV's secondary SPURS) runs: with the others (Off), on a core of its own whose
	// other hardware thread stays free (Core, or true), or alone on one hardware thread whose sibling the other threads may use (Thread).
	enum class audio_place
	{
		off,
		core,
		thread,
	};

	const char* audio_place_name(audio_place place)
	{
		switch (place)
		{
		case audio_place::off: return "Off";
		case audio_place::core: return "Core";
		case audio_place::thread: return "Thread";
		}

		return "?";
	}

	bool parse_audio_place(const std::string& v, audio_place& out)
	{
		if (v == "true" || v == "True" || v == "yes" || v == "on" || v == "1" || v == "Core" || v == "core")
		{
			out = audio_place::core;
			return true;
		}

		if (v == "false" || v == "False" || v == "no" || v == "off" || v == "Off" || v == "0")
		{
			out = audio_place::off;
			return true;
		}

		if (v == "Thread" || v == "thread")
		{
			out = audio_place::thread;
			return true;
		}

		return false;
	}

	// "Thread Priorities": POSIX (what RPCS3 does elsewhere) or Console (ps5/threading/ps5_thread.h).
	bool parse_priority_scheme(const std::string& v, ps5::thread::priority_scheme& out)
	{
		if (v == "POSIX" || v == "Posix" || v == "posix" || v == "RPCS3")
		{
			out = ps5::thread::priority_scheme::posix;
			return true;
		}

		if (v == "Console" || v == "console" || v == "PS5")
		{
			out = ps5::thread::priority_scheme::console;
			return true;
		}

		return false;
	}

	// RPCS3's own interface pictures (bin/Icons/ui: the buttons of its dialogs, the home menu's icons), which the title carries as
	// /app0/Icons/ui/ (tools/ps5/package-title.sh): RPCS3's native overlays look for them in <root>/Icons/ui/ (resource_config::
	// load_icon), so the ones missing there are copied. Without them the in-game home menu, its trophy list and the save list show
	// their words without the button pictures. (2026-10-07, AI-assisted)
	void seed_ui_icons()
	{
		const std::string from = ps5::paths::executable_dir() + "Icons/ui/";
		const std::string to = ps5::paths::emulator_dir() + "Icons/ui/";

		if (!fs::is_dir(from))
		{
			ps5::log::info("UI", "%s is not in this title: RPCS3's dialogs show their words without the button pictures", from.c_str());
			return;
		}

		u32 copied = 0, failed = 0;
		std::vector<std::string> folders{""};

		while (!folders.empty())
		{
			const std::string rel = std::move(folders.back());
			folders.pop_back();

			for (const fs::dir_entry& entry : fs::dir(from + rel))
			{
				if (entry.name == "." || entry.name == "..")
				{
					continue;
				}

				if (entry.is_directory)
				{
					folders.push_back(rel + entry.name + "/");
				}
				else if (!fs::is_file(to + rel + entry.name))
				{
					fs::create_path(to + rel);
					(fs::copy_file(from + rel + entry.name, to + rel + entry.name, false) ? copied : failed)++;
				}
			}
		}

		if (copied || failed)
		{
			ps5::log::info("UI", "RPCS3's interface pictures: %u copied to %s%s", copied, to.c_str(), failed ? fmt::format(", %u could not be", failed).c_str() : "");
		}
	}

	// Settings of the PS5 frontend itself: the "PS5" section of <root>/config/ps5.yml. The rest of that file is
	// applied over RPCS3's own configuration (same keys as config.yml).
	struct frontend_settings
	{
		u32 idle_seconds = 20; // without boot.txt: how long the title stays up
		u32 boot_seconds = 60; // with boot.txt: how long each program may run before it is stopped
		u32 game_seconds = 600;     // ... and each game ("game <path>" lines)
		u32 progress_seconds = 20;  // how often a game reports its frame rate as a notification
		u32 profile_seconds = 0;    // how often a game's profile goes to the log (ps5_sampler.cpp); 0 = no profiler
		bool profile_gpu = true;    // "Profile GPU": with the profiler on, its report also says what the GPU and the driver do (ps5/video/ps5_gpuprof.h)
		bool vulkan_command_worker = false; // m72 "Vulkan Command Worker": vkq's wrappers put in (RSX Fast Paths "vkq" then works; ps5/video/ps5_vkq.h)
		// "Write Buffer KB": a game's writes to a file are collected into buffers of this size (0 = off; Utilities/File.cpp). PS5SX3 TB14.3:
		// 1024 by default, not 0. The testers' builds ship no ps5.yml, so 374 of 400 TB14 runs had it off: every write of a game under 64 KiB
		// was then the title's own (the PS5SX3 Helper takes a file's writes only from 64 KiB on, fs::remote_writer::remote_min), and the
		// game-data installs ran at the console's throttled pace for the whole session (Max Payne 3, GTA IV, Metal Gear Rising, 50 Cent:
		// a median of 320-520 KiB/s of the title's own writes for 15-20 minutes, TB13.2-TB14.2). With 1024 every flush is a 1 MiB write
		// the helper makes: the TB14.x runs with 1024 wrote 5-11 GiB through the helper in ~1 MiB writes (Max Payne 3: 4.9 GiB in 5168
		// writes) and the title's own writes stayed at a few seconds a session.
		u32 write_buffer_kb = 1024;
		// PS5SX3 TB8 "System Cache In Memory MB": the games' system caches (dev_hdd1) are kept in memory up to this much, the rest in a spill file
		// (0: on storage, as before), and "System Cache Memory Floor MB": a chunk goes to memory only while this much direct memory stays free,
		// and under it the caches give memory back (TB9; ps5/filesystem/ps5_memory_cache.h). TB9: 2048, not TB8's 1024: two God of War:
		// Ascension crashes with "direct memory full" held 546 and 1024 MiB of cache while the game's GPU driver grew to about 4 GB.
		u32 syscache_memory_mb = 1024;
		u32 syscache_floor_mb = 2048;
		// PS5SX3 TB14.4 "System Cache Grow Headroom MB": past System Cache In Memory MB the caches grow on in memory (up to the 2 GiB) while the
		// console keeps the floor and this much more free; 0: never past it. Call of Duty: Black Ops (TB14.2) cached 1.2 GiB with 7 GiB free
		// and froze for 3-8 s while its 199 MiB past the most went to the spill file at the console's held-back pace.
		u32 syscache_grow_headroom_mb = 1024;
		u32 audio_grain_frames = 512; // "Audio Grain Frames": the grain of the console's audio port, 256 to 2048 in steps of 256 (ps5/audio/ps5_audio_backend.h)
		std::string sleep_way = "Auto"; // "Sleep Way": how the precise sleeps sleep: Auto (measured at start), Spin, Nanosleep, Kernel Usleep, HR Timer (ps5/platform/ps5_timing.h)
		bool precise_usleep = false;    // "Precise Usleep": a game's usleeps, and the part of its timed waits RPCS3 spins through, sleep precisely instead
		bool precise_audio_waits = false; // "Precise Audio Waits": the cellAudio thread's waits too
		std::string spu_approximate;    // "SPU Approximate Programs": SPU programs compiled with Approximate floats whatever Core says (ps5/platform/ps5_spu_prof.h)
		bool spu_approximate_shipped = true; // TB9 "SPU Approximate Programs Shipped": false leaves the title's list out (ps5/platform/ps5_yml_defaults.h)
		std::string spu_accurate;       // "SPU Accurate Programs": ... with Accurate ones
		std::string spu_inaccurate;     // "SPU Inaccurate Programs" (m23): ... with Inaccurate ones (plain host floats); wins over the other two
		std::string spu_relaxed;        // "SPU Relaxed Programs" (AI-assisted): ... with Relaxed ones; after Inaccurate, before Approximate and Accurate
		audio_place audio_spu_core = audio_place::off; // "Audio SPU Core": where the audio's SPU thread (GTA IV's secondary SPURS) runs (ps5/threading/ps5_thread.h)
		// "Thread Priorities": POSIX or Console. Console by default since TB5: with POSIX's way the threads RPCS3 raises (rsx::thread, cellAudio
		// Thread, RsxAudioData Thread) get 767, the console's lowest; in 39 of the TB4-era hang reports exactly these three did not answer the
		// hang watch (starved), in none of the 54 hangs that ran the console's way (MW2 BLES00683, Blur BLES00759, PoP BLUS30401).
		ps5::thread::priority_scheme priorities = ps5::thread::priority_scheme::console;
		int high_priority = 600;        // "High Priority": with the console's way, the priority of the threads RPCS3 raises (256 the highest, 767 the lowest)
		int low_priority = 767;         // "Low Priority": ... and of the ones it lowers
		std::vector<test_mode> test_modes; // "Test Modes"
		u32 test_mode_seconds = 0;      // "Test Mode Seconds": the next mode every so many seconds without a touch (0: only the touch pad switches)
		u32 test_mode_text_seconds = 4; // m75 "Test Mode Text Seconds": the overlay shows the mode that long after each change (0: all the time)
		bool log_upload = true; // "Log Upload": the previous runs' reports go to the testers' relay (ps5/platform/ps5_session_report.h)
		bool plain_sdata = true; // m78 "SDATA Plain Opens": a game's plain opens of its own SDATA files read them decrypted, except .sdat/.edat ones (sys_fs.cpp)
		std::string game_data_folder; // PS5SX3 TB14 "Game Data Folder": where dev_hdd0 is (ps5/filesystem/ps5_hdd0.h); empty: the shelf's choice
		bool bench_notifications = true; // "Bench Notifications" sets the Debug pop-ups default and controls FPS, step and mode pop-ups for boot.txt.
		u32 save_state_touch_seconds = 0; // "Save State Touch Seconds": two fingers held this long on the touch pad save the game's state and close it (0: off)
		u32 memory_dump_seconds = 0; // m43 "Memory Dump Seconds": L3 + R3 held this long write a dump of the game's memory (0: off)
		std::vector<ps5::memtools::freeze> freezes; // m43 "Freeze": values held fixed while a game runs (ps5/platform/ps5_memtools.h)
		std::vector<u32> memory_dump_at; // m45 "Memory Dump At Seconds": dumps written by themselves that long after the game's boot
		std::vector<double> rsx_capture_at; // m76 "RSX Capture At Seconds": RPCS3's RSX capture of one frame (every command and the memory
		                                    // its draws read, config/captures/<ID>_<time>_capture.rrc.gz) that long after the game's boot
		ps5::framedump::settings frame_dump; // m52 "Frame Dump Frames", "Frame Dump Before Ms", "Frame Dump Width", "Frame Dump At Seconds"
		ps5::frameprof::settings frame_profile; // m57 "Frame Profile", "Frame Profile Seconds", "Frame Profile Slow Ms", "Frame Profile Threads", "Frame Profile CSV"
		ps5::sessionlog::settings session_log; // m79 "Session Log", "Session Log Keep", "Session Log Stutter Ms", "Session Log Threads"
		u32 rsx_fast = 0;                   // m58 "RSX Fast Paths" (ps5/video/ps5_rsx_fast.h)
		u32 rsx_offload_min_bytes = 3585;   // m70 "RSX Offload Min Bytes" (rpcs3/Emu/RSX/RSXOffload.cpp; upstream's rule 3585)
		u32 rsx_stream_copy_min_bytes = 0;  // v3.9 "RSX Stream Copy Min Bytes" (ps5/platform/ps5_stream_copy.h; 0: memcpy for every copy)
		u32 rsx_early_submit_draws = 256;   // ps5sx3-tod-rsx round 5 "RSX Early Submit Draws" (RSX Fast Paths "esubmit"; 0: never)
		bool fast_system_time = false;      // v3.9 "Fast System Time" (rpcs3/Emu/Cell/lv2/sys_time.cpp: a multiply for the divisions)
		bool env_probe = false;             // m59 "Env Probe": the environment probe once at start (ps5/platform/ps5_env_probe.h)
		bool fast_clock = false;            // m61 "Fast Clock": CLOCK_MONOTONIC from the TSC (ps5/platform/ps5_fast_clock.h)
		bool frame_generation = true;       // m73 "Frame Generation": the frame between two of the game's shown too (ps5/video/ps5_framegen.h); on unless ps5.yml says false
		u32 frame_generation_limit = 0;     // m73b "Frame Generation Limit": 0 the game's own rate, or 30 / 50 / 60 (ps5_framegen.h)
		u32 frame_generation_multiplier = 2; // m74 "Frame Generation Multiplier": 2, 3 or 4 frames shown for each of the game's
		bool frame_generation_debug = false; // m73b "Frame Generation Debug": the interpolation's decisions in colour
		bool frame_generation_off_on_low_memory = true; // TB19.6 "Frame Generation Off On Low Memory": released when video memory runs out
		std::string frame_generation_method; // "Frame Generation Method": FSR3 (empty: the default), the only method (ps5_framegen.h)
		u32 swapchain_images = 0;           // TB11 "Swapchain Images": 0 the fewest the display allows (ps5/video/ps5_latency.h), or that many
		bool match_display_refresh = true;  // TB11 "Match Display Refresh": RPCS3's vblank and 30/60 fps limits follow a 59.94 Hz display
		u32 hang_watch_seconds = 8;         // m73c "Hang Watch Seconds": a running game without a frame that long gets its threads logged (0 off)
		u32 hang_watch_test_seconds = 0;    // m73c "Hang Watch Test Seconds": one snapshot that long after the first frame anyway (0 off)
		u32 busy_wait_scale = 100;          // m62 "Busy Wait Scale": RPCS3's spin waits in percent of their ticks (util/asm.hpp)
		u32 thread_count = 0;               // m62 "Thread Count": what utils::get_thread_count() answers, 0 the system's (util/sysinfo.hpp)
		bool spu_reservation_waiter = true; // m62 "SPU Reservation Waiter" (rpcs3/Emu/Cell/SPUThread.cpp)
		u32 spu_rsv_commit = 0;             // "SPU Reservation Commit": Lock (0, RPCS3's) or CAS16 (1) (ps5/platform/ps5_rsv_commit.h)
		u32 spu_rsv_stats_seconds = 0;      // "SPU Reservation Stats Seconds": an [RSV] line that often (0: at a switch and at the game's end)
		bool spu_rsv_inaccurate_lock = false; // "SPU Reservation Inaccurate One-Block Lock" (diagnostic, ps5/platform/ps5_rsv_commit.h)
		bool spu_rsv_put_watch = false;       // "SPU Reservation PUT Watch" (v3.3 diagnostic, ps5/platform/ps5_rsv_commit.h)
		bool spu_rsv_putlluc_cas16 = false;   // "SPU Reservation PUTLLUC CAS16" (v3.7): one-block SPU PUTLLUCs by CMPXCHG16B too, in CAS16 mode
		bool spu_rsv_putlluc_watch = false;   // "SPU Reservation PUTLLUC Watch" (v3.7 diagnostic)
		std::string spu_rsv_spurs_hle_titles; // "SPU Reservation SPURS HLE Titles" (v3.5): "<TITLE> ..."
		std::string spu_rsv_lock_lines;       // "SPU Reservation Lock Lines" (v3.5): "<TITLE>:<line> ..."
		ps5::trophies::popups trophy_popups = ps5::trophies::popups::system; // "Trophy Popups": how an earned trophy is announced (ps5/platform/ps5_trophies.h);
		                                                                      // the launcher's "Trophy pop-ups" setting decides for the games it starts
		std::vector<ps5::memtools::watch> watches; // m45 "Watch": values whose changes go to the log
		std::vector<std::pair<std::string, u64>> thread_cpus; // "Thread CPUs": a map of thread-name text to a CPU mask
		u64 other_threads_cpus = 0;     // "Other Threads CPUs": the mask of every other named thread (0: where the console puts them)
		bool spu_spread = false;        // m28 "SPU Placement: Spread": each SPU thread on a core of its own (ps5/threading/ps5_thread.h)
		bool spu_spread_main = false;   // m48 "SPU Placement: Spread Main": the main PPU thread alone on the last whole core
		std::string host_profile_threads; // m31 "Host Profile Threads": texts of thread names whose host code a game's run samples (ps5/platform/ps5_hostprof.h); empty: off
		u32 host_profile_start_seconds = 75; // "Host Profile Start Seconds": how long into a game it starts
		u32 host_profile_seconds = 30;       // "Host Profile Seconds": how long it samples
		u32 host_profile_period_us = 1000;   // "Host Profile Period Us": between two samples of a thread
		u32 host_profile_code_functions = 48; // AI-assisted (2026-11-04): "Host Profile Code Functions": the hottest functions whose code it keeps
		u32 host_profile_code_mb = 8;         // "Host Profile Code MB": at most this much code
		u32 host_profile_stall_us = 0;        // AI-assisted (2026-11-04): "Host Profile Stall Us" (diagnostic): a busy wait that long per sample
		bool spu_insert_select = true;       // m34 "SPU Insert Lowering": Select (an insertion at a variable index as a compare and a blend) or Stack (LLVM's own)
		bool spu_fast_returns = false;       // m35 "SPU Fast Returns": a return in Safe mode enters the program after the call directly
		bool spu_float_check = false;        // m36 "SPU Float Check": count the infinities and NaNs of Approximate float instructions
		std::string spu_extra_passes;        // m42 "SPU Extra Passes": LLVM function passes after RPCS3's own (empty: none)
		std::string llvm_options;            // m48 "LLVM Options": LLVM command-line options (ps5_llvm_symbols.h), empty: none
		bool spu_narrow_stores = false;      // m42 "SPU Narrow Stores": a quadword load, insertion and store back as the element's own store
		bool large_pages = false;            // m49 "Large Pages": guest memory in the kernel's 2 MiB pages where it can (ps5/memory/vm_ps5.h)
		bool large_heap = false;             // round 2 "Large Heap": the title heap's new segments in 2 MiB pages (ps5/memory/ps5_large_heap.h)
		bool savestate_patches = false;      // m56 "Savestate Patches": a game booted from a savestate gets its patches (patch.yml) too
		bool recommended_patches = false;    // "Recommended Patches": a boot.txt run (no launcher to decide) gets the patches of the recommended list (game_patches/patch_defaults.tsv)
		u32 large_commits = 0;               // m50 "Large Commits": commits of 2 MiB or more (the JIT's code, the PPU's function table) likewise:
		                                     // false (0), true (1), Data (2: not executable) or Code (3)
		bool vulkan = false;        // "Renderer: Vulkan" (a build with RPCS3_PS5_VULKAN); otherwise the Null renderer
		ps5::launcher::settings launcher; // "Launcher", "Game Folders": the launcher that runs when there is no boot.txt
		std::vector<config_step> steps; // changes of RPCS3's configuration during a game, in the order of their times
		// m69 "Title Steps": a game's own steps, by title ID, in place of "Steps" while that game runs (MW2's SPU threads on six cores:
		// 45.1 fps at the test spot against 43.7 with Spread Main, which GTA IV keeps).
		std::map<std::string, std::vector<config_step>> title_steps;
		// m69 "Driver Environment": environment variables set before the renderer and the launcher's display start, for the Vulkan
		// driver (RADV reads RADV_THREADED_RECORDING, RADV_DEBUG, MESA_* when a device is made). Names of RADV_, MESA_, ACO_ or AMD_ only.
		std::vector<std::pair<std::string, std::string>> driver_environment;
		// m70 "Usleep Rules": a game's usleep from one place, asking for one time, sleeps another (ps5/platform/ps5_timing.h).
		std::vector<ps5::timing::usleep_rule> usleep_rules;
		// PS5SX3 TB18.1 "Input Guard Until DRM Check": the games whose pad input is held back from their first pad read until their first DRM
		// check, 15 s at the most (ps5/input/ps5_input_guard.h; the title ships the list in ps5-defaults.yml).
		std::set<std::string> input_guard_titles;
		// PS5SX3 TB18.9 "Title Folder Writes": the games whose folders and non-replacing renames are the title's own calls, as up to TB18, not
		// the PS5SX3 Helper's (ps5/platform/ps5_title_folder_writes.h; the title ships the list in ps5-defaults.yml: PlayStation Home).
		std::set<std::string> title_folder_writes_titles;
		// PS5SX3 TB19.5 "FIFO GET Read Pointer Games": the games that get upstream RPCS3 #19606's FIFO GET (ps5/platform/ps5_fifo_get.h; the
		// title ships the list in ps5-defaults.yml: Need for Speed: The Run).
		std::set<std::string> fifo_get_titles;
	};

	// "Core/PPU Threads = 4, Core/Sleep Timers Accuracy = As Host": the leaves of a settings map on one line.
	void flatten_settings(const YAML::Node& node, const std::string& path, std::string& out)
	{
		if (node.IsMap())
		{
			for (const auto& pair : node)
			{
				flatten_settings(pair.second, path.empty() ? pair.first.Scalar() : path + "/" + pair.first.Scalar(), out);
			}

			return;
		}

		out += (out.empty() ? "" : ", ") + path + " = " + (node.IsScalar() ? node.Scalar() : std::string("(a list)"));
	}

	void read_seconds(const YAML::Node& section, const char* key, u32& out)
	{
		if (const YAML::Node node = section[key]; node && node.IsScalar())
		{
			u64 v = 0;

			if (try_to_uint64(&v, node.Scalar(), 0, 24 * 3600))
			{
				out = static_cast<u32>(v);
			}
			else
			{
				ps5::log::error("CFG", "ps5.yml: PS5/%s must be a number of seconds, not '%s'", key, node.Scalar().c_str());
			}
		}
	}

	// A yes or no in a setting of the PS5 section.
	void read_flag(const YAML::Node& section, const char* key, bool& out)
	{
		if (const YAML::Node node = section[key]; node && node.IsScalar())
		{
			const std::string& v = node.Scalar();

			if (v == "true" || v == "True" || v == "yes" || v == "on" || v == "1")
			{
				out = true;
			}
			else if (v == "false" || v == "False" || v == "no" || v == "off" || v == "0")
			{
				out = false;
			}
			else
			{
				ps5::log::error("CFG", "ps5.yml: PS5/%s must be true or false, not '%s'", key, v.c_str());
			}
		}
	}

	// A count in a setting of the PS5 section (at most `max`).
	void read_count(const YAML::Node& section, const char* key, u32& out, u64 max)
	{
		if (const YAML::Node node = section[key]; node && node.IsScalar())
		{
			u64 v = 0;

			if (try_to_uint64(&v, node.Scalar(), 0, max))
			{
				out = static_cast<u32>(v);
			}
			else
			{
				ps5::log::error("CFG", "ps5.yml: PS5/%s must be a number from 0 to %llu, not '%s'", key, static_cast<unsigned long long>(max), node.Scalar().c_str());
			}
		}
	}

	// A CPU mask: "0x0fff" or a decimal number, 1 to 0x1fff (the title's CPUs are 0 to 12); with `zero_ok` also 0, which a step or a
	// test mode uses to go back to the default.
	// m28: "SPU Placement": Spread (each SPU thread on a core of its own: the first CPU of each whole core, 0 2 4 6 8 10) or Off.
	// m48: "Spread Main": the spread with the game's main PPU thread alone on the last whole core (CPU 10, its sibling 11 left free) from
	// the spread's late part on; the SPU threads then get 0 2 4 6 8 and 9, so a sixth SPU thread (GTA IV's audio SPURS, the last group)
	// shares the fifth one's core. GTA IV's heavy street: 29.5 fps against 28.0 with the plain spread, 6 of 7 alternating visits (e10).
	bool parse_spu_placement(const std::string& text, bool& spread, bool& main_core)
	{
		if (text == "Spread" || text == "spread" || text == "true" || text == "on")
		{
			spread = true;
			main_core = false;
			return true;
		}

		if (text == "Spread Main" || text == "spread main" || text == "SpreadMain")
		{
			spread = true;
			main_core = true;
			return true;
		}

		if (text == "Off" || text == "off" || text == "false" || text == "None" || text == "none")
		{
			spread = false;
			main_core = false;
			return true;
		}

		return false;
	}

	std::vector<int> spread_cpus(u64 usable, bool main_core = false)
	{
		std::vector<int> cpus;

		for (int cpu = 0; cpu <= 10; cpu += 2)
		{
			if ((usable >> cpu & 1) && (usable >> (cpu + 1) & 1))
			{
				cpus.push_back(cpu);
			}
		}

		// m48: the last whole core is the main thread's; its SPU place goes to the sibling of the core before it.
		if (main_core && cpus.size() >= 3)
		{
			cpus.pop_back();
			cpus.push_back(cpus.back() + 1);
		}

		return cpus;
	}

	bool read_mask(const YAML::Node& node, const std::string& what, u64& out, bool zero_ok = false)
	{
		const std::string text = node && node.IsScalar() ? node.Scalar() : std::string{};
		char* end = nullptr;
		const unsigned long long value = text.empty() ? 0 : std::strtoull(text.c_str(), &end, 0);

		if (text.empty() || !end || *end != '\0' || (value < 1 && !zero_ok) || value > 0x1fff)
		{
			ps5::log::error("CFG", "ps5.yml: %s must be a CPU mask (0x1 to 0x1fff%s), not '%s'", what.c_str(), zero_ok ? ", or 0 for the default" : "", text.c_str());
			out = 0;
			return false;
		}

		out = value;
		return true;
	}

	// "Thread CPUs": a map of thread-name text to a CPU mask (the first entry whose text is in a thread's name wins); {} names none.
	std::vector<std::pair<std::string, u64>> read_thread_cpus(const YAML::Node& cpus, const std::string& what)
	{
		std::vector<std::pair<std::string, u64>> out;

		for (const auto& item : cpus)
		{
			u64 mask = 0;

			if (item.first.IsScalar() && read_mask(item.second, what + "/" + item.first.Scalar(), mask))
			{
				out.emplace_back(item.first.Scalar(), mask);
			}
		}

		return out;
	}

	// m70: "Usleep Rules" (ps5/platform/ps5_timing.h): a list of rule lines; the ones that are not rules are logged and left out.
	void read_usleep_rules(const YAML::Node& node, const std::string& what, std::vector<ps5::timing::usleep_rule>& out)
	{
		out.clear();

		if (!node.IsSequence())
		{
			ps5::log::error("CFG", "ps5.yml: %s must be a list of \"<title ID> <return address> <us asked> <us slept>\" lines; it is ignored", what.c_str());
			return;
		}

		for (const YAML::Node& item : node)
		{
			ps5::timing::usleep_rule rule;
			std::string error;

			if (!item.IsScalar() || !ps5::timing::parse_usleep_rule(item.Scalar(), rule, error))
			{
				ps5::log::error("CFG", "ps5.yml: %s: '%s' is not a rule (%s); it is ignored", what.c_str(), item.IsScalar() ? item.Scalar().c_str() : "?",
					error.empty() ? "not a line" : error.c_str());
				continue;
			}

			out.push_back(std::move(rule));
		}
	}

	std::string read_text(const std::string& path)
	{
		fs::file f(path);
		return f ? f.to_string() : std::string{};
	}

	frontend_settings load_frontend_settings(const std::string& text)
	{
		frontend_settings s;

		if (text.empty())
		{
			return s;
		}

		auto [root, error] = yaml_load(text);

		if (!error.empty())
		{
			ps5::log::error("CFG", "ps5.yml: %s", error.c_str());
			return s;
		}

		if (const YAML::Node ps5 = root["PS5"]; ps5 && ps5.IsMap())
		{
			read_seconds(ps5, "Idle Seconds", s.idle_seconds);
			read_seconds(ps5, "Boot Seconds", s.boot_seconds);
			read_seconds(ps5, "Game Seconds", s.game_seconds);
			read_seconds(ps5, "Progress Seconds", s.progress_seconds);
#ifdef HAVE_VULKAN
			u32 screenshot_seconds = 0;
			read_seconds(ps5, "Screenshot Seconds", screenshot_seconds);
			ps5::video::screenshot_seconds = screenshot_seconds;
#endif
			read_seconds(ps5, "Profile Seconds", s.profile_seconds);
			read_flag(ps5, "Profile GPU", s.profile_gpu);
			read_flag(ps5, "Vulkan Command Worker", s.vulkan_command_worker);
			read_count(ps5, "Write Buffer KB", s.write_buffer_kb, 16 * 1024);
			read_count(ps5, "System Cache In Memory MB", s.syscache_memory_mb, 2048); // TB8: the caches hold 2 GiB at the most, as on a PS3
			read_count(ps5, "System Cache Memory Floor MB", s.syscache_floor_mb, 12 * 1024);
			read_count(ps5, "System Cache Grow Headroom MB", s.syscache_grow_headroom_mb, 12 * 1024);
			read_count(ps5, "Audio Grain Frames", s.audio_grain_frames, 2048);
			read_flag(ps5, "Precise Usleep", s.precise_usleep);
			read_flag(ps5, "Precise Audio Waits", s.precise_audio_waits);

			if (const YAML::Node node = ps5["Sleep Way"]; node && node.IsScalar())
			{
				s.sleep_way = node.Scalar();
			}

			// PS5SX3 TB14: where the game data folder is (ps5/filesystem/ps5_hdd0.h), checked when it is applied.
			if (const YAML::Node node = ps5["Game Data Folder"]; node && node.IsScalar())
			{
				s.game_data_folder = node.Scalar();
			}

			// A list of SPU programs: one string (blanks or commas between the names) or a YAML sequence of them.
			const auto read_programs = [&](const char* key, std::string& out)
			{
				if (const YAML::Node node = ps5[key]; node && node.IsScalar())
				{
					out = node.Scalar();
				}
				else if (node && node.IsSequence())
				{
					for (const YAML::Node& item : node)
					{
						if (item.IsScalar())
						{
							out += item.Scalar() + " ";
						}
					}
				}
			};

			read_programs("SPU Approximate Programs", s.spu_approximate);
			read_flag(ps5, "SPU Approximate Programs Shipped", s.spu_approximate_shipped);
			read_programs("SPU Accurate Programs", s.spu_accurate);
			read_programs("SPU Inaccurate Programs", s.spu_inaccurate);
			read_programs("SPU Relaxed Programs", s.spu_relaxed);
			read_programs("SPU Reservation SPURS HLE Titles", s.spu_rsv_spurs_hle_titles); // AI-assisted (2026-11-04, v3.5)
			read_programs("SPU Reservation Lock Lines", s.spu_rsv_lock_lines);

			for (const char* key : {"SPU Reservation SPURS HLE Titles", "SPU Reservation Lock Lines"})
			{
				if (const YAML::Node node = ps5[key]; node && node.IsMap())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/%s must be one string or a list of strings (\"BCES01741:0x009b5100 ...\"), not a map: ignored", key);
				}
			}
			if (const YAML::Node node = ps5["Audio SPU Core"]; node && node.IsScalar() && !parse_audio_place(node.Scalar(), s.audio_spu_core))
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Audio SPU Core must be Core (or true), Thread or Off (or false), not '%s'", node.Scalar().c_str());
			}

			if (const YAML::Node node = ps5["Thread Priorities"]; node && node.IsScalar() && !parse_priority_scheme(node.Scalar(), s.priorities))
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Thread Priorities must be POSIX or Console, not '%s'", node.Scalar().c_str());
			}

			{
				u32 high = static_cast<u32>(s.high_priority);
				u32 low = static_cast<u32>(s.low_priority);
				read_count(ps5, "High Priority", high, 767);
				read_count(ps5, "Low Priority", low, 767);
				s.high_priority = static_cast<int>(std::max<u32>(high, 256));
				s.low_priority = static_cast<int>(std::max<u32>(low, 256));
			}

			read_seconds(ps5, "Test Mode Seconds", s.test_mode_seconds);
			read_count(ps5, "Test Mode Text Seconds", s.test_mode_text_seconds, 3600); // m75
			read_flag(ps5, "Bench Notifications", s.bench_notifications);
			read_flag(ps5, "SDATA Plain Opens", s.plain_sdata); // m78
			read_flag(ps5, "Log Upload", s.log_upload);

			// 2026-10-07: trophies (ps5/platform/ps5_trophies.h).
			if (const YAML::Node node = ps5["Trophy Popups"]; node && node.IsScalar() && !ps5::trophies::parse_popups(node.Scalar(), s.trophy_popups))
			{
				ps5::log::error("CFG", "ps5.yml: PS5/Trophy Popups must be system, overlay, both or off, not '%s': system", node.Scalar().c_str());
			}
			read_seconds(ps5, "Save State Touch Seconds", s.save_state_touch_seconds);
			read_seconds(ps5, "Memory Dump Seconds", s.memory_dump_seconds);

			// m58: the RSX thread's fast paths (ps5/video/ps5_rsx_fast.h).
			if (const YAML::Node node = ps5["RSX Fast Paths"]; node && node.IsScalar())
			{
				std::string error;

				if (!ps5::rsxfast::parse(node.Scalar(), s.rsx_fast, error))
				{
					ps5::log::error("CFG", "ps5.yml: PS5/RSX Fast Paths: %s; none are on", error.c_str());
					s.rsx_fast = 0;
				}
			}

			read_count(ps5, "RSX Offload Min Bytes", s.rsx_offload_min_bytes, 1u << 24); // m70
			read_count(ps5, "RSX Stream Copy Min Bytes", s.rsx_stream_copy_min_bytes, 1u << 24); // v3.9
			read_count(ps5, "RSX Early Submit Draws", s.rsx_early_submit_draws, 1u << 20); // ps5sx3-tod-rsx round 5
			read_flag(ps5, "Fast System Time", s.fast_system_time); // v3.9

			read_flag(ps5, "Env Probe", s.env_probe); // m59
			read_flag(ps5, "Fast Clock", s.fast_clock); // m61
			read_flag(ps5, "Frame Generation", s.frame_generation); // m73
			read_count(ps5, "Frame Generation Limit", s.frame_generation_limit, 60); // m73b
			read_count(ps5, "Frame Generation Multiplier", s.frame_generation_multiplier, 4); // m74
			read_flag(ps5, "Frame Generation Debug", s.frame_generation_debug); // m73b
			read_flag(ps5, "Frame Generation Off On Low Memory", s.frame_generation_off_on_low_memory); // TB19.6

			// The method (checked where it is used: ps5_framegen.h is in the Vulkan builds only)
			if (const YAML::Node node = ps5["Frame Generation Method"]; node && node.IsScalar())
			{
				s.frame_generation_method = node.Scalar();
			}

			read_count(ps5, "Swapchain Images", s.swapchain_images, 8); // TB11
			read_flag(ps5, "Match Display Refresh", s.match_display_refresh); // TB11
			read_count(ps5, "Hang Watch Seconds", s.hang_watch_seconds, 600); // m73c
			read_count(ps5, "Hang Watch Test Seconds", s.hang_watch_test_seconds, 36000); // m73c

			// m62: RPCS3's spin and thread-count heuristics, sized for the console.
			read_count(ps5, "Busy Wait Scale", s.busy_wait_scale, 400);
			read_count(ps5, "Thread Count", s.thread_count, 64);
			read_flag(ps5, "SPU Reservation Waiter", s.spu_reservation_waiter);

			// AI-assisted (2026-11-04): how SPU PUTLLCs commit with Accurate SPU Reservations on (ps5/platform/ps5_rsv_commit.h).
			if (const YAML::Node node = ps5["SPU Reservation Commit"]; node && node.IsScalar() && !ps5::rsv::parse_mode(node.Scalar(), s.spu_rsv_commit))
			{
				ps5::log::error("CFG", "ps5.yml: PS5/SPU Reservation Commit must be Lock or CAS16, not '%s': Lock", node.Scalar().c_str());
			}

			read_count(ps5, "SPU Reservation Stats Seconds", s.spu_rsv_stats_seconds, 3600);
			read_flag(ps5, "SPU Reservation Inaccurate One-Block Lock", s.spu_rsv_inaccurate_lock);
			read_flag(ps5, "SPU Reservation PUT Watch", s.spu_rsv_put_watch);
			read_flag(ps5, "SPU Reservation PUTLLUC CAS16", s.spu_rsv_putlluc_cas16); // AI-assisted (2026-11-04, v3.7)
			read_flag(ps5, "SPU Reservation PUTLLUC Watch", s.spu_rsv_putlluc_watch);

			// m57: the frame profiler (ps5/platform/ps5_frameprof.h).
			read_flag(ps5, "Frame Profile", s.frame_profile.on);
			read_count(ps5, "Frame Profile Seconds", s.frame_profile.report_seconds, 3600);
			read_count(ps5, "Frame Profile Slow Ms", s.frame_profile.slow_ms, 10000);
			read_flag(ps5, "Frame Profile Threads", s.frame_profile.threads);
			read_flag(ps5, "Frame Profile CSV", s.frame_profile.csv);
			read_flag(ps5, "Frame Profile Targets", s.frame_profile.targets); // m70

			// m79: the session log (ps5/platform/ps5_sessionlog.h).
			read_flag(ps5, "Session Log", s.session_log.on);
			read_count(ps5, "Session Log Keep", s.session_log.keep, 1000);
			read_count(ps5, "Session Log Stutter Ms", s.session_log.stutter_ms, 10000);
			read_flag(ps5, "Session Log Threads", s.session_log.threads);

			// m52: frame dumps (ps5/video/ps5_framedump.h).
			read_count(ps5, "Frame Dump Frames", s.frame_dump.frames, 600);
			read_count(ps5, "Frame Dump Before Ms", s.frame_dump.before_ms, 10000);
			read_count(ps5, "Frame Dump Width", s.frame_dump.width, 3840);

			if (const YAML::Node list = ps5["Frame Dump At Seconds"]; list && list.IsSequence())
			{
				for (const auto& item : list)
				{
					char* end = nullptr;
					const double v = item.IsScalar() ? std::strtod(item.Scalar().c_str(), &end) : -1;

					if (item.IsScalar() && end && !*end && v >= 0 && v <= 86400)
					{
						s.frame_dump.at_seconds.push_back(v);
					}
					else
					{
						ps5::log::error("CFG", "ps5.yml: an entry of PS5/Frame Dump At Seconds is ignored: it must be a number of seconds");
					}
				}

				std::sort(s.frame_dump.at_seconds.begin(), s.frame_dump.at_seconds.end());
			}

			// m45: the timed dumps and the watched values.
			if (const YAML::Node list = ps5["Memory Dump At Seconds"]; list && list.IsSequence())
			{
				for (const auto& item : list)
				{
					char* end = nullptr;
					const unsigned long v = item.IsScalar() ? std::strtoul(item.Scalar().c_str(), &end, 10) : 0;

					if (item.IsScalar() && end && !*end && v <= 86400)
					{
						s.memory_dump_at.push_back(static_cast<u32>(v));
					}
					else
					{
						ps5::log::error("CFG", "ps5.yml: an entry of PS5/Memory Dump At Seconds is ignored: it must be a number of seconds");
					}
				}

				std::sort(s.memory_dump_at.begin(), s.memory_dump_at.end());
			}

			// m76: RSX captures at fixed times (rpcs3/Emu/RSX/Capture; replayed by Emulator::BootRsxCapture).
			if (const YAML::Node list = ps5["RSX Capture At Seconds"]; list && list.IsSequence())
			{
				for (const auto& item : list)
				{
					char* end = nullptr;
					const double v = item.IsScalar() ? std::strtod(item.Scalar().c_str(), &end) : -1;

					if (item.IsScalar() && end && !*end && v >= 0 && v <= 86400)
					{
						s.rsx_capture_at.push_back(v);
					}
					else
					{
						ps5::log::error("CFG", "ps5.yml: an entry of PS5/RSX Capture At Seconds is ignored: it must be a number of seconds");
					}
				}

				std::sort(s.rsx_capture_at.begin(), s.rsx_capture_at.end());
			}

			if (const YAML::Node list = ps5["Watch"]; list && list.IsSequence())
			{
				for (const auto& item : list)
				{
					ps5::memtools::watch w;
					std::string why;

					if (item.IsScalar() && ps5::memtools::parse_watch(item.Scalar(), w, why))
					{
						s.watches.push_back(std::move(w));
					}
					else
					{
						ps5::log::error("CFG", "ps5.yml: an entry of PS5/Watch is ignored: %s", item.IsScalar() ? why.c_str() : "it must be a text");
					}
				}
			}

			if (const YAML::Node list = ps5["Freeze"]; list && list.IsSequence())
			{
				for (const auto& item : list)
				{
					ps5::memtools::freeze f;
					std::string why;

					if (item.IsScalar() && ps5::memtools::parse_freeze(item.Scalar(), f, why))
					{
						s.freezes.push_back(std::move(f));
					}
					else
					{
						ps5::log::error("CFG", "ps5.yml: an entry of PS5/Freeze is ignored: %s", item.IsScalar() ? why.c_str() : "it must be a text");
					}
				}
			}

			// m31: the host profile (ps5/platform/ps5_hostprof.h).
			if (const YAML::Node node = ps5["Host Profile Threads"]; node && node.IsScalar())
			{
				s.host_profile_threads = node.Scalar();
			}
			else if (node && node.IsSequence())
			{
				for (const YAML::Node& item : node)
				{
					if (item.IsScalar())
					{
						s.host_profile_threads += item.Scalar() + ",";
					}
				}
			}

			read_seconds(ps5, "Host Profile Start Seconds", s.host_profile_start_seconds);

			if (const YAML::Node node = ps5["SPU Insert Lowering"]; node && node.IsScalar())
			{
				const std::string v = node.Scalar();

				if (v == "Select" || v == "select")
				{
					s.spu_insert_select = true;
				}
				else if (v == "Stack" || v == "stack")
				{
					s.spu_insert_select = false;
				}
				else
				{
					ps5::log::error("CFG", "ps5.yml: PS5/SPU Insert Lowering must be Select or Stack, not '%s'", v.c_str());
				}
			}
			read_flag(ps5, "SPU Narrow Stores", s.spu_narrow_stores);
			read_flag(ps5, "Large Pages", s.large_pages);
			read_flag(ps5, "Large Heap", s.large_heap);
			read_flag(ps5, "Savestate Patches", s.savestate_patches);
			read_flag(ps5, "Recommended Patches", s.recommended_patches);
			if (const YAML::Node node = ps5["Large Commits"]; node && node.IsScalar())
			{
				const std::string v = node.Scalar();

				if (v == "false" || v == "False" || v == "off" || v == "Off")
					s.large_commits = 0;
				else if (v == "true" || v == "True" || v == "on" || v == "On" || v == "All")
					s.large_commits = 1;
				else if (v == "Data" || v == "data")
					s.large_commits = 2;
				else if (v == "Code" || v == "code")
					s.large_commits = 3;
				else
					ps5::log::error("CFG", "ps5.yml: PS5/Large Commits must be false, true, Data or Code, not '%s'", v.c_str());
			}
			if (const YAML::Node node = ps5["LLVM Options"]; node && node.IsScalar())
			{
				s.llvm_options = node.Scalar();
			}
			if (const YAML::Node node = ps5["SPU Extra Passes"]; node && node.IsScalar())
			{
				// "Off", "none" or empty: none. Anything else is handed to LLVM's pipeline parser when a program compiles.
				const std::string v = node.Scalar();
				s.spu_extra_passes = (v == "Off" || v == "off" || v == "none" || v == "None") ? std::string{} : v;
			}
			if (const YAML::Node node = ps5["SPU Float Check"]; node && node.IsScalar())
			{
				const std::string v = node.Scalar();

				if (v == "true" || v == "True" || v == "on" || v == "On")
				{
					s.spu_float_check = true;
				}
				else if (v == "false" || v == "False" || v == "off" || v == "Off")
				{
					s.spu_float_check = false;
				}
				else
				{
					ps5::log::error("CFG", "ps5.yml: PS5/SPU Float Check must be true or false, not '%s'", v.c_str());
				}
			}

			if (const YAML::Node node = ps5["SPU Fast Returns"]; node && node.IsScalar())
			{
				const std::string v = node.Scalar();

				if (v == "true" || v == "True" || v == "on" || v == "On")
				{
					s.spu_fast_returns = true;
				}
				else if (v == "false" || v == "False" || v == "off" || v == "Off")
				{
					s.spu_fast_returns = false;
				}
				else
				{
					ps5::log::error("CFG", "ps5.yml: PS5/SPU Fast Returns must be true or false, not '%s'", v.c_str());
				}
			}
			read_seconds(ps5, "Host Profile Seconds", s.host_profile_seconds);
			read_count(ps5, "Host Profile Period Us", s.host_profile_period_us, 100000);
			read_count(ps5, "Host Profile Code Functions", s.host_profile_code_functions, 20000);
			read_count(ps5, "Host Profile Code MB", s.host_profile_code_mb, 96);
			read_count(ps5, "Host Profile Stall Us", s.host_profile_stall_us, 900);

			if (const YAML::Node modes = ps5["Test Modes"]; modes && modes.IsSequence())
			{
				for (const YAML::Node& mode : modes)
				{
					const YAML::Node set = mode.IsMap() ? mode["Set"] : YAML::Node();

					if (!mode.IsMap() || !set || !set.IsMap())
					{
						ps5::log::error("CFG", "ps5.yml: an entry of PS5/Test Modes needs a \"Set\" map (and a \"Name\"); it is ignored");
						continue;
					}

					test_mode parsed;
					parsed.name = mode["Name"] && mode["Name"].IsScalar() ? mode["Name"].Scalar() : fmt::format("mode %zu", s.test_modes.size() + 1);
					parsed.set.yaml = YAML::Dump(set);
					flatten_settings(set, {}, parsed.set.what);
					s.test_modes.push_back(std::move(parsed));
				}
			}

			if (const YAML::Node node = ps5["SPU Placement"]; node && node.IsScalar())
			{
				if (!parse_spu_placement(node.Scalar(), s.spu_spread, s.spu_spread_main))
				{
					ps5::log::error("CFG", "ps5.yml: PS5/SPU Placement must be Spread, Spread Main or Off, not '%s'", node.Scalar().c_str());
				}
			}

			if (const YAML::Node cpus = ps5["Thread CPUs"]; cpus && cpus.IsMap())
			{
				s.thread_cpus = read_thread_cpus(cpus, "PS5/Thread CPUs");
			}

			if (const YAML::Node node = ps5["Other Threads CPUs"])
			{
				read_mask(node, "PS5/Other Threads CPUs", s.other_threads_cpus);
			}
			s.launcher = ps5::launcher::read_settings(ps5);
			s.launcher.game_notifications = s.bench_notifications;

			// A list of steps ("Steps", or a game's under "Title Steps"), in the order of their times.
			const auto read_steps = [](const YAML::Node& list, const std::string& where, std::vector<config_step>& out)
			{
				for (const YAML::Node& step : list)
				{
					const YAML::Node set = step.IsMap() ? step["Set"] : YAML::Node();

					if (!step.IsMap() || !step["After Seconds"] || !set || !set.IsMap())
					{
						ps5::log::error("CFG", "ps5.yml: an entry of %s needs \"After Seconds\" and a \"Set\" map of RPCS3 settings; it is ignored", where.c_str());
						continue;
					}

					config_step parsed;
					read_seconds(step, "After Seconds", parsed.after_seconds);
					parsed.yaml = YAML::Dump(set);
					flatten_settings(set, {}, parsed.what);
					out.push_back(std::move(parsed));
				}

				std::stable_sort(out.begin(), out.end(), [](const config_step& a, const config_step& b) { return a.after_seconds < b.after_seconds; });
			};

			if (const YAML::Node steps = ps5["Steps"]; steps && steps.IsSequence())
			{
				read_steps(steps, "PS5/Steps", s.steps);
			}

			// m69: "Title Steps": a map of title IDs (BLUS30377) to lists of steps; a game named there runs its own list instead of
			// "Steps" (an empty list: no steps at all).
			if (const YAML::Node titles = ps5["Title Steps"])
			{
				if (!titles.IsMap())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Title Steps must be a map of title IDs to lists of steps; it is ignored");
				}
				else
				{
					for (const auto& item : titles)
					{
						std::string id = item.first.IsScalar() ? item.first.Scalar() : std::string();
						bool ok = id.size() == 9;

						for (char& c : id)
						{
							c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
							ok = ok && std::isalnum(static_cast<unsigned char>(c));
						}

						if (!ok || !(item.second.IsSequence() || item.second.IsNull()))
						{
							ps5::log::error("CFG", "ps5.yml: PS5/Title Steps/%s: a title ID (9 letters and digits) with a list of steps is needed; it is ignored",
								item.first.IsScalar() ? item.first.Scalar().c_str() : "?");
							continue;
						}

						std::vector<config_step> list;

						if (item.second.IsSequence())
						{
							read_steps(item.second, "PS5/Title Steps/" + id, list);
						}

						s.title_steps[id] = std::move(list);
					}
				}
			}

			// m69: "Driver Environment": a map of environment variables for the Vulkan driver.
			if (const YAML::Node env = ps5["Driver Environment"])
			{
				if (!env.IsMap())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Driver Environment must be a map of names to values; it is ignored");
				}
				else
				{
					for (const auto& item : env)
					{
						const std::string name = item.first.IsScalar() ? item.first.Scalar() : std::string();
						bool ok = !name.empty() && (name.starts_with("RADV_") || name.starts_with("MESA_") || name.starts_with("ACO_") || name.starts_with("AMD_"));

						for (char c : name)
						{
							ok = ok && ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_');
						}

						if (!ok || !item.second.IsScalar())
						{
							ps5::log::error("CFG", "ps5.yml: PS5/Driver Environment/%s: a name of capitals, digits and _ that starts with RADV_, MESA_, ACO_ or AMD_, with "
								"one value, is needed; it is ignored", name.c_str());
							continue;
						}

						s.driver_environment.emplace_back(name, item.second.Scalar());
					}
				}
			}

			// m70: "Usleep Rules": a list of "<title ID> <return address> <us asked, 0 any> <us slept>".
			if (const YAML::Node rules = ps5["Usleep Rules"])
			{
				read_usleep_rules(rules, "PS5/Usleep Rules", s.usleep_rules);
			}

			// PS5SX3 TB18.1: "Input Guard Until DRM Check" (ps5/input/ps5_input_guard.h), title IDs read as the frame-generation lists are
			// (ps5/launcher/ps5_launcher_framegen.h: one text, spaces or commas between, or a YAML list of such texts).
			if (const YAML::Node node = ps5["Input Guard Until DRM Check"]; node)
			{
				size_t ignored = 0;

				if (node.IsScalar())
				{
					s.input_guard_titles = ps5::launcher::parse_title_list(node.Scalar(), &ignored);
				}
				else if (node.IsSequence())
				{
					for (const YAML::Node& item : node)
					{
						size_t bad = 0;

						if (item.IsScalar())
						{
							s.input_guard_titles.merge(ps5::launcher::parse_title_list(item.Scalar(), &bad));
						}

						ignored += bad;
					}
				}
				else if (!node.IsNull())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Input Guard Until DRM Check must be title IDs separated by spaces");
				}

				if (ignored)
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Input Guard Until DRM Check: %zu word(s) that are not title IDs left out", ignored);
				}
			}

			// PS5SX3 TB18.9: "Title Folder Writes" (ps5/platform/ps5_title_folder_writes.h), title IDs read the same way.
			if (const YAML::Node node = ps5["Title Folder Writes"]; node)
			{
				size_t ignored = 0;

				if (node.IsScalar() && (node.Scalar() == "all" || node.Scalar() == "All" || node.Scalar() == "ALL"))
				{
					// (every game: the shipped value since TB18.9, ps5_title_folder_writes.h)
					s.title_folder_writes_titles = {"*"};
				}
				else if (node.IsScalar())
				{
					s.title_folder_writes_titles = ps5::launcher::parse_title_list(node.Scalar(), &ignored);
				}
				else if (node.IsSequence())
				{
					for (const YAML::Node& item : node)
					{
						size_t bad = 0;

						if (item.IsScalar())
						{
							s.title_folder_writes_titles.merge(ps5::launcher::parse_title_list(item.Scalar(), &bad));
						}

						ignored += bad;
					}
				}
				else if (!node.IsNull())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Title Folder Writes must be title IDs separated by spaces");
				}

				if (ignored)
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Title Folder Writes: %zu word(s) that are not title IDs left out", ignored);
				}
			}

			// PS5SX3 TB19.5: "FIFO GET Read Pointer Games" (ps5/platform/ps5_fifo_get.h), title IDs read the same way ("all": every game).
			if (const YAML::Node node = ps5["FIFO GET Read Pointer Games"]; node)
			{
				size_t ignored = 0;

				if (node.IsScalar() && (node.Scalar() == "all" || node.Scalar() == "All" || node.Scalar() == "ALL"))
				{
					s.fifo_get_titles = {"*"};
				}
				else if (node.IsScalar())
				{
					s.fifo_get_titles = ps5::launcher::parse_title_list(node.Scalar(), &ignored);
				}
				else if (node.IsSequence())
				{
					for (const YAML::Node& item : node)
					{
						size_t bad = 0;

						if (item.IsScalar())
						{
							s.fifo_get_titles.merge(ps5::launcher::parse_title_list(item.Scalar(), &bad));
						}

						ignored += bad;
					}
				}
				else if (!node.IsNull())
				{
					ps5::log::error("CFG", "ps5.yml: PS5/FIFO GET Read Pointer Games must be title IDs separated by spaces");
				}

				if (ignored)
				{
					ps5::log::error("CFG", "ps5.yml: PS5/FIFO GET Read Pointer Games: %zu word(s) that are not title IDs left out", ignored);
				}
			}

			if (const YAML::Node node = ps5["Renderer"]; node && node.IsScalar())
			{
				const std::string& name = node.Scalar();

				if (name == "Vulkan" || name == "vulkan")
				{
					s.vulkan = true;
				}
				else if (name != "Null" && name != "null")
				{
					ps5::log::error("CFG", "ps5.yml: PS5/Renderer must be Null or Vulkan, not '%s'", name.c_str());
				}
			}
		}

		return s;
	}

	bool jit_self_test()
	{
		// A function in the global runtime (committed read-write-execute during static initialisation) ...
		const auto add42 = build_function_asm<u64 (*)(u64)>("ps5_jit_selftest", [](native_asm& c, native_args& args)
		{
			c.lea(asmjit::x86::rax, asmjit::x86::qword_ptr(args[0], 42));
			c.ret();
		});

		const u64 r1 = add42 ? add42(100) : 0;

		// ... and one in a jit_runtime, which commits its code pages on demand.
		static jit_runtime s_rt;
		const auto mul3 = build_function_asm<u64 (*)(u64)>("ps5_jit_selftest2", [](native_asm& c, native_args& args)
		{
			c.lea(asmjit::x86::rax, asmjit::x86::qword_ptr(args[0], args[0], 1));
			c.ret();
		}, &s_rt);

		const u64 r2 = mul3 ? mul3(7) : 0;

		ps5::log::info("JIT", "global runtime: f(100) = %llu (expected 142) at %p; jit_runtime: g(7) = %llu (expected 21) at %p",
			static_cast<unsigned long long>(r1), reinterpret_cast<const void*>(add42), static_cast<unsigned long long>(r2), reinterpret_cast<const void*>(mul3));

		return r1 == 142 && r2 == 21;
	}

	bool thread_self_test()
	{
		atomic_t<u64> counter{0};

		{
			named_thread worker("PS5 self-test", [&counter]()
			{
				for (u32 i = 0; i < 1000; i++)
				{
					counter++;
				}

				ps5::log::info("THREAD", "worker thread ran on CPU %d, affinity 0x%llx", sceKernelGetCurrentCpu(),
					static_cast<unsigned long long>(ps5::thread::get_affinity()));
			});

			worker();
		}

		ps5::log::info("THREAD", "worker counted to %llu (expected 1000)", static_cast<unsigned long long>(counter.load()));
		return counter == 1000;
	}

	// Serves the main-thread queue until the emulator has fully stopped (Kill finishes there: vm::close, the fixed
	// objects), at most `seconds`. True when it stopped.
	bool wait_until_stopped(u32 seconds)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);

		while (!Emu.IsStopped(true) && std::chrono::steady_clock::now() < deadline)
		{
			ps5::platform::run_main_thread_tasks();
			ps5::log::flush();
			std::this_thread::sleep_for(10ms);
		}

		return Emu.IsStopped(true);
	}

	// False when the emulator did not stop in time: a thread of the game is stuck (one that died on a fatal error while it held a lock the
	// others wait for, say), and the game's renderer still holds the console's screen. Nothing can be started again then.
	// PS5SX3 TB13: "in time" is the stop watchdog's whole wait and a little more (ps5_stop_rules.h; it was 10 s, the watchdog's first mark):
	// the watchdog decides, and closes the title itself when the threads never stop.
	bool stop_emulator()
	{
		if (Emu.IsStopped(true))
		{
			return true;
		}

		// PS5SX3 TB19: a game that exitspawned (an installer -> the game) left continuous mode on, which keeps its disc image loaded
		// through Kill(); RPCS3's Qt window is what resets it there. The launcher's stop is the game's end.
		Emu.SetContinuousMode(false);
		Emu.Kill(false);

		if (!wait_until_stopped(ps5::stop::stop_wait_total_seconds))
		{
			ps5::log::error("EMU", "the emulator did not stop within %u seconds", ps5::stop::stop_wait_total_seconds);
			return false;
		}

		return true;
	}

	// What the PS3 program says, for the log and for the person holding the controller. A PS3 program has two ways to
	// say something: the TTY (what printf() ends in; RPCS3 writes it to <root>/logs/TTY.log) and text files in its
	// game folder (RPCS3's own test programs write /dev_hdd0/game/TEST12345/USRDIR/log.txt instead). Both are copied
	// to the PS5 log, and each line is shown as a notification on the console's screen, so that a test run says what
	// happened where the person is looking: "PS3 says: Hello world from PS3". TTY.log is opened once per title start
	// and grows across boots.
	class program_output
	{
		std::string m_path = ps5::paths::logs_dir() + "TTY.log";
		u64 m_pos = 0;
		std::string m_partial;
		u32 m_lines = 0;   // of the current program
		u32 m_unshown = 0; // of the current program: lines that got no notification
		u32 m_toasts = 0;  // notifications so far, of all programs
		bool m_show = true; // PS5SX3 TB15.3: false for the launcher's games (their debug output is the log's only)

		// The text files a program may write (/dev_hdd0/game/<id>/USRDIR/*.txt and *.log), by path, with the time
		// and size they had when the program started: a file that differs afterwards is the program's output. (File
		// times have a resolution of a second, and the test programs take a tenth of one: a time limit would credit
		// a program with the file its predecessor wrote.)
		using file_state = std::pair<s64, u64>;
		std::map<std::string, file_state> m_files;

		static std::string games_dir()
		{
			return ps5::hdd0::current().folder + "/game"; // (PS5SX3 TB14: dev_hdd0 may be on a drive)
		}

		static std::map<std::string, file_state> scan_files()
		{
			std::map<std::string, file_state> files;
			const std::string games = games_dir();

			for (const auto& game : fs::dir(games))
			{
				if (!game.is_directory || game.name == "." || game.name == "..")
				{
					continue;
				}

				const std::string usrdir = games + "/" + game.name + "/USRDIR";

				for (const auto& file : fs::dir(usrdir))
				{
					if (!file.is_directory && (file.name.ends_with(".txt") || file.name.ends_with(".log")))
					{
						files[usrdir + "/" + file.name] = {file.mtime, file.size};
					}
				}
			}

			return files;
		}

		static constexpr u32 c_max_lines = 2000; // per program: a program printing in a loop must not flood klog
		static constexpr u32 c_max_toasts = 6;   // per title start: the screen is not a log
		static constexpr usz c_toast_chars = 100;
		static constexpr u64 c_max_file_bytes = 4096;

		// A line of the program's output: to the log, and to the screen while there is room.
		void emit(const char* channel, std::string_view line)
		{
			if (m_lines++ < c_max_lines)
			{
				ps5::log::info(channel, "%.*s", static_cast<int>(std::min<usz>(line.size(), 400)), line.data());
			}
			else if (m_lines == c_max_lines + 1)
			{
				ps5::log::info(channel, "[more output is in TTY.log only]");
			}

			if (line.find_first_not_of(" \t\r\n") == std::string_view::npos)
			{
				return;
			}

			if (!m_show || m_toasts >= c_max_toasts)
			{
				m_unshown++;
				return;
			}

			m_toasts++;

			// A program's bytes may be anything: only printable ASCII goes to the system's notification.
			std::string text = "PS3 says: ";

			for (const char c : line.substr(0, c_toast_chars))
			{
				text += (c >= 0x20 && c < 0x7f) ? c : '?';
			}

			ps5::platform::notify(text);
		}

		void emit_tty(std::string_view line)
		{
			emit("TTY", line);
		}

	public:
		// PS5SX3 TB15.3: a game the person chose on the shelf printed its debug lines on the screen as "PS3 says: ..."
		// (LittleBigPlanet 2: "SPU5: Setup to be the wrong number of channels!"). Only boot.txt's test programs show them.
		explicit program_output(bool show = true)
			: m_show(show)
		{
		}

		// From the current end of the file on (the next program's output only).
		void start()
		{
			const fs::file f(m_path);
			m_pos = f ? f.size() : 0;
			m_partial.clear();
			m_lines = 0;
			m_unshown = 0;
			m_files = scan_files();
		}

		void poll()
		{
			const fs::file f(m_path);

			if (!f || f.size() <= m_pos)
			{
				return;
			}

			f.seek(m_pos);
			std::string chunk;
			chunk.resize(static_cast<usz>(std::min<u64>(f.size() - m_pos, 1 << 20)));
			chunk.resize(f.read(chunk.data(), chunk.size()));
			m_pos += chunk.size();
			m_partial += chunk;

			for (usz nl; (nl = m_partial.find('\n')) != umax;)
			{
				std::string_view line(m_partial.data(), nl);

				if (!line.empty() && line.back() == '\r')
				{
					line.remove_suffix(1);
				}

				emit_tty(line);
				m_partial.erase(0, nl + 1);
			}

			// Output without line breaks (a progress display) must not pile up.
			if (m_partial.size() > 65536)
			{
				emit_tty(m_partial);
				m_partial.clear();
			}
		}

		// The program is over: what it left in the TTY, then in its game folder (up to 4 KiB of each text file it
		// wrote or changed since start()).
		void finish()
		{
			poll();

			if (!m_partial.empty())
			{
				emit_tty(m_partial);
				m_partial.clear();
			}

			const std::map<std::string, file_state> now = scan_files();
			const std::string prefix = games_dir() + "/";

			for (const auto& [path, state] : now)
			{
				if (const auto it = m_files.find(path); it != m_files.end() && it->second == state)
				{
					continue;
				}

				const fs::file f(path);

				if (!f)
				{
					continue;
				}

				std::string text;
				text.resize(static_cast<usz>(std::min<u64>(f.size(), c_max_file_bytes)));
				text.resize(f.read(text.data(), text.size()));

				ps5::log::info("OUT", "%s (written by the program):", path.substr(std::min(prefix.size(), path.size())).c_str());

				for (usz pos = 0; pos < text.size();)
				{
					usz nl = text.find('\n', pos);
					nl = nl == umax ? text.size() : nl;
					std::string_view line(text.data() + pos, nl - pos);

					if (!line.empty() && line.back() == '\r')
					{
						line.remove_suffix(1);
					}

					emit("OUT", line);
					pos = nl + 1;
				}
			}

			m_files = now;

			if (m_unshown && m_show)
			{
				ps5::platform::notify(fmt::format("PS3 said %u more line(s): see logs/boot.log", m_unshown));
				m_unshown = 0;
			}
		}

		u32 lines() const { return m_lines; }
	};

	// A boot.txt line as a path the emulator can open: an absolute console path as it is, a PS3 path through the
	// VFS (mounted by Emu.Init()), anything else relative to <root>.
	std::string resolve_boot_path(const std::string& target)
	{
		if (target.starts_with("/dev_"))
		{
			return vfs::get(target);
		}

		if (target.starts_with('/'))
		{
			return target;
		}

		return ps5::paths::root() + "/" + target;
	}

	// True for a disc image without any key file that could be its own (PS5SX3 TB19.6: any name, next to it, above it when named after
	// the serial, or in RPCS3's redump key folder; ISO_keys.h). A Redump image is encrypted and RPCS3 reads it only with its key, so
	// this is a hint for a boot that failed, not a check.
	bool iso_without_key(const std::string& path)
	{
		// (PS5SX3 TB15: a disc played from the drive is served decrypted: it needs no key file)
		if (path.size() < 5 || ps5::discplay::is_image_path(path) || !fs::is_file(path))
		{
			return false;
		}

		const std::string ext = path.substr(path.size() - 4);

		if (ext != ".iso" && ext != ".ISO")
		{
			return false;
		}

		return !iso_file_decryption::has_key_candidates(path);
	}

	// A line of boot.txt: a test program (short, must end by itself), with the prefix "game " a game, or with the prefix
	// "pkg " a PS3 package to install (a game, its update, a licence) before the lines after it. "crash-test <what>"
	// ends the title on purpose, to see what the crash report says (terminate, throw, abort or bus; see ps5_crash.cpp).
	// "vulkan-test [seconds] [bench]" shows plain colour frames on the display through the Vulkan renderer's own path (with "bench"
	// it also logs what the GPU is, measures it, and presents 4K frames under load). "gpu-probe [bench]" logs the same about the
	// device a Vulkan instance of its own finds (the host harness's software device, or the console's GPU without the display).
	// "fs-bench [MB]" measures the hard disk and the disc image (ps5_sampler.cpp), "fs-probe [MB]" asks the file system more questions and
	// "fs-selftest [seconds]" checks the write buffer against plain files (ps5_fsprobe.cpp). "pad-probe [seconds]" logs what the
	// console's controllers report while buttons are pressed (input/ps5_pad_probe.cpp); "pad-selftest [g|ms2]" is its host
	// harness check. "shelf-scan" looks for games the way the launcher does and logs what it found (ps5_launcher_library.cpp).
	// "packages" installs the new packages (.pkg) and copies the licences (.rap, .edat) found where the launcher looks, as the
	// launcher does when it starts, with notifications in place of its progress screen (ps5_launcher_packages.cpp).
	// "updates [title ID ...]" fetches and installs the updates of the games the launcher finds (or of the title IDs named) from
	// Sony's update server, as the launcher does when it starts (ps5_launcher_updates.cpp).
	// "fault-test" makes a thread of RPCS3's kind read an address nothing maps, for the thread fault report (ps5_crash.cpp).
	// "trace-test" sets the single-step flag, as a debugger that let go of the title can leave it: the trace trap is skipped (ps5_crash.cpp).
	// "audio-test [5.1|7.1] [seconds]" plays a tone through the audio backend the way cellAudio does (stereo: left, right, both, half a
	// second each, 6 s default; 5.1/7.1: 1 s per speaker) and logs what the backend's thread did (ps5/audio/ps5_audio_backend.cpp).
	// "scrub-direct [GiB]" zeroes the free direct memory (up to that many GiB, 8 by default) before the lines after it: the kernel hands memory
	// back with what it held, and this tells whether leftover data is what a title trips over (ps5::mem::scrub_free_direct). It looks at
	// fresh memory before and after ("[MEM] before the scrub: fresh memory: ..."). "dirt-survey [MiB]" does only that look (512 MiB by
	// default): how much of the memory the heap hands out fresh is not zero, and how much of it points into the GPU window
	// (ps5::mem::survey_fresh_memory).
	// "gpuprof-test" feeds the GPU profile's accounting a scripted run of frames and checks what it says (ps5/video/ps5_gpuprof.cpp);
	// "gpuprof-vk-test" (the host harness) runs the profile's Vulkan layer against a fake driver (ps5/video/ps5_gpuprof_vk_test.cpp).
	// "sleep-probe [rounds]" measures how long the console's ways of sleeping for 20 us to 5 ms really take, idle and with most CPUs busy,
	// and what the kernel says about its clock (ps5/platform/ps5_sleep_probe.cpp): the facts behind ps5.yml's "Sleep Way".
	// "env-probe [rounds]" (m59) puts numbers on the console's environment: kernel calls, clock reads, protection changes, a cache line between
	// threads, copy bandwidth (ps5/platform/ps5_env_probe.h). ps5.yml's "Env Probe: true" runs it once at every start.
	// "usleep-rules-test" (m70) checks "Usleep Rules": the parser, matching by title, return address and time asked (ps5/platform/ps5_timing.h).
	// "vkq-test" (m72) runs records of every size through vkq's ring and its worker thread, and checks that thread pointers tell threads apart
	// (ps5/video/ps5_vkq.h; builds with the Vulkan renderer).
	// "frameprof-test" (m57) runs a scripted 600 frames through the frame profiler's accounting and checks its report, then measures what
	// counting and a flip cost (ps5/platform/ps5_frameprof.h).
	// "sessionlog-test" (m79) runs a scripted session (frames, a stutter, a freeze, a pause) through the session log and checks its files
	// (ps5/platform/ps5_sessionlog.h).
	// "fastclock-test" (m61) compares the fast clock with the kernel's, looks for steps back over two threads, and times a read of each
	// (ps5/platform/ps5_fast_clock.h).
	// "spu-compile <SPU cache file> [only=<keys>] [out=<file>]" compiles a game's SPU programs from its SPU cache with this start's settings
	// and writes the code the recompiler made, to compare compiler settings without the game (ps5/platform/ps5_spu_compile.h).
	// "trophy-check" reads every trophy set RPCS3 installed, finds the games they belong to the way the launcher does, and logs each
	// game's progress and the sets no game claims (ps5_launcher_library.cpp).
	// "trophy-toast <set> <trophy>" announces a trophy of an installed set the way an unlock does, without unlocking it, to see the
	// notification on the TV ("trophy-toast NPWR00153_00 1"; ps5/platform/ps5_trophies.h).
	// m78: "sdata-check <file>" (a path under the emulator folder, or absolute) logs what a game's plain open of that file reads: an SDATA
	// file decrypted (Emu/Cell/lv2/sys_fs.cpp; a .sdat/.edat file for this check only), its size and first bytes, and whether every block
	// decrypts.
	// "launcher" (anywhere in the file) runs the launcher after all the other lines have run, so that the probes of a test run come first
	// and the person then chooses a game; without a boot.txt line at all the launcher runs on its own.
	struct boot_target
	{
		std::string path;
		bool game = false;
		bool pkg = false;
		bool crash = false;
		bool vulkan_test = false;
		bool fs_bench = false;
		bool pad_probe = false;
		bool pad_selftest = false;
		bool shelf_scan = false;
		bool trophy_check = false; // "trophy-check": the launcher's trophies, logged (ps5/launcher/ps5_launcher.h)
		bool packages = false; // "packages": the launcher's installation of the new packages, without the launcher
		bool updates = false;  // "updates [ID ...]": the launcher's game updates, without the launcher
		bool fs_probe = false;
		bool fs_selftest = false;
		bool mem_latency = false; // m49: "mem-latency [MiB]" (ps5/memory/ps5_memlatency.h)
		bool gpu_probe = false;
		bool scrub = false;
		bool dirt = false;
		bool fault_test = false;
		bool trace_test = false;
		bool audio_test = false;
		bool gpuprof_test = false;
		bool gpuprof_vk_test = false;
		bool sleep_probe = false;
		bool wake_probe = false; // m29: "wake-probe [rounds]" (ps5/platform/ps5_sleep_probe.h)
		bool env_probe = false;  // m59: "env-probe [rounds]" (ps5/platform/ps5_env_probe.h)
		bool frameprof_test = false; // m57: "frameprof-test" (ps5/platform/ps5_frameprof.h)
		bool sessionlog_test = false; // m79: "sessionlog-test" (ps5/platform/ps5_sessionlog.h)
		bool usleep_rules_test = false; // m70: "usleep-rules-test" (ps5/platform/ps5_timing.h)
		bool vkq_test = false;          // m72: "vkq-test" (ps5/video/ps5_vkq.h)
		bool fastclock_test = false; // m61: "fastclock-test" (ps5/platform/ps5_fast_clock.h)
		bool hostprof_test = false; // m31: "hostprof-test" (ps5/platform/ps5_hostprof.h)
		bool spu_compile = false; // m42: "spu-compile <SPU cache file> [only=...] [out=...]" (ps5/platform/ps5_spu_compile.h)
		bool trophy_toast = false; // "trophy-toast <set> <trophy>" (ps5/platform/ps5_trophies.h)
		bool sdata_check = false; // m78: "sdata-check <file>" (Emu/Cell/lv2/sys_fs.cpp, ps5_sdata_check)
		bool launcher = false;
	};

	// The words of a boot.txt line's argument (split at blanks and tabs).
	[[maybe_unused]] std::vector<std::string> split_words(const std::string& text)
	{
		std::vector<std::string> words;
		usz at = 0;

		while (at < text.size())
		{
			const usz first = text.find_first_not_of(" \t", at);

			if (first == umax)
			{
				break;
			}

			const usz end = text.find_first_of(" \t", first);
			words.push_back(end == std::string::npos ? text.substr(first) : text.substr(first, end - first));
			at = end == std::string::npos ? text.size() : end;
		}

		return words;
	}

	std::vector<boot_target> parse_boot_targets(const std::vector<std::string>& lines)
	{
		std::vector<boot_target> targets;

		for (const std::string& line : lines)
		{
			boot_target target;
			target.path = line;

			if (line == "game" || line.starts_with("game ") || line.starts_with("game\t"))
			{
				const usz first = line.find_first_not_of(" \t", 4);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.game = true;

				if (target.path.empty())
				{
					ps5::log::error("BOOT", "boot.txt: a \"game\" line needs a path after it (a folder, an .iso or an EBOOT.BIN)");
					continue;
				}
			}
			else if (line == "pkg" || line.starts_with("pkg ") || line.starts_with("pkg\t"))
			{
				const usz first = line.find_first_not_of(" \t", 3);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.pkg = true;

				if (target.path.empty())
				{
					ps5::log::error("BOOT", "boot.txt: a \"pkg\" line needs the package's path after it (a .pkg file)");
					continue;
				}
			}

			else if (line == "crash-test" || line.starts_with("crash-test ") || line.starts_with("crash-test\t"))
			{
				const usz first = line.find_first_not_of(" \t", 10);
				target.path = first == umax ? std::string("terminate") : line.substr(first);
				target.crash = true;
			}
			else if (line == "vulkan-test" || line.starts_with("vulkan-test ") || line.starts_with("vulkan-test\t"))
			{
				const usz first = line.find_first_not_of(" \t", 11);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.vulkan_test = true;
			}
			else if (line == "fs-bench" || line.starts_with("fs-bench ") || line.starts_with("fs-bench\t"))
			{
				const usz first = line.find_first_not_of(" \t", 8);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.fs_bench = true;
			}
			else if (line == "pad-probe" || line.starts_with("pad-probe ") || line.starts_with("pad-probe\t"))
			{
				const usz first = line.find_first_not_of(" \t", 9);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.pad_probe = true;
			}
			else if (line == "pad-selftest" || line.starts_with("pad-selftest ") || line.starts_with("pad-selftest\t"))
			{
				const usz first = line.find_first_not_of(" \t", 12);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.pad_selftest = true;
			}
			else if (line == "shelf-scan")
			{
				target.shelf_scan = true;
			}
			else if (line == "trophy-check")
			{
				target.trophy_check = true;
			}
			else if (line.starts_with("trophy-toast ") || line.starts_with("trophy-toast	"))
			{
				target.path = line.substr(13);
				target.trophy_toast = true;
			}
			else if (line.starts_with("sdata-check "))
			{
				target.path = line.substr(12);
				target.sdata_check = true;
			}
			else if (line == "packages")
			{
				target.packages = true;
			}
			else if (line == "updates" || line.starts_with("updates ") || line.starts_with("updates\t"))
			{
				const usz first = line.find_first_not_of(" \t", 7);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.updates = true;
			}
			else if (line == "fs-probe" || line.starts_with("fs-probe ") || line.starts_with("fs-probe\t"))
			{
				const usz first = line.find_first_not_of(" \t", 8);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.fs_probe = true;
			}
			else if (line == "launcher")
			{
				target.launcher = true;
			}
			else if (line == "fs-selftest" || line.starts_with("fs-selftest ") || line.starts_with("fs-selftest\t"))
			{
				const usz first = line.find_first_not_of(" \t", 11);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.fs_selftest = true;
			}
			else if (line == "mem-latency" || line.starts_with("mem-latency ") || line.starts_with("mem-latency\t"))
			{
				const usz first = line.find_first_not_of(" \t", 11);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.mem_latency = true;
			}
			else if (line == "gpu-probe" || line.starts_with("gpu-probe ") || line.starts_with("gpu-probe\t"))
			{
				const usz first = line.find_first_not_of(" \t", 9);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.gpu_probe = true;
			}
			else if (line == "scrub-direct" || line.starts_with("scrub-direct ") || line.starts_with("scrub-direct\t"))
			{
				const usz first = line.find_first_not_of(" \t", 12);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.scrub = true;
			}
			else if (line == "fault-test")
			{
				target.fault_test = true;
			}
			else if (line == "trace-test")
			{
				target.trace_test = true;
			}
			else if (line == "audio-test" || line.starts_with("audio-test ") || line.starts_with("audio-test\t"))
			{
				const usz first = line.find_first_not_of(" \t", 10);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.audio_test = true;
			}
			else if (line == "gpuprof-test")
			{
				target.gpuprof_test = true;
			}
			else if (line == "gpuprof-vk-test")
			{
				target.gpuprof_vk_test = true;
			}
			else if (line == "frameprof-test")
			{
				target.frameprof_test = true;
			}
			else if (line == "sessionlog-test")
			{
				target.sessionlog_test = true;
			}
			else if (line == "usleep-rules-test")
			{
				target.usleep_rules_test = true;
			}
			else if (line == "vkq-test")
			{
				target.vkq_test = true;
			}
			else if (line == "fastclock-test")
			{
				target.fastclock_test = true;
			}
			else if (line == "sleep-probe" || line.starts_with("sleep-probe ") || line.starts_with("sleep-probe\t"))
			{
				const usz first = line.find_first_not_of(" \t", 11);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.sleep_probe = true;
			}
			else if (line == "hostprof-test")
			{
				target.hostprof_test = true;
			}
			else if (line.starts_with("spu-compile ") || line.starts_with("spu-compile\t"))
			{
				target.path = line.substr(12);
				target.spu_compile = true;
			}
			else if (line == "env-probe" || line.starts_with("env-probe ") || line.starts_with("env-probe\t"))
			{
				const usz first = line.find_first_not_of(" \t", 9);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.env_probe = true;
			}
			else if (line == "wake-probe" || line.starts_with("wake-probe ") || line.starts_with("wake-probe\t"))
			{
				const usz first = line.find_first_not_of(" \t", 10);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.wake_probe = true;
			}
			else if (line == "dirt-survey" || line.starts_with("dirt-survey ") || line.starts_with("dirt-survey\t"))
			{
				const usz first = line.find_first_not_of(" \t", 11);
				target.path = first == umax ? std::string{} : line.substr(first);
				target.dirt = true;
			}

			targets.push_back(std::move(target));
		}

		return targets;
	}

	// Printable ASCII only, and not too long: a game's title may be in any script, a notification is one line.
	std::string ascii(std::string_view text, usz max = 60)
	{
		std::string out;

		for (const char c : text.substr(0, max))
		{
			out += (c >= 0x20 && c < 0x7f) ? c : '?';
		}

		return out;
	}

	// RPCS3-PS5 (AI-assisted): how many files and modules RPCS3 has compiled of those it compiles now, plus 1; 0 when it compiles nothing.
	u64 compile_progress()
	{
		const u32 files_done = g_progr_fdone.load();
		const u32 modules_done = g_progr_pdone.load();
		return files_done < g_progr_ftotal.load() || modules_done < g_progr_ptotal.load() ? u64{1} + files_done + modules_done : 0;
	}

	enum class game_notices
	{
		errors,
		progress,
		with_fps,
	};

	// A game on the Null renderer draws nothing, so how it goes is told in notifications: that it booted, when it
	// first flipped a frame, and the frame rate after that. A frame is one flip of the RSX
	// (rsx::thread::int_flip_index); the game paces itself by the vertical blank, so at most 60 a second.
	class game_progress
	{
		using clock = std::chrono::steady_clock;

		static constexpr u32 c_max_toasts = 60;   // per game: the screen is not a log
		static constexpr u32 c_max_compile_toasts = 30;
		static constexpr double c_quiet_s = 60.0; // no frame at all after this long is worth saying
		static constexpr double c_compile_period_s = 30.0; // how often the compile progress is said while no frame has flipped
		static constexpr double c_compile_still_s = 10.0; // later: the picture stands still for so long before it is said

		std::string m_name; // for the notifications
		clock::time_point m_start;
		clock::time_point m_window_start;
		u64 m_window_frames = 0;
		u64 m_frames = 0;
		double m_period = 20.0;
		u32 m_toasts = 0;
		bool m_first = false;
		game_notices m_notices = game_notices::with_fps;
		double m_quiet_next = c_quiet_s;
		double m_compile_next = 15.0;
		u32 m_compile_toasts = 0;
		clock::time_point m_still_since; // the picture stands still since then, or as good as
		u64 m_still_frames = 0;          // the frames before that
		double m_still_next = c_compile_still_s;

		static u64 flips()
		{
			const rsx::thread* renderer = rsx::get_current_renderer();
			return renderer ? renderer->int_flip_index : 0;
		}

		static double seconds_between(clock::time_point from, clock::time_point to)
		{
			return std::chrono::duration<double>(to - from).count();
		}

		// The first start of a game with the LLVM recompilers compiles its code (and an SPU cache its functions) for minutes before the game
		// runs. RPCS3 counts that in atomics that its own progress dialog reads (Emu/system_progress.hpp); the port has no dialog before the
		// game draws (and no localized texts), so the counts are said here: "compiling: file 3 of 120, module 12 of 340 (3%)". Empty when
		// RPCS3 is not counting anything.
		static std::string compile_state()
		{
			const u32 ftotal = g_progr_ftotal.load();
			const u32 fdone = g_progr_fdone.load();
			const u32 ptotal = g_progr_ptotal.load();
			const u32 pdone = g_progr_pdone.load();

			if (!ftotal && !ptotal)
			{
				return {};
			}

			std::string text = "compiling:";

			if (ftotal)
			{
				text += fmt::format(" file %u of %u", fdone, ftotal);
			}

			if (ptotal)
			{
				text += fmt::format("%s module %u of %u (%u%%)", ftotal ? "," : "", pdone, ptotal, static_cast<u32>(std::min<u64>(100, u64{pdone} * 100 / ptotal)));
			}

			return text;
		}

		void say(const std::string& text, bool toast = true)
		{
			ps5::log::info("GAME", "%s", text.c_str());

			if (toast && m_notices != game_notices::errors && m_toasts < c_max_toasts)
			{
				m_toasts++;
				ps5::platform::notify(text);
			}
		}

	public:
		void start(clock::time_point now, u32 period_seconds, game_notices notices)
		{
			m_name = ascii(Emu.GetTitleID().empty() ? std::string("game") : Emu.GetTitleID(), 16);
			m_start = m_window_start = now;
			m_window_frames = m_frames = 0;
			m_period = period_seconds ? period_seconds : 20;
			m_toasts = 0;
			m_first = false;
			// A game's own configuration can select Null even when the launcher uses Vulkan.
			m_notices = notices == game_notices::errors && g_cfg.video.renderer == video_renderer::null
				? game_notices::progress : notices;
			m_quiet_next = c_quiet_s;
			m_compile_next = 15.0;
			m_compile_toasts = 0;
#ifdef HAVE_VULKAN
			ps5::video::screenshots_armed = false; // until the game's own first frame (below)
#endif

			say(fmt::format("RPCS3: %s booted: %s", m_name, ascii(Emu.GetTitle())));
		}

		void poll(clock::time_point now)
		{
			const u64 frames = flips();

			if (frames < m_frames)
			{
				// A new renderer: the count started over.
				m_window_frames = 0;
			}

			m_frames = frames;

			// RPCS3-PS5 (AI-assisted): a few frames between two compiles do not count as a picture that moves (Castlevania: Harmony of Despair
			// compiles for minutes, about 8 s for each library, and shows 5 frames in between): more than one a second do, or more than 20
			if (!m_first || frames < m_still_frames || static_cast<double>(frames - m_still_frames) > std::min(seconds_between(m_still_since, now), 20.0))
			{
				m_still_since = now;
				m_still_frames = frames;
				m_still_next = c_compile_still_s;
			}

			const double since_start = seconds_between(m_start, now);

			if (!m_first)
			{
				if (frames)
				{
					m_first = true;
					m_window_start = now;
					m_window_frames = frames;
					say(fmt::format("RPCS3 %s: first frame after %.0f s", m_name, since_start));
#ifdef HAVE_VULKAN
					// "Screenshot Seconds" starts now: the flips before (a savestate's load above all) can show images the renderer
					// has not finished with, and copying them out ends the RSX thread.
					ps5::video::screenshots_armed = true;
#endif
				}
				else
				{
					if (since_start >= m_compile_next)
					{
						m_compile_next = since_start + c_compile_period_s;

						if (const std::string state = compile_state(); !state.empty())
						{
							say(fmt::format("RPCS3 %s: %s (%.0f s in)", m_name, state, since_start), m_compile_toasts++ < c_max_compile_toasts);
						}
					}

					if (since_start >= m_quiet_next)
					{
						// The first boot of a game compiles its code and shaders, which takes minutes and shows nothing: say it is still going.
						m_quiet_next += c_quiet_s;
						say(fmt::format("RPCS3 %s: no frame yet after %.0f s (the first start of a game compiles its code and shaders; it can take minutes)", m_name,
							since_start));
					}
				}

				return;
			}

			// RPCS3-PS5 (AI-assisted): a game that starts a new part of itself is compiled first, sometimes for minutes, and RPCS3's own note about
			// it is gone after 20 s. In 13 of 1.0's freeze reports (11 consoles) that was the only stop, and the player left before it was over.
			if (const double still = seconds_between(m_still_since, now); still >= m_still_next && compile_progress())
			{
				m_still_next = still + c_compile_period_s;
				say(fmt::format("RPCS3 %s: %s. The picture may stand still until this is done; it is needed only once.", m_name, compile_state()),
					m_compile_toasts++ < c_max_compile_toasts);
			}

			if (const double window = seconds_between(m_window_start, now); window >= m_period)
			{
				const u64 n = frames - m_window_frames;
				say(fmt::format("RPCS3 %s: %.1f fps (%llu frames in %.0f s)", m_name, static_cast<double>(n) / window,
					static_cast<unsigned long long>(n), window), m_notices == game_notices::with_fps);
				m_window_start = now;
				m_window_frames = frames;
			}
		}

		u64 frames() const
		{
			return m_frames;
		}

		// The frame count for the boot log's heartbeat.
		std::string status() const
		{
			if (m_first)
			{
				return fmt::format("%llu frames flipped", static_cast<unsigned long long>(m_frames));
			}

			const std::string state = compile_state();
			return state.empty() ? std::string("no frame flipped yet") : "no frame flipped yet, " + state;
		}

		// RPCS3 logged a fatal error (a thread died): say what it was, once.
		void fatal(const std::string& what)
		{
			const auto text = fmt::format("RPCS3 %s: fatal error: %s", m_name, ascii(what, 182));
			say(text, false);
			ps5::platform::notify(text);
		}

		// The same for a crash right after the game did not find one of its own files (ps5_own_files.h): which one, and what to do. (AI-assisted)
		void file_missing(const std::string& path)
		{
			const auto text = fmt::format("RPCS3 %s: the game's file %s is missing: copy or install the game again", m_name, ascii(ps5::ownfiles::shown(path), 90));
			say(text, false);
			ps5::platform::notify(text); // an error: also with the Debug pop-ups off
		}

		void finish(double secs, bool ended, bool died)
		{
			say(fmt::format("RPCS3 %s: %s after %.0f s, %llu frames", m_name, ended ? "ended" : died ? "stopped on a fatal error" : "stopped", secs,
				static_cast<unsigned long long>(m_frames)));
		}
	};

	// How one program went, for the summary.
	struct program_result
	{
		std::string text;
		bool ended = false;   // it ended by itself (sys_process_exit), within its time
		bool booted = false;  // it was started (else `text` says why not)
		bool left = false;    // the person left it (run_program's `leave` said so)
		double seconds = 0.0; // how long it ran
		bool stuck = false;   // the emulator did not stop afterwards (stop_emulator()): the title cannot run anything else
		std::string problem;  // PS5SX3 TB9: a boot that failed, in the words of the shelf's game_entry::problem (what to do), or empty
		std::string next_boot; // PS5SX3 TB12: the savestate the home menu saved or chose, to boot now that the game has stopped (ps5_savestate.h)
	};

	// Where threads run (ps5/threading/ps5_thread.h): "Audio SPU Core" measures which CPUs share a core (once) and gives the audio's SPU
	// thread a core or a hardware thread of its own; "Thread CPUs" and "Other Threads CPUs" name masks by hand and win. Set at start, and
	// again by a step or a test mode (any of the three in their "PS5" map), which moves the threads that exist at once.
	struct placement_state
	{
		std::vector<std::pair<std::string, u64>> thread_cpus;
		u64 other_threads_cpus = 0;
		u64 usable = 0x1fff;
		bool probed = false;
		ps5::thread::topology topo;
		audio_place place = audio_place::off;
		bool spread = false;      // m30: "SPU Placement: Spread" is on
		bool spread_main = false; // m48: "Spread Main": the main thread's core is kept for it (from the late part on)
		bool spread_late = false; // m30: its late part (the RSX thread alone, the rest on the SPUs' siblings) was applied in this program
		bool default_spread = false;      // m69: "SPU Placement" as ps5.yml set it at start (a game's steps may change it for that game)
		bool default_spread_main = false; // m69: ... its Main variant
		std::vector<std::pair<std::string, u64>> default_thread_cpus;
		u64 default_other_threads_cpus = 0;
		audio_place default_place = audio_place::off;
	};

	placement_state s_placement;

	// m69: "Title Steps" (frontend_settings::title_steps), for run_program.
	std::map<std::string, std::vector<config_step>> s_title_steps;

	// PS5SX3 TB19: "Dedicated PPU core" (ps5/launcher/ps5_launcher_switches.h): the launcher's decision for the game it starts (none: a boot it did
	// not start, which keeps the placement as it is), and whether the running game has it (apply_thread_placement then gives main_thread its
	// CPU alone and keeps every other placed thread off it: ps5::thread::plan_dedicated_core).
	struct ppu_core_state
	{
		std::optional<ps5::launcher::switch_decision> wanted;
		bool active = false;
		int cpu = -1;
	};

	ppu_core_state s_ppu_core;

	// m43: "Memory Dump Seconds" (ps5/platform/ps5_memtools.h), set at start; and how many dumps this start wrote.
	u32 s_memdump_seconds = 0;
	u32 s_memdumps = 0;
	std::vector<u32> s_memdump_at; // m45: the timed dumps, in seconds after a game's boot
	std::vector<double> s_rsx_capture_at; // m76: the RSX captures, in seconds after a game's boot

	// m31: the host profile a game's run takes (ps5.yml "Host Profile Threads"; ps5/platform/ps5_hostprof.h).
	struct host_profile_state
	{
		ps5::hostprof::options opts; // no threads: off
		u32 start_seconds = 75;
		u32 runs = 0; // profiles taken in this title's life, for the files' names
	};

	host_profile_state s_hostprof;

	std::string apply_thread_placement(audio_place place, bool move_now)
	{
		std::vector<ps5::thread::pin_rule> rules;
		u64 other = s_placement.other_threads_cpus;
		const u64 usable = s_placement.usable;
		std::string text;

		for (const auto& [match, mask] : s_placement.thread_cpus)
		{
			rules.push_back({match, mask});
		}

		if (place != audio_place::off)
		{
			if (!s_placement.probed)
			{
				s_placement.topo = ps5::thread::probe_topology(usable);
				s_placement.probed = true;
				ps5::log::info("THREAD", "CPU topology: %s", s_placement.topo.text.c_str());
			}

			const ps5::thread::topology& topo = s_placement.topo;
			int core = -1;

			for (int cpu = 63; cpu >= 0 && topo.ok; cpu--)
			{
				const int sib = topo.sibling[cpu];

				if ((usable >> cpu & 1) && sib >= 0 && (usable >> sib & 1))
				{
					core = cpu;
					break;
				}
			}

			if (core >= 0)
			{
				const int sib = topo.sibling[core];
				rules.push_back({"SecondaryCellSpurs", 1ull << core});

				if (!other)
				{
					other = usable & ~((1ull << core) | (place == audio_place::core ? 1ull << sib : 0));
				}

				text = place == audio_place::core ?
					fmt::format("Audio SPU Core Core: the audio's SPU thread (SecondaryCellSpurs) gets CPU %d, its sibling CPU %d stays free, RPCS3's other threads run on 0x%llx", core, sib, other) :
					fmt::format("Audio SPU Core Thread: the audio's SPU thread (SecondaryCellSpurs) gets CPU %d, RPCS3's other threads run on 0x%llx (its sibling CPU %d too)", core, other, sib);
			}
			else
			{
				rules.push_back({"SecondaryCellSpurs", usable & (1ull << 12) ? 1ull << 12 : usable});

				if (!other && (usable >> 12 & 1))
				{
					other = usable & ~(1ull << 12);
				}

				text = fmt::format("Audio SPU Core %s: no core measured whole: the audio's SPU thread gets CPU 12 alone, the others 0x%llx", audio_place_name(place), other);
			}
		}
		else
		{
			text = fmt::format("Audio SPU Core Off: the audio's SPU thread runs with the others%s", other ? fmt::format(" (Other Threads CPUs 0x%llx)", other) : std::string());
		}

		if (!s_placement.thread_cpus.empty())
		{
			text += "; Thread CPUs:";

			for (const auto& [match, mask] : s_placement.thread_cpus)
			{
				text += fmt::format(" \"%s\" 0x%llx", match, mask);
			}
		}

		// PS5SX3 TB19: the dedicated PPU core goes over whatever else places the threads (ps5.yml's, a step's, the spread's late part)
		if (s_ppu_core.active)
		{
			ps5::thread::plan_dedicated_core(rules, other, usable, s_ppu_core.cpu);
			text += fmt::format("; dedicated PPU core: main_thread alone on CPU %d, every other placed thread off it (the others 0x%llx)", s_ppu_core.cpu, other);
		}

		s_placement.place = place;
		ps5::thread::set_pin_rules(std::move(rules), other, usable);

		if (move_now)
		{
			text += "; now: " + ps5::thread::reapply_pins();
		}

		return text;
	}

	// PS5SX3 TB19: after a game's boot (its title ID known): whether it gets the dedicated PPU core (the launcher's decision; a game with Title
	// Steps of its own keeps them), and the threads that exist move at once. Returns the session log's words ("on (CPU 12)", "off", ...).
	std::string start_dedicated_ppu_core(const std::string& title_id)
	{
		const ps5::launcher::switch_decision wanted = s_ppu_core.wanted.value_or(ps5::launcher::switch_decision{false, false, "not started from the shelf"});
		const int cpu = ps5::thread::dedicated_core_cpu(s_placement.usable);
		const ps5::launcher::ppu_core_run run = ps5::launcher::finish_dedicated_ppu_core(wanted, s_title_steps.count(title_id) != 0, cpu, title_id);
		ps5::log::info("THREAD", "%s", run.log.c_str());

		if (run.on)
		{
			s_ppu_core.active = true;
			s_ppu_core.cpu = cpu;
			ps5::log::info("THREAD", "dedicated PPU core, the game booted: %s", apply_thread_placement(s_placement.place, true).c_str());
		}

		return run.session;
	}

	// m62: sets "Busy Wait Scale" (clamped to 10-400 percent), "Thread Count" and "SPU Reservation Waiter"; says what is in force.
	std::string set_sync_knobs(u32 scale, u32 count, bool waiter)
	{
		utils::ps5_busy_wait_scale.store(std::clamp<u32>(scale, 10, 400));
		utils::ps5_thread_count.store(count);
		g_ps5_spu_reservation_waiter.store(waiter);
		return fmt::format("busy waits at %u%% of their ticks, %u threads for RPCS3's heuristics%s, SPU reservation waiter %s", utils::ps5_busy_wait_scale.load(),
			utils::get_thread_count(), count ? "" : utils::ps5_title_cpu_count.load() ? " (the title's CPUs)" : " (the system's)", waiter ? "allowed" : "off");
	}

	// AI-assisted (2026-11-04): "SPU Reservation Commit" and "Inaccurate One-Block Lock": ps5.yml's values, which every program starts with,
	// and the [RSV] lines (ps5/platform/ps5_rsv_commit.h).
	u32 s_rsv_mode_default = ps5::rsv::mode_lock;
	u32 s_rsv_stats_seconds_default = 0;
	bool s_rsv_inaccurate_lock_default = false;
	bool s_rsv_putlluc_cas16_default = false; // v3.7 "SPU Reservation PUTLLUC CAS16"
	ps5::rsv::reporter s_rsv_report;

	// The TSC rate for the [RSV] lines: RPCS3's calibration, or the kernel's when that calibration failed (it does at times on the console)
	double rsv_tsc_hz()
	{
		return utils::get_tsc_freq() ? static_cast<double>(utils::get_tsc_freq()) : static_cast<double>(sceKernelGetTscFrequency());
	}

	// Each line of a multi-line text as its own log line
	void log_rsv_lines(const std::string& text, bool warn)
	{
		for (usz pos = 0; pos < text.size();)
		{
			const usz end = std::min(text.find('\n', pos), text.size());
			const std::string one = text.substr(pos, end - pos);
			warn ? ps5::log::warning("RSV", "%s", one.c_str()) : ps5::log::info("RSV", "%s", one.c_str());
			pos = end + 1;
		}
	}

	void log_rsv(bool force, const char* label)
	{
		const double hz = rsv_tsc_hz();

		if (!(hz > 0))
		{
			return;
		}

		if (const std::string text = s_rsv_report.poll(utils::get_tsc(), hz, force, label); !text.empty())
		{
			ps5::log::info("RSV", "%s%s", g_cfg.core.spu_accurate_reservations ? "" : "(Core/Accurate SPU Reservations off: CAS16 acts on nothing) ", text.c_str());

			if (!s_rsv_report.putlluc_line.empty())
			{
				ps5::log::info("RSV", "%s", s_rsv_report.putlluc_line.c_str()); // v3.7
			}
		}

		log_rsv_lines(s_rsv_report.events(), true);
		log_rsv_lines(s_rsv_report.demotions(), false);
	}

	std::string set_rsv_commit(u32 mode)
	{
		if (mode != ps5::rsv::g_switches.mode.load())
		{
			log_rsv(true, "until this switch:"); // the counts of the mode that ends
			ps5::rsv::g_switches.mode.store(mode);
			s_rsv_report.switched = true;
		}

		return fmt::format("SPU reservation commit: %s%s", ps5::rsv::mode_name(mode), mode == ps5::rsv::mode_lock ? "" :
			!g_cfg.core.spu_accurate_reservations ? " (no effect: Core/Accurate SPU Reservations is off)" : ps5::rsv::g_switches.putlluc_cas16.load() ?
			" (one-block SPU PUTLLCs and PUTLLUCs without vm::writer_lock)" : " (one-block SPU PUTLLCs without vm::writer_lock)");
	}

	// Baseline switches captured from ps5.yml at start-up, for Title Steps teardown and in-place restarts.
	struct step_defaults
	{
		u32 rsx_fast = 0;
		u32 rsx_early_submit_draws = 0;
		bool fast_clock = false;
		ps5::timing::sleep_way way{};
		bool precise_usleep = false;
		bool precise_audio_waits = false;
	};

	step_defaults s_step_defaults;

	void reset_placement(const char* why)
	{
		const bool spread_changed = s_placement.spread != s_placement.default_spread || s_placement.spread_main != s_placement.default_spread_main;
		const bool pin_changed = s_placement.spread_late || s_placement.thread_cpus != s_placement.default_thread_cpus ||
			s_placement.other_threads_cpus != s_placement.default_other_threads_cpus || s_placement.place != s_placement.default_place ||
			s_ppu_core.active;

		if (spread_changed)
		{
			s_placement.spread = s_placement.default_spread;
			s_placement.spread_main = s_placement.default_spread_main;
			ps5::thread::set_spu_spread(s_placement.spread ? spread_cpus(s_placement.usable, s_placement.spread_main) : std::vector<int>{});
			ps5::log::info("THREAD", "%s: SPU Placement back to ps5.yml's (%s)", why, !s_placement.spread ? "Off" : s_placement.spread_main ? "Spread Main" : "Spread");
		}

		if (pin_changed || spread_changed)
		{
			s_placement.spread_late = false;
			s_placement.thread_cpus = s_placement.default_thread_cpus;
			s_placement.other_threads_cpus = s_placement.default_other_threads_cpus;
			s_ppu_core.active = false;
			ps5::log::info("THREAD", "%s: %s", why, apply_thread_placement(s_placement.default_place, true).c_str());
		}
	}

	// Restores the RSX, clock, sleep, reservation and thread-placement switches that Title Steps may change.
	void reset_run_switches(const char* why)
	{
		if (ps5::rsv::g_switches.mode.load() != s_rsv_mode_default || ps5::rsv::g_switches.inaccurate_one_block_lock.load() != s_rsv_inaccurate_lock_default ||
			ps5::rsv::g_switches.report_seconds.load() != s_rsv_stats_seconds_default || ps5::rsv::g_switches.putlluc_cas16.load() != s_rsv_putlluc_cas16_default)
		{
			ps5::rsv::g_switches.mode.store(s_rsv_mode_default);
			ps5::rsv::g_switches.inaccurate_one_block_lock.store(s_rsv_inaccurate_lock_default);
			ps5::rsv::g_switches.report_seconds.store(s_rsv_stats_seconds_default);
			ps5::rsv::g_switches.putlluc_cas16.store(s_rsv_putlluc_cas16_default);
			ps5::log::info("SYNC", "%s: SPU Reservation Commit back to ps5.yml's (%s%s%s), SPU Reservation Stats Seconds %u", why, ps5::rsv::mode_name(s_rsv_mode_default),
				s_rsv_inaccurate_lock_default ? ", inaccurate one-block PUTLLCs under the lock" : "", s_rsv_putlluc_cas16_default ? ", PUTLLUC CAS16 on" : ", PUTLLUC CAS16 off",
				s_rsv_stats_seconds_default);
		}

		const step_defaults& b = s_step_defaults;

		if (ps5::rsxfast::g_mask.load() != b.rsx_fast || ps5::rsxfast::g_es_every.load() != b.rsx_early_submit_draws ||
			ps5::fastclock::on() != b.fast_clock || ps5::timing::way() != b.way ||
			ps5::timing::precise_usleep() != b.precise_usleep || ps5::timing::precise_audio_waits() != b.precise_audio_waits)
		{
			ps5::rsxfast::set(b.rsx_fast);
			ps5::rsxfast::g_es_every.store(b.rsx_early_submit_draws);
			ps5::fastclock::set(b.fast_clock);
			ps5::timing::set_way(b.way);
			ps5::timing::set_precise_usleep(b.precise_usleep);
			ps5::timing::set_precise_audio_waits(b.precise_audio_waits);
			ps5::log::info("CFG", "%s: RSX Fast Paths %s, RSX Early Submit Draws %u, Fast Clock %s, Sleep Way %s, Precise Usleep %s, Precise Audio Waits %s again",
				why, ps5::rsxfast::text(b.rsx_fast).c_str(), b.rsx_early_submit_draws, b.fast_clock ? "on" : "off", ps5::timing::way_name(b.way),
				b.precise_usleep ? "on" : "off", b.precise_audio_waits ? "on" : "off");
		}

		reset_placement(why);
	}

	// Applies a step's or a test mode's "Set" (ps5.yml) to RPCS3's configuration while the game runs; returns what the log should add.
	std::string apply_settings(const std::string& yaml)
	{
		const s32 ppu_threads_before = g_cfg.core.ppu_threads.get();

		// A "PS5" map in the step holds the frontend's own switches that may change while a game runs ("Precise Usleep", "Precise Audio
		// Waits", "Sleep Way", "RSX Idle" (with "RSX Idle Sleep After Us", "RSX Idle Sleep Us"), "Audio SPU Core", "Thread CPUs", "Other
		// Threads CPUs", "Thread Priorities", "High Priority", "Low Priority", "SPU Reservation Commit", "SPU Reservation Stats Seconds", "SPU
		// Reservation Inaccurate One-Block Lock", "SPU Reservation PUTLLUC CAS16"); the rest is RPCS3's configuration.
		std::string rpcs3_yaml = yaml;
		std::string note;

		if (auto [root, error] = yaml_load(yaml); error.empty() && root.IsMap() && root["PS5"])
		{
			const YAML::Node ps5 = root["PS5"];

			if (ps5.IsMap())
			{
				bool flag = false;

				if (ps5["Precise Usleep"])
				{
					flag = ps5::timing::precise_usleep();
					read_flag(ps5, "Precise Usleep", flag);
					ps5::timing::set_precise_usleep(flag);
				}

				if (ps5["Precise Audio Waits"])
				{
					flag = ps5::timing::precise_audio_waits();
					read_flag(ps5, "Precise Audio Waits", flag);
					ps5::timing::set_precise_audio_waits(flag);
				}

				if (const YAML::Node node = ps5["Sleep Way"]; node && node.IsScalar())
				{
					ps5::timing::sleep_way way = ps5::timing::way();
					bool automatic = false;

					if (ps5::timing::parse_way(node.Scalar(), way, automatic))
					{
						ps5::timing::set_way(automatic ? ps5::timing::calibrate() : way);
					}
					else
					{
						note += fmt::format(" (PS5/Sleep Way '%s' is not a way of sleeping)", node.Scalar());
					}
				}

				if (ps5["RSX Idle"] || ps5["RSX Idle Sleep After Us"] || ps5["RSX Idle Sleep Us"])
				{
					ps5::timing::rsx_idle mode = ps5::timing::rsx_idle::yield;
					u32 after = 500;
					u32 sleep_us = 100;

					if (const YAML::Node node = ps5["RSX Idle"]; node && node.IsScalar() && !ps5::timing::parse_rsx_idle(node.Scalar(), mode))
					{
						note += fmt::format(" (PS5/RSX Idle '%s' is not Yield, Pause or Sleep)", node.Scalar());
					}

					read_count(ps5, "RSX Idle Sleep After Us", after, 100000);
					read_count(ps5, "RSX Idle Sleep Us", sleep_us, 10000);
					ps5::timing::set_rsx_idle(mode, after, sleep_us);
					note += " [RSX idle: " + ps5::timing::rsx_idle_text() + "]";
				}

				// AI-assisted (God of War: Ascension's SPUs 4 and 5 idle while its job workload waits): the SPURS look and its switches
				// (ps5/platform/ps5_spurs_tune.h).
				if (ps5["SPURS Look Seconds"])
				{
					u32 seconds = 15;
					read_count(ps5, "SPURS Look Seconds", seconds, 3600);
					ps5::spurs::set_look_seconds(seconds);
					note += fmt::format(" [SPURS lines every %u s]", seconds);
				}

				if (const YAML::Node node = ps5["SPURS Fill"]; node && node.IsScalar())
				{
					note += " [SPURS Fill: " + ps5::spurs::set_fill(node.Scalar()) + "]";
				}

				if (const YAML::Node node = ps5["SPURS Ready Floor"]; node && node.IsScalar())
				{
					note += " [SPURS Ready Floor: " + ps5::spurs::set_ready_floor(node.Scalar()) + "]";
				}

				// m70: "RSX Offload Min Bytes" (rpcs3/Emu/RSX/RSXOffload.cpp; it matters only while "Multithreaded RSX" is on).
				if (ps5["RSX Offload Min Bytes"])
				{
					u32 bytes = g_ps5_rsx_offload_min_bytes.load();
					read_count(ps5, "RSX Offload Min Bytes", bytes, 1u << 24);
					g_ps5_rsx_offload_min_bytes.store(bytes);
					note += fmt::format(" [RSX offload: copies of %u bytes or more%s]", bytes, g_cfg.video.multithreaded_rsx ? "" : ", but Multithreaded RSX is off");
				}

				// v3.9: "RSX Stream Copy Min Bytes" (ps5/platform/ps5_stream_copy.h): the RSX thread's vertex array copies of at least that
				// many bytes with streaming stores; 0: memcpy. ("Fast System Time" is a start-up key only: switched off later, the clock
				// could step back a microsecond.)
				if (ps5["RSX Stream Copy Min Bytes"])
				{
					u32 bytes = g_ps5_rsx_stream_copy_min_bytes.load();
					read_count(ps5, "RSX Stream Copy Min Bytes", bytes, 1u << 24);
					g_ps5_rsx_stream_copy_min_bytes.store(bytes);
					note += bytes ? fmt::format(" [RSX stream copy: vertex copies of %u bytes or more]", bytes) : std::string(" [RSX stream copy: off]");
				}

				// ps5sx3-tod-rsx round 5: "RSX Early Submit Draws" (RSX Fast Paths "esubmit", ps5/video/ps5_rsx_fast.h).
				if (ps5["RSX Early Submit Draws"])
				{
					u32 draws = ps5::rsxfast::g_es_every.load();
					read_count(ps5, "RSX Early Submit Draws", draws, 1u << 20);
					ps5::rsxfast::g_es_every.store(draws);
					note += fmt::format(" [RSX early submit: every %u draws]", draws);
				}

				// m58: the RSX fast paths, which a test mode may switch while the game runs (ps5/video/ps5_rsx_fast.h).
				if (const YAML::Node node = ps5["RSX Fast Paths"]; node && node.IsScalar())
				{
					u32 mask = 0;
					std::string error;

					if (ps5::rsxfast::parse(node.Scalar(), mask, error))
					{
						ps5::rsxfast::set(mask);
						note += " [RSX fast paths: " + ps5::rsxfast::text(mask) + "]";
					}
					else
					{
						note += " (PS5/RSX Fast Paths: " + error + ")";
					}
				}

#ifdef HAVE_VULKAN
				// m73: frame generation (ps5/video/ps5_framegen.h), switched at the next flip.
				if (ps5["Frame Generation"])
				{
					flag = ps5::framegen::wanted();
					read_flag(ps5, "Frame Generation", flag);
					ps5::framegen::set_wanted(flag);
					note += flag ? " [frame generation: on]" : " [frame generation: off]";
				}

				// m73b: its decisions in colour
				if (ps5["Frame Generation Debug"])
				{
					flag = ps5::framegen::debug();
					read_flag(ps5, "Frame Generation Debug", flag);
					ps5::framegen::set_debug(flag);
					note += flag ? " [frame generation debug view: on]" : " [frame generation debug view: off]";
				}

				// m73b: its frame limit
				if (ps5["Frame Generation Limit"])
				{
					u32 fps = ps5::framegen::limit();
					read_count(ps5, "Frame Generation Limit", fps, 60);
					ps5::framegen::set_limit(fps);
					note += fps ? " [frame generation limit: " + std::to_string(fps) + "]" : " [frame generation limit: the game's own rate]";
				}

				// The method: FSR3, the only one (the clean-licence build: an earlier build's MihawkGen or Lossless Scaling runs FSR3)
				if (const YAML::Node node = ps5["Frame Generation Method"]; node && node.IsScalar())
				{
					ps5::framegen::method m = ps5::framegen::wanted_method();

					if (ps5::framegen::parse_method(node.Scalar(), m))
					{
						ps5::framegen::set_method(m);
						note += std::string(" [frame generation method: ") + ps5::framegen::method_name(m) + "]";
					}
					else if (const char* retired = ps5::framegen::retired_method(node.Scalar()))
					{
						note += std::string(" [frame generation method: FSR3 (") + retired + " is not in this build)]";
					}
					else
					{
						note += " (PS5/Frame Generation Method must be FSR3, not '" + node.Scalar() + "')";
					}
				}

				// m74: how many frames are shown for each of the game's
				if (ps5["Frame Generation Multiplier"])
				{
					u32 times = ps5::framegen::multiplier();
					read_count(ps5, "Frame Generation Multiplier", times, 4);
					ps5::framegen::set_multiplier(times);
					note += " [frame generation multiplier: x" + std::to_string(ps5::framegen::multiplier()) + "]";
				}
#endif

				// m61: the fast clock (ps5/platform/ps5_fast_clock.h).
				if (ps5["Fast Clock"])
				{
					flag = ps5::fastclock::on();
					read_flag(ps5, "Fast Clock", flag);
					ps5::fastclock::set(flag);
					note += ps5::fastclock::on() ? " [fast clock: on]" : " [fast clock: off]";
				}

				// m62: the spin and thread-count heuristics.
				if (ps5["Busy Wait Scale"] || ps5["Thread Count"] || ps5["SPU Reservation Waiter"])
				{
					u32 scale = utils::ps5_busy_wait_scale.load();
					u32 count = utils::ps5_thread_count.load();
					flag = g_ps5_spu_reservation_waiter.load();
					read_count(ps5, "Busy Wait Scale", scale, 400);
					read_count(ps5, "Thread Count", count, 64);
					read_flag(ps5, "SPU Reservation Waiter", flag);
					note += " [" + set_sync_knobs(scale, count, flag) + "]";
				}

				// v3.7: "SPU Reservation PUTLLUC CAS16" (acts while the mode is CAS16); before "SPU Reservation Commit", whose note says what is in
				// force (v3.8)
				if (ps5["SPU Reservation PUTLLUC CAS16"])
				{
					flag = ps5::rsv::g_switches.putlluc_cas16.load();
					read_flag(ps5, "SPU Reservation PUTLLUC CAS16", flag);

					if (flag != ps5::rsv::g_switches.putlluc_cas16.load())
					{
						log_rsv(true, "until this switch:"); // the counts until now
						ps5::rsv::g_switches.putlluc_cas16.store(flag);
						s_rsv_report.switched = true;
					}

					note += flag ? " [one-block SPU PUTLLUCs without vm::writer_lock while the mode is CAS16]" : " [SPU PUTLLUCs under vm::writer_lock]";
				}

				// AI-assisted (2026-11-04): "SPU Reservation Commit" (Lock or CAS16), "SPU Reservation Stats Seconds" and "SPU Reservation
				// Inaccurate One-Block Lock".
				if (const YAML::Node node = ps5["SPU Reservation Commit"]; node && node.IsScalar())
				{
					u32 mode = ps5::rsv::g_switches.mode.load();

					if (ps5::rsv::parse_mode(node.Scalar(), mode))
					{
						note += " [" + set_rsv_commit(mode) + "]";
					}
					else
					{
						note += fmt::format(" (PS5/SPU Reservation Commit '%s' is not Lock or CAS16)", node.Scalar());
					}
				}

				if (ps5["SPU Reservation Stats Seconds"])
				{
					u32 seconds = ps5::rsv::g_switches.report_seconds.load();
					read_count(ps5, "SPU Reservation Stats Seconds", seconds, 3600);
					ps5::rsv::g_switches.report_seconds.store(seconds);
					note += seconds ? fmt::format(" [RSV lines every %u s]", seconds) : std::string(" [RSV lines at a switch and at the end]");
				}

				if (ps5["SPU Reservation Inaccurate One-Block Lock"])
				{
					flag = ps5::rsv::g_switches.inaccurate_one_block_lock.load();
					read_flag(ps5, "SPU Reservation Inaccurate One-Block Lock", flag);
					ps5::rsv::g_switches.inaccurate_one_block_lock.store(flag);
					note += flag ? " [inaccurate one-block PUTLLCs under the lock]" : " [inaccurate one-block PUTLLCs lock-free, as upstream]";
					note += g_cfg.core.spu_accurate_reservations ? " (no effect now: Core/Accurate SPU Reservations is on)" : "";
				}

				if (ps5["Precise Usleep"] || ps5["Precise Audio Waits"] || ps5["Sleep Way"])
				{
					note += fmt::format(" [now: Sleep Way %s, Precise Usleep %s, Precise Audio Waits %s]", ps5::timing::way_name(ps5::timing::way()),
						ps5::timing::precise_usleep() ? "on" : "off", ps5::timing::precise_audio_waits() ? "on" : "off");
				}

				// Where threads run: "Audio SPU Core", "Thread CPUs" (a map; {} names none) and "Other Threads CPUs" (0: the default); the
				// threads that exist move at once.
				bool placement = false;
				audio_place place = s_placement.place;

				if (const YAML::Node node = ps5["Audio SPU Core"]; node && node.IsScalar())
				{
					if (parse_audio_place(node.Scalar(), place))
					{
						placement = true;
					}
					else
					{
						note += fmt::format(" (PS5/Audio SPU Core '%s' is not Core, Thread or Off)", node.Scalar());
					}
				}

				if (const YAML::Node node = ps5["SPU Placement"]; node && node.IsScalar())
				{
					bool spread = false;
					bool main_core = false;

					if (parse_spu_placement(node.Scalar(), spread, main_core))
					{
						ps5::thread::set_spu_spread(spread ? spread_cpus(s_placement.usable, main_core) : std::vector<int>{});
						s_placement.spread = spread;
						s_placement.spread_main = main_core;
						note += !spread ? " [SPU Placement Off]" : main_core ? " [SPU Placement Spread Main]" : " [SPU Placement Spread]";
						placement = true;
					}
					else
					{
						note += fmt::format(" (PS5/SPU Placement '%s' is not Spread, Spread Main or Off)", node.Scalar());
					}
				}

				if (const YAML::Node cpus = ps5["Thread CPUs"])
				{
					if (cpus.IsMap() || cpus.IsNull())
					{
						s_placement.thread_cpus = cpus.IsMap() ? read_thread_cpus(cpus, "PS5/Thread CPUs") : std::vector<std::pair<std::string, u64>>{};
						placement = true;
					}
					else
					{
						note += " (PS5/Thread CPUs must be a map of thread-name text to a CPU mask, or {})";
					}
				}

				if (const YAML::Node node = ps5["Other Threads CPUs"])
				{
					u64 mask = 0;

					if (read_mask(node, "PS5/Other Threads CPUs", mask, true))
					{
						s_placement.other_threads_cpus = mask;
						placement = true;
					}
					else
					{
						note += " (PS5/Other Threads CPUs must be a CPU mask, or 0 for the default)";
					}
				}

				if (placement)
				{
					const std::string text = apply_thread_placement(place, true);
					ps5::log::info("THREAD", "%s", text.c_str());
					note += " [" + text + "]";
				}

				// m70: "Freeze" (a list, replacing ps5.yml's: the values a step or a test mode holds; an empty list holds none).
				if (const YAML::Node list = ps5["Freeze"])
				{
					std::vector<ps5::memtools::freeze> freezes;

					if (list.IsSequence())
					{
						for (const auto& item : list)
						{
							ps5::memtools::freeze f;
							std::string why;

							if (item.IsScalar() && ps5::memtools::parse_freeze(item.Scalar(), f, why))
							{
								freezes.push_back(std::move(f));
							}
							else
							{
								note += fmt::format(" (an entry of PS5/Freeze is ignored: %s)", item.IsScalar() ? why : std::string("it must be a text"));
							}
						}
					}
					else
					{
						note += " (PS5/Freeze must be a list)";
					}

					std::string texts;

					for (const auto& f : freezes)
					{
						texts += (texts.empty() ? "" : ", ") + f.text;
					}

					ps5::memtools::set_freezes(std::move(freezes));
					note += fmt::format(" [freeze: %zu value(s) for this game%s%s]", ps5::memtools::count_applying(), texts.empty() ? "" : ": ", texts);
				}

				// m70: "Usleep Rules" (a list, replacing the rules of every title; the running game's hold at once).
				if (const YAML::Node rules = ps5["Usleep Rules"])
				{
					std::vector<ps5::timing::usleep_rule> list;
					read_usleep_rules(rules, "PS5/Usleep Rules", list);
					ps5::timing::set_usleep_rules(list);
					const std::string text = ps5::timing::usleep_rules_text();
					note += " [usleep rules: " + (text.empty() ? std::string("none for this game") : text) + "]";
				}

				if (ps5["Thread Priorities"] || ps5["High Priority"] || ps5["Low Priority"])
				{
					ps5::thread::priority_scheme scheme = ps5::thread::get_priority_scheme();
					u32 high = 0;
					u32 low = 0;
					read_count(ps5, "High Priority", high, 767);
					read_count(ps5, "Low Priority", low, 767);

					if (const YAML::Node node = ps5["Thread Priorities"]; node && node.IsScalar() && !parse_priority_scheme(node.Scalar(), scheme))
					{
						note += fmt::format(" (PS5/Thread Priorities '%s' is not POSIX or Console)", node.Scalar());
					}

					const std::string text = ps5::thread::set_priority_scheme(scheme, static_cast<int>(high), static_cast<int>(low));
					ps5::log::info("THREAD", "priorities: %s", text.c_str());
					note += " [priorities: " + text + "]";
				}
			}

			root.remove("PS5");
			rpcs3_yaml = root.size() ? YAML::Dump(root) : std::string{};
		}

		// m70: settings that must not change under a running game. "Accurate SPU Reservations" switched by a test mode while inFamous ran
		// hung it at once (2026-10-06, run ifA: no frame after the switch, every time); RPCS3 does not mark it as dynamic. MW2 survived the
		// same switch, but a game cannot be trusted to: it is dropped from a step or a test mode while a game runs (a game's custom
		// configuration sets it at boot).
		if (!rpcs3_yaml.empty() && (Emu.IsRunning() || Emu.IsPaused()))
		{
			if (auto [cfg_root, cfg_error] = yaml_load(rpcs3_yaml); cfg_error.empty() && cfg_root.IsMap())
			{
				if (YAML::Node core = cfg_root["Core"]; core && core.IsMap() && core["Accurate SPU Reservations"])
				{
					core.remove("Accurate SPU Reservations");

					if (core.size() == 0)
					{
						cfg_root.remove("Core");
					}

					rpcs3_yaml = cfg_root.size() ? YAML::Dump(cfg_root) : std::string{};
					note += " (Core/Accurate SPU Reservations left as it is: it does not change while a game runs; switching it hung inFamous)";
				}
			}
		}

		const bool known = rpcs3_yaml.empty() || g_cfg.validate(rpcs3_yaml); // strict: says whether every key and value is one RPCS3 knows
		const bool applied = rpcs3_yaml.empty() || g_cfg.from_string(rpcs3_yaml);
		note += known && applied ? std::string{} : " (RPCS3 does not accept all of it: see RPCS3.log)";

		// Raising "PPU Threads" while the game runs is safe; lowering it is not: RPCS3 keeps a memory lock slot for each of
		// them (Emu/Memory/vm.cpp, g_locks) and looks only at the first "PPU Threads" slots, so a thread that holds a slot
		// above the new limit would be missed by whoever waits for the readers to leave.
		if (g_cfg.core.ppu_threads.get() < ppu_threads_before)
		{
			g_cfg.core.ppu_threads.set(ppu_threads_before);
			note += fmt::format(" (PPU Threads stays %d: it cannot be lowered while the game runs)", ppu_threads_before);
		}

		return note;
	}

	// Step and test mode pop-ups follow the launcher setting for the duration of a game.
	bool s_bench_notifications = true;

	// Applies an entry of "Steps" (ps5.yml) to RPCS3's configuration while the game runs.
	void apply_config_step(const config_step& step, usz index, usz count, double at_seconds)
	{
		ps5::frameprof::mark(fmt::format("after step %u of %u", static_cast<unsigned>(index + 1), static_cast<unsigned>(count))); // m60
		const std::string note = apply_settings(step.yaml);

		sys_log.notice("PS5 step %u of %u, %.1f s into the run: %s%s", index + 1, count, at_seconds, step.what, note);
		ps5::sessionlog::event("step %u of %u: %s%s", static_cast<unsigned>(index + 1), static_cast<unsigned>(count), step.what.c_str(), note.c_str()); // m79
		ps5::log::info("STEP", "step %u of %u at +%.1f s: %s%s", static_cast<unsigned>(index + 1), static_cast<unsigned>(count), at_seconds, step.what.c_str(), note.c_str());
		if (s_bench_notifications)
		{
			ps5::platform::notify(fmt::format("RPCS3 step %u: %s", index + 1, step.what));
		}
	}

	// Applies test mode `index` (ps5/platform/ps5_test_modes.h): the profiler's window ends first, so that each window has one mode.
	void apply_test_mode(const std::vector<test_mode>& modes, usz index, double at_seconds, const char* why)
	{
		const test_mode& mode = modes[index];
		const std::string label = fmt::format("%u/%u %s", static_cast<unsigned>(index + 1), static_cast<unsigned>(modes.size()), mode.name);

		ps5::prof::cut(fmt::format("test mode %s next (%s)", label, why));
		ps5::frameprof::mark(label); // m60: the frames of the mode that ends get their own report
		ps5::sessionlog::event("test mode %s (%s)", label.c_str(), why); // m79

		// m70: how often the running game's usleep rules matched so far (running totals).
		if (const std::string rules = ps5::timing::usleep_rules_text(); !rules.empty())
		{
			ps5::log::info("MODE", "usleep rules so far: %s", rules.c_str());
		}

		const std::string note = apply_settings(mode.set.yaml);
		ps5::modes::set_text(label);

		sys_log.notice("PS5 test mode %s, %.1f s into the run (%s): %s%s", label, at_seconds, why, mode.set.what, note);
		ps5::log::info("MODE", "test mode %s at +%.1f s (%s): %s%s", label.c_str(), at_seconds, why, mode.set.what.c_str(), note.c_str());

		// m58: what the RSX fast paths did so far (running totals), so that a mode's share can be told from the next line's.
		if (ps5::rsxfast::g_mask.load() || ps5::rsxfast::stats().dynstate_skipped || ps5::rsxfast::stats().fifo_inline || ps5::rsxfast::stats().indices_stored)
		{
			ps5::log::info("RSX", "fast paths now %s; so far: %s", ps5::rsxfast::text(ps5::rsxfast::g_mask.load()).c_str(), ps5::rsxfast::stats_text().c_str());
		}

		// m67: the vertex copies so far (running totals, whatever is on).
		if (ps5::rsxfast::stats().vtx_single || ps5::rsxfast::stats().vtx_multi)
		{
			ps5::log::info("RSX", "vertex copies so far: %s", ps5::rsxfast::vertex_text().c_str());
		}

#ifdef HAVE_VULKAN
		// m72: what vkq queued and waited for so far.
		if (ps5::vkq::installed())
		{
			ps5::log::info("RSX", "%s", ps5::vkq::stats_text().c_str());
		}
#endif
		if (s_bench_notifications)
		{
			ps5::platform::notify(fmt::format("RPCS3 mode %s", label));
		}
	}

	// Two fingers on the touch pad of any controller, held a third of a second without pressing the pad down, or L3 + R3 held a second:
	// once, until the fingers have left the pad and the sticks are let go. Asked from the loop that serves the game. (PS3 games get
	// nothing from touches: only the pad's button is mapped, to Select. L3 and R3 do reach the game.) Other holding times make other
	// switches: the savestate's is two fingers only (`sticks` 0), for "Save State Touch Seconds".
	class touch_switch
	{
	public:
		explicit touch_switch(std::chrono::milliseconds two_fingers = 330ms, std::chrono::milliseconds sticks = 1000ms)
			: m_two_fingers(two_fingers)
			, m_sticks(sticks)
		{
		}

		bool operator()()
		{
			namespace sb = ps5::input::sce_pad_button;
			constexpr uint32_t sticks = sb::l3 | sb::r3;
			const bool use_sticks = m_sticks.count() > 0;

			bool two = false;
			bool both_sticks = false;
			bool none = true;
			auto& service = ps5::input::pad_service::get();

			for (int slot = 0; slot < ps5::input::max_pads; slot++)
			{
				const ps5::input::pad_sample sample = service.read(slot);

				if (!sample.valid || !sample.connected)
				{
					continue;
				}

				if (sample.data.touch_count >= 2 && !(sample.data.buttons & sb::touch_pad))
				{
					two = true;
				}

				if (use_sticks && (sample.data.buttons & sticks) == sticks)
				{
					both_sticks = true;
				}

				if (sample.data.touch_count > 0 || (use_sticks && (sample.data.buttons & sticks)))
				{
					none = false;
				}
			}

			const auto now = std::chrono::steady_clock::now();

			if (!m_armed)
			{
				m_armed = none;
				return false;
			}

			if (!two && !both_sticks)
			{
				m_holding = false;
				return false;
			}

			if (!m_holding)
			{
				m_holding = true;
				m_since = now;
			}

			if (now - m_since >= (two ? m_two_fingers : m_sticks))
			{
				m_holding = false;
				m_armed = false;
				return true;
			}

			return false;
		}

	private:
		std::chrono::milliseconds m_two_fingers;
		std::chrono::milliseconds m_sticks;
		bool m_armed = true;
		bool m_holding = false;
		std::chrono::steady_clock::time_point m_since;
	};

	// Run until the program exits, the launcher requests a stop or a nonzero timeout expires.
	// Games log progress regardless of the notification setting.
	program_result run_program(const boot_target& target, u32 seconds, u32 progress_seconds, u32 profile_seconds, const std::vector<config_step>& steps,
		const std::vector<test_mode>& modes, u32 mode_seconds, u32 save_touch_seconds, program_output& tty, const std::function<bool()>& leave,
		game_notices notices)
	{
		const std::string path = resolve_boot_path(target.path);

		// (AI-assisted) What the launcher tells the person of a game that is not there ("not found" alone gave no reason): the list of games was made
		// before the drive was taken off, half of the 74 such starts with 1.0, or before the game's folder was moved, renamed or deleted. (A drive that
		// just dropped out can still be mounted: it answers with an error of its own then, "Device not configured", not with "Not found".)
		const auto gone_problem = [&target, &path]() -> const char*
		{
			fs::stat_t st{};
			const std::string drive = ps5::hdd0::drive_of(target.path);
			const bool error = !drive.empty() && !fs::get_stat(path, st) && fs::g_tls_error == fs::error::unknown;
			const std::string answer = error ? fmt::format("%s", fs::g_tls_error) : std::string();
			const bool drive_gone = error || (!drive.empty() && !ps5::hdd0::mounted(drive));
			ps5::log::info("BOOT", "%s", error ? (drive + " does not answer: " + answer).c_str() : drive_gone ? (drive + ": no drive is connected there").c_str() :
				"it was moved, renamed or deleted since the last look for games");
			return drive_gone ? shelf::k_problem_drive_gone : shelf::k_problem_files_gone;
		};

		if (path.empty() || (!fs::is_file(path) && !fs::is_dir(path)))
		{
			ps5::log::error("BOOT", "%s: not found (as %s)", target.path.c_str(), path.empty() ? "an unmounted PS3 path" : path.c_str());

			if (target.game)
			{
				ps5::platform::notify("RPCS3: game not found: " + ascii(target.path));
			}

			return {"not found", false, false, false, 0.0, false, gone_problem()};
		}

		reset_placement("a new program");

		// PS5SX3 TB19: a game that exitspawned and then ended on its own left continuous mode on (only RPCS3's Qt window resets it), so its
		// stop kept its disc image loaded, and the next disc image's load_iso() was a no-op: the next game booted as the earlier one (TB18.8:
		// Dragon Age: Origins' installer -> eclipse.self, then The Darkness booted as BLUS30649). Off for this boot, and the image dropped.
		// (AI-assisted) And when the program it started did not boot, what was meant for that one stayed too (BootGame puts back the arguments, the
		// disc's folder, /dev_hdd1 and the licence key): with 1.0, 13 later starts on 2 consoles ended "Failed to decrypt content", and on 8
		// consoles another game ran under the earlier program's title ID, or under none. Kill() of a stopped emulator clears these and no more.
		if (Emu.ContinuousModeEnabled(true))
		{
			ps5::log::info("BOOT", "the previous game had exitspawned (continuous mode was still on): its disc image is unloaded before this boot, and "
				"what it had handed on to the next program is dropped");
			unload_iso();

			if (Emu.IsStopped(true))
			{
				Emu.Kill(false);
			}
		}

		ps5::log::stage("booting %s%s", target.game ? "the game " : "", path.c_str());
		ps5::mem::log_report("before the boot", true);
		ps5::log::info("FD", "before the boot: %s; the game files' pool: %s", ps5::fdlimit::census_text().c_str(), ps5::fdpool::global().stats_text().c_str()); // TB15.3: what earlier games left open
		ps5::log::info("MEM", "before the boot: renderer: %s", ps5::rsxmem::text().c_str()); // TB6: what earlier games left (no pipelines expected)
		tty.start();
		ps5::log::clear_rpcs3_fatal();

		const auto start = std::chrono::steady_clock::now();
		Emu.SetForceBoot(true);

		// m47e: a savestate is booted with its game's title ID (savestates/<title ID>/<title ID>_n_m.SAVESTAT.zst), as RPCS3's own
		// frontend does. A PSN game the launcher runs from a game folder outside dev_hdd0 (games/NPEB00882) is saved as
		// /dev_hdd0/game/<ID>/...; RPCS3 finds such a game again through games.yml by that ID, and without it looked in dev_hdd0 only
		// ("Failed to open executable", then a fatal error restoring the game's open files: GTA IV's EU version from the owner's savestate).
		std::string savestate_title_id;
		const bool savestate = path.ends_with(".SAVESTAT") || path.ends_with(".SAVESTAT.zst");

		if (savestate)
		{
			const std::string dir = fs::get_parent_dir(path);
			savestate_title_id = dir.substr(dir.find_last_of('/') + 1);

			if (savestate_title_id.size() != 9)
			{
				const std::string name = path.substr(path.find_last_of('/') + 1);
				savestate_title_id = name.substr(0, name.find('_'));
			}

			if (savestate_title_id.size() != 9)
			{
				savestate_title_id.clear();
			}

			ps5::log::info("SAVE", "booting the savestate %s as %s", path.c_str(), savestate_title_id.empty() ? "(no title ID in its path)" : savestate_title_id.c_str());
		}

		// PS5SX3 TB8: the patches an earlier program had applied are not this boot's (the session log names this boot's below).
		ps5::patchdefaults::take_applied();

		// A disc image that is not all there (TB5: one console's GTA IV image, whose EBOOT.BIN lay past the end of the file, failed eight boots in
		// a row with an error that did not say so; 1.0: 60 starts on 39 consoles). When the EBOOT.BIN is there the game starts, and stops or
		// crashes where it reads a file that is not (43 reports on 28 consoles). So it is looked at before the start: the log says it at once, and
		// the screen once the game runs. (AI-assisted)
		const shelf::image_shortage shortage = target.game && !ps5::discplay::is_image_path(path) ? shelf::image_shortage_of(path) : shelf::image_shortage{};

		if (shortage.need)
		{
			ps5::log::warning("BOOT", "%s is %llu of the %llu bytes of its disc: %s", path.c_str(), static_cast<unsigned long long>(shortage.have),
				static_cast<unsigned long long>(shortage.need), !shortage.files ? "only padding after its last file is missing" :
				fmt::format("%u file(s) missing or cut, the first %s (an incomplete copy, or one that is still being written)", shortage.files, shortage.first).c_str());
		}

		if (const game_boot_result result = Emu.BootGame(path, savestate_title_id); result != game_boot_result::no_errors)
		{
			const std::string why = fmt::format("%s", result);
			ps5::log::error("BOOT", "%s did not boot: %s (RPCS3.log has the details)", path.c_str(), why.c_str());
			// PS5SX3 TB25: not after a boot that read the disc: "Firmware is too old" comes from the image's PARAM.SFO, and "Nothing to boot"
			// after an install disc's packages went in, so a missing key is not what went wrong (TB24.1: 9 starts of decrypted images without a
			// key file were told "encrypted, its key is missing" instead of the firmware they need, and the shelf's explanation was left out).
			// (Nor for an image whose EBOOT.BIN reads: it is not encrypted. 1.0: 11 failed starts on 7 consoles were told so all the same. AI-assisted)
			const bool truncated = shortage.files != 0 && result != game_boot_result::firmware_version;
			const bool no_key = !truncated && result != game_boot_result::firmware_version && result != game_boot_result::nothing_to_boot && iso_without_key(path) &&
				!shelf::image_program_reads(path);

			if (truncated)
			{
				ps5::log::error("BOOT", "%s is %llu bytes, but the disc it holds is %llu bytes: an incomplete copy (copy the disc image again)", path.c_str(),
					static_cast<unsigned long long>(shortage.have), static_cast<unsigned long long>(shortage.need));
			}

			if (no_key)
			{
				ps5::log::error("BOOT", "%s has no .dkey or .key file next to it, above it or in RPCS3's redump key folder: a Redump disc image is encrypted, and RPCS3 reads it only with its key", path.c_str());
			}

			// PS5SX3 TB9: what the game's files say about RPCS3's few words (TB8: a disc folder whose EBOOT.BIN was still encrypted started 18
			// times, PSN games without their licence, games that need a newer PS3 firmware): the log says what was found, the notification and
			// the launcher's message (program_result::problem, in the menu's language) what to do.
			const shelf::start_error kind = result == game_boot_result::firmware_version ? shelf::start_error::firmware_too_old
				: result == game_boot_result::decryption_error ? shelf::start_error::decryption
				: result == game_boot_result::invalid_file_or_folder ? shelf::start_error::invalid_file
				: result == game_boot_result::nothing_to_boot ? shelf::start_error::nothing_to_boot : shelf::start_error::other; // (PS5SX3 TB25)
			// (An incomplete image and a missing key are said by the launcher's message too: until 1.0 it had only RPCS3's words for them. AI-assisted)
			shelf::start_failure failure = truncated ? shelf::start_failure{shelf::incomplete_image_problem(shortage), {}}
				: no_key ? shelf::start_failure{shelf::k_problem_image_without_key, {}}
				: shelf::explain_start_failure(path, kind, ps5::firmware::installed_version());

			// (AI-assisted) What is left of "Invalid file or folder" after all that: a program whose beginning is right and whose rest is zeros, a
			// filler or noise, from a copy or a download that did not finish (1.0: 7 reports of 4 consoles, "Invalid or unsupported PPU executable
			// format"; one of them played the game from another copy later). It reads the same when its drive dropped out in the middle (1 report):
			// then the game is not there now. Neither is said of a savestate or of the disc in the drive.
			if (kind == shelf::start_error::invalid_file && !savestate && !ps5::discplay::is_image_path(path))
			{
				if (!fs::is_file(path) && !fs::is_dir(path))
				{
					failure.problem = gone_problem();
				}
				else if (failure.problem.empty())
				{
					failure.problem = shelf::k_problem_damaged;
				}
			}

			if (!failure.log.empty())
			{
				// (The firmware: <root>/PS3UPDAT.PUP is installed at a start when it is newer than the installed one; the launcher
				// installs one from a USB drive or the games folder when it is newer than an installed one before 4.92, ps5_launcher_packages.cpp.)
				ps5::log::error("BOOT", "%s%s", failure.log.c_str(), kind != shelf::start_error::firmware_too_old ? "" :
					fmt::format(": a PS3UPDAT.PUP of that version or newer on a USB drive or in the games folder is installed at the launcher's next look for "
						"games, one at %s at the next start", ps5::firmware::pup_path()).c_str());
			}

			if (target.game)
			{
				// TB7: the key's case says what to do (TB6: one player started an encrypted Redump iso without its key four times in 25 minutes,
				// the pop-up then said "did not boot: Nothing to boot. No .dkey next to the iso?").
				ps5::platform::notify(!failure.problem.empty() ? "RPCS3: " + ascii(failure.problem, 400) : fmt::format("RPCS3: the game did not boot: %s", ascii(why)));
			}

			const bool stopped = stop_emulator();
			tty.finish();
			return {"did not boot: " + why, false, false, false, 0.0, !stopped, failure.problem};
		}

		ps5::log::stage("booted: title ID '%s', PPU decoder %s, SPU decoder %s, renderer %s", Emu.GetTitleID().c_str(),
			fmt::format("%s", g_cfg.core.ppu_decoder.get()).c_str(), fmt::format("%s", g_cfg.core.spu_decoder.get()).c_str(),
			fmt::format("%s", g_cfg.video.renderer.get()).c_str());

		if (shortage.files)
		{
			ps5::platform::notify(fmt::format("RPCS3: this disc image is not complete (%.1f of %.1f GB): the game can stop or crash where the rest is missing. Copy it again",
				shortage.have / 1e9, shortage.need / 1e9));
		}

		// Which executable runs: a disc game boots its update from /dev_hdd0/game/<ID>/ when one is installed, and patches
		// (patches/patch.yml, on in config/patch_config.yml) match the executable's hash and the app version.
		ps5::log::info("GAME", "executable: %s; app version %s; hash %s", Emu.GetBoot().c_str(), Emu.GetAppVersion().c_str(), Emu.GetExecutableHash().c_str());

		// The firmware libraries this run loads as the firmware's code (LLE), or forces to the built-in version (HLE), beyond RPCS3's own table:
		// "Core: Libraries Control" as the boot left it (config.yml, ps5.yml, the game's configuration, which the launcher's "Firmware libraries"
		// option writes). Without the PS3 firmware every library is forced to HLE for the boot, so only the count of those is told.
		{
			std::string lle;
			usz hle = 0;

			for (const std::string& entry : g_cfg.core.libraries_control.get_set())
			{
				if (entry.ends_with(":lle"))
				{
					lle += (lle.empty() ? "" : ", ") + entry.substr(0, entry.size() - 4);
				}
				else
				{
					hle++;
				}
			}

			ps5::log::info("GAME", "firmware libraries: %s", lle.empty() && !hle ? "RPCS3's own table (no overrides)" :
				fmt::format("as the firmware's code (LLE): %s; forced to the built-in version (HLE): %u", lle.empty() ? "none" : lle.substr(0, 400), hle).c_str());
		}

		game_progress progress;

		if (target.game)
		{
			progress.start(start, progress_seconds, notices);
			ps5::prof::start(profile_seconds); // 0 = off
		}

		// m57: the frame profiler's run (before the first test mode, which names its first window).
		if (target.game)
		{
			ps5::frameprof::start(Emu.GetTitleID());
		}

		// m79: the session log (ps5/platform/ps5_sessionlog.h): a game's run, from here to the end of the loop.
		if (target.game)
		{
			// PS5SX3 TB19: the dedicated PPU core, before the settings line names it
			const std::string ppu_core_text = start_dedicated_ppu_core(Emu.GetTitleID());

			ps5::sessionlog::begin(Emu.GetTitleID(), Emu.GetTitle(), fmt::format("about: %s; app version %s; executable %s (hash %s); PPU decoder %s, SPU decoder %s, "
				"renderer %s, resolution scale %u%%, PPU threads %u, SPU threads %u; build %s; %s (%s)",
				path, Emu.GetAppVersion(), Emu.GetBoot(), Emu.GetExecutableHash(), g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_cfg.video.renderer.get(),
				g_cfg.video.resolution_scale_percent.get(), g_cfg.core.ppu_threads.get(), g_cfg.core.preferred_spu_threads.get(), rpcs3::get_verbose_version(), PS5SX3_TEST_BUILD_LABEL, PS5SX3_TEST_BUILD_TEXT));

			// What a per-game comparison needs to know about the run (the logger puts it in the report with the session): the display, frame
			// generation, the limits and modes, the GPU profile, and how many game-specific tweaks hold.
#ifdef HAVE_VULKAN
			const ps5::video::display_mode shown = ps5::video::last_display_mode();
			const bool framegen_wanted = ps5::framegen::wanted();
			// TB18: "auto" while Auto decides in the run (it starts off at a display below 100 Hz: ps5/launcher/ps5_launcher_framegen.h); "chosen"
			// while the run decides for a person's On there
			const bool framegen_auto = !framegen_wanted && ps5::framegen::auto_may_change();
			const bool framegen_chosen = ps5::framegen::chosen_on() && ps5::framegen::auto_may_change();
			const std::uint32_t framegen_limit = ps5::framegen::limit();
			const std::uint32_t framegen_multiplier = ps5::framegen::multiplier();
			const char* const framegen_method = ps5::framegen::method_name(ps5::framegen::wanted_method());
#else
			// The host harness: no Vulkan for games, so no display and no frame generation (zeros).
			const struct { unsigned width = 0, height = 0; double hz = 0.0; } shown;
			const bool framegen_wanted = false;
			const bool framegen_auto = false, framegen_chosen = false;
			const std::uint32_t framegen_limit = 0, framegen_multiplier = 0;
			const char* const framegen_method = "none";
#endif
			ps5::sessionlog::event("settings: display %ux%u at %.2f Hz; frame generation %s (limit %u, x%u, %s); frame limit %s, V-Sync %s, shader mode %s, output scaling %s, "
				"RSX FIFO %s; GPU profile %s; frozen values %zu; HUD %s; vblank rate %d; dedicated PPU core %s; multithreaded RSX %s; %s",
				shown.width, shown.height, shown.hz, framegen_chosen ? "chosen" : framegen_wanted ? "wanted" : framegen_auto ? "auto" : "off", framegen_limit, framegen_multiplier, framegen_method,
				fmt::format("%s", g_cfg.video.frame_limit.get()).c_str(), fmt::format("%s", g_cfg.video.vsync.get()).c_str(),
				fmt::format("%s", g_cfg.video.shadermode.get()).c_str(), fmt::format("%s", g_cfg.video.output_scaling.get()).c_str(),
				fmt::format("%s", g_cfg.core.rsx_fifo_accuracy.get()).c_str(), ps5::gpuprof::wanted() ? "on" : "off", ps5::memtools::count_applying(), ps5_hud_state_text(),
				static_cast<int>(g_cfg.video.vblank_rate.get()), ppu_core_text.c_str(), ps5::mtrsx::session_text().c_str(), ps5::patchdefaults::session_text().c_str());

			// PS5SX3 TB8: the patches RPCS3 applied as the game loaded, for comparing runs (docs/PS5_CHEATS.md, "Logs"); what is on of the
			// cheats follows when they are read (ps5::cheats::started below), and the loop adds the patches a library applies later.
			ps5::sessionlog::event_text("[PATCHES] applied: " + ps5::patchdefaults::applied_json(ps5::patchdefaults::take_applied()));
		}

		// The test modes (ps5/platform/ps5_test_modes.h): the first one now, the next one at each touch (or every "Test Mode Seconds").
		const bool use_modes = target.game && !modes.empty();
		usz mode_index = 0;
		touch_switch mode_touch;
		auto next_mode_time = start + std::chrono::seconds(mode_seconds);

		if (use_modes)
		{
			ps5::log::info("MODE", "%zu test modes; two fingers on the touch pad for a third of a second (or L3 + R3 held a second) switch to the next one%s", modes.size(),
				mode_seconds ? fmt::format(", and so does every %u s without a touch", mode_seconds).c_str() : "");
			apply_test_mode(modes, 0, 0.0, "the game starts");
		}

		// "Save State Touch Seconds": two fingers held that long on the touch pad save the game's state (RPCS3's savestate, in
		// <root>/savestates/<title ID>/) and close the game, so that later runs boot that very moment again (boot.txt: "game
		// savestates/<title ID>/<file>.SAVESTAT.zst") and a test can be run in the same place of a game without a person playing to it.
		const bool use_save_touch = target.game && save_touch_seconds;
		touch_switch save_touch{std::chrono::milliseconds(u64{save_touch_seconds} * 1000), 0ms};
		// m43: the memory dump's gesture (L3 + R3 only: two fingers stay the savestate's) and the frozen values.
		const bool use_dump_touch = target.game && s_memdump_seconds;
		touch_switch dump_touch{std::chrono::hours(24), std::chrono::milliseconds(u64{s_memdump_seconds} * 1000)};
		auto freeze_report_at = std::chrono::steady_clock::now() + 10s;
		u32 fast_clock_checks = 0; // m61
		u32 fast_path_checks = 0;
		usz next_timed_dump = 0; // m45
		std::string title_id = Emu.GetTitleID();

		// m70: the running game's "Usleep Rules" hold (no game: none).
		ps5::timing::set_usleep_title(target.game ? title_id : std::string());

		if (const std::string rules = ps5::timing::usleep_rules_text(); !rules.empty())
		{
			ps5::log::info("CFG", "Usleep Rules for this game: %s", rules.c_str());
		}

		// m69: a game named in "Title Steps" runs its own steps instead of "Steps".
		const std::vector<config_step>* game_steps = &steps;

		if (target.game)
		{
			if (const auto found = s_title_steps.find(title_id); found != s_title_steps.end())
			{
				game_steps = &found->second;
				std::string what;

				for (const config_step& step : found->second)
				{
					what += fmt::format("%s%u s: %s", what.empty() ? "" : "; ", step.after_seconds, step.what);
				}

				ps5::log::info("CFG", "Title Steps: %s runs its own %zu step(s) instead of the %zu of PS5/Steps%s%s", title_id.c_str(), found->second.size(),
					steps.size(), what.empty() ? "" : ": ", what.c_str());
			}
		}

		usz next_frame_dump = 0;     // m52: the next of "Frame Dump At Seconds"
		usz next_rsx_capture = 0;    // m76: the next of "RSX Capture At Seconds"
		bool frame_dump_armed = false; // m52: the burst before the next timed switch of the test modes was asked for
		ps5::framedump::set_title(title_id);

		// m53: the freezes that name a game hold only while it runs (and the previous game's are gone even when this is no game).
		ps5::memtools::set_game({}, {});

		if (target.game)
		{
			const std::string version = Emu.GetAppVersion();

			if (const usz n = ps5::memtools::set_game(title_id, version))
			{
				ps5::log::info("FREEZE", "%zu frozen value(s) hold for %s %s", n, title_id.c_str(), version.c_str());
			}
		}

		// m81: the cheats of the game (ps5/platform/ps5_cheats_runtime.h; the home menu's Cheats page turns them on and off).
		ps5::cheats::started(target.game ? title_id : std::string{}, target.game ? Emu.GetAppVersion() : std::string{});

#ifdef RPCS3_PS5_HOST
		// The host harness's test of the home menu's Game patches page (tools/ps5/host/run-tests.sh, "cheats"): PS5_PATCHMENU_TEST=1 lists
		// the game's patches, turns the first one over as Cross on its line does, and lists them again.
		if (target.game && std::getenv("PS5_PATCHMENU_TEST"))
		{
			const auto list = [](const char* when)
			{
				std::string text;

				for (const ps5::patchmenu::row& r : ps5::patchmenu::rows())
				{
					text += fmt::format("%s\"%s\" %s (at boot %s)", text.empty() ? "" : ", ", r.description, r.on ? "on" : "off", r.on_at_boot ? "on" : "off");
				}

				ps5::log::info("PATCHMENU", "%s: %s", when, text.empty() ? "no patches" : text.c_str());
			};

			list("before");

			if (const auto rows = ps5::patchmenu::rows(); !rows.empty())
			{
				std::string error;

				if (!ps5::patchmenu::set(0, !rows[0].on, error))
				{
					ps5::log::error("PATCHMENU", "%s", error.c_str());
				}
			}

			list("after");
		}

		// PS5SX3 TB8: pictures of the in-game menu for this game (ps5/video/ps5_xmb_menu.h; run-tests.sh "in-game menu"):
		// PS5_XMB_SHOTS=<folder>.
		if (const char* shots = std::getenv("PS5_XMB_SHOTS"); target.game && shots && *shots)
		{
			ps5::xmbshots::run(shots);
		}
#endif
		u32 saves_asked = 0;
		bool hostprof_started = false;
		bool inserts_logged = false;
		auto float_check_at = std::chrono::steady_clock::now() + std::chrono::seconds(30); // m36: the float check's report

		if (use_save_touch)
		{
			ps5::log::info("SAVE", "two fingers on the touch pad for %u s save the game's state and close the game (Compatible Savestate Mode %s)", save_touch_seconds,
				g_cfg.savestate.compatible_mode ? "on" : "off: a busy SPU can refuse it");
		}

		auto next_beat = start + 5s;
		u32 beats = 0; // the first heartbeat of a program, and then one a minute, say where the direct memory is
		auto last_beat = start, last_detail = start, steady_since = start; // the heartbeat's rate (below)
		u64 beat_frames = 0;
		auto next_tty = start;
		bool ended = false;
		bool left = false;
		auto step_start = std::chrono::steady_clock::now();
		usz next_step = 0;

		// A thread that dies on a fatal error (a crash in the game's code, an RSX failure) does not stop the emulator: the
		// game just goes quiet, and the run would idle to its time limit. RPCS3's logger says when it happened; a game
		// that flips no frame in the 5 seconds after that is over.
		bool died = false;
		std::string fatal;
		auto fatal_time = start;
		u64 fatal_frames = 0;

		// PS5SX3 TB15.3: a restart in place (the home menu's Restart Game, which runs inside run_main_thread_tasks() below, or an executable
		// the game boots) stops the run and boots the next one while this loop goes on: on_stop counts the stopped runs and forgets the
		// stopped run's fatal error (ps5_log.h). The loop forgets its own copy too: TB13.1's tester restarted Formula One Championship
		// Edition from the home menu after turning its 60 FPS patch off, the game's audio thread crashed while the game shut down for it
		// ("Access violation writing location 0x68"), and the restarted game was stopped 5 s later for that old error, before its
		// first frame.
		unsigned long long runs_stopped = ps5::log::rpcs3_runs_stopped();

		while (!ps5::platform::exit_requested())
		{
			ps5::platform::run_main_thread_tasks();

			const auto now = std::chrono::steady_clock::now();

			if (Emu.IsStopped(true))
			{
				ended = true;
				break;
			}

			if (const unsigned long long stops = ps5::log::rpcs3_runs_stopped(); stops != runs_stopped)
			{
				runs_stopped = stops;
				ps5::log::info("GAME", "the game started again in place after %.1f s (the home menu's Restart Game, or an executable the game booted)%s%s",
					std::chrono::duration<double>(now - start).count(), fatal.empty() ? "" : ": the fatal error of the run before no longer counts: ", fatal.c_str());
				fatal.clear();
				fatal_time = now;
				fatal_frames = 0;
				step_start = now;
				next_step = 0;

				if (target.game)
				{
					title_id = Emu.GetTitleID();
					const auto found = s_title_steps.find(title_id);
					game_steps = found != s_title_steps.end() ? &found->second : &steps;
					start_dedicated_ppu_core(title_id);

					if (use_modes)
					{
						apply_test_mode(modes, mode_index, std::chrono::duration<double>(now - start).count(), "the game started again");
						next_mode_time = now + std::chrono::seconds(mode_seconds);
						frame_dump_armed = false;
					}
				}
			}

			if (seconds && now - start >= std::chrono::seconds(seconds))
			{
				break;
			}

			if (leave && leave())
			{
				left = true;
				break;
			}

			if (target.game)
			{
				progress.poll(now);
				ps5::prof::poll();
				ps5::spurs::poll();
				log_rsv(false, "periodic:"); // AI-assisted: before the steps, so a program's first call starts the count

				for (; next_step < game_steps->size() && now - step_start >= std::chrono::seconds((*game_steps)[next_step].after_seconds); next_step++)
				{
					apply_config_step((*game_steps)[next_step], next_step, game_steps->size(), std::chrono::duration<double>(now - step_start).count());
				}

				if (use_modes)
				{
					const bool touched = mode_touch();
					const bool timed = mode_seconds && now >= next_mode_time;

					// m52: a frame dump's burst from "Frame Dump Before Ms" before each timed switch.
					if (mode_seconds && ps5::framedump::get().frames && !frame_dump_armed &&
						now + std::chrono::milliseconds(ps5::framedump::get().before_ms) >= next_mode_time)
					{
						const usz next_index = (mode_index + 1) % modes.size();
						frame_dump_armed = ps5::framedump::arm(fmt::format("test mode %u/%u %s at +%.1f s", static_cast<unsigned>(next_index + 1),
							static_cast<unsigned>(modes.size()), modes[next_index].name, std::chrono::duration<double>(next_mode_time - start).count()));
					}

					if (touched || timed)
					{
						mode_index = (mode_index + 1) % modes.size();
						apply_test_mode(modes, mode_index, std::chrono::duration<double>(now - start).count(), touched ? "the touch pad or L3 + R3" : "Test Mode Seconds");
						next_mode_time = now + std::chrono::seconds(mode_seconds);
						frame_dump_armed = false;
					}
				}

				// m30: the spread's late part, 45 s into a game: the RSX thread alone on CPU 12 (pinned from the start, the renderer's helper
				// threads would inherit its single CPU and starve: h14, h16) and the rest on the siblings of the SPUs' cores, unless rules
				// or "Other Threads CPUs" say otherwise; the SPU threads are placed again by group (the biggest group on the first cores).
				if (s_placement.spread && !s_placement.spread_late && now - step_start >= 45s)
				{
					s_placement.spread_late = true;
					bool has_rsx_rule = false;

					for (const auto& [match, mask] : s_placement.thread_cpus)
					{
						has_rsx_rule |= match == "rsx::thread";
					}

					// PS5SX3 TB19: with the dedicated PPU core on 12, the RSX thread takes 11 (God of War: Ascension's steps), which the other
					// threads below then leave to it.
					const int rsx_cpu = s_ppu_core.active && s_ppu_core.cpu == 12 ? 11 : 12;

					if (!has_rsx_rule && (s_placement.usable >> rsx_cpu & 1))
					{
						s_placement.thread_cpus.emplace_back("rsx::thread", u64{1} << rsx_cpu);
					}

					// m48: "Spread Main": the main PPU thread alone on the last whole core, which the SPU threads left free (not from the
					// start: a thread the main thread creates before it is named inherits its CPUs).
					const std::vector<int> whole = spread_cpus(s_placement.usable);
					const bool main_core = s_placement.spread_main && whole.size() >= 3;
					bool has_main_rule = false;

					for (const auto& [match, mask] : s_placement.thread_cpus)
					{
						has_main_rule |= match == "main_thread";
					}

					if (main_core && !has_main_rule)
					{
						// The rules are tried in order: the main thread's goes first, so no broader rule of ps5.yml takes it.
						s_placement.thread_cpus.insert(s_placement.thread_cpus.begin(), {"main_thread", u64{1} << whole.back()});
					}

					if (!s_placement.other_threads_cpus)
					{
						u64 siblings = 0;

						for (int cpu : spread_cpus(s_placement.usable, main_core))
						{
							// The other threads go on the siblings of the SPU threads' cores, but not on a CPU an SPU thread holds (with
							// "Spread Main" the sixth SPU thread sits on a sibling) and not on the main thread's core.
							siblings |= u64{1} << (cpu | 1);
						}

						for (int cpu : spread_cpus(s_placement.usable, main_core))
						{
							siblings &= ~(u64{1} << cpu);
						}

						if (main_core)
						{
							siblings &= ~(u64{3} << whole.back());
						}

						if (rsx_cpu != 12 && !has_rsx_rule)
						{
							siblings &= ~(u64{1} << rsx_cpu); // PS5SX3 TB19: the RSX thread's
						}

						s_placement.other_threads_cpus = siblings;
					}

					ps5::log::info("THREAD", "SPU Placement Spread, 45 s in: %s", apply_thread_placement(s_placement.place, true).c_str());
				}

				// m34: how many insertions the SPU compile rewrote, once the game's programs are compiled.
				// m36: the float check's report, every 30 s (it says nothing when the check is off)
				if (now >= float_check_at)
				{
					float_check_at = now + 30s;
					ps5::spuprof::float_check_report(false);
				}

				if (!inserts_logged && now - start >= 60s)
				{
					inserts_logged = true;
					ps5::log::info("SPUPROF", "m34: %llu insertion(s) at a variable index compiled as a compare and a blend so far; m42: the extra passes "
						"ran on %llu function(s), %llu narrow store(s)", static_cast<unsigned long long>(ps5::spuprof::insert_rewrites()),
						static_cast<unsigned long long>(ps5::spuprof::extra_pass_functions()), static_cast<unsigned long long>(ps5::spuprof::narrowed_stores()));
					ps5::log::info("SPUPROF", "m35: %llu call site return(s) bound to the program after the call, %llu not (yet) so far",
						static_cast<unsigned long long>(ps5::spuprof::returns_bound()), static_cast<unsigned long long>(ps5::spuprof::returns_unbound()));
				}

				// m31: the host profile, once a game, "Host Profile Start Seconds" into it.
				if (!s_hostprof.opts.threads.empty() && !hostprof_started && now - start >= std::chrono::seconds(s_hostprof.start_seconds))
				{
					hostprof_started = true;
					const std::string file = ps5::paths::logs_dir() + fmt::format("hostprof-%s-%u.bin", title_id.empty() ? "game" : title_id.c_str(), ++s_hostprof.runs);
					ps5::hostprof::start(s_hostprof.opts, file);
				}

				// m43: the frozen values, on every pass; and a dump of the game's memory on its gesture. m45: the watched values, each
				// frozen value's own count, and the timed dumps.
				if (target.game)
				{
					ps5::memtools::apply_freezes();
					ps5::cheats::apply(); // m81
					ps5::memtools::poll_watches(std::chrono::duration<double>(now - start).count());

					// PS5SX3 TB8: patches applied since the boot's line (a library the game loaded later, or the game restarted from the home menu).
					if (const std::vector<ps5::patchdefaults::applied_patch> later = ps5::patchdefaults::take_applied(); !later.empty())
					{
						ps5::sessionlog::event_text("[PATCHES] applied: " + ps5::patchdefaults::applied_json(later));
					}

					if (now >= freeze_report_at)
					{
						freeze_report_at = now + 10s;

						if (const std::string report = ps5::memtools::take_freeze_report(); !report.empty())
						{
							ps5::log::info("FREEZE", "the game changed frozen values in the last 10 s, each was put back (address, times): %s", report.c_str());
						}

						// m81: the cheats' writes in the last 10 s (when they wrote or missed something).
						if (const std::string cheats = ps5::cheats::summary(); !cheats.empty())
						{
							ps5::log::info("CHEATS", "%s", cheats.c_str());
						}

						// m61: the fast clock against the kernel's (its anchor moves forward when the kernel's runs ahead): every minute, and when it moved.
						if (const std::string clock = ps5::fastclock::check(); !clock.empty() && (clock.find("anchor moved") != umax || fast_clock_checks++ % 6 == 0))
						{
							ps5::log::info("CLOCK", "%s", clock.c_str());
						}

						// PS5SX3 (AI-assisted, 2026-12-31): what the RSX thread's fast paths did so far, after a minute and then every ten: most games are
						// closed without the line at the end (below), and only these counts say which of the words act in a game.
						if (const u32 mask = ps5::rsxfast::g_mask.load(); mask && fast_path_checks++ % 60 == 5)
						{
							ps5::log::info("RSX", "fast paths (%s) so far: %s", ps5::rsxfast::text(mask).c_str(), ps5::rsxfast::stats_text().c_str());
						}
					}

					// m52: frame dumps at fixed times, and what the bursts written since became.
					if (const auto& fd = ps5::framedump::get(); next_frame_dump < fd.at_seconds.size() &&
						std::chrono::duration<double>(now - start).count() >= fd.at_seconds[next_frame_dump])
					{
						ps5::framedump::arm(fmt::format("+%g s", fd.at_seconds[next_frame_dump]));
						next_frame_dump++;
					}

					// m76: an RSX capture of the next frame (RSXThread.cpp writes it at the flip after; on the console the game goes on).
					if (next_rsx_capture < s_rsx_capture_at.size() &&
						std::chrono::duration<double>(now - start).count() >= s_rsx_capture_at[next_rsx_capture])
					{
						fs::create_path(fs::get_config_dir() + "captures/");
						g_user_asked_for_frame_capture = true;
						ps5::log::info("CAPTURE", "RSX capture asked for at +%.1f s (RSX Capture At Seconds %g): the next frame, into %scaptures/",
							std::chrono::duration<double>(now - start).count(), s_rsx_capture_at[next_rsx_capture], fs::get_config_dir().c_str());
						next_rsx_capture++;
					}

					for (const std::string& line : ps5::framedump::take_reports())
					{
						ps5::log::info("FRAMEDUMP", "%s", line.c_str());
					}

					for (const std::string& line : ps5::frameprof::take_reports())
					{
						ps5::log::info("FRAMEPROF", "%s", line.c_str());
					}

					if (next_timed_dump < s_memdump_at.size() && now - start >= std::chrono::seconds(s_memdump_at[next_timed_dump]))
					{
						next_timed_dump++;
						const std::string file = ps5::paths::logs_dir() + fmt::format("memdump-%s-%u.bin.zst", title_id.empty() ? "game" : title_id.c_str(), ++s_memdumps);
						ps5::log::info("MEMDUMP", "Memory Dump At Seconds: dump %u of the game's memory at +%.1f s", s_memdumps, std::chrono::duration<double>(now - start).count());
						const std::string result = ps5::memtools::dump(file);
						ps5::log::info("MEMDUMP", "dump %u: %s", s_memdumps, result.c_str());
					}
				}

				if (use_dump_touch && dump_touch())
				{
					const std::string file = ps5::paths::logs_dir() + fmt::format("memdump-%s-%u.bin.zst", title_id.empty() ? "game" : title_id.c_str(), ++s_memdumps);
					ps5::log::info("MEMDUMP", "L3 + R3 held %u s at +%.1f s: dump %u of the game's memory", s_memdump_seconds,
						std::chrono::duration<double>(now - start).count(), s_memdumps);
					const std::string result = ps5::memtools::dump(file);
					ps5::log::info("MEMDUMP", "dump %u: %s", s_memdumps, result.c_str());
					ps5::platform::notify(fmt::format("RPCS3: memory dump %u written", s_memdumps));
				}

				if (use_save_touch && save_touch())
				{
					saves_asked++;
					ps5::log::stage("two fingers held %u s on the touch pad at +%.1f s: RPCS3 saves the game's state, and closes the game once it is written (ask %u)", save_touch_seconds,
						std::chrono::duration<double>(now - start).count(), saves_asked);
					ps5::platform::notify("RPCS3: saving the game's state");
					Emu.Kill(false, true);
				}

				if (fatal.empty())
				{
					fatal = ps5::log::rpcs3_first_fatal();

					if (!fatal.empty())
					{
						fatal_time = now;
						fatal_frames = progress.frames();
						ps5::log::error("GAME", "RPCS3 logged a fatal error after %.1f s: %s", std::chrono::duration<double>(now - start).count(), fatal.c_str());
						ps5::sessionlog::event("RPCS3 logged a fatal error: %s", fatal.c_str()); // m79

						// PS5SX3 (AI-assisted, 2026-12-31): a crash because the copy lacks a file (ps5_own_files.h): the file's name says more than an address.
						const std::string missing = fatal.find("Access violation") != std::string::npos ? ps5::ownfiles::g_watch.just_missed(now) : std::string();

						if (missing.empty())
						{
							progress.fatal(fatal);
						}
						else
						{
							ps5::log::error("GAME", "right before that it looked for a file of its own that is not there: %s (most likely the copy is not complete, or not all "
								"packages of the game are installed)", missing.c_str());
							ps5::sessionlog::event("not found right before the fatal error: %s", missing.c_str());
							progress.file_missing(missing);
						}
					}
				}
				else if (now - fatal_time >= 5s && progress.frames() == fatal_frames)
				{
					died = true;
					break;
				}
			}

			if (now >= next_tty)
			{
				next_tty = now + 200ms;
				tty.poll();
			}

			if (now >= next_beat)
			{
				const std::string status = target.game ? progress.status() : std::string();
				const bool compiling = status.find("compiling") != std::string::npos;
				next_beat = now + 5s;

				// PS5SX3 (2026-11-22, boot.log's size): one in five seconds while anything is not as it should be (the start, compiling,
				// paused, no frame flipped since the last look) and for 30 s after it; once a minute while the game runs on. One in five
				// seconds always and one a second while compiling (TB6, for the GTA IV compiler crash) were 70 MB of the owner's 162 MB
				// boot.log; logs/sessions/ has the memory and the frame rate of every second, the compiles included.
				const u64 frames = progress.frames();
				const bool flipping = target.game && Emu.IsRunning() && !compiling && frames > beat_frames;
				beat_frames = frames;
				steady_since = flipping ? steady_since : now;

				if (now - steady_since < 30s || now - last_beat >= 60s)
				{
					last_beat = now;
					const bool detail = beats++ == 0 || now - last_detail >= 60s;
					last_detail = detail ? now : last_detail;
					const std::string beat = Emu.IsPaused() ? "heartbeat (paused)" : Emu.IsRunning() ? "heartbeat (running)" : "heartbeat";
					const std::string label = target.game ? (beat + ", " + status) : beat;
					ps5::mem::log_report(label.c_str(), detail);
					// TB6 (ps5/video/ps5_rsx_memory.h): the pipelines, the descriptor sets' staging and pools, RADV's and RPCS3's GPU memory.
					ps5::log::info("MEM", "%s: renderer: %s", label.c_str(), ps5::rsxmem::text().c_str());
				}
			}

			ps5::sessionlog::tick(); // m79: a row a second
			ps5::log::flush();
			std::this_thread::sleep_for(10ms);
		}

		ps5::prof::stop(); // the last report, while the game's threads are still there
		ps5::spurs::finish(); // the SPURS look's last lines, while the instances are still there
		ps5::hostprof::stop(); // m31: a host profile still running ends here, with its file

		// AI-assisted (2026-11-04): the [RSV] lines of the run: since the last periodic line or the last switch (when there was one), the
		// events and demotions not logged yet, then the whole run. The demotions stay until the next program starts: the game's SPU
		// threads still run until stop_emulator().
		log_rsv(ps5::rsv::g_switches.report_seconds.load() != 0 || s_rsv_report.switched, "at the end:");

		if (const double hz = rsv_tsc_hz(); hz > 0)
		{
			if (const std::string text = s_rsv_report.finish(utils::get_tsc(), hz); !text.empty())
			{
				ps5::log::info("RSV", "%s%s", g_cfg.core.spu_accurate_reservations ? "" : "(Core/Accurate SPU Reservations off: CAS16 acts on nothing) ", text.c_str());

				if (!s_rsv_report.putlluc_line.empty())
				{
					ps5::log::info("RSV", "%s", s_rsv_report.putlluc_line.c_str()); // v3.7
				}
			}
		}

		// m57: the frame profiler's last report and its CSV of every frame.
		for (const std::string& line : ps5::frameprof::finish())
		{
			ps5::log::info("FRAMEPROF", "%s", line.c_str());
		}

		if (target.game && ps5::rsxfast::g_mask.load())
		{
			ps5::log::info("RSX", "fast paths (%s) so far: %s", ps5::rsxfast::text(ps5::rsxfast::g_mask.load()).c_str(), ps5::rsxfast::stats_text().c_str());
		}

		if (target.game && (ps5::rsxfast::stats().vtx_single || ps5::rsxfast::stats().vtx_multi))
		{
			ps5::log::info("RSX", "vertex copies so far: %s", ps5::rsxfast::vertex_text().c_str());
		}

		// PS5SX3 (AI-assisted, 2026-12-31): RSXThread.cpp, ps5_idle_page_locks. The last number is the times a game would have read old memory, and
		// stood still if it waited for what was drawn (Blur, James Bond 007: Blood Stone).
		if (const auto& c = ps5::rsxmem::g_counters; target.game && c.idle_locks.load())
		{
			ps5::log::info("RSX", "page locks carried out while the RSX waited for the game, so far: %llu in %llu waits; the game then read such a page in %llu of them",
				static_cast<unsigned long long>(c.idle_locks.load()), static_cast<unsigned long long>(c.idle_lock_waits.load()), static_cast<unsigned long long>(c.idle_lock_reads.load()));
		}

		// ps5sx3-tod-rsx round 6: the texture cache's readbacks (ps5/video/ps5_rsx_fast.h).
		if (const std::string readbacks = target.game ? ps5::rsxfast::readback_text() : std::string(); !readbacks.empty())
		{
			// One line for the totals, then one a place (by waiting time), so that no line is cut.
			usz from = 0;

			for (bool first = true; from <= readbacks.size(); first = false)
			{
				const usz to = std::min(readbacks.find('\n', from), readbacks.size());
				const std::string part = readbacks.substr(from, to - from);

				if (first)
				{
					ps5::log::info("RSX", "readbacks so far: %s", part.c_str());
				}
				else
				{
					ps5::log::info("RSX", "readbacks %s", part.c_str());
				}

				from = to + 1;
			}
		}

		// ps5sx3-tod-rsx round 6b: the blits whose write-cause invalidation made those readbacks.
		if (const std::string blits = target.game ? ps5::rsxfast::blit_text() : std::string(); !blits.empty())
		{
			usz from = 0;

			for (bool first = true; from <= blits.size(); first = false)
			{
				const usz to = std::min(blits.find('\n', from), blits.size());
				const std::string part = blits.substr(from, to - from);

				if (first)
				{
					ps5::log::info("RSX", "blit write-backs so far: %s", part.c_str());
				}
				else
				{
					ps5::log::info("RSX", "blit write-backs %s", part.c_str());
				}

				from = to + 1;
			}
		}

#ifdef HAVE_VULKAN
		if (target.game && ps5::vkq::installed())
		{
			ps5::log::info("RSX", "%s", ps5::vkq::stats_text().c_str()); // m72
		}
#endif

		if (target.game)
		{
			ps5::log::info("SPUPROF", "m34: %llu insertion(s) at a variable index compiled as a compare and a blend so far; m42: the extra passes "
				"ran on %llu function(s), %llu narrow store(s)", static_cast<unsigned long long>(ps5::spuprof::insert_rewrites()),
				static_cast<unsigned long long>(ps5::spuprof::extra_pass_functions()), static_cast<unsigned long long>(ps5::spuprof::narrowed_stores()));
			ps5::log::info("SPUPROF", "m35: %llu call site return(s) bound to the program after the call, %llu not (yet) so far",
				static_cast<unsigned long long>(ps5::spuprof::returns_bound()), static_cast<unsigned long long>(ps5::spuprof::returns_unbound()));
			ps5::spuprof::float_check_report(true);
		}
		ps5::modes::set_text({});

		if (saves_asked && !title_id.empty())
		{
			// RPCS3 logs where it wrote the state to its own log only: say here what the folder has (the newest file is the one boot.txt names).
			const std::string dir = fs::get_config_dir() + "savestates/" + title_id + "/";
			usz files = 0;

			for (const fs::dir_entry& entry : fs::dir(dir))
			{
				if (!entry.is_directory)
				{
					files++;
					ps5::log::info("SAVE", "%s%s: %llu bytes (%llu MiB), modified %lld", dir.c_str(), entry.name.c_str(), static_cast<unsigned long long>(entry.size),
						static_cast<unsigned long long>(entry.size >> 20), static_cast<long long>(entry.mtime));
				}
			}

			if (!files)
			{
				ps5::log::error("SAVE", "%s has no file: the state was not saved (RPCS3.log says why: \"Failed to savestate\")", dir.c_str());
			}
		}

		const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		bool stopped = true;

		// PS5SX3 TB12: a stop the home menu asked for to save the state and go on, or to load a state: the caller boots that file next.
		std::string next_boot = ps5::savestate::take_next_boot();

		if (!ended)
		{
			next_boot.clear();
		}

		if (ended && !next_boot.empty())
		{
			ps5::log::stage("the game stopped after %.1f s for its savestate %s, which boots next", secs, next_boot.c_str());
		}
		else if (ended)
		{
			ps5::log::stage("the program ended after %.1f s", secs);
		}
		else if (died)
		{
			ps5::log::stage("the game hit a fatal error and flips no frame: stopping it after %.1f s (%s)", secs, fatal.c_str());
			stopped = stop_emulator();
		}
		else if (left)
		{
			ps5::log::stage("the person left after %.1f s: stopping the program", secs);
			stopped = stop_emulator();
		}
		else if (ps5::platform::exit_requested())
		{
			ps5::log::stage("leaving was requested after %.1f s: stopping the program", secs);
			stopped = stop_emulator();
		}
		else
		{
			ps5::log::stage("time limit (%u s) reached: stopping the program", seconds);
			stopped = stop_emulator();
		}

		tty.finish();
		ps5::log::info("BOOT", "%s: %u line(s) of output", target.path.c_str(), tty.lines());

		// AI-assisted (2026-11-04): "another block moved" events and demotions from the run's last moments (after its last [RSV] lines,
		// while the game's SPU threads still ran)
		log_rsv_lines(s_rsv_report.events(), true);
		log_rsv_lines(s_rsv_report.demotions(), false);
		log_rsv_lines(s_rsv_report.put_summary(), false); // v3.3 PUT Watch
		log_rsv_lines(s_rsv_report.putlluc_summary(), false); // v3.7 PUTLLUC Watch

		// m70: what the game's usleep rules did, then none hold until the next game.
		if (const std::string rules = ps5::timing::usleep_rules_text(); !rules.empty())
		{
			ps5::log::info("CFG", "Usleep Rules at the end: %s", rules.c_str());
		}

		ps5::timing::set_usleep_title({});

		if (stopped)
		{
			const std::string label = game_steps == &steps ? std::string("program over") : "Title Steps: " + title_id + " is over";
			reset_run_switches(label.c_str());
		}

		ps5::jit_cache::forget_objects(); // (compiled modules kept in memory for want of a file: the next game makes its own)
		ps5::mem::log_report("after the program", true);
		ps5::log::info("FD", "after the program: %s; the game files' pool: %s", ps5::fdlimit::census_text().c_str(), ps5::fdpool::global().stats_text().c_str()); // TB15.3
		// TB6: what the renderer left (its pipelines, staging and pools go with it; RADV's buffers should be back near the boot's).
		ps5::rsxmem::renderer_gone();
		ps5::log::info("MEM", "after the program: renderer: %s", ps5::rsxmem::text().c_str());

		// m79: the session's end and summary (before the game's state is gone from the frontend's view: its threads have ended by now, their
		// time is in the summary already).
		if (target.game)
		{
			ps5::sessionlog::end(ended ? (next_boot.empty() ? "ended" : "stopped for a savestate") : died ? "fatal error" : left ? "left" : ps5::platform::exit_requested() ? "exit requested" : "time limit",
				died ? fatal : !stopped ? std::string("the emulator did not stop") : std::string());
		}

		if (target.game)
		{
			progress.finish(secs, ended, died);
			program_result result{fmt::format("%s after %.1f s, %llu frame(s) flipped, %u line(s) of output%s%s", ended ? "ended" : died ? "stopped on a fatal error" : "stopped",
				secs, static_cast<unsigned long long>(progress.frames()), tty.lines(), died ? ": " : "", died ? fatal.c_str() : ""), ended, true, left, secs, !stopped};
			result.next_boot = std::move(next_boot);
			return result;
		}

		program_result result{fmt::format("%s after %.1f s, %u line(s) of output", ended ? "ended" : "stopped", secs, tty.lines()), ended, true, left, secs, !stopped};
		result.next_boot = std::move(next_boot);
		return result;
	}
}

// The disk test: with a file <root>/disk-test.txt (its first line, when there is one, a big file to read part of) the start runs a
// disk test before anything else and logs [DISKTEST] lines: a 256 MB sequential write and read, 300 small files, in the title's own
// folder (/app0/rpcs3, through the sandbox) and in /data directly. It says whether the disk is slow, or only the path to it.
namespace
{
	double disk_test_now()
	{
		timespec ts{};
		clock_gettime(CLOCK_MONOTONIC, &ts);
		return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
	}

	void disk_test_place(const std::string& dir, const char* label)
	{
		fs::create_path(dir);
		const std::string file = dir + "disk-test.bin";
		constexpr size_t block = 1u << 20;
		std::vector<char> buf(block);

		for (size_t i = 0; i < block; i++)
		{
			buf[i] = static_cast<char>((i * 2654435761u) >> 13);
		}

		// Sequential write, 256 MB, a line for each 32 MB (a rate that falls over the run is the sign of a cache that fills).
		int fd = open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

		if (fd < 0)
		{
			ps5::log::info("DISKTEST", "%s: cannot open %s for writing (errno %d)", label, file.c_str(), errno);
			return;
		}

		const double w0 = disk_test_now();
		double seg = w0;

		for (size_t i = 1; i <= 256; i++)
		{
			if (write(fd, buf.data(), block) != static_cast<ssize_t>(block))
			{
				ps5::log::info("DISKTEST", "%s: write failed at %zu MB (errno %d)", label, i, errno);
				break;
			}

			if (i % 32 == 0)
			{
				const double t = disk_test_now();
				ps5::log::info("DISKTEST", "%s: write %3zu MB: this 32 MB at %.1f MB/s", label, i, 32.0 / std::max(t - seg, 1e-6));
				seg = t;
			}

			if (disk_test_now() - w0 > 30.0)
			{
				ps5::log::info("DISKTEST", "%s: write stopped after %zu MB (30 s)", label, i);
				break;
			}
		}

		const double f0 = disk_test_now();
		fsync(fd);
		close(fd);
		ps5::log::info("DISKTEST", "%s: write 256 MB: %.1f MB/s overall, fsync %.0f ms", label, 256.0 / std::max(f0 - w0, 1e-6), (disk_test_now() - f0) * 1000.0);

		// Sequential read of what was just written (the console may hold it in memory).
		fd = open(file.c_str(), O_RDONLY);

		if (fd >= 0)
		{
			const double r0 = disk_test_now();
			size_t done = 0;

			while (done < 256 && read(fd, buf.data(), block) == static_cast<ssize_t>(block))
			{
				done++;

				if (disk_test_now() - r0 > 30.0)
				{
					break;
				}
			}

			close(fd);
			ps5::log::info("DISKTEST", "%s: read back %zu MB: %.1f MB/s", label, done, static_cast<double>(done) / std::max(disk_test_now() - r0, 1e-6));
		}

		unlink(file.c_str());

		// 300 small files (64 KB): made and written, and then the same with an fsync for each.
		for (int sync_each = 0; sync_each < 2; sync_each++)
		{
			const std::string sub = dir + "disk-test-small/";
			fs::create_path(sub);
			const double s0 = disk_test_now();
			int made = 0;

			for (int i = 0; i < 300 && disk_test_now() - s0 < 20.0; i++)
			{
				const std::string name = sub + std::to_string(i);
				const int f = open(name.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

				if (f < 0)
				{
					break;
				}

				write(f, buf.data(), 64 * 1024);

				if (sync_each)
				{
					fsync(f);
				}

				close(f);
				made++;
			}

			const double sec = disk_test_now() - s0;
			ps5::log::info("DISKTEST", "%s: %d small files (64 KB) %s: %.1f files/s, %.1f ms each", label, made, sync_each ? "with an fsync each" : "without fsync", made / std::max(sec, 1e-6),
				made ? sec * 1000.0 / made : 0.0);

			for (int i = 0; i < made; i++)
			{
				unlink((sub + std::to_string(i)).c_str());
			}

			rmdir(sub.c_str());
		}
	}

	void disk_test()
	{
		const std::string flag = ps5::paths::root() + "/disk-test.txt";

		if (!fs::is_file(flag))
		{
			return;
		}

		std::string big;

		if (fs::file f{flag}; f)
		{
			big = f.to_string();
			big = big.substr(0, big.find_first_of("\r\n"));
		}

		unlink(flag.c_str()); // once
		ps5::log::info("DISKTEST", "the disk test starts (%s)", flag.c_str());
		disk_test_place(ps5::paths::root() + "/cache/disk-test/", "the title's folder (/app0)");
		disk_test_place("/data/disk-test/", "/data directly");

		// A cold read of a big file: 256 MB from 2 GB in (or from the start of a smaller one).
		if (!big.empty())
		{
			const int fd = open(big.c_str(), O_RDONLY);

			if (fd < 0)
			{
				ps5::log::info("DISKTEST", "cannot open %s (errno %d)", big.c_str(), errno);
			}
			else
			{
				const off_t size = lseek(fd, 0, SEEK_END);
				const off_t at = size > (3ll << 30) ? (2ll << 30) : 0;
				lseek(fd, at, SEEK_SET);
				std::vector<char> buf(1u << 20);
				const double r0 = disk_test_now();
				size_t done = 0;

				while (done < 256 && read(fd, buf.data(), buf.size()) == static_cast<ssize_t>(buf.size()))
				{
					done++;

					if (disk_test_now() - r0 > 30.0)
					{
						break;
					}
				}

				close(fd);
				ps5::log::info("DISKTEST", "read %zu MB of %s from %lld MB in: %.1f MB/s", done, big.c_str(), static_cast<long long>(at >> 20),
					static_cast<double>(done) / std::max(disk_test_now() - r0, 1e-6));
			}
		}

		ps5::log::info("DISKTEST", "the disk test is done");
	}
}

int main(int argc, char** argv)
{
	ps5::thread::note_started("main"); // the first entry of the program's thread list (ps5_thread.h)
	ps5::log::stage("main entered (argc %d, %s)", argc, argc > 0 && argv[0] ? argv[0] : "?");

	sce_kernel_sw_version sw{};
	sw.size = sizeof(sw);
	sceKernelGetSystemSwVersion(&sw);
	ps5::log::info("PS5", "system software %s, TSC %llu Hz, main thread on CPU %d, affinity 0x%llx", sw.text,
		static_cast<unsigned long long>(sceKernelGetTscFrequency()), sceKernelGetCurrentCpu(),
		static_cast<unsigned long long>(ps5::thread::get_affinity()));
	const std::string console_firmware = ps5::console_fw::log_it(); // (sw.text is rounded: 14.09 for more than one 14.x)

	// TB15.3: RPCS3's thread-count heuristics (utils::get_thread_count) count the CPUs the title has, not the console's 16 (sysinfo.hpp)
	if (const u64 affinity = ps5::thread::get_affinity(); affinity)
	{
		utils::ps5_title_cpu_count.store(static_cast<u32>(std::popcount(affinity)));
	}

	// m22: the cores' clocks, measured (ps5_timing.h): 3500 MHz is the PS5's normal clock, 3850 the Pro's "High CPU Frequency Mode".
	ps5::log::info("CLOCK", "MHz by a chain of adds, before the game: %s", ps5::timing::probe_cpus_text(13).c_str());
	ps5::log::info("CLOCK", "power: %s", ps5::timing::power_text().c_str()); // m69

	// Files: wait for the root's volume (a jailbreak may still be arriving), then make the tree.
	ps5::log::info("FS", "root %s (%s)", ps5::paths::root().c_str(), ps5::paths::root_source());

	if (!ps5::paths::wait_for_root(10 * 1000))
	{
		ps5::log::error("FS", "the folder that holds %s is not visible to this title. /data is visible after a jailbreak: add this "
			"title's ID to /data/whitelist.txt for the PS5SX2 Helper, or name another root (e.g. /app0/rpcs3) in /app0/rpcs3-root.txt",
			ps5::paths::root().c_str());
		ps5::platform::notify("RPCS3: /data is not visible to this title (see klog)");
		ps5::platform::exit_title(2);
	}

	if (std::string error; !ps5::paths::create_tree(error))
	{
		ps5::log::error("FS", "cannot create the folder tree: %s", error.c_str());
		ps5::platform::exit_title(2);
	}

#ifndef RPCS3_PS5_HOST
	// The title runtime's temporary files (open_memstream's, for RADV's shader and hang dumps) go to the cache folder.
	ps5rt_set_temp_folder(ps5::paths::cache_dir().c_str());
#endif

	const std::string boot_log = ps5::paths::logs_dir() + "boot.log";

	if (!ps5::log::open_file(boot_log.c_str()))
	{
		ps5::log::error("LOG", "cannot open %s; logging to klog only", boot_log.c_str());
	}

	disk_test(); // only with <root>/disk-test.txt

	ps5::log::stage("filesystem ready under %s", ps5::paths::root().c_str());

	// PS5SX3 TB15.3: open files. "errno=24 Too many open files" stopped games (Spyro: Dawn of the Dragon 6 s in, Splinter Cell Trilogy on a
	// second boot): upstream raises RLIMIT_NOFILE on Linux and macOS only, so the title ran with the console's default (ps5_fdlimit.h).
	{
		const ps5::fdlimit::raise_result raised = ps5::fdlimit::raise();
		ps5::log::info("FD", "%s; kern.maxfilesperproc %s, kern.maxfiles %s", raised.text.c_str(), ps5::fdlimit::sysctl_text("kern.maxfilesperproc").c_str(),
			ps5::fdlimit::sysctl_text("kern.maxfiles").c_str());
		const std::string probe = ::access(boot_log.c_str(), R_OK) == 0 ? boot_log : ps5::paths::executable_path(); // a regular file to open
		const ps5::fdlimit::census start = ps5::fdlimit::count(probe.c_str());
		ps5::log::info("FD", "at the start: %s", ps5::fdlimit::census_text(start).c_str());

		// PS5SX3 TB16.3: the real cap. RLIMIT_NOFILE said 13952 while games stopped near 256 descriptors (TB16.2's count said every number
		// was open: fcntl() in a title; 59 errno=24 reports of TB3-TB16.2: the game's highest descriptor 224-231 at the failure, from /app0,
		// /data and USB alike). The game files' pool (ps5_fd_pool.h) keeps 128 of them at most, the rest for RPCS3 and the title (the logs,
		// the shader and PPU caches, the PKG installer, sockets). A fixed number, not probe_capacity(): opening files until open() fails at
		// the start would make any other thread's open fail meanwhile.
		const std::size_t pool_cap = 128;
		ps5::fdpool::global().set_cap(pool_cap);
		ps5::log::info("FD", "the game files' pool keeps at most %zu descriptors open (the title's cap is about 256)", pool_cap);
	}

	ps5::fsinfo::log_paths();
	ps5::fsinfo::log_mounts();
	seed_ui_icons();
	ps5::mem::log_report("after static initialisation", true);

	// RPCS3's own log. m78: the two runs before keep theirs (RPCS3.1.log, RPCS3.2.log, and their .gz and TTY logs): a crash or a hang
	// that ended with the person starting the app again took its RPCS3.log with it (Uncharted 2's and NFS Carbon's, 2026-10-07).
	for (const char* name : {"RPCS3.log", "RPCS3.log.gz", "TTY.log", "logger-run.txt"})
	{
		const std::string_view n = name;
		const std::string stem(n.substr(0, n.find('.'))), ext(n.substr(n.find('.')));
		const std::string& dir = ps5::paths::logs_dir();

		for (int i = 2; i >= 1; i--)
		{
			const std::string from = i == 1 ? dir + name : fmt::format("%s%s.%d%s", dir, stem, i - 1, ext);

			if (fs::is_file(from) && !fs::rename(from, fmt::format("%s%s.%d%s", dir, stem, i, ext), true))
			{
				ps5::log::warning("LOG", "%s could not be kept as %s.%d%s: %s", from.c_str(), stem.c_str(), i, ext.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			}
		}
	}

	// The session report uploader: this run (logger-run.txt, a line in boot.log) once the earlier runs' files are rotated.
	// The build word: "TB25", "TB25fast" (a version build sends "v1.0", "v1.0fast": ps5_testbuild.h PS5SX3_RELEASE_NAMING).
	ps5::sessionreport::begin(fmt::format("%s %s", PS5SX3_REPORT_BUILD, rpcs3::get_verbose_version()));

	static const auto s_log_file = logs::make_file_listener(ps5::paths::logs_dir() + "RPCS3.log", 256 * 1024 * 1024);
	ps5::log::attach_rpcs3_logger();
	ps5::log::attach_crash_reporter();

	{
		logs::stored_message ver{sys_log.always()};
		ver.text = fmt::format("RPCS3 v%s (PS5)", rpcs3::get_verbose_version());

		logs::stored_message sys{sys_log.always()};
		sys.text = utils::get_system_info();

		logs::stored_message os{sys_log.always()};
		os.text = fmt::format("PS5 system software %s, console firmware %s", sw.text, console_firmware);

		logs::stored_message time{sys_log.always()};
		time.text = fmt::format("Current Time: %s", std::chrono::system_clock::now());

		logs::set_init({std::move(ver), std::move(sys), std::move(os), std::move(time)});
	}

	ps5::log::stage("logging ready: %sRPCS3.log", ps5::paths::logs_dir().c_str());
	ps5::log::info("CPU", "%s", utils::get_system_info().c_str());

	// Executable memory and threads, the two things RPCS3's JIT and its thread pool stand on.
	if (!jit_self_test())
	{
		ps5::log::error("JIT", "the JIT self-test failed");
		ps5::platform::exit_title(3);
	}

	ps5::log::stage("JIT self-test passed");

#ifdef LLVM_AVAILABLE
	// The LLVM recompilers: code generation for this CPU, in the backend's memory, calling into the title.
	{
		std::string report;
		const bool ok = ps5::jit::llvm_self_test(report);
		ps5::log::info("JIT", "LLVM: %s", report.c_str());

		if (ok)
		{
			ps5::log::stage("LLVM self-test passed");
		}
		else
		{
			// Not fatal: the run goes on without the LLVM recompilers (the interpreter and the ASMJIT recompiler, as in a build without LLVM),
			// so that the shelf, the tests and the log's report are still there.
			ps5::log::error("JIT", "the LLVM self-test failed: the LLVM recompilers are off in this run (the PPU interpreter and the SPU ASMJIT recompiler run instead)");
			ps5::jit::mark_llvm_unusable(report);
			ps5::platform::notify("RPCS3: LLVM does not work on this console (see the log); running without it");
		}
	}
#endif

	if (!thread_self_test())
	{
		ps5::log::error("THREAD", "the thread self-test failed");
		ps5::platform::exit_title(3);
	}

	ps5::log::stage("thread self-test passed");

	// The emulator core. Emu.Init() reads config.yml and, through ps5_fixup_settings (ps5_emu_fixups.cpp), ps5.yml
	// and this build's limits; both come back at every boot.
	//
	// PS5SX3 TB8: the "PS5" settings are the title's own ps5-defaults.yml (next to eboot.bin: PS5SX3's choices, most of them for one game)
	// with the person's config/ps5.yml over them (ps5_yml_defaults.h says how they add up).
	// PS5SX3 TB15: the ps5.yml test builds 1 to 3 wrote (still on many testers' consoles, forcing that time's settings on every game) is put
	// aside as ps5.yml.old before anything reads it; the keys a player set in it themselves go into a new one (ps5_yml_retire.h).
	{
		const ps5::yml::retire_result retired = ps5::yml::retire_file(ps5::paths::ps5_config_file());

		if (retired.retired)
		{
			std::string kept;

			for (const std::string& key : retired.plan.carried)
			{
				kept += (kept.empty() ? "" : ", ") + key;
			}

			ps5::log::info("CFG", "retired the TB1–TB3 ps5.yml (%s's, now %s): it forced that build's settings on every game%s%s", retired.plan.build.c_str(),
				retired.old_path.c_str(), kept.empty() ? "; nothing in it is carried over" : "; carried over into a new ps5.yml: ", kept.c_str());
			ps5::yml::note_retired();
		}

		if (!retired.error.empty())
		{
			ps5::log::error("CFG", "the TB1–TB3 ps5.yml: %s", retired.error.c_str());
		}
	}

	const std::string shipped_ps5 = read_text(ps5::paths::executable_dir() + "ps5-defaults.yml");
	std::vector<std::string> shipped_problems;
	const frontend_settings frontend = load_frontend_settings(ps5::yml::merge_ps5_settings(shipped_ps5, read_text(ps5::paths::ps5_config_file()), &shipped_problems));

	for (const std::string& problem : shipped_problems)
	{
		ps5::log::error("CFG", "%s", problem.c_str());
	}

	if (!shipped_ps5.empty() && shipped_problems.empty())
	{
		ps5::log::info("CFG", "PS5 settings: the title's ps5-defaults.yml (%zu bytes) under %s%s", shipped_ps5.size(), ps5::paths::ps5_config_file().c_str(),
			frontend.spu_approximate_shipped ? "" : "; its SPU Approximate Programs are left out (your SPU Approximate Programs Shipped: false)");
	}

	ps5::platform::set_write_buffer_kb(frontend.write_buffer_kb);
	ps5::platform::set_plain_sdata(frontend.plain_sdata);

	// PS5SX3 TB8: the games' system caches in memory, before any game boots (the spill folder of an earlier run is emptied here). Their memory
	// is slabs of the console's direct memory that the memory backend takes and gives back, not malloc's. TB9: with a thread that gives memory
	// back while the console's free direct memory is under the floor (in the program's thread list as "SysCache Give Back").
	ps5::syscache::configure({.memory_bytes = u64{frontend.syscache_memory_mb} << 20, .floor_bytes = u64{frontend.syscache_floor_mb} << 20,
		.grow_headroom_bytes = u64{frontend.syscache_grow_headroom_mb} << 20, .spill_dir = ps5::paths::cache_dir() + "syscache-spill/", .free_memory = &ps5::mem::free_direct_bytes, .take_slab = &ps5::mem::take_cache_slab,
		.give_slab = &ps5::mem::give_cache_slab, .give_back = frontend.syscache_memory_mb != 0, .thread_started = [](const char* name) { ps5::thread::note_started(name); }});

	// m69: "Driver Environment", before anything makes a Vulkan instance or device (the launcher's display, the renderer).
	for (const auto& [name, value] : frontend.driver_environment)
	{
		const int r = ::setenv(name.c_str(), value.c_str(), 1);
		ps5::log::info("CFG", "Driver Environment: %s=%s%s", name.c_str(), value.c_str(), r == 0 ? "" : " (setenv refused it)");
	}

	// m69: "Title Steps", for run_program; and how the PC's tools ask the title to leave (ps5_platform.h).
	s_title_steps = frontend.title_steps;

	for (const auto& [id, list] : s_title_steps)
	{
		ps5::log::info("CFG", "Title Steps: %s has %zu step(s) of its own", id.c_str(), list.size());
	}

	ps5::log::info("PS5", "a stop file (%s) newer than this run makes the title leave the way the person does", ps5::platform::stop_file_text().c_str());

	// m70: "Usleep Rules" (the running game's hold, from its boot on).
	ps5::timing::set_usleep_rules(frontend.usleep_rules);

	for (const auto& rule : frontend.usleep_rules)
	{
		ps5::log::info("CFG", "Usleep Rules: %s's usleep returning to 0x%08x, asking %s, sleeps %llu us", rule.title.c_str(), rule.lr,
			rule.asked ? fmt::format("%llu us", static_cast<unsigned long long>(rule.asked)).c_str() : "any time", static_cast<unsigned long long>(rule.to));
	}

	// PS5SX3 TB18.1: "Input Guard Until DRM Check" (ps5/input/ps5_input_guard.h: cellPad.cpp holds a listed game's pad input back from its first
	// pad read until its first DRM check; each run of such a game logs "[PAD] input guard:" lines).
	ps5::input::set_input_guard_titles(frontend.input_guard_titles);

	if (!frontend.input_guard_titles.empty())
	{
		std::string ids;

		for (const std::string& id : frontend.input_guard_titles)
		{
			ids += (ids.empty() ? "" : " ") + id;
		}

		ps5::log::info("CFG", "Input Guard Until DRM Check: %zu game(s) get no pad input from their first pad read until their first DRM check, %llu s at the "
			"most: %s", frontend.input_guard_titles.size(), static_cast<unsigned long long>(ps5::input::input_guard_max_ms / 1000), ids.c_str());
	}

	// PS5SX3 TB18.9: "Title Folder Writes" (ps5/platform/ps5_title_folder_writes.h: a listed game's boot turns fs::set_title_folder_writes on
	// and logs "[FS] <title ID>: folders and renames made by the title itself").
	ps5::platform::set_title_folder_writes_titles(frontend.title_folder_writes_titles);

	if (frontend.title_folder_writes_titles.contains("*"))
	{
		ps5::log::info("CFG", "Title Folder Writes: all: every game makes its folders and non-replacing renames itself, not through the PS5SX3 Helper (as up to TB18)");
	}
	else if (!frontend.title_folder_writes_titles.empty())
	{
		std::string ids;

		for (const std::string& id : frontend.title_folder_writes_titles)
		{
			ids += (ids.empty() ? "" : " ") + id;
		}

		ps5::log::info("CFG", "Title Folder Writes: %zu game(s) make their folders and non-replacing renames themselves, not through the PS5SX3 Helper: %s",
			frontend.title_folder_writes_titles.size(), ids.c_str());
	}

	// PS5SX3 TB19.5: "FIFO GET Read Pointer Games" (ps5/platform/ps5_fifo_get.h: a listed game's boot sets rsx::g_fifo_get_read_pointer and
	// logs "[RSX] <title ID>: FIFO GET = read pointer").
	ps5::platform::set_fifo_get_read_pointer_titles(frontend.fifo_get_titles);

	if (frontend.fifo_get_titles.contains("*"))
	{
		ps5::log::info("CFG", "FIFO GET Read Pointer Games: all: every game gets upstream RPCS3 #19606's FIFO GET (the read pointer)");
	}
	else if (!frontend.fifo_get_titles.empty())
	{
		std::string ids;

		for (const std::string& id : frontend.fifo_get_titles)
		{
			ids += (ids.empty() ? "" : " ") + id;
		}

		ps5::log::info("CFG", "FIFO GET Read Pointer Games: %zu game(s) get upstream RPCS3 #19606's FIFO GET (the read pointer): %s",
			frontend.fifo_get_titles.size(), ids.c_str());
	}

	// The GPU profile's wrappers go over Vulkan's commands when the first instance is made (the launcher's), so whether it is wanted is decided here.
	ps5::gpuprof::set_wanted(frontend.profile_seconds > 0 && frontend.profile_gpu);
	ps5::log::info("GPUPROF", "the GPU profile is %s (Profile Seconds %u, Profile GPU %s)", ps5::gpuprof::wanted() ? "on: the profiler's report says what the GPU and the driver do" : "off",
		frontend.profile_seconds, frontend.profile_gpu ? "true" : "false");
#ifdef HAVE_VULKAN
	// m72: vkq's wrappers likewise (off by default: on inFamous, the console's 13 CPUs left it no core of its own, and it lost).
	ps5::vkq::set_wanted(frontend.vulkan_command_worker);
#endif
	ps5::log::info("FS", "write buffer: %u KB per file a game writes to (0 = each write goes to the file system at once)", frontend.write_buffer_kb);
	ps5::log::info("SYSCACHE", "the games' system caches (dev_hdd1): %s", frontend.syscache_memory_mb ? fmt::format("in memory up to %u MB (slabs of 2 MiB of "
		"direct memory, each given back as it empties), while at least %u MB of direct memory stays free (System Cache In Memory MB, System Cache Memory "
		"Floor MB); past that in %ssyscache-spill/; under the floor the least recently used chunks go there, a few MiB at a time, and their memory "
		"goes back", frontend.syscache_memory_mb, frontend.syscache_floor_mb, ps5::paths::cache_dir()).c_str() : "on storage (System Cache In Memory MB: 0)");

	if (frontend.syscache_memory_mb)
	{
		ps5::log::info("SYSCACHE", "past %u MB the caches grow on in memory, up to the 2 GiB, while %u MB of direct memory stays free (the floor and System "
			"Cache Grow Headroom MB %u; 0: never past it)", frontend.syscache_memory_mb, frontend.syscache_floor_mb + frontend.syscache_grow_headroom_mb,
			frontend.syscache_grow_headroom_mb);
	}

	if (!ps5::audio::set_grain_frames(frontend.audio_grain_frames))
	{
		ps5::log::error("CFG", "ps5.yml: PS5/Audio Grain Frames must be 256, 512, 768 ... 2048, not %u: using %u", frontend.audio_grain_frames, ps5::audio::grain_frames());
	}

	// Where threads run (ps5/threading/ps5_thread.h; apply_thread_placement above), and the way RPCS3's priority requests are applied.
	{
		s_placement.thread_cpus = frontend.thread_cpus;
		s_placement.other_threads_cpus = frontend.other_threads_cpus;
		s_placement.default_thread_cpus = frontend.thread_cpus;
		s_placement.default_other_threads_cpus = frontend.other_threads_cpus;
		s_placement.default_place = frontend.audio_spu_core;
		s_placement.usable = ps5::thread::get_affinity() ? ps5::thread::get_affinity() : 0x1fff;

		if (frontend.spu_spread)
		{
			const std::vector<int> cpus = spread_cpus(s_placement.usable, frontend.spu_spread_main);
			ps5::thread::set_spu_spread(cpus);
			s_placement.spread = true;
			s_placement.spread_main = frontend.spu_spread_main;
			s_placement.default_spread = true;
			s_placement.default_spread_main = frontend.spu_spread_main;
			ps5::log::info("THREAD", "SPU Placement Spread%s: each SPU thread that no rule names gets a CPU of its own (%zu: the first CPU of each whole core%s)",
				frontend.spu_spread_main ? " Main" : "", cpus.size(), frontend.spu_spread_main ? "; the last core is kept for the main thread from 45 s in, and a sixth SPU thread shares the fifth one's core" : "");
		}

		if (frontend.audio_spu_core != audio_place::off || !frontend.thread_cpus.empty() || frontend.other_threads_cpus || frontend.spu_spread)
		{
			ps5::log::info("THREAD", "%s", apply_thread_placement(frontend.audio_spu_core, false).c_str());
		}

		ps5::log::info("THREAD", "priorities: %s", ps5::thread::priority_report().c_str());
		ps5::log::info("THREAD", "Thread Priorities: %s", ps5::thread::set_priority_scheme(frontend.priorities, frontend.high_priority, frontend.low_priority).c_str());
	}

	// m31: the host profile of a game's run (ps5/platform/ps5_hostprof.h).
	if (!frontend.host_profile_threads.empty())
	{
		s_hostprof.opts.threads = ps5::hostprof::parse_threads(frontend.host_profile_threads);
		s_hostprof.opts.seconds = frontend.host_profile_seconds ? frontend.host_profile_seconds : 30;
		s_hostprof.opts.period_us = std::max<u32>(frontend.host_profile_period_us, 200);
		s_hostprof.opts.code_functions = frontend.host_profile_code_functions;
		s_hostprof.opts.code_mb = std::max<u32>(frontend.host_profile_code_mb, 1);
		s_hostprof.opts.stall_us = frontend.host_profile_stall_us;
		s_hostprof.start_seconds = frontend.host_profile_start_seconds;
		std::string names;

		for (const std::string& text : s_hostprof.opts.threads)
		{
			names += (names.empty() ? "\"" : ", \"") + text + "\"";
		}

		ps5::log::info("HOSTPROF", "ps5.yml: a game's host code is sampled %u s into it, for %u s, every %u us, in the threads named %s", s_hostprof.start_seconds,
			s_hostprof.opts.seconds, s_hostprof.opts.period_us, names.c_str());
	}

	// m34: how the SPU recompiler compiles an insertion at a variable index (ps5/platform/ps5_spu_prof.h).
	ps5::spuprof::set_insert_select(frontend.spu_insert_select);
	ps5::log::info("SPUPROF", "SPU Insert Lowering: %s", frontend.spu_insert_select ? "Select (an insertion into a 128-bit integer vector at a variable index is a "
		"compare and a blend)" : "Stack (LLVM's own: through the stack)");

	// m43: the memory tools (ps5/platform/ps5_memtools.h).
	s_memdump_seconds = frontend.memory_dump_seconds;

	if (s_memdump_seconds)
	{
		ps5::log::info("MEMDUMP", "L3 + R3 held %u s write a dump of the game's memory to logs/memdump-<title>-<n>.bin.zst%s", s_memdump_seconds,
			frontend.test_modes.empty() ? "" : " (the test modes answer L3 + R3 too)");
	}

	ps5::framedump::configure(frontend.frame_dump);
	ps5::frameprof::configure(frontend.frame_profile);
	ps5::sessionlog::configure(frontend.session_log); // m79 (also closes the last start's session if it had no end)
	ps5::hangwatch::set_compile_progress(compile_progress); // a game that waits for RPCS3's compiler is not frozen (AI-assisted)
	ps5::hangwatch::set_held_up(lv2_obj::ps5_threads_without_turn);

	// PS5SX3 TB19.2: for a game ps5_title_quirks.h lists (Blur) whose frames stop: at 6 s and 30 s the home menu's system commands without
	// the menu (a tester's in-play freeze ended whenever he opened the menu), and when the stop is right after its start, a restart once at
	// k_start_stall_seconds (12 s since TB19.7, 20 before), as the home menu's Restart Game does (its first start stops for good with an empty
	// SPU cache; the start after it goes through). PS5SX3 TB22: up to k_start_stall_max_restarts (2) restarts in a run of PS5SX3.
	ps5::hangwatch::set_stall_hook([](u64 frames, unsigned still)
	{
		static std::atomic<unsigned> s_restarts{0};
		const std::string title_id = Emu.GetTitleID();
		unsigned restarts = s_restarts.load();
		const ps5::quirks::stall_step step = ps5::quirks::stall_step_at(title_id, frames, still, restarts);

		if (step == ps5::quirks::stall_step::menu_nudge)
		{
			extern bool send_open_home_menu_cmds();

			// false: the menu is open already (the player's), or no sysutil yet
			if (!send_open_home_menu_cmds())
			{
				return;
			}

			ps5::log::warning("GAME", "%s: no frame for %u s after %llu: the home menu's system commands sent without the menu, closing ones in "
				"%u ms (ps5_title_quirks.h; opening the menu ended such a stop)", title_id.c_str(), still, static_cast<unsigned long long>(frames),
				ps5::quirks::k_stall_menu_close_after_ms);
			ps5::sessionlog::event_text("[GAME] stall nudge: {\"from\":\"home menu commands\",\"for\":\"" + title_id + "\"}");

			std::thread([]()
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(ps5::quirks::k_stall_menu_close_after_ms));
				extern void send_close_home_menu_cmds();

				if (!Emu.IsStopped())
				{
					send_close_home_menu_cmds();
				}
			}).detach();
			return;
		}

		if (step != ps5::quirks::stall_step::restart || !s_restarts.compare_exchange_strong(restarts, restarts + 1))
		{
			return;
		}

		// PS5SX3 TB23: a restarted start with no frame at all: the threads written down first (what main_thread waits on)
		if (frames == 0)
		{
			ps5::hangwatch::snapshot("no frame flipped since the restarted start (the start stall's second restart next)");
		}

		ps5::log::warning("GAME", "%s: no frame for %u s after its first %llu: the start stall of a game with an empty SPU cache "
			"(ps5_title_quirks.h); restarting it once, as Restart Game does (the next start has the SPU programs this one compiled; restart %u of "
			"at most %u)", title_id.c_str(), still, static_cast<unsigned long long>(frames), restarts + 1, ps5::quirks::k_start_stall_max_restarts);
		ps5::sessionlog::event_text("[GAME] restart: {\"from\":\"start stall\",\"for\":\"" + title_id + "\"}");

		Emu.CallFromMainThread([]()
		{
			Emu.SetContinuousMode(true);
			Emu.Restart(true);
		});
	});

	// m73c: the hang watch (ps5/platform/ps5_hangwatch.h)
	ps5::hangwatch::set_guest_lines(ps5::gueststate::write);
	ps5::hangwatch::start(frontend.hang_watch_seconds,
		[]() -> u64
		{
			const rsx::thread* renderer = rsx::get_current_renderer();
			return renderer ? static_cast<u64>(renderer->int_flip_index) : 0;
		},
		[]() { return Emu.IsRunning(); }, frontend.hang_watch_test_seconds);

	ps5::rsxfast::set(frontend.rsx_fast);
	ps5::log::info("RSX", "RSX Fast Paths: %s", ps5::rsxfast::text(frontend.rsx_fast).c_str());
	ps5::sessionreport::set_enabled(frontend.log_upload);
	ps5::sessionreport::start_upload();
	ps5::log::info("BUILD", "%s (a build without the watermark; %s)", PS5SX3_TEST_BUILD_LABEL, PS5SX3_TEST_BUILD_TEXT); // (the report tools read this line)
	// The HUD (ps5/video/ps5_hud.cpp): the FPS and RES box is in every game. Only the developer's file and the player's switch take it away; each
	// game's start says what it shows, "[HUD]" again.
	ps5::log::info("HUD", "the FPS and RES box is in every game (developer's switch %s%s: %s)",
		ps5::paths::logs_dir().c_str(), ps5::hud::k_off_file, fs::is_file(ps5::paths::logs_dir() + ps5::hud::k_off_file) ? "THERE, the HUD is off" : "absent");
	// TB11 (ps5/video/ps5_latency.h): the swapchain's images and the vblank against the display's rate, for the input lag.
	ps5::latency::set_swapchain_images(frontend.swapchain_images);
	ps5::latency::set_match_display_refresh(frontend.match_display_refresh);
	ps5::log::info("GS", "input lag: Swapchain Images %s, Match Display Refresh %s", frontend.swapchain_images ? std::to_string(frontend.swapchain_images).c_str() :
		"0 (the fewest the display allows; frame generation's own count while it is on)", frontend.match_display_refresh ? "on" : "off");
#ifdef HAVE_VULKAN
	ps5::framegen::set_wanted(frontend.frame_generation);
	ps5::framegen::set_limit(frontend.frame_generation_limit);
	ps5::framegen::set_debug(frontend.frame_generation_debug);
	ps5::framegen::set_off_on_low_memory(frontend.frame_generation_off_on_low_memory); // TB19.6
	ps5::framegen::set_multiplier(frontend.frame_generation_multiplier);
	ps5::modes::set_show_seconds(frontend.test_mode_text_seconds); // m75

	if (!frontend.frame_generation_method.empty())
	{
		ps5::framegen::method m = ps5::framegen::method::fsr3;

		if (ps5::framegen::parse_method(frontend.frame_generation_method, m))
		{
			ps5::framegen::set_method(m);
			ps5::log::info("FRAMEGEN", "Frame Generation Method: %s (ps5.yml)", ps5::framegen::method_name(m));
		}
		else if (const char* retired = ps5::framegen::retired_method(frontend.frame_generation_method))
		{
			ps5::log::warning("CFG", "ps5.yml: PS5/Frame Generation Method %s is not in this build: FSR3", retired);
		}
		else
		{
			ps5::log::error("CFG", "ps5.yml: PS5/Frame Generation Method must be FSR3, not '%s': FSR3", frontend.frame_generation_method.c_str());
		}
	}

	if (frontend.frame_generation)
	{
		if (frontend.frame_generation_limit)
			ps5::log::info("FRAMEGEN", "Frame Generation: on for every game (%s frame interpolation; the game held at %u fps, x%u: %u generated frame(s) after each)",
				ps5::framegen::method_name(ps5::framegen::wanted_method()), frontend.frame_generation_limit, ps5::framegen::multiplier(), ps5::framegen::multiplier() - 1);
		else
			ps5::log::info("FRAMEGEN", "Frame Generation: on for every game (%s frame interpolation; the game at its own frame rate, x%u: %u generated frame(s) after each)",
				ps5::framegen::method_name(ps5::framegen::wanted_method()), ps5::framegen::multiplier(), ps5::framegen::multiplier() - 1);
	}
#endif
	g_ps5_rsx_offload_min_bytes.store(frontend.rsx_offload_min_bytes);

	if (frontend.rsx_offload_min_bytes != 3585)
	{
		ps5::log::info("RSX", "RSX Offload Min Bytes: %u (copies of at least that many bytes go to the offload thread while \"Multithreaded RSX\" is on)",
			frontend.rsx_offload_min_bytes);
	}

	// v3.9 (AI-assisted, 2026-11-05): the RSX thread's vertex copies with streaming stores, and RPCS3's microsecond clock without divisions.
	g_ps5_rsx_stream_copy_min_bytes.store(frontend.rsx_stream_copy_min_bytes);

	if (frontend.rsx_stream_copy_min_bytes)
	{
		ps5::log::info("RSX", "RSX Stream Copy Min Bytes: %u (the RSX thread's vertex array copies of at least that many bytes with streaming stores)",
			frontend.rsx_stream_copy_min_bytes);
	}

	// ps5sx3-tod-rsx round 5: RSX Fast Paths "esubmit"'s step (ps5/video/ps5_rsx_fast.h).
	ps5::rsxfast::g_es_every.store(frontend.rsx_early_submit_draws);

	if (frontend.fast_system_time)
	{
		const u64 mul = ps5_set_fast_system_time(true);
		ps5::log::info("SYNC", "Fast System Time: %s", mul ? fmt::format("on (the TSC times 0x%016x, the high 64 bits: microseconds)", mul).c_str()
			: "asked for, but the TSC's frequency is not known: the divisions stay");
	}

	// m62: RPCS3's spin waits and thread-count heuristics.
	ps5::log::info("SYNC", "%s", set_sync_knobs(frontend.busy_wait_scale, frontend.thread_count, frontend.spu_reservation_waiter).c_str());

	// AI-assisted (2026-11-04): "SPU Reservation Commit", its [RSV] lines and the "Inaccurate One-Block Lock" diagnostic
	// (ps5/platform/ps5_rsv_commit.h).
	s_rsv_mode_default = frontend.spu_rsv_commit;
	s_rsv_stats_seconds_default = frontend.spu_rsv_stats_seconds;
	s_rsv_inaccurate_lock_default = frontend.spu_rsv_inaccurate_lock;
	s_rsv_putlluc_cas16_default = frontend.spu_rsv_putlluc_cas16;
	ps5::rsv::g_switches.mode.store(frontend.spu_rsv_commit);
	ps5::rsv::g_switches.report_seconds.store(frontend.spu_rsv_stats_seconds);
	ps5::rsv::g_switches.inaccurate_one_block_lock.store(frontend.spu_rsv_inaccurate_lock);
	ps5::rsv::g_switches.put_watch.store(frontend.spu_rsv_put_watch); // v3.3 diagnostic, ps5.yml only (no Title Step)
	ps5::rsv::g_switches.putlluc_cas16.store(frontend.spu_rsv_putlluc_cas16); // v3.7 (Title Steps too)
	ps5::rsv::g_switches.putlluc_watch.store(frontend.spu_rsv_putlluc_watch); // v3.7 diagnostic, ps5.yml only (no Title Step)
	ps5::rsv::g_spurs_hle_titles = frontend.spu_rsv_spurs_hle_titles;   // v3.5: read at module init and by the first CAS16 PUTLLC
	ps5::rsv::g_lock_lines = frontend.spu_rsv_lock_lines;
	if (!frontend.spu_rsv_spurs_hle_titles.empty() || !frontend.spu_rsv_lock_lines.empty())
	{
		ps5::log::info("SYNC", "SPU Reservation SPURS HLE Titles: %s; SPU Reservation Lock Lines: %s",
			frontend.spu_rsv_spurs_hle_titles.empty() ? "none" : frontend.spu_rsv_spurs_hle_titles.c_str(),
			frontend.spu_rsv_lock_lines.empty() ? "none" : frontend.spu_rsv_lock_lines.c_str());
	}
	ps5::rsv::g_switches.tsc_hz.store(static_cast<u64>(rsv_tsc_hz())); // the rate that counts a writer_lock wait as over 100 us
	ps5::log::info("SYNC", "SPU Reservation Commit: %s (acts while Core/Accurate SPU Reservations is on)%s%s%s%s; [RSV] lines %s", ps5::rsv::mode_name(frontend.spu_rsv_commit),
		frontend.spu_rsv_inaccurate_lock ? "; inaccurate one-block PUTLLCs under the lock" : "",
		frontend.spu_rsv_put_watch ? "; PUT Watch on (plain SPU DMA PUTs into demoted lines by line and SPU pc, failed checks under the lock on them)" : "",
		frontend.spu_rsv_putlluc_cas16 ? "; PUTLLUC CAS16 on (one-block SPU PUTLLUCs without vm::writer_lock while the mode is CAS16)" : "",
		frontend.spu_rsv_putlluc_watch ? "; PUTLLUC Watch on (what the PUTLLUCs under vm::writer_lock change, by line and SPU pc)" : "",
		frontend.spu_rsv_stats_seconds ? fmt::format("every %u s and at the end", frontend.spu_rsv_stats_seconds).c_str() : "at a switch and at the end");

	// m61: the fast clock, before anything else reads the clock a lot.
	if (frontend.fast_clock)
	{
		ps5::fastclock::set(true);
		ps5::log::info("CLOCK", "Fast Clock: %s", ps5::fastclock::on() ? "on: CLOCK_MONOTONIC from the TSC (the title link wraps clock_gettime)" : "could not start (no TSC rate)");
	}

	// m59: the environment probe at start (about a second): what kernel calls, clock reads and protection changes cost on this console now.
	if (frontend.env_probe)
	{
		const ps5::envprobe::result probe = ps5::envprobe::run(2000);

		for (const std::string& l : probe.lines)
		{
			ps5::log::info("ENV", "%s", l.c_str());
		}

		ps5::log::info("ENV", "env probe: %s", probe.summary.c_str());
	}

	if (frontend.frame_profile.on)
	{
		ps5::log::info("FRAMEPROF", "on: a report every %u s and at the end, frames of %u ms or more listed%s%s; its cost: %s", ps5::frameprof::get().report_seconds,
			frontend.frame_profile.slow_ms, frontend.frame_profile.threads ? ", the RSX and main PPU threads' CPU time per frame" : "",
			frontend.frame_profile.csv ? ", every frame in logs/frameprof-<title>-<n>.csv" : "", ps5::frameprof::self_cost().c_str());
	}

	if (frontend.frame_dump.frames)
	{
		std::string list;

		for (double v : frontend.frame_dump.at_seconds)
		{
			list += fmt::format("%s%g", list.empty() ? "" : ", ", v);
		}

		ps5::log::info("FRAMEDUMP", "bursts of %u frames %u pixels wide (logs/framedump-<title>-<n>.bin.zst): %u ms before each timed switch of the test "
			"modes%s%s", frontend.frame_dump.frames, ps5::framedump::width(), frontend.frame_dump.before_ms, list.empty() ? "" : ", and at +", list.c_str());
	}

	s_memdump_at = frontend.memory_dump_at;
	s_rsx_capture_at = frontend.rsx_capture_at;

	for (double v : frontend.rsx_capture_at)
	{
		ps5::log::info("CFG", "RSX Capture At Seconds: one frame captured %g s after a game's boot (into %scaptures/)", v, fs::get_config_dir().c_str());
	}

	if (!s_memdump_at.empty())
	{
		std::string list;

		for (u32 v : s_memdump_at)
		{
			list += fmt::format("%s%u", list.empty() ? "" : ", ", v);
		}

		ps5::log::info("MEMDUMP", "Memory Dump At Seconds: dumps of the game's memory %s s after each game's boot (logs/memdump-<title>-<n>.bin.zst)", list.c_str());
	}

	for (const ps5::memtools::freeze& f : frontend.freezes)
	{
		ps5::log::info("FREEZE", "held while a game runs: %s", f.text.c_str());
	}

	ps5::memtools::set_freezes(frontend.freezes);

	for (const ps5::memtools::watch& w : frontend.watches)
	{
		ps5::log::info("WATCH", "logged when it changes: %s", w.text.c_str());
	}

	ps5::memtools::set_watches(frontend.watches);

	// m42: more of LLVM's passes for the SPU programs, and the element stores (ps5/platform/ps5_spu_prof.h).
	ps5::spuprof::set_narrow_stores(frontend.spu_narrow_stores);
	ps5::log::info("SPUPROF", "SPU Narrow Stores: %s", frontend.spu_narrow_stores ? "true (a quadword load, insertion and store back is the element's own store)" :
		"false (RPCS3's own)");
#ifdef LLVM_AVAILABLE
	// m48: LLVM's own options for the recompilers' code (register allocation, scheduling), before anything of a game compiles.
	if (!frontend.llvm_options.empty())
	{
		std::string said;
		const bool ok = ps5::jit::set_llvm_options(frontend.llvm_options, said);
		ps5::log::info("JIT", "LLVM Options \"%s\": %s%s", frontend.llvm_options.c_str(), ok ? "taken" : "REFUSED: ", ok ? "" : said.c_str());
	}
#endif

	s_bench_notifications = frontend.bench_notifications;

	// Trophies: how they are announced, and in which language (the console's; the launcher sets its own for the games it starts).
	ps5::trophies::set_popups(frontend.trophy_popups);
	{
		s32 language = -1;
		ps5::trophies::set_language(sceSystemServiceParamGetInt(1, &language) == 0 ? shelf::lang_of_console(language) : shelf::lang::en);
	}

	// m49: guest memory in 2 MiB pages, before any of it is made (vm::init at the game's boot).
	ps5::mem::set_large_pages(frontend.large_pages);
	// Round 2: the title heap's segments from here on in 2 MiB pages (logs its probe when on).
	ps5::mem::set_large_heap(frontend.large_heap);
	s_savestate_patches = frontend.savestate_patches;

	{
		// The recommended patches (ps5/platform/ps5_patch_defaults.h): the launcher decides them for each game it starts; a run without it (boot.txt) has nobody to
		// ask, so they are off unless ps5.yml says "Recommended Patches: true". PS5SX3 TB9: the ones a game needs to run (God of War: Ascension's Disable MLAA)
		// are on either way, as they are for every launch from the shelf.
		ps5::patchdefaults::plan recommended;
		recommended.on = frontend.recommended_patches;
		recommended.required = true;
		recommended.words = frontend.recommended_patches ? "on: ps5.yml PS5/Recommended Patches" : "off: a run without the launcher (ps5.yml PS5/Recommended Patches is not true)";
		ps5::patchdefaults::set_plan(recommended);
	}

	if (frontend.savestate_patches)
	{
		ps5::log::info("CFG", "Savestate Patches: true (a game booted from a savestate gets the patches patch_config.yml turns on, as a normal boot does)");
	}
	ps5::log::info("MEM", "Large Pages: %s", frontend.large_pages ? "true (shared memory of 2 MiB or more in step with 2 MiB pages; the main memory block "
		"stays read-write in the host)" : "false (RPCS3's own protections: allocations change the host's protection, 16 KiB pages)");
	ps5::mem::set_large_commits(frontend.large_commits);
	ps5::log::info("MEM", "Large Commits: %s", frontend.large_commits == 1 ? "true (commits that hold a whole 2 MiB block, such as the JIT's code and the "
		"PPU's function table, in step with 2 MiB pages)" : frontend.large_commits == 2 ? "Data (such commits that are not executable: the PPU's function "
		"table, the JIT's data)" : frontend.large_commits == 3 ? "Code (such commits that are executable: the JIT's code)" : "false (16 KiB pages)");

	ps5::spuprof::set_extra_passes(frontend.spu_extra_passes);
	ps5::log::info("SPUPROF", "SPU Extra Passes: %s", frontend.spu_extra_passes.empty() ? "none (RPCS3's own five)" : frontend.spu_extra_passes.c_str());

	// m36: the float check (ps5/platform/ps5_spu_prof.h).
	ps5::spuprof::set_float_check(frontend.spu_float_check);
	if (frontend.spu_float_check)
	{
		ps5::log::info("FLOATCHK", "SPU Float Check: true (the programs with Approximate or Inaccurate floats count the infinities and NaNs of their float "
			"instructions; a report every 30 s)");
	}

	// m35: whether a return in Safe mode enters the program after the call directly (ps5/platform/ps5_spu_prof.h).
	ps5::spuprof::set_fast_returns(frontend.spu_fast_returns);
	ps5::log::info("SPUPROF", "SPU Fast Returns: %s", frontend.spu_fast_returns ? "true (in Safe mode a call leaves a return patch point in the stack mirror; "
		"the return enters the program after the call directly while its first 16 bytes are unchanged)" : "false (RPCS3's own: returns go through the dispatcher)");

	// The SPU programs whose float accuracy differs from Core's "SPU XFloat Accuracy" (ps5/platform/ps5_spu_prof.h): the recompiler asks for each
	// program it compiles, at every boot.
	if (!frontend.spu_approximate.empty() || !frontend.spu_accurate.empty() || !frontend.spu_inaccurate.empty() || !frontend.spu_relaxed.empty())
	{
		ps5::log::info("SPUPROF", "ps5.yml: %s", ps5::spuprof::set_lists(frontend.spu_approximate, frontend.spu_accurate, frontend.spu_inaccurate,
			frontend.spu_relaxed).c_str());
	}

	// The precise sleeps (ps5/platform/ps5_timing.h): the way is measured at start unless ps5.yml names one; the switches that use it are off
	// unless ps5.yml (or a step) turns them on.
	{
		ps5::timing::sleep_way way = ps5::timing::sleep_way::spin;
		bool automatic = false;

		if (!ps5::timing::parse_way(frontend.sleep_way, way, automatic))
		{
			ps5::log::error("CFG", "ps5.yml: PS5/Sleep Way must be Auto, Spin, Nanosleep, Kernel Usleep or HR Timer, not '%s': using Auto", frontend.sleep_way.c_str());
			automatic = true;
		}

		ps5::timing::set_way(automatic ? ps5::timing::calibrate() : way);
		ps5::timing::set_precise_usleep(frontend.precise_usleep);
		ps5::timing::set_precise_audio_waits(frontend.precise_audio_waits);
		ps5::log::info("SLEEP", "Sleep Way %s%s; Precise Usleep %s, Precise Audio Waits %s%s", ps5::timing::way_name(ps5::timing::way()), automatic ? " (measured)" : "",
			frontend.precise_usleep ? "on" : "off", frontend.precise_audio_waits ? "on" : "off",
			ps5::timing::way() == ps5::timing::sleep_way::spin && (frontend.precise_usleep || frontend.precise_audio_waits) ? " (with no precise way, RPCS3 keeps spinning)" : "");
	}

	// A boot.txt names what to run. Without one, the launcher does (a build with the Vulkan renderer, which is what puts its picture
	// on the display, or the host harness built with its own offscreen display), and the games it starts run on the Vulkan renderer
	// too where the build has one (the host harness's games run on the Null renderer).
	const std::vector<boot_target> targets = parse_boot_targets(ps5::paths::read_boot_targets());

	s_step_defaults = {
		ps5::rsxfast::g_mask.load(),
		ps5::rsxfast::g_es_every.load(),
		ps5::fastclock::on(),
		ps5::timing::way(),
		ps5::timing::precise_usleep(),
		ps5::timing::precise_audio_waits(),
	};

	ps5::platform::create_callbacks();
	g_emu_callbacks.on_stop = [next = std::move(g_emu_callbacks.on_stop)]()
	{
		next();
		reset_placement("emulation stopped");
	};
	g_emu_callbacks.init_gs_render = [next = std::move(g_emu_callbacks.init_gs_render)](utils::serial* ar)
	{
		log_rsv(true, "until the restart:");
		s_rsv_report.reset();
		reset_run_switches("a new program");
		next(ar);
	};
	const bool launcher_line = std::any_of(targets.begin(), targets.end(), [](const boot_target& t) { return t.launcher; });
#ifdef PS5_LAUNCHER
	const bool launcher_mode = (targets.empty() || launcher_line) && frontend.launcher.enabled;
#else
	const bool launcher_mode = false;
#endif
#ifdef HAVE_VULKAN
	const bool use_vulkan = frontend.vulkan || launcher_mode;
#else
	const bool use_vulkan = false;

	if (frontend.vulkan)
	{
		ps5::log::unsupported("VIDEO", "ps5.yml: Renderer Vulkan, but this build has no Vulkan renderer: the Null renderer is used");
	}
#endif

	if (use_vulkan)
	{
		// The Vulkan renderer (RPCS3_PS5_VULKAN builds, "Renderer: Vulkan"): RADV-PS5 through VideoOut. Headless mode
		// would force the Null renderer. RPCS3 wants a default GPU by name and falls back to the driver's first when
		// none has that name; RADV-PS5 has the console's one GPU, so this only names it for the settings.
		Emu.SetSupportedRenderers({video_renderer::null, video_renderer::vulkan});
		Emu.SetDefaultRenderer(video_renderer::vulkan);
		Emu.SetDefaultGraphicsAdapter("PS5 GPU");
		Emu.SetHasGui(false);
		Emu.SetHeadless(false);
	}
	else
	{
		Emu.SetDefaultRenderer(video_renderer::null);
		Emu.SetHasGui(false);
		Emu.SetHeadless(true);
	}

	ps5::log::stage("renderer: %s%s", use_vulkan ? "Vulkan" : "Null",
		!launcher_mode ? "" : use_vulkan ? " (for the games the launcher starts)" : " (for the games the launcher starts: this build has no Vulkan renderer for them)");
	Emu.SetUsr("00000001");
	// PS5SX3 TB14: where the game data folder (dev_hdd0) is, before Emulator::Init reads vfs.yml (ps5/launcher/ps5_launcher_gamedata.h): ps5.yml's
	// "Game Data Folder", else the shelf's choice, else vfs.yml as it is; a drive's folder that is not there is not made on the console instead.
	ps5::launcher::apply_game_data(frontend.game_data_folder, true);
	Emu.Init();

	rpcs3::utils::configure_logs(true);
	ps5::log::stage("Emu.Init() done");

	// PS5SX3 TB18.5: with the flag file micprobe only, the microphone probe (ps5/audio/ps5_mic_probe.h): whether the title hears the controller's
	// microphone through libSceAudioIn, found while it runs. A thread of its own for about 10 s; nothing here waits for it.
	ps5::audio::start_mic_probe();

	// The PS3 firmware, from <root>/PS3UPDAT.PUP when the user put one there and it is not installed yet.
	if (!ps5::firmware::install_if_present())
	{
		ps5::platform::notify("RPCS3: the PS3 firmware could not be installed (see the log)");
	}

	const std::string firmware = utils::get_firmware_version();
	ps5::log::stage("%s", firmware.empty() ? "PS3 firmware not installed" : ("PS3 firmware " + firmware).c_str());

	if (const std::string modified = ps5::firmware::modified_name(); !modified.empty())
	{
		ps5::log::info("FW", "the PS3 firmware is a modified one: %s", modified.c_str());
	}

	sys_log.always()("%s", firmware.empty() ? "Missing Firmware" : ("Firmware version: " + firmware));
	ps5::mem::log_report("after Emu.Init()", true);

#ifdef PS5_LAUNCHER
	// The launcher (ps5/launcher): the library on the display, and a game the person chooses, run the way a boot.txt "game" line
	// runs one (with no time limit, and with the launcher's chord to leave it). When the game is over the launcher comes back. It runs
	// when there is no boot.txt, and after the other lines of a boot.txt that has a "launcher" line. False when it could not start.
	const auto run_launcher = [&](const std::string& why) -> bool
	{
		ps5::log::stage("the launcher: %s, so the person chooses what to run", why.c_str());

		program_output tty(false);
		ps5::launcher::hooks hooks;
		hooks.run_game = [&](const std::string& path, bool game_notifications, const std::function<bool()>& leave)
		{
			boot_target target;
			target.path = path;
			target.game = true;

			const bool previous = std::exchange(s_bench_notifications, game_notifications);
			const utils::deferred_op restore([previous] { s_bench_notifications = previous; });
			const auto notices = game_notifications ? game_notices::progress : game_notices::errors;
			program_result result = run_program(target, 0, frontend.progress_seconds, frontend.profile_seconds, frontend.steps, frontend.test_modes, frontend.test_mode_seconds,
				frontend.save_state_touch_seconds, tty, leave, notices);
			double seconds = result.seconds;

			// PS5SX3 TB12: the home menu saved the state and the game goes on, or it loads a state: the game stopped, and its state boots here,
			// the way the launcher boots a game (not RPCS3's restart in place, which ended the title at TB11.1). A state that does not boot is
			// the shelf's "The game did not start" with RPCS3's reason.
			while (!result.next_boot.empty() && !result.stuck && !ps5::platform::exit_requested())
			{
				boot_target next = target;
				next.path = std::move(result.next_boot);
				ps5::log::stage("launcher: the game's savestate %s boots", next.path.c_str());
				std::this_thread::sleep_for(300ms); // (what the last renderer's driver threads let go of, before the next one starts)
				result = run_program(next, 0, frontend.progress_seconds, frontend.profile_seconds, frontend.steps, frontend.test_modes, frontend.test_mode_seconds,
					frontend.save_state_touch_seconds, tty, leave, notices);
				seconds += result.seconds;
			}

			return ps5::launcher::game_run{result.booted, result.left, seconds, result.text, result.stuck, result.problem};
		};
#ifdef HAVE_VULKAN
		hooks.set_frame_generation = [](bool on, bool by_auto, bool chosen) { ps5::framegen::set_wanted_by_auto(on, by_auto, chosen); };
#endif
		// PS5SX3 TB23: Button Mapping for the USB guitars, drums and pads (ps5_usb_pad_handler.h)
		hooks.set_usb_button_map = [](std::vector<std::pair<std::string, std::string>> map) { ps5_usb_pad_handler::set_button_map(std::move(map)); };
		hooks.set_dedicated_ppu_core = [](const ps5::launcher::switch_decision& d) { s_ppu_core.wanted = d; }; // PS5SX3 TB19

		return ps5::launcher::run(frontend.launcher, hooks);
	};
#endif

	if (!targets.empty())
	{
		// Milestone 2: each program in turn.
		ps5::log::stage("boot.txt: %zu target(s), %u seconds each at most (%u for a game)", targets.size(), frontend.boot_seconds,
			frontend.game_seconds);

		program_output tty;
		std::vector<std::string> outcomes;
		usz programs = 0;
		usz ended = 0;
		bool stuck = false; // a program could not be stopped (its threads and its renderer are still there)

		for (const boot_target& target : targets)
		{
			if (ps5::platform::exit_requested())
			{
				outcomes.push_back(target.path + ": not run (leaving)");
				continue;
			}

			if (target.launcher)
			{
				continue; // after the other lines: see below
			}

			if (target.crash)
			{
				ps5::log::crash_test(target.path);
			}

			if (target.vulkan_test)
			{
#ifdef HAVE_VULKAN
				// "[seconds] [bench]": the words after the verb, in any order.
				u64 seconds = 10;
				bool bench = false;

				for (const std::string& word : split_words(target.path))
				{
					if (word == "bench")
					{
						bench = true;
					}
					else if (!try_to_uint64(&seconds, word, 1, 600))
					{
						ps5::log::error("BOOT", "boot.txt: \"vulkan-test\" takes a number of seconds (1 to 600) and the word bench, not '%s': using 10 seconds", word.c_str());
						seconds = 10;
					}
				}

				const ps5::video::vulkan_test_result test = ps5::video::vulkan_self_test(static_cast<unsigned>(seconds), bench);
				outcomes.push_back("vulkan-test: " + test.text);
				ps5::platform::notify(std::string("RPCS3 Vulkan test ") + (test.ok ? "passed: " : "stopped: ") + test.text.substr(0, 200));
#else
				ps5::log::unsupported("VIDEO", "boot.txt: vulkan-test, but this build has no Vulkan renderer");
				outcomes.push_back("vulkan-test: not in this build");
#endif
				continue;
			}

			if (target.pad_probe)
			{
				u64 seconds = 30;

				if (!target.path.empty() && !try_to_uint64(&seconds, target.path, 1, 600))
				{
					ps5::log::error("BOOT", "boot.txt: \"pad-probe\" takes a number of seconds (1 to 600), not '%s': using 30", target.path.c_str());
					seconds = 30;
				}

				const ps5::input::pad_check_result probe = ps5::input::pad_probe(static_cast<unsigned>(seconds));
				outcomes.push_back("pad-probe: " + probe.text);
				ps5::platform::notify("RPCS3 pad test " + std::string(probe.ok ? "done: " : "stopped: ") + probe.text.substr(0, 90));
				continue;
			}

			if (target.pad_selftest)
			{
#ifdef RPCS3_PS5_HOST
				const ps5::input::pad_check_result check = ps5::input::pad_selftest(target.path);
				outcomes.push_back("pad-selftest: " + check.text);
				ps5::log::info("PADTEST", "%s: %s", check.ok ? "passed" : "FAILED", check.text.c_str());
#else
				ps5::log::unsupported("PAD", "boot.txt: pad-selftest needs the host harness's fake controller: use pad-probe");
				outcomes.push_back("pad-selftest: only in the host harness");
#endif
				continue;
			}

			if (target.scrub)
			{
				u64 gib = 8;

				if (!target.path.empty() && !try_to_uint64(&gib, target.path, 1, 12))
				{
					ps5::log::error("BOOT", "boot.txt: \"scrub-direct\" takes a number of GiB (1 to 12), not '%s': using 8", target.path.c_str());
					gib = 8;
				}

				ps5::mem::log_report("before the scrub");
				ps5::mem::log_dirt("before the scrub", ps5::mem::survey_fresh_memory(std::min<u64>(gib << 30, 2048ull << 20)));
				const ps5::mem::scrub_result scrub = ps5::mem::scrub_free_direct(gib << 30);
				ps5::log::info("MEM", "scrub-direct: zeroed %llu MiB of free direct memory in %llu piece(s), %llu ms", static_cast<unsigned long long>(scrub.bytes >> 20),
					static_cast<unsigned long long>(scrub.chunks), static_cast<unsigned long long>(scrub.milliseconds));
				ps5::mem::log_dirt("after the scrub", ps5::mem::survey_fresh_memory(std::min<u64>(gib << 30, 2048ull << 20)));
				ps5::mem::log_report("after the scrub");
				outcomes.push_back(fmt::format("scrub-direct: zeroed %llu MiB in %llu ms", static_cast<unsigned long long>(scrub.bytes >> 20), static_cast<unsigned long long>(scrub.milliseconds)));
				continue;
			}

			if (target.fault_test)
			{
				ps5::log::thread_fault_test();
				ps5::log::clear_rpcs3_fatal();
				outcomes.push_back("fault-test: the thread ended on its fatal error, the title went on");
				continue;
			}

			if (target.trace_test)
			{
				ps5::log::trace_trap_test();
				outcomes.push_back("trace-test: the trace trap was skipped, the title went on");
				continue;
			}

			if (target.audio_test)
			{
				const std::vector<std::string> words = split_words(target.path);
				AudioChannelCnt channels = AudioChannelCnt::STEREO;
				u64 default_seconds = 6;
				usz arg_i = 0;

				if (!words.empty() && (words[0] == "5.1" || words[0] == "7.1"))
				{
					channels = words[0] == "7.1" ? AudioChannelCnt::SURROUND_7_1 : AudioChannelCnt::SURROUND_5_1;
					default_seconds = words[0] == "7.1" ? 16 : 12;
					arg_i = 1;
				}

				u64 seconds = default_seconds;

				if (arg_i < words.size() && (words.size() > arg_i + 1 || !try_to_uint64(&seconds, words[arg_i], 1, 600)))
				{
					ps5::log::error("BOOT", "boot.txt: \"audio-test\" takes a number of seconds (1 to 600), not '%s': using %llu",
						target.path.c_str(), static_cast<unsigned long long>(default_seconds));
					seconds = default_seconds;
				}

				const ps5::audio::probe_result tone = ps5::audio::probe(static_cast<unsigned>(seconds), channels);
				ps5::log::info("AUDIO", "audio-test: %s: %s", tone.ok ? "passed" : "FAILED", tone.text.c_str());
				outcomes.push_back("audio-test: " + tone.text);
				ps5::platform::notify(std::string("RPCS3 audio test ") + (tone.ok ? "done: " : "stopped: ") + tone.text.substr(0, 150));
				continue;
			}

			if (target.sleep_probe)
			{
				u64 rounds = 25;

				if (!target.path.empty() && !try_to_uint64(&rounds, target.path, 5, 200))
				{
					ps5::log::error("BOOT", "boot.txt: \"sleep-probe\" takes a number of sleeps of each length (5 to 200), not '%s': using 25", target.path.c_str());
					rounds = 25;
				}

				const ps5::timing::probe_result probe = ps5::timing::sleep_probe(static_cast<unsigned>(rounds));
				ps5::log::info("SLEEP", "sleep-probe: %s: %s", probe.ok ? "done" : "FAILED", probe.text.c_str());
				outcomes.push_back("sleep-probe: " + probe.text);
				continue;
			}

			if (target.wake_probe)
			{
				u64 rounds = 2000;

				if (!target.path.empty() && !try_to_uint64(&rounds, target.path, 100, 20000))
				{
					ps5::log::error("BOOT", "boot.txt: \"wake-probe\" takes a number of hand-offs (100 to 20000), not '%s': using 2000", target.path.c_str());
					rounds = 2000;
				}

				const ps5::timing::probe_result probe = ps5::timing::wake_probe(static_cast<unsigned>(rounds));
				ps5::log::info("WAKE", "wake-probe: %s: %s", probe.ok ? "done" : "FAILED", probe.text.c_str());
				outcomes.push_back("wake-probe: " + probe.text);
				continue;
			}

			if (target.env_probe)
			{
				char* end = nullptr;
				const unsigned long rounds = target.path.empty() ? 2000 : std::strtoul(target.path.c_str(), &end, 10);
				const ps5::envprobe::result probe = ps5::envprobe::run(static_cast<unsigned>(rounds ? rounds : 2000));

				for (const std::string& l : probe.lines)
				{
					ps5::log::info("ENV", "%s", l.c_str());
				}

				outcomes.push_back("env-probe: " + probe.summary);
				continue;
			}

			if (target.spu_compile)
			{
				const ps5::spucompile::result done = ps5::spucompile::run(target.path);
				ps5::log::info("SPUCOMP", "spu-compile: %s: %s", done.ok ? "done" : "FAILED", done.text.c_str());
				outcomes.push_back("spu-compile: " + done.text);
				continue;
			}

			if (target.hostprof_test)
			{
				const ps5::hostprof::test_result check = ps5::hostprof::selftest(ps5::paths::logs_dir() + "hostprof-test.bin");
				ps5::log::info("HOSTPROF", "hostprof-test: %s: %s", check.ok ? "passed" : "FAILED", check.text.c_str());
				outcomes.push_back("hostprof-test: " + check.text);
				continue;
			}

			if (target.fastclock_test)
			{
				const ps5::fastclock::test_result check = ps5::fastclock::selftest();
				ps5::log::info("CLOCK", "fastclock-test: %s: %s", check.ok ? "passed" : "FAILED", check.text.c_str());
				outcomes.push_back("fastclock-test: " + check.text);
				continue;
			}

			if (target.usleep_rules_test)
			{
				std::string text;
				const bool ok = ps5::timing::usleep_rules_selftest(text);
				ps5::log::info("CFG", "usleep-rules-test: %s: %s", ok ? "passed" : "FAILED", text.c_str());
				outcomes.push_back("usleep-rules-test: " + text);
				continue;
			}

			if (target.vkq_test)
			{
#ifdef HAVE_VULKAN
				const ps5::vkq::test_result check = ps5::vkq::selftest();
				ps5::log::info("VKQ", "%s", check.text.c_str());
				outcomes.push_back(check.text);
#else
				outcomes.push_back("vkq-test: not in this build (no Vulkan renderer)");
#endif
				continue;
			}

			if (target.frameprof_test)
			{
				const ps5::frameprof::test_result check = ps5::frameprof::selftest();
				ps5::log::info("FRAMEPROF", "frameprof-test: %s: %s", check.ok ? "passed" : "FAILED", check.text.c_str());
				outcomes.push_back("frameprof-test: " + check.text);
				continue;
			}

			if (target.sessionlog_test)
			{
				const std::string check = ps5::sessionlog::selftest();
				ps5::log::info("SESSION", "sessionlog-test: %s", check.c_str());
				outcomes.push_back("sessionlog-test: " + check);
				continue;
			}

			if (target.gpuprof_test)
			{
				const ps5::gpuprof::test_result check = ps5::gpuprof::selftest();
				ps5::log::info("GPUPROF", "gpuprof-test: %s: %s", check.ok ? "passed" : "FAILED", check.text.c_str());
				outcomes.push_back("gpuprof-test: " + check.text);
				continue;
			}

			if (target.gpuprof_vk_test)
			{
#ifdef PS5_GPUPROF_VK_TEST
				const ps5::gpuprof::test_result check = ps5::gpuprof::vk_selftest();
				ps5::log::info("GPUPROF", "gpuprof-vk-test: %s: %s", check.ok ? "passed" : "FAILED", check.text.c_str());
				outcomes.push_back("gpuprof-vk-test: " + check.text);
#else
				ps5::log::unsupported("VIDEO", "boot.txt: gpuprof-vk-test, but this build has no fake Vulkan driver (the host harness has one)");
				outcomes.push_back("gpuprof-vk-test: not in this build");
#endif
				continue;
			}

			if (target.dirt)
			{
				u64 mib = 512;

				if (!target.path.empty() && !try_to_uint64(&mib, target.path, 128, 8192))
				{
					ps5::log::error("BOOT", "boot.txt: \"dirt-survey\" takes a number of MiB (128 to 8192), not '%s': using 512", target.path.c_str());
					mib = 512;
				}

				const ps5::mem::dirt_result dirt = ps5::mem::survey_fresh_memory(mib << 20);
				ps5::mem::log_dirt("dirt-survey", dirt);
				outcomes.push_back(fmt::format("dirt-survey: %llu MiB looked at, %llu words point into the GPU window", static_cast<unsigned long long>(dirt.bytes >> 20), static_cast<unsigned long long>(dirt.window)));
				continue;
			}

			if (target.sdata_check)
			{
				const std::string path = target.path.starts_with('/') ? target.path : ps5::paths::emulator_dir() + target.path;
				const std::string result = ps5_sdata_check(path);
				ps5::log::info("FS", "sdata-check %s", result.c_str());
				outcomes.push_back("sdata-check " + result);
				continue;
			}

			if (target.trophy_toast)
			{
				const std::vector<std::string> words = split_words(target.path);
				u64 trophy = 0;
				bool ok = words.size() == 2 && try_to_uint64(&trophy, words[1], 0, 999);

				if (!ok)
				{
					ps5::log::error("BOOT", "boot.txt: \"trophy-toast\" takes a set and a trophy number (\"trophy-toast NPWR00153_00 1\"), not '%s'", target.path.c_str());
				}
				else
				{
					ok = ps5::trophies::test_notification(words[0], static_cast<int>(trophy));
					ok = ok && ps5::toast::flush(15000);
				}

				outcomes.push_back(fmt::format("trophy-toast %s: %s", target.path, ok ? "announced" : "FAILED (see the log)"));
				continue;
			}

			if (target.shelf_scan)
			{
				const std::string summary = ps5::launcher::scan_check(frontend.launcher);
				outcomes.push_back("shelf-scan: " + summary);
				ps5::platform::notify("RPCS3 library scan: " + summary);
				continue;
			}

			if (target.trophy_check)
			{
				const std::string summary = ps5::launcher::trophy_check(frontend.launcher);
				outcomes.push_back("trophy-check: " + summary);
				ps5::platform::notify("RPCS3 trophies: " + summary);
				continue;
			}

			if (target.packages)
			{
				std::set<std::string> told;
				int shown = 0;
				bool told_slowed = false;
				const auto report = [&](const ps5::launcher::package_progress& progress)
				{
					if (progress.active && progress.index != shown)
					{
						shown = progress.index;
						ps5::platform::notify(fmt::format("RPCS3: installing package %d of %d: %s (%s)", progress.index, progress.count, progress.title,
							progress.detail));
					}

					// PS5SX3 TB9: once a pass, when the console slows an install's writes down (ps5::install::monitor)
					if (progress.active && progress.slowed && !told_slowed)
					{
						told_slowed = true;
						ps5::platform::notify("RPCS3: the PS5 slows down long writes by apps: this install continues, more slowly (" + progress.status + ")");
					}
				};

				ps5::launcher::settings settings = frontend.launcher;
				settings.install_packages = true; // asked for by name
				settings.added_folders = ps5::launcher::added_folders(); // TB8: the folders added on the shelf count as Game Folders
				// PS5SX3 TB18.1: the library, as the launcher's pass has it: a disc game's updates and DLC wait for its first start when its disc
				// carries data of its own (asked for only when one never started has some to go in)
				const ps5::launcher::library_source library = [&settings]() { return shelf::scan_games(ps5::launcher::make_scan_config(settings)); };
				const ps5::launcher::package_pass pass = ps5::launcher::install_new_packages(settings, [] { return ps5::platform::exit_requested(); }, report, told, {},
					library);
				const std::string text = fmt::format("%zu found, %zu installed now, %zu did not install, %zu licence file(s) copied%s%s%s%s", pass.found, pass.installed,
					pass.failed, pass.licences, pass.held ? fmt::format(", %zu waiting for their disc's own data", pass.held) : std::string(),
					pass.fps_held ? fmt::format(", %zu update(s) left out for a frame-rate patch", pass.fps_held) : std::string(), pass.summary.empty() ? "" : ": ",
					pass.summary);
				outcomes.push_back("packages: " + text);
				ps5::platform::notify("RPCS3 packages: " + text.substr(0, 200));
				continue;
			}

			if (target.updates)
			{
				std::vector<shelf::game_entry> games;

				for (const std::string& word : split_words(target.path))
				{
					shelf::game_entry g;
					g.title_id = word;
					g.title = word;
					g.key = word;
					games.push_back(g);
				}

				if (games.empty())
				{
					ps5::launcher::settings settings = frontend.launcher;
					settings.added_folders = ps5::launcher::added_folders(); // TB8: the folders added on the shelf count as Game Folders
					games = shelf::scan_games(ps5::launcher::make_scan_config(settings));
				}

				std::set<std::string> told;
				std::string shown;
				const auto report = [&](const ps5::launcher::package_progress& progress)
				{
					const std::string what = progress.active ? progress.kicker + " " + progress.title + " (" + progress.detail + ")" : std::string{};

					if (progress.active && what != shown)
					{
						shown = what;
						ps5::platform::notify("RPCS3: " + what);
					}
				};

				// (PS5SX3 TB18.1: a game is not taken past the last version its frame-rate patch fits, as for a game nobody chose anything for)
				const ps5::launcher::update_pass pass = ps5::launcher::update_games(games, [] { return ps5::platform::exit_requested(); }, report, told);
				const std::string text = fmt::format("%zu title(s) asked, %zu game(s) updated, %zu package(s) installed, %zu failed%s%s%s%s", pass.checked, pass.games,
					pass.installed, pass.failed, pass.unreachable ? " (the server could not be reached)" : "",
					pass.fps_kept ? fmt::format(", %zu kept for a frame-rate patch", pass.fps_kept) : std::string(), pass.summary.empty() ? "" : ": ", pass.summary);
				outcomes.push_back("updates: " + text);
				ps5::platform::notify("RPCS3 updates: " + text.substr(0, 200));
				continue;
			}

			if (target.gpu_probe)
			{
#ifdef PS5_LAUNCHER
				bool bench = false;

				for (const std::string& word : split_words(target.path))
				{
					if (word == "bench")
					{
						bench = true;
					}
					else
					{
						ps5::log::error("BOOT", "boot.txt: \"gpu-probe\" takes the word bench or nothing, not '%s'", word.c_str());
					}
				}

				const ps5::video::gpu_probe_result probe = ps5::video::gpu_probe_standalone(bench);
				outcomes.push_back("gpu-probe: " + probe.text);
				ps5::platform::notify(std::string("RPCS3 GPU probe ") + (probe.ok ? "done: " : "stopped: ") + probe.text.substr(0, 200));
#else
				ps5::log::unsupported("VIDEO", "boot.txt: gpu-probe, but this build has no Vulkan");
				outcomes.push_back("gpu-probe: not in this build");
#endif
				continue;
			}

			if (target.fs_selftest)
			{
				u64 seconds = 150;

				if (!target.path.empty() && !try_to_uint64(&seconds, target.path, 1, 3600))
				{
					ps5::log::error("BOOT", "boot.txt: \"fs-selftest\" takes a time limit in seconds (1 to 3600), not '%s': using 150", target.path.c_str());
					seconds = 150;
				}

				const ps5::prof::bench_result check = ps5::prof::fs_selftest(static_cast<u32>(seconds));
				outcomes.push_back("fs-selftest: " + check.text);
				ps5::platform::notify(std::string("RPCS3 write buffer test ") + (check.ok ? "passed: " : "FAILED: ") + check.text.substr(0, 160));
				continue;
			}

			if (target.mem_latency)
			{
				u64 megabytes = 512;

				if (!target.path.empty() && !try_to_uint64(&megabytes, target.path, 16, 2048))
				{
					ps5::log::error("BOOT", "boot.txt: \"mem-latency\" takes a number of megabytes (16 to 2048), not '%s': using 512", target.path.c_str());
					megabytes = 512;
				}

				const std::string text = ps5::memlatency::run(static_cast<u32>(megabytes));
				outcomes.push_back("mem-latency: " + text);
				ps5::platform::notify("RPCS3 memory latency: " + text.substr(0, 180));
				continue;
			}

			if (target.fs_probe)
			{
				u64 megabytes = 64;

				if (!target.path.empty() && !try_to_uint64(&megabytes, target.path, 16, 1024))
				{
					ps5::log::error("BOOT", "boot.txt: \"fs-probe\" takes a number of megabytes (16 to 1024), not '%s': using 64", target.path.c_str());
					megabytes = 64;
				}

				const ps5::prof::bench_result probe = ps5::prof::fs_probe(static_cast<u32>(megabytes));
				outcomes.push_back("fs-probe: " + probe.text);
				ps5::platform::notify("RPCS3 disk probe: " + probe.text.substr(0, 180));
				continue;
			}

			if (target.fs_bench)
			{
				u64 megabytes = 256;

				if (!target.path.empty() && !try_to_uint64(&megabytes, target.path, 32, 4096))
				{
					ps5::log::error("BOOT", "boot.txt: \"fs-bench\" takes a number of megabytes (32 to 4096), not '%s': using 256", target.path.c_str());
					megabytes = 256;
				}

				const ps5::prof::bench_result bench = ps5::prof::fs_bench(static_cast<u32>(megabytes));
				outcomes.push_back("fs-bench: " + bench.text);
				ps5::platform::notify("RPCS3 file test: " + bench.text);
				continue;
			}

			if (target.pkg)
			{
				const std::string path = resolve_boot_path(target.path);
				const ps5::pkg::result result = ps5::pkg::install(path);
				outcomes.push_back("pkg " + target.path + ": " + result.text);
				continue;
			}

			ps5::audio::reset_force_stereo();
			const program_result result = run_program(target, target.game ? frontend.game_seconds : frontend.boot_seconds, frontend.progress_seconds, frontend.profile_seconds,
				target.game ? frontend.steps : std::vector<config_step>{}, target.game ? frontend.test_modes : std::vector<test_mode>{}, frontend.test_mode_seconds,
				target.game ? frontend.save_state_touch_seconds : 0, tty, {}, frontend.bench_notifications ? game_notices::with_fps : game_notices::progress);
			outcomes.push_back((target.game ? "game " : "") + target.path + ": " + result.text);

			if (!target.game)
			{
				programs++;
				ended += result.ended ? 1 : 0;
			}

			if (result.stuck)
			{
				// The next program could not start, and the launcher could not come up.
				ps5::log::error("BOOT", "%s could not be stopped: the rest of boot.txt is not run, and the title leaves", target.path.c_str());
				ps5::platform::notify("RPCS3: a program could not be stopped (see the log): leaving");
				stuck = true;
				break;
			}
		}

		ps5::log::stage("boot.txt done:");

		for (const std::string& outcome : outcomes)
		{
			ps5::log::info("BOOT", "  %s", outcome.c_str());
		}

		// The verdict where the person is looking (a game has said its own).
		if (programs)
		{
			ps5::platform::notify(fmt::format("RPCS3 test run: %zu of %zu program(s) ran to the end%s", ended, programs,
				ended == programs ? "" : " (see logs/boot.log)"));
		}

		// A "launcher" line: the person chooses what to run next.
		if (launcher_line && !stuck)
		{
#ifdef PS5_LAUNCHER
			if (!frontend.launcher.enabled)
			{
				ps5::log::error("BOOT", "boot.txt has a \"launcher\" line, but ps5.yml turned the launcher off (Launcher: false)");
			}
			else if (ps5::platform::exit_requested())
			{
				ps5::log::info("BOOT", "the launcher is not started: the title is leaving");
			}
			else if (!run_launcher("boot.txt has a launcher line"))
			{
				ps5::log::error("BOOT", "the launcher could not start");
			}
#else
			ps5::log::unsupported("LAUNCHER", "boot.txt has a launcher line, but this build has no launcher");
#endif
		}
	}
	else
	{
		ps5::log::info("BOOT", "no %s: nothing to boot", ps5::paths::boot_file().c_str());

		bool launched = false;

#ifdef PS5_LAUNCHER
		if (launcher_mode)
		{
			launched = run_launcher("no " + ps5::paths::boot_file());

			if (!launched)
			{
				ps5::log::error("BOOT", "the launcher could not start: the title only idles");
			}
		}
#endif

		if (!launched)
		{
			// The main loop: the main-thread task queue, and a heartbeat.
			ps5::log::stage("idle loop: %u seconds", frontend.idle_seconds);

			const auto start = std::chrono::steady_clock::now();
			auto next_beat = start + 5s;

			while (!ps5::platform::exit_requested() && std::chrono::steady_clock::now() - start < std::chrono::seconds(frontend.idle_seconds))
			{
				ps5::platform::run_main_thread_tasks();

				if (std::chrono::steady_clock::now() >= next_beat)
				{
					next_beat += 5s;
					ps5::mem::log_report("heartbeat");
				}

				ps5::log::flush();
				std::this_thread::sleep_for(20ms);
			}

			ps5::log::stage("idle loop done: shutting down");
		}
	}

	stop_emulator();
	ps5::mem::log_report("at exit", true);
	ps5::platform::exit_title(0);
}
