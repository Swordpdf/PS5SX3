// RPCS3-PS5 (m81): the cheat files' reader and the code interpreter (see ps5_cheats.h).
//
// What Artemis PS3 does (ArtemisPS3-PRX/main.c, ArtemisPS3-GUI/src/codes.c) is kept where a file relies on it, with these differences,
// all for files that would otherwise do harm: hexadecimal in any case (Artemis misreads lower case), an empty line is not an entry's name,
// a pointer (6) that reads nothing or 0 skips the line that would have used it (Artemis lets that line write at its own address), a
// float (2) is 4 bytes whatever the length of its text, a copy (A1) keeps all its bytes, and D / E skip whole codes: a skipped 4 or B
// takes its second line with it.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_cheats.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace
{
	constexpr usz max_bytes = 4096;          // the most bytes one code writes or compares
	constexpr u32 max_count = 0x10'0000;     // the most writes of a 4, bytes of an A1 or an F
	constexpr u32 max_range = 0x2000'0000;   // the most bytes a B searches (512 MiB: all the PS3's main memory)

	std::string trim(const std::string& s)
	{
		usz a = 0, b = s.size();

		while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
		{
			a++;
		}

		while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
		{
			b--;
		}

		return s.substr(a, b - a);
	}

	std::string lower(std::string s)
	{
		for (char& c : s)
		{
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}

		return s;
	}

	// The lines of a text, without their ends ("\n" or "\r\n"); nothing after the last line end.
	std::vector<std::string> lines_of(const std::string& text)
	{
		std::vector<std::string> out;

		for (usz at = 0; at < text.size();)
		{
			usz nl = text.find('\n', at);
			nl = nl == umax ? text.size() : nl;
			std::string line = text.substr(at, nl - at);

			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}

			out.push_back(std::move(line));
			at = nl + 1;
		}

		return out;
	}

	// "a\tb\t\tc" -> {"a", "b", "", "c"}
	std::vector<std::string> split_tabs(const std::string& line)
	{
		std::vector<std::string> out;

		for (usz at = 0;;)
		{
			const usz tab = line.find('\t', at);
			out.push_back(line.substr(at, tab == umax ? umax : tab - at));

			if (tab == umax)
			{
				return out;
			}

			at = tab + 1;
		}
	}

	std::vector<std::string> words_of(const std::string& line)
	{
		std::vector<std::string> out;
		usz i = 0;

		while (i < line.size())
		{
			while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i])))
			{
				i++;
			}

			const usz start = i;

			while (i < line.size() && !std::isspace(static_cast<unsigned char>(line[i])))
			{
				i++;
			}

			if (i > start)
			{
				out.push_back(line.substr(start, i - start));
			}
		}

		return out;
	}

	bool is_hex(const std::string& s)
	{
		return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
	}

	// "0032F7F8" -> 0x0032f7f8; false when it is not 1 to 8 hex digits.
	bool hex_word(const std::string& s, u32& out)
	{
		if (!is_hex(s) || s.size() > 8)
		{
			return false;
		}

		out = static_cast<u32>(std::strtoul(s.c_str(), nullptr, 16));
		return true;
	}

	// "3F800000" -> {0x3f, 0x80, 0x00, 0x00}; false for an odd number of digits or too many.
	bool hex_bytes(const std::string& s, std::vector<u8>& out)
	{
		if (!is_hex(s) || s.size() % 2 || s.size() / 2 > max_bytes)
		{
			return false;
		}

		out.clear();

		for (usz i = 0; i < s.size(); i += 2)
		{
			out.push_back(static_cast<u8>(std::strtoul(s.substr(i, 2).c_str(), nullptr, 16)));
		}

		return true;
	}

	const char* const types = "01246ABCDEF";

	char type_of(const std::string& first_word)
	{
		return static_cast<char>(std::toupper(static_cast<unsigned char>(first_word[0])));
	}

	// Whether a line of an entry is a code (or the second line of one): "<hex> <hex> <something>", or a text (1) or float (2) code.
	bool looks_like_code(const std::string& line)
	{
		const std::vector<std::string> w = words_of(line);

		// (The second word is longer than an address in a B's second line: the bytes to find.)
		if (w.size() < 3 || !is_hex(w[0]) || !is_hex(w[1]))
		{
			return false;
		}

		const char t = type_of(w[0]);
		return t == '1' || t == '2' || (w.size() == 3 && is_hex(w[2]));
	}

	// The entry's options filled in with the chosen values.
	std::string fill_options(const std::string& line, const std::vector<ps5::cheats::option>& options)
	{
		std::string out;
		usz i = 0;

		while (i < line.size())
		{
			if (line[i] != 'Z')
			{
				out += line[i++];
				continue;
			}

			usz n = 0;

			while (i + n < line.size() && line[i + n] == 'Z')
			{
				n++;
			}

			const auto found = std::find_if(options.begin(), options.end(), [n](const ps5::cheats::option& o) { return o.zeds == n; });

			if (found != options.end() && !found->values.empty())
			{
				out += found->values[std::min(found->selected, found->values.size() - 1)];
			}
			else
			{
				out.append(n, 'Z');
			}

			i += n;
		}

		return out;
	}

	// Takes the option tags ("[ZZ]01=Red;02=Blue[/ZZ]") out of an entry's lines, into `options`.
	void take_options(std::vector<std::string>& lines, std::vector<ps5::cheats::option>& options, std::vector<std::string>& warnings, const std::string& where)
	{
		// The entry's lines as one text: a tag may go over two lines ("[Z]" on one, its choices on the next).
		std::string line;

		for (const std::string& l : lines)
		{
			line += l + "\n";
		}

		{
			for (usz from = 0;;)
			{
				const usz open = line.find("[Z", from);

				if (open == umax)
				{
					break;
				}

				usz n = 0;

				while (open + 1 + n < line.size() && line[open + 1 + n] == 'Z')
				{
					n++;
				}

				const usz body = open + 1 + n;

				if (body >= line.size() || line[body] != ']')
				{
					from = open + 1;
					continue;
				}

				const usz close = line.find("[/Z", body);
				const usz end = close == umax ? umax : line.find(']', close);

				if (end == umax)
				{
					warnings.push_back(where + ": an option tag \"[" + std::string(n, 'Z') + "]\" has no \"[/" + std::string(n, 'Z') + "]\": left as it is");
					break;
				}

				ps5::cheats::option o;
				o.zeds = n;
				const std::string content = line.substr(body + 1, close - body - 1);
				usz at = 0;

				while (at <= content.size())
				{
					usz semi = content.find(';', at);

					if (semi == umax)
					{
						semi = content.size();
					}

					const std::string item = trim(content.substr(at, semi - at));

					if (!item.empty())
					{
						const usz eq = item.find('=');
						o.values.push_back(trim(item.substr(0, eq)));
						o.labels.push_back(eq == umax ? o.values.back() : trim(item.substr(eq + 1)));
					}

					at = semi + 1;
				}

				if (o.values.empty())
				{
					warnings.push_back(where + ": an option tag with no choices: left out");
				}
				else if (std::any_of(options.begin(), options.end(), [n](const ps5::cheats::option& x) { return x.zeds == n; }))
				{
					warnings.push_back(where + ": a second option with " + std::to_string(n) + " Z: left out (the first one is used)");
				}
				else
				{
					options.push_back(std::move(o));
				}

				line.erase(open, end + 1 - open);
				from = open;
			}
		}

		lines.clear();

		for (usz at = 0; at < line.size();)
		{
			const usz nl = line.find('\n', at);
			lines.push_back(line.substr(at, nl - at));
			at = nl + 1;
		}
	}

	struct entry_reader
	{
		std::vector<ps5::cheats::cheat>& out;
		std::vector<std::string>& warnings;
		const std::string& file;

		entry_reader(std::vector<ps5::cheats::cheat>& out_, std::vector<std::string>& warnings_, const std::string& file_)
			: out(out_), warnings(warnings_), file(file_)
		{
		}

		bool open = false;
		bool old_format = false;
		usz line_no = 0;           // lines of the entry so far
		usz first_line = 0;        // where it starts in the file (for the warnings)
		std::string name;
		std::string flag;
		std::vector<std::string> body;

		void start(bool old, usz at)
		{
			open = true;
			old_format = old;
			line_no = 0;
			first_line = at;
			name.clear();
			flag.clear();
			body.clear();
		}

		void add(const std::string& line, usz at)
		{
			if (!open)
			{
				start(false, at);
			}

			const usz name_line = old_format ? 1 : 0;
			const usz flag_line = old_format ? 0 : 1;

			if (line_no == name_line)
			{
				name = line;
			}
			else if (line_no == flag_line && !looks_like_code(line))
			{
				flag = line;
			}
			else if (line_no == flag_line)
			{
				// No flag line: the code is kept (Artemis would take it for the flag), and the entry is written once.
				body.push_back(line);
			}
			else
			{
				body.push_back(line);
			}

			line_no++;
		}

		void finish()
		{
			if (!open)
			{
				return;
			}

			open = false;
			const std::string where = file + ":" + std::to_string(first_line) + (name.empty() ? std::string() : " \"" + name + "\"");

			ps5::cheats::cheat c;
			c.name = name;
			c.file = file;
			c.constant = !flag.empty() && (flag[0] == '1' || flag[0] == 'T' || flag[0] == 't');
			take_options(body, c.options, warnings, where);

			for (const std::string& raw : body)
			{
				const std::string line = trim(raw);

				if (line.empty())
				{
					continue;
				}

				if (looks_like_code(fill_options(line, c.options)))
				{
					c.codes.push_back(line);
				}
				else if (c.note.empty() && c.codes.empty())
				{
					c.note = line;
				}
				else if (!c.codes.empty() && is_hex(words_of(line)[0]))
				{
					warnings.push_back(where + ": \"" + line + "\" is not a code: left out");
				}
			}

			if (c.name.empty())
			{
				warnings.push_back(where + ": an entry with no name: left out");
				return;
			}

			if (c.codes.empty())
			{
				// An entry of text only ("Alternative Names", "File Info": the database's notes about a file) is left out quietly.
				if (std::any_of(body.begin(), body.end(), [](const std::string& l) { const auto w = words_of(l); return !w.empty() && is_hex(w[0]); }))
				{
					warnings.push_back(where + ": no codes: left out");
				}

				return;
			}

			std::vector<ps5::cheats::op> ops;
			std::string error;

			if (!ps5::cheats::compile(c, ops, error))
			{
				warnings.push_back(where + ": " + error + ": left out");
				return;
			}

			out.push_back(std::move(c));
		}
	};

	// "4 00A2B3C0 00000001" + "00000001 00000004 0000000A", "B 00010000 04000000" + "B 7C00.. 7C00..": the second line's three words.
	bool second_line(const std::vector<std::string>& lines, usz i, std::vector<std::string>& w)
	{
		if (i + 1 >= lines.size())
		{
			return false;
		}

		w = words_of(lines[i + 1]);
		return w.size() == 3 && is_hex(w[0]) && is_hex(w[1]) && is_hex(w[2]);
	}

	u32 be32(const u8* p)
	{
		return (u32{p[0]} << 24) | (u32{p[1]} << 16) | (u32{p[2]} << 8) | u32{p[3]};
	}

	// A value of 1 to 8 bytes plus `add` (big-endian, wrapping at its size); a longer one is left as it is.
	void add_to(std::vector<u8>& v, u64 add)
	{
		if (v.empty() || v.size() > 8)
		{
			return;
		}

		u64 x = 0;

		for (u8 b : v)
		{
			x = (x << 8) | b;
		}

		x += add;

		for (usz i = v.size(); i-- > 0;)
		{
			v[i] = static_cast<u8>(x);
			x >>= 8;
		}
	}
}

