// PS5SX3 title runtime: the locale functions libc++ and Mesa call that the console's libc does not export (the "_l" family, newlocale,
// the message catalogues, FreeBSD's ctype table lookups).
//
// A title has one locale, "C": newlocale gives a locale object for "C" and "POSIX" (and "", which means the environment's, also "C") and
// refuses every other name (std::locale("de_DE.UTF-8") then throws, as on any system without that locale). Every "_l" function does what
// its plain function does in the C locale; the plain functions are the console libc's, which never leaves "C" in a title. The ctype table
// is the C locale's (ASCII; bytes 128-255 are no class), built here. localeconv is answered here too: the console's reports an empty
// decimal point, and code that builds its number formats from it (nlohmann::json) loses every fraction.
//
// The link binds each libc name to the ps5rt_ function here (tools/ps5/link-title.sh, rpcs3/ps5/platform/runtime/bindings.txt): a title
// may not export symbols, and a definition under libc's own name could lose to a stub library's.
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include <cerrno>
#include <climits>
#include <clocale>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>

#include <locale.h>
#include <nl_types.h>

#ifdef __FreeBSD__
#include <runetype.h>
#include <xlocale.h>
#endif

namespace
{
	char g_c_locale_object; // what a locale_t for "C" points at

	locale_t c_locale()
	{
		return reinterpret_cast<locale_t>(&g_c_locale_object);
	}

	bool c_name(const char* name)
	{
		return name && (!*name || !std::strcmp(name, "C") || !std::strcmp(name, "POSIX"));
	}

	lconv make_c_lconv()
	{
		lconv c{};
		static char point[] = ".";
		static char empty[] = "";
		c.decimal_point = point;
		c.thousands_sep = empty;
		c.grouping = empty;
		c.int_curr_symbol = empty;
		c.currency_symbol = empty;
		c.mon_decimal_point = empty;
		c.mon_thousands_sep = empty;
		c.mon_grouping = empty;
		c.positive_sign = empty;
		c.negative_sign = empty;
		c.int_frac_digits = CHAR_MAX;
		c.frac_digits = CHAR_MAX;
		c.p_cs_precedes = CHAR_MAX;
		c.p_sep_by_space = CHAR_MAX;
		c.n_cs_precedes = CHAR_MAX;
		c.n_sep_by_space = CHAR_MAX;
		c.p_sign_posn = CHAR_MAX;
		c.n_sign_posn = CHAR_MAX;
		c.int_p_cs_precedes = CHAR_MAX;
		c.int_n_cs_precedes = CHAR_MAX;
		c.int_p_sep_by_space = CHAR_MAX;
		c.int_n_sep_by_space = CHAR_MAX;
		c.int_p_sign_posn = CHAR_MAX;
		c.int_n_sign_posn = CHAR_MAX;
		return c;
	}

