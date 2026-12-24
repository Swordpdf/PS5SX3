// RPCS3-PS5: iconv for the PS5 build (the console's libc has none).
//
// Converts between:
//   UTF-8; UTF-16, UTF-16BE, UTF-16LE; UCS-2, UCS-2BE, UCS-2LE; UTF-32, UTF-32BE, UTF-32LE; UCS-4, UCS-4BE,
//   UCS-4LE; ASCII; ISO-8859-1; and the single-byte pages in ps5_iconv_tables.inc (ISO-8859-2..16, the DOS
//   and Windows code pages cellL10n names).
// Behaves like glibc on x86-64, which is what RPCS3 gets on Linux: "UTF-16" and "UTF-32" honour a byte order mark
// on input (little-endian without one) and write one followed by little-endian text; "UCS-2" is little-endian and
// "UCS-4" big-endian, neither with a mark. Malformed input fails with EILSEQ, input cut short with EINVAL, a full
// output buffer with E2BIG, and a character the target cannot represent with EILSEQ.
//
// Not converted yet (TEMPORARY STUB, see PORTING_STATUS.md): the multi-byte CJK encodings (Shift_JIS, CP932,
// EUC-JP, ISO-2022-JP, EUC-CN, CP936, GB18030, HZ, EUC-KR, CP949, CP950). iconv_open() refuses them with EINVAL
// and logs "[RPCS3-PS5][L10N][UNSUPPORTED]" once per pair of names.
//
// One extension: a null *outbuf with input given measures instead of writing (*outbytesleft goes down, *outbuf
// stays null). cellL10n's size query calls iconv that way; glibc would write through the null pointer.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "iconv.h"

#include "ps5/logging/ps5_log.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
	struct sbcs_page
	{
		const char16_t* map; // byte -> code unit, 0xFFFF where the byte is undefined
		const char* names[3];
	};

