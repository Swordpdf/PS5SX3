// RPCS3-PS5 (PS5SX3 TB14): where the game data folder is (see ps5_hdd0.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_hdd0.h"
#include "ps5_entry.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace ps5::hdd0
{
	namespace
	{
		constexpr const char* c_ps5sx3 = "PS5SX3";
		constexpr const char* c_console_vfs = "$(EmulatorDir)dev_hdd0/";
		constexpr uint64_t c_room = 64ull << 20;          // left free on the drive after the move
		constexpr uint64_t c_batch_bytes = 256ull << 20;  // a batch of the copy: synced, then written in the done list
		constexpr size_t c_batch_files = 512;
		constexpr uint64_t c_full_check = 16ull << 20;    // files up to this are compared whole; bigger ones by eight pieces of 1 MiB

		// PS5SX3 TB14.1: the test's stand-ins (ps5_hdd0.h test::set_flags) for what the console's file calls did.
		std::atomic<int> g_test_flags{0};

		int lstat_(const std::string& path, struct stat* st)
		{
			if (g_test_flags.load() & test::no_lstat)
			{
				errno = ENOSYS;
				return -1;
			}

			return ::lstat(path.c_str(), st);
		}

		int stat_(const std::string& path, struct stat* st)
		{
			const int r = ::stat(path.c_str(), st);

			if (r == 0 && (g_test_flags.load() & test::odd_mode))
			{
				st->st_mode = (st->st_mode & ~S_IFMT) | S_IFIFO;
			}

			return r;
		}

		// TB14.1: a folder by stat(), or one that opens as a folder (a mode the console does not fill in is no answer).
		bool is_dir(const std::string& path)
		{
			struct stat st{};

			if (stat_(path, &st) == 0 && S_ISDIR(st.st_mode))
			{
				return true;
			}

			if (DIR* d = ::opendir(path.c_str()))
			{
				::closedir(d);
				return true;
			}

			return false;
		}

		// TB14.1: something is at `path`, by any of three calls (TB14 asked lstat() alone).
		bool exists(const std::string& path)
		{
			struct stat st{};
			return stat_(path, &st) == 0 || lstat_(path, &st) == 0 || ::access(path.c_str(), F_OK) == 0;
		}

		std::string trim(std::string s)
		{
			const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };

			while (!s.empty() && space(s.back()))
			{
				s.pop_back();
			}

			size_t at = 0;

			while (at < s.size() && space(s[at]))
			{
				at++;
			}

			return s.substr(at);
		}

		std::string lower(std::string s)
		{
			for (char& c : s)
			{
				if (c >= 'A' && c <= 'Z')
				{
					c = static_cast<char>(c - 'A' + 'a');
				}
			}

			return s;
		}

		std::string strip_slashes(std::string s)
		{
			while (s.size() > 1 && s.back() == '/')
			{
				s.pop_back();
			}

			return s;
		}

		std::string parent_of(const std::string& path)
		{
			const size_t slash = path.rfind('/');
			return slash == std::string::npos || slash == 0 ? std::string("/") : path.substr(0, slash);
		}

		std::string name_of(const std::string& path)
		{
			const size_t slash = path.rfind('/');
			return slash == std::string::npos ? path : path.substr(slash + 1);
		}

		bool read_text(const std::string& path, std::string& text, size_t max = 1u << 20)
		{
			const int fd = ::open(path.c_str(), O_RDONLY);

			if (fd < 0)
			{
				return false;
			}

			text.clear();
			char buf[8192];

			for (ssize_t n; text.size() < max && (n = ::read(fd, buf, sizeof(buf))) > 0;)
			{
				text.append(buf, static_cast<size_t>(n));
			}

			::close(fd);
			return true;
		}

		// A new file next to `path`, synced, renamed over it (mode 0666: FTP manages these files too).
		bool write_text(const std::string& path, const std::string& text)
		{
			const std::string tmp = path + ".new";
			const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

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
					::unlink(tmp.c_str());
					return false;
				}

				done += static_cast<size_t>(n);
			}

			::fchmod(fd, 0666);
			::fsync(fd);

			if (::close(fd) != 0 || ::rename(tmp.c_str(), path.c_str()) != 0)
			{
				::unlink(tmp.c_str());
				return false;
			}

			return true;
		}

		// key=value lines.
		std::string value_of(const std::string& text, const std::string& key)
		{
			for (size_t pos = 0; pos < text.size();)
			{
				size_t end = text.find('\n', pos);
				end = end == std::string::npos ? text.size() : end;
				const std::string line = trim(text.substr(pos, end - pos));
				pos = end + 1;

				if (line.size() > key.size() && line.compare(0, key.size(), key) == 0 && line[key.size()] == '=')
				{
					return trim(line.substr(key.size() + 1));
				}
			}

			return {};
		}

		// mkdir -p (folders 0777).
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

					::chmod(part.c_str(), 0777);
				}

				if (pos != std::string::npos)
				{
					pos++;
				}
			}

			return true;
		}

		// The length of the drive at the start of `path` (<mnt>/usb<0-7> or <mnt>/ext<0-9>, then '/' or the end), or 0.
		size_t mnt_drive_len(const std::string& path, const std::string& mnt)
		{
			if (path.size() < mnt.size() + 5 || path.compare(0, mnt.size(), mnt) != 0 || path[mnt.size()] != '/')
			{
				return 0;
			}

			const char* d = path.c_str() + mnt.size() + 1;

			if ((std::strncmp(d, "usb", 3) == 0 && d[3] >= '0' && d[3] <= '7') || (std::strncmp(d, "ext", 3) == 0 && d[3] >= '0' && d[3] <= '9'))
			{
				if (d[4] == '/' || d[4] == '\0')
				{
					return mnt.size() + 5;
				}
			}

			return 0;
		}

		bool clean_parts(const std::string& path)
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

			return true;
		}

		struct entry
		{
			std::string rel;
			uint64_t size = 0;
			int64_t mtime = 0; // when it was last written (0: not known)
		};

		// A folder's names (not "." and "..") with what readdir() says of their type (DT_UNKNOWN when it does not say). False when the folder
		// does not open or does not list to its end.
		bool read_names(const std::string& dir, std::vector<std::pair<std::string, unsigned char>>& names)
		{
			names.clear();
			DIR* d = ::opendir(dir.c_str());

			if (!d)
			{
				return false;
			}

			// PS5SX3 TB26: a listing that ends in an error is not a folder's end: it does not read, and nothing is moved or deleted on its word.
			int error = 0;

			for (;;)
			{
				errno = 0;
				const dirent* const e = (g_test_flags.load() & test::no_listing) ? nullptr : ::readdir(d);

				if (!e)
				{
					error = errno;
					break;
				}

				const std::string name = e->d_name;

				if (name != "." && name != "..")
				{
#ifdef DT_UNKNOWN
					const unsigned char type = (g_test_flags.load() & test::unknown_dtype) ? static_cast<unsigned char>(DT_UNKNOWN) : e->d_type;
#else
					const unsigned char type = 0;
#endif
					names.emplace_back(name, type);
				}
			}

			::closedir(d);
			std::sort(names.begin(), names.end());
			errno = error;
			return error == 0;
		}

		enum class kind { file, folder, link, other, unreadable };

		// PS5SX3 TB14.1: what an entry is, never "nothing" for an entry that is there. TB14 asked lstat() alone and left out every entry it did not
		// answer for: on the console the game data folder was walked as empty. Now: a link by readdir()'s type or lstat(); then stat(); when its
		// mode says neither file nor folder (or stat fails), readdir()'s type, then whether it opens as a folder, then as a file (its size from
		// fstat() or its end). What none of them can tell is unreadable: the walk that meets it fails.
		// PS5SX3 TB18.1: a link by readdir()'s type, lstat(), or (neither answering) realpath() (ps5_entry.h is_link()), as the second walk and
		// the deletion ask it: lstat() fails for every path in the title on the console.
		kind classify(const std::string& path, unsigned char type, uint64_t& size, int64_t& mtime)
		{
			size = 0;
			mtime = 0;

			if (ps5::entry::is_link(path, type) == ps5::entry::link_answer::yes)
			{
				return kind::link;
			}

			struct stat st{};

			if (stat_(path, &st) == 0)
			{
				if (S_ISDIR(st.st_mode))
				{
					return kind::folder;
				}

				if (S_ISREG(st.st_mode))
				{
					size = static_cast<uint64_t>(st.st_size);
					mtime = static_cast<int64_t>(st.st_mtime);
					return kind::file;
				}
			}

#ifdef DT_DIR
			if (type == DT_DIR)
			{
				return kind::folder;
			}
#endif
			if (DIR* d = ::opendir(path.c_str()))
			{
				::closedir(d);
				return kind::folder;
			}

			const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);

			if (fd >= 0)
			{
				struct stat fs{};
				bool regular = ::fstat(fd, &fs) == 0 && S_ISREG(fs.st_mode) && !(g_test_flags.load() & test::odd_mode);
				const off_t end = regular ? static_cast<off_t>(fs.st_size) : ::lseek(fd, 0, SEEK_END);
				::close(fd);
#ifdef DT_REG
				regular = regular || type == DT_REG || type == DT_UNKNOWN;
#else
				regular = true;
#endif
				if (regular && end >= 0)
				{
					size = static_cast<uint64_t>(end);
					mtime = static_cast<int64_t>(fs.st_mtime);
					return kind::file;
				}

				return kind::other;
			}

