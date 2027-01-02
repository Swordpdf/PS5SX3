// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::dialogs::text
{
	// The public API bounds the input in bytes. Do not let a malformed lead
	// byte swallow a following ASCII character or read past the supplied view.
	inline std::u32string decode(std::string_view bytes)
	{
		std::u32string result;
		result.reserve(bytes.size());
		for (std::size_t i = 0; i < bytes.size();)
		{
			const auto lead = static_cast<unsigned char>(bytes[i++]);
			if (lead < 0x80)
			{
				if (lead == '\r')
				{
					i += i < bytes.size() && bytes[i] == '\n';
					result.push_back(U'\n');
				}
				else
				{
					result.push_back(lead ? lead : U'\ufffd');
				}
				continue;
			}

			const unsigned count = lead < 0xc2 || lead > 0xf4 ? 0 : lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
			char32_t code = lead & (0x3f >> count);
			unsigned j = 0;
			for (; j < count && i < bytes.size(); ++j)
			{
				const auto next = static_cast<unsigned char>(bytes[i]);
				if ((next & 0xc0) != 0x80)
				{
					break;
				}
				code = (code << 6) | (next & 0x3f);
				++i;
			}

			const bool valid = count && j == count && (count != 2 || code >= 0x800) && (count != 3 || code >= 0x10000) &&
				(code < 0xd800 || code > 0xdfff) && code <= 0x10ffff;
			result.push_back(valid ? code : U'\ufffd');
		}
		return result;
	}

	constexpr bool variation(char32_t c)
	{
		return (c >= 0xfe00 && c <= 0xfe0f) || (c >= 0xe0100 && c <= 0xe01ef);
	}

	// Controls and format characters have no glyph to draw, in any font.
	constexpr bool invisible(char32_t c)
	{
		return c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0xad || (c >= 0x200b && c <= 0x200f) ||
			(c >= 0x202a && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) || c == 0xfeff || variation(c);
	}

	constexpr bool space(char32_t c)
	{
		return c == U' ' || c == 0xa0 || (c >= 0x2000 && c <= 0x200a) || c == 0x202f || c == 0x205f || c == 0x3000;
	}

	constexpr bool attached(char32_t c)
	{
		return c == 0x200d || variation(c) || (c >= 0x300 && c <= 0x36f) ||
			(c >= 0x1ab0 && c <= 0x1aff) || (c >= 0x1dc0 && c <= 0x1dff) || (c >= 0x20d0 && c <= 0x20ff) ||
			(c >= 0xfe20 && c <= 0xfe2f) || (c >= 0x1f3fb && c <= 0x1f3ff) || c == 0x3099 || c == 0x309a;
	}

	constexpr bool east_asian(char32_t c)
	{
		return (c >= 0x2e80 && c <= 0x9fff) || (c >= 0xac00 && c <= 0xd7af) ||
			(c >= 0xf900 && c <= 0xfaff) || (c >= 0xff00 && c <= 0xffef) || (c >= 0x20000 && c <= 0x323af);
	}

	struct line
	{
		std::size_t begin, end;
	};

	// Each character is measured exactly once by the overlay font. Break
	// indices refer to that same glyph array, never to offsets in UTF-8.
	inline std::vector<line> wrap(std::u32string_view chars, const std::vector<float>& advances, float width)
	{
		std::vector<line> lines;
		std::size_t begin = 0;
		while (begin < chars.size())
		{
			std::size_t end = begin, word = begin, sentence = begin;
			float used = 0;
			while (end < chars.size() && chars[end] != U'\n')
			{
				const auto c = chars[end];
				const auto prev = end == begin ? 0 : chars[end - 1];
				const bool boundary = end != begin && !attached(c) && prev != 0x200d;
				if (boundary && (prev == U' ' || ((east_asian(c) || east_asian(prev)) &&
					std::u32string_view(U"、。，．！？：；）」』】》〉］…").find(c) == std::u32string_view::npos &&
					std::u32string_view(U"（「『【《〈［").find(prev) == std::u32string_view::npos)))
				{
					word = end;
					if (prev == U' ' && end > begin + 1 && std::u32string_view(U".!?。！？").find(chars[end - 2]) != std::u32string_view::npos)
					{
						sentence = end;
					}
				}
				if (boundary && used + advances[end] > width)
				{
					// Prefer the end of a sentence when the rest fits on one line.
					if (sentence != begin)
					{
						float rest = 0;
						for (auto i = sentence; i < chars.size() && chars[i] != U'\n' && rest <= width; ++i)
						{
							rest += advances[i];
						}
						if (rest <= width)
						{
							word = sentence;
						}
					}
					if (word > begin)
					{
						end = word;
					}
					break;
				}
				used += advances[end++];
			}

			const bool newline = end < chars.size() && chars[end] == U'\n';
			auto last = end;
			while (last > begin && chars[last - 1] == U' ')
			{
				--last;
			}
			lines.push_back({begin, last});
			begin = end + newline;
			if (!newline)
			{
				while (begin < chars.size() && chars[begin] == U' ')
				{
					++begin;
				}
			}
		}
		if (!chars.empty() && chars.back() == U'\n')
		{
			lines.push_back({chars.size(), chars.size()});
		}
		return lines;
	}
}
