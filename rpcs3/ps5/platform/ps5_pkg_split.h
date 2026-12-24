#pragma once

// PS5SX3 TB22.2 (AI-assisted; the owner, 2026-11-21: Need for Speed Carbon's package "error installing", "its pkg parts"): a PS3
// package split into parts by any tool, found by what the files hold rather than by one naming scheme. TB19.8 joined only the FAT32
// parts multiMAN and webMAN make (NAME.pkg.66600, .66601, ...); a download in parts named NAME.pkg.001 / .002 (7-Zip, HJSplit),
// NAME.part1.pkg / .part2.pkg, NAME_1.pkg / _2.pkg or NAME.pkg.part1 / .part2 was read part by part, and each part was "not a usable
// PS3 package". The rule here: the first part starts with the package header, which gives the whole package's size, larger than the
// file; the parts after it are the files beside it whose names differ from it only in one number, the next ones up, none of them
// starting with a header, whose sizes add up to exactly that size. RPCS3 joins NAME_00.pkg, NAME_01.pkg, ... itself (Crypto/unpkg.cpp,
// multi-file packages): those are left to it. No file is opened here (the caller says which files start with the header), so the rule
// is host-tested (tools/ps5/tests/test-pkg-split-ps5.sh).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include <cctype>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::pkg::split
{
	struct file
	{
		std::string name;       // the file name, without its folder
		std::uint64_t size = 0; // its size in bytes
	};

	inline bool same_nocase(std::string_view a, std::string_view b)
	{
		if (a.size() != b.size())
		{
			return false;
		}

		for (std::size_t i = 0; i < a.size(); i++)
		{
			if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
			{
				return false;
			}
		}

		return true;
	}

	inline bool ends_nocase(std::string_view s, std::string_view tail)
	{
		return s.size() >= tail.size() && same_nocase(s.substr(s.size() - tail.size()), tail);
	}

	// RPCS3's own multi-file packages (NAME_00.pkg, NAME_01.pkg, ...): its package reader joins them.
	inline bool rpcs3_multi_file(std::string_view name)
	{
		return ends_nocase(name, "_00.pkg");
	}

	struct result
	{
		std::vector<std::string> parts; // the names in order, the first included; empty when the files beside it do not make the package
		std::uint64_t have = 0;         // the bytes the best run of parts found holds (the first part's alone when none follows)
		std::uint64_t want = 0;         // the package's size (its header)
	};

	// first: the file that starts with the package header; first_size: its size; want: the package's size its header gives; folder: the
	// files beside it (it may be among them); has_header(name): whether that file starts with "\x7FPKG".
	inline result parts_of(const std::string& first, std::uint64_t first_size, std::uint64_t want, const std::vector<file>& folder,
		const std::function<bool(const std::string&)>& has_header)
	{
		result out;
		out.want = want;
		out.have = first_size;

		if (want <= first_size || first.empty() || rpcs3_multi_file(first))
		{
			return out;
		}

		// Each run of digits in the name may be the part number: the last one first (NAME.pkg.001, NAME.part1.pkg, NAME_1.pkg), then the
		// ones before it (a part number before a year or a title ID).
		std::vector<std::pair<std::size_t, std::size_t>> runs;

		for (std::size_t i = 0; i < first.size();)
		{
			if (!std::isdigit(static_cast<unsigned char>(first[i])))
			{
				i++;
				continue;
			}

			std::size_t j = i;

			while (j < first.size() && std::isdigit(static_cast<unsigned char>(first[j])))
			{
				j++;
			}

			if (j - i <= 6)
			{
				runs.emplace_back(i, j);
			}

			i = j;
		}

		for (auto it = runs.rbegin(); it != runs.rend(); ++it)
		{
			const std::string prefix = first.substr(0, it->first);
			const std::string suffix = first.substr(it->second);
			const std::uint64_t n0 = std::stoull(first.substr(it->first, it->second - it->first));

			// The files of the same name with another number there, by that number
			std::map<std::uint64_t, const file*> numbered;

			for (const file& f : folder)
			{
				if (f.name.size() <= prefix.size() + suffix.size() || same_nocase(f.name, first) ||
					!same_nocase(std::string_view(f.name).substr(0, prefix.size()), prefix) || !ends_nocase(f.name, suffix))
				{
					continue;
				}

				const std::string_view middle = std::string_view(f.name).substr(prefix.size(), f.name.size() - prefix.size() - suffix.size());

				if (middle.empty() || middle.size() > 6)
				{
					continue;
				}

				bool digits = true;

				for (const char c : middle)
				{
					digits = digits && std::isdigit(static_cast<unsigned char>(c));
				}

				if (digits)
				{
					numbered.emplace(std::stoull(std::string(middle)), &f);
				}
			}

			std::vector<std::string> parts{first};
			std::uint64_t have = first_size;

			for (std::uint64_t n = n0 + 1; have < want; n++)
			{
				const auto next = numbered.find(n);

				if (next == numbered.end() || has_header(next->second->name))
				{
					break;
				}

				parts.push_back(next->second->name);
				have += next->second->size;
			}

			// TB19.8: the last of a package in FAT32 parts left as NAME.pkg by some tools (the rest of the package, no header of its own)
			if (have < want && ends_nocase(first, ".66600"))
			{
				const std::string base = first.substr(0, first.size() - 6);

				for (const file& f : folder)
				{
					if (same_nocase(f.name, base) && have + f.size == want && !has_header(f.name))
					{
						parts.push_back(f.name);
						have += f.size;
						break;
					}
				}
			}

			if (have == want && parts.size() > 1)
			{
				out.parts = std::move(parts);
				out.have = have;
				return out;
			}

			if (have > out.have && have <= want)
			{
				out.have = have; // the closest a run came (says how much is missing)
			}
		}

		return out;
	}

	// Whether a file name may be the first part of a package in parts that does not end in .pkg (NAME.pkg.001, NAME.pkg.66600,
	// NAME.pkg.part1): the package scan looks at these too. A later part named so is left out by its first (parts_of).
	inline bool may_be_split_part(std::string_view name)
	{
		std::size_t at = std::string_view::npos;

		for (std::size_t i = 0; i + 5 <= name.size(); i++)
		{
			if (same_nocase(name.substr(i, 5), ".pkg."))
			{
				at = i + 5;
			}
		}

		if (at == std::string_view::npos || at >= name.size())
		{
			return false;
		}

		std::string_view rest = name.substr(at);

		if (rest.size() > 4 && same_nocase(rest.substr(0, 4), "part"))
		{
			rest = rest.substr(4);
		}

		if (rest.empty() || rest.size() > 6)
		{
			return false;
		}

		for (const char c : rest)
		{
			if (!std::isdigit(static_cast<unsigned char>(c)))
			{
				return false;
			}
		}

		return true;
	}
}
