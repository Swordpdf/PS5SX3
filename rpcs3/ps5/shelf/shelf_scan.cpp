// RPCS3-PS5 launcher ("the shelf"): looking for games (see shelf_scan.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "shelf_scan.h"
#include "shelf_lang.h"
#include "shelf_merge.h"

#include "ps5/filesystem/ps5_entry.h"
#include "ps5/filesystem/ps5_title_files.h"
#include "ps5/logging/ps5_log.h"

#include "Crypto/unself.h"
#include "Emu/system_utils.hpp"
#include "Loader/ISO.h"
#include "Loader/PSF.h"
#include "Utilities/File.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <tuple>

#include <sys/stat.h>

namespace shelf
{
	namespace
	{
		// PS5SX3 TB8: what a path names, whatever the path to it: the device and inode of the file or folder (stat follows a symbolic link),
		// with its size and modification time. The same file has the same ones; with them, a file system whose inode numbers do not tell its
		// files apart cannot make two different files one.
		struct identity
		{
			uint64_t dev = 0;
			uint64_t ino = 0;
			int64_t mtime = 0;
			int64_t size = 0;
			bool valid = false; // stat worked, and the inode number is not 0
			// Not compared: whether the path itself is a symbolic link, and a file's other names (hard links). Two names of one file in one
			// folder are expected then. (PS5SX3 TB18.1: the hard links only; a link is asked where it matters, linked().)
			bool other_names = false;

			auto tied() const { return std::tie(dev, ino, mtime, size); }
			bool operator<(const identity& o) const { return tied() < o.tied(); }
			bool operator==(const identity& o) const { return tied() == o.tied(); }
		};

		// The path where a folder shown through another mount really is (scan_config::views), or the path itself.
		std::string real_path(const std::string& path, const std::vector<folder_view>& views)
		{
			for (const folder_view& v : views)
			{
				if (v.shown.empty() || v.real.empty())
				{
					continue;
				}

				if (path.size() >= v.shown.size() && path.compare(0, v.shown.size(), v.shown) == 0)
				{
					return v.real + path.substr(v.shown.size());
				}

				if (path + "/" == v.shown)
				{
					return v.real;
				}
			}

			return path;
		}

		identity identity_of(const std::string& path, const std::vector<folder_view>& views)
		{
			identity id;
			struct stat st{};

			if (::stat(real_path(path, views).c_str(), &st) != 0 || st.st_ino == 0)
			{
				return id;
			}

			id.dev = static_cast<uint64_t>(st.st_dev);
			id.ino = static_cast<uint64_t>(st.st_ino);
			id.mtime = static_cast<int64_t>(st.st_mtime);
			id.size = static_cast<int64_t>(st.st_size);
			id.valid = true;

			// PS5SX3 TB18.1: whether the path itself is a link is asked where two names of one identity meet in a folder (linked() below): lstat()
			// fails for every path in the title on the console, so it said "no link" to all of them; the answer comes from the folder's listing
			// there (ps5/filesystem/ps5_entry.h), and only then (that lists the folder once more).
			id.other_names = !S_ISDIR(st.st_mode) && st.st_nlink > 1;
			return id;
		}

		// The path itself is a symbolic link (readdir()'s type for it in its folder's listing, lstat(), realpath()). One nothing can tell is not
		// taken for a link: its drive is then told apart by its paths only, and no game is left out.
		bool linked(const std::string& path)
		{
			return ps5::entry::is_link(path) == ps5::entry::link_answer::yes;
		}

		// 3 (2026-10-07): the trophy sets of each game's TROPDIR. A library.txt of 2 is still used, its games' TROPDIRs being listed
		// once: reading a big library again (every image's pictures, every folder's size) for that would make the first start slow.
		// TB9: 4, where a disc image remembered without a problem was looked at for an encrypted EBOOT.BIN (3 and 2 were not: such an image is
		// looked at once, see scan_games()).
		// PS5SX3 TB23: 5, with each game's folder of a multi-game disc (game_entry::game_dir) and, for a disc image's first game, the folders of
		// its other games. A library.txt of 4 is still used: each of its disc images is looked at once for other games.
		constexpr const char* k_cache_header = "#shelf-library 5";
		constexpr const char* k_cache_header_4 = "#shelf-library 4";
		constexpr const char* k_cache_header_3 = "#shelf-library 3";
		constexpr const char* k_cache_header_2 = "#shelf-library 2";

		// TB9: what an encrypted disc image that cannot be read says: the amber line under its name, the hero's, and the toast when it is
		// started (shelf_ui.cpp's start_launch refuses a game with a problem). TB8's text, which a library.txt of 3 keeps, is known too.
		// PS5SX3 TB19.6: a key file under any name is found (ISO_keys.h): the texts no longer ask for "named like the .iso", and TB19.5's are
		// still known in a library.txt (is_key_problem).
		constexpr const char* k_problem_no_key = "Encrypted disc image without its key: put its .dkey file next to it (any name works)";
		constexpr const char* k_problem_bad_key = "Encrypted disc image, and no .dkey file found decrypts it: put the disc's own key next to it";
		constexpr const char* k_problem_no_key_tb8 = "No .dkey file next to this image: it cannot be read without its key";
		constexpr const char* k_problem_no_key_tb19 = "Encrypted disc image without its key: put its .dkey file (named like the .iso) next to it";
		constexpr const char* k_problem_bad_key_tb19 = "Encrypted disc image, and its .dkey file does not fit it: put the disc's own key next to it";

		// TB9: what a disc folder whose EBOOT.BIN is still encrypted says (the disc's files copied out of a Redump image as they are, by a tool that
		// does not decrypt it). A PSN game without its licence says which file it needs: the format problem_licence of shelf_lang.h, in English
		// here (the menu shows each problem in its language, translate_problem). (A disc folder without its PS3_DISC.SFB was refused here too until
		// 1.0: Emulator::Load starts it now. AI-assisted)
		constexpr const char* k_problem_encrypted_folder =
			"Encrypted disc files (copied out of a disc image without decrypting it): use the .iso with its .dkey file next to it instead";

		// PS5SX3 TB25: "Nothing to boot" (TB24.1: 35 starts). A disc folder without the EBOOT.BIN RPCS3 boots for it: an install disc's folder
		// (packages only, no game of its own: RPCS3 installs them from the disc or its image, never from a folder), or a copy without its
		// EBOOT.BIN; and an install disc's image or the disc itself, whose packages went in before RPCS3 found nothing of its own to start.
		constexpr const char* k_problem_install_disc_folder =
			"An install disc's files: RPCS3 installs its packages only from the disc itself or its .iso: start the disc or the .iso instead";
		constexpr const char* k_problem_no_executable = "The game's USRDIR/EBOOT.BIN is missing: the disc's files were not all copied (copy the disc again)";
		// (AI-assisted) A disc folder whose EBOOT.BIN has nothing in it. 1.0: 6 reports of 4 consoles, told "did not boot: Invalid file or folder" up
		// to five times in one of them; on three of these consoles another copy of the game had its program.
		constexpr const char* k_problem_empty_executable = "The game's EBOOT.BIN is empty: its files were not all copied (copy the game again)";
		constexpr const char* k_problem_install_disc_done =
			"An install disc: it has no game of its own, and its packages are installed: start the games it installed or updated from the Library";

		// PS5SX3 (AI-assisted, 2026-12-31): a PSN game of which only the update is installed (shelf_library.h, base_game_file).
		constexpr const char* k_problem_update_only = "Only this game's update is installed, not the game itself: install the game's own package (.pkg) too";

		// (AI-assisted) A game's folder a file manager on the console is still copying: its name ends in this until the copy is done, and is another
		// one then. With 1.0 games were started from such a folder on 12 consoles: 8 times it was gone by then, 3 times the game lacked files.
		constexpr std::string_view k_copying = ".ava-part";
		constexpr const char* k_problem_copying = "The copy of this game is not finished: once it is, choose Scan for games";

		// A found game (a candidate that read as one), with what identifies the state of its files.
		struct found
		{
			game_entry game;
			std::string source;   // the path the game was found at (an image, a folder)
			int64_t stamp = 0;    // the modification time of the image, or of the folder's PARAM.SFO
			uint64_t stamp_size = 0;
			bool cached = false;  // taken from library.txt
			bool sets_unread = false; // taken from a library.txt of 2, which has no trophy sets: the game's TROPDIR is listed
			bool key_unchecked = false; // TB9: a disc image taken from a library.txt before 4: its EBOOT.BIN was not looked at
			// PS5SX3 TB23: a disc image's first game: the folders of the image's other games that are games of the library ("PS3_GM01"), and
			// whether they are known (read now, or from a library.txt of 5; one before it never looked)
			std::vector<std::string> extra_dirs;
			bool extras_known = false;
		};

		// What could hold a game.
		struct candidate
		{
			std::string path;     // the image, or the folder
			std::string sfo_path; // for a folder: its PARAM.SFO
			std::string art_dir;  // for a folder: where ICON0.PNG and PIC1.PNG are
			std::string kind;     // "Disc image", "Game folder" or "Installed"
			std::string boot_path;
			int64_t stamp = 0;
			uint64_t stamp_size = 0;
			identity id;          // TB8: what the path names (the image, or the folder)
			std::string game_dir; // PS5SX3 TB23: a game of a multi-game disc other than its first: its folder ("PS3_GM01"), or empty
		};

		// PS5SX3 TB23: the folder of its disc a game is in: PS3_GAME, or the folder of one of a multi-game disc's other games.
		std::string game_folder_of(const candidate& c)
		{
			return c.game_dir.empty() ? std::string("PS3_GAME") : c.game_dir;
		}

		// PS5SX3 TB23: what library.txt remembers a game by (found::source): its image or folder, and for one of a disc image's other games
		// the image's path, "//" and the game's folder ("/data/games/Fighting Edition.iso//PS3_GM01"), as RPCS3's own cache of disc images
		// keeps them apart (iso_cache, RPCS3 PR 18571).
		std::string source_of(const candidate& c)
		{
			return c.kind == "Disc image" && !c.game_dir.empty() ? c.path + "//" + c.game_dir : c.path;
		}

		bool ends_with_nocase(const std::string& s, const char* suffix)
		{
			const size_t n = std::char_traits<char>::length(suffix);

			if (s.size() < n)
			{
				return false;
			}

			for (size_t i = 0; i < n; i++)
			{
				char a = s[s.size() - n + i];
				char b = suffix[i];
				a = static_cast<char>(a >= 'A' && a <= 'Z' ? a - 'A' + 'a' : a);
				b = static_cast<char>(b >= 'A' && b <= 'Z' ? b - 'A' + 'a' : b);

				if (a != b)
				{
					return false;
				}
			}

			return true;
		}

