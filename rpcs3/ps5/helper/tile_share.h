/* PS5SX3 Helper, version 23: what disc_tile.c lends the game tiles (game_tile.c). Small wrappers around the disc tile's own code (the end of
 * disc_tile.c), so that both kinds of tile use one copy of it: the home screen's database, ShadowMount+, the whitelist, the copies.
 *
 * Threads: the functions that take the database or the disc tile's state (marked "tile thread") are called only from the tile thread, with
 * the same dt_config the tile thread hands disc_tile_poll (SQLite is built THREADSAFE=0; the disc tile's static C is set to it). The ones
 * marked "worker-safe" touch neither and may run on the game tiles' worker thread.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_TILE_SHARE_H
#define PS5SX3_TILE_SHARE_H

#include "disc_tile.h"

#include <stddef.h>

/* tile thread: the rows of a title in the users' tables (>= 0), -1 when the database is busy or cannot be read */
int dts_rows(const dt_config *c, const char *tid);
/* tile thread: our tile's rows hidden (0) or shown (1); the rows changed (a read-only look first: no write when nothing changes) */
int dts_visible(const dt_config *c, const char *tid, int vis);
/* tile thread: the leftover rows of a removed tile deleted (purge_title_rows); -2 when skipped because a concept row of the tile's concepts
 * names a title that is not one of our tiles (a real game's), -1 when the database could not be read */
int dts_purge_checked(const dt_config *c, const char *tid);
/* tile thread: platform = 2 (the PS3 label) on these titles' rows: a read-only look first, then one BEGIN IMMEDIATE and the change counters;
 * no triggers, nothing else changed. The rows changed, -1 on failure. */
int dts_label_ps3(const dt_config *c, const char *const *tids, int n);
/* worker-safe: dt_param_json for a game tile (content ID "UP9000-<ID>_00-PS5SX3GAMETILEkk", kk = ring + 1) */
int dts_param_json(const char *in, const char *tid, int ring, const char *title, char *out, size_t max);
/* worker-safe: PS5SX3's param.json as built, for a title folder without one */
const char *dts_param_fallback(void);
/* worker-safe: a file the tile runs, copied, read back and compared, every execute bit set (put_exec_file); 0 on success. Stops on
 * g_helper_stop and g_stage_cancel (the disc tile goes first). */
int dts_put_exec(const char *from, const char *to);
/* worker-safe: a tile folder removed without following a link; refused unless `dir` is <homebrew>/<a game tile's ID> */
void dts_rm_tree(const dt_config *c, const char *dir);
/* tile thread: an app sandbox of the title (<sandbox>/<ID>_NNN) is there */
int dts_sandbox(const dt_config *c, const char *tid);
/* tile thread: the ID in /data/whitelist.txt (one line appended; PS5SX2's helper's jailbreak watcher reads it) */
void dts_whitelist_add(const dt_config *c, const char *tid);
/* tile thread: ShadowMount+'s quiet_mode=1 (once a run, shared with the disc tile) */
void dts_smp_quiet(const dt_config *c);
/* worker-safe: ShadowMount+'s API (c->smp, else 127.0.0.1:10101): the HTTP code (0 or less: no answer) and the reply's body */
int dts_smp(const dt_config *c, const char *method, const char *route, const char *body, char *reply, size_t n);
/* tile thread: "<size> <mtime>" of PS5SX3's eboot.bin (1), 0 when it is not there */
int dts_eboot_sig(const dt_config *c, char *out, size_t max);
/* tile thread: what the disc tile is doing: 1 a press pending or a disc's tile still to be made, 2 a disc tile registering or being
 * removed, 4 its staging thread running (0: nothing) */
int disc_tile_busy(void);
/* worker-safe: the disc tile is stopping its staging for a tile it makes now (g_stage_cancel): a game tile's copy stops too, tried again */
int dts_stage_cancelled(void);

#endif
