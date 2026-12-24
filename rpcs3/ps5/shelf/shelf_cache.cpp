// RPCS3-PS5 launcher ("the shelf"): Clear caches (see shelf_cache.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_cache.h"

#include "ps5/filesystem/ps5_entry.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace shelf
{
	namespace
	{
		constexpr int k_max_depth = 64;
		const char* const k_dumps[] = {"ppu_progs", "spu_progs", "shaderlog"};

		std::atomic<int> g_flags{0};

		std::string with_slash(std::string dir)
		{
			while (dir.find("//") != std::string::npos)
			{
				dir.erase(dir.find("//"), 1);
			}

			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		bool valid_name(const std::string& name)
		{
			return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
		}

		// A title ID that can name a folder: one name, not hidden, not RPCS3's "$locks".
		bool usable_id(const std::string& id)
		{
			return valid_name(id) && id[0] != '.' && id[0] != '$';
		}

		// The names of `path` below `dir` (which ends with '/'), or none when it is not below it or a name is not a valid one.
		std::vector<std::string> names_below(const std::string& path, const std::string& dir)
		{
			std::vector<std::string> names;

			if (dir.size() < 2 || path.size() <= dir.size() || path.compare(0, dir.size(), dir) != 0 || path.back() == '/')
			{
				return {};
			}

			size_t start = dir.size();

			while (start <= path.size())
			{
				const size_t slash = path.find('/', start);
				const size_t end = slash == std::string::npos ? path.size() : slash;
				std::string name = path.substr(start, end - start);

				if (!valid_name(name))
				{
					return {};
				}

				names.push_back(std::move(name));
				start = end + 1;
			}

			return names;
		}

		int lstat_(const std::string& path, struct stat* st)
		{
			if (g_flags.load() & cache_test::no_lstat)
			{
				errno = ENOSYS;
				return -1;
			}

			return ::lstat(path.c_str(), st);
		}

		int stat_(const std::string& path, struct stat* st)
		{
			const int r = ::stat(path.c_str(), st);

			if (r == 0 && (g_flags.load() & cache_test::odd_mode))
			{
				st->st_mode = (st->st_mode & ~S_IFMT) | S_IFIFO;
			}

			return r;
		}

		bool realpath_(const std::string& path, std::string& out)
		{
			if (g_flags.load() & cache_test::no_realpath)
			{
				errno = ENOSYS;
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

		// Something is at `path`, by any of three calls (TB14.1: never one call alone).
		bool exists(const std::string& path)
		{
			struct stat st{};
			return stat_(path, &st) == 0 || lstat_(path, &st) == 0 || ::access(path.c_str(), F_OK) == 0;
		}

		using name_list = std::vector<std::pair<std::string, unsigned char>>;

		// A folder's names (not "." and "..", sorted) with readdir()'s type for each (DT_UNKNOWN when it does not say). False when it does not open.
		bool read_names(const std::string& dir, name_list& names)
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
					const unsigned char type = (g_flags.load() & cache_test::unknown_dtype) ? static_cast<unsigned char>(DT_UNKNOWN) : e->d_type;
					names.emplace_back(name, type);
				}
			}

			::closedir(d);
			std::sort(names.begin(), names.end());
			return true;
		}

		enum class kind { file, folder, link, other, unreadable };

		struct entry_info
		{
			kind k = kind::unreadable;
			uint64_t size = 0;
			bool have_dev = false;
			dev_t dev = 0;
		};

		// classify()'s type for a path given alone (a path of the plan, a folder on its way), not met in a walk of its folder.
		constexpr int k_look_up = ps5::entry::no_type;

		// What the entry at `path` is (readdir()'s `type` for it, or DT_UNKNOWN), never "nothing" for one that is there: a link by readdir()'s type
		// or lstat(); then stat(); when its mode says neither file nor folder (or stat fails), readdir()'s type, opendir(), open(). A folder that
		// neither readdir() nor lstat() said is not a link is one only when realpath() says it is where it is listed (a link elsewhere is a link).
		// PS5SX3 TB18.1: a path given alone (k_look_up) whose lstat() does not answer takes readdir()'s type for it from its folder's listing
		// (ps5/filesystem/ps5_entry.h). In the title on the console lstat() and realpath() fail for every path, and the plan's paths are given
		// alone: every clear in the TB18 reports stopped at the title's cache folder ("An entry in it could not be read.", errno 1: its unlink(),
		// nothing having told it from a link). Nothing telling still stops the clear.
		entry_info classify(const std::string& path, int type_in)
		{
			entry_info e;
			struct stat st{};
			const bool lstat_said = lstat_(path, &st) == 0;
			int type = type_in;

			if (type == k_look_up)
			{
				const int listed = lstat_said ? ps5::entry::no_type : ps5::entry::type_in_folder(path);
				type = listed == ps5::entry::no_type ? DT_UNKNOWN : listed;
			}

			if (type == DT_LNK)
			{
				e.k = kind::link;
				return e;
			}

			if (lstat_said && S_ISLNK(st.st_mode))
			{
				e.k = kind::link;
				return e;
			}

			bool folder = false;

			if (stat_(path, &st) == 0)
			{
				e.have_dev = true;
				e.dev = st.st_dev;

				if (S_ISDIR(st.st_mode))
				{
					folder = true;
				}
				else if (S_ISREG(st.st_mode))
				{
					e.k = kind::file;
					e.size = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
					return e;
				}
			}

			if (!folder && type == DT_DIR)
			{
				folder = true;
			}

			if (!folder)
			{
				if (DIR* d = ::opendir(path.c_str()))
				{
					::closedir(d);
					folder = true;
				}
			}

			if (folder)
			{
				if (lstat_said || type == DT_DIR)
				{
					e.k = kind::folder;
					return e;
				}

				// Neither readdir() nor lstat() said whether it is a link: its real path must be its parent's real path and its name.
				const size_t slash = path.find_last_of('/');
				std::string real, parent_real;

				if (slash == std::string::npos || !realpath_(path, real) || !realpath_(slash ? path.substr(0, slash) : std::string("/"), parent_real))
				{
					e.k = kind::unreadable;
					return e;
				}

				e.k = real == (parent_real == "/" ? std::string() : parent_real) + path.substr(slash) ? kind::folder : kind::link;
				return e;
			}

			const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);

			if (fd >= 0)
			{
				struct stat fs{};
				bool regular = ::fstat(fd, &fs) == 0 && S_ISREG(fs.st_mode) && !(g_flags.load() & cache_test::odd_mode);
				const off_t end = regular ? static_cast<off_t>(fs.st_size) : ::lseek(fd, 0, SEEK_END);
				::close(fd);
				regular = regular || type == DT_REG || type == DT_UNKNOWN;

				if (regular && end >= 0)
				{
					e.k = kind::file;
					e.size = static_cast<uint64_t>(end);
					return e;
				}

				e.k = kind::other;
				return e;
			}

			e.k = type != DT_UNKNOWN && type != DT_REG ? kind::other : kind::unreadable;
			return e;
		}

		const char* reason_of(int error)
		{
			switch (error)
			{
			case EXDEV: return cache_reason::other_drive;
			default: return cache_reason::failed;
			}
		}

		// What `path` holds (e: what it is), not through a link and not into another drive.
		void measure(const std::string& path, const entry_info& e, dev_t drive, bool have_drive, int depth, cache_path& out)
		{
			out.entries++;

			switch (e.k)
			{
			case kind::file: out.bytes += e.size; return;
			case kind::link: out.link = out.link || depth == 0; return;
			case kind::other: return;
			case kind::unreadable: out.unknown++; return;
			case kind::folder: break;
			}

			name_list names;

			if ((have_drive && e.have_dev && e.dev != drive) || depth > k_max_depth || !read_names(path, names))
			{
				out.unknown++;
				return;
			}

			for (const auto& [name, type] : names)
			{
				const std::string child = path + "/" + name;
				measure(child, classify(child, type), drive, have_drive, depth + 1, out);
			}
		}

		struct planner
		{
			cache_plan& plan;
			dev_t drive = 0;
			bool have_drive = false;

			void add(cache_choice part, const std::string& path, const entry_info& e)
			{
				cache_path p;
				p.part = part;
				p.path = path;
				measure(path, e, drive, have_drive, 0, p);
				plan.paths.push_back(std::move(p));
			}
		};

		// The path may be deleted for this plan: below the per-title caches folder (a title folder of the plan, then at most two names: a ppu-*
		// folder and what is in it), or one name below a debug dump folder (Clear all caches), with only real folders on the way.
		bool allowed(const std::string& path, const cache_plan& plan, const cache_places& places, bool holder)
		{
			const std::string caches = with_slash(places.caches);
			const std::vector<std::string> names = names_below(path, caches);

			if (!names.empty())
			{
				if (names.size() > 3 || (plan.all && names.size() != 1 && !holder) ||
					(!plan.all && std::find(plan.ids.begin(), plan.ids.end(), names[0]) == plan.ids.end()))
				{
					return false;
				}

				std::string at = caches + names[0];

				for (size_t i = 1; i < names.size(); i++)
				{
					if (classify(at, k_look_up).k != kind::folder)
					{
						return false;
					}

					at += "/" + names[i];
				}

				return true;
			}

			if (!plan.all)
			{
				return false;
			}

			const std::string root = with_slash(places.root);

			for (const char* dump : k_dumps)
			{
				const std::string dir = root + dump;
				const std::vector<std::string> below = names_below(path, with_slash(dir));

				if (path == dir)
				{
					return classify(dir, k_look_up).k == kind::link; // (a link in its place: the link itself)
				}

				if (below.size() == 1)
				{
					return classify(dir, k_look_up).k == kind::folder;
				}
			}

			return false;
		}

		struct remover
		{
			cache_result& r;
			cache_progress* progress = nullptr;
			dev_t drive = 0;
			bool have_drive = false;

			bool fail(const std::string& path, const char* why, int error)
			{
				r.error = why;
				r.error_path = path;
				r.error_number = error;
				return false;
			}

			void count_file(uint64_t size)
			{
				r.files++;
				r.bytes += size;

				if (progress)
				{
					progress->bytes += size;
					progress->entries++;
				}
			}

			// Removes `path` (e: what it is) and what is in it: a link or a file is unlinked (a link's target is never touched), a folder emptied
			// first, then rmdir(). An entry that could not be told is unlinked when that works (a file), else the clear stops there.
			bool remove(const std::string& path, const entry_info& e, int depth)
			{
				if (e.k != kind::folder)
				{
					if (::unlink(path.c_str()) != 0 && errno != ENOENT)
					{
						return fail(path, e.k == kind::unreadable ? cache_reason::unknown : reason_of(errno), errno);
					}

					count_file(e.size);
					return true;
				}

				if (have_drive && e.have_dev && e.dev != drive)
				{
					return fail(path, cache_reason::other_drive, EXDEV);
				}

				if (depth > k_max_depth)
				{
					return fail(path, cache_reason::failed, ELOOP);
				}

				name_list names;

				if (!read_names(path, names))
				{
					return errno == ENOENT ? true : fail(path, cache_reason::unknown, errno);
				}

				for (const auto& [name, type] : names)
				{
					const std::string child = path + "/" + name;
					const entry_info ce = classify(child, type);

					if (ce.k == kind::unreadable && !exists(child))
					{
						continue; // (gone meanwhile)
					}

					if (!remove(child, ce, depth + 1))
					{
						return false;
					}
				}

				if (::rmdir(path.c_str()) != 0 && errno != ENOENT)
				{
					return fail(path, reason_of(errno), errno);
				}

				r.folders++;

				if (progress)
				{
					progress->entries++;
				}

				return true;
			}
		};

		bool chosen(const cache_path& p, cache_choice choice)
		{
			return choice == cache_choice::everything || p.part == choice;
		}

		planner make_planner(cache_plan& plan, const cache_places& places)
		{
			planner pl{plan};
			struct stat st{};

			if (!places.caches.empty() && stat_(places.caches, &st) == 0)
			{
				pl.drive = st.st_dev;
				pl.have_drive = true;
			}

			return pl;
		}
	}

	const char* cache_choice_name(cache_choice choice)
	{
		switch (choice)
		{
		case cache_choice::shaders: return "shaders";
		case cache_choice::code: return "ppu+spu";
		case cache_choice::everything: return "everything";
		}

		return "?";
	}

	cache_plan plan_cache_clear(const cache_places& places, const std::vector<std::string>& ids)
	{
		cache_plan plan;
		planner pl = make_planner(plan, places);
		const std::string caches = with_slash(places.caches);

		for (const std::string& id : ids)
		{
			if (usable_id(id) && std::find(plan.ids.begin(), plan.ids.end(), id) == plan.ids.end())
			{
				plan.ids.push_back(id);
			}
		}

		if (caches.size() < 2)
		{
			return plan;
		}

		for (const std::string& id : plan.ids)
		{
			const std::string dir = caches + id;
			const entry_info e = classify(dir, k_look_up);

			if (e.k == kind::unreadable && !exists(dir))
			{
				continue; // (no cache for it)
			}

			name_list names;

			if (e.k != kind::folder || (pl.have_drive && e.have_dev && e.dev != pl.drive) || !read_names(dir, names))
			{
				pl.add(cache_choice::code, dir, e); // (a link: itself; a file; or a folder that does not list: counted as unknown)
				continue;
			}

			for (const auto& [name, type] : names)
			{
				const std::string sub = dir + "/" + name;
				const entry_info se = classify(sub, type);
				name_list inner;

				if (name == "shaders_cache")
				{
					pl.add(cache_choice::shaders, sub, se);
				}
				else if (se.k == kind::folder && !(pl.have_drive && se.have_dev && se.dev != pl.drive) && read_names(sub, inner))
				{
					// A module's folder (ppu-<hash>-<module>): its shaders_cache, and the rest (the PPU objects, the SPU cache).
					for (const auto& [iname, itype] : inner)
					{
						const std::string path = sub + "/" + iname;
						pl.add(iname == "shaders_cache" ? cache_choice::shaders : cache_choice::code, path, classify(path, itype));
					}

					plan.holders.push_back(sub);
				}
				else
				{
					pl.add(cache_choice::code, sub, se);
				}
			}

			plan.holders.push_back(dir);
		}

		return plan;
	}

	cache_plan plan_cache_clear_all(const cache_places& places)
	{
		cache_plan plan;
		plan.all = true;
		planner pl = make_planner(plan, places);
		const std::string caches = with_slash(places.caches);
		name_list names;

		if (caches.size() > 1 && read_names(caches, names))
		{
			for (const auto& [name, type] : names)
			{
				if (valid_name(name))
				{
					pl.add(cache_choice::everything, caches + name, classify(caches + name, type));
				}
			}
		}

		const std::string root = with_slash(places.root);

		for (const char* dump : k_dumps)
		{
			if (root.size() < 2)
			{
				break;
			}

			const std::string dir = root + dump;
			const entry_info e = classify(dir, k_look_up);

			if (e.k == kind::link)
			{
				pl.add(cache_choice::everything, dir, e);
			}
			else if (e.k == kind::folder && read_names(dir, names))
			{
				for (const auto& [name, type] : names)
				{
					pl.add(cache_choice::everything, dir + "/" + name, classify(dir + "/" + name, type));
				}
			}
		}

		return plan;
	}

	cache_result run_cache_clear(const cache_plan& plan, cache_choice choice, const cache_places& places, cache_progress* progress)
	{
		cache_result r;
		cache_plan checked = plan;
		const planner pl = make_planner(checked, places);
		remover rm{r, progress, pl.drive, pl.have_drive};

		if (plan.all)
		{
			choice = cache_choice::everything;
		}

		for (const cache_path& p : plan.paths)
		{
			if (!chosen(p, choice))
			{
				continue;
			}

			if (!allowed(p.path, plan, places, false))
			{
				r.error = cache_reason::outside;
				r.error_path = p.path;
				return r;
			}

			const entry_info e = classify(p.path, k_look_up);

			if (e.k == kind::unreadable && !exists(p.path))
			{
				continue; // (gone already)
			}

			if (!rm.remove(p.path, e, 0))
			{
				return r;
			}

			r.removed.push_back(p.path);
		}

		// The folders the clear emptied (a module's folder whose shaders stay is not empty: rmdir() leaves it).
		if (choice != cache_choice::shaders)
		{
			for (const std::string& dir : plan.holders)
			{
				if (allowed(dir, plan, places, true) && classify(dir, k_look_up).k == kind::folder && ::rmdir(dir.c_str()) == 0)
				{
					r.folders++;
					r.removed.push_back(dir);
				}
			}
		}

		r.done = true;
		return r;
	}

	namespace cache_test
	{
		void set_flags(int flags)
		{
			g_flags = flags;

			// PS5SX3 TB18.1: the folder listings classify() looks a path up in (ps5_entry.h) answer the same way.
			ps5::entry::test::set_flags(((flags & no_lstat) ? ps5::entry::test::no_lstat : 0) | ((flags & unknown_dtype) ? ps5::entry::test::unknown_dtype : 0) |
				((flags & no_realpath) ? ps5::entry::test::no_realpath : 0));
		}
	}
}
