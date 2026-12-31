// RPCS3-PS5: installs the PS3 firmware from a PUP, without Qt.
//
// <root>/PS3UPDAT.PUP (the PS3 system update file; the user provides it) is installed into dev_flash at start-up
// when no firmware is installed or the installed version is an older one; the launcher also installs a PUP it finds on
// a USB drive or in the games folder when no firmware is installed, or one older than 4.92 and the PUP's is newer (ps5_launcher_packages.cpp). The steps are those of the desktop
// frontend's main_window::HandlePupInstallation, without its dialogs: check the PUP (header, sizes, hashes), read
// its version, and for each dev_flash_* package of its update_files.tar decrypt the package and extract the TAR
// inside into /dev_flash. Progress and errors go to the PS5 log. The PUP is left where it is; the next start finds
// the same version installed and does nothing.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_firmware.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_testbuild.h"

#include "Crypto/key_vault.h"
#include "Crypto/unself.h"
#include "Emu/VFS.h"
#include "Emu/vfs_config.h"
#include "Emu/system_utils.hpp"
#include "Loader/PUP.h"
#include "Loader/TAR.h"
#include "Utilities/File.h"
#include "util/sysinfo.hpp"
#include "Utilities/Thread.h"
#include "util/atomic.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string_view>

LOG_CHANNEL(fw_log, "FW");

extern const std::map<std::string_view, int> g_prx_list; // Emu/Cell/lv2/sys_prx.cpp: 1 = HLE by default

namespace
{
	const char* describe(pup_error error)
	{
		switch (error)
		{
		case pup_error::ok: return "no error";
		case pup_error::stream: return "it could not be read";
		case pup_error::header_read: return "it is empty or too short";
		case pup_error::header_magic: return "it is not a PUP file";
		case pup_error::header_file_count: return "its header is invalid";
		case pup_error::expected_size: return "it is incomplete (download it again)";
		case pup_error::file_entries: return "its file table is invalid";
		case pup_error::hash_mismatch: return "its contents are corrupted (hash check failed)";
		}

		return "unknown error";
	}

	// PS5SX3 TB18.2: files every PS3 firmware 4.x installs into dev_flash. A console whose firmware had its version file and liblv2.sprx
	// but not these (TB18.1: libgcm_sys, libfiber, libfontFT, libmp3dec, libm4aacdec and every font missing: "firmware SPRX not found ...
	// forcing HLE" in each game, PlayStation Home and Saint Seiya ending in cellFontFT's HLE, no font for RPCS3's overlays) counted as
	// installed and was never installed again.
	constexpr std::string_view k_firmware_spot_checks[] = {
		"sys/external/liblv2.sprx",
		"sys/external/libgcm_sys.sprx",
		"sys/external/libfont.sprx",
		"sys/external/libfontFT.sprx",
		"sys/external/libfiber.sprx",
		"sys/external/libmp3dec.sprx",
		"sys/external/libm4aacdec.sprx",
		"sys/external/libsre.sprx",
		"sys/external/libspurs_jq.sprx",
		"data/font/SCE-PS3-RD-R-LATIN.TTF",
		"data/font/SCE-PS3-NR-R-JPN.TTF",
		"data/font/SCE-PS3-DH-R-CGB.TTF",
	};

	// Written after an installation from a PUP that still left one of them out: that firmware is taken as it is from then on (the PUP
	// cannot give more), so a file some firmware lacks never has it installed again at every start.
	constexpr std::string_view k_spot_check_accepted = ".ps5-firmware-spot-check-accepted";

