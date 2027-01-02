// RPCS3-PS5 launcher ("the shelf"): the menu's languages. A text of the menu is found by its English in its language's table, and the
// texts made from numbers or pieces (a game's last play, a count, a date, a trophy notification, the RPCN account's messages) are that
// language's formats. French since PS5SX3 PR #2; Spanish, German, Italian, Russian and Greek since 2026-10-17, Ukrainian since TB15.3 (AI-assisted). The tables
// are rpcs3/ps5/shelf/lang/<code>.json, made into shelf_lang_tables.inc by tools/ps5/shelf/make-lang.py (which refuses a language that
// lacks a text or a format, or whose numbers do not match the English's).
//
// Nothing here reads a file or knows the console: the launcher says which language the console is set to (lang_of_console) and whether
// the menu's fonts can draw Cyrillic and Greek (Russian and Greek are only offered when they can).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace shelf
{
	enum class lang : uint8_t
	{
		en,
		fr,
		es,
		de,
		it,
		ru,
		el,
		uk, // PS5SX3 TB15.3
		count
	};

	constexpr int k_lang_count = static_cast<int>(lang::count);

	const char* lang_code(lang l);    // the "language" setting's value: "en", "fr", "es", "de", "it", "ru", "el", "uk"
	const char* lang_name(lang l);    // its own name, as the language menu lists it: "Español"
	const char* lang_english(lang l); // for the logs: "Spanish"
	lang lang_from_code(std::string_view code, lang otherwise = lang::en);
	bool lang_is_cyrillic(lang l);    // Russian, Ukrainian
	bool lang_is_greek(lang l);       // Greek

	// The PS5's system language (SceSystemParamLang, sceSystemServiceParamGetInt id 1) as the menu's: 2 and 22 French, 3 and 20 Spanish,
	// 4 German, 5 Italian, 8 Russian, 25 Greek, 30 Ukrainian; English for every other (the menu has no table for it).
	lang lang_of_console(int sce_language);

	// ---- the games' language (PS5SX3 TB8) ----
	//
	// What a game is told the PS3 is set to (RPCS3's "System: Language", CellSysutilLang): Settings > System Settings > "Game language", the
	// setting "game_lang": "system" (Same as the console, the default) or one of the PS3's twenty languages.

	struct ps3_language
	{
		const char* code;    // the setting's value: "ja", "en-US", "fr", ...
		int cell;            // CellSysutilLang: 0 Japanese, 1 English (US), ... 19 Turkish
		const char* english; // its name ("English (US)"), the menu's text for it, translated as the menu's texts are
	};

	// The PS3's languages in the order the PS3's own language menu lists them.
	constexpr int k_ps3_language_count = 20;
	const ps3_language* ps3_languages();
	const ps3_language* ps3_language_of_code(std::string_view code); // null for another word
	const ps3_language* ps3_language_of_cell(int cell);              // null for another number

	// The PS5's system language as the PS3's (CellSysutilLang): the PS5 keeps the PS3's numbers 0 to 19, 20 Spanish (Latin America) is
	// Spanish and 22 French (Canada) French; -1 for a language the PS3 does not have (Arabic, Czech, Hungarian, Greek, Romanian, Thai,
	// Vietnamese, Indonesian, Ukrainian, ...), and for -1 (the console did not say).
	int ps3_language_of_console(int sce_language);

	// The PS5's system language by its name, for the logs: "French (Canada)", "Greek", or "language 31" for one this does not know.
	std::string console_language_name(int sce_language);

	struct game_language
	{
		int cell = 1;    // CellSysutilLang (English (US) when nothing better is known)
		std::string why; // for the log: "Same as the console: French", "Same as the console: Greek, which the PS3 does not have: English (US)"
	};

	// The language a game gets from the setting's value and the console's language (SceSystemParamLang, -1 when it did not say). An unknown
	// value is "system".
	game_language decide_game_language(std::string_view setting, int sce_language);

	// PS5SX3 TB18.10: "Same as the console" falls back to English, as a PS3 does, when the game is not made in the console's language (Tools of
	// Destruction, BCES00052, told Polish played its intro without voices; told English it plays them). English (US and UK), French, Spanish,
	// German and Italian are kept always, Japanese on a Japanese title ID (third letter J: BCJS, BLJM, NPJA, ...); every other language only
	// when the game's PARAM.SFO has a TITLE_xx that is not empty, xx its CellSysutilLang (TITLE_16 Polish: God of War Ascension BCES01741 has
	// it). Otherwise English (UK) for a European title ID (third letter E), English (US) for every other, and `why` says so. `titled_cells`:
	// bit n for a non-empty TITLE_%02d n; nullopt when the PARAM.SFO could not be read (the language is kept then). A language picked by hand
	// (`setting` one of the PS3's codes) is never changed. Called before for_game, whose exceptions apply to what this gives.
	game_language for_game_languages(game_language decided, std::string_view setting, std::string_view title_id, std::optional<uint32_t> titled_cells);

	// PS5SX3 TB14.1: the language a game is told when it is one the game is known not to survive: Twisted Metal's North American release
	// (BCUS98106 disc, NPUA80079 PSN; English, French, Spanish) reads a null pointer a few seconds after its first frame, right after it asks
	// for ID_LANG, when that is English (UK) (TB9 and TB14 reports from two consoles, 1.00 and 1.06, every run; English (US) runs play): it gets
	// English (US) instead, and `why` says so. PS5SX3 TB18.2: Ridge Racer Unbounded's North American disc (BLUS30777) the same way: its
	// main_thread stops on its own PPU trap (0x001b3b70) within half a minute when told English (UK): all 10 such runs, TB15.2-TB18;
	// English (US), German and Portuguese runs on six other consoles play. Anything else is returned as it is.
	game_language for_game(game_language decided, std::string_view title_id);

	// The menu text in the language, found by its English; empty when the language's table has none (and for English).
	std::string_view translate(lang l, std::string_view english);

	// A plural: the form for one, Russian's and Ukrainian's form for 2-4 (21-24, ...; the other languages repeat "other" there), and the rest.
	struct plural_forms
	{
		const char* one;
		const char* few;
		const char* other;
	};

	// The texts made from numbers or pieces, as printf formats (%d an int, %s a text): the same specifiers in the same order in every
	// language (make-lang.py checks it).
	struct lang_formats
	{
		const char* language_name;
		const char* played_now;                 // "Played just now"
		plural_forms played_minutes;            // %d: "Played 5 minutes ago"
		plural_forms played_hours;              // %d
		plural_forms played_days;               // %d
		const char* in_total;                   // %s: "4 h 12 min in total"
		const char* less_than_a_minute;
		const char* duration_minutes;           // %d
		const char* duration_hours_minutes;     // %d %d
		plural_forms games;                     // %d: "5 games"
		const char* earned_on;                  // %d %s %d: day, month (months_short), year
		const char* earned_on_first_day;        // the same for the 1st (French "1er")
		const char* months_short[12];
		const char* percent;                    // %d%%
		plural_forms trophies_earned;           // %d %d: "12 of 50 earned" (the form by the first number)
		const char* set_of;                     // %d %d: "Set 1 of 2"
		const char* installing_of;              // %d %d: "2 OF 5"
		const char* colon;                      // ": " (" : " in French)
		const char* libs_changed;               // %d
		const char* rec_lead;                   // "Recommended: "
		const char* rec_off_game;
		const char* rec_off_all;
		const char* rec_off_own_config;
		const char* rec_off_no_title_id;
		plural_forms rec_fixes;                 // %d
		const char* rec_needs_firmware;
		const char* rec_first_start_longer;
		const char* rec_patches_off;
		plural_forms rec_patches;               // %d
		const char* rec_fps_off_switch;
		const char* rec_fps_off_limit;
		const char* rec_fps;                    // "frame rate: " before a patch's name
		const char* rec_nothing;
		const char* first_start_notice;
		const char* rpcn_connection_failed;     // followed by RPCS3's own reason
		const char* rpcn_login_rejected;
		const char* rpcn_valid;                 // %s %s: the username, the server
		const char* rpcn_invalid_host;
		const char* rpcn_bad_username;
		const char* rpcn_bad_token;
		const char* rpcn_empty_password;
		const char* rpcn_password_failed;
		const char* rpcn_enter_password;
		const char* rpcn_saved;
		const char* rpcn_connecting;            // while the account test connects
		const char* rpcn_test_running;          // a test is already running
		const char* trophy_platinum;            // a trophy's PS5 notification
		const char* trophy_gold;
		const char* trophy_silver;
		const char* trophy_bronze;
		const char* trophy_other;
		// PS5SX3 TB9: sizes, and the Delete Game page.
		const char* decimal_point;              // "." ("," in French, German, ...)
		const char* size_kb;                    // %s: "820 KB" (the number, with its decimal point)
		const char* size_mb;                    // %s
		const char* size_gb;                    // %s
		const char* uninstall_frees;            // %s: "Deleting it frees 12.3 GB."
		plural_forms uninstall_more;            // %s %d: "/dev_hdd0/game/BLUS30127DATA and 2 more" (the form by the number)
		plural_forms uninstall_saves;           // %d %s: "2 folders, 12 MB"
		const char* uninstall_confirm;          // %s: "Delete Grand Theft Auto IV?"
		const char* uninstall_progress;         // %s %s: "3.2 GB of 12.3 GB"
		const char* uninstall_done;             // %s %s: "Grand Theft Auto IV deleted: 12.3 GB freed."
		// PS5SX3 TB9: why a game cannot start, with a part of its own (the problem formats: %s only, see translate_problem).
		const char* problem_licence;            // %s: the licence file RPCS3 wants: "PSN game without its licence: put UP0001-....rap on a USB drive ..."
		const char* start_firmware;             // %s %s: the PS3 firmware the game needs, and the one installed ("4.20", "1.91")
		// PS5SX3 TB10 (TB9: NBA 2K16 with a .rap that did not fit it was told only "did not boot: Failed to decrypt content").
		const char* problem_licence_wrong;      // %s: the licence file that is there: "PSN game whose licence UP0001-....rap does not unlock it ..."
		const char* start_incomplete;           // %s %s: how much of a disc image is there, and its full size, in GB ("1.4", "6.7") (AI-assisted)
		// PS5SX3 TB10: Settings > System Update (ps5/platform/ps5_selfupdate.h); %s is a build ("TB10") or, for the two failures, the reason in English.
		const char* update_current;             // %s: "PS5SX3 is up to date (TB9)."
		const char* update_available;           // %s: "TB10 is available: install now?"
		const char* update_badge;               // %s: "Update available: TB10"
		const char* update_failed;              // %s: "Could not check for updates: <why>"
		const char* update_start_failed;        // %s: "The installer could not be started: <why>"
		const char* update_installing;          // %s: "Updating to TB10" (the card once the installer is on its way)
		// PS5SX3 TB14.3: the disc item's speed while a disc is copied or decrypted.
		const char* disc_rate;                  // %s: "21.8 MB/s" (the number with its decimal point, or "—" when the helper has gone quiet)
		const char* disc_eta_minutes;           // %d: "about 8 min left"
		const char* disc_eta_less_minute;       // "less than a minute left"
		// PS5SX3 TB15.3: Game version's toast once a change went through.
		const char* version_set;                // %s %s: "Battlefield 3 now starts as version 1.09."
		const char* version_set_own;            // %s: "Battlefield 3 now starts as its own version, without updates."
		// PS5SX3 TB19.7: the RPCN account page's DNS server (shelf_rpcn.h) and its friends; %s a DNS server's address or an RPCN ID.
		const char* rpcn_bad_dns;               // the DNS server field is no IPv4 address RPCS3 can use
		const char* rpcn_dns_saved;             // %s: "DNS server 1.1.1.1 saved: games use it from their next start"
		const char* rpcn_dns_save_failed;       // ps5.yml could not be written (TB21: the Net block goes there)
		const char* rpcn_dns_overridden;        // %s: ps5.yml's own Net: DNS address, which games get instead
		const char* rpcn_bad_dns2;              // PS5SX3 TB23: the secondary DNS field is no IPv4 address RPCS3 can use (empty: none)
		const char* rpcn_dns2_saved;            // %s: "Secondary DNS 1.1.1.1 saved: games ask it when the DNS server gives no answer, ..."
		const char* rpcn_dns2_removed;          // the secondary DNS server was taken out
		const char* rpcn_friends_signing_in;    // %s: the username
		const char* rpcn_friends_not_set_up;    // no username or password saved
		const char* rpcn_friend_sent;           // %s: "Friend request sent to <RPCN ID>"
		const char* rpcn_friend_accepted;       // %s
		const char* rpcn_friend_removed;        // %s
		const char* rpcn_friend_rejected;       // %s
		const char* rpcn_friend_cancelled;      // %s: a request sent, taken back
		const char* rpcn_friend_not_found;      // %s
		const char* rpcn_friend_self;
		const char* rpcn_friend_blocked;        // %s
		const char* rpcn_friend_already;        // %s
		const char* rpcn_friend_refused;        // %s: any other refusal of the server
		const char* rpcn_friend_no_answer;      // the connection went before the server answered
		// PS5SX3 TB21: Settings > System Update > Download patches and settings (ps5/platform/ps5_rpcs3_db_fetch.h); the two parts of its answer.
		const char* db_patches_updated;         // %s: how many game executables the downloaded patches are for ("2214")
		const char* db_patches_current;         // the downloaded patches are the server's newest
		const char* db_patches_failed;          // %s: why not, in English
		const char* db_configs_updated;         // %s: how many games the downloaded settings are for
		const char* db_configs_failed;          // %s: why not, in English
		// (2026-11-22) the friends pages: how long ago (Players Met, Friends' Settings), and counts with their plural forms.
		const char* ago_now;                    // "just now"
		plural_forms ago_minutes;               // %d: "5 minutes ago"
		plural_forms ago_hours;                 // %d
		plural_forms ago_days;                  // %d
		plural_forms count_new;                 // %d: "3 new" (messages, in Messages' list)
		plural_forms count_new_messages;        // %d: "3 new messages"
		plural_forms count_players_met;         // %d: "12 players from your online games"
		plural_forms count_trophies;            // %d: "34 trophies"
		plural_forms count_platinum;            // %d: "2 platinum"
		plural_forms count_playing;             // %d: "10 playing" (a game's online tag)
		plural_forms label_playing_now;         // no number: "playing now" after a big number drawn on its own (the form by it)
		plural_forms label_online_now;          // no number: "online now"
	};

	const lang_formats& formats(lang l);

	// PS5SX3 TB9: a game's problem (game_entry::problem: why it cannot start, in English) in the language. A fixed text is found as translate()
	// finds it; a problem made from one of the problem formats of English (lang_formats::problem_licence, ::start_firmware, ::problem_licence_wrong,
	// ::start_incomplete), with a file name, a version or a size in it, is that language's format with the same parts. Empty when the language has
	// neither (and for English).
	std::string translate_problem(lang l, std::string_view english);

	// The form of a plural for n: one or other (French's one is 0 and 1), Russian's one, few (2-4) or many by the last digits.
	const char* plural(lang l, const plural_forms& forms, long long n);

	// printf into a string (for the formats above).
	std::string format_text(const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
		__attribute__((format(printf, 1, 2)))
#endif
		;
}
