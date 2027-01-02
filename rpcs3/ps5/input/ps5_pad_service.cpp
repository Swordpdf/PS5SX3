// RPCS3-PS5: the console's controllers, opened once and shared (see ps5_pad_service.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/input/ps5_pad_service.h"
#include "ps5/input/ps5_pad_flow.h"
#include "ps5/input/ps5_pad_vibration.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "Utilities/File.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include <dlfcn.h>
#include <sys/stat.h>

extern "C" {
int sceKernelDlsym(int handle, const char* symbol, void** addrp);
int sceKernelLoadStartModule(const char* path, size_t args, const void* argp, uint32_t flags, void* opt, int* res);
int sceKernelGetModuleList(int* handles, size_t count, size_t* actual);
int sceKernelGetModuleInfo(int handle, void* info);
}

namespace ps5::input
{
	namespace
	{
		constexpr int32_t sce_ok = 0;
		constexpr double standard_gravity = 9.80665;

		// TB15.3: scePadSetVibrationMode(handle, mode), 1 advanced (the DualSense's haptics), 2 compatible (the two motors). scePadOpen
		// leaves a DualSense in the advanced mode, where scePadSetVibration answers 0 and nothing moves: no game ever vibrated (a TB15.2
		// tester's report; the same cause and fix in three other PS5 homebrew projects). Looked up by name at run time (dlsym in
		// libScePad, NID W2G-yoyMF5U) rather than imported, so that a firmware without it still starts the title: then this is null and
		// the pads stay as scePadOpen left them.
		// PS5SX3 TB19: dlopen("libScePad.sprx") never worked on the console (every boot.log: "libScePad could not be opened by name"), so
		// the mode was never set and no game vibrated. The call is now looked up in the libScePad the title already has, from the module
		// list (ps5_pad_vibration.h), by name, then by NID; dlopen stays the last way.
		// PS5SX3 TB19.3: no module named libScePad was in TB19.2's list on any console (185 reports), while a tester's payload saw
		// libScePad.sprx loaded in PS5SX3's process with scePadSetVibrationMode in it. The call is now IMPORTED like scePadOpen and
		// scePadSetVibration (ps5_pad_sce.h; the SDK's libScePad stub has it, NID W2G-yoyMF5U), so the loader resolves it at the start,
		// as in the other PS5 ports that fixed their rumble the same way. The run-time search (ps5_pad_vibration.h: the module named
		// libScePad with any extension, the module that exports scePadSetVibration, every module, sceKernelLoadStartModule, dlopen) is
		// kept for a diagnosis only, with <root>/flags/vibelookup: it logs the module list and every way's answer, and what it finds
		// is used (the import otherwise).
		constexpr int32_t vibration_mode_compatible = 2;
		using set_vibration_mode_fn = int32_t (*)(int32_t handle, int32_t mode);

		struct kernel_module_info // SceKernelModuleInfo, as ps5_usb_pad.cpp reads it
		{
			uint64_t size;
			char name[256];
			uint8_t rest[0x160 - 8 - 256];
		};
		static_assert(sizeof(kernel_module_info) == 0x160);

