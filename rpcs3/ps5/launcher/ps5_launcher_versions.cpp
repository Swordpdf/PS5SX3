// RPCS3-PS5 launcher: a game's version (PS5SX3 TB15.3, AI-assisted; see ps5_launcher_versions.h and shelf/shelf_versions.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_versions.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/shelf/shelf_uninstall.h"

#include "Crypto/sha1.h"
#include "Emu/system_utils.hpp"
#include "Loader/PSF.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <unistd.h>

namespace ps5::launcher
{
	namespace
	{
		constexpr const char* k_tag = "VER";
		constexpr const char* k_note = "The game's other versions stay on the console: Triangle > Game version brings one back.";

		// The texts of the menu a change ends with when it did not go through (the shelf translates them).
		constexpr const char* k_failed_move = "A file could not be moved, so the version did not change (logs/boot.log says which).";
		constexpr const char* k_failed_download = "An update did not download (logs/boot.log says why). Choose the version again to try once more.";
		constexpr const char* k_failed_install = "An update did not install (logs/boot.log says why). Choose the version again to try once more.";
		constexpr const char* k_stopped = "Changing the version stopped. Choose it again to go on.";
		constexpr const char* k_not_a_game = "This game has no title ID, so it has no updates.";

		std::string hdd0()
		{
			return rpcs3::utils::get_hdd0_dir();
		}

		std::string game_dir(const std::string& id)
		{
			return hdd0() + "game/" + id;
		}

		// dev_hdd0/.ps5sx3-versions/<ID>/: on the drive of dev_hdd0/game (a move is a rename), outside it (not a game for the library).
		std::string vroot(const std::string& id)
		{
			return hdd0() + ".ps5sx3-versions/" + id + "/";
		}

		// The game's PARAM.SFO as it was before the update that goes in now (versions_before_update)
		std::string sfo_copy(const std::string& id)
		{
			return vroot(id) + "PARAM.SFO.before";
		}

		std::string pin_path(const std::string& id)
		{
			return ps5::paths::config_dir() + "game-versions/" + id + ".txt";
		}

		std::string updates_cache(const std::string& id)
		{
			return ps5::paths::cache_dir() + "updates/" + id + "/";
		}

		std::string markers_dir()
		{
			return ps5::paths::config_dir() + "packages/";
		}

		std::string text_of(const std::string& path)
		{
			std::string text;
			return shelf::read_text(path, text) ? text : std::string();
		}

		std::string errno_text(int e)
		{
			return e ? fmt::format("%s (errno %d)", std::strerror(e), e) : std::string("unknown");
		}

		std::string shown(const std::string& v)
		{
			return v.empty() ? std::string("its own version") : shelf::version_shown(v);
		}

		// dev_hdd0/game/<ID>/PARAM.SFO, when it is the title's.
		struct sfo_state
		{
			bool there = false;
			std::string category;
			std::string app_ver;
		};

		sfo_state read_sfo(const std::string& id)
		{
			sfo_state s;
			const psf::registry sfo = psf::load_object(game_dir(id) + "/PARAM.SFO");

			if (sfo.empty() || psf::get_string(sfo, "TITLE_ID", "") != id)
			{
				return s;
			}

			s.there = true;
			s.category = std::string(psf::get_string(sfo, "CATEGORY", ""));
			s.app_ver = std::string(psf::get_string(sfo, "APP_VER", ""));

			if (s.app_ver.empty())
			{
				s.app_ver = std::string(psf::get_string(sfo, "VERSION", ""));
			}

			return s;
		}

		shelf::version_chain read_chain(const std::string& id)
		{
			return shelf::parse_chain(text_of(vroot(id) + "chain.txt"));
		}

		bool write_chain(const std::string& id, const shelf::version_chain& chain)
		{
			const bool ok = shelf::write_text(vroot(id) + "chain.txt", shelf::format_chain(chain, id));

			if (!ok)
			{
				ps5::log::warning(k_tag, "%s: %schain.txt could not be written: %s", id.c_str(), vroot(id).c_str(), errno_text(errno).c_str());
			}

			return ok;
		}

		std::string list_path(const std::string& id, const std::string& version)
		{
			return vroot(id) + "lists/" + version + ".txt";
		}

		std::vector<shelf::version_files> lists_of(const std::string& id, const shelf::version_chain& chain, std::vector<std::string>* missing = nullptr)
		{
			std::vector<shelf::version_files> out;

			for (const std::string& v : chain.versions)
			{
				std::string text;

				if (shelf::read_text(list_path(id, v), text))
				{
					out.push_back(shelf::parse_version_files(text));
				}
				else if (missing)
				{
					missing->push_back(v);
				}
			}

			// (an update that was tried after them and did not go in left files too)
			if (!chain.trying.empty())
			{
				out.push_back(shelf::without_originals(shelf::parse_version_files(text_of(list_path(id, chain.trying)))));
			}

			return out;
		}

		// Whether a disc game was started from its disc before (RPCS3's lock files, as the updater asks: ps5_launcher_updates.cpp).
		const char* const k_dollar_locks = "\xEF\xBC\x84locks/"; // dev_hdd0/game/<full-width $>locks/

		std::vector<std::string> lock_files(const std::string& id)
		{
			std::vector<std::string> out;
			const std::string games = hdd0() + "game/";

			if (fs::is_file(games + ".locks/" + id))
			{
				out.push_back(games + ".locks/" + id);
			}

			for (auto&& entry : fs::dir{games + k_dollar_locks})
			{
				if (!entry.is_directory && (entry.name == id || entry.name.starts_with(id + "_v")))
				{
					out.push_back(games + k_dollar_locks + entry.name);
				}
			}

			return out;
		}

