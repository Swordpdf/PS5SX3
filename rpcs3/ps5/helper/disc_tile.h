/* PS5SX3 Helper, version 19: the disc tile. While a PS3 disc is in a drive, the PS5's home screen gets a tile for its game (the game's
 * name and art) in place of the system's "Unsupported Disc" tile, and Cross on it starts PS5SX3 with that disc. PS5SX2's disc helper does
 * the same for PS2 discs (its disctile.c, payloads 171-171j); this is that design for PS3 discs, with what its testers' logs taught.
 *
 * How:
 *   - The tile is a title folder /data/homebrew/PPSA9933N (N = 1..4, a ring: the home screen keeps a title's picture by its ID) that
 *     ShadowMount+ (its API on 127.0.0.1:10101) registers, as it registers PS5SX3 itself. The folder holds PS5SX3: its eboot.bin and
 *     sce_module copied (with every execute bit; PS5SX2's testers saw a tile's start fail with EACCES before that), its other files
 *     hard-linked (no space), its own sce_sys (param.json with the game's name and the tile's title ID, icon0.png and pic0.dds made from
 *     the disc's ICON0.PNG / PIC1.PNG), rpcs3-root.txt naming PS5SX3's root (so the copy works on PS5SX3's own files: its eboot.bin is
 *     another file, which the title's own folder check would not take) and ps5sx3-disc-tile.txt (what the tile is for: the next helper
 *     takes the tile over). Flag disctile_link: eboot.bin and sce_module hard-linked too and no rpcs3-root.txt (the title then finds
 *     its own folder by the link).
 *   - The tile's ID goes into /data/whitelist.txt, so that the jailbreak PS5SX3 gets (PS5SX2's helper's, which reads that file) is the
 *     tile's too.
 *   - Pressing the tile starts that copy of PS5SX3 under the tile's ID. The helper sees it come up (the running big app's title ID) and
 *     plays the disc from the drive unless it is copied, as long as its key is there (press_tick): a finished copy is started (logs/
 *     disc-launch.txt, as the disc service writes it); no finished copy, the key checked or none needed ("choose", or a copy that stopped):
 *     "play" chosen for this time the disc is in (TB18.1: logs/disc-choice.txt, as the shelf's disc item chooses it; helpers 19-23 saved
 *     "<ID>=play" in config/disc-play.txt, for every time), and the game started once the disc service serves it (@disc; 60 s
 *     at most); a copy running is not stopped and a missing key is the shelf's to say: the title opens on its shelf. plat_app_running()
 *     counts a tile's PS5SX3 as PS5SX3, and plat_launch_title() brings the running one to the front.
 *   - The system's disc tile rows (NPXS40144/40148/40149/40150 with discStatus 1, in each user's tbl_iconinfo_*) get visible = 0 from
 *     the moment the PS3 disc is known until it goes, looked at every second (a read-only look first: no write lock when nothing is to
 *     change). They are put back (visible = 1, discStatus 1 rows only) when the flag nodisctile or disctile_nohide appears while a disc
 *     is in; the system sets them itself when a disc goes out or comes in. Version 22: the guard below does this, and more (the pre-hide
 *     while no disc is in, the system's tile put back for others' discs); helper 21's looks only with flag disctile_noguard.
 *   - The disc out (the disc service's state "none" for 1 s), or another disc: the tile's row is hidden at once, its folder removed and
 *     ShadowMount+ asked to uninstall it (409 "busy" asked again: every 0.5 s, then 2 s, then 5 s, then 20 s). Never while the tile's own
 *     PS5SX3 runs (it is the running big app): its row is hidden and it goes when that PS5SX3 is closed and its app sandbox is gone
 *     (60 s at most after it stopped running: a sandbox can stay behind). After the uninstall the rows the
 *     shell leaves (PS5SX2's testers: the title and concept rows of every user stay until a restart, and a slot used again then kept the
 *     old name and picture) are deleted: 1.5 s, 10 s and 30 s after, once its folder and /user/app/<ID> are gone. Only our four IDs.
 *   - app.db is opened read-write only for those statements, each change in a BEGIN IMMEDIATE transaction with a 600 ms busy timeout
 *     (a busy database is "no answer", never "no row"), only rows of our IDs or of the system's disc tile, never a table or a column made
 *     or changed. A copy of it is kept the first time a run changes it (<root>/logs/disc-tiles/app.db.bak).
 *   - ShadowMount+'s own "Installing ..." popup: quiet_mode=1 in /data/shadowmount/config.ini, as PS5SX2's helper writes it (what it was
 *     is kept in <root>/logs/disc-tiles/smp-quiet-was.txt; flag disctile_smnotify puts it back and leaves it alone).
 *   - No notifications about the tiles unless flag disctile_notify is there (PS5SX2's testers' wish: no popups for the tile mechanics).
 *   - The helper leaving (a newer copy took over, the root moved) leaves the tile as it is: the next helper takes it over (its
 *     ps5sx3-disc-tile.txt), or removes it when its disc is not in 20 s after it starts. Flag nodisctile: no tile, a tile there is removed.
 *
 * Next to PS5SX2's disc helper (both may run): PS3 discs only (the disc service's state names one); our IDs PPSA99331-PPSA99334 only
 * (PS5SX2: PPSA99230-38, PPSA99251-60, PPSA99299); the drive is never asked anything here (the art comes from the disc's mount, which the
 * disc service reads anyway, or from the disc's copy); the system's disc tile is hidden only while a PS3 disc is in (PS5SX2 hides it only
 * while a PS2 disc is in, and puts it back only when it stops). So the rule that the drive is PS5SX2's while its helper runs stands, and
 * the tile is made all the same.
 *
 * Copyright (C) 2026 swordpdf; the picture code comes from PS5SX2's disc tiles (tile.c, after the 5S2CD fork's discwatch).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DISC_TILE_H
#define PS5SX3_DISC_TILE_H

#include <stddef.h>
#include <stdint.h>

#define DT_NSLOTS 4
/* The tiles' title IDs: PS5SX3 is PPSA99303; PS5SX2 uses PPSA99203, PPSA99230-38, PPSA99251-60 and PPSA99299. */
#define DT_ID_0 "PPSA99331"
#define DT_ID_1 "PPSA99332"
#define DT_ID_2 "PPSA99333"
#define DT_ID_3 "PPSA99334"
#define DT_MARKER "ps5sx3-disc-tile.txt" /* in a tile's folder: what it is for */

