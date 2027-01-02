// RPCS3-PS5 launcher: every game on the shelf kept up to date from Sony's update server (see ps5_launcher.h).
//
// The owner (2026-10-02, after PS3GameUpdateDownloader fetched LittleBigPlanet's eleven updates): "actually embed it in the emu once we
// test it works"; (2026-10-04) "can we implement auto-updating to everything like we did with lbp?". When the title starts (and on
// Scan for games) the launcher asks for each game's update list (ps5::updates::fetch_list), takes the packages newer than what is
// installed, downloads each (checked against the list's SHA-1 and the package's own), installs it with RPCS3's package reader
// (ps5::pkg::install, oldest first: an update may need the one before it), and removes the download once it is in. A download
// that came down but did not install stays in <root>/cache/updates/<ID>/ and is tried again at the next start without being
// fetched again. After 1.0: so does the part of a download that was stopped or cut, and the next try goes on behind it.
//
// PS5SX3 TB18.1 (the owner: "Hold at patched version"): a game is not taken past the last version its recommended frame-rate patch fits
// while the patch fits the version it runs now (DARK SOULS BLES01402: "Unlock FPS" is for the disc's 01.00 only; TB18 put 1.06 to 1.09 in,
// and the game went from 56 fps to 29). Its updates stop at that version, the log says "<ID> kept at <version>: the frame-rate patch <name>
// fits <versions> only", the summary counts it as kept, and Triangle > Game version (a version chosen there, or Newest) updates it anyway
// (shelf/shelf_versions.h, decide_update_hold).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher.h"
#include "ps5_launcher_versions.h"

#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/shelf/shelf_library.h"

#include "Crypto/sha1.h"
#include "Emu/system_utils.hpp"
#include "Loader/PSF.h"
#include "Utilities/File.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <map>
#include <set>

namespace ps5::launcher
{
	namespace
	{
		constexpr const char* k_update_note = "Updates come from Sony's update server, the way a PS3 gets them. Settings can turn this off.";

		// After 1.0: what a start waits for (`at_start`): 300 MB take 40 s at the median speed of 1.0's downloads (7.9 MB/s). (AI-assisted)
		constexpr u64 k_start_bytes = 300ull << 20;
		constexpr std::chrono::seconds k_start_time{60};

		// PS5SX3 TB18.1: the games kept at the last version their frame-rate patch fits (fixed texts: the menu shows them in its language; the log
		// names the games, the patches and the versions)
		constexpr const char* k_fps_kept_one = "Checked for updates: the game is kept at the last version its frame-rate patch fits (Triangle > Game version updates it anyway)";
		constexpr const char* k_fps_kept_many = "Checked for updates: the games are kept at the last versions their frame-rate patches fit (Triangle > Game version updates them anyway)";
		constexpr const char* k_fps_kept_some = "Games kept at the last version their frame-rate patch fits were not updated past it (Triangle > Game version updates them anyway)";

		// "01.09" is shown as "1.09".
		std::string tidy(std::string v)
		{
			while (v.size() > 1 && v[0] == '0' && v[1] >= '0' && v[1] <= '9')
			{
				v.erase(0, 1);
			}

			return v;
		}

