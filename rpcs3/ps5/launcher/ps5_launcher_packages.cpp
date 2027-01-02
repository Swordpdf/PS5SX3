// RPCS3-PS5 launcher: the packages (.pkg) it finds are installed before it looks for games (see ps5_launcher.h).
//
// The person puts a game's package, its updates, its DLC and its licence (.rap) in the games folder or on a USB drive and starts
// RPCS3: the launcher copies the licences, installs what has not been installed yet with a progress screen, and the game is on
// the shelf. The package files are left where they are; a package is installed once (its marker in <root>/config/packages/,
// ps5_pkg.cpp), so the next start only looks at the folders. What each package file is (read from its header) is remembered in
// <root>/cache/launcher/packages.txt by path, size and time, so that unchanged packages are not opened again.
//
// PS5SX3 TB18.1: a disc game's updates and DLC wait while its disc carries data of its own that its first start installs and that start has
// not been (Gran Turismo 5's 2.07, under which the 2.08 and 2.09 of a folder went in first and the game ended at its first frame): the pass
// after that start installs them (ps5/platform/ps5_pkg_version.h says why and how, decide_disc_data).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher.h"
#include "ps5_launcher_versions.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/filesystem/ps5_title_files.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_firmware.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_pkg_disc_data.h"
#include "ps5/platform/ps5_pkg_split.h"
#include "ps5/platform/ps5_pkg_version.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/shelf/shelf_library.h"
#include "ps5/shelf/shelf_uninstall.h"

#include "Emu/system_utils.hpp"
#include "Utilities/File.h"
#include "util/yaml.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <set>

namespace ps5::launcher
{
	namespace
	{
		constexpr const char* k_cache_header = "#packages 2"; // m55: 2 adds the digest (ps5::pkg::info::digest); a 1 is read again

		// PS5SX3 TB18.1: what the screen says when a disc game's updates wait for its first start (a fixed text, so that the menu shows it in its
		// language: the log names the game).
		constexpr const char* k_disc_data_wait = "Updates found for a disc game wait for its first start, which installs the disc's own data first";

		// PS5SX3 TB18.1: and when updates found in a folder would take their game past the last version its frame-rate patch fits (the log names
		// the game, the patch, its versions and the files)
		constexpr const char* k_fps_folder_held = "Updates found in a folder were left out: they would take their game past the last version its frame-rate patch fits (Triangle > Game version updates it anyway)";

		// ... and when packages are installers for a modified PS3 (ps5::pkg::k_outside): one line for all of them, however many. (AI-assisted)
		constexpr const char* k_modified_ps3_packages = "Packages made for a modified PS3 (CFW) cannot be installed here and were left out (logs/boot.log names them)";

		// RPCS3's marks of a disc's first start, for the log: dev_hdd0/game/<this>/<ID>_v<APP_VER> (a full-width dollar sign, U+FF04; ps5_pkg_disc_data.cpp)
		constexpr const char* k_locks_folder = "\xEF\xBC\x84locks/";

		struct found_file
		{
			std::string path;
			std::string dir;  // with a trailing '/'
			std::string name;
			u64 size = 0;
			s64 mtime = 0;
		};

		struct to_install
		{
			found_file file;
			ps5::pkg::info info;
		};