namespace ps5::cheats
{
	void parse(const std::string& text_in, const std::string& file, std::vector<cheat>& out, std::vector<std::string>& warnings)
	{
		// The comments go first ("/* ... */", over several lines if they like).
		std::string text;
		text.reserve(text_in.size());

		for (usz i = 0; i < text_in.size();)
		{
			if (text_in.compare(i, 2, "/*") == 0)
			{
				const usz end = text_in.find("*/", i + 2);

				// The line breaks inside stay, so that the warnings' line numbers are the file's.
				const usz stop = end == umax ? text_in.size() : end + 2;
				text.append(static_cast<usz>(std::count(text_in.begin() + i, text_in.begin() + stop, '\n')), '\n');
				i = stop;
				continue;
			}

			text += text_in[i++];
		}

		entry_reader reader{out, warnings, file};
		usz line_no = 0;

		for (usz at = 0; at <= text.size();)
		{
			usz nl = text.find('\n', at);

			if (nl == umax)
			{
				nl = text.size();
			}

			std::string line = trim(text.substr(at, nl - at));
			at = nl + 1;
			line_no++;

			// A UTF-8 byte order mark on the first line.
			if (line_no == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0)
			{
				line = trim(line.substr(3));
			}

			if (line.empty())
			{
				continue;
			}

			if (line[0] == '#' || (line[0] == '}' && reader.old_format))
			{
				reader.finish();
				continue;
			}

			if (line[0] == '{')
			{
				reader.finish();
				reader.start(true, line_no);
				line = trim(line.substr(1));

				if (line.empty())
				{
					continue;
				}
			}

			reader.add(line, line_no);
		}

		// The last entry of a file without a "#" after it.
		reader.finish();
	}

