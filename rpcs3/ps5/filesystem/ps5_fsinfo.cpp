// RPCS3-PS5: what the console says about the file systems the title's files are on (see ps5_fsinfo.h).
//
// Only statvfs() is used, on the console too: statfs(), fstatfs() and getfsstat() (the calls that name a file system's type, its mount
// flags and its read and write counters) are in libkernel_sys, a module a title's process does not have, and an import from it keeps
// the title from starting (tools/ps5/link-title.sh; tools/ps5/check-imports.sh fails a build that has one).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/filesystem/ps5_fsinfo.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>

namespace ps5::fsinfo
{
	namespace
	{
		std::string size_text(unsigned long long bytes)
		{
			char text[48];

			if (bytes >= (1ull << 30))
			{
				std::snprintf(text, sizeof(text), "%.1f GB", static_cast<double>(bytes) / static_cast<double>(1ull << 30));
			}
			else if (bytes >= (1ull << 20))
			{
				std::snprintf(text, sizeof(text), "%.1f MB", static_cast<double>(bytes) / static_cast<double>(1ull << 20));
			}
			else
			{
				std::snprintf(text, sizeof(text), "%llu B", bytes);
			}

			return text;
		}

		std::string line_for(const struct statvfs& sv)
		{
			char text[400];
			const unsigned long long block = sv.f_frsize ? sv.f_frsize : sv.f_bsize;

			// TB19.8: a title's statvfs() gives file system id 0 and the same 64 GB total, 16 GB free for every place on every console (TB19.7:
			// 400 reports of 400, a console with 633 GB free among them): said so, so that the line is not read as the drive's room.
			const bool fixed = sv.f_fsid == 0;
			std::snprintf(text, sizeof(text), "file system id 0x%llx; block %llu, preferred transfer size %llu; %s total, %s free%s; %s%s; file names up to %llu bytes",
				static_cast<unsigned long long>(sv.f_fsid), block, static_cast<unsigned long long>(sv.f_bsize), size_text(static_cast<unsigned long long>(sv.f_blocks) * block).c_str(),
				size_text(static_cast<unsigned long long>(sv.f_bavail) * block).c_str(), fixed ? " (a title's statvfs() answer, the same on every console: the PS5SX3 Helper measures the room)" : "",
				(sv.f_flag & ST_RDONLY) ? "read-only" : "writable", (sv.f_flag & ST_NOSUID) ? ", nosuid" : "", static_cast<unsigned long long>(sv.f_namemax));
			return text;
		}
	}

	listing list_folder(const std::string& path)
	{
		listing l;
		DIR* const d = ::opendir(path.c_str());

		if (!d)
		{
			l.error = errno;
			return l;
		}

		for (;;)
		{
			errno = 0;
			const dirent* const e = ::readdir(d);

			if (!e)
			{
				l.error = errno;
				break;
			}

			l.raw++;

			if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0)
			{
				continue;
			}

			l.entries++;
			struct stat st;

			// (as fs::dir asks about each entry)
			if (::fstatat(::dirfd(d), e->d_name, &st, 0) == 0)
			{
				l.known++;
			}

			if (l.entries >= 1000)
			{
				break; // enough to see that it lists
			}
		}

