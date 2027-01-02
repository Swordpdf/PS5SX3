// RPCS3-PS5: where RPCS3's files live on the console (see ps5_paths.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_paths.h"
#include "ps5_entry.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_sce.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
	// TB7: the root is the folder "rpcs3" next to the title's eboot.bin (ps5_paths.h). TB1 to TB6 kept it here, in /data, where testers
	// saw it; the first start of TB7 moves it next to eboot.bin (detail::decide_root).
	constexpr const char* c_legacy_root = "/data/rpcs3";
	// Where the title runs from, where FTP shows it (the session logger looks for the root there and in /data/rpcs3).
	constexpr const char* c_title_dir = "/data/homebrew/PPSA99303";
#ifndef RPCS3_PS5_ROOT_OVERRIDE_FILE
#define RPCS3_PS5_ROOT_OVERRIDE_FILE "/app0/rpcs3-root.txt" // the host tests point it elsewhere
#endif
	constexpr const char* c_root_override = RPCS3_PS5_ROOT_OVERRIDE_FILE;
#ifndef RPCS3_PS5_GAME_TILE_MARKER_FILE
#define RPCS3_PS5_GAME_TILE_MARKER_FILE "/app0/ps5sx3-game-tile.txt" // PS5SX3 game tiles: the helper's marker in a tile's folder
#endif
	constexpr const char* c_game_tile_marker = RPCS3_PS5_GAME_TILE_MARKER_FILE;

	std::string trim(std::string s)
	{
		const auto is_space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };

		while (!s.empty() && is_space(s.back()))
			s.pop_back();

		size_t start = 0;
		while (start < s.size() && is_space(s[start]))
			start++;

		return s.substr(start);
	}

	// The first non-empty line of a small text file, or empty.
	std::string first_line(const char* path)
	{
		const int fd = ::open(path, O_RDONLY);

		if (fd < 0)
		{
			return {};
		}

		char buf[1024];
		const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
		::close(fd);

		if (n <= 0)
		{
			return {};
		}

		buf[n] = '\0';

		for (char* line = buf; line && *line;)
		{
			char* next = std::strchr(line, '\n');

			if (next)
			{
				*next++ = '\0';
			}

			std::string t = trim(line);

			if (!t.empty())
			{
				return t;
			}

			line = next;
		}

		return {};
	}

	const ps5::paths::detail::root_decision& choice()
	{
		static const ps5::paths::detail::root_decision s_choice = ps5::paths::detail::decide_root(ps5::paths::detail::console_places());
		return s_choice;
	}

	bool is_dir(const std::string& path)
	{
		struct stat st{};
		return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
	}

	// mkdir -p with 0777 folders; false and errno on failure.
	bool make_dirs(const std::string& path)
	{
		for (size_t pos = 1; pos != std::string::npos;)
		{
			pos = path.find('/', pos);
			const std::string part = path.substr(0, pos);

			if (!part.empty() && !is_dir(part))
			{
				if (::mkdir(part.c_str(), 0777) != 0 && errno != EEXIST)
				{
					return false;
				}

				// The console's umask would leave 0755; the FTP server runs as another user.
				::chmod(part.c_str(), 0777);
			}

			if (pos != std::string::npos)
			{
				pos++;
			}
		}

		return true;
	}
}

namespace ps5::paths
{
	const std::string& root()
	{
		return choice().path;
	}

	const char* root_source()
	{
		return choice().source.c_str();
	}

	bool root_missing()
	{
		return choice().missing;
	}

	const std::string& root_wanted()
	{
		return choice().wanted;
	}

	const std::string& title_folder()
	{
		return choice().title_folder;
	}

	std::string pointer_file()
	{
		return choice().title_folder.empty() ? std::string() : choice().title_folder + "/" + detail::pointer_name;
	}

	const std::string& emulator_dir()
	{
		static const std::string s = root() + "/";
		return s;
	}

	const std::string& config_dir()
	{
		static const std::string s = root() + "/config/";
		return s;
	}

	const std::string& cache_dir()
	{
		static const std::string s = root() + "/cache/";
		return s;
	}

