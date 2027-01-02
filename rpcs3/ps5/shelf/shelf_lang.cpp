// RPCS3-PS5 launcher ("the shelf"): the menu's languages (see shelf_lang.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_lang.h"

#include <cstdarg>
#include <cstdio>
#include <optional>
#include <span>
#include <vector>

namespace shelf
{
	namespace
	{
		struct text_pair
		{
			std::string_view en;
			std::string_view text;
		};

#include "shelf_lang_tables.inc"

		struct lang_names
		{
			const char* code;
			const char* name;
			const char* english;
		};

		constexpr lang_names k_names[] = {
			{"en", "English", "English"},
			{"fr", "Français", "French"},
			{"es", "Español", "Spanish"},
			{"de", "Deutsch", "German"},
			{"it", "Italiano", "Italian"},
			{"ru", "Русский", "Russian"},
			{"el", "Ελληνικά", "Greek"},
			{"uk", "Українська", "Ukrainian"},
		};

		static_assert(sizeof(k_names) / sizeof(k_names[0]) == static_cast<size_t>(k_lang_count));
		static_assert(sizeof(k_formats) / sizeof(k_formats[0]) == static_cast<size_t>(k_lang_count));

		int index_of(lang l)
		{
			const int i = static_cast<int>(l);
			return i >= 0 && i < k_lang_count ? i : 0;
		}
	}

	const char* lang_code(lang l)
	{
		return k_names[index_of(l)].code;
	}

	const char* lang_name(lang l)
	{
		return k_names[index_of(l)].name;
	}

	const char* lang_english(lang l)
	{
		return k_names[index_of(l)].english;
	}

	lang lang_from_code(std::string_view code, lang otherwise)
	{
		for (int i = 0; i < k_lang_count; i++)
		{
			if (code == k_names[i].code)
			{
				return static_cast<lang>(i);
			}
		}

		return otherwise;
	}

	bool lang_is_cyrillic(lang l)
	{
		return l == lang::ru || l == lang::uk;
	}

	bool lang_is_greek(lang l)
	{
		return l == lang::el;
	}

	lang lang_of_console(int sce_language)
	{
		switch (sce_language)
		{
		case 2:  // French
		case 22: // French (Canada)
			return lang::fr;
		case 3:  // Spanish
		case 20: // Spanish (Latin America)
			return lang::es;
		case 4:
			return lang::de;
		case 5:
			return lang::it;
		case 8:
			return lang::ru;
		case 25:
			return lang::el;
		case 30: // Ukrainian (the PS5's)
			return lang::uk;
		default:
			return lang::en;
		}
	}

	namespace
	{
		// In the order of the PS3's own System Settings > Language menu.
		constexpr ps3_language k_ps3[k_ps3_language_count] = {
			{"ja", 0, "Japanese"},
			{"en-US", 1, "English (US)"},
			{"en-GB", 18, "English (UK)"},
			{"fr", 2, "French"},
			{"es", 3, "Spanish"},
			{"de", 4, "German"},
			{"it", 5, "Italian"},
			{"nl", 6, "Dutch"},
			{"pt-PT", 7, "Portuguese (Portugal)"},
			{"pt-BR", 17, "Portuguese (Brazil)"},
			{"ru", 8, "Russian"},
			{"ko", 9, "Korean"},
			{"zh-Hant", 10, "Chinese (Traditional)"},
			{"zh-Hans", 11, "Chinese (Simplified)"},
			{"fi", 12, "Finnish"},
			{"sv", 13, "Swedish"},
			{"da", 14, "Danish"},
			{"no", 15, "Norwegian"},
			{"pl", 16, "Polish"},
			{"tr", 19, "Turkish"},
		};

		// SceSystemParamLang 0 to 30 by name (the PS4 SDK's list; 30, Ukrainian, came with the PS5).
		constexpr const char* k_console_languages[] = {"Japanese", "English (US)", "French", "Spanish", "German", "Italian", "Dutch", "Portuguese (Portugal)",
			"Russian", "Korean", "Chinese (Traditional)", "Chinese (Simplified)", "Finnish", "Swedish", "Danish", "Norwegian", "Polish", "Portuguese (Brazil)",
			"English (UK)", "Turkish", "Spanish (Latin America)", "Arabic", "French (Canada)", "Czech", "Hungarian", "Greek", "Romanian", "Thai", "Vietnamese",
			"Indonesian", "Ukrainian"};
	}

	const ps3_language* ps3_languages()
	{
		return k_ps3;
	}

	const ps3_language* ps3_language_of_code(std::string_view code)
	{
		for (const ps3_language& l : k_ps3)
		{
			if (code == l.code)
			{
				return &l;
			}
		}

		return nullptr;
	}