		std::string with_slash(std::string dir)
		{
			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		std::string lower(std::string s)
		{
			for (char& c : s)
			{
				c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
			}

			return s;
		}

		bool ends_with_nocase(const std::string& s, const char* suffix)
		{
			const size_t n = std::strlen(suffix);
			return s.size() >= n && lower(s.substr(s.size() - n)) == suffix;
		}

		// "01.08" is shown as "1.08".
		std::string tidy_version(std::string v)
		{
			while (v.size() > 1 && v[0] == '0' && v[1] >= '0' && v[1] <= '9')
			{
				v.erase(0, 1);
			}

			return v;
		}

		std::string stem_of(const std::string& name)
		{
			const size_t dot = name.find_last_of('.');
			return dot == std::string::npos || dot == 0 ? name : name.substr(0, dot);
		}

		// Folders that hold a game, or RPCS3's own trees: no packages in them, and possibly thousands of files. And a drive's recycle bin: a package
		// deleted on a computer stays there for a while, and PS5SX3 1.0 installed it (Mortal Kombat Komplete Edition, just deleted on the shelf
		// too, came back in part and ended PS5SX3). (AI-assisted)
		bool skip_folder(const std::string& folder, const std::string& name)
		{
			return name == "dev_hdd0" || name == "dev_hdd1" || name == "dev_flash" || name == "dev_flash2" || name == "dev_flash3" || name == "cache" ||
				name == "shaders" || name == "logs" || name == "PS3_GAME" || name == "USRDIR" || lower(name) == "$recycle.bin" ||
				fs::is_file(folder + "PARAM.SFO") || fs::is_dir(folder + "PS3_GAME");
		}

		void walk(const std::string& dir, int depth, const std::function<bool()>& stop, std::vector<found_file>& packages, std::vector<found_file>& licences,
			std::vector<found_file>& pups)
		{
			for (const auto& entry : fs::dir(dir))
			{
				if (stop())
				{
					return;
				}

				if (entry.name.empty() || entry.name == "." || entry.name == ".." || entry.name[0] == '.')
				{
					continue;
				}

				if (entry.is_directory)
				{
					const std::string folder = dir + entry.name + "/";

					if (depth > 0 && !skip_folder(folder, entry.name))
					{
						walk(folder, depth - 1, stop, packages, licences, pups);
					}

					continue;
				}

				found_file f;
				f.path = dir + entry.name;
				f.dir = dir;
				f.name = entry.name;
				f.size = entry.size;
				f.mtime = entry.mtime;

				// (TB19.8: and a package in FAT32 parts by its first, NAME.pkg.66600: ps5_pkg.h split_parts. TB22.2: a package in parts by any
				// naming, NAME.pkg.001 or NAME.pkg.part1 too, which do not end in .pkg: ps5_pkg_split.h; the later parts are left out below)
				if (ends_with_nocase(entry.name, ".pkg") || ends_with_nocase(entry.name, ".pkg.66600") || ps5::pkg::split::may_be_split_part(entry.name))
				{
					packages.push_back(std::move(f));
				}
				else if (ends_with_nocase(entry.name, ".rap") || ends_with_nocase(entry.name, ".edat"))
				{
					licences.push_back(std::move(f));
				}
				else if (lower(entry.name).starts_with("ps3updat") && ends_with_nocase(entry.name, ".pup")) // ("PS3UPDAT (1).PUP": what a browser calls a second download)
				{
					pups.push_back(std::move(f)); // the PS3's own place for it on a USB drive is PS3/UPDATE/PS3UPDAT.PUP
				}
			}
		}

		// A folder that two names reach (PKG and pkg on a drive that ignores case) gives the same files twice: they count once.
		void drop_doubles(std::vector<found_file>& files)
		{
			std::set<std::string> seen;
			std::vector<found_file> out;

			for (found_file& f : files)
			{
				if (seen.insert(lower(f.name) + "|" + std::to_string(f.size) + "|" + std::to_string(f.mtime)).second)
				{
					out.push_back(std::move(f));
				}
			}

			files = std::move(out);
		}

		// A package split in parts (NAME_00.pkg, NAME_01.pkg, ...) is read through its first part: the others are not packages. TB19.8: so is
		// one in FAT32 parts (NAME.pkg.66600, .66601, ...): a NAME.pkg beside its .66600 is its last part.
		bool is_later_part(const found_file& f)
		{
			const std::string& n = f.name;

			if (ends_with_nocase(n, ".pkg") && fs::is_file(f.dir + n + ".66600"))
			{
				return true;
			}

			if (n.size() < 8 || n[n.size() - 7] != '_' || !std::isdigit(static_cast<unsigned char>(n[n.size() - 6])) ||
				!std::isdigit(static_cast<unsigned char>(n[n.size() - 5])) || n.compare(n.size() - 6, 2, "00") == 0)
			{
				return false;
			}

			return fs::is_file(f.dir + n.substr(0, n.size() - 6) + "00.pkg");
		}

		// PS3 (and PSP) packages start with "\x7FPKG"; a PS4 or PS5 package (which a USB drive for the PS5 is likely to hold) does not.
		bool looks_like_ps3_package(const std::string& path)
		{
			fs::file f(path);
			char magic[4] = {};
			return f && f.read(magic, sizeof(magic)) == sizeof(magic) && std::memcmp(magic, "\x7FPKG", 4) == 0;
		}

		// ---- what each file is, remembered ----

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

		struct cached
		{
			u64 size = 0;
			s64 mtime = 0;
			ps5::pkg::info info;
		};

		std::string cache_file()
		{
			return library_dir() + "packages.txt";
		}

		std::map<std::string, cached> load_cache()
		{
			std::map<std::string, cached> out;
			std::ifstream in(cache_file());
			std::string line;

			if (!in || !std::getline(in, line) || line != k_cache_header)
			{
				return out;
			}

			while (std::getline(in, line))
			{
				std::vector<std::string> f;
				std::string field;

				for (const char c : line)
				{
					if (c == '|')
					{
						f.push_back(field);
						field.clear();
					}
					else
					{
						field += c;
					}
				}

				f.push_back(field);

				// path|size|mtime|valid|error|content_id|title_id|title|category|version|kind|target|content_type|patch|install_bytes|digest
				if (f.size() < 16)
				{
					continue;
				}

				cached c;
				c.size = std::strtoull(f[1].c_str(), nullptr, 10);
				c.mtime = std::strtoll(f[2].c_str(), nullptr, 10);
				c.info.valid = f[3] == "1";
				c.info.error = unescape(f[4]);
				c.info.content_id = unescape(f[5]);
				c.info.title_id = unescape(f[6]);
				c.info.title = unescape(f[7]);
				c.info.category = unescape(f[8]);
				c.info.version = unescape(f[9]);
				c.info.kind = unescape(f[10]);
				c.info.target = unescape(f[11]);
				c.info.content_type = static_cast<u32>(std::strtoul(f[12].c_str(), nullptr, 10));
				c.info.patch = f[13] == "1";
				c.info.install_bytes = std::strtoull(f[14].c_str(), nullptr, 10);
				c.info.digest = unescape(f[15]);
				c.info.path = unescape(f[0]);

				// PS5SX3 TB19: a PSP/Vita package an earlier build read keeps its cached line; its reason is said again this build's way,
				// with no need to read the file again. PS5SX3 TB19.2: unless it now installs (a PS3 PS1 Classic, content type 0x06, that
				// TB18 and TB19 refused): its line is dropped, so the file is read again and installed.
				if (std::string reason; !c.info.valid && ps5::pkg::cached_platform_refusal(c.info.error, c.info.content_type, c.info.category, reason))
				{
					if (reason.empty())
					{
						continue;
					}

					c.info.error = reason;
				}

				out[c.info.path] = std::move(c);
			}

			return out;
		}

		void save_cache(const std::map<std::string, cached>& entries)
		{
			std::string text = std::string(k_cache_header) + "\n";

			for (const auto& [path, c] : entries)
			{
				const ps5::pkg::info& i = c.info;
				text += escape(path) + "|" + std::to_string(c.size) + "|" + std::to_string(c.mtime) + "|" + (i.valid ? "1" : "0") + "|" + escape(i.error) + "|" +
					escape(i.content_id) + "|" + escape(i.title_id) + "|" + escape(i.title) + "|" + escape(i.category) + "|" + escape(i.version) + "|" +
					escape(i.kind) + "|" + escape(i.target) + "|" + std::to_string(i.content_type) + "|" + (i.patch ? "1" : "0") + "|" +
					std::to_string(i.install_bytes) + "|" + escape(i.digest) + "\n";
			}

			fs::create_path(library_dir());
			const std::string tmp = cache_file() + ".tmp";

			if (fs::write_file(tmp, fs::rewrite, text.data(), text.size()))
			{
				fs::rename(tmp, cache_file(), true);
			}
		}

		// ---- the order ----

		// A game before its updates, the updates oldest first (an update may need the one before it installed), then the DLC (the whole order:
		// ps5_pkg_version.h, installs_before).
		int rank_of(const ps5::pkg::info& i)
		{
			if (i.kind == "Licence")
			{
				return 0;
			}

			if (i.kind == "Update")
			{
				return 2;
			}

			if (i.kind == "DLC")
			{
				return 3;
			}

			return i.kind == "Package" ? 4 : 1;
		}

		std::string name_for_people(const to_install& t)
		{
			return t.info.title.empty() ? stem_of(t.file.name) : t.info.title;
		}

		// PS5SX3 (AI-assisted, 2026-12-31): a downloaded game's update says so: "Installed Angry Birds Trilogy" was its update of 11 MB alone.
		std::string kind_for_people(const to_install& t)
		{
			return ps5::pkg::psn_game_update(t.info.content_type, t.info.category, t.info.patch, t.info.version) ? std::string("Update") : t.info.kind;
		}

		// "Grand Theft Auto IV update 1.08", "LittleBigPlanet DLC", "Flower".
		std::string label_of(const to_install& t)
		{
			std::string label = name_for_people(t);
			const std::string kind = kind_for_people(t);

			if (kind != "Game")
			{
				label += " " + lower(kind);

				if (kind == "Update" && !t.info.version.empty())
				{
					label += " " + tidy_version(t.info.version);
				}
			}

			return label;
		}

		// "Update 1.08 · BLUS30127 · 18 MB"
		std::string detail_of(const to_install& t)
		{
			constexpr const char* dot = " \xC2\xB7 ";
			std::string detail = kind_for_people(t);

			if (!t.info.version.empty() && t.info.kind != "Licence")
			{
				detail += " " + tidy_version(t.info.version);
			}

			if (!t.info.title_id.empty())
			{
				detail += dot + t.info.title_id;
			}

			if (const std::string size = shelf::format_size(t.info.install_bytes ? t.info.install_bytes : t.file.size); !size.empty())
			{
				detail += dot + size;
			}

			return detail;
		}

		// ---- PS5SX3 TB18.1: a disc's own data first (ps5/platform/ps5_pkg_version.h, decide_disc_data) ----

		// The record of a title's wait: config/packages/<ID>.updates-held (next to the markers, whose names end otherwise).
		std::string hold_record_path(const std::string& title_id)
		{
			return ps5::paths::config_dir() + "packages/" + title_id + ".updates-held";
		}

		bool read_hold_record(const std::string& title_id, ps5::pkg::hold_record& record)
		{
			const fs::file f(hold_record_path(title_id));

			if (!f)
			{
				return false;
			}

			record = ps5::pkg::parse_hold_record(f.to_string());
			record.title_id = title_id;
			return true;
		}

		void write_hold_record(const ps5::pkg::hold_record& record)
		{
#ifdef RPCS3_PLATFORM_PS5
			const fs::cache_writes full_storage_is_not_fatal; // (a record that is not written only keeps the starts from being counted)
#endif
			const std::string path = hold_record_path(record.title_id);
			const std::string text = ps5::pkg::format_hold_record(record);
			fs::create_path(ps5::paths::config_dir() + "packages/");

			if (!fs::write_file(path + ".tmp", fs::rewrite, text.data(), text.size()) || !fs::rename(path + ".tmp", path, true))
			{
				ps5::log::warning("PKG", "%s could not be written: the starts of %s are not counted for its wait", path.c_str(), record.title_id.c_str());
			}
		}

		// The packages a disc of the library carries for its first start (ps5_pkg_disc_data.h): a disc image's, or a disc folder's. Empty for a
		// game that is not a disc (an installed game, a game copied out of its package).
		std::vector<std::string> disc_data_of(const shelf::game_entry& game)
		{
			return game.kind == "Disc image" || game.kind == "Game folder" ? ps5::pkg::disc_data_of(game.path, game.kind == "Disc image") : std::vector<std::string>{};
		}

		// The updates and DLC of `todo` that wait for their disc's own data (decide_disc_data), taken out of it: how many. Each title's wait is
		// said once a run (`told`); `told_now` becomes true when one was said now (for the screen's line). The library is asked for only when an
		// update or DLC is to go in for a title no disc of which was started (no mark of RPCS3's) and that does not wait yet: it may scan the game
		// folders. A wait that began goes on whatever the library shows (ps5_pkg_version.h).
		size_t hold_for_disc_data(std::vector<to_install>& todo, const library_source& library, std::set<std::string>& told, bool& told_now)
		{
			struct title
			{
				ps5::pkg::hold_record record;
				bool recorded = false;
				std::string where; // the first of its disc's own packages, and the disc (for the log)
			};

			std::set<std::string> checked;
			std::map<std::string, title> unmarked;
			bool need_library = false;

			for (const to_install& t : todo)
			{
				const std::string& id = t.info.title_id;

				if (!ps5::pkg::waits_for_disc_data(t.info.kind) || !shelf::standard_title_id(id) || !checked.insert(id).second)
				{
					continue;
				}

				if (disc_started_before(id))
				{
					if (fs::is_file(hold_record_path(id)))
					{
						// The wait is over the usual way: the disc's first start put its data in
						fs::remove_file(hold_record_path(id));
						ps5::log::info("PKG", "%s: its disc's own data went in at its first start (RPCS3's mark is there): the updates and DLC that waited for it go "
							"in now", id.c_str());
					}

					continue;
				}

				title& u = unmarked[id];
				u.recorded = read_hold_record(id, u.record);
				u.record.title_id = id;
				u.where = u.record.disc;
				need_library |= !u.recorded;
			}

			if (unmarked.empty())
			{
				return 0;
			}

			// The disc of each title that does not wait yet: one of the library whose own packages Emulator::Load would install
			if (need_library && library)
			{
				const std::vector<shelf::game_entry> games = library();

				for (auto& [id, u] : unmarked)
				{
					for (const shelf::game_entry& g : games)
					{
						if (u.recorded || g.title_id != id)
						{
							continue;
						}

						if (const std::vector<std::string> data = disc_data_of(g); !data.empty())
						{
							u.where = data.front() + (data.size() > 1 ? fmt::format(" and %zu more", data.size() - 1) : std::string()) + " in " + g.path;
							break;
						}
					}
				}
			}

			std::set<std::string> waiting;

			for (auto& [id, u] : unmarked)
			{
				ps5::pkg::disc_data_facts facts;
				facts.disc_data = (u.recorded && !u.record.released) || (!u.recorded && !u.where.empty());
				facts.starts = u.record.starts;
				facts.released = u.record.released;

				switch (ps5::pkg::decide_disc_data(facts))
				{
				case ps5::pkg::disc_data_verdict::go:
					break;
				case ps5::pkg::disc_data_verdict::release:
					// The mark did not come although the game booted: waiting longer would keep its updates out for good
					u.record.released = true;
					write_hold_record(u.record);
					ps5::log::warning("PKG", "updates for %s no longer held: the game booted %u times while they waited for its disc's own data (%s), and RPCS3's mark "
						"of that data (dev_hdd0/game/%s%s_v...) is still not there: they go in now", id.c_str(), u.record.starts, u.where.c_str(), k_locks_folder, id.c_str());
					break;
				case ps5::pkg::disc_data_verdict::wait:
					if (!u.recorded)
					{
						u.record.since = static_cast<s64>(std::time(nullptr));
						u.record.disc = u.where;
						write_hold_record(u.record);
					}

					waiting.insert(id);
					break;
				}
			}

			if (waiting.empty())
			{
				return 0;
			}

			std::map<std::string, std::vector<std::string>> names; // title ID -> the files that wait
			size_t held = 0;

			todo.erase(std::remove_if(todo.begin(), todo.end(), [&](const to_install& t)
			{
				if (!ps5::pkg::waits_for_disc_data(t.info.kind) || !waiting.contains(t.info.title_id))
				{
					return false;
				}

				names[t.info.title_id].push_back(t.file.name);
				held++;
				return true;
			}), todo.end());

			for (const auto& [id, files] : names)
			{
				if (!told.insert("disc-data|" + id).second)
				{
					continue;
				}

				told_now = true;
				std::string list;

				for (size_t i = 0; i < files.size() && i < 8; i++)
				{
					list += (i ? ", " : "") + files[i];
				}

				if (files.size() > 8)
				{
					list += fmt::format(" and %zu more", files.size() - 8);
				}

				const title& u = unmarked[id];
				ps5::log::info("PKG", "updates for %s held until the disc's own data is installed at its first start (%s): %zu package(s) wait: %s%s", id.c_str(),
					u.where.empty() ? "a disc of the title seen when the wait began" : u.where.c_str(), files.size(), list.c_str(),
					u.record.starts ? fmt::format(" (%u start(s) that booted without it so far)", u.record.starts).c_str() : "");
			}

			return held;
		}

		// ---- PS5SX3 TB18.1: not past the last version a game's frame-rate patch fits (shelf/shelf_versions.h, decide_update_hold) ----

		// The updates of `todo` that would take their game past the last version its frame-rate patch fits while the patch fits the version the
		// game runs now, taken out (as the update pass leaves Sony's out): how many. A title kept at a chosen version is not looked at here (its pin
		// decides: update_held_by_pin). Each title's hold is said once a run (`told`); `told_now` becomes true when one was said now. The library is
		// asked for only for a title that has a frame-rate patch on: the game's own version (a disc game without an update has nothing in
		// dev_hdd0/game/<ID>), and its folder (a configuration file of its own turns the recommended settings off).
		size_t hold_for_frame_rate(std::vector<to_install>& todo, const library_source& library, const frame_rate_source& frame_rate,
			std::set<std::string>& told, bool& told_now)
		{
			std::map<std::string, std::vector<std::string>> updates; // title ID -> the versions of its updates to go in

			for (const to_install& t : todo)
			{
				if (t.info.kind == "Update" && shelf::standard_title_id(t.info.title_id) && shelf::version_value(t.info.version) >= 0.0)
				{
					updates[t.info.title_id].push_back(t.info.version);
				}
			}

			const auto facts_of = [&](const shelf::game_entry& g) { return frame_rate ? frame_rate(g) : frame_rate_facts_for(g, nullptr); };
			std::optional<std::vector<shelf::game_entry>> games;
			std::map<std::string, shelf::update_hold> holds;

			for (const auto& [id, versions] : updates)
			{
				const shelf::version_pin pin = game_version_pin(id);
				shelf::game_entry game;
				game.key = id;
				game.title_id = id;
				game.title = id;

				if (pin.set)
				{
					continue;
				}

				if (const frame_rate_facts first = facts_of(game); !first.on || first.patches.empty())
				{
					continue;
				}

				// The game as the library has it (the copy of the newest version), else its title ID alone.
				if (!games && library)
				{
					games = library();
				}

				if (games)
				{
					for (const shelf::game_entry& g : *games)
					{
						if (g.title_id == id && (game.path.empty() || shelf::version_value(g.version) > shelf::version_value(game.version)))
						{
							game = g;
						}
					}
				}

				const std::string hdd = hdd_app_version(id);
				const std::string current = shelf::version_value(hdd) > shelf::version_value(game.version) ? hdd : game.version;
				std::vector<std::string> newer;

				for (const std::string& v : versions)
				{
					if (shelf::version_value(v) > shelf::version_value(current) + 1e-9)
					{
						newer.push_back(v);
					}
				}

				const frame_rate_facts facts = facts_of(game);

				if (const shelf::update_hold hold = shelf::decide_update_hold(facts.on, pin, facts.patches, current, newer, facts.needed); hold.held)
				{
					holds[id] = hold;
				}
			}

			if (holds.empty())
			{
				return 0;
			}

			std::map<std::string, std::vector<std::string>> names; // title ID -> the files left out
			size_t held = 0;

			todo.erase(std::remove_if(todo.begin(), todo.end(), [&](const to_install& t)
			{
				const auto it = holds.find(t.info.title_id);

				if (t.info.kind != "Update" || it == holds.end() || shelf::hold_allows(it->second, t.info.version))
				{
					return false;
				}

				names[t.info.title_id].push_back(t.file.name);
				held++;
				return true;
			}), todo.end());

			for (const auto& [id, files] : names)
			{
				const shelf::update_hold& hold = holds[id];

				if (!told.insert("fps-held|" + id + "|" + hold.keep + "|" + hold.past).second)
				{
					continue;
				}

				told_now = true;
				std::string list;

				for (size_t i = 0; i < files.size() && i < 8; i++)
				{
					list += (i ? ", " : "") + files[i];
				}

				if (files.size() > 8)
				{
					list += fmt::format(" and %zu more", files.size() - 8);
				}

				ps5::log::info("PKG", "%s kept at %s: the frame-rate patch %s fits %s only (%zu update(s) found in folders, up to %s, left out: %s; Triangle > Game "
					"version updates it anyway)", id.c_str(), tidy_version(hold.keep).c_str(), hold.patch.c_str(), shelf::versions_words(hold.fits).c_str(), files.size(),
					tidy_version(hold.past).c_str(), list.c_str());
			}

			return held;
		}
	}

