// RPCS3-PS5: the launcher ("the shelf") as a program: what runs when the title starts without a boot.txt. It finds the games
// (shelf/shelf_scan), shows them (shelf/shelf_ui on the console's picture output), and when a game is chosen hands the
// display to RPCS3, boots the game, and comes back to the shelf when the game ends or the person leaves it.
//
// The parts that need no GPU (the folders, the settings, the scan) are here in ps5_launcher_library.cpp; the loop itself is
// in ps5_launcher.cpp (builds with Vulkan).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/platform/ps5_patch_defaults.h"
#include "ps5/shelf/shelf_defaults.h"
#include "ps5/shelf/shelf_folders.h"
#include "ps5/shelf/shelf_library.h"
#include "ps5/shelf/shelf_patches.h"
#include "ps5/shelf/shelf_scan.h"
#include "ps5/shelf/shelf_versions.h"
#include "ps5_launcher_switches.h"

#include <atomic>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace YAML
{
	class Node;
}

namespace ps5::pkg
{
	struct write_state;
}

namespace ps5::launcher
{
	// The "PS5" section of config/ps5.yml, as far as the launcher reads it:
	//
	//   PS5:
	//     Launcher: true           # false: a title without boot.txt only idles, as before the launcher
	//     Game Folders:            # more places to look for disc images (.iso) and game folders, besides the usual ones
	//       - /data/my-ps3-games/
	//     Install Packages: true   # false: the packages (.pkg) the launcher finds are left alone
	//     Game Updates: true       # false: no look at Sony's update server (the launcher's settings can also turn it off)
	//     Frame Generation: true   # TB8: when set, the default of Settings > Display > Frame generation (else Auto)
	//     Frame Generation Auto Off: "BLUS30902 BLES01702"   # TB8: the games Auto leaves it off for at 60 Hz (ps5_launcher_framegen.h)
	//     Frame Generation Off Required: "BLUS30762"   # TB17.7: the games it is off for whatever is chosen: their frames stop with it
	//     Frame Generation Off Required Below 100 Hz: "BCUS98472"   # TB18: the same below 100 Hz: there they run at half speed with it
	//     Disc Helper: true        # TB10: false: the PS5SX3 Helper (PS3 discs) is not started (ps5_launcher_disc.h)
	//     Game Data Folder: usb0   # TB14: where dev_hdd0 is: console, a drive or a folder (ps5_launcher_gamedata.h); wins over the shelf's
	//     Dedicated PPU Core: true # TB19: the game's main PPU thread on a CPU of its own for every game (ps5_launcher_switches.h)
	//     Dedicated PPU Core Games: "BCUS98232"   # TB19: the games that get it by default (the title ships the list, empty for now)
	//     Multithreaded RSX: true  # TB19: RPCS3's Multithreaded RSX for every game (a game's own configuration file wins)
	//     Multithreaded RSX Games: "BLUS30127"   # TB19: the games that get it by default (the title ships the list, empty for now)
	//
	// PS5SX3 TB15: where all of PS5SX3's data is (the root, ps5.yml's own folder included) cannot be said here: ps5.yml lives inside it. The pointer
	// rpcs3-location.txt in the title's folder says it (ps5/filesystem/ps5_paths.h), written by the shelf's Move everything. Where PS3 discs are
	// copied is the shelf's setting (launcher.txt's "disc_copy_folder", handed to the helper in config/disc-copy-folder.txt), not ps5.yml's either.
	struct settings
	{
		bool enabled = true;
		std::vector<std::string> game_folders;
		bool install_packages = true;
		bool game_updates = true;
		bool game_notifications = true; // Default from ps5.yml until overridden in launcher.txt
		// PS5SX3 TB8: not ps5.yml's: the folders the person added on the shelf (launcher.txt's "folder" lines, added_folders()), which count as
		// Game Folders do. The launcher keeps them up to date while it runs.
		std::vector<std::string> added_folders;
		// PS5SX3 TB8: "Frame Generation" when ps5.yml (or the title's ps5-defaults.yml) sets it: the frame generation row's default, on or off,
		// instead of Auto. And "Frame Generation Auto Off" (have_auto_off: the key is there, even empty).
		std::optional<bool> frame_generation;
		std::set<std::string> frame_generation_auto_off;
		bool have_auto_off = false;
		// PS5SX3 TB17.7: "Frame Generation Off Required": the games frame generation stops (ps5_launcher_framegen.h), off whatever is chosen
		std::set<std::string> frame_generation_off_required;
		// PS5SX3 TB18: "Frame Generation Off Required Below 100 Hz": the games that run at half speed with it below 100 Hz, off there whatever is chosen
		std::set<std::string> frame_generation_off_below_100hz;
		// PS5SX3 TB20: "Frame Generation Auto On": the games Auto keeps it on for at any display, frame-rate patch or not (ps5_launcher_framegen.h)
		std::set<std::string> frame_generation_auto_on;
		// "Frame Generation Method" when ps5.yml sets it ("fsr3", or an earlier build's "mihawkgen" / "lossless", which the launcher reports; empty:
		// not set). FSR3 is the only method (the clean-licence build).
		std::string frame_generation_method;
		// PS5SX3 TB10: "Disc Helper": the title starts the PS5SX3 Helper, which copies, decrypts and starts PS3 discs (ps5_launcher_disc.h).
		bool disc_helper = true;
		// PS5SX3 TB12.1: "Helper File Writes": the title's own files (game data, caches) written by the PS5SX3 Helper (ps5_install_writer.h
		// title_files()). Off by default: TB12's first reports ended in a stop that waited on a game's write (3 of 17). TB13 made it safe
		// (the inFamous loop, the stop: ps5_install_writer.h title_files_stop()). TB13.2: on by default (the owner, after 33 TB13.1 runs with it
		// on: no stop that waited, no boot loop, Splinter Cell HD wrote 6.5 GB through the helper); "Helper File Writes: false" turns it off.
		bool helper_file_writes = true;
		// PS5SX3 TB14: "Game Data Folder": where the game data folder (dev_hdd0) is (ps5/filesystem/ps5_hdd0.h); empty: the shelf's choice.
		std::string game_data_folder;
		// PS5SX3 TB19: "Dedicated PPU Core" when ps5.yml sets it (it wins over Settings' row; a game's own row wins over it), and "Dedicated PPU
		// Core Games", the games that get it by default (ps5_launcher_switches.h).
		std::optional<bool> dedicated_ppu_core;
		std::set<std::string> dedicated_ppu_core_games;
		// PS5SX3 TB19: "Multithreaded RSX" and "Multithreaded RSX Games", the same way (RPCS3's Video: Multithreaded RSX; a configuration file of
		// the game's that sets it wins over all of them).
		std::optional<bool> multithreaded_rsx;
		std::set<std::string> multithreaded_rsx_games;
	};

