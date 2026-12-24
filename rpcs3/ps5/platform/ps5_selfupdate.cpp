// PS5SX3 TB10: updating PS5SX3 itself (see ps5_selfupdate.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_selfupdate.h"
#include "ps5/platform/ps5_testbuild.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Utilities/File.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <vector>

namespace ps5::selfupdate
{
	namespace
	{
		// PS5SX3 TB25: the texts the installer and publish.py find this build by in eboot.bin (ps5_testbuild.h), kept in the binary
		// whatever the code around them does: "PS5SX3 TEST BUILD 25" (the number every installer compares) and, for a version build
		// (PS5SX3_RELEASE_NAMING 1), "PS5SX3 VERSION 1.0".
		[[gnu::used, gnu::retain]] const char k_build_markers[] = PS5SX3_TEST_BUILD_TEXT "\0" PS5SX3_VERSION_MARKER;

		// The ELF loader's port (elfldr's, etaHEN's: the one every PS5 payload is sent to; ps5_toast.cpp sends the toast relay there).
		constexpr u16 k_loader_port = 9021;

		constexpr usz k_manifest_max = 64 * 1024;
	}

	std::string manifest_url(bool* overridden)
	{
		if (overridden)
		{
			*overridden = false;
		}

		const std::string file = ps5::paths::config_dir() + "update-url.txt";

		if (const fs::file f(file); f)
		{
			const std::string url = url_from_override(f.to_string());

			if (!url.empty())
			{
				if (overridden)
				{
					*overridden = true;
				}

				return url;
			}

			ps5::log::warning("UPDATE", "%s holds no https:// address: the usual latest.json is read", file.c_str());
		}

		return k_manifest_url;
	}

	std::string this_build()
	{
		return PS5SX3_VERSION;
	}

	check_result check(const std::function<bool()>& cancelled)
	{
		check_result out;
		out.url = manifest_url(&out.overridden);
		const auto start = std::chrono::steady_clock::now();
		std::string body;
		int status = 0;
		std::string error;

		if (!ps5::updates::fetch_https(out.url, k_manifest_max, body, status, error, cancelled))
		{
			out.result = check_result::kind::error;
			out.error = status == 404 ? "no build is published yet (the update server has no latest.json)" : error;
		}
		else if (!parse_manifest(body, out.latest, out.error))
		{
			out.result = check_result::kind::error;
		}
		else
		{
			const int cmp = compare_builds(PS5SX3_TEST_BUILD, PS5SX3_TEST_BUILD_HOTFIX, out.latest.number, out.latest.hotfix);
			out.result = cmp < 0 ? check_result::kind::available : cmp == 0 ? check_result::kind::current : check_result::kind::newer;
		}

		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		if (out.result == check_result::kind::error)
		{
			ps5::log::warning("UPDATE", "update check (%s%s): %s (%.1f s)", out.url.c_str(), out.overridden ? ", from config/update-url.txt" : "",
				out.error.c_str(), seconds);
		}
		else
		{
			ps5::log::info("UPDATE", "update check (%s%s): latest %s (%llu bytes, sha256 %s, %s), this build %s: %s (%.1f s)", out.url.c_str(),
				out.overridden ? ", from config/update-url.txt" : "", out.latest.build.c_str(), static_cast<unsigned long long>(out.latest.size),
				out.latest.sha256.c_str(), out.latest.zip.c_str(), this_build().c_str(),
				out.result == check_result::kind::available ? "an update is available" : out.result == check_result::kind::current ? "up to date" : "this build is newer",
				seconds);
		}

		return out;
	}

	std::string installer_path()
	{
		if (const char* path = std::getenv("PS5_INSTALLER_ELF"); path && *path)
		{
			return path;
		}

		return ps5::paths::executable_dir() + "PS5SX3-Installer.elf";
	}

	start_result start_installer(const std::string& url, bool overridden, std::string& detail)
	{
		const std::string path = installer_path();
		std::vector<u8> elf;

		if (const fs::file f(path); f && f.size() > 0 && f.size() < (64u << 20))
		{
			elf.resize(static_cast<usz>(f.size()));

			if (f.read_at(0, elf.data(), elf.size()) != elf.size())
			{
				elf.clear();
			}
		}

		if (elf.empty())
		{
			detail = path + " is not there or cannot be read";
			ps5::log::error("UPDATE", "the installer: %s", detail.c_str());
			return start_result::no_installer;
		}

		launch_args args;
		args.relaunch = true;
		args.app_pid = static_cast<s32>(::getpid());
		args.app_build = PS5SX3_TEST_BUILD;
		args.app_hotfix = PS5SX3_TEST_BUILD_HOTFIX;
		// The fast variant always hands over the list it reads (latest-fast.json), so that whichever installer is next to it installs the fast
		// build; the normal build only an address from config/update-url.txt (the installer reads latest.json by itself).
		args.manifest_url = overridden || PS5SX3_TEST_BUILD_VARIANT[0] ? url : std::string();

		if (!fill_launch_block(elf, args, detail))
		{
			ps5::log::error("UPDATE", "the installer %s: %s", path.c_str(), detail.c_str());
			return start_result::bad_installer;
		}

		u16 port = k_loader_port;

		if (const char* p = std::getenv("PS5_ELF_LOADER_PORT"); p && *p)
		{
			port = static_cast<u16>(std::strtoul(p, nullptr, 10));
		}

		const int fd = ::socket(AF_INET, SOCK_STREAM, 0);

		if (fd < 0)
		{
			detail = fmt::format("no socket (errno %d)", errno);
			ps5::log::error("UPDATE", "the installer: %s", detail.c_str());
			return start_result::send_failed;
		}

		// Every wait ends after 2 s; the loader on the console's own address answers or refuses at once.
		timeval tv{};
		tv.tv_sec = 2;
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(port);
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

		if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
		{
			detail = fmt::format("no ELF loader on 127.0.0.1:%u (errno %d)", port, errno);
			ps5::log::warning("UPDATE", "the installer was not started: %s", detail.c_str());
			::close(fd);
			return start_result::no_loader;
		}

		for (usz sent = 0; sent < elf.size();)
		{
			const ssize_t n = ::send(fd, elf.data() + sent, elf.size() - sent, 0);

			if (n <= 0)
			{
				if (n < 0 && errno == EINTR)
				{
					continue;
				}

				detail = fmt::format("the loader stopped taking the installer after %u of %u bytes (errno %d)", sent, elf.size(), errno);
				ps5::log::error("UPDATE", "the installer: %s", detail.c_str());
				::close(fd);
				return start_result::send_failed;
			}

			sent += static_cast<usz>(n);
		}

		// The end of the ELF for the loader. The connection is not waited on: the installer runs until PS5SX3 has closed (it waits for that),
		// and the loader keeps the connection while it runs.
		::shutdown(fd, SHUT_WR);
		::close(fd);
		ps5::log::stage("update: the installer (%s, %zu bytes) went to the ELF loader on 127.0.0.1:%u for latest.json %s; PS5SX3 closes now", path.c_str(),
			elf.size(), static_cast<unsigned>(port), url.c_str());
		detail.clear();
		return start_result::started;
	}
}