	bool disc_started_before(const std::string& title_id)
	{
		return ps5::pkg::disc_marked(rpcs3::utils::get_hdd0_game_dir(), title_id);
	}

	std::string disc_started_version(const std::string& title_id)
	{
		return ps5::pkg::disc_marked_version(rpcs3::utils::get_hdd0_game_dir(), title_id);
	}

	void note_disc_data_start(const std::string& title_id, bool booted)
	{
		ps5::pkg::hold_record record;

		if (!shelf::standard_title_id(title_id) || !read_hold_record(title_id, record) || record.released)
		{
			return;
		}

		const bool marked = disc_started_before(title_id);

		if (marked)
		{
			ps5::log::info("PKG", "%s: its disc's own data went in at this start (RPCS3's mark is there): the updates and DLC that wait for it go in at the "
				"launcher's next look", title_id.c_str());
			return;
		}

		if (!ps5::pkg::count_disc_data_start(record, booted, marked))
		{
			ps5::log::info("PKG", "%s did not boot: not counted for the wait of its updates for its disc's own data", title_id.c_str());
			return;
		}

		write_hold_record(record);
		ps5::log::warning("PKG", "%s booted and RPCS3's mark of its disc's own data is still not there (start %u of %u: then its updates and DLC stop waiting for it)",
			title_id.c_str(), record.starts, ps5::pkg::k_disc_data_starts);
	}

