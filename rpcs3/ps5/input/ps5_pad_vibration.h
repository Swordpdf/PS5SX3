// RPCS3-PS5 (PS5SX3 TB19): where the pad service finds scePadSetVibrationMode (ps5_pad_service.cpp).
//
// TB15.3 put a DualSense in the compatible vibration mode (the two motors) at each scePadOpen: in the advanced mode scePadOpen leaves
// it in, scePadSetVibration answers 0 and nothing moves. The call was looked up with dlopen("libScePad.sprx") and dlsym, which the
// console refuses: every boot.log since says "scePadSetVibrationMode is not available (libScePad could not be opened by name)", so no
// game ever vibrated (TB18.8 #bugs: "no DualSense vibration at all", in every game; the R&C Tools of Destruction logs show
// scePadSetVibration(large 35, small 0) = 0 and nothing felt).
//
// PS5SX3 TB19.3: TB19.2 looked for a module named libScePad in the process's module list and found none on any console: 185 TB19.2
// reports say "libScePad is not in the process's module list, and dlopen found none either" (a TB19.2 one among them), while
// scePadSetVibration itself resolves (the title imports it). So the module that serves the title's scePad calls is not listed under that
// name, or the list is not what TB19.2 read. The lookup now goes, in this order, each way's answer logged:
//   1. a module whose name is libScePad with any extension (libScePad.sprx, libScePad.native.sprx, a path to one);
//   2. the module that exports scePadSetVibration (the call the title already uses): scePadSetVibrationMode in THAT module;
//   3. any module of the process that exports scePadSetVibrationMode;
//   (in each, by name, then by its NID W2G-yoyMF5U)
//   4. sceKernelLoadStartModule of libScePad by its name and its system paths (a module already loaded answers with its handle);
//   5. dlopen, as TB15.3 did.
// The module list itself is logged once (names and handles), so that the next reports say what the module is called.
// A tester's payload then showed libScePad.sprx loaded in PS5SX3's process with the call in it, and sceKernelDlsym refusing plain names
// (0x80020003): so the title now IMPORTS scePadSetVibrationMode (ps5_pad_sce.h), and this search runs only with <root>/flags/vibelookup,
// for a diagnosis.
//
// Pure: the module list and the lookups are given (the console's in ps5_pad_service.cpp, made-up ones in the host test,
// tools/ps5/tests/test-pad-flow-ps5.sh).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cctype>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ps5::input
{
	// scePadSetVibrationMode's NID (the first 8 bytes of SHA-1(name + the PS4/PS5 NID suffix), base64): the microphone probe's test
	// checks it against the name (tools/ps5/tests/micprobe).
	constexpr const char* set_vibration_mode_nid = "W2G-yoyMF5U";

	// PS5SX3 TB19.3: scePadSetVibration's NID (the call the title imports; checked the same way)
	constexpr const char* set_vibration_nid = "yFVnOdGxvZY";

	// The paths sceKernelLoadStartModule is given for libScePad, in order (the bare name first: the loader's own search).
	inline const std::vector<std::string>& pad_module_paths()
	{
		static const std::vector<std::string> paths = {"libScePad.sprx", "/system/common/lib/libScePad.sprx", "/system/priv/lib/libScePad.sprx",
			"/system_ex/common_ex/lib/libScePad.sprx"};
		return paths;
	}

	// Whether a module list's name is libScePad: its file name (after the last '/') up to the first '.', without letter case. Any
	// extension counts (".sprx", ".prx", ".native.sprx"); libScePadTracker and the like do not.
	inline bool is_pad_module_name(std::string_view name)
	{
		const size_t slash = name.find_last_of('/');

		if (slash != std::string_view::npos)
		{
			name.remove_prefix(slash + 1);
		}

		name = name.substr(0, name.find('.'));
		constexpr std::string_view base = "libScePad";

		if (name.size() != base.size())
		{
			return false;
		}

		for (size_t i = 0; i < base.size(); i++)
		{
			if (std::tolower(static_cast<unsigned char>(name[i])) != std::tolower(static_cast<unsigned char>(base[i])))
			{
				return false;
			}
		}

		return true;
	}

	struct vibration_mode_lookup
	{
		// The process's modules: handle and name ("" when the kernel did not say). `rc` is sceKernelGetModuleList's answer.
		std::function<std::vector<std::pair<int, std::string>>(int& rc)> modules;

		// sceKernelDlsym(handle, symbol): the address, or null
		std::function<void*(int handle, const char* symbol)> dlsym;

		// sceKernelLoadStartModule(path): a handle (>= 0), or the error (< 0)
		std::function<int(const std::string& path)> load_start;

		// The old way, dlopen + dlsym by name: the address, or null
		std::function<void*()> by_dlopen;
	};

	struct vibration_mode_found
	{
		void* fn = nullptr;
		std::string how;     // for the log: where it was found, or "not found"
		std::string tried;   // for the log: the ways tried before, each with its answer
		std::string modules; // for the log: the module list ("name (handle)", ...), or why there is none
	};

	// PS5SX3 TB19.3: a long text in pieces of at most `max` characters, cut after a space where there is one (the module list and the
	// ways tried can be longer than a log line holds)
	inline std::vector<std::string> split_for_log(std::string_view text, size_t max)
	{
		std::vector<std::string> out;

		while (!text.empty())
		{
			size_t take = text.size();

			if (take > max)
			{
				const size_t space = text.substr(0, max).find_last_of(' ');
				take = space != std::string_view::npos && space > 0 ? space + 1 : max;
			}

			out.emplace_back(text.substr(0, take));
			text.remove_prefix(take);
		}

		return out;
	}

	inline std::string pad_hex(int value)
	{
		char buf[16];
		std::snprintf(buf, sizeof(buf), "%#x", static_cast<unsigned>(value));
		return buf;
	}

	inline vibration_mode_found find_set_vibration_mode(const vibration_mode_lookup& lookup)
	{
		vibration_mode_found out;
		std::vector<std::pair<int, std::string>> list;

		const auto note = [&](const std::string& what)
		{
			out.tried += out.tried.empty() ? what : "; " + what;
		};

		const auto shown = [](const std::string& name)
		{
			return name.empty() ? std::string("(no name)") : name;
		};

		// scePadSetVibrationMode in one module, by name then by NID
		const auto in_module = [&](int handle, const std::string& name, const std::string& why) -> bool
		{
			if (void* fn = lookup.dlsym(handle, "scePadSetVibrationMode"))
			{
				out.fn = fn;
				out.how = "by name in " + name + " (" + why + ")";
				return true;
			}

			if (void* fn = lookup.dlsym(handle, set_vibration_mode_nid))
			{
				out.fn = fn;
				out.how = std::string("by its NID ") + set_vibration_mode_nid + " in " + name + " (" + why + ")";
				return true;
			}

			note(why + ": " + name + " " + pad_hex(handle) + " has no scePadSetVibrationMode (by name or NID)");
			return false;
		};

		if (lookup.modules)
		{
			int rc = 0;
			list = lookup.modules(rc);
			out.modules = rc != 0 ? "sceKernelGetModuleList answered " + pad_hex(rc) : std::to_string(list.size()) + " module(s):";

			for (const auto& [handle, name] : list)
			{
				out.modules += " " + shown(name) + " (" + pad_hex(handle) + ")";
			}
		}
		else
		{
			out.modules = "no module list";
		}

		if (lookup.dlsym)
		{
			// 1. libScePad by its name
			bool named = false;

			for (const auto& [handle, name] : list)
			{
				if (is_pad_module_name(name))
				{
					named = true;

					if (in_module(handle, name, "1: the module named libScePad"))
					{
						return out;
					}
				}
			}

			if (!named)
			{
				note("1: no module named libScePad in the list");
			}

			// 2. the module that exports scePadSetVibration, which the title already calls
			bool provider = false;

			for (const auto& [handle, name] : list)
			{
				if (lookup.dlsym(handle, "scePadSetVibration") || lookup.dlsym(handle, set_vibration_nid))
				{
					provider = true;

					if (in_module(handle, shown(name), "2: the module that exports scePadSetVibration"))
					{
						return out;
					}
				}
			}

			if (!provider)
			{
				note("2: no module in the list exports scePadSetVibration (by name or NID)");
			}

			// 3. any module that exports it
			for (const auto& [handle, name] : list)
			{
				if (void* fn = lookup.dlsym(handle, "scePadSetVibrationMode"))
				{
					out.fn = fn;
					out.how = "by name in " + shown(name) + " (3: a module of the process that exports it)";
					return out;
				}

				if (void* fn = lookup.dlsym(handle, set_vibration_mode_nid))
				{
					out.fn = fn;
					out.how = std::string("by its NID ") + set_vibration_mode_nid + " in " + shown(name) + " (3: a module of the process that exports it)";
					return out;
				}
			}

			note("3: none of the " + std::to_string(list.size()) + " module(s) exports it by name or NID");

			// 4. sceKernelLoadStartModule of libScePad
			if (lookup.load_start)
			{
				for (const std::string& path : pad_module_paths())
				{
					const int handle = lookup.load_start(path);

					if (handle < 0)
					{
						note("4: sceKernelLoadStartModule(" + path + ") " + pad_hex(handle));
						continue;
					}

					if (in_module(handle, path, "4: sceKernelLoadStartModule"))
					{
						return out;
					}
				}
			}
		}

		// 5. dlopen
		if (lookup.by_dlopen)
		{
			if (void* fn = lookup.by_dlopen())
			{
				out.fn = fn;
				out.how = "through dlopen(libScePad.sprx) (5)";
				return out;
			}

			note("5: dlopen found none");
		}

		out.how = "not found";
		return out;
	}
}