#include "ps5_iconv_tables.inc"

	enum class family : uint8_t
	{
		utf8,
		utf16, // with bmp_only: UCS-2
		utf32, // UTF-32 and UCS-4
		ascii,
		latin1,
		sbcs,
	};

	struct charset
	{
		family fam = family::utf8;
		bool big = false;      // byte order of the 16- and 32-bit forms
		bool bom = false;      // "UTF-16"/"UTF-32": a byte order mark is read on input and written on output
		bool bmp_only = false; // UCS-2: no surrogate pairs
		bool ucs4 = false;     // UCS-4: any value up to 0x7FFFFFFF passes (glibc's internal form), not just Unicode
		const sbcs_page* page = nullptr;
	};

	struct converter
	{
		charset from;
		charset to;
		bool in_started = false;  // the input's byte order mark was looked for
		bool out_started = false; // the output's byte order mark was written
		std::vector<std::pair<char16_t, uint8_t>> reverse; // single-byte output: code unit -> byte, sorted
	};

	const iconv_t k_invalid = reinterpret_cast<iconv_t>(static_cast<intptr_t>(-1));

	// Upper case, without '-', '_', '.' and ' ': "Shift_JIS" and "SHIFT-JIS" compare equal.
	std::string normalise(const char* name)
	{
		std::string out;

		for (const char* p = name; *p; p++)
		{
			const char ch = *p;

			if (ch == '-' || ch == '_' || ch == '.' || ch == ' ')
			{
				continue;
			}

			out += (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
		}

		return out;
	}

	bool parse(const char* name, charset& cs)
	{
		std::string n = normalise(name);

		// "//TRANSLIT" and "//IGNORE" are not implemented: conversions are always strict.
		if (const std::size_t pos = n.find("//"); pos != std::string::npos)
		{
			n.resize(pos);
		}

		cs = charset{};

		struct unicode_name
		{
			const char* name;
			family fam;
			bool big;
			bool bom;
			bool bmp_only;
			bool ucs4;
		};

		static constexpr unicode_name k_unicode[] = {
			{"UTF8", family::utf8, false, false, false, false},
			{"UTF16", family::utf16, false, true, false, false},
			{"UTF16BE", family::utf16, true, false, false, false},
			{"UTF16LE", family::utf16, false, false, false, false},
			{"UCS2", family::utf16, false, false, true, false},
			{"UCS2BE", family::utf16, true, false, true, false},
			{"UCS2LE", family::utf16, false, false, true, false},
			{"UNICODEBIG", family::utf16, true, false, true, false},
			{"UNICODELITTLE", family::utf16, false, false, true, false},
			{"UTF32", family::utf32, false, true, false, false},
			{"UTF32BE", family::utf32, true, false, false, false},
			{"UTF32LE", family::utf32, false, false, false, false},
			{"UCS4", family::utf32, true, false, false, true},
			{"UCS4BE", family::utf32, true, false, false, true},
			{"UCS4LE", family::utf32, false, false, false, true},
			{"ASCII", family::ascii, false, false, false, false},
			{"USASCII", family::ascii, false, false, false, false},
			{"ANSIX341968", family::ascii, false, false, false, false},
			{"ISO88591", family::latin1, false, false, false, false},
			{"LATIN1", family::latin1, false, false, false, false},
			{"L1", family::latin1, false, false, false, false},
			{"CP819", family::latin1, false, false, false, false},
		};

		for (const unicode_name& u : k_unicode)
		{
			if (n == u.name)
			{
				cs.fam = u.fam;
				cs.big = u.big;
				cs.bom = u.bom;
				cs.bmp_only = u.bmp_only;
				cs.ucs4 = u.ucs4;
				return true;
			}
		}

		for (const sbcs_page& page : k_sbcs_pages)
		{
			for (const char* alias : page.names)
			{
				if (alias && n == normalise(alias))
				{
					cs.fam = family::sbcs;
					cs.page = &page;
					return true;
				}
			}
		}

		return false;
	}

	uint32_t read16(const uint8_t* p, bool big)
	{
		return big ? (p[0] << 8 | p[1]) : (p[1] << 8 | p[0]);
	}

	uint32_t read32(const uint8_t* p, bool big)
	{
		return big ? (uint32_t{p[0]} << 24 | p[1] << 16 | p[2] << 8 | p[3]) : (uint32_t{p[3]} << 24 | p[2] << 16 | p[1] << 8 | p[0]);
	}

	void write16(uint8_t* p, uint32_t v, bool big)
	{
		p[big ? 0 : 1] = static_cast<uint8_t>(v >> 8);
		p[big ? 1 : 0] = static_cast<uint8_t>(v);
	}

	void write32(uint8_t* p, uint32_t v, bool big)
	{
		for (int i = 0; i < 4; i++)
		{
			p[big ? 3 - i : i] = static_cast<uint8_t>(v >> (8 * i));
		}
	}

	// One character from the input: 0, EINVAL (cut short) or EILSEQ (malformed).
	int decode(const charset& cs, const uint8_t* p, std::size_t n, char32_t& c, std::size_t& used)
	{
		switch (cs.fam)
		{
		case family::utf8:
		{
			const uint8_t b0 = p[0];

			if (b0 < 0x80)
			{
				c = b0;
				used = 1;
				return 0;
			}

			// Like glibc: sequences of up to 6 bytes (values up to 0x7FFFFFFF); overlong forms and surrogates fail.
			const std::size_t len = b0 < 0xC2 ? 0 : b0 < 0xE0 ? 2 : b0 < 0xF0 ? 3 : b0 < 0xF8 ? 4 : b0 < 0xFC ? 5 : b0 < 0xFE ? 6 : 0;

			if (!len)
			{
				return EILSEQ;
			}

			char32_t v = b0 & (0x7F >> len);

			for (std::size_t i = 1; i < len; i++)
			{
				// A sequence cut short is EINVAL as long as the bytes present are continuation bytes (glibc).
				if (i >= n)
				{
					return EINVAL;
				}

				if ((p[i] & 0xC0) != 0x80)
				{
					return EILSEQ;
				}

				v = (v << 6) | (p[i] & 0x3F);
			}

			// The second byte's range excludes the overlong forms and the surrogates.
			const uint8_t lo = b0 == 0xE0 ? 0xA0 : b0 == 0xF0 ? 0x90 : b0 == 0xF8 ? 0x88 : b0 == 0xFC ? 0x84 : 0x80;
			const uint8_t hi = b0 == 0xED ? 0x9F : 0xBF;

			if (p[1] < lo || p[1] > hi)
			{
				return EILSEQ;
			}

			c = v;
			used = len;
			return 0;
		}
		case family::utf16:
		{
			if (n < 2)
			{
				return EINVAL;
			}

			const uint32_t u = read16(p, cs.big);

			if (u >= 0xD800 && u <= 0xDBFF && !cs.bmp_only)
			{
				if (n < 4)
				{
					return EINVAL;
				}

				const uint32_t v = read16(p + 2, cs.big);

				if (v < 0xDC00 || v > 0xDFFF)
				{
					return EILSEQ;
				}

				c = 0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00);
				used = 4;
				return 0;
			}

			if (u >= 0xD800 && u <= 0xDFFF)
			{
				return EILSEQ;
			}

			c = u;
			used = 2;
			return 0;
		}
		case family::utf32:
		{
			if (n < 4)
			{
				return EINVAL;
			}

			const uint32_t u = read32(p, cs.big);

			if (cs.ucs4 ? u > 0x7FFFFFFF : (u > 0x10FFFF || (u >= 0xD800 && u <= 0xDFFF)))
			{
				return EILSEQ;
			}

			c = u;
			used = 4;
			return 0;
		}
		case family::ascii:
		{
			if (p[0] >= 0x80)
			{
				return EILSEQ;
			}

			c = p[0];
			used = 1;
			return 0;
		}
		case family::latin1:
		{
			c = p[0];
			used = 1;
			return 0;
		}
		case family::sbcs:
		{
			const char16_t u = cs.page->map[p[0]];

			if (u == 0xFFFF)
			{
				return EILSEQ;
			}

			c = u;
			used = 1;
			return 0;
		}
		}

		return EILSEQ;
	}

	// One character to the output (out null: measure only): 0, E2BIG or EILSEQ (not representable). "written" is
	// what went out even on an error: the byte order mark of "UTF-16"/"UTF-32" output precedes the first character
	// and stays written when that character does not fit (glibc does the same).
	int encode(converter& cv, char32_t c, uint8_t* out, std::size_t room, std::size_t& written)
	{
		const charset& cs = cv.to;
		written = 0;

		if (cs.bom && !cv.out_started)
		{
			const std::size_t unit = cs.fam == family::utf16 ? 2 : 4;

			if (room < unit)
			{
				return E2BIG;
			}

			if (out)
			{
				unit == 2 ? write16(out, 0xFEFF, cs.big) : write32(out, 0xFEFF, cs.big);
				out += unit;
			}

			cv.out_started = true;
			written = unit;
			room -= unit;
		}

		// A full buffer is reported before an unrepresentable character, as glibc checks for room first.
		const std::size_t min_size = cs.fam == family::utf16 ? 2 : cs.fam == family::utf32 ? 4 : 1;

		if (room < min_size)
		{
			return E2BIG;
		}

		const bool surrogate = c >= 0xD800 && c <= 0xDFFF;
		uint8_t buf[6];
		std::size_t len = 0;

		// Unicode tag characters (U+E0000..U+E007F) are dropped by the encodings that cannot hold them (glibc).
		if ((c >> 7) == (0xE0000 >> 7) && (cs.fam == family::ascii || cs.fam == family::latin1 || cs.fam == family::sbcs || cs.bmp_only))
		{
			return 0;
		}

		switch (cs.fam)
		{
		case family::utf8:
		{
			if (surrogate)
			{
				return EILSEQ;
			}

			if (c < 0x80)
			{
				buf[len++] = static_cast<uint8_t>(c);
				break;
			}

			// Up to 6 bytes, as glibc writes values past U+10FFFF that came from UCS-4 or UTF-8.
			len = c < 0x800 ? 2 : c < 0x10000 ? 3 : c < 0x200000 ? 4 : c < 0x4000000 ? 5 : 6;

			for (std::size_t i = len - 1; i > 0; i--)
			{
				buf[i] = static_cast<uint8_t>(0x80 | (c & 0x3F));
				c >>= 6;
			}

			buf[0] = static_cast<uint8_t>((0xFF00 >> len) | c);
			break;
		}
		case family::utf16:
		{
			if (surrogate || c > (cs.bmp_only ? 0xFFFF : 0x10FFFF))
			{
				return EILSEQ;
			}

			if (c >= 0x10000)
			{
				write16(buf, 0xD800 + ((c - 0x10000) >> 10), cs.big);
				write16(buf + 2, 0xDC00 + ((c - 0x10000) & 0x3FF), cs.big);
				len = 4;
			}
			else
			{
				write16(buf, c, cs.big);
				len = 2;
			}

			break;
		}
		case family::utf32:
		{
			if (!cs.ucs4 && (surrogate || c > 0x10FFFF))
			{
				return EILSEQ;
			}

			write32(buf, c, cs.big);
			len = 4;
			break;
		}
		case family::ascii:
		{
			if (c >= 0x80)
			{
				return EILSEQ;
			}

			buf[len++] = static_cast<uint8_t>(c);
			break;
		}
		case family::latin1:
		{
			if (c > 0xFF)
			{
				return EILSEQ;
			}

			buf[len++] = static_cast<uint8_t>(c);
			break;
		}
		case family::sbcs:
		{
			const auto it = std::lower_bound(cv.reverse.begin(), cv.reverse.end(), std::pair<char16_t, uint8_t>{static_cast<char16_t>(c), 0});

			if (c > 0xFFFF || it == cv.reverse.end() || static_cast<char32_t>(it->first) != c)
			{
				return EILSEQ;
			}

			buf[len++] = it->second;
			break;
		}
		}

		if (len > room)
		{
			return E2BIG;
		}

		if (out)
		{
			std::memcpy(out, buf, len);
		}

		written += len;
		return 0;
	}

	void report_unsupported(const char* to, const char* from)
	{
		static std::mutex s_mutex;
		static std::set<std::pair<std::string, std::string>> s_reported;

		std::lock_guard lock(s_mutex);

		if (s_reported.emplace(to, from).second)
		{
			ps5::log::unsupported("L10N", "iconv: no converter from '%s' to '%s' in the PS5 build yet (the CJK multi-byte encodings are not converted)", from, to);
		}
	}
}