	const std::string& logs_dir()
	{
		static const std::string s = root() + "/logs/";
		return s;
	}

	const std::string& shaders_dir()
	{
		static const std::string s = root() + "/shaders/";
		return s;
	}

	const std::string& games_dir()
	{
		static const std::string s = root() + "/games/";
		return s;
	}

	const std::string& temp_dir()
	{
		static const std::string s = root() + "/cache/tmp/";
		return s;
	}

	const std::string& executable_dir()
	{
		static const std::string s = "/app0/";
		return s;
	}

	const std::string& executable_path()
	{
		static const std::string s = "/app0/eboot.bin";
		return s;
	}

	std::string boot_file()
	{
		return root() + "/boot.txt";
	}

	std::string ps5_config_file()
	{
		return config_dir() + "ps5.yml";
	}

	bool wait_for_root(unsigned timeout_ms)
	{
		// The folder that has to appear: the root's parent (/data), or the root itself when it has none.
		std::string parent = root();
		const size_t slash = parent.rfind('/');
		parent = slash > 0 ? parent.substr(0, slash) : parent;

		for (unsigned waited = 0;; waited += 50)
		{
			if (is_dir(parent))
			{
				return true;
			}

			if (waited >= timeout_ms)
			{
				return false;
			}

			sceKernelUsleep(50 * 1000);
		}
	}

	bool create_tree(std::string& error)
	{
		static const char* const c_folders[] = {
			"", "dev_hdd0", "dev_hdd1", "dev_flash", "games", "cache", "cache/tmp", "config", "logs", "shaders",
		};

		for (const char* folder : c_folders)
		{
			const std::string path = root() + "/" + folder;

			if (!make_dirs(path))
			{
				error = path + ": " + std::strerror(errno);
				return false;
			}
		}

		return true;
	}

	std::vector<std::string> read_boot_targets()
	{
		std::vector<std::string> targets;
		const int fd = ::open(boot_file().c_str(), O_RDONLY);

		if (fd < 0)
		{
			return targets;
		}

		std::string text;
		char buf[4096];

		// A list of programs, not a file to trust with the memory: 64 KiB is plenty.
		for (ssize_t n; text.size() < 65536 && (n = ::read(fd, buf, sizeof(buf))) > 0;)
		{
			text.append(buf, static_cast<size_t>(n));
		}

		::close(fd);

		for (size_t pos = 0; pos < text.size();)
		{
			size_t end = text.find('\n', pos);

			if (end == std::string::npos)
			{
				end = text.size();
			}

			std::string line = trim(text.substr(pos, end - pos));
			pos = end + 1;

			if (!line.empty() && line[0] != '#')
			{
				targets.push_back(std::move(line));
			}
		}

		return targets;
	}
}

namespace
{
	// A regular file of at most max_bytes, whole; false for anything else.
	bool read_small_file(const std::string& path, std::string& text, size_t max_bytes)
	{
		struct stat st{};

		if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || static_cast<size_t>(st.st_size) > max_bytes)
		{
			return false;
		}

		const int fd = ::open(path.c_str(), O_RDONLY);

		if (fd < 0)
		{
			return false;
		}

		text.clear();
		char buf[16384];

		for (ssize_t n; (n = ::read(fd, buf, sizeof(buf))) > 0;)
		{
			text.append(buf, static_cast<size_t>(n));
		}

