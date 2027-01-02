// RPCS3-PS5 (PS5SX3 TB14): where the game data folder is: RPCS3's dev_hdd0 (the PS3's hard disk: installed PSN games, DLC, game data, saves,
// licences, trophies), which fills the console's "Other" storage. A player asked (through the owner) to keep it on a USB drive or extended
// storage instead: Settings > Library Settings > Game data location on the shelf, or ps5.yml's "Game Data Folder" for FTP users.
//
//   Console storage                  <root>/dev_hdd0                      (RPCS3's default; vfs.yml's /dev_hdd0/ is $(EmulatorDir)dev_hdd0/)
//   a USB drive or extended storage  <drive>/PS5SX3/dev_hdd0              (/mnt/usb0 .. /mnt/usb7, /mnt/ext0, /mnt/ext1)
//
// The choice is applied by writing vfs.yml's /dev_hdd0/ before RPCS3 starts (Emulator::Init reads vfs.yml at every boot, and every part of
// PS5SX3 that looks at dev_hdd0 asks rpcs3::utils::get_hdd0_dir(), which reads it). What the shelf chose is kept in config/game-data.txt
// (the folder, its id, its file system's type when it was chosen); ps5.yml's "Game Data Folder" wins over it. A folder on a drive has an
// id (<drive>/PS5SX3/ps5sx3-game-data.txt) so that it is found again when the drive comes back as another USB drive (a different port).
//
// A drive that is not there at start: nothing is made on the console instead (vfs.yml still names the drive's folder, and Emulator::Init does
// not make it while it is missing: may_create()); the shelf says so, its installed games are not listed, and no game starts until the drive is
// back or the player chooses the console's storage again.
//
// Changing it on the shelf: Move (the game data copied, with progress, checked, then used; the old folder is deleted only after that, and a
// move that stops, the title closed or the drive pulled, goes on from where it was: config/game-data-move.txt) or Start empty (the new place
// is used as it is, the old one stays where it was). FAT32 drives are refused (a file of 4 GB or more cannot be on them: big PSN games
// have such files); exFAT is allowed with a warning (it does not tell upper and lower case apart, as a PS3 does).
//
// Nothing here knows RPCS3, the shelf or the helper: the launcher hands the move a copier (the PS5SX3 Helper's writes when it runs) and the
// helper's word on a drive's file system. Host test: tools/ps5/tests/test-hdd0-ps5.sh.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps5::hdd0
{
	// Where the console's storage and the drives are ("/data" and "/mnt"; the host test gives folders of its own).
	struct drives
	{
		std::string data = "/data";
		std::string mnt = "/mnt";
	};

	// The drives a game data folder may be on, in the picker's order: /mnt/usb0 .. /mnt/usb7, /mnt/ext0, /mnt/ext1 (whether there or not).
	std::vector<std::string> drive_list(const drives& d = {});

	// The drive a path is on ("/mnt/usb0"), or "" for none of them (the console's storage).
	std::string drive_of(const std::string& path, const drives& d = {});

	// PS5SX3 TB15.3: whether a drive's folder has a drive in it. What stat() and statvfs() say of a folder (the drive's, and /mnt that holds
	// it): an empty mount point is a plain folder of /mnt's file system. A title's statvfs() gives every file system the id 0 (all 2135 TB15.2
	// reports: "file system id 0x0" for /data, /app0, /mnt/usb0 ... alike), so the id only counts when neither is 0; the device number and the
	// size are compared too.
	struct mount_look
	{
		bool there = false;   // a folder
		bool stat_ok = false;
		uint64_t dev = 0;     // stat()'s st_dev
		bool vfs_ok = false;
		uint64_t fsid = 0;    // statvfs()'s f_fsid (0 for a title on the console)
		uint64_t blocks = 0;  // f_blocks
		uint64_t frsize = 0;  // f_frsize (f_bsize when it is 0)
		uint64_t files = 0;   // f_files
	};

	mount_look look_at(const std::string& folder);

	// The decision from the two looks (the host test gives looks of its own): not a folder: no; the folder it is in cannot be looked at: yes
	// (as before); another device number, another id (both not 0) or another size: yes; the same in all: no.
	bool is_mount(const mount_look& drive, const mount_look& parent);

	// look_at() of the drive and of the folder it is in, is_mount().
	bool mounted(const std::string& drive);

	// The game data folder on a drive: "<drive>/PS5SX3/dev_hdd0".
	std::string folder_on(const std::string& drive);

	// The console's own: "<root>/dev_hdd0".
	std::string console_folder(const std::string& root);

	// A folder the game data may be in, as the PS5SX3 Helper allows it (write_service.h ws_root_allowed): absolute, no "." or ".." part, no
	// '/' at its end, on the console's storage or a drive, with a part named PS5SX3 below the drive. (The console's own <root>/dev_hdd0 is
	// "console", not a folder.)
	bool valid_folder(const std::string& path, const drives& d = {});

	// ---- the choice ----

	// What the shelf chose (config/game-data.txt): "where=" "", "console" or a folder; "id=" the folder's id; "fs=" its file system's type
	// when it was chosen ("exfatfs"; for the start's log, which cannot ask: the helper is not running yet).
	struct choice
	{
		std::string where;
		std::string id;
		std::string fstype;
	};

	choice read_choice(const std::string& file);
	bool write_choice(const std::string& file, const choice& c);

	// ps5.yml's "Game Data Folder": "console" (or "Console storage", "data", empty: not set), a drive ("/mnt/usb0", "usb0": its PS5SX3/dev_hdd0)
	// or a folder (valid_folder). "" with `error` set when the value is none of them.
	std::string parse_yml_value(const std::string& value, const drives& d, std::string& error);

	// ---- the decision at start ----

	enum class state
	{
		untouched, // nothing chosen: vfs.yml is left as it is (RPCS3's default, or what a person wrote there)
		console,   // the console's storage, chosen
		ready,     // a folder on a drive, there
		missing,   // a folder on a drive that is not there (nor found on another drive): nothing is made in its place
	};

	const char* state_name(state s);

	struct decision
	{
		state st = state::untouched;
		std::string folder;        // the game data folder, no '/' at its end (untouched: the console's)
		std::string vfs_value;     // what vfs.yml's /dev_hdd0/ is to say (empty: left as it is)
		std::string source;        // "ps5.yml", "the shelf", or "" (untouched)
		std::string id;            // the folder's id (a drive's), or ""
		std::string followed_from; // the folder the choice named, when its id was found on another drive (the choice is to be written again)
		std::string why;           // a line for the log
	};

	// `yml` is parse_yml_value()'s (empty: not set). Looks at the drives (whether the folder is there, the ids of the other drives' folders).
	decision decide(const choice& shelf, const std::string& yml, const std::string& root, const drives& d = {});

	// The id file of a folder on a drive (<drive>/PS5SX3/ps5sx3-game-data.txt: "id=..."), and a new id.
	std::string id_file(const std::string& folder);
	std::string read_id(const std::string& folder);
	bool write_id(const std::string& folder, const std::string& id);
	std::string new_id();

	// ---- vfs.yml ----

	// vfs.yml's text with its /dev_hdd0/ line saying `value` (added when it has none); the value it had in `old` ("" for none).
	std::string with_hdd0(const std::string& text, const std::string& value, std::string* old = nullptr);
	std::string hdd0_of(const std::string& text);

	// Writes it (a new file next to it, then renamed over it). True when it says `value` afterwards (written, or already so).
	bool write_vfs(const std::string& vfs_file, const std::string& value, std::string* old, std::string& error);

	// ---- this run ----

	// What decide() said at start, and the changes the shelf made since (the move, a drive that came back). Thread-safe.
	void set_current(const decision& d);
	decision current();

	// Emulator::Init (Emu/System.cpp): false while `dev_hdd0` (vfs.yml's, with its '/') is the game data folder of a drive that is not there:
	// its folders are not made (they would be made on whatever is at that path, the console's storage when /mnt/usbN is a plain folder).
	bool may_create(const std::string& dev_hdd0);

	// ---- a drive's file system ----

	enum class verdict
	{
		ok,       // usable
		exfat,    // usable; upper and lower case are one (a warning)
		fat32,    // refused: no file of 4 GB or more
		readonly, // refused: nothing can be written
		missing,  // not there
		unknown,  // could not be told (no helper, a full drive): allowed, with a word in the log
		unsupported, // PS5SX3 TB15.3: a file system PS5SX3 cannot keep data on (NTFS, HFS+, APFS, a disc's), or one statvfs() cannot read: refused
	};

	const char* verdict_name(verdict v);

	struct fs_report
	{
		bool there = false;
		bool writable = false;
		std::string fstype;         // statfs()'s name from the helper ("exfatfs", "msdosfs", "ufs"), or "" when it was not asked
		int case_insensitive = -1;  // 1, 0, or -1 not tried
		int big_files = -1;         // a 4 GiB file could be made: 1, 0 (FAT32's limit), -1 not tried or no room
		long long free_bytes = -1;  // PS5SX3 TB16.1: the helper's (statfs()) when it answered, else the title's statvfs() unless that is the
		long long total_bytes = -1; // root's own numbers; -1 not known
		std::string sizes_from;     // TB16.1: "the helper", "the title", or why not known (the log)
		long long title_free = -1;  // TB16.1: what the title's statvfs() said (the log)
		long long title_total = -1;
		bool title_same_as_root = false; // TB16.1: the title's statvfs() of the drive gives its root's numbers (blocks, block size, files)
		int title_writable = -1;    // TB16.1: the title's own write at the top: 1, 0, -1 not tried
		int helper_writable = -1;   // TB16.1: the helper's (version 15): 1, 0, -1 not said
		int helper_errno = 0;
		int helper_read_only = -1;  // TB16.1: the mount's read-only flag as the helper's statfs() says it
		double probe_seconds = 0.0; // how long the writes of the look took (the log)
		verdict v = verdict::unknown;
		std::string why;            // a line for the log
	};

	// PS5SX3 TB16.1: what the PS5SX3 Helper's WS_FSINFO said of a drive (write_service.h; ps5_install_writer.h helper_fs_info asks it).
	// A title's statvfs() of /mnt/usb<n> and /mnt/ext<n> answers with its own root's numbers (TB16: every drive "16 GB free"), and its
	// own write at a drive's top failed on extended storage the helper writes to: the helper's answers win.
	struct helper_fs
	{
		bool answered = false;      // the helper answered (the type may still be "")
		uint32_t version = 0;       // the helper's version
		std::string type;           // statfs()'s f_fstypename ("exfatfs", "msdosfs", "ufs")
		long long free_bytes = -1;  // f_bavail * f_bsize (helper versions 6 and later: the reply's value)
		long long total_bytes = -1; // version 15: f_blocks * f_bsize; -1 an older helper
		int read_only = -1;         // version 15: the mount's read-only flag; -1 not said
		int writable = -1;          // version 15: 1 the helper made, wrote and deleted a file there, 0 it could not; -1 not said
		int write_errno = 0;        // version 15: why not
		std::string root;           // the title's root (not the helper's word): a drive whose statvfs() gives the root's numbers has none
	};

	// WS_FSINFO's text ("type=exfatfs;block=32768;total=...;free=...;ro=0;writable=1;werr=0;from=/dev/da0s1"; an older helper's
	// "type=...;from=...;block=...") and the reply's value (the free bytes).
	helper_fs parse_helper_fs(const std::string& text, uint64_t value, uint32_t version);

	// Looks at a drive (its own folder, "/mnt/usb0"): there, writable, case (a file made at its top and asked for in capitals), and when
	// `size_test` and the type is not known or a FAT one, whether a file can be 4 GiB long (ftruncate on a file made for it, removed at once).
	// `helper` is what WS_FSINFO said (not answered: nothing). TB16.1: its sizes and its write answer win over the title's own; with an
	// older helper or none, the title's statvfs() sizes only when they are not its root's (`helper.root`), and the title's own write.
	fs_report probe(const std::string& drive_dir, const helper_fs& helper, bool size_test);
	fs_report probe(const std::string& drive_dir, const std::string& helper_fstype, bool size_test);

	// TB16.1: whether the title's statvfs() of `a` and `b` gives the same file system's numbers (blocks, block size, files): a drive that
	// does is the root's view, not the drive's own.
	bool same_numbers(const std::string& a, const std::string& b);

	// TB16.1: the [HDD0] drive line's sizes and write answers ("1.2 TB free of 2.0 TB (the helper; the title's statvfs(): 16.0 GB free of
	// 64.0 GB, its root's); writes: the helper yes, the title no").
	std::string sizes_line(const fs_report& r);

	// The verdict of a type name, case and 4 GiB answers (probe() uses it; the test too).
	verdict judge(const std::string& fstype, int case_insensitive, int big_files, bool writable);

	// ---- the move ----

	// A file to copy.
	struct copy_file
	{
		std::string from;
		std::string to;
		uint64_t size = 0;
	};

	// Who writes the copy: the title's own calls (posix_copier), or the PS5SX3 Helper's (the launcher's, through ps5_install_writer.h).
	class copier
	{
	public:
		virtual ~copier() = default;

		// Makes the folders (each with its parents), then copies the files; everything is on the storage (synced) when it returns true.
		// on_bytes is told what was written as it goes; `stop` is looked at between pieces (false then, error "stopped").
		virtual bool copy(const std::vector<std::string>& folders, const std::vector<copy_file>& files, const std::function<void(uint64_t)>& on_bytes,
			const std::atomic<bool>& stop, std::string& error) = 0;

		virtual std::string name() const = 0;
	};

	class posix_copier final : public copier
	{
	public:
		bool copy(const std::vector<std::string>& folders, const std::vector<copy_file>& files, const std::function<void(uint64_t)>& on_bytes,
			const std::atomic<bool>& stop, std::string& error) override;
		std::string name() const override { return "the title"; }
	};

	struct move_job;

	// Where the move keeps its record, and the files it changes when it switches.
	struct config_files
	{
		std::string journal;   // config/game-data-move.txt: from, to, id, step (copy, cleanup)
		std::string done_list; // config/game-data-move-done.txt: the files copied (relative paths), each once it is synced
		std::string choice;    // config/game-data.txt
		std::string vfs;       // config/vfs.yml
		drives places;         // where the drives are (the host test's)

		// PS5SX3 TB15: the move of another folder than dev_hdd0 (the whole root: ps5_rootloc.h). Left as they are: dev_hdd0's move.
		std::string folder_name = "dev_hdd0"; // cleanup() deletes only an old folder of this name
		// Files that may change while the copy runs (the logs, the shelf's own state): relative paths, a folder's with its '/'. They are not
		// in the copy, its check or the done list: they are copied last, as they are then, just before the switch.
		std::vector<std::string> live{};
		// The copy is checked and complete: last changes to it before it becomes `to` (the root's configuration made to name its new place).
		std::function<bool(const std::string& staging, const move_job& job, std::string& error)> before_switch{};
		// The switch's own writes instead of the id file, the choice and vfs.yml (the root's: its id file and the pointer).
		std::function<bool(const move_job& job, std::string& error)> on_switch{};
		// PS5SX3 TB16.1: the free bytes where the copy goes (`to`, or the nearest folder of it that is there) as the PS5SX3 Helper says (a
		// title's statvfs() of a drive gives its root's numbers): -1 not known. Not set: the title's statvfs(), unless it gives the numbers
		// of `root_for_sizes` too (then the room is not checked before the copy: a full drive fails the copy itself).
		std::function<long long(const std::string& to)> free_space{};
		std::string root_for_sizes{};
	};

	config_files files_in(const std::string& config_dir, const drives& places = {}); // config_dir with its '/'

	struct move_job
	{
		std::string from;         // the game data folder now
		std::string to;           // the new one (console_folder(root) for the console's storage)
		bool to_console = false;  // `to` is the console's own: the choice is "console" and vfs.yml gets $(EmulatorDir)dev_hdd0/
		std::string id;           // the new folder's id (new_id(); a move that goes on keeps its record's)
		std::string fstype;       // kept in the choice
	};

	enum class move_phase { scan, copy, verify, switch_over, cleanup };

	struct move_progress
	{
		move_phase phase = move_phase::scan;
		uint64_t bytes_done = 0;
		uint64_t bytes_total = 0;
		uint64_t files_done = 0;
		uint64_t files_total = 0;
	};

	enum class move_end { done, stopped, failed, no_space };

	struct move_result
	{
		move_end end = move_end::failed;
		std::string error;        // why it failed (the log; English)
		std::string set_aside;    // a game data folder that was at `to` already (with files), renamed: kept, never deleted
		uint64_t bytes = 0;       // copied in this run (resumed files not counted)
		uint64_t files = 0;       // all the files of the folder
		uint64_t resumed = 0;     // files an earlier run had copied
		uint64_t skipped = 0;     // links and other things that are not files or folders (left out)
		uint64_t live = 0;        // TB15: files copied last, as they were then (config_files::live)
		uint64_t need = 0;        // no_space: the bytes still to copy, and the free bytes there were
		uint64_t free = 0;
		double seconds = 0.0;
		std::string copier;       // who wrote
	};

	// Copies `from` into "<to>.moving" (what the done list has is not copied again when it is there with its size and was not written since that
	// try; what `from` no longer has goes from there), checks the copy (every
	// file's size, the content of the files up to 16 MiB and of 8 MiB spread over the bigger ones), then switches: a folder at `to` with files
	// in it is set aside ("<to>-before-move", kept), "<to>.moving" becomes `to`, its id file is written, then the choice and vfs.yml. The
	// record says "cleanup" then: cleanup() deletes the old folder. Stopped or failed before the switch: nothing changed but the copy so far.
	move_result move(const move_job& job, const config_files& cfg, copier& c, const std::function<void(const move_progress&)>& progress,
		const std::atomic<bool>& stop);

	// A move's record (journal): what is pending.
	struct pending
	{
		bool any = false;
		std::string from, to, id, step; // step: "copy" (stopped before the switch) or "cleanup" (the old folder to delete)
		bool to_console = false;
		// PS5SX3 TB26: the record says how many files the move saw and copied. One of an earlier build does not: TB25 read every folder of
		// the console's storage as empty, so its moves copied nothing, switched, and left the whole old folder to be deleted (cleanup()).
		bool counted = false;
		uint64_t files = 0;
	};

	pending read_pending(const config_files& cfg);

	// PS5SX3 TB14.1: a switched move keeps its old folder (the record says "switched") until a game has started from the new place: the
	// launcher calls this when a game starts, with the folder in use. True when the record now says "cleanup" (the next start deletes it).
	bool confirm_switch(const config_files& cfg, const std::string& current_folder);

	// The host test's stand-ins for what the console's file calls did (TB14 runs: every console's game data folder was walked as empty).
	namespace test
	{
		constexpr int no_lstat = 1;      // lstat() fails (ENOSYS)
		constexpr int unknown_dtype = 2; // readdir() says DT_UNKNOWN for every entry
		constexpr int broken_walk = 4;   // the first walk sees no entry at all (as TB14's did on the console)
		constexpr int odd_mode = 8;      // stat() answers with a mode that is neither a file nor a folder
		constexpr int no_listing = 16;   // readdir() ends every folder at once, without an error (as TB25's did on the console's storage)
		void set_flags(int flags);
	}

	// Deletes what a switched move left (the old folder, renamed "<from>.moved" first), a file at a time while `stop` is false; the record
	// goes when it is all gone. Never a folder that is the game data folder now (`current_folder`), nor one whose name is not dev_hdd0.
	// PS5SX3 TB14.1: only once the record says "cleanup" (confirm_switch: a game started from the new place), and only when the folder in use
	// is the move's target and holds at least nine tenths of the old folder's files and bytes by both walks; otherwise nothing is deleted.
	// PS5SX3 TB26: and only on a record that says how many files the move copied: an earlier build's old folder is kept as "<from>-kept"
	// (TB25's moves copied nothing), and so is a "<from>.moved" found beside an old folder that is still there.
	// True when nothing is left to delete.
	bool cleanup(const config_files& cfg, const std::string& current_folder, const std::function<void(uint64_t files)>& progress, const std::atomic<bool>& stop,
		std::string& error);

	// A move that stopped before its switch, given up: "<to>.moving" deleted, the record gone.
	void discard(const config_files& cfg, const std::atomic<bool>& stop);

	// Start empty: `to` is used as it is (made when it is not there; a folder on a drive gets its id), the choice and vfs.yml say so. The
	// old folder stays where it is. A pending copy is given up (discard()).
	bool start_empty(const move_job& job, const config_files& cfg, std::string& error);

	// The bytes and files under a folder (the shelf's line about each place; the move's need). Links are not followed.
	struct tree_size
	{
		uint64_t bytes = 0;
		uint64_t files = 0;
		bool there = false;
		// PS5SX3 TB14.1: a second walk that asks nothing but readdir() and opendir() (no stat, no d_type) and its count of the entries that
		// are not folders; and what the first walk could not read (the first one's name). A folder whose two counts differ is not trusted.
		uint64_t names = 0;
		uint64_t folders = 0;
		uint64_t unreadable = 0;
		std::string problem;
	};

	tree_size measure(const std::string& folder);

	// PS5SX3 (AI-assisted, 2026-12-31): the sizes the shelf shows, in one look at each entry (measure() is a move's: two walks, and a list of all
	// files): the bytes and files under a folder and, of those, under a folder in it, `part`. Links are not followed. What cannot be read is
	// counted, the first one named, and the walk goes on. `go_on` is asked before each entry and may wait; false ends the walk there.
	struct folder_sum
	{
		uint64_t bytes = 0;
		uint64_t files = 0;
		uint64_t part_bytes = 0;
		uint64_t part_files = 0;
		bool part_there = false; // the walk went through `part` (not when it is a link, or not in the folder)
		uint64_t unreadable = 0;
		std::string problem;
	};

	folder_sum sum_folder(const std::string& folder, const std::string& part = {}, const std::function<bool()>& go_on = {});

	// "12.3 GB" (for the log).
	std::string size_text(uint64_t bytes);
}
