// RPCS3-PS5: the PS3 firmware, installed from a PUP in RPCS3's root (see ps5_firmware.cpp).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace ps5::firmware
{
	// <root>/PS3UPDAT.PUP
	std::string pup_path();

	// The firmware version a PUP holds ("4.92"), or empty when it is not a usable PUP (`error` says why).
	std::string pup_version(const std::string& path, std::string* error = nullptr);

	// What an unusable PUP looks like, for the log: its size, and how much of it holds nothing but zeros. A copy that never finished (a drive pulled
	// out too early) has the right size and ends in zeros; a damaged download does not. Reads the whole file. (AI-assisted)
	std::string look_of(const std::string& path);

	// The installed firmware's version, or empty.
	std::string installed_version();

	// The name its PUP gave the installed firmware when it is a modified one ("4.93.2 HFW"; installed_version() is "4.93" then), or empty. (AI-assisted)
	std::string modified_name();

	struct install_options
	{
		bool notify = true;                                        // the console's notifications
		std::function<void(size_t done, size_t total)> progress;   // after each of the PUP's packages
		std::function<void()> extracting;                          // the PUP is good and its packages are about to be written
	};

	// Installs the PUP at path into dev_flash unless its version is the one installed and complete (RPCS3's core must be
	// initialised and stopped). False only when an installation was needed and failed; the log (and `error`) says why.
	bool install_from(const std::string& path, const install_options& opt = {}, std::string* error = nullptr);

	// install_from(pup_path()) when the file is there, on a thread of its own (the main thread waits for it). A start that ended while the
	// PUP was being checked (or twice in a row while it was being installed) leaves pup_guard_path() behind: the next start does not install
	// that same file again, says so in the log and on the screen, and leaves the file where it is. Another PUP (another size or date), or
	// the guard file removed, is tried again.
	bool install_if_present();

	// <root>/PS3UPDAT.PUP.install-started
	std::string pup_guard_path();

	// The version a PUP names, read from its header and file table alone (its 200 MB are not checked), or empty. (AI-assisted)
	std::string pup_version_unchecked(const std::string& path);

	// ---- the firmware's libraries (the launcher's per-game "Firmware libraries") ----
	//
	// RPCS3 runs the libraries of dev_flash/sys/external as its own built-in versions (HLE) unless it is told to load the firmware's code
	// (LLE), and without the firmware's liblv2.sprx every library is forced to HLE for the boot (ps5_emu_fixups.cpp), so choosing LLE only has
	// a meaning once the firmware is installed.
	enum class libraries_state
	{
		ready,       // liblv2.sprx is there and no installation was cut short
		missing,     // no firmware
		incomplete,  // an installation that did not finish (its marker is there, or the version is installed but liblv2.sprx is not)
	};

	libraries_state libraries_status();

	// (AI-assisted) A file of the installed firmware that is there with nothing in it ("sys/external/libsre.sprx"), or empty. With 1.0 five consoles
	// had such a firmware: it counted as installed, was never installed again, and the games that need the file ended at their start. It is installed
	// again from a PUP of its version or a newer one; the games start with it until then, for many run. Empty, too, once two installations by this
	// version of PS5SX3 have left one so.
	std::string damaged_file();

	// (AI-assisted) Whether a PUP that is found is to be installed over such a firmware: not a second time in a run.
	bool wants_repair();

	// A library of dev_flash/sys/external that RPCS3 can be told to load either way (its table g_prx_list names it).
	struct external_library
	{
		std::string name;         // "libvdec.sprx"
		bool hle_default = false; // RPCS3's table: built-in unless told otherwise
	};

	// Those files of dev_flash/sys/external, sorted by name; none when the folder is not there. Reads the folder only (at most 4096 entries).
	std::vector<external_library> external_libraries();
}