	// Reads the "PS5" section (a missing or odd one gives the defaults; what is wrong is logged).
	settings read_settings(const YAML::Node& section);

	// Where the launcher keeps its files (each with a trailing '/' or as a file path).
	std::string library_dir();  // <root>/cache/launcher/: the pictures of the games and library.txt
	std::string state_file();   // <root>/config/launcher.txt: favourites, play times, the options chosen for each game

	// The places games are looked for: <root>/games/, <root>/iso/, the usual folders on the console's USB drives and
	// extended storage (PS3ISO, GAMES, ps3), the ones ps5.yml names, and (TB8) the ones the person added on the shelf (settings::added_folders).
	// TB8: each folder once (shelf::unique_folders: "ps3" and "PS3" are one folder on a drive that ignores case); `dropped` gets
	// "<path> is <path>" for the ones left out.
	std::vector<std::string> game_folders(const settings& s, std::vector<std::string>* dropped = nullptr);

	// Folders that are there and not in `folders` already, for what lies right in them only: the drives' tops, and homebrew/ and PS5SX3/ there
	// (homebrew/ in /data too). A disc image or game folder in one is found too, not only one in a PS3ISO, GAMES or PS3 folder. (AI-assisted)
	std::vector<std::string> top_folders(const std::vector<std::string>& folders);