		// The package markers of a title (config/packages/*.installed whose first line is the title ID), with the version their name ends with.
		std::vector<std::pair<std::string, std::string>> markers_of(const std::string& id)
		{
			std::vector<std::pair<std::string, std::string>> out;

			for (auto&& entry : fs::dir{markers_dir()})
			{
				if (entry.is_directory || !entry.name.ends_with(".installed"))
				{
					continue;
				}

				const std::string text = text_of(markers_dir() + entry.name);

				if (text.substr(0, text.find_first_of("\r\n")) != id)
				{
					continue;
				}

				const std::string stem = entry.name.substr(0, entry.name.size() - 10);
				const size_t dash = stem.find_last_of('-');
				out.emplace_back(entry.name, dash == umax ? std::string() : stem.substr(dash + 1));
			}

			return out;
		}

		// Moves a file into a folder (made); false when it was there and could not be moved.
		bool move_into(const std::string& file, const std::string& dir, std::string& error)
		{
			if (!shelf::path_exists(file))
			{
				return true;
			}

			const std::string name = file.substr(file.find_last_of('/') + 1);

			if (!shelf::make_dirs(dir) || std::rename(file.c_str(), (dir + "/" + name).c_str()) != 0)
			{
				error = file + ": " + errno_text(errno);
				return false;
			}

			return true;
		}

		// A free kept-<version> folder name (an older one of the same version keeps its own: kept-01.05.2 ...).
		std::string new_kept_dir(const std::string& id, const std::string& version)
		{
			const std::string base = vroot(id) + "kept-" + (version.empty() ? std::string("unknown") : version);
			std::string dir = base;

			for (int n = 2; shelf::path_exists(dir); n++)
			{
				dir = base + "." + std::to_string(n);
			}

			return dir;
		}

		struct kept_dir
		{
			std::string path; // no '/' at its end
			shelf::kept_info info;
		};

		std::vector<kept_dir> kept_dirs(const std::string& id)
		{
			std::vector<kept_dir> out;

			for (auto&& entry : fs::dir{vroot(id)})
			{
				if (!entry.is_directory || !entry.name.starts_with("kept-"))
				{
					continue;
				}

				std::string text;

				if (!shelf::read_text(vroot(id) + entry.name + "/version.txt", text))
				{
					continue;
				}

				kept_dir k{vroot(id) + entry.name, shelf::parse_kept(text)};

				if (!k.info.version.empty() && shelf::is_dir(k.path + "/game"))
				{
					out.push_back(std::move(k));
				}
			}

			std::sort(out.begin(), out.end(), [](const kept_dir& a, const kept_dir& b) { return a.path < b.path; });
			return out;
		}

		std::string file_name_of(const std::string& url)
		{
			std::string name = url.substr(url.find_last_of('/') + 1);
			name = name.substr(0, name.find_first_of("?#"));

			for (char& c : name)
			{
				const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.';
				c = ok ? c : '_';
			}

			return name.empty() ? std::string("update.pkg") : name;
		}

		// A download on the console that is the listed package (its size and SHA-1, as the updater checks one).
		bool matches_list(const std::string& path, const shelf::version_offer& o)
		{
			fs::file f(path);

			if (!f || f.size() != o.bytes || o.sha1.empty())
			{
				return false;
			}

			sha1_context ctx;
			sha1_starts(&ctx);
			std::vector<u8> buf(1 << 20);
			u64 left = o.bytes >= 32 ? o.bytes - 32 : 0;

			while (left)
			{
				const u64 n = f.read(buf.data(), static_cast<usz>(std::min<u64>(left, buf.size())));

				if (n == 0)
				{
					return false;
				}

				sha1_update(&ctx, buf.data(), static_cast<usz>(n));
				left -= n;
			}

			u8 digest[20];
			sha1_finish(&ctx, digest);
			static const char digits[] = "0123456789abcdef";
			std::string hex;

			for (const u8 b : digest)
			{
				hex += digits[b >> 4];
				hex += digits[b & 15];
			}

			return hex == o.sha1;
		}

		double lowest(const std::vector<std::string>& versions)
		{
			double low = -1.0;

			for (const std::string& v : versions)
			{
				const double x = shelf::version_value(v);

				if (x >= 0.0 && (low < 0.0 || x < low))
				{
					low = x;
				}
			}

			return low;
		}

		// Whether the title has an update in dev_hdd0/game/<ID> now, as far as can be told without a record: a disc game's GD folder (unless its
		// version is below every listed update: what the disc itself installed), an installed game's version at or above a listed update.
		bool update_there(const sfo_state& sfo, const std::vector<std::string>& listed)
		{
			if (!sfo.there)
			{
				return false;
			}

			const double low = lowest(listed);
			const double v = shelf::version_value(sfo.app_ver);

			if (sfo.category == "HG")
			{
				return low >= 0.0 && v >= low - 1e-9;
			}

			return !(low >= 0.0 && v >= 0.0 && v < low - 1e-9);
		}
	}

	shelf::version_pin game_version_pin(const std::string& title_id)
	{
		if (!shelf::standard_title_id(title_id))
		{
			return {};
		}

		return shelf::parse_pin(text_of(pin_path(title_id)));
	}

	void mark_versions(std::vector<shelf::game_entry>& games)
	{
		for (shelf::game_entry& g : games)
		{
			g.update_version.clear();
			g.version_pinned = false;

			if (!shelf::standard_title_id(g.title_id))
			{
				continue;
			}

			g.version_pinned = game_version_pin(g.title_id).set;

			if (g.kind != "Installed")
			{
				const sfo_state sfo = read_sfo(g.title_id);

				if (sfo.there && sfo.category == "GD" && fs::is_file(game_dir(g.title_id) + "/USRDIR/EBOOT.BIN") &&
					shelf::version_value(sfo.app_ver) > shelf::version_value(g.version) + 1e-9)
				{
					g.update_version = shelf::version_shown(sfo.app_ver);
				}
			}
		}
	}

