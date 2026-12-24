// PS5SX3 TB10: updating PS5SX3 itself (Settings > System Update).
//
// check() reads latest.json from the update Worker (tools/ps5/update-worker; the address is k_manifest_url, or the first https:// line of
// <root>/config/update-url.txt for testing) over HTTPS with the game updates' client (ps5_updates.h, fetch_https: Mozilla's CA list), and
// compares the build it names with this one (PS5SX3_TEST_BUILD and PS5SX3_TEST_BUILD_HOTFIX, ps5_testbuild.h).
//
// To install, start_installer() reads the installer the title ships (/app0/PS5SX3-Installer.elf, from tools/ps5/installer; GPL-3.0-or-later,
// a program of its own, never linked into the title), fills in its launch block (ps5_selfupdate_manifest.h: start PS5SX3 again when done,
// this process's pid, and the latest.json read when it is not the usual one), and streams it to the console's ELF loader on 127.0.0.1:9021,
// the way the toast relay goes there (ps5_toast.cpp). The title then closes; the installer waits until it is gone, downloads the zip, checks
// its size and SHA-256, installs it (never touching <app>/rpcs3, the person's games, saves and settings) and starts PS5SX3 again.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/platform/ps5_selfupdate_manifest.h"
#include "ps5/platform/ps5_testbuild.h"

#include <functional>
#include <string>

namespace ps5::selfupdate
{
	// latest.json, or latest-fast.json for the fast variant (PS5SX3_MANIFEST_NAME): a person who installed the fast build keeps getting
	// fast builds and nobody else sees them (publish.py --channel fast writes that list).
	constexpr const char* k_manifest_url = "https://ps5sx3-updates.ps5sx2.workers.dev/" PS5SX3_MANIFEST_NAME;

	// The latest.json the check reads: <root>/config/update-url.txt's address when it has one (`overridden` says so), else k_manifest_url.
	std::string manifest_url(bool* overridden = nullptr);

	// This build as people see it: "TB25", "TB25.1", or a version build's "1.0", "1.0.1" (PS5SX3_VERSION).
	std::string this_build();

	struct check_result
	{
		enum class kind
		{
			error,     // latest.json could not be read or is not usable (`error` says why)
			current,   // this build is the latest
			newer,     // this build is newer than the latest (a build not published yet)
			available  // `latest` is newer than this build
		};

		kind result = kind::error;
		manifest latest;
		std::string error;
		std::string url;         // the latest.json that was read
		bool overridden = false; // ... from config/update-url.txt
	};

	// Blocks for the request (a few seconds; run it on a thread of its own). Logged.
	check_result check(const std::function<bool()>& cancelled);

	// The installer the title ships: "/app0/PS5SX3-Installer.elf" (the host harness: $PS5_INSTALLER_ELF).
	std::string installer_path();

	enum class start_result
	{
		started,      // the loader took the whole ELF: the title should close now
		no_installer, // the title has no installer (or it cannot be read)
		bad_installer,// it is not the installer this title fills in (`detail` says why)
		no_loader,    // nothing answered on 127.0.0.1:9021 (no jailbreak with an ELF loader)
		send_failed   // the loader stopped taking it (`detail` says how far it got)
	};

	// Sends the installer to the ELF loader for an install of the latest.json at `url` (`overridden`: hand that address to the installer).
	// Logged. The loader's port is 9021 ($PS5_ELF_LOADER_PORT in the host harness's tests).
	start_result start_installer(const std::string& url, bool overridden, std::string& detail);
}