		::close(fd);
		return true;
	}

	bool write_whole_file(const std::string& path, const std::string& text)
	{
		const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

		if (fd < 0)
		{
			return false;
		}

		size_t done = 0;

		while (done < text.size())
		{
			const ssize_t n = ::write(fd, text.data() + done, text.size() - done);

			if (n <= 0)
			{
				::close(fd);
				return false;
			}

			done += static_cast<size_t>(n);
		}

		::fchmod(fd, 0666);
		return ::close(fd) == 0;
	}

	// A character a path's name can go on with: "/data/rpcs3" is not the folder in "/data/rpcs3-ps5/..." or "/mnt/usb0/data/rpcs3".
	bool is_name_char(char c)
	{
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == '~';
	}

	// text with every whole path legacy (alone, or followed by '/'...) replaced by root; the number replaced.
	size_t replace_root(const std::string& text, const std::string& legacy, const std::string& root, std::string& out)
	{
		size_t replaced = 0;
		out.clear();
		out.reserve(text.size() + 256);

		for (size_t pos = 0;;)
		{
			const size_t hit = text.find(legacy, pos);

			if (hit == std::string::npos)
			{
				out.append(text, pos, std::string::npos);
				return replaced;
			}

			const size_t end = hit + legacy.size();
			const bool whole = (hit == 0 || (!is_name_char(text[hit - 1]) && text[hit - 1] != '/')) && (end == text.size() || !is_name_char(text[end]));

			out.append(text, pos, hit - pos);
			out += whole ? root : legacy;
			replaced += whole;
			pos = end;
		}
	}

	// The .yml and .txt files of config/ and of its folders (custom_configs/, input_configs/, ...), as paths relative to config/.
	std::vector<std::string> config_files(const std::string& config)
	{
		std::vector<std::string> files;
		std::vector<std::string> folders{""};

		for (size_t i = 0; i < folders.size(); i++)
		{
			DIR* dir = ::opendir((config + "/" + folders[i]).c_str());

			if (!dir)
			{
				continue;
			}

			while (const dirent* e = ::readdir(dir))
			{
				const std::string name = e->d_name;
				const std::string rel = folders[i] + name;
				struct stat st{};

				if (name == "." || name == ".." || ::stat((config + "/" + rel).c_str(), &st) != 0)
				{
					continue;
				}

				if (S_ISDIR(st.st_mode))
				{
					// One level of folders; the copies of an earlier move are not configuration.
					if (folders[i].empty() && name != "before-move")
					{
						folders.push_back(rel + "/");
					}
				}
				else if (S_ISREG(st.st_mode) && (name.ends_with(".yml") || name.ends_with(".txt")))
				{
					files.push_back(rel);
				}
			}

			::closedir(dir);
		}

		return files;
	}

	// After the move: the configuration files that name the old root (a game folder in ps5.yml or games.yml, a driver setting, a
	// vfs.yml path) name the new one. Each file as it was goes to config/before-move/; the new text replaces it in one rename.
	// The number of files changed. (PS5SX3 TB15: `dir` holds the config folder, which may be a copy not yet at `root`: a move's staging.)
	int fix_config_paths(const std::string& dir, const std::string& legacy, const std::string& root)
	{
		const std::string config = dir + "/config";
		int fixed = 0;

		for (const std::string& rel : config_files(config))
		{
			const std::string path = config + "/" + rel;
			std::string text, out;

			if (!read_small_file(path, text, 8u << 20) || text.find(legacy) == std::string::npos || replace_root(text, legacy, root, out) == 0)
			{
				continue;
			}

			const std::string backup = config + "/before-move/" + rel;

			if (!make_dirs(backup.substr(0, backup.rfind('/'))) || !write_whole_file(backup, text) || !write_whole_file(path + ".new", out) ||
				::rename((path + ".new").c_str(), path.c_str()) != 0)
			{
				ps5::log::warning("FS", "%s still names %s (it could not be rewritten: %s)", path.c_str(), legacy.c_str(), std::strerror(errno));
				::unlink((path + ".new").c_str());
				continue;
			}

			fixed++;
		}

		return fixed;
	}

	// PS5SX3 TB18.1: lstat() where it answers, else stat() (ps5_entry.h). lstat() alone fails for every path in the title on the console, so this
	// said "not there" to everything: the folder rpcs3 next to eboot.bin always went aside as rpcs3-before-move (one there already, with files,
	// would have failed that rename and kept the root in /data; no TB14-TB18 report shows it), and a logger switch of the old root replaced the
	// new root's own. (The root and the pointer are decided by stat(): is_dir(), is_file(), read_pointer().)
	bool exists(const std::string& path)
	{
		return ps5::entry::exists(path);
	}

	bool is_file(const std::string& path)
	{
		struct stat st{};
		return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
	}

	// The files a tester makes in logs/ to steer the session logger (session_logger/lg.h). TB6's guide said the root was the folder
	// "rpcs3" next to eboot.bin, so a tester may have made them there while the root was /data/rpcs3.
	constexpr const char* c_logger_switches[] = {"logger-no-upload", "logger-send-shelf-logs", "logger-tester-name.txt", "logger-note.txt",
		"logger-upload-url.txt"};

	// The logger's switches of from/logs that root/logs does not have, moved there; how many.
	int carry_logger_switches(const std::string& from, const std::string& root)
	{
		int carried = 0;

		for (const char* name : c_logger_switches)
		{
			const std::string src = from + "/logs/" + name;
			const std::string dst = root + "/logs/" + name;

			if (is_file(src) && !exists(dst) && make_dirs(root + "/logs") && ::rename(src.c_str(), dst.c_str()) == 0)
			{
				carried++;
			}
		}

		return carried;
	}
}