	bool versions_after_cut(const std::string& title_id)
	{
		if (!shelf::standard_title_id(title_id) || !fs::is_file(sfo_copy(title_id)))
		{
			return false;
		}

		const std::string version = read_chain(title_id).trying;

		if (version.empty())
		{
			return false;
		}

		const shelf::version_files list = shelf::parse_version_files(text_of(list_path(title_id, version)));
		const ps5::pkg::cut cut = ps5::pkg::cut_short(list.content_id, version);

		if (cut == ps5::pkg::cut::too_often)
		{
			// (the copy goes, so this is said once)
			ps5::log::warning(k_tag, "%s %s: PS5SX3 was closed in its installation again and again: it is not tried any more, and its files are not all there "
				"(Triangle > Game version installs it again)", title_id.c_str(), version.c_str());
			fs::remove_file(sfo_copy(title_id));
			return false;
		}

		if (cut == ps5::pkg::cut::none)
		{
			return false;
		}

		// The game's own files that the update was to write over: without them (its USRDIR/EBOOT.BIN is mostly one) it is no game to the shelf.
		const shelf::move_result back = shelf::put_back_originals(game_dir(title_id), list.originals, vroot(title_id) + "originals");

		if (!back.ok)
		{
			ps5::log::warning(k_tag, "%s %s: PS5SX3 was closed in its installation, and %s could not be put back (%s)", title_id.c_str(), version.c_str(),
				back.error_path.c_str(), errno_text(back.error_number).c_str());
		}

		bool changed = false;

		if (!shelf::put_back_sfo(game_dir(title_id) + "/PARAM.SFO", sfo_copy(title_id), changed) || !changed)
		{
			return false;
		}

		ps5::log::info(k_tag, "%s %s: PS5SX3 was closed in its installation: the game counts as %s again, so the update is installed again", title_id.c_str(),
			version.c_str(), shown(read_sfo(title_id).app_ver).c_str());
		return true;
	}

	void versions_after_cuts()
	{
		for (const auto& entry : fs::dir(hdd0() + ".ps5sx3-versions/"))
		{
			if (entry.is_directory)
			{
				versions_after_cut(entry.name);
			}
		}
	}

	ps5::pkg::result no_room_for_update()
	{
		ps5::pkg::result r;
		r.text = "the storage is full";
		r.no_room = true;
		return r;
	}

	version_note versions_before_update(const std::string& title_id, const std::string& path, const std::vector<std::string>& listed)
	{
		version_note note;
		note.title_id = title_id;

		if (!shelf::standard_title_id(title_id))
		{
			return note;
		}

		const ps5::pkg::info info = ps5::pkg::read_info(path);
		note.version = info.version;

		if (!info.valid || info.title_id != title_id || info.target != "game/" + title_id + "/")
		{
			ps5::log::info(k_tag, "%s: %s is not an update into dev_hdd0/game/%s/ (%s): no file list kept", title_id.c_str(), path.c_str(), title_id.c_str(),
				info.valid ? info.target.c_str() : info.error.c_str());
			return note;
		}

		versions_after_cut(title_id);
		note.sfo_kept = shelf::keep_sfo(game_dir(title_id) + "/PARAM.SFO", sfo_copy(title_id));

		if (const int error = errno; !note.sfo_kept)
		{
			// No room for a file of a few KB: the update would not go in, and the game would count as updated all the same. (Another reason than
			// that does not stop the install; it may well go in.)
			note.no_room = error == ENOSPC || error == EDQUOT;
			ps5::log::warning(k_tag, "%s %s: the game's PARAM.SFO could not be copied (%s)%s", title_id.c_str(), info.version.c_str(), errno_text(error).c_str(),
				note.no_room ? ": the update is not installed now, the game stays as it is" : "");

			if (note.no_room)
			{
				return note;
			}
		}

		shelf::version_files list;
		list.version = info.version;
		list.content_id = info.content_id;
		std::string error;

		if (!ps5::pkg::list_files(path, list.files, list.dirs, error))
		{
			ps5::log::warning(k_tag, "%s %s: the package's file list could not be read (%s): Game version will set this version aside whole", title_id.c_str(),
				info.version.c_str(), error.c_str());
			return note;
		}

		// The record: it holds, or it starts here (the game has no update now), or the updates' files are not all known from here on.
		const sfo_state sfo = read_sfo(title_id);
		shelf::version_chain chain = read_chain(title_id);

		if (!shelf::chain_holds(chain, sfo.app_ver))
		{
			const bool none = !update_there(sfo, listed);
			const bool had = chain.from_base || !chain.versions.empty();
			chain = {};
			chain.from_base = none;
			chain.base = sfo.there ? sfo.app_ver : "-";
			chain.expect = chain.base;
			ps5::log::info(k_tag, "%s: the record of its updates %s (PARAM.SFO %s): %s", title_id.c_str(), had ? "does not match the game any more" : "begins",
				sfo.there ? sfo.app_ver.c_str() : "none", none ? "from the game without updates" : "from an update installed before (its files are not known)");
		}

		note.tracked = chain.from_base;

		// The game's own files this update writes over go into originals/ first (while the record holds: else what is there may be an update's).
		if (note.tracked)
		{
			const std::vector<std::string> known = shelf::union_files(lists_of(title_id, chain));
			const shelf::move_result r = shelf::keep_originals(game_dir(title_id), list.files, {known.begin(), known.end()}, vroot(title_id) + "originals",
				{"PARAM.SFO"}, note.originals);

			if (!r.ok)
			{
				ps5::log::warning(k_tag, "%s %s: %s could not be kept (%s): the record of the updates ends here", title_id.c_str(), info.version.c_str(),
					r.error_path.c_str(), errno_text(r.error_number).c_str());
				note.originals.clear();
				note.tracked = false;
				chain.from_base = false;
			}
			else if (!note.originals.empty())
			{
				ps5::log::info(k_tag, "%s %s writes over %zu of the game's own file(s) (the first: %s): kept in %soriginals/", title_id.c_str(),
					info.version.c_str(), note.originals.size(), note.originals.front().c_str(), vroot(title_id).c_str());
			}
		}

		list.originals = note.originals;
		chain.trying = info.version;

		if (!shelf::write_text(list_path(title_id, info.version), shelf::format_version_files(list)) || !write_chain(title_id, chain))
		{
			ps5::log::warning(k_tag, "%s %s: its file list could not be written into %s (%s)", title_id.c_str(), info.version.c_str(), vroot(title_id).c_str(),
				errno_text(errno).c_str());

			if (note.tracked && !note.originals.empty())
			{
				shelf::put_back_originals(game_dir(title_id), note.originals, vroot(title_id) + "originals");
			}

			note.originals.clear();
			return note;
		}

		note.recorded = true;
		ps5::log::info(k_tag, "%s %s: %zu file(s) in %zu folder(s) recorded (%s)", title_id.c_str(), info.version.c_str(), list.files.size(), list.dirs.size(),
			note.tracked ? "the record holds" : "no record from the game without updates");
		return note;
	}