/* 1 when `tid` (9 characters at least) is one of the tiles' title IDs. */
int dt_is_tile_id(const char *tid);

/* What the disc service says of the disc (disc_service_published), as the tile code needs it. */
typedef struct dt_disc {
    int state;            /* disc_state_kind; DS_NONE (0): no PS3 disc */
    char id[32];          /* TITLE_ID */
    char title[256];
    char folder[256];     /* the game's folder name in its games folder */
    char launch[300];     /* ready: what to start ("<folder>", "<folder>.iso", "@disc") */
    char error[32];       /* error: why (disc_state.h) */
    char detail[300];
    int percent;          /* copying, decrypting */
    int64_t since;        /* when the disc went in (unix time; 0: not known) */
    uint64_t ps3_seen_ms; /* version 21: when the disc service first saw a PS3 disc (its now_ms clock; 0: none), before it names it */
    char games_dir[600];  /* its games folder, no '/' at the end */
    char mount[400];      /* the disc's mount ("" when it has none: a USB drive's disc) */
    int kind;             /* version 22: what the disc service knows of the disc's kind (disc_service.h DK_*: 0 nothing, 1 PS3, 2 PS1/PS2,
                           * 3 PS4/PS5, 4 another) */
    uint64_t kind_ms;     /* ... since (its now_ms clock) */
} dt_disc;