namespace ps5::paths::detail
{
	root_places console_places()
	{
		root_places places;
		places.override_file = c_root_override;
		places.app_dir = "/app0";
		places.title_dirs = {c_title_dir};
		places.legacy_root = c_legacy_root;
		places.wait_ms = 10 * 1000;
		places.mnt = "/mnt";
		places.drive_wait_ms = 3 * 1000; // (TB15: the pointer's drive, while the console mounts it)
		struct stat st{};
		places.game_tile = ::stat(c_game_tile_marker, &st) == 0; // (PS5SX3 game tiles: /app0 is there from the first instruction on)
		places.disc_tile = ::stat("/app0/ps5sx3-disc-tile.txt", &st) == 0;
		return places;
	}

	std::string find_title_folder(const std::string& app_dir, const std::vector<std::string>& title_dirs)
	{
		struct stat mine{};

		if (::stat((app_dir + "/eboot.bin").c_str(), &mine) != 0)
		{
			return {};
		}

		for (const std::string& dir : title_dirs)
		{
			// /app0 shows the folder through another file system (nullfs: its own device number, the folder's inodes).
			struct stat st{};

			if (::stat((dir + "/eboot.bin").c_str(), &st) == 0 && st.st_ino == mine.st_ino && st.st_size == mine.st_size && st.st_mtime == mine.st_mtime)
			{
				return dir;
			}
		}

		return {};
	}

	bool runs_elsewhere(const root_places& places)
	{
		const size_t slash = places.legacy_root.rfind('/');

		if (places.game_tile || !is_file(places.app_dir + "/eboot.bin") || slash == std::string::npos || slash == 0 || !is_dir(places.legacy_root.substr(0, slash)))
		{
			return false;
		}

		// A tile's eboot.bin is a copy by design. A disc's is made of the PS5SX3 in the usual folder when there is one, and the update goes there.
		if (places.disc_tile)
		{
			return std::none_of(places.title_dirs.begin(), places.title_dirs.end(), [](const std::string& dir) { return is_file(dir + "/eboot.bin"); });
		}

		return find_title_folder(places.app_dir, places.title_dirs).empty();
	}

	pointer read_pointer(const std::string& file)
	{
		pointer p;
		std::string text;

		if (!read_small_file(file, text, 65536))
		{
			return p;
		}

		p.there = true;

		for (size_t pos = 0; pos < text.size();)
		{
			size_t end = text.find('\n', pos);
			end = end == std::string::npos ? text.size() : end;
			const std::string line = trim(text.substr(pos, end - pos));
			pos = end + 1;
			const size_t eq = line.find('=');

			if (line.empty() || line[0] == '#' || eq == std::string::npos)
			{
				continue;
			}

			const std::string key = trim(line.substr(0, eq));
			std::string value = trim(line.substr(eq + 1));

			if (key == "where")
			{
				while (value.size() > 1 && value.back() == '/')
				{
					value.pop_back();
				}

				p.where = value;
			}
			else if (key == "id")
			{
				p.id = value;
			}
			else if (key == "fs")
			{
				p.fstype = value;
			}
		}

		return p;
	}

