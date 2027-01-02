// RPCS3-PS5: the "removed" lines of a package's marker (config/packages/<content ID>-<version>.installed, see ps5_pkg.cpp).
//
// PS5SX3 TB9: a package whose folder in dev_hdd0 is gone is new again for the launcher's package pass, so a game deleted by hand comes back
// from its package. A game deleted on the shelf (the XMB's Delete Game) must not: the person asked for it to go, and its .pkg often stays where
// the launcher looks (the install panel says the file can stay). So the markers of the title's packages get a line for each package file that
// is still there:
//
//   removed <size> <modification time> <path>
//
// and the launcher's pass leaves that very file alone (ps5::pkg::installed_before). A file copied there again, or put in another place, is a
// new file and installs as any new package does; boot.txt's "pkg" line, which asks for the package by name, installs it; so does deleting the
// marker. An installation writes a new marker, without the lines.
//
// Pure (no file is read or written here): ps5_pkg.cpp reads and writes the markers, tools/ps5/tests/test-uninstall-ps5.sh tests these.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::pkg::marker
{
	// The marker's lines, without their line breaks.
	inline std::vector<std::string_view> lines_of(std::string_view text)
	{
		std::vector<std::string_view> lines;

		for (size_t at = 0; at < text.size();)
		{
			const size_t end = std::min(text.find('\n', at), text.size());
			std::string_view line = text.substr(at, end - at);

			if (!line.empty() && line.back() == '\r')
			{
				line.remove_suffix(1);
			}

			lines.push_back(line);
			at = end + 1;
		}

		return lines;
	}

	// The first line: the title ID the package's PARAM.SFO has.
	inline std::string title_id(std::string_view text)
	{
		const std::vector<std::string_view> lines = lines_of(text);
		return lines.empty() ? std::string() : std::string(lines[0]);
	}

	// The second line: the version it was installed at. (AI-assisted)
	inline std::string version(std::string_view text)
	{
		const std::vector<std::string_view> lines = lines_of(text);
		return lines.size() < 2 ? std::string() : std::string(lines[1]);
	}

	// The package files the marker names: its "package <digest> <path>" lines' paths and its "installed from <path>, <seconds> s" line's (each
	// once, in the marker's order).
	inline std::vector<std::string> files(std::string_view text)
	{
		std::vector<std::string> out;
		const auto add = [&](std::string_view path)
		{
			if (!path.empty() && std::find(out.begin(), out.end(), path) == out.end())
			{
				out.emplace_back(path);
			}
		};

		for (std::string_view line : lines_of(text))
		{
			if (line.starts_with("package "))
			{
				line.remove_prefix(8);
				const size_t space = line.find(' ');
				add(space == std::string_view::npos ? std::string_view() : line.substr(space + 1));
			}
			else if (line.starts_with("installed from "))
			{
				line.remove_prefix(15);
				const size_t comma = line.rfind(", "); // (the path may hold ", " itself: the seconds come after the last one)
				add(comma == std::string_view::npos ? line : line.substr(0, comma));
			}
		}

		return out;
	}

	// The line for a package file that was there when its game was deleted on the shelf.
	inline std::string removed_line(uint64_t size, int64_t mtime, std::string_view path)
	{
		return "removed " + std::to_string(size) + " " + std::to_string(mtime) + " " + std::string(path);
	}

	// The marker has such a line for this very file: its path, its size and its modification time.
	inline bool removed(std::string_view text, std::string_view path, uint64_t size, int64_t mtime)
	{
		const std::string want = removed_line(size, mtime, path);
		const std::vector<std::string_view> lines = lines_of(text);
		return !path.empty() && std::find(lines.begin(), lines.end(), want) != lines.end();
	}

	// The marker's text with a removed line for each of `present` (path, size, modification time) it does not have yet.
	struct present_file
	{
		std::string path;
		uint64_t size = 0;
		int64_t mtime = 0;
	};

	// The package files the marker's removed lines name. (AI-assisted)
	inline std::vector<present_file> removed_files(std::string_view text)
	{
		std::vector<present_file> out;

		for (std::string_view line : lines_of(text))
		{
			const size_t size_end = line.find(' ', 8);
			const size_t mtime_end = size_end == std::string_view::npos ? size_end : line.find(' ', size_end + 1);

			if (line.starts_with("removed ") && mtime_end != std::string_view::npos && mtime_end + 1 < line.size())
			{
				present_file f;
				f.path = std::string(line.substr(mtime_end + 1));
				f.size = std::strtoull(std::string(line.substr(8, size_end - 8)).c_str(), nullptr, 10);
				f.mtime = std::strtoll(std::string(line.substr(size_end + 1, mtime_end - size_end - 1)).c_str(), nullptr, 10);
				out.push_back(std::move(f));
			}
		}

		return out;
	}

	// The folder of dev_hdd0/game the marker's package went into: its "into" line's, or the title ID in its content ID (the third line), or the
	// title ID (the first line) of a package without a content ID. (AI-assisted)
	inline std::string game_folder(std::string_view text)
	{
		const std::vector<std::string_view> lines = lines_of(text);

		for (const std::string_view line : lines)
		{
			if (line.starts_with("into "))
			{
				return std::string(line.substr(5));
			}
		}

		if (lines.size() > 2 && lines[2].size() >= 16)
		{
			return std::string(lines[2].substr(7, 9));
		}

		return title_id(text);
	}

	inline std::string with_removed(std::string text, const std::vector<present_file>& present)
	{
		for (const present_file& f : present)
		{
			if (removed(text, f.path, f.size, f.mtime))
			{
				continue;
			}

			if (!text.empty() && text.back() != '\n')
			{
				text += '\n';
			}

			text += removed_line(f.size, f.mtime, f.path) + "\n";
		}

		return text;
	}
}
