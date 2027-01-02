/* PS5SX3 Helper: what its parts share (see README.md).
 *
 * The helper is a program of its own that PS5SX3 sends to the console's ELF loader (127.0.0.1:9021) when it starts and the helper is not
 * running yet. It runs as a system process, outside the title, until the console is turned off. Its services, each started by
 * helper_main.c on a thread of its own: the disc service (disc_service.c: a PS3 disc put in is copied to the games folder, decrypted with
 * its key, and started) and, from version 3, the write service (write_service.c: 127.0.0.1:9070 only, the files of PS5SX3's package
 * installs written by this process, which the console does not slow down; the protocol is in write_service.h, the title's side is
 * rpcs3/ps5/filesystem/ps5_install_writer.cpp) and, from version 12, the disc read service (disc_play.c: 127.0.0.1:9072 only, a PS3 disc
 * played from the drive: its sectors, decrypted, for the title's rpcs3/ps5/filesystem/ps5_disc_play.cpp).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_HELPER_H
#define PS5SX3_HELPER_H

#include <stddef.h>
#include <stdint.h>

#define HELPER_NAME         "PS5SX3 Helper"
/* Our process's name (sceKernelSetProcessName): an old copy of ours is found by the pid file AND this name, never by anything else. */
#define HELPER_PROC_NAME    "PS5SX3Helper"
/* Raised when what the title and the helper exchange changes, or when a running helper is to give way to a new one: the title replaces a
 * running helper of another version (when it is idle). 2: the disc's file table from its UDF view (a new PS5SX3Helper.elf in the title's
 * folder takes over at PS5SX3's next start). 3: the write service (write_service.h); the title uses it from version 3 on. 4: a decrypted
 * copy's names are checked against the disc's UDF view when its disc is put in (the first TB10 helper's copies, disc_service.c). 5 (TB13.2):
 * a PS3 disc that waits for its key or is done is watched through its files, not the drive; 5 s without a word to the drive after a disc
 * goes out; no drive questions at all while PS5SX2's disc helper runs (disc_service.h). 6 (TB14): the write service's WS_ROOTS and WS_FSINFO:
 * the game data folder (dev_hdd0) on a USB drive or extended storage, written by the helper too (write_service.h). 7 (TB14.2 trial): a
 * faster disc copy: the drive's own 8x speed command while a copy runs, the disc read in 64 KiB pieces, the copy's speed in the log
 * (disc_service.c, disc_copy.c); what the title and the helper exchange is that of version 6. 8 (TB14.2): a disc copy that cannot end
 * "done" with files missing (an entry of the mount that does not read is never skipped; the files and bytes are checked against the
 * tally), a cut-off file taken up where it stopped, a failed read of the mount asked of the drive itself (its sense logged) instead of four
 * more reads of the mount, the helper's end and fatal signals in its log (disc_copy.c, disc_service.c, helper_log.c); the title keeps a
 * newer helper than its own. What the title and the helper exchange is that of version 6. 9: the disc copy reads the disc's sectors from
 * /dev/cd0 in 1 MiB reads in the disc's order and writes each file from its extents (the mount gave ~5 MB/s, the device the drive's
 * 15-34 MB/s), the mount copy doing what that does not place; no speed commands to the drive (disc_copy.c copy_tree_raw, disc_service.c).
 * What the title and the helper exchange is that of version 6. 11 (PS5SX3 TB15): the root on a drive: without a root from the title the
 * pointer rpcs3-location.txt in the title's folder names it, and a helper whose root the pointer no longer names leaves (the title moved
 * it; helper_paths.c); WS_ROOTS also takes the title's own rpcs3 and rpcs3.moving (a root moved back to the console's storage); the disc
 * copy folder the title chooses (config/disc-copy-folder.txt: a copy there, a copy that stopped going on in its own folder, a FAT32 or
 * missing folder said instead of a copy elsewhere; disc-launch.txt's fourth line and disc-state.txt's games_dir name it); the launch
 * block's flag HELPER_FLAG_ROOT_MISSING (the title runs without its data's drive: no disc is copied). The title takes a version 10 helper
 * as it is (the disc copy folder is then <root>/games). 12 (TB15): the disc read service (disc_play.h, 127.0.0.1:9072): a PS3 disc the
 * person chose to play from the drive is not copied; its sectors are served to the title, decrypted with the person's key (the choice in
 * <root>/config/disc-play.txt, disc-state.txt's launch=@disc and source=disc). The title plays from the drive only with a helper of
 * version 12 or later. 13 (TB15.2): what a new PS3 disc does is the title's setting "When a PS3 disc goes in" (config/disc-insert.txt:
 * "when=ask", "copy" or "play"; no file: copy, as before): with "ask", a disc with no choice of its own in disc-play.txt and no copy
 * (done or stopped) waits in disc-state.txt's state=choose, read no further than its key check, until the title writes the person's
 * choice. The title shows "choose" only with a helper of version 13 or later; an older one copies as before. 14 (TB15.3): the eject
 * button (a tester's TB15.2 report: the disc left the shelf but was not ejected while PS5SX3 ran): nothing of ours stays open on the
 * drive while nothing reads it (the cd driver keeps the tray locked while /dev/cd0 is open): the disc read service closes /dev/cd0
 * DP_DEV_IDLE_MS after its last read, at once when the disc's files go from its mount or a read of it fails, and never opens it for a
 * disc whose files are gone; a copy from the sectors looks at the mount before every 1 MiB read and stops "disc out" (closing the device)
 * when the files are gone; the drive's pass node is closed after every poll (plat_drive_rest). What the title and the helper exchange is
 * that of version 13: the title replaces a running older helper when it is idle. 15 (PS5SX3 TB16.1): WS_FSINFO's answer also says the
 * file system's size and free bytes (total=, free=), its read-only flag (ro=) and whether the helper could make, write and delete a file
 * there (writable=, werr=): a title's statvfs() of /mnt/usb<n> and /mnt/ext<n> gives its own root's numbers (every drive "16 GB free" on
 * TB16's page) and its own write at a drive's top may fail where the helper's does not ("Extended storage 2: Read-only"); the title uses
 * the helper's answers for the Game data location page, its checks and the moves (write_service.h). 16 (PS5SX3 TB16.5): a disc played from the drive keeps its empty folders (DP_TREE's "D" lines,
 * udf_tree.h edir); external
 * (USB) Blu-ray drives for PS3 discs, for both the copy and play from the disc: every optical drive is found (helper_platform.h
 * plat_drives: the PS5's own and the others, through their pass nodes), the one with a PS3 disc is followed (the PS5's own first when
 * both have one), a disc the PS5 does not mount is read through its own file table, reads are cut to what the drive takes, an unplugged
 * drive is a disc taken out (disc_service.h); disc-state.txt's drive=usb and drive_name= (disc_state.h). What the title and the helper
 * exchange is version 15's otherwise: the title replaces a running older helper when it is idle. 17 (PS5SX3 TB17.1): a PS3 Blu-ray in
 * the PS5's own drive is asked for the drive's top speed level (Sony's vendor command DB 01 00 80, "8.0"; then the lower Blu-ray levels),
 * measured, kept every 60 s while the disc is in and taken back after; /dev/cd0 is read in pieces of 64 KiB (or several at once, or 1 MiB:
 * what a short measurement finds fastest); flags/nobdspeed and flags/nodisc64k turn them off (drive_speed.h). Nothing the title and
 * the helper exchange changed. 18 (TB17.2): all of version 17's speed work only with flags/bdspeed. 19: the disc tile (disc_tile.h): a PS3
 * disc's game gets a tile of its own on the home screen (a copy of PS5SX3 under PPSA99331-34, registered through ShadowMount+, with the
 * game's name and art) in place of the system's "Unsupported Disc" tile, which is hidden while the disc is in; pressing it starts that
 * PS5SX3, which the helper hands the disc's game (logs/disc-launch.txt) when it is ready; a tile's PS5SX3 counts as PS5SX3
 * (plat_app_running, plat_launch_title). Flag nodisctile turns it off. What the title and the helper exchange is version 16's. 20 (TB17.4):
 * while the disc tile is on, a PS3 disc put in (or a copy that finishes) starts nothing and brings nothing to the front: its tile does
 * (a TB17.3 tester: the disc started the game by itself, and no tile came); the next tile is staged beforehand (as PS5SX2's), so it
 * comes without ShadowMount+'s 10 s wait; the times of each step in the log. 21 (TB17.5): the staging on a thread of its own (it held a
 * press up for 35 s: the shelf showed); a tile's PS5SX3 back within 20 s of closing after a game is not a press; a press's request
 * removed when not taken in 60 s; the system's disc tile hidden from the first sight of a PS3 disc (250 ms looks); the PS3 label
 * (platform 2) on the tile; PS5SX2's disc helper stopped when a PS3 disc goes in (ps5sx2_stop.c; flags/nokillps5sx2).
 * Version 22: the system tile guard (disc_tile.h): the system's "Unsupported Disc" rows kept hidden while no disc is in (the pre-hide) and
 * while a PS3 disc is in, read on every change of app.db (appdb_watch.h: kqueue) and once a second, put back for others' discs; one
 * app.db connection on the tile thread, its backup at the start; the tile thread waits on the kqueue and a wake pipe; PS5SX2's helper
 * stopped with SIGKILL (not while it holds SceShellCore); nothing of app.db while the console shuts down or rests (plat_quiet).
 * Version 23: game tiles (game_tile.h): "Add to Home Screen" on the shelf gets a game a lasting tile of its own on the home screen (a
 * copy of PS5SX3 under PPSA99341-88 with the marker ps5sx3-game-tile.txt, which the title in it boots from, the game's art and the PS3
 * label); the title asks through /data/ps5sx3-game-tiles (requests/, state.txt) and offers it only with a helper of version 23 or
 * later; the game tiles' IDs count as PS5SX3 (dt_is_tile_id); their look runs in the tile thread's loop after the guard's, and their
 * app.db work is the guard's one connection (tile_share.h). Flag nogametile turns it off. Also in 23 (TB18): every PS3 disc put in starts in the title's setting
 * (config/disc-insert.txt "play" or "copy"; "ask" read as "play"), the person's choice holds for that time only (logs/disc-choice.txt;
 * config/disc-play.txt not read), a finished copy (also in the title's game folders, config/disc-game-folders.txt) is never copied
 * again by itself, "again" copies it anew; disc-state.txt's mode=, copied=, choice_at= (disc_service.h).
 * Version 24 (TB18.1): keep front also watches a PS3 disc whose drive gives no PS3 profile (a burned BD-R/BD-RE, an external drive),
 * seen by its files on the PS5's mount (keep_front.h); game tiles made ahead and asked for every second, a removal that is done counts
 * as done (game_tile.h); the disc tile's scan asked again as PS5SX3 closes. A title with helper 24 replaces a running 23.
 * Version 25 (TB18.7): the game tiles (PPSA99341-PPSA99388) carry the PS3 label on the home screen too, as the disc tiles and PS5SX3
 * itself do (disc_tile.c, k_label). A title with helper 25 replaces a running 24.
 * Version 26 (TB19): an external drive whose GET CONFIGURATION names no profile (profile 0; a TB18.4 tester's ASUS BW-16D1H-U with a
 * PS3 disc in) is asked as PS5SX2's disc helper asks it: TEST UNIT READY (unit attentions taken), READ CAPACITY, GET EVENT STATUS's media
 * status; ready is a disc in (its profile then, else a plain disc read through its own file table), each look's answers logged when they
 * change (disc_service.c ext_media; flag noextmedia: not). The PS5's own drive is asked as before. A title with helper 26 replaces a
 * running 25.
 * Version 28 (TB19.4): a whole drive (/mnt/usb0-7, /mnt/ext0-9) may be the disc copy folder, not only a folder on one (helper_paths.c;
 * before, a TB19.3 tester's /mnt/usb1 fell back to <root>/games). A title with helper 28 replaces a running 27.
 * Version 29 (TB19.8): an encrypted disc's copy is decrypted as it is read (disc_service.c decrypt_as_read; flag disc_decrypt_after: not),
 * with no second pass over the copy (GT5 EU: 668 s) and no room for its largest file once more; the decryption logs its speed every
 * 256 MiB. A title with helper 29 replaces a running 28.
 * Version 31: the log names the console's exact firmware (helper_ps5.c ps5_helper_init).
 * Version 32: a disc's key is found under any name, in more folders and at the top of a USB drive (disc_service.h); disc-state.txt's key_any=1.
 * Its system calls tell when they failed (sys_calls.h): WS_ROOTS makes a folder that is not there, and opens one that is closed to the title.
 * The home screen tiles, a disc's and a game's, are made wherever PS5SX3 is installed, not only from /data/homebrew (helper_title_dir). (AI-assisted)
 * A title with helper 32 replaces a running 31. */
