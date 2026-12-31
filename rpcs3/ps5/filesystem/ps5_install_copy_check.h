// RPCS3-PS5 (PS5SX3 TB16.5): the copies of a disc's files that Fallout: New Vegas installs in its game data, checked before it boots.
//
// At its first start Fallout: New Vegas copies its disc's PS3_GAME/USRDIR/DATA (about 6 GB: the BSA archives, the ESM masters, music, the
// intro video) to /dev_hdd0/game/<title>/USRDIR/DATA under a progress bar, and from then on reads those copies. A file it finishes gets
// the disc file's time (cellFsUtime after the close); at every start it looks at the copies one by one and copies only the files that
// are not there. A copy cut short is never noticed: the game reads the short BSA and ends on a null pointer before the company logos,
// every start ("[0x001311d4] reading 0x8" on BLUS30888, "[0x002a9af8] reading 0x0" on BLES01476, "[0x002bfaa0] reading 0x28" with a
// 0-byte FINAL_MASTER_XML.DAT on TB8).
//
// On the PS5 the copy took 45 minutes and more while the title's own writes ran at about 2 MB/s (no frame meanwhile: the TB13 hangs of
// group H-TITLE-WRITES), and testers stopped it. Every crashing report's game data has short copies (FALLOUT - MESHES.BSA 211.6 MB of
// 676 MB; TEXTURES.BSA 158.7 MB of 1.117 GB, TEXTURES2, MESHES), always a multiple of 64 KiB and with a time other than the disc
// file's; the runs that work have every copy at its disc file's size (TB8, 3124 s).
//
// So before the game boots, a copy in its game data that is shorter than the disc's file of the same path is removed: the game copies
// that file again at this start (its per-file check sees it missing), and nothing else changes. Only the titles below (Fallout 3's
// FileCaching keeps partial copies on purpose), only regular files, only shorter than the disc's (never a file the disc does not have).
//
// The walk is given its file system as three calls, so the host test runs it on real folders (tools/ps5/tests/test-install-copy-ps5.sh).
//
// PS5SX3 TB18.1: Juiced 2: Hot Import Nights's cache of its disc's files, checked the same way (check_cache below).
// PS5SX3 after 1.0: Driver: San Francisco's install, whose SDATA files 1.0 copied damaged (check_sdata below, AI-assisted).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::installcopy
{
	// The disc titles of Fallout: New Vegas (the Ultimate Edition's among them).
	inline constexpr std::array<std::string_view, 14> c_titles{
		"BLUS30500", "BLUS30626", "BLUS30627", "BLUS30888", "BLES00901", "BLES00902", "BLES00903",
		"BLES00904", "BLES00905", "BLES01057", "BLES01475", "BLES01476", "BLES01478", "BLJM60282"};

	inline bool applies(std::string_view title_id)
	{
		return std::find(c_titles.begin(), c_titles.end(), title_id) != c_titles.end();
	}

	// The folder under the disc's PS3_GAME and under the game data's folder that the game copies.
	inline constexpr std::string_view c_folder = "USRDIR/DATA";

	// One entry of a folder as the walk sees it.
	struct entry
	{
		std::string name;
		bool is_dir = false;
		std::uint64_t size = 0;
	};

	// What the walk found and did.
	struct result
	{
		std::uint64_t files = 0;   // copies looked at
		std::uint64_t short_ = 0;  // shorter than the disc's file
		std::uint64_t removed = 0; // of those, removed
		std::uint64_t failed = 0;  // of those, not removed (the remover said no)
		std::vector<std::string> paths; // the short ones: "<relative path> <copy size>/<disc size>" (at most c_max_named)
	};

	inline constexpr std::size_t c_max_named = 16;
	inline constexpr int c_max_depth = 8;

	inline std::string join(std::string_view dir, std::string_view name)
	{
		std::string out(dir);

		if (!out.empty() && out.back() != '/')
		{
			out.push_back('/');
		}

		out += name;
		return out;
	}

	// Walks `copy_dir` (the game data's USRDIR/DATA) against `disc_dir` (the disc's PS3_GAME/USRDIR/DATA).
	//   list(dir) -> std::vector<entry>          the folder's entries without "." and ".." (empty when it cannot be read)
	//   disc_size(path) -> std::optional<u64>    a regular file's size, nothing when there is no such regular file
	//   remove(path) -> bool                     removes a file
	template <typename List, typename DiscSize, typename Remove>
	result check(const std::string& copy_dir, const std::string& disc_dir, List&& list, DiscSize&& disc_size, Remove&& remove)
	{
		result r;

		auto walk = [&](auto&& self, const std::string& copy, const std::string& disc, const std::string& rel, int depth) -> void
		{
			if (depth > c_max_depth)
			{
				return;
			}

			std::vector<entry> entries = list(copy);
			std::sort(entries.begin(), entries.end(), [](const entry& a, const entry& b) { return a.name < b.name; });

			for (const entry& e : entries)
			{
				if (e.name.empty() || e.name == "." || e.name == "..")
				{
					continue;
				}

				const std::string copy_path = join(copy, e.name);
				const std::string disc_path = join(disc, e.name);
				const std::string rel_path = rel.empty() ? e.name : join(rel, e.name);

				if (e.is_dir)
				{
					self(self, copy_path, disc_path, rel_path, depth + 1);
					continue;
				}

				r.files++;
				const std::optional<std::uint64_t> want = disc_size(disc_path);

				if (!want || e.size >= *want)
				{
					continue;
				}

				r.short_++;

				if (r.paths.size() < c_max_named)
				{
					r.paths.push_back(rel_path + " " + std::to_string(e.size) + "/" + std::to_string(*want));
				}

				if (remove(copy_path))
				{
					r.removed++;
				}
				else
				{
					r.failed++;
				}
			}
		};

		walk(walk, copy_dir, disc_dir, std::string(), 0);
		return r;
	}

	// PS5SX3 TB18.1: Juiced 2: Hot Import Nights's HDD cache, checked before it boots.
	//
	// While it plays, the game copies files of its disc's PS3_GAME/USRDIR to /dev_hdd0/game/<title>/USRDIR (its threads PS3:BackGroundCopy
	// and PS3:GameDataPreCache, 398 copies in the 13 session reports of TB3 to TB18): the archives at USRDIR's top (ui_loader.jfs,
	// cardecals.jfs, ...) and what it copies into carocclusion/, cars/, skinned/ and tracks/ (with tracks/<track>/). An archive is a pair,
	// <name>.jfshdr and <name>.jfs, copied one right after the other (all 147 pairs whose two copies are in the reports). A copy is opened
	// O_RDWR|O_CREAT|O_TRUNC, chmodded to 0200, written and chmodded to 0600; the loader reads the HDD's file when it opens and the disc's when it does not, and a file the
	// cache lacks is copied again. Until TB18 RPCS3 kept no mode (sys_fs.cpp's lv2_fs_marked_modes since), so a copy cut short by a crash
	// or a quit stayed there looking whole, and the game stops on its own PPU trap (0x1ce4c) whenever it loads it: cars/rx8.jfs at 0x2f0000
	// of the disc's 0x46b43b bytes in the TB17.1 and TB18 reports (two consoles; every other copy in them with a disc size known from the
	// reports has it), read at 0x300000 and 0x2f0000 while its copy was being written in the TB6 and TB13.1 ones. TB18's marks hold only for
	// the copies cut short from TB18 on.
	//
	// So before the game boots, a copy shorter than the disc's file of the same path is removed, and with it the other file of its pair
	// when that one is at its disc file's size: the game copies both again, from the disc, as it copies any it does not find. Only those
	// folders and the top's archives (not version_info.txt, which the game writes itself, nor audio/ or movies/, where it copied nothing in
	// the reports); never a file the disc does not have, nor one at the disc's size or longer. The game has no update (Sony's list is empty
	// for both titles), so nothing else puts files there.

	// The disc titles of Juiced 2: Hot Import Nights.
	inline constexpr std::array<std::string_view, 2> c_cache_titles{"BLES00143", "BLUS30084"};

	inline bool cache_applies(std::string_view title_id)
	{
		return std::find(c_cache_titles.begin(), c_cache_titles.end(), title_id) != c_cache_titles.end();
	}

	// The folders of USRDIR that the copy fills, each with its subfolders.
	inline constexpr std::array<std::string_view, 4> c_cache_folders{"carocclusion", "cars", "skinned", "tracks"};

	// An archive and its header.
	inline constexpr std::string_view c_archive = ".jfs";
	inline constexpr std::string_view c_archive_header = ".jfshdr";

	// The other file of an archive's pair ("rx8.jfs" and "rx8.jfshdr"), empty for any other name.
	inline std::string pair_name(std::string_view name)
	{
		auto stem = [&](std::string_view suffix)
		{
			return name.size() > suffix.size() && name.ends_with(suffix) ? name.substr(0, name.size() - suffix.size()) : std::string_view();
		};

		if (const std::string_view s = stem(c_archive_header); !s.empty())
		{
			return std::string(s) + std::string(c_archive);
		}

		if (const std::string_view s = stem(c_archive); !s.empty())
		{
			return std::string(s) + std::string(c_archive_header);
		}

		return {};
	}

	// A file the check removes, as the remover is told.
	struct cache_removal
	{
		std::string path;            // relative to USRDIR: "cars/rx8.jfs"
		std::uint64_t size = 0;      // the copy's
		std::uint64_t disc_size = 0; // the disc file's
		std::string pair_of;         // the other file of a short copy's pair: that copy's path (empty for a short copy)
	};

	// What the check found and did.
	struct cache_result
	{
		std::uint64_t files = 0;   // copies looked at
		std::uint64_t short_ = 0;  // shorter than the disc's file
		std::uint64_t removed = 0; // files removed: short copies and the other files of their pairs
		std::uint64_t pairs = 0;   // of those, the other files of pairs (each at its disc file's size)
		std::uint64_t failed = 0;  // files the remover did not remove (a short copy's pair then stays as well)
	};

	// Checks `copy_usrdir` (the game data's USRDIR) against `disc_usrdir` (the disc's PS3_GAME/USRDIR).
	//   list(dir) -> std::vector<entry>               the folder's entries without "." and ".." (empty when it cannot be read)
	//   disc_size(path) -> std::optional<u64>         a regular file's size, nothing when there is no such regular file
	//   remove(path, const cache_removal&) -> bool    removes a file (and logs it), true when it is gone
	template <typename List, typename DiscSize, typename Remove>
	cache_result check_cache(const std::string& copy_usrdir, const std::string& disc_usrdir, List&& list, DiscSize&& disc_size, Remove&& remove)
	{
		cache_result r;

		// `top`: USRDIR itself, where only the archives and the copy's folders count
		auto walk = [&](auto&& self, const std::string& copy, const std::string& disc, const std::string& rel, bool top, int depth) -> void
		{
			if (depth > c_max_depth)
			{
				return;
			}

			std::vector<entry> entries = list(copy);
			std::sort(entries.begin(), entries.end(), [](const entry& a, const entry& b) { return a.name < b.name; });

			// Removed in this folder, as the other file of a pair
			std::vector<std::string> gone;

			for (const entry& e : entries)
			{
				if (e.name.empty() || e.name == "." || e.name == "..")
				{
					continue;
				}

				const std::string rel_path = rel.empty() ? e.name : join(rel, e.name);

				if (e.is_dir)
				{
					if (!top || std::find(c_cache_folders.begin(), c_cache_folders.end(), e.name) != c_cache_folders.end())
					{
						self(self, join(copy, e.name), join(disc, e.name), rel_path, false, depth + 1);
					}

					continue;
				}

				const std::string other = pair_name(e.name);

				if (top && other.empty())
				{
					continue;
				}

				r.files++;

				if (std::find(gone.begin(), gone.end(), e.name) != gone.end())
				{
					continue;
				}

				const std::optional<std::uint64_t> want = disc_size(join(disc, e.name));

				if (!want || e.size >= *want)
				{
					continue;
				}

				r.short_++;

				if (!remove(join(copy, e.name), cache_removal{rel_path, e.size, *want, {}}))
				{
					r.failed++;
					continue;
				}

				r.removed++;

				if (other.empty())
				{
					continue;
				}

				// The other file of its pair: removed only when it is at its disc file's size (one shorter is a short copy of its own, which
				// this loop removes when it comes to it or did; one longer or one the disc does not have stays)
				const auto mate = std::find_if(entries.begin(), entries.end(), [&](const entry& x) { return x.name == other; });

				if (mate == entries.end() || mate->is_dir)
				{
					continue;
				}

				const std::optional<std::uint64_t> mate_want = disc_size(join(disc, other));

				if (!mate_want || mate->size != *mate_want)
				{
					continue;
				}

				if (remove(join(copy, other), cache_removal{rel.empty() ? other : join(rel, other), mate->size, *mate_want, rel_path}))
				{
					r.removed++;
					r.pairs++;
					gone.push_back(other);
				}
				else
				{
					r.failed++;
				}
			}
		};

		walk(walk, copy_usrdir, disc_usrdir, std::string(), true, 0);
		return r;
	}

	// PS5SX3 after 1.0 (AI-assisted): Driver: San Francisco's install, checked before it boots.
	//
	// The game copies the 15 files of its disc's PS3_GAME/USRDIR/install (1.3 GB) to /dev_hdd0/game/<folder>/USRDIR/install and reads the
	// copies from then on. At every start it compares the sys_fs_stat of each file with its copy's and copies the ones again that are not
	// there or differ in size (or, it seems, in time: a finished copy gets the disc file's). Eight of them are SDATA (.sdat). 1.0 gave it
	// those decrypted, which is shorter than the size the stat gave (ps5_plain_sdata.h, named_npdrm): the copy gets the disc file's size
	// and time, so the game keeps it for good, but it holds the decrypted data without the last part, and rubbish there. The game's SDATA
	// open finds no SDATA in it and reads it as it is, and the game crashes on the missing part whenever a game is loaded: 86 reports of 44
	// consoles. The 1.01 update keeps such an install: 42 runs on 21 consoles crashed with 1.01 booted from a disc folder or an ISO, where
	// the files it copies itself were whole.
	//
	// So before the game boots, a .sdat copy that has its disc file's size but does not begin as an SDATA file, while the disc's file does, is
	// removed, for the game to copy it again at this start. The logs show both halves of that: a first install copies each file that is not
	// there, and with 1.0 the game copied just these eight again on a console whose install had them in another size (about 690 MB in 47
	// seconds). Everything else stays: a whole copy begins as an SDATA file, and one of another size is the game's to replace.

	// A disc title of Driver: San Francisco and the folder of its install (the European and the Russian discs share one), as the reports have
	// them. A disc title that is not here keeps a damaged install.
	struct sdata_title
	{
		std::string_view title_id;
		std::string_view folder;
	};

	inline constexpr std::array<sdata_title, 4> c_sdata_titles{{
		{"BLES00891", "BLES00891-INSTALL"},
		{"BLES00892", "BLES00891-INSTALL"},
		{"BLES00951", "BLES00891-INSTALL"},
		{"BLUS30536", "BLUS30536-INSTALL"},
	}};

	// The install's folder in /dev_hdd0/game, empty for any other game.
	inline std::string_view sdata_install(std::string_view title_id)
	{
		const auto found = std::find_if(c_sdata_titles.begin(), c_sdata_titles.end(), [&](const sdata_title& t) { return t.title_id == title_id; });
		return found != c_sdata_titles.end() ? found->folder : std::string_view();
	}

	// The folder under the disc's PS3_GAME and under the install's folder.
	inline constexpr std::string_view c_sdata_folder = "USRDIR/install";

	// An SDATA file's first four bytes.
	inline constexpr std::string_view c_sdata_magic{"NPD\0", 4};

	// What the check found and did.
	struct sdata_result
	{
		std::uint64_t files = 0;   // .sdat copies at their disc file's size
		std::uint64_t damaged = 0; // of those, no SDATA although the disc's file is
		std::uint64_t removed = 0; // of those, removed
		std::string names;         // the damaged ones: "challenges.sp.sdat, skies.sp.sdat"
	};

	// Checks the files of `copy_dir` against the disc's files of the same names in `disc_dir`.
	//   list(dir) -> std::vector<entry>          the folder's entries without "." and ".." (empty when it cannot be read)
	//   disc_size(path) -> std::optional<u64>    a regular file's size, nothing when there is no such regular file
	//   head(path) -> std::string                the file's first four bytes, fewer when they cannot be read
	//   remove(path) -> bool                     removes a file (and logs it when it cannot)
	// The disc's file is opened only for a copy that looks damaged, so a whole install costs no read of the disc.
	template <typename List, typename DiscSize, typename Head, typename Remove>
	sdata_result check_sdata(const std::string& copy_dir, const std::string& disc_dir, List&& list, DiscSize&& disc_size, Head&& head, Remove&& remove)
	{
		sdata_result r;

		std::vector<entry> entries = list(copy_dir);
		std::sort(entries.begin(), entries.end(), [](const entry& a, const entry& b) { return a.name < b.name; });

		for (const entry& e : entries)
		{
			if (e.is_dir || !e.name.ends_with(".sdat"))
			{
				continue;
			}

			const std::string copy_path = join(copy_dir, e.name);
			const std::string disc_path = join(disc_dir, e.name);

			if (const std::optional<std::uint64_t> want = disc_size(disc_path); !want || e.size != *want)
			{
				continue;
			}

			r.files++;

			// A copy that cannot be read stays
			if (const std::string first = head(copy_path); first.size() != c_sdata_magic.size() || first == c_sdata_magic || head(disc_path) != c_sdata_magic)
			{
				continue;
			}

			r.damaged++;
			r.names += r.names.empty() ? "" : ", ";
			r.names += e.name;
			r.removed += remove(copy_path) ? 1 : 0;
		}

		return r;
	}
}
