#pragma once

// PS5SX3 TB19.6: where the key of a Redump disc image (.iso) may be, under any name. Plain C++ (no RPCS3 core): the name rules, the order
// the candidates are tried in and what a key file may hold, so that tools/ps5/tests/test-dkey-ps5.sh tests them on the host.
// ISO.cpp (iso_file_decryption::find_key) lists the folders, proves each candidate on the image and keeps the first one that decrypts it.
//
// The rules, in the order they are tried (at most k_max_candidates files):
//  1. "named like the image": <image name>.dkey / .key (any case; .dkey.txt / .key.txt too: Windows hides the second extension), next to
//     the image, then in RPCS3's redump key folder. Today's rule: a key found this way is used even when it can't be proven (as before).
//  2. "serial": <serial>.dkey (BLUS30902.dkey, BLUS-30902.key, any case) next to the image, in the folder above it, then in the key folder.
//     The serial comes from the image's PARAM.SFO (in its unencrypted part) or from a "(BLUS30902)" in its file name.
//  3. "loose name": the names agree once lower case, without "(...)" and "[...]" groups, punctuation as spaces ("Gran Turismo 5 (Europe)
//     (En,Fr,...).iso" and "gran_turismo_5.dkey"); or one name starts the other at a word boundary when only one key file does so.
//  4. "other key in the folder": any other key file next to the image or in the key folder.
// A key from rules 2-4 is used only when it decrypts the image (ISO.cpp checks a sector of known contents).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace iso_keys
{
	constexpr std::size_t k_max_candidates = 64;

	enum class rule
	{
		same_name, // 1
		serial,    // 2
		loose,     // 3
		other,     // 4
	};

	inline const char* rule_name(rule r)
	{
		switch (r)
		{
		case rule::same_name: return "named like the image";
		case rule::serial: return "serial";
		case rule::loose: return "loose name";
		case rule::other: return "other key in the folder";
		}

		return "?";
	}

	inline char lower(char c)
	{
		return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
	}

	inline std::string to_lower(std::string_view s)
	{
		std::string out(s);
		std::transform(out.begin(), out.end(), out.begin(), lower);
		return out;
	}

	inline bool ends_with_nocase(std::string_view s, std::string_view suffix)
	{
		if (s.size() < suffix.size())
		{
			return false;
		}

		for (std::size_t i = 0; i < suffix.size(); i++)
		{
			if (lower(s[s.size() - suffix.size() + i]) != lower(suffix[i]))
			{
				return false;
			}
		}

		return true;
	}

	// A key file's name: true for <stem>.dkey, .key, .dkey.txt, .key.txt in any case (`stem` gets the name without it; never empty).
	// `rank` orders the forms of one name: .dkey 0, .key 1, .dkey.txt 2, .key.txt 3 (as RPCS3 always tried .dkey before .key).
	// Never a "._<name>", the companion file a Mac writes beside each file it copies to a FAT or exFAT drive: it holds no key, but it sorts
	// before the real ones, so a folder with a whole collection of keys had its k_max_candidates tries used up by them. (AI-assisted)
	inline bool key_file_name(std::string_view name, std::string* stem = nullptr, int* rank = nullptr)
	{
		if (name.substr(0, 2) == "._")
		{
			return false;
		}

		static constexpr std::string_view k_exts[] = {".dkey", ".key", ".dkey.txt", ".key.txt"};

		// The longest forms first: "x.dkey.txt" is not "x.dkey" + ".txt" of another name
		static constexpr int k_order[] = {2, 3, 0, 1};

		for (int i : k_order)
		{
			const std::string_view ext = k_exts[i];

			if (name.size() > ext.size() && ends_with_nocase(name, ext))
			{
				if (stem)
				{
					*stem = std::string(name.substr(0, name.size() - ext.size()));
				}

				if (rank)
				{
					*rank = i;
				}

				return true;
			}
		}

		return false;
	}

	// The file name without its folder and its last extension ("/a/Gran Turismo 5 (Europe).iso" -> "Gran Turismo 5 (Europe)").
	inline std::string image_stem(std::string_view path)
	{
		const std::size_t slash = path.find_last_of("/\\");
		std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
		const std::size_t dot = name.rfind('.');

		if (dot != std::string_view::npos && dot > 0)
		{
			name = name.substr(0, dot);
		}

		return std::string(name);
	}

	// A PS3 serial written as four letters and five digits, with or without '-', '_' or ' ' between ("BLUS30902", "BLUS-30902"), standing
	// alone (not inside a longer word or number): returned as "BLUS30902", else "".
	inline std::string serial_of(std::string_view s)
	{
		auto is_alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
		auto is_digit = [](char c) { return c >= '0' && c <= '9'; };

		for (std::size_t i = 0; i + 9 <= s.size(); i++)
		{
			if (i > 0 && (is_alpha(s[i - 1]) || is_digit(s[i - 1])))
			{
				continue;
			}

			if (!is_alpha(s[i]) || !is_alpha(s[i + 1]) || !is_alpha(s[i + 2]) || !is_alpha(s[i + 3]))
			{
				continue;
			}

			std::size_t j = i + 4;

			if (j < s.size() && (s[j] == '-' || s[j] == '_' || s[j] == ' '))
			{
				j++;
			}

			if (j + 5 > s.size())
			{
				continue;
			}

			bool digits = true;

			for (std::size_t k = 0; k < 5; k++)
			{
				digits = digits && is_digit(s[j + k]);
			}

			if (!digits || (j + 5 < s.size() && (is_alpha(s[j + 5]) || is_digit(s[j + 5]))))
			{
				continue;
			}

			std::string out;

			for (std::size_t k = 0; k < 4; k++)
			{
				out += static_cast<char>(s[i + k] >= 'a' ? s[i + k] - 'a' + 'A' : s[i + k]);
			}

			out += s.substr(j, 5);
			return out;
		}

		return {};
	}

	// A name for the loose comparison: lower case, every "(...)" and "[...]" group taken out, everything but letters and digits made a
	// space, the spaces collapsed ("Gran Turismo 5 (Europe) [Disc 1]" and "gran_turismo-5" -> "gran turismo 5").
	inline std::string normalize(std::string_view name)
	{
		std::string out;
		int depth = 0;
		bool space = false;

		for (char c : name)
		{
			if (c == '(' || c == '[')
			{
				depth++;
				space = true;
				continue;
			}

			if ((c == ')' || c == ']') && depth > 0)
			{
				depth--;
				space = true;
				continue;
			}

			if (depth > 0)
			{
				continue;
			}

			const char l = lower(c);
			const bool alnum = (l >= 'a' && l <= 'z') || (l >= '0' && l <= '9') || static_cast<unsigned char>(c) >= 0x80;

			if (!alnum)
			{
				space = true;
				continue;
			}

			if (space && !out.empty())
			{
				out += ' ';
			}

			space = false;
			out += l;
		}

		return out;
	}

	// True when `a` starts `b` (or `b` starts `a`) and the longer one goes on with a space (word boundary). Equal names are not a prefix.
	inline bool word_prefix(std::string_view a, std::string_view b)
	{
		if (a.empty() || b.empty() || a.size() == b.size())
		{
			return false;
		}

		const std::string_view shorter = a.size() < b.size() ? a : b;
		const std::string_view longer = a.size() < b.size() ? b : a;
		return longer.substr(0, shorter.size()) == shorter && longer[shorter.size()] == ' ';
	}

	// A key file's contents: 32 hexadecimal digits (any case; around them whitespace, newlines and a UTF-8 BOM; between them spaces, tabs
	// or dashes; an optional "0x" first), or exactly 16 bytes (a binary key). Anything else is not a key: `why` says what is wrong.
	inline std::optional<std::array<std::uint8_t, 16>> parse_key(std::string_view data, std::string* why = nullptr)
	{
		std::array<std::uint8_t, 16> key{};

		auto fail = [&](const char* reason) -> std::optional<std::array<std::uint8_t, 16>>
		{
			if (why)
			{
				*why = reason;
			}

			return std::nullopt;
		};

		auto hex = [](char c) -> int
		{
			if (c >= '0' && c <= '9') return c - '0';
			if (c >= 'a' && c <= 'f') return c - 'a' + 10;
			if (c >= 'A' && c <= 'F') return c - 'A' + 10;
			return -1;
		};

		// A text key first: a 16-byte binary key that happens to be all hex digits does not exist (16 bytes are not 32 digits)
		std::string_view text = data;

		if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
			static_cast<unsigned char>(text[2]) == 0xBF)
		{
			text.remove_prefix(3);
		}

		auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };

		while (!text.empty() && blank(text.front()))
		{
			text.remove_prefix(1);
		}

		while (!text.empty() && blank(text.back()))
		{
			text.remove_suffix(1);
		}

		if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
		{
			text.remove_prefix(2);
		}

		std::string digits;
		bool text_ok = !text.empty();

		for (char c : text)
		{
			if (hex(c) >= 0)
			{
				digits += c;
			}
			else if (c != ' ' && c != '\t' && c != '-')
			{
				text_ok = false;
				break;
			}
		}

		if (text_ok && digits.size() == 32)
		{
			for (std::size_t i = 0; i < 16; i++)
			{
				key[i] = static_cast<std::uint8_t>(hex(digits[i * 2]) * 16 + hex(digits[i * 2 + 1]));
			}

			return key;
		}

		if (data.size() == 16)
		{
			std::copy(data.begin(), data.end(), reinterpret_cast<char*>(key.data()));
			return key;
		}

		if (text_ok && !digits.empty())
		{
			return fail(digits.size() < 32 ? "fewer than 32 hexadecimal digits" : "more than 32 hexadecimal digits");
		}

		return fail(data.empty() ? "the file is empty" : "neither 32 hexadecimal digits nor 16 bytes");
	}

	struct candidate
	{
		std::string path;
		rule how = rule::other;
	};

	// One folder's key files, as listed (file names only, folders left out by the caller).
	struct folder
	{
		std::string dir;                // with a trailing '/'
		std::vector<std::string> names; // file names in it
		bool beside_image = false;      // the image's own folder (rules 1, 2, 3, 4)
		bool above_image = false;       // the folder above the image's (rule 2 only)
		bool key_folder = false;        // RPCS3's redump key folder (rules 1, 2, 3, 4)
	};

	// The candidates for the image whose file name without extension is `stem` and whose serial is `serial` (may be ""), in the order they
	// are to be tried, each file once, at most k_max_candidates. Folders are tried in the order given (the image's folder, the folder above
	// it, the key folder) inside each rule.
	inline std::vector<candidate> order_candidates(const std::string& stem, const std::string& serial, const std::vector<folder>& folders)
	{
		struct key_file
		{
			std::string path;
			std::string stem;
			int rank;
			std::size_t folder;
		};

		std::vector<key_file> files;

		for (std::size_t f = 0; f < folders.size(); f++)
		{
			for (const std::string& name : folders[f].names)
			{
				key_file k;

				if (key_file_name(name, &k.stem, &k.rank))
				{
					k.path = folders[f].dir + name;
					k.folder = f;
					files.push_back(std::move(k));
				}
			}
		}

		// Inside a rule: the folder order, then .dkey before .key before the .txt forms, then the name
		std::stable_sort(files.begin(), files.end(), [](const key_file& a, const key_file& b)
		{
			if (a.folder != b.folder) return a.folder < b.folder;
			if (a.rank != b.rank) return a.rank < b.rank;
			return a.path < b.path;
		});

		std::vector<candidate> out;
		std::vector<bool> taken(files.size(), false);

		auto take = [&](std::size_t i, rule how)
		{
			if (!taken[i] && out.size() < k_max_candidates)
			{
				taken[i] = true;
				out.push_back({files[i].path, how});
			}
		};

		const std::string stem_lower = to_lower(stem);

		// 1. named like the image (any case), beside it, then in the key folder
		for (std::size_t i = 0; i < files.size(); i++)
		{
			const folder& f = folders[files[i].folder];

			if ((f.beside_image || f.key_folder) && to_lower(files[i].stem) == stem_lower)
			{
				take(i, rule::same_name);
			}
		}

		// 2. the serial ("BLUS30902", "BLUS-30902", "blus_30902"), beside the image, in the folder above it, in the key folder
		if (!serial.empty())
		{
			for (std::size_t i = 0; i < files.size(); i++)
			{
				std::string compact;

				for (char c : files[i].stem)
				{
					if (c != '-' && c != '_' && c != ' ')
					{
						compact += c;
					}
				}

				if (to_lower(compact) == to_lower(serial))
				{
					take(i, rule::serial);
				}
			}
		}

		// 3. the loose name: equal once normalized, then (when only one does) a word prefix of one by the other
		const std::string norm = normalize(stem);

		if (!norm.empty())
		{
			std::vector<std::size_t> prefixed;

			for (std::size_t i = 0; i < files.size(); i++)
			{
				const folder& f = folders[files[i].folder];

				if (!(f.beside_image || f.key_folder))
				{
					continue;
				}

				const std::string other = normalize(files[i].stem);

				if (other == norm)
				{
					take(i, rule::loose);
				}
				else if (word_prefix(other, norm))
				{
					prefixed.push_back(i);
				}
			}

			if (prefixed.size() == 1)
			{
				take(prefixed[0], rule::loose);
			}
		}

		// 4. any other key file beside the image or in the key folder
		for (std::size_t i = 0; i < files.size(); i++)
		{
			const folder& f = folders[files[i].folder];

			if (f.beside_image || f.key_folder)
			{
				take(i, rule::other);
			}
		}

		return out;
	}

	// The key chosen out of the candidates (in their order): the first that proves itself on the image; when nothing on the image can prove a
	// key (`can_prove` false), the first one named like the image that is a key (RPCS3's rule, unproven). When no key proves itself, a key
	// named like the image that does not is still chosen (unproven: RPCS3 used it the same way) - but not over a proven one.
	struct choice
	{
		int index = -1;       // into the candidates, -1: none
		bool proven = false;
		int unreadable = -1;  // the first one named like the image that is not a key (RPCS3 then said "key file error")
		std::string tried;    // what happened to the ones before the choice (for the log)
	};

	// `read(path, data)`: the file's first 257 bytes into `data`, false when it does not open. `prove(key)`: true when the key decrypts the
	// image's known sector.
	template <typename Read, typename Prove>
	choice choose(const std::vector<candidate>& candidates, bool can_prove, Read&& read, Prove&& prove)
	{
		choice out;
		int fallback = -1;

		for (std::size_t i = 0; i < candidates.size(); i++)
		{
			const candidate& c = candidates[i];
			std::string data;
			std::string why;
			const bool opened = read(c.path, data);
			const auto key = !opened ? std::nullopt : data.size() > 256 ? std::nullopt : parse_key(data, &why);

			if (!key)
			{
				out.tried += "'" + c.path + "' (" + rule_name(c.how) + ": not a key: " +
					(!opened ? std::string("it does not open") : data.size() > 256 ? std::string("longer than a key file") : why) + "); ";

				if (c.how == rule::same_name && out.unreadable < 0)
				{
					out.unreadable = static_cast<int>(i);
				}

				continue;
			}

			if (!can_prove)
			{
				if (c.how == rule::same_name)
				{
					out.index = static_cast<int>(i);
					return out;
				}

				out.tried += "'" + c.path + "' (" + rule_name(c.how) + ": cannot be proven on this image, not used); ";
				continue;
			}

			if (prove(*key))
			{
				out.index = static_cast<int>(i);
				out.proven = true;
				return out;
			}

			out.tried += "'" + c.path + "' (" + rule_name(c.how) + ": does not decrypt it); ";

			if (c.how == rule::same_name && fallback < 0)
			{
				fallback = static_cast<int>(i);
			}
		}

		out.index = fallback;
		return out;
	}
}