	// The folders on the drives that are named after the PS3 and not in `folders` already: "PS3 Games", "Juegos PS3", "ROMS/PS3", "rpcs3/games".
	// Looked through as a game folder is, but for games only: packages in them do not install by themselves. (AI-assisted)
	std::vector<std::string> ps3_folders(const std::vector<std::string>& folders);

	// TB8: the same places as the shelf's Game folders page lists them (shelf_folders.h): the usual ones that are there, then ps5.yml's and the
	// added ones, each with where it comes from and whether it is there now.
	std::vector<shelf::game_folder> folder_list(const settings& s);

	// TB8: the folders the person added on the shelf, as launcher.txt has them (for the boot.txt lines that look for games without the launcher).
	std::vector<std::string> added_folders();

	// TB8: the folders the title also sees through another mount (/app0 shows the title's own folder), for the scan's sameness of files.
	std::vector<shelf::folder_view> folder_views();

	// What scan_games() is given: those folders, dev_hdd0/game/ for installed games (RPCS3's dev_hdd0, <root>/dev_hdd0/ unless vfs.yml
	// moves it), and the library's own folder.
	shelf::scan_config make_scan_config(const settings& s);

	// The custom configurations RPCS3 reads (<root>/config/custom_configs/).
	std::string custom_config_dir();

	// The settings the title ships for known games (/app0/game_configs/, from rpcs3/ps5/title/game_configs).
	std::string game_configs_dir();

	// What RPCS3's config database recommends for known games (/app0/game_configs_wiki/, from rpcs3/ps5/title/game_configs_wiki; the folder
	// is not there when it was taken out of the title: then none of it is used).
	std::string game_configs_wiki_dir();

	// PS5SX3 (AI-assisted): with the title on a USB drive or in another folder than its usual one, its folder can go away while it runs
	// (ps5_title_files.h): its patch files, and its settings for these games, are kept in memory while they can be read. Nothing is kept when the
	// title runs from its usual folder. The scan's job keeps the patches and the settings of the library's games (until `cancel` says stop); the
	// disc in the drive and a game that starts have theirs kept too.
	void keep_title_patches();
	void keep_title_settings(const std::vector<std::string>& title_ids, const std::atomic<bool>* cancel = nullptr);

	// boot.txt's "shelf-scan" line: scans twice (the second scan must find everything remembered) and logs every game found
	// with what the launcher would show, so a console's library can be checked without the interface. Returns a line for
	// the boot summary.
	std::string scan_check(const settings& s);

	// ---- trophies (ps5_launcher_trophies.h reads them) ----

	// Where RPCS3 keeps the trophy sets: <dev_hdd0>/home/<user>/trophy/ (dev_hdd0 as vfs.yml says, the user the title runs games as).
	std::string trophy_dir();

	// boot.txt's "trophy-check" line: scans, reads every trophy set, and logs each game's sets (from its TROPDIR and from
	// config/trophy_sets.txt) with what is earned of each (count, percentage, grades, the last unlock) and the sets no game has, so
	// that a console's trophies can be checked without the interface. Returns a line for the boot summary.
	std::string trophy_check(const settings& s);

	// ---- packages (ps5_launcher_packages.cpp) ----
	//
	// Before the launcher looks for games it installs the PS3 packages (.pkg) it has not installed yet: those in the game folders
	// above, in <root>/packages/, in the PKG and packages folders of /data, of the USB drives and of extended storage, and at the
	// top of a USB drive. Licences (.rap) and EDAT files found there (and in the exdata folders) are copied to where RPCS3 reads
	// them first, since a PSN game starts only with its licence. A package is installed once (ps5::pkg::installed_before); the
	// file stays where it is. PS5SX3 TB18.1: a disc game's updates and DLC wait for the disc's first start when the disc carries data of
	// its own, which that start installs (Gran Turismo 5's 2.07): they go onto it afterwards.