#define HELPER_VERSION      32
#define HELPER_DEFAULT_ROOT "/data/homebrew/PPSA99303/rpcs3"
#define HELPER_TITLE_ID     "PPSA99303"
#define HELPER_TITLE_DIR    "/data/homebrew/" HELPER_TITLE_ID
#define HELPER_TITLE_MOUNT  "/system_ex/app/" HELPER_TITLE_ID /* where the console has a homebrew title's folder, whichever one it is */
#define HELPER_POINTER_NAME "rpcs3-location.txt" /* in the title's folder (rpcs3/ps5/filesystem/ps5_paths.h) */

/* The launch block: as built, the marker and the version, the rest zeros. The title finds it by the marker in the file it sends and
 * writes its root there (and HELPER_LAUNCH_MAGIC), so the helper works on the root the title uses (TB1-TB6 consoles kept /data/rpcs3; a
 * root under /app0 is given as the title folder's path, which the helper can see). Sent from a PC, the block stays as built and the
 * helper takes HELPER_DEFAULT_ROOT. Must match rpcs3/ps5/launcher/ps5_launcher_disc.cpp. */
#define HELPER_LAUNCH_MARKER "PS5SX3-HELPER-LAUNCH"
#define HELPER_LAUNCH_MAGIC  0x4c483553u /* "S5HL" */
typedef struct helper_launch {
    char marker[32];      /* HELPER_LAUNCH_MARKER, zero padded */
    uint32_t version;     /* HELPER_VERSION as built (the title reads it from the file) */
    uint32_t magic;       /* 0 as built; HELPER_LAUNCH_MAGIC once the title wrote the fields below */
    uint32_t size;        /* sizeof(helper_launch), written by the title with the magic */
    uint32_t flags;       /* version 11: HELPER_FLAG_ROOT_MISSING */
    char root[512];       /* the root as the helper sees it, no trailing '/' */
    char sender[64];      /* who sent it, for the log ("PS5SX3 TEST BUILD 10") */
} helper_launch;          /* 624 bytes */

