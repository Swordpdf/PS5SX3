/* PS5SX3 Helper, version 27: /data in the sandbox of a tile's PS5SX3 (tile_data.c).
 *
 * Why: a disc tile (PPSA99331-34) or a game tile (PPSA99341-88) is a copy of PS5SX3 in a folder of its own. Its rpcs3-root.txt names
 * PS5SX3's root (/data/homebrew/PPSA99303/rpcs3), and a game tile looks for PS5SX3's folder there too, so the tile's PS5SX3 needs /data in
 * its sandbox: it waits 10 s for it (ps5_paths.cpp wait_for_root), then says "RPCS3: /data is not visible to this title (see klog)" and
 * closes. PS5SX3 itself may not need /data (a root named in its own /app0/rpcs3-root.txt: /app0/rpcs3), so a disc that plays from PS5SX3's
 * shelf but not from its tile is this. /data came from someone else: PS5SX2's disc helper's /data mount thread (its normal variant: every
 * sandbox, never taken off), ShadowMount+ 1.7-beta5 and later (the titles it manages, while they run), or a ShellCore hook of another
 * helper. Nothing of PS5SX3's asked for it, and PS5SX2's jailbreak watcher (/data/whitelist.txt) only answers a title that writes its
 * request file (/download0/etahen_jailbreak), which PS5SX3 does not: the whitelist line alone gives no /data.
 * The case (2026-10-30, a TB19 console with PS5SX2 vk-285-180, whose app loads its no-data-mount helper 171k): helper 26 stopped that
 * helper at the first PS3 disc; every press of a tile after it (7, on three discs, Batman: Arkham Origins among them) closed 10-11 s later
 * and its start request was never taken, while the same disc played from PS5SX3's shelf.
 *
 * What it does: a thread of its own looks TD_TICK_MS apart at the running big app. When it is one of our tiles and its sandbox
 * (<sandbox>/<ID>_NNN) is there, and TD_GRACE_MS later <sandbox>/<ID>_NNN/data is still no mount point (ShadowMount+ or PS5SX2's helper
 * did not put /data there), /user/data (the console's /data) is mounted there (nullfs, as PS5SX2's helper and ShadowMount+ do). Taken off
 * again as soon as that title is not the running big app for TD_GONE_LOOKS looks in a row (a plain unmount, MNT_FORCE after TD_FORCE_MS;
 * its folder removed again when this helper made it; given up after TD_GIVEUP_MS): a mount left on a sandbox keeps it from being removed
 * (PS5SX2's testers: ShadowMount+ "busy" after its helper's mounts that were never taken off). Never a mount it did not make; never PS5SX3
 * itself (PPSA99303) or anything else. A tile that runs when the helper starts gets one when it has no /data.
 * Each step is logged ("tile data: ...").
 *
 * Off: flags/notiledata (looked at at each new run of a tile; mounts already made are still taken off).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_TILE_DATA_H
#define PS5SX3_TILE_DATA_H

#include <stddef.h>
#include <stdint.h>

#define TD_TICK_MS     100u   /* the thread's look at the running big app */
#define TD_GRACE_MS    1500u  /* a tile's sandbox seen this long without /data: ours is mounted (ShadowMount+ mounts as the title starts) */
#define TD_RETRY_MS    1000u  /* a mount that failed is tried again this far apart ... */
#define TD_TRY_MS      9000u  /* ... while the title waits for /data (10 s) */
#define TD_GONE_LOOKS  3      /* the title not the running big app this many looks in a row: it closed */
#define TD_FORCE_MS    2000u  /* the unmount with MNT_FORCE after this long */
#define TD_GIVEUP_MS   30000u /* an unmount that never went: given up (logged) */
#define TD_MAX_OWNED   4

/* The calls tile_data.c makes, for the host test; a null member is the console's own (helper_ps5.c, helper_flag, plat_*). */
typedef struct td_config {
    int (*big_app)(char out[32]);                       /* plat_big_app: the running big app's title ID, 1; 0 when none or not known */
    int (*find_slot)(const char *tid, char *out, size_t max); /* "<sandbox>/<tid>_NNN" of a sandbox that is there: 1; 0 none */
    int (*is_mount)(const char *path);                  /* 1: `path` is a mount point, 0: it is not (or not there), -1: not known */
    int (*mount_data)(const char *path, int *made_dir); /* /user/data mounted on `path` (made when missing: *made_dir 1): 0, else errno */
    int (*unmount)(const char *path, int force);        /* 0, else errno */
    int (*remove_dir)(const char *path);                /* rmdir: 0, else errno */
    uint64_t (*now_ms)(void);
    int (*flag)(const char *name);
} td_config;

/* 1 when `tid` is a title ID of a tile of ours (a disc tile PPSA99331-34 or a game tile PPSA99341-88). Never PPSA99303. */
int td_is_tile(const char *tid);

/* The console: the thread (TD_TICK_MS looks); it ends with g_helper_stop (mounts whose title no longer runs are taken off first). */
void tile_data_start(void);

/* The host test: the calls to use (copied; the module's state starts over), one look per tile_data_tick(), the end as the thread's. */
void tile_data_configure(const td_config *cfg);
void tile_data_tick(void);
void tile_data_end(void);
/* For the test: how many mounts this module holds now. */
int tile_data_owned(void);

#endif