	void versions_after_update(const version_note& note, bool installed)
	{
		// An update that failed after its PARAM.SFO was written counted as installed: it was never tried again, and the next ones went over its
		// unfinished files. GTA V (NPEB01283): the drive was full in 01.21's DLC.edat; a day later the game was at 01.27 with that file cut short,
		// and the game's own check of it (a PPU trap) ended every session.
		if (note.sfo_kept && installed)
		{
			fs::remove_file(sfo_copy(note.title_id));
		}
		else if (note.sfo_kept)
		{
			bool changed = false;
			const bool ok = shelf::put_back_sfo(game_dir(note.title_id) + "/PARAM.SFO", sfo_copy(note.title_id), changed);

			if (!ok)
			{
				ps5::log::warning(k_tag, "%s %s did not install, and the game's PARAM.SFO from before could not be put back (%s)", note.title_id.c_str(),
					note.version.c_str(), errno_text(errno).c_str());
			}
			else if (changed)
			{
				ps5::log::info(k_tag, "%s %s did not install: the game counts as %s again, so the update is tried again at the next start",
					note.title_id.c_str(), note.version.c_str(), shown(read_sfo(note.title_id).app_ver).c_str());
			}
		}

		if (!note.recorded)
		{
			return;
		}

		if (!installed)
		{
			if (!note.originals.empty())
			{
				const shelf::move_result r = shelf::put_back_originals(game_dir(note.title_id), note.originals, vroot(note.title_id) + "originals");
				ps5::log::info(k_tag, "%s %s did not install: %zu of the game's own file(s) put back%s%s", note.title_id.c_str(), note.version.c_str(), r.files,
					r.ok ? "" : "; not: ", r.ok ? "" : r.error_path.c_str());
			}

			return;
		}

		shelf::version_chain chain = read_chain(note.title_id);
		const sfo_state sfo = read_sfo(note.title_id);

		if (std::none_of(chain.versions.begin(), chain.versions.end(), [&](const std::string& v) { return shelf::same_version(v, note.version); }))
		{
			chain.versions.push_back(note.version);
		}

		chain.expect = sfo.there ? sfo.app_ver : "-";
		chain.trying.clear();
		write_chain(note.title_id, chain);
	}

	bool update_held_by_pin(const std::string& title_id, const std::string& version, const std::string& kind, std::set<std::string>& told)
	{
		if (kind != "Update")
		{
			return false;
		}

		const shelf::version_pin pin = game_version_pin(title_id);

		if (shelf::pin_allows(pin, version))
		{
			return false;
		}

		if (told.insert("pinned|" + title_id + "|" + version).second)
		{
			ps5::log::info(k_tag, "%s update %s: left alone, the game is kept at %s (Triangle > Game version)", title_id.c_str(), version.c_str(),
				pin.base ? "its own version" : pin.version.c_str());
		}

		return true;
	}

	std::string hdd_app_version(const std::string& title_id)
	{
		return shelf::standard_title_id(title_id) ? read_sfo(title_id).app_ver : std::string();
	}