	bool write_pointer(const std::string& file, const pointer& p)
	{
		const std::string text = "# PS5SX3: where its data is (games, saves, settings, caches, logs: RPCS3's root). Settings > Library Settings >\n"
			"# Game data location, Move everything, writes it. where= console (the folder rpcs3 next to eboot.bin) or a drive's PS5SX3/rpcs3.\n"
			"# Delete this file (or write where=console) to use the console's storage again.\nwhere=" + p.where + "\nid=" + p.id + "\nfs=" + p.fstype + "\n";
		const std::string tmp = file + ".new";
		const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

		if (fd < 0)
		{
			return false;
		}

		bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
		::fchmod(fd, 0666);
		ok = ::fsync(fd) == 0 && ok;
		ok = ::close(fd) == 0 && ok;

		if (!ok || ::rename(tmp.c_str(), file.c_str()) != 0)
		{
			::unlink(tmp.c_str());
			return false;
		}

		return true;
	}

	std::vector<std::string> drive_list(const std::string& mnt)
	{
		std::vector<std::string> list;

		for (int i = 0; i < 8; i++)
		{
			list.push_back(mnt + "/usb" + std::to_string(i));
		}

		list.push_back(mnt + "/ext0");
		list.push_back(mnt + "/ext1");
		return list;
	}

	std::string data_root_on(const std::string& drive)
	{
		return drive + "/PS5SX3/rpcs3";
	}

	bool valid_data_root(const std::string& path, const std::string& mnt)
	{
		if (path.size() < 2 || path[0] != '/' || path.back() == '/')
		{
			return false;
		}

		for (size_t start = 1; start <= path.size();)
		{
			size_t end = path.find('/', start);
			end = end == std::string::npos ? path.size() : end;
			const std::string part = path.substr(start, end - start);

			if (part.empty() || part == "." || part == "..")
			{
				return false;
			}

			start = end + 1;
		}

		for (const std::string& drive : drive_list(mnt))
		{
			if (path.size() > drive.size() + 1 && path.compare(0, drive.size(), drive) == 0 && path[drive.size()] == '/')
			{
				return (path + "/").find("/PS5SX3/", drive.size()) != std::string::npos;
			}
		}

		return false;
	}

	std::string data_id_file(const std::string& root)
	{
		const size_t slash = root.rfind('/');
		return (slash == std::string::npos || slash == 0 ? std::string() : root.substr(0, slash)) + "/ps5sx3-data.txt";
	}

	std::string read_data_id(const std::string& root)
	{
		std::string text;

		if (!read_small_file(data_id_file(root), text, 4096))
		{
			return {};
		}

		for (size_t pos = 0; pos < text.size();)
		{
			size_t end = text.find('\n', pos);
			end = end == std::string::npos ? text.size() : end;
			const std::string line = trim(text.substr(pos, end - pos));
			pos = end + 1;

			if (line.starts_with("id="))
			{
				return trim(line.substr(3));
			}
		}

		return {};
	}

	bool write_data_id(const std::string& root, const std::string& id)
	{
		const std::string file = data_id_file(root);
		return write_whole_file(file + ".new", "# PS5SX3: this drive's PS5SX3 data folder (rpcs3). Its id lets PS5SX3 find it on another USB port.\nid=" + id + "\n") &&
			::rename((file + ".new").c_str(), file.c_str()) == 0;
	}

	int fix_config_paths(const std::string& dir, const std::string& old_root, const std::string& new_root)
	{
		return ::fix_config_paths(dir, old_root, new_root);
	}

