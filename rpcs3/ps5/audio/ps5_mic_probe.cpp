// PS5SX3 TB18.5 (AI-assisted): the microphone probe (see ps5_mic_probe.h).
//
// The steps, each logged with what the console answered:
//   1. The process's modules by name, and whether libSceAudioIn, libSceCamera, libSceSysmodule and libSceUserService are among them.
//   2. libSceAudioIn: a module of that name in the process; else sceAudioInOpen in any module of the process (PS5SX2's way: a library may
//      live in a module of another name); else sceKernelLoadStartModule on its paths and on its bare name (TB16.5's consoles did not show
//      the title the system's library folders: stat() answered ENOENT for libSceUsbd's; the load is asked anyway, as the kernel's loader
//      may see more than stat() does); else the system module loader when the process has one: libSceAudioIn's internal ID, then the
//      voice library's (ps5_mic_probe_core.h).
//   3. Its calls, by name, else by NID.
//   4. The user that started the title, and sceAudioInOpen for that user: types 1, 0 and 5 at 16 kHz, then at 48 kHz, blocks of 256
//      samples, 16-bit mono, each once and its port closed again; then the first that opened is opened again to be read. Only when every
//      one is refused: sceAudioInHqOpen the same way, then the system's user, then sceAudioInInit and one more open.
//   5. With a port: about 2 s of sceAudioInInput while a notification asks the tester to talk or clap; the level of each quarter second
//      (RMS, the lowest and the highest sample), how fast the blocks came, the silent state before and after, the close.
// The last line says what came of it and what that means for cellMic (ps5_mic_probe_core.h: outcome_meaning); a notification says it too.
//
// A marker, logs/mic-probe-marker.txt, says "started <step>" while the probe runs and "done" after it: a probe that took the title down
// with it (a call whose shape is not what this code thinks) is not run again until the marker is deleted, as with libSceUsbd's marker
// (ps5_usb_pad.cpp). Nothing new is imported: libkernel's module calls and the user service's calls are ones the title imports already.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/audio/ps5_mic_probe.h"
#include "ps5/audio/ps5_mic_probe_core.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/input/ps5_pad_sce.h"
#include "ps5/input/ps5_pad_service.h"
#include "ps5/input/ps5_usb_pad_decode.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/platform/ps5_testbuild.h"
#include "ps5/threading/ps5_thread.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
int sceKernelLoadStartModule(const char* path, size_t args, const void* argp, uint32_t flags, void* opt, int* res);
int sceKernelDlsym(int handle, const char* symbol, void** addrp);
int sceKernelGetModuleList(int* handles, size_t count, size_t* actual);
int sceKernelGetModuleInfo(int handle, void* info);
}

namespace ps5::audio
{
namespace
{
	namespace mp = micprobe;
	using clock = std::chrono::steady_clock;

	constexpr const char* area = "MICPROBE";

	// logs/mic-probe.txt while the probe runs (only its thread writes it), and the flag file that started it.
	FILE* s_file = nullptr;
	std::string s_flag;

	[[gnu::format(printf, 1, 2)]] void plog(const char* fmt, ...)
	{
		char line[1200];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(line, sizeof(line), fmt, ap);
		va_end(ap);
		ps5::log::info(area, "%s", line);

		if (s_file)
		{
			std::fprintf(s_file, "[MICPROBE] %s\n", line);
			std::fflush(s_file);
		}
	}

	// <root>/flags/micprobe, <root>/flags/micprobe.txt, <root>/micprobe or <root>/micprobe.txt (as ps5_usb_pad.h's flags): the one there, or "".
	std::string find_flag()
	{
		const std::string& root = ps5::paths::root();

		for (const std::string& p : {root + "/flags/micprobe", root + "/flags/micprobe.txt", root + "/micprobe", root + "/micprobe.txt"})
		{
			struct stat st;

			if (::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode))
			{
				return p;
			}
		}

		return {};
	}