/* Where things are (the console's; the host test gives its own folders). */
typedef struct dt_config {
    const char *homebrew;     /* "/data/homebrew": where the tile folders go (ShadowMount+'s scan path) */
    const char *title_dir;    /* PS5SX3 itself: "/data/homebrew/PPSA99303", or where the console has it (version 31: helper_title_dir) */
    const char *root;         /* PS5SX3's root (the helper's) */
    const char *request_file; /* logs/disc-launch.txt */
    const char *work;         /* <root>/logs/disc-tiles: the backup, the ring's next slot, ShadowMount+'s old quiet_mode */
    const char *app_db;       /* "/system_data/priv/mms/app.db" */
    const char *whitelist;    /* "/data/whitelist.txt" */
    const char *user_app;     /* "/user/app" */
    const char *user_appmeta; /* "/user/appmeta" */
    const char *smp_config;   /* "/data/shadowmount/config.ini" */
    const char *sandbox;      /* "/mnt/sandbox" (NULL: that): the apps' sandboxes, <ID>_NNN */
    const char *stage;        /* version 20: "/data/ps5sx3-disc-tile-stage" (NULL: no staging): the next tile made beforehand */
    /* ShadowMount+'s API: the HTTP code (0 or less: no answer) and the reply's body. NULL: 127.0.0.1:10101. */
    int (*smp)(const char *method, const char *route, const char *body, char *reply, size_t reply_size);
    /* The running big app's title ID into out (1), 0 when none (NULL: plat_big_app). */
    int (*big_app)(char out[32]);
    int (*flag)(const char *name); /* NULL: helper_flag */
    uint64_t (*now_ms)(void);       /* NULL: plat_now_ms */
    /* Version 22 (the guard, below): */
    void (*disc_now)(dt_disc *out); /* what the disc service says now (helper_main.c's fill_disc); NULL: the last dt_disc disc_tile_poll got */
    uint64_t (*disc_mount)(char *path, size_t max); /* the disc's mount: 0 none, else an id that changes with each mount (NULL: the
                                                     * console's: mnt_disc's st_dev against its folder's, no drive command) */
    const char *mnt_disc;           /* NULL: "/mnt/disc" */
    void (*wake_disc)(void);        /* the disc service's thread woken (a PS3 disc's files seen on the mount); NULL: none */
} dt_config;

/* One look (every 500 ms from the helper's tile thread; a tile is made inside this call: a few seconds). */
void disc_tile_poll(const dt_config *c, const dt_disc *d);
/* The helper leaves: the tile stays for the next helper (its marker); nothing is undone. Logs what is left. */
void disc_tile_end(const dt_config *c);
/* For the tests: forget everything (a helper started again). */
void disc_tile_reset(void);

/* ---- Version 22: the system tile guard ----
 * The goal (the owner, 2026-10-26): the system's "Unsupported Disc" tile never shows for a PS3 disc. What the consoles showed (85 TB17
 * insertions, a klogsrv capture of 3 insertions with helper 21): the shell keeps one row per user for NPXS40144 (and its cousins
 * NPXS40148/49/50) in tbl_iconinfo_<user> and UPDATES it: at some point while NO disc is in it sets visible=1 again (re-arms it; far more
 * often after more than 120 s without a disc), and at an insertion it only sets discStatus=1. A row resting visible=1 therefore shows the
 * tile at OnDiscInserted, before any disc look of ours (the capture: the home UI built the tile, then helper 21 hid it 219 ms after its
 * first sight). No trigger, no schema change, nothing in the shell (the owner's rules): the helper keeps the rows hidden itself.
 *   - PRE-HIDE: while no disc is in (and while a disc in is not yet known to be someone else's), NPXS40144 (the tile the consoles' logs
 *     name) of every user's table is kept at visible=0 whatever its discStatus: read on every change of app.db (appdb_watch.h: kqueue on
 *     app.db and its journals) and at least once a second, and hidden again within one look of the shell re-arming it (each re-arm logged,
 *     with the time since the last disc went out: the model's proof). A PS3 disc then finds its row hidden: nothing is ever drawn. Flag
 *     disctile_noprehide: only while a PS3 disc is known (helper 21's way, faster).
 *   - A PS3 disc (its files on the mount: PS3_GAME/PARAM.SFO or PS3_DISC.SFB; the disc service's profile or name): NPXS40144 kept hidden
 *     the same way (any discStatus), its cousins NPXS40148/49/50 as helper 21 did (discStatus=1 only: no log says what they show).
 *     A table without a discStatus column (firmware 2.50): helper 21's hide by the IDs while a PS3 disc is in, no pre-hide, no restore.
 *   - RESTORE: a disc that is not ours (a PS1/PS2 disc while PS5SX2's helper does not run, a video or data disc) gets the system's tile as
 *     the system means it: NPXS40144 with discStatus=1 and visible=0 set visible=1 (the pre-hide undone; 3 writes an insertion at most),
 *     and no pre-hide until that disc is out. A PS4/PS5 disc (its own tile) and a PS1/PS2 disc while PS5SX2's helper runs (it hides PS2
 *     discs' rows itself): left as the shell has them. Flag disctile_norestore: left alone.
 *   - The helper leaving leaves the rows as they are (visible=0 while no disc is in): the state PS5SX2's helper leaves for good; the
 *     shell re-arms them itself later. Nothing to undo.
 *   - One app.db connection for the tile thread (the guard's and the tile code's), its statements prepared once (made again when the
 *     schema changes), one busy handler with a deadline per use (a hide: 25 ms for the write; a read: 100 ms); its transactions never left
 *     open between looks; app.db's backup made at the helper's start, a few pages a look (sqlite3_backup_step), not in a hide.
 * Flags (<root>/flags/): disctile_noguard (helper 21's hides), disctile_noprehide, disctile_norestore, disctile_rowlog (every row change
 * logged), disctile_nodbcache (a connection per use), disctile_nolockpeek (no F_GETLK look at app.db's locks), noappdbwatch (the module's:
 * no kqueue; the rows read every 250 ms), helper_noquiet (no shutdown / rest gate); nodisctile and disctile_nohide stop it too. */
