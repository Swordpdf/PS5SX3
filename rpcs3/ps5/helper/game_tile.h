/* PS5SX3 Helper, version 23: game tiles. "Add to Home Screen" on PS5SX3's shelf (a game's Triangle menu) gets that game a lasting tile on
 * the PS5's home screen, with the game's art and the PS3 label; pressing it starts PS5SX3 straight into the game.
 *
 * How (the design: "PS5SX3 game tiles: final design and interface contract (helper 23)"):
 *   - The shelf writes one request file per press into /data/ps5sx3-game-tiles/requests/ (r-<wall ms>-<pid>-<seq>.txt, written as a dot
 *     name and renamed in). The helper takes one a second at most, checks everything in it (the data is untrusted), records the intent in
 *     its ledger (slots/<ID>.txt, written before any folder work) and answers in state.txt (tile and req lines, TAB-separated), which the
 *     shelf reads.
 *   - A worker thread builds /data/homebrew/PPSA993nn (nn = 41..88, a ring of 48 IDs, 16 tiles at most): PS5SX3's eboot.bin and sce_module
 *     copied with every execute bit, its other files hard-linked (each linked to a new name and renamed in: an existing file of the tile is
 *     never opened for writing, so PS5SX3's own files cannot be truncated through a link), rpcs3-root.txt, the marker ps5sx3-game-tile.txt
 *     (what the tile is for: the title in the tile reads it at its start and boots that game), and sce_sys (param.json with the game's name
 *     and the tile's IDs, icon0.png and pic0.dds from the game's art) made beside as sce_sys.new and renamed in last.
 *   - ShadowMount+ is asked to scan only while no app runs (it answers 409 "game_active" then, and PS5SX3's shelf is an app): the tile
 *     appears once PS5SX3 is closed. Then the PS3 label (platform 2), looked at again after each play.
 *   - Pressing the tile does not involve the helper: the title owns the start (its marker), also at the first press after a reboot.
 *   - Removing: the rows hidden at once, the folder removed (after its own PS5SX3 closed and its sandbox went), ShadowMount+'s uninstall
 *     once no app has run for 6 s, then the rows the shell leaves deleted: no ghost rows.
 *   - Upkeep while the console is idle: a tile the home screen lost is registered again, a damaged folder made again, the eboot.bin copy
 *     refreshed after a PS5SX3 update, rpcs3-root.txt kept current, a tile whose game is gone (30 min on a connected volume) removed.
 *   - A helper started again takes the tiles over from their ledgers and markers (no database writes, no ShadowMount+ calls at that moment).
 *   - Nothing at all while the console shuts down or goes to rest (sys_quiet.h).
 *   - The disc tile goes first: builds wait while a disc's tile is being made or the staging runs, ShadowMount+ calls while a press is
 *     pending; the game tiles' ShadowMount+ calls are on the worker thread, never on the tile thread.
 *   - TB18.1 (README.md "TB18.1: game tiles"): two workers (files; ShadowMount+); the next tile's folder made beforehand while tiles are
 *     in use and no app runs (<gtdir>/stage/next), so a tile is made in a second or two and ShadowMount+ takes it without its 10 s wait;
 *     a removed tile that is gone (folder, /user/app, rows) needs no uninstall; the shelf offers Add while the helper finishes a removal.
 *
 * Flags (<root>/flags/, the four forms helper_flag takes): nogametile, gametile_removeall, gametile_noplatform (or disctile_noplatform),
 * gametile_nopurge (or disctile_nopurge), gametile_nohide, gametile_norefresh, gametile_keepmissing, gametile_notify, gametile_noquiet,
 * gametile_shared (experimental: eboot.bin and sce_module hard-linked to one copy per PS5SX3 version), gametile_nostage (TB18.1: no folder
 * made beforehand).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_GAME_TILE_H
#define PS5SX3_GAME_TILE_H

#include "disc_tile.h"
#include "game_tile_ids.h"

#include <stdint.h>

#define GT_DIR "/data/ps5sx3-game-tiles"
#define GT_MARKER "ps5sx3-game-tile.txt" /* in a game tile's folder: what it is for (the title reads it) */

typedef struct gt_config {
    const char *dir;                      /* "/data/ps5sx3-game-tiles" */
    int max_tiles;                        /* 16 */
    uint64_t (*free_bytes)(const char *); /* NULL: plat_free_bytes */
    int (*quiet)(void);                   /* NULL: sys_quiet */
    int64_t (*wall_ms)(void);             /* TB18.1: the wall clock in ms, against which a sce_sys's age is told (NULL: the real one) */
} gt_config;

void game_tile_config_init(gt_config *g);
/* One look, from the tile thread every 250 ms (self-paced): requests, the tiles' steps, upkeep, state.txt. */
void game_tile_poll(const dt_config *c, const gt_config *g);
/* The helper leaves: the worker is told to stop (waited for); the tiles stay for the next helper. */
void game_tile_end(const dt_config *c, const gt_config *g);
/* For the tests: the worker stopped, everything forgotten (a helper started again). */
void game_tile_reset(void);
/* For the tests: the worker has a job. */
int game_tile_worker_busy(void);

/* For the tests: a path in its canonical form (§3.0: "@root/..." under the root, else an absolute path under /data or a drive); 1 when it
 * is eligible. /data and /mnt are g_helper_data_dir and g_helper_mnt_dir (NULL: those); <homebrew>/PPSA993* and `gtdir` are left out (no
 * tiles of tiles). */
int gt_canon(const char *in, const char *root, const char *homebrew, const char *gt_dir, char *out, size_t max);
/* "@root..." expanded with `root` (else the path as it is), checked again; 1 when it is a valid absolute path. */
int gt_expand(const char *canon, const char *root, char *out, size_t max);

#endif