	bool compile(const cheat& c, std::vector<op>& out, std::string& error)
	{
		out.clear();
		std::vector<std::string> lines;

		for (const std::string& code : c.codes)
		{
			lines.push_back(fill_options(code, c.options));
		}

		for (usz i = 0; i < lines.size(); i++)
		{
			const std::string& line = lines[i];
			const std::vector<std::string> w = words_of(line);
			const auto fail = [&](const char* why)
			{
				error = "\"" + line + "\": " + why;
				return false;
			};

			if (w.size() < 3 || !is_hex(w[0]))
			{
				return fail("not a code");
			}

			if (!std::strchr(types, type_of(w[0])))
			{
				return fail("a type Artemis does not run (0, 1, 2, 4, 6, A, B, D, E and F are)");
			}

			op o;
			o.type = type_of(w[0]);

			if (w[0].size() > 1 && !hex_word(w[0].substr(1), o.arg))
			{
				return fail("the digits after the type are not a number");
			}

			if (!hex_word(w[1], o.address))
			{
				return fail("the address is not 1 to 8 hex digits");
			}

			// What follows the address (a text code's text keeps its spaces).
			const usz after = line.find(w[1], line.find(w[0]) + w[0].size()) + w[1].size();
			const std::string rest = trim(line.substr(after));

			if (o.type != '1' && w.size() != 3)
			{
				return fail("one value after the address");
			}

			switch (o.type)
			{
			case '0':
			case 'D':
			case 'E':
				if (!hex_bytes(rest, o.bytes) || o.bytes.empty())
				{
					return fail("the value is not whole bytes in hex");
				}

				if (o.type == '0' && o.arg > 3)
				{
					return fail("0 takes 0 (write), 1 (OR), 2 (AND) or 3 (XOR) after it");
				}

				break;
			case '1':
				if (rest.size() > max_bytes)
				{
					return fail("the text is too long");
				}

				o.bytes.assign(rest.begin(), rest.end());
				break;
			case '2':
			{
				char* end = nullptr;
				const float f = static_cast<float>(std::strtod(rest.c_str(), &end));

				if (!end || *end)
				{
					return fail("the value is not a number");
				}

				const u32 bits = std::bit_cast<u32>(f);
				o.bytes = {static_cast<u8>(bits >> 24), static_cast<u8>(bits >> 16), static_cast<u8>(bits >> 8), static_cast<u8>(bits)};
				break;
			}
			case '4':
			{
				std::vector<std::string> w2;

				if (!hex_bytes(rest, o.bytes) || o.bytes.empty())
				{
					return fail("the value is not whole bytes in hex");
				}

				if (!second_line(lines, i, w2) || !hex_word(w2[0], o.value_step) || !hex_word(w2[1], o.address_step) || !hex_word(w2[2], o.count))
				{
					return fail("needs a second line \"<value step> <address step> <count>\"");
				}

				if (o.count > max_count)
				{
					return fail("too many writes");
				}

				i++;
				break;
			}
			case '6':
				if (!hex_word(rest, o.word))
				{
					return fail("the offset is not 1 to 8 hex digits");
				}

				break;
			case 'A':
				if (o.arg != 1 && o.arg != 2)
				{
					return fail("A1 (copy) or A2 (paste)");
				}

				if (!hex_word(rest, o.word) || o.word > max_count || (o.arg == 1 && o.word == 0))
				{
					return fail("the count is not a number of 1 to 0x100000");
				}

				break;
			case 'B':
			{
				std::vector<std::string> w2;

				if (!hex_word(rest, o.word))
				{
					return fail("the end address is not 1 to 8 hex digits");
				}

				if (!second_line(lines, i, w2) || !hex_bytes(w2[1], o.bytes) || !hex_bytes(w2[2], o.bytes2) || o.bytes.empty() || o.bytes2.empty())
				{
					return fail("needs a second line \"B <bytes to find> <bytes that replace them>\"");
				}

				if ((o.word > o.address ? o.word - o.address : o.address - o.word) > max_range)
				{
					return fail("searches more than 512 MiB");
				}

				i++;
				break;
			}
			case 'F':
				if (!hex_word(rest, o.word))
				{
					return fail("the destination is not 1 to 8 hex digits");
				}

				if (o.arg == 0 || o.arg > max_count)
				{
					return fail("F needs the number of bytes after it (at most 0x100000)");
				}

				break;
			case 'C':
				// Artemis reads C codes and does nothing with them.
				continue;
			default:
				break;
			}

			out.push_back(std::move(o));
		}

		return true;
	}