	// (AI-assisted) The first of k_firmware_spot_checks, or the font of RPCS3's overlays, that is there with nothing in it: no bytes, or zeros where each
	// of them has the mark of its format. Empty when none is. (One that cannot be opened is another matter.)
	std::string_view first_empty_firmware_file(const std::string& dev_flash)
	{
		const auto has_nothing = [&](std::string_view name)
		{
			const fs::file file(dev_flash + std::string(name));
			u32 mark = 0;
			return file && (!file.read(mark) || !mark);
		};

		for (std::string_view name : k_firmware_spot_checks)
		{
			if (has_nothing(name))
			{
				return name;
			}
		}

		constexpr std::string_view overlay_font = "data/font/SCE-PS3-VR-R-LATIN.TTF";
		return has_nothing(overlay_font) ? overlay_font : std::string_view();
	}

	// (AI-assisted) "<version of PS5SX3> <number>": the installations by that version that left such a file all the same. After the second one the
	// firmware is taken as it is, so that it is not installed at every start; another version of PS5SX3 tries again.
	constexpr std::string_view k_empty_file_tries = ".ps5-firmware-empty-file-tries";
	constexpr u32 k_most_tries = 2;

	u32 empty_file_tries(const std::string& dev_flash)
	{
		constexpr std::string_view version = PS5SX3_VERSION " ";
		const fs::file file(dev_flash + std::string(k_empty_file_tries));
		const std::string text = file ? file.to_string() : std::string();
		return text.starts_with(version) ? static_cast<u32>(std::strtoul(text.c_str() + version.size(), nullptr, 10)) : 0;
	}

	// (AI-assisted) ... and not a second time in a run: what the first one failed on is still so.
	atomic_t<bool> g_repair_tried{false};

	// The first of k_firmware_spot_checks that dev_flash does not hold, or empty.
	std::string_view first_missing_firmware_file(const std::string& dev_flash)
	{
		if (fs::is_file(dev_flash + std::string(k_spot_check_accepted)))
		{
			return {};
		}

		for (std::string_view file : k_firmware_spot_checks)
		{
			if (!fs::is_file(dev_flash + std::string(file)))
			{
				return file;
			}
		}

		return {};
	}

	// (AI-assisted) Whether a PUP's name for its version fits the version its files say once they are installed. A modified firmware adds to
	// Sony's ("4.93.2 HFW", where its files say "4.93"): it went in whole, counted as failed all the same, and was installed again at every start
	// while no game started (41 consoles with 1.0). RPCS3's own installer does not compare them.
	bool names_version(std::string_view pup, std::string_view files)
	{
		return !files.empty() && pup.starts_with(files) && (pup.size() == files.size() || !(pup[files.size()] >= '0' && pup[files.size()] <= '9'));
	}

	// Such a firmware's name, kept in dev_flash: so its PUP is known again, and Sony's own PUP of the same version still replaces it.
	constexpr std::string_view k_modified = ".ps5-firmware-modified";
}

namespace ps5::firmware
{
	std::string pup_path()
	{
		return ps5::paths::root() + "/PS3UPDAT.PUP";
	}

	std::string installed_version()
	{
		return utils::get_firmware_version();
	}

	std::string modified_name()
	{
		const fs::file file(g_cfg_vfs.get_dev_flash() + std::string(k_modified));
		return file && !installed_version().empty() ? file.to_string() : std::string();
	}

	std::string pup_version(const std::string& path, std::string* error)
	{
		fs::file pup_file(path);

		if (!pup_file)
		{
			if (error)
			{
				*error = fmt::format("cannot be opened: %s", fs::g_tls_error);
			}

			return {};
		}

		pup_object pup(std::move(pup_file));

		if (const pup_error e = static_cast<pup_error>(pup); e != pup_error::ok)
		{
			if (error)
			{
				*error = describe(e);
			}

			return {};
		}

		std::string version;

		if (const fs::file version_file = pup.get_file(0x100))
		{
			version = version_file.to_string();
		}

		if (const usz nl = version.find('\n'); nl != umax)
		{
			version.erase(nl);
		}

		if (version.empty() && error)
		{
			*error = "it names no firmware version";
		}

		return version;
	}

