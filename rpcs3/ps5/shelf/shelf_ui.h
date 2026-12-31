// RPCS3-PS5 launcher ("the shelf"): the interface. It holds what the screen shows (the tabs, the rail of games, the options of a
// game, its trophies, the launch), reads the controller as `input_state` and turns it into movement (everything on springs), and
// draws into a `painter` and a `background`. It does not touch Vulkan or files: the pictures come from the art cache, the trophies
// from the program, what is remembered goes to the user state, and what it wants the program to do is handed back as actions.
//
// Copyright (C) 2026 swordpdf, Phillow, Bushigan
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_art.h"
#include "shelf_defaults.h"
#include "shelf_disc.h"
#include "shelf_folders.h"
#include "shelf_friends.h"
#include "shelf_hometile.h"
#include "shelf_lang.h"
#include "shelf_library.h"
#include "shelf_padmap.h"
#include "shelf_paint.h"
#include "shelf_patches.h"
#include "shelf_render.h"
#include "shelf_rpcn.h"
#include "shelf_state.h"
#include "shelf_trophies.h"
#include "shelf_uninstall.h"
#include "shelf_versions.h"
#include "shelf_cache.h"

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace shelf
{
	namespace button
	{
		constexpr uint32_t up = 1u << 0;
		constexpr uint32_t down = 1u << 1;
		constexpr uint32_t left = 1u << 2;
		constexpr uint32_t right = 1u << 3;
		constexpr uint32_t cross = 1u << 4;
		constexpr uint32_t circle = 1u << 5;
		constexpr uint32_t square = 1u << 6;
		constexpr uint32_t triangle = 1u << 7;
		constexpr uint32_t l1 = 1u << 8;
		constexpr uint32_t r1 = 1u << 9;
		constexpr uint32_t l2 = 1u << 10;
		constexpr uint32_t r2 = 1u << 11;
		constexpr uint32_t options = 1u << 12;
		constexpr uint32_t touch = 1u << 13;
	}

	// The controller as the interface reads it: the buttons held now, and the left stick (-1 to 1, y down).
	struct input_state
	{
		uint32_t held = 0;
		float lx = 0.0f;
		float ly = 0.0f;
	};

	// What the launcher shows while it installs packages (.pkg) it found: one after the other, each with how far it is.
	struct install_view
	{
		bool active = false;
		int index = 0;         // which package (1 is the first)
		int count = 0;         // of how many
		std::string title;     // "Grand Theft Auto IV"
		std::string detail;    // "Update 1.08 · BLUS30127 · 18 MB"
		float progress = 0.0f; // of this package, 0 to 1
		std::string kicker;    // the line above the title, or empty for "INSTALLING PACKAGE n OF m"
		std::string status;    // the line under the bar, or empty for "Installing…"
		std::string note;      // the words under the panel, or empty for the packages' own
		bool slowed = false;   // PS5SX3 TB9: the console slows the install's writes down: the words under the panel say so
	};

	// What the interface asks the program to do.
	// (2026-11-22) RPCN's live numbers (the RPCN Browser): the Online Status card's QR code and Square's page
	inline constexpr const char* k_rpcn_stats_url = "https://rpcs3.net/rpcn";

	struct ui_action
	{
		enum class type
		{
			none,
			launch,          // boot games[game]
			rescan,          // look for games again (and for new packages)
			set_display_hz,  // the "display_hz" setting changed: the display mode should follow
			rpcn_save,       // save the account fields below (PS5SX3 TB19.7: and the DNS server; the DNS server alone when the account is empty)
			rpcn_test,       // save, then connect and authenticate with the account fields below
			stop_install,    // stop installing packages
			folders_changed, // TB8: the person added or removed a game folder (user_state::folders): give the list again and look for games
			uninstall_plan,  // TB9: the Delete Game page opened: work out what deleting the game `key` takes (set_uninstall_plan)
			uninstall,       // TB9: delete the game `key` as the plan given says, its save data too when `with_saves`
			check_update,    // TB10: Settings > System Update > Check for updates: read latest.json (update_checked with what it says)
			download_db,     // TB21: Settings > System Update > Download patches and settings: RPCS3's patch and config databases (db_downloaded)
			install_update,  // TB10: Cross on "<build> is available: install now?": start the installer, then close (update_started)
			quit,
			launch_disc,     // PS5SX3 TB10: start the disc in the drive (set_disc), whose copy the library does not have yet
			restore_defaults, // PS5SX3 TB13: Cross on "Restore recommended settings?": put the game's own configuration aside (`key`; empty: every game's)
			game_data_move,   // PS5SX3 TB14: Game data location: move the game data folder to `key` (a folder of game_data_view's places)
			game_data_empty,  // PS5SX3 TB14: ... or use `key` as it is (Start empty)
			game_data_resume, // PS5SX3 TB14: ... go on with the move that stopped (game_data_view::pending_to)
			game_data_move_all,     // PS5SX3 TB15: Move everything: all of PS5SX3's data (its root) to `key` (a place's root_folder)
			game_data_root_resume,  // PS5SX3 TB15: ... go on with such a move that stopped (game_data_view::pending_root_to)
			game_data_root_console, // PS5SX3 TB15: the drive of PS5SX3's data is not connected: the console's storage from the next start
			disc_copy_folder,       // PS5SX3 TB15: the Game folders page: PS3 discs are copied to `key` (a folder of the list) from now on
			cache_sizes,      // PS5SX3 TB15: Clear caches' card opened: the sizes of the game `key`'s caches (empty: every game's) (set_cache_plan)
			cache_clear,      // PS5SX3 TB15: Cross on the card: clear `cache_choice` of the plan given (cache_finished)
			disc_choice,      // PS5SX3 TB15: Triangle on the disc item: `key` "play" (play it from the drive) or "copy" (copy it to the console);
			                  // TB18.1: for this time the disc is in, and "again" (copy it again although its copy is finished)
			game_versions,    // PS5SX3 TB15.3: Game version's card opened: the versions of the game `key` (set_version_menu)
			game_version_set, // PS5SX3 TB15.3: Cross on a version of the card: put the game `key` on `version` (version_finished)
			home_tile,        // PS5SX3 game tiles: Triangle > Add to / Remove from Home Screen for the game `key` (`add`; shelf_hometile.h)
			// PS5SX3 TB19.7: the RPCN account page's friends (shelf_rpcn.h; the program answers with set_rpcn_friends).
			rpcn_friends,       // its friends list opened, or Triangle on it: sign in with the saved account (again after a failure), read the lists
			rpcn_friend_add,    // send a friend request to `key` (an RPCN ID), or accept the one `key` sent
			rpcn_friend_remove, // remove the friend `key`, reject the request `key` sent, or take back the one sent to `key`
			rpcn_friends_close, // the page closed: the friends list's connection is let go (unless the XMB stays signed in: the launcher decides)
			// PS5SX3 friends (shelf_friends.h): the Friends column and its page.
			rpcn_chat_send,     // send `text` (shelf::chat_clean's) to the friend `key`
			rpcn_chat_read,     // the conversation with the friend `key` was seen: its unread messages are read
			rpcn_status,        // Online Status: look at RPCN again (its answer time)
			// PS5SX3 friends step 2 (PS5SX3's server): your profile, and a friend's.
			social_about,       // About me: `text`
			social_builtin,     // a built-in picture: `number` (-1: no picture)
			social_picture,     // a picture of your own: `key` "game:<a game's key>" (its icon) or "file" (avatar.png on a USB drive or in the PS5SX3 folder)
			social_switch,      // `key` "share_trophies", "share_playing" or "discord" set to `add`
			social_delete,      // everything PS5SX3's server keeps of you, deleted
			social_rejoin,      // after a delete: PS5SX3's server used again (a new, empty profile)
			social_friend,      // the friend `key`'s profile page opened: their trophies
			social_shares,      // (2026-11-22) Friends' Settings opened for the game whose title ID is `key`
			social_share,       // (2026-11-22) your settings for the game `key` shared: `text` (shelf::options_text), "" not any more
			open_browser,       // (2026-11-22) the PS5's own web browser on the page `key` (Online Status: RPCN's live numbers)
			cover_wanted,       // (2026-11-22) the LaunchBox image of a game you don't have: `key` its key, `text` its file (set_cover answers)
			rpcn_invite_accept, // (2026-11-22) Cross on a friend's game invite: the invite `key` (its id) goes with the game that starts now (title ID `text`)
			rpcn_invite_drop    // (2026-11-22) Square on it: the invite `key` taken off the list
		};

		type kind = type::none;
		int game = -1;
		std::string key;         // uninstall_plan, uninstall, restore_defaults: the game's key (restore_defaults: empty for every game)
		bool with_saves = false; // uninstall: the person ticked the save data
		bool add = false;        // home_tile: make the game's tile (else take it off)
		cache_choice cache = cache_choice::everything; // cache_clear: what goes (TB15)
		version_row version;     // game_version_set: the row chosen (TB15.3)
		std::string rpcn_host;
		std::string rpcn_npid;
		std::string rpcn_password; // empty means keep the already saved derived password
		std::string rpcn_token;
		std::string rpcn_dns;      // PS5SX3 TB19.7: the DNS server field as typed (shelf::dns_server_value reads it)
		std::string rpcn_dns2;     // PS5SX3 TB23: the secondary DNS server field as typed (shelf::secondary_dns_value; "" none)
		bool rpcn_password_changed = false;
		std::string text;          // PS5SX3 friends: rpcn_chat_send's message, social_about's text
		int number = -1;           // PS5SX3 friends step 2: social_builtin's picture
	};

	class ui
	{
	public:
		ui(art_cache& art, user_state& state);

		// The games (which must outlive their use here; the art cache is given the same list).
		void set_games(const std::vector<game_entry>* games);

		// PS5SX3 TB10: the PS3 disc in the drive (shelf_disc.h), the Game column's first item while there is one: what the PS5SX3 Helper is doing
		// with it (copying, decrypting, waiting for its key, ready, stopped), and for a ready one the library's game that is its copy (`game`, an
		// index in the games: Cross starts it as the game's own item does; while the library does not have it, ui_action::launch_disc). A change
		// that adds or takes away the item waits until the interface is idle (the column does not change under a sheet or a start); then the
		// focus stays on its item, or, on the Game column at rest, goes up to the disc (as the PS3's does when a disc goes in).
		void set_disc(const disc_view& disc);
		const disc_view& disc() const { return m_disc; }

		// PS5SX3 game tiles: what the PS5SX3 Helper says of the games' home screen tiles (shelf_hometile.h), given again about once a second:
		// the options column's "Add to Home Screen" / "Remove from Home Screen" row and the line under the game's facts. Without it no such row.
		void set_home_tiles(const home_tiles_view& view) { m_home_tiles = view; }

		// The games' trophies by game_entry::key: each game's sets, as RPCS3 keeps them (most games have one). It replaces what was
		// there; a game without an entry has none yet (RPCS3 installs a game's set the first time the game starts). It may come at
		// any time, also while the trophy sheet is open, which then stays on its set and on its focused trophy.
		void set_trophies(std::map<std::string, std::vector<trophy_set>> by_game_key);

		// The options sheet's "Firmware libraries" row (shelf_state.h, "firmware libraries"): asked about the game each time the sheet opens (and when
		// the game's "Recommended settings" are switched), so that a firmware installed meanwhile counts. `recommended_on` is the game's own switch.
		// Without it the row says the PS3 firmware is needed.
		using library_provider = std::function<library_info(const game_entry&, bool recommended_on)>;
		void set_library_provider(library_provider provider) { m_lib_provider = std::move(provider); }

		// The line under the options sheet's title about the game's recommended settings (shelf_defaults.h): asked each time the sheet opens and when
		// the switch changes. The game's state is null for a game that was never given an option.
		using defaults_provider = std::function<defaults_info(const game_entry&, const game_state*)>;
		void set_defaults_provider(defaults_provider provider) { m_defaults_provider = std::move(provider); }

		// Seconds to add to unix time for the clock in the corner, and the line under "Starting" while a game loads.
		void set_clock_offset(int64_t seconds) { m_clock_offset = seconds; }
		void set_clock_12h(bool twelve_hour) { m_clock_12h = twelve_hour; }
		void set_launch_status(const std::string& text) { m_launch_status = text; }

		// The menu's language (PS5SX3 PR #2; seven since 2026-10-17, shelf_lang.h): the "language" setting, or with "Same as the console"
		// (its default) the PS5's system language when the menu has it. Russian and Greek only when the menu's fonts can draw them
		// (set_scripts: the launcher asks the text atlas); otherwise English.
		void set_console_language(lang l) { m_console_lang = l; }
		void set_scripts(bool cyrillic, bool greek)
		{
			m_cyrillic = cyrillic;
			m_greek = greek;
		}
		bool language_available(lang l) const { return (!lang_is_cyrillic(l) || m_cyrillic) && (!lang_is_greek(l) || m_greek); }

		// What a settings row shows, and starts from, while the person has not set it: the program's own default when it is not the row's
		// first choice ("trophy_popups": what ps5.yml's "Trophy Popups" says, which the games get while the row is not set).
		void set_setting_default(const std::string& id, const std::string& value) { m_setting_defaults[id] = value; }
		lang language() const;
		bool french() const { return language() == lang::fr; }

		// The English texts drawn in another language that have no translation yet, each once a session (the launcher logs them with the
		// language), so that a changed English text cannot lose its translation unnoticed.
		std::vector<std::string> take_untranslated() { return std::exchange(m_untranslated, {}); }

		// PS5SX3 TB9: a game's problem (game_entry::problem, why it cannot start: the scan's English, with a file name or a version in some) in
		// the menu's language (translate_problem). One without a translation stays English and is handed to take_untranslated() as localize() does.
		std::string problem_text(std::string_view english) const;

		// PS5SX3 TB9: the keys of the games whose start the shelf refused (a game with a problem: the toast says why), for the launcher's log.
		std::vector<std::string> take_refused() { return std::exchange(m_refused, {}); }

		// A short message over the interface for `seconds` (a line that is too long for the screen is shortened).
		void show_toast(const std::string& text, float seconds)
		{
			m_toast = text;
			m_toast_time = seconds;
			m_toast_total = seconds;
			m_toast_avatar.clear();
		}

		// PS5SX3 friends: the same card with the friend's picture in place of the icon (a friend came online, started a game, wrote, asks).
		void show_friend_toast(const std::string& name, const std::string& text, float seconds)
		{
			show_toast(text, seconds);
			m_toast_avatar = name;
		}

		// A line for the About page (version, folders).
		void set_about(const std::vector<std::pair<std::string, std::string>>& lines) { m_about = lines; }

		// The account manager deliberately receives only whether a password exists. The saved derived password is never copied into
		// the interface, rendered, or put into a ui_action. A newly entered password lives only until the program hashes and saves it.
		// PS5SX3 TB19.7: `dns` is the DNS server the page saves (config.yml's Net: DNS address; "8.8.8.8" when it sets none). TB23: `dns2`
		// the secondary DNS server (Net: Secondary DNS address; "" none).
		void set_rpcn_account(const std::string& host, const std::string& npid, bool has_password, const std::string& token, const std::string& dns,
			const std::string& dns2 = {});
		void set_rpcn_status(const std::string& text, bool success);

		// PS5SX3 TB19.7: the account page's friends panel (its Friends row): what the program has of the friends list (shelf_rpcn.h), given
		// whenever it changes. Opening the panel asks for it (ui_action::rpcn_friends); Add friend types an RPCN ID on the page's keyboard and asks
		// for the request (rpcn_friend_add); Cross on a request received accepts it (rpcn_friend_add); Square twice on a friend, a request received
		// or one sent removes, rejects or takes it back (rpcn_friend_remove); Triangle reads the list again (or signs in again). The focus stays on
		// its entry while the lists change.
		void set_rpcn_friends(const rpcn_friends_view& view);
		void set_cover(const std::string& key, const std::string& path) { m_covers[key] = path; } // (2026-11-22) a cover_wanted's answer

		// (2026-11-22) A USB keyboard (ps5/input/ps5_usb_keyboard.h): whether its keys are wanted (the friends page's keyboard is open, or
		// Messages with a conversation chosen, where Enter or a character opens that keyboard; the launcher asks every frame), and the keys
		// typed since the last frame: characters type, Backspace deletes, Enter is Options (send, accept), Esc is Circle.
		bool typing_wanted() const;
		void type_keys(std::vector<typed_key> keys);
		// (2026-11-22) A USB keyboard's keys when nothing is typed: the arrows as the D-pad (each key, and each repeat of a held one, one step),
		// Enter as Cross, Esc and Backspace as Circle, Tab as Triangle; they count in the next update() as the pad's presses do.
		void key_presses(const std::vector<typed_key>& keys);

		void update(float dt, const input_state& in, int64_t now_unix);
		void draw(painter& p, background& bg);

		bool take_action(ui_action& out);

		// The sounds the interface wants played (a click for each step, and so on), one at a time. Denied (TB8): what was asked for cannot
		// be done (a game that cannot start, a page that cannot open), and a toast says why.
		enum class sound { tick, tab, select, back, open, denied };
		bool take_sound(sound& out);

		// The library page's words while there are no games: whether a scan is running, and where games are looked for.
		void set_scanning(bool scanning) { m_scanning = scanning; }
		void set_places(const std::vector<std::string>& places) { m_places = places; }
		// Whether the PS3 firmware is missing: the empty library page says so first, with what to do. Without it no game starts, and
		// before only a game in the library said it, so a new console was told to add games and nothing else. (AI-assisted)
		// `bad_file` is what it says instead when a PS3UPDAT.PUP was found and cannot be used (English, as game_entry::problem), or empty.
		void set_firmware_missing(bool missing, std::string bad_file) { m_firmware_missing = missing; m_firmware_bad_file = std::move(bad_file); }
		// The disc images in the game folders that are no PS3 game's (another console's), and archives and other large files there, by file name: the
		// empty library page names them. Before, a player who had copied one there read "No games yet" and where to put games. (AI-assisted)
		void set_unreadable_images(std::vector<std::string> names) { m_unreadable_images = std::move(names); }

		// The Game folders page (Settings > Library Settings, PS5SX3 TB8): the folders games are looked for in, as the program has them (the
		// usual places that are there, ps5.yml's Game Folders, the ones added on the page), and the picker's look at the console's storage
		// (shelf_folders.h's look_at; "" for the places). A folder added or removed on the page is changed in the user state (user_state::folders)
		// and the program is told (ui_action::folders_changed): it gives the list again and looks for games. Without a provider the picker has
		// no place to start from. PS5SX3 TB15: the square button on a folder makes it the one PS3 discs are copied to (ui_action::disc_copy_folder;
		// the list's game_folder::disc_copies marks it, its copies_why refuses it), and Library Settings' column says which.
		void set_game_folders(std::vector<game_folder> folders);
		using folder_provider = std::function<folder_listing(const std::string& dir)>;
		void set_folder_provider(folder_provider provider) { m_folder_provider = std::move(provider); }

		// A game's Patches page (Triangle's column, PS5SX3 TB8; shelf_patches.h): the program lists the game's patches as it will boot (asked when the
		// page opens, a frame after it shows "Reading…", and after "Back to Recommended"), and turns one on or off (`index` in that list) or puts
		// the game's back to the recommended set (`index` -1), writing it at once; false with the reason when it could not. Without them the page
		// says the game has no patch.
		using patch_provider = std::function<patch_page(const game_entry&)>;
		using patch_switcher = std::function<bool(const game_entry&, int index, bool on, std::string& error)>;
		void set_patch_provider(patch_provider provider, patch_switcher switcher)
		{
			m_patch_provider = std::move(provider);
			m_patch_switcher = std::move(switcher);
		}

		// A game's Delete Game page (Triangle's column, PS5SX3 TB9; shelf_uninstall.h): opening it asks the program what deleting the game takes
		// (ui_action::uninstall_plan; the page says it is working it out until set_uninstall_plan), and shows it: what goes, with the paths and
		// sizes, the save data as a box to tick (not ticked), what stays. Cross on "Delete Game" asks once more ("This cannot be undone"), then the
		// program deletes it (ui_action::uninstall), says how far it is (set_uninstall_progress: files and folders gone, bytes freed) and how it
		// ended (uninstall_finished): when everything went the page closes, a toast says how much was freed and the focus goes to the next game
		// (the program then gives the games again); otherwise the page says why it stopped. Nothing else can be done while it deletes.
		void set_uninstall_plan(const uninstall_plan& plan);
		void set_uninstall_progress(uint64_t entries, uint64_t bytes);
		void uninstall_finished(const uninstall_result& result);
		bool uninstall_busy() const { return m_mode == mode::uninstall && m_un_step == un_step::deleting; }

		// Packages being installed: a panel over everything, and the controller only stops it (circle) meanwhile.
		void set_install(const install_view& v);
		bool installing() const { return m_install.active; }

		// PS5SX3 TB10: Settings > System Update (ps5/platform/ps5_selfupdate.h). The program says which build this is ("TB9") and what each look
		// at latest.json found. A check the person asked for (Check for updates, ui_action::check_update) shows its answer: that PS5SX3 is up to
		// date, why the check failed, or the question "TB10 is available: install now?" on a card over everything, with the build's notes (Cross
		// asks the program to start the installer, ui_action::install_update; Circle leaves it). The check at start (asked = false) only says
		// "Update available: TB10": a toast, and under System Update in the Settings column. Once the installer is on its way (update_started)
		// the card says PS5SX3 closes now; update_start_failed() closes the card and says why (a toast: no ELF loader, no installer, ...).
		enum class update_found { error, current, newer, available };
		enum class update_failure { no_installer, no_loader, elsewhere, other };
		void set_this_build(const std::string& build) { m_upd_this = build; }
		void set_update_known(const std::string& build, const std::string& notes) // (a later session: what an earlier check found, said nowhere)
		{
			m_upd_latest = build;
			m_upd_notes = notes;
		}
		void update_checked(update_found found, const std::string& build, const std::string& notes, const std::string& error, bool asked);
		// PS5SX3 TB21: the answer to ui_action::download_db (`message`: what came down and what did not, in the menu's language).
		void db_downloaded(const std::string& message);
		void update_started();
		void update_start_failed(update_failure why, const std::string& detail);
		bool update_card_open() const { return m_upd_step != upd_step::none; }

		// PS5SX3 TB13: Restore recommended settings, on a game (Triangle's column) or for every game (Settings > System Settings). Cross asks
		// once more on a card ("Restore recommended settings?", what is put aside and what stays), as the Delete Game page does; Cross there asks
		// the program (ui_action::restore_defaults), which puts the files aside and says how it went (restore_finished: a toast).
		void restore_finished(size_t moved, bool ok);
		bool restore_card_open() const { return m_rst_open; }

		// PS5SX3 TB15: Clear caches (shelf_cache.h), on a game (Triangle's column) or for every game (Settings > System Settings > Clear all
		// caches): a card over everything, as Restore recommended settings'. It asks the program for the sizes (ui_action::cache_sizes; "Working
		// out the sizes…" until set_cache_plan), shows the three choices with their sizes (a game's: Shaders, PPU and SPU caches, Everything) or
		// the total, and Cross asks for the clear (ui_action::cache_clear); the card shows its progress (set_cache_progress) until cache_finished
		// (a toast with what was freed, or why it stopped). cache_refused closes the card with a toast (a scan, an install or a deletion is on).
		void set_cache_plan(const cache_plan& plan);
		void set_cache_progress(uint64_t bytes);
		void cache_finished(const cache_result& result);
		void cache_refused(const std::string& english);
		bool cache_card_open() const { return m_cc_step != cc_step::none; }

		// PS5SX3 TB15.3: Game version (shelf_versions.h), on a game (Triangle's column): a card over everything, as Clear caches'. It asks the
		// program for the game's versions (ui_action::game_versions; "Looking for the game's versions…" until set_version_menu), lists them
		// (Newest, the game's own, each update: installed, chosen, kept on the console, downloaded, or what choosing it downloads), and Cross
		// on one asks for it (ui_action::game_version_set). The card closes then: the install panel shows the downloads and installs, and
		// version_finished says how it ended (a toast). version_refused closes the card with a toast (a scan, an install or a deletion is on).
		void set_version_menu(const version_menu& menu);
		void version_finished(bool ok, const std::string& title, const std::string& version, const std::string& english_error);
		void version_refused(const std::string& english);
		bool version_card_open() const { return m_vc_step != vc_step::none; }

		// PS5SX3 TB14: Settings > Library Settings > Game data location (ps5/filesystem/ps5_hdd0.h). Its card lists the places the game data folder
		// can be (the provider, asked when it opens: the console's storage and the connected drives, each with its free space and file system;
		// FAT32 and read-only drives cannot be chosen, exFAT is marked); Cross on another place asks Move (the game data copied there, then
		// deleted here) or Start empty (the new place as it is, the old one kept), and asks the program (ui_action::game_data_move or
		// game_data_empty with the folder; game_data_resume for a move that stopped). The program shows the move on the install panel (Circle
		// stops it: it goes on later) and says how it ended with a toast. `now` is the place in use, for the Settings column's line.
		using game_data_provider = std::function<game_data_view()>;
		void set_game_data_provider(game_data_provider provider) { m_gd_provider = std::move(provider); }
		void set_game_data_now(const game_data_place& now, bool missing)
		{
			m_gd_now = now;
			m_gd_now_missing = missing;
			m_gd_now_known = true;
		}
		bool game_data_card_open() const { return m_gd_step != gd_step::none; }
		std::string game_data_place_name(const game_data_place& place) const; // "USB drive 2", in the menu's language

		// True while a toast is on the screen (a queue of them waits for it).
		bool toast_showing() const { return m_toast_time > 0.0f; }

		// True while the interface is on its browsing screens (not in a game's options or trophies, and not starting a game): when
		// the games can be replaced without the person noticing.
		bool idle() const { return m_mode == mode::browse && !m_side_open; }

		// True while a game is being started (the interface is showing its "Starting" screen).
		bool launching() const { return m_mode == mode::launching; }
		int selected_game() const;

		// For the art cache: the games (as indices) in the order the interface shows them, and where the selection is in it.
		const std::vector<int>& art_order() const { return m_view.empty() ? m_sorted : m_view; }
		int art_center() const;

		// After 1.0 (an open issue: the list stutters the first time each game's name comes up): once a frame, a few letters of the names near the
		// selection, made while nothing moves. A name is drawn in another face when it gets the focus, and all its letters that were new to that face
		// were made in that one frame. (AI-assisted)
		void prepare_names(text_atlas& atlas);

		// The games whose pictures the cache must not let go of.
		void pinned(int out[2]) const
		{
			out[0] = m_bg_a.game;
			out[1] = m_bg_b.game;
		}

	private:
		enum class mode { browse, options, libraries, rpcn, trophies, folders, picker, patches, uninstall, launching, padmap, friends };
		enum class tab { library, recent, favorites, settings, count };
		enum class focus { rail, tabs };

		// The orders of the trophy sheet's list (Triangle goes round them).
		enum class trophy_sort { game, earned, not_earned, grade, count };

		// What the hero's trophy pill shows for a game: all its sets together.
		struct trophy_summary
		{
			int count = 0;
			int unlocked = 0;
			int percent = 0;
			trophy_grade best = trophy_grade::unknown; // the best grade earned so far
		};

		struct bg_layer
		{
			int game = -1;
			const texture* sharp = nullptr;
			const texture* blur = nullptr;
			float aspect = 16.0f / 9.0f;
		};

		struct repeat
		{
			float held = 0.0f;
			float next = 0.0f;
			bool active = false;
		};

		// Actions
		void rebuild_view(bool keep_selection);
		void select(int view_index, bool instant);
		void change_tab(int delta);
		void set_tab(tab t, bool instant);
		void open_options();
		void close_options();
		// PS5SX3 TB23: Game Settings' pages (game_option_pages()): Cross on a page's row of the home opens it, Circle comes back to that row.
		void open_option_page(int page);
		void close_option_page();
		std::string option_page_summary(size_t page) const; // what is set on a page for the game: "Upscaling: FSR 1 · Anisotropic filtering: 16x +1"
		void draw_icon_file(painter& p, const char* file, float cx, float cy, float size, const color& c); // one of sl1kz's icons by its file's name
		void start_launch();
		void toggle_favorite();
		void step_option(int row, int delta);
		void step_setting(int row, int delta, bool activate);
		void open_rpcn();
		void close_rpcn();
		void begin_rpcn_edit();
		void finish_rpcn_edit(bool accept);
		void emit_rpcn_action(ui_action::type type);
		std::string* rpcn_field();    // PS5SX3 TB19.7: the field the keyboard types in (the focused row's, or the friend's RPCN ID)
		size_t rpcn_field_limit() const;
		void update_rpcn_friends(int n_up, int n_down); // PS5SX3 TB19.7: the friends panel's controls
		void keep_rpcn_friend_shown(const std::vector<rpcn_friend_row>& rows);
		void emit_rpcn_friend(ui_action::type type, const std::string& name);
		void draw_rpcn_friends(painter& p, float dx);

		// PS5SX3 friends: the Friends column's page (a second-level page, as the others): Messages (the conversations at the left, the focused one's
		// messages at the right, the keyboard under them), Add Friend (an RPCN ID on the keyboard) and Online Status.
		// (PS5SX3 friends step 2: a friend's profile, the comparison of your trophies with theirs, your own profile)
		enum class fp_kind { chat, add, status, profile, compare, me, met, shares, feed, invites };
		void open_friends_page(fp_kind kind, const std::string& with);
		void close_friends_page();
		void update_friends_page(int n_up, int n_down, int n_left, int n_right);
		void draw_friends_page(painter& p, float open);
		void draw_chat(painter& p, float dx);
		void draw_add_friend(painter& p, float dx);
		void draw_online_status(painter& p, float dx);
		void draw_keyboard(painter& p, const rect& panel, const std::string& title, const std::string& value, const char* accept_label);
		void draw_avatar(painter& p, const std::string& name, const rect& r, float grow, int online); // online: -1 no dot, 0 offline, 1 online
		void draw_builtin_avatar(painter& p, int n, const rect& r);                                    // PS5SX3 friends step 2
		void send_chat(const std::string& text);
		const rpcn_friend* find_friend(const std::string& name) const;
		std::string friend_line(const rpcn_friend& f, color& c) const; // "Playing Gran Turismo 6", "In the XMB", "Online", "Offline"
		std::vector<std::string> chat_names() const;                    // the Messages page's conversations (shelf::chat_order)
		void mark_chat_read();                                          // the focused conversation is seen: ui_action::rpcn_chat_read once
		// PS5SX3 friends step 2: a friend's profile page (its rows), the trophy comparison (the games you both have), your profile page.
		std::vector<std::string> profile_rows() const;                  // "message", "compare", "remove", "block", "back"
		std::vector<std::pair<const trophy_set*, const shelf::trophy_game*>> compare_games() const;
		std::vector<std::string> me_rows() const;                       // "picture", "about", "share_trophies", "share_playing", "discord", "delete", "back"
		std::vector<int> picture_games() const;                         // the games whose icon can be your picture
		void update_friend_profile(int n_up, int n_down);
		void update_compare(int n_up, int n_down);
		void update_my_profile(int n_up, int n_down, int n_left, int n_right);
		void draw_friend_profile(painter& p, float dx);
		void draw_compare(painter& p, float dx);
		void draw_my_profile(painter& p, float dx);
		void draw_profile_head(painter& p, const std::string& name, const friend_profile* prof, float dx); // picture, name, doing, About me
		// A trophy summary (level, trophies, platinums, games, then up to `games_shown` games with their progress) from y on, x to x + w.
		void draw_trophy_summary(painter& p, const std::vector<shelf::trophy_game>& games, float x, float y, float w, size_t games_shown);
		void draw_play_time(painter& p, const friend_profile& prof, float x, float y, float w, const char* title); // (2026-11-22)
		void draw_met(painter& p, float dx);                             // (2026-11-22) Players Met
		void draw_feed(painter& p, float dx);                            // (2026-11-22) What's New
		void draw_invites(painter& p, float dx);                         // (2026-11-22) Game Invites
		int invite_game(const game_invite& it) const;                    // (2026-11-22) an invite's game in the library, -1 none
		// (2026-11-22, the owner: "Friends' game settings") the page of a game's settings shared by friends (from the game's Options): its rows
		// (Undo after a friend's were taken, Share, Stop sharing while shared, then each friend's), what Cross does on one, and what the game has
		// that can be shared.
		struct share_row
		{
			enum class kind { undo, share, stop, friend_entry };
			kind k = kind::share;
			size_t index = 0;
		};
		void open_shares(const game_entry& g, int index);
		std::vector<share_row> share_rows() const;
		void shares_activate(const share_row& row);
		bool share_row_acts(const share_row& row) const; // (Cross does something there: its hint shows)
		std::map<std::string, std::string> my_shareable() const;
		void draw_shares(painter& p, float dx);
		// (2026-11-22, the owner: "how do we improve the ui on those?") Online Status: one of your games by a title ID or title (-1: none), the
		// rows Up and Down go through (your games), going to one, a game's picture and row, the Live mark, RPCN's QR code.
		int game_by(std::string_view title_id, std::string_view title) const;
		std::string ago_text(int64_t then) const;          // (2026-11-22) "5 minutes ago" in the menu's language
		std::string online_tag(const game_entry& g) const; // (2026-11-22) "Online: PS Rewired · 10 playing", "" for a game no network runs
		std::vector<int> status_games() const;
		void go_to_game(int game);
		void draw_game_badge(painter& p, const rect& r, const std::string& title, int game);
		void draw_status_row(painter& p, const rect& row, const std::string& title, int game, int players, int most, bool focused);
		void draw_live(painter& p, float x, float y, int64_t updated, bool from_left = false); // (x: its right end, or with from_left its left)
		rect draw_rpcn_qr(painter& p, const rect& box);
		std::string friends_play_line(const game_entry& g) const;         // (2026-11-22) "Bob is playing this", "Ellie has played this"
		void emit_social(ui_action::type type, const std::string& key = {}, const std::string& text = {}, int number = -1, bool add = false);
		int repeated(uint32_t bit, float dt, uint32_t held);
		const game_entry* current() const;

		// The recommended settings' line (shown under the options sheet's title)
		void load_defaults();

		// The firmware libraries page (shown inside the options sheet)
		void load_libraries();
		void open_libraries();
		void close_libraries();
		void toggle_library();
		void reset_library();
		void store_library_choices(const library_choices& choices);
		library_choices library_choices_of_game() const;
		std::string libs_reason() const;                     // why the row cannot be opened, or empty
		std::string own_config_note() const;                 // PS5SX3 TB9: the game has a configuration file of its own (the options go over it), or empty
		std::string libs_row_value(color& c) const;
		std::string library_help(const firmware_library* lib) const;
		void draw_libraries(painter& p, float dx);

		// The trophy sheet
		void open_trophies();
		void close_trophies();
		void step_trophy(int delta);
		void sort_trophies(int keep_id);
		void scroll_trophies(bool instant);
		int trophy_game() const;                            // the sheet's game (an index in the games), or -1
		const std::vector<trophy_set>* trophy_sets() const; // the sheet's game's sets, or null
		const trophy_set* trophy_shown() const;             // the set the sheet shows, or null
		int trophy_focused_id() const;                      // the focused trophy's id, or -1

		// The XMB (2026-10-17, AI-assisted): the PS3's cross-media bar. The categories along the top (Users, Settings, Game, Network), the
		// focused category's items in a column centred under its icon (the focused one at a fixed place, the one before it above the
		// row), and the options column at the right edge (Triangle on a game, Cross on a settings page). The game sheets, the trophies,
		// the account page and the starting of a game are opened from it as before.
		// PS5SX3 friends: a fifth category, Friends, as the PS3's last one: you, Add Friend, Messages, the requests, the friends; and Online Status in
		// the Network column.
		enum class xmb_cat { users, settings, game, network, friends, count };
		enum class xmb_kind { player, quit, page, folder_recent, folder_favorites, game, empty, rpcn, discord, disc,
			friend_me, friend_add, friend_messages, friend_invites, friend_feed, friend_met, friend_received, friend_entry, friend_sent, net_status };
		struct xmb_item
		{
			xmb_kind kind = xmb_kind::empty;
			int index = -1; // the game (an index in the games), the settings page, or the Friends column's item (in m_friend_items)
		};

		// A row of the options column: a setting's title, one of its choices, an action, or a line of text.
		struct side_row
		{
			enum class kind { title, choice, action, text };
			kind k = kind::text;
			std::string label;
			std::string id;    // the setting, or the action
			std::string value; // the choice's value
			bool checked = false;
			bool dim = false;  // PS5SX3 game tiles: an action Cross does not take now (drawn dimmer; the shelf says why)
		};

		void xmb_rebuild();                         // the focused category's items (m_items), after any change to them
		std::vector<xmb_item> xmb_items_of(xmb_cat cat) const; // a category's items (TB8: another category's column while the row slides)
		bool less_motion() const;                   // TB8: the wave Still, the shelf's one choice of less motion
		const xmb_item* xmb_focused() const;        // or null
		void xmb_set_row(int row, bool instant);
		void xmb_set_cat(int cat, bool instant);
		void xmb_activate();                        // Cross on the focused item
		void xmb_open_folder(tab t);
		void xmb_close_folder();
		void update_xmb(int n_up, int n_down, int n_left, int n_right);
		void open_side();
		void close_side();
		std::vector<side_row> side_rows() const;
		void side_activate(const side_row& r);
		void choose_setting(const std::string& id, const std::string& value);
		std::string game_line(const game_entry& g, const char* separator) const; // "Played 2 hours ago · 4 h 12 min in total", in the menu's language
		std::string count_text(size_t games) const;        // "5 games"
		void theme_colors(color& centre, color& wave) const;
		void draw_xmb(painter& p, float a);
		void draw_xmb_column(painter& p, int cat, float dx, float a); // TB8: a category's column, dx from the column's line
		void draw_xmb_item(painter& p, const xmb_item& it, float d, float grow, float a, float dx = 0.0f);
		void draw_xmb_icon(painter& p, int icon, float cx, float cy, float size, const color& c);
		void draw_xmb_tile(painter& p, const xmb_item& it, const rect& r, float grow, float a);

		// The disc item (PS5SX3 TB10, AI-assisted): set_disc's view, put in place when the interface is idle; what it says.
		void apply_disc(const disc_view& d);
		void activate_disc();                                  // Cross on it
		bool disc_choice_open() const;                         // TB15: it can be switched between playing it from the drive and copying it (TB15.3: a row of its options column)
		void switch_disc_choice();                             // ... and does so (TB18.1: for this time the disc is in)
		const char* disc_choice_label() const;                 // TB18.1: that row's value: Play the copy, Play from disc or Copy to storage
		void copy_disc_again();                                // TB18.1: its finished copy made again (the "Copy again" row)
		bool disc_again_open() const;                          // ... offered (a finished copy, no copy running, not just asked for)
		void choose_disc(bool play);                           // TB15.2: the answer to its question (state choose): Cross plays it from the disc; TB15.3: its options column copies it
		bool disc_sheet_open() const;                          // TB15.3: Triangle on it opens its options column (its title ID is known), as a game's does
		const game_entry* disc_game() const;                   // ... the game it stands for there: the library's copy, else the disc itself (m_disc_entry)
		float disc_text_w() const;                             // TB15.3: how wide its lines go (narrower while the options column is open beside it)
		std::string disc_line(painter& p, bool& warn) const;   // the line under its name (warn: drawn amber)
		std::string disc_speed_text() const;                   // TB14.3: "21.8 MB/s  ·  about 8 min left" while it copies or decrypts
		bool disc_speed_own_line(painter& p) const;            // ... on a line of its own (too long to follow the line under its name)
		std::vector<std::string> disc_body(painter& p, size_t* warn_from = nullptr) const; // the lines under that one while it is focused (what to do; from
		                                                       // *warn_from on: drawn amber, TB15.1's slow copy note)
		std::string disc_progress_text() const;                // "3.2 GB of 14.7 GB"
		std::string disc_error_text() const;                   // why it stopped, in a few words
		void draw_disc_tile(painter& p, const rect& r, float grow);
		void draw_side(painter& p, float a);
		void draw_clock(painter& p, float a);
		// The XMB's second-level pages (Game Settings, Firmware libraries, RPCN account, Trophies): the header at the top left (a game's
		// picture, or an icon on the theme's colour, then the page's name and what it is about), a row's focus bar, the right column's shade.
		void draw_page_header(painter& p, int game, int icon, const std::string& title, const std::string& sub, float dx);
		void draw_page_focus(painter& p, const rect& row);
		void draw_page_shade(painter& p, float dx);

		// The Game folders page and its folder picker (PS5SX3 TB8, AI-assisted): the folders games are looked for in, each with where it comes
		// from, and "Add a folder…" at the end, which opens the picker in the page's place: the places of the console's storage, then a folder's
		// folders under "Use this folder". Circle goes up a folder, from a place back to the places, from the places back to the page.
		struct pick_row
		{
			enum class kind { place, use, folder };
			kind k = kind::folder;
			std::string label; // English for a place and "Use this folder" (drawn translated), a folder's own name
			std::string path;  // with a trailing '/'
			std::string value; // at the right: a place's path, the games in the folder
		};

		void open_folders();
		void close_folders();
		void remove_game_folder();
		void open_picker();
		void picker_list(const std::string& dir, const std::string& focus, float from);
		void picker_back();
		void picker_use();
		void scroll_list(spring& scroll, int row, int count, int window);
		void draw_folders(painter& p, float open);
		void draw_picker(painter& p, float dx);
		std::string folder_count_text(int games, bool more) const; // "5 games", "300+ games"
		std::string place_label(const pick_row& r) const;          // "USB drive 2", in the menu's language
		std::vector<std::string> wrap_path(painter& p, face f, const std::string& path, float px, float max_w, size_t max_lines) const;

		// A game's Patches page (PS5SX3 TB8, AI-assisted; the design's Patches board): the game's patches as checkboxes, each with its note
		// (recommended, its author, its notes); Cross turns one on or off, Square puts the game's back to the recommended set.
		void open_patches();
		void close_patches();
		void load_patches();
		void toggle_patch();
		void reset_patches();
		void draw_patches(painter& p, float open);
		// PS5SX3 TB21: the Button Mapping page (shelf_padmap.h): every game's (Settings > System Settings) or a game's (its Triangle column).
		void open_padmap(bool for_game);
		void close_padmap();
		int padmap_rows() const;
		padmap::map padmap_effective() const;
		void padmap_change(int dir);
		void padmap_default_row();
		void padmap_reset();
		void padmap_store();
		void draw_padmap(painter& p, float open);

		// A game's Delete Game page (PS5SX3 TB9, AI-assisted): its steps (the plan being worked out, shown, the second question, the deletion,
		// where it stopped), and its rows: one for each part that goes (the game, its updates, its game data, its caches), the save data's box, and
		// "Delete Game".
		enum class un_step { planning, ready, confirm, deleting, failed };

		struct un_row
		{
			enum class kind { part, saves, action };
			kind k = kind::part;
			uninstall_part part = uninstall_part::game;
		};

		void open_uninstall();
		void close_uninstall();
		std::vector<un_row> un_rows() const;
		std::string un_row_label(const un_row& r) const;
		std::string un_body(const un_row& r) const;    // what the right column says about the row
		std::string un_storage_text() const;           // "Your own copy of the game: it is deleted from the USB drive, ..."
		std::string un_kept_text() const;              // "Kept: your save data, trophies, ..."
		int un_game() const;                           // the page's game (an index in the games), or -1
		void draw_uninstall(painter& p, float open);
		void draw_uninstall_dialog(painter& p, float a);
		std::string size_text(uint64_t bytes) const;   // "12.3 GB" in the menu's language ("12,3 Go")

		// Settings > System Update (PS5SX3 TB10, AI-assisted): the card of an update the person can install (the question, the build's notes),
		// then "Starting the installer…" and "PS5SX3 closes now".
		enum class upd_step { none, ask, starting, closing };
		void draw_update_card(painter& p, float a);

		// PS5SX3 TB13: Restore recommended settings' card (the question); `key` the game's, empty for every game.
		void open_restore(const std::string& key, const std::string& title);
		void draw_restore_card(painter& p, float a);

		// PS5SX3 TB15: Clear caches' card: the sizes being worked out, the choices, the clear.
		enum class cc_step { none, sizing, choose, clearing };
		void open_cache_card(const std::string& key, const std::string& title);
		void update_cache_card(int n_up, int n_down);
		void draw_cache_card(painter& p, float a);

		// PS5SX3 TB15.3: Game version's card: the versions being looked for, then the list.
		enum class vc_step { none, loading, choose };
		void open_version_card(const std::string& key, const std::string& title);
		void update_version_card(int n_up, int n_down);
		void draw_version_card(painter& p, float a);
		std::string version_row_label(const version_row& r) const;
		std::string version_row_value(const version_row& r) const;

		// TB14: Game data location's card: the places (list), then Move or Start empty (confirm). TB15: or Move everything (all of PS5SX3's
		// data), or the console's storage while the drive of PS5SX3's data is not connected.
		enum class gd_step { none, list, confirm };
		enum class gd_choice { move, empty, move_all, use_console };
		std::vector<gd_choice> gd_choices(int place) const;     // what the confirm card offers for a place (in m_gd.places)
		bool gd_no_room(const game_data_place& pl) const;      // TB15.3: a drive too full for the game data and for all of the data
		bool gd_all_offered(const game_data_place& pl) const;  // TB15.3: its confirm card has Move everything (greyed when it cannot move)
		bool gd_all_fits() const;                               // all of PS5SX3's data fits on the confirm card's place
		void choose_disc_copy_folder();                         // TB15: Square on the Game folders page
		void open_game_data();
		void update_game_data(int n_up, int n_down);
		std::vector<int> gd_rows() const;                       // the list's rows: places (indices), -1 the pending move's "Resume" (-2 TB15's of all the data)
		std::string gd_place_value(const game_data_place& pl) const; // what the list says at a place's right
		std::string gd_help(int row) const;                     // the line under the list for its focused row
		bool gd_move_fits() const;                              // the game data fits on the confirm card's place
		void draw_game_data_card(painter& p, float a);

		// Drawing
		void update_background(float dt);
		void draw_top_bar(painter& p, float a);
		void draw_hero(painter& p, float a);
		void draw_hero_text(painter& p, int game, float alpha, float dx);
		void draw_rail(painter& p, float a);
		void draw_hints(painter& p, float a);
		void draw_socials(painter& p, float a); // TB26: the owner's handles at the top left (ps5_credits.h), on every shelf screen, not a setting
		void draw_options(painter& p, float a);
		void draw_trophies(painter& p, float open);
		void draw_trophy_row(painter& p, const rect& row, const trophy_entry& t, bool focused, float a);
		void draw_trophy_pill(painter& p, float x, float y, const trophy_summary& s, float a);
		void draw_settings(painter& p, float a);
		void draw_rpcn(painter& p, float a);
		void draw_empty(painter& p, float a);
		void draw_launch(painter& p, float a);
		void draw_install(painter& p, float a);
		void draw_tile(painter& p, int game, const rect& r, float selected, float alpha, float pulse);
		void draw_button(painter& p, const rect& r, const char* icon, const std::string& label, bool primary, float a);
		float draw_key(painter& p, float x, float y_mid, const char* label, float alpha);
		void hint(painter& p, float& x, float y, const char* icon, const std::string& label, float a);
		void hint_pair(painter& p, float& x, float y, const char* key_a, const char* key_b, const std::string& label, float a);
		std::string localize(std::string_view english) const;
		std::string setting_value(const char* id, const std::string& first_choice) const;
		// PS5SX3 TB17.4: the choice a game's options row shows (a row that follows a setting shows the setting's value until the game has its own,
		// option_follows_setting), and whether the person chose it for the game (the dot before the value).
		size_t shown_choice(const option_def& def, const game_state& game) const;
		bool option_chosen(const option_def& def, const game_state& game) const;
		std::string grade_name(trophy_grade g) const;
		std::string earned_on(int64_t unix_seconds) const;
		std::string percent_text(int percent) const;

		art_cache& m_art;
		user_state& m_state;
		const std::vector<game_entry>* m_games = nullptr;
		std::vector<char> m_names_ready;            // for each game: prepare_names is done with it
		std::vector<int> m_sorted;                    // all games by title
		std::vector<int> m_view;                      // what the current tab shows (game indices)
		std::vector<ui_action> m_actions;
		std::vector<sound> m_sounds;

		mode m_mode = mode::browse;
		tab m_tab = tab::library;
		focus m_focus = focus::rail;
		int m_sel = 0;                                // in m_view
		spring m_scroll;                              // the rail's position in tiles
		std::map<int, spring> m_tile;                 // per view position: how selected the tile is (0 to 1)
		int m_row = 0;                                // the focused row of the options sheet or the settings page
		spring m_sheet;                               // the options sheet's slide (0 hidden, 1 open)
		spring m_launch;                              // 0 to 1 while a game is started
		float m_launch_time = 0.0f;
		bool m_launch_sent = false;

		// The trophies (set_trophies), and the trophy sheet.
		std::map<std::string, std::vector<trophy_set>> m_trophies;
		std::map<std::string, trophy_summary> m_trophy_summary;
		std::string m_trophy_game;                    // the key of the game whose trophies the sheet shows
		int m_trophy_set = 0;                         // which of its sets
		int m_trophy_row = 0;                         // the focused row (a position in m_trophy_order)
		std::vector<int> m_trophy_order;              // the set's trophies (indices) in the order the list shows them
		trophy_sort m_trophy_sort = trophy_sort::game;
		spring m_trophy_sheet;                        // the sheet's slide (0 hidden, 1 open)
		spring m_trophy_scroll;                       // the list's scroll, dp
		float m_trophy_fade = 1.0f;                   // the list fading in after a new order or set (0 to 1)

		// The firmware libraries page. m_lib_info is what the provider said when the sheet opened. The libraries are in two lists (0: RPCS3
		// runs its built-in version unless told otherwise, 1: it loads the firmware's); the focused row and the scroll belong to the list shown.
		library_provider m_lib_provider;
		defaults_provider m_defaults_provider;
		defaults_info m_defaults_info;                // what the provider said when the sheet opened (or the switch changed)
		bool m_have_defaults = false;
		library_info m_lib_info;
		std::vector<firmware_library> m_lib_pages[2];
		int m_lib_page = 0;
		int m_lib_row = 0;
		int m_lib_return_row = 0;                     // the options sheet's row to come back to
		spring m_lib_scroll;                          // the list's scroll, in rows
		spring m_opt_scroll;                          // Game Settings' rows' scroll, in rows (TB16.4: more rows than fit)
		int m_opt_page = -1;                          // TB23: the Game Settings page shown (game_option_pages()), -1 its home
		float m_swap = 1.0f;                          // the sheet's content fading in after a change between the options and the libraries (0 to 1)

		// The background
		bg_layer m_bg_a, m_bg_b;
		spring m_bg_mix;
		spring m_bg_blur;
		spring m_bg_dim;
		color m_accent{0.35f, 0.45f, 0.95f, 1.0f};

		// The text of the hero, cross-fading from the game before.
		int m_hero_from = -1;
		int m_hero_to = -1;
		float m_hero_t = 1.0f;
		int m_hero_dir = 1;
		int m_last_game = -1;                         // the last game that was selected (its art stays behind the settings page)

		// The tabs' underline
		spring m_tab_x, m_tab_w;

		// The interface fading in at the start, and the pulse of the focus ring.
		float m_intro = 0.0f;
		float m_time = 0.0f;
		float m_sheen = -1.0f;
		int64_t m_now = 0;
		int64_t m_clock_offset = 0;
		bool m_clock_12h = false;
		lang m_console_lang = lang::en;
		bool m_cyrillic = false; // the menu's fonts draw Russian (set_scripts)
		bool m_greek = false;    // and Greek
		std::map<std::string, std::string> m_setting_defaults; // set_setting_default()
		mutable std::set<std::string, std::less<>> m_untranslated_seen; // localize(): the misses reported this session
		mutable std::vector<std::string> m_untranslated;               // and the ones not taken yet
		std::vector<std::string> m_refused;                            // TB9: start_launch(): the games it did not start, not taken yet

		// 2026-10-07 (AI-assisted): every button counts as held when a session starts, so that one still held from the game (Options of
		// the Touch Pad + Options chord that left it) counts only once it has been let go: it does not open the trophy sheet.
		uint32_t m_prev_held = ~0u;
		uint32_t m_pressed = 0;
		uint32_t m_key_pressed = 0;   // (2026-11-22) key_presses' buttons, for the next update()
		int m_key_steps[4] = {};       // and its direction steps (up, down, left, right)
		repeat m_repeat[5];   // up, down, left, right; (2026-11-22) Square: held, it keeps deleting on the friends page's keyboard
		int m_square_repeats = 0;
		std::string m_launch_status;
		std::vector<std::pair<std::string, std::string>> m_about;
		std::string m_rpcn_host = "np.rpcs3.net";
		std::string m_rpcn_npid;
		std::string m_rpcn_password;
		std::string m_rpcn_token;
		std::string m_rpcn_edit_original;
		std::string m_rpcn_status;
		bool m_rpcn_has_password = false;
		bool m_rpcn_password_changed = false;
		bool m_rpcn_password_changed_original = false;
		bool m_rpcn_editing = false;
		bool m_rpcn_shift = false;
		bool m_rpcn_status_success = false;
		int m_rpcn_key_x = 0;
		int m_rpcn_key_y = 0;
		int m_rpcn_return_row = 0;
		// PS5SX3 TB19.7: the DNS server field, and the friends panel: the program's view of the list, whether the focus is in the panel, its
		// focused row and the first one shown, the RPCN ID typed for Add friend, and the entry whose removal Square asked for once.
		std::string m_rpcn_dns{k_default_dns};
		std::string m_rpcn_dns2; // PS5SX3 TB23: the secondary DNS server field ("" none)
		rpcn_friends_view m_rpcn_friends;
		bool m_rpcn_friends_open = false;
		int m_rpcn_friend_row = 0;
		int m_rpcn_friend_top = 0;
		std::string m_rpcn_friend_id;
		std::string m_rpcn_confirm;
		// PS5SX3 friends: the Friends column's items (shelf::friends_items of the view), the page (which, its slide), the Messages page's focus (the
		// conversation, whether the focus is on the replies under it and which one, how far up its messages are scrolled), the keyboard (open, its
		// text, its focused key, capitals), the friend whose removal or blocking the options column asked about once, the conversation last marked
		// read (and how many were unread then), and the notification card's friend.
		std::vector<friends_item> m_friend_items;
		fp_kind m_fp = fp_kind::chat;
		spring m_fp_page;
		std::string m_chat_with;
		bool m_chat_reply = false;
		int m_chat_scroll = 0;
		bool m_kb_open = false;
		std::string m_kb_text;
		std::vector<typed_key> m_typed; // (2026-11-22) a USB keyboard's keys for the next update
		int m_kb_x = 0;
		int m_kb_y = 0;
		bool m_kb_shift = false;
		std::string m_friend_confirm;
		std::string m_chat_read_sent;
		std::string m_toast_avatar;
		// PS5SX3 friends step 2: the profile page's friend and focused row, the comparison's game and scroll, your profile page's picture panel
		// (open, its tab: built-in, from a game, from USB; the focused picture or game; the game list's first row shown).
		std::string m_fp_friend;
		int m_fp_row = 0;
		// (2026-11-22) Friends' Settings: the game's key, title ID, name and index (its picture), and, once a friend's were taken, the settings it had
		// before (Undo; this session only).
		std::string m_shares_key;
		std::string m_shares_title_id;
		std::string m_shares_game;
		int m_shares_index = -1;
		std::optional<std::map<std::string, std::string>> m_shares_undo;
		// (2026-11-22) the RPCN card's QR code (rpcs3.net/rpcn): its modules, 1 dark, row by row; size 0 not made yet, -1 it could not be made
		std::vector<uint8_t> m_rpcn_qr;
		int m_rpcn_qr_size = 0;
		// (2026-11-22) Online Status: the focused row of your games (-1 none); your games by title ID and by title (status_key), made again
		// when the library changes.
		int m_status_row = -1;
		// (2026-11-22) LaunchBox images of games you don't have, by key: the file once it came, "" when there is none (the letter tile).
		std::map<std::string, std::string> m_covers;
		mutable const void* m_title_index_src = nullptr;
		mutable size_t m_title_index_n = 0;
		mutable std::map<std::string, int> m_title_by_id;
		mutable std::map<std::string, int> m_title_by_name;
		int m_cmp_game = 0;
		int m_cmp_top = 0;
		bool m_pic_open = false;
		int m_pic_tab = 0;
		int m_pic_index = 0;
		int m_pic_top = 0;
		std::string m_toast;
		float m_toast_time = 0.0f;
		float m_toast_total = 0.0f;
		bool m_scanning = false;
		std::vector<std::string> m_places;
		bool m_firmware_missing = false;
		std::string m_firmware_bad_file;
		std::string firmware_missing_text() const;
		std::vector<std::string> m_unreadable_images;
		std::string unreadable_images_text() const;

		// The Game folders page and its picker (TB8).
		std::vector<game_folder> m_game_folders;    // set_game_folders()
		folder_provider m_folder_provider;
		int m_folders_row = 0;                      // the focused row: a folder, or the last one ("Add a folder…")
		spring m_folders_scroll;                    // the list's scroll, in rows
		spring m_folders_page;                      // the page's slide (0 hidden, 1 shown)
		std::string m_folders_focus;                // a folder to focus once the program's list has it (one just added)
		std::string m_pick_dir;                     // the folder the picker shows ("" for the places)
		std::vector<pick_row> m_pick_rows;
		int m_pick_row = 0;
		spring m_pick_scroll;                       // the picker's scroll, in rows
		float m_pick_swap = 1.0f;                   // the picker's list coming in after a change of folder (0 to 1)
		float m_pick_from = 1.0f;                   // and from where: 1 the right (into a folder), -1 the left (up)
		bool m_pick_unreadable = false;             // the folder shown could not be read
		std::vector<std::string> m_pick_places;     // the places' folders (a place's own folder goes back up to the places)

		// A game's Patches page (TB8).
		patch_provider m_patch_provider;
		patch_switcher m_patch_switcher;
		patch_page m_patches;                       // what the provider said
		std::string m_patch_game;                   // the page's game (its key)
		int m_patch_row = 0;
		int m_patch_wait = 0;                       // frames until the provider is asked (the page shows "Reading…" first)
		std::string m_patch_error;                  // why the last change was not written, or empty
		spring m_patch_scroll;                      // the list's scroll, in rows
		spring m_patch_sheet;                       // the page's slide (0 hidden, 1 shown)
		// PS5SX3 TB21: the Button Mapping page
		bool m_pm_for_game = false;                 // a game's page (else every game's)
		std::string m_pm_game;                      // that game (its key)
		bool m_pm_own = false;                      // the game has a map of its own (else it follows every game's)
		padmap::map m_pm_map;                       // the page's map: every game's, or the game's own (with its explicit defaults)
		int m_pm_row = 0;
		spring m_pm_scroll;
		spring m_pm_sheet;

		// A game's Delete Game page (TB9).
		std::string m_un_key;                       // the page's game (its key), its title and its ID as the page opened
		std::string m_un_title;
		std::string m_un_id;
		un_step m_un_step = un_step::planning;
		uninstall_plan m_un_plan;                   // what the program said deleting it takes
		int m_un_row = 0;
		bool m_un_saves = false;                    // the save data's box is ticked
		uint64_t m_un_entries = 0;                  // the deletion so far (files and folders), and the bytes they held
		uint64_t m_un_bytes = 0;
		std::string m_un_error;                     // why it stopped (English, a text of the menu), and where
		std::string m_un_error_path;
		spring m_un_sheet;                          // the page's slide (0 hidden, 1 shown)
		spring m_un_dialog;                         // the card over it: the second question, the progress, where it stopped
		spring m_un_bar;                            // the progress bar, eased
		// Settings > System Update (TB10).
		std::string m_upd_this;                     // this build ("TB9")
		std::string m_upd_latest;                   // the newer build latest.json names, once a check found one ("TB10")
		std::string m_upd_notes;                    // its notes
		bool m_upd_checking = false;                // a check the person asked for is running
		bool m_db_busy = false;                     // TB21: Download patches and settings is running
		upd_step m_upd_step = upd_step::none;
		spring m_upd_card;                          // the card (0 hidden, 1 shown)
		// Restore recommended settings (TB13).
		bool m_rst_open = false;                    // the card asks
		std::string m_rst_key;                      // the game's key, or empty for every game
		std::string m_rst_title;                    // the game's title (the card's second line), or empty
		spring m_rst_card;                          // the card (0 hidden, 1 shown)
		// Clear caches (TB15).
		cc_step m_cc_step = cc_step::none;
		std::string m_cc_key;                       // the game's key, or empty for every game
		std::string m_cc_title;                     // the game's title (the card's second line), or empty
		cache_plan m_cc_plan;                       // the sizes the program gave
		int m_cc_row = 0;                           // the focused choice (0 shaders, 1 PPU and SPU, 2 everything)
		uint64_t m_cc_total = 0;                    // what the clear frees, and what it freed so far
		uint64_t m_cc_done = 0;
		spring m_cc_card;                           // the card (0 hidden, 1 shown)
		spring m_cc_bar;                            // its progress bar, eased
		// Game version (TB15.3).
		vc_step m_vc_step = vc_step::none;
		std::string m_vc_key;                       // the game's key
		std::string m_vc_title;                     // the game's title (the card's second line)
		version_menu m_vc_menu;                     // the versions the program gave
		int m_vc_row = 0;                           // the focused row
		int m_vc_top = 0;                           // the first row shown (a window of k_vc_rows)
		spring m_vc_card;                           // the card (0 hidden, 1 shown)
		// Game data location (TB14).
		game_data_provider m_gd_provider;
		game_data_view m_gd;                        // what the provider said when the card opened
		game_data_place m_gd_now;                   // set_game_data_now()
		bool m_gd_now_missing = false;
		bool m_gd_now_known = false;
		gd_step m_gd_step = gd_step::none;
		gd_step m_gd_shown = gd_step::list;         // what the card draws (the last step while it fades out)
		int m_gd_row = 0;                           // the list's focused row (in gd_rows())
		int m_gd_target = -1;                       // the confirm card's place (in m_gd.places)
		int m_gd_choice = 0;                        // ... and its choice (an index in gd_choices(m_gd_target))
		spring m_gd_card;                           // the card (0 hidden, 1 shown)
		install_view m_install;                       // what the program says is being installed
		install_view m_install_shown;                 // what the panel shows (the last package while it fades out)
		spring m_install_fade;                        // the panel (0 hidden, 1 shown)
		spring m_install_bar;                         // the bar, eased towards m_install.progress
		bool m_install_stopping = false;
		float m_width = 1920.0f;
		float m_dt = 0.0f;

		// The XMB's state.
		xmb_cat m_cat = xmb_cat::game;
		std::vector<xmb_item> m_items;              // the focused category's column
		int m_xmb_row[static_cast<int>(xmb_cat::count)] = {};
		tween m_cat_x;                              // where the category row is (in categories; TB8: a 0.2 s slide, exact at rest)
		spring m_xmb_scroll;                        // where the focused column is (in rows)
		std::map<int, spring> m_xmb_grow;           // per row of the focused column: how focused it is (0 to 1)
		float m_cat_fade = 1.0f;                    // the column fading in after a folder opens or closes (the wave Still: a change of category too)
		int m_prev_cat = -1;                        // TB8: the category left last (the wave Still: its column fades out in place)
		spring m_rpcn_page;                         // TB8: the RPCN account page's slide (0 hidden, 1 shown)
		int m_rpcn_shown_row = 0;                   // ... and its focused row as it slides out (m_row is the settings' again by then)
		bool m_folder = false;                      // the Game column shows a folder (m_tab: recent or favorites)
		int m_folder_row = 0;                       // the folder's row in the Game column, to come back to
		bool m_side_open = false;
		spring m_side;                              // the options column (0 hidden, 1 shown)
		int m_side_row = 0;                         // its focused row (an index in side_rows(), on a choice or an action)
		std::pair<std::string, std::string> m_side_focus; // PS5SX3 game tiles: that row's id and value (rows above it may come or go)
		spring m_side_scroll;                       // TB8: its scroll, dp (a column longer than the screen: the game languages)
		bool m_side_snap = false;                   // the next draw puts the scroll where it is to be at once (the column just opened)
		float m_focus_time = 0.0f;                  // how long the focused item has been focused (a game's picture comes after a moment)
		disc_view m_disc;                           // TB10: the disc item's view (set_disc), as the column has it
		disc_view m_disc_next;                      // ... and one that waits for the interface to be idle
		bool m_disc_pending = false;
		// TB14.3: the speed the disc item shows, eased from the helper's (rate_kbs) at each new state file; when its copy or decryption began
		// (m_time, the time left is not shown in its first seconds).
		float m_disc_rate = 0.0f;                   // bytes a second
		int64_t m_disc_rate_updated = 0;            // the state file's `updated` it was last eased with
		disc_view::state m_disc_rate_st = disc_view::state::none;
		float m_disc_run_since = 0.0f;
		// TB15.2: the disc whose question was answered, and when: its "choose" is shown as being made ready until the helper took the answer.
		std::string m_disc_chosen_id;
		float m_disc_chosen_at = -100.0f;
		// TB18.1: the disc whose copy was asked to be made again, and when (its row is not offered again before the copy shows, 10 s at most).
		std::string m_disc_again_id;
		float m_disc_again_at = -100.0f;
		// TB15.3: the disc in the drive as a game (key and title ID: its TITLE_ID), for its options column while the library has no copy of it:
		// the settings chosen there are the title ID's, which the disc played from the drive and its copy later both start with.
		mutable game_entry m_disc_entry;
		home_tiles_view m_home_tiles;               // PS5SX3 game tiles: the games' home screen tiles (set_home_tiles)
		float m_xmb_push = 0.0f;                   // TB10: the focused column: how far the items after its focused one go down (the disc's lines)
		float m_art_show = 0.0f;                    // how much of the focused game's picture is behind the XMB (0 to 1)
	};
}