		set_vibration_mode_fn set_vibration_mode()
		{
			static const set_vibration_mode_fn fn = []() -> set_vibration_mode_fn
			{
				const std::string& root = ps5::paths::root();

				if (!fs::is_file(root + "/flags/vibelookup") && !fs::is_file(root + "/flags/vibelookup.txt"))
				{
					log::info("PAD", "scePadSetVibrationMode: imported from libScePad (NID W2G-yoyMF5U): the pads' vibration is set to the two "
						"motors (compatible mode) at each open");
					return &scePadSetVibrationMode;
				}

				vibration_mode_lookup lookup;

				lookup.modules = [](int& rc)
				{
					std::vector<std::pair<int, std::string>> out;
					static int handles[1024] = {};
					size_t count = 0;
					rc = sceKernelGetModuleList(handles, sizeof(handles) / sizeof(handles[0]), &count);

					if (rc != 0)
					{
						return out;
					}

					for (size_t i = 0; i < count && i < sizeof(handles) / sizeof(handles[0]); i++)
					{
						kernel_module_info mi = {};
						mi.size = sizeof(mi);
						std::string name;

						if (const int info = sceKernelGetModuleInfo(handles[i], &mi); info == 0)
						{
							mi.name[sizeof(mi.name) - 1] = 0;
							name = mi.name;
						}
						else
						{
							name = "(no info: " + pad_hex(info) + ")"; // PS5SX3 TB19.3: TB19.2's reports never named one module
						}

						out.emplace_back(handles[i], std::move(name));
					}

					return out;
				};

				lookup.dlsym = [](int handle, const char* symbol) -> void*
				{
					void* a = nullptr;
					return sceKernelDlsym(handle, symbol, &a) == 0 ? a : nullptr;
				};

				lookup.load_start = [](const std::string& path) -> int
				{
					int res = 0;
					return sceKernelLoadStartModule(path.c_str(), 0, nullptr, 0, nullptr, &res);
				};

				lookup.by_dlopen = []() -> void*
				{
					// PS5SX3 TB19.3: the global search first (the way the title's own imports are found), then dlopen as TB15.3 did
					if (void* fn = dlsym(RTLD_DEFAULT, "scePadSetVibrationMode"))
					{
						return fn;
					}

					void* lib = dlopen("libScePad.sprx", RTLD_NOW | RTLD_GLOBAL);

					if (!lib)
					{
						lib = dlopen("/system/common/lib/libScePad.sprx", RTLD_NOW | RTLD_GLOBAL);
					}

					return lib ? dlsym(lib, "scePadSetVibrationMode") : nullptr;
				};

				const vibration_mode_found found = find_set_vibration_mode(lookup);

				// PS5SX3 TB19.3: the process's modules, once, and every way tried (what the module is called on the console), in pieces a
				// log line holds (ps5_log.cpp: 1536 characters)
				const auto log_long = [](const char* what, const std::string& text)
				{
					for (const std::string& piece : split_for_log(text, 1200))
					{
						log::info("PAD", "vibration mode lookup: %s %s", what, piece.c_str());
					}
				};

				log_long("the process's", found.modules);

				if (!found.tried.empty())
				{
					log_long("tried:", found.tried);
				}

				if (found.fn)
				{
					log::info("PAD", "scePadSetVibrationMode: the run-time search found it (%s): used instead of the imported one", found.how.c_str());
				}
				else
				{
					log::info("PAD", "scePadSetVibrationMode: the run-time search: %s", found.how.c_str());
				}

				if (!found.fn)
				{
					log::info("PAD", "scePadSetVibrationMode: the search found nothing (flag vibelookup): the imported one is used");
					return &scePadSetVibrationMode;
				}

				return reinterpret_cast<set_vibration_mode_fn>(found.fn);
			}();

			return fn;
		}

		// The pad script, <root>/pad-script.txt: a controller that plays by itself on slot 0, for runs nobody holds a pad in. Each
		// line is "<start seconds> <milliseconds held> <what>...", the time counted from the first read of the pads (a game's boot,
		// with boot.txt). What: button names (cross circle square triangle up down left right l1 r1 l2 r2 l3 r3 options touch),
		// touch2 (two fingers resting on the touch pad, the port's savestate gesture), and lx= ly= rx= ry= (sticks, 0 to 255) l2= r2=
		// (triggers). Lines that overlap add up; '#' starts a comment. Read once; what the real pad does is kept and added to.
		struct script_step
		{
			double start_s = 0;
			double end_s = 0;
			uint32_t buttons = 0;
			int lx = -1, ly = -1, rx = -1, ry = -1, l2 = -1, r2 = -1;
			bool two_fingers = false;
		};

		constexpr std::pair<const char*, uint32_t> button_names[] = {
			{"cross", sce_pad_button::cross}, {"circle", sce_pad_button::circle}, {"square", sce_pad_button::square},
			{"triangle", sce_pad_button::triangle}, {"up", sce_pad_button::up}, {"down", sce_pad_button::down},
			{"left", sce_pad_button::left}, {"right", sce_pad_button::right}, {"l1", sce_pad_button::l1}, {"r1", sce_pad_button::r1},
			{"l2", sce_pad_button::l2}, {"r2", sce_pad_button::r2}, {"l3", sce_pad_button::l3}, {"r3", sce_pad_button::r3},
			{"options", sce_pad_button::options}, {"touch", sce_pad_button::touch_pad}};

		uint32_t button_bit(const std::string& name)
		{
			for (const auto& [n, bit] : button_names)
			{
				if (name == n)
				{
					return bit;
				}
			}

			return 0;
		}

		using script_steps = std::vector<script_step>;

