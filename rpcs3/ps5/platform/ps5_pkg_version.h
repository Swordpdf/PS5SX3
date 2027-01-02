// RPCS3-PS5 (PS5SX3 TB9): whether a package's versions let it go onto what dev_hdd0 holds (Crypto/unpkg.cpp, check_target_app_version).
//
// RPCS3's rules are made for a game's updates: an update that names a target app version goes only onto that version, and one without
// goes only onto a version not above its own. At a disc's first start the boot installs the disc's own packages as well (Emulator::Load:
// PS3_GAME/INSDIR, PS3_GAME/PKGDIR, PS3_EXTRA), and those rules refused them, so the game never started ("Game install failed", at every
// start). The session reports up to TB8 have nine discs that did so: Gran Turismo 5 in three regions (the update on the disc, 1.04, 2.01
// or 2.07, below the 2.00 to 2.17 the player had installed), five other discs with an update below the installed one, and Minecraft
// (BLES01976), whose PS3_EXTRA update 1.84 names 1.83 as the version it updates while nothing of the game was installed yet and the disc
// itself is 01.00. The desktop asks which of these packages to install and lets the player skip them all (upstream RPCS3 #13932, #18582);
// the title asks nothing. So a disc's own package goes in unless what is installed is already as new, and then it is left out without an
// error, the newer update staying in place (never taken back to the disc's older one). Updates installed any other way (the launcher's
// update pass, packages from folders, boot.txt) keep RPCS3's rules exactly: decide_version's answers for them are those of upstream's
// code, which the host test compares with a copy of it.
//
// Pure (no file is read here): unpkg.cpp reads the PARAM.SFO files and logs; ps5/launcher/ps5_launcher_packages.cpp reads what the TB18.1
// part below asks about (a disc's own packages, RPCS3's mark of its first start, the record of a wait); tools/ps5/tests/test-pkg-version-ps5.sh
// tests this file.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::pkg
{
	// What is known about a package and the game it would go onto.
	struct version_facts
	{
		// The package's PARAM.SFO, and its metadata's patch flag
		std::string category;
		std::string title_id;
		std::string app_ver;
		std::string target_app_ver;
		bool patch = false;

		// PS5SX3 (AI-assisted, 2026-12-31): its content type is 5 (a game's own program and data), not an update's 4. A disc made into packages
		// has such a one, in parts of 4 GB when it is big, for the game's data with its updates in it: GD and with the patch flag like an update,
		// and with the last update's PARAM.SFO, so it names the update before that as the version it goes onto (games_own_data below).
		bool game_exec = false;

		// dev_hdd0/game/<TITLE_ID>/PARAM.SFO, when it opened
		bool installed = false;
		std::string installed_title_id;
		std::string installed_app_ver;

		// One of the disc's own packages, installed at the disc's first start (disc_packages below), with the disc's PS3_GAME/PARAM.SFO
		bool from_disc = false;
		std::string disc_title_id;
		std::string disc_app_ver;

		// PS5SX3 TB19.9: when dev_hdd0/game/<TITLE_ID> has no PARAM.SFO, a game installed in a folder of another name whose PARAM.SFO is this
		// title's (other_folder_newer below): the folder's name, and its PARAM.SFO's CATEGORY and APP_VER
		std::string other_folder;
		std::string other_category;
		std::string other_app_ver;
	};

	// PS5SX3 TB19: why a package that is not a PS3 one is left alone, or empty when it installs. A header platform of the PS3
	// (PKGHeader::pkg_platform 0x01, Crypto/unpkg.h) installs.
	// PS5SX3 TB19.2: so does a PS1 Classic (content type 0x06, PKG_CONTENT_TYPE_PS1_EMU) on the PSP/Vita platform 0x02: the PS3 store's own
	// PS1 Classic packages are made that way (pkg_type 0x8000, DRM type 2, package type 0x20c: a tester's clean silenthill.pkg, Spyro's and
	// Crash Bandicoot's, all content type 0x06), RPCS3 installs them (unpkg.cpp takes both platforms) and they run; TB19 refused them as "the
	// PSP version of a PS1 Classic". A PSP game is content type 0x07 (PKG_CONTENT_TYPE_PC_ENGINE, "PSP & PCEngine"), a Vita one 0x15 and up:
	// those stay refused. `category` is the package's PARAM.SFO CATEGORY when it has one: "ME" is the PSP's own PS1 Classic (the PS3's is
	// "1P"), still the PSP version.
	inline std::string not_ps3_reason(std::uint32_t pkg_platform, std::uint32_t content_type, std::string_view category = {})
	{
		if (pkg_platform == 0x0001) // PKG_PLATFORM_TYPE_PS3
		{
			return {};
		}

		if (content_type == 0x06) // PKG_CONTENT_TYPE_PS1_EMU
		{
			if (pkg_platform == 0x0002 && category != "ME") // PKG_PLATFORM_TYPE_PSP_PSVITA
			{
				return {};
			}

			return "the PSP version of a PS1 Classic: the PS3 runs only the PS3 version of its package (one with USRDIR/ISO.BIN.EDAT)";
		}

		return "a PSP or PS Vita package, not a PS3 one";
	}

	// PS5SX3 TB19.2: a refusal an earlier build cached for a package of the PSP/Vita platform (ps5_launcher_packages.cpp keeps a line per file
	// until its size or time changes): true when it is one of not_ps3_reason's (TB18's line or TB19's PS1 Classic one), with `reason` set to
	// what this build says. An empty `reason` means the package installs now (a PS3 PS1 Classic): the launcher reads the file again.
	inline bool cached_platform_refusal(std::string_view error, std::uint32_t content_type, std::string_view category, std::string& reason)
	{
		if (error != "a PSP or PS Vita package, not a PS3 one" &&
			error != "the PSP version of a PS1 Classic: the PS3 runs only the PS3 version of its package (one with USRDIR/ISO.BIN.EDAT)")
		{
			return false;
		}

		reason = not_ps3_reason(0x0002, content_type, category);
		return true;
	}

	enum class version_verdict
	{
		install, // it goes in
		skip,    // a disc's own package, or a patch already in its game's folder (TB19.9), that stays out: not an error, nothing is written
		refuse,  // an error: the package does not go in
	};

	// Why, in the order decide_version looks.
	enum class version_rule
	{
		not_an_update,         // install: its CATEGORY is not GD
		no_title_id,           // install: it has no TITLE_ID
		unversioned,           // install: it has no APP_VER
		nothing_to_compare,    // install: nothing installed, and it names no target app version
		installed_other,       // install: the installed PARAM.SFO is another title's, or has no APP_VER
		installed_not_a_number, // refuse: the installed APP_VER is not a number
		dlc,                   // install: no target app version and not a patch (DLC goes in below the installed version too)
		app_ver_not_a_number,  // refuse: its APP_VER is not a number
		not_older,             // install: a patch at or above the installed version
		older,                 // refuse: a patch below the installed version
		target_not_a_number,   // refuse: its TARGET_APP_VER is not a number
		target_is_installed,   // install: its target app version is the installed one
		target_not_installed,  // refuse: its target app version is not the installed one
		needs_installed,       // refuse: it names a target app version, and nothing is installed to compare it with

		// A disc's own package, where the rules above would refuse it
		disc_target_is_disc,   // install: nothing installed, and its target app version is the disc's APP_VER
		disc_made_for_disc,    // install: nothing installed, the disc's own title: its target app version is not the disc's (Minecraft)
		disc_other_title,      // skip: nothing installed, and it is another title's update than the disc's
		disc_older,            // skip: a patch below the installed version (Gran Turismo 5's 1.04 below the installed 2.17)
		disc_newer,            // install: above the installed version, whose target app version is another one
		disc_not_newer,        // skip: at or below the installed version, whose target app version is another one

		// PS5SX3 TB19.9: a patch whose title is installed in a folder of another name (version_facts::other_folder)
		other_folder_newer,     // install, into that folder: above that game's version, whatever its target app version names
		other_folder_not_newer, // skip: that game is at the patch's version or above (it went in there before)

		// PS5SX3 (AI-assisted, 2026-12-31): a game's own data (version_facts::game_exec), whose target app version is not the installed one
		games_own_data,         // install: nothing above its own version is installed (the set's other parts, or the official updates, are at it)
	};

	struct version_decision
	{
		version_verdict verdict = version_verdict::install;
		version_rule rule = version_rule::not_an_update;
		bool unversioned_target = false; // it names a target app version but has no APP_VER (upstream logs that as fatal, and installs)
		std::string folder{};            // PS5SX3 TB19.9: the folder of dev_hdd0/game it goes into when not its own (other_folder_newer)
	};

	// A version as RPCS3 reads one (std::strtod, all of the text: "01.83" is 1.83). Empty text is not a version.
	inline bool version_number(const std::string& text, double& value)
	{
		char* end = nullptr;
		value = std::strtod(text.c_str(), &end);
		return !text.empty() && end == text.c_str() + text.size();
	}

	inline version_decision decide_version(const version_facts& f)
	{
		using enum version_verdict;
		using enum version_rule;

		if (f.category != "GD")
		{
			return {install, not_an_update};
		}

		if (f.title_id.empty())
		{
			return {install, no_title_id};
		}

		if (f.app_ver.empty())
		{
			return {install, unversioned, !f.target_app_ver.empty()};
		}

		if (!f.installed)
		{
			// PS5SX3 TB19.9: a disc game made into packages under an ID of its own is installed in a folder of that name with the disc's TITLE_ID
			// in its HG PARAM.SFO, while its patches name the disc's folder, which is never made. God of War: Ascension's [GO] set: Part1-9 put
			// BCES01741 into NPEA01741 without USRDIR/GOWA.SELF, which only Part10 has (the 1.12 update, for BCES01741, made for 01.11): the
			// patch was refused for want of 01.11 and the game ended at its first frames (sceNpDrmProcessExitSpawn2: CELL_ENOENT). Such a patch
			// goes into the game's folder when it is newer than the game there, whatever its target app version names (that game is what it is
			// for: the set brings its updates with it), and stays out without an error once the game there is at its version (the next starts).
			// Versions that are not numbers keep the rules below.
			double version = 0, held = 0;

			if (f.patch && !f.from_disc && !f.other_folder.empty() && f.other_category == "HG" && version_number(f.app_ver, version) &&
				version_number(f.other_app_ver, held))
			{
				// (the second part of a game's own data finds its game at the version the first one gave it)
				return version > held || (f.game_exec && version == held) ? version_decision{install, other_folder_newer, false, f.other_folder} :
					version_decision{skip, other_folder_not_newer};
			}

			if (f.target_app_ver.empty())
			{
				return {install, nothing_to_compare};
			}

			if (f.from_disc)
			{
				// For the disc's own title, the disc is what the update goes onto: it carries the update for itself, and nothing installed can
				// be taken back. Another title's update with nothing of that title installed has nothing to go onto.
				if (f.title_id != f.disc_title_id)
				{
					return {skip, disc_other_title};
				}

				double target = 0, disc = 0;
				const bool same = version_number(f.target_app_ver, target) && version_number(f.disc_app_ver, disc) && target == disc;
				return {install, same ? disc_target_is_disc : disc_made_for_disc};
			}

			if (f.game_exec)
			{
				return {install, games_own_data};
			}

			return {refuse, needs_installed};
		}

		if (f.installed_title_id != f.title_id || f.installed_app_ver.empty())
		{
			return {install, installed_other};
		}

		double installed = 0;

		if (!version_number(f.installed_app_ver, installed))
		{
			return {refuse, installed_not_a_number};
		}

		if (f.target_app_ver.empty())
		{
			if (!f.patch)
			{
				return {install, dlc};
			}

			double version = 0;

			if (!version_number(f.app_ver, version))
			{
				return {refuse, app_ver_not_a_number};
			}

			if (version >= installed)
			{
				return {install, not_older};
			}

			// The installed update is newer than the disc's: installing the disc's would take the game back to it
			return f.from_disc ? version_decision{skip, disc_older} : version_decision{refuse, older};
		}

		double target = 0;

		if (!version_number(f.target_app_ver, target))
		{
			return {refuse, target_not_a_number};
		}

		if (target == installed)
		{
			return {install, target_is_installed};
		}

		if (f.from_disc)
		{
			// The disc's own update goes onto the disc's game as it is (above), so it does not need the versions between the installed one and
			// its target; one the installed game is already at or past stays out
			double version = 0;

			if (!version_number(f.app_ver, version))
			{
				return {refuse, app_ver_not_a_number};
			}

			return version > installed ? version_decision{install, disc_newer} : version_decision{skip, disc_not_newer};
		}

		if (f.game_exec)
		{
			// Modern Warfare 3 (BLUS30838) in four packages: an 18 MB starter and the game itself, 10.5 GB in three parts at 01.24 "for 01.23". All
			// three were refused, with nothing installed and with the official 01.24 there too, and the game crashed on its first missing file.
			double version = 0;

			if (!version_number(f.app_ver, version))
			{
				return {refuse, app_ver_not_a_number};
			}

			return version >= installed ? version_decision{install, games_own_data} : version_decision{refuse, older};
		}

		return {refuse, target_not_installed};
	}

	// PS5SX3 TB15.3: whether an update a marker says was installed (config/packages/<content ID>-<version>.installed) is still what its folder in
	// dev_hdd0 holds. The marker counted as "installed" while the folder was there at all, so an update whose folder had been emptied and made
	// again was never put back: ARMORED CORE for Answer (BLUS30187, a disc game), whose 1.35 update is game data only (PARAM.SFO, ICON0.PNG,
	// PS3LOGO.DAT and USRDIR/regulation.bin, no EBOOT.BIN). Its dev_hdd0/game/BLUS30187/ went away twice between two starts; at the next start
	// the game's own GameDataInstaller made the folder again with the disc's regulation.bin (158 KB; the 1.35 one is 240 KB) and no 1.35
	// PARAM.SFO, and from then on the launcher's update pass said "at 1.00 ... 1 newer", the install said "installed by an earlier run: nothing
	// to do", and the pass still said "Updated ARMORED CORE for Answer to 1.35" at every start, with the game on the disc's regulation.
	//
	// An update's own PARAM.SFO goes into its folder, so after the install the folder's PARAM.SFO is its title's, at its version or above (a later
	// update). A folder without one, with another title's, or below the update's version no longer holds it. Versions that are not numbers say
	// nothing (still installed: never a package installed again at every start on a word that cannot be read).
	enum class update_presence
	{
		there,       // the folder's PARAM.SFO is the update's title at its version or above
		no_sfo,      // the folder has no PARAM.SFO
		other_title, // the folder's PARAM.SFO is another title's
		older,       // the folder's PARAM.SFO is below the update's version
	};

	inline update_presence installed_update_presence(const std::string& title_id, const std::string& version, bool sfo_there,
		const std::string& installed_title_id, const std::string& installed_version)
	{
		if (!sfo_there)
		{
			return update_presence::no_sfo;
		}

		if (!title_id.empty() && !installed_title_id.empty() && installed_title_id != title_id)
		{
			return update_presence::other_title;
		}

		double mine = 0, held = 0;

		if (!version_number(version, mine) || !version_number(installed_version, held))
		{
			return update_presence::there;
		}

		return held < mine ? update_presence::older : update_presence::there;
	}

	// PS5SX3 (AI-assisted, 2026-12-31): the update of a downloaded (PSN) game. Its package is HG and GameExec (content type 5) like the game's own,
	// so its kind is "Game" (ps5_pkg.cpp, kind_of); the patch flag and a version above 1.00 tell it. The 119 such packages (59 titles) in 169
	// reports of 1.0 are updates by their sizes and their games' own packages; the whole games repacked with the flag there are at 1.00
	// (TMNT, NPUB30107; PROTOTYPE 2, NPUB30801).
	inline bool psn_game_update(std::uint32_t content_type, std::string_view category, bool patch, const std::string& version)
	{
		double number = 0;
		return content_type == 0x05 && category == "HG" && patch && version_number(version, number) && number > 1.0;
	}

	// Whether a downloaded game's own package (`id` at `version`), installed just now, went in over what a marker stands for: a newer version of the
	// same title, its update. The folder holds the older files then, while the marker went on saying that the update is installed: it never came
	// back, and the launcher fetched it again at every start for nothing (1.0: Grand Theft Auto IV, NPUB30702). (AI-assisted)
	inline bool went_over_update(const std::string& id, const std::string& version, const std::string& marker_id, const std::string& marker_version)
	{
		double mine = 0, theirs = 0;
		return !id.empty() && id == marker_id && version_number(version, mine) && version_number(marker_version, theirs) && theirs > mine;
	}

	// PS5SX3 TB18: the order the launcher's pass installs the packages it found in (ps5/launcher/ps5_launcher_packages.cpp): by title, then
	// by kind (a licence, a game before its updates, the updates, then the DLC), the updates oldest first (an update may need the one before
	// it installed), and of two updates at one version the bigger first. The name decided that last step until TB17, and a re-signed copy of an
	// update sorts before the update it was made from: Gran Turismo 5 (BCES00569), whose folder held EP9001-BCES00569_00-...-A0209-V0100-PE-
	// FIXED.pkg (9 MB: PARAM.SFO, ICON0.PNG, PS3LOGO.DAT and USRDIR/EBOOT.BIN, re-signed for an older firmware; '-' sorts before '.') next to
	// EP9001-BCES00569_00-...-A0209-V0100-PE.pkg (101 MB, 644 files). The copy went in first and made the game 2.09, the update was then refused
	// as needing 2.08, and the game, without the update's files, ended at its first frame (an access violation reading 0x4 in the main thread,
	// right after a file under USRDIR/PDIPFS that every other console has was not found), then 2.10 to 2.17 went in on top. The bigger one
	// carries the update's files; the copy, now refused in its turn, holds nothing RPCS3 needs. Games and DLC keep the order of their names
	// (a game sold in two packages, Part1 and Part2, at one version).
	struct install_order
	{
		std::string title_id;
		int rank = 0;                  // the kind's place (ps5_launcher_packages.cpp, rank_of)
		bool update = false;           // an update: of two at one version, the bigger goes first
		std::string version;           // APP_VER, or VERSION when it has none
		std::uint64_t bytes = 0;       // the header's data size
		std::string path;
	};

	inline bool installs_before(const install_order& a, const install_order& b)
	{
		if (a.title_id != b.title_id)
		{
			return a.title_id < b.title_id;
		}

		if (a.rank != b.rank)
		{
			return a.rank < b.rank;
		}

		const double va = std::strtod(a.version.c_str(), nullptr);
		const double vb = std::strtod(b.version.c_str(), nullptr);

		if (va != vb)
		{
			return va < vb;
		}

		if (a.update && b.update && a.bytes != b.bytes)
		{
			return a.bytes > b.bytes;
		}

		return a.path < b.path;
	}

	// PS5SX3 TB18.1: a disc's own data before the updates and DLC found in folders (the owner's choice). A disc may carry packages its first
	// start installs (Emulator::Load: PS3_GAME/INSDIR, PS3_GAME/PKGDIR, PS3_EXTRA; disc_data_package says which), and RPCS3 marks that they
	// went in with a file of the title in dev_hdd0/game/<full-width $>locks/ (<ID>_v<the disc's APP_VER>; .locks/<ID> from older builds), after
	// which it never installs them again. Gran Turismo 5 (BCES00569) carries its update 2.07 so (PS3_GAME/INSDIR/DATA000.PKG, about 2.9 GB: the
	// game's data up to 2.07), and the updates after it only add to that. The launcher's pass installed the 2.08 and 2.09 a tester kept in a
	// "Pathes" folder next to the disc in rpcs3/games before the disc's first start (a DLC kept next to them went in first, and its PARAM.SFO
	// without APP_VER let the updates go onto it), so that start left the disc's 2.07 out as older ("version 02.09 is installed, which is as
	// new or newer", disc_older above), the files only it holds were missing, and the game ended right after its first frame (an access
	// violation reading 0x4).
	//
	// So the updates and DLC the pass finds for a title wait while a disc of the title in the library carries such packages and no mark of the
	// title is there (of any version: a disc of the title that was started counts). The pass after the first start installs them in their order,
	// onto the disc's data. A title without such a disc does not wait (the pass as before, and as upstream). The launcher's update pass
	// (ps5_launcher_updates.cpp) waits for the mark already, for every disc game.
	//
	// A wait that began goes on while the disc is not seen (its drive not connected at that look, the game deleted on the shelf): it ends with
	// the mark (RPCS3 writes one at the first start of any disc of the title, data or not), or as below. The wait's record is
	// config/packages/<ID>.updates-held (hold_record).
	//
	// Should the mark never come (a start whose install cannot write it, the title booted from a copy that is not its disc), the wait ends after
	// k_disc_data_starts starts of the title that booted since it began (RPCS3 installs the disc's packages and writes the mark before a game
	// boots), and the log says so. A start that did not boot does not count: the disc's own install cut short (2.9 GB take minutes) is what stops
	// such a start, and the updates going in then would bring the problem back.

	// Where Emulator::Load looks for a disc's own packages, under the disc's root (/dev_bdvd).
	enum class disc_data_dir
	{
		insdir, // PS3_GAME/INSDIR: its files whose names end in ".PKG"
		pkgdir, // PS3_GAME/PKGDIR: the INSTALL.PKG of each of its folders whose name starts with "PKG"
		extra,  // PS3_EXTRA: the DATA000.PKG of each of its folders whose name starts with 'D'
	};

	inline constexpr disc_data_dir k_disc_data_dirs[] = {disc_data_dir::insdir, disc_data_dir::pkgdir, disc_data_dir::extra};

	// The folder under the disc's root, with no '/' at either end.
	inline const char* disc_data_folder(disc_data_dir dir)
	{
		switch (dir)
		{
		case disc_data_dir::insdir: return "PS3_GAME/INSDIR";
		case disc_data_dir::pkgdir: return "PS3_GAME/PKGDIR";
		case disc_data_dir::extra: return "PS3_EXTRA";
		}

		return "";
	}

	// What an entry of that folder gives, as Emulator::Load takes it (names exactly, capitals included): the package's path under the folder
	// ("DATA000.PKG", "PKG001/INSTALL.PKG", "D000/DATA000.PKG"), or empty. An INSDIR file is the package itself; a folder's counts only when that
	// file is in it (Emulator::Load asks fs::is_file), which the caller checks.
	inline std::string disc_data_package(disc_data_dir dir, std::string_view name, bool directory)
	{
		switch (dir)
		{
		case disc_data_dir::insdir:
			return !directory && name.ends_with(".PKG") ? std::string(name) : std::string();
		case disc_data_dir::pkgdir:
			return directory && name.starts_with("PKG") ? std::string(name) + "/INSTALL.PKG" : std::string();
		case disc_data_dir::extra:
			return directory && name.starts_with('D') ? std::string(name) + "/DATA000.PKG" : std::string();
		}

		return {};
	}

	// PS5SX3 (AI-assisted, 2026-12-31): the packages Emulator::Load found in those folders (`folders`, in its order, "" for one that is not there),
	// each folder's by name, as a disc and its image list them. A copied folder lists its files as the drive holds them, and the Killzone Trilogy
	// disc (BCUS98116) needs the order: INSDIR/DATA000.PKG is Killzone 2's update 1.28 with its data, DATA001.PKG the small 1.29 made for it. On
	// one of the four consoles with such a copy whose log shows it the 1.29 went in first, the 1.28 was then left out as older (disc_not_newer), and
	// the game crashed at every start for want of its data, for good: RPCS3's mark of the first start was there.
	inline void sort_disc_packages(std::vector<std::string>& packages, const std::vector<std::string>& folders)
	{
		auto first = packages.begin();

		for (const std::string& folder : folders)
		{
			const auto last = std::find_if(first, packages.end(), [&](const std::string& path) { return folder.empty() || !path.starts_with(folder); });
			std::sort(first, last);
			first = last;
		}
	}

	// Whether a name in dev_hdd0/game/<full-width $>locks/ is RPCS3's mark of a first start of the title's disc: "<ID>_v<APP_VER>" (any version,
	// an empty one too: RPCS3 writes the disc's APP_VER as it is), or the bare ID (.locks/<ID> of older builds).
	inline bool names_title_lock(std::string_view name, std::string_view title_id)
	{
		if (title_id.empty() || !name.starts_with(title_id))
		{
			return false;
		}

		const std::string_view rest = name.substr(title_id.size());
		return rest.empty() || rest.starts_with("_v");
	}

	// The disc's APP_VER in such a name: "01.00" for "BLES01402_v01.00". Empty for a name that is not a mark of the title, the bare ID, or a disc
	// without an APP_VER. (AI-assisted)
	inline std::string_view title_lock_version(std::string_view name, std::string_view title_id)
	{
		const std::size_t at = title_id.size() + 2; // (behind the ID and "_v")
		return names_title_lock(name, title_id) && name.size() > at ? name.substr(at) : std::string_view();
	}

	// The kinds of package (ps5::pkg::info::kind) that wait: what goes into the title's folder of dev_hdd0 after its disc's own data.
	inline bool waits_for_disc_data(std::string_view kind)
	{
		return kind == "Update" || kind == "DLC";
	}

	// Starts of the title that booted without the mark coming, after which the wait ends.
	inline constexpr unsigned k_disc_data_starts = 3;

	struct disc_data_facts
	{
		bool disc_data = false; // a disc of the title in the library carries packages its first start installs, or the title's wait began
		bool marked = false;    // RPCS3's mark of a first start of a disc of the title is there
		unsigned starts = 0;    // starts of the title that booted since the wait began (its record)
		bool released = false;  // the wait ended before without the mark (its record)
	};

	enum class disc_data_verdict
	{
		go,      // nothing waits: no such disc, its data is in, or the wait ended before
		wait,    // the title's updates and DLC wait for its disc's first start
		release, // the wait ends now without the mark (k_disc_data_starts starts that booted): they go in, and it is said
	};

	inline disc_data_verdict decide_disc_data(const disc_data_facts& f)
	{
		if (!f.disc_data || f.marked || f.released)
		{
			return disc_data_verdict::go;
		}

		return f.starts >= k_disc_data_starts ? disc_data_verdict::release : disc_data_verdict::wait;
	}

	// The record of a wait (config/packages/<ID>.updates-held): "title=", "since=" (unix seconds), "starts=" (that booted since), "released="
	// (1: the wait ended without the mark), "disc=" (the disc's package and the disc, as seen when the wait began: for the log) lines. Unknown
	// lines are left out; a line break may be "\r\n"; a number that does not read is 0.
	struct hold_record
	{
		std::string title_id;
		std::int64_t since = 0;
		unsigned starts = 0;
		bool released = false;
		std::string disc;
	};

	inline hold_record parse_hold_record(std::string_view text)
	{
		hold_record r;

		while (!text.empty())
		{
			const size_t end = text.find('\n');
			std::string_view line = text.substr(0, end);
			text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);

			if (line.ends_with('\r'))
			{
				line.remove_suffix(1);
			}

			const size_t eq = line.find('=');

			if (eq == std::string_view::npos)
			{
				continue;
			}

			const std::string_view key = line.substr(0, eq);
			const std::string value(line.substr(eq + 1));
			char* stop = nullptr;

			if (key == "title")
			{
				r.title_id = value;
			}
			else if (key == "since")
			{
				const long long v = std::strtoll(value.c_str(), &stop, 10);
				r.since = !value.empty() && *stop == '\0' ? v : 0;
			}
			else if (key == "starts")
			{
				const unsigned long v = std::strtoul(value.c_str(), &stop, 10);
				r.starts = !value.empty() && value[0] != '-' && *stop == '\0' && v <= 1000000 ? static_cast<unsigned>(v) : 0;
			}
			else if (key == "released")
			{
				r.released = value == "1";
			}
			else if (key == "disc")
			{
				r.disc = value;
			}
		}

		return r;
	}

	inline std::string format_hold_record(const hold_record& r)
	{
		std::string disc = r.disc;
		std::replace(disc.begin(), disc.end(), '\n', ' ');
		std::replace(disc.begin(), disc.end(), '\r', ' ');
		return "title=" + r.title_id + "\nsince=" + std::to_string(r.since) + "\nstarts=" + std::to_string(r.starts) + "\nreleased=" +
			(r.released ? "1" : "0") + "\ndisc=" + disc + "\n";
	}

	// After a start of the title while its updates wait: one more that booted without the mark (none for a start that did not boot, a mark that
	// is there now, or a wait that ended). True when the record changed.
	inline bool count_disc_data_start(hold_record& r, bool booted, bool marked)
	{
		if (r.released || !booted || marked)
		{
			return false;
		}

		r.starts++;
		return true;
	}

	// While one lives, the packages it names are a disc's own, which the boot installs at the disc's first start (Emulator::Load), with the
	// disc's TITLE_ID and APP_VER: check_target_app_version judges them as such. The install runs on other threads than the boot (the main
	// thread's callback, the installer's worker), hence the lock. One disc boot installs at a time.
	class disc_packages
	{
	public:
		disc_packages(const std::vector<std::string>& paths, std::string_view title_id, std::string_view app_ver)
		{
			state& s = shared();
			std::lock_guard lock(s.mutex);
			s.paths = paths;
			s.title_id = title_id;
			s.app_ver = app_ver;
		}

		~disc_packages()
		{
			state& s = shared();
			std::lock_guard lock(s.mutex);
			s.paths.clear();
			s.title_id.clear();
			s.app_ver.clear();
		}

		disc_packages(const disc_packages&) = delete;
		disc_packages& operator=(const disc_packages&) = delete;

		// Whether the package at path is one of them (the path the boot named it by); if it is, facts gets the disc's title and version.
		static bool find(const std::string& path, version_facts& facts)
		{
			state& s = shared();
			std::lock_guard lock(s.mutex);

			if (std::find(s.paths.begin(), s.paths.end(), path) == s.paths.end())
			{
				return false;
			}

			facts.from_disc = true;
			facts.disc_title_id = s.title_id;
			facts.disc_app_ver = s.app_ver;
			return true;
		}

	private:
		struct state
		{
			std::mutex mutex;
			std::vector<std::string> paths;
			std::string title_id;
			std::string app_ver;
		};

		static state& shared()
		{
			static state s;
			return s;
		}
	};
}