	bool disc_data_wait_ended(const std::string& title_id)
	{
		ps5::pkg::hold_record record;
		return shelf::standard_title_id(title_id) && read_hold_record(title_id, record) && record.released;
	}

	const char* const k_unfinished_install = "This game's installation did not finish: it is installed again from its package (choose Scan for games)";
	// PS5SX3 TB16.2: what a game says when it is not started without the firmware (game_needs_firmware): that the game needs it, and how it comes
	// in (Scan for games installs a PUP found on a USB drive, at its top, in PS3/UPDATE/ or in PKG/, or in the games folder; 4.92 is the version
	// RPCS3 asks for, and Sony's latest is newer).
	const char* const k_no_firmware = "This game needs the PS3 firmware, which is not installed: put PS3UPDAT.PUP (4.92 or newer) on a USB drive (or in the games folder) and choose Scan for games";
	// An installed firmware older than this one is replaced by a newer PUP found there (install_new_packages).
	constexpr double k_firmware_wanted = 4.92;

	void show_writes(package_progress& progress, const ps5::pkg::write_state& writes)
	{
		progress.slowed = writes.slowed;

		if (!writes.written)
		{
			return; // "Installing…" until the first piece is on the storage
		}

		std::string text = writes.total ? fmt::format("%s of %s", shelf::format_size(writes.written), shelf::format_size(std::max(writes.total, writes.written))) :
			shelf::format_size(writes.written);

		if (writes.rate > 0.0)
		{
			text += writes.rate < 10.0 ? fmt::format(" \xC2\xB7 %.1f MB/s", writes.rate) : fmt::format(" \xC2\xB7 %.0f MB/s", writes.rate);
		}

		progress.status = std::move(text);
	}

	// PS5SX3 TB16.2: the firmware RPCS3 runs a game with: its liblv2.sprx there and no installation cut short (ps5_emu_fixups.cpp forces every library
	// to HLE without it). A version file alone (an installation that stopped half way) is not enough: such a firmware is installed again from a PUP.
	bool firmware_usable()
	{
		return ps5::firmware::libraries_status() == ps5::firmware::libraries_state::ready;
	}

	// (AI-assisted) ... and nothing in it to mend: one with an empty file is installed again from a PUP as well, but games start with it until then.
	bool firmware_installed()
	{
		return firmware_usable() && !ps5::firmware::wants_repair();
	}

	bool firmware_check_off()
	{
		const std::string root = ps5::paths::root();

		for (const std::string& path : {root + "/flags/nofirmwarecheck", root + "/flags/nofirmwarecheck.txt", root + "/nofirmwarecheck", root + "/nofirmwarecheck.txt"})
		{
			if (fs::is_file(path))
			{
				return true;
			}
		}

		return false;
	}

	bool game_needs_firmware(const shelf::game_entry& game)
	{
		return shelf::is_ps3_product_id(game.title_id) && !firmware_usable() && !firmware_check_off();
	}

	bool ps1_emulator_missing(const shelf::game_entry& game)
	{
		return shelf::is_ps1_classic(game) && !fs::is_file(shelf::ps1_emulator_path());
	}

	// ---- firmware libraries: the options sheet's row and the game's custom configuration (see shelf/shelf_state.h) ----