		// The version installed in dev_hdd0/game/<ID>/ (an update, or the game itself), or empty.
		std::string hdd_version(const std::string& title_id)
		{
			const psf::registry sfo = psf::load_object(rpcs3::utils::get_hdd0_dir() + "game/" + title_id + "/PARAM.SFO");

			if (sfo.empty() || psf::get_string(sfo, "TITLE_ID", "") != title_id)
			{
				return {};
			}

			std::string v(psf::get_string(sfo, "APP_VER", ""));
			return v.empty() ? std::string(psf::get_string(sfo, "VERSION", "")) : v;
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

		// A download kept from an earlier start that did not install: its size and SHA-1 still match the list.
		bool already_downloaded(const std::string& path, const ps5::updates::package& p)
		{
			fs::file f(path);

			if (!f || f.size() != p.size)
			{
				return false;
			}

			sha1_context ctx;
			sha1_starts(&ctx);
			std::vector<u8> buf(1 << 20);
			u64 left = p.size >= 32 ? p.size - 32 : 0;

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

			return hex == p.sha1;
		}

		// PS5SX3 TB15.3: a game kept at a version (Triangle > Game version, ps5_launcher_versions.h) that it has reached: its updates are not asked
		// for (a pin above the installed version lets the updates up to it come, and no further: shelf::pin_allows).
		bool pin_reached(const shelf::version_pin& pin, double current)
		{
			return pin.set && (pin.base || shelf::version_value(pin.version) <= current + 1e-9);
		}

		std::vector<std::string> versions_of(const ps5::updates::list& list)
		{
			std::vector<std::string> out;

			for (const ps5::updates::package& p : list.packages)
			{
				out.push_back(p.version);
			}

			return out;
		}
	}

	void drop_old_downloads()
	{
		const std::string root = ps5::paths::cache_dir() + "updates/";

		for (const auto& title : fs::dir(root))
		{
			if (!title.is_directory || title.name.size() != 9) // (a title ID, not "..")
			{
				continue;
			}

			for (const auto& entry : fs::dir(root + title.name))
			{
				if (entry.is_directory || !entry.name.ends_with(".part") || std::time(nullptr) - entry.mtime < 14 * 24 * 3600)
				{
					continue;
				}

				const bool ok = fs::remove_file(root + title.name + "/" + entry.name);
				ps5::log::info("UPD", "%s: %s of %s, cut more than two weeks ago: %s", title.name.c_str(), shelf::format_size(entry.size).c_str(), entry.name.c_str(),
					ok ? "removed" : "could not be removed");
			}
		}
	}

