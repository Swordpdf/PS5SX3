/* PS5SX3 Helper, version 27: /data in the sandbox of a tile's PS5SX3 (see tile_data.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "tile_data.h"

#include "game_tile_ids.h"
#include "helper.h"
#include "helper_platform.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TD_SANDBOX "/mnt/sandbox"
#define TD_DATA_SOURCE "/user/data" /* the console's /data, as a payload outside every sandbox sees it (PS5SX2's helper-host mount.c) */

int td_is_tile(const char *tid) {
    if (!tid || strlen(tid) < 9) return 0;
    if (gt_is_tile_id(tid)) return 1;
    return !strncmp(tid, "PPSA9933", 8) && tid[8] >= '1' && tid[8] <= '4'; /* the disc tiles (disc_tile.c k_ids) */
}

/* ------------------------------------------------------------------ */
/* The console's calls                                                 */
/* ------------------------------------------------------------------ */
#if !defined(__linux__)
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/uio.h>

#include "sys_calls.h"

static int sys_find_slot(const char *tid, char *out, size_t max) {
    DIR *d = opendir(TD_SANDBOX);
    if (!d) return 0;
    const size_t n = strlen(tid);
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) {
        const char *s = e->d_name;
        if (strncmp(s, tid, n) != 0 || s[n] != '_' || !s[n + 1]) continue;
        int digits = 1;
        for (const char *p = s + n + 1; *p; p++) digits &= *p >= '0' && *p <= '9';
        if (!digits) continue;
        snprintf(out, max, "%s/%s", TD_SANDBOX, s);
        found = 1;
    }
    closedir(d);
    return found;
}

static int sys_is_mount(const char *path) {
    struct statfs sf;
    if (statfs(path, &sf) != 0) return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
    return strcmp(sf.f_mntonname, path) == 0;
}

static int sys_mount_data(const char *path, int *made_dir) {
    *made_dir = 0;
    if (mkdir(path, 0777) == 0) *made_dir = 1;
    else if (errno != EEXIST) return errno;
    struct iovec iov[] = {
        {(void *)"fstype", sizeof("fstype")}, {(void *)"nullfs", sizeof("nullfs")},
        {(void *)"from", sizeof("from")},     {(void *)TD_DATA_SOURCE, sizeof(TD_DATA_SOURCE)},
        {(void *)"fspath", sizeof("fspath")}, {(void *)path, strlen(path) + 1},
    };
    if (nmount(iov, sizeof(iov) / sizeof(iov[0]), 0) != 0) {
        const int err = errno;
        if (*made_dir) rmdir(path);
        *made_dir = 0;
        return err;
    }
    return 0;
}

static int sys_unmount(const char *path, int force) { return unmount(path, force ? MNT_FORCE : 0) == 0 ? 0 : errno; }
#else
/* A host build (the tests): no console to ask; nothing is done unless the test gives its own calls (tile_data_configure). */
static int sys_find_slot(const char *tid, char *out, size_t max) {
    (void)tid;
    (void)out;
    (void)max;
    return 0;
}
static int sys_is_mount(const char *path) {
    (void)path;
    return -1;
}
static int sys_mount_data(const char *path, int *made_dir) {
    (void)path;
    *made_dir = 0;
    return ENOSYS;
}
static int sys_unmount(const char *path, int force) {
    (void)path;
    (void)force;
    return ENOSYS;
}
#endif

static int sys_remove_dir(const char *path) { return rmdir(path) == 0 ? 0 : errno; }

/* ------------------------------------------------------------------ */
/* The looks                                                           */
/* ------------------------------------------------------------------ */
typedef struct td_owned {
    int used;
    char tid[16];
    char path[300];     /* <sandbox>/<ID>_NNN/data */
    int made_dir;       /* this helper made the folder */
    int gone_looks;     /* looks in a row its title was not the running big app */
    uint64_t gone_ms;   /* when it was first taken as closed (0: runs) */
    int tries;          /* unmounts tried */
    int last_err;
} td_owned;

static struct {
    td_config c;
    char run[16];        /* the tile of ours that is the running big app ("": none) */
    uint64_t run_ms;     /* since */
    uint64_t slot_ms;    /* its sandbox first seen (0: not yet) */
    char slot[300];
    int decided;         /* this run: mounted, someone else's /data there, off, or given up */
    uint64_t next_try;
    int tries;
    int last_err;
    int said_noslot;
    td_owned own[TD_MAX_OWNED];
} T;