	namespace
	{
		// "Core: Libraries Control" of a configuration file: true when the file holds the key as a list (an empty one included), the entries
		// then in `entries`. RPCS3 takes a key without a list (a null) as no key, and so does this.
		bool read_library_list(const std::string& path, std::vector<std::string>& entries)
		{
			const fs::file file = ps5::titlefiles::open(path);

			if (!file || file.size() > (4u << 20))
			{
				return false;
			}

			auto [node, error] = yaml_load(file.to_string());

			if (!error.empty())
			{
				ps5::log::warning("LAUNCHER", "%s is not valid YAML (%s): its firmware libraries are not taken into account", path.c_str(), error.c_str());
				return false;
			}

			// (The core is built without exceptions: a node that is not there must be asked IsDefined() before anything else.)
			const YAML::Node& root = node;

			if (!root.IsDefined() || !root.IsMap())
			{
				return false;
			}

			const YAML::Node core = root["Core"];

			if (!core.IsDefined() || !core.IsMap())
			{
				return false;
			}

			const YAML::Node list = core["Libraries Control"];

			if (!list.IsDefined() || !list.IsSequence())
			{
				return false;
			}

			entries.clear();

			for (const auto& entry : list)
			{
				if (entry.IsScalar())
				{
					entries.push_back(entry.Scalar());
				}
			}

			return true;
		}

		// The list the game gets from the person's own configuration, without the launcher's firmware libraries option and the recommended settings:
		// ps5.yml's, else config.yml's (RPCS3 reads config.yml, applies ps5.yml over it, and a game's own configuration over both; a list replaces the
		// one before it). Empty when none holds one.
		std::vector<std::string> global_library_list()
		{
			std::vector<std::string> entries;

			if (read_library_list(ps5::paths::ps5_config_file(), entries) || read_library_list(ps5::paths::config_dir() + "config.yml", entries))
			{
				return entries;
			}

			return {};
		}

		// What the title recommends for the game: the list of its shipped file (rpcs3/ps5/title/game_configs), else the one of RPCS3's config database
		// (game_configs_wiki; libvdec.sprx:lle for the games that need it). Entries as the file has them; empty when none holds one.
		std::vector<std::string> shipped_library_list(const shelf::game_entry& game)
		{
			std::vector<std::string> entries;

			if (game.title_id.empty())
			{
				return {};
			}

			if (read_library_list(with_slash(game_configs_dir()) + "config_" + game.title_id + ".yml", entries))
			{
				return entries;
			}

			if (const std::string wiki = game_configs_wiki_dir(); !wiki.empty() && read_library_list(with_slash(wiki) + "config_" + game.title_id + ".yml", entries))
			{
				return entries;
			}

			return {};
		}

		// The entries the recommended settings add for the game on this firmware: the recommended list, without the libraries the person's own lists
		// (`base`) name, and only those the PS3 firmware has and the shelf offers.
		std::vector<std::string> usable_recommended(const shelf::game_entry& game, const std::vector<std::string>& base)
		{
			const std::vector<std::string> wanted = shipped_library_list(game);
			const bool ready = ps5::firmware::libraries_status() == ps5::firmware::libraries_state::ready;
			std::vector<std::string> there;

			if (ready && !wanted.empty())
			{
				for (const ps5::firmware::external_library& lib : ps5::firmware::external_libraries())
				{
					there.push_back(lib.name);
				}
			}

			return shelf::usable_recommended(base, wanted, ready, there);
		}

		shelf::libs_block block_for(const shelf::game_entry& game)
		{
			return game.title_id.empty() ? shelf::libs_block::no_title_id : has_own_configuration(game) ? shelf::libs_block::own_config : shelf::libs_block::none;
		}

		// The configuration file of the game's own that RPCS3 reads for it, or empty: <game path>.yml (RPCS3 tries it first), else
		// config/custom_configs/config_<ID>.yml when the launcher did not write it (no marker line). PS5SX3 TB13.1: the very function Restore
		// recommended settings puts aside with (shelf_uninstall.h), so the amber line and the restore never disagree.
		std::string own_configuration_path(const shelf::game_entry& game)
		{
			return shelf::own_configuration_file(custom_config_dir(), game.title_id, game.path);
		}

		// PS5SX3 TB9: the list a game with a configuration file of its own boots with before the sheet's choices go over it: that file's "Core:
		// Libraries Control" when it has one (an empty one included: a game's list replaces the global one; `from_file` true), else the global one.
		std::vector<std::string> own_library_list(const shelf::game_entry& game, bool* from_file = nullptr)
		{
			std::vector<std::string> entries;
			const std::string path = own_configuration_path(game);
			const bool listed = !path.empty() && read_library_list(path, entries);

			if (from_file)
			{
				*from_file = listed;
			}

			return listed ? entries : global_library_list();
		}
	}

	// A configuration file RPCS3 reads for the game instead of the one the launcher writes, which is never replaced. RPCS3 reads <game path>.yml
	// first, then the custom configuration. PS5SX3 TB9: the options chosen on the shelf go over it when the game boots (hand_over_own_config_options).
	bool has_own_configuration(const shelf::game_entry& game)
	{
		return !own_configuration_path(game).empty();
	}

	shelf::library_info firmware_libraries_for(const shelf::game_entry& game, bool recommended_on)
	{
		shelf::library_info info;

		switch (ps5::firmware::libraries_status())
		{
		case ps5::firmware::libraries_state::ready: info.firmware = shelf::firmware_state::ready; break;
		case ps5::firmware::libraries_state::incomplete: info.firmware = shelf::firmware_state::incomplete; break;
		default: info.firmware = shelf::firmware_state::missing; break;
		}

		info.block = block_for(game);

		if (info.firmware == shelf::firmware_state::ready)
		{
			for (const ps5::firmware::external_library& lib : ps5::firmware::external_libraries())
			{
				if (shelf::library_offered(lib.name))
				{
					info.libs.push_back({lib.name, lib.hle_default});
				}
			}

			// (PS5SX3 TB9: a game with a configuration file of its own boots with that file's list when it has one, and the choices go over it.)
			info.inherited = info.block == shelf::libs_block::own_config ? own_library_list(game) : global_library_list();

			// Under the person's own lists, what the recommended settings add (the sheet shows it as "recommended"): only while they are on for the game.
			if (recommended_on && info.block == shelf::libs_block::none && !read_defaults_switches().all)
			{
				info.recommended = usable_recommended(game, info.inherited);
				info.inherited.insert(info.inherited.end(), info.recommended.begin(), info.recommended.end());
			}
		}

		return info;
	}

	recommended_libraries recommended_libraries_for(const shelf::game_entry& game)
	{
		recommended_libraries out;

		if (block_for(game) != shelf::libs_block::none)
		{
			return out;
		}

		const std::vector<std::string> base = global_library_list();

		if (shelf::recommended_additions(base, shipped_library_list(game)).empty())
		{
			return out;
		}

		out.entries = usable_recommended(game, base);
		out.need_firmware = out.entries.empty() && ps5::firmware::libraries_status() != ps5::firmware::libraries_state::ready;
		return out;
	}