		// Reads pad-script.txt; a file that is not there gives no steps. On the script watcher's thread only (file_watcher, ps5_pad_flow.h).
		std::shared_ptr<const script_steps> load_script(const std::string& path)
		{
			auto steps = std::make_shared<script_steps>();
			std::FILE* f = std::fopen(path.c_str(), "r");

			if (!f)
			{
				return steps;
			}

			char line[512];

			while (std::fgets(line, sizeof(line), f))
			{
				std::string text(line);
				text = text.substr(0, text.find('#'));
				std::istringstream words(text);
				script_step step;
				double held_ms = 0;

				if (!(words >> step.start_s >> held_ms))
				{
					continue;
				}

				step.end_s = step.start_s + held_ms / 1000.0;

				for (std::string w; words >> w;)
				{
					const auto eq = w.find('=');

					if (eq != std::string::npos)
					{
						const std::string key = w.substr(0, eq);
						const int value = std::clamp(std::atoi(w.c_str() + eq + 1), 0, 255);
						int* target = key == "lx" ? &step.lx : key == "ly" ? &step.ly : key == "rx" ? &step.rx : key == "ry" ? &step.ry : key == "l2" ? &step.l2 : key == "r2" ? &step.r2 : nullptr;

						if (target)
						{
							*target = value;
						}
					}
					else if (w == "touch2")
					{
						step.two_fingers = true; // resting on the pad, not pressing it down (the savestate's gesture asks for that)
					}
					else if (const uint32_t bit = button_bit(w))
					{
						step.buttons |= bit;
					}
					else
					{
						log::warning("PAD", "pad-script.txt: '%s' is not a button or a stick", w.c_str());
					}
				}

				steps->push_back(step);
			}

			std::fclose(f);
			log::info("PAD", "pad script: %zu step(s) from %s (slot 0 plays by itself)", steps->size(), path.c_str());
			return steps;
		}

		// PS5SX3 TB13.1: the file is looked at every 2 s by a thread of its own (file_watcher, ps5_pad_flow.h), never by the pad thread:
		// fs::get_stat() there wrote out the game's buffered file writes first and held the pad for up to ~1 s once the title's writes had
		// turned slow. A plain stat() here as well: the watcher has no business writing the game's files either. A new file (over FTP)
		// replaces the steps, its times counted from when the pad thread first sees it.
		struct pad_script
		{
			file_watcher<script_steps>* watcher = nullptr; // never deleted: its thread lives as long as the title
			std::shared_ptr<const script_steps> steps;
			std::uint64_t generation = 0;
			unsigned long long origin_ms = 0;
		};

		pad_script& script()
		{
			static pad_script s;
			return s;
		}

		file_watcher<script_steps>* start_script_watcher()
		{
			const std::string path = fs::get_config_dir() + "pad-script.txt";

			return new file_watcher<script_steps>([path, loaded = false, mtime = static_cast<long long>(0)]() mutable -> std::shared_ptr<const script_steps>
			{
				struct ::stat st{};
				const bool there = ::stat(path.c_str(), &st) == 0;
				const long long now_mtime = there ? static_cast<long long>(st.st_mtime) : 0;

				if (loaded && (!there || now_mtime == mtime))
				{
					return nullptr; // unchanged (a file taken away keeps the steps, as before)
				}

				loaded = true;
				mtime = now_mtime;
				return load_script(path);
			}, std::chrono::milliseconds(2000));
		}

		// Adds the script's steps that are on now to slot 0's sample. Never touches a file (the watcher above does).
		void apply_script(pad_sample& out)
		{
			pad_script& s = script();
			const unsigned long long now_ms = log::uptime_ms();

			if (!s.watcher)
			{
				s.watcher = start_script_watcher();
			}

			std::uint64_t generation = 0;
			std::shared_ptr<const script_steps> steps = s.watcher->current(&generation);

			if (generation != s.generation)
			{
				if (s.generation)
				{
					s.origin_ms = now_ms; // a new file: its times count from now
				}

				s.generation = generation;
				s.steps = std::move(steps);
			}

			if (!s.steps || s.steps->empty())
			{
				return;
			}

			if (!s.origin_ms)
			{
				s.origin_ms = now_ms;
			}

			const double t = static_cast<double>(now_ms - s.origin_ms) / 1000.0;

			if (!out.valid)
			{
				// No pad in hand: the script is the pad.
				std::memset(&out.data, 0, sizeof(out.data));
				out.data.left_stick_x = out.data.left_stick_y = out.data.right_stick_x = out.data.right_stick_y = 128;
				out.data.acceleration[1] = 1.0f;
				out.data.orientation[3] = 1.0f;
			}

			out.user = out.open = out.connected = out.valid = true;
			out.data.connected = 1;
			sce_pad_data& d = out.data;

			for (const script_step& step : *s.steps)
			{
				if (t < step.start_s || t >= step.end_s)
				{
					continue;
				}

				d.buttons |= step.buttons;
				if (step.lx >= 0) d.left_stick_x = static_cast<uint8_t>(step.lx);
				if (step.ly >= 0) d.left_stick_y = static_cast<uint8_t>(step.ly);
				if (step.rx >= 0) d.right_stick_x = static_cast<uint8_t>(step.rx);
				if (step.ry >= 0) d.right_stick_y = static_cast<uint8_t>(step.ry);
				if (step.l2 >= 0) d.l2 = static_cast<uint8_t>(step.l2);
				if (step.r2 >= 0) d.r2 = static_cast<uint8_t>(step.r2);

				if (step.two_fingers)
				{
					d.touch_count = 2;
					d.touch[0] = {640, 540, 1, {}};
					d.touch[1] = {1280, 540, 2, {}};
				}
			}
		}