	namespace
	{
		// TB15: the pointer's word, when it names a drive's root: that folder (or the one with its id on another drive), or missing. False when
		// the pointer is not there, says console, or names something that is not a root on a drive (`note` then says why, for the log).
		bool from_pointer(const root_places& places, const std::string& folder, root_decision& d, std::string& note)
		{
			const std::string file = folder + "/" + pointer_name;
			pointer p = read_pointer(file);

			if (!p.there || p.where.empty() || p.where == "console")
			{
				return false;
			}

			if (!valid_data_root(p.where, places.mnt))
			{
				note = "; " + file + " names " + p.where + ", which is not a drive's PS5SX3 folder: not used";
				return false;
			}

			// (a drive that is still being mounted: a moment for it)
			for (unsigned waited = 0; !is_dir(p.where) && waited < places.drive_wait_ms; waited += 100)
			{
				sceKernelUsleep(100 * 1000);
			}

			const auto find_id = [&]()
			{
				if (p.id.empty())
				{
					return std::string();
				}

				for (const std::string& drive : drive_list(places.mnt))
				{
					const std::string there = data_root_on(drive);

					if (there != p.where && is_dir(there) && read_data_id(there) == p.id)
					{
						return there;
					}
				}

				return std::string();
			};

			d.title_folder = folder;
			std::string found;
			std::string there_id;

			if (is_dir(p.where))
			{
				there_id = read_data_id(p.where);

				if (!p.id.empty() && !there_id.empty() && there_id != p.id)
				{
					found = find_id();
				}

				if (found.empty())
				{
					d.path = p.where;
					d.source = "on a drive, as " + file + " says (" + (p.fstype.empty() ? std::string("file system not known") : p.fstype) +
						(!p.id.empty() && !there_id.empty() && there_id != p.id ? "; its id is another one's, and no other drive has this one" : "") + ")";
					return true;
				}
			}
			else
			{
				found = find_id();
			}

			if (!found.empty())
			{
				d.path = found;
				d.followed_from = p.where;
				d.source = "found on another drive by its id: " + found + " (" + file + " named " + p.where + "; it names the new place now)";
				p.where = found;
				write_pointer(file, p);
				return true;
			}

			// The drive is not there: the console's folder for this run; nothing is made on the drive.
			d.path = folder + "/rpcs3";
			d.missing = true;
			d.wanted = p.where;
			d.source = folder + "/rpcs3 for this run: " + file + " names " + p.where + ", which is not there (its drive is not connected?); nothing is made in "
				"its place, and no game starts until it is back or the console's storage is chosen";
			return true;
		}

		root_decision decide_next_to_eboot(const root_places& places, const std::string& folder);
	}

	root_decision decide_root(const root_places& places)
	{
		// /data appears once the title is jailbroken (a moment after it starts): the places below are under it.
		const size_t slash = places.legacy_root.rfind('/');
		const std::string data = slash > 0 ? places.legacy_root.substr(0, slash) : places.legacy_root;
		bool data_waited = false;
		const auto wait_for_data = [&]()
		{
			if (!std::exchange(data_waited, true))
			{
				for (unsigned waited = 0; !is_dir(data) && waited < places.wait_ms; waited += 50)
				{
					sceKernelUsleep(50 * 1000);
				}
			}
		};

		// PS5SX3 game tiles (root_places::game_tile): PS5SX3's own folder (its eboot.bin is not this title's), then its pointer and the
		// folder next to its eboot.bin, as PS5SX3 itself decides; the tile's rpcs3-root.txt only when that folder is not there.
		if (places.game_tile && !places.title_dirs.empty())
		{
			wait_for_data();
			const std::string& folder = places.title_dirs[0];

			if (is_file(folder + "/eboot.bin"))
			{
				std::string note;

				if (root_decision d; from_pointer(places, folder, d, note))
				{
					d.source = "started from a home screen tile: " + d.source;
					return d;
				}

				root_decision d = decide_next_to_eboot(places, folder);
				d.title_folder = folder;
				d.source = "started from a home screen tile: " + d.source + note;
				return d;
			}
		}

		if (!places.override_file.empty())
		{
			std::string over = first_line(places.override_file.c_str());

			while (over.size() > 1 && over.back() == '/')
			{
				over.pop_back();
			}

			if (!over.empty() && over[0] == '/')
			{
				return {over, places.override_file};
			}
		}

		wait_for_data();

		const std::string folder = find_title_folder(places.app_dir, places.title_dirs);

		if (folder.empty())
		{
			// TB8: and why, for the log (TB7: two consoles kept /data/rpcs3, and nothing said whether their title is a package, another
			// folder, or the same eboot.bin seen through a mount that does not keep its inode).
			std::string why = places.title_dirs.empty() ? std::string("its usual folder") : places.title_dirs[0];
			struct stat mine{}, st{};

			if (::stat((places.app_dir + "/eboot.bin").c_str(), &mine) != 0)
			{
				why += " (" + places.app_dir + "/eboot.bin cannot be read)";
			}
			else if (places.title_dirs.empty() || ::stat((places.title_dirs[0] + "/eboot.bin").c_str(), &st) != 0)
			{
				why += is_dir(data) ? " (no eboot.bin there)" : " (/data is not visible)";
			}
			else
			{
				why += " (its eboot.bin is another file: " + std::to_string(st.st_size) + " bytes against " + std::to_string(mine.st_size) +
					", modified " + std::to_string(static_cast<long long>(st.st_mtime)) + " against " + std::to_string(static_cast<long long>(mine.st_mtime)) +
					", inode " + std::to_string(static_cast<unsigned long long>(st.st_ino)) + " against " + std::to_string(static_cast<unsigned long long>(mine.st_ino)) + ")";
			}

			return {places.legacy_root, places.legacy_root + ": the title does not run from " + why + ", so its files stay here"};
		}

		// TB15: the pointer (ps5_paths.h) names a root on a drive.
		std::string note;

		if (root_decision d; from_pointer(places, folder, d, note))
		{
			return d;
		}

		root_decision d = decide_next_to_eboot(places, folder);
		d.title_folder = folder;
		d.source += note;
		return d;
	}

