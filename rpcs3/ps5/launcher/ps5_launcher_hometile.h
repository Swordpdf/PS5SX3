// RPCS3-PS5 launcher: PS5SX3 game tiles, the title's side (the PS5SX3 Helper's side: rpcs3/ps5/helper/game_tile.c, helper 23).
//
// On the shelf, Triangle > "Add to Home Screen" asks the helper for a lasting PS5 home screen tile for the game: a request file in
// /data/ps5sx3-game-tiles/requests (one per press). The helper takes it within a second, makes /data/homebrew/PPSA993nn (a copy of PS5SX3 with
// the game's art and the marker ps5sx3-game-tile.txt) and has ShadowMount+ register it once no app runs (it answers 409 while one does, the
// shelf included): "the tile appears once PS5SX3 is closed". Its state.txt says how each tile is; the shelf reads it once a second.
//
// Pressing the tile starts that copy: PS5SX3 again, which reads /app0/ps5sx3-game-tile.txt at its start (own(), at static initialisation,
// before the jailbreak), decides the root from PS5SX3's own folder (ps5_paths.h, root_places::game_tile) and boots the marker's game without
// the shelf (take_start). Leaving the game is the shelf, in the same process. When the PS5 starts the tile's app again right after a game
// (the TB17.4 kill and relaunch), the run file (<root>/logs/game-tile-run.txt, fresh within 20 s) says it: the shelf, not the game again.
// One press is one start; it works without a helper (the first press after a reboot).
//
// Paths in the files are canonical (canon): a path under the root is "@root/...", so that a tile goes on working after Move everything.
// Everything read from the helper's files is checked (sizes, a regular file, the marker's version).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_hometile.h"
#include "ps5/shelf/shelf_library.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::launcher::hometile
{
	// The helper's rpcs3/ps5/helper/game_tile_ids.h: they must match.
	inline constexpr int k_id_first = 41;  // PPSA99341
	inline constexpr int k_id_last = 88;   // PPSA99388
	inline constexpr int k_nids = 48;
	inline constexpr int k_max_tiles = 16;
	inline constexpr int k_helper_version = 23; // the first helper with game tiles

	// The file formats' first lines (version 1 each).
	inline constexpr std::string_view k_request_magic = "ps5sx3-game-tile-request 1";
	inline constexpr std::string_view k_state_magic = "ps5sx3-game-tiles";
	inline constexpr std::string_view k_marker_magic = "ps5sx3-game-tile 1";
	inline constexpr std::string_view k_run_magic = "ps5sx3-game-tile-run 1";

	inline constexpr size_t k_max_path = 900;       // a canonical path's longest (and an absolute path's, normalised)
	inline constexpr size_t k_max_key = 200;
	inline constexpr size_t k_max_title = 127;
	inline constexpr size_t k_max_request = 8192;
	inline constexpr size_t k_max_state = 64 * 1024;
	inline constexpr size_t k_max_marker = 4096;
	inline constexpr int k_withdraw_seconds = 15;    // an own request not taken by then is taken back
	inline constexpr int k_no_answer_seconds = 10;   // ... and the row says so that long
	inline constexpr int k_req_seconds = 600;        // a failed request's line counts that long
	inline constexpr int k_way_back_seconds = 20;    // a run file this fresh: the start is the way back from a game
	inline constexpr int k_run_touch_seconds = 3;

	// PPSA99341 .. PPSA99388.
	bool is_tile_id(std::string_view id);

	// /data/ps5sx3-game-tiles (the host harness: $PS5SX3_GAMETILE_DIR), its requests folder and state.txt; this title's marker
	// /app0/ps5sx3-game-tile.txt (the host harness: $PS5SX3_GAMETILE_MARKER); the run file <root>/logs/game-tile-run.txt.
	std::string dir();
	std::string requests_dir();
	std::string state_file();
	std::string marker_file();
	std::string run_file();

	// ---- canonical paths (the design's 3.0; the helper's rules are the same) ----

	// Where the console's storage and the drives are (the host tests give their own).
	struct fs_places
	{
		std::string data = "/data";
		std::string mnt = "/mnt";
	};

	// An absolute path with "//" made one '/' and no '/' at its end; false for a relative one, a "." or ".." part, a control byte (TAB
	// included) or 0x7f, or more than 900 bytes.
	bool normalise(std::string_view path, std::string& out);

	// The canonical form of a game's (or a picture's) path: "@root/..." under the root, else the path itself when it is under /data (not under
	// /data/homebrew/PPSA993 or /data/ps5sx3-game-tiles) or on a drive (/mnt/usb0..7, /mnt/ext0..9); false for anything else.
	bool canon(std::string_view path, std::string_view root, std::string& out, const fs_places& places = {});

	// A canonical path as a path of this title (its root for "@root"), checked again; false when it is not one.
	bool expand(std::string_view canonical, std::string_view root, std::string& out, const fs_places& places = {});

	// Tiles are offered while the root is not under /app0 (the helper does not see the title's /app0).
	bool root_offers(std::string_view root);

	// A flag file as the helper's helper_flag() looks for it: <root>/flags/<name>, <root>/flags/<name>.txt, <root>/<name>, <root>/<name>.txt.
	bool flag(std::string_view root, std::string_view name);

	// The kinds a tile starts: "Disc image", "Game folder", "Installed".
	bool tile_kind(std::string_view kind);

	// A game is there: a regular file of a size above 0, or a folder with PS3_GAME/PARAM.SFO or PARAM.SFO.
	bool game_there(const std::string& path, uint64_t* size = nullptr);

	// ---- the request: title to helper ----

	struct request
	{
		std::string op;    // "add" or "remove"
		std::string path;  // canonical
		std::string kind, key, title_id, title, icon, pic, from;
		std::string tile;  // remove: the tile's ID instead of the path
		uint64_t size = 0; // a disc image's size
	};

	// The file's text (fields cleaned: a control byte becomes a space, the title is cut at 127 bytes on a character's start).
	std::string request_text(const request& r);

	// "r-<wall ms, 13 digits>-<pid>-<seq, 3 digits>.txt", and whether a name has that form (the helper takes no other).
	std::string request_name(int64_t wall_ms, int pid, int seq);
	bool request_name_valid(std::string_view name);

	// Written as <dir>/.<name>.tmp (made new, 0666), then renamed to <dir>/<name>. False (and why) when it could not be.
	bool write_request(const std::string& dir, const std::string& name, const std::string& text, std::string& why);

	// ---- state.txt: helper to title ----

	struct tile_line
	{
		std::string id, status, detail, path, key, title;
	};

	struct req_line
	{
		std::string name, result, path;
		int64_t time = 0;
	};

	struct state
	{
		int helper = 0;
		int pid = 0;
		bool enabled = true;
		int max = 0;
		int count = 0;
		int64_t free_mb = -1;
		int64_t time = 0;
		std::vector<tile_line> tiles;
		std::vector<req_line> reqs;
	};

	// False when the text is not a state file of version 1 (its first line); a line without its fields (or a tile line whose ID is not a game
	// tile's) is left out, "-" is an empty field.
	bool parse_state(std::string_view text, state& out);

	// What the file was when last read (only a change is read again).
	struct file_stamp
	{
		bool there = false;
		uint64_t dev = 0, ino = 0;
		int64_t size = 0, mtime = 0, mtime_ns = 0;
		bool operator==(const file_stamp&) const = default;
	};

	enum class read_result
	{
		same,    // unchanged since `stamp`
		changed, // read again: `out` is the new one
		gone,    // not there (or not a regular file)
		bad      // there, but too big, unreadable or not a state file
	};

	read_result read_state(const std::string& file, file_stamp& stamp, state& out);

	// ---- the marker: helper to title ----

	struct marker
	{
		bool present = false; // the file is there: this title is a game tile's
		bool valid = false;   // version 1, a tile ID of ours and a path
		std::string why;      // why not valid (for the log)
		std::string tile, path, kind, key, title_id, title, eboot;
		uint64_t size = 0;
		int64_t made = 0;
		int helper = 0;
	};

	marker parse_marker(std::string_view text);
	marker read_marker(const std::string& file);

	// This title's, read once at its static initialisation (/app0 is there before the jailbreak).
	const marker& own();
	bool started_from_tile(); // own().present: a tile's process (its files are links and copies of PS5SX3's)

	// ---- the run file (the way back) ----

	struct run_record
	{
		bool there = false;
		std::string tile, key;
		int pid = 0;
		int64_t started = 0;
		int64_t age = -1; // seconds since it was last touched (its modification time)
	};

	bool write_run_file(const std::string& file, const std::string& tile, const std::string& key, int pid, int64_t now);
	run_record take_run_file(const std::string& file, int64_t now); // read, then deleted
	bool way_back(const run_record& r, std::string_view tile);       // this tile's, at most 20 s old

	// Around each game this tile's process runs (a no-op in PS5SX3 itself): the run file written before it, touched at most every 3 s while
	// it runs (the leave predicate, which run_program polls, savestate boots included), deleted when it returned.
	void run_begin(const std::string& key);
	void run_touch();
	void run_end();

	// ---- the start from a tile ----

	struct start_env
	{
		std::string root;          // ps5::paths::root()
		std::string installed_dir; // dev_hdd0/game/ (with its '/'): an installed game's folder when its path is not there any more
		fs_places places;
		int mnt_tries = 5;         // a drive's game not there: looked at this often ...
		unsigned mnt_wait_ms = 400; // ... this far apart (a drive the console still mounts)
		std::function<std::string(const std::string& key)> art_base; // "<cache>/launcher/art/<safe key>" (.icon0.png, .pic1.png follow)
		std::string run_file;      // run_file() (empty: no way back looked for)
		int64_t now = 0;           // unix seconds (the run file's age)
		bool noboot = false;       // <root>/flags/gametile_noboot
	};

	enum class start_kind
	{
		boot,       // `game` is the tile's game
		shelf,      // the marker is not usable, or gametile_noboot: the shelf (the log says why)
		way_back,   // the start right after a game of this tile: the shelf, on that game
		not_found   // the game is not there: the shelf, with a notice
	};

	struct start_result
	{
		start_kind kind = start_kind::shelf;
		shelf::game_entry game;   // boot
		std::string focus_key;    // way_back, not_found: the game the shelf goes to
		std::string notice;       // not_found: English, a text of the menu, then "; " and the game's file name
		std::string log;          // what happened, for the log
	};

	start_result decide_start(const marker& m, const start_env& env);

	// ---- the shelf's side ----

	// Requests the shelf made, the helper's state.txt and what they mean for each game. The launcher's thread only.
	class client
	{
	public:
		// Once a second while the shelf is up: own requests the helper took (the file gone) are forgotten, those older than 15 s taken back;
		// state.txt read again when it changed. `helper_ok`: a helper of version 23 or newer runs (its state is not trusted otherwise).
		void refresh(bool helper_ok, std::chrono::steady_clock::time_point now, int64_t wall_now);

		// What the shelf shows for the games (by key): eligible ones, and every one the helper or a request has something to say about.
		shelf::home_tiles_view view(const std::vector<shelf::game_entry>& games, std::string_view root, bool off,
			std::chrono::steady_clock::time_point now, int64_t wall_now, const fs_places& places = {}) const;

		// A request for the game (written now, and remembered as the shelf's own until the helper takes it). False (and why) when the game has
		// no canonical path, or the file could not be written (no requests folder: no helper of version 23 made it).
		bool queue_add(const shelf::game_entry& game, std::string_view root, const std::string& from, std::chrono::steady_clock::time_point now,
			int64_t wall_ms, std::string& why, const fs_places& places = {});
		bool queue_remove(const std::string& canonical, const std::string& from, std::chrono::steady_clock::time_point now, int64_t wall_ms,
			std::string& why);

		// The helper's tile line for a canonical path, or null. TB18.1: a line of a tile the helper takes off ("removing") is none: the game
		// has no tile, Add is offered (the helper finishes the old one's removal meanwhile, and makes the new one under another ID).
		const tile_line* tile_of(std::string_view canonical) const;

		const state& helper_state() const { return m_state; }
		bool have_state() const { return m_have_state; }
		size_t pending() const { return m_pending.size(); }

		void set_requests_dir(std::string dir) { m_dir = std::move(dir); } // (the host test's; else requests_dir())
		void set_state_file(std::string file) { m_state_file = std::move(file); }

	private:
		struct own_request
		{
			std::string name, op, path;
			std::chrono::steady_clock::time_point at;
		};

		struct withdrawn
		{
			std::string path;
			std::chrono::steady_clock::time_point at;
		};

		bool queue(request r, std::chrono::steady_clock::time_point now, int64_t wall_ms, std::string& why);
		shelf::home_tile_phase phase_of(const std::string& canonical, std::chrono::steady_clock::time_point now, int64_t wall_now) const;
		std::string requests() const;

		std::vector<own_request> m_pending;
		std::vector<withdrawn> m_withdrawn;
		file_stamp m_stamp;
		state m_state;
		bool m_have_state = false;
		bool m_helper_ok = false;
		int m_seq = 0;
		std::string m_dir, m_state_file;
		std::string m_said; // the last state the log has
	};
}