	std::string look_of(const std::string& path)
	{
		const fs::file file(path);

		if (!file)
		{
			return fmt::format("it cannot be opened: %s", fs::g_tls_error);
		}

		const u64 size = file.size();
		std::vector<u8> piece(1u << 20);
		u64 at = 0, zero = 0, last = 0; // read so far; of it in pieces of nothing but zeros; where the last piece with something in it ends

		while (at < size)
		{
			const u64 n = file.read(piece.data(), std::min<u64>(piece.size(), size - at));

			if (!n)
			{
				break; // (refused: File.cpp logs why)
			}

			at += n;

			if (std::all_of(piece.begin(), piece.begin() + n, [](u8 b) { return b == 0; }))
			{
				zero += n;
			}
			else
			{
				last = at;
			}
		}

		return fmt::format("%llu bytes, %llu of them read, %llu in MiB of nothing but zeros, the last other one ends at %llu", static_cast<unsigned long long>(size),
			static_cast<unsigned long long>(at), static_cast<unsigned long long>(zero), static_cast<unsigned long long>(last));
	}

	std::string pup_guard_path()
	{
		return pup_path() + ".install-started";
	}

	std::string pup_version_unchecked(const std::string& path)
	{
		const fs::file file(path);
		PUPHeader header{};

		if (!file || !file.read(header) || header.magic != "SCEUF\0\0\0"_u64)
		{
			return {};
		}

		// (a PUP has some ten files; its version, "4.92" and a line break, is file 0x100)
		for (u64 i = 0; i < std::min<u64>(header.file_count, 64); i++)
		{
			PUPFileEntry entry{};

			if (!file.read(entry))
			{
				return {};
			}

			if (entry.entry_id == 0x100u)
			{
				std::string version(static_cast<usz>(std::min<u64>(entry.data_length, 16)), '\0');
				version.resize(static_cast<usz>(file.read_at(entry.data_offset, version.data(), version.size())));
				version.erase(std::min(version.size(), version.find_first_not_of("0123456789.")));
				return version;
			}
		}

		return {};
	}

