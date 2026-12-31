// RPCS3-PS5: installs PS3 packages (.pkg), without Qt.
//
// The "pkg <path>" line of boot.txt, and the launcher for the new packages it finds where it looks for games
// (ps5/launcher/ps5_launcher_packages.cpp), install a package the way the desktop frontend's "Install
// Packages/Raps/Edats" does, with RPCS3's own package reader (Crypto/unpkg.cpp): a game or its update goes to
// dev_hdd0/game/<folder>/ (a game update makes RPCS3 boot the patched game from then on), a licence package to
// dev_hdd0/home/<user>/exdata/, DLC to its game's folder. The desktop frontend's dialogs (the overwrite question,
// the progress window) are replaced by the PS5 log, a few notifications, and the launcher's own progress screen.
//
// A package is installed once: a marker <root>/config/packages/<content ID>-<version>.installed says that this package
// was installed, so a boot.txt that keeps its "pkg" line, or a package left in the games folder, does not cost minutes at
// every start. The content ID is the package's own (two DLC packs of one game share its title ID and often its version);
// the markers of earlier builds were named by title ID and version and still count for games and updates. A package whose
// folder in dev_hdd0 is gone (the game was deleted) is installed again. Delete the marker to install it again by hand. PS5SX3 TB9: unless
// the game was deleted on the shelf: the marker then names the package files that were there (ps5_pkg_marker.h), and the launcher's pass
// does not install those very files again by itself (boot.txt's "pkg" line, which asks for one, does).
// PS5SX3 TB15.3: an update whose folder is there but no longer holds it (the folder's PARAM.SFO missing, another title's or below the update's
// version: made again by the game's own data) is installed again too (ps5_pkg_version.h, installed_update_presence).
// The package file itself is never changed or deleted. An install that makes a game's folder anew deletes the markers of the packages that had
// gone into it before (its updates and add-ons: forget_markers_of). (AI-assisted)
//
// m55: a game can come as two packages with one content ID and version, each with its own part of the files (inFamous, NPEA00252:
// Part1.pkg with the program and Dutch dialogue, Part2.pkg with the English dialogue, the music and the movies; the owner's game froze
// at the first mission whose lines it could not load, since the marker of Part1 made Part2 "installed by an earlier run"). A marker
// now names the packages it stands for by their header's QA digest ("package <digest> <path>" lines); another package with the same
// marker is installed and added to it. A marker of an earlier build names only the file it was installed from: a different package
// there with the same content ID is the other part.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_pkg_marker.h"
#include "ps5/platform/ps5_pkg_split.h"
#include "ps5/platform/ps5_pkg_start.h"
#include "ps5/platform/ps5_pkg_version.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/filesystem/ps5_entry.h"
#include "ps5/filesystem/ps5_hdd0.h"
#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Crypto/unpkg.h"
#include "Emu/System.h"
#include "Emu/system_utils.hpp"
#include "Loader/PSF.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>

#include <sys/stat.h>

namespace
{
	// Printable ASCII only, and short: the text ends up in a notification.
	std::string plain(std::string_view text, usz max = 48)
	{
		std::string out;

		for (const char c : text.substr(0, max))
		{
			out += (c >= 0x20 && c < 0x7f) ? c : '?';
		}

		return out;
	}