		// The pad recorder: what a person does with slot 0's real pad goes to <root>/logs/pad-record.txt in pad-script.txt's format, so
		// a way through a game's menus played once by hand can be played again by itself (copy the file to <root>/pad-script.txt). A
		// button is written when it is let go, with when it went down and how long it was held; a stick or a trigger when it leaves one
		// of five positions (0, 64, 128, 192, 255), as the position it held. Times count from the first read of the pads.
		//
		// PS5SX3 TB12: the lines go to a writer thread (ps5_pad_flow.h). TB7 to TB11.1 opened, wrote and flushed the file here, on the pad
		// thread, and a write in the title's folder can take ~1 s: the game kept the state from before every release and stick step.
		struct pad_recorder
		{
			static constexpr const char* axis_names[6] = {"lx", "ly", "rx", "ry", "l2", "r2"};
			static constexpr int axis_rest[6] = {128, 128, 128, 128, 0, 0};

			record_writer* writer = nullptr; // never deleted: its thread lives as long as the title
			bool tried = false;
			unsigned long long origin_ms = 0;
			uint32_t buttons = 0;
			unsigned long long button_since[std::size(button_names)]{};
			int axis[6] = {128, 128, 128, 128, 0, 0};
			unsigned long long axis_since[6]{};

			static int quantize(int v)
			{
				return std::min(255, (v + 32) / 64 * 64);
			}

			void write(unsigned long long since_ms, unsigned long long now_ms, const std::string& what)
			{
				if (!writer)
				{
					return;
				}

				char line[160];
				std::snprintf(line, sizeof(line), "%.2f %llu %s\n", static_cast<double>(since_ms - origin_ms) / 1000.0, now_ms - since_ms, what.c_str());
				writer->post(line);
			}

			void record(const pad_sample& sample)
			{
				if (!sample.valid || !sample.connected)
				{
					return;
				}

				const unsigned long long now_ms = log::uptime_ms();

				if (!tried)
				{
					tried = true;
					origin_ms = now_ms;
					const std::string path = fs::get_config_dir() + "logs/pad-record.txt";

					// The file is opened, written and flushed on the writer thread only.
					writer = new record_writer([path, file = static_cast<std::FILE*>(nullptr), failed = false](const std::string& chunk) mutable
					{
						if (!file && !failed)
						{
							file = std::fopen(path.c_str(), "w");
							failed = !file;

							if (failed)
							{
								log::warning("PAD", "pad recorder: %s could not be opened", path.c_str());
							}
						}

						if (file)
						{
							std::fwrite(chunk.data(), 1, chunk.size(), file);
							std::fflush(file);
						}
					});

					writer->post("# what slot 0's pad did, in pad-script.txt's format (times from the first read of the pads)\n");
					log::info("PAD", "pad recorder: %s (written on a thread of its own)", path.c_str());
				}

				const sce_pad_data& d = sample.data;
				const uint32_t now_buttons = d.buttons & ~sce_pad_button::intercepted;

				for (usz i = 0; i < std::size(button_names); i++)
				{
					const uint32_t bit = button_names[i].second;

					if ((now_buttons & bit) && !(buttons & bit))
					{
						button_since[i] = now_ms;
					}
					else if (!(now_buttons & bit) && (buttons & bit))
					{
						write(button_since[i], now_ms, button_names[i].first);
					}
				}

				buttons = now_buttons;

				const int values[6] = {d.left_stick_x, d.left_stick_y, d.right_stick_x, d.right_stick_y, d.l2, d.r2};

				for (usz i = 0; i < 6; i++)
				{
					const int q = quantize(values[i]);

					if (q != axis[i])
					{
						if (axis[i] != axis_rest[i])
						{
							write(axis_since[i], now_ms, std::string(axis_names[i]) + "=" + std::to_string(axis[i]));
						}

						axis[i] = q;
						axis_since[i] = now_ms;
					}
				}
			}
		};