	const ps3_language* ps3_language_of_cell(int cell)
	{
		for (const ps3_language& l : k_ps3)
		{
			if (cell == l.cell)
			{
				return &l;
			}
		}

		return nullptr;
	}

	int ps3_language_of_console(int sce_language)
	{
		if (sce_language >= 0 && sce_language <= 19)
		{
			return sce_language; // the PS3's own numbers
		}

		switch (sce_language)
		{
		case 20: return 3; // Spanish (Latin America): Spanish
		case 22: return 2; // French (Canada): French
		default: return -1;
		}
	}

	std::string console_language_name(int sce_language)
	{
		constexpr int known = static_cast<int>(sizeof(k_console_languages) / sizeof(k_console_languages[0]));
		return sce_language >= 0 && sce_language < known ? k_console_languages[sce_language] : "language " + std::to_string(sce_language);
	}

	game_language decide_game_language(std::string_view setting, int sce_language)
	{
		game_language out;

		if (const ps3_language* chosen = setting == "system" ? nullptr : ps3_language_of_code(setting))
		{
			out.cell = chosen->cell;
			out.why = std::string("Settings > System Settings > Game language: ") + chosen->english;
			return out;
		}

		const int cell = ps3_language_of_console(sce_language);
		const ps3_language* l = ps3_language_of_cell(cell);

		if (!l)
		{
			out.cell = 1;
			out.why = sce_language < 0 ? "Same as the console, which did not say its language: English (US)"
				: "Same as the console: " + console_language_name(sce_language) + ", which the PS3 does not have: English (US)";
			return out;
		}

		out.cell = cell;
		out.why = "Same as the console: " + console_language_name(sce_language);

		if (console_language_name(sce_language) != l->english)
		{
			out.why += std::string(", the PS3's ") + l->english; // Spanish (Latin America), French (Canada)
		}

		return out;
	}

	game_language for_game_languages(game_language decided, std::string_view setting, std::string_view title_id, std::optional<uint32_t> titled_cells)
	{
		if (setting != "system" && ps3_language_of_code(setting))
		{
			return decided; // picked by hand
		}

		// The third letter of a title ID is its region (shelf::region_of in shelf_library.cpp): J Japan, E Europe.
		const char region = title_id.size() >= 4 ? title_id[2] : '\0';

		switch (decided.cell)
		{
		case 1:  // English (US)
		case 18: // English (UK)
		case 2:  // French
		case 3:  // Spanish
		case 4:  // German
		case 5:  // Italian
			return decided;
		case 0: // Japanese
			if (region == 'J')
			{
				return decided;
			}
			break;
		default:
			break;
		}

		if (decided.cell < 0 || decided.cell > 19)
		{
			return decided;
		}

		char key[12];
		std::snprintf(key, sizeof(key), "TITLE_%02d", decided.cell);

		if (!titled_cells)
		{
			decided.why += std::string(" (its PARAM.SFO could not be read to look for ") + key + ")";
			return decided;
		}

		if (*titled_cells & (1u << decided.cell))
		{
			return decided;
		}

		const int english = region == 'E' ? 18 : 1;
		const ps3_language* to = ps3_language_of_cell(english);

		// ("Same as the console: Polish" names the language already: the PS5 has the PS3's names for 0 to 19.)
		decided.why += std::string(", which this game does not list (no ") + key + " in its PARAM.SFO): " + (to ? to->english : "English");
		decided.cell = english;
		return decided;
	}

	game_language for_game(game_language decided, std::string_view title_id)
	{
		// PS5SX3 TB19.3: Twisted Metal (North America) has English, French and Spanish only and reads 0x0 ~22 s in with any other
		// language (TB9: English (UK); TB19.1 #bugs report: Portuguese (Brazil) picked on the sheet, the same PC 0x35a78c / 0x34e984).
		// For it every language but those three is English (US), a hand-picked one too: the game cannot start with it.
		struct only_these
		{
			std::string_view title_id;
			int keeps[3];
			int instead;
		};

		static constexpr only_these k_only[] = {
			{"BCUS98106", {1, 2, 3}, 1}, // Twisted Metal (disc)
			{"NPUA80079", {1, 2, 3}, 1}, // Twisted Metal (PSN)
		};

		for (const only_these& o : k_only)
		{
			if (title_id == o.title_id && decided.cell != o.keeps[0] && decided.cell != o.keeps[1] && decided.cell != o.keeps[2])
			{
				const ps3_language* from = ps3_language_of_cell(decided.cell);
				const ps3_language* to = ps3_language_of_cell(o.instead);
				decided.why += std::string("; ") + (from ? from->english : "that language") + " stops this game: " + (to ? to->english : "English (US)");
				decided.cell = o.instead;
				return decided;
			}
		}

		struct exception
		{
			std::string_view title_id;
			int cell;    // the language it does not survive
			int instead; // what it gets
		};

		static constexpr exception k_exceptions[] = {
			{"BLUS30777", 18, 1}, // Ridge Racer Unbounded (North America, disc): English (UK) -> English (US)
			// PS5SX3 TB19.5: Twisted Metal (Europe, disc) reads 0x0 at the North American release's PCs (0x35a78c on 01.06, 0x34ea94
			// on 01.00) in every English (UK) run (TB18.9 and TB19.3, two consoles, a Russian console's fallback too); English (US) plays.
			{"BCES01010", 18, 1},
		};

		for (const exception& e : k_exceptions)
		{
			if (title_id == e.title_id && decided.cell == e.cell)
			{
				const ps3_language* from = ps3_language_of_cell(e.cell);
				const ps3_language* to = ps3_language_of_cell(e.instead);
				decided.cell = e.instead;
				decided.why += std::string("; ") + (from ? from->english : "that language") + " stops this game: " + (to ? to->english : "English (US)");
				break;
			}
		}

		return decided;
	}