	// A file name part: no path separators or anything else a file name should not hold.
	std::string file_part(std::string_view text, usz max)
	{
		std::string out;

		for (const char c : text.substr(0, max))
		{
			out += (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_') ? c : '_';
		}

		return out.empty() ? std::string("unknown") : out;
	}

	std::string marker_dir()
	{
		return ps5::paths::config_dir() + "packages/";
	}

	std::string marker_name(std::string_view id, std::string_view version)
	{
		return file_part(id, 64) + "-" + file_part(version, 16) + ".installed";
	}

	// PS5SX3 TB13: the record of an install in progress (ps5_pkg_start.h), next to the markers: <content ID>-<version>.installing; empty for a
	// package with neither a content ID nor a title ID.
	std::string record_path(const ps5::pkg::info& p)
	{
		const std::string& id = p.content_id.empty() ? p.title_id : p.content_id;
		return id.empty() ? std::string{} : marker_dir() + file_part(id, 64) + "-" + file_part(p.version, 16) + ".installing";
	}

	// Two DLC packs of one game share its title ID (and often the version): only a game or an update is known by it.
	bool is_dlc(const ps5::pkg::info& p)
	{
		return p.kind == "DLC";
	}

	std::string kind_of(u32 content_type, const std::string& category, bool patch)
	{
		switch (content_type)
		{
		case PKG_CONTENT_TYPE_LICENSE: return "Licence";
		case PKG_CONTENT_TYPE_THEME: return "Theme";
		case PKG_CONTENT_TYPE_WIDGET: return "Widget";
		case PKG_CONTENT_TYPE_PSN_AVATAR: return "Avatar";
		case PKG_CONTENT_TYPE_VSH_MODULE: return "System module";
		case PKG_CONTENT_TYPE_VMC: return "Memory card";
		case PKG_CONTENT_TYPE_PS1_EMU: return "PS1 game";
		case PKG_CONTENT_TYPE_MINIS: return "Minis game";
		case PKG_CONTENT_TYPE_PS2_CLASSIC: return "PS2 classic";
		case PKG_CONTENT_TYPE_PSP_REMASTERED: return "PSP remaster";
		case PKG_CONTENT_TYPE_NEOGEO:
		case PKG_CONTENT_TYPE_PC_ENGINE: return "Classic game";
		default: break;
		}

		// A package with the patch flag is an update when it is game data (content type 4): GD for a disc game's update, or the game's
		// own category for a PSN game's. A whole PSN game (content type 5, GameExec) has the flag too (Ratchet's NPUA80145: 0x5e).
		if (patch && content_type == PKG_CONTENT_TYPE_GAME_DATA && (category == "GD" || category == "HG" || category.empty()))
		{
			return "Update";
		}

		if (category == "GD" || (category.empty() && content_type == PKG_CONTENT_TYPE_GAME_DATA))
		{
			// What RPCS3's own install dialog says: game data that is not a patch is DLC (which often has no PARAM.SFO).
			return "DLC";
		}

		if (category == "HG" || content_type == PKG_CONTENT_TYPE_GAME_EXEC)
		{
			return "Game";
		}

		if (category == "1P")
		{
			return "PS1 game";
		}

		if (category == "2P")
		{
			return "PS2 classic";
		}

		if (category == "MN")
		{
			return "Minis game";
		}

		return "Package";
	}

	// Where package_reader::set_install_path puts the package, under dev_hdd0/: empty for the places many packages share
	// (themes, licences).
	std::string target_of(const package_reader& reader, const std::string& content_id)
	{
		const PKGMetaData& meta = reader.get_metadata();
		std::string folder = meta.install_dir;

		if (folder.empty() && content_id.size() >= 16)
		{
			folder = content_id.substr(7, 9); // the title ID in the content ID, as read_metadata takes it
		}

		if (folder.empty() || folder.find('/') != umax || folder.find('\\') != umax || folder == "." || folder == "..")
		{
			return {};
		}

		switch (meta.content_type)
		{
		case PKG_CONTENT_TYPE_THEME:
		case PKG_CONTENT_TYPE_LICENSE: return {};
		case PKG_CONTENT_TYPE_WIDGET: return "widget/" + folder + "/";
		case PKG_CONTENT_TYPE_VSH_MODULE: return "vsh/modules/" + folder + "/";
		case PKG_CONTENT_TYPE_PSN_AVATAR: return "home/" + Emu.GetUsr() + "/psn_avatar/" + folder + "/";
		case PKG_CONTENT_TYPE_VMC: return "tmp/vmc/" + folder + "/";
		default: return "game/" + folder + "/";
		}
	}

	ps5::pkg::info info_of(const package_reader& reader, const std::string& path)
	{
		ps5::pkg::info p;
		const PKGHeader& header = reader.get_header();
		p.path = path;
		p.digest = fmt::format("%016llx%016llx", static_cast<unsigned long long>(header.qa_digest[0]), static_cast<unsigned long long>(header.qa_digest[1]));
		const PKGMetaData& meta = reader.get_metadata();
		const psf::registry& sfo = reader.get_psf();

		p.content_id = std::string(header.title_id, ::strnlen(header.title_id, sizeof(header.title_id)));
		p.title_id = std::string(psf::get_string(sfo, "TITLE_ID", ""));

		if (p.title_id.empty() && p.content_id.size() >= 16 && p.content_id[6] == '-')
		{
			p.title_id = p.content_id.substr(7, 9); // a package without a PARAM.SFO (DLC often): the title ID in its content ID
		}
		p.title = std::string(psf::get_string(sfo, "TITLE", ""));
		p.category = std::string(psf::get_string(sfo, "CATEGORY", ""));
		p.version = std::string(psf::get_string(sfo, "APP_VER", ""));

		if (p.version.empty())
		{
			p.version = std::string(psf::get_string(sfo, "VERSION", ""));
		}

		for (char& c : p.title)
		{
			c = (c == '\n' || c == '\r') ? ' ' : c;
		}

		p.content_type = meta.content_type;
		p.patch = (meta.package_type & pkg_flag::PKG_FLAG_PATCH) != 0;
		p.kind = kind_of(p.content_type, p.category, p.patch);
		p.target = target_of(reader, p.content_id);
		p.install_bytes = header.data_size;

		// PS5SX3 TB19.2: the PS3's own PS1 Classic packages are on the PSP/Vita platform (content type 0x06): they install
		p.error = ps5::pkg::not_ps3_reason(static_cast<u32>(header.pkg_platform), static_cast<u32>(meta.content_type), p.category);

		if (!p.error.empty())
		{
			return p;
		}

		p.valid = true;
		return p;
	}

	enum class marked
	{
		no,
		yes,
		gone,      // marked, but its folder in dev_hdd0 is not there any more
		removed,   // PS5SX3 TB9: gone, its game deleted on the shelf while this very file was there (the marker's "removed" line)
		other_part, // m55: the marker stands for another package with the same content ID and version (a game in two packages)
		replaced   // PS5SX3 TB15.3: an update whose folder is there but no longer holds it (its PARAM.SFO missing, another title's, or older)
	};

	// m55: what a marker says: the packages it stands for ("package <digest> <path>", one line each) and the file the first of them was
	// installed from ("installed from <path>, <seconds> s", as every build wrote it). PS5SX3 TB19.9: and the folder of dev_hdd0/game a patch
	// went into when it is not its own ("into <folder>": its game's, installed under another name, ps5_pkg_version.h other_folder_newer).
	struct marker_text
	{
		std::vector<std::pair<std::string, std::string>> packages; // digest, path
		std::string installed_from;
		std::string into;
	};

	marker_text read_marker(const std::string& file)
	{
		marker_text m;
		const fs::file f(file);
		const std::string text = f ? f.to_string() : std::string{};

		for (usz at = 0; at < text.size();)
		{
			const usz end = std::min(text.find('\n', at), text.size());
			std::string_view line(text.data() + at, end - at);
			at = end + 1;

			if (line.ends_with('\r'))
			{
				line.remove_suffix(1);
			}

			if (line.starts_with("package "))
			{
				line.remove_prefix(8);
				const usz space = line.find(' ');
				m.packages.emplace_back(std::string(line.substr(0, space)), space == umax ? std::string{} : std::string(line.substr(space + 1)));
			}
			else if (line.starts_with("installed from ") && m.installed_from.empty())
			{
				line.remove_prefix(15);
				const usz comma = line.rfind(", "); // the path may hold ", " itself: the seconds come after the last one
				m.installed_from = std::string(comma == umax ? line : line.substr(0, comma));
			}
			else if (line.starts_with("into ") && m.into.empty())
			{
				m.into = std::string(line.substr(5));
			}
		}

		return m;
	}

	marked marker_state(const ps5::pkg::info& p, std::string* which = nullptr, std::string* other = nullptr, std::string* held = nullptr)
	{
		const std::string dir = marker_dir();
		std::string found;

		if (!p.content_id.empty() && fs::is_file(dir + marker_name(p.content_id, p.version)))
		{
			found = dir + marker_name(p.content_id, p.version);
		}
		else if (!p.title_id.empty() && !is_dlc(p) && fs::is_file(dir + marker_name(p.title_id, p.version)))
		{
			found = dir + marker_name(p.title_id, p.version); // an earlier build's marker
		}

		if (found.empty())
		{
			return marked::no;
		}

		if (which)
		{
			*which = found;
		}

		// PS5SX3 TB19.9: a patch that went into its game's folder (the marker's "into" line) is looked for there, not in its own, never made
		std::string target = p.target;

		if (const marker_text m = read_marker(found); !m.into.empty() && !target.empty())
		{
			target = "game/" + m.into + "/";
		}

		// Gone first: a game installed again from its packages starts its marker over (the install writes a new one). PS5SX3 TB9: a game deleted
		// on the shelf while this very file (its path, size and time) was there is "removed": the launcher's pass leaves it alone.
		if (!target.empty() && !fs::is_dir(rpcs3::utils::get_hdd0_dir() + target))
		{
			fs::stat_t st{};

			if (!p.path.empty() && fs::get_stat(p.path, st) && !st.is_directory)
			{
				const fs::file f(found);

				if (f && ps5::pkg::marker::removed(f.to_string(), p.path, st.size, st.mtime))
				{
					return marked::removed;
				}
			}

			return marked::gone;
		}

		// PS5SX3 TB15.3: an update whose folder is there but no longer holds it (made again without it: ARMORED CORE for Answer's game data,
		// ps5_pkg_version.h installed_update_presence) is installed again, over what the folder holds now.
		if (!target.empty() && p.kind == "Update" && !p.version.empty())
		{
			const std::string sfo_path = rpcs3::utils::get_hdd0_dir() + target + "PARAM.SFO";
			const bool sfo_there = fs::is_file(sfo_path);
			std::string held_id, held_version;

			if (sfo_there)
			{
				const psf::registry sfo = psf::load_object(sfo_path);
				held_id = std::string(psf::get_string(sfo, "TITLE_ID", ""));
				held_version = std::string(psf::get_string(sfo, "APP_VER", ""));

				if (held_version.empty())
				{
					held_version = std::string(psf::get_string(sfo, "VERSION", ""));
				}
			}

			const ps5::pkg::update_presence presence = ps5::pkg::installed_update_presence(p.title_id, p.version, sfo_there, held_id, held_version);

			if (presence != ps5::pkg::update_presence::there)
			{
				if (held)
				{
					*held = presence == ps5::pkg::update_presence::no_sfo ? std::string("it has no PARAM.SFO") :
						presence == ps5::pkg::update_presence::other_title ? "its PARAM.SFO is " + held_id + "'s" : "its PARAM.SFO is version " + held_version;
				}

				return marked::replaced;
			}
		}

		// m55: the marker may stand for another package with this content ID and version.
		if (!p.digest.empty())
		{
			const marker_text m = read_marker(found);

			if (!m.packages.empty())
			{
				if (std::none_of(m.packages.begin(), m.packages.end(), [&](const auto& e) { return e.first == p.digest; }))
				{
					if (other)
					{
						*other = m.packages.front().second;
					}

					return marked::other_part;
				}
			}
			else if (!m.installed_from.empty() && m.installed_from != p.path && fs::is_file(m.installed_from))
			{
				// An earlier build's marker names only the file it was installed from: a different package there, with this content ID,
				// is the other part. (Read once: the install adds both to the marker.)
				const ps5::pkg::info first = ps5::pkg::read_info(m.installed_from);

				if (first.valid && !first.digest.empty() && first.digest != p.digest && first.content_id == p.content_id)
				{
					if (other)
					{
						*other = m.installed_from;
					}

					return marked::other_part;
				}
			}
		}

		return marked::yes;
	}

	// An install made a game's folder anew (`target`: "game/<folder>/"): what other packages had put into the folder before is not in it any more,
	// so their markers go (all but `own_marker`), and they install again too. They stayed until PS5SX3 1.0: of a game whose folder had been
	// deleted only the first package came back, and the others counted as installed as soon as the folder was there again. Modern Warfare 3
	// (NPUB30787) stayed at 1.19 with its updates to 1.24 "installed", and Mortal Kombat Komplete Edition, started from one package of five,
	// ended PS5SX3. The marker of a game deleted on the shelf stays while its package file is still where it was then: that file is left alone
	// (known_state). (AI-assisted)
	void forget_markers_of(const std::string& target, const std::string& own_marker)
	{
		if (!target.starts_with("game/"))
		{
			return;
		}

		const std::string dir = marker_dir();
		std::vector<std::string> old;

		for (const auto& entry : fs::dir(dir))
		{
			if (entry.is_directory || !entry.name.ends_with(".installed") || entry.name == own_marker)
			{
				continue;
			}

			const fs::file f(dir + entry.name);
			const std::string text = f ? f.to_string() : std::string{};

			if (text.empty() || "game/" + ps5::pkg::marker::game_folder(text) + "/" != target)
			{
				continue;
			}

			const std::vector<ps5::pkg::marker::present_file> removed = ps5::pkg::marker::removed_files(text);

			if (std::none_of(removed.begin(), removed.end(), [](const auto& r)
			{
				fs::stat_t st{};
				return fs::get_stat(r.path, st) && !st.is_directory && st.size == r.size && st.mtime == r.mtime;
			}))
			{
				old.push_back(entry.name);
			}
		}

		for (const std::string& name : old)
		{
			ps5::log::info("PKG", "dev_hdd0/%s was made anew: %s no longer counts as installed%s", target.c_str(), name.c_str(),
				fs::remove_file(dir + name) ? "" : " (its marker could not be deleted)");
		}
	}
}

namespace ps5::pkg
{
	split_info split_state(const std::string& path)
	{
		split_info out;
		fs::file head(path);
		u8 h[0x20] = {};

		if (!head || head.read(h, sizeof(h)) != sizeof(h) || std::memcmp(h, "\x7FPKG", 4) != 0)
		{
			return out;
		}

		out.header = true;

		for (int i = 0; i < 8; i++)
		{
			out.want = (out.want << 8) | h[0x18 + i]; // the header's package size (big-endian at 0x18)
		}

		out.have = head.size();

		const usz slash = path.find_last_of('/');
		const std::string dir = slash == umax ? std::string("./") : path.substr(0, slash + 1);
		const std::string name = slash == umax ? path : path.substr(slash + 1);

		// The whole package (or more) in one file; or one of RPCS3's own multi-file packages (NAME_00.pkg, ...), which its reader joins
		if (out.want <= out.have || ps5::pkg::split::rpcs3_multi_file(name))
		{
			out.rpcs3_parts = out.want > out.have;
			return out;
		}

		// PS5SX3 TB22.2: the files beside it, by any naming (ps5_pkg_split.h); only the candidates' first bytes are read
		std::vector<ps5::pkg::split::file> folder;

		for (const auto& entry : fs::dir(dir))
		{
			if (!entry.is_directory && !entry.name.empty() && entry.name != "." && entry.name != "..")
			{
				folder.push_back({entry.name, entry.size});
			}
		}

		const auto has_header = [&](const std::string& n)
		{
			fs::file f(dir + n);
			char magic[4] = {};
			return f && f.read(magic, sizeof(magic)) == sizeof(magic) && std::memcmp(magic, "\x7FPKG", 4) == 0;
		};

		const ps5::pkg::split::result r = ps5::pkg::split::parts_of(name, out.have, out.want, folder, has_header);
		out.have = r.have;

		for (const std::string& part : r.parts)
		{
			out.parts.push_back(dir + part);
		}

		return out;
	}