	// The places packages are looked for, each with how many folders down (existing folders only).
	std::vector<std::pair<std::string, int>> package_folders(const settings& s);

	// What the launcher shows while a package installs (or an update downloads, or the firmware installs).
	struct package_progress
	{
		bool active = false;  // a package is being installed
		int index = 0;        // which (1 is the first)
		int count = 0;        // of how many
		std::string title;    // "Grand Theft Auto IV"
		std::string detail;   // "Update 1.08 · BLUS30127 · 18 MB"
		int permille = 0;     // how far this one is (0 to 1000)
		std::string kicker;   // the line above the title ("DOWNLOADING UPDATE 1 OF 2"), or empty for "INSTALLING PACKAGE n OF m"
		std::string status;   // the line under the bar ("12 MB of 16 MB"), or empty for "Installing…"
		std::string note;     // the words under the panel, or empty for the packages' own
		bool slowed = false;  // PS5SX3 TB9: the console slows the install's writes down (the panel says so under it)
	};

	// PS5SX3 TB9: while a package installs, the line under the bar says how its writes go ("1.9 GB of 10 GB · 2.1 MB/s", once something is
	// written), and `slowed` follows the install's (ps5::pkg::options::writes).
	void show_writes(package_progress& progress, const ps5::pkg::write_state& writes);

	// While one is held, files of an installed game are written over or moved (an update, a package for a game that is there, Game version): the title
	// does not end in between, or the game would be left half changed (leave() in ps5_launcher.cpp). A new game's folder needs none: a cut install
	// is told by its record, and the next one takes the folder over. (AI-assisted)
	class game_files_change
	{
	public:
		explicit game_files_change(bool held = true) : m_held(held) { s_count += m_held; }
		~game_files_change() { s_count -= m_held; }
		game_files_change(const game_files_change&) = delete;
		game_files_change& operator=(const game_files_change&) = delete;
		static bool any() { return s_count.load() != 0; }

	private:
		static inline std::atomic<int> s_count{0};
		const bool m_held;
	};

	struct package_pass
	{
		size_t found = 0;      // packages found, installed before or not
		size_t installed = 0;  // installed now
		size_t failed = 0;     // tried, and not installed
		size_t licences = 0;   // licence or EDAT files copied now
		bool stopped = false;  // stopped before the end (the person, or the title leaving)
		size_t pending = 0;    // PS5SX3 TB13: left for later by the gate (the PS5SX3 Helper did not answer; install_gate)
		std::string summary;   // one line for the screen about what is new, or empty when there is nothing to say
		std::set<std::string> installed_ids; // the title IDs packages were installed for
		size_t held = 0;       // PS5SX3 TB18.1: updates and DLC that wait for their disc's own data (ps5::pkg::decide_disc_data)
		size_t fps_held = 0;   // PS5SX3 TB18.1: updates left out: past the last version their game's frame-rate patch fits (shelf::decide_update_hold)
		bool no_room = false;  // a package did not go in because the storage has no room for it
		bool bad_pup = false;  // the PS3 firmware is missing, and no PS3UPDAT.PUP that was found can be used
	};

	// PS5SX3 TB13: asked before each package (an update before its download) with about what it writes: false leaves it and the ones after it
	// for later (the launcher's: the PS5SX3 Helper must write a big package, ps5/platform/ps5_pkg_start.h). Empty: every package goes in.
	using install_gate = std::function<bool(u64 bytes)>;

	// PS5SX3 TB18.1: the games of the library, which the package pass asks for only when it needs them (it may scan the game folders).
	using library_source = std::function<std::vector<shelf::game_entry>()>;