/* Version 11: the title runs from the console's folder because the drive its data is on (the pointer's) is not connected: the helper copies
 * no disc (it would go into a root that is not the person's), and leaves once the pointer's root is there again. */
#define HELPER_FLAG_ROOT_MISSING 1u

/* The files, all under <root>/logs/ and <root>/games/. The names other programs read are fixed: disc-launch.txt (the title's launcher
 * reads it), disc-state.txt (the shelf), ps5sx3-helper.pid (the title: is the helper running). */
typedef struct helper_paths {
    char root[512];
    char logs[540];         /* <root>/logs */
    char games[540];        /* <root>/games: the disc copies' folder unless the title chose another (version 11) */
    char copy_folder_file[600]; /* version 11: config/disc-copy-folder.txt ("folder=", the title's) */
    char insert_file[600];  /* version 13: config/disc-insert.txt ("when=ask|copy|play", the title's setting for a new disc; TB18.1: for
                             * every disc put in, "play" or "copy", an older title's "ask" read as "play") */
    char copies_file[600];  /* version 11: logs/disc-copies.txt (the copies in progress and their folders) */
    char choice_file[600];  /* TB18.1: logs/disc-choice.txt (the person's choice for the disc in the drive, for this time: disc_state.h) */
    char folders_file[600]; /* TB18.1: config/disc-game-folders.txt ("folder=" lines: the title's game folders, where a finished copy of a
                             * disc is looked for too) */
    char log_file[600];     /* logs/ps5sx3-helper.log (and .1) */
    char pid_file[600];     /* logs/ps5sx3-helper.pid: "pid=", "version=", "started=" lines; its time is the helper's heartbeat */
    char state_file[600];   /* logs/disc-state.txt: the disc in the drive, for the shelf (disc_state.h) */
    char request_file[600]; /* logs/disc-launch.txt: the game to start, for the title (folder name, title ID, title) */
} helper_paths;