	run_result run(const std::vector<op>& ops, memory& mem, bool first, const std::function<bool(u32, u32)>& keep_out)
	{
		run_result r;
		std::optional<u32> pointer;   // the address a 6 gave the next code
		bool pointer_failed = false;  // ... or that it read nothing: the next code is not run
		u64 skip = 0;                 // lines a D / E left out (a 4 and a B are two)
		std::vector<u8> clipboard;    // A1's bytes
		std::vector<u8> buffer;

		// Writes the bytes when they are not there already. PS5SX3 TB18.5: `fixed`, at an address the file gives (not a pointer's, not
		// a match a B found): bytes `keep_out` names are not changed (counted in `withheld`).
		const auto put = [&](u32 address, const u8* data, usz size, bool fixed)
		{
			buffer.resize(size);

			if (!mem.read(address, buffer.data(), static_cast<u32>(size)))
			{
				r.missed++;
				return;
			}

			if (std::memcmp(buffer.data(), data, size) == 0)
			{
				return;
			}

			if (fixed && keep_out && keep_out(address, static_cast<u32>(size)))
			{
				r.withheld++;
				return;
			}

			if (mem.write(address, data, static_cast<u32>(size)))
			{
				r.writes++;
			}
			else
			{
				r.missed++;
			}
		};

		for (const op& o : ops)
		{
			const u64 lines = o.type == '4' || o.type == 'B' ? 2 : 1;

			if (skip)
			{
				skip = skip > lines ? skip - lines : 0;
				r.skipped++;
				pointer.reset();
				continue;
			}

			if (pointer_failed)
			{
				// The code that would have used the pointer (a 6 after it fails too: its own pointer is in nothing).
				pointer_failed = o.type == '6';
				r.missed++;
				continue;
			}

			// (TB18.5: an address the file gives, not one a 6 before it gave.)
			const bool fixed = !pointer;
			const u32 address = pointer.value_or(o.address);
			pointer.reset();

			switch (o.type)
			{
			case '0':
			{
				if (o.arg == 0)
				{
					put(address, o.bytes.data(), o.bytes.size(), fixed);
					break;
				}

				std::vector<u8> now(o.bytes.size());

				if (!mem.read(address, now.data(), static_cast<u32>(now.size())))
				{
					r.missed++;
					break;
				}

				for (usz i = 0; i < now.size(); i++)
				{
					now[i] = o.arg == 1 ? (now[i] | o.bytes[i]) : o.arg == 2 ? (now[i] & o.bytes[i]) : (now[i] ^ o.bytes[i]);
				}

				put(address, now.data(), now.size(), fixed);
				break;
			}
			case '1':
			case '2':
				put(address, o.bytes.data(), o.bytes.size(), fixed);
				break;
			case '4':
			{
				std::vector<u8> value = o.bytes;

				for (u32 n = 0; n < o.count; n++)
				{
					put(static_cast<u32>(address + u64{n} * o.address_step), value.data(), value.size(), fixed);
					add_to(value, o.value_step);
				}

				break;
			}
			case '6':
			{
				u8 p[4];

				if (!mem.read(address, p, 4) || be32(p) == 0)
				{
					pointer_failed = true;
					r.missed++;
					break;
				}

				pointer = static_cast<u32>(be32(p) + o.word);
				break;
			}
			case 'A':
				if (o.arg == 1)
				{
					clipboard.resize(o.word);

					if (!mem.read(address, clipboard.data(), o.word))
					{
						clipboard.clear();
						r.missed++;
					}
				}
				else if (!clipboard.empty())
				{
					put(address, clipboard.data(), clipboard.size(), fixed);
				}

				break;
			case 'B':
			{
				if (!first)
				{
					break;
				}

				const u32 from = std::min(address, o.word);
				const u32 to = std::max(address, o.word);
				const usz n = o.bytes.size();
				u32 found = 0;

				// A pointer (6) gave the start: compile() bounded the file's own start address, not this one.
				if (to - from > max_range)
				{
					r.missed++;
					break;
				}

				// Page by page (a page that is not there ends the run of memory a match may span); a match may cross into the next page.
				std::vector<u8> window;   // the bytes from `window_at` on
				u32 window_at = from;
				u8 page[4096];

				for (u64 a = from & ~u64{4095}; a < to && !(o.arg && found >= o.arg); a += 4096)
				{
					if (!mem.read(static_cast<u32>(a), page, 4096))
					{
						window.clear();
						window_at = static_cast<u32>(std::min<u64>(a + 4096, to));
						continue;
					}

					const usz lo = a < from ? from - a : 0;

					if (window.empty())
					{
						window_at = static_cast<u32>(a + lo);
					}

					window.insert(window.end(), page + lo, page + 4096);
					usz i = 0;

					while (i + n <= window.size() && u64{window_at} + i + n <= to)
					{
						if (std::memcmp(window.data() + i, o.bytes.data(), n) != 0)
						{
							i++;
							continue;
						}

						put(static_cast<u32>(window_at + i), o.bytes2.data(), o.bytes2.size(), false);

						// The window is the bytes as they were read: the replacement's own bytes are not searched again.
						i += std::max(n, o.bytes2.size());

						if (o.arg && ++found >= o.arg)
						{
							break;
						}
					}

					// What a match starting later may still need.
					const usz keep = std::min(window.size() - std::min(i, window.size()), n - 1);
					window.erase(window.begin(), window.end() - keep);
					window_at = static_cast<u32>(a + 4096 - keep);
				}

				break;
			}
			case 'D':
			case 'E':
			{
				std::vector<u8> now(o.bytes.size());
				bool hold = mem.read(address, now.data(), static_cast<u32>(now.size()));

				for (usz i = 0; hold && i < now.size(); i++)
				{
					hold = o.type == 'D' ? now[i] == o.bytes[i] : (now[i] & o.bytes[i]) == o.bytes[i];
				}

				if (!hold)
				{
					skip += o.arg;
				}

				break;
			}
			case 'F':
			{
				std::vector<u8> bytes(o.arg);

				if (!mem.read(address, bytes.data(), o.arg))
				{
					r.missed++;
					break;
				}

				// (The destination is the file's own address, whatever gave the source.)
				put(o.word, bytes.data(), bytes.size(), true);
				break;
			}
			default:
				break;
			}
		}

		return r;
	}

