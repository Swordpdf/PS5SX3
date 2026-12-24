// RPCS3-PS5 launcher ("the shelf"): what the launcher remembers between runs (favourites, when and how long each game was
// played, the options chosen for it, the launcher's own settings), and the options a game can be given.
//
// The file is plain text, a line each: "setting <id> <value>", "selected <game key>", "game <key> <field> <value>", and (TB8) "folder <path>".
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace shelf
{
	struct game_state
	{
		bool favorite = false;
		int64_t last_played = 0;  // unix seconds
		int64_t play_seconds = 0;
		uint32_t launches = 0;
		std::map<std::string, std::string> options; // option id -> the value chosen (absent: the game's default)
		// Not remembered (never saved): the "<name>.sprx:lle|hle" entries the global configuration gives this game for the firmware libraries
		// (see "Firmware libraries" below), the recommended settings' ones included. The program sets it just before the game's custom
		// configuration is written.
		std::vector<std::string> inherited_libs;
		// Not remembered either: of those, the entries that come from the recommended settings (a library the global configuration does not name:
		// libvdec.sprx:lle for a game RPCS3's config database says needs it).
		std::vector<std::string> recommended_libs;
		// Remembered ("libs_notice"): the notice that the first start with a recommended firmware library takes longer was shown for this game.
		bool libs_notice = false;
	};

	class user_state
	{
	public:
		game_state& game(const std::string& key);
		const game_state* find(const std::string& key) const;

		std::string setting(const std::string& id, const std::string& fallback) const;
		void set_setting(const std::string& id, const std::string& value);

		const std::string& selected() const { return m_selected; }
		void set_selected(const std::string& key);

		// PS5SX3 TB8: the folders the person added on the shelf (Settings > Library Settings > Game folders), in the order added, each with a
		// trailing '/': "folder <path>" lines. Games are looked for in them as in ps5.yml's Game Folders. add_folder is false for a folder that
		// is listed already, or one the file cannot hold (not an absolute path, a line break in it); remove_folder for one that was not listed.
		const std::vector<std::string>& folders() const { return m_folders; }
		bool add_folder(const std::string& path);
		bool remove_folder(const std::string& path);

		bool load(const std::string& path);
		bool save(const std::string& path);
		bool dirty() const { return m_dirty; }
		void touch() { m_dirty = true; }

	private:
		std::map<std::string, game_state> m_games;
		std::map<std::string, std::string> m_settings;
		std::vector<std::string> m_folders;
		std::string m_selected;
		bool m_dirty = false;
	};

	// One thing that can be set for a game. The first choice is the default ("Game default"): nothing is written, and the game's configuration
	// decides (the launcher's file with the recommended settings, or a file of the game's own). PS5SX3 TB9: every other choice, RPCS3's own default
	// value among them, is the person's, and wins over both (see options_over_own_config).
	struct option_choice
	{
		std::string label;
		std::string value; // as the YAML has it
	};

	struct option_def
	{
		std::string id;
		std::string label;
		std::string help;
		std::string yaml_section; // "Video"
		std::string yaml_key;     // "Resolution Scale"
		bool yaml_quote = false;  // the value is a string
		std::vector<option_choice> choices;
	};

	const std::vector<option_def>& game_option_defs();

	// PS5SX3 TB17.4: a row without Game default (there is none since the clean-licence build) follows a row of Settings:
	// until the person picks a choice for the game it shows, and the game gets, that setting's value (a choice's value); once picked, the game keeps
	// its own (stored even when it is the setting's value; Reset to defaults alone takes it away). The id of that Settings row, or nullptr for a
	// row whose first choice is Game default.
	const char* option_follows_setting(const option_def& def);

	// The index of the choice a game has for an option (0, the default, when none; for a row that follows a setting, see
	// option_follows_setting, the index of `followed`, the setting's value, when the game has none: 0 when no choice has that value).
	size_t option_choice_index(const option_def& def, const game_state& game, std::string_view followed = {});

	// PS5SX3 TB23 (AI-assisted; the owner: "in the games settings we should make a more compacted menu based on the type of the setting. similar
	// to ps5sx2"): Game Settings as PS5SX2's options sheet has it since 2.41, a short home and a page for each type of setting. The home: the
	// recommended settings, the two options changed most (Resolution scale, Frame generation), a row for each page (what is set on it at its
	// right) and Reset to defaults. Only where a row is drawn changes: the options, their ids and the values stored for them are
	// game_option_defs()'s, as before.
	struct option_page
	{
		const char* name;             // "Picture" (English: the menu translates it)
		const char* tagline;          // what is on it, under its contents in the home's right column
		const char* icon;             // its icon among sl1kz's (rpcs3/ps5/shelf/icons): "ingame_settings_video"
		std::vector<std::string> ids; // its rows in order: options' ids, and libs_option_id for the Firmware libraries row
	};

	const std::vector<option_page>& game_option_pages();

	// A row of Game Settings: an option (`index` into game_option_defs()), a page's row on the home (`index` into game_option_pages()), the
	// Firmware libraries row (it opens their page), or Reset to defaults (the home's last).
	struct option_row
	{
		enum class kind
		{
			option,
			page,
			libraries,
			reset,
		};

		kind k = kind::option;
		size_t index = 0;
	};

	// The rows of the home (`page` -1, or any number that is not a page) or of one page. Every option is on exactly one of them: one that neither
	// the home nor a page names goes at the end of the last page, so that an option added later shows before it is given its place.
	std::vector<option_row> game_option_rows(int page);

	// The page an option's row (or libs_option_id's) is on, -1 for the home's (and for an id that is no option).
	int game_option_page_of(std::string_view id);

	// The custom configuration RPCS3 reads for the game (config/custom_configs/config_<ID>.yml): the options that are not on
	// their default, and, when the person chose firmware libraries for the game or the recommended settings add some, RPCS3's
	// "Core: Libraries Control" list (see below). An option without a YAML section (the "defaults" switch) writes nothing itself.
	// Empty when all are on their default.
	std::string make_custom_config(const game_state& game);

	// The first line of the files this launcher writes (it never replaces or removes a custom configuration without it).
	constexpr const char* custom_config_marker = "# Written by the RPCS3-PS5 launcher";

	// PS5SX3 TB9 (the owner: the shelf's choices win): a game with a configuration file of its own (<game path>.yml, or a custom configuration
	// without the marker, such as the one RPCS3's in-game "Save custom configuration?" writes with every setting in it) is read by RPCS3 instead of
	// the launcher's, which is never written over it. What the person chose for the game on the sheet is put over that file in memory when the game
	// boots (ps5/platform/ps5_game_options.h; the file itself is not changed): the options not on their first choice, as a configuration's text
	// with the same lines make_custom_config writes, and the firmware libraries chosen, as entries of RPCS3's "Core: Libraries Control" list, each
	// replacing what the boot's list says about its library. Nothing else: an option on Game default leaves the file's value, and the recommended
	// settings (the config database's and the title's files, the recommended libraries) stay out of such a game, as before.
	struct own_config_options
	{
		std::string settings;               // "Video:\n  Write Color Buffers: false\n" (no marker line), or empty
		std::vector<std::string> libraries; // "libvdec.sprx:lle", sorted
		std::vector<std::string> words;     // for the logs: "Write Color Buffers false", "Resolution Scale 200", "libvdec.sprx:lle"

		bool empty() const { return settings.empty() && libraries.empty(); }
	};

	own_config_options options_over_own_config(const game_state& game);

	// ---- recommended settings ----
	//
	// What is known to help a game: the settings RPCS3's config database and the title's own files give it, the PS3 firmware's video library for
	// the games that need it, RPCS3's patches for the game, and the frame-rate patches (Unlock FPS, 60 FPS) with the Vblank Rate / Frame limit /
	// Clocks scale they need (rpcs3/ps5/title/game_configs_wiki, game_configs, game_patches; shelf_defaults.h). They are on for every game until the
	// person says otherwise. The first option of the sheet, "defaults" (opt.defaults in launcher.txt), turns all of them off for the game: its value
	// "off". config/no-game-defaults.txt turns them off for every game, config/no-default-patches.txt only the patches, config/no-fps-defaults.txt only
	// the frame-rate patches. A game with a configuration file of its own gets none of them (that file replaces the launcher's); PS5SX3 TB9: the
	// options the person chose for it still go over that file (options_over_own_config).

	constexpr const char* defaults_option_id = "defaults";

	// Whether the recommended settings are on for the game (its own switch).
	bool defaults_on(const game_state& game);

	// The options the person chose for the game that are a setting of RPCS3's configuration, by path ("Video/Frame limit" -> "30"; a string value
	// without its quotes). A frame-rate patch is not turned on when its settings contradict one (ps5/platform/ps5_patch_defaults.cpp).
	std::map<std::string, std::string> chosen_settings(const game_state& game);

	// ---- firmware libraries ----
	//
	// The PS3's system libraries (the .sprx files of the firmware's dev_flash/sys/external) run in RPCS3 either as its own built-in
	// versions (HLE) or as the firmware's code (LLE). RPCS3's table g_prx_list says which each one is by default; a configuration overrides
	// that with "Core: Libraries Control", a list of "<name>.sprx:lle" and "<name>.sprx:hle". Some games need an override (libvdec.sprx:lle for
	// the opening videos of several EA games, for one), which RPCS3's desktop program offers as Advanced, "Firmware Libraries".
	//
	// A game's own list REPLACES the global one (config.yml's, ps5.yml's), it is not added to it. So the list written for a game here starts
	// from what the global configuration says (game_state::inherited_libs) and applies the person's choices over it.
	//
	// The option "libs" of a game (opt.libs in launcher.txt) holds the person's choices: those libraries whose way differs from what the game
	// would get without the option (the global configuration's, else the table's default), as the list's entries separated by commas, with no
	// spaces ("libvdec.sprx:lle,libaudio.sprx:lle"). A value that is not that is ignored.

	constexpr const char* libs_option_id = "libs";

	struct firmware_library
	{
		std::string name;         // "libvdec.sprx"
		bool hle_default = false; // RPCS3 runs its built-in version unless told otherwise (false: it loads the firmware's)
	};

	// The person's choices: library name -> true for the firmware's code (LLE), false for RPCS3's built-in version (HLE).
	using library_choices = std::map<std::string, bool, std::less<>>;

	// Which libraries the shelf offers: the ones RPCS3's table knows, except liblv2 and libsysmodule (the system itself), the libsysutil
	// family (RPCS3's own tooltip: for development only) and libsre (SPURS: RPCS3's built-in version cannot start one, so only the firmware's
	// code runs games).
	bool library_offered(std::string_view name);

	// A file name RPCS3's table can hold: letters, digits and '_' before ".sprx".
	bool valid_library_name(std::string_view name);

	// "libvdec.sprx:lle" -> "libvdec.sprx", true. False for anything else.
	bool parse_library_entry(std::string_view text, std::string& name, bool& lle);

	// The option's value as choices (at most 256; `ignored` counts what was not an entry; a library named both ways is LLE, as in RPCS3),
	// and back (sorted by name, so a value has one spelling).
	library_choices parse_library_choices(std::string_view value, size_t* ignored = nullptr);
	std::string format_library_choices(const library_choices& choices);

	// The list the game's custom configuration carries: `inherited` (entries as the global configuration has them) with the choices applied
	// over it, a choice winning for its library; sorted, without repeats. Entries of `inherited` that are not valid ones are dropped (RPCS3
	// only looks the table's names up, so they did nothing).
	std::vector<std::string> effective_libraries(const std::vector<std::string>& inherited, const library_choices& choices);

	// The entries the recommended settings add under the global configuration's list: those of `recommended` (as the wiki and shipped files have
	// them) whose library `base` does not name at all, either way (what the person's ps5.yml or config.yml says about a library is theirs and wins).
	// Valid entries only, sorted, without repeats.
	std::vector<std::string> recommended_additions(const std::vector<std::string>& base, const std::vector<std::string>& recommended);

	// Of those (recommended_additions(base, recommended)), the entries this firmware can run: none unless the firmware is all there (`firmware_ready`),
	// and only for a library the firmware has (`firmware_libraries`: the names of the libraries of its dev_flash/sys/external RPCS3 can be told to
	// load either way) that the shelf offers.
	std::vector<std::string> usable_recommended(const std::vector<std::string>& base, const std::vector<std::string>& recommended, bool firmware_ready,
		const std::vector<std::string>& firmware_libraries);

	// Which way a library runs for a game, and where that comes from.
	enum class library_source
	{
		table,        // RPCS3's table of defaults
		inherited,    // the global configuration (config.yml, ps5.yml)
		recommended,  // the recommended settings (the config database's list for the game)
		chosen,       // the person
	};

	struct library_state
	{
		bool lle = false;
		library_source source = library_source::table;
	};

	// `inherited` is the list the game gets without the person's choices: the global configuration's entries and, when the recommended settings are
	// on, `recommended` (the entries of it that came from them) in it.
	library_state library_state_of(const firmware_library& lib, const library_choices& choices, const std::vector<std::string>& inherited,
		const std::vector<std::string>& recommended = {});

	// Makes `lib` run as the firmware's code (lle) or as the built-in version, keeping `choices` a list of differences: when that is how the
	// game would run without the option, the library's choice is removed.
	void choose_library(library_choices& choices, const std::vector<std::string>& inherited, const firmware_library& lib, bool lle);

	// The choices that name one of `libs` (what the firmware has and the sheet offers). A choice for a library that is not there (a firmware
	// without it, a launcher.txt edited by hand) can be neither seen nor undone on the page, so it is not counted and not written.
	library_choices usable_library_choices(const library_choices& choices, const std::vector<firmware_library>& libs);

	// What the program tells the interface about a game's firmware libraries (ui::set_library_provider): asked when the options sheet opens,
	// so that a firmware installed while the shelf is up counts.
	enum class firmware_state
	{
		ready,       // the PS3 firmware's libraries are installed
		missing,     // no PS3 firmware
		incomplete,  // an installation that did not finish
	};

	enum class libs_block
	{
		none,
		no_title_id,  // the game has no title ID, so it has no custom configuration
		// The game has a custom configuration this launcher did not write. PS5SX3 TB9: no longer a block (the page opens and its choices count):
		// they are put over that file when the game boots (options_over_own_config); the recommended libraries stay out.
		own_config,
	};

	struct library_info
	{
		firmware_state firmware = firmware_state::missing;
		libs_block block = libs_block::none;
		std::vector<firmware_library> libs;  // what can be chosen (the offered libraries the firmware has)
		// The entries the game gets without the person's choices: the global configuration's and, under them, the recommended ones. For a game with a
		// configuration file of its own (PS5SX3 TB9), that file's list when it has one (it replaces the global one, as any game's list does).
		std::vector<std::string> inherited;
		std::vector<std::string> recommended; // of those, the entries that come from the recommended settings (see recommended_additions)
	};
}