extern "C" iconv_t iconv_open(const char* tocode, const char* fromcode)
{
	if (!tocode || !fromcode)
	{
		errno = EINVAL;
		return k_invalid;
	}

	charset from, to;

	if (!parse(fromcode, from) || !parse(tocode, to))
	{
		report_unsupported(tocode, fromcode);
		errno = EINVAL;
		return k_invalid;
	}

	converter* cv = new (std::nothrow) converter;

	if (!cv)
	{
		errno = ENOMEM;
		return k_invalid;
	}

	cv->from = from;
	cv->to = to;

	if (to.fam == family::sbcs)
	{
		cv->reverse.reserve(256);

		for (unsigned b = 0; b < 256; b++)
		{
			if (to.page->map[b] != 0xFFFF)
			{
				cv->reverse.emplace_back(to.page->map[b], static_cast<uint8_t>(b));
			}
		}

		std::sort(cv->reverse.begin(), cv->reverse.end());
	}

	return cv;
}

extern "C" size_t iconv(iconv_t cd, char** inbuf, size_t* inbytesleft, char** outbuf, size_t* outbytesleft)
{
	if (!cd || cd == k_invalid)
	{
		errno = EBADF;
		return static_cast<size_t>(-1);
	}

	converter& cv = *static_cast<converter*>(cd);

	if (!inbuf || !*inbuf)
	{
		// Back to the initial shift state: none of these encodings has one, so there is nothing to write.
		return 0;
	}

	if (!inbytesleft || !outbytesleft)
	{
		errno = EFAULT;
		return static_cast<size_t>(-1);
	}

	const bool measure = !outbuf || !*outbuf;
	const uint8_t* in = reinterpret_cast<const uint8_t*>(*inbuf);
	std::size_t n = *inbytesleft;
	uint8_t* out = measure ? nullptr : reinterpret_cast<uint8_t*>(*outbuf);
	std::size_t room = *outbytesleft;
	int err = 0;

	// "UTF-16"/"UTF-32" input: a byte order mark at the start sets the order (little-endian without one).
	if (cv.from.bom && !cv.in_started && n)
	{
		const std::size_t unit = cv.from.fam == family::utf16 ? 2 : 4;

		if (n < unit)
		{
			err = EINVAL;
		}
		else
		{
			cv.in_started = true;

			const auto is_mark = [&](bool big)
			{
				return (unit == 2 ? read16(in, big) : read32(in, big)) == 0xFEFF;
			};

			if (is_mark(true) || is_mark(false))
			{
				cv.from.big = is_mark(true);
				in += unit;
				n -= unit;
			}
		}
	}

	while (!err && n)
	{
		char32_t c = 0;
		std::size_t used = 0, written = 0;

		if ((err = decode(cv.from, in, n, c, used)))
		{
			break;
		}

		err = encode(cv, c, out, room, written);
		room -= written;

		if (out)
		{
			out += written;
		}

		if (!err)
		{
			in += used;
			n -= used;
		}
	}

	*inbuf = reinterpret_cast<char*>(const_cast<uint8_t*>(in));
	*inbytesleft = n;
	*outbytesleft = room;

	if (!measure)
	{
		*outbuf = reinterpret_cast<char*>(out);
	}

	if (err)
	{
		errno = err;
		return static_cast<size_t>(-1);
	}

	return 0;
}

extern "C" int iconv_close(iconv_t cd)
{
	if (!cd || cd == k_invalid)
	{
		errno = EBADF;
		return -1;
	}

	delete static_cast<converter*>(cd);
	return 0;
}