		std::string with_slash(std::string dir)
		{
			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		// A text field of library.txt: the separator, the escape and line breaks are written as \p, \\ and \n.
		std::string escape(const std::string& s)
		{
			std::string out;

			for (const char c : s)
			{
				switch (c)
				{
				case '|': out += "\\p"; break;
				case '\\': out += "\\\\"; break;
				case '\n': out += "\\n"; break;
				case '\r': break;
				default: out += c; break;
				}
			}

			return out;
		}

		std::string unescape(const std::string& s)
		{
			std::string out;

			for (size_t i = 0; i < s.size(); i++)
			{
				if (s[i] == '\\' && i + 1 < s.size())
				{
					const char c = s[++i];
					out += c == 'p' ? '|' : c == 'n' ? '\n' : c;
				}
				else
				{
					out += s[i];
				}
			}

			return out;
		}

		std::vector<std::string> split_fields(const std::string& line)
		{
			std::vector<std::string> fields;
			std::string field;

			for (const char c : line)
			{
				if (c == '|')
				{
					fields.push_back(field);
					field.clear();
				}
				else
				{
					field += c;
				}
			}

			fields.push_back(field);
			return fields;
		}

		// "01.05" is shown as "1.05".
		std::string tidy_version(std::string v)
		{
			while (v.size() > 1 && v[0] == '0' && v[1] >= '0' && v[1] <= '9')
			{
				v.erase(0, 1);
			}

			return v;
		}

		std::string stem_of(const std::string& path)
		{
			const size_t slash = path.find_last_of('/');
			std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
			const size_t dot = name.find_last_of('.');
			return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
		}

		std::string name_of(const std::string& path)
		{
			std::string p = path;

			while (p.size() > 1 && p.back() == '/')
			{
				p.pop_back();
			}

			const size_t slash = p.find_last_of('/');
			return slash == std::string::npos ? p : p.substr(slash + 1);
		}

		uint32_t hash_of(const std::string& s)
		{
			uint32_t h = 2166136261u;

			for (const char c : s)
			{
				h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
			}

			return h;
		}

		void fill_from_sfo(const psf::registry& sfo, game_entry& g)
		{
			g.title = std::string(psf::get_string(sfo, "TITLE"));
			g.title_id = std::string(psf::get_string(sfo, "TITLE_ID"));

			std::string version = std::string(psf::get_string(sfo, "APP_VER"));

			if (version.empty())
			{
				version = std::string(psf::get_string(sfo, "VERSION"));
			}

			g.version = tidy_version(version);
			g.resolutions = psf::get_integer(sfo, "RESOLUTION");
			g.region = region_of(g.title_id);

			// A title may hold a line break (for the XMB's two lines).
			std::replace(g.title.begin(), g.title.end(), '\n', ' ');
			std::replace(g.title.begin(), g.title.end(), '\r', ' ');
		}

		bool read_all(fs::file& f, std::vector<uint8_t>& out, uint64_t max_bytes)
		{
			if (!f)
			{
				return false;
			}

			const uint64_t size = f.size();

			if (size == 0 || size > max_bytes)
			{
				return false;
			}

			out.resize(static_cast<size_t>(size));
			return f.read_at(0, out.data(), out.size()) == out.size();
		}

		bool write_bytes(const std::string& path, const std::vector<uint8_t>& bytes)
		{
			const std::string tmp = path + ".tmp";

			if (!fs::write_file(tmp, fs::rewrite, bytes.data(), bytes.size()))
			{
				fs::remove_file(tmp); // (PS5SX3 TB16.5: cut short on a full storage: not left there)
				return false;
			}

			return fs::rename(tmp, path, true);
		}

		bool looks_like_png(const std::vector<uint8_t>& b)
		{
			static const uint8_t magic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
			return b.size() > 8 && std::equal(magic, magic + 8, b.begin());
		}

		// A folder of a game's TROPDIR is a trophy set, named as RPCS3 names the set's own folder when the game registers it
		// ("NPWR00153_00"). Anything else (a hidden folder, a name library.txt could not hold) is not one.
		bool is_trophy_set_name(const std::string& name)
		{
			if (name.empty() || name[0] == '.')
			{
				return false;
			}

			return std::all_of(name.begin(), name.end(), [](char c)
			{
				return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '.';
			});
		}

		// Adds the set names found in one TROPDIR (in name order) that the game does not have yet.
		void add_trophy_sets(std::vector<std::string> names, std::vector<std::string>& sets)
		{
			std::sort(names.begin(), names.end());

			for (std::string& name : names)
			{
				if (is_trophy_set_name(name) && std::find(sets.begin(), sets.end(), name) == sets.end())
				{
					sets.push_back(std::move(name));
				}
			}
		}

		// The sets of a TROPDIR folder on a disk (nothing when there is none).
		void add_trophy_dir(const std::string& tropdir, std::vector<std::string>& sets)
		{
			std::vector<std::string> names;

			for (const auto& entry : fs::dir(tropdir))
			{
				if (entry.is_directory && entry.name != "." && entry.name != "..")
				{
					names.push_back(entry.name);
				}
			}

			add_trophy_sets(std::move(names), sets);
		}

		std::string join_sets(const std::vector<std::string>& sets)
		{
			std::string out;

			for (const std::string& s : sets)
			{
				out += (out.empty() ? "" : ",") + s;
			}

			return out;
		}

		std::vector<std::string> split_sets(const std::string& text)
		{
			std::vector<std::string> out;
			std::string name;
			std::istringstream in(text);

			while (std::getline(in, name, ','))
			{
				if (!name.empty())
				{
					out.push_back(name);
				}
			}

			return out;
		}

		void collect_extra_games(const std::string& disc, std::vector<candidate>& out);

		// What lies in the game folders and is no game. 199 consoles with 1.0 had files there and an empty library, and the log did not say what
		// they are: it names their kinds now when no game was found, and the empty home screen names those that a player may have meant as a
		// game. (AI-assisted)
		struct other_files
		{
			std::map<std::string, std::pair<size_t, uint64_t>> kinds; // ".rar" -> how many, and the largest one's size
			std::vector<std::string> like_games;                      // by file name: archives, and files as large as a game
			size_t folders = 0;                                       // not looked into any further

			void add(const std::string& name, uint64_t size)
			{
				const size_t dot = name.rfind('.');
				std::string kind = dot == std::string::npos ? std::string() : name.substr(dot);
				std::transform(kind.begin(), kind.end(), kind.begin(), [](char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c); });

				if (kind.size() < 2 || kind.size() > 10 || kind.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789", 1) != std::string::npos)
				{
					kind = "without an ending";
				}

				auto& [count, largest] = kinds[kind];
				count++;
				largest = std::max(largest, size);

				// (packages, also in parts, and the PS3 firmware have lines of their own)
				if (kind == ".rar" || kind == ".zip" || kind == ".7z" ||
					(size >= 100'000'000 && kind != ".pkg" && kind != ".pup" && name.find(".pkg.") == std::string::npos && name.find(".PKG.") == std::string::npos))
				{
					like_games.push_back(name);
				}
			}

			std::string text() const
			{
				std::vector<std::pair<std::string, std::pair<size_t, uint64_t>>> list(kinds.begin(), kinds.end());
				std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.second.second > b.second.second; });
				std::string out;

				for (size_t i = 0; i < list.size() && i < 12; i++)
				{
					const auto& [kind, what] = list[i];
					char one[96];
					std::snprintf(one, sizeof(one), "%s%zu %s (the largest %llu MB)", i ? ", " : "", what.first, kind.c_str(),
						static_cast<unsigned long long>(what.second / 1'000'000));
					out += one;
				}

				if (folders)
				{
					out += (out.empty() ? "" : "; ") + std::to_string(folders) + " folder(s) not looked into any further";
				}

				return out;
			}
		};

		// Finds the disc images and game folders under dir, up to `depth` folders down (a folder that is not itself a game may hold some).
		void collect(const std::string& dir, int depth, const std::atomic<bool>* cancel, std::vector<candidate>& out, other_files& others)
		{
			for (const auto& entry : fs::dir(dir))
			{
				if (cancel && cancel->load())
				{
					return;
				}

				if (entry.name == "." || entry.name == ".." || entry.name.empty() || entry.name[0] == '.')
				{
					continue;
				}

				const std::string full = dir + entry.name;

				if (!entry.is_directory)
				{
					if (ends_with_nocase(entry.name, ".iso"))
					{
						candidate c;
						c.path = c.boot_path = full;
						c.kind = "Disc image";
						c.stamp = entry.mtime;
						c.stamp_size = entry.size;
						out.push_back(std::move(c));
					}
					else
					{
						others.add(entry.name, entry.size);
					}

					continue;
				}

				const std::string folder = full + "/";
				candidate c;
				c.path = c.boot_path = full;
				c.kind = "Game folder";
				bool disc = false;

				if (fs::is_file(folder + "PS3_GAME/PARAM.SFO"))
				{
					c.sfo_path = folder + "PS3_GAME/PARAM.SFO";
					c.art_dir = folder + "PS3_GAME/";
					disc = true;
				}
				else if (fs::is_file(folder + "PARAM.SFO") && fs::is_file(folder + "USRDIR/EBOOT.BIN"))
				{
					c.sfo_path = folder + "PARAM.SFO";
					c.art_dir = folder;

					// PS5SX3 TB23: a game folder of a disc listed itself (a games folder that is a disc's folder): one of its other games
					if (is_extra_game_dir(entry.name))
					{
						c.game_dir = entry.name;
					}
				}
				else
				{
					// (not a drive's recycle bin: what is in it was deleted on a computer) (AI-assisted)
					if (depth > 0 && !ends_with_nocase(entry.name, "$recycle.bin"))
					{
						collect(folder, depth - 1, cancel, out, others);
					}
					else
					{
						others.folders++;
					}

					continue;
				}

				fs::stat_t st;

				if (fs::get_stat(c.sfo_path, st))
				{
					c.stamp = st.mtime;
					c.stamp_size = st.size;
				}

				out.push_back(std::move(c));

				// PS5SX3 TB23: a multi-game disc's folder (Fighting Edition: PS3_GAME, PS3_GM01, PS3_GM02 beside PS3_DISC.SFB): each of its other
				// games, the folder with its PARAM.SFO, which RPCS3 boots as the disc's game (as RPCS3's own game list lists them, add_disc_dir)
				if (disc)
				{
					collect_extra_games(full, out);
				}
			}
		}