	std::string marker_path()
	{
		return ps5::paths::logs_dir() + "mic-probe-marker.txt";
	}

	// "started <step>" before each step that calls into the console's libraries, "done" at the end.
	void mark(const std::string& what)
	{
		if (FILE* f = std::fopen(marker_path().c_str(), "wb"))
		{
			std::fprintf(f, "%s\n", what.c_str());
			std::fclose(f);
		}
	}

	// The marker's line ("" when there is none).
	std::string marker_text()
	{
		std::string text;

		if (FILE* f = std::fopen(marker_path().c_str(), "rb"))
		{
			char line[256] = {};

			if (std::fgets(line, sizeof(line), f))
			{
				text = line;
			}

			std::fclose(f);
		}

		while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
		{
			text.pop_back();
		}

		return text;
	}

	// ---- 1. the process's modules ------------------------------------------------------------------------------------------------------

	// SceKernelModuleInfo as ps5_usb_pad.cpp reads it: its size, the name, then what is not used here.
	struct kernel_module_info
	{
		uint64_t size;
		char name[256];
		uint8_t rest[0x160 - 8 - 256];
	};
	static_assert(sizeof(kernel_module_info) == 0x160);

	struct loaded_module
	{
		int handle = -1;
		std::string name; // "" when the kernel did not say
	};

	std::vector<loaded_module> list_modules(int& rc)
	{
		int handles[256] = {};
		size_t count = 0;
		std::vector<loaded_module> out;
		rc = sceKernelGetModuleList(handles, sizeof(handles) / sizeof(handles[0]), &count);

		if (rc != 0)
		{
			return out;
		}

		for (size_t i = 0; i < count && i < sizeof(handles) / sizeof(handles[0]); i++)
		{
			kernel_module_info mi = {};
			mi.size = sizeof(mi);
			loaded_module m;
			m.handle = handles[i];

			if (sceKernelGetModuleInfo(handles[i], &mi) == 0)
			{
				mi.name[sizeof(mi.name) - 1] = 0;
				m.name = mi.name;
			}

			out.push_back(std::move(m));
		}

		return out;
	}

	// The module `base` ("libSceAudioIn": the .sprx and .prx names too, ps5_usb_pad_decode.h), or one whose handle is -1.
	loaded_module find_module(const std::vector<loaded_module>& list, std::string_view base)
	{
		for (const loaded_module& m : list)
		{
			if (ps5::input::usb::module_name_is(m.name, base))
			{
				return m;
			}
		}

		return {};
	}

	std::vector<loaded_module> log_modules()
	{
		int rc = 0;
		std::vector<loaded_module> list = list_modules(rc);

		if (rc != 0)
		{
			plog("sceKernelGetModuleList: %#x (errno %d): no module list", static_cast<unsigned>(rc), errno);
			return list;
		}

		plog("%zu modules in the process:", list.size());
		std::string names;
		size_t in_line = 0;

		for (size_t i = 0; i < list.size(); i++)
		{
			names += in_line ? ", " : "";
			names += list[i].name.empty() ? "(no name)" : list[i].name;

			if (++in_line == 12 || i + 1 == list.size())
			{
				plog("  %s", names.c_str());
				names.clear();
				in_line = 0;
			}
		}

		std::string which;

		for (const char* base : {"libSceAudioIn", "libSceCamera", "libSceSysmodule", "libSceUserService"})
		{
			const loaded_module m = find_module(list, base);
			char b[96];
			std::snprintf(b, sizeof(b), "%s%s %s", which.empty() ? "" : ", ", base, m.handle >= 0 ? "yes" : "no");
			which += b;
		}

		plog("already loaded: %s", which.c_str());
		return list;
	}

	// ---- 2. libSceAudioIn ----------------------------------------------------------------------------------------------------------------

	using sysmodule_fn = int32_t (*)(uint32_t id);

