// RPCS3-PS5: the frontend callbacks the emulator core calls (Emu/emu_callbacks.h), without Qt.
//
// Modelled on rpcs3/headless_application.cpp and rpcs3/main_application.cpp. Where the desktop frontend uses Qt
// (images, paths, dates), this uses the C++ library; what the PS5 frontend cannot do yet says so in the log
// ([UNSUPPORTED]) and returns the failure the core already handles.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_own_files.h"
#include "ps5/platform/ps5_trophies.h"
#include "ps5/platform/ps5_hangwatch.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_sessionlog.h"
#include "ps5/platform/ps5_stop_rules.h"
#include "ps5/shelf/shelf_merge.h"

#include "Emu/emu_callbacks.h"
#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/system_utils.hpp"
#include "Emu/IdManager.h"
#include "Emu/VFS.h"
#include "Emu/RSX/Null/NullGSRender.h"
#include "Emu/RSX/GSFrameBase.h"
#ifdef HAVE_VULKAN
#include "Emu/RSX/VK/VKGSRender.h"
#include "ps5/video/ps5_gs_frame.h"
#endif
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Io/Null/null_camera_handler.h"
#include "ps5/platform/ps5_plain_camera.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Emu/Io/KeyboardHandler.h"
#include "Emu/Io/MouseHandler.h"
#include "Emu/Audio/AudioBackend.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#include "Emu/Audio/Null/null_enumerator.h"
#include "ps5/audio/ps5_audio_backend.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/Cell/Modules/cellOskDialog.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/Cell/Modules/cellSysutil.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_save_dialog.h"
#include "Input/pad_thread.h"
#include "Utilities/File.h"
#include "util/video_source.h"
#include "util/init_mutex.hpp"
#include "util/serialization.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

LOG_CHANNEL(sys_log, "SYS");
LOG_CHANNEL(cellSaveData);

namespace ps5::platform
{
	// ps5_localized_strings.cpp (generated from the desktop frontend's table)
	std::string localized_string(localized_string_id id, const char* args);
	std::u32string localized_u32string(localized_string_id id, const char* args);
}

[[noreturn]] void report_fatal_error(std::string_view text, bool is_html = false, bool include_help_text = true);
void qt_events_aware_op(int repeat_duration_ms, std::function<bool()> wrapped_op); // ps5_frontend_globals.cpp

namespace
{
	// PS5SX3 TB13: RPCS3's home menu "Save custom configuration" for the running game keeps only what the person changed in the game (the settings
	// that differ from those it started with, g_backup_cfg), in the launcher's file and as its changes block, so the launcher keeps its recommended
	// settings under them (ps5/shelf/shelf_merge.h). Until TB12 the save wrote every setting into config_<ID>.yml without the launcher's marker,
	// and the recommended settings and patches were off for the game from then on. False when the save is RPCS3's own: no game, or a configuration
	// file of the game's own (<game path>.yml, or a config_<ID>.yml the launcher did not write, such as a full one saved before TB13).
	bool save_game_changes()
	{
		const std::string& title_id = Emu.GetTitleID();

		if (title_id.empty() || Emu.IsStopped())
		{
			return false;
		}

		if (!Emu.GetBoot().empty() && fs::is_file(Emu.GetBoot() + ".yml"))
		{
			return false;
		}

		const std::string path = rpcs3::utils::get_custom_config_path(title_id);
		std::string file;

		if (fs::is_file(path))
		{
			const fs::file f(path);

			if (!f)
			{
				return false;
			}

			file = f.to_string();

			if (!shelf::is_launcher_config(file))
			{
				return false;
			}
		}

		const std::string changed = shelf::config_changes(g_backup_cfg.to_string(), g_cfg.to_string());
		const std::string changes = shelf::put_changes_over(shelf::changes_of_config(file), changed);

		if (changed.empty())
		{
			ps5::log::info("CONFIG", "save custom configuration of %s: nothing changed since the game started", title_id.c_str());
		}
		else
		{
			const std::string text = shelf::saved_in_game_config(file, changes);
			fs::create_path(rpcs3::utils::get_custom_config_dir());
			fs::pending_file temp(path);

			if (text.empty() || !temp.file || (temp.file.write(text.data(), text.size()), !temp.commit()))
			{
				sys_log.error("Could not save the changes to %s (error=%s)", path, fs::g_tls_error);
				ps5::log::error("CONFIG", "save custom configuration of %s: could not write %s", title_id.c_str(), path.c_str());
				return true;
			}

			std::string words = changed;
			std::replace(words.begin(), words.end(), '\n', ' ');
			ps5::log::info("CONFIG", "save custom configuration of %s: only the changes were saved (the recommended settings stay under them): %s", title_id.c_str(),
				words.c_str());
		}

		// As Emulator::SaveSettings does: what the game runs with now is what a later save compares with (and what the home menu's Discard goes back to).
		g_backup_cfg.from_string(g_cfg.to_string());
		return true;
	}