	namespace
	{
	root_decision decide_next_to_eboot(const root_places& places, const std::string& folder)
	{
		const std::string next_to_eboot = folder + "/rpcs3";
		const bool legacy = is_dir(places.legacy_root);
		std::string aside;

		if (is_dir(next_to_eboot))
		{
			// A root there (a build has run in it: logs/boot.log) is the root, whatever /data holds.
			if (!legacy || is_file(next_to_eboot + "/logs/boot.log"))
			{
				return {next_to_eboot, legacy ? "next to eboot.bin (an older " + places.legacy_root + " is left as it is)" : "next to eboot.bin"};
			}

			// A folder no build has run in (a tester's logger switches, made there after TB6's guide) while the root is still in /data: it
			// goes aside, and /data's root takes its place.
			int error = 0;

			for (int i = 1; i <= 9 && aside.empty(); i++)
			{
				const std::string name = folder + "/rpcs3-before-move" + (i > 1 ? "-" + std::to_string(i) : std::string());

				if (exists(name))
				{
					continue;
				}

				if (::rename(next_to_eboot.c_str(), name.c_str()) == 0)
				{
					aside = name;
				}
				else
				{
					error = errno;
					break;
				}
			}

			if (aside.empty())
			{
				return {places.legacy_root, places.legacy_root + ": the folder rpcs3 next to eboot.bin, where no build has run, could not be set aside (" +
					(error ? std::strerror(error) : "rpcs3-before-move to -9 exist") + "), so this stays the root"};
			}
		}

		if (legacy)
		{
			if (::rename(places.legacy_root.c_str(), next_to_eboot.c_str()) != 0)
			{
				const int error = errno;

				// The folder set aside goes back, as it was.
				if (!aside.empty())
				{
					::rename(aside.c_str(), next_to_eboot.c_str());
				}

				return {places.legacy_root, places.legacy_root + ": it could not be moved next to eboot.bin (" + std::strerror(error) + "), so it stays the root"};
			}

			const int fixed = fix_config_paths(next_to_eboot, places.legacy_root, next_to_eboot);
			std::string source = "next to eboot.bin: moved there from " + places.legacy_root + " at this start (" +
				(fixed ? std::to_string(fixed) + " configuration file(s) named it and name the new place now; their old copies are in config/before-move)" :
					std::string("no configuration file named it)"));

			if (!aside.empty())
			{
				const int carried = carry_logger_switches(aside, next_to_eboot);
				source += "; the folder rpcs3 that was there, where no build had run, is now " + aside.substr(folder.size() + 1) + " (" +
					std::to_string(carried) + " logger switch(es) taken from it)";
			}

			return {next_to_eboot, source};
		}

		return {next_to_eboot, "next to eboot.bin (new)"};
	}
	}
}