		// PS5SX3 TB23: the other games of the multi-game disc whose folder is `disc` (no '/' at its end): its folders PS3_GM01, PS3_GM02, ...
		// with a PARAM.SFO, each a game folder of its own.
		void collect_extra_games(const std::string& disc, std::vector<candidate>& out)
		{
			for (const auto& entry : fs::dir(disc))
			{
				if (!entry.is_directory || !is_extra_game_dir(entry.name) || !fs::is_file(disc + "/" + entry.name + "/PARAM.SFO"))
				{
					continue;
				}

				candidate c;
				c.path = c.boot_path = disc + "/" + entry.name;
				c.kind = "Game folder";
				c.sfo_path = c.path + "/PARAM.SFO";
				c.art_dir = c.path + "/";
				c.game_dir = entry.name;

				fs::stat_t st;

				if (fs::get_stat(c.sfo_path, st))
				{
					c.stamp = st.mtime;
					c.stamp_size = st.size;
				}

				out.push_back(std::move(c));
			}
		}

		// The games installed on the console's disk: packages of category HG (or HM, PlayStation Home) with an EBOOT.BIN. PS5SX3 TB18.1: and PS1
		// Classics (category 1P), whose USRDIR holds ISO.BIN.EDAT instead: RPCS3 boots that file for such a folder, after an EBOOT.BIN
		// (Emulator::GetElfPathFromDir's order). Until TB18 they were not looked at (TB17.4: Silent Hill, SLUS00707, installed from its package and
		// never on the shelf).
		void collect_installed(const std::string& dir, const std::atomic<bool>* cancel, std::vector<candidate>& out)
		{
			for (const auto& entry : fs::dir(dir))
			{
				if (cancel && cancel->load())
				{
					return;
				}

				if (!entry.is_directory || entry.name == "." || entry.name == ".." || entry.name.empty() || entry.name[0] == '.')
				{
					continue;
				}

				const std::string folder = dir + entry.name + "/";
				const bool eboot = fs::is_file(folder + "USRDIR/EBOOT.BIN");

				if (!fs::is_file(folder + "PARAM.SFO") || (!eboot && !fs::is_file(dir + entry.name + k_ps1_classic_file)))
				{
					continue;
				}

				candidate c;
				c.path = dir + entry.name;
				c.boot_path = eboot ? folder + "USRDIR/EBOOT.BIN" : c.path + k_ps1_classic_file;
				c.sfo_path = folder + "PARAM.SFO";
				c.art_dir = folder;
				c.kind = "Installed";

				fs::stat_t st;

				if (fs::get_stat(c.sfo_path, st))
				{
					c.stamp = st.mtime;
					c.stamp_size = st.size;
				}

				out.push_back(std::move(c));
			}
		}

		// PS5SX3 TB19.6: any key file that could be the image's, under any name (next to it, above it when named after the serial, in RPCS3's
		// redump key folder: ISO_keys.h); before, only <name>.dkey / <name>.key next to it
		bool has_key_file(const std::string& iso_path)
		{
			return iso_path.size() >= 5 && iso_file_decryption::has_key_candidates(iso_path);
		}

		// TB9: whether RPCS3 finds a key file for the image. PS5SX3 TB19.6: one named like it (any case, next to it or in RPCS3's redump key
		// folder), taken as it is; or one under another name that decrypts the image (iso_file_decryption::check_type; the look is remembered
		// per image while the image and the key files stay the same). Whether a key named like it fits, only reading the image says:
		// image_eboot_reads().
		bool key_found(const std::string& iso_path)
		{
			const iso_type_status status = iso_file_decryption::check_type(iso_path);
			return status == iso_type_status::REDUMP_ISO || status == iso_type_status::ERROR_PROCESSING_KEY;
		}

		// TB9: whether the image's PS3_GAME/USRDIR/EBOOT.BIN reads as code: 1 when it starts as a SELF ("SCE\0") or an ELF does, 0 when it does
		// not (an encrypted image read without a key that fits), -1 when there is none to read. A Redump image keeps PARAM.SFO and the
		// pictures in its unencrypted regions, so it lists as a game without its key; EBOOT.BIN is in an encrypted one.
		// (PS5SX3 TB23: `folder` the game's folder of the disc: PS3_GAME, or a multi-game disc's PS3_GM01, ...)
		int eboot_reads(iso_archive& archive, const std::string& folder = "PS3_GAME")
		{
			fs::file f(archive.open(folder + "/USRDIR/EBOOT.BIN"));
			unsigned char magic[4] = {};

			if (!f || f.read(magic, sizeof(magic)) != sizeof(magic))
			{
				return -1;
			}

			return std::memcmp(magic, "SCE\0", 4) == 0 || std::memcmp(magic, "\x7f" "ELF", 4) == 0 ? 1 : 0;
		}

		// The same for an image that is not open yet, read with the key RPCS3 finds for it (if any): -1 also when it does not open.
		int image_eboot_reads(const std::string& iso_path, const std::string& folder = "PS3_GAME")
		{
			iso_archive archive(iso_path);
			return archive.is_valid() ? eboot_reads(archive, folder) : -1;
		}

		// PS5SX3 TB23: the folders of a multi-game disc image's other games: those at its top named PS3_GM01, PS3_GM02, ... (RPCS3 PR 18571: what
		// its game list lists of an image, each booted with Emulator::SetGameDir), in name order. Only the image's directory tree is looked at.
		std::vector<std::string> extra_game_dirs(const iso_archive& archive)
		{
			std::vector<std::string> dirs;

			for (const auto& child : archive.root().children)
			{
				if (child && child->metadata.is_directory && is_extra_game_dir(child->metadata.name))
				{
					dirs.push_back(child->metadata.name);
				}
			}

			std::sort(dirs.begin(), dirs.end());
			dirs.erase(std::unique(dirs.begin(), dirs.end()), dirs.end());
			return dirs;
		}

		// The problem of an encrypted image that does not read: no key file found for it, or one that does not fit. PS5SX3 TB19.6: key files
		// there under any name that none decrypts it count as "does not fit".
		std::string key_problem(const std::string& iso_path)
		{
			return key_found(iso_path) || has_key_file(iso_path) ? k_problem_bad_key : k_problem_no_key;
		}

		bool is_key_problem(const std::string& problem)
		{
			return problem == k_problem_no_key || problem == k_problem_bad_key || problem == k_problem_no_key_tb8 || problem == k_problem_no_key_tb19 ||
				problem == k_problem_bad_key_tb19;
		}

		// RPCS3 starts the folder of a disc (PS3_GAME, and PS3_DISC.SFB next to it) as a whole: the disc's PS3_DISC.SFB is what
		// marks the folder as /dev_bdvd. (A PS3_GAME folder on its own is mounted as the PS3_GAME of an empty disc, Emulator::Load; until 1.0 it
		// was refused, "Failed to mount disc directory".) The disc's folder (with a trailing '/') of a game folder that is a disc's, or empty.
		std::string disc_folder_of(const candidate& c)
		{
			if (c.kind != "Game folder")
			{
				return {};
			}

			if (c.art_dir == with_slash(c.path) + "PS3_GAME/")
			{
				return with_slash(c.path);   // the usual layout: folder/PS3_GAME, and folder/PS3_DISC.SFB
			}

			// (PS5SX3 TB23: and a multi-game disc's PS3_GM01, PS3_GM02, ..., which RPCS3 boots as the disc's game only with the disc's
			// PS3_DISC.SFB next to it, as PS3_GAME)
			if (const std::string name = name_of(c.path); name == "PS3_GAME" || is_extra_game_dir(name))
			{
				return with_slash(fs::get_parent_dir(c.path));   // the PS3_GAME folder itself was found
			}

			return {};   // a game copied out of its package (PARAM.SFO and USRDIR): not a disc
		}

		// PS5SX3 TB23: an executable of a disc's game: <disc>/PS3_GAME/USRDIR/EBOOT.BIN, or a multi-game disc's <disc>/PS3_GM01/USRDIR/EBOOT.BIN.
		bool disc_executable(const std::string& executable)
		{
			if (!executable.ends_with("/USRDIR/EBOOT.BIN"))
			{
				return false;
			}

			const std::string folder = name_of(fs::get_parent_dir(executable, 2));
			return folder == "PS3_GAME" || is_extra_game_dir(folder);
		}

		// Whether a file starts as a PS3 program does: a SELF ("SCE\0") or an ELF. (AI-assisted)
		bool is_ps3_program(const std::string& path)
		{
			char magic[4]{};
			const fs::file f(path);
			return f && f.read(magic, sizeof(magic)) == sizeof(magic) && (std::memcmp(magic, "SCE\0", 4) == 0 || std::memcmp(magic, "\x7f" "ELF", 4) == 0);
		}

		// TB9: the file RPCS3 boots for a game's folder: the first file of Emulator::GetElfPathFromDir's list (a disc folder's
		// PS3_GAME/USRDIR/EBOOT.BIN, a package's USRDIR/EBOOT.BIN), or empty. (An installed game is started by its EBOOT.BIN itself.)
		// One at the top of the folder that is no PS3 program, a PS5 app's eboot.bin on a USB drive, only when there is no other. (AI-assisted)
		std::string boot_file_of_folder(const std::string& folder)
		{
			std::string dir = folder;

			while (dir.size() > 1 && dir.back() == '/')
			{
				dir.pop_back();
			}

			std::string top = dir + "/EBOOT.BIN";
			const bool has_top = fs::is_file(top);

			if (has_top && is_ps3_program(top))
			{
				return top;
			}

			for (const char* name : {"/USRDIR/EBOOT.BIN", "/USRDIR/ISO.BIN.EDAT", "/PS3_GAME/USRDIR/EBOOT.BIN"})
			{
				if (std::string path = dir + name; fs::is_file(path))
				{
					return path;
				}
			}

			return has_top ? top : std::string();
		}

		// TB9: what RPCS3 does with a game's executable before it runs it (Emulator::Load): a SELF ("SCE\0") is decrypted, the NPDRM layer of a
		// PSN game's with the key of its licence for a network or a local licence (SELFDecrypter::DecryptNPDRM: the .rap named by its content ID,
		// which rpcs3::utils::get_rap_file_path looks for in dev_hdd0/home/<user>/exdata/; without it "Failed to decrypt content"); an ELF is
		// loaded as it is; anything else is "Invalid or unsupported file format" ("Invalid file or folder").
		struct executable_look
		{
			bool readable = false; // its first four bytes were read
			bool code = false;     // it starts as a SELF or an ELF does
			bool zeros = false;    // its first 16 bytes are zeros, or it is empty: an incomplete copy rather than an encrypted file
			std::string head;      // its first bytes, for the log ("3f a1 0c 77 9e 01 c2 55")
			std::string licence;   // a SELF whose NPDRM layer needs a licence RPCS3 does not find: the licence's content ID
			std::string licence_there; // PS5SX3 TB10: one whose licence RPCS3 finds (at rap_path): its content ID
			std::string rap_path;  // where RPCS3 looks for it
			int licence_type = 0;  // NPD_HEADER::license: 1 network, 2 local
		};