	std::string_view translate(lang l, std::string_view english)
	{
		for (const text_pair& p : k_texts[index_of(l)])
		{
			if (p.en == english)
			{
				return p.text;
			}
		}

		return {};
	}

	const lang_formats& formats(lang l)
	{
		return *k_formats[index_of(l)];
	}

	namespace
	{
		// The parts of `text` that a problem format's %s stand for, when the text is the format with parts put in (the words around each %s
		// as they are, no part empty). The problem formats have no other specifier.
		bool parts_of(std::string_view format, std::string_view text, std::vector<std::string_view>& parts)
		{
			std::vector<std::string_view> words;
			size_t start = 0;

			for (size_t at = format.find("%s"); at != std::string_view::npos; at = format.find("%s", start))
			{
				words.push_back(format.substr(start, at - start));
				start = at + 2;
			}

			words.push_back(format.substr(start));
			parts.clear();

			if (words.size() < 2 || text.size() <= words.front().size() + words.back().size() || !text.starts_with(words.front()) ||
				!text.ends_with(words.back()))
			{
				return false;
			}

			size_t pos = words.front().size();
			const size_t end = text.size() - words.back().size();

			for (size_t i = 1; i + 1 < words.size(); i++)
			{
				const size_t next = text.find(words[i], pos + 1);

				if (next == std::string_view::npos || next + words[i].size() >= end)
				{
					return false;
				}

				parts.push_back(text.substr(pos, next - pos));
				pos = next + words[i].size();
			}

			parts.push_back(text.substr(pos, end - pos));
			return true;
		}
	}

	std::string translate_problem(lang l, std::string_view english)
	{
		if (l == lang::en || english.empty())
		{
			return {};
		}

		if (const std::string_view text = translate(l, english); !text.empty())
		{
			return std::string(text);
		}

		const lang_formats& en = formats(lang::en);
		const lang_formats& to = formats(l);
		std::vector<std::string_view> parts;

		for (const char* lang_formats::*field : {&lang_formats::problem_licence, &lang_formats::start_firmware, &lang_formats::problem_licence_wrong, &lang_formats::start_incomplete})
		{
			if (!parts_of(en.*field, english, parts) || parts.size() > 2)
			{
				continue;
			}

			const std::string first(parts[0]);
			const std::string second(parts.size() > 1 ? parts[1] : std::string_view());
			return parts.size() == 1 ? format_text(to.*field, first.c_str()) : format_text(to.*field, first.c_str(), second.c_str());
		}

		return {};
	}

	const char* plural(lang l, const plural_forms& forms, long long n)
	{
		const long long a = n < 0 ? -n : n;

		switch (l)
		{
		case lang::fr:
			return a <= 1 ? forms.one : forms.other;
		case lang::ru:
		case lang::uk: // the same one / few / many as Russian
			if (a % 10 == 1 && a % 100 != 11)
			{
				return forms.one;
			}

			if (a % 10 >= 2 && a % 10 <= 4 && (a % 100 < 12 || a % 100 > 14))
			{
				return forms.few;
			}

			return forms.other;
		default:
			return a == 1 ? forms.one : forms.other;
		}
	}

	std::string format_text(const char* fmt, ...)
	{
		char buffer[512];
		va_list args;
		va_start(args, fmt);
		const int n = std::vsnprintf(buffer, sizeof(buffer), fmt, args);
		va_end(args);

		if (n < 0)
		{
			return {};
		}

		if (static_cast<size_t>(n) < sizeof(buffer))
		{
			return std::string(buffer, static_cast<size_t>(n));
		}

		std::string out(static_cast<size_t>(n) + 1, '\0');
		va_start(args, fmt);
		std::vsnprintf(out.data(), out.size(), fmt, args);
		va_end(args);
		out.resize(static_cast<size_t>(n));
		return out;
	}
}
