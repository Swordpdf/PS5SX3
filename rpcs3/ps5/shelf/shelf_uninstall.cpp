// RPCS3-PS5 launcher ("the shelf"): deleting a game of the library (see shelf_uninstall.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_uninstall.h"
#include "shelf_state.h" // custom_config_marker

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <utility>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace shelf
{
	namespace
	{
		constexpr int k_max_depth = 64;           // folders inside folders, at most (a game's own go a dozen deep)
		constexpr size_t k_sfo_max = 64 * 1024;   // a PARAM.SFO is a few KiB

		std::atomic<int> g_flags{0}; // uninstall_test::set_flags

		std::string with_slash(std::string dir)
		{
			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		bool starts_with(const std::string& s, const std::string& prefix)
		{
			return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
		}

		bool ends_with(const std::string& s, const std::string& suffix)
		{
			return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
		}

		// One name of a folder: not empty, not "." or "..", no '/' (nor a NUL, which a C call would cut it at).
		bool valid_name(const std::string& name)
		{
			return !name.empty() && name != "." && name != ".." && name.find('/') == std::string::npos && name.find('\0') == std::string::npos;
		}

		// An absolute path without "//", "." or ".." parts and without a trailing '/' ("/" itself is not one).
		bool normal_path(const std::string& path)
		{
			if (path.size() < 2 || path[0] != '/' || path.back() == '/' || path.find('\0') != std::string::npos)
			{
				return false;
			}

			size_t start = 1;

			while (start <= path.size())
			{
				const size_t slash = path.find('/', start);
				const size_t end = slash == std::string::npos ? path.size() : slash;

				if (!valid_name(path.substr(start, end - start)))
				{
					return false;
				}

				start = end + 1;
			}

			return true;
		}

		// Repeated slashes as one ("/data//rpcs3/" -> "/data/rpcs3/").
		std::string tidy(std::string path)
		{
			for (size_t at = path.find("//"); at != std::string::npos; at = path.find("//", at))
			{
				path.erase(at, 1);
			}

			return path;
		}

		uninstall_places tidied(const uninstall_places& in)
		{
			uninstall_places out = in;

			for (std::string* s : {&out.hdd0_game, &out.caches, &out.hdd1_caches, &out.savedata, &out.pictures, &out.root})
			{
				*s = tidy(*s);
			}

			for (std::vector<std::string>* list : {&out.game_dirs, &out.keep, &out.keep_inside})
			{
				for (std::string& s : *list)
				{
					s = tidy(s);
				}
			}

			return out;
		}

		// "/a/b/c" -> "/a/b/"; "/a" -> "/".
		std::string parent_of(const std::string& path)
		{
			const size_t slash = path.find_last_of('/');
			return slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
		}

		std::string name_of(const std::string& path)
		{
			const size_t slash = path.find_last_of('/');
			return slash == std::string::npos ? path : path.substr(slash + 1);
		}

		// `path` is `other` or holds it (both without a trailing '/', or `other` with one).
		bool holds_or_is(const std::string& path, std::string other)
		{
			while (other.size() > 1 && other.back() == '/')
			{
				other.pop_back();
			}

			return other == path || starts_with(other, path + "/");
		}

		// `path` is in `dir` (any depth below it).
		bool inside(const std::string& path, const std::string& dir)
		{
			const std::string d = with_slash(dir);
			return !d.empty() && path.size() > d.size() && starts_with(path, d);
		}

		bool is_game_category(const std::string& category)
		{
			return category == "HG" || category == "DG" || category == "1P" || category == "HM";
		}

		// An installed game's folder in dev_hdd0/game from the file it boots: its USRDIR/EBOOT.BIN, or (PS5SX3 TB18.1) a PS1 Classic's
		// USRDIR/ISO.BIN.EDAT (shelf_library.h); empty for another path.
		std::string installed_folder_of(const std::string& path)
		{
			for (const std::string tail : {"/USRDIR/EBOOT.BIN", k_ps1_classic_file})
			{
				if (ends_with(path, tail))
				{
					return path.substr(0, path.size() - tail.size());
				}
			}

			return {};
		}

		// What the reason for an errno is, in the menu's words.
		const char* reason_of(int error)
		{
			switch (error)
			{
			case EROFS: return uninstall_reason::read_only;
			case EACCES:
			case EPERM: return uninstall_reason::not_allowed;
			case EBUSY:
			case ETXTBSY: return uninstall_reason::in_use;
			case EXDEV: return uninstall_reason::other_drive;
			case EIO:
			case ENXIO:
			case ENODEV: return uninstall_reason::no_drive;
			default: return uninstall_reason::failed;
			}
		}

		// ---- PS5SX3 TB18.1: what an entry is, without lstat() where the console's title does not have it (see shelf_uninstall.h) ----

		int lstat_(const std::string& path, struct stat* st)
		{
			if (g_flags.load() & uninstall_test::no_lstat)
			{
				errno = EPERM;
				return -1;
			}

			return ::lstat(path.c_str(), st);
		}

		bool realpath_(const std::string& path, std::string& out)
		{
			if (g_flags.load() & uninstall_test::no_realpath)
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

		unsigned char type_of(const dirent& e)
		{
			return (g_flags.load() & uninstall_test::unknown_dtype) ? static_cast<unsigned char>(DT_UNKNOWN) : e.d_type;
		}

		using entry_list = std::vector<std::pair<std::string, unsigned char>>;

		// A folder's names (not "." and "..") with readdir()'s type for each (DT_UNKNOWN when it does not say). False when the folder does not
		// open (errno: opendir()'s).
		bool list_folder(const std::string& dir, entry_list& out)
		{
			out.clear();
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
					out.emplace_back(name, type_of(*e));
				}
			}

			::closedir(d);
			return true;
		}

		// Whether the folder of `path` lists its last name, and readdir()'s type for it there (DT_UNKNOWN when it does not say). False also when
		// the folder does not open.
		bool listed_in_folder(const std::string& path, unsigned char& type)
		{
			type = DT_UNKNOWN;
			const size_t slash = path.find_last_of('/');

			if (slash == std::string::npos)
			{
				return false;
			}

			const std::string dir = slash ? path.substr(0, slash) : std::string("/");
			DIR* d = ::opendir(dir.c_str());

			if (!d)
			{
				return false;
			}

			const std::string name = path.substr(slash + 1);
			bool listed = false;

			while (const dirent* e = ::readdir(d))
			{
				if (name == e->d_name)
				{
					type = type_of(*e);
					listed = true;
					break;
				}
			}

			::closedir(d);
			return listed;
		}

		// `path` is where its folder lists it, not reached through a link: its real path is its folder's real path and its name. 1 yes, 0 no,
		// -1 when realpath() does not answer (`error`: its errno; the console's refuses a title, EPERM). (It rests on a realpath() that resolves
		// links: libc's. The platform layer's ps5_realpath resolves names only and must never be the one called here.)
		int in_place(const std::string& path, int& error)
		{
			const size_t slash = path.find_last_of('/');
			std::string real, parent_real;

			if (slash == std::string::npos)
			{
				error = EINVAL;
				return -1;
			}

			if (!realpath_(path, real) || !realpath_(slash ? path.substr(0, slash) : std::string("/"), parent_real))
			{
				error = errno;
				return -1;
			}

			return real == (parent_real == "/" ? std::string() : parent_real) + path.substr(slash) ? 1 : 0;
		}

		enum class kind : uint8_t
		{
			file,    // a file (where nothing tells, maybe a link to one: unlinked all the same, its size the target's)
			folder,  // a folder, and not a link
			link,    // a symbolic link, or a listed name with nothing behind it: removed itself, never followed
			other,   // neither (a socket, a device): unlinked
			gone,    // nothing there
			unclear, // there, but what it is could not be told: refused, never followed
		};

		struct entry_info
		{
			kind k = kind::unclear;
			uint64_t size = 0;    // a file's
			dev_t dev = 0;        // a folder's drive
			int error = 0;        // unclear: the errno of the call that did not answer (0: the calls answered, and disagree)
			bool untold = false;  // unclear although stat() answered: the menu says "It could not be deleted."
		};

		const char* reason_for(const entry_info& e)
		{
			return e.untold ? uninstall_reason::failed : reason_of(e.error);
		}

		constexpr int k_look_up = -1; // classify()'s type for a path of the plan: readdir()'s for it is looked up in its folder's list

		// What the entry at `path` is. `type`: readdir()'s for it, from a walk of its folder (the entry is listed there), or k_look_up. lstat()
		// first; where it fails with anything but "not there" (the console's title: EPERM), readdir()'s type says a link; then stat(), following
		// a link: a file or something else is unlinked as itself, whatever it is; a folder is one only when readdir() says so, or, when readdir()
		// does not say what it is, realpath() says it is where it is listed (else it is a link to one); a listed name stat() finds nothing behind
		// is a dangling link. A folder neither tells, a stat() that fails otherwise, and readdir() and stat() disagreeing are unclear.
		entry_info classify(const std::string& path, int type_in)
		{
			entry_info e;
			struct stat st{};

			if (lstat_(path, &st) == 0)
			{
				e.k = S_ISLNK(st.st_mode) ? kind::link : S_ISDIR(st.st_mode) ? kind::folder : S_ISREG(st.st_mode) ? kind::file : kind::other;
				e.size = e.k == kind::file && st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
				e.dev = st.st_dev;
				return e;
			}

			if (errno == ENOENT || errno == ENOTDIR)
			{
				e.k = kind::gone;
				return e;
			}

			unsigned char type = DT_UNKNOWN;
			bool listed = true;

			if (type_in == k_look_up)
			{
				listed = listed_in_folder(path, type);
			}
			else
			{
				type = static_cast<unsigned char>(type_in);
			}

			if (type == DT_LNK)
			{
				e.k = kind::link;
				return e;
			}

			if (::stat(path.c_str(), &st) != 0)
			{
				const int error = errno;

				if (error == ENOENT || error == ENOTDIR)
				{
					e.k = listed ? kind::link : kind::gone;
					return e;
				}

				if (error == ELOOP && listed)
				{
					e.k = kind::link; // (a link that leads round to itself)
					return e;
				}

				e.error = error;
				return e;
			}

			if (S_ISDIR(st.st_mode) != (type == DT_DIR) && type != DT_UNKNOWN)
			{
				e.untold = true; // (listed as something else: it changed meanwhile)
				return e;
			}

			if (S_ISDIR(st.st_mode))
			{
				int error = 0;
				const int place = type == DT_DIR ? 1 : in_place(path, error);

				if (place < 0)
				{
					e.error = error;
					e.untold = true;
					return e;
				}

				e.k = place ? kind::folder : kind::link;
				e.dev = st.st_dev;
				return e;
			}

			int error = 0;
			e.k = !S_ISREG(st.st_mode) ? kind::other : type == DT_UNKNOWN && in_place(path, error) == 0 ? kind::link : kind::file;
			e.size = e.k == kind::file && st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0;
			return e;
		}

		// What a path of the plan is (classify, with readdir()'s type from its folder's list).
		entry_info what_is(const std::string& path)
		{
			return classify(path, k_look_up);
		}

		// The game folder (one of the places games are looked in) that holds `path`, the longest one, or "".
		std::string game_dir_of(const std::string& path, const uninstall_places& places)
		{
			std::string best;

			for (const std::string& dir : places.game_dirs)
			{
				if (!dir.empty() && inside(path, dir) && with_slash(dir).size() > best.size())
				{
					best = with_slash(dir);
				}
			}

			return best;
		}

		// No symbolic link (and nothing that is not a folder) between the game folder `dir` and `path`: the folders in between, looked at one by
		// one without following a link (TB18.1: each a folder by classify(), never one it could not tell). (The game folder itself may be a link:
		// it is one of the places the person named.)
		bool no_link_between(const std::string& dir, const std::string& path)
		{
			size_t at = dir.size();

			while (true)
			{
				const size_t slash = path.find('/', at);

				if (slash == std::string::npos)
				{
					return true; // (the path's own last part: its caller looks at it)
				}

				if (what_is(path.substr(0, slash)).k != kind::folder)
				{
					return false;
				}

				at = slash + 1;
			}
		}

		// The title's ID is one that can name folders: one name, not hidden.
		bool usable_id(const std::string& id)
		{
			return valid_name(id) && id[0] != '.' && id[0] != '$';
		}

		std::string sfo_string(const std::vector<uint8_t>& d, uint32_t at, uint32_t length)
		{
			if (at > d.size() || length > d.size() - at)
			{
				return {};
			}

			std::string s(reinterpret_cast<const char*>(d.data() + at), length);
			const size_t nul = s.find('\0');
			return nul == std::string::npos ? s : s.substr(0, nul);
		}

		uint32_t le32(const std::vector<uint8_t>& d, size_t at)
		{
			return static_cast<uint32_t>(d[at]) | static_cast<uint32_t>(d[at + 1]) << 8 | static_cast<uint32_t>(d[at + 2]) << 16 | static_cast<uint32_t>(d[at + 3]) << 24;
		}

		uint32_t le16(const std::vector<uint8_t>& d, size_t at)
		{
			return static_cast<uint32_t>(d[at]) | static_cast<uint32_t>(d[at + 1]) << 8;
		}

		// The path is, or holds, a place kept (keep), or lies in one kept whole (keep_inside).
		bool kept_place(const std::string& path, const uninstall_places& places)
		{
			for (const std::string& k : places.keep)
			{
				if (!k.empty() && holds_or_is(path, k))
				{
					return true;
				}
			}

			for (const std::string& k : places.keep_inside)
			{
				// PS5SX3 TB18.1: the title's folder (kept whole since TB15) holds RPCS3's root in the usual layout (/data/homebrew/PPSA99303/rpcs3),
				// and with it every game of the root's games folder and of dev_hdd0: TB15-TB18 refused them all ("It is not in a place the
				// launcher deletes from"). In the root the other rules decide; its config folder, trophies, licences and dev_flash are kept whole
				// on their own.
				const bool in_root = !places.root.empty() && inside(with_slash(places.root), k) && inside(path, places.root);

				if (!k.empty() && ((inside(path, k) && !in_root) || holds_or_is(path, k)))
				{
					return true;
				}
			}

			return false;
		}

		// Why `p` must not be deleted, or empty: the rules of shelf_uninstall.h, for its part. Looked at when the plan is made and again
		// right before the path goes.
		std::string refusal(const uninstall_path& p, const uninstall_plan& plan, const uninstall_places& places)
		{
			if (!normal_path(p.path) || kept_place(p.path, places))
			{
				return uninstall_reason::outside;
			}

			const std::string parent = parent_of(p.path);
			const std::string name = name_of(p.path);
			const std::string& id = plan.title_id;
			const bool hdd0 = !places.hdd0_game.empty() && parent == with_slash(places.hdd0_game);

			switch (p.part)
			{
			case uninstall_part::game:
			{
				if (!plan.own_copy)
				{
					return hdd0 ? std::string() : uninstall_reason::outside;
				}

				const std::string dir = game_dir_of(p.path, places);
				return !dir.empty() && no_link_between(dir, p.path) ? std::string() : uninstall_reason::outside;
			}
			case uninstall_part::updates:
				return hdd0 && usable_id(id) && name == id ? std::string() : uninstall_reason::outside;
			case uninstall_part::game_data:
			{
				if (!hdd0 || !usable_id(id))
				{
					return uninstall_reason::outside;
				}

				if (standard_title_id(id) && starts_with(name, id))
				{
					return {};
				}

				// Game data whose PARAM.SFO names the title.
				std::string category, title_id;
				return read_sfo_ids(p.path + "/PARAM.SFO", category, title_id) && category == "GD" && title_id == id ? std::string() : uninstall_reason::outside;
			}
			case uninstall_part::caches:
				if (usable_id(id) && !places.caches.empty() && parent == with_slash(places.caches) && name == id)
				{
					return {};
				}

				if (usable_id(id) && !places.hdd1_caches.empty() && parent == with_slash(places.hdd1_caches) && name.size() > id.size() + 1 && starts_with(name, id + "_"))
				{
					return {};
				}

				return !places.pictures.empty() && parent == with_slash(places.pictures) && (ends_with(name, ".icon0.png") || ends_with(name, ".pic1.png")) ?
					std::string() : uninstall_reason::outside;
			case uninstall_part::saves:
				return !places.savedata.empty() && parent == with_slash(places.savedata) && standard_title_id(id) && starts_with(name, id) ? std::string() :
					uninstall_reason::outside;
			}

			return uninstall_reason::outside;
		}

		// The folder that holds `path` is on the same drive as `path` (`dev`: its drive; a folder that is a mount point is another drive's root:
		// not deleted).
		bool same_drive_as_parent(const std::string& path, dev_t dev)
		{
			struct stat parent{};
			return ::stat(parent_of(path).c_str(), &parent) == 0 && parent.st_dev == dev;
		}

		struct measure_state
		{
			const std::atomic<bool>* cancel = nullptr;
			const char* problem = nullptr; // a reason (uninstall_reason), when something in it cannot be deleted
			std::string problem_path;
		};

		// What `path` holds (e: what it is), without following a link or going into another drive; and whether every folder in it can be
		// changed (EROFS, EACCES and EPERM say no; another answer, a call the console does not have, is no answer). TB18.1: an entry that could
		// not be told is a problem too.
		void measure(const std::string& path, const entry_info& e, dev_t drive, int depth, uninstall_path& out, measure_state& m)
		{
			out.entries++;

			const auto problem = [&](const char* reason)
			{
				if (!m.problem)
				{
					m.problem = reason;
					m.problem_path = path;
				}
			};

			if (e.k == kind::unclear)
			{
				problem(reason_for(e));
				return;
			}

			if (e.k != kind::folder)
			{
				out.bytes += e.size; // (a file's; a link and anything else count nothing)
				return;
			}

			if (e.dev != drive)
			{
				problem(uninstall_reason::other_drive);
				return;
			}

			if (depth > k_max_depth)
			{
				problem(uninstall_reason::failed);
				return;
			}

			if (::access(path.c_str(), W_OK) != 0 && (errno == EROFS || errno == EACCES || errno == EPERM))
			{
				problem(reason_of(errno));
			}

			entry_list names;

			if (!list_folder(path, names))
			{
				problem(reason_of(errno));
				return;
			}

			for (const auto& [name, type] : names)
			{
				if (m.cancel && m.cancel->load())
				{
					return;
				}

				const std::string child = path + "/" + name;
				const entry_info ce = classify(child, type);

				if (ce.k != kind::gone)
				{
					measure(child, ce, drive, depth + 1, out, m);
				}
			}
		}

		// A folder's names (sorted: the plan is the same every time) with readdir()'s type for each, without the hidden ones and RPCS3's
		// "$locks".
		entry_list folder_names(const std::string& dir)
		{
			entry_list names;

			if (dir.empty() || !list_folder(dir, names))
			{
				return {};
			}

			names.erase(std::remove_if(names.begin(), names.end(), [](const auto& n) { return !valid_name(n.first) || n.first[0] == '.' || n.first[0] == '$'; }),
				names.end());
			std::sort(names.begin(), names.end());
			return names;
		}

		struct remover
		{
			uninstall_result& r;
			uninstall_progress* progress = nullptr;
			dev_t drive = 0;

			bool fail(const std::string& path, int error, const char* reason = nullptr)
			{
				r.error = reason ? reason : reason_of(error);
				r.error_path = path;
				r.error_number = error;
				return false;
			}

			// Removes `path` (e: what it is) and what is in it: a link or a file is unlinked (a link's target is never touched), a folder emptied
			// first; a folder of another drive is not gone into, and an entry that could not be told stops it (TB18.1). A name that is gone
			// already is not an error.
			bool remove(const std::string& path, const entry_info& e, int depth)
			{
				if (e.k == kind::unclear)
				{
					return fail(path, e.error, reason_for(e));
				}

				if (e.k != kind::folder)
				{
					if (::unlink(path.c_str()) != 0 && errno != ENOENT)
					{
						return fail(path, errno);
					}

					r.files++;
					r.bytes += e.size;

					if (progress)
					{
						progress->bytes += e.size;
						progress->entries++;
					}

					return true;
				}

				if (e.dev != drive)
				{
					return fail(path, EXDEV);
				}

				if (depth > k_max_depth)
				{
					return fail(path, ELOOP);
				}

				entry_list names;

				if (!list_folder(path, names))
				{
					return errno == ENOENT ? true : fail(path, errno);
				}

				for (const auto& [name, type] : names)
				{
					const std::string child = path + "/" + name;
					const entry_info ce = classify(child, type);

					if (ce.k == kind::gone)
					{
						continue;
					}

					if (!remove(child, ce, depth + 1))
					{
						return false;
					}
				}

				if (::rmdir(path.c_str()) != 0 && errno != ENOENT)
				{
					return fail(path, errno);
				}

				r.folders++;

				if (progress)
				{
					progress->entries++;
				}

				return true;
			}
		};
	}

	bool standard_title_id(const std::string& id)
	{
		if (id.size() != 9)
		{
			return false;
		}

		for (size_t i = 0; i < 9; i++)
		{
			const char c = id[i];

			if (i < 4 ? !(c >= 'A' && c <= 'Z') : !(c >= '0' && c <= '9'))
			{
				return false;
			}
		}

		return true;
	}

	bool read_sfo_ids(const std::string& path, std::string& category, std::string& title_id)
	{
		category.clear();
		title_id.clear();
		std::FILE* f = std::fopen(path.c_str(), "rb");

		if (!f)
		{
			return false;
		}

		std::vector<uint8_t> d(k_sfo_max);
		const size_t n = std::fread(d.data(), 1, d.size(), f);
		std::fclose(f);
		d.resize(n);

		// "\0PSF", the version, where the keys and the values start, how many entries; then 16 bytes an entry: the key's offset (16 bits),
		// the format (16), the value's length, its room, its offset (32 each). Little-endian.
		if (d.size() < 20 || d[0] != 0 || d[1] != 'P' || d[2] != 'S' || d[3] != 'F')
		{
			return false;
		}

		const uint32_t keys = le32(d, 8);
		const uint32_t values = le32(d, 12);
		const uint32_t count = le32(d, 16);

		if (count > 256 || 20 + static_cast<size_t>(count) * 16 > d.size())
		{
			return false;
		}

		for (uint32_t i = 0; i < count; i++)
		{
			const size_t e = 20 + static_cast<size_t>(i) * 16;
			const uint32_t key_at = keys + le16(d, e);
			const uint32_t format = le16(d, e + 2);
			const uint32_t length = le32(d, e + 4);
			const uint32_t value_at = values + le32(d, e + 12);

			if (key_at >= d.size() || (format != 0x0204 && format != 0x0004))
			{
				continue;
			}

			const std::string key = sfo_string(d, key_at, static_cast<uint32_t>(std::min<size_t>(d.size() - key_at, 64)));

			if (key == "CATEGORY")
			{
				category = sfo_string(d, value_at, length);
			}
			else if (key == "TITLE_ID")
			{
				title_id = sfo_string(d, value_at, length);
			}
		}

		return true;
	}

	uint64_t uninstall_plan::bytes(bool with_saves) const
	{
		uint64_t n = 0;

		for (const uninstall_path& p : paths)
		{
			n += p.part != uninstall_part::saves || with_saves ? p.bytes : 0;
		}

		return n;
	}

	uint64_t uninstall_plan::entries(bool with_saves) const
	{
		uint64_t n = 0;

		for (const uninstall_path& p : paths)
		{
			n += p.part != uninstall_part::saves || with_saves ? p.entries : 0;
		}

		return n;
	}

	size_t uninstall_plan::count(uninstall_part part) const
	{
		return static_cast<size_t>(std::count_if(paths.begin(), paths.end(), [&](const uninstall_path& p) { return p.part == part; }));
	}

	uint64_t uninstall_plan::bytes_of(uninstall_part part) const
	{
		uint64_t n = 0;

		for (const uninstall_path& p : paths)
		{
			n += p.part == part ? p.bytes : 0;
		}

		return n;
	}

	uninstall_plan plan_uninstall(const game_entry& game_in, const std::vector<game_entry>& library, const uninstall_places& places_in, bool running,
		const std::atomic<bool>* cancel)
	{
		const uninstall_places places = tidied(places_in);
		game_entry game = game_in;
		game.path = tidy(game.path);
		game.icon_path = tidy(game.icon_path);
		game.pic_path = tidy(game.pic_path);
		uninstall_plan plan;
		plan.key = game.key;
		plan.title = game.title;
		plan.title_id = game.title_id;
		plan.kind = game.kind;
		const std::string& id = game.title_id;
		const std::string hdd0 = with_slash(places.hdd0_game);

		const auto refuse = [&](const char* reason, const std::string& path)
		{
			if (plan.refused.empty())
			{
				plan.refused = reason;
				plan.refused_path = path;
			}
		};

		if (running)
		{
			refuse(uninstall_reason::running, {});
		}

		// PS5SX3 TB23 (AI-assisted): the disc the game is on (a disc image, or a disc's folder: for a multi-game disc's other game, the folder
		// its PS3_GM01, ... is in). The games of one multi-game disc go together: the disc is what is deleted, and its other games are not
		// "another game of the library" in it.
		const std::string disc = game.kind == "Installed" ? std::string() : tidy(disc_path_of(game));
		const auto on_this_disc = [&](const game_entry& g) { return !disc.empty() && g.kind != "Installed" && tidy(disc_path_of(g)) == disc; };

		// The other games of the library, and the folder each one is (an installed game is its folder in dev_hdd0/game, not its EBOOT.BIN).
		std::vector<std::string> others;

		for (const game_entry& g : library)
		{
			if (g.key == game.key || on_this_disc(g))
			{
				continue;
			}

			const std::string path = tidy(g.path);
			const std::string folder = g.kind == "Installed" ? installed_folder_of(path) : std::string();
			others.push_back(folder.empty() ? path : folder);
			plan.shared = plan.shared || (!id.empty() && g.title_id == id);
		}

		const auto holds_other_game = [&](const std::string& path)
		{
			return std::any_of(others.begin(), others.end(), [&](const std::string& o) { return !o.empty() && holds_or_is(path, o); });
		};

		// 1. The game itself.
		std::string main;

		if (game.kind == "Installed")
		{
			main = installed_folder_of(game.path);

			if (main.empty() || hdd0.size() < 2 || parent_of(main) != hdd0 || !valid_name(name_of(main)))
			{
				refuse(uninstall_reason::outside, game.path);
				main.clear();
			}
		}
		else
		{
			plan.own_copy = true;
			main = disc;
			plan.storage = starts_with(main, "/mnt/usb") ? uninstall_storage::usb : starts_with(main, "/mnt/ext") ? uninstall_storage::ext : uninstall_storage::console;
			const std::string dir = normal_path(main) ? game_dir_of(main, places) : std::string();

			if (dir.empty() || !no_link_between(dir, main))
			{
				refuse(uninstall_reason::outside, game.path);
				main.clear();
			}
		}

		if (!main.empty() && kept_place(main, places))
		{
			refuse(uninstall_reason::outside, main);
			main.clear();
		}

		if (!main.empty() && holds_other_game(main))
		{
			refuse(uninstall_reason::other_game, main);
			main.clear();
		}

		// A path of the plan (e: what it is). One that is not there is not in it; one that could not be told is, and refuses the plan below (save
		// data: left out). (TB18.1: this asked lstat() alone, and on the console every game was refused and every other path left out.)
		std::vector<uninstall_path> paths;
		const auto add = [&](uninstall_part part, const std::string& path, const entry_info& e)
		{
			if (e.k == kind::gone)
			{
				return;
			}

			uninstall_path p;
			p.part = part;
			p.path = path;
			p.link = e.k == kind::link;
			paths.push_back(p);
		};

		if (!main.empty())
		{
			add(uninstall_part::game, main, what_is(main));
		}

		// 2. The title's folders of dev_hdd0/game: the one named by its ID (a disc game's updates and installed data), the ones whose names start
		// with it, and game data whose PARAM.SFO names it. Not another game of the library's folder, nor another title's game. (They stay while
		// another copy of the game is in the library.) A link's PARAM.SFO is not read; one named after the title goes as a link.
		if (!plan.shared && usable_id(id) && hdd0.size() > 1)
		{
			for (const auto& [name, type] : folder_names(hdd0))
			{
				const std::string full = hdd0 + name;

				if (full == main || holds_other_game(full))
				{
					continue;
				}

				const entry_info e = classify(full, type);

				if (e.k != kind::folder && e.k != kind::link && e.k != kind::unclear)
				{
					continue;
				}

				const bool named = name == id || (standard_title_id(id) && starts_with(name, id));
				std::string category, title_id;
				const bool sfo = e.k == kind::folder && read_sfo_ids(full + "/PARAM.SFO", category, title_id);

				if (sfo && is_game_category(category) && title_id != id)
				{
					continue; // another title's game
				}

				if (named || (sfo && category == "GD" && title_id == id))
				{
					add(name == id ? uninstall_part::updates : uninstall_part::game_data, full, e);
				}
			}
		}

		// 3. Its caches: RPCS3's, the system caches on storage, and the launcher's copies of its pictures (the game's own: they are kept by the
		// game's key).
		if (!plan.shared && usable_id(id))
		{
			if (!places.caches.empty())
			{
				const std::string cache = with_slash(places.caches) + id;
				add(uninstall_part::caches, cache, what_is(cache));
			}

			for (const auto& [name, type] : folder_names(with_slash(places.hdd1_caches)))
			{
				if (name.size() > id.size() + 1 && starts_with(name, id + "_"))
				{
					const std::string cache = with_slash(places.hdd1_caches) + name;
					add(uninstall_part::caches, cache, classify(cache, type));
				}
			}
		}

		for (const std::string* picture : {&game.icon_path, &game.pic_path})
		{
			if (!places.pictures.empty() && !picture->empty() && parent_of(*picture) == with_slash(places.pictures))
			{
				add(uninstall_part::caches, *picture, what_is(*picture));
			}
		}

		// 4. Its save data (deleted only when the person ticks it).
		if (!plan.shared && standard_title_id(id) && !places.savedata.empty())
		{
			for (const auto& [name, type] : folder_names(with_slash(places.savedata)))
			{
				if (starts_with(name, id))
				{
					const std::string save = with_slash(places.savedata) + name;
					add(uninstall_part::saves, save, classify(save, type));
				}
			}
		}

		// Each path checked against the rules, measured (not through a link, not into another drive), and asked whether it can be changed: its
		// folder (where its name is) and every folder in it. Save data that cannot be deleted is left out of the plan (it is kept anyway unless
		// ticked); anything else refuses the whole plan, so that a game is never left half deleted.
		for (uninstall_path& p : paths)
		{
			if (cancel && cancel->load())
			{
				plan.paths.clear();
				return plan;
			}

			if (!refusal(p, plan, places).empty())
			{
				refuse(uninstall_reason::outside, p.path);
				continue;
			}

			const entry_info e = what_is(p.path);

			if (e.k == kind::gone)
			{
				continue;
			}

			measure_state m;
			m.cancel = cancel;

			if (e.k == kind::unclear)
			{
				m.problem = reason_for(e);
				m.problem_path = p.path;
			}
			else if (e.k == kind::folder && !same_drive_as_parent(p.path, e.dev))
			{
				m.problem = uninstall_reason::other_drive;
				m.problem_path = p.path;
			}
			else if (::access(parent_of(p.path).c_str(), W_OK) != 0 && (errno == EROFS || errno == EACCES || errno == EPERM))
			{
				m.problem = reason_of(errno);
				m.problem_path = parent_of(p.path);
			}
			else
			{
				measure(p.path, e, e.dev, 0, p, m);
			}

			if (m.problem && p.part == uninstall_part::saves)
			{
				p.path.clear(); // (left out below)
			}
			else if (m.problem)
			{
				refuse(m.problem, m.problem_path);
			}
		}

		paths.erase(std::remove_if(paths.begin(), paths.end(), [](const uninstall_path& p) { return p.path.empty(); }), paths.end());

		// The order things go in: the game first (when it cannot go, nothing else has), then the title's folders, the caches, the saves.
		std::stable_sort(paths.begin(), paths.end(), [](const uninstall_path& a, const uninstall_path& b) { return a.part < b.part; });
		plan.paths = std::move(paths);

		if (plan.paths.empty())
		{
			refuse(uninstall_reason::nothing, {});
		}

		return plan;
	}

	uninstall_result run_uninstall(const uninstall_plan& plan, bool with_saves, const uninstall_places& places_in, const std::function<bool()>& running,
		uninstall_progress* progress)
	{
		const uninstall_places places = tidied(places_in);
		uninstall_result r;

		if (!plan.refused.empty())
		{
			r.error = plan.refused;
			r.error_path = plan.refused_path;
			return r;
		}

		if (running && running())
		{
			r.error = uninstall_reason::running;
			return r;
		}

		for (const uninstall_path& p : plan.paths)
		{
			if (p.part == uninstall_part::saves && !with_saves)
			{
				continue;
			}

			// Checked again: the rules, and that a folder is still not a link or another drive's root (it was looked at when the page opened).
			if (const std::string why = refusal(p, plan, places); !why.empty())
			{
				r.error = uninstall_reason::outside;
				r.error_path = p.path;
				return r;
			}

			const entry_info e = what_is(p.path);

			if (e.k == kind::gone)
			{
				continue; // (gone already)
			}

			if (e.k == kind::folder && !same_drive_as_parent(p.path, e.dev))
			{
				remover{r}.fail(p.path, EXDEV);
				return r;
			}

			remover rm{r, progress, e.dev};

			if (!rm.remove(p.path, e, 0)) // (an entry that could not be told stops it there)
			{
				return r;
			}

			r.removed.push_back(p);
		}

		r.done = true;
		return r;
	}

	// ---- PS5SX3 TB13: Restore recommended settings ----

	namespace
	{
		// `path` to `path`.bak (a missing one is not an error, a folder is left). PS5SX3 TB13.1: no lstat() (see shelf_uninstall.h).
		void put_aside(const std::string& path, restore_result& r)
		{
			struct stat st{};

			if (!r.ok() || path.empty() || (::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)))
			{
				return;
			}

			if (::rename(path.c_str(), (path + ".bak").c_str()) != 0)
			{
				if (errno != ENOENT)
				{
					r.error_path = path;
					r.error_number = errno;
				}

				return;
			}

			r.moved.push_back(path);
		}

		bool there_not_folder(const std::string& path)
		{
			struct stat st{};
			return !path.empty() && ::stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
		}
	}

	std::vector<std::string> game_config_paths(const std::string& custom_config_dir, const std::string& title_id, const std::string& game_path)
	{
		std::vector<std::string> out;

		if (!game_path.empty())
		{
			out.push_back(game_path + ".yml");
		}

		if (!title_id.empty() && title_id.find('/') == std::string::npos && !custom_config_dir.empty())
		{
			out.push_back(with_slash(custom_config_dir) + "config_" + title_id + ".yml");
		}

		return out;
	}

	std::string own_configuration_file(const std::string& custom_config_dir, const std::string& title_id, const std::string& game_path)
	{
		if (!game_path.empty() && there_not_folder(game_path + ".yml"))
		{
			return game_path + ".yml";
		}

		for (const std::string& path : game_config_paths(custom_config_dir, title_id, std::string()))
		{
			if (!there_not_folder(path))
			{
				continue;
			}

			char first[64] = {};
			size_t n = 0;

			if (std::FILE* f = std::fopen(path.c_str(), "rb"))
			{
				n = std::fread(first, 1, sizeof(first) - 1, f);
				std::fclose(f);
			}

			if (!std::string_view(first, n).starts_with(custom_config_marker))
			{
				return path;
			}
		}

		return {};
	}

	restore_result restore_recommended(const std::string& custom_config_dir, const std::string& title_id, const std::string& game_path)
	{
		restore_result r;

		for (const std::string& path : game_config_paths(custom_config_dir, title_id, game_path))
		{
			put_aside(path, r);
		}

		// (what the boot would still take as the game's own: said, so the amber line is never left without a reason in the log)
		if (const std::string left = r.ok() ? own_configuration_file(custom_config_dir, title_id, game_path) : std::string(); !left.empty())
		{
			r.error_path = left;
			r.error_number = EEXIST;
		}

		return r;
	}

	restore_result restore_recommended_all(const std::string& custom_config_dir, const std::vector<std::string>& game_paths)
	{
		restore_result r;
		std::vector<std::string> names;

		if (!custom_config_dir.empty())
		{
			if (DIR* d = ::opendir(custom_config_dir.c_str()))
			{
				while (const dirent* e = ::readdir(d))
				{
					const std::string name = e->d_name;

					if (name.size() > 11 && name.compare(0, 7, "config_") == 0 && name.compare(name.size() - 4, 4, ".yml") == 0)
					{
						names.push_back(name);
					}
				}

				::closedir(d);
			}
		}

		std::sort(names.begin(), names.end());

		for (const std::string& name : names)
		{
			put_aside(with_slash(custom_config_dir) + name, r);
		}

		for (const std::string& path : game_paths)
		{
			if (!path.empty())
			{
				put_aside(path + ".yml", r);
			}
		}

		return r;
	}

	std::string uninstall_kept(const uninstall_plan& plan, bool with_saves)
	{
		std::string out = with_saves && !plan.shared ? "" : "saves/";
		out += "trophies/licences/settings/patches";

		if (plan.shared)
		{
			out += "/updates/game data/caches (another copy of the game is in the library)";
		}

		return out;
	}

	namespace uninstall_test
	{
		void set_flags(int flags)
		{
			g_flags = flags;
		}
	}
}