		// A content ID as RPCS3 takes one for a licence's file name (system_utils.cpp: letters, digits, '-' and '_', 48 at most).
		bool is_content_id(const std::string& id)
		{
			return !id.empty() && id.size() <= 0x30 && std::all_of(id.begin(), id.end(), [](char c)
			{
				return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
			});
		}

		// The licence an NPDRM header of a network or a local licence names: whether RPCS3 finds its .rap, where it looks for it. (A header whose
		// content ID cannot name a file is left as no licence.)
		void look_for_licence(const NPD_HEADER& npd, executable_look& look)
		{
			const std::string id = npd.get_content_id();

			if (!is_content_id(id))
			{
				return;
			}

			// (RPCS3 reads the licence's 16 bytes: a shorter file is "invalid", as good as none)
			const std::string rap = rpcs3::utils::get_rap_file_path(id);
			fs::stat_t st{};
			const bool there = !rap.empty() && fs::get_stat(rap, st) && !st.is_directory && st.size >= 16;
			(there ? look.licence_there : look.licence) = id;
			look.rap_path = rap;
			look.licence_type = npd.license;
		}

		executable_look look_at_executable(const std::string& path)
		{
			executable_look look;
			fs::file f(path);

			// A SELF's headers (the SCE header, then its program, ELF and control headers, the NPDRM one among them) are in its first few KB:
			// one read, and they are parsed in memory.
			std::vector<u8> head(f ? static_cast<size_t>(std::min<u64>(f.size(), 16 * 1024)) : 0);

			if (head.size() < 4 || f.read(head.data(), head.size()) != head.size())
			{
				look.zeros = f && head.size() < 4;
				return look;
			}

			const bool self = std::memcmp(head.data(), "SCE\0", 4) == 0;
			look.readable = true;
			look.code = self || std::memcmp(head.data(), "\x7f" "ELF", 4) == 0;
			look.zeros = std::all_of(head.begin(), head.begin() + std::min<size_t>(head.size(), 16), [](u8 b) { return b == 0; });

			for (size_t i = 0; i < std::min<size_t>(head.size(), 8); i++)
			{
				char hex[4];
				std::snprintf(hex, sizeof(hex), i ? " %02x" : "%02x", head[i]);
				look.head += hex;
			}

			// The NPDRM layer is decrypted unless the SCE header's flags say debug (0x8000: SELFDecrypter::LoadMetadata); the key of a network
			// (1) or a local (2) licence is the .rap's, a free one's (3) is RPCS3's own.
			if (!self || head.size() < 0x20 || (head[8] & 0x80))
			{
				return look;
			}

			// (A header longer than that, up to 1 MB, is read whole: SCE header's se_hsize, at 0x10.)
			u64 header_size = 0;

			for (int i = 0; i < 8; i++)
			{
				header_size = header_size << 8 | head[0x10 + i];
			}

			if (header_size > head.size() && header_size <= std::min<u64>(f.size(), 1 << 20))
			{
				head.resize(static_cast<size_t>(header_size));

				if (f.read_at(0, head.data(), head.size()) != head.size())
				{
					return look;
				}
			}

			NPD_HEADER npd{};

			if (!get_npdrm_self_header(fs::make_stream(std::move(head)), npd) || (npd.license != 1 && npd.license != 2))
			{
				return look;
			}

			look_for_licence(npd, look);
			return look;
		}

		// PS5SX3 TB18.1: what the PS1 emulator does with a PS1 Classic's USRDIR/ISO.BIN.EDAT before it reads the game (sceNpDrmIsAvailable,
		// npDrmIsAvailable): an NPDRM file ("NPD\0", its header read as RPCS3's read_npd_edat_header reads it) of a free licence (3) is read as it is,
		// one of a network (1) or a local (2) licence only with the .rap of the header's content ID ("Rap file not found" without it: the game
		// does not start). `readable` and `code` say the header was read and is an NPDRM one.
		executable_look look_at_ps1_image(const std::string& path)
		{
			executable_look look;
			fs::file f(path);

			if (!f || f.size() < 0x80)
			{
				return look;
			}

			NPD_HEADER npd{};
			EDAT_HEADER edat{};
			read_npd_edat_header(&f, npd, edat);
			look.readable = true;
			look.code = std::memcmp(&npd.magic, "NPD\0", 4) == 0;

			if (look.code && (npd.license == 1 || npd.license == 2))
			{
				look_for_licence(npd, look);
			}

			return look;
		}

		// A PS1 or PSP game (category 1P, PE): RPCS3 starts it with an emulator of the firmware's, not with its EBOOT.BIN.
		bool runs_in_firmware_emulator(const psf::registry& sfo)
		{
			const std::string_view category = psf::get_string(sfo, "CATEGORY");
			return category == "1P" || category == "PE";
		}

		// What the log says about a licence RPCS3 does not find.
		std::string licence_words(const std::string& executable, const executable_look& look)
		{
			return fmt::format("%s needs the licence %s.rap (NPDRM, %s licence), which is not in %s", executable, look.licence,
				look.licence_type == 1 ? "network" : "local", look.rap_path.empty() ? std::string("dev_hdd0/home/<user>/exdata/") : fs::get_parent_dir(look.rap_path) + "/");
		}

		// A disc's EBOOT.BIN that RPCS3 cannot load: neither a SELF nor an ELF, and not zeros (the beginning of a file that was not copied).
		bool encrypted_disc_executable(const std::string& executable, const executable_look& look)
		{
			return look.readable && !look.code && !look.zeros && disc_executable(executable);
		}

		// One with nothing in it: the copy of the game did not get that far. (AI-assisted)
		bool empty_disc_executable(const std::string& executable, const executable_look& look)
		{
			return look.zeros && disc_executable(executable);
		}

		// PS5SX3 TB25: the problem of the game folder `path` of the disc folder `disc` (with its '/') when it has no executable RPCS3 boots
		// (boot_file_of_folder: Emulator::BootGame then ends with "Nothing to boot" before it reads anything), and in `why` what was found. A
		// disc's own folder with packages (PS3_GAME/INSDIR, PS3_GAME/PKGDIR, PS3_EXTRA, which Emulator::Load installs) is an install disc's;
		// any other lacks its EBOOT.BIN. TB24.1: install discs copied to a folder (by the helper from the drive too), and a disc folder whose
		// EBOOT.BIN was not copied beside the game's own folder, were started again and again.
		std::string no_executable_problem(const std::string& path, const std::string& disc, std::string& why)
		{
			const bool install_disc = disc == with_slash(path) &&
				(fs::is_dir(disc + "PS3_GAME/INSDIR") || fs::is_dir(disc + "PS3_GAME/PKGDIR") || fs::is_dir(disc + "PS3_EXTRA"));
			why = fmt::format("%s has no EBOOT.BIN for RPCS3 to boot (\"Nothing to boot\"): %s", path, install_disc ?
				"an install disc's folder (packages in PS3_GAME/INSDIR, PKGDIR or PS3_EXTRA, no game of its own), which RPCS3 installs only from the "
				"disc itself or its image" : "the disc's files were not all copied");
			return install_disc ? k_problem_install_disc_folder : k_problem_no_executable;
		}

		// Why a game folder or an installed game cannot start, or empty: TB9, a disc folder whose EBOOT.BIN is still encrypted; a PSN game without
		// its licence; PS5SX3 TB25, a disc folder without its EBOOT.BIN (an install disc's, or an incomplete copy: no_executable_problem). Looked
		// at on every scan, not remembered: each is put right by copying a file, which changes nothing the remembered entry is compared with (an
		// executable's first KB are read, its licence looked for).
		// `why` gets what was found, for the log (TB9's problems).
		std::string start_problem(const candidate& c, std::string& why)
		{
			why.clear();

			if (c.kind != "Game folder" && c.kind != "Installed")
			{
				return {};
			}

			if (with_slash(c.path).find(std::string(k_copying) + "/") != std::string::npos)
			{
				why = fmt::format("%s is still being copied (its name ends in %s until that is done)", c.path, k_copying);
				return k_problem_copying;
			}

			const std::string disc = disc_folder_of(c);
			const std::string boot = c.kind == "Installed" ? c.boot_path : boot_file_of_folder(c.path);
			// (PS5SX3 TB18.1: an installed PS1 Classic's ISO.BIN.EDAT is looked at for its licence; another .EDAT is not)
			const bool ps1_image = c.kind == "Installed" && boot.ends_with(k_ps1_classic_file);
			const executable_look exe = ps1_image ? look_at_ps1_image(boot) :
				boot.empty() || ends_with_nocase(boot, ".EDAT") ? executable_look{} : look_at_executable(boot);

			// TB8: 18 starts of one disc folder whose EBOOT.BIN was encrypted ended "Invalid or unsupported file format", then "did not boot:
			// Invalid file or folder", and the person started it again: the folder says why now, and is not started.
			if (!disc.empty() && encrypted_disc_executable(boot, exe))
			{
				why = fmt::format("%s is neither a SELF nor an ELF (it starts with %s): the disc's files were copied out of an encrypted disc image "
					"without decrypting it", boot, exe.head);
				return k_problem_encrypted_folder;
			}

			if (!disc.empty() && empty_disc_executable(boot, exe))
			{
				why = fmt::format("%s is empty or starts with zeros: the game's files were not all copied", boot);
				return k_problem_empty_executable;
			}

			// PS5SX3 TB25: a disc folder with nothing for RPCS3 to boot says why, and is not started ("Nothing to boot" in 35 TB24.1 starts).
			if (!disc.empty() && boot.empty())
			{
				return no_executable_problem(c.path, disc, why);
			}

			// PS5SX3 (AI-assisted, 2026-12-31): a PSN game of which only the update is installed compiled for up to a minute and then crashed.
			if (c.kind == "Installed")
			{
				if (const char* file = base_game_file(c.path.substr(c.path.find_last_of('/') + 1)); file && !fs::is_file(c.path + "/USRDIR/" + file))
				{
					why = fmt::format("USRDIR/%s is not there, which only the game's own package brings: what is installed is its update", file);
					return k_problem_update_only;
				}
			}

			// TB8: PSN games without their licence ended "did not boot: Failed to decrypt content". (Not a PS1 or PSP game's EBOOT.BIN: it is not
			// what RPCS3 runs. PS5SX3 TB18.1: a PS1 Classic's ISO.BIN.EDAT is what its emulator reads, with that licence.)
			if (!exe.licence.empty() && (ps1_image || !runs_in_firmware_emulator(psf::load_object(c.sfo_path))))
			{
				why = licence_words(boot, exe);
				return format_text(formats(lang::en).problem_licence, (exe.licence + ".rap").c_str());
			}

			return {};
		}

