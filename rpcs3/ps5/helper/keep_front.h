/* PS5SX3 Helper: a PS3 disc put in does not take the player out of PS5SX3 (keep_front.c).
 *
 * What happens without it: when a disc the PS5 cannot play goes in (a PS3 or PS2 disc), the console's shell takes the front itself (the
 * home screen, where its "Unsupported Disc" tile is) a moment after the disc is mounted, whatever app was in front. PS5SX2 found it on a
 * console before it had any disc tile (vk-285-159: "the system shell takes the user to the home screen"; a bounce back must come after
 * the shell's takeover, or the takeover lands last). PS5SX3's helper brought PS5SX3 back to the front when the disc was ready (versions
 * 10-19: "bring PS5SX3 to the front (its shelf shows the disc)", sceLncUtilLaunchApp on the running PS5SX3, which answers 0x8094000c,
 * already running, and switches to it); version 20 (the disc tile) stopped that, so the player stayed on the home screen (the owner,
 * TB17.5: "can we also not allow the disc insert to take us out of the xmb").
 *
 * What it does: a thread of its own looks at the app in front ten times a second: the kernel event flag "SceShellCoreUtilAppFocus" (its
 * low 32 bits: the app ID that has the focus; 0x7 or 0x2007 the shell, the running big app's ID when it is in front), opened and polled
 * as ShadowMount+ does (read only: the flag is never cleared or set). When a PS3 disc is seen (disc_service.c's g_disc_ps3_seen_ms, set
 * at its first sight) while PS5SX3 (PPSA99303, or a disc tile's copy: plat_app_running) is the app in front, or within KF_LOOKBACK_MS of
 * PS5SX3 leaving the front, and the front goes to the shell within KF_WINDOW_MS of that sight, PS5SX3 is called back to the front
 * (plat_launch_title: sceLncUtilLaunchApp on the running PS5SX3) once the shell has held the front KF_SETTLE_MS; once more only if that
 * call did not take within KF_RETRY_MS, or the shell took the front again within KF_FOLLOW_MS of it. Never more than KF_MAX_CALLS for
 * one disc, never when another game or app (a title ID that is not a system one) took the front, never when PS5SX3 stopped being the
 * running app (the player closed it or started something), never for a disc that was in when the helper started (KF_STARTUP_MS), and
 * never for a disc put in while the player was already elsewhere (on the home screen with PS5SX3 behind it: the disc's tile is there).
 * Each step is logged with its time after the disc was seen ("keep front: ...").
 *
 * TB18.1: the sight of a PS3 disc has two sources, and the first of them counts for an insertion: the disc service's (its drive's PS3
 * profile 0xFF70/0xFF71, or its files on the mount while PS5SX2's helper runs) and the system tile guard's look at the PS5's disc mount
 * (disc_tile.c's g_disc_ps3_mount_ms: PS3_GAME/PARAM.SFO or PS3_DISC.SFB there, looked at every 100 ms). TB18 had only the first: a
 * burned PS3 disc (its drive answers BD-R 0x41 or BD-RE 0x43, a plain profile) or one in an external drive (BD-ROM 0x40) went to the
 * disc service's slow way (3 s settle, then its files) without ever setting g_disc_ps3_seen_ms, so nothing here ran for it (a TB18
 * report: "disc in: other", the guard's "a PS3 disc (its files on the mount)" a second later, the shell's row written, PS5SX3's shelf
 * running, and no "keep front:" line at all). The two sights of one insertion are one sight (one watch, its calls not counted anew when
 * the second comes); a new value of a source that already had one is a new disc (another mount, or the disc service's next disc).
 *
 * Off: flags/nokeepfront (looked at when a PS3 disc is seen). Without the focus flag (an older system that has no such flag, or it does
 * not open) nothing is done, and the log says so once.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_KEEP_FRONT_H
#define PS5SX3_KEEP_FRONT_H

#include <stdint.h>

#define KF_TICK_MS     100u  /* the thread's look at the app in front */
#define KF_WINDOW_MS   8000u /* after the first sight of a PS3 disc, the shell taking the front is looked for this long */
#define KF_LOOKBACK_MS 4000u /* PS5SX3 left the front this soon before the first sight: the shell's takeover came first */
#define KF_SETTLE_MS   400u  /* the shell holds the front this long before PS5SX3 is called back (its takeover has landed) */
#define KF_RETRY_MS    1500u /* a call that did not bring PS5SX3 back in this long is made once more */
#define KF_FOLLOW_MS   3000u /* the shell taking the front again this soon after PS5SX3 came back: once more */
#define KF_STARTUP_MS  8000u /* a PS3 disc seen this soon after the start was in the drive already (the helper was sent with it in) */
#define KF_MAX_CALLS   2

/* The calls keep_front.c makes, for the host test; a null member is the console's own (the focus flag, sceLncUtil*, plat_*, helper_flag).
 * On a host build the console's focus, app ID and title calls answer "not known", so nothing is done unless the test gives its own. */
typedef struct kf_config {
    int (*focus)(uint32_t *app_id);                  /* the app ID in front: 1, 0 when not known */
    int (*big_app_id)(uint32_t *app_id);             /* the running big app's app ID: 1, 0 when none or not known */
    int (*app_title)(uint32_t app_id, char out[32]); /* an app's title ID ("PPSA99303", "NPXS40140"): 1, 0 when not known */
    int (*ps5sx3_runs)(void);                        /* PS5SX3 (or a tile's copy of it) is the running big app (plat_app_running) */
    void (*launch)(const char *why);                 /* the running PS5SX3 called to the front (plat_launch_title) */
    uint64_t (*now_ms)(void);                        /* plat_now_ms */
    int (*flag)(const char *name);                   /* helper_flag */
    volatile uint64_t *ps3_seen_ms;                  /* when a PS3 disc was first seen (plat_now_ms), 0: none (g_disc_ps3_seen_ms) */
    volatile uint64_t *ps3_mount_ms;                 /* TB18.1: when the PS5's mount was seen with a PS3 disc's files, 0: none
                                                      * (g_disc_ps3_mount_ms); NULL: the disc service's sight alone */
} kf_config;

/* The console: the thread (KF_TICK_MS looks) on `ps3_seen_ms` and `ps3_mount_ms` (helper_main.c: &g_disc_ps3_seen_ms, &g_disc_ps3_mount_ms);
 * it ends with g_helper_stop. */
void keep_front_start(volatile uint64_t *ps3_seen_ms, volatile uint64_t *ps3_mount_ms);

/* The host test: the calls to use (copied; the module's state starts over), then one look per keep_front_tick(). */
void keep_front_configure(const kf_config *cfg);
void keep_front_tick(void);

#endif