	// PS5SX3 TB18.1: what the updates ask of a game before they take it to a newer version (ps5_launcher_defaults.cpp): whether its recommended
	// frame-rate patches are on, as a launch decides it (its Recommended settings, the switch files, a configuration file of its own), and the
	// ones on for it, each with the app versions RPCS3's patch database has it for (a version whose patch the options chosen on the sheet, or the
	// settings the game needs to run, contradict is left out, and so is one the person switched off on the Patches page, patch_config.yml). The
	// automatic updates and the packages found in folders stop at the last version one of them fits while one fits the version the game runs now
	// (shelf/shelf_versions.h, decide_update_hold). Reads a few small files.
	struct frame_rate_facts
	{
		bool on = false;
		std::string words;                     // the recommended settings' words, for the log ("on", "off: the game's own switch (Recommended settings)")
		std::vector<shelf::fps_patch> patches;
		// PS5SX3 TB21 (AI-assisted): the patches the game needs to run (the shipped lists' "required" rows, by patch, with their versions; one
		// the person switched off on the Patches page is left out): an update to a version one of them is made for is not held for the frame rate.
		std::vector<shelf::fps_patch> needed;
	};

	frame_rate_facts frame_rate_facts_for(const shelf::game_entry& game, const shelf::game_state* state);

	// The facts for a game of a pass: the launcher's, with the options chosen for the game (a copy taken when the pass began). Empty: as for a
	// game nobody chose anything for (frame_rate_facts_for(game, nullptr): boot.txt's packages and updates lines).
	using frame_rate_source = std::function<frame_rate_facts(const shelf::game_entry&)>;

	// Copies the new licences and installs the new packages, one after the other; blocks (run it on a worker thread, or from
	// boot.txt's "packages" line). `report` is called on this thread whenever the progress changes. `stop` is asked often: when it
	// says true the package being installed is stopped and no other is started. `told` holds what was said about packages that
	// did not install; a failure already in it is not repeated in the summary (the launcher keeps it for the whole run). PS5SX3 TB18.1:
	// a title's updates and DLC wait while a disc of it in the `library` carries packages of its own that its first start installs, and that
	// start has not been yet (ps5/platform/ps5_pkg_version.h, decide_disc_data). The library is asked for only when an update or DLC is to go
	// in for a title no disc of which was started (disc_started_before); without one nothing waits. And an update that would take its game past
	// the last version its frame-rate patch fits (`frame_rate`, as the update pass) is left out; the library is asked for then too.
	package_pass install_new_packages(const settings& s, const std::function<bool()>& stop, const std::function<void(const package_progress&)>& report,
		std::set<std::string>& told, const install_gate& may_install = {}, const library_source& library = {}, const frame_rate_source& frame_rate = {});

	// PS5SX3 TB18.1: whether a disc of the title was started before: RPCS3's mark that the disc's own packages went in at its first start (a file
	// of the title in dev_hdd0/game/<full-width $>locks/, or .locks/<ID>). The package pass and the update pass wait for it.
	bool disc_started_before(const std::string& title_id);

	// The disc's own version in that mark ("01.00"), the newest when discs of more than one version were started; empty when none says it.
	std::string disc_started_version(const std::string& title_id);

	// PS5SX3 TB18.1: after a game of the title ran (`booted`: it got past RPCS3's boot): while its updates wait for its disc's own data and
	// RPCS3's mark of that data is still not there, the start is counted (the wait ends after a few, ps5::pkg::k_disc_data_starts). Logged.
	void note_disc_data_start(const std::string& title_id, bool booted);

	// PS5SX3 TB18.1: the title's wait for its disc's own data ended without RPCS3's mark (its record says so): the update pass stops waiting too.
	bool disc_data_wait_ended(const std::string& title_id);