	void prepare_firmware_libraries(const shelf::game_entry& game, shelf::game_state& state)
	{
		state.inherited_libs.clear();
		state.recommended_libs.clear();
		const auto chosen = state.options.find(shelf::libs_option_id);
		size_t ignored = 0;
		shelf::library_choices choices;

		if (chosen != state.options.end())
		{
			choices = shelf::parse_library_choices(chosen->second, &ignored);
		}

		if (ignored)
		{
			ps5::log::warning("LAUNCHER", "firmware libraries of %s: %zu entr%s of \"%s\" are not libraries and are ignored", game.title_id.c_str(), ignored,
				ignored == 1 ? "y" : "ies", chosen->second.substr(0, 120).c_str());
		}

		const shelf::libs_block block = block_for(game);
		const ps5::firmware::libraries_state firmware = ps5::firmware::libraries_status();

		// A choice for a library the firmware does not have (a firmware without it, a launcher.txt edited by hand) is dropped, as the sheet could
		// neither show nor undo it. Only looked at with a firmware that is all there and a game that takes the choice (PS5SX3 TB9: a game with a
		// configuration file of its own takes it too, over that file).
		if (!choices.empty() && block != shelf::libs_block::no_title_id && firmware == ps5::firmware::libraries_state::ready)
		{
			std::vector<shelf::firmware_library> offered;

			for (const ps5::firmware::external_library& lib : ps5::firmware::external_libraries())
			{
				if (shelf::library_offered(lib.name))
				{
					offered.push_back({lib.name, lib.hle_default});
				}
			}

			if (!offered.empty())
			{
				const shelf::library_choices usable = shelf::usable_library_choices(choices, offered);

				if (usable.size() != choices.size())
				{
					ps5::log::warning("LAUNCHER", "firmware libraries of %s: %zu of the %zu chosen are not libraries of this firmware and are dropped (kept: %s)",
						game.title_id.c_str(), choices.size() - usable.size(), choices.size(), shelf::format_library_choices(usable).c_str());
					choices = usable;

					if (choices.empty())
					{
						state.options.erase(shelf::libs_option_id);
					}
					else
					{
						state.options[shelf::libs_option_id] = shelf::format_library_choices(choices);
					}
				}
			}
		}

		// What the recommended settings add: only while they are on for the game (its own switch, config/no-game-defaults.txt), for a game that takes the
		// launcher's configuration, with a firmware that has the library. Nothing is read, written or logged for a game with neither a choice nor such a library.
		std::vector<std::string> base;
		std::vector<std::string> recommended;
		const bool recommended_on = block == shelf::libs_block::none && shelf::defaults_on(state) && !read_defaults_switches().all;

		if (recommended_on)
		{
			base = global_library_list();
			recommended = usable_recommended(game, base);
		}

		if (choices.empty() && recommended.empty())
		{
			return;
		}

		bool base_from_own_file = false;

		if (!recommended_on)
		{
			// (PS5SX3 TB9: for a game with a configuration file of its own, the list it boots with, that file's when it has one)
			base = block == shelf::libs_block::own_config ? own_library_list(game, &base_from_own_file) : global_library_list();
		}

		state.inherited_libs = base;
		state.inherited_libs.insert(state.inherited_libs.end(), recommended.begin(), recommended.end());
		state.recommended_libs = recommended;

		std::string list;

		for (const std::string& entry : shelf::effective_libraries(state.inherited_libs, choices))
		{
			list += (list.empty() ? "" : ", ") + entry;
		}

		std::string added;

		for (const std::string& entry : recommended)
		{
			added += (added.empty() ? "" : ", ") + entry;
		}

		const char* const id = game.title_id.empty() ? game.key.c_str() : game.title_id.c_str();

		if (!choices.empty())
		{
			// (PS5SX3 TB9: for a game with a configuration file of its own the choices go over that file's list when the game boots, ps5_game_options.h)
			const bool own = block == shelf::libs_block::own_config;
			ps5::log::info("LAUNCHER", "firmware libraries chosen for %s: %s; the game's list is %s (%zu from %s%s%s)%s%s", id,
				shelf::format_library_choices(choices).c_str(), list.c_str(), base.size(), base_from_own_file ? "the game's own configuration file" : "the global configuration",
				added.empty() ? "" : ", recommended: ", added.c_str(),
				own ? "; applied over the game's own configuration file when it boots" : block == shelf::libs_block::none ? "" : "; NOT USED: the game has no title ID",
				firmware == ps5::firmware::libraries_state::ready ? "" : "; the PS3 firmware is not (completely) installed, so every library runs as RPCS3's own version");
		}
		else
		{
			ps5::log::info("LAUNCHER", "recommended firmware libraries for %s: %s; the game's list is %s (%zu from the global configuration)", id, added.c_str(), list.c_str(), base.size());
		}
	}

	std::vector<std::pair<std::string, int>> package_folders(const settings& s)
	{
		std::vector<std::pair<std::string, int>> wanted;

		for (const std::string& folder : game_folders(s))
		{
			wanted.emplace_back(folder, 2);
		}

		wanted.emplace_back(ps5::paths::emulator_dir() + "packages/", 2);

		std::vector<std::string> roots = {"/data"};

		for (int i = 0; i < 8; i++)
		{
			roots.push_back("/mnt/usb" + std::to_string(i));
		}

		roots.push_back("/mnt/ext0");
		roots.push_back("/mnt/ext1"); // TB13.2: the M.2 SSD

		for (const std::string& root : roots)
		{
			for (const char* name : {"PKG", "pkg", "packages", "exdata"})
			{
				wanted.emplace_back(root + "/" + name + "/", 2);
			}

			if (root != "/data")
			{
				wanted.emplace_back(root + "/", 0); // the files at the top of a USB drive
				wanted.emplace_back(root + "/PS3/UPDATE/", 0); // PS5SX3 TB16.2: where a PS3 looks for PS3UPDAT.PUP on a USB drive
			}
		}

		std::vector<std::pair<std::string, int>> out;
		std::set<std::string> seen;

		for (const auto& [folder, depth] : wanted)
		{
			const std::string dir = with_slash(folder);

			if (seen.insert(dir).second && fs::is_dir(dir))
			{
				out.emplace_back(dir, depth);
			}
		}

		return out;
	}