	// A load through the system module loader's call `fn`: libSceAudioIn in the module list after it, or -1.
	int sysmodule_load(void* fn, const mp::symbol& call, uint32_t id, const char* what, std::string& how)
	{
		mark(std::string("started ") + call.name);
		const int32_t rc = reinterpret_cast<sysmodule_fn>(fn)(id);
		int list_rc = 0;
		const loaded_module after = find_module(list_modules(list_rc), "libSceAudioIn");
		plog("libSceAudioIn: %s(%#x, %s): %#x, %s", call.name, id, what, static_cast<unsigned>(rc),
			after.handle >= 0 ? "libSceAudioIn is in the module list now" : "no libSceAudioIn in the module list after it");

		if (after.handle >= 0)
		{
			how = std::string("loaded by ") + call.name;
		}

		return after.handle;
	}

	// The ways in ps5_mic_probe.cpp's step 2, in order: the module's handle, or -1. `how` says which way worked.
	int get_library(const std::vector<loaded_module>& list, std::string& how)
	{
		if (const loaded_module m = find_module(list, "libSceAudioIn"); m.handle >= 0)
		{
			plog("libSceAudioIn: in the process already (%s, handle %#x)", m.name.c_str(), static_cast<unsigned>(m.handle));
			how = "in the process already";
			return m.handle;
		}

		for (const loaded_module& m : list)
		{
			void* a = nullptr;

			if (sceKernelDlsym(m.handle, mp::open_call.name, &a) == 0 && a)
			{
				plog("libSceAudioIn: not in the module list by name, but %s exports %s (handle %#x)", m.name.c_str(), mp::open_call.name,
					static_cast<unsigned>(m.handle));
				how = "exported by " + m.name;
				return m.handle;
			}
		}

		plog("libSceAudioIn: not in the module list, and no module of the process exports %s", mp::open_call.name);

		// The paths PS5SX2 loads it from after its jailbreak, and the bare name (whatever the kernel's loader makes of it).
		static const char* const paths[] = {"/system/common/lib/libSceAudioIn.sprx", "/system/priv/lib/libSceAudioIn.sprx",
			"/system_ex/common_ex/lib/libSceAudioIn.sprx", "libSceAudioIn.sprx"};

		for (const char* path : paths)
		{
			struct stat st;
			const bool seen = ::stat(path, &st) == 0;
			const int stat_errno = seen ? 0 : errno;
			mark(std::string("started sceKernelLoadStartModule ") + path);
			int res = 0;
			errno = 0;
			const int m = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, &res);
			const int load_errno = errno;

			if (seen)
			{
				plog("libSceAudioIn: %s: visible to the title (%lld bytes); sceKernelLoadStartModule: %#x (errno %d, start result %d)", path,
					static_cast<long long>(st.st_size), static_cast<unsigned>(m), load_errno, res);
			}
			else
			{
				plog("libSceAudioIn: %s: not visible to the title (stat errno %d); sceKernelLoadStartModule: %#x (errno %d, start result %d)", path,
					stat_errno, static_cast<unsigned>(m), load_errno, res);
			}

			if (m >= 0)
			{
				how = std::string("loaded from ") + path;
				return m;
			}
		}

		const loaded_module sm = find_module(list, "libSceSysmodule");

		if (sm.handle < 0)
		{
			plog("libSceAudioIn: the system module loader: libSceSysmodule is not in the module list");
			return -1;
		}

		void* internal = nullptr;
		void* load = nullptr;
		const int internal_rc = sceKernelDlsym(sm.handle, mp::sysmodule_load_internal_call.name, &internal);
		const int load_rc = sceKernelDlsym(sm.handle, mp::sysmodule_load_call.name, &load);
		plog("libSceAudioIn: the system module loader: libSceSysmodule is there (handle %#x); %s %s (%#x), %s %s (%#x)",
			static_cast<unsigned>(sm.handle), mp::sysmodule_load_internal_call.name, internal_rc == 0 && internal ? "found" : "not found",
			static_cast<unsigned>(internal_rc), mp::sysmodule_load_call.name, load_rc == 0 && load ? "found" : "not found", static_cast<unsigned>(load_rc));