		::closedir(d);
		return l;
	}

	std::string listing_problem(const listing& l)
	{
		if (l.error)
		{
			return std::string("does not list: ") + std::strerror(l.error) + " (errno " + std::to_string(l.error) + ")";
		}

		if (l.entries && !l.known)
		{
			return "lists " + std::to_string(l.entries) + " entries and not one of them can be asked about";
		}

		return {};
	}

	counters read_counters(const std::string&)
	{
		// The kernel keeps them per mount (statfs() has them), and statfs() is out of a title's reach: see the top of this file.
		return {};
	}

	std::string write_kinds(const counters& before, const counters& after)
	{
		if (!before.ok || !after.ok)
		{
			return {};
		}

		char text[200];
		std::snprintf(text, sizeof(text), "the mount counted %llu synchronous and %llu asynchronous writes, %llu synchronous and %llu asynchronous reads",
			static_cast<unsigned long long>(after.sync_writes - before.sync_writes), static_cast<unsigned long long>(after.async_writes - before.async_writes),
			static_cast<unsigned long long>(after.sync_reads - before.sync_reads), static_cast<unsigned long long>(after.async_reads - before.async_reads));
		return text;
	}

	std::string describe(const std::string& path, bool even_if_missing)
	{
		struct stat st;

		if (stat(path.c_str(), &st) != 0)
		{
			return even_if_missing ? std::string("not there: ") + std::strerror(errno) : std::string{};
		}

		struct statvfs sv;

		if (statvfs(path.c_str(), &sv) != 0)
		{
			return std::string("statvfs failed: ") + std::strerror(errno);
		}

		return line_for(sv);
	}

	long long free_bytes(const std::string& path)
	{
		struct statvfs sv;

		if (statvfs(path.c_str(), &sv) != 0)
		{
			return -1;
		}

		return static_cast<long long>(sv.f_bavail) * static_cast<long long>(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
	}

	void log_paths()
	{
		struct place
		{
			std::string label;
			std::string path;
			bool always;
		};

		std::vector<place> places = {
			{"the title's root", ps5::paths::root(), true},
			{"dev_hdd0", ps5::paths::emulator_dir() + "dev_hdd0", true},
			{"games", ps5::paths::games_dir(), false},
			{"cache", ps5::paths::cache_dir(), false},
			{"/data", "/data", false},
			{"/user", "/user", false},
			{"/app0", "/app0", false},
			{"/tmp", "/tmp", false},
			{"/system_tmp", "/system_tmp", false},
			{"/mnt/ext0", "/mnt/ext0", false},
			{"/mnt/ext1", "/mnt/ext1", false},
		};

		for (int i = 0; i < 8; i++)
		{
			places.push_back({"/mnt/usb" + std::to_string(i), "/mnt/usb" + std::to_string(i), false});
		}

		for (const place& p : places)
		{
			const std::string text = describe(p.path, p.always);

			if (!text.empty())
			{
				ps5::log::info("FS", "%s (%s): %s", p.label.c_str(), p.path.c_str(), text.c_str());
			}
		}

		// PS5SX3 TB26: how many entries each of them lists. TB25 read every folder as empty, so no game showed, and nothing in the log said so.
		std::string counts;
		bool root_lists = true;

		for (const place& p : places)
		{
			struct stat st;

			if (p.path == "/app0" || stat(p.path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
			{
				continue;
			}

			const listing l = list_folder(p.path);
			const std::string problem = listing_problem(l);

			if (!problem.empty())
			{
				ps5::log::error("FS", "%s (%s) %s", p.label.c_str(), p.path.c_str(), problem.c_str());
				root_lists = root_lists && &p != &places.front();
				continue;
			}

			counts += (counts.empty() ? "" : ", ") + p.label + " " + std::to_string(l.entries) + (l.entries >= 1000 ? "+" : "") +
				(l.known < l.entries ? " (" + std::to_string(l.entries - l.known) + " of them cannot be asked about)" : "");
		}

		ps5::log::info("FS", "folders list their entries: %s", counts.empty() ? "none" : counts.c_str());

		if (!root_lists)
		{
			ps5::log::error("FS", "PS5SX3 cannot list its own folder: games, saves and settings will look as if they were not there");
		}
	}

	void log_mounts()
	{
		// A title cannot read the mount table (getmntinfo() and getfsstat() are in libkernel_sys), so this asks about the usual places of
		// the console's file systems, from the root down to the USB drives, and tells each file system once: places with the same id are
		// on the same file system.
		static const char* const places[] = {"/", "/data", "/user", "/app0", "/hostapp", "/system", "/system_ex", "/system_data", "/system_tmp", "/tmp", "/dev", "/preinst", "/update",
			"/persistent", "/download0", "/av_contents", "/mnt", "/mnt/sandbox", "/mnt/disc", "/mnt/hdd0", "/mnt/ext0", "/mnt/ext1", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4",
			"/mnt/usb5", "/mnt/usb6", "/mnt/usb7"};

		std::vector<unsigned long long> seen;
		int found = 0;

		for (const char* place : places)
		{
			struct statvfs sv;

			if (statvfs(place, &sv) != 0)
			{
				continue;
			}

			const unsigned long long id = static_cast<unsigned long long>(sv.f_fsid);
			bool known = false;

			for (const unsigned long long s : seen)
			{
				known = known || s == id;
			}

			if (known)
			{
				continue;
			}

			seen.push_back(id);
			ps5::log::info("FS", "  file system %d (first found through %s): %s", found++, place, line_for(sv).c_str());
		}

		ps5::log::info("FS", "%d distinct file system(s) among the %zu places asked about (a title cannot read the mount table itself)", found,
			sizeof(places) / sizeof(places[0]));
	}
}