	package_pass install_new_packages(const settings& s, const std::function<bool()>& stop, const std::function<void(const package_progress&)>& report,
		std::set<std::string>& told, const install_gate& may_install, const library_source& library, const frame_rate_source& frame_rate)
	{
		package_pass pass;

		if (!s.install_packages)
		{
			return pass;
		}

		const auto start = std::chrono::steady_clock::now();
		std::vector<found_file> packages, licence_files, pups;

		for (const auto& [dir, depth] : package_folders(s))
		{
			walk(dir, depth, stop, packages, licence_files, pups);
		}

		drop_doubles(packages);
		drop_doubles(licence_files);
		drop_doubles(pups);

		// The firmware first, when there is none: games need it (without it RPCS3's on-screen fonts are missing and a game ends at its
		// first frame). A PUP is only read when it is needed: checking one reads all of its 200 MB.
		// And when an old one is installed and a newer PUP is there: a disc's own PS3_UPDATE/PS3UPDAT.PUP (1.02 to 4.31) had gone in as the
		// only one around, and no later one ever took its place, so RPCS3 refused every game that needs more ("Firmware is too old": 161
		// starts on 46 consoles in 1.0). Which one is newer their headers say; one that did not install is not tried again in this run.
		// (AI-assisted)
		std::string firmware_line;
		const double firmware_now = firmware_installed() ? ps5::updates::version_number(ps5::firmware::installed_version()) : -1.0;

		if (!pups.empty() && firmware_now < k_firmware_wanted && !stop())
		{
			std::string best, best_version, best_failed;

			for (const found_file& f : pups)
			{
				const std::string failed = "pup-failed|" + f.path + "|" + std::to_string(f.size) + "|" + std::to_string(f.mtime);

				if (firmware_now >= 0.0 && (told.contains(failed) ||
					ps5::updates::version_number(ps5::firmware::pup_version_unchecked(f.path)) <= firmware_now))
				{
					continue;
				}

				std::string error;
				const std::string version = ps5::firmware::pup_version(f.path, &error);

				if (version.empty())
				{
					told.insert(failed);

					if (told.insert("pup|" + f.path + "|" + error).second)
					{
						ps5::log::warning("FW", "%s is not a usable PS3 firmware file: %s (%s)", f.path.c_str(), error.c_str(), ps5::firmware::look_of(f.path).c_str());
						firmware_line = shelf::k_problem_bad_firmware_file; // (unless another one can be used)
					}

					continue;
				}

				// (AI-assisted) Of two with one number Sony's own ("4.93"), not a modified one ("4.93.2 HFW").
				const double number = ps5::updates::version_number(version), best_number = ps5::updates::version_number(best_version);

				if (best.empty() || number > best_number || (number == best_number && version.size() < best_version.size()))
				{
					best = f.path;
					best_version = version;
					best_failed = failed;
				}
			}

			pass.bad_pup = best.empty();

			if (!best.empty())
			{
				if (firmware_now >= 0.0)
				{
					ps5::log::info("FW", "PS3 firmware %s is installed and %s holds %s: it is installed over it", ps5::firmware::installed_version().c_str(),
						best.c_str(), best_version.c_str());
				}

				package_progress progress;
				progress.active = true;
				progress.index = 1;
				progress.count = 1;
				progress.kicker = "INSTALLING THE PS3 FIRMWARE";
				progress.title = "PS3 firmware " + best_version;
				progress.detail = best;
				progress.note = "Games need the PS3's own firmware. It is installed once; the file stays where it is.";
				report(progress);

				ps5::firmware::install_options opt;
				opt.notify = false;
				opt.progress = [&](size_t done, size_t total)
				{
					progress.permille = total ? static_cast<int>(done * 1000 / total) : 0;
					progress.status = fmt::format("%zu of %zu parts", done, total);
					report(progress);
				};

				std::string error;
				const bool installed = ps5::firmware::install_from(best, opt, &error);
				firmware_line = installed ? "Installed PS3 firmware " + best_version : "The PS3 firmware did not install: " + error;

				if (!installed)
				{
					told.insert(best_failed);
				}

				report(package_progress{});
			}
		}

		// The licences first: a PSN game installs without its licence, but it starts only with it. (So a game's start waits for all of them; the
		// title's end does not: a collection of thousands takes half a minute.)
		for (const found_file& f : licence_files)
		{
			if (ps5::platform::exit_requested())
			{
				break;
			}

			bool copied = false;
			std::string error;

			if (ps5::pkg::install_licence(f.path, copied, error))
			{
				if (copied)
				{
					pass.licences++;
					ps5::log::info("PKG", "licence %s copied to dev_hdd0's exdata", f.path.c_str());
				}
			}
			else if (told.insert("licence|" + f.path + "|" + error).second)
			{
				ps5::log::warning("PKG", "licence %s not copied: %s", f.path.c_str(), error.c_str());
			}
		}

		// PS5SX3 TB22.2: a package in parts by any naming (ps5_pkg_split.h; the owner's Need for Speed Carbon, 2026-11-21): its first part
		// stands for it and the others are left out (a part alone is not a package). A first part read before, while its other parts were not
		// all there yet, is read again (its cached line said it was not usable).
		std::set<std::string> later_parts, split_firsts;

		for (const found_file& f : packages)
		{
			if (stop())
			{
				break;
			}

			const ps5::pkg::split_info s = ps5::pkg::split_state(f.path);

			if (s.split() || s.incomplete())
			{
				split_firsts.insert(f.path);
			}

			for (usz i = 1; i < s.parts.size(); i++)
			{
				later_parts.insert(s.parts[i]);
			}
		}

		packages.erase(std::remove_if(packages.begin(), packages.end(), [&](const found_file& f) { return is_later_part(f) || later_parts.contains(f.path); }),
			packages.end());
		pass.found = packages.size();

		// What is new. A file read before (the same path, size and time) is not opened again.
		std::map<std::string, cached> previous = load_cache();
		std::map<std::string, cached> now;
		std::vector<to_install> todo;
		std::vector<std::string> problems; // what to say about packages that cannot be installed at all
		bool told_modified = false;        // ... of them, some are made for a modified PS3

		for (const found_file& f : packages)
		{
			if (stop())
			{
				break;
			}

			cached c;
			c.size = f.size;
			c.mtime = f.mtime;

			if (const auto it = previous.find(f.path); it != previous.end() && it->second.size == f.size && it->second.mtime == f.mtime &&
				!(split_firsts.contains(f.path) && !it->second.info.valid))
			{
				c.info = it->second.info;
			}
			else if (!looks_like_ps3_package(f.path))
			{
				// TB22.2: a NAME.pkg.002 or NAME.pkg.part2 whose first part is not beside it is a part, not another console's package
				c.info.error = ps5::pkg::split::may_be_split_part(f.name) ? "a part of a package in parts, without its first part beside it (put every "
					"part in the same folder, under the same name)" : "not a PS3 package (a PS4 or PS5 one?)";
			}
			else
			{
				c.info = ps5::pkg::read_info(f.path);
			}

			now[f.path] = c;

			if (!c.info.valid)
			{
				if (told.insert("bad|" + f.path + "|" + std::to_string(f.size) + "|" + std::to_string(f.mtime)).second)
				{
					ps5::log::info("PKG", "%s: %s: left alone", f.path.c_str(), c.info.error.c_str());

					told_modified |= c.info.error == ps5::pkg::k_outside;

					// A PS3 package that does not read (damaged, a part missing) is worth saying on the screen; another console's is not.
					// TB22.2: nor is a package in parts that misses some (ps5_pkg_split.h).
					if (c.info.error.starts_with("not a usable") || c.info.error.starts_with("the first part of a package") ||
						c.info.error.starts_with("a part of a package"))
					{
						problems.push_back(f.name + " is " + c.info.error.substr(0, c.info.error.find(" (")));
					}
				}

				continue;
			}

			// PS5SX3 TB9: a package whose game was deleted on the shelf while this very file was there is left alone (said once a run).
			switch (ps5::pkg::known_state(c.info))
			{
			case ps5::pkg::known::new_package:
				// PS5SX3 TB15.3: an update above the version chosen for its game (Triangle > Game version) is left alone
				if (update_held_by_pin(c.info.title_id, c.info.version, c.info.kind, told))
				{
					break;
				}

				todo.push_back({f, c.info});
				break;
			case ps5::pkg::known::removed_on_shelf:
				if (told.insert("removed|" + f.path).second)
				{
					ps5::log::info("PKG", "%s: its game was deleted on the shelf: not installed again by itself (copy the file again, or delete its "
						"marker in config/packages/, to install it)", f.path.c_str());
				}

				break;
			case ps5::pkg::known::installed:
				break;
			}
		}

		if (!stop())
		{
			save_cache(now);
		}

		// PS5SX3 TB18.1: a disc game's updates and DLC wait for its first start while the disc carries data of its own, which that start installs
		// (Gran Turismo 5's 2.07, which its later updates only add to): out of the list now, in at the pass after that start (decide_disc_data).
		// And an update past the last version its game's frame-rate patch fits stays out (decide_update_hold). The library once for both.
		bool told_wait = false;
		bool told_fps = false;
		std::optional<std::vector<shelf::game_entry>> library_read;
		const library_source library_once = library ? library_source([&]() -> std::vector<shelf::game_entry>
		{
			if (!library_read)
			{
				library_read = library();
			}

			return *library_read;
		}) : library_source{};

		if (!stop())
		{
			pass.held = hold_for_disc_data(todo, library_once, told, told_wait);
			pass.fps_held = hold_for_frame_rate(todo, library_once, frame_rate, told, told_fps);
		}

		// PS5SX3 TB18: of two updates at one version the bigger first (ps5_pkg_version.h, installs_before: a re-signed copy of Gran Turismo 5's
		// 2.09, named ...-PE-FIXED.pkg, went in before the 2.09 update itself, which was then refused, and the game lacked its files)
		const auto order_of = [](const to_install& t)
		{
			return ps5::pkg::install_order{t.info.title_id, rank_of(t.info), t.info.kind == "Update", t.info.version, t.info.install_bytes, t.file.path};
		};

		std::sort(todo.begin(), todo.end(), [&](const to_install& a, const to_install& b)
		{
			return ps5::pkg::installs_before(order_of(a), order_of(b));
		});

		ps5::log::info("PKG", "packages: %zu found, %zu to install, %zu licence(s) copied%s%s (%.2f s looking)", pass.found, todo.size(), pass.licences,
			pass.held ? fmt::format(", %zu waiting for their disc's own data", pass.held).c_str() : "",
			pass.fps_held ? fmt::format(", %zu update(s) left out for a frame-rate patch", pass.fps_held).c_str() : "",
			std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());

		std::vector<std::string> installed, failed;
		std::vector<const to_install*> installed_packages;

		for (size_t k = 0; k < todo.size(); k++)
		{
			if (stop())
			{
				pass.stopped = true;
				break;
			}

			const to_install& t = todo[k];

			// PS5SX3 TB13: the gate (the launcher's: a big package waits for the PS5SX3 Helper) leaves this one and the rest for later.
			if (may_install && !may_install(t.info.install_bytes))
			{
				if (stop())
				{
					pass.stopped = true;
					break;
				}

				pass.pending = todo.size() - k;
				ps5::log::info("PKG", "packages: %zu left for later, from %s on (the PS5SX3 Helper does not answer)", pass.pending, t.file.path.c_str());
				break;
			}

			package_progress progress;
			progress.active = true;
			progress.index = static_cast<int>(k + 1);
			progress.count = static_cast<int>(todo.size());
			progress.title = name_for_people(t);
			progress.detail = detail_of(t);
			report(progress);

			ps5::log::stage("installing package %zu of %zu: %s (%s)", k + 1, todo.size(), t.file.path.c_str(), progress.detail.c_str());

			ps5::pkg::options opt;
			opt.notify = false;
			opt.serve_main_thread = false;
			opt.cancelled = stop;
			opt.progress = [&](int permille)
			{
				if (permille != progress.permille)
				{
					progress.permille = permille;
					report(progress);
				}
			};
			opt.writes = [&](const ps5::pkg::write_state& writes)
			{
				show_writes(progress, writes);
				report(progress);
			};

			// PS5SX3 TB15.3: an update's file list recorded first, for Game version (ps5_launcher_versions.h)
			const game_files_change change(t.info.kind == "Update" || (t.info.title_id.size() == 9 && fs::is_file(rpcs3::utils::get_hdd0_game_dir() + t.info.title_id + "/PARAM.SFO")));
			const version_note note = t.info.kind == "Update" ? versions_before_update(t.info.title_id, t.file.path, {}) : version_note{};
			const ps5::pkg::result r = note.no_room ? no_room_for_update() : ps5::pkg::install(t.file.path, opt);
			versions_after_update(note, r.ok && !r.skipped);

			if (r.ok)
			{
				if (!r.skipped)
				{
					pass.installed++;
					pass.installed_ids.insert(t.info.title_id);
					installed.push_back(label_of(t));
					installed_packages.push_back(&t);
				}

				continue;
			}

			if (stop())
			{
				pass.stopped = true;
				break;
			}

			pass.failed++;

			// (AI-assisted) What it had written goes now, not at the end of the look for games: until then the storage was full for the packages after
			// it, for the updates, and for whatever PS5SX3 had to write itself.
			if (r.no_room)
			{
				pass.no_room = true;
				ps5::pkg::empty_partials(stop);
			}

			// (AI-assisted) An installer for a modified PS3 is remembered as a file that cannot be used, so that it is not tried again at every start
			// (a build that can install them has to raise k_cache_header, then every file is read again).
			if (r.outside)
			{
				ps5::pkg::info& i = now[t.file.path].info;
				i.valid = false;
				i.error = r.text;
				save_cache(now);
				told_modified |= told.insert("bad|" + t.file.path + "|" + std::to_string(t.file.size) + "|" + std::to_string(t.file.mtime)).second;
				continue;
			}

			if (told.insert("failed|" + t.file.path + "|" + r.text).second)
			{
				failed.push_back(label_of(t) + " did not install: " + r.text);
			}
		}

		report(package_progress{});

		// The line for the screen: what was installed, what was not (said once a run), what was copied.
		std::string summary = firmware_line;

		const auto add = [&](const std::string& part)
		{
			summary = summary.empty() ? part : summary + "; " + part;
		};

		// (AI-assisted) A damaged firmware and no PUP that mended it: said once a run, in the shelf's words for one that is not complete (k_libs_incomplete)
		if (firmware_usable() && !ps5::firmware::damaged_file().empty() && told.insert("firmware-damaged").second)
		{
			add("The PS3 firmware is incomplete. Put PS3UPDAT.PUP in RPCS3's Files folder (Settings, About) and restart RPCS3.");
		}

		if (pass.installed == 1)
		{
			add("Installed " + installed.front());
		}
		else if (pass.installed > 1)
		{
			// One game's packages (a run of updates, say) are said as one: "Installed LittleBigPlanet updates 1.19 to 1.30".
			const std::string& name = name_for_people(*installed_packages.front());
			const bool one_game = std::all_of(installed_packages.begin(), installed_packages.end(), [&](const to_install* t) { return name_for_people(*t) == name; });
			const bool all_updates = std::all_of(installed_packages.begin(), installed_packages.end(), [](const to_install* t) { return kind_for_people(*t) == "Update"; });

			if (one_game && all_updates)
			{
				add(fmt::format("Installed %s updates %s to %s", name, tidy_version(installed_packages.front()->info.version),
					tidy_version(installed_packages.back()->info.version)));
			}
			else if (one_game)
			{
				add(fmt::format("Installed %zu packages of %s", pass.installed, name));
			}
			else
			{
				add(fmt::format("Installed %zu packages: %s and %zu more", pass.installed, installed.front(), pass.installed - 1));
			}
		}

		if (!failed.empty())
		{
			add(failed.size() == 1 ? failed.front() : fmt::format("%zu packages did not install (logs/boot.log says why)", failed.size()));
		}

		if (!problems.empty())
		{
			add(problems.size() == 1 ? problems.front() : fmt::format("%zu files are not usable packages (logs/boot.log names them)", problems.size()));
		}

		if (told_modified)
		{
			add(k_modified_ps3_packages);
		}

		if (pass.licences)
		{
			add(fmt::format("%zu licence file%s added", pass.licences, pass.licences == 1 ? "" : "s"));
		}

		// PS5SX3 TB18.1: said once a run (the log names the games and their packages)
		if (told_wait)
		{
			add(k_disc_data_wait);
		}

		if (told_fps)
		{
			add(k_fps_folder_held);
		}

		// PS5SX3 TB13: said once a run for each number left (the pass after a game says it again only when it changed).
		if (pass.pending && told.insert(fmt::format("pending|%zu", pass.pending)).second)
		{
			// (fixed texts, so that the menu shows them in its language: the number is in the log)
			add(pass.pending == 1 ? "A package waits for the PS5SX3 Helper, which did not start: choose Scan for games to install it anyway (slowly)" :
				"Packages wait for the PS5SX3 Helper, which did not start: choose Scan for games to install them anyway (slowly)");
		}

		if (pass.stopped)
		{
			summary = fmt::format("Installing stopped: %zu of %zu package%s installed", pass.installed, todo.size(), todo.size() == 1 ? "" : "s");
		}

		if (!summary.empty())
		{
			pass.summary = summary;
			ps5::log::info("PKG", "packages: %s (%.1f s)", summary.c_str(), std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
		}

		return pass;
	}
}