	// The PS3 firmware: whether it is installed, and the words a game shows when it is not.
	bool firmware_installed();
	bool firmware_usable(); // (AI-assisted) games start with it: also when it is to be installed again because one of its files is empty
	// PS5SX3 TB16.2: <root>/flags/nofirmwarecheck (or <root>/nofirmwarecheck, .txt too): games are started without the firmware all the same.
	bool firmware_check_off();
	// PS5SX3 TB16.2: a PS3 game (shelf::is_ps3_product_id) while the firmware is not installed and the check is not off: it is not started
	// (k_no_firmware says why). Test programs and homebrew are.
	bool game_needs_firmware(const shelf::game_entry& game);
	extern const char* const k_no_firmware;
	// PS5SX3 TB18.1: a PS1 Classic (shelf::is_ps1_classic) while the PS3 firmware's PS1 emulator, which RPCS3 runs it with, is not there
	// (shelf::ps1_emulator_path): it is not started (shelf::k_problem_no_ps1_emulator says why). <root>/flags/nofirmwarecheck does not change
	// that: RPCS3 cannot start one without it.
	bool ps1_emulator_missing(const shelf::game_entry& game);
	extern const char* const k_unfinished_install; // PS5SX3 TB13: a game whose install did not end (ps5::pkg::unfinished_installs)

	// ---- firmware libraries (ps5_launcher_packages.cpp; the options sheet's "Firmware libraries", see shelf/shelf_state.h) ----

	// What the options sheet needs for a game (shelf::ui::set_library_provider): whether the firmware's libraries are installed, which of them
	// can be chosen, what the global configuration (config.yml, ps5.yml) and, under it, the recommended settings (the game's shipped file, the config
	// database's) already say about them, and whether the game takes the shelf's options at all. A few small files are read; asked when the sheet
	// opens. `recommended_on` is the game's own switch (Recommended settings). PS5SX3 TB9: for a game with a configuration file of its own, what
	// that file's list says (when it has one) instead of the global configuration, and no recommended libraries.
	shelf::library_info firmware_libraries_for(const shelf::game_entry& game, bool recommended_on);

	// Just before the game's custom configuration is written (shelf::apply_game_options): when the person chose firmware libraries for the game,
	// or the recommended settings add some (libvdec for a game RPCS3's config database says needs it, with the PS3 firmware there), reads the
	// global list into state.inherited_libs (the game's list replaces it, so it is the base of the one written; the recommended entries are in it,
	// and in state.recommended_libs) and logs what was chosen. Does nothing, reads nothing and logs nothing for a game without either. PS5SX3 TB9:
	// a game with a configuration file of its own gets its choices checked too (they go over that file's list at the boot) and no recommended ones.
	void prepare_firmware_libraries(const shelf::game_entry& game, shelf::game_state& state);

	// The firmware libraries the recommended settings would use for the game (entries as the config files have them, "libvdec.sprx:lle"): the title's
	// recommended list without the libraries the person's own lists name, for the libraries the PS3 firmware has. `need_firmware`: the game has such a
	// list and the firmware is missing or incomplete, so nothing can be used yet. Empty for a game that takes no launcher configuration.
	struct recommended_libraries
	{
		std::vector<std::string> entries;
		bool need_firmware = false;
	};

	recommended_libraries recommended_libraries_for(const shelf::game_entry& game);

	// ---- recommended settings (ps5_launcher_defaults.cpp; shelf/shelf_defaults.h) ----
	//
	// What is known to help a game is on for every game until the person says otherwise: the settings of the config database and of the title's
	// own files, the PS3 firmware's video library where a game needs it, RPCS3's patches for the game, and the frame-rate patches with the
	// settings they need. Switch files in <root>/config/ (any content) turn them off for every game: no-game-defaults.txt everything,
	// no-default-patches.txt the patches (frame-rate ones included), no-fps-defaults.txt the frame-rate patches only. The first option of the
	// options sheet turns them off for one game. A game with a configuration file of its own gets none of them (but the recommended patches that
	// are not frame-rate ones, shelf_defaults.cpp); PS5SX3 TB9: the options the person chose for it on the sheet still go over that file
	// (hand_over_own_config_options).
	struct defaults_switches
	{
		bool all = false;
		bool patches = false;
		bool fps = false;
	};

