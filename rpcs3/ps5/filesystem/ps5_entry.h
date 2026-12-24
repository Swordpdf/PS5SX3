// RPCS3-PS5 (PS5SX3 TB18.1): what is at a path, without following a symbolic link, in a title whose lstat() fails.
//
// In the title on the console lstat() fails for every path (ENOSYS in TB14's notes: ps5_hdd0.h test::no_lstat; EPERM or EACCES in Delete
// Game's reports: shelf_uninstall.h), and so does what the platform layer builds on it: fstatat() with AT_SYMLINK_NOFOLLOW (ps5_fstatat calls
// lstat() then) and readlink() (ps5_readlink: lstat(), then EINVAL "not a link" whenever lstat() answers: it never tells a link, on the
// console or anywhere, so it is no link check). realpath() fails too (EPERM: every TB18 report's "realpath(...) failed (errno 1" line,
// ps5_callbacks.cpp), so on the console only readdir()'s type tells a folder from a link (ps5_readdir copies getdents()'s d_type). Every
// check that asked lstat() alone took whatever was there for "not there": TB18's game tiles never started their game (ps5_launcher_hometile.cpp's
// entry_stat(), the same rule as stat_of() here), Game version could not put a kept version back (Resistance 3: the game's folder not seen,
// so not set aside, then ENOTEMPTY), a stopped install's folder was never deleted ("0 file(s) and folder(s) deleted ...; N could not be
// deleted" at every start), the PPU cache's stale temporary files stayed, the PS5SX3 Helper never made a folder for the title
// (Utilities/File.cpp); Clear caches stopped at the title's cache folder, which no call told from a link (shelf_cache.cpp).
//
// - stat_of(): lstat() where it answers; what it says is not there (ENOENT, ENOTDIR) is not there; any other failure asks stat(), which
//   describes a link's target (a link whose target is not there is then not seen).
// - Code that goes into folders (to delete, move or count what is in them) never goes through a link: real_folder() says "folder" only for a
//   folder that is not a link by readdir()'s type (a walk's own, or for a path given alone its folder's listing's), lstat(), or realpath()
//   (its real path is its folder's real path and its name); "unclear" when none of them answers. unlink(), rename() and rmdir() never follow
//   a link at a path's last part (a link is removed or moved itself; an unlink() of a folder fails): clear_tree() unlinks what is unclear, so
//   a link goes and a folder stays.
//
// Plain C++ and POSIX calls (the shelf's code and the host tests use it as it is). The host tests' stand-ins for the console's calls are
// test::set_flags() (lstat() failing, readdir() without types, realpath() failing). Host test: tools/ps5/tests/test-entry-ps5.sh.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::entry
{
	namespace test
	{
		enum : int
		{
			no_lstat = 1,      // lstat() fails (here ENOSYS), as in the title on the console
			unknown_dtype = 2, // readdir() says DT_UNKNOWN for every entry
			no_realpath = 4,   // realpath() fails (EPERM), as in the title on the console
		};

		inline std::atomic<int> g_flags{0};

		inline void set_flags(int flags)
		{
			g_flags.store(flags);
		}

		inline int flags()
		{
			return g_flags.load(std::memory_order_relaxed);
		}
	}

	// A type argument that is not readdir()'s: the entry's type is looked up in its folder's listing when it is needed.
	constexpr int no_type = -1;

	inline int lstat_(const std::string& path, struct ::stat& st)
	{
		if (test::flags() & test::no_lstat)
		{
			errno = ENOSYS;
			return -1;
		}

		return ::lstat(path.c_str(), &st);
	}

	// (A realpath() that resolves links, libc's: one that resolved names only would take every link for no link.)
	inline bool realpath_(const std::string& path, std::string& out)
	{
		if (test::flags() & test::no_realpath)
		{
			errno = EPERM;
			return false;
		}

		char buf[PATH_MAX];

		if (!::realpath(path.c_str(), buf))
		{
			return false;
		}

		out = buf;
		return true;
	}

	inline unsigned char type_of(const dirent& e)
	{
		return (test::flags() & test::unknown_dtype) ? static_cast<unsigned char>(DT_UNKNOWN) : e.d_type;
	}

	// `path` without the '/' at its end (lstat() of "link/" is its target's: the entry itself is asked).
	inline std::string trimmed(const std::string& path)
	{
		std::string p = path;

		while (p.size() > 1 && p.back() == '/')
		{
			p.pop_back();
		}

		return p;
	}

	// The entry at `path`: true with `st` filled, lstat()'s where it answers, else stat()'s (`by_stat`: a link's target's, when it is one).
	// False when it is not there (errno ENOENT or ENOTDIR) or cannot be looked at (stat()'s errno).
	inline bool stat_of(const std::string& path_in, struct ::stat& st, bool* by_stat = nullptr)
	{
		const std::string path = trimmed(path_in);

		if (by_stat)
		{
			*by_stat = false;
		}

		if (lstat_(path, st) == 0)
		{
			return true;
		}

		if (errno == ENOENT || errno == ENOTDIR)
		{
			return false;
		}

		if (by_stat)
		{
			*by_stat = true;
		}

		return ::stat(path.c_str(), &st) == 0;
	}

	// Something is at `path` (stat_of()).
	inline bool exists(const std::string& path)
	{
		struct ::stat st{};
		return stat_of(path, st);
	}

	using name_list = std::vector<std::pair<std::string, unsigned char>>;

	// A folder's names (not "." and "..") with readdir()'s type for each (DT_UNKNOWN when it does not say). False when it does not open.
	inline bool read_names(const std::string& dir, name_list& names)
	{
		names.clear();
		DIR* d = ::opendir(dir.c_str());

		if (!d)
		{
			return false;
		}

		while (const dirent* e = ::readdir(d))
		{
			const std::string name = e->d_name;

			if (name != "." && name != "..")
			{
				names.emplace_back(name, type_of(*e));
			}
		}

		::closedir(d);
		return true;
	}

	// `path` as its folder and its last part ("/a/b/" -> "/a", "b"); false for a path without a last part ("/", "", "x/..").
	inline bool split(const std::string& path, std::string& folder, std::string& name)
	{
		const std::string p = trimmed(path);
		const size_t slash = p.find_last_of('/');
		folder = slash == std::string::npos ? std::string(".") : slash == 0 ? std::string("/") : p.substr(0, slash);
		name = slash == std::string::npos ? p : p.substr(slash + 1);
		return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos;
	}

	// readdir()'s type of the entry at `path` in its folder's listing (DT_UNKNOWN when the listing does not say), or no_type when the name is
	// not in it or the folder does not open.
	inline int type_in_folder(const std::string& path)
	{
		std::string folder, name;

		if (!split(path, folder, name))
		{
			return no_type;
		}

		DIR* d = ::opendir(folder.c_str());

		if (!d)
		{
			return no_type;
		}

		int type = no_type;

		while (const dirent* e = ::readdir(d))
		{
			if (name == e->d_name)
			{
				type = type_of(*e);
				break;
			}
		}

		::closedir(d);
		return type;
	}

	enum class link_answer
	{
		no,
		yes,
		unknown,
	};

	// Whether the entry at `path` is a symbolic link, never following one: readdir()'s `type` of it (no_type: looked up in its folder's
	// listing), lstat(), then realpath() (an entry whose real path is its folder's real path and its name is no link; anything else is one).
	// Nothing there: no. unknown when none of them answers.
	inline link_answer is_link(const std::string& path_in, int type = no_type)
	{
		const std::string path = trimmed(path_in);

		if (type == DT_LNK)
		{
			return link_answer::yes;
		}

		if (type != no_type && type != DT_UNKNOWN)
		{
			return link_answer::no;
		}

		struct ::stat st{};

		if (lstat_(path, st) == 0)
		{
			return S_ISLNK(st.st_mode) ? link_answer::yes : link_answer::no;
		}

		if (errno == ENOENT || errno == ENOTDIR)
		{
			return link_answer::no;
		}

		if (type == no_type)
		{
			const int listed = type_in_folder(path);

			if (listed == DT_LNK)
			{
				return link_answer::yes;
			}

			if (listed != no_type && listed != DT_UNKNOWN)
			{
				return link_answer::no;
			}
		}

		std::string folder, name, real, folder_real;

		if (!split(path, folder, name) || !realpath_(path, real) || !realpath_(folder, folder_real))
		{
			return link_answer::unknown;
		}

		return real == (folder_real == "/" ? std::string() : folder_real) + "/" + name ? link_answer::no : link_answer::yes;
	}

	enum class folder_answer
	{
		folder,     // a folder that is not a link: it may be gone into
		not_folder, // a file, a link (to anything), something else, or nothing
		unclear,    // a folder by stat() or opendir() that may be a link: never gone into
	};

	// Whether `path` is a folder to go into, never through a link: readdir()'s `type` of it (no_type: looked up in its folder's listing), or
	// lstat(); where neither answers, a folder by stat() (or one that opendir() opens) is one only when is_link() says it is no link.
	inline folder_answer real_folder(const std::string& path_in, int type = no_type)
	{
		const std::string path = trimmed(path_in);

		if (type == DT_DIR)
		{
			return folder_answer::folder;
		}

		if (type != no_type && type != DT_UNKNOWN)
		{
			return folder_answer::not_folder;
		}

		struct ::stat st{};

		if (lstat_(path, st) == 0)
		{
			return S_ISDIR(st.st_mode) ? folder_answer::folder : folder_answer::not_folder;
		}

		if (errno == ENOENT || errno == ENOTDIR)
		{
			return folder_answer::not_folder;
		}

		if (type == no_type)
		{
			const int listed = type_in_folder(path);

			if (listed == DT_DIR)
			{
				return folder_answer::folder;
			}

			if (listed != no_type && listed != DT_UNKNOWN)
			{
				return folder_answer::not_folder;
			}
		}

		bool dir = ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);

		if (!dir)
		{
			if (DIR* d = ::opendir(path.c_str()))
			{
				::closedir(d);
				dir = true;
			}
		}

		if (!dir)
		{
			return folder_answer::not_folder;
		}

		switch (is_link(path, DT_UNKNOWN)) // (the listing was asked above)
		{
		case link_answer::no: return folder_answer::folder;
		case link_answer::yes: return folder_answer::not_folder;
		default: return folder_answer::unclear;
		}
	}

	// What clear_tree() did.
	struct clear_result
	{
		std::size_t removed = 0; // files, links and folders removed
		std::size_t failed = 0;  // entries that unlink() or rmdir() refused (they stay)
		std::size_t unclear = 0; // of those, folders that may have been links (real_folder() unclear): unlink()ed, never gone into
		bool stopped = false;    // `stop` said so: the rest stays
		int error = 0;           // the first failure's errno
	};

	// Deletes what is in the folder `dir` (not `dir` itself), depth first and never through a link: a folder that is not one (real_folder())
	// is emptied, then rmdir()ed; anything else, a folder that may be a link too, is unlink()ed (a link goes itself; a folder refuses and
	// stays). `dir` itself must be a folder that is not a link, else nothing is deleted (one failure). `stop` (may be empty) is asked before
	// each entry. True when everything in `dir` went.
	inline bool clear_tree(const std::string& dir, const std::function<bool()>& stop, clear_result& r, int type = no_type, int depth = 0)
	{
		const auto fail = [&r](int error)
		{
			r.failed++;
			r.error = r.error ? r.error : error;
			return false;
		};

		if (depth == 0 && real_folder(dir, type) != folder_answer::folder)
		{
			return fail(ENOTDIR);
		}

		name_list names;

		if (depth > 64 || !read_names(dir, names))
		{
			return fail(depth > 64 ? ELOOP : errno);
		}

		const std::string base = !dir.empty() && dir.back() == '/' ? dir : dir + "/";
		bool all = true;

		for (const auto& [name, listed] : names)
		{
			if (stop && stop())
			{
				r.stopped = true;
				return false;
			}

			const std::string path = base + name;
			const folder_answer f = real_folder(path, listed);

			if (f == folder_answer::folder)
			{
				if (!clear_tree(path, stop, r, listed, depth + 1))
				{
					if (r.stopped)
					{
						return false;
					}

					all = false;
					continue;
				}

				if (::rmdir(path.c_str()) == 0)
				{
					r.removed++;
				}
				else
				{
					all = fail(errno);
				}

				continue;
			}

			if (::unlink(path.c_str()) == 0)
			{
				r.removed++;
				continue;
			}

			const int error = errno;

			if (f == folder_answer::unclear)
			{
				r.unclear++;
			}

			all = fail(error);
		}

		return all;
	}
}