	// PS5SX3 TB16.2: one tester's console died 0.9 s into every start, inside this installation's hash check of the PUP (sha1_process),
	// with the main thread sent to a return address that was one of the hash's own words. The registers were those of an mmap system call
	// that the title never made (rdi 0, rsi 0x8000, rdx 3, rcx 0x1002, r8 -1, r9 0; rax the new 32 KiB mapping) and the trace trap after
	// it (0x8000004ec, ps5_crash.cpp skip_trace_trap): something outside the title (a payload that hooks titles as they start) made that
	// call on the main thread and expected to take the trap itself; the thread went on into the system call's `ret` with the stack pointer
	// of a function in the middle of its work, and that `ret` took a hash word for an address. The main thread now waits in a system call
	// while the PUP is checked and installed on a thread of its own (the state the main thread is in on the starts that have no PUP to
	// check), and the guard below keeps a start that dies there from doing it again at every start.
	bool install_if_present()
	{
		const std::string path = pup_path();
		fs::stat_t st{};

		if (!fs::get_stat(path, st) || st.is_directory)
		{
			return true;
		}

		// One older than the installed firmware is left alone: the launcher installs a newer one from a USB drive (ps5_launcher_packages.cpp),
		// and the two would take turns at every start. (AI-assisted)
		if (const std::string named = pup_version_unchecked(path), installed = installed_version(); !named.empty() &&
			libraries_status() == libraries_state::ready && ps5::updates::version_number(named) < ps5::updates::version_number(installed))
		{
			ps5::log::info("FW", "%s holds PS3 firmware %s, which is older than the installed one (%s): left alone", path.c_str(), named.c_str(), installed.c_str());
			return true;
		}

		// "<size> <modification time> <phase> <deaths while extracting>"
		const std::string guard = pup_guard_path();
		const std::string id = fmt::format("%llu %lld", static_cast<unsigned long long>(st.size), static_cast<long long>(st.mtime));
		u32 extract_deaths = 0;

		if (const fs::file last_file{guard}; last_file)
		{
			const std::string last = last_file.to_string();
			char phase[16] = {};
			unsigned long long size = 0;
			long long mtime = 0;
			unsigned deaths = 0;
			const int n = std::sscanf(last.c_str(), "%llu %lld %15s %u", &size, &mtime, phase, &deaths);
			const bool same_file = n >= 3 && size == st.size && mtime == st.mtime;

			if (same_file && std::string_view(phase) == "extracting")
			{
				// Closing the title during the minutes the packages take is a normal thing to do: once is tried again, the
				// installation's own marker in dev_flash makes it start over.
				extract_deaths = (n >= 4 ? deaths : 0) + 1;
			}

			if (same_file && (std::string_view(phase) != "extracting" || extract_deaths >= 2))
			{
				ps5::log::error("FW", "the last start ended while %s was being %s: it is not installed again at this start, the file may be broken "
					"(%llu bytes), or something outside the title ended that start (the [TRAP] lines of that start's log). Put another PS3UPDAT.PUP in its place (the PS3 system update from PlayStation's site), or remove %s to try this one again",
					path.c_str(), std::string_view(phase) == "extracting" ? "installed (twice in a row)" : "checked", static_cast<unsigned long long>(st.size), guard.c_str());
				ps5::platform::notify("RPCS3: the last start ended while installing PS3UPDAT.PUP, so it was skipped this time. The file may be broken: replace it (see the log)");
				return true;
			}

			if (!same_file)
			{
				ps5::log::info("FW", "%s is another file than the one the last start left unfinished: it is tried", path.c_str());
			}
		}

		const auto mark = [&](const char* phase)
		{
			if (!fs::write_file(guard, fs::rewrite, fmt::format("%s %s %u\n", id, phase, extract_deaths)))
			{
				ps5::log::warning("FW", "cannot write %s: %s", guard.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			}
		};

		mark("checking");

		bool ok = false;
		install_options opt;
		opt.extracting = [&]() { mark("extracting"); };

		{
			// (The PS5 build has no exceptions: install_from refuses a bad PUP with its reason in the log, after PUP.cpp's checks.)
			named_thread worker("PS3 firmware install", [&]()
			{
				ok = install_from(path, opt);
			});

			worker();
		}

		// The start got through the installation (installed, the same version already there, or refused with a reason in the log).
		fs::remove_file(guard);
		return ok;
	}

	bool install_from(const std::string& path, const install_options& opt, std::string* error_out)
	{
		const auto fail = [&](const std::string& why)
		{
			if (error_out)
			{
				*error_out = why;
			}

			return false;
		};

		const auto say = [&](const std::string& text)
		{
			if (opt.notify)
			{
				ps5::platform::notify(text);
			}
		};

		const std::string installed = utils::get_firmware_version();
		fs::file pup_file(path);

		if (!pup_file)
		{
			ps5::log::error("FW", "%s cannot be opened: %s", path.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			return fail("it cannot be opened");
		}

		const u64 pup_size = pup_file.size();
		pup_object pup(std::move(pup_file));

		if (const pup_error error = static_cast<pup_error>(pup); error != pup_error::ok)
		{
			const std::string& detail = pup.get_formatted_error();
			ps5::log::error("FW", "%s cannot be installed: %s%s%s", path.c_str(), describe(error), detail.empty() ? "" : ": ", detail.c_str());
			return fail(describe(error));
		}

		std::string version;

		if (const fs::file version_file = pup.get_file(0x100))
		{
			version = version_file.to_string();
		}

		if (const usz nl = version.find('\n'); nl != umax)
		{
			version.erase(nl);
		}

		if (version.empty())
		{
			ps5::log::error("FW", "%s cannot be installed: it names no firmware version", path.c_str());
			return fail("it names no firmware version");
		}

		// An installation cut short (the title closed, a package failed) leaves this marker; the version file may
		// already be in place then, so the version alone does not say the firmware is complete.
		const std::string marker = g_cfg_vfs.get_dev_flash() + ".ps5-firmware-incomplete";
		// PS5SX3 TB16.2: so is a firmware whose liblv2.sprx is not there (libraries_status): RPCS3 cannot run a game with it, and the launcher
		// says the firmware is not installed.
		// PS5SX3 TB18.2: and so is one without any of the files every firmware has (first_missing_firmware_file).
		const std::string_view missing = installed.empty() ? std::string_view() : first_missing_firmware_file(g_cfg_vfs.get_dev_flash());
		// (AI-assisted) And so is one with a file that has nothing in it (damaged_file). Games may well run with that one, so an older PUP does not
		// replace it: the one of a disc can be as old as 1.02.
		const std::string damaged = installed.empty() || !missing.empty() || fs::is_file(marker) ? std::string() : damaged_file();
		const bool incomplete = fs::is_file(marker) || !missing.empty() || !damaged.empty();

		if (!damaged.empty())
		{
			g_repair_tried = true;

			if (ps5::updates::version_number(version) < ps5::updates::version_number(installed))
			{
				ps5::log::warning("FW", "%s holds PS3 firmware %s, which is older than the damaged one (%s): not installed", path.c_str(), version.c_str(), installed.c_str());
				return fail("it is older than the installed one");
			}
		}

		if (!missing.empty() && !fs::is_file(marker))
		{
			ps5::log::warning("FW", "PS3 firmware %s is not complete: dev_flash/%s is not there", installed.c_str(), std::string(missing).c_str());
		}

		if (const std::string modified = modified_name(); version == (modified.empty() ? installed : modified) && !incomplete)
		{
			ps5::log::info("FW", "PS3 firmware %s is installed (%s holds the same version)", installed.c_str(), path.c_str());
			return true;
		}

		if (incomplete)
		{
			ps5::log::warning("FW", "an earlier firmware installation did not finish: installing %s again", version.c_str());
		}

		fs::file update_files_file = pup.get_file(0x300);
		const u64 update_files_size = update_files_file ? update_files_file.size() : 0;

		if (!update_files_size)
		{
			ps5::log::error("FW", "%s cannot be installed: it has no installation packages", path.c_str());
			return fail("it has no installation packages");
		}

		const std::string dev_flash = g_cfg_vfs.get_dev_flash();

		if (fs::device_stat stat{}; fs::statfs(dev_flash, stat) && stat.avail_free < update_files_size)
		{
			ps5::log::error("FW", "not enough free space in %s for the firmware: %llu MiB needed, %llu MiB free", dev_flash.c_str(),
				static_cast<unsigned long long>(update_files_size >> 20), static_cast<unsigned long long>(stat.avail_free >> 20));
			return fail("not enough free space");
		}

		tar_object update_files(update_files_file);
		std::vector<std::string> packages = update_files.get_filenames();

		std::erase_if(packages, [](const std::string& name) { return name.find("dev_flash_") == umax; });

		if (packages.empty())
		{
			ps5::log::error("FW", "%s cannot be installed: it has no dev_flash packages", path.c_str());
			return fail("it has no dev_flash packages");
		}

		ps5::log::stage("installing PS3 firmware %s from %s (%llu MiB, %zu packages)%s", version.c_str(), path.c_str(),
			static_cast<unsigned long long>(pup_size >> 20), packages.size(), installed.empty() ? "" : fmt::format(" over %s", installed).c_str());
		fw_log.notice("Installing firmware %s from %s (installed: '%s')", version, path, installed);

		// It takes a while and the title may have no picture yet: say so where the person is looking.
		say(fmt::format("RPCS3: installing PS3 firmware %s, a few minutes", version));

		// tar_object::extract() writes through the VFS.
		vfs::mount("/dev_flash", dev_flash);

		if (opt.extracting)
		{
			opt.extracting();
		}

		// (AI-assisted) A full storage ends the installation with that reason (the marker stays: it starts over once there is room), not this thread.
		// Asked after each package: tar_object::extract() does not look at what its writes gave. (The free space asked above says 16 GB on every
		// console: ps5_install_writer.h.)
		const fs::cache_writes storage;

		if (!fs::write_file(marker, fs::rewrite, version))
		{
			ps5::log::error("FW", "cannot write %s: %s", marker.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			return fail(storage.full() ? "not enough free space" : "dev_flash cannot be written");
		}

		const auto start = std::chrono::steady_clock::now();
		usz done = 0;

		for (const std::string& name : packages)
		{
			auto stream = update_files.get_file(name);

			if (!stream)
			{
				ps5::log::error("FW", "package %s cannot be read from the PUP", name.c_str());
				return fail("a package of it cannot be read");
			}

			if (stream->m_file_handler)
			{
				// Read the whole package in.
				stream->m_file_handler->handle_file_op(*stream, 0, stream->get_size(umax), nullptr);
			}

			fs::file package = fs::make_stream(std::move(stream->data));

			SCEDecrypter decrypter(package);
			decrypter.LoadHeaders();
			decrypter.LoadMetadata(SCEPKG_ERK, SCEPKG_RIV);
			decrypter.DecryptData();

			auto files = decrypter.MakeFile();

			if (files.size() < 3)
			{
				ps5::log::error("FW", "package %s could not be decrypted", name.c_str());
				return fail("a package of it could not be decrypted");
			}

			tar_object dev_flash_tar(files[2]);

			const bool extracted = dev_flash_tar.extract();

			if (storage.full())
			{
				ps5::log::error("FW", "package %s could not be written into %s: the storage is full", name.c_str(), dev_flash.c_str());
				return fail("not enough free space");
			}

			if (!extracted)
			{
				ps5::log::error("FW", "package %s could not be extracted into %s (RPCS3.log has the file)", name.c_str(), dev_flash.c_str());
				return fail("a package of it could not be extracted");
			}

			done++;
			ps5::log::info("FW", "package %zu of %zu: %s", done, packages.size(), name.c_str());
			ps5::log::flush();

			if (opt.progress)
			{
				opt.progress(done, packages.size());
			}

			if (packages.size() >= 4 && done == packages.size() / 2)
			{
				say(fmt::format("RPCS3: PS3 firmware %s, %zu of %zu packages done", version, done, packages.size()));
			}
		}

		const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		const std::string now_installed = utils::get_firmware_version();

		if (!names_version(version, now_installed))
		{
			ps5::log::error("FW", "after the installation the firmware reads as '%s', not %s", now_installed.c_str(), version.c_str());
			return fail("the installed firmware does not read as the PUP's version");
		}

		if (version != now_installed)
		{
			ps5::log::warning("FW", "%s is a modified PS3 firmware (its files say %s): it is used as it is. If games do not run with it, put Sony's own PS3UPDAT.PUP at %s",
				version.c_str(), now_installed.c_str(), pup_path().c_str());
			fs::write_file(dev_flash + std::string(k_modified), fs::rewrite, version);
		}
		else
		{
			fs::remove_file(dev_flash + std::string(k_modified));
		}

		fs::remove_file(marker);
		fs::remove_file(g_cfg_vfs.get_dev_flash() + std::string(k_spot_check_accepted));

		// PS5SX3 TB18.2: the PUP installed in full and a spot-checked file is still not there: this firmware is taken as it is.
		if (const std::string_view still = first_missing_firmware_file(g_cfg_vfs.get_dev_flash()); !still.empty())
		{
			ps5::log::warning("FW", "PS3 firmware %s from its PUP has no dev_flash/%s: taken as it is (no new installation for it)", version.c_str(),
				std::string(still).c_str());
			fs::write_file(g_cfg_vfs.get_dev_flash() + std::string(k_spot_check_accepted), fs::rewrite, std::string(still) + "\n");
		}

		// (AI-assisted) And one that is there with nothing in it: what was to be written into it went elsewhere. The firmware is as good as before.
		if (const std::string still(first_empty_firmware_file(dev_flash)); !still.empty())
		{
			const u32 tries = empty_file_tries(dev_flash) + 1;
			ps5::log::error("FW", "PS3 firmware %s went in, but dev_flash/%s is empty (installation %u of %u by this version of PS5SX3)", version.c_str(), still.c_str(),
				tries, k_most_tries);
			fs::write_file(dev_flash + std::string(k_empty_file_tries), fs::rewrite, fmt::format("%s %u\n", PS5SX3_VERSION, tries));
			g_repair_tried = true;
			return fail("its file " + still + " is empty");
		}

		fs::remove_file(dev_flash + std::string(k_empty_file_tries));

		ps5::log::stage("PS3 firmware %s installed in %.1f s", version.c_str(), secs);
		say(fmt::format("RPCS3: PS3 firmware %s installed in %.0f s", version, secs));
		fw_log.success("Installed firmware %s", version);
		return true;
	}

	libraries_state libraries_status()
	{
		const std::string dev_flash = g_cfg_vfs.get_dev_flash();

		// install_from's marker (above): written before the packages are extracted, removed after the last one.
		if (fs::is_file(dev_flash + ".ps5-firmware-incomplete"))
		{
			return libraries_state::incomplete;
		}

		// The file ps5_emu_fixups.cpp looks for: without it every library is forced to HLE for the boot.
		if (!fs::is_file(dev_flash + "sys/external/liblv2.sprx"))
		{
			return installed_version().empty() ? libraries_state::missing : libraries_state::incomplete;
		}

		// PS5SX3 TB18.2: a firmware missing any of the files every firmware has is not ready either (installed again from the PUP).
		if (!first_missing_firmware_file(dev_flash).empty())
		{
			return libraries_state::incomplete;
		}

		return libraries_state::ready;
	}

	std::string damaged_file()
	{
		const std::string dev_flash = g_cfg_vfs.get_dev_flash();
		const std::string file(first_empty_firmware_file(dev_flash));

		if (file.empty())
		{
			return {};
		}

		const u32 tries = empty_file_tries(dev_flash);

		if (static atomic_t<bool> s_said{false}; !s_said.exchange(true))
		{
			ps5::log::warning("FW", "PS3 firmware %s is damaged: dev_flash/%s is there but empty, and others may be: %s", installed_version().c_str(), file.c_str(),
				tries < k_most_tries ? "a PS3UPDAT.PUP of that version or a newer one is installed over it when there is one" :
				fmt::format("%u installations by this version of PS5SX3 left it so, there is no further one (delete dev_flash/%s for that)", tries, k_empty_file_tries).c_str());
		}

		return tries < k_most_tries ? file : std::string();
	}

	bool wants_repair()
	{
		return !g_repair_tried && !damaged_file().empty();
	}

	std::vector<external_library> external_libraries()
	{
		std::vector<external_library> libs;
		usz seen = 0;

		for (const auto& entry : fs::dir(g_cfg_vfs.get_dev_flash() + "sys/external/"))
		{
			// The firmware's folder holds 144 files; a folder far beyond that is not a firmware's, and is not read to its end.
			if (++seen > 4096)
			{
				break;
			}

			if (entry.is_directory)
			{
				continue;
			}

			// g_prx_list has the names (the one keyed by a path, /dev_flash/sys/internal/..., is never a file here).
			if (const auto found = g_prx_list.find(std::string_view(entry.name)); found != g_prx_list.end())
			{
				libs.push_back({entry.name, found->second != 0});
			}
		}

		std::sort(libs.begin(), libs.end(), [](const external_library& a, const external_library& b) { return a.name < b.name; });
		return libs;
	}
}