	shelf::version_facts game_version_facts(const shelf::game_entry& game, const std::vector<shelf::game_entry>& library, const std::function<bool()>& stop,
		const frame_rate_source& frame_rate)
	{
		shelf::version_facts f;
		f.key = game.key;
		f.title = game.title;
		f.title_id = game.title_id;
		const std::string& id = game.title_id;

		if (!shelf::standard_title_id(id))
		{
			f.list_error = k_not_a_game;
			return f;
		}

		const auto start = std::chrono::steady_clock::now();
		const sfo_state sfo = read_sfo(id);
		const shelf::version_chain chain = read_chain(id);
		f.pin = game_version_pin(id);
		f.disc = sfo.there ? sfo.category != "HG" : game.kind != "Installed";

		// Sony's list.
		const ps5::updates::list list = ps5::updates::fetch_list(id, stop);
		f.list_ok = list.ok;
		f.list_error = list.error;
		std::vector<std::string> listed;

		const auto offer = [&](const std::string& v) -> shelf::version_offer&
		{
			for (shelf::version_offer& o : f.offers)
			{
				if (shelf::same_version(o.version, v))
				{
					return o;
				}
			}

			f.offers.emplace_back();
			f.offers.back().version = v;
			return f.offers.back();
		};

		for (const ps5::updates::package& p : list.packages)
		{
			shelf::version_offer& o = offer(p.version);
			o.listed = true;
			o.bytes = p.size;
			o.url = p.url;
			o.sha1 = p.sha1;
			listed.push_back(p.version);
		}

		// The downloads kept on the console (one that did not install, or that the person put there).
		for (auto&& entry : fs::dir{updates_cache(id)})
		{
			if (entry.is_directory || !(entry.name.ends_with(".pkg") || entry.name.ends_with(".PKG")))
			{
				continue;
			}

			const std::string path = updates_cache(id) + entry.name;
			const ps5::pkg::info info = ps5::pkg::read_info(path);

			if (!info.valid || info.title_id != id || info.kind != "Update" || info.version.empty())
			{
				continue;
			}

			shelf::version_offer& o = offer(info.version);
			o.downloaded = true;
			o.path = path;

			if (!o.listed)
			{
				o.bytes = entry.size;
			}
		}

		// The versions set aside.
		for (const kept_dir& k : kept_dirs(id))
		{
			shelf::version_offer& o = offer(k.info.version);
			o.kept = true;
			o.kept_folder = k.info.folder;
			uint64_t bytes = 0;
			shelf::files_under(k.path + "/game", &bytes);
			o.kept_bytes = bytes;
		}

		// What is installed, and the game's own version.
		f.tracked = shelf::chain_holds(chain, sfo.app_ver);

		if (f.disc)
		{
			f.base_version = game.kind == "Installed" ? std::string() : game.version;

			for (const shelf::game_entry& other : library)
			{
				if (f.base_version.empty() && other.title_id == id && other.kind != "Installed")
				{
					f.base_version = other.version;
				}
			}

			// After 1.0: the disc in the drive says no version: the mark of its first start names it (AI-assisted)
			if (f.base_version.empty())
			{
				f.base_version = disc_started_version(id);
			}

			if (sfo.there && sfo.category == "GD" && (f.base_version.empty() || shelf::version_value(sfo.app_ver) > shelf::version_value(f.base_version) + 1e-9))
			{
				f.installed = sfo.app_ver;
			}

			f.disc_started = !lock_files(id).empty();
		}
		else if (f.tracked)
		{
			f.base_version = chain.base == "-" ? std::string() : chain.base;
			f.installed = shelf::same_version(sfo.app_ver, f.base_version) ? std::string() : sfo.app_ver;
		}
		else if (update_there(sfo, listed))
		{
			f.installed = sfo.app_ver;
		}
		else
		{
			f.base_version = sfo.app_ver;
		}

		// PS5SX3 TB18.1: the game's frame-rate patches as a launch decides them (none while its Recommended settings are off): the rows of the
		// versions they fit name them (shelf::build_version_menu)
		const frame_rate_facts fr = frame_rate ? frame_rate(game) : frame_rate_facts_for(game, nullptr);
		std::string fps_words;

		if (fr.on)
		{
			f.fps = fr.patches;
		}

		for (const shelf::fps_patch& p : f.fps)
		{
			fps_words += fmt::format("%s%s (%s)", fps_words.empty() ? "; frame-rate patch " : ", ", p.name, shelf::versions_words(p.versions));
		}

		ps5::log::info(k_tag, "%s \"%s\": %s at %s (own version %s)%s, %s%s; the list %s (%zu update(s)), %zu version(s) offered in all%s, in %.1f s", id.c_str(),
			game.title.c_str(), f.disc ? "a disc game" : "an installed game", f.installed.empty() ? "its own version" : f.installed.c_str(),
			f.base_version.empty() ? "not known" : f.base_version.c_str(), f.tracked ? ", its updates' files known" : "",
			f.pin.set ? (f.pin.base ? "kept at its own version" : ("kept at " + f.pin.version).c_str()) : "not pinned",
			f.disc && !f.disc_started ? ", never started from its disc" : "", f.list_ok ? "read" : ("not read: " + f.list_error).c_str(), list.packages.size(),
			f.offers.size(), fps_words.c_str(), std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
		return f;
	}

	// ---- the menu's thread ----

	struct version_lister::state
	{
		mutable std::mutex mutex;
		bool working = false;
		bool have = false;
		shelf::version_facts facts;
		shelf::version_menu menu;
		std::shared_ptr<std::atomic<bool>> cancel;
		std::unique_ptr<named_thread<std::function<void()>>> thread;
	};

	version_lister::version_lister()
		: m(std::make_unique<state>())
	{
	}

	version_lister::~version_lister()
	{
		if (m->cancel)
		{
			*m->cancel = true;
		}

		m->thread.reset();
	}

	void version_lister::ask(const shelf::game_entry& game, std::vector<shelf::game_entry> library, frame_rate_source frame_rate)
	{
		if (m->cancel)
		{
			*m->cancel = true;
		}

		m->thread.reset(); // (a list asked before: told to stop, waited for)
		auto cancel = std::make_shared<std::atomic<bool>>(false);
		m->cancel = cancel;

		{
			std::lock_guard lock(m->mutex);
			m->working = true;
			m->have = false;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Launcher versions", [this, game, library = std::move(library), cancel,
			frame_rate = std::move(frame_rate)]()
		{
			const auto stop = [&]() { return cancel->load() || ps5::platform::exit_requested(); };
			shelf::version_facts facts = game_version_facts(game, library, stop, frame_rate);
			shelf::version_menu menu = shelf::build_version_menu(facts);

			std::lock_guard lock(m->mutex);

			if (!cancel->load())
			{
				m->facts = std::move(facts);
				m->menu = std::move(menu);
				m->have = true;
			}

			m->working = false;
		});
	}

	bool version_lister::take(shelf::version_facts& facts, shelf::version_menu& menu)
	{
		std::lock_guard lock(m->mutex);

		if (!m->have)
		{
			return false;
		}

		facts = std::move(m->facts);
		menu = std::move(m->menu);
		m->have = false;
		return true;
	}

	bool version_lister::busy() const
	{
		std::lock_guard lock(m->mutex);
		return m->working;
	}

	// ---- the change ----