	std::string title_of(const cheat& c)
	{
		std::string out = c.name;

		for (const option& o : c.options)
		{
			if (!o.labels.empty())
			{
				out += (&o == &c.options.front() ? ": " : ", ") + o.labels[std::min(o.selected, o.labels.size() - 1)];
			}
		}

		return out;
	}

	bool plain_writes(const std::vector<op>& ops)
	{
		return !ops.empty() && std::all_of(ops.begin(), ops.end(), [](const op& o)
		{
			return (o.type == '0' && o.arg == 0) || o.type == '1' || o.type == '2' || o.type == '4';
		});
	}

	std::string version_in(const std::string& name)
	{
		const usz av = lower(name).find(" av");

		if (av != umax)
		{
			if (std::string v = version_in(name.substr(av + 3, 5)); !v.empty())
			{
				return v;
			}
		}

		for (usz i = 0; i + 4 <= name.size(); i++)
		{
			const bool start = i == 0 || !std::isalnum(static_cast<unsigned char>(name[i - 1])) || name[i - 1] == 'v' || name[i - 1] == 'V';

			if (!start || !std::isdigit(static_cast<unsigned char>(name[i])))
			{
				continue;
			}

			usz j = i;

			while (j < name.size() && std::isdigit(static_cast<unsigned char>(name[j])))
			{
				j++;
			}

			if (j - i > 2 || j + 3 > name.size() || name[j] != '.' || !std::isdigit(static_cast<unsigned char>(name[j + 1])) || !std::isdigit(static_cast<unsigned char>(name[j + 2])))
			{
				continue;
			}

			if (j + 3 < name.size() && std::isalnum(static_cast<unsigned char>(name[j + 3])))
			{
				continue;
			}

			return (j - i == 1 ? "0" : "") + name.substr(i, j + 3 - i);
		}

		return {};
	}