enum { DT_WAKE_TIMER = 0, DT_WAKE_PIPE = 1, DT_WAKE_DB = 2 };
/* Starts the guard (on the tile thread; disc_tile_turn calls it at its first turn): the app.db watch, the connection, the first look. */
int disc_tile_guard_start(const dt_config *c);
/* One look of the guard (fast: what changed, the rows read only when something may have, a write at once when one is needed). `why`:
 * DT_WAKE_* bits; `wake_ms`: when the thread woke. */
void disc_tile_guard_tick(const dt_config *c, unsigned why, uint64_t wake_ms);
/* When the guard wants its next look (UINT64_MAX: none). */
uint64_t disc_tile_guard_due(void);
/* The rows read at the next look (the tile code's own hides come here; the tests' app.db seam). */
void disc_tile_guard_poke(void);
void disc_tile_guard_end(void);
/* A long job of the tile thread (a copy, ShadowMount+'s answer, a picture) lets the guard look meanwhile; nothing on another thread. */
void dt_guard_yield(void);
/* TB18.1: when the guard's look at the PS5's disc mount (every 100 ms, and at each change of app.db) found a PS3 disc's files
 * (PS3_GAME/PARAM.SFO or PS3_DISC.SFB) on the mount there now (now_ms: plat_now_ms on the console); 0 while nothing is mounted or the
 * mount holds no PS3 game's files. Written on the tile thread, read by keep_front.c (helper_main.c passes it): the disc service's own sight
 * (g_disc_ps3_seen_ms) comes only from a PS3 drive profile (0xFF70/0xFF71) or, while PS5SX2's helper runs, from the mount every 2 s, so a
 * burned PS3 disc (BD-R/BD-RE: a plain profile) or one in an external drive (BD-ROM) never had one: keep_front.c never watched it. */
extern volatile uint64_t g_disc_ps3_mount_ms;

/* The tile thread's turn (helper_main.c, and the hide timing test): the guard's look, then disc_tile_poll every 250 ms (and at once,
 * 50 ms apart at most, when the disc service woke the thread). Returns how long to wait (250 ms at most) until the next turn. */
typedef struct dt_turn {
    int started;
    uint64_t next_slow, last_slow, late_said;
    dt_disc d;
} dt_turn;
unsigned disc_tile_turn(const dt_config *c, dt_turn *t, unsigned why, uint64_t wake_ms);

/* The disc's pictures (disc_tile_art.c): icon0.png (512x512) and pic0.dds (3840x2160 BC7, as the PS5's own sce_sys) from ICON0.PNG and
 * PIC1.PNG files (either may be NULL or unreadable). Returns a bit mask: 1 icon0.png written, 2 pic0.dds written; `used` says from what. */
int dt_make_art(const char *icon0_png, const char *pic1_png, const char *icon_out, const char *pic_out, char *used, size_t used_size);
/* A file that is a PNG this code reads (its signature and stb_image's look at its header). */
int dt_png_ok(const char *path);
/* Version 20: a plain dark pic0.dds (3840x2160 BC7), the staged tile's placeholder. 0 on success. */
int dt_write_plain_pic(const char *path);
/* Version 21: the staging thread is at work (the tests wait for it). */
int disc_tile_stage_busy(void);

/* For the tests: the strings the module writes. */
int dt_param_json(const char *in, const char *tid, int slot, const char *title, char *out, size_t max);

#endif