	lconv g_c_lconv = make_c_lconv();

#ifdef __FreeBSD__
	// The C locale's ctype table, as FreeBSD's <runetype.h> lays it out: the class bits of each byte (a digit's value in the low byte, a hex
	// letter's too), and its lower and upper case.
	_RuneLocale make_c_runes()
	{
		_RuneLocale r{};
		std::memcpy(r.__magic, _RUNE_MAGIC_1, sizeof(r.__magic));
		std::strncpy(r.__encoding, "NONE", sizeof(r.__encoding) - 1);
		r.__invalid_rune = 0xfffd;

		for (int c = 0; c < _CACHED_RUNES; c++)
		{
			unsigned long t = 0;

			if (c < 0x80)
			{
				const bool upper = c >= 'A' && c <= 'Z';
				const bool lower = c >= 'a' && c <= 'z';
				const bool digit = c >= '0' && c <= '9';
				const bool hex_letter = (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');

				if (c < 0x20 || c == 0x7f)
					t |= _CTYPE_C;
				if (c == ' ' || (c >= '\t' && c <= '\r'))
					t |= _CTYPE_S;
				if (c == ' ' || c == '\t')
					t |= _CTYPE_B;
				if (c >= 0x20 && c < 0x7f)
					t |= _CTYPE_R | _CTYPE_SW1;
				if (c > 0x20 && c < 0x7f)
					t |= _CTYPE_G;
				if (upper)
					t |= _CTYPE_A | _CTYPE_U;
				if (lower)
					t |= _CTYPE_A | _CTYPE_L;
				if (digit)
					t |= _CTYPE_D | _CTYPE_X | _CTYPE_N | static_cast<unsigned long>(c - '0');
				if (hex_letter)
					t |= _CTYPE_X | static_cast<unsigned long>((c | 0x20) - 'a' + 10);
				if (c > 0x20 && c < 0x7f && !upper && !lower && !digit)
					t |= _CTYPE_P;

				r.__maplower[c] = upper ? c + ('a' - 'A') : c;
				r.__mapupper[c] = lower ? c - ('a' - 'A') : c;
			}
			else
			{
				r.__maplower[c] = c;
				r.__mapupper[c] = c;
			}

			r.__runetype[c] = t;
		}

		return r;
	}

	_RuneLocale g_c_runes = make_c_runes();
#endif
}

extern "C"
{
	locale_t ps5rt_newlocale(int, const char* name, locale_t)
	{
		if (!name)
		{
			errno = EINVAL;
			return nullptr;
		}

		if (!c_name(name))
		{
			errno = ENOENT;
			return nullptr;
		}

		return c_locale();
	}

	void ps5rt_freelocale(locale_t)
	{
	}

	lconv* ps5rt_localeconv(void)
	{
		return &g_c_lconv;
	}

	lconv* ps5rt_localeconv_l(locale_t)
	{
		return &g_c_lconv;
	}

	// ---- numbers and text, as in "C" ------------------------------------------------------------------------------------------------

	double ps5rt_strtod_l(const char* text, char** end, locale_t)
	{
		return std::strtod(text, end);
	}

	float ps5rt_strtof_l(const char* text, char** end, locale_t)
	{
		return std::strtof(text, end);
	}

	long double ps5rt_strtold_l(const char* text, char** end, locale_t)
	{
		return std::strtold(text, end);
	}

	long long ps5rt_strtoll_l(const char* text, char** end, int base, locale_t)
	{
		return std::strtoll(text, end, base);
	}

	unsigned long long ps5rt_strtoull_l(const char* text, char** end, int base, locale_t)
	{
		return std::strtoull(text, end, base);
	}

	int ps5rt_snprintf_l(char* out, size_t size, locale_t, const char* format, ...)
	{
		va_list args;
		va_start(args, format);
		const int n = std::vsnprintf(out, size, format, args);
		va_end(args);
		return n;
	}

	int ps5rt_asprintf_l(char** out, locale_t, const char* format, ...)
	{
		va_list args;
		va_start(args, format);
		const int n = vasprintf(out, format, args);
		va_end(args);
		return n;
	}

	int ps5rt_sscanf_l(const char* text, locale_t, const char* format, ...)
	{
		va_list args;
		va_start(args, format);
		const int n = std::vsscanf(text, format, args);
		va_end(args);
		return n;
	}

	int ps5rt_strcoll_l(const char* a, const char* b, locale_t)
	{
		return std::strcoll(a, b);
	}

	size_t ps5rt_strxfrm_l(char* out, const char* text, size_t size, locale_t)
	{
		return std::strxfrm(out, text, size);
	}

	size_t ps5rt_strftime_l(char* out, size_t size, const char* format, const tm* time, locale_t)
	{
		return std::strftime(out, size, format, time);
	}

	int ps5rt_wcscoll_l(const wchar_t* a, const wchar_t* b, locale_t)
	{
		return std::wcscoll(a, b);
	}

	size_t ps5rt_wcsxfrm_l(wchar_t* out, const wchar_t* text, size_t size, locale_t)
	{
		return std::wcsxfrm(out, text, size);
	}

	wint_t ps5rt_btowc_l(int c, locale_t)
	{
		return std::btowc(c);
	}

	int ps5rt_wctob_l(wint_t c, locale_t)
	{
		return std::wctob(c);
	}

	int ps5rt_iswctype_l(wint_t c, wctype_t type, locale_t)
	{
		return std::iswctype(c, type);
	}

	size_t ps5rt_mbrlen_l(const char* s, size_t n, mbstate_t* state, locale_t)
	{
		return std::mbrlen(s, n, state);
	}

	size_t ps5rt_mbrtowc_l(wchar_t* out, const char* s, size_t n, mbstate_t* state, locale_t)
	{
		return std::mbrtowc(out, s, n, state);
	}

	int ps5rt_mbtowc_l(wchar_t* out, const char* s, size_t n, locale_t)
	{
		return std::mbtowc(out, s, n);
	}

	size_t ps5rt_mbsrtowcs_l(wchar_t* out, const char** src, size_t size, mbstate_t* state, locale_t)
	{
		return std::mbsrtowcs(out, src, size, state);
	}

	size_t ps5rt_wcrtomb_l(char* out, wchar_t c, mbstate_t* state, locale_t)
	{
		return std::wcrtomb(out, c, state);
	}

	// At most `bytes` bytes of *src, into at most `size` wide characters (all of them when out is null), character by character with the
	// console's mbrtowc (it has no mbsnrtowcs).
	size_t ps5rt_mbsnrtowcs_l(wchar_t* out, const char** src, size_t bytes, size_t size, mbstate_t* state, locale_t)
	{
		static mbstate_t own_state;
		mbstate_t* const st = state ? state : &own_state;
		const char* s = *src;
		size_t made = 0;

		while (bytes > 0 && (!out || made < size))
		{
			wchar_t c;
			const size_t used = std::mbrtowc(&c, s, bytes, st);

			if (used == static_cast<size_t>(-1))
			{
				if (out)
					*src = s;
				return static_cast<size_t>(-1);
			}

			if (used == static_cast<size_t>(-2))
			{
				s += bytes; // an incomplete character at the end: consumed into the state
				break;
			}

			if (out)
				out[made] = c;

			if (c == L'\0')
			{
				if (out)
					*src = nullptr;
				return made;
			}

			s += used;
			bytes -= used;
			made++;
		}

		if (out)
			*src = s;
		return made;
	}

	// At most `chars` wide characters of *src, into at most `size` bytes (all of them when out is null).
	size_t ps5rt_wcsnrtombs_l(char* out, const wchar_t** src, size_t chars, size_t size, mbstate_t* state, locale_t)
	{
		static mbstate_t own_state;
		mbstate_t* const st = state ? state : &own_state;
		const wchar_t* s = *src;
		size_t made = 0;

		while (chars > 0)
		{
			char buffer[MB_LEN_MAX];
			mbstate_t before = *st;
			const size_t n = std::wcrtomb(buffer, *s, st);

			if (n == static_cast<size_t>(-1))
			{
				if (out)
					*src = s;
				return static_cast<size_t>(-1);
			}

			if (out)
			{
				if (made + n > size)
				{
					*st = before; // does not fit: not converted
					break;
				}

				std::memcpy(out + made, buffer, n);
			}

			if (*s == L'\0')
			{
				if (out)
					*src = nullptr;
				return made + n - 1;
			}

			made += n;
			s++;
			chars--;
		}

		if (out)
			*src = s;
		return made;
	}

	// ---- message catalogues: none -----------------------------------------------------------------------------------------------------

	nl_catd ps5rt_catopen(const char*, int)
	{
		errno = ENOENT;
		return reinterpret_cast<nl_catd>(-1);
	}

	char* ps5rt_catgets(nl_catd, int, int, const char* fallback)
	{
		return const_cast<char*>(fallback);
	}

	int ps5rt_catclose(nl_catd)
	{
		errno = EBADF;
		return -1;
	}

#ifdef __FreeBSD__
	// ---- FreeBSD's ctype lookups (<xlocale/_ctype.h>'s inline functions call them) ----------------------------------------------------

	_RuneLocale* ps5rt___runes_for_locale(locale_t, int* mb_sb_limit)
	{
		if (mb_sb_limit)
			*mb_sb_limit = _CACHED_RUNES;
		return &g_c_runes;
	}

	unsigned long ps5rt____runetype_l(__ct_rune_t c, locale_t)
	{
		return c >= 0 && c < _CACHED_RUNES ? g_c_runes.__runetype[c] : 0;
	}

	__ct_rune_t ps5rt____tolower_l(__ct_rune_t c, locale_t)
	{
		return c >= 0 && c < _CACHED_RUNES ? g_c_runes.__maplower[c] : c;
	}

	__ct_rune_t ps5rt____toupper_l(__ct_rune_t c, locale_t)
	{
		return c >= 0 && c < _CACHED_RUNES ? g_c_runes.__mapupper[c] : c;
	}

	int ps5rt____mb_cur_max_l(locale_t)
	{
		return 1;
	}
#endif
}