	std::vector<std::string> split_parts(const std::string& path)
	{
		return split_state(path).parts;
	}

	// The package's file: its parts read as one for a package in .666NN parts (split_parts), the file itself otherwise.
	fs::file open_package(const std::string& path)
	{
		const std::vector<std::string> parts = split_parts(path);

		if (parts.empty())
		{
			return fs::file(path);
		}

		std::vector<fs::file> files;

		for (const std::string& part : parts)
		{
			fs::file f(part);

			if (!f)
			{
				return {};
			}

			files.emplace_back(std::move(f));
		}

		return fs::make_gather(std::move(files));
	}

	info read_info(const std::string& path)
	{
		if (!fs::is_file(path))
		{
			info p;
			p.error = "cannot be opened";
			return p;
		}

		// PS5SX3 TB22.2: the first part of a package in parts whose other parts are not (all) beside it says so, with how much is there
		if (const split_info s = split_state(path); s.incomplete())
		{
			info p;
			p.error = fmt::format("the first part of a package in parts, and its other parts are not all beside it (%llu of %llu MB: put every "
				"part in the same folder, under the same name)", static_cast<unsigned long long>(s.have / 1000000), static_cast<unsigned long long>(s.want / 1000000));
			p.path = path;
			return p;
		}

		const package_reader reader(path, open_package(path));

		if (!reader.is_valid())
		{
			info p;
			p.error = "not a usable PS3 package (damaged, or a part of it is missing; RPCS3.log has the reader's reasons)";
			p.path = path;
			return p;
		}

		return info_of(reader, path);
	}