		pad_recorder& recorder()
		{
			static pad_recorder r;
			return r;
		}

		// PS5SX3 TB12: the [PAD] line every 10 s (ps5_pad_flow.h): slot 0's reads, the game's reads of port 0, the state's age.
		struct flow_state
		{
			std::mutex mutex;
			flow_window window;
			unsigned long long window_start_ms = 0;
			std::atomic<unsigned long long> applied_read_ms{0}; // the read time of the state RPCS3's pad 0 holds
		};

		flow_state& flow()
		{
			static flow_state f;
			return f;
		}

		// From the pad thread (slot 0's read; the script's lock is held, so recorder() is this thread's).
		void flow_note_read(unsigned long long now_ms, bool system_menu)
		{
			flow_state& f = flow();
			flow_window done;
			unsigned long long window_ms = 0;

			{
				std::lock_guard lock(f.mutex);
				f.window.add_read(now_ms, system_menu);

				if (!f.window_start_ms)
				{
					f.window_start_ms = now_ms;
					return;
				}

				if (now_ms - f.window_start_ms < 10000)
				{
					return;
				}

				done = f.window;
				window_ms = now_ms - f.window_start_ms;
				f.window = done.next();
				f.window_start_ms = now_ms;
			}

			record_writer* const writer = recorder().writer;
			const unsigned long long max_queue = writer ? writer->take_max_pending_lines() : 0;
			const unsigned long long dropped = writer ? writer->dropped() : 0;
			log::info("PAD", "input, %.1f s: %llu pad samples read (slot 0), longest gap between reads %llu ms; %llu states delivered to the game (port 0), "
				"their age %.1f ms on average (from the console read), most %llu ms; pad recorder queue most %llu line(s), %llu dropped; "
				"the console's own menu had the controller in %llu of the reads",
				static_cast<double>(window_ms) / 1000.0, static_cast<unsigned long long>(done.reads), static_cast<unsigned long long>(done.read_gap_max_ms),
				static_cast<unsigned long long>(done.delivered), done.age_avg_ms(), static_cast<unsigned long long>(done.age_max_ms), max_queue, dropped,
				static_cast<unsigned long long>(done.menu_reads));
		}

		// How many samples decide the acceleration's unit, and where the line between G and m/s^2 is: a pad at rest
		// reads about 1 in G and about 9.8 in m/s^2.
		constexpr unsigned unit_samples_needed = 16;
		constexpr double unit_threshold = 3.0;

		bool finite3(const float (&v)[3])
		{
			return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
		}
	}

	pad_service& pad_service::get()
	{
		static pad_service service;
		return service;
	}

	bool pad_service::started() const
	{
		std::lock_guard lock(m_mutex);
		return m_started;
	}

	int32_t pad_service::user_id(int slot) const
	{
		std::lock_guard lock(m_mutex);
		return slot >= 0 && slot < max_pads ? m_slots[static_cast<size_t>(slot)].user_id : -1;
	}

	int32_t pad_service::handle(int slot) const
	{
		std::lock_guard lock(m_mutex);
		return slot >= 0 && slot < max_pads ? m_slots[static_cast<size_t>(slot)].handle : -1;
	}

	bool pad_service::start()
	{
		std::lock_guard lock(m_mutex);

		if (m_tried)
		{
			return m_started;
		}

		m_tried = true;

		// A title that has not started the user service gets no users. A second start of it (the shelf's, say) answers
		// with an error that only says so.
		const int32_t users = sceUserServiceInitialize(nullptr);

		if (users != sce_ok)
		{
			log::info("PAD", "sceUserServiceInitialize: 0x%08x (an error that says it is up already is fine)", static_cast<unsigned>(users));
		}

		const int32_t init = scePadInit();

		if (init != sce_ok)
		{
			log::error("PAD", "scePadInit failed: 0x%08x: no controllers", static_cast<unsigned>(init));
			return false;
		}

		m_started = true;
		refresh_users_locked(true);
		return true;
	}