	version_switch_result switch_game_version(const shelf::version_facts& facts, const shelf::version_row& row, const std::function<bool()>& stop,
		const std::function<void(const package_progress&)>& report, const install_gate& gate)
	{
		version_switch_result res;
		const std::string& id = facts.title_id;

		if (!shelf::standard_title_id(id))
		{
			res.error = k_not_a_game;
			return res;
		}

		const game_files_change change; // (its downloads end within a moment of a stop)
		const shelf::version_plan plan = shelf::plan_version(facts, row);
		const auto start = std::chrono::steady_clock::now();
		std::string install_list;

		for (const std::string& v : plan.install)
		{
			install_list += (install_list.empty() ? "" : ", ") + v;
		}

		ps5::log::info(k_tag, "%s \"%s\": %s chosen (at %s now): %s%s%s%s%s%s", id.c_str(), facts.title.c_str(),
			row.kind == shelf::version_row_kind::newest ? "Newest" : row.kind == shelf::version_row_kind::base ? "its own version" : row.version.c_str(),
			shown(facts.installed).c_str(), plan.refused.empty() ? "" : "refused: ", plan.refused.c_str(),
			plan.aside == shelf::aside_how::files ? fmt::format("the files of %s set aside; ", facts.installed).c_str() :
			plan.aside == shelf::aside_how::folder ? fmt::format("dev_hdd0/game/%s set aside whole; ", id).c_str() : "",
			plan.restore.empty() ? "" : fmt::format("the kept %s back; ", plan.restore).c_str(),
			install_list.empty() ? "" : fmt::format("installs %s (%s to download); ", install_list, shelf::format_size(plan.download_bytes)).c_str(),
			plan.pin_only ? "only the pin" : "");

		if (!plan.refused.empty())
		{
			res.error = plan.refused;
			return res;
		}

		// The pin first: what the person chose holds even when the rest stops (the automatic updates then go up to it, not past it).
		if (plan.newest)
		{
			if (fs::is_file(pin_path(id)) && !fs::remove_file(pin_path(id)))
			{
				ps5::log::warning(k_tag, "%s: %s could not be removed", id.c_str(), pin_path(id).c_str());
			}
		}
		else if (!shelf::write_text(pin_path(id), shelf::format_pin(plan.pin, id, facts.title)))
		{
			ps5::log::warning(k_tag, "%s: %s could not be written: %s", id.c_str(), pin_path(id).c_str(), errno_text(errno).c_str());
		}

		res.version = plan.target;

		if (plan.pin_only)
		{
			res.ok = true;
			return res;
		}

		const std::string game = game_dir(id);
		const std::string root = vroot(id);
		std::string error;

		// 1. The version installed now set aside.
		if (plan.aside == shelf::aside_how::files)
		{
			const shelf::version_chain chain = read_chain(id);
			std::vector<std::string> missing;
			const std::vector<shelf::version_files> lists = lists_of(id, chain, &missing);

			if (!missing.empty())
			{
				ps5::log::error(k_tag, "%s: the file list of %s is missing: nothing moved", id.c_str(), missing.front().c_str());
				res.error = k_failed_move;
				return res;
			}

			const std::string kept = new_kept_dir(id, facts.installed);
			const std::vector<std::string> files = shelf::union_files(lists);
			const shelf::move_result r = shelf::move_listed(game, files, kept + "/game");

			if (!r.ok)
			{
				ps5::log::error(k_tag, "%s: %s could not be set aside (%s): nothing moved", id.c_str(), r.error_path.c_str(), errno_text(r.error_number).c_str());
				res.error = k_failed_move;
				return res;
			}

			res.changed = true;
			shelf::write_text(kept + "/version.txt", shelf::format_kept({false, facts.installed}));
			shelf::write_text(kept + "/chain.txt", shelf::format_chain(chain, id));

			// Their markers go with them: a later install of the same package is then a new one, and the kept version brings them back.
			size_t markers = 0;

			for (const shelf::version_files& l : lists)
			{
				const std::string marker = ps5::pkg::marker_file(l.content_id.empty() ? id : l.content_id, l.version);

				if (fs::is_file(marker) && move_into(marker, kept + "/markers", error))
				{
					markers++;
				}
			}

			// The game's own files the updates wrote over, back.
			const shelf::move_result o = shelf::move_tree(root + "originals", game, kept + "/displaced");

			for (const std::string& d : shelf::union_dirs(lists))
			{
				::rmdir((game + "/" + d).c_str()); // (the updates' own folders, deepest first, when nothing else is in them)
			}

			::rmdir(game.c_str()); // (an update folder with nothing else in it goes: the disc boots; the game's own empty folders stay)

			ps5::log::info(k_tag, "%s %s set aside: %zu file(s) into %s/game/, %zu marker(s); %zu of the game's own file(s) back%s%s", id.c_str(),
				facts.installed.c_str(), r.files, kept.c_str(), markers, o.files, o.ok ? "" : "; not: ", o.ok ? "" : o.error_path.c_str());

			if (!o.ok)
			{
				res.error = k_failed_move;
				return res;
			}

			const sfo_state sfo = read_sfo(id);
			shelf::version_chain now;
			now.from_base = true;
			now.base = chain.base;
			now.expect = sfo.there ? sfo.app_ver : "-";
			write_chain(id, now);
		}
		else if (plan.aside == shelf::aside_how::folder)
		{
			const std::string kept = new_kept_dir(id, facts.installed);

			if (!shelf::make_dirs(kept) || std::rename(game.c_str(), (kept + "/game").c_str()) != 0)
			{
				ps5::log::error(k_tag, "%s: %s could not be set aside into %s/game (%s)", id.c_str(), game.c_str(), kept.c_str(), errno_text(errno).c_str());
				res.error = k_failed_move;
				return res;
			}

			res.changed = true;
			shelf::write_text(kept + "/version.txt", shelf::format_kept({true, facts.installed}));

			// The disc's lock files: without them RPCS3 installs the disc's own packages again at its next start from the disc (what the folder held
			// of them is in the kept folder now).
			size_t locks = 0;

			for (const std::string& lock : lock_files(id))
			{
				const bool dot = lock.find("/.locks/") != umax;

				if (move_into(lock, kept + (dot ? "/locks/dot" : "/locks/dollar"), error))
				{
					locks++;
				}
				else
				{
					ps5::log::warning(k_tag, "%s: the lock file %s", id.c_str(), error.c_str());
				}
			}

			// Its markers (every package of the title's: none of them is in dev_hdd0/game/<ID> any more), and the originals of an older record.
			size_t markers = 0;

			for (const auto& [name, version] : markers_of(id))
			{
				if (move_into(markers_dir() + name, kept + "/markers", error))
				{
					markers++;
				}
			}

			if (shelf::is_dir(root + "originals"))
			{
				std::rename((root + "originals").c_str(), (kept + "/originals").c_str());
			}

			ps5::log::info(k_tag, "%s %s set aside whole into %s/game/ (its update's files are not known), with %zu lock file(s) and %zu marker(s): the disc's own "
				"packages install again at its next start from the disc", id.c_str(), facts.installed.c_str(), kept.c_str(), locks, markers);

			shelf::version_chain now;
			now.from_base = true;
			write_chain(id, now);
		}

		// 2. A kept version back.
		if (!plan.restore.empty())
		{
			const kept_dir* pick = nullptr;
			const std::vector<kept_dir> kept = kept_dirs(id);

			for (const kept_dir& k : kept)
			{
				if (shelf::same_version(k.info.version, plan.restore))
				{
					pick = &k; // (the last of a version: the one set aside last)
				}
			}

			if (!pick)
			{
				ps5::log::error(k_tag, "%s: no kept %s in %s", id.c_str(), plan.restore.c_str(), root.c_str());
				res.error = k_failed_move;
				return res;
			}

			if (!pick->info.folder)
			{
				const shelf::move_result r = shelf::move_tree(pick->path + "/game", game, root + "originals");
				const shelf::move_result mk = shelf::move_tree(pick->path + "/markers", markers_dir(), pick->path + "/displaced-markers");
				res.changed = true;
				ps5::log::info(k_tag, "%s %s back from %s: %zu file(s), %zu marker(s)%s%s", id.c_str(), plan.restore.c_str(), pick->path.c_str(), r.files, mk.files,
					r.ok ? "" : "; not: ", r.ok ? "" : r.error_path.c_str());

				if (!r.ok)
				{
					res.error = k_failed_move;
					return res;
				}

				shelf::version_chain chain = shelf::parse_chain(text_of(pick->path + "/chain.txt"));
				const sfo_state sfo = read_sfo(id);
				chain.expect = sfo.there ? sfo.app_ver : "-";
				write_chain(id, chain);
			}
			else
			{
				if (shelf::path_exists(game))
				{
					const std::string aside = root + "set-aside-" + std::to_string(std::time(nullptr));

					if (!shelf::make_dirs(aside) || std::rename(game.c_str(), (aside + "/game").c_str()) != 0)
					{
						ps5::log::error(k_tag, "%s: %s could not be set aside (%s)", id.c_str(), game.c_str(), errno_text(errno).c_str());
						res.error = k_failed_move;
						return res;
					}

					ps5::log::info(k_tag, "%s: what dev_hdd0/game/%s held (the disc's own data, installed again) set aside into %s/game/", id.c_str(), id.c_str(),
						aside.c_str());
				}

				if (std::rename((pick->path + "/game").c_str(), game.c_str()) != 0)
				{
					// PS5SX3 TB18.1: in a TB18 report (Resistance 3, BCES01118, kept whole the day before, the disc's 1.00 played since) this
					// rename failed with "Directory not empty" (errno 66) on every try although the check above had found no
					// dev_hdd0/game/<ID>, so nothing was set aside and the game stayed at 1.00 while the person had chosen 1.05. The kept
					// version now comes back file by file instead, the way a kept update's own files do (shelf::move_tree): a file of the same
					// name already in dev_hdd0/game/<ID> goes into a set-aside folder first. The line says what the check sees then, for the
					// next report. Nothing is taken as done unless every file came back (the kept folder's notes stay: choose it again).
					// (Why the check found nothing: it asked lstat() alone, which fails for every path in the title on the console. Since the
					// TB18.1 lstat fix shelf::path_exists asks stat() there, the folder is set aside above, and this is only a safety net.)
					const int whole = errno;
					const bool there = shelf::path_exists(game);
					const int seen = there ? 0 : errno;
					const std::string aside = root + "set-aside-" + std::to_string(std::time(nullptr)) + "/game";
					const std::string state = there ? (shelf::is_dir(game) ? "is a folder now" : "is there now, not a folder") :
						fmt::format("is not seen (%s)", errno_text(seen));
					ps5::log::warning(k_tag, "%s: %s/game could not be moved back whole (%s); dev_hdd0/game/%s %s: it comes back file by file", id.c_str(),
						pick->path.c_str(), errno_text(whole).c_str(), id.c_str(), state.c_str());

					const shelf::move_result back = shelf::move_tree(pick->path + "/game", game, aside);

					if (back.files)
					{
						res.changed = true;
					}

					const bool left = shelf::path_exists(pick->path + "/game");

					if (!back.ok || !back.files || left)
					{
						const std::string why = !back.ok ? fmt::format("not: %s (%s)", back.error_path, errno_text(back.error_number)) :
							left ? std::string("some left in it") : std::string("none there");
						ps5::log::error(k_tag, "%s: %s/game could not be moved back (%s; file by file: %zu file(s) moved, %s)", id.c_str(), pick->path.c_str(),
							errno_text(whole).c_str(), back.files, why.c_str());
						res.error = k_failed_move;
						return res;
					}

					ps5::log::info(k_tag, "%s: %zu file(s) of the kept %s moved back file by file%s", id.c_str(), back.files, plan.restore.c_str(),
						shelf::path_exists(aside) ? fmt::format("; what dev_hdd0/game/%s held of the same names is in %s/", id, aside).c_str() : "");
				}

				res.changed = true;
				shelf::move_tree(pick->path + "/locks/dot", hdd0() + "game/.locks", pick->path + "/displaced-locks");
				shelf::move_tree(pick->path + "/locks/dollar", hdd0() + "game/" + k_dollar_locks, pick->path + "/displaced-locks");
				shelf::move_tree(pick->path + "/markers", markers_dir(), pick->path + "/displaced-markers");

				if (shelf::is_dir(pick->path + "/originals") && !shelf::path_exists(root + "originals"))
				{
					std::rename((pick->path + "/originals").c_str(), (root + "originals").c_str());
				}

				const sfo_state sfo = read_sfo(id);
				shelf::version_chain chain;
				chain.from_base = false; // (its updates' files are not known)
				chain.expect = sfo.there ? sfo.app_ver : "-";
				write_chain(id, chain);
				ps5::log::info(k_tag, "%s %s back whole from %s, with its lock and marker files", id.c_str(), plan.restore.c_str(), pick->path.c_str());
			}

			// The kept folder's own notes go; a file left in it (one displaced) keeps it.
			fs::remove_file(pick->path + "/version.txt");
			fs::remove_file(pick->path + "/chain.txt");
			shelf::remove_empty_dirs(pick->path, true);
		}

		// 3. The updates installed, oldest first.
		std::vector<std::string> listed;

		for (const shelf::version_offer& o : facts.offers)
		{
			if (o.listed)
			{
				listed.push_back(o.version);
			}
		}

		for (size_t k = 0; k < plan.install.size(); k++)
		{
			if (stop())
			{
				res.error = k_stopped;
				break;
			}

			const std::string& v = plan.install[k];
			const auto it = std::find_if(facts.offers.begin(), facts.offers.end(), [&](const shelf::version_offer& o) { return shelf::same_version(o.version, v); });

			if (it == facts.offers.end())
			{
				res.error = k_failed_download;
				break;
			}

			const shelf::version_offer& o = *it;
			std::string path = o.downloaded ? o.path : updates_cache(id) + file_name_of(o.url);
			package_progress progress;
			progress.active = true;
			progress.index = static_cast<int>(k + 1);
			progress.count = static_cast<int>(plan.install.size());
			progress.title = facts.title;
			progress.detail = fmt::format("Update %s \xC2\xB7 %s \xC2\xB7 %s", shelf::version_shown(v), id, shelf::format_size(o.bytes));
			progress.note = k_note;

			const bool have = fs::is_file(path) && (!o.listed || matches_list(path, o));

			if (!have)
			{
				if (!o.listed)
				{
					res.error = k_failed_download;
					break;
				}

				if (gate && !gate(o.bytes))
				{
					res.error = stop() ? k_stopped : k_failed_install;
					break;
				}

				path = updates_cache(id) + file_name_of(o.url);
				fs::create_path(updates_cache(id));
				progress.kicker = plan.install.size() > 1 ? fmt::format("DOWNLOADING UPDATE %zu OF %zu", k + 1, plan.install.size()) : "DOWNLOADING AN UPDATE";
				progress.status = "Downloading\xE2\x80\xA6";
				report(progress);

				ps5::updates::package p;
				p.version = o.version;
				p.size = o.bytes;
				p.sha1 = o.sha1;
				p.url = o.url;
				u64 earlier = umax; // what an earlier try left of it: it did not come now
				const auto t0 = std::chrono::steady_clock::now();
				std::string why;
				const bool ok = ps5::updates::download(p, path, [&](u64 done, u64 total)
				{
					earlier = std::min(earlier, done);
					const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
					progress.permille = total ? static_cast<int>(done * 1000 / total) : 0;
					progress.status = fmt::format("%s of %s%s", shelf::format_size(done), shelf::format_size(total),
						secs > 1.0 ? fmt::format(" \xC2\xB7 %s/s", shelf::format_size(static_cast<u64>(static_cast<double>(done - earlier) / secs))) : std::string{});
					report(progress);
				}, stop, why);

				if (!ok)
				{
					ps5::log::error(k_tag, "%s %s did not download: %s", id.c_str(), v.c_str(), why.c_str());
					res.error = stop() ? k_stopped : k_failed_download;
					break;
				}
			}

			progress.kicker = plan.install.size() > 1 ? fmt::format("INSTALLING UPDATE %zu OF %zu", k + 1, plan.install.size()) : "INSTALLING AN UPDATE";
			progress.status.clear();
			progress.permille = 0;
			report(progress);

			const version_note note = versions_before_update(id, path, listed);
			ps5::pkg::options opt;
			opt.notify = false;
			opt.serve_main_thread = false;
			opt.cancelled = stop;
			opt.again = true;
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

			const ps5::pkg::result r = note.no_room ? no_room_for_update() : ps5::pkg::install(path, opt);
			versions_after_update(note, r.ok);
			res.changed = true;

			if (!r.ok)
			{
				ps5::log::error(k_tag, "%s %s did not install: %s (kept in %s)", id.c_str(), v.c_str(), r.text.c_str(), path.c_str());
				res.error = stop() ? k_stopped : k_failed_install;
				break;
			}

			fs::remove_file(path); // (as the updater does: the version set aside later keeps its files instead)
		}

		report(package_progress{});
		res.ok = res.error.empty();
		const sfo_state sfo = read_sfo(id);
		res.detail = fmt::format("dev_hdd0/game/%s/PARAM.SFO: %s", id, sfo.there ? sfo.category + " " + sfo.app_ver : std::string("none"));
		ps5::log::info(k_tag, "%s: the change to %s %s in %.1f s (%s)", id.c_str(), shown(plan.target).c_str(), res.ok ? "is done" : "did not end",
			std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), res.detail.c_str());
		return res;
	}
}
