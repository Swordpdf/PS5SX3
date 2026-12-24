// RPCS3-PS5 (PS5SX3 TB15): the root on a drive, its move (see ps5_rootloc.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_rootloc.h"
#include "ps5_paths.h"

#include <cerrno>
#include <cstdio>
#include <cstring>

#include <sys/stat.h>
#include <unistd.h>

namespace ps5::rootloc
{
	namespace
	{
		std::string strip(std::string s)
		{
			while (s.size() > 1 && s.back() == '/')
			{
				s.pop_back();
			}

			return s;
		}
	}

	std::string console_root(const std::string& title_folder)
	{
		return strip(title_folder) + "/rpcs3";
	}

	std::string root_on(const std::string& drive)
	{
		return ps5::paths::detail::data_root_on(strip(drive));
	}

	ps5::hdd0::config_files files(const std::string& title_folder, const ps5::hdd0::drives& d)
	{
		const std::string t = strip(title_folder);
		ps5::hdd0::config_files cfg{t + "/rpcs3-location-move.txt", t + "/rpcs3-location-move-done.txt", t + "/" + ps5::paths::detail::pointer_name, {}, d};
		cfg.folder_name = "rpcs3";

		// What changes while the copy runs: the logs (the title's, the helper's), the shelf's own state.
		cfg.live = {"logs/", "config/launcher.txt"};

		// The copy's configuration names its new place (games.yml, ps5.yml's Game Folders, vfs.yml, a game data move's record ...), and so
		// does the helper's record of its disc copies (logs/disc-copies.txt: "<ID> <folder>"); the helper's pid file stays behind (the
		// helper of the old root leaves by itself, and the title starts one in the new root at once).
		cfg.before_switch = [](const std::string& staging, const ps5::hdd0::move_job& job, std::string& error)
		{
			(void)error;
			const std::string from = strip(job.from), to = strip(job.to);
			ps5::paths::detail::fix_config_paths(staging, from, to);
			::unlink((staging + "/logs/ps5sx3-helper.pid").c_str());
			const std::string copies = staging + "/logs/disc-copies.txt";

			if (std::FILE* f = std::fopen(copies.c_str(), "rb"))
			{
				std::string text, out;
				char buf[4096];

				for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < (1u << 20);)
				{
					text.append(buf, n);
				}

				std::fclose(f);

				for (size_t pos = 0; pos < text.size();)
				{
					size_t end = text.find('\n', pos);
					end = end == std::string::npos ? text.size() : end;
					std::string line = text.substr(pos, end - pos);
					pos = end + 1;
					const size_t space = line.find(' ');

					if (space != std::string::npos)
					{
						const std::string folder = line.substr(space + 1);

						if (folder == from || folder.starts_with(from + "/"))
						{
							line = line.substr(0, space + 1) + to + folder.substr(from.size());
						}
					}

					out += line + "\n";
				}

				if (std::FILE* w = std::fopen((copies + ".new").c_str(), "wb"))
				{
					const bool ok = std::fwrite(out.data(), 1, out.size(), w) == out.size();

					if (std::fclose(w) == 0 && ok)
					{
						std::rename((copies + ".new").c_str(), copies.c_str());
					}
				}
			}

			return true;
		};

		const std::string pointer = cfg.choice;
		cfg.on_switch = [pointer](const ps5::hdd0::move_job& job, std::string& error)
		{
			if (!job.to_console && !ps5::paths::detail::write_data_id(strip(job.to), job.id))
			{
				error = ps5::paths::detail::data_id_file(strip(job.to)) + ": " + std::strerror(errno);
				return false;
			}

			ps5::paths::detail::pointer p;
			p.where = job.to_console ? "console" : strip(job.to);
			p.id = job.id;
			p.fstype = job.fstype;

			if (!ps5::paths::detail::write_pointer(pointer, p))
			{
				error = pointer + ": " + std::strerror(errno);
				return false;
			}

			return true;
		};

		return cfg;
	}

	std::string why_not(const std::string& title_folder, const std::string& root, bool root_missing, const std::string& hdd0_journal, const ps5::hdd0::drives& d)
	{
		const std::string r = strip(root);

		if (title_folder.empty() || (r != console_root(title_folder) && !ps5::paths::detail::valid_data_root(r, d.mnt)))
		{
			return "The PS5SX3 data's place is set by rpcs3-root.txt, or PS5SX3 does not run from its usual folder: it cannot be moved from here.";
		}

		if (root_missing)
		{
			return "The drive with your PS5SX3 data is not connected: there is nothing to move. Connect it, or use the console's storage.";
		}

		if (const ps5::hdd0::pending p = ps5::hdd0::read_pending({hdd0_journal, {}, {}, {}, d}); p.any && p.step == "copy")
		{
			return "A move of the game data did not finish: go on with it, or start it empty somewhere, first.";
		}

		return {};
	}

	ps5::hdd0::move_result move(const ps5::hdd0::move_job& job, const std::string& title_folder, ps5::hdd0::copier& c,
		const std::function<void(const ps5::hdd0::move_progress&)>& progress, const std::atomic<bool>& stop, const ps5::hdd0::drives& d,
		std::function<long long(const std::string&)> free_space, const std::string& root_for_sizes)
	{
		ps5::hdd0::config_files cfg = files(title_folder, d);
		cfg.free_space = std::move(free_space);
		cfg.root_for_sizes = root_for_sizes;
		return ps5::hdd0::move(job, cfg, c, progress, stop);
	}

	ps5::hdd0::pending read_pending(const std::string& title_folder)
	{
		return ps5::hdd0::read_pending(files(title_folder));
	}

	bool confirm_switch(const std::string& title_folder, const std::string& current_root)
	{
		return !title_folder.empty() && ps5::hdd0::confirm_switch(files(title_folder), current_root);
	}

	bool cleanup(const std::string& title_folder, const std::string& current_root, const std::function<void(uint64_t files)>& progress,
		const std::atomic<bool>& stop, std::string& error, const ps5::hdd0::drives& d)
	{
		return title_folder.empty() || ps5::hdd0::cleanup(files(title_folder, d), current_root, progress, stop, error);
	}

	bool use_console(const std::string& title_folder, std::string& error)
	{
		if (title_folder.empty())
		{
			error = "the title's folder is not known";
			return false;
		}

		const ps5::hdd0::config_files cfg = files(title_folder);
		const ps5::hdd0::pending p = ps5::hdd0::read_pending(cfg);
		const std::atomic<bool> never{false};

		// A copy that stopped: given up ("<to>.moving" deleted). A switched move: its record goes (the old folder is the console's root again,
		// or another drive's: kept). A cleanup that waits: its record goes too (nothing is deleted).
		if (p.any)
		{
			ps5::hdd0::discard(cfg, never);
			::unlink(cfg.journal.c_str());
			::unlink(cfg.done_list.c_str());
		}

		ps5::paths::detail::pointer ptr = ps5::paths::detail::read_pointer(cfg.choice);
		ptr.where = "console";

		if (!ps5::paths::detail::write_pointer(cfg.choice, ptr))
		{
			error = cfg.choice + ": " + std::strerror(errno);
			return false;
		}

		return true;
	}
}