extern helper_paths g_paths;
void helper_paths_init(helper_paths *p, const char *root);

/* What the helper does goes to the kernel log ("[ps5sx3-helper] ...") and to logs/ps5sx3-helper.log, with the time. */
void hlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* A notification on the console's screen (and the same line in the log). */
void hnotify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* Past 512 KB the log starts again (the old one kept as .1). */
void hlog_rotate(void);
/* Version 8: a line in the log when the helper ends: exit(), or a signal that ends it (SIGKILL cannot be seen). */
void hlog_watch_end(void);

/* Set when the helper is to stop (another copy of it took over): long jobs look at it between their pieces and return. */
extern volatile int g_helper_stop;

/* Version 11: HELPER_FLAG_ROOT_MISSING, or no title's root and the pointer's drive is not there: no disc is copied. */
extern volatile int g_helper_root_missing;

/* ---- version 11 (helper_paths.c) ---- */
enum { HP_MISSING = -1, HP_NO_POINTER = 0, HP_CONSOLE = 1, HP_DRIVE = 2 };
/* The root the pointer in `title_dir` names, into `out`: HP_DRIVE (a drive's root that is there, or the one with its id on another drive),
 * HP_CONSOLE (it says so), HP_NO_POINTER (no pointer, or one that names no drive's PS5SX3 folder), HP_MISSING (its drive is not there);
 * `out` is <title_dir>/rpcs3 for all but HP_DRIVE. `why` (may be null) says what was found, for the log. `mnt`: "/mnt" (the tests' own). */
