// RPCS3-PS5 (PS5SX3 TB13): when the launcher's package pass may install, and what an install that did not end left behind.
//
// The tester's report (TB12.1): opening PS5SX3 started installing at once the package an earlier run had been installing, before the PS5SX3
// Helper was up, so the whole package went in with the title's own writes (which the console slows to ~0.5 MiB/s, and ~1 s for each file
// created, closed or removed, after the title's first ~1.3 GiB); stopping it hung (the stop waited for 8 MiB writes and then removed the
// package's thousands of files one second each), and starting it again went badly too (the folder the stopped install left was taken for a
// game that was there before, which an install may not cut short nor remove).
//
// So:
//   - the pass waits for the helper (bounded) before a package the title would be slow to write, and the pass the launcher starts by itself
//     (at the start, after a game, when a folder changes) leaves such a package for later when the helper does not answer: it says so, and
//     "Scan for games" (the person's choice) installs it anyway with the title's writes (decide());
//   - an install keeps a record (config/packages/<content ID>-<version>.installing) while it runs, which says whether its folder in dev_hdd0
//     was new: an install of the same package that finds the record and the folder takes the folder as its own (a stop may remove it), and a
//     game whose folder has such a record is not offered as a finished game; an update whose record is still there comes again (try_again());
//   - a stopped install's folder is moved aside in one rename (dev_hdd0/.ps5sx3-partial/) and deleted from there a little at a time, by a
//     thread that stops when asked (ps5::pkg::empty_partials).
//
// Pure (no file is read or written here): ps5_pkg.cpp and the launcher use these, tools/ps5/tests/test-pkg-start-ps5.sh tests them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace ps5::pkg::start
{
	// ---- may the pass install this package now ----

	// A package this small goes in with the title's own writes when the helper does not answer: the console writes a title's first ~1.3 GiB at
	// full speed (TB1-TB8's 133 installs: the speed fell after a median of about 2 GB).
	constexpr std::uint64_t title_ok_bytes = 256ull << 20;

	// How long the pass waits for the helper before its first big package (the helper is sent to the ELF loader when the shelf comes up, which
	// takes a few seconds), and before the next ones once it did not answer (it may have gone since).
	constexpr std::uint32_t helper_wait_ms = 15000;
	constexpr std::uint32_t helper_recheck_ms = 1500;

	enum class verdict
	{
		install,       // now (the helper writes it, or it is small)
		install_title, // now, with the title's own writes: the person asked for it (Scan for games) and the helper does not answer
		pending,       // not now: the pass the launcher started by itself, without the helper; it says so, and the package waits
	};

	struct gate_input
	{
		bool by_person = false;      // the pass is the person's "Scan for games"
		bool helper_answers = false; // the helper answered (ps5::install::helper_answers)
		std::uint64_t bytes = 0;     // about what the package writes (its header's data size; unknown: 0, taken as big)
	};

	// Whether the helper must be asked at all for this package (a small one goes in without it).
	inline bool needs_helper(std::uint64_t bytes)
	{
		return bytes == 0 || bytes > title_ok_bytes;
	}

	inline verdict decide(const gate_input& in)
	{
		if (!needs_helper(in.bytes) || in.helper_answers)
		{
			return verdict::install;
		}

		return in.by_person ? verdict::install_title : verdict::pending;
	}

	// ---- the record of an install in progress ----

	struct record
	{
		std::string title_id;
		std::string version;
		std::string content_id;
		std::string target; // the package's folder under dev_hdd0/ ("game/BLUS30127/"), or empty
		bool fresh = false; // that folder was not there when the install started (or was the folder of an earlier install of it that did not end)
		int tries = 1;      // the installs of this package begun since the last one that ended, this one too
	};

	inline std::string format_record(const record& r)
	{
		std::string out = "installing\n";
		out += "title " + r.title_id + "\n";
		out += "version " + r.version + "\n";
		out += "content " + r.content_id + "\n";
		out += "target " + r.target + "\n";
		out += std::string("fresh ") + (r.fresh ? "1" : "0") + "\n";
		out += "tries " + std::to_string(r.tries) + "\n";
		return out;
	}

	// False when the text is not a record (its first line is not "installing").
	inline bool parse_record(std::string_view text, record& out)
	{
		out = {};
		bool first = true;

		for (size_t at = 0; at < text.size();)
		{
			const size_t end = std::min(text.find('\n', at), text.size());
			std::string_view line = text.substr(at, end - at);
			at = end + 1;

			if (!line.empty() && line.back() == '\r')
			{
				line.remove_suffix(1);
			}

			if (first)
			{
				if (line != "installing")
				{
					return false;
				}

				first = false;
				continue;
			}

			const size_t space = line.find(' ');
			const std::string_view key = line.substr(0, space);
			const std::string_view value = space == std::string_view::npos ? std::string_view{} : line.substr(space + 1);

			if (key == "title")
				out.title_id = value;
			else if (key == "version")
				out.version = value;
			else if (key == "content")
				out.content_id = value;
			else if (key == "target")
				out.target = value;
			else if (key == "fresh")
				out.fresh = value == "1";
			else if (key == "tries")
				out.tries = std::atoi(std::string(value).c_str());
		}

		return !first;
	}

	// The folder an install finds at its target is the one an earlier install of this package left (it did not end) and made itself: the install
	// takes it as new (a stop may cut it short and remove it), and the new record says it is fresh again.
	inline bool own_partial(const record* earlier, std::string_view target, bool target_there)
	{
		return earlier && earlier->fresh && target_there && !target.empty() && earlier->target == target;
	}

	// What the record of the install that starts now says: its folder is fresh when it is not there, or is an earlier one's own partial folder.
	inline record new_record(std::string title_id, std::string version, std::string content_id, std::string target, bool target_there, const record* earlier)
	{
		record r;
		r.fresh = !target.empty() && (!target_there || own_partial(earlier, target, target_there));
		r.tries = earlier ? earlier->tries + 1 : 1;
		r.title_id = std::move(title_id);
		r.version = std::move(version);
		r.content_id = std::move(content_id);
		r.target = std::move(target);
		return r;
	}

	// An update that PS5SX3 was closed in is installed again at the next start (versions_after_cuts). Not for ever: if it is this update that ends
	// PS5SX3, every start would end in it.
	inline bool try_again(const record& r)
	{
		return r.tries <= 3;
	}

	// How an install ended, and whether its record stays: it stays only while the folder holds what an install that did not end left of a new
	// folder (the next install takes it as its own; the shelf does not offer that game as finished).
	enum class ending
	{
		installed,      // all of it
		removed,        // stopped or failed, and what it wrote was removed (moved aside)
		left_dirty,     // stopped or failed, and what it wrote is still in the folder
	};

	inline bool keep_record(const record& r, ending e)
	{
		return e == ending::left_dirty && r.fresh;
	}

	// ---- a stopped install's folder, moved aside ----

	// The folder under dev_hdd0/ the stopped installs' folders are moved into (one rename each; ps5::pkg::empty_partials deletes them).
	constexpr std::string_view partial_dir = ".ps5sx3-partial";

	// The name a folder gets there: its own last part and a number (the time, say), so that two of the same game do not meet.
	inline std::string aside_name(std::string_view install_path, std::uint64_t stamp)
	{
		while (!install_path.empty() && install_path.back() == '/')
		{
			install_path.remove_suffix(1);
		}

		const size_t slash = install_path.find_last_of('/');
		std::string name(slash == std::string_view::npos ? install_path : install_path.substr(slash + 1));
		std::string safe;

		for (const char c : name)
		{
			const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
			safe += ok ? c : '_';
		}

		if (safe.empty() || safe == "." || safe == "..")
		{
			safe = "package";
		}

		return safe + "-" + std::to_string(stamp);
	}
}