#ifdef DT_UNKNOWN
			if (type != DT_UNKNOWN && type != DT_REG)
			{
				return kind::other; // (a socket, a device: not game data)
			}
#endif
			return kind::unreadable;
		}

		// The folders (parents first) and files under `dir`, as paths relative to it; links and others counted in `skipped`. False when a folder
		// does not open or an entry cannot be told (`problem` names it): nothing is left out without a word.
		bool scan_tree(const std::string& dir, std::vector<std::string>& folders, std::vector<entry>& files, uint64_t& skipped, std::string* problem = nullptr)
		{
			std::vector<std::string> todo{""};
			std::vector<std::pair<std::string, unsigned char>> names;

			for (size_t i = 0; i < todo.size(); i++)
			{
				const std::string here = todo[i].empty() ? dir : dir + "/" + todo[i];

				if (!read_names(here, names))
				{
					if (problem)
					{
						*problem = here + " does not open: " + std::strerror(errno);
					}

					return false;
				}

				for (const auto& [name, type] : names)
				{
					const std::string rel = todo[i].empty() ? name : todo[i] + "/" + name;

					if (g_test_flags.load() & test::broken_walk)
					{
						continue; // (the test's stand-in for TB14's walk on the console)
					}

					uint64_t size = 0;
					int64_t mtime = 0;

					switch (classify(dir + "/" + rel, type, size, mtime))
					{
					case kind::folder:
						folders.push_back(rel);
						todo.push_back(rel);
						break;
					case kind::file:
						files.push_back({rel, size, mtime});
						break;
					case kind::link:
					case kind::other:
						skipped++;
						break;
					case kind::unreadable:
						if (problem)
						{
							*problem = dir + "/" + rel + " cannot be told (stat: " + std::strerror(errno) + ")";
						}

						return false;
					}
				}
			}

			return true;
		}

		// PS5SX3 TB14.1: the second walk, which asks nothing but readdir() and opendir(): an entry that opens as a folder is one (a link is not
		// followed when lstat() says so), any other one counts. What it sees has to be what the first walk saw.
		// PS5SX3 TB18.1: a link is not followed when readdir()'s type, lstat() or realpath() says so (ps5_entry.h is_link()): lstat() fails for
		// every path in the title on the console, so this walk went through links the first walk leaves out (readdir()'s DT_LNK), and a move of a
		// folder holding one was refused ("the walks ... differ").
		void count_names(const std::string& dir, uint64_t& files, uint64_t& folders, int depth = 0)
		{
			std::vector<std::pair<std::string, unsigned char>> names;

			if (depth > 64 || !read_names(dir, names))
			{
				return;
			}

			for (const auto& e : names)
			{
				const std::string path = dir + "/" + e.first;
				DIR* d = ps5::entry::is_link(path, e.second) == ps5::entry::link_answer::yes ? nullptr : ::opendir(path.c_str());

				if (d)
				{
					::closedir(d);
					folders++;
					count_names(path, files, folders, depth + 1);
				}
				else
				{
					files++;
				}
			}
		}

		// Deletes a tree, a file at a time while `stop` is false. True when it is gone. (TB14.1: what is a folder is asked as classify() asks.)
		// PS5SX3 TB18.1: a folder is gone into only when it is no link by readdir()'s type (`type`: its folder's walk's; for the top, its folder's
		// listing), lstat() or realpath() (ps5_entry.h real_folder()); anything else, a folder that may be a link too, is unlink()ed (a link goes
		// itself, a folder refuses and the deletion stops). TB14.1 asked lstat() alone, which fails for every path in the title on the console:
		// a link to a folder was gone into, and what its target holds deleted.
		bool remove_tree(const std::string& dir, const std::atomic<bool>& stop, const std::function<void(uint64_t)>& progress, uint64_t& removed,
			int type = ps5::entry::no_type, int depth = 0)
		{
			if (type == ps5::entry::no_type && !exists(dir))
			{
				return true;
			}

			if (ps5::entry::real_folder(dir, type) != ps5::entry::folder_answer::folder)
			{
				if (::unlink(dir.c_str()) != 0)
				{
					return false;
				}

				removed++;

				if (progress && (removed & 63) == 0)
				{
					progress(removed);
				}

				return true;
			}

			std::vector<std::pair<std::string, unsigned char>> names;

			if (depth > 64 || !read_names(dir, names))
			{
				return false;
			}

			for (const auto& [name, child_type] : names)
			{
				if (stop.load() || !remove_tree(dir + "/" + name, stop, progress, removed, child_type, depth + 1))
				{
					return false;
				}
			}

			return ::rmdir(dir.c_str()) == 0;
		}

		// TB14.1: removes a tree of empty folders with rmdir() alone (which takes nothing but an empty folder); false at the first entry that is not
		// a folder, which stays. PS5SX3 TB18.1: nor one that may be a link (ps5_entry.h real_folder(); lstat() alone let it go through a link to
		// a folder on the console, and rmdir() the empty folders there).
		bool remove_empty_tree(const std::string& dir, int depth = 0)
		{
			std::vector<std::pair<std::string, unsigned char>> names;

			if (depth > 64 || !read_names(dir, names))
			{
				return false;
			}

			for (const auto& e : names)
			{
				const std::string path = dir + "/" + e.first;

				if (ps5::entry::real_folder(path, e.second) != ps5::entry::folder_answer::folder || !remove_empty_tree(path, depth + 1))
				{
					return false;
				}
			}

			return ::rmdir(dir.c_str()) == 0;
		}

		// TB15: a file of config_files::live (copied last, not checked).
		bool is_live(const config_files& cfg, const std::string& rel)
		{
			for (const std::string& l : cfg.live)
			{
				if (!l.empty() && (l.back() == '/' ? rel.compare(0, l.size(), l) == 0 : rel == l))
				{
					return true;
				}
			}

			return false;
		}

		uint64_t free_at(std::string path)
		{
			// The nearest folder that is there (the drive's PS5SX3 folder may not be yet).
			while (path.size() > 1 && !is_dir(path))
			{
				path = parent_of(path);
			}

			struct statvfs sv{};

			if (::statvfs(path.c_str(), &sv) != 0)
			{
				return 0;
			}

			return static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
		}

		bool read_at(int fd, uint64_t offset, std::vector<char>& buf, size_t n)
		{
			buf.resize(n);
			size_t done = 0;

			while (done < n)
			{
				const ssize_t r = ::pread(fd, buf.data() + done, n - done, static_cast<off_t>(offset + done));

				if (r <= 0)
				{
					return false;
				}

				done += static_cast<size_t>(r);
			}

			return true;
		}

		// The copy's file is the original's: the same size, and the same bytes (all of them up to c_full_check; else eight pieces of 1 MiB:
		// the first, the last and six between).
		bool same_file(const std::string& a, const std::string& b, uint64_t size, std::string& why)
		{
			struct stat st{};

			if (::stat(b.c_str(), &st) != 0)
			{
				why = "not there";
				return false;
			}

			if (static_cast<uint64_t>(st.st_size) != size)
			{
				why = std::to_string(st.st_size) + " bytes instead of " + std::to_string(size);
				return false;
			}

			const int fa = ::open(a.c_str(), O_RDONLY);
			const int fb = ::open(b.c_str(), O_RDONLY);
			bool same = fa >= 0 && fb >= 0;
			std::vector<char> ba, bb;
			constexpr uint64_t piece = 1u << 20;

			const auto compare = [&](uint64_t offset, uint64_t n)
			{
				return read_at(fa, offset, ba, static_cast<size_t>(n)) && read_at(fb, offset, bb, static_cast<size_t>(n)) && std::memcmp(ba.data(), bb.data(), static_cast<size_t>(n)) == 0;
			};

			if (same && size <= c_full_check)
			{
				for (uint64_t at = 0; same && at < size; at += piece)
				{
					same = compare(at, std::min(piece, size - at));
				}
			}
			else if (same)
			{
				for (int i = 0; same && i < 8; i++)
				{
					const uint64_t at = (size - piece) / 7 * static_cast<uint64_t>(i);
					same = compare(i == 7 ? size - piece : at, piece);
				}
			}

			if (fa >= 0)
			{
				::close(fa);
			}

			if (fb >= 0)
			{
				::close(fb);
			}

			if (!same)
			{
				why = "its bytes differ";
			}

			return same;
		}

		bool write_journal(const config_files& cfg, const std::string& from, const std::string& to, const std::string& id, const char* step, bool to_console,
			const uint64_t* files = nullptr)
		{
			return write_text(cfg.journal, "# PS5SX3: a move of the game data folder (Settings > Library Settings > Game data location). Do not edit.\nfrom=" + from +
				"\nto=" + to + "\nid=" + id + "\nstep=" + step + "\nconsole=" + (to_console ? "1" : "0") + "\n" +
				(files ? "files=" + std::to_string(*files) + "\n" : std::string()));
		}

		std::set<std::string> read_done(const config_files& cfg)
		{
			std::set<std::string> done;
			std::string text;

			if (!read_text(cfg.done_list, text, 256u << 20))
			{
				return done;
			}

			for (size_t pos = 0; pos < text.size();)
			{
				size_t end = text.find('\n', pos);
				end = end == std::string::npos ? text.size() : end;

				if (end > pos)
				{
					done.insert(text.substr(pos, end - pos));
				}

				pos = end + 1;
			}

			return done;
		}

		bool write_done(const config_files& cfg, const std::set<std::string>& done)
		{
			std::string text;

			for (const std::string& rel : done)
			{
				text += rel + "\n";
			}

			return write_text(cfg.done_list, text);
		}

		bool append_done(const config_files& cfg, const std::vector<copy_file>& batch, size_t strip)
		{
			const int fd = ::open(cfg.done_list.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);

			if (fd < 0)
			{
				return false;
			}

			std::string text;

			for (const copy_file& f : batch)
			{
				text += f.to.substr(strip) + "\n";
			}

			const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
			::fsync(fd);
			::close(fd);
			return ok;
		}

		// Takes out of a copy ("<to>.moving") the files and folders that its original (`folders`, `files`) does not have.
		bool drop_extra(const std::string& copy, const std::vector<std::string>& folders, const std::vector<entry>& files, const std::atomic<bool>& stop,
			std::string& problem)
		{
			if (!is_dir(copy))
			{
				return true;
			}

			std::vector<std::string> copy_folders;
			std::vector<entry> copy_files;
			uint64_t others = 0;

			if (!scan_tree(copy, copy_folders, copy_files, others, &problem))
			{
				return false;
			}

			std::set<std::string> keep;

			for (const entry& e : files)
			{
				keep.insert(e.rel);
			}

			for (const entry& e : copy_files)
			{
				if (!keep.count(e.rel) && (stop.load() || ::unlink((copy + "/" + e.rel).c_str()) != 0))
				{
					problem = copy + "/" + e.rel + ": " + std::strerror(errno);
					return false;
				}
			}

			keep = std::set<std::string>(folders.begin(), folders.end());

			// (scan_tree gives a folder before those in it: the last ones first)
			for (auto it = copy_folders.rbegin(); it != copy_folders.rend(); ++it)
			{
				if (!keep.count(*it) && (stop.load() || ::rmdir((copy + "/" + *it).c_str()) != 0))
				{
					problem = copy + "/" + *it + ": " + std::strerror(errno);
					return false;
				}
			}

			return true;
		}

		std::mutex g_mutex;
		decision g_current;
	}

	std::vector<std::string> drive_list(const drives& d)
	{
		std::vector<std::string> list;

		for (int i = 0; i < 8; i++)
		{
			list.push_back(d.mnt + "/usb" + std::to_string(i));
		}

		list.push_back(d.mnt + "/ext0");
		list.push_back(d.mnt + "/ext1");
		return list;
	}

	std::string drive_of(const std::string& path, const drives& d)
	{
		const size_t n = mnt_drive_len(path, d.mnt);
		return n ? path.substr(0, n) : std::string();
	}

	mount_look look_at(const std::string& folder)
	{
		mount_look l;
		struct stat st{};

		if (::stat(folder.c_str(), &st) == 0)
		{
			l.there = S_ISDIR(st.st_mode);
			l.stat_ok = true;
			l.dev = static_cast<uint64_t>(st.st_dev);
		}

		struct statvfs sv{};

		if (l.there && ::statvfs(folder.c_str(), &sv) == 0)
		{
			l.vfs_ok = true;
			l.fsid = static_cast<uint64_t>(sv.f_fsid);
			l.blocks = static_cast<uint64_t>(sv.f_blocks);
			l.frsize = static_cast<uint64_t>(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
			l.files = static_cast<uint64_t>(sv.f_files);
		}

		return l;
	}

	bool is_mount(const mount_look& drive, const mount_look& parent)
	{
		if (!drive.there)
		{
			return false;
		}

		if (!parent.there || (!parent.stat_ok && !parent.vfs_ok))
		{
			return true; // (nothing to compare with)
		}

		if (drive.stat_ok && parent.stat_ok && drive.dev != parent.dev)
		{
			return true;
		}

		if (drive.vfs_ok && parent.vfs_ok)
		{
			if (drive.fsid && parent.fsid && drive.fsid != parent.fsid)
			{
				return true;
			}

			if (drive.blocks != parent.blocks || drive.frsize != parent.frsize || drive.files != parent.files)
			{
				return true;
			}
		}
		else if (drive.vfs_ok != parent.vfs_ok)
		{
			return true; // (one of them answers statvfs() and the other does not: two file systems)
		}

		return false;
	}

	bool mounted(const std::string& drive_in)
	{
		const std::string drive = strip_slashes(drive_in);
		const size_t slash = drive.rfind('/');
		const std::string up = slash == std::string::npos || slash == 0 ? std::string("/") : drive.substr(0, slash);
		return is_mount(look_at(drive), look_at(up));
	}

	std::string folder_on(const std::string& drive)
	{
		return strip_slashes(drive) + "/" + c_ps5sx3 + "/dev_hdd0";
	}

	std::string console_folder(const std::string& root)
	{
		return strip_slashes(root) + "/dev_hdd0";
	}

	bool valid_folder(const std::string& path, const drives& d)
	{
		if (!clean_parts(path))
		{
			return false;
		}

		size_t drive = 0;

		if (path.size() > d.data.size() && path.compare(0, d.data.size(), d.data) == 0 && path[d.data.size()] == '/')
		{
			drive = d.data.size();
		}
		else
		{
			drive = mnt_drive_len(path, d.mnt);
		}

		if (!drive || drive >= path.size())
		{
			return false;
		}

		return (path + "/").find(std::string("/") + c_ps5sx3 + "/", drive) != std::string::npos;
	}

	choice read_choice(const std::string& file)
	{
		choice c;
		std::string text;

		if (read_text(file, text, 65536))
		{
			c.where = strip_slashes(value_of(text, "where"));
			c.id = value_of(text, "id");
			c.fstype = value_of(text, "fs");
		}

		return c;
	}

	bool write_choice(const std::string& file, const choice& c)
	{
		return write_text(file, "# PS5SX3: where the game data folder (dev_hdd0) is: Settings > Library Settings > Game data location. ps5.yml's\n"
			"# \"Game Data Folder\" wins over it. where= console, or a folder <drive>/PS5SX3/dev_hdd0.\nwhere=" + c.where + "\nid=" + c.id + "\nfs=" + c.fstype + "\n");
	}

	std::string parse_yml_value(const std::string& value, const drives& d, std::string& error)
	{
		error.clear();
		std::string v = trim(value);

		if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front())
		{
			v = v.substr(1, v.size() - 2);
		}

		const std::string l = lower(v);

		if (l.empty())
		{
			return {};
		}

		if (l == "console" || l == "console storage" || l == "data" || l == strip_slashes(d.data))
		{
			return "console";
		}

		if ((l.size() == 4 && (l.starts_with("usb") || l.starts_with("ext"))))
		{
			const std::string drive = d.mnt + "/" + l;

			if (mnt_drive_len(drive, d.mnt))
			{
				return folder_on(drive);
			}
		}

		v = strip_slashes(v);

		if (const size_t n = mnt_drive_len(v, d.mnt); n && n == v.size())
		{
			return folder_on(v);
		}

		if (valid_folder(v, d))
		{
			return v;
		}

		error = "\"" + value + "\" is not console, a drive (/mnt/usb0 .. /mnt/usb7, /mnt/ext0, /mnt/ext1) or a folder under a PS5SX3 folder of one";
		return {};
	}

	const char* state_name(state s)
	{
		switch (s)
		{
		case state::untouched: return "untouched";
		case state::console: return "console";
		case state::ready: return "ready";
		case state::missing: return "missing";
		}

		return "?";
	}

	std::string id_file(const std::string& folder)
	{
		return parent_of(folder) + "/ps5sx3-game-data.txt";
	}

	std::string read_id(const std::string& folder)
	{
		std::string text;
		return read_text(id_file(folder), text, 4096) ? value_of(text, "id") : std::string();
	}

	bool write_id(const std::string& folder, const std::string& id)
	{
		return write_text(id_file(folder), "# PS5SX3: this drive's game data folder (dev_hdd0). Its id lets PS5SX3 find it on another USB port.\nid=" + id + "\n");
	}

	std::string new_id()
	{
		timespec ts{};
		::clock_gettime(CLOCK_REALTIME, &ts);
		uint64_t x = static_cast<uint64_t>(ts.tv_sec) * 1000000007ull ^ static_cast<uint64_t>(ts.tv_nsec) ^ (static_cast<uint64_t>(::getpid()) << 32);
		static std::atomic<uint64_t> s_count{0};
		x += (s_count++ + 1) * 0x9E3779B97F4A7C15ull;
		x ^= x >> 31;
		x *= 0xBF58476D1CE4E5B9ull;
		x ^= x >> 29;
		char text[24];
		std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(x));
		return text;
	}

	decision decide(const choice& shelf, const std::string& yml, const std::string& root, const drives& d)
	{
		decision r;
		std::string where;

		if (!yml.empty())
		{
			where = yml;
			r.source = "ps5.yml";
		}
		else if (!shelf.where.empty())
		{
			where = shelf.where;
			r.source = "the shelf";
		}

		if (where.empty())
		{
			r.st = state::untouched;
			r.folder = console_folder(root);
			r.why = "nothing chosen: vfs.yml's /dev_hdd0/ is left as it is";
			return r;
		}

		if (where == "console")
		{
			r.st = state::console;
			r.folder = console_folder(root);
			r.vfs_value = c_console_vfs;
			r.why = "the console's storage (" + r.source + ")";
			return r;
		}

		r.folder = where;
		r.id = r.source == "the shelf" ? shelf.id : read_id(where);

		// The id found on another drive (the drive came back on another USB port).
		const auto find_id = [&](const std::string& id)
		{
			for (const std::string& drive : drive_list(d))
			{
				const std::string folder = folder_on(drive);

				if (folder != where && is_dir(folder) && read_id(folder) == id)
				{
					return folder;
				}
			}

			return std::string();
		};

		const bool shelf_id = r.source == "the shelf" && !r.id.empty();

		if (is_dir(where))
		{
			const std::string there = read_id(where);

			if (shelf_id && !there.empty() && there != r.id)
			{
				if (const std::string found = find_id(r.id); !found.empty())
				{
					r.followed_from = where;
					r.folder = found;
				}
			}

			r.st = state::ready;
		}
		else if (const std::string found = shelf_id ? find_id(r.id) : std::string(); !found.empty())
		{
			r.followed_from = where;
			r.folder = found;
			r.st = state::ready;
		}
		else
		{
			r.st = state::missing;
		}

		r.vfs_value = r.folder + "/";
		r.why = r.st == state::missing ? r.folder + " is not there (its drive is not connected?): nothing is made in its place" :
			!r.followed_from.empty() ? "found on another drive: " + r.folder + " (the choice named " + r.followed_from + ")" : r.folder + " (" + r.source + ")";
		return r;
	}

	std::string hdd0_of(const std::string& text)
	{
		for (size_t pos = 0; pos < text.size();)
		{
			size_t end = text.find('\n', pos);
			end = end == std::string::npos ? text.size() : end;
			const std::string line = trim(text.substr(pos, end - pos));
			pos = end + 1;

			if (line.starts_with("/dev_hdd0/:"))
			{
				std::string v = trim(line.substr(11));

				if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front())
				{
					v = v.substr(1, v.size() - 2);
				}

				return v;
			}
		}

		return {};
	}

	std::string with_hdd0(const std::string& text, const std::string& value, std::string* old)
	{
		std::string out;
		bool found = false;

		if (old)
		{
			*old = hdd0_of(text);
		}

		for (size_t pos = 0; pos < text.size();)
		{
			size_t end = text.find('\n', pos);
			const bool last = end == std::string::npos;
			end = last ? text.size() : end;
			const std::string line = text.substr(pos, end - pos);
			pos = end + 1;

			if (!found && line.starts_with("/dev_hdd0/:"))
			{
				out += "/dev_hdd0/: " + value + "\n";
				found = true;
			}
			else
			{
				out += line + (last ? "" : "\n");
			}
		}

		if (!found)
		{
			if (!out.empty() && out.back() != '\n')
			{
				out += '\n';
			}

			out += "/dev_hdd0/: " + value + "\n";
		}

		return out;
	}

	bool write_vfs(const std::string& vfs_file, const std::string& value, std::string* old, std::string& error)
	{
		std::string text;
		read_text(vfs_file, text);
		std::string was;
		const std::string out = with_hdd0(text, value, &was);

		if (old)
		{
			*old = was;
		}

		if (was == value)
		{
			return true;
		}

		if (!write_text(vfs_file, out))
		{
			error = vfs_file + ": " + std::strerror(errno);
			return false;
		}

		return true;
	}

	void set_current(const decision& d)
	{
		std::lock_guard lock(g_mutex);
		g_current = d;
	}

	decision current()
	{
		std::lock_guard lock(g_mutex);
		return g_current;
	}

	bool may_create(const std::string& dev_hdd0)
	{
		std::lock_guard lock(g_mutex);
		return !(g_current.st == state::missing && strip_slashes(dev_hdd0) == g_current.folder);
	}

	const char* verdict_name(verdict v)
	{
		switch (v)
		{
		case verdict::ok: return "ok";
		case verdict::exfat: return "exFAT";
		case verdict::fat32: return "FAT32";
		case verdict::readonly: return "read-only";
		case verdict::missing: return "not there";
		case verdict::unknown: return "unknown";
		case verdict::unsupported: return "file system not usable";
		}

		return "?";
	}

	verdict judge(const std::string& fstype, int case_insensitive, int big_files, bool writable)
	{
		const std::string t = lower(fstype);

		if (!writable && (t.empty() || (t.find("ntfs") == std::string::npos && t.find("hfs") == std::string::npos && t != "apfs" &&
			t.find("cd9660") == std::string::npos && t.find("udf") == std::string::npos)))
		{
			return verdict::readonly;
		}

		// PS5SX3 TB15.3: the file systems PS5SX3 cannot keep its data on (NTFS and the Mac ones are not written by the console; a disc's
		// are read-only), whatever a write at the top said.
		if (t.find("ntfs") != std::string::npos || t.find("hfs") != std::string::npos || t == "apfs" || t.find("cd9660") != std::string::npos ||
			t.find("udf") != std::string::npos)
		{
			return verdict::unsupported;
		}

		if (t.find("exfat") != std::string::npos)
		{
			return verdict::exfat;
		}

		if (t.find("msdos") != std::string::npos || t.find("vfat") != std::string::npos || t == "fat" || t == "fat32" || t == "fat16")
		{
			return verdict::fat32;
		}

		if (!t.empty())
		{
			return big_files == 0 ? verdict::fat32 : verdict::ok;
		}

		if (big_files == 0)
		{
			return verdict::fat32;
		}

		return case_insensitive == 1 ? verdict::exfat : case_insensitive == 0 ? verdict::ok : verdict::unknown;
	}

	helper_fs parse_helper_fs(const std::string& text, uint64_t value, uint32_t version)
	{
		helper_fs h;
		h.answered = true;
		h.version = version;
		h.free_bytes = static_cast<long long>(std::min<uint64_t>(value, static_cast<uint64_t>(INT64_MAX)));

		// "key=value" parts split by ';'; "from=" may hold anything: nothing after it is read (an older helper's text has block= after it)
		std::map<std::string, std::string> fields;

		for (size_t at = 0; at <= text.size();)
		{
			const size_t end = text.find(';', at);
			const std::string part = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
			const size_t eq = part.find('=');

			if (eq != std::string::npos)
			{
				fields.emplace(part.substr(0, eq), part.substr(eq + 1));
			}

			if (part.compare(0, 5, "from=") == 0 || end == std::string::npos)
			{
				break;
			}

			at = end + 1;
		}

		const auto number = [&](const char* key, long long& out)
		{
			const auto it = fields.find(key);

			if (it == fields.end() || it->second.empty() || it->second.size() > 20 || it->second.find_first_not_of("0123456789") != std::string::npos)
			{
				return false;
			}

			errno = 0;
			const unsigned long long n = std::strtoull(it->second.c_str(), nullptr, 10);
			out = errno ? INT64_MAX : static_cast<long long>(std::min<unsigned long long>(n, static_cast<unsigned long long>(INT64_MAX)));
			return true;
		};

		if (const auto it = fields.find("type"); it != fields.end())
		{
			h.type = it->second;
		}

		long long n = -1;

		if (number("free", n))
		{
			h.free_bytes = n;
		}

		if (number("total", n))
		{
			h.total_bytes = n;
		}

		if (number("ro", n))
		{
			h.read_only = n ? 1 : 0;
		}

		if (number("writable", n))
		{
			h.writable = n ? 1 : 0;

			if (number("werr", n))
			{
				h.write_errno = static_cast<int>(std::min<long long>(n, 100000));
			}
		}

		return h;
	}

	bool same_numbers(const std::string& a, const std::string& b)
	{
		struct statvfs x{};
		struct statvfs y{};

		if (a.empty() || b.empty() || ::statvfs(a.c_str(), &x) != 0 || ::statvfs(b.c_str(), &y) != 0)
		{
			return false;
		}

		const uint64_t bx = x.f_frsize ? x.f_frsize : x.f_bsize;
		const uint64_t by = y.f_frsize ? y.f_frsize : y.f_bsize;
		return x.f_blocks == y.f_blocks && bx == by && x.f_files == y.f_files && (x.f_fsid == y.f_fsid || !x.f_fsid || !y.f_fsid);
	}

	std::string sizes_line(const fs_report& r)
	{
		const auto size = [](long long n) { return n < 0 ? std::string("?") : size_text(static_cast<uint64_t>(n)); };
		const auto yes = [](int w) { return w == 1 ? "yes" : w == 0 ? "no" : "not asked"; };
		std::string s = r.free_bytes < 0 ? std::string("free space not known") : size(r.free_bytes) + " free of " + size(r.total_bytes);
		s += " (" + (r.sizes_from.empty() ? std::string("?") : r.sizes_from) + "; the title's statvfs(): ";
		s += r.title_free < 0 ? std::string("none") : size(r.title_free) + " free of " + size(r.title_total) + (r.title_same_as_root ? ", its root's" : "");
		s += "); writes: the helper " + std::string(yes(r.helper_writable));

		if (r.helper_writable == 0 && r.helper_errno)
		{
			s += std::string(" (") + std::strerror(r.helper_errno) + ")";
		}

		if (r.helper_read_only == 1)
		{
			s += ", mounted read-only";
		}

		s += ", the title " + std::string(yes(r.title_writable));
		return s;
	}

	fs_report probe(const std::string& drive_dir, const std::string& helper_fstype, bool size_test)
	{
		helper_fs h;
		h.answered = !helper_fstype.empty();
		h.type = helper_fstype;
		return probe(drive_dir, h, size_test);
	}

	fs_report probe(const std::string& drive_dir, const helper_fs& helper, bool size_test)
	{
		const std::string& helper_fstype = helper.type;
		fs_report r;
		r.fstype = helper_fstype;
		r.there = is_dir(drive_dir);
		r.helper_writable = helper.answered ? helper.writable : -1;
		r.helper_errno = helper.write_errno;
		r.helper_read_only = helper.read_only;

		if (!r.there)
		{
			r.v = verdict::missing;
			r.why = drive_dir + " is not there";
			return r;
		}

		struct statvfs sv{};
		const bool vfs_ok = ::statvfs(drive_dir.c_str(), &sv) == 0;
		const int vfs_errno = vfs_ok ? 0 : errno;

		if (vfs_ok)
		{
			const uint64_t block = sv.f_frsize ? sv.f_frsize : sv.f_bsize;
			r.title_free = static_cast<long long>(static_cast<uint64_t>(sv.f_bavail) * block);
			r.title_total = static_cast<long long>(static_cast<uint64_t>(sv.f_blocks) * block);
			r.title_same_as_root = !helper.root.empty() && same_numbers(drive_dir, helper.root);
		}

		// TB16.1: the sizes: the helper's (version 15: both; older: its free bytes), else the title's unless they are its root's
		if (helper.answered && helper.total_bytes > 0)
		{
			r.free_bytes = helper.free_bytes;
			r.total_bytes = helper.total_bytes;
			r.sizes_from = "the helper";
		}
		else if (helper.answered && helper.free_bytes >= 0)
		{
			r.free_bytes = helper.free_bytes;
			r.total_bytes = vfs_ok && !r.title_same_as_root ? r.title_total : -1;
			r.sizes_from = "the helper's free bytes (helper " + std::to_string(helper.version) + ")";
		}
		else if (vfs_ok && !r.title_same_as_root)
		{
			r.free_bytes = r.title_free;
			r.total_bytes = r.title_total;
			r.sizes_from = "the title";
		}
		else
		{
			r.sizes_from = vfs_ok ? "not known: the title's statvfs() gives its root's numbers" : "not known: statvfs() fails";
		}

		const auto t0 = std::chrono::steady_clock::now();
		const std::string tag = std::to_string(::getpid());
		const std::string name = drive_dir + "/.ps5sx3-probe-" + tag + "-Ab.tmp";
		const std::string upper = drive_dir + "/.PS5SX3-PROBE-" + tag + "-AB.TMP";
		::unlink(name.c_str());
		const int fd = ::open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);

		if (fd < 0)
		{
			const int e = errno;
			r.title_writable = 0;
			r.writable = false;

			if (r.helper_writable != 1)
			{
				r.why = std::string("a file cannot be made at its top: ") + std::strerror(e) +
					(r.helper_writable == 0 ? std::string(" (the helper's write fails too: ") + std::strerror(r.helper_errno) + ")" : std::string());
			}
		}
		else
		{
			r.title_writable = 1;
			r.writable = true;
			struct stat st{};
			r.case_insensitive = ::stat(upper.c_str(), &st) == 0 ? 1 : 0;
			const std::string t = lower(helper_fstype);
			const bool fat_like = t.empty() || t.find("msdos") != std::string::npos || t.find("fat") != std::string::npos;

			// The 4 GiB file: only when the helper did not name the type (its answer is the type itself) and the drive ignores case (FAT32 and
			// exFAT do, UFS does not), with room for it.
			if (size_test && fat_like && t.empty() && r.case_insensitive == 1 && (r.free_bytes > (5ll << 30) || r.free_bytes < 0))
			{
				if (::ftruncate(fd, static_cast<off_t>(4ull << 30)) == 0)
				{
					r.big_files = 1;
				}
				else
				{
					const int e = errno;
					r.big_files = (e == EFBIG || e == EINVAL || e == EOVERFLOW) ? 0 : -1;
				}
			}

			::close(fd);
			::unlink(name.c_str());
		}

		// TB16.1: the helper's write answer wins (it writes the moves; the title's own write at the top failed on extended storage the helper
		// and the homebrew write to)
		if (r.helper_writable == 1)
		{
			r.writable = true;
		}
		else if (r.helper_writable == 0 && r.writable)
		{
			r.writable = false;
			r.why = std::string("the PS5SX3 Helper cannot write there: ") + std::strerror(r.helper_errno) + " (the title can)";
		}

		r.probe_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
		r.v = judge(r.fstype, r.case_insensitive, r.big_files, r.writable);

		// PS5SX3 TB15.3: a drive the system cannot say anything of (no statvfs(), no size) and nothing could be written to: its file system is
		// not one the console reads.
		if (r.v == verdict::readonly && r.fstype.empty() && (!vfs_ok || r.title_total == 0))
		{
			r.v = verdict::unsupported;
			r.why += "; statvfs() " + std::string(vfs_ok ? "says its size is 0" : std::string("fails: ") + std::strerror(vfs_errno));
		}

		if (r.why.empty())
		{
			r.why = std::string(verdict_name(r.v)) + " (type " + (r.fstype.empty() ? std::string("not known: no PS5SX3 Helper answered") : r.fstype) +
				(r.case_insensitive == 1 ? ", upper and lower case are one" : r.case_insensitive == 0 ? ", case-sensitive" : "") +
				(r.big_files == 1 ? ", a 4 GiB file can be made" : r.big_files == 0 ? ", no file of 4 GiB" : "") + ")";
		}

		return r;
	}

	bool posix_copier::copy(const std::vector<std::string>& folders, const std::vector<copy_file>& files, const std::function<void(uint64_t)>& on_bytes,
		const std::atomic<bool>& stop, std::string& error)
	{
		for (const std::string& folder : folders)
		{
			if (!make_dirs(folder))
			{
				error = folder + ": " + std::strerror(errno);
				return false;
			}
		}

		std::vector<char> buf(1u << 20);

		for (const copy_file& f : files)
		{
			const int in = ::open(f.from.c_str(), O_RDONLY);

			if (in < 0)
			{
				error = f.from + ": " + std::strerror(errno);
				return false;
			}

			const int out = ::open(f.to.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);

			if (out < 0)
			{
				error = f.to + ": " + std::strerror(errno);
				::close(in);
				return false;
			}

			bool ok = true;

			for (;;)
			{
				if (stop.load())
				{
					error = "stopped";
					ok = false;
					break;
				}

				const ssize_t n = ::read(in, buf.data(), buf.size());

				if (n == 0)
				{
					break;
				}

				if (n < 0 || ::write(out, buf.data(), static_cast<size_t>(n)) != n)
				{
					error = f.to + ": " + std::strerror(errno ? errno : EIO);
					ok = false;
					break;
				}

				if (on_bytes)
				{
					on_bytes(static_cast<uint64_t>(n));
				}
			}

			::fchmod(out, 0666);
			ok = ok && ::fsync(out) == 0;
			ok = (::close(out) == 0) && ok;
			::close(in);

			if (!ok)
			{
				if (error.empty())
				{
					error = f.to + ": " + std::strerror(errno);
				}

				return false;
			}
		}

		return true;
	}

	config_files files_in(const std::string& config_dir, const drives& places)
	{
		std::string dir = config_dir;

		if (!dir.empty() && dir.back() != '/')
		{
			dir += '/';
		}

		return {dir + "game-data-move.txt", dir + "game-data-move-done.txt", dir + "game-data.txt", dir + "vfs.yml", places};
	}

	pending read_pending(const config_files& cfg)
	{
		pending p;
		std::string text;

		if (read_text(cfg.journal, text, 65536))
		{
			p.from = value_of(text, "from");
			p.to = value_of(text, "to");
			p.id = value_of(text, "id");
			p.step = value_of(text, "step");
			p.to_console = value_of(text, "console") == "1";
			const std::string files = value_of(text, "files");
			p.counted = !files.empty();
			p.files = std::strtoull(files.c_str(), nullptr, 10);
			p.any = !p.from.empty() && !p.to.empty() && (p.step == "copy" || p.step == "switched" || p.step == "cleanup");
		}

		return p;
	}

	void discard(const config_files& cfg, const std::atomic<bool>& stop)
	{
		const pending p = read_pending(cfg);

		if (p.any && p.step == "copy")
		{
			uint64_t removed = 0;
			remove_tree(p.to + ".moving", stop, {}, removed);
		}

		if (!p.any || p.step == "copy" || p.step == "switched") // (TB14.1: a switched move's old folder is kept: only its record goes)
		{
			::unlink(cfg.journal.c_str());
			::unlink(cfg.done_list.c_str());
		}
	}

	move_result move(const move_job& job_in, const config_files& cfg, copier& c, const std::function<void(const move_progress&)>& progress,
		const std::atomic<bool>& stop)
	{
		const auto t0 = std::chrono::steady_clock::now();
		move_result r;
		r.copier = c.name();
		move_job job = job_in;
		job.from = strip_slashes(job.from);
		job.to = strip_slashes(job.to);
		move_progress pg;

		const auto tell = [&]()
		{
			if (progress)
			{
				progress(pg);
			}
		};

		const auto finish = [&](move_end end, std::string error)
		{
			r.end = end;
			r.error = std::move(error);
			r.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
			return r;
		};

		if (job.from.empty() || job.to.empty() || job.from == job.to || job.to.starts_with(job.from + "/") || job.from.starts_with(job.to + "/"))
		{
			return finish(move_end::failed, "the folders " + job.from + " and " + job.to + " cannot be moved one into the other");
		}

		// The record: a move to the same place goes on; another one that stopped before its switch is given up; one whose old folder is still
		// being deleted must end first.
		const pending p = read_pending(cfg);
		const bool resume = p.any && p.step == "copy" && p.from == job.from && p.to == job.to;

		if (p.any && p.step == "cleanup")
		{
			return finish(move_end::failed, "the old game data folder of the last move (" + p.from + ") is still being deleted");
		}

		if (p.any && !resume)
		{
			discard(cfg, stop);
		}

		if (resume && !p.id.empty())
		{
			job.id = p.id;
		}

		if (job.id.empty())
		{
			job.id = new_id();
		}

		if (!write_journal(cfg, job.from, job.to, job.id, "copy", job.to_console))
		{
			return finish(move_end::failed, cfg.journal + ": " + std::strerror(errno));
		}

		if (!resume)
		{
			::unlink(cfg.done_list.c_str());
		}

		tell();
		std::vector<std::string> folders;
		std::vector<entry> files;

		if (!is_dir(job.from))
		{
			return finish(move_end::failed, job.from + " is not there");
		}

		if (std::string problem; !scan_tree(job.from, folders, files, r.skipped, &problem))
		{
			return finish(move_end::failed, job.from + " cannot be read: " + problem);
		}

		// PS5SX3 TB14.1: the second walk (readdir and opendir only) must see what the first one saw. TB14's walk saw an empty game data folder on
		// every console: a move would have copied nothing and switched to an empty folder.
		uint64_t names_files = 0, names_folders = 0;
		count_names(job.from, names_files, names_folders);

		if (names_files + names_folders > 0 && files.empty() && folders.empty())
		{
			return finish(move_end::failed, job.from + " looks empty to the walk, but holds " + std::to_string(names_files + names_folders) +
				" entries: nothing is moved");
		}

		// PS5SX3 TB26: both walks may see nothing (TB25 on the console's storage and on extended storage: its readdir() ended every folder at
		// once): a move then copied nothing and switched to an empty folder. The folders that move are never empty (dev_hdd0 has home/, the
		// root its config/).
		if (files.empty() && folders.empty() && r.skipped == 0)
		{
			return finish(move_end::failed, job.from + " looks empty: nothing is moved");
		}

		if (names_files != files.size() + r.skipped || names_folders != folders.size())
		{
			return finish(move_end::failed, "the walks of " + job.from + " differ (" + std::to_string(files.size()) + " file(s), " + std::to_string(r.skipped) +
				" other(s), " + std::to_string(folders.size()) + " folder(s) against " + std::to_string(names_files) + " entries and " + std::to_string(names_folders) +
				" folder(s)): nothing is moved");
		}

		const std::string staging = job.to + ".moving";
		std::set<std::string> done = read_done(cfg);
		std::vector<copy_file> todo;

		// The copy an earlier try left is brought in line with the folder as it is now: games are played while a move waits.
		// A file written since that try is copied again. Its size alone said that it was done: a big one changed in place (a game's profile) then
		// went to the new folder as it had been, since the check below looks at eight pieces of a file over 16 MiB, and cleanup() deleted the
		// other one; a small one failed the check, one file a try. (The list's time is its last batch's. A time still to come is a clock that was
		// wrong, not a change since.)
		if (struct stat list{}; !done.empty() && ::stat(cfg.done_list.c_str(), &list) == 0)
		{
			const int64_t last_try = static_cast<int64_t>(list.st_mtime);
			const int64_t now = static_cast<int64_t>(std::time(nullptr));
			size_t changed = 0;

			for (const entry& e : files)
			{
				if (e.mtime >= last_try && e.mtime <= now)
				{
					changed += done.erase(e.rel);
				}
			}

			if (changed && !write_done(cfg, done))
			{
				return finish(move_end::failed, cfg.done_list + ": " + std::strerror(errno));
			}
		}

		// What is not in the folder any more (a save deleted, a file renamed) goes from the copy: with it there the copy was never the original
		// again, and every try failed.
		if (std::string problem; !drop_extra(staging, folders, files, stop, problem))
		{
			return finish(stop.load() ? move_end::stopped : move_end::failed, stop.load() ? "stopped" : problem);
		}

		r.files = files.size();

		// TB15: the files that may change while the copy runs are copied last (config_files::live).
		std::vector<entry> live;

		if (!cfg.live.empty())
		{
			std::vector<entry> rest;

			for (entry& e : files)
			{
				(is_live(cfg, e.rel) ? live : rest).push_back(std::move(e));
			}

			files = std::move(rest);
		}

		r.live = live.size();
		pg.files_total = files.size();

		for (const entry& e : files)
		{
			pg.bytes_total += e.size;
			struct stat st{};

			if (done.count(e.rel) && ::stat((staging + "/" + e.rel).c_str(), &st) == 0 && static_cast<uint64_t>(st.st_size) == e.size)
			{
				r.resumed++;
				pg.files_done++;
				pg.bytes_done += e.size;
				continue;
			}

			todo.push_back({job.from + "/" + e.rel, staging + "/" + e.rel, e.size});
		}

		uint64_t need = 0;

		for (const copy_file& f : todo)
		{
			need += f.size;
		}

		for (const entry& e : live)
		{
			need += e.size;
		}

		// PS5SX3 TB16.1: the helper's free bytes where it has them; the title's statvfs() of a drive gives its root's numbers (TB16: "16 GB
		// free" on every drive), so on a drive it is not taken when it does: the room is then not checked first (a full drive fails the copy)
		long long free_known = cfg.free_space ? cfg.free_space(job.to) : -1;

		if (free_known < 0)
		{
			std::string at = job.to;

			while (at.size() > 1 && !is_dir(at))
			{
				at = parent_of(at);
			}

			const bool on_drive = !drive_of(job.to, cfg.places).empty();

			if (!on_drive || cfg.root_for_sizes.empty() || !same_numbers(at, cfg.root_for_sizes))
			{
				free_known = static_cast<long long>(free_at(job.to));
			}
		}

		const uint64_t free_now = free_known < 0 ? 0 : static_cast<uint64_t>(free_known);

		if (free_known >= 0 && need + c_room > free_now)
		{
			r.need = need;
			r.free = free_now;
			return finish(move_end::no_space, "not enough room: " + size_text(need) + " to copy, " + size_text(free_now) + " free");
		}

		// The copy, in batches: each batch synced, then written in the done list.
		pg.phase = move_phase::copy;
		tell();
		std::vector<std::string> dirs{staging};

		for (const std::string& f : folders)
		{
			dirs.push_back(staging + "/" + f);
		}

		const auto on_bytes = [&](uint64_t n)
		{
			pg.bytes_done += n;
			r.bytes += n;
			tell();
		};

		bool first = true;

		for (size_t i = 0; i < todo.size() || first;)
		{
			std::vector<copy_file> batch;
			uint64_t bytes = 0;

			while (i < todo.size() && batch.size() < c_batch_files && (batch.empty() || bytes + todo[i].size <= c_batch_bytes))
			{
				bytes += todo[i].size;
				batch.push_back(todo[i++]);
			}

			if (stop.load())
			{
				return finish(move_end::stopped, "stopped");
			}

			std::string error;

			if (!c.copy(first ? dirs : std::vector<std::string>{}, batch, on_bytes, stop, error))
			{
				return finish(stop.load() ? move_end::stopped : move_end::failed, stop.load() ? "stopped" : error);
			}

			first = false;

			if (!batch.empty() && !append_done(cfg, batch, staging.size() + 1))
			{
				return finish(move_end::failed, cfg.done_list + ": " + std::strerror(errno));
			}

			pg.files_done += batch.size();
			tell();
		}

		// The check: a file that is not right is taken out of the done list (the next try copies it again).
		pg.phase = move_phase::verify;
		pg.files_done = 0;
		tell();

		for (const entry& e : files)
		{
			if (stop.load())
			{
				return finish(move_end::stopped, "stopped");
			}

			std::string why;

			if (!same_file(job.from + "/" + e.rel, staging + "/" + e.rel, e.size, why))
			{
				std::set<std::string> keep = read_done(cfg);
				keep.erase(e.rel);
				write_done(cfg, keep);
				return finish(move_end::failed, "the copy of " + e.rel + " is not right (" + why + ")");
			}

			pg.files_done++;

			if ((pg.files_done & 31) == 0)
			{
				tell();
			}
		}

		for (const std::string& f : folders)
		{
			if (!is_dir(staging + "/" + f))
			{
				return finish(move_end::failed, "the folder " + f + " is not in the copy");
			}
		}

		if (stop.load())
		{
			return finish(move_end::stopped, "stopped");
		}

		// PS5SX3 TB14.1: the copy as a whole, by both walks: as many files and folders as the original, and as many bytes. (TB15: the live files
		// are not in it yet.)
		{
			std::vector<std::string> copy_folders;
			std::vector<entry> copy_files;
			uint64_t copy_skipped = 0, copy_names = 0, copy_names_folders = 0, source_bytes = 0, copy_bytes = 0;
			std::string problem;
			const bool read = scan_tree(staging, copy_folders, copy_files, copy_skipped, &problem);
			count_names(staging, copy_names, copy_names_folders);

			for (const entry& e : files)
			{
				source_bytes += e.size;
			}

			for (const entry& e : copy_files)
			{
				copy_bytes += e.size;
			}

			// (a live file of an earlier try, copied before its switch failed, is in the copy and counts nowhere: left out of the count here)
			uint64_t live_left = 0, live_left_bytes = 0;

			for (auto it = copy_files.begin(); it != copy_files.end();)
			{
				if (is_live(cfg, it->rel))
				{
					live_left++;
					live_left_bytes += it->size;
					it = copy_files.erase(it);
				}
				else
				{
					++it;
				}
			}

			copy_bytes -= live_left_bytes;
			copy_names -= std::min(copy_names, live_left);

			if (!read || copy_files.size() != files.size() || copy_folders.size() != folders.size() || copy_bytes != source_bytes ||
				copy_names != files.size() || copy_names_folders != folders.size())
			{
				return finish(move_end::failed, "the copy in " + staging + " is not the original: " + std::to_string(copy_files.size()) + " file(s) (" +
					std::to_string(copy_names) + " by the second walk) and " + std::to_string(copy_bytes) + " bytes against " + std::to_string(files.size()) + " and " +
					std::to_string(source_bytes) + (problem.empty() ? "" : "; " + problem) + ": nothing switched");
			}
		}

		// TB15: the live files, as they are now (one that is gone since the walk is left out), then the last changes to the copy.
		if (!live.empty())
		{
			std::vector<copy_file> now;

			for (const entry& e : live)
			{
				struct stat st{};

				if (::stat((job.from + "/" + e.rel).c_str(), &st) == 0 && S_ISREG(st.st_mode))
				{
					now.push_back({job.from + "/" + e.rel, staging + "/" + e.rel, static_cast<uint64_t>(st.st_size)});
				}
			}

			std::string error;

			if (!now.empty() && !c.copy({}, now, {}, stop, error))
			{
				return finish(stop.load() ? move_end::stopped : move_end::failed, stop.load() ? "stopped" : "the files in use (" + error + ")");
			}
		}

		if (cfg.before_switch)
		{
			if (std::string error; !cfg.before_switch(staging, job, error))
			{
				return finish(move_end::failed, "the copy could not be made ready: " + error);
			}
		}

		// The switch.
		pg.phase = move_phase::switch_over;
		tell();

		if (exists(job.to))
		{
			// TB14.1: a folder at the target is set aside unless it is empty by both walks (and then rmdir, which takes only an empty folder).
			const tree_size there = measure(job.to);

			if (there.files == 0 && there.names == 0 && there.problem.empty() && remove_empty_tree(job.to))
			{
			}
			else
			{
				for (int n = 1; n <= 99 && r.set_aside.empty(); n++)
				{
					const std::string aside = job.to + "-before-move" + (n > 1 ? "-" + std::to_string(n) : std::string());

					if (!exists(aside))
					{
						if (::rename(job.to.c_str(), aside.c_str()) != 0)
						{
							return finish(move_end::failed, job.to + " (with files in it) could not be set aside: " + std::strerror(errno));
						}

						r.set_aside = aside;
					}
				}
			}

			if (exists(job.to))
			{
				return finish(move_end::failed, job.to + " is still there");
			}
		}

		if (::rename(staging.c_str(), job.to.c_str()) != 0)
		{
			return finish(move_end::failed, staging + " could not become " + job.to + ": " + std::strerror(errno));
		}

		std::string error;

		if (cfg.on_switch)
		{
			if (!cfg.on_switch(job, error))
			{
				return finish(move_end::failed, "the copy is in " + job.to + ", but the choice could not be written: " + error);
			}
		}
		else
		{
			if (!job.to_console)
			{
				write_id(job.to, job.id);
			}

			if (!write_choice(cfg.choice, {job.to_console ? "console" : job.to, job.to_console ? std::string() : job.id, job.fstype}) ||
				!write_vfs(cfg.vfs, job.to_console ? c_console_vfs : job.to + "/", nullptr, error))
			{
				return finish(move_end::failed, "the copy is in " + job.to + ", but the choice could not be written: " + (error.empty() ? std::strerror(errno) : error));
			}
		}

		// TB14.1: the old folder stays until a game has started from the new place (confirm_switch); the start after that deletes it.
		// (TB26: with how many files it saw, all of them copied now: cleanup() deletes only on such a record)
		write_journal(cfg, job.from, job.to, job.id, "switched", job.to_console, &r.files);
		::unlink(cfg.done_list.c_str());
		pg.phase = move_phase::cleanup;
		tell();
		return finish(move_end::done, {});
	}

	bool cleanup(const config_files& cfg, const std::string& current_folder, const std::function<void(uint64_t files)>& progress, const std::atomic<bool>& stop,
		std::string& error)
	{
		const pending p = read_pending(cfg);

		if (!p.any || p.step != "cleanup")
		{
			return true;
		}

		const std::string old = strip_slashes(p.from);
		const std::string moved = old + ".moved";
		const std::string current = strip_slashes(current_folder);

		if (name_of(old) != cfg.folder_name || old == current || moved == current || current.starts_with(old + "/") || current.starts_with(moved + "/"))
		{
			error = "the old folder " + old + " is not one to delete (the game data folder is " + current + ")";
			::unlink(cfg.journal.c_str());
			return true;
		}

		// PS5SX3 TB26: `folder` under a name no move uses and nothing deletes: "<old>-kept", "<old>-kept-2", ... Empty when it could not be.
		const auto keep = [&](const std::string& folder)
		{
			for (int n = 1; n <= 99; n++)
			{
				const std::string kept = old + "-kept" + (n > 1 ? "-" + std::to_string(n) : std::string());

				if (!exists(kept))
				{
					return ::rename(folder.c_str(), kept.c_str()) == 0 ? kept : std::string();
				}
			}

			return std::string();
		};

		// PS5SX3 TB26: a record without its count of files is an earlier build's, and TB25's moves copied nothing: they saw empty folders. The old
		// folder may hold the only copy of the games and saves, so it is kept, whatever the new one holds by now, and the record goes (it would
		// refuse every later move).
		if (!p.counted)
		{
			const std::string kept = exists(moved) ? keep(moved) : std::string();
			error = "it was moved by an earlier build, which may have copied nothing: kept as " +
				(!exists(moved) && kept.empty() ? old : kept.empty() ? moved : kept) + " (delete it by hand when nothing in it is missed)";
			::unlink(cfg.journal.c_str());
			return false;
		}

		// A drive that is not there: later (the record stays).
		if (const std::string drive = drive_of(old, cfg.places); !drive.empty() && !is_dir(drive))
		{
			error = "the old folder's drive " + drive + " is not there";
			return false;
		}

		// TB14.1: the folder in use must be the move's target, and hold at least nine tenths of the old folder's files and bytes, by both walks
		// (saves change, games are deleted; a folder that lost most of it is not trusted). Otherwise nothing is deleted, and the record stays.
		if (is_dir(old))
		{
			if (strip_slashes(p.to) != current || !is_dir(current))
			{
				error = "the game data folder in use (" + current + ") is not the move's target " + p.to + ": the old folder is kept";
				return false;
			}

			const tree_size was = measure(old);
			const tree_size now = measure(current);
			const auto low = [](uint64_t a, uint64_t b) { return a < b - b / 10; };

			// (the second walk counts links too, which a move leaves out: the new folder's entries are held against the old one's files; and an old
			// folder whose first walk saw no file among its entries is a walk that does not work: nothing is deleted on its word)
			if (!was.problem.empty() || !now.problem.empty() || low(now.files, was.files) || low(now.names, was.files) || low(now.bytes, was.bytes) ||
				(was.names > 0 && was.files == 0) || (was.names + was.folders > 0 && now.names + now.folders == 0))
			{
				error = "the old folder " + old + " is kept: the folder in use holds " + std::to_string(now.files) + " file(s) (" + std::to_string(now.names) + " by the second walk), " +
					size_text(now.bytes) + ", against " + std::to_string(was.files) + " (" + std::to_string(was.names) + "), " + size_text(was.bytes) +
					(was.problem.empty() ? "" : "; " + was.problem) + (now.problem.empty() ? "" : "; " + now.problem);
				return false;
			}
		}

		// TB26: a "<old>.moved" beside an old folder that is still there is not this move's (or cannot be told): kept.
		if (is_dir(old) && exists(moved) && keep(moved).empty())
		{
			error = moved + " is there already and could not be renamed: " + std::strerror(errno);
			return false;
		}

		if (is_dir(old) && !exists(moved) && ::rename(old.c_str(), moved.c_str()) != 0)
		{
			error = old + " could not be renamed: " + std::strerror(errno);
			return false;
		}

		uint64_t removed = 0;

		if (!remove_tree(moved, stop, progress, removed))
		{
			error = stop.load() ? "stopped" : moved + ": " + std::strerror(errno);
			return false;
		}

		::unlink(cfg.journal.c_str());
		return true;
	}

	bool start_empty(const move_job& job_in, const config_files& cfg, std::string& error)
	{
		move_job job = job_in;
		job.to = strip_slashes(job.to);
		const std::atomic<bool> never{false};
		const pending p = read_pending(cfg);

		if (p.any && p.step == "copy")
		{
			discard(cfg, never);
		}

		if (!job.to_console)
		{
			const std::string drive = drive_of(job.to, cfg.places);

			if (!drive.empty() && !is_dir(drive))
			{
				error = drive + " is not there";
				return false;
			}
		}

		if (!make_dirs(job.to))
		{
			error = job.to + ": " + std::strerror(errno);
			return false;
		}

		if (!job.to_console)
		{
			// A folder that has an id keeps it (the game data a drive already holds is used as it is).
			const std::string there = read_id(job.to);
			job.id = !there.empty() ? there : job.id.empty() ? new_id() : job.id;

			if (there.empty() && !write_id(job.to, job.id))
			{
				error = id_file(job.to) + ": " + std::strerror(errno);
				return false;
			}
		}

		if (!write_choice(cfg.choice, {job.to_console ? "console" : job.to, job.to_console ? std::string() : job.id, job.fstype}))
		{
			error = cfg.choice + ": " + std::strerror(errno);
			return false;
		}

		return write_vfs(cfg.vfs, job.to_console ? c_console_vfs : job.to + "/", nullptr, error);
	}

	tree_size measure(const std::string& folder)
	{
		tree_size t;
		t.there = is_dir(folder);

		if (!t.there)
		{
			return t;
		}

		std::vector<std::string> folders;
		std::vector<entry> files;
		uint64_t skipped = 0;

		if (!scan_tree(folder, folders, files, skipped, &t.problem))
		{
			t.unreadable = 1;
		}

		for (const entry& e : files)
		{
			t.bytes += e.size;
		}

		t.files = files.size();
		count_names(folder, t.names, t.folders);
		return t;
	}

	folder_sum sum_folder(const std::string& folder, const std::string& part, const std::function<bool()>& go_on)
	{
		folder_sum t;

		if (!is_dir(folder))
		{
			return t;
		}

		const auto unreadable = [&t](const std::string& path)
		{
			if (t.unreadable++ == 0)
			{
				t.problem = path + ": " + std::strerror(errno);
			}
		};

		std::vector<std::pair<std::string, bool>> todo{{folder, false}}; // a folder still to look into, and whether it is `part` or in it
		std::vector<std::pair<std::string, unsigned char>> names;

		while (!todo.empty())
		{
			const auto [here, in_part] = std::move(todo.back());
			todo.pop_back();

			if (!read_names(here, names))
			{
				unreadable(here);
			}

			for (const auto& [name, type] : names)
			{
				if (go_on && !go_on())
				{
					return t;
				}

				const std::string path = here + "/" + name;
				uint64_t size = 0;
				int64_t mtime = 0;

				switch (classify(path, type, size, mtime))
				{
				case kind::folder:
				{
					const bool is_part = path == part;
					t.part_there |= is_part;
					todo.emplace_back(path, in_part || is_part);
					break;
				}
				case kind::file:
					t.bytes += size;
					t.files++;

					if (in_part)
					{
						t.part_bytes += size;
						t.part_files++;
					}

					break;
				case kind::link:
				case kind::other:
					break;
				case kind::unreadable:
					unreadable(path);
					break;
				}
			}
		}

		return t;
	}

	bool confirm_switch(const config_files& cfg, const std::string& current_folder)
	{
		const pending p = read_pending(cfg);

		if (!p.any || p.step != "switched" || strip_slashes(p.to) != strip_slashes(current_folder))
		{
			return false;
		}

		return write_journal(cfg, p.from, p.to, p.id, "cleanup", p.to_console, p.counted ? &p.files : nullptr);
	}

	void test::set_flags(int flags)
	{
		g_test_flags = flags;

		// PS5SX3 TB18.1: ps5_entry.h's checks (the deletion walks' link question) answer the same way.
		ps5::entry::test::set_flags(((flags & test::no_lstat) ? ps5::entry::test::no_lstat : 0) | ((flags & test::unknown_dtype) ? ps5::entry::test::unknown_dtype : 0));
	}

	std::string size_text(uint64_t bytes)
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
			std::snprintf(text, sizeof(text), "%llu KB", static_cast<unsigned long long>((bytes + 1023) / 1024));
		}

		return text;
	}
}