		if (internal_rc == 0 && internal)
		{
			if (const int m = sysmodule_load(internal, mp::sysmodule_load_internal_call, mp::sysmodule_internal_audio_in, "libSceAudioIn's internal ID",
					how); m >= 0)
			{
				return m;
			}
		}

		if (load_rc == 0 && load)
		{
			if (const int m = sysmodule_load(load, mp::sysmodule_load_call, mp::sysmodule_voice, "the voice library", how); m >= 0)
			{
				return m;
			}
		}

		return -1;
	}

	// ---- 3. its calls ----------------------------------------------------------------------------------------------------------------

	using open_fn = int32_t (*)(int32_t user, uint32_t type, uint32_t index, uint32_t samples, uint32_t rate, uint32_t param);
	using input_fn = int32_t (*)(int32_t port, void* samples);
	using close_fn = int32_t (*)(int32_t port);
	// shadPS4 has sceAudioInGetSilentState take the port and return the state. It is called with a second argument, a place for a state, in
	// case the PS5's form writes it there instead: a function of one argument does not look at the second (the x86-64 calling convention).
	using silent_state_fn = int32_t (*)(int32_t port, uint32_t* state);
	using init_fn = int32_t (*)();

	struct audio_in
	{
		open_fn open = nullptr;
		input_fn input = nullptr;
		close_fn close = nullptr;
		open_fn hq_open = nullptr;
		silent_state_fn silent_state = nullptr;
		init_fn init = nullptr;
	};

	// A call in `module`, by name, else by NID; else by name in any other module of the process. Null when it is nowhere.
	void* resolve(int module, const std::vector<loaded_module>& list, const mp::symbol& s)
	{
		void* a = nullptr;
		const int by_name = sceKernelDlsym(module, s.name, &a);

		if (by_name == 0 && a)
		{
			plog("%s (NID %s): found by name", s.name, s.nid);
			return a;
		}

		a = nullptr;
		const int by_nid = sceKernelDlsym(module, s.nid, &a);

		if (by_nid == 0 && a)
		{
			plog("%s (NID %s): found by NID (by name: %#x)", s.name, s.nid, static_cast<unsigned>(by_name));
			return a;
		}

		for (const loaded_module& m : list)
		{
			a = nullptr;

			if (m.handle != module && sceKernelDlsym(m.handle, s.name, &a) == 0 && a)
			{
				plog("%s (NID %s): not in that module (by name %#x, by NID %#x), but %s exports it", s.name, s.nid, static_cast<unsigned>(by_name),
					static_cast<unsigned>(by_nid), m.name.c_str());
				return a;
			}
		}

		plog("%s (NID %s): not found (by name %#x, by NID %#x)", s.name, s.nid, static_cast<unsigned>(by_name), static_cast<unsigned>(by_nid));
		return nullptr;
	}

	audio_in resolve_calls(int module)
	{
		int rc = 0;
		const std::vector<loaded_module> list = list_modules(rc);
		audio_in ai;
		ai.open = reinterpret_cast<open_fn>(resolve(module, list, mp::open_call));
		ai.input = reinterpret_cast<input_fn>(resolve(module, list, mp::input_call));
		ai.close = reinterpret_cast<close_fn>(resolve(module, list, mp::close_call));
		ai.hq_open = reinterpret_cast<open_fn>(resolve(module, list, mp::hq_open_call));
		ai.silent_state = reinterpret_cast<silent_state_fn>(resolve(module, list, mp::silent_state_call));
		ai.init = reinterpret_cast<init_fn>(resolve(module, list, mp::init_call));

		struct call_found
		{
			const char* name;
			bool there;
		};

		const call_found calls[] = {{mp::open_call.name, ai.open != nullptr}, {mp::input_call.name, ai.input != nullptr},
			{mp::close_call.name, ai.close != nullptr}, {mp::hq_open_call.name, ai.hq_open != nullptr},
			{mp::silent_state_call.name, ai.silent_state != nullptr}, {mp::init_call.name, ai.init != nullptr}};
		std::string found, missing;

		for (const call_found& c : calls)
		{
			std::string& to = c.there ? found : missing;
			to += to.empty() ? "" : ", ";
			to += c.name;
		}

		plog("calls found: %s; not found: %s", found.empty() ? "none" : found.c_str(), missing.empty() ? "none" : missing.c_str());
		return ai;
	}

	// ---- 4. the user and a port ------------------------------------------------------------------------------------------------------

	// The user that started the title (sceUserServiceGetInitialUser, the pad service's slot 0). The user service is up once the pad service
	// is (the launcher starts it at once; in a boot.txt run, a game's pad handler): wait for that a while, then ask anyway, and start the
	// user service here if it answers that it is not up (a second start only answers that it is up already, which the pad service takes).
	// -1 when there is no user.
	int32_t initial_user(unsigned wait_ms)
	{
		mark("started user");
		const unsigned long long until = ps5::log::uptime_ms() + wait_ms;

		while (!ps5::input::pad_service::get().started() && ps5::log::uptime_ms() < until)
		{
			usleep(100 * 1000);
		}

		const bool pads = ps5::input::pad_service::get().started();
		int32_t user = -1;
		const int32_t rc = sceUserServiceGetInitialUser(&user);

		if (rc == 0)
		{
			plog("user %d: the user that started the title (sceUserServiceGetInitialUser; the pad service is %s, its slot 0 has user %d)",
				static_cast<int>(user), pads ? "up" : "not up yet", static_cast<int>(ps5::input::pad_service::get().user_id(0)));
			return user;
		}

		const int32_t init = sceUserServiceInitialize(nullptr);
		user = -1;
		const int32_t again = sceUserServiceGetInitialUser(&user);
		plog("user: sceUserServiceGetInitialUser %#x (the pad service is %s); after sceUserServiceInitialize here (%#x): %#x, user %d",
			static_cast<unsigned>(rc), pads ? "up" : "not up yet", static_cast<unsigned>(init), static_cast<unsigned>(again), static_cast<int>(user));
		return again == 0 ? user : -1;
	}

	struct audio_port
	{
		int32_t handle = -1;
		int32_t user = -1;
		uint32_t type = 0;
		uint32_t rate = 0;
		const char* call = "";
	};

	bool try_open(open_fn fn, const char* call, int32_t user, const mp::open_try& t, audio_port& out)
	{
		const int32_t h = fn(user, t.type, 0, mp::block_samples, t.rate, mp::param_s16_mono);
		plog("%s(user %d, type %u, index 0, %u samples, %u Hz, 16-bit mono): %#x%s", call, static_cast<int>(user), t.type, mp::block_samples, t.rate,
			static_cast<unsigned>(h), h >= 0 ? ": a port" : "");

		if (h < 0)
		{
			return false;
		}

		out = {h, user, t.type, t.rate, call};
		return true;
	}

	bool open_port(const audio_in& ai, int32_t user, audio_port& p)
	{
		mark("started open");
		const int32_t who = user >= 0 ? user : mp::system_user;

		if (user < 0)
		{
			plog("no user: the ports are asked for the system's user (%d)", static_cast<int>(mp::system_user));
		}

		// Each type and rate once, each port closed again at once (a user's second port may be refused while the first is open), so that the
		// log shows every one the system gives the title: cellMic's games mostly ask for 48 kHz. Then the ones that opened are opened again in
		// that order, and the first that does is read. Without sceAudioInClose the first port that opens is the one read.
		std::vector<mp::open_try> opened;

		for (const mp::open_try& t : mp::open_tries)
		{
			audio_port q;

			if (!try_open(ai.open, mp::open_call.name, who, t, q))
			{
				continue;
			}

			if (!ai.close)
			{
				p = q;
				return true;
			}

			const int32_t rc = ai.close(q.handle);
			plog("%s(%#x): %#x", mp::close_call.name, static_cast<unsigned>(q.handle), static_cast<unsigned>(rc));
			opened.push_back(t);
		}

		if (!opened.empty())
		{
			plog("%zu of the %zu ports opened; opened again to be read:", opened.size(), sizeof(mp::open_tries) / sizeof(mp::open_tries[0]));

			for (const mp::open_try& t : opened)
			{
				if (try_open(ai.open, mp::open_call.name, who, t, p))
				{
					return true;
				}
			}

			plog("none of them opened again");
			return false;
		}

		// Every open was refused: the PS4's other open, the system's user, then the library's init.
		if (ai.hq_open)
		{
			for (const mp::open_try& t : mp::open_tries)
			{
				if (try_open(ai.hq_open, mp::hq_open_call.name, who, t, p))
				{
					return true;
				}
			}
		}

		if (who != mp::system_user)
		{
			for (size_t i = 0; i < 2; i++)
			{
				if (try_open(ai.open, mp::open_call.name, mp::system_user, mp::open_tries[i], p))
				{
					return true;
				}
			}
		}

		if (ai.init)
		{
			mark(std::string("started ") + mp::init_call.name);
			const int32_t rc = ai.init();
			plog("%s(): %#x", mp::init_call.name, static_cast<unsigned>(rc));
			return try_open(ai.open, mp::open_call.name, who, mp::open_tries[0], p);
		}

		return false;
	}

	// ---- 5. reading it ------------------------------------------------------------------------------------------------------------------

	// sceAudioInGetSilentState's answer, logged; after the read it goes into the facts.
	void log_silent_state(const audio_in& ai, const audio_port& p, const char* when, mp::facts* f)
	{
		if (!ai.silent_state)
		{
			return;
		}

		mark(std::string("started ") + mp::silent_state_call.name);
		constexpr uint32_t untouched = 0xFFFFFFFFu;
		uint32_t second = untouched;
		const int32_t rc = ai.silent_state(p.handle, &second);
		char also[64] = "";

		if (second != untouched)
		{
			std::snprintf(also, sizeof(also), "; it wrote 0x%x to its second argument", second);
		}

		plog("%s %s: %s%s", mp::silent_state_call.name, when, mp::silent_state_text(rc).c_str(), also);

		if (f && rc >= 0)
		{
			f->silent_known = true;
			f->silent_state = second != untouched ? static_cast<int32_t>(second) : rc;
		}
	}

	std::string answers_text(const int32_t* a, unsigned n)
	{
		std::string out;

		for (unsigned i = 0; i < n; i++)
		{
			char b[24];

			if (a[i] >= 0)
			{
				std::snprintf(b, sizeof(b), "%s%d", i ? ", " : "", static_cast<int>(a[i]));
			}
			else
			{
				std::snprintf(b, sizeof(b), "%s%#x", i ? ", " : "", static_cast<unsigned>(a[i]));
			}

			out += b;
		}

		return out.empty() ? "none" : out;
	}

	void read_port(const audio_in& ai, const audio_port& p, unsigned budget_ms, mp::facts& f)
	{
		mark("started read");

		// Far more than a block (256 16-bit samples): a port that gives another format than the one asked for cannot write past it.
		alignas(64) int16_t buf[8 * 1024];
		const uint64_t enough = uint64_t{p.rate} * mp::read_ms / 1000 * 2; // a port that does not wait for its blocks stops at twice the read
		mp::level_windows windows(uint64_t{p.rate} * mp::window_ms / 1000);
		std::vector<mp::level> quarters; // logged after the read: a write to the log file can take milliseconds, and the port would wait
		quarters.reserve(16);
		uint64_t calls = 0, blocks = 0, errors = 0, zero_answers = 0, in_a_row = 0;
		int32_t first[3] = {};
		unsigned firsts = 0;
		double waited_us = 0.0, longest_us = 0.0;

		plog("reading %u ms from port %#x (%s, user %d, type %u, %u Hz): talk or clap near the controller now", budget_ms, static_cast<unsigned>(p.handle),
			p.call, static_cast<int>(p.user), p.type, p.rate);
		char note[96];
		std::snprintf(note, sizeof(note), "PS5SX3 mic probe: listening for %.1f s - talk or clap near the controller", budget_ms / 1000.0);
		ps5::platform::notify(note);

		const clock::time_point start = clock::now();
		const clock::time_point stop = start + std::chrono::milliseconds(budget_ms);

		while (clock::now() < stop && windows.total().samples < enough)
		{
			// Cleared first: a call that says it gave samples but wrote none reads as zeros, not as the block before.
			std::memset(buf, 0, mp::block_samples * sizeof(int16_t));
			const clock::time_point t = clock::now();
			const int32_t n = ai.input(p.handle, buf);
			const double us = std::chrono::duration<double, std::micro>(clock::now() - t).count();
			calls++;
			waited_us += us;
			longest_us = std::max(longest_us, us);

			if (firsts < 3)
			{
				first[firsts++] = n;
			}

			if (n < 0)
			{
				if (++errors <= 3)
				{
					plog("%s: %#x", mp::input_call.name, static_cast<unsigned>(n));
				}

				if (++in_a_row >= 20)
				{
					plog("%s failed 20 times in a row: the read stops", mp::input_call.name);
					break;
				}

				usleep(10 * 1000);
				continue;
			}

			in_a_row = 0;
			zero_answers += n == 0;
			blocks++;

			// An answer of 0 counts as a whole block, as PS5SX2 takes it.
			const size_t got = n > 0 ? std::min<size_t>(static_cast<size_t>(n), mp::block_samples) : mp::block_samples;
			windows.add(buf, got, [&](uint64_t i, const mp::level& w)
			{
				if (i < 16)
				{
					quarters.push_back(w);
				}
			});
		}

		const double ms = std::chrono::duration<double, std::milli>(clock::now() - start).count();
		const mp::level& total = windows.total();

		for (size_t i = 0; i < quarters.size(); i++)
		{
			const mp::level& w = quarters[i];
			plog("%.2f-%.2f s: RMS %.0f (%.1f dBFS), lowest %d, highest %d", i * mp::window_ms / 1000.0, (i + 1) * mp::window_ms / 1000.0, w.rms(), w.dbfs(),
				static_cast<int>(w.min), static_cast<int>(w.max));
		}

		plog("read: %llu calls, %llu blocks, %llu samples in %.0f ms (%.0f samples/s for a port of %u Hz); first answers %s; a call waited %.1f ms on "
			 "average, %.1f ms at most; %llu errors, %llu answers of 0",
			static_cast<unsigned long long>(calls), static_cast<unsigned long long>(blocks), static_cast<unsigned long long>(total.samples), ms,
			ms > 0 ? total.samples * 1000.0 / ms : 0.0, p.rate, answers_text(first, firsts).c_str(), calls ? waited_us / calls / 1000.0 : 0.0,
			longest_us / 1000.0, static_cast<unsigned long long>(errors), static_cast<unsigned long long>(zero_answers));

		if (total.samples >= enough)
		{
			plog("the blocks came faster than the port's rate: %s did not wait for them", mp::input_call.name);
		}

		plog("all of it: RMS %.0f (%.1f dBFS), lowest %d, highest %d, peak %d; the loudest quarter second RMS %.0f, the quietest %.0f (%.1f dB apart)",
			total.rms(), total.dbfs(), static_cast<int>(total.min), static_cast<int>(total.max), static_cast<int>(total.peak()), windows.loudest_rms(),
			windows.quietest_rms(), windows.swing_db());
		f.total = total;
	}

	void run()
	{
		if (const std::string was = marker_text(); was.rfind("started", 0) == 0)
		{
			ps5::log::warning(area, "skipped: the last probe never came back from \"%s\" (%s; delete it to probe again)", was.c_str(), marker_path().c_str());
			return;
		}

		const unsigned long long t0 = ps5::log::uptime_ms();
		const std::string file = ps5::paths::logs_dir() + "mic-probe.txt";
		s_file = std::fopen(file.c_str(), "wb");
		mark("started modules");

		sce_kernel_sw_version sw{};
		sw.size = sizeof(sw);
		sceKernelGetSystemSwVersion(&sw);
		plog("%s, system software %s, %.1f s after the title's start; flag %s; %s%s", PS5SX3_TEST_BUILD_LABEL, sw.text, t0 / 1000.0, s_flag.c_str(),
			s_file ? "this log is also in " : "this log could not be written to ", file.c_str());

		mp::facts f;
		const std::vector<loaded_module> list = log_modules();
		std::string how;
		const int module = get_library(list, how);
		f.library = module >= 0;
		audio_in ai;

		if (f.library)
		{
			plog("libSceAudioIn: handle %#x (%s)", static_cast<unsigned>(module), how.c_str());
			ai = resolve_calls(module);
			f.functions = ai.open && ai.input;
		}

		if (f.functions)
		{
			// The pad service's wait leaves the read its 2 s within the probe's 10.
			const int32_t user = initial_user(3000);
			audio_port p;
			f.opened = open_port(ai, user, p);

			if (f.opened)
			{
				log_silent_state(ai, p, "before the read", nullptr);
				const unsigned long long used = ps5::log::uptime_ms() - t0;
				const unsigned long long left = used < mp::time_limit_ms ? mp::time_limit_ms - used : 0;
				const unsigned budget = static_cast<unsigned>(std::min<unsigned long long>(mp::read_ms, left));

				if (budget >= 500)
				{
					read_port(ai, p, budget, f);
				}
				else
				{
					plog("no time left to read (%llu ms of the probe's %u used)", used, mp::time_limit_ms);
				}

				log_silent_state(ai, p, "after the read", &f);

				if (ai.close)
				{
					mark(std::string("started ") + mp::close_call.name);
					const int32_t rc = ai.close(p.handle);
					plog("%s(%#x): %#x", mp::close_call.name, static_cast<unsigned>(p.handle), static_cast<unsigned>(rc));
				}
				else
				{
					plog("no %s: the port stays open until the title ends", mp::close_call.name);
				}
			}
		}

		const mp::outcome o = mp::judge(f);
		plog("result: %s: %s (the probe took %.1f s)", mp::outcome_word(o), mp::outcome_meaning(o), (ps5::log::uptime_ms() - t0) / 1000.0);
		mark("done");
		ps5::platform::notify(std::string("PS5SX3 mic probe: ") + mp::outcome_word(o) + " (logs/mic-probe.txt)");
		plog("done");

		if (s_file)
		{
			std::fclose(s_file);
			s_file = nullptr;
		}
	}

	void* probe_thread(void*)
	{
		const ps5::thread::scoped_thread listed("Mic Probe");
		run();
		return nullptr;
	}
} // namespace

void start_mic_probe()
{
	static std::atomic<bool> s_started{false};

	if (s_started.exchange(true))
	{
		return;
	}

	s_flag = find_flag();

	if (s_flag.empty())
	{
		return;
	}

	ps5::log::info(area, "flag micprobe: on (%s): the microphone probe runs in a thread of its own, about 10 s", s_flag.c_str());
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 256 * 1024);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_t thread;
	const int rc = pthread_create(&thread, &attr, probe_thread, nullptr);
	pthread_attr_destroy(&attr);

	if (rc != 0)
	{
		ps5::log::warning(area, "no thread for the probe (pthread_create %d): it does not run", rc);
	}
}
} // namespace ps5::audio