	// "/a//b/./c/../d" -> "/a/b/d": the path as written, without the parts that do not name a folder. Symbolic links stay as
	// they are (the console's title folders have none).
	std::string lexically_normal(const std::string& path)
	{
		std::vector<std::string> parts;
		usz start = 0;

		while (start <= path.size())
		{
			usz end = path.find('/', start);

			if (end == umax)
			{
				end = path.size();
			}

			const std::string part = path.substr(start, end - start);

			if (part == "..")
			{
				if (!parts.empty())
				{
					parts.pop_back();
				}
			}
			else if (!part.empty() && part != ".")
			{
				parts.push_back(part);
			}

			start = end + 1;
		}

		std::string out;

		for (const std::string& part : parts)
		{
			out += '/';
			out += part;
		}

		return out.empty() ? std::string("/") : out;
	}

	// The real path of a file or folder that exists, empty when it does not (as the desktop frontend's
	// QFileInfo::canonicalFilePath). The console's realpath() can fail where stat() works: then the path as written,
	// made absolute and normalised, stands in (RPCS3 compares these to tell, for example, a disc game's own EBOOT.BIN from
	// its update's in /dev_hdd0/game/: with both empty a disc game never boots its update).
	std::string canonical(std::string_view path)
	{
		char buf[PATH_MAX];
		const std::string p(path);

		if (p.empty())
		{
			return {};
		}

		if (::realpath(p.c_str(), buf))
		{
			return buf;
		}

		const int error = errno;
		struct stat st{};

		if (::stat(p.c_str(), &st) != 0)
		{
			return {};
		}

		std::string absolute = p;

		if (absolute.front() != '/')
		{
			if (char cwd[PATH_MAX]; ::getcwd(cwd, sizeof(cwd)))
			{
				absolute = std::string(cwd) + "/" + absolute;
			}
		}

		std::string result = lexically_normal(absolute);

		static std::atomic<bool> s_said{false};

		if (!s_said.exchange(true))
		{
			ps5::log::info("FS", "realpath(\"%s\") failed (errno %d: %s) although the path exists: paths are compared as written, normalised (\"%s\")",
				p.c_str(), error, std::strerror(error), result.c_str());
		}

		return result;
	}
}

namespace
{
	// 2026-10-02 (m37): the list of saves a game shows to save or load (cellSaveDataListSave2, ...ListLoad2, ...Delete2): RPCS3's own
	// dialog drawn by the renderer, as the desktop frontend shows it first (rpcs3qt/save_data_dialog.cpp). Without it every such call
	// was cancelled on the spot, so a game waiting for the player's choice could not go on (Ratchet & Clank: Quest for Booty's
	// brightness screen and Load Game).
	class ps5_save_data_dialog final : public SaveDialogBase
	{
	public:
		s32 ShowSaveDataList(const std::string& base_dir, std::vector<SaveDataEntry>& save_entries, s32 focused, u32 op, vm::ptr<CellSaveDataListSet> listSet, bool enable_overlay) override
		{
			cellSaveData.notice("ShowSaveDataList(save_entries=%d, focused=%d, op=0x%x, listSet=*0x%x, enable_overlay=%d)", save_entries.size(), focused, op, listSet, enable_overlay);

			const bool use_end = sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_BEGIN, 0) >= 0;