	std::string marker_file(const std::string& content_id, const std::string& version)
	{
		return marker_dir() + marker_name(content_id, version);
	}

	bool list_files(const std::string& path, std::vector<std::string>& files, std::vector<std::string>& dirs, std::string& error)
	{
		if (!fs::is_file(path))
		{
			error = "cannot be opened";
			return false;
		}

		package_reader reader(path, open_package(path));

		if (!reader.is_valid())
		{
			error = "not a usable PS3 package";
			return false;
		}

		if (!reader.list_install_paths(files, dirs))
		{
			error = "its file list could not be read";
			return false;
		}

		return true;
	}

	bool installed_before(const info& package)
	{
		return known_state(package) != known::new_package;
	}

	known known_state(const info& package)
	{
		if (!package.valid)
		{
			return known::new_package;
		}

		switch (marker_state(package))
		{
		case marked::yes: return known::installed;
		case marked::removed: return known::removed_on_shelf;
		default: return known::new_package;
		}
	}

	size_t mark_removed(const std::vector<std::string>& title_ids)
	{
		const std::string dir = marker_dir();
		size_t changed = 0;

		for (const auto& entry : fs::dir(dir))
		{
			if (entry.is_directory || !entry.name.ends_with(".installed"))
			{
				continue;
			}

			const std::string file = dir + entry.name;
			std::string text;

			{
				const fs::file f(file);
				text = f ? f.to_string() : std::string{};
			}

			const std::string id = ps5::pkg::marker::title_id(text);

			if (id.empty() || std::find(title_ids.begin(), title_ids.end(), id) == title_ids.end())
			{
				continue;
			}

			// The package files it names that are still there (a file deleted since needs no line: nothing can install it again).
			std::vector<ps5::pkg::marker::present_file> present;

			for (const std::string& path : ps5::pkg::marker::files(text))
			{
				if (fs::stat_t st{}; fs::get_stat(path, st) && !st.is_directory)
				{
					present.push_back({path, st.size, st.mtime});
				}
			}

			const std::string updated = ps5::pkg::marker::with_removed(text, present);

			if (updated == text)
			{
				continue;
			}

			if (fs::write_file(file, fs::rewrite, updated))
			{
				changed++;
				ps5::log::info("PKG", "%s: its game was deleted on the shelf: the package file(s) still there (%zu) are not installed again by themselves",
					file.c_str(), present.size());
			}
			else
			{
				ps5::log::warning("PKG", "%s could not be written (%s): its package may be installed again at the next look", file.c_str(),
					fmt::format("%s", fs::g_tls_error).c_str());
			}
		}

		return changed;
	}