	update_pass update_games(const std::vector<shelf::game_entry>& games, const std::function<bool()>& stop,
		const std::function<void(const package_progress&)>& report, std::set<std::string>& told, const install_gate& may_install,
		const frame_rate_source& frame_rate, bool at_start)
	{
		update_pass pass;
		const auto start = std::chrono::steady_clock::now();
		const auto late = [&]() { return at_start && std::chrono::steady_clock::now() - start > k_start_time; };

		// Each title ID once, with the newest version the shelf knows for it (a disc image and an installed copy may both be there).
		std::map<std::string, std::pair<std::string, double>> titles; // ID -> (name, version)
		std::map<std::string, const shelf::game_entry*> entry_of;     // PS5SX3 TB18.1: ID -> that copy (its frame-rate patches are asked with it)
		std::set<std::string> installed_copy; // IDs with an installed (not disc) entry

		for (const shelf::game_entry& g : games)
		{
			// (PS5SX3 TB18.1: a PS1 Classic has no PS3 updates: Sony is not asked about it)
			if (g.title_id.size() != 9 || shelf::is_ps1_classic(g))
			{
				continue;
			}

			if (g.kind == "Installed")
			{
				installed_copy.insert(g.title_id);
			}

			auto& t = titles[g.title_id];
			const double v = ps5::updates::version_number(g.version);

			if (t.first.empty() || v > t.second)
			{
				t = {g.title, v};
				entry_of[g.title_id] = &g;
			}
		}

		std::vector<std::string> updated, failed;
		size_t current_count = 0; // titles asked whose list has nothing newer than what is installed
		std::string current_name; // the last of them
		size_t pinned_count = 0;  // PS5SX3 TB15.3: titles kept at a version chosen on the shelf, not asked about
		size_t fps_kept_only = 0; // PS5SX3 TB18.1: titles the frame-rate patch's hold left without any update (neither up to date nor updated)

		for (const auto& [id, name_version] : titles)
		{
			if (stop())
			{
				pass.stopped = true;
				break;
			}

			const std::string& name = name_version.first;
			double current = name_version.second;

			// A disc game that was never started from its disc has not had its own install data put in yet: the updates wait for that. RPCS3
			// writes a mark of the title in dev_hdd0/game/<full-width $>locks/ (<ID>_v<APP_VER>, or the older .locks/<ID>) after installing what
			// the disc carries (INSDIR, PKGDIR, PS3_EXTRA: a game's base data, 3 GB for Gran Turismo 5) at the first start (disc_started_before).
			// Until TB9 an update that went in first made the disc's own update be refused as older ("Game install failed", and the game never
			// started again); since then that one is left out (ps5/platform/ps5_pkg_version.h), and the game lacks the disc's data. PS5SX3 TB18.1:
			// the updates and DLC the package pass finds in folders wait the same way (for a disc with data of its own), and once that wait ended
			// without the mark (the game booted a few times and it never came, disc_data_wait_ended) these stop waiting too.
			if (!installed_copy.contains(id) && !disc_started_before(id) && !disc_data_wait_ended(id))
			{
				ps5::log::info("UPD", "%s \"%s\": not started from its disc yet, so the disc's own install data is not in: its updates wait for the first start", id.c_str(), name.c_str());
				continue;
			}

			pass.looked_ids.insert(id);

			// After 1.0: a disc in the drive says no version (disc_game_of): the mark of its first start names it. Without it the updates would take a
			// frame-rate patch of the disc's version away (DARK SOULS at 1.00), and older ones than the disc would go in. (AI-assisted)
			if (current < 0.0)
			{
				current = ps5::updates::version_number(disc_started_version(id));
			}

			const std::string hdd = hdd_version(id);
			current = std::max(current, ps5::updates::version_number(hdd));

			const shelf::version_pin pin = game_version_pin(id);

			if (pin_reached(pin, current))
			{
				pinned_count++;
				ps5::log::info("UPD", "%s \"%s\" at %.2f: kept at %s (Triangle > Game version): not updated", id.c_str(), name.c_str(), current,
					pin.base ? "its own version" : pin.version.c_str());
				continue;
			}

			pass.checked++;
			const ps5::updates::list list = ps5::updates::fetch_list(id, stop);

			if (!list.ok)
			{
				if (stop())
				{
					pass.stopped = true;
					break;
				}

				ps5::log::warning("UPD", "%s: no update list: %s", id.c_str(), list.error.c_str());

				// No network, no name lookups, or a secure connection the server's certificate did not allow: the others would go the
				// same way (one server answers for every game).
				if (list.error.find("was not found") != umax || list.error.find("no connection") != umax || list.error.find("the TLS connection") != umax)
				{
					pass.unreachable = true;

					if (told.insert("update-server-unreachable").second)
					{
						failed.push_back("Sony's update server could not be reached (" + list.error + ")");
					}

					break;
				}

				if (told.insert("update-list|" + id + "|" + list.error).second)
				{
					failed.push_back("No update list for " + name + ": " + list.error);
				}

				continue;
			}

			std::vector<ps5::updates::package> newer;

			for (const ps5::updates::package& p : list.packages)
			{
				if (ps5::updates::version_number(p.version) > current + 1e-9 && shelf::pin_allows(pin, p.version))
				{
					newer.push_back(p);
				}
			}

			ps5::log::info("UPD", "%s \"%s\" at %.2f: the list has %zu update(s)%s%s, %zu newer", id.c_str(), name.c_str(), current, list.packages.size(),
				list.packages.empty() ? "" : ", the last ", list.packages.empty() ? "" : list.packages.back().version.c_str(), newer.size());

			if (newer.empty())
			{
				current_count++;
				current_name = name;
				continue;
			}

			// PS5SX3 TB18.1: not past the last version the game's frame-rate patch fits, while it fits the version the game runs now
			// (shelf::decide_update_hold; a version chosen by hand was looked at above: its pin lets the updates up to it come).
			{
				const shelf::game_entry& game = *entry_of[id];
				const frame_rate_facts fr = frame_rate ? frame_rate(game) : frame_rate_facts_for(game, nullptr);
				std::vector<std::string> versions;

				for (const ps5::updates::package& p : newer)
				{
					versions.push_back(p.version);
				}

				const shelf::update_hold hold = shelf::decide_update_hold(fr.on, pin, fr.patches, fmt::format("%.2f", current), versions, fr.needed);

				if (hold.held)
				{
					const size_t before = newer.size();
					newer.erase(std::remove_if(newer.begin(), newer.end(), [&](const ps5::updates::package& p) { return !shelf::hold_allows(hold, p.version); }),
						newer.end());
					pass.fps_kept++;
					ps5::log::info("UPD", "%s kept at %s: the frame-rate patch %s fits %s only (\"%s\": %zu update(s) up to %s left out, where the patch does not "
						"apply; Triangle > Game version updates it anyway)", id.c_str(), tidy(hold.keep).c_str(), hold.patch.c_str(), shelf::versions_words(hold.fits).c_str(),
						name.c_str(), before - newer.size(), tidy(hold.past).c_str());

					if (newer.empty())
					{
						fps_kept_only++;
						continue;
					}
				}
			}

			// After 1.0: right before a start (`at_start`) only what is in soon: the updates from the `k`th on are left (AI-assisted)
			const auto bytes_from = [&](size_t k)
			{
				u64 bytes = 0;

				for (; k < newer.size(); k++)
				{
					bytes += newer[k].size;
				}

				return bytes;
			};
			const auto leave = [&](size_t k, const char* why)
			{
				pass.left_bytes += bytes_from(k);
				ps5::log::info("UPD", "%s: %zu update(s), %s, left for the home screen: %s", id.c_str(), newer.size() - k, shelf::format_size(bytes_from(k)).c_str(), why);
			};

			if (at_start && bytes_from(0) > k_start_bytes)
			{
				leave(0, "too much right before a start");
				continue;
			}

			const std::string dir = ps5::paths::cache_dir() + "updates/" + id + "/";
			fs::create_path(dir);
			std::string reached;

			for (size_t k = 0; k < newer.size(); k++)
			{
				if (stop())
				{
					pass.stopped = true;
					break;
				}

				if (late())
				{
					leave(k, "the game has waited for a minute");
					break;
				}

				const ps5::updates::package& p = newer[k];
				const std::string path = dir + file_name_of(p.url);

				// PS5SX3 TB13: the gate (a big update waits for the PS5SX3 Helper) leaves this one and the rest for later, before the download.
				if (may_install && !may_install(p.size))
				{
					if (stop())
					{
						pass.stopped = true;
						break;
					}

					pass.pending += newer.size() - k;
					ps5::log::info("UPD", "%s %s and the rest: left for later (the PS5SX3 Helper does not answer)", id.c_str(), p.version.c_str());
					break;
				}

				package_progress progress;
				progress.active = true;
				progress.index = static_cast<int>(k + 1);
				progress.count = static_cast<int>(newer.size());
				progress.title = name;
				progress.detail = fmt::format("Update %s \xC2\xB7 %s \xC2\xB7 %s", tidy(p.version), id, shelf::format_size(p.size));
				progress.note = k_update_note;

				if (!already_downloaded(path, p))
				{
					progress.kicker = newer.size() > 1 ? fmt::format("DOWNLOADING UPDATE %zu OF %zu", k + 1, newer.size()) : "DOWNLOADING AN UPDATE";
					progress.status = "Downloading\xE2\x80\xA6";
					report(progress);
					ps5::log::stage("downloading %s %s (%s): %s", id.c_str(), p.version.c_str(), shelf::format_size(p.size).c_str(), p.url.c_str());

					u64 earlier = umax; // what an earlier try left of it: it did not come now
					const auto t0 = std::chrono::steady_clock::now();
					std::string error = "there is not enough free space";
					std::string room;
					fs::stat_t part{};
					const u64 here = fs::get_stat(path + ".part", part) ? std::min<u64>(part.size, p.size) : 0; // (an earlier try's: only the rest needs room)
					const bool fits = !ps5::install::no_room_for(dir, p.size - here, room); // (AI-assisted) else it came down again at every start, for nothing
					const bool ok = fits && ps5::updates::download(p, path, [&](u64 done, u64 total)
					{
						earlier = std::min(earlier, done);
						const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
						progress.permille = total ? static_cast<int>(done * 1000 / total) : 0;
						progress.status = fmt::format("%s of %s%s", shelf::format_size(done), shelf::format_size(total),
							secs > 1.0 ? fmt::format(" \xC2\xB7 %s/s", shelf::format_size(static_cast<u64>(static_cast<double>(done - earlier) / secs))) : std::string{});
						report(progress);
					}, [&]() { return stop() || late(); }, error);

					if (!ok)
					{
						if (stop())
						{
							pass.stopped = true;
							break;
						}

						if (late())
						{
							leave(k, "the game has waited for a minute");
							break;
						}

						pass.failed++;
						pass.no_room |= !fits;
						ps5::log::error("UPD", "%s %s did not download: %s%s%s", id.c_str(), p.version.c_str(), error.c_str(), fits ? "" : ": ", fits ? "" : room.c_str());

						if (told.insert("update-download|" + id + "|" + p.version + "|" + error).second)
						{
							failed.push_back(fmt::format("%s update %s did not download: %s", name, tidy(p.version), error));
						}

						break; // the later ones may need this one
					}

					const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
					ps5::log::info("UPD", "%s %s downloaded in %.1f s (%.2f MB/s) and checked (SHA-1 %s)", id.c_str(), p.version.c_str(), secs,
						secs > 0.0 ? static_cast<double>(p.size - std::min(earlier, p.size)) / 1e6 / secs : 0.0, p.sha1.c_str());
				}

				progress.kicker = newer.size() > 1 ? fmt::format("INSTALLING UPDATE %zu OF %zu", k + 1, newer.size()) : "INSTALLING AN UPDATE";
				progress.status.clear();
				progress.permille = 0;
				report(progress);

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

				// PS5SX3 TB15.3: its file list recorded first (and the game's own files it writes over kept), for Game version
				const game_files_change change;
				const version_note note = versions_before_update(id, path, versions_of(list));
				const ps5::pkg::result r = note.no_room ? no_room_for_update() : ps5::pkg::install(path, opt);
				versions_after_update(note, r.ok);

				if (!r.ok)
				{
					if (stop())
					{
						pass.stopped = true;
						break;
					}

					pass.failed++;
					pass.no_room |= r.no_room;

					if (told.insert("update-install|" + id + "|" + p.version + "|" + r.text).second)
					{
						failed.push_back(fmt::format("%s update %s did not install: %s", name, tidy(p.version), r.text));
					}

					break; // kept in the cache folder: tried again at the next start
				}

				fs::remove_file(path);

				// PS5SX3 TB15.3: "installed by an earlier run" for an update the list calls newer than what dev_hdd0 holds is not an update that came
				// in now: it is not said as one (TB15.2 said "Updated ARMORED CORE for Answer to 1.35" at every start while the game had the disc's
				// data; ps5_pkg.cpp installs such an update again now, so this is for what that check lets through).
				if (r.skipped)
				{
					ps5::log::warning("UPD", "%s %s: the package says it is installed already (%s), but dev_hdd0 holds %s: not counted as updated", id.c_str(),
						p.version.c_str(), r.text.c_str(), hdd.empty() ? "no PARAM.SFO of it" : ("version " + hdd).c_str());
					continue;
				}

				pass.installed++;
				pass.updated_ids.insert(id);
				reached = p.version;
			}

			if (!reached.empty())
			{
				pass.games++;
				updated.push_back(fmt::format("%s to %s", name, tidy(reached)));
			}

			if (pass.stopped)
			{
				break;
			}
		}

		report(package_progress{});

		std::string summary;
		const auto add = [&](const std::string& part)
		{
			summary = summary.empty() ? part : summary + "; " + part;
		};

		if (updated.size() == 1)
		{
			add("Updated " + updated.front());
		}
		else if (updated.size() > 1)
		{
			add(fmt::format("Updated %zu games: %s and %zu more", updated.size(), updated.front(), updated.size() - 1));
		}

		if (failed.size() == 1)
		{
			add(failed.front());
		}
		else if (failed.size() > 1)
		{
			add(fmt::format("%zu updates did not come in (logs/boot.log says why)", failed.size()));
		}

		if (pass.pending && told.insert(fmt::format("update-pending|%zu", pass.pending)).second)
		{
			// (fixed texts, so that the menu shows them in its language: the number is in the log)
			add(pass.pending == 1 ? "An update waits for the PS5SX3 Helper, which did not start: choose Scan for games to install it anyway (slowly)" :
				"Updates wait for the PS5SX3 Helper, which did not start: choose Scan for games to install them anyway (slowly)");
		}

		if (pass.left_bytes)
		{
			add("updates left for the home screen"); // (a start's: for the log)
		}

		// PS5SX3 TB15.3: the games kept at a chosen version, said (fixed texts: the menu shows them in its language).
		const bool pinned_said_below = summary.empty() && pass.checked && !pass.pending; // (said after the line of the check below)

		if (pinned_count && !pass.stopped && !pinned_said_below)
		{
			add(pass.checked == 0 ? (pinned_count == 1 ? "Checked for updates: the game is kept at the version chosen for it (Triangle > Game version)" :
				"Checked for updates: the games are kept at the versions chosen for them (Triangle > Game version)") :
				"Games kept at a chosen version were not updated (Triangle > Game version)");
		}

		// PS5SX3 TB18.1: and the games kept at the last version their frame-rate patch fits (asked about, so said below after a check that changed nothing)
		if (pass.fps_kept && !pass.stopped && !pinned_said_below)
		{
			add(k_fps_kept_some);
		}

		if (pass.stopped)
		{
			summary = fmt::format("Updating stopped%s", pass.installed ? fmt::format(" after %zu update(s)", pass.installed).c_str() : "");
		}
		else if (summary.empty() && pass.checked && !pass.pending)
		{
			// The owner (2026-10-04): "how do i know that theyre updating" (they chose "Note after every check"): a check that changed
			// nothing says so too, every time (a failure already said in this run is not repeated above, so its game is not
			// counted as up to date here). PS5SX3 TB18.1: a game the frame-rate patch's hold kept without an update is neither.
			const size_t looked = pass.checked - fps_kept_only;

			if (pass.unreachable)
			{
				summary = "Could not check for updates: Sony's update server could not be reached";
			}
			else if (looked == 0)
			{
				summary = fps_kept_only == 1 ? k_fps_kept_one : k_fps_kept_many;
			}
			else if (current_count == looked)
			{
				summary = current_count == 1 ? "Checked for updates: " + current_name + " is up to date" :
					current_count == 2 ? std::string("Checked for updates: both games are up to date") :
					fmt::format("Checked for updates: all %zu games are up to date", current_count);
			}
			else
			{
				summary = fmt::format("Checked for updates: %zu of %zu games are up to date (logs/boot.log says why not the others)", current_count, looked);
			}

			if (pass.fps_kept && looked && !pass.unreachable)
			{
				add(k_fps_kept_some);
			}

			if (pinned_count)
			{
				add("Games kept at a chosen version were not updated (Triangle > Game version)"); // (PS5SX3 TB15.3)
			}
		}

		pass.summary = summary;
		ps5::log::info("UPD", "updates: %zu title(s) asked, %zu kept at a chosen version, %zu kept for a frame-rate patch, %zu game(s) updated, %zu package(s) "
			"installed, %zu failed%s%s (%.1f s)%s%s", pass.checked, pinned_count, pass.fps_kept, pass.games, pass.installed, pass.failed,
			pass.unreachable ? ", the server unreachable" : "", pass.stopped ? ", stopped" : "", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
			summary.empty() ? "" : ": ", summary.c_str());
		return pass;
	}
}