	bool is_cheat_file(const std::string& name)
	{
		// PS5SX3 TB9: not macOS's AppleDouble files ("._<name>"), which a Mac writes beside every file it copies to a FAT or exFAT USB drive:
		// they hold the file's Finder data, not its text (a tester's cheats folder had "._Grand Theft Auto IV BLES00229 01.08 PS5SX3.ncl").
		if (name.starts_with("._"))
		{
			return false;
		}

		const std::string l = lower(name);
		return l.ends_with(".ncl") || l.ends_with(".txt");
	}

	bool is_game_file(const std::string& name, const std::string& title)
	{
		return is_cheat_file(name) && !title.empty() && lower(name).find(lower(title)) != umax;
	}

	bool shipped_file_applies(const std::string& name, const std::string& version)
	{
		const std::string v = version_in(name.substr(0, name.rfind('.')));
		return v.empty() || v == version;
	}

	std::string made_for(const std::string& name, const std::string& version, bool shipped)
	{
		const std::string v = version_in(name.substr(0, name.rfind('.')));
		return shipped || v.empty() || version.empty() || v == version ? std::string{} : v;
	}

	std::vector<source> merge_sources(const std::vector<source>& own, const std::vector<source>& shipped, std::vector<std::string>& replaced)
	{
		std::vector<source> out = own;

		for (const source& s : shipped)
		{
			if (std::any_of(own.begin(), own.end(), [&](const source& o) { return lower(o.name) == lower(s.name); }))
			{
				replaced.push_back(s.name);
				continue;
			}

			out.push_back(s);
		}

		// By name, the person's file first where two have one name (their own folder's and their game folder's).
		std::stable_sort(out.begin(), out.end(), [](const source& a, const source& b) { return a.name < b.name; });
		return out;
	}