			if (!use_end)
			{
				cellSaveData.error("ShowSaveDataList(): Not able to notify DRAWING_BEGIN callback because one has already been sent!");
			}

			s32 result = -2;

			if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
			{
				result = manager->create<rsx::overlays::save_dialog>()->show(base_dir, save_entries, focused, op, listSet, enable_overlay);

				if (result == rsx::overlays::user_interface::selection_code::error)
				{
					cellSaveData.error("ShowSaveDataList: the native dialog returned an error: cancelled");
					result = -2;
				}
				else
				{
					ps5::log::info("SAVEDATA", "save list (op %u, %zu saves): selection %d", op, save_entries.size(), result);
				}
			}
			else
			{
				ps5::log::unsupported("SAVEDATA", "a save list (op %u) without a renderer to draw it: cancelled", op);
			}

			if (use_end)
			{
				sysutil_send_system_cmd(CELL_SYSUTIL_DRAWING_END, 0);
			}

			return result;
		}
	};

	// 2026-10-02 (m37): the native dialogs ask for a video source wherever an animated icon could be (a save's ICON1.PAM), and stop
	// the emulator when there is none; this one never has a picture, so the still icon shows.
	class ps5_null_video_source final : public video_source
	{
	public:
		void set_iso_path(const std::string&) override {}
		void set_video_path(const std::string&, bool) override {}
		void set_audio_path(const std::string&, bool) override {}
		void set_active(bool active) override { m_active = active; }
		bool get_active() const override { return m_active; }
		bool has_new() const override { return false; }
		void get_image(std::vector<u8>& data, int& w, int& h, int& ch, int& bpp) override
		{
			data.clear();
			w = h = ch = bpp = 0;
		}

	private:
		bool m_active = false;
	};
}