		// The disc's trophy sets: the folders of PS3_GAME/TROPDIR, from the image's directory tree (nothing is read).
		void add_image_trophy_sets(iso_archive& archive, std::vector<std::string>& sets, const std::string& folder = "PS3_GAME")
		{
			if (const iso_fs_node* tropdir = archive.retrieve(folder + "/TROPDIR"); tropdir && tropdir->metadata.is_directory)
			{
				std::vector<std::string> names;

				for (const auto& child : tropdir->children)
				{
					if (child && child->metadata.is_directory && child->metadata.name != "." && child->metadata.name != "..")
					{
						names.push_back(child->metadata.name);
					}
				}

				add_trophy_sets(std::move(names), sets);
			}
		}

		// The TROPDIR sets of a game remembered from a library.txt of 2, as read_candidate() lists them, without reading the rest of the
		// game again.
		void list_trophy_sets(const candidate& c, game_entry& g)
		{
			if (c.kind != "Disc image")
			{
				add_trophy_dir(c.art_dir + "TROPDIR/", g.trophy_sets);
				return;
			}

			// An image that did not read without its key has none.
			if (!g.problem.empty())
			{
				return;
			}

			iso_archive archive(c.path);

			if (archive.is_valid())
			{
				add_image_trophy_sets(archive, g.trophy_sets, game_folder_of(c));
			}
		}

		// Reads a candidate. False when it is not a game (the reason is logged). PS5SX3 TB23: `extras`, for a disc image's first game, gets the
		// folders of the image's other games (a multi-game disc).
		bool read_candidate(const candidate& c, game_entry& g, std::vector<uint8_t>& icon, std::vector<uint8_t>& pic, std::vector<std::string>* extras = nullptr)
		{
			g = game_entry{};
			g.path = c.boot_path;
			g.kind = c.kind;
			g.game_dir = c.game_dir;
			constexpr uint64_t max_art = 24ull << 20;

			if (c.kind == "Disc image")
			{
				g.size_bytes = c.stamp_size;
				iso_archive archive(c.path);

				if (!archive.is_valid())
				{
					ps5::log::info("SHELF", "%s: not a disc image RPCS3 can read", c.path.c_str());
					return false;
				}

				// PS5SX3 TB23: the game's folder of the disc (PS3_GAME, or one of a multi-game disc's other games), and the other games' folders
				const std::string folder = game_folder_of(c);

				if (extras && c.game_dir.empty())
				{
					*extras = extra_game_dirs(archive);
				}

				const psf::registry sfo = archive.open_psf(folder + "/PARAM.SFO");

				if (sfo.empty() && !c.game_dir.empty())
				{
					ps5::log::info("SHELF", "%s: no %s/PARAM.SFO that reads in it: that folder is not one of its games", c.path.c_str(), folder.c_str());
					return false;
				}

				if (sfo.empty())
				{
					// A Redump image without its key reads as nothing at all.
					if (!has_key_file(c.path))
					{
						g.title = stem_of(c.path);
						g.problem = k_problem_no_key;
						ps5::log::info("SHELF", "%s: no PARAM.SFO (no .dkey or .key file for it?)", c.path.c_str());
						return true;
					}

					ps5::log::info("SHELF", "%s: no PS3_GAME/PARAM.SFO in it (not a PS3 game disc, or a wrong key)", c.path.c_str());
					return false;
				}

				fill_from_sfo(sfo, g);

				{
					fs::file f(archive.open(folder + "/ICON0.PNG"));
					read_all(f, icon, max_art);
				}

				{
					fs::file f(archive.open(folder + "/PIC1.PNG"));
					read_all(f, pic, max_art);
				}

				add_image_trophy_sets(archive, g.trophy_sets, folder);

				// TB9: an encrypted image that lists as a game (PARAM.SFO and the pictures are in its unencrypted regions) but cannot start: its
				// EBOOT.BIN does not read without a key that fits. TB8: 18 starts on 11 consoles ended "did not boot: Invalid file or folder",
				// and only then said why; the game says it in the list now, and the start says it instead of trying.
				// (An image without a region table: made of files that were still encrypted, which no key decrypts any more. AI-assisted)
				if (eboot_reads(archive, folder) == 0)
				{
					g.problem = archive.decryption() && !archive.decryption()->has_regions() ? std::string(k_problem_encrypted_folder) : key_problem(c.path);
					ps5::log::info("SHELF", "%s: encrypted, and %s: it is listed with the reason, and not started", c.path.c_str(), g.problem == k_problem_bad_key ?
						"no .dkey or .key file found decrypts it (the ISO log line of find_key names those tried)" : g.problem == k_problem_encrypted_folder ?
						"made of files copied out of a disc image without decrypting it" :
						"no .dkey or .key file next to it, above it or in RPCS3's redump key folder");
				}
			}
			else
			{
				const psf::registry sfo = psf::load_object(c.sfo_path);

				if (sfo.empty())
				{
					ps5::log::info("SHELF", "%s: unreadable PARAM.SFO", c.sfo_path.c_str());
					return false;
				}

				const std::string category = std::string(psf::get_string(sfo, "CATEGORY"));

				// Discs' games (DG), installed games (HG), PS1 classics (1P) and PlayStation Home (HM, m75: NPIA00005, which RPCS3
				// boots like an installed game) are what RPCS3 starts; game data, videos, saves and the rest are not games.
				if (!category.empty() && category != "DG" && category != "HG" && category != "1P" && category != "HM")
				{
					ps5::log::info("SHELF", "%s: category %s is not a game", c.sfo_path.c_str(), category.c_str());
					return false;
				}

				// PS5SX3 TB18.1: an installed folder with ISO.BIN.EDAT and no EBOOT.BIN is a PS1 Classic or nothing RPCS3 starts: it runs the PS1
				// emulator for category 1P alone (another would have it load ISO.BIN.EDAT itself: "Invalid or unsupported file format").
				if (c.kind == "Installed" && c.boot_path.ends_with(k_ps1_classic_file) && category != "1P")
				{
					ps5::log::info("SHELF", "%s: USRDIR/ISO.BIN.EDAT without an EBOOT.BIN, and category %s: not a PS1 Classic", c.path.c_str(),
						category.empty() ? "(none)" : category.c_str());
					return false;
				}

				fill_from_sfo(sfo, g);

				// The size of a game folder: what is in it (for one on a slow disk, once: it is remembered).
				g.size_bytes = c.kind == "Installed" ? 0 : fs::get_dir_size(c.path);

				{
					fs::file f(c.art_dir + "ICON0.PNG");
					read_all(f, icon, max_art);
				}

				{
					fs::file f(c.art_dir + "PIC1.PNG");
					read_all(f, pic, max_art);
				}

				// The trophy sets: TROPDIR next to PARAM.SFO (PS3_GAME/TROPDIR of a disc folder, the game's own folder when installed).
				add_trophy_dir(c.art_dir + "TROPDIR/", g.trophy_sets);
			}

			if (g.title.empty())
			{
				g.title = g.title_id.empty() ? stem_of(c.path) : g.title_id;
			}

			return true;
		}

		bool load_cache(const std::string& path, std::map<std::string, found>& out)
		{
			std::ifstream in(path);

			if (!in)
			{
				return false;
			}

			std::string line;

			if (!std::getline(in, line) || (line != k_cache_header && line != k_cache_header_4 && line != k_cache_header_3 && line != k_cache_header_2))
			{
				return false;
			}

			const bool version_2 = line == k_cache_header_2;
			const bool keys_checked = line == k_cache_header || line == k_cache_header_4;
			const bool version_5 = line == k_cache_header;

			while (std::getline(in, line))
			{
				const std::vector<std::string> f = split_fields(line);

				// source|stamp|stamp_size|key|title|title_id|path|kind|version|region|size|resolutions|icon|pic|problem|trophy sets
				// (the sets' names joined by commas; not in a library.txt of 2)|game folder|other games' folders (PS5SX3 TB23, 5: a multi-game
				// disc's PS3_GM01 or empty; for a disc image's first game, its other games' folders joined by commas)
				if (f.size() < (version_2 ? 15u : version_5 ? 18u : 16u))
				{
					continue;
				}

				found e;
				e.source = unescape(f[0]);
				e.stamp = std::strtoll(f[1].c_str(), nullptr, 10);
				e.stamp_size = std::strtoull(f[2].c_str(), nullptr, 10);
				e.game.key = unescape(f[3]);
				e.game.title = unescape(f[4]);
				e.game.title_id = unescape(f[5]);
				e.game.path = unescape(f[6]);
				e.game.kind = unescape(f[7]);
				e.game.version = unescape(f[8]);
				e.game.region = unescape(f[9]);
				e.game.size_bytes = std::strtoull(f[10].c_str(), nullptr, 10);
				e.game.resolutions = static_cast<uint32_t>(std::strtoul(f[11].c_str(), nullptr, 10));
				e.game.icon_path = unescape(f[12]);
				e.game.pic_path = unescape(f[13]);
				e.game.problem = unescape(f[14]);
				e.game.trophy_sets = version_2 ? std::vector<std::string>{} : split_sets(unescape(f[15]));
				e.sets_unread = version_2;
				e.key_unchecked = !keys_checked && e.game.kind == "Disc image";
				e.cached = true;

				if (version_5)
				{
					e.game.game_dir = unescape(f[16]);
					e.extra_dirs = split_sets(unescape(f[17]));
					e.extras_known = true;
				}

				out[e.source] = std::move(e);
			}

			return true;
		}