	std::vector<entry_key> parse_defaults(const std::string& text, std::vector<std::string>& warnings)
	{
		std::vector<entry_key> out;
		usz line_no = 0;

		for (usz at = 0; at < text.size();)
		{
			usz nl = text.find('\n', at);
			nl = nl == umax ? text.size() : nl;
			std::string line = text.substr(at, nl - at);
			at = nl + 1;
			line_no++;

			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}

			if (line_no == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0)
			{
				line.erase(0, 3);
			}

			if (trim(line).empty() || trim(line)[0] == '#')
			{
				continue;
			}

			const usz tab = line.find('\t');

			if (tab == umax || trim(line.substr(0, tab)).empty() || trim(line.substr(tab + 1)).empty())
			{
				warnings.push_back("on_by_default.tsv:" + std::to_string(line_no) + ": not \"<file name><tab><entry name>\": left out");
				continue;
			}

			out.push_back({trim(line.substr(0, tab)), trim(line.substr(tab + 1))});
		}

		return out;
	}

	std::vector<std::string> mark_shipped(std::vector<cheat>& entries, const std::string& file, const std::vector<entry_key>& defaults)
	{
		std::vector<std::string> missing;

		for (cheat& c : entries)
		{
			c.shipped = true;
		}

		for (const entry_key& k : defaults)
		{
			if (lower(k.file) != lower(file))
			{
				continue;
			}

			bool found = false;

			for (cheat& c : entries)
			{
				if (c.name == k.name)
				{
					c.default_on = true;
					found = true;
				}
			}

			if (!found)
			{
				missing.push_back(k.name);
			}
		}

		return missing;
	}

	std::vector<saved> parse_state(const std::string& text, const std::string& title)
	{
		std::vector<saved> out;

		for (const std::string& raw : lines_of(text))
		{
			const std::vector<std::string> w = split_tabs(raw);

			if (w.size() < 4 || w[0] != title || title.empty())
			{
				continue;
			}

			saved s;
			s.file = w[1];
			s.name = w[2];
			s.on = w[3] == "1";

			if (w.size() > 4 && !w[4].empty())
			{
				for (usz at = 0; at <= w[4].size();)
				{
					usz comma = w[4].find(',', at);
					comma = comma == umax ? w[4].size() : comma;
					s.choices.push_back(static_cast<usz>(std::strtoul(w[4].substr(at, comma - at).c_str(), nullptr, 10)));
					at = comma + 1;
				}
			}

			out.push_back(std::move(s));
		}

		return out;
	}

	std::string write_state(const std::string& text, const std::string& title, const std::vector<saved>& lines)
	{
		std::string out;

		for (const std::string& line : lines_of(text))
		{
			if (!line.empty() && !line.starts_with(title + "\t"))
			{
				out += line + "\n";
			}
		}

		for (const saved& s : lines)
		{
			std::string choices;

			for (usz c : s.choices)
			{
				choices += (choices.empty() ? "" : ",") + std::to_string(c);
			}

			out += title + "\t" + s.file + "\t" + s.name + "\t" + (s.on ? "1" : "0") + "\t" + choices + "\n";
		}

		return out;
	}

	status restore(cheat& c, const std::vector<saved>& lines)
	{
		status st;
		st.on = c.shipped && c.default_on;

		for (const saved& s : lines)
		{
			if (s.file != c.file || s.name != c.name)
			{
				continue;
			}

			st.on = s.on;
			st.chosen = true;

			for (usz i = 0; i < s.choices.size() && i < c.options.size(); i++)
			{
				if (!c.options[i].values.empty())
				{
					c.options[i].selected = std::min<usz>(s.choices[i], c.options[i].values.size() - 1);
				}
			}
		}

		return st;
	}

	bool keeps_line(const cheat& c, const status& s)
	{
		if (c.shipped && c.default_on)
		{
			return s.chosen;
		}

		return s.on || !c.options.empty();
	}

	saved line_of(const cheat& c, bool on)
	{
		saved s;
		s.file = c.file;
		s.name = c.name;
		s.on = on;

		for (const option& o : c.options)
		{
			s.choices.push_back(o.selected);
		}

		return s;
	}

	bool needs_restart(bool on, bool plain, bool wrote_code, bool boot_applied, bool llvm)
	{
		return on ? plain && wrote_code && !boot_applied && llvm : wrote_code || boot_applied;
	}
}