	void pad_service::refresh_users(bool force)
	{
		std::lock_guard lock(m_mutex);

		if (m_started)
		{
			refresh_users_locked(force);
		}
	}

	void pad_service::refresh_users_locked(bool force)
	{
		const unsigned long long now = log::uptime_ms();

		if (!force && now < m_next_refresh_ms)
		{
			return;
		}

		m_next_refresh_ms = now + 1000;

		int32_t initial = -1;
		const int32_t initial_rc = sceUserServiceGetInitialUser(&initial);

		if (initial_rc != sce_ok)
		{
			initial = -1;
		}

		sce_user_service_login_user_id_list list{};

		for (int32_t& id : list.user_id)
		{
			id = -1;
		}

		const int32_t list_rc = sceUserServiceGetLoginUserIdList(&list);

		// Slot 0 is the user that started the title; the others follow in the console's order.
		std::array<int32_t, max_pads> users;
		users.fill(-1);
		size_t count = 0;

		if (initial >= 0)
		{
			users[count++] = initial;
		}

		if (list_rc == sce_ok)
		{
			for (const int32_t id : list.user_id)
			{
				if (id >= 0 && id != initial && count < users.size())
				{
					users[count++] = id;
				}
			}
		}

		if (force || m_initial_user != initial)
		{
			log::info("PAD", "users: initial %d (rc 0x%08x), login list %d %d %d %d (rc 0x%08x)", static_cast<int>(initial),
				static_cast<unsigned>(initial_rc), static_cast<int>(list.user_id[0]), static_cast<int>(list.user_id[1]),
				static_cast<int>(list.user_id[2]), static_cast<int>(list.user_id[3]), static_cast<unsigned>(list_rc));
			m_initial_user = initial;
		}

		for (int slot = 0; slot < max_pads; slot++)
		{
			slot_state& s = m_slots[static_cast<size_t>(slot)];
			const int32_t user = users[static_cast<size_t>(slot)];

			if (s.user_id != user)
			{
				log::info("PAD", "slot %d: user %d -> %d", slot, static_cast<int>(s.user_id), static_cast<int>(user));
				close_locked(slot);
				s = slot_state{};
				s.user_id = user;
			}

			if (s.user_id >= 0 && s.handle < 0)
			{
				open_locked(slot);
			}
		}
	}

	void pad_service::open_locked(int slot)
	{
		slot_state& s = m_slots[static_cast<size_t>(slot)];
		const unsigned long long now = log::uptime_ms();

		if (s.user_id < 0 || s.handle >= 0 || now < s.next_open_ms)
		{
			return;
		}

		const int32_t handle = scePadOpen(s.user_id, 0, 0, nullptr);

		if (handle < 0)
		{
			s.open_failures++;
			s.next_open_ms = now + (s.open_failures < 5 ? 1000 : 10000);

			if (s.open_failures <= 3 || s.open_failures % 30 == 0)
			{
				log::warning("PAD", "slot %d: scePadOpen(user %d) failed: 0x%08x (attempt %u)", slot, static_cast<int>(s.user_id),
					static_cast<unsigned>(handle), s.open_failures);
			}

			return;
		}

		s.handle = handle;
		s.open_failures = 0;
		log::info("PAD", "slot %d: user %d, pad handle %d", slot, static_cast<int>(s.user_id), static_cast<int>(handle));

		// The motion sensors are on for the pad's user; asking says so explicitly.
		const int32_t motion = scePadSetMotionSensorState(handle, true);
		s.motion_on = motion == sce_ok;

		if (motion != sce_ok)
		{
			log::info("PAD", "slot %d: scePadSetMotionSensorState: 0x%08x (motion data may stay off)", slot, static_cast<unsigned>(motion));
		}

		// TB15.3: the two motors, at every open (a new handle, after a reconnect too, starts in the advanced mode again). Logged the first
		// time for the slot and whenever the answer changes.
		if (const set_vibration_mode_fn set_mode = set_vibration_mode())
		{
			const int32_t mode = set_mode(handle, vibration_mode_compatible);

			if (s.vibration_mode_logged != static_cast<int64_t>(static_cast<uint32_t>(mode)))
			{
				s.vibration_mode_logged = static_cast<uint32_t>(mode);
				log::info("PAD", "slot %d: scePadSetVibrationMode(handle %d, 2 compatible): 0x%08x%s", slot, static_cast<int>(handle),
					static_cast<unsigned>(mode), mode == sce_ok ? "" : " (vibration may not work on this pad)");
			}
		}

		// The new handle has had no motor command yet
		s.vibration_known = false;
	}

