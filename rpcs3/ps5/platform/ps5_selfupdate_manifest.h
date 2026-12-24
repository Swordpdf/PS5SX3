// PS5SX3 TB10: what the update check reads and what it hands the installer (ps5_selfupdate.h).
//
// latest.json, served by the update Worker (tools/ps5/update-worker) from Workers KV, names the newest test build:
//
//   {"build": "TB10", "number": 10, "hotfix": 0, "zip": "https://...", "size": 42157676, "sha256": "<64 hex>", "notes": "..."}
//
// PS5SX3 TB25: and, for a version build (ps5_testbuild.h PS5SX3_RELEASE_NAMING), "version": "1.0", the name people see. The build,
// number and hotfix stay as they are (a version is still TB<number> underneath), because every PS5SX3 and installer already out there checks and compares those and ignores a member it does not
// know. A version that isn't digits and dots is left out (the build is shown instead).
//
// parse_manifest() takes it apart with the same rules the installer applies (tools/ps5/installer/src/manifest.c): build is TB<number> or
// TB<number>.<hotfix> and agrees with the two numbers, the zip's address is https://, the size is plausible and the SHA-256 is 64 hex digits.
// The title only shows what it found; the installer downloads the zip and checks its size and SHA-256 before it changes anything.
//
// The installer ELF ships in the title's folder (/app0/PS5SX3-Installer.elf). Before PS5SX3 sends it to the console's ELF loader it fills in
// the ELF's launch block (fill_launch_block): the block is found by its marker, followed by zeros to its end, and laid out as
// tools/ps5/installer/src/launch.h has it (change both together).
//
// Pure (no file, no network): tools/ps5/tests/test-selfupdate-ps5.sh tests this file.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::selfupdate
{
	struct manifest
	{
		std::string build;  // "TB10", "TB10.1"
		int number = 0;     // 10
		int hotfix = 0;     // 0 (none), 1, ...
		std::string zip;    // https://
		uint64_t size = 0;  // bytes
		std::string sha256; // lowercase hex
		std::string notes;  // may be empty
		std::string version; // "1.0", "1.0.1"; empty when latest.json has none (test builds)
	};

	// What to show for a build latest.json names: its version (a version build), or its build name.
	inline std::string display_name(const manifest& m)
	{
		return m.version.empty() ? m.build : m.version;
	}

	// "TB9", "TB8.1"
	inline std::string build_name(int number, int hotfix)
	{
		return hotfix ? "TB" + std::to_string(number) + "." + std::to_string(hotfix) : "TB" + std::to_string(number);
	}

	// <0, 0, >0 as test build a is older than, the same as, or newer than b.
	inline int compare_builds(int a_number, int a_hotfix, int b_number, int b_hotfix)
	{
		if (a_number != b_number)
		{
			return a_number < b_number ? -1 : 1;
		}

		return a_hotfix == b_hotfix ? 0 : a_hotfix < b_hotfix ? -1 : 1;
	}

	namespace detail
	{
		// A small, strict reader for one JSON object of strings, numbers, true, false and null (an array or object in a value is read and
		// left aside). The members the manifest needs are kept as text.
		struct json_reader
		{
			std::string_view s;
			std::size_t at = 0;
			std::string error;
			int depth = 0;

			void ws()
			{
				while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n' || s[at] == '\r'))
				{
					at++;
				}
			}

			bool fail(const char* why)
			{
				if (error.empty())
				{
					error = why;
				}

				return false;
			}

			static void utf8(std::string& out, uint32_t cp)
			{
				if (cp < 0x80)
				{
					out += static_cast<char>(cp);
				}
				else if (cp < 0x800)
				{
					out += static_cast<char>(0xc0 | (cp >> 6));
					out += static_cast<char>(0x80 | (cp & 0x3f));
				}
				else if (cp < 0x10000)
				{
					out += static_cast<char>(0xe0 | (cp >> 12));
					out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
					out += static_cast<char>(0x80 | (cp & 0x3f));
				}
				else
				{
					out += static_cast<char>(0xf0 | (cp >> 18));
					out += static_cast<char>(0x80 | ((cp >> 12) & 0x3f));
					out += static_cast<char>(0x80 | ((cp >> 6) & 0x3f));
					out += static_cast<char>(0x80 | (cp & 0x3f));
				}
			}

			bool hex4(uint32_t& v)
			{
				if (at + 4 > s.size())
				{
					return false;
				}

				v = 0;

				for (int i = 0; i < 4; i++)
				{
					const char c = s[at++];
					v <<= 4;

					if (c >= '0' && c <= '9')
						v |= static_cast<uint32_t>(c - '0');
					else if (c >= 'a' && c <= 'f')
						v |= static_cast<uint32_t>(c - 'a' + 10);
					else if (c >= 'A' && c <= 'F')
						v |= static_cast<uint32_t>(c - 'A' + 10);
					else
						return false;
				}

				return true;
			}

			// At the opening quote.
			bool string(std::string& out)
			{
				at++;

				while (at < s.size())
				{
					const unsigned char c = static_cast<unsigned char>(s[at]);

					if (c == '"')
					{
						at++;
						return true;
					}

					if (c < 0x20)
					{
						return fail("a control character in a string");
					}

					if (c != '\\')
					{
						out += static_cast<char>(c);
						at++;
						continue;
					}

					if (at + 1 >= s.size())
					{
						break;
					}

					const char e = s[at + 1];
					at += 2;

					switch (e)
					{
					case '"': out += '"'; break;
					case '\\': out += '\\'; break;
					case '/': out += '/'; break;
					case 'b': out += '\b'; break;
					case 'f': out += '\f'; break;
					case 'n': out += '\n'; break;
					case 'r': out += '\r'; break;
					case 't': out += '\t'; break;
					case 'u':
					{
						uint32_t cp = 0;

						if (!hex4(cp))
						{
							return fail("a bad \\u escape");
						}

						if (cp >= 0xd800 && cp <= 0xdbff)
						{
							uint32_t lo = 0;
							const std::size_t keep = at;
							bool pair = at + 1 < s.size() && s[at] == '\\' && s[at + 1] == 'u';

							if (pair)
							{
								at += 2;
								pair = hex4(lo) && lo >= 0xdc00 && lo <= 0xdfff;
							}

							if (pair)
							{
								cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
							}
							else
							{
								at = keep;
								cp = 0xfffd;
							}
						}
						else if (cp >= 0xdc00 && cp <= 0xdfff)
						{
							cp = 0xfffd;
						}

						utf8(out, cp);
						break;
					}
					default: return fail("a bad escape");
					}
				}

				return fail("an unfinished string");
			}

			bool number(std::string& out)
			{
				const std::size_t start = at;

				if (at < s.size() && s[at] == '-')
					at++;

				if (at >= s.size() || s[at] < '0' || s[at] > '9')
					return fail("a bad number");

				if (s[at] == '0')
					at++;
				else
					while (at < s.size() && s[at] >= '0' && s[at] <= '9')
						at++;

				if (at < s.size() && s[at] == '.')
				{
					at++;

					if (at >= s.size() || s[at] < '0' || s[at] > '9')
						return fail("a bad number");

					while (at < s.size() && s[at] >= '0' && s[at] <= '9')
						at++;
				}

				if (at < s.size() && (s[at] == 'e' || s[at] == 'E'))
				{
					at++;

					if (at < s.size() && (s[at] == '+' || s[at] == '-'))
						at++;

					if (at >= s.size() || s[at] < '0' || s[at] > '9')
						return fail("a bad number");

					while (at < s.size() && s[at] >= '0' && s[at] <= '9')
						at++;
				}

				out.assign(s.substr(start, at - start));
				return true;
			}

			bool literal(std::string_view w)
			{
				if (s.substr(at, w.size()) != w)
					return fail("an unexpected character");

				at += w.size();
				return true;
			}

			// A value; `kind` gets 's' (string), 'n' (number), 'b' (true/false), 'z' (null), 'o' or 'a' (object or array, read and left).
			bool value(std::string& out, char& kind)
			{
				ws();

				if (at >= s.size())
					return fail("an unexpected end");

				const char c = s[at];

				if (c == '"')
				{
					kind = 's';
					return string(out);
				}

				if (c == '-' || (c >= '0' && c <= '9'))
				{
					kind = 'n';
					return number(out);
				}

				if (c == 't' || c == 'f')
				{
					kind = 'b';
					out = c == 't' ? "true" : "false";
					return literal(out);
				}

				if (c == 'n')
				{
					kind = 'z';
					return literal("null");
				}

				if (c == '{' || c == '[')
				{
					kind = c == '{' ? 'o' : 'a';

					if (++depth > 32)
						return fail("nested too deep");

					const char close = c == '{' ? '}' : ']';
					at++;
					ws();

					if (at < s.size() && s[at] == close)
					{
						at++;
						depth--;
						return true;
					}

					for (;;)
					{
						std::string ignored;
						char k = 0;

						if (close == '}')
						{
							ws();

							if (at >= s.size() || s[at] != '"' || !string(ignored))
								return fail("expected a member name");

							ws();

							if (at >= s.size() || s[at] != ':')
								return fail("expected ':'");

							at++;
							ignored.clear();
						}

						if (!value(ignored, k))
							return false;

						ws();

						if (at < s.size() && s[at] == ',')
						{
							at++;
							continue;
						}

						if (at < s.size() && s[at] == close)
						{
							at++;
							depth--;
							return true;
						}

						return fail("expected ',' or the end of a list");
					}
				}

				return fail("an unexpected character");
			}
		};

		inline bool parse_int(const std::string& text, long long low, long long high, long long& out)
		{
			if (text.empty() || text.size() > 12)
				return false;

			std::size_t i = text[0] == '-' ? 1 : 0;

			if (i == text.size())
				return false;

			long long v = 0;

			for (; i < text.size(); i++)
			{
				if (text[i] < '0' || text[i] > '9')
					return false; // a fraction or an exponent: not an integer

				v = v * 10 + (text[i] - '0');
			}

			v = text[0] == '-' ? -v : v;

			if (v < low || v > high)
				return false;

			out = v;
			return true;
		}

		// "1.0", "1.0.1", "2.13": 2 or 3 numbers of 1-4 digits, no leading zero, joined by dots.
		inline bool version_ok(std::string_view v)
		{
			int parts = 0;
			std::size_t i = 0;

			while (true)
			{
				const std::size_t from = i;

				while (i < v.size() && v[i] >= '0' && v[i] <= '9')
					i++;

				if (i == from || i - from > 4 || (v[from] == '0' && i - from > 1))
					return false;

				parts++;

				if (i == v.size())
					return parts >= 2 && parts <= 3;

				if (v[i] != '.' || parts == 3)
					return false;

				i++;
			}
		}

		inline bool build_ok(std::string_view b)
		{
			if (b.size() < 3 || b.substr(0, 2) != "TB")
				return false;

			std::size_t i = 2;

			for (int part = 0; part < 2; part++)
			{
				if (i >= b.size() || b[i] < '0' || b[i] > '9' || (b[i] == '0' && i + 1 < b.size() && b[i + 1] >= '0' && b[i + 1] <= '9'))
					return false;

				while (i < b.size() && b[i] >= '0' && b[i] <= '9')
					i++;

				if (i == b.size())
					return true;

				if (b[i] != '.' || part == 1)
					return false;

				i++;
			}

			return false;
		}
	}

	// latest.json taken apart and checked; false with `error` (English, for the log and the toast) when it is not a usable manifest.
	inline bool parse_manifest(std::string_view json, manifest& out, std::string& error)
	{
		out = {};
		detail::json_reader r;
		r.s = json;
		r.ws();

		if (r.at >= json.size() || json[r.at] != '{')
		{
			error = "latest.json isn't a JSON object";
			return false;
		}

		r.at++;
		r.ws();
		std::string build, number, hotfix, zip, size, sha256, notes, version;
		char k_build = 0, k_number = 0, k_hotfix = 0, k_zip = 0, k_size = 0, k_sha = 0, k_notes = 0, k_version = 0;
		bool closed = r.at < json.size() && json[r.at] == '}';

		if (closed)
			r.at++;

		while (!closed)
		{
			std::string key, text;
			char kind = 0;
			r.ws();

			if (r.at >= json.size() || json[r.at] != '"' || !r.string(key))
			{
				error = "latest.json can't be read (" + (r.error.empty() ? std::string("expected a member name") : r.error) + ")";
				return false;
			}

			r.ws();

			if (r.at >= json.size() || json[r.at] != ':')
			{
				error = "latest.json can't be read (expected ':')";
				return false;
			}

			r.at++;

			if (!r.value(text, kind))
			{
				error = "latest.json can't be read (" + r.error + ")";
				return false;
			}

			const auto keep = [&](std::string& v, char& k)
			{
				v = std::move(text);
				k = kind;
			};

			if (key == "build")
				keep(build, k_build);
			else if (key == "number")
				keep(number, k_number);
			else if (key == "hotfix")
				keep(hotfix, k_hotfix);
			else if (key == "zip")
				keep(zip, k_zip);
			else if (key == "size")
				keep(size, k_size);
			else if (key == "sha256")
				keep(sha256, k_sha);
			else if (key == "notes")
				keep(notes, k_notes);
			else if (key == "version")
				keep(version, k_version);

			r.ws();

			if (r.at < json.size() && json[r.at] == ',')
			{
				r.at++;
				continue;
			}

			if (r.at < json.size() && json[r.at] == '}')
			{
				r.at++;
				break;
			}

			error = "latest.json can't be read (expected ',' or '}')";
			return false;
		}

		r.ws();

		if (r.at != json.size())
		{
			error = "latest.json can't be read (extra data after the object)";
			return false;
		}

		long long n = 0, h = 0, bytes = 0;

		if (k_build != 's' || build.size() > 32 || !detail::build_ok(build))
		{
			error = "latest.json has no usable build name (TB<number>)";
			return false;
		}

		if (k_number != 'n' || !detail::parse_int(number, 1, 99999, n))
		{
			error = "latest.json has no usable build number";
			return false;
		}

		if (k_hotfix != 0 && k_hotfix != 'z' && (k_hotfix != 'n' || !detail::parse_int(hotfix, 0, 9999, h)))
		{
			error = "latest.json's hotfix isn't a number";
			return false;
		}

		if (build_name(static_cast<int>(n), static_cast<int>(h)) != build)
		{
			error = "latest.json says " + build + ", but its number and hotfix make " + build_name(static_cast<int>(n), static_cast<int>(h));
			return false;
		}

		if (k_zip != 's' || zip.compare(0, 8, "https://") != 0 || zip.size() >= 2048)
		{
			error = "latest.json's zip isn't an https:// address";
			return false;
		}

		for (const char c : zip)
		{
			if (static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) >= 0x7f)
			{
				error = "latest.json's zip address has a character that isn't allowed";
				return false;
			}
		}

		if (k_size != 'n' || !detail::parse_int(size, 1024, 1ll << 30, bytes))
		{
			error = "latest.json's size isn't plausible";
			return false;
		}

		bool hex = k_sha == 's' && sha256.size() == 64;

		for (char& c : sha256)
		{
			hex = hex && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
			c = (c >= 'A' && c <= 'F') ? static_cast<char>(c - 'A' + 'a') : c;
		}

		if (!hex)
		{
			error = "latest.json gives no SHA-256 for the zip";
			return false;
		}

		out.build = build;
		out.number = static_cast<int>(n);
		out.hotfix = static_cast<int>(h);
		out.zip = zip;
		out.size = static_cast<uint64_t>(bytes);
		out.sha256 = sha256;
		out.notes = k_notes == 's' ? notes : std::string();
		out.version = k_version == 's' && detail::version_ok(version) ? version : std::string();
		return true;
	}

	// The address in config/update-url.txt (for testing another latest.json): its first line that is not empty or a # comment, when it is an
	// https:// address; empty otherwise.
	inline std::string url_from_override(std::string_view text)
	{
		while (!text.empty())
		{
			const std::size_t eol = text.find('\n');
			std::string_view line = text.substr(0, eol);
			text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 1);

			while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || static_cast<unsigned char>(line.front()) == 0xef ||
				static_cast<unsigned char>(line.front()) == 0xbb || static_cast<unsigned char>(line.front()) == 0xbf))
			{
				line.remove_prefix(1); // (and a UTF-8 byte order mark)
			}

			while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r'))
			{
				line.remove_suffix(1);
			}

			if (line.empty() || line.front() == '#')
			{
				continue;
			}

			if (line.size() < 2048 && line.compare(0, 8, "https://") == 0 &&
				line.find_first_of(std::string_view(" \t\"'<>\\\x7f", 8)) == std::string_view::npos)
			{
				return std::string(line);
			}

			return {};
		}

		return {};
	}

	// ---- the installer's launch block (tools/ps5/installer/src/launch.h) ----

	constexpr char k_launch_marker[] = "PS5SX3-INSTALLER-LAUNCH-1";
	constexpr uint32_t k_launch_magic = 0x31495850; // "PXI1"
	constexpr uint32_t k_launch_relaunch = 1;       // start PS5SX3 again once the install is done (or there was none)
	constexpr std::size_t k_launch_size = 568;
	constexpr std::size_t k_launch_url = 512;

	struct launch_args
	{
		bool relaunch = true;
		int32_t app_pid = 0;
		int32_t app_build = 0;
		int32_t app_hotfix = 0;
		std::string manifest_url; // empty: the installer's own
	};

	// Where the block is in the ELF: the marker, then zeros to the block's end, exactly once. npos when it is not there once.
	inline std::size_t find_launch_block(const std::vector<uint8_t>& elf)
	{
		const std::size_t marker = sizeof(k_launch_marker) - 1;
		std::size_t found = std::string_view::npos;

		for (std::size_t i = 0; i + k_launch_size <= elf.size(); i++)
		{
			if (elf[i] != static_cast<uint8_t>(k_launch_marker[0]) || std::memcmp(elf.data() + i, k_launch_marker, marker) != 0)
			{
				continue;
			}

			bool zeros = true;

			for (std::size_t j = i + marker; j < i + k_launch_size && zeros; j++)
			{
				zeros = elf[j] == 0;
			}

			if (zeros)
			{
				if (found != std::string_view::npos)
				{
					return std::string_view::npos; // twice: not the installer this was made for
				}

				found = i;
			}
		}

		return found;
	}

	inline bool fill_launch_block(std::vector<uint8_t>& elf, const launch_args& args, std::string& error)
	{
		if (elf.size() < 64 || std::memcmp(elf.data(), "\x7f" "ELF", 4) != 0)
		{
			error = "the installer isn't an ELF file";
			return false;
		}

		if (args.manifest_url.size() >= k_launch_url)
		{
			error = "the latest.json address is too long for the installer";
			return false;
		}

		const std::size_t at = find_launch_block(elf);

		if (at == std::string_view::npos)
		{
			error = "the installer has no launch block (an installer of another kind?)";
			return false;
		}

		uint8_t* const b = elf.data() + at;
		const auto put32 = [&](std::size_t offset, uint32_t v)
		{
			for (int i = 0; i < 4; i++)
			{
				b[offset + static_cast<std::size_t>(i)] = static_cast<uint8_t>(v >> (8 * i)); // little-endian, as the console
			}
		};

		put32(32, k_launch_magic);
		put32(36, static_cast<uint32_t>(k_launch_size));
		put32(40, args.relaunch ? k_launch_relaunch : 0);
		put32(44, static_cast<uint32_t>(args.app_pid));
		put32(48, static_cast<uint32_t>(args.app_build));
		put32(52, static_cast<uint32_t>(args.app_hotfix));
		std::memcpy(b + 56, args.manifest_url.data(), args.manifest_url.size());
		return true;
	}
}