		void save_cache(const std::string& path, const std::vector<found>& games)
		{
			std::string text = std::string(k_cache_header) + "\n";

			for (const found& e : games)
			{
				const game_entry& g = e.game;
				text += escape(e.source) + "|" + std::to_string(e.stamp) + "|" + std::to_string(e.stamp_size) + "|" + escape(g.key) + "|" +
					escape(g.title) + "|" + escape(g.title_id) + "|" + escape(g.path) + "|" + escape(g.kind) + "|" + escape(g.version) + "|" +
					escape(g.region) + "|" + std::to_string(g.size_bytes) + "|" + std::to_string(g.resolutions) + "|" + escape(g.icon_path) + "|" +
					escape(g.pic_path) + "|" + escape(g.problem) + "|" + escape(join_sets(g.trophy_sets)) + "|" + escape(g.game_dir) + "|" +
					escape(join_sets(e.extra_dirs)) + "\n";
			}

			const std::string tmp = path + ".tmp";

			if (fs::write_file(tmp, fs::rewrite, text.data(), text.size()))
			{
				fs::rename(tmp, path, true);
			}
			else
			{
				fs::remove_file(tmp); // (PS5SX3 TB16.5: cut short on a full storage: the old one stays)
			}
		}
	}

	std::string safe_file_name(const std::string& key)
	{
		std::string out;

		for (const char c : key)
		{
			const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.';
			out += ok ? c : '_';
		}

		return out.empty() ? "game" : out;
	}

	std::vector<std::string> unique_folders(const std::vector<std::string>& dirs, const std::vector<folder_view>& views, std::vector<std::string>* dropped)
	{
		std::vector<std::string> out;
		std::vector<std::pair<identity, std::string>> seen; // a handful of folders: looked through in order
		std::set<std::string> seen_paths;

		for (const std::string& dir : dirs)
		{
			const std::string folder = with_slash(dir);
			const auto first_path = std::find_if(out.begin(), out.end(), [&](const std::string& o) { return with_slash(o) == folder; });

			if (!seen_paths.insert(folder).second)
			{
				if (dropped)
				{
					dropped->push_back(dir + " is " + (first_path == out.end() ? folder : *first_path));
				}

				continue;
			}

			const identity id = identity_of(folder, views);

			if (id.valid)
			{
				const auto same = std::find_if(seen.begin(), seen.end(), [&](const auto& s) { return s.first == id; });

				if (same != seen.end())
				{
					if (dropped)
					{
						dropped->push_back(dir + " is " + same->second);
					}

					continue;
				}

				seen.emplace_back(id, dir);
			}

			out.push_back(dir);
		}

		return out;
	}

	std::vector<game_entry> scan_games(const scan_config& cfg, scan_report* report_out, const std::atomic<bool>* cancel)
	{
		const auto start = std::chrono::steady_clock::now();
		scan_report report;

		const std::string cache_dir = with_slash(cfg.cache_dir);
		const std::string art_dir = cache_dir + "art/";
		fs::create_path(art_dir);

		std::map<std::string, found> previous;
		load_cache(cache_dir + "library.txt", previous);

		if (const auto unread = std::count_if(previous.begin(), previous.end(), [](const auto& p) { return p.second.sets_unread; }); unread > 0)
		{
			ps5::log::info("SHELF", "library.txt is of version 2: the trophy sets of its %zu game(s) are looked for once", static_cast<size_t>(unread));
		}

		// TB9: a library.txt before 4: its disc images remembered without a problem are looked at once for an encrypted EBOOT.BIN.
		const auto unchecked_image = [](const auto& p) { return p.second.key_unchecked && p.second.game.problem.empty(); };

		if (const auto unchecked = std::count_if(previous.begin(), previous.end(), unchecked_image); unchecked > 0)
		{
			ps5::log::info("SHELF", "library.txt is of a version before 4: its %zu disc image(s) are looked at once for an encrypted EBOOT.BIN without its key",
				static_cast<size_t>(unchecked));
		}

		// TB8: each game folder once (testers saw every game of a USB drive twice: on a drive that ignores case, the usual places "ps3" and
		// "PS3" are one folder).
		std::vector<std::string> dropped_folders;
		const std::vector<std::string> game_dirs = unique_folders(cfg.game_dirs, cfg.views, &dropped_folders);
		report.folders_dropped = dropped_folders.size();

		for (const std::string& note : dropped_folders)
		{
			ps5::log::info("SHELF", "game folder %s: looked in once", note.c_str());
		}

		// (TB8: the installed games first: one that a game folder reaches too, a folder of RPCS3's whole root listed in ps5.yml, stays an
		// installed game, started from its dev_hdd0 folder as RPCS3 starts them.)
		std::vector<candidate> candidates;

		if (!cfg.installed_dir.empty())
		{
			collect_installed(with_slash(cfg.installed_dir), cancel, candidates);
		}

		other_files others;

		for (const std::string& dir : game_dirs)
		{
			collect(with_slash(dir), 2, cancel, candidates, others);
		}

		for (const std::string& dir : cfg.top_dirs)
		{
			other_files not_meant; // (a drive's top holds anything)
			collect(with_slash(dir), 0, cancel, candidates, not_meant);
		}

		// TB8: each file once. An image or a folder found again through another path (a game folder inside another one that is listed too,
		// a symbolic link to a folder listed already) is left out, the first path found staying (the installed games, then the game folders
		// in their order: the usual places, ps5.yml's, the person's). A file system whose inode numbers do not tell its files apart (two names
		// of one folder with one identity, neither of them a link) is only checked by path.
		{
			std::set<uint64_t> unreliable;
			std::map<std::string, std::map<identity, const candidate*>> by_folder;

			for (candidate& c : candidates)
			{
				c.id = identity_of(c.path, cfg.views);

				if (!c.id.valid)
				{
					continue;
				}

				const std::string folder = fs::get_parent_dir(c.path);
				const auto [it, added] = by_folder[folder].emplace(c.id, &c);

				if (!added && it->second->path != c.path && !c.id.other_names && !it->second->id.other_names && !linked(c.path) && !linked(it->second->path) &&
					unreliable.insert(c.id.dev).second)
				{
					ps5::log::warning("SHELF", "%s and %s have one identity (device %llu, inode %llu): the files of that drive are told apart by their paths only",
						it->second->path.c_str(), c.path.c_str(), static_cast<unsigned long long>(c.id.dev), static_cast<unsigned long long>(c.id.ino));
				}
			}

			std::vector<candidate> kept;
			std::set<std::string> seen_paths;
			std::map<identity, std::string> seen_ids;
			kept.reserve(candidates.size());

			for (candidate& c : candidates)
			{
				std::string first;

				if (!seen_paths.insert(c.path).second)
				{
					first = c.path;
				}
				else if (c.id.valid && !unreliable.count(c.id.dev))
				{
					if (const auto [it, added] = seen_ids.emplace(c.id, c.path); !added)
					{
						first = it->second;
					}
				}

				if (first.empty())
				{
					kept.push_back(std::move(c));
					continue;
				}

				// (the first few of a big library's duplicates by name, then only how many)
				if (++report.duplicates <= 8)
				{
					if (first == c.path)
					{
						ps5::log::info("SHELF", "%s: found through two game folders: listed once", c.path.c_str());
					}
					else
					{
						ps5::log::info("SHELF", "%s is %s: listed once", c.path.c_str(), first.c_str());
					}
				}
			}

			if (report.duplicates > 8)
			{
				ps5::log::info("SHELF", "... %zu disc images and folders in all were found a second time through another path and listed once", report.duplicates);
			}

			candidates = std::move(kept);
		}

		std::sort(candidates.begin(), candidates.end(), [](const candidate& a, const candidate& b) { return a.path < b.path; });
		report.candidates = candidates.size();

		std::vector<found> result;
		std::set<std::string> used_keys;
		bool cancelled = false;

		// One game (PS5SX3 TB23: a candidate, or one of a multi-game disc image's other games): its entry goes into `result`. False when it is
		// not a game. `extras`, for a disc image's first game: the folders of the image's other games (read from the image, or remembered).
		const auto scan_one = [&](const candidate& c, std::vector<std::string>* extras) -> bool
		{
			found e;
			const std::string source = source_of(c);
			const std::string folder = game_folder_of(c);
			const auto it = previous.find(source);
			const auto art_exists = [](const std::string& p) { return p.empty() || fs::is_file(p); };

			// Two games with one ID (two dumps, a folder and an image; PS5SX3 TB23: the games of a multi-game disc that share its ID) keep separate
			// keys and pictures.
			const auto take_key = [&](found& f)
			{
				if (used_keys.count(f.game.key))
				{
					char suffix[16];
					std::snprintf(suffix, sizeof(suffix), "@%08x", hash_of(source));
					f.game.key += suffix;
				}

				used_keys.insert(f.game.key);
			};

			// (A PARAM.SFO rewritten within the second it was read, by an update, keeps its time and size: fresh_ids reads those again.)
			// TB9: an encrypted image remembered without a key that fits it is read again once one is there (a .dkey put next to it changes
			// nothing the entry is checked against): when RPCS3 finds a key file for it, its EBOOT.BIN is tried with that key. PS5SX3 TB18.1: and
			// an installed game remembered with another file to boot than its folder has now (an EBOOT.BIN, a PS1 Classic's ISO.BIN.EDAT).
			if (it != previous.end() && it->second.stamp == c.stamp && it->second.stamp_size == c.stamp_size && it->second.game.path == c.boot_path &&
				art_exists(it->second.game.icon_path) && art_exists(it->second.game.pic_path) && !cfg.fresh_ids.count(it->second.game.title_id) &&
				!(c.kind == "Disc image" && is_key_problem(it->second.game.problem) && key_found(c.path) && image_eboot_reads(c.path, folder) == 1))
			{
				e = it->second;
				e.cached = true;
				e.game.game_dir = c.game_dir; // (what the files say: a library.txt before 5 has none)
				report.remembered++;

				if (c.kind == "Disc image")
				{
					// TB9: the reason says what is there now (a key file put next to the image that does not fit it, or taken away), in the words
					// of this build (a library.txt of 3 has TB8's).
					if (is_key_problem(e.game.problem))
					{
						e.game.problem = key_problem(c.path);
					}
					// TB9: an image remembered from a library.txt before 4 was never looked at for an encrypted EBOOT.BIN: once, now (with the
					// key RPCS3 finds for it, if any).
					else if (e.key_unchecked && e.game.problem.empty() && image_eboot_reads(c.path, folder) == 0)
					{
						e.game.problem = key_problem(c.path);
						ps5::log::info("SHELF", "%s: encrypted, and without a key that fits it (looked at once, from a library.txt before 4): it is listed with the "
							"reason, and not started", c.path.c_str());
					}

					e.key_unchecked = false;

					// PS5SX3 TB23: an image remembered from a library.txt before 5 was never looked at for the other games of a multi-game disc:
					// once, now (its directory tree).
					if (extras && c.game_dir.empty())
					{
						if (e.extras_known)
						{
							*extras = e.extra_dirs;
						}
						else if (iso_archive archive(c.path); archive.is_valid())
						{
							*extras = extra_game_dirs(archive);
							ps5::log::info("SHELF", "%s: looked at once for the other games of a multi-game disc (from a library.txt before 5): %zu", c.path.c_str(),
								extras->size());
						}
					}
				}

				// From a library.txt of 2: the game's TROPDIR is listed now, and kept from then on.
				if (e.sets_unread)
				{
					list_trophy_sets(c, e.game);
					e.sets_unread = false;
				}

				// A remembered game keeps its key, unless another game of this scan took it.
				take_key(e);
			}
			else
			{
				std::vector<uint8_t> icon, pic;
				game_entry g;

				if (!read_candidate(c, g, icon, pic, extras))
				{
					report.rejected++;

					if (c.kind == "Disc image" && c.game_dir.empty())
					{
						report.unreadable_images.push_back(name_of(c.path));
					}

					return false;
				}

				e.source = source;
				e.stamp = c.stamp;
				e.stamp_size = c.stamp_size;
				e.game = std::move(g);
				e.cached = false;
				report.read++;

				// The key: the title ID, or the file's name for a game without one (PS5SX3 TB23: one of a disc image's other games without one,
				// its folder's: "file:PS3_GM01").
				e.game.key = e.game.title_id.empty() ? "file:" + name_of(source) : e.game.title_id;
				take_key(e);

				const std::string art_base = art_dir + safe_file_name(e.game.key);
				e.game.icon_path.clear();
				e.game.pic_path.clear();

				if (looks_like_png(icon) && write_bytes(art_base + ".icon0.png", icon))
				{
					e.game.icon_path = art_base + ".icon0.png";
				}

				if (looks_like_png(pic) && write_bytes(art_base + ".pic1.png", pic))
				{
					e.game.pic_path = art_base + ".pic1.png";
				}
			}

			// A game's update (dev_hdd0/game/<ID>/, which RPCS3 boots a disc game from once it is there) may carry a TROPDIR of its own, and
			// sceNpTrophyRegisterContext looks there first. An update changes nothing the remembered entry is checked against, so this is
			// looked at on every scan too (the sets found once stay in library.txt).
			if (!cfg.installed_dir.empty() && !e.game.title_id.empty() && e.game.title_id.find('/') == std::string::npos && e.game.title_id[0] != '.')
			{
				add_trophy_dir(with_slash(cfg.installed_dir) + e.game.title_id + "/TROPDIR/", e.game.trophy_sets);
			}

			// TB9: a disc folder whose EBOOT.BIN is still encrypted and a PSN game without its licence are shown with the reason: the person can
			// put it right without the remembered entry knowing, so it is looked at again on every scan. The log says what was found when it differs
			// from what library.txt had (once, not at every start), and when it is gone.
			if (c.kind == "Game folder" || c.kind == "Installed")
			{
				std::string why;
				std::string problem = start_problem(c, why);

				if (problem != e.game.problem && !why.empty())
				{
					ps5::log::info("SHELF", "%s: %s: it is listed with the reason, and not started", c.path.c_str(), why.c_str());
				}
				else if (problem.empty() && !e.game.problem.empty())
				{
					ps5::log::info("SHELF", "%s: nothing keeps it from starting now (it had: %s)", c.path.c_str(), e.game.problem.c_str());
				}

				e.game.problem = std::move(problem);
			}

			result.push_back(std::move(e));
			return true;
		};

		for (const candidate& c : candidates)
		{
			if (cancel && cancel->load())
			{
				cancelled = true;
				break;
			}

			const bool image = c.kind == "Disc image" && c.game_dir.empty();
			std::vector<std::string> extras;
			const size_t first = result.size();

			if (!scan_one(c, image ? &extras : nullptr) || !image)
			{
				continue;
			}

			// PS5SX3 TB23: a multi-game disc image: each of its other games after its first (they share the image; RPCS3 boots each one's folder,
			// Emulator::SetGameDir). What the first game's entry keeps is the folders that are games of the library (one that does not read is
			// not looked at again until the image changes).
			std::vector<std::string> games_of_image;

			for (const std::string& dir : extras)
			{
				if (cancel && cancel->load())
				{
					cancelled = true;
					break;
				}

				candidate other = c;
				other.game_dir = dir;

				if (scan_one(other, nullptr))
				{
					games_of_image.push_back(dir);
				}
			}

			result[first].extra_dirs = std::move(games_of_image);
			result[first].extras_known = true;

			if (!result[first].extra_dirs.empty() && !result[first].cached)
			{
				ps5::log::info("SHELF", "%s: a multi-game disc: %zu other game(s) (%s)", c.path.c_str(), result[first].extra_dirs.size(),
					join_sets(result[first].extra_dirs).c_str());
			}

			if (cancelled)
			{
				break;
			}
		}

		// TB8: a game remembered with the key take_key gave a second game of its ID ("BLUS30127@1a2b3c4d"), now the only game with that ID (the
		// other was the same file through another path, or is gone), has the title ID as its key again: what the person did with the game
		// before the second one came (favourite, play time, options) is kept under it.
		{
			std::map<std::string, int> per_base;
			std::set<std::string> keys;
			const auto base_of = [](const found& f) { return f.game.title_id.empty() ? "file:" + name_of(f.source) : f.game.title_id; };

			for (const found& f : result)
			{
				per_base[base_of(f)]++;
				keys.insert(f.game.key);
			}

			for (found& f : result)
			{
				const std::string base = base_of(f);

				if (f.game.key.size() == base.size() + 9 && f.game.key.compare(0, base.size() + 1, base + "@") == 0 && per_base[base] == 1 && !keys.count(base))
				{
					ps5::log::info("SHELF", "%s: the only game with this ID now: its key is %s again", f.game.key.c_str(), base.c_str());
					keys.erase(f.game.key);
					keys.insert(base);
					f.game.key = base;
				}
			}
		}

		report.games = result.size();

		if (result.empty() && !cancelled)
		{
			if (const std::string text = others.text(); !text.empty())
			{
				ps5::log::info("SHELF", "no game found; the game folders hold: %s", text.c_str());
			}

			report.unreadable_images.insert(report.unreadable_images.end(), others.like_games.begin(), others.like_games.end());
		}

		if (!cancelled)
		{
			save_cache(cache_dir + "library.txt", result);
		}

		std::vector<game_entry> games;

		for (found& e : result)
		{
			games.push_back(std::move(e.game));
		}

		report.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		if (report_out)
		{
			*report_out = report;
		}

		return games;
	}

	const char* const k_problem_no_ps1_emulator = "This PS1 game runs in the PS3 firmware's PS1 emulator, which is not installed: put PS3UPDAT.PUP (4.92 or newer) on a USB drive (or in the games folder) and choose Scan for games";
	const char* const k_problem_bad_firmware_file = "The PS3UPDAT.PUP found is damaged, incomplete or not for the PS3, so the PS3 firmware is not installed. Download it again, copy it again and choose Scan for games";

	std::string ps1_emulator_path()
	{
		// (Emulator::Load's "1P" branch: argv[0] /dev_flash/ps1emu/ps1_newemu.self, dev_flash where vfs.yml puts it)
		const std::string flash = rpcs3::utils::get_flash_dir();
		return flash.empty() ? std::string() : flash + "ps1emu/ps1_newemu.self";
	}

	namespace
	{
		// The game's PARAM.SFO for `path` as RPCS3 is given it: in the disc image, in the folder's PS3_GAME or in the folder, or two folders up
		// from its USRDIR/EBOOT.BIN. Empty when there is none to read.
		psf::registry param_sfo_of(const std::string& path)
		{
			if (ends_with_nocase(path, ".iso"))
			{
				if (iso_archive archive(path); archive.is_valid())
				{
					return archive.open_psf("PS3_GAME/PARAM.SFO");
				}

				return {};
			}

			if (fs::is_dir(path))
			{
				const std::string dir = with_slash(path);
				return psf::load_object(fs::is_file(dir + "PS3_GAME/PARAM.SFO") ? dir + "PS3_GAME/PARAM.SFO" : dir + "PARAM.SFO");
			}

			return psf::load_object(fs::get_parent_dir(path, 2) + "/PARAM.SFO");
		}
	}

	const char* const k_problem_image_without_key = k_problem_no_key;
	const char* const k_problem_drive_gone = "This game's drive is not connected: connect it, and its games are in the list again";
	const char* const k_problem_files_gone = "This game's files are no longer there: they were moved, renamed or deleted";
	const char* const k_problem_damaged = "The game's files are damaged or not complete: copy or install the game again";

	bool image_program_reads(const std::string& path)
	{
		return image_eboot_reads(path) == 1;
	}

	image_shortage image_shortage_of(const std::string& path)
	{
		image_shortage out;

		if (!ends_with_nocase(path, ".iso"))
		{
			return out;
		}

		const fs::file image(path);
		unsigned char pvd[136] = {};

		if (!image || image.read_at(ISO_DESCRIPTORS_OFFSET, pvd, sizeof(pvd)) != sizeof(pvd))
		{
			return out;
		}

		const uint64_t need = volume_size(pvd);
		out.have = image.size();

		if (need <= out.have)
		{
			return out;
		}

		out.need = need;

		if (const iso_archive archive(path); archive.is_valid())
		{
			uint64_t first_at = UINT64_MAX;
			count_missing_files(archive.root(), {}, out, first_at);
		}
		else
		{
			out.files = 1;
			out.first = "its file table";
		}

		return out;
	}

	std::string incomplete_image_problem(const image_shortage& shortage)
	{
		// (a copy that lacks its last megabytes is not "15.3 of 15.3 GB")
		const char* const digits = shortage.need - shortage.have < 100'000'000 ? "%.3f" : "%.1f";
		return format_text(formats(lang::en).start_incomplete, format_text(digits, shortage.have / 1e9).c_str(), format_text(digits, shortage.need / 1e9).c_str());
	}

	std::optional<uint32_t> title_languages(const std::string& path)
	{
		const psf::registry sfo = param_sfo_of(path);

		if (sfo.empty())
		{
			return std::nullopt;
		}

		// A disc game's update (dev_hdd0/game/<ID>, category GD): its titles count too.
		psf::registry update_sfo;
		const std::string title_id(psf::get_string(sfo, "TITLE_ID"));

		if (psf::get_string(sfo, "CATEGORY") == "DG" && !title_id.empty() && title_id.find('/') == std::string::npos)
		{
			update_sfo = psf::load_object(rpcs3::utils::get_hdd0_game_dir() + title_id + "/PARAM.SFO");

			if (psf::get_string(update_sfo, "TITLE_ID") != title_id)
			{
				update_sfo.clear();
			}
		}

		uint32_t cells = 0;

		for (int cell = 0; cell < 20; cell++)
		{
			char key[12];
			std::snprintf(key, sizeof(key), "TITLE_%02d", cell);

			if (!psf::get_string(sfo, key).empty() || !psf::get_string(update_sfo, key).empty())
			{
				cells |= 1u << cell;
			}
		}

		return cells;
	}

	start_failure explain_start_failure(const std::string& path, start_error error, const std::string& installed_firmware)
	{
		start_failure out;

		if (error == start_error::other || path.empty())
		{
			return out;
		}

		// PS5SX3 TB25: "Nothing to boot". A disc image (or the disc in the drive, which RPCS3 reads as one): Emulator::Load found no
		// PS3_GAME/USRDIR/EBOOT.BIN on it after it had installed the disc's packages, which is how an install disc's start ends (TB24.1: such
		// discs were started again and again, told "did not boot: Nothing to boot"). A folder: what the scan says of it (start_problem).
		if (error == start_error::nothing_to_boot)
		{
			if (ends_with_nocase(path, ".iso"))
			{
				out.problem = k_problem_install_disc_done;
				out.log = fmt::format("%s is an install disc (no PS3_GAME/USRDIR/EBOOT.BIN): its packages went in (now, or at an earlier start that left "
					"RPCS3's mark of them in dev_hdd0/game), and it has no game of its own to start", path);
			}
			else if (fs::is_dir(path) && boot_file_of_folder(path).empty())
			{
				const std::string dir = with_slash(path);
				const std::string name = name_of(path);
				// (the disc's folder as disc_folder_of finds it: the folder itself, or the one its PS3_GAME or PS3_GM01, ... is in)
				const std::string disc = fs::is_file(dir + "PS3_GAME/PARAM.SFO") ? dir :
					name == "PS3_GAME" || is_extra_game_dir(name) ? with_slash(fs::get_parent_dir(path)) : std::string();

				if (!disc.empty())
				{
					out.problem = no_executable_problem(path, disc, out.log);
				}
			}

			return out;
		}

		// What RPCS3 boots for the path: a folder's executable (Emulator::GetElfPathFromDir), or the file itself. (A disc image's own files are
		// not looked at here: its key is the boot's own business.)
		const bool image = ends_with_nocase(path, ".iso");
		const bool folder = !image && fs::is_dir(path);
		const std::string boot = image ? std::string() : folder ? boot_file_of_folder(path) : path;

		const psf::registry sfo = param_sfo_of(path);

		const std::string title_id(psf::get_string(sfo, "TITLE_ID"));
		const std::string name = title_id.empty() ? path : title_id;

		// A disc game's update in dev_hdd0/game/<ID>/ (category GD, with an EBOOT.BIN of its own), which RPCS3 boots in its place once the disc's
		// executable loads: its PARAM.SFO is asked about the firmware too, and its executable is the one decrypted then.
		std::string update_dir;
		psf::registry update_sfo;

		if (psf::get_string(sfo, "CATEGORY") == "DG" && !title_id.empty() && title_id.find('/') == std::string::npos)
		{
			const std::string dir = rpcs3::utils::get_hdd0_game_dir() + title_id + "/";
			update_sfo = psf::load_object(dir + "PARAM.SFO");

			if (fs::is_file(dir + "USRDIR/EBOOT.BIN") && psf::get_string(update_sfo, "TITLE_ID") == title_id && psf::get_string(update_sfo, "CATEGORY") == "GD")
			{
				update_dir = dir;
			}
		}

		switch (error)
		{
		case start_error::firmware_too_old:
		{
			// Emulator::Load compares PARAM.SFO's PS3_SYSTEM_VER with the installed firmware's version (rpcs3::utils::version_is_bigger): the
			// game's, then its update's when it boots that. The one that passes both is the larger.
			std::string needed(psf::get_string(sfo, "PS3_SYSTEM_VER"));
			std::string from = "its PARAM.SFO";

			if (const std::string update(psf::get_string(update_sfo, "PS3_SYSTEM_VER")); !update_dir.empty() && !update.empty() &&
				(needed.empty() || rpcs3::utils::version_is_bigger(update, needed, title_id, true)))
			{
				needed = update;
				from = "its update's PARAM.SFO, " + update_dir;
			}

			if (needed.empty() || installed_firmware.empty() || !rpcs3::utils::version_is_bigger(needed, installed_firmware, title_id, true))
			{
				return out;
			}

			// "01.9200" is firmware 1.92, as utils::get_firmware_version names the installed one.
			const std::string shown = fmt::format("%.2f", std::strtod(needed.c_str(), nullptr));
			out.problem = format_text(formats(lang::en).start_firmware, shown.c_str(), installed_firmware.c_str());
			out.log = fmt::format("%s needs PS3 firmware %s or newer (PS3_SYSTEM_VER %s in %s), and %s is installed", name, shown, needed, from,
				installed_firmware);
			return out;
		}
		case start_error::decryption:
		{
			if (runs_in_firmware_emulator(sfo))
			{
				return out;
			}

			// The executable RPCS3 decrypted: the game's own, or its update's in its place.
			for (const std::string& executable : {boot, update_dir.empty() ? std::string() : update_dir + "USRDIR/EBOOT.BIN"})
			{
				if (executable.empty() || ends_with_nocase(executable, ".EDAT"))
				{
					continue;
				}

				const executable_look look = look_at_executable(executable);

				if (!look.licence.empty())
				{
					out.problem = format_text(formats(lang::en).problem_licence, (look.licence + ".rap").c_str());
					out.log = licence_words(executable, look) + " (the launcher copies a .rap it finds on a USB drive or in a games folder there before "
						"it looks for games)";
					return out;
				}

				// PS5SX3 TB10: the licence is there and RPCS3 read it, and the executable still did not decrypt: the .rap is not this game's
				// (another copy's, a dump of another account's) or damaged. One of the same name on a USB drive or in a games folder takes its
				// place at the next look for games (ps5::pkg::install_licence writes over a file that differs).
				if (!look.licence_there.empty())
				{
					out.problem = format_text(formats(lang::en).problem_licence_wrong, (look.licence_there + ".rap").c_str());
					out.log = fmt::format("%s did not decrypt with the licence %s.rap (NPDRM, %s licence), which is in %s: the .rap does not fit this game "
						"(another copy's, or damaged), or the executable is damaged; a .rap of that name on a USB drive or in a games folder replaces it",
						executable, look.licence_there, look.licence_type == 1 ? "network" : "local", look.rap_path);
					return out;
				}
			}

			return out;
		}
		case start_error::invalid_file:
		{
			// PS5SX3 TB18.1: a PS1 Classic is run by the PS3 firmware's PS1 emulator, which RPCS3 opens in its place ("Failed to open executable"
			// without it).
			if (psf::get_string(sfo, "CATEGORY") == "1P")
			{
				if (const std::string emulator = ps1_emulator_path(); !emulator.empty() && !fs::is_file(emulator))
				{
					out.problem = k_problem_no_ps1_emulator;
					out.log = fmt::format("%s is a PS1 game, which RPCS3 runs with the PS3 firmware's PS1 emulator, and %s is not there (the PS3 "
						"firmware is not installed, or its installation did not finish)", name, emulator);
				}

				return out;
			}

			if (boot.empty() || !disc_executable(boot))
			{
				return out;
			}

			// A disc's executable: still encrypted, or empty.
			if (const executable_look look = look_at_executable(boot); empty_disc_executable(boot, look))
			{
				out.problem = k_problem_empty_executable;
				out.log = fmt::format("%s is empty or starts with zeros: the game's files were not all copied (copy the game again)", boot);
			}
			else if (encrypted_disc_executable(boot, look))
			{
				out.problem = k_problem_encrypted_folder;
				out.log = fmt::format("%s is neither a SELF nor an ELF (it starts with %s): the disc's files were copied out of an encrypted disc image "
					"without decrypting it (start the image with its .dkey file, or decrypt the image before taking its files out)", boot, look.head);
			}

			return out;
		}
		case start_error::other:
		case start_error::nothing_to_boot: // (above)
			break;
		}

		return out;
	}

	// The settings the title ships for a game (and the config database's, under them) with the options chosen in the launcher over them (an
	// option wins over a shipped setting of the same key); empty when there are none at all. shelf_merge.h says how the text is made: it starts with
	// the launcher's marker line. With no shipped file, the launcher's own text (make_custom_config) is kept as it is. The files are read here.
	static std::string merge_game_settings(const std::string& wiki_path, const std::string& defaults_path, const std::string& options, const std::vector<std::string>& comments,
		const std::string& changes)
	{
		const auto text_of = [](const std::string& path) -> std::string
		{
			const fs::file f = path.empty() ? fs::file() : ps5::titlefiles::open(path);
			return f ? f.to_string() : std::string{};
		};

		merge_input in;
		in.options = options;
		in.changes = changes;
		in.comments = comments;
		in.wiki = text_of(wiki_path);
		in.shipped = text_of(defaults_path);
		in.wiki_name = wiki_path;
		in.shipped_name = defaults_path;

		std::vector<std::string> problems;
		std::string text = merge_settings(in, &problems);

		for (const std::string& problem : problems)
		{
			ps5::log::error("LAUNCHER", "%s", problem.c_str());
		}

		return text;
	}

	bool apply_game_options(const std::string& custom_config_dir, const std::string& defaults_dir, const std::string& wiki_dir, const game_entry& game,
		const game_state* state, std::string& note, const apply_plan* plan)
	{
		note.clear();

		if (game.title_id.empty())
		{
			return true;
		}

		// With the recommended settings off for the game, only the options chosen in the launcher are written.
		const bool layers = !plan || plan->layers;
		const std::vector<std::string> no_comments;
		const std::string dir = with_slash(custom_config_dir);
		const std::string path = dir + "config_" + game.title_id + ".yml";

		// Whose file is there? PS5SX3 TB13: the launcher's keeps the changes the person saved in the game (shelf_merge.h): they are written again.
		const bool exists = fs::is_file(path);
		bool ours = false;
		std::string changes;

		if (exists)
		{
			fs::file f(path);
			std::string text;

			if (f && f.size() <= (4u << 20))
			{
				text = f.to_string();
			}
			else if (f)
			{
				char first[64] = {};
				text.assign(first, f.read(first, sizeof(first) - 1));
			}

			ours = is_launcher_config(text);
			changes = ours ? changes_of_config(text) : std::string{};
		}

		const std::string wanted = merge_game_settings(layers && !wiki_dir.empty() ? with_slash(wiki_dir) + "config_" + game.title_id + ".yml" : std::string{},
			layers ? with_slash(defaults_dir) + "config_" + game.title_id + ".yml" : std::string{}, state ? make_custom_config(*state) : std::string{},
			plan ? plan->comments : no_comments, changes);

		// PS5SX3 TB9: a file of the game's own is left as it is and nothing is said here: the launcher puts the options chosen over it when the game
		// boots and logs them (ps5_launcher.h, hand_over_own_config_options). Until TB8 a notification said the options were not used.
		const config_decision decision = decide_config_write(exists, ours, wanted.empty());

		if (decision.action == config_action::remove)
		{
			fs::remove_file(path);
		}

		if (decision.action != config_action::write)
		{
			return true;
		}

		fs::create_path(dir);
		// merge_game_settings' text starts with the marker line already (make_custom_config's own, or the one put before a merge with
		// shipped settings; before m66 it went in twice).
		const std::string& text = wanted;

		if (!fs::write_file(path + ".tmp", fs::rewrite, text.data(), text.size()) || !fs::rename(path + ".tmp", path, true))
		{
			note = "The options could not be written to " + path;
			return false;
		}

		return true;
	}
}