	void pad_service::close_locked(int slot)
	{
		slot_state& s = m_slots[static_cast<size_t>(slot)];

		if (s.handle >= 0)
		{
			scePadClose(s.handle);
			log::info("PAD", "slot %d: pad closed", slot);
			s.handle = -1;
		}
	}

	pad_sample pad_service::read(int slot)
	{
		pad_sample out = read_console(slot);

		if (slot == 0)
		{
			static std::mutex script_mutex;
			std::lock_guard lock(script_mutex);
			recorder().record(out); // the real pad, before the script adds to it (never waits for the file: ps5_pad_flow.h)
			apply_script(out);

			if (out.valid)
			{
				if (!out.read_ms)
				{
					out.read_ms = log::uptime_ms(); // the script's pad, no console read
				}

				flow_note_read(out.read_ms, out.system_menu);
			}
		}

		return out;
	}

	void pad_service::note_applied(int slot, unsigned long long read_ms)
	{
		if (slot == 0)
		{
			flow().applied_read_ms.store(read_ms, std::memory_order_relaxed);
		}
	}

	void pad_service::note_delivered(int port)
	{
		if (port != 0)
		{
			return;
		}

		flow_state& f = flow();
		const unsigned long long read_ms = f.applied_read_ms.load(std::memory_order_relaxed);
		const unsigned long long now_ms = log::uptime_ms();
		std::lock_guard lock(f.mutex);
		f.window.add_delivery(now_ms, read_ms);
	}

	pad_sample pad_service::read_console(int slot)
	{
		pad_sample out;

		if (slot < 0 || slot >= max_pads)
		{
			return out;
		}

		std::lock_guard lock(m_mutex);

		if (!m_started)
		{
			return out;
		}

		refresh_users_locked(false);

		slot_state& s = m_slots[static_cast<size_t>(slot)];
		out.user = s.user_id >= 0;

		if (s.handle < 0)
		{
			open_locked(slot);
		}

		if (s.handle < 0)
		{
			return out;
		}

		out.open = true;

		// Zeroed first: the console's state is longer than the fields used, and a short answer must not leave old values.
		std::memset(&out.data, 0, sizeof(out.data));
		const int32_t rc = scePadReadState(s.handle, &out.data);

		if (rc != sce_ok)
		{
			static unsigned failures = 0;

			if (failures++ < 5)
			{
				log::warning("PAD", "slot %d: scePadReadState failed: 0x%08x", slot, static_cast<unsigned>(rc));
			}

			return out;
		}

		out.valid = true;
		out.read_ms = log::uptime_ms();
		sce_pad_data& d = out.data;

		if (!finite3(d.acceleration))
		{
			d.acceleration[0] = d.acceleration[1] = d.acceleration[2] = 0.0f;
		}

		if (!finite3(d.angular_velocity))
		{
			d.angular_velocity[0] = d.angular_velocity[1] = d.angular_velocity[2] = 0.0f;
		}

		const bool intercepted = (d.buttons & sce_pad_button::intercepted) != 0;
		out.connected = d.connected != 0;

		// The unit of the acceleration: G, or m/s^2, from the first samples of a connected pad.
		if (out.connected && !s.unit_decided)
		{
			const double a = std::sqrt(static_cast<double>(d.acceleration[0]) * d.acceleration[0] +
				static_cast<double>(d.acceleration[1]) * d.acceleration[1] + static_cast<double>(d.acceleration[2]) * d.acceleration[2]);

			if (a > 0.2)
			{
				s.unit_sum += a;

				if (++s.unit_samples >= unit_samples_needed)
				{
					const double mean = s.unit_sum / s.unit_samples;
					s.accel_in_ms2 = mean > unit_threshold;
					s.unit_decided = true;
					log::info("PAD", "slot %d: acceleration reads %.3f at rest: taken as %s", slot, mean, s.accel_in_ms2 ? "m/s^2" : "G");
				}
			}
		}

		if (s.accel_in_ms2)
		{
			for (float& v : d.acceleration)
			{
				v = static_cast<float>(v / standard_gravity);
			}
		}

		// While the console's own menu has the pad, the game sees a pad that is still there and untouched.
		out.system_menu = intercepted;

		if (intercepted)
		{
			d.buttons = 0;
			d.left_stick_x = d.left_stick_y = d.right_stick_x = d.right_stick_y = 128;
			d.l2 = d.r2 = 0;
			d.touch_count = 0;
		}

		if (out.connected != s.connected || (out.connected && !s.logged_first))
		{
			s.connected = out.connected;
			log::info("PAD", "slot %d: controller %s", slot, out.connected ? "connected" : "not connected");

			if (out.connected && !s.logged_first)
			{
				// The first state, to check the layout against a real pad: the buttons, the sticks, the sensors.
				s.logged_first = true;
				log::info("PAD", "slot %d first state: buttons 0x%08x, L(%u,%u) R(%u,%u), L2 %u R2 %u, touch %u, connected %u, "
					"accel(%.3f %.3f %.3f), gyro(%.3f %.3f %.3f), orientation(%.3f %.3f %.3f %.3f), time %u",
					slot, static_cast<unsigned>(d.buttons), static_cast<unsigned>(d.left_stick_x), static_cast<unsigned>(d.left_stick_y),
					static_cast<unsigned>(d.right_stick_x), static_cast<unsigned>(d.right_stick_y), static_cast<unsigned>(d.l2),
					static_cast<unsigned>(d.r2), static_cast<unsigned>(d.touch_count), static_cast<unsigned>(d.connected),
					static_cast<double>(d.acceleration[0]), static_cast<double>(d.acceleration[1]), static_cast<double>(d.acceleration[2]),
					static_cast<double>(d.angular_velocity[0]), static_cast<double>(d.angular_velocity[1]),
					static_cast<double>(d.angular_velocity[2]), static_cast<double>(d.orientation[0]), static_cast<double>(d.orientation[1]),
					static_cast<double>(d.orientation[2]), static_cast<double>(d.orientation[3]), static_cast<unsigned>(d.timestamp_lo));
			}
		}

		return out;
	}