	result install(const std::string& path, const options& opt)
	{
		const auto say = [&](const std::string& text)
		{
			if (opt.notify)
			{
				ps5::platform::notify(text);
			}
		};

		const fs::file probe = open_package(path); // (TB19.8: a package in .666NN parts as one file: its whole size)

		if (!probe)
		{
			ps5::log::error("PKG", "%s cannot be opened: %s", path.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			say("RPCS3: the package was not found: " + plain(path));
			return {false, false, "cannot be opened"};
		}

		const u64 file_size = probe.size();

		std::deque<package_reader> readers;
		readers.emplace_back(path, open_package(path));
		package_reader& reader = readers.front();

		if (!reader.is_valid())
		{
			ps5::log::error("PKG", "%s is not a package RPCS3 can read: it is not a PS3 package, or it is damaged, or (a package in parts) "
				"a part is missing; RPCS3.log has the reader's reasons", path.c_str());
			say("RPCS3: not a usable PS3 package: " + plain(path));
			return {false, false, "not a usable PS3 package (RPCS3.log has the reasons)"};
		}

		const info package = info_of(reader, path);
		const std::string label = package.title_id.empty() ? plain(path) : plain(package.title_id, 16);
		const PKGMetaData& meta = reader.get_metadata();

		ps5::log::info("PKG", "%s: title ID '%s' \"%s\", category '%s', version '%s', content type %u, package type 0x%x, %llu MiB in the file; "
			"content ID %s, %s, into dev_hdd0/%s", path.c_str(), package.title_id.c_str(), plain(package.title, 60).c_str(), package.category.c_str(),
			package.version.c_str(), static_cast<u32>(meta.content_type), static_cast<u32>(meta.package_type), static_cast<unsigned long long>(file_size >> 20),
			plain(package.content_id, 48).c_str(), package.kind.c_str(), package.target.empty() ? "(its own place)" : package.target.c_str());

		if (!package.valid)
		{
			ps5::log::error("PKG", "%s: %s: not installed", path.c_str(), package.error.c_str());
			say("RPCS3: " + label + " is " + package.error);
			return {false, false, package.error};
		}

		// Installed by an earlier run?
		std::string marker_found;
		std::string other_part;
		std::string held_now;
		const marked state = marker_state(package, &marker_found, &other_part, &held_now);

		switch (state)
		{
		case marked::yes:
			if (opt.again)
			{
				// PS5SX3 TB15.3: the shelf's Game version puts the game on this version again
				ps5::log::info("PKG", "%s (version %s) was installed by an earlier run (%s): installing it again, as asked (Game version)",
					label.c_str(), package.version.c_str(), marker_found.c_str());
				break;
			}

			ps5::log::info("PKG", "%s (version %s) was installed by an earlier run (%s): nothing to do; delete that file to install it again",
				label.c_str(), package.version.c_str(), marker_found.c_str());
			return {true, true, "already installed (delete " + marker_found + " to install it again)"};
		case marked::gone:
			ps5::log::info("PKG", "%s (version %s) was installed by an earlier run (%s), but dev_hdd0/%s is gone: installing it again",
				label.c_str(), package.version.c_str(), marker_found.c_str(), package.target.c_str());
			break;
		case marked::removed:
			ps5::log::info("PKG", "%s (version %s): its game was deleted on the shelf (%s); installing it again, as asked", label.c_str(),
				package.version.c_str(), marker_found.c_str());
			break;
		case marked::replaced:
			ps5::log::info("PKG", "%s (version %s) was installed by an earlier run (%s), but dev_hdd0/%s no longer holds it (%s: made again without it, "
				"by the game's own data or a copy): installing it again", label.c_str(), package.version.c_str(), marker_found.c_str(), package.target.c_str(),
				held_now.c_str());
			break;
		case marked::other_part:
			ps5::log::info("PKG", "%s (version %s): %s stands for another package with this content ID and version (%s): a game in more than one "
				"package; installing this one too", label.c_str(), package.version.c_str(), marker_found.c_str(), other_part.c_str());
			break;
		case marked::no:
			break;
		}

		say(fmt::format("RPCS3: installing %s%s%s, %llu MiB", label, package.version.empty() ? "" : " version ", package.version,
			static_cast<unsigned long long>(file_size >> 20)));

		// PS5SX3 TB13: the record of the install in progress (ps5_pkg_start.h): whether its folder is new, and so the next install's own when this
		// one does not end (the title killed, the console off); an earlier one's record and its folder make that folder this install's own.
		const std::string record_file = record_path(package);
		ps5::pkg::start::record earlier;
		bool have_earlier = false;

		if (!record_file.empty())
		{
			if (const fs::file f(record_file); f)
			{
				have_earlier = ps5::pkg::start::parse_record(f.to_string(), earlier);
			}
		}

		const bool target_there = !package.target.empty() && fs::is_dir(rpcs3::utils::get_hdd0_dir() + package.target);
		const ps5::pkg::start::record record = ps5::pkg::start::new_record(package.title_id, package.version, package.content_id, package.target, target_there,
			have_earlier ? &earlier : nullptr);

		if (ps5::pkg::start::own_partial(have_earlier ? &earlier : nullptr, package.target, target_there))
		{
			ps5::log::info("PKG", "%s: dev_hdd0/%s is what an earlier installation of this package left (it did not end): installed over, and removed if "
				"this one is stopped", label.c_str(), package.target.c_str());
			reader.take_folder_as_new(rpcs3::utils::get_hdd0_dir() + package.target);
		}

		if (!record_file.empty() && fs::create_path(marker_dir()))
		{
			fs::write_file(record_file, fs::rewrite, ps5::pkg::start::format_record(record));
		}

		// How the install ended: the record goes, unless the folder holds what a new folder's install that did not end left.
		const auto end_record = [&](ps5::pkg::start::ending e)
		{
			if (record_file.empty())
			{
				return;
			}

			if (ps5::pkg::start::keep_record(record, e))
			{
				ps5::log::info("PKG", "%s: dev_hdd0/%s keeps what the installation wrote; the next installation of the package takes it over (%s)", label.c_str(),
					package.target.c_str(), record_file.c_str());
				return;
			}

			fs::remove_file(record_file);
		};

		const auto ending_of = [&]()
		{
			const package_reader::result r = reader.get_result();
			return r == package_reader::result::aborted_dirty || r == package_reader::result::error_dirty || r == package_reader::result::started ?
				ps5::pkg::start::ending::left_dirty : ps5::pkg::start::ending::removed;
		};

		const auto start = std::chrono::steady_clock::now();
		std::deque<std::string> bootables;
		package_install_result outcome{};

		named_thread worker("PKG Installer", [&]
		{
			outcome = package_reader::extract_data(readers, bootables, false);
			return outcome.error == package_install_result::error_type::no_error;
		});

		// The core's own worker threads do the work; this thread keeps the frontend alive (on the main thread) and says how far it is.
		int reported = -1;
		bool aborted = false;

		// PS5SX3 TB9: every 10 s the log says how much is written and how fast (ps5/filesystem/ps5_install_writer.h); when the console slows
		// the writes down, the log and the screen say so once, and the progress screen shows the speed (options::writes).
		ps5::install::monitor writes(label);
		auto next_state = start;

		while (std::this_thread::sleep_for(20ms), worker <= thread_state::aborting)
		{
			if (writes.tick())
			{
				say(fmt::format("RPCS3: the PS5 slows down long writes by apps: %s continues, now at about %.1f MB/s", label, writes.rate()));
			}

			if (opt.writes && std::chrono::steady_clock::now() >= next_state)
			{
				// The bytes as they are now (the monitor samples once a second), and until its 10-second speed the speed since the start.
				next_state = std::chrono::steady_clock::now() + 250ms;
				const ps5::install::activity now = ps5::install::current();
				const u64 written = now.active ? now.written : writes.written();
				const double t = writes.seconds();
				const double rate = writes.rate() > 0.0 ? writes.rate() : t >= 1.0 ? static_cast<double>(written) / t / 1048576.0 : 0.0;
				opt.writes({written, package.install_bytes, rate, writes.slowed()});
			}

			if (opt.serve_main_thread)
			{
				ps5::platform::run_main_thread_tasks();
			}

			if (!aborted && (ps5::platform::exit_requested() || (opt.cancelled && opt.cancelled())))
			{
				aborted = true;
				ps5::log::stage("%s: stopping the installation of %s", ps5::platform::exit_requested() ? "leaving was requested" : "the person stopped it",
					label.c_str());
				reader.abort_extract();
			}

			if (opt.progress)
			{
				opt.progress(reader.get_progress(1000));
			}

			if (const int percent = reader.get_progress(100) / 10 * 10; percent > reported)
			{
				reported = percent;
				ps5::log::info("PKG", "%s: %d%% after %.0f s", label.c_str(), percent,
					std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
				ps5::log::flush();
			}
		}

		const bool ok = worker();
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		// RPCS3 stops between files: a stop asked for while the last file was written comes too late, and the package is complete.
		if (aborted && !(ok && reader.get_result() == package_reader::result::success))
		{
			ps5::log::warning("PKG", "%s: the installation was stopped after %.0f s (%s)", label.c_str(), seconds,
				reader.get_result() == package_reader::result::aborted_dirty ? "what it had replaced stays replaced" : "what it had written was moved aside, to be deleted");
			end_record(ending_of());
			return {false, false, "stopped before the end"};
		}

		if (aborted)
		{
			ps5::log::info("PKG", "%s: the stop came after the last file: the package is installed", label.c_str());
		}

		if (!ok)
		{
			std::string why = "the installation failed (RPCS3.log has the details)";

			if (reader.no_room())
			{
				why = fmt::format("there is not enough free space (it needs %s)", package.install_bytes >= (1ull << 30) ?
					fmt::format("%.1f GB", static_cast<double>(package.install_bytes) / 1073741824.0) :
					fmt::format("%.0f MB", static_cast<double>(package.install_bytes) / 1048576.0));
			}

			if (reader.leaves_folder())
			{
				why = k_outside;
				ps5::log::info("PKG", "%s: its files belong in %s", path.c_str(), reader.places().c_str());
			}

			if (outcome.error == package_install_result::error_type::app_version)
			{
				const auto& v = outcome.version;
				why = fmt::format("its version does not fit the installed game: the package is %s, %s%s%s",
					v.app_ver.empty() ? "unversioned" : ("version " + v.app_ver).c_str(),
					v.expected.empty() ? "" : ("it needs version " + v.expected + " installed").c_str(),
					!v.expected.empty() && !v.installed.empty() ? ", " : "",
					v.installed.empty() ? "" : ("installed is " + v.installed).c_str());
			}

			ps5::log::error("PKG", "%s: %s", label.c_str(), why.c_str());
			say(fmt::format("RPCS3: %s did not install: %s", label, plain(why, 70)));
			end_record(ending_of());
			return {false, false, why, reader.no_room(), reader.leaves_folder()};
		}

		// What can be booted now, in the form boot.txt can name it: the EBOOT.BIN of a game installed on the hard disk. (A
		// game update for a disc image needs no line of its own: the disc boots the patched game from then on.)
		std::string boot_hint;

		for (const std::string& bootable : bootables)
		{
			if (!bootable.empty())
			{
				ps5::log::info("PKG", "%s: bootable file %s", label.c_str(), bootable.c_str());

				if (!package.title_id.empty() && bootable.ends_with("/game/" + package.title_id + "/USRDIR/EBOOT.BIN"))
				{
					boot_hint = " (boot.txt: game /dev_hdd0/game/" + package.title_id + "/USRDIR/EBOOT.BIN)";
				}
			}
		}

		const std::string id = package.content_id.empty() ? package.title_id : package.content_id;

		if (!target_there && fs::is_dir(rpcs3::utils::get_hdd0_dir() + package.target))
		{
			forget_markers_of(package.target, marker_name(id, package.version));
		}

		if (!id.empty())
		{
			const std::string dir = marker_dir();
			const std::string marker = dir + marker_name(id, package.version);

			// m55: the marker names the packages it stands for. The other part's marker is kept and this package added to it (a marker of an
			// earlier build first gets the line of the package it was installed from); a new one, or one whose folder was gone, starts over.
			std::string text;

			if (state == marked::other_part && fs::is_file(marker_found))
			{
				text = fs::file(marker_found).to_string();

				if (!text.empty() && !text.ends_with('\n'))
				{
					text += '\n';
				}

				if (const marker_text m = read_marker(marker_found); m.packages.empty() && !m.installed_from.empty())
				{
					if (const info first = read_info(m.installed_from); first.valid && !first.digest.empty())
					{
						text += fmt::format("package %s %s\n", first.digest, m.installed_from);
					}
				}
			}
			else
			{
				text = fmt::format("%s\n%s\n%s\ninstalled from %s, %.0f s\n", package.title_id, package.version, package.content_id, path, seconds);
			}

			if (!package.digest.empty())
			{
				text += fmt::format("package %s %s\n", package.digest, path);
			}

			// PS5SX3 TB19.9: a patch that went into its game's folder, installed under another name (marker_state looks for it there)
			if (const std::string& into = reader.into_game_folder(); !into.empty() && text.find("\ninto " + into + "\n") == umax)
			{
				text += fmt::format("into %s\n", into);
				ps5::log::info("PKG", "%s: in dev_hdd0/game/%s/, its game's folder", label.c_str(), into.c_str());
			}

			if (!fs::create_path(dir) || !fs::write_file(marker, fs::rewrite, text))
			{
				ps5::log::warning("PKG", "cannot write %s (%s): %s installs again at the next start", marker.c_str(), fmt::format("%s", fs::g_tls_error).c_str(), label.c_str());
			}
		}

		// (AI-assisted) A downloaded game's own package went in over its update: that update is not there any more, and the next look for packages (or
		// for updates) puts it back. Not when Game version asked for this version.
		if (!opt.again && package.kind == "Game" && package.category == "HG" && !psn_game_update(package.content_type, package.category, package.patch, package.version))
		{
			for (const auto& entry : fs::dir(marker_dir()))
			{
				if (entry.is_directory || !entry.name.ends_with(".installed"))
				{
					continue;
				}

				const std::string file = marker_dir() + entry.name;
				const fs::file f(file);
				const std::string text = f ? f.to_string() : std::string();

				if (went_over_update(package.title_id, package.version, ps5::pkg::marker::title_id(text), ps5::pkg::marker::version(text)) && fs::remove_file(file))
				{
					ps5::log::info("PKG", "%s: it went in over its update %s, which installs again at the next look for packages", label.c_str(),
						ps5::pkg::marker::version(text).c_str());
				}
			}
		}

		end_record(ps5::pkg::start::ending::installed);
		ps5::log::info("PKG", "%s installed in %.1f s%s", label.c_str(), seconds, boot_hint.c_str());

		// PS5SX3 TB14: the first big install onto the game data folder of a drive this run: how fast it went and who wrote it (a console check of
		// whether the console slows the title's writes to a USB drive as it does on its own storage).
		if (static std::atomic<bool> s_told{false}; package.install_bytes >= (256ull << 20) && ps5::hdd0::current().st == ps5::hdd0::state::ready && !s_told.exchange(true))
		{
			const int helper = ps5::install::helper_roots_state();
			ps5::log::info("HDD0", "the first big install onto the game data folder %s: %s, %.0f MiB in %.0f s (%.1f MiB/s over the whole install; %s); %s",
				ps5::hdd0::current().folder.c_str(), label.c_str(), static_cast<double>(package.install_bytes) / 1048576.0, seconds,
				seconds > 0.0 ? static_cast<double>(package.install_bytes) / 1048576.0 / seconds : 0.0,
				writes.slowed() ? fmt::format("the console slowed its writes down after %llu MiB", static_cast<unsigned long long>(writes.slowed_at_mib())).c_str() : "not slowed down",
				helper > 0 ? "the PS5SX3 Helper wrote to the drive" : helper < 0 ? "the PS5SX3 Helper did not write to the drive: the title did" : "the helper was not asked about the drive");
		}
		say(fmt::format("RPCS3: %s installed in %.0f s", label, seconds));
		return {true, false, fmt::format("installed in %.1f s%s", seconds, boot_hint)};
	}

	bool install_licence(const std::string& path, bool& copied, std::string& error)
	{
		copied = false;
		error.clear();

		const usz slash = path.find_last_of('/');
		const std::string name = slash == umax ? path : path.substr(slash + 1);
		const usz dot = name.find_last_of('.');
		std::string ext = dot == umax ? std::string{} : name.substr(dot + 1);

		for (char& c : ext)
		{
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}

		if (dot == 0 || (ext != "rap" && ext != "edat"))
		{
			error = "not a .rap or .edat file";
			return false;
		}

		const fs::file from(path);

		if (!from)
		{
			error = "cannot be opened";
			return false;
		}

		const u64 size = from.size();

		if (size < 0x10 || (ext == "rap" && size != 0x10))
		{
			error = fmt::format("%llu bytes: not a licence (a .rap file has 16)", static_cast<unsigned long long>(size));
			return false;
		}

		if (size > (256ull << 20))
		{
			error = "larger than 256 MB: not copied";
			return false;
		}

		// (AI-assisted) A read the drive refuses is a licence that does not come in, and nothing more: to_vector() ends its thread then, and the
		// shelf waited for that thread, its look for games, until the title was closed (two consoles, a file of a USB drive, errno 5).
		std::vector<u8> data(static_cast<usz>(size));

		if (from.read(data.data(), size) != size)
		{
			error = fmt::format("could not be read: %s", fs::g_tls_error);
			return false;
		}

		// As the desktop names it: the file's name with the extension in lower case.
		const std::string dir = rpcs3::utils::get_hdd0_dir() + "home/" + Emu.GetUsr() + "/exdata/";
		const std::string dest = dir + name.substr(0, dot) + "." + ext;

		if (const fs::file there(dest); there && there.size() == size)
		{
			std::vector<u8> old(static_cast<usz>(size));

			if (there.read(old.data(), size) == size && old == data)
			{
				return true;
			}
		}

		if (!fs::create_path(dir))
		{
			error = "cannot make " + dir;
			return false;
		}

		fs::pending_file to(dest);

		if (!to.file || to.file.write(data.data(), data.size()) != data.size() || !to.commit())
		{
			error = fmt::format("cannot write %s: %s", dest, fs::g_tls_error);
			return false;
		}

		copied = true;
		return true;
	}

	bool set_aside_partial(const std::string& install_path)
	{
		std::string from = install_path;

		while (from.size() > 1 && from.back() == '/')
		{
			from.pop_back();
		}

		const std::string dir = rpcs3::utils::get_hdd0_dir() + std::string(ps5::pkg::start::partial_dir) + "/";

		if (from.empty() || !fs::create_path(dir))
		{
			ps5::log::warning("PKG", "%s: %s cannot be made (%s): the stopped installation's files are removed one by one", from.c_str(), dir.c_str(),
				fmt::format("%s", fs::g_tls_error).c_str());
			return false;
		}

		const u64 stamp = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
		const std::string to = dir + ps5::pkg::start::aside_name(from, stamp);

		if (!fs::rename(from, to, false))
		{
			ps5::log::warning("PKG", "%s could not be moved to %s (%s): the stopped installation's files are removed one by one", from.c_str(), to.c_str(),
				fmt::format("%s", fs::g_tls_error).c_str());
			return false;
		}

		ps5::log::info("PKG", "the stopped installation's folder %s is moved to %s, to be deleted a little at a time", from.c_str(), to.c_str());
		return true;
	}

	size_t empty_partials(const std::function<bool()>& stop)
	{
		const std::string root = rpcs3::utils::get_hdd0_dir() + std::string(ps5::pkg::start::partial_dir) + "/";

		if (!fs::is_dir(root))
		{
			return 0;
		}

		const auto start = std::chrono::steady_clock::now();

		// Depth first: a folder's files, then its folders, then the folder itself (never the root). A symbolic link is removed, not followed.
		// PS5SX3 TB18.1: ps5::entry::clear_tree (ps5/filesystem/ps5_entry.h): a folder is gone into only when readdir()'s type, lstat() or
		// realpath() says it is no link, and one none of them can tell is unlink()ed (a link goes, a folder stays). TB13 asked lstat() alone,
		// which fails for every path in the title on the console: every folder was taken for a file, its unlink() failed, and nothing was ever
		// deleted ("0 file(s) and folder(s) deleted ...; N could not be deleted" at every start in the TB18 reports).
		fs::flush_buffered_writes();
		ps5::entry::clear_result r;
		ps5::entry::clear_tree(root, stop, r);

		if (r.removed || r.failed || r.stopped)
		{
			ps5::log::info("PKG", "stopped installations' folders (%s): %zu file(s) and folder(s) deleted in %.1f s%s%s", root.c_str(), r.removed,
				std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), r.stopped ? "; the rest the next time" : "",
				r.failed ? fmt::format("; %zu could not be deleted (%s%s)", r.failed, std::strerror(r.error),
					r.unclear ? fmt::format("; %zu folder(s) that could not be told from a link", r.unclear) : std::string()).c_str() : "");
		}

		return r.removed;
	}

	std::vector<std::string> unfinished_installs()
	{
		std::vector<std::string> ids;
		const std::string dir = marker_dir();

		for (const auto& entry : fs::dir(dir))
		{
			if (entry.is_directory || !entry.name.ends_with(".installing"))
			{
				continue;
			}

			ps5::pkg::start::record r;

			if (const fs::file f(dir + entry.name); !f || !ps5::pkg::start::parse_record(f.to_string(), r))
			{
				continue;
			}

			if (r.fresh && !r.title_id.empty() && !r.target.empty() && fs::is_dir(rpcs3::utils::get_hdd0_dir() + r.target) &&
				std::find(ids.begin(), ids.end(), r.title_id) == ids.end())
			{
				ids.push_back(r.title_id);
			}
		}

		return ids;
	}

	cut cut_short(const std::string& content_id, const std::string& version)
	{
		info p;
		p.content_id = content_id;
		p.version = version;
		ps5::pkg::start::record r;

		const fs::file f(record_path(p));

		if (!f || !ps5::pkg::start::parse_record(f.to_string(), r))
		{
			return cut::none;
		}

		return ps5::pkg::start::try_again(r) ? cut::again : cut::too_often;
	}
}