	defaults_switches read_defaults_switches();

	// A configuration file RPCS3 reads for the game instead of the one the launcher writes: <game path>.yml, or config/custom_configs/config_<ID>.yml
	// without the launcher's marker line.
	bool has_own_configuration(const shelf::game_entry& game);

	// PS5SX3 TB9 (the owner: the shelf's choices win): just before a game starts. For a game with a configuration file of its own (`own_config`:
	// the launch's decision, game_defaults::plan.off == shelf::defaults_off::own_config) with options chosen on the sheet, hands them to the game's
	// boots (shelf::options_over_own_config, ps5/platform/ps5_game_options.h: they go over the file in memory, and the file is not changed) and logs
	// "options chosen on the shelf for <ID>, applied over the game's own configuration file: Write Color Buffers false, ...". Otherwise it takes
	// back what an earlier game left (ps5::gameoptions::clear(), which the launcher calls again when the game is over). PS5SX3 TB11: for every
	// game with a title ID, own file or not, it also hands over the settings the game needs to run ("# required" in the title's file for it,
	// shelf::required_from_shipped, without those the person chose on the sheet), which the boots put over their configuration first, and logs
	// "settings <ID> needs to run, applied over its configuration at each boot: Driver Recovery Timeout 30000000".
	void hand_over_own_config_options(const shelf::game_entry& game, const shelf::game_state* state, bool own_config);

	// What the launcher decides for a launch of a game (and for the options sheet's line): which parts are on, what shelf::apply_game_options writes,
	// what the patch engine is told, and a line for boot.txt's log. Reads a few small files; changes nothing.
	struct game_defaults
	{
		shelf::defaults_plan plan;
		shelf::apply_plan apply;
		ps5::patchdefaults::plan patches;
		shelf::defaults_info info;
		std::string log_line;
	};

	game_defaults decide_game_defaults(const shelf::game_entry& game, const shelf::game_state* state);

	// The notice for the first start of a game with a recommended firmware library, if it is due: sent as a system notification, once for the game
	// (game_state::libs_notice), and logged. `french` is the menu's language.
	void notify_first_library_start(const shelf::game_entry& game, shelf::game_state& state, shelf::lang language);

	// ---- a game's patches (ps5_launcher_patches.cpp; the shelf's Patches page, PS5SX3 TB8) ----
	//
	// The game's patches (RPCS3's patch files and the title's database, by its serial and its version as installed: an update's when RPCS3 boots
	// one from dev_hdd0), each on or off as the game will boot (the recommended set the launcher's plan gives it, under the person's
	// patch_config.yml). A switch is written to patch_config.yml at once, for every hash the patch has for the game; `index` -1 puts all the game's
	// back to the recommended set. Logged; false with the reason when the file could not be written.
	shelf::patch_page game_patches_page(const shelf::game_entry& game, const shelf::game_state* state);
	// PS5SX3 TB21: the patch files read for the page are read again (after System Update > Download patches and settings). The launcher's thread.
	void forget_read_patches();
	bool switch_game_patch(const shelf::game_entry& game, int index, bool on, std::string& error);