int helper_root_from_pointer(const char *title_dir, const char *mnt, char *out, size_t max, char *why, size_t why_max);
/* Version 31 (AI-assisted): PS5SX3's own folder, which its home screen tiles are copies of: HELPER_TITLE_DIR, or, without an eboot.bin there,
 * HELPER_TITLE_MOUNT. ShadowMount+ mounts a title from any of its folders there (a USB drive's homebrew folder, /data/etaHEN/games), and the
 * title's /app0 is a view of it ("/system_ex/app/PPSA99303 on /mnt/sandbox/PPSA99303_000/app0": the mounts a helper lists). HELPER_TITLE_DIR
 * when neither has one. Always one of the two strings of g_helper_title_dirs (the host tests set their own). */
extern const char *g_helper_title_dirs[2];
const char *helper_title_dir(void);
/* Version 32 (AI-assisted): 1 for what a release of PS5SX3 has in its folder (`name`: at its top), 0 for what somebody keeps beside it. Files that cannot
 * be linked into a tile are copied, and PS5SX3's folder on a USB drive may have the PS3 games in it (<PPSA99303>/data/PS3, seen in 1.0's reports): the
 * tile needs none of them, and they would fill the console's storage. A new folder of a release goes into this list. */
int helper_title_part(const char *name, int is_dir, long long size);
/* 1 when `path` may be a disc copy folder: absolute, no empty, "." or ".." part, no '/' at its end, and under `root`, a folder of
 * <data_dir>/ (not /data itself), or a drive (<mnt>/usb0-7, ext0-9) or a folder of one. Null dirs: "/data" and "/mnt". */