namespace ps5::platform
{
	void create_callbacks()
	{
		g_emu_callbacks.call_from_main_thread = [](std::function<void()> func, atomic_t<u32>* wake_up)
		{
			post_to_main_thread(std::move(func), wake_up);
		};

		g_emu_callbacks.update_emu_settings = []()
		{
			Emu.CallFromMainThread([]()
			{
				rpcs3::utils::configure_logs(Emu.IsStopped());
			});
		};

		g_emu_callbacks.save_emu_settings = []()
		{
			Emu.BlockingCallFromMainThread([]()
			{
				// PS5SX3 TB13: a game the launcher started keeps only the changes (save_game_changes); otherwise RPCS3's save.
				if (!save_game_changes())
				{
					Emulator::SaveSettings(g_cfg.to_string(), Emu.GetTitleID());
				}
			});
		};

		g_emu_callbacks.try_to_quit = [](bool force_quit, std::function<void()> on_exit) -> bool
		{
			if (!force_quit)
			{
				return false;
			}

			if (on_exit)
			{
				on_exit();
			}

			ps5::log::stage("quit requested by the emulator");
			request_exit();
			return true;
		};

		g_emu_callbacks.init_kb_handler = []()
		{
			// No keyboard on the PS5 frontend yet.
			ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager()));
		};

		g_emu_callbacks.init_mouse_handler = []()
		{
			ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager()));
		};

		g_emu_callbacks.init_pad_handler = [](std::string_view title_id)
		{
			ensure(g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id));

			// As main_application does: the pad thread may need the main thread while it starts, which the wait
			// serves when it runs there.
			qt_events_aware_op(0, []() { return !!pad::g_started; });
		};

		g_emu_callbacks.get_audio = []() -> std::shared_ptr<AudioBackend>
		{
			std::shared_ptr<AudioBackend> result;

			// "Cubeb" is the setting that means the platform's own audio in every RPCS3 build (and the default); on the console that is the
			// audio output (ps5/audio/ps5_audio_backend.h). Cubeb itself has no backend for it and is not started. "Null" is silent.
			switch (g_cfg.audio.renderer.get())
			{
			case audio_renderer::cubeb: result = std::make_shared<PS5AudioBackend>(); break;
			default: result = std::make_shared<NullAudioBackend>(); break;
			}

			if (!result->Initialized())
			{
				ps5::log::unsupported("AUDIO", "audio renderer %s is not available (the console's audio output did not start); using the Null renderer", result->GetName().data());
				result = std::make_shared<NullAudioBackend>();
			}

			return result;
		};

		// The console has one audio output: there is nothing to choose between (and nothing that asks, the settings dialog is not here).
		g_emu_callbacks.get_audio_enumerator = [](u64) -> std::shared_ptr<audio_device_enumerator>
		{
			return std::make_shared<null_enumerator>();
		};

		g_emu_callbacks.init_gs_render = [](utils::serial* ar)
		{
			const video_renderer type = g_cfg.video.renderer;

#ifdef HAVE_VULKAN
			// The Vulkan renderer, on RADV-PS5 (RPCS3_PS5_VULKAN builds).
			if (type == video_renderer::vulkan)
			{
				ps5::log::info("RSX", "video renderer: Vulkan (RADV-PS5, through VideoOut)");
				g_fxo->init<rsx::thread, named_thread<VKGSRender>>(ar);
				return;
			}
#endif

			// The other renderers are not in this build. A configuration that names one (config.yml is read again at
			// every boot) gets the Null renderer, and the log says so.
			if (type != video_renderer::null)
			{
				ps5::log::unsupported("RSX", "video renderer %s is not in this build: the game runs with the Null renderer (no picture)", fmt::format("%s", type).c_str());
			}

			g_fxo->init<rsx::thread, named_thread<NullGSRender>>(ar);
		};

		g_emu_callbacks.get_gs_frame = []() -> std::unique_ptr<GSFrameBase>
		{
#ifdef HAVE_VULKAN
			// The Vulkan renderer draws into the console's one display.
			if (g_cfg.video.renderer == video_renderer::vulkan)
			{
				return std::make_unique<ps5_gs_frame>();
			}
#endif

			// The Null renderer draws nothing and needs no frame.
			return nullptr;
		};

		g_emu_callbacks.close_gs_frame = []() {};

		// PS5SX3 TB18.4: "Fake" is a camera with a plain grey picture (ps5_plain_camera.h); Null (the default) is still no camera, and Qt and
		// SDL (desktop cameras) are the null one, as before.
		g_emu_callbacks.get_camera_handler = []() -> std::shared_ptr<camera_handler_base>
		{
			if (g_cfg.io.camera == camera_handler::fake)
			{
				return std::make_shared<ps5_plain_camera_handler>();
			}

			return std::make_shared<null_camera_handler>();
		};

		g_emu_callbacks.get_music_handler = []() -> std::shared_ptr<music_handler_base>
		{
			return std::make_shared<null_music_handler>();
		};

		// Dialogs: the native RSX overlays take over when a renderer draws them; with the Null renderer there is
		// nothing to show them on. The save list goes through the frontend (as on the desktop), which shows the native one.
		g_emu_callbacks.get_msg_dialog = []() -> std::shared_ptr<MsgDialogBase> { return nullptr; };
		g_emu_callbacks.get_osk_dialog = []() -> std::shared_ptr<OskDialogBase> { return nullptr; };
		g_emu_callbacks.get_save_dialog = []() -> std::unique_ptr<SaveDialogBase> { return std::make_unique<ps5_save_data_dialog>(); };
		g_emu_callbacks.get_sendmessage_dialog = []() -> std::shared_ptr<SendMessageDialogBase> { return nullptr; };
		g_emu_callbacks.get_recvmessage_dialog = []() -> std::shared_ptr<RecvMessageDialogBase> { return nullptr; };
		// Trophies (2026-10-07): a PS5 notification with the trophy's picture and sound, RPCS3's own pop-up, both or none, as
		// the launcher's "Trophy pop-ups" or ps5.yml's "Trophy Popups" says (ps5_trophies.h).
		g_emu_callbacks.get_trophy_notification_dialog = []() -> std::unique_ptr<TrophyNotificationBase> { return ps5::trophies::make_notification(); };

		g_emu_callbacks.on_run = [](bool)
		{
			ps5::log::stage("emulation running");
			ps5::trophies::on_game_start();
		};
		g_emu_callbacks.on_pause = []() { ps5::log::stage("emulation paused"); };
		g_emu_callbacks.on_resume = []() { ps5::log::stage("emulation resumed"); };
		g_emu_callbacks.on_stop = []()
		{
			ps5::log::stage("emulation stopped");

			// TB15.3: the stopped run's fatal error ends with it (a restart in place boots the next run while the frontend's watch loop
			// goes on: ps5_log.h). A loop that stopped the game for it has read it already.
			if (const std::string fatal = ps5::log::forget_rpcs3_fatal_at_stop(); !fatal.empty())
			{
				ps5::log::info("GAME", "the run that stopped had a fatal error (%s): a run that boots next starts without it", fatal.c_str());
			}
		};
		g_emu_callbacks.on_ready = []() { ps5::ownfiles::g_watch.start(!Emu.DeserialManager()); }; // (AI-assisted)

		// PS5SX3 TB13: RPCS3's stop watchdog calls this when the emulation threads have not all stopped about 10 s after they were signalled
		// (`seconds`: 25 when something asked it to wait longer). It was a fatal error that ended the title; most of those threads were slow,
		// not stuck (ps5_stop_rules.h). Now: the threads' snapshot in the log, a word on the screen, and up to stop_wait_more_seconds more for
		// the threads to stop (then the shelf comes back as after any game). When they never do, the title closes itself (exit status
		// stop_timeout_exit_status) instead of the fatal error: a thread that cannot be woken holds what the emulator would tear down, so
		// this run cannot start another game.
		g_emu_callbacks.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>> closed_successfully, int seconds)
		{
			if (closed_successfully && *closed_successfully)
			{
				return;
			}

			ps5::log::error("STOP", "the game's threads have not all stopped %d s after the game was closed (the \"is too sleepy\" lines name the one "
				"the emulator waits for): waiting up to %u s more", seconds, ps5::stop::stop_wait_more_seconds);
			ps5::sessionlog::event("the game's threads have not all stopped %d s after it was closed", seconds);
			notify("PS5SX3: closing the game takes longer than usual, please wait");

			std::thread([closed_successfully = std::move(closed_successfully), seconds]()
			{
				// Where every thread is (the reports had the waits' names only): what the hang watch writes for a stall, to boot.log and hang.log.
				ps5::hangwatch::snapshot("the emulator has not stopped: the threads at the stop watchdog's mark");

				const auto mark = std::chrono::steady_clock::now();

				for (;;)
				{
					const double waited = std::chrono::duration<double>(std::chrono::steady_clock::now() - mark).count();

					// The join has ended (a savestate may be written after it, for as long as it takes), or the emulator has stopped.
					const bool stopped = (closed_successfully && *closed_successfully) || ps5::stop::g_join_ended.load() || Emu.IsStopped(true);
					const ps5::stop::overdue_step step = ps5::stop::overdue_decision(stopped, waited);

					if (step == ps5::stop::overdue_step::stopped)
					{
						ps5::log::info("STOP", "the game's threads stopped after all, %.1f s after the watchdog's mark", waited);
						return;
					}

					if (step == ps5::stop::overdue_step::close)
					{
						break;
					}

					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				}

				const std::string fatal = ps5::log::rpcs3_first_fatal();
				const std::string text = fmt::format("Stopping the emulator took too long: a thread did not stop in %u s after the game was closed%s%s; "
					"the title closes itself (the \"is too sleepy\" lines name the thread, the snapshot before them where it was)",
					seconds + ps5::stop::stop_wait_more_seconds, fatal.empty() ? "" : ", after the game's fatal error ", fatal.c_str());
				ps5::log::error("STOP", "%s", text.c_str());
				ps5::sessionlog::note_fatal(text);
				notify(fatal.empty() ? "PS5SX3: the game did not close in time, so PS5SX3 closed. Start it again from its tile"
					: "PS5SX3: the game stopped on an error and did not close in time, so PS5SX3 closed. Start it again from its tile");
				ps5::platform::exit_title(ps5::stop::stop_timeout_exit_status);
			}).detach();
		};

		// PS5SX3 TB12: the progress of a savestate being written (Emu/System.cpp calls this on the console for both kinds of save, when the file is
		// open): the renderer has stopped by then and the screen keeps its last picture ("Creating savestate. Please wait..."), so the console's
		// notifications say how far it is: at the start, every 10 s with the bytes written (as the desktop's dialog does), and at the end.
		// TB11.1's tester saw a frozen picture for 93 s, and closed the title in the second try.
		g_emu_callbacks.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>> closed, stx::shared_ptr<utils::serial> ar_ptr, stx::atomic_ptr<std::string>*, std::shared_ptr<void> init_mtx)
		{
			notify("RPCS3: saving the game's state, do not close RPCS3");
			ps5::log::info("SAVE", "the game's state is being written");

			std::thread([closed = std::move(closed), ar_ptr = std::move(ar_ptr), init_mtx = std::move(init_mtx)]()
			{
				const auto start = std::chrono::steady_clock::now();
				auto next_note = start + std::chrono::seconds(10);
				usz written = 0;

				// `closed` turns true once the emulator has stopped (the file closed and renamed, or removed). The serial is read only under
				// the mutex the emulator resets before it lets the file go (as the desktop's dialog does): writing, it holds the file's size.
				while (!*closed)
				{
					if (auto lock = static_cast<stx::init_mutex*>(init_mtx.get())->access())
					{
						if (ar_ptr->is_writing())
						{
							written = std::max<usz>(written, ar_ptr->get_size());
						}
					}

					const auto now = std::chrono::steady_clock::now();

					if (now >= next_note)
					{
						next_note = now + std::chrono::seconds(10);
						const double secs = std::chrono::duration<double>(now - start).count();
						notify(fmt::format("RPCS3: saving the game's state: %u MiB written (%.0f s)", written >> 20, secs));
						ps5::log::info("SAVE", "the game's state: %llu MiB written after %.1f s", static_cast<unsigned long long>(written >> 20), secs);
					}

					std::this_thread::sleep_for(std::chrono::milliseconds(250));
				}

				const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
				ps5::log::info("SAVE", "the emulator has stopped: %llu MiB of the game's state written in %.1f s (RPCS3.log: \"Saved savestate!\", or why not)",
					static_cast<unsigned long long>(written >> 20), secs);
			}).detach();
		};
		g_emu_callbacks.enable_disc_eject = [](bool) {};
		g_emu_callbacks.enable_disc_insert = [](bool) {};

		g_emu_callbacks.on_missing_fw = []()
		{
			ps5::log::error("FW", "the PS3 firmware is not installed: put your PS3UPDAT.PUP in %s/, and the next start installs it", ps5::paths::root().c_str());
			notify("RPCS3: the PS3 firmware is not installed");
		};

		g_emu_callbacks.handle_taskbar_progress = [](s32, s32) {};

		// The native dialogs' texts, in English (they were empty: buttons and lists without words)
		g_emu_callbacks.get_localized_string = [](localized_string_id id, const char* args) -> std::string { return localized_string(id, args); };
		g_emu_callbacks.get_localized_u32string = [](localized_string_id id, const char* args) -> std::u32string { return localized_u32string(id, args); };
		// PS5SX3 TB8: a setting's choice in the in-game menu's settings pages, as the configuration names it ("Adaptive", "Off"; it was
		// empty, and RPCS3's drop-down lists there showed blank boxes). The desktop frontend has words of its own for some of them.
		g_emu_callbacks.get_localized_setting = [](const cfg::_base* node, u32 index) -> std::string
		{
			if (node)
			{
				if (const std::vector<std::string> list = node->to_list(); index < list.size())
				{
#ifndef RPCS3_PS5_FSR4
					// PS5SX3 (2026-11-15): without the FSR 4 SDK in the build, "FSR 4" runs FSR 1 (VKPresent.cpp, select_upscaler): say so in the
					// list (it was the in-game menu's most picked upscaling, and did bilinear)
					if (node == &g_cfg.video.output_scaling && list[index] == "FidelityFX Super Resolution 4")
					{
						return "FidelityFX Super Resolution 4 (runs FSR 1 in this build)";
					}
#endif
					return list[index];
				}
			}

			return {};
		};

		g_emu_callbacks.get_photo_path = [](std::string_view title) -> std::string
		{
			const std::time_t now = std::time(nullptr);
			std::tm t{};
			::gmtime_r(&now, &t);

			std::string_view extension = ".png";

			if (const auto dot = title.find_last_of('.'); dot != umax)
			{
				extension = title.substr(dot);
				title = title.substr(0, dot);
			}

			const std::string path = vfs::get(fmt::format("/dev_hdd0/photo/%04d/%02d/%02d/%s %02d-%02d-%04d %02d-%02d-%02d",
				t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, vfs::escape(title, true),
				t.tm_mday, t.tm_mon + 1, t.tm_year + 1900, t.tm_hour, t.tm_min, t.tm_sec));

			std::string suffix(extension);

			for (u32 counter = 0; !Emu.IsStopped() && fs::is_file(path + suffix);)
			{
				suffix = fmt::format(" %d%s", ++counter, extension);
			}

			return path + suffix;
		};

		g_emu_callbacks.play_sound = [](const std::string&, std::optional<f32>) {};

		g_emu_callbacks.get_image_info = [](const std::string& filename, std::string& sub_type, s32& width, s32& height, s32& orientation) -> bool
		{
			sub_type.clear();
			width = height = orientation = 0;
			ps5::log::unsupported("UI", "reading image information (%s): the Qt image reader has no PS5 replacement yet", filename.c_str());
			return false;
		};

		g_emu_callbacks.get_scaled_image = [](const std::string& path, s32, s32, s32& width, s32& height, u8*, bool) -> bool
		{
			width = height = 0;
			ps5::log::unsupported("UI", "scaling an image (%s): the Qt image reader has no PS5 replacement yet", path.c_str());
			return false;
		};

		g_emu_callbacks.resolve_path = [](std::string_view path)
		{
			// Empty when the path does not exist, as the desktop frontend's QFileInfo::canonicalFilePath.
			return canonical(path);
		};

		g_emu_callbacks.resolve_path_may_not_exist = [](std::string_view path) -> std::string
		{
			std::string head(path);
			std::string tail;

			while (!head.empty())
			{
				if (std::string c = canonical(head); !c.empty())
				{
					return tail.empty() ? c : c + "/" + tail;
				}

				const usz slash = head.find_last_of('/');

				if (slash == umax)
				{
					break;
				}

				tail = head.substr(slash + 1) + (tail.empty() ? "" : "/" + tail);
				head.resize(slash);
			}

			return std::string(path);
		};

		g_emu_callbacks.get_font_dirs = []()
		{
			return std::vector<std::string>{ps5::paths::root() + "/fonts/", ps5::paths::executable_dir() + "fonts/"};
		};

		// A disc's own packages at its first start (Emulator::Load). PS5SX3 TB9: install_pkg's line says which package did not go in and why.
		// PS5SX3 TB15: the screen stays black all the while (nothing draws between the launcher and the game), so the console's notifications
		// say that the install runs, how far it is once a minute (install_pkg) and when it is done (ps5_install_writer.h, disc_install_notices).
		g_emu_callbacks.on_install_pkgs = [](const std::vector<std::string>& pkgs, bool from_optical_drive)
		{
			std::vector<u64> sizes;

			for (const std::string& pkg : pkgs)
			{
				fs::stat_t st{};
				sizes.push_back(fs::get_stat(pkg, st) && !st.is_directory ? st.size : 0);
			}

			const std::string label = Emu.GetTitleID().empty() ? std::string("the disc") : Emu.GetTitleID();
			ps5::install::disc_install_notices notices(label, std::move(sizes));
			ps5::log::info("PKG", "%s: the disc's own data goes in before the first start: %u package(s); the notification: %s", label.c_str(),
				static_cast<u32>(pkgs.size()), notices.start().c_str());
			ps5::platform::notify(notices.start());

			// What of the disc's extras stayed out because it did not install (below), and whether the disc has a game without them: an install disc
			// (High Velocity Bowling) is nothing but its packages.
			const bool own_game = fs::is_file(vfs::get("/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN"));
			usz left_out = 0;

			for (usz i = 0; i < pkgs.size(); i++)
			{
				// PS5SX3 TB25: an extra of the disc (PS3_EXTRA/Dnnn/DATA000.PKG: a demo, a trailer, a theme; never the game's own data, which is in
				// PS3_GAME/INSDIR and PKGDIR) that does not start like a package at all is left out, and the game starts, as RPCS3's own frontend
				// leaves out a package that is not valid at a disc's first start (pkg_install_dialog). TB24.1: God of War: Ascension images whose
				// PS3_EXTRA was not decrypted (or blanked) ended every start with "Not a PKG file!", then "Game install failed" (4 reports). One that
				// does not read still ends the start (install_pkg).
				const std::string& pkg = pkgs[i];
				const bool extra = pkg.ends_with("/DATA000.PKG") && fs::get_parent_dir(pkg, 2).ends_with("/PS3_EXTRA");

				if (extra)
				{
					fs::file f(pkg);
					unsigned char magic[4]{};

					if (f && f.read(magic, sizeof(magic)) == sizeof(magic) && std::memcmp(magic, "\x7FPKG", sizeof(magic)) != 0)
					{
						ps5::log::warning("PKG", "%s: left out: it does not start like a package (%02x %02x %02x %02x), and an extra of the disc is not "
							"the game's own data (the image's PS3_EXTRA was not decrypted, or is damaged)", pkg.c_str(), magic[0], magic[1], magic[2], magic[3]);
						continue;
					}
				}

				const ps5::install::disc_install_notices::scope part(notices, i);

				if (!rpcs3::utils::install_pkg(pkg, from_optical_drive))
				{
					// (AI-assisted) An extra that reads as a package of another title (a demo, a theme) and does not install stays out as well, and the
					// game starts: on a PC the player unticks it in the installer's window, here every start ended with it for good. Minecraft (BLES01976)
					// had all of its data in, and the 2 KB "INSTALLER" of a PC tool next to it, whose files lie outside any game's folder, was refused at
					// each start (5 reports, 3 consoles); God of War: Ascension did not start for want of room for other games' demos (10.5 GB). The
					// title's own update or DLC still ends the start: without it the player would miss something and not know why.
					if (extra && own_game)
					{
						if (const ps5::pkg::info about = ps5::pkg::read_info(pkg); about.valid && about.title_id != Emu.GetTitleID())
						{
							ps5::log::warning("PKG", "%s: left out: it did not install (the lines above say why), and %s '%s' \"%s\" is not part of %s: the "
								"game starts without it", pkg.c_str(), about.kind.c_str(), about.title_id.c_str(), about.title.c_str(), label.c_str());
							ps5::pkg::empty_partials([]() { return false; }); // what it had written goes now: the room is for the next one and the game
							left_out++;
							continue;
						}
					}

					return false;
				}
			}

			ps5::log::info("PKG", "%s: the disc's own data is in after %.0f s", label.c_str(), notices.seconds());
			ps5::platform::notify(notices.done());

			if (left_out)
			{
				ps5::platform::notify(fmt::format("RPCS3: %s: %u extra(s) of the disc (demos, themes) could not be installed. The game starts without them", label,
					static_cast<u32>(left_out)));
			}

			return true;
		};

		g_emu_callbacks.add_breakpoint = [](u32) {};
		g_emu_callbacks.display_sleep_control_supported = []() { return false; };
		g_emu_callbacks.enable_display_sleep = [](bool) {};
		g_emu_callbacks.check_microphone_permissions = []() {};
		g_emu_callbacks.make_video_source = []() -> std::unique_ptr<video_source> { return std::make_unique<ps5_null_video_source>(); };
		g_emu_callbacks.enable_gamemode = [](bool) {};

		g_emu_callbacks.get_database_config = [](const std::string&) -> std::string
		{
			// The configuration database is fetched over the network, which the PS5 build keeps off here: PS5SX3 TB21's System Update > Download
			// patches and settings fetches it when the person asks and files it as game_configs_wiki (ps5/platform/ps5_rpcs3_db_fetch.h).
			return {};
		};
	}
}