	void pad_service::vibrate(int slot, uint8_t large, uint8_t small, bool force)
	{
		if (slot < 0 || slot >= max_pads)
		{
			return;
		}

		std::lock_guard lock(m_mutex);
		slot_state& s = m_slots[static_cast<size_t>(slot)];

		if (!m_started || s.handle < 0)
		{
			return;
		}

		if (!force && s.vibration_known && s.large == large && s.small == small)
		{
			return;
		}

		const sce_pad_vibration_param param{large, small};
		const int32_t rc = scePadSetVibration(s.handle, &param);

		if (rc == sce_ok)
		{
			s.large = large;
			s.small = small;
			s.vibration_known = true;

			// TB15.3: the first motor command the pad took (one that moves a motor), once per slot, so a report shows that rumble reached it
			if (!s.logged_first_vibration && (large || small))
			{
				s.logged_first_vibration = true;
				log::info("PAD", "slot %d: first vibration sent: scePadSetVibration(large %u, small %u) = 0", slot, static_cast<unsigned>(large),
					static_cast<unsigned>(small));
			}
		}
		else
		{
			static unsigned failures = 0;

			if (failures++ < 5)
			{
				log::warning("PAD", "slot %d: scePadSetVibration(%u, %u) failed: 0x%08x", slot, static_cast<unsigned>(large),
					static_cast<unsigned>(small), static_cast<unsigned>(rc));
			}
		}
	}

	void pad_service::light_bar(int slot, uint8_t r, uint8_t g, uint8_t b)
	{
		if (slot < 0 || slot >= max_pads)
		{
			return;
		}

		std::lock_guard lock(m_mutex);
		slot_state& s = m_slots[static_cast<size_t>(slot)];

		if (!m_started || s.handle < 0)
		{
			return;
		}

		const sce_pad_light_bar_param param{r, g, b, 0};
		const int32_t rc = scePadSetLightBar(s.handle, &param);

		if (rc != sce_ok)
		{
			static unsigned failures = 0;

			if (failures++ < 5)
			{
				log::warning("PAD", "slot %d: scePadSetLightBar failed: 0x%08x", slot, static_cast<unsigned>(rc));
			}
		}
	}

	void pad_service::reset_light_bar(int slot)
	{
		if (slot < 0 || slot >= max_pads)
		{
			return;
		}

		std::lock_guard lock(m_mutex);
		const slot_state& s = m_slots[static_cast<size_t>(slot)];

		if (m_started && s.handle >= 0)
		{
			scePadResetLightBar(s.handle);
		}
	}
}