int helper_copy_dir_allowed(const char *path, const char *root, const char *data_dir, const char *mnt_dir);
/* Version 31: 1 when `root` is one the pointer in `title_dir` decides about: <title_dir>/rpcs3, or a drive's PS5SX3 folder. A title that runs
 * from elsewhere has its root at /data/rpcs3 and reads no pointer: the helper it starts there does not leave for one (it left after 5 s, each
 * time, when the installed title's data is on a drive). (AI-assisted) */
int helper_root_follows_pointer(const char *title_dir, const char *mnt, const char *root);
/* The folder config/disc-copy-folder.txt names (no '/' at its end), 1; 0 when none is set. */
int helper_copy_folder(const char *config_file, char *out, size_t max);
/* logs/disc-copies.txt: the folder of a disc's copy, done or in progress (1); setting it, or (folder null or "") removing it (0, -1 on
 * failure). A record whose copy is gone is removed when its disc goes in. */
int helper_copy_record_get(const char *file, const char *id, char *folder, size_t max);
int helper_copy_record_set(const char *file, const char *id, const char *folder);
/* TB18.1: the title's game folders (config/disc-game-folders.txt: "folder=" lines, the folders its library looks in), where a finished
 * copy of a disc is looked for besides its record, the disc copy folder and <root>/games: up to `max` of them into `out` (no '/' at their
 * end), each one a disc copy folder may be (helper_copy_dir_allowed with `root`) and named once. How many. */
#define HELPER_MAX_GAME_FOLDERS 48
int helper_game_folders(const char *file, const char *root, char out[][600], int max);
/* Path pieces the parts share: an absolute path without empty, "." or ".." parts or a '/' at its end; `path` under `dir` (`whole`: or it);
 * the length of the drive's folder `path` starts with (<mnt>/usb0-7 or ext0-9), or 0. */
int hp_clean_abs(const char *path);
/* Where the console's storage and the drives are for the disc copy folder's rule: null, "/data" and "/mnt" (the host tests set theirs). */
extern const char *g_helper_data_dir;
extern const char *g_helper_mnt_dir;
int hp_under(const char *path, const char *dir, int whole);
size_t hp_drive_len(const char *path, const char *mnt);

/* Version 17: a flag file (any content) is there: <root>/flags/<name>, or <root>/<name>, with or without ".txt" (as the title's flags:
 * rpcs3/ps5/input/ps5_usb_pad.h). Looked at each time it is asked (a stat or four). */
int helper_flag(const char *name);

/* ---- version 21 (ps5sx2_stop.c) ---- */
/* PS5SX2's disc helper stopped (SIGTERM, then SIGKILL), only when positively identified (its status file's fresh pid, named payload.elf):
 * 1 stopped, 0 none running, -1 one that could not be identified or stopped; `what` says it, for the log. */
int ps5sx2_helper_stop(char *what, size_t what_max);
extern const char *g_ps5sx2_status_file; /* "/data/PCSX2/logs/ps5sx2-helper.txt" (the host tests' own) */
/* ---- version 27 (ps5sx2_stop.c): next to PS5SX2's disc helper 171k ---- */
/* its status file's compat lines: 1 the drives are ours to ask (no PS2 disc held, one drive yielded), 0 a compat helper that holds a PS2 disc
 * or has yielded none, -1 no fresh file or no compat line (an older helper) */
int ps5sx2_helper_yields(char *what, size_t what_max);
/* the same, waited for up to g_ps5sx2_yield_wait_ms while it says 0 */
int ps5sx2_helper_wait_yield(char *what, size_t what_max);
extern int g_ps5sx2_yield_wait_ms;

#endif