void tile_data_configure(const td_config *cfg) {
    memset(&T, 0, sizeof(T));
    if (cfg) T.c = *cfg;
    if (!T.c.big_app) T.c.big_app = plat_big_app;
    if (!T.c.find_slot) T.c.find_slot = sys_find_slot;
    if (!T.c.is_mount) T.c.is_mount = sys_is_mount;
    if (!T.c.mount_data) T.c.mount_data = sys_mount_data;
    if (!T.c.unmount) T.c.unmount = sys_unmount;
    if (!T.c.remove_dir) T.c.remove_dir = sys_remove_dir;
    if (!T.c.now_ms) T.c.now_ms = plat_now_ms;
    if (!T.c.flag) T.c.flag = helper_flag;
}

int tile_data_owned(void) {
    int n = 0;
    for (int i = 0; i < TD_MAX_OWNED; i++) n += T.own[i].used;
    return n;
}

static double secs(uint64_t a, uint64_t b) { return b > a ? (double)(b - a) / 1000.0 : 0.0; }

/* A mount of ours whose title no longer runs: taken off (MNT_FORCE after TD_FORCE_MS), its folder too when ours; 1 when it is done with. */
static int take_off(td_owned *o, uint64_t now, const char *why) {
    if (!o->gone_ms) o->gone_ms = now ? now : 1;
    const int force = now - o->gone_ms >= TD_FORCE_MS;
    const int err = T.c.unmount(o->path, force);
    o->tries++;
    if (err == 0 || T.c.is_mount(o->path) == 0) {
        const int rd = o->made_dir ? T.c.remove_dir(o->path) : 0;
        if (err == 0)
            hlog("tile data: %s: /data taken off %s (%s, %.1f s after it closed, %d try(ies)%s)%s", o->tid, o->path, why, secs(o->gone_ms, now), o->tries,
                 force ? ", MNT_FORCE" : "", !o->made_dir ? "" : rd == 0 ? "; its folder removed" : "; its folder could not be removed");
        else
            hlog("tile data: %s: /data on %s is not there any more (%s; the unmount said errno %d): nothing to take off", o->tid, o->path, why, err);
        memset(o, 0, sizeof(*o));
        return 1;
    }
    if (err != o->last_err || o->tries == 1)
        hlog("tile data: %s: /data on %s does not come off yet (errno %d%s): tried again", o->tid, o->path, err, force ? ", MNT_FORCE" : "");
    o->last_err = err;
    if (now - o->gone_ms >= TD_GIVEUP_MS) {
        hlog("tile data: %s: /data on %s still does not come off %u s after the title closed (errno %d): given up (its sandbox may stay behind "
             "until the console restarts)", o->tid, o->path, TD_GIVEUP_MS / 1000, err);
        memset(o, 0, sizeof(*o));
        return 1;
    }
    return 0;
}