	// ---- game updates (ps5_launcher_updates.cpp) ----
	//
	// For each game on the shelf (each title ID once) the launcher asks Sony's update server for the game's updates
	// (ps5::updates), the way a PS3 does, downloads those newer than what is installed (the game's own version, or the updates
	// already in dev_hdd0/game/<ID>/) into <root>/cache/updates/<ID>/, checks them, installs them oldest first, and removes each
	// download once it is installed. PS5SX3 TB18.1: not past the last version a game's frame-rate patch fits while the patch fits the version it
	// runs now (`frame_rate`; shelf/shelf_versions.h, decide_update_hold): its updates stop there, and the summary says so.
	struct update_pass
	{
		size_t checked = 0;       // title IDs asked about
		size_t games = 0;         // games updated
		size_t installed = 0;     // update packages installed
		size_t failed = 0;        // update packages that did not download or install
		bool unreachable = false; // the update server could not be reached (no network?)
		bool stopped = false;
		size_t pending = 0;       // PS5SX3 TB13: left for later by the gate (install_gate), before their download
		std::string summary;      // one line for the screen, or empty when there is nothing to say
		std::set<std::string> updated_ids; // the title IDs updates were installed for
		size_t fps_kept = 0;      // PS5SX3 TB18.1: titles kept below an update at the last version their frame-rate patch fits
		// After 1.0 (AI-assisted): the title IDs that were asked about or are kept at a chosen version (not those that wait for their disc's first
		// start), and the bytes of the updates left for the home screen (`at_start`).
		std::set<std::string> looked_ids;
		u64 left_bytes = 0;
		bool no_room = false;     // an update was not downloaded because the storage has no room for it
	};

	// After 1.0: `at_start`: the game starts right after it, and the screen is black meanwhile. Updates of more than 300 MB together are left for the
	// home screen then, and so is what is not down after a minute (an installation is not cut). (AI-assisted)
	update_pass update_games(const std::vector<shelf::game_entry>& games, const std::function<bool()>& stop,
		const std::function<void(const package_progress&)>& report, std::set<std::string>& told, const install_gate& may_install = {},
		const frame_rate_source& frame_rate = {}, bool at_start = false);

	// After 1.0: what downloads that were stopped or cut left (ps5::updates::download goes on behind it), once nobody came back for it in two
	// weeks. (AI-assisted)
	void drop_old_downloads();

	// What a game's run gave, for the play time and the message under the launcher.
	struct game_run
	{
		bool booted = false;   // the game started (else `text` says why not)
		bool left = false;     // the person left it (else it ended by itself, or the title is leaving)
		double seconds = 0.0;  // how long it ran
		std::string text;
		bool stuck = false;    // the emulator did not stop afterwards: its threads and its renderer are still there, so the launcher cannot come back
		std::string problem;   // PS5SX3 TB9: a start RPCS3 refused, in the words of game_entry::problem (shelf::explain_start_failure), or empty
	};

	// What the launcher needs from the program around it.
	struct hooks
	{
		// Boots the game at `path` with RPCS3 and serves it until it ends, `leave` returns true, or the title is asked to leave.
		std::function<game_run(const std::string& path, bool game_notifications, const std::function<bool()>& leave)> run_game;

		// Frame generation (ps5/video/ps5_framegen.h): switching it before a game (Settings' "Frame generation" row; TB8: its default is ps5.yml's
		// "Frame Generation" when ps5.yml sets it, settings::frame_generation, else Auto). Empty where the renderer has none (the host harness).
		// TB13.2: `by_auto`: Auto turned it on at a display below 100 Hz, and the run may turn it off (ps5_launcher_framegen.h). `chosen`: a
		// person's On, which the run decides for with its own numbers there.
		std::function<void(bool on, bool by_auto, bool chosen)> set_frame_generation;
		// PS5SX3 TB23: Button Mapping for the USB pads of the game about to start (ps5/input/ps5_usb_pad_handler.h set_button_map): PS3 button ->
		// the USB pad's button that presses it, the changed ones only; empty for none. Empty where the title reads no USB pads (the host harness).
		std::function<void(std::vector<std::pair<std::string, std::string>>)> set_usb_button_map;
		// PS5SX3 TB19: "Dedicated PPU core" for the game about to start (ps5_launcher_switches.h); the program applies it once the game has booted,
		// unless the game has Title Steps of its own.
		std::function<void(const switch_decision&)> set_dedicated_ppu_core;
	};

	// Shows the launcher and runs games until the person quits the launcher or the title is asked to leave. Returns false when the
	// launcher could not start at all (the reason is logged and shown), so that the caller can do what it did before.
	bool run(const settings& s, const hooks& h);
}