void tile_data_tick(void) {
    const uint64_t now = T.c.now_ms();
    char big[32];
    if (!T.c.big_app(big)) big[0] = 0;
    big[sizeof(big) - 1] = 0;
    const int ours = td_is_tile(big);

    /* the mounts of ours whose title closed: off at once (before the shell takes its sandbox away) */
    for (int i = 0; i < TD_MAX_OWNED; i++) {
        td_owned *o = &T.own[i];
        if (!o->used) continue;
        if (!strncmp(big, o->tid, 9)) {
            o->gone_looks = 0;
            o->gone_ms = 0;
            o->tries = 0;
            continue;
        }
        if (++o->gone_looks < TD_GONE_LOOKS) continue;
        take_off(o, now, big[0] ? "another app runs" : "the title closed");
    }

    /* the running tile of ours */
    if (!ours) {
        T.run[0] = 0;
        return;
    }
    if (strncmp(T.run, big, 9) != 0) {
        memset(T.run, 0, sizeof(T.run));
        memcpy(T.run, big, 9);
        T.run_ms = now;
        T.slot_ms = 0;
        T.slot[0] = 0;
        T.decided = 0;
        T.tries = 0;
        T.next_try = 0;
        T.last_err = 0;
        T.said_noslot = 0;
        if (T.c.flag("notiledata")) {
            T.decided = 1;
            hlog("tile data: %s runs: flags/notiledata: its /data is left to others (ShadowMount+, PS5SX2's helper)", T.run);
        }
    }
    if (T.decided) return;
    if (!T.slot_ms) {
        if (!T.c.find_slot(T.run, T.slot, sizeof(T.slot))) {
            if (!T.said_noslot && now - T.run_ms >= TD_TRY_MS) {
                T.said_noslot = 1;
                hlog("tile data: %s runs, but no sandbox of it is seen under " TD_SANDBOX " after %u s: no /data given", T.run, TD_TRY_MS / 1000);
            }
            return;
        }
        T.slot_ms = now ? now : 1;
    }
    char path[300];
    snprintf(path, sizeof(path), "%s/data", T.slot);
    const int there = T.c.is_mount(path);
    if (there == 1) {
        T.decided = 1;
        for (int i = 0; i < TD_MAX_OWNED; i++)
            if (T.own[i].used && !strcmp(T.own[i].path, path)) { /* (back within TD_GONE_LOOKS looks: the mount of its last run, kept) */
                hlog("tile data: %s runs again: the /data this helper mounted on %s for its last run is still there: kept", T.run, path);
                return;
            }
        hlog("tile data: %s runs and %s is a mount already (ShadowMount+'s or PS5SX2's helper's /data, %.1f s after it was seen): left alone", T.run,
             path, secs(T.run_ms, now));
        return;
    }
    if (now - T.slot_ms < TD_GRACE_MS || now < T.next_try) return;
    if (there < 0) {
        T.decided = 1;
        hlog("tile data: %s runs: whether %s is a mount cannot be read: no /data given", T.run, path);
        return;
    }
    int slot = -1;
    for (int i = 0; i < TD_MAX_OWNED && slot < 0; i++)
        if (!T.own[i].used) slot = i;
    if (slot < 0) {
        T.decided = 1;
        hlog("tile data: %s runs without /data, but %d mounts of earlier runs still do not come off: no more made", T.run, TD_MAX_OWNED);
        return;
    }
    int made = 0;
    const int err = T.c.mount_data(path, &made);
    T.tries++;
    if (err == 0) {
        td_owned *o = &T.own[slot];
        memset(o, 0, sizeof(*o));
        o->used = 1;
        snprintf(o->tid, sizeof(o->tid), "%s", T.run);
        snprintf(o->path, sizeof(o->path), "%s", path);
        o->made_dir = made;
        T.decided = 1;
        hlog("tile data: %s runs without /data (%.1f s after it started, %.1f s after its sandbox was seen): " TD_DATA_SOURCE " mounted on %s%s; "
             "taken off when it closes", T.run, secs(T.run_ms, now), secs(T.slot_ms, now), path, made ? " (its folder made)" : "");
        return;
    }
    if (err != T.last_err) hlog("tile data: %s: " TD_DATA_SOURCE " could not be mounted on %s (errno %d): tried again", T.run, path, err);
    T.last_err = err;
    T.next_try = now + TD_RETRY_MS;
    if (now - T.run_ms >= TD_TRY_MS) {
        T.decided = 1;
        hlog("tile data: %s: no /data for it after %d try(ies) (errno %d): its PS5SX3 closes with \"/data is not visible\"", T.run, T.tries, err);
    }
}

void tile_data_end(void) {
    char big[32];
    if (!T.c.big_app(big)) big[0] = 0;
    for (int i = 0; i < TD_MAX_OWNED; i++) {
        td_owned *o = &T.own[i];
        if (!o->used) continue;
        if (!strncmp(big, o->tid, 9)) {
            hlog("tile data: the helper leaves while %s runs: its /data on %s stays (a mount that stays can keep its sandbox from being removed)",
                 o->tid, o->path);
            memset(o, 0, sizeof(*o));
            continue;
        }
        for (int k = 0; k < 20 && o->used; k++) {
            if (take_off(o, T.c.now_ms(), "the helper leaves")) break;
            if (k + 1 < 20) usleep(100 * 1000);
        }
        if (o->used) {
            hlog("tile data: the helper leaves; /data on %s did not come off", o->path);
            memset(o, 0, sizeof(*o));
        }
    }
}

static void *td_thread(void *arg) {
    (void)arg;
    while (!g_helper_stop) {
        tile_data_tick();
        usleep(TD_TICK_MS * 1000u);
    }
    tile_data_end();
    return NULL;
}

void tile_data_start(void) {
    tile_data_configure(NULL);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, td_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) hlog("tile data: its thread did not start (pthread_create %d): a tile's PS5SX3 gets no /data from this helper", rc);
    else pthread_detach(t);
}
