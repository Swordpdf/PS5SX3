/* PS5SX3 Helper: a PS3 disc put in does not take the player out of PS5SX3 (see keep_front.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "keep_front.h"

#include "helper.h"
#include "helper_platform.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* The console's calls                                                 */
/* ------------------------------------------------------------------ */
#if !defined(__linux__)
#include "helper_ps5.h"

/* The kernel's named event flags: what ShadowMount+ reads the app in front from, and what PS5SX2's disc helper reads the system's state
 * from (SceSystemStateMgrInfo: its kp.c, on consoles since 171f). Polled with every bit and no clear mode: nothing in it is changed. */
typedef intptr_t kf_evf_t;
int sceKernelOpenEventFlag(kf_evf_t *ef, const char *name);
int sceKernelPollEventFlag(kf_evf_t ef, uint64_t bit_pattern, unsigned int wait_mode, uint64_t *result_pattern);
#define KF_EVF_WAITMODE_OR 2u

static kf_evf_t g_focus_evf = -1;
static int g_focus_open, g_focus_said; /* said: 1 that it does not open, 2 that it is read */
static uint64_t g_focus_next_open;

static int sys_focus(uint32_t *app_id) {
    const uint64_t now = plat_now_ms();
    if (!g_focus_open) {
        if (now < g_focus_next_open) return 0;
        const int rc = sceKernelOpenEventFlag(&g_focus_evf, "SceShellCoreUtilAppFocus");
        if (rc != 0) {
            g_focus_next_open = now + 10000;
            if (!g_focus_said) {
                g_focus_said = 1;
                hlog("keep front: the app in front cannot be read (SceShellCoreUtilAppFocus does not open: 0x%08x; tried again every 10 s): until "
                     "it can, a PS3 disc put in may leave the player on the home screen", (unsigned)rc);
            }
            return 0;
        }
        g_focus_open = 1;
    }
    uint64_t pat = 0;
    if (sceKernelPollEventFlag(g_focus_evf, UINT64_MAX, KF_EVF_WAITMODE_OR, &pat) != 0) pat = 0; /* (no bit set: no app has the focus) */
    *app_id = (uint32_t)(pat & 0xffffffffu);
    if (g_focus_said != 2 && *app_id) {
        g_focus_said = 2;
        hlog("keep front: the app in front is read from SceShellCoreUtilAppFocus (app 0x%x now); a PS3 disc put in while PS5SX3 is in front "
             "keeps it there (flags/nokeepfront: not)", (unsigned)*app_id);
    }
    return 1;
}

static int sys_big_app_id(uint32_t *app_id) {
    *app_id = ps5_big_app_id();
    return *app_id != 0;
}

static int sys_app_title(uint32_t app_id, char out[32]) { return ps5_app_title(app_id, out); }
#else
/* A host build (the tests): no console to ask; nothing is done unless the test gives its own calls (keep_front_configure). */
static int sys_focus(uint32_t *app_id) {
    (void)app_id;
    return 0;
}
static int sys_big_app_id(uint32_t *app_id) {
    (void)app_id;
    return 0;
}
static int sys_app_title(uint32_t app_id, char out[32]) {
    (void)app_id;
    memset(out, 0, 32);
    return 0;
}
#endif

/* ------------------------------------------------------------------ */
/* The state                                                           */
/* ------------------------------------------------------------------ */
static kf_config C;
static struct {
    int ready;
    uint64_t start_ms;
    int focus_known;
    uint32_t focus;       /* the app ID in front at the last look */
    int front;            /* PS5SX3 is the app in front */
    uint32_t front_app;   /* its app ID when it last was */
    uint64_t left_ms;     /* when PS5SX3 last left the front (0: it is in front, or has not been since) */
    uint64_t checked_ms;  /* when `front` was last worked out */
    uint64_t handled;     /* the PS3 disc sight already handled */
    uint64_t src_a, src_b; /* TB18.1: the two sights at the last look (the disc service's, the mount's) */
    int ins;              /* TB18.1: an insertion is followed (either sight there) */
    struct {              /* a PS3 disc seen with PS5SX3 in front: the watch */
        int on, calls;
        uint64_t seen;    /* the sight */
        uint64_t until;   /* the watch ends */
        uint64_t away;    /* the front went elsewhere (0: PS5SX3 is in front) */
        uint64_t last_call, back_at;
        uint32_t app;     /* PS5SX3's app ID */
        char title[32];
    } w;
} S;

static double secs(uint64_t later, uint64_t earlier) { return (double)(int64_t)(later - earlier) / 1000.0; }

/* A title ID of a game or an app (four capital letters and five digits, "PPSA01234", "CUSA00001"), not one of the system's (NPXS...). */
static int app_title_id(const char *t) {
    if (strlen(t) != 9 || !strncmp(t, "NPXS", 4)) return 0;
    for (int i = 0; i < 9; i++)
        if (i < 4 ? !(t[i] >= 'A' && t[i] <= 'Z') : !(t[i] >= '0' && t[i] <= '9')) return 0;
    return 1;
}

/* PS5SX3 (or a tile's copy of it) is the running big app and has the focus. */
static int ps5sx3_in_front(uint32_t focus) {
    uint32_t big = 0;
    return focus && C.big_app_id(&big) && big == focus && C.ps5sx3_runs();
}

void keep_front_configure(const kf_config *cfg) {
    memset(&C, 0, sizeof(C));
    if (cfg) C = *cfg;
    if (!C.focus) C.focus = sys_focus;
    if (!C.big_app_id) C.big_app_id = sys_big_app_id;
    if (!C.app_title) C.app_title = sys_app_title;
    if (!C.ps5sx3_runs) C.ps5sx3_runs = plat_app_running;
    if (!C.launch) C.launch = plat_launch_title;
    if (!C.now_ms) C.now_ms = plat_now_ms;
    if (!C.flag) C.flag = helper_flag;
    memset(&S, 0, sizeof(S));
    S.start_ms = C.now_ms();
    S.ready = 1;
}

/* ------------------------------------------------------------------ */
/* A PS3 disc seen                                                     */
/* ------------------------------------------------------------------ */
static void arm(uint64_t seen, uint64_t away, uint32_t app) {
    memset(&S.w, 0, sizeof(S.w));
    S.w.on = 1;
    S.w.seen = seen;
    S.w.until = seen + KF_WINDOW_MS;
    S.w.away = away;
    S.w.app = app;
    if (!C.app_title(app, S.w.title)) snprintf(S.w.title, sizeof(S.w.title), "PS5SX3");
}

/* `src`: "" for the disc service's sight (TB18's lines as they were), else the mount's */
static void disc_seen(uint64_t seen, const char *src) {
    S.w.on = 0; /* (a new disc: a watch for the one before is over) */
    if (C.flag("nokeepfront")) {
        hlog("keep front: a PS3 disc seen%s; flags/nokeepfront: PS5SX3 is not kept in front", src);
        return;
    }
    if (seen < S.start_ms || seen - S.start_ms < KF_STARTUP_MS) {
        hlog("keep front: a PS3 disc seen%s %.1f s after the helper started (it was in the drive already): not watched", src,
             seen > S.start_ms ? secs(seen, S.start_ms) : 0.0);
        return;
    }
    if (!S.focus_known) {
        hlog("keep front: a PS3 disc seen%s; the app in front is not known: PS5SX3 is not kept in front", src);
        return;
    }
    if (!C.ps5sx3_runs()) {
        hlog("keep front: a PS3 disc seen%s; PS5SX3 is not running: nothing to keep in front", src);
        return;
    }
    uint32_t big = 0;
    C.big_app_id(&big);
    if (S.front) {
        arm(seen, 0, S.focus);
        hlog("keep front: a PS3 disc seen%s with %s (app 0x%x) in front: if the console takes the front within %u s, it is called back", src,
             S.w.title, (unsigned)S.w.app, KF_WINDOW_MS / 1000);
    } else if (S.left_ms && big && big == S.front_app && S.left_ms + KF_LOOKBACK_MS >= seen) {
        /* the console's takeover came before this helper's look at the drive (or right after it, before this look) */
        arm(seen, S.left_ms, big);
        hlog("keep front: a PS3 disc seen%s %.1f s %s %s (app 0x%x) left the front for app 0x%x: taken as the console's own takeover", src,
             S.left_ms >= seen ? secs(S.left_ms, seen) : secs(seen, S.left_ms), S.left_ms >= seen ? "before" : "after", S.w.title,
             (unsigned)big, (unsigned)S.focus);
    } else {
        char since[80] = "";
        if (S.left_ms && S.left_ms < seen) snprintf(since, sizeof(since), "; PS5SX3 left the front %.1f s before", secs(seen, S.left_ms));
        hlog("keep front: a PS3 disc seen%s while PS5SX3 is not in front (app 0x%x is%s): left as it is", src, (unsigned)S.focus, since);
    }
}

/* TB18.1: this look's new sight of a PS3 disc (0: none) from the two sources, `a` the disc service's (its drive's PS3 profile, or its
 * files on the mount while PS5SX2's helper runs) and `b` the mount's (the guard's look at /mnt/disc). The first of them starts an
 * insertion; the other one's first value while the insertion is followed (either there) is the same disc, not a new one, so the watch
 * and its calls go on. A source that had a value and has another one now (it was not 0 in between at a look) saw another disc. The
 * insertion ends when both are 0 (the disc service's disc out, the mount gone). */
static uint64_t new_sight(uint64_t a, uint64_t b, const char **src) {
    static const char *const k_mount = " (its files on the PS5's mount)";
    uint64_t seen = 0;
    if (!S.ins) {
        if (a && (!b || a <= b)) seen = a, *src = "";
        else if (b) seen = b, *src = k_mount;
    } else if (a && S.src_a && a != S.src_a) {
        seen = a, *src = "";
    } else if (b && S.src_b && b != S.src_b) {
        seen = b, *src = k_mount;
    }
    S.ins = a || b;
    S.src_a = a;
    S.src_b = b;
    return seen;
}

/* ------------------------------------------------------------------ */
/* The watch                                                           */
/* ------------------------------------------------------------------ */
static void call_back(uint64_t now) {
    S.w.calls++;
    S.w.last_call = now;
    S.w.back_at = 0;
    char why[300];
    const int before = S.w.away < S.w.seen;
    snprintf(why, sizeof(why), "keep front: the console took the front (app 0x%x) %.1f s %s the PS3 disc was seen; %s called back (call %d of %d at most)",
             (unsigned)S.focus, before ? secs(S.w.seen, S.w.away) : secs(S.w.away, S.w.seen), before ? "before" : "after", S.w.title, S.w.calls,
             KF_MAX_CALLS);
    C.launch(why);
    if (S.w.until < now + KF_FOLLOW_MS) S.w.until = now + KF_FOLLOW_MS;
}

static void watch(uint64_t now) {
    if (!S.focus_known) {
        hlog("keep front: the app in front cannot be read any more (%.1f s after the PS3 disc was seen): nothing more done", secs(now, S.w.seen));
        S.w.on = 0;
        return;
    }
    uint32_t big = 0;
    if (!C.ps5sx3_runs() || !C.big_app_id(&big) || big != S.w.app) {
        hlog("keep front: %s (app 0x%x) is not the running app any more (%.1f s after the PS3 disc was seen): nothing more done", S.w.title,
             (unsigned)S.w.app, secs(now, S.w.seen));
        S.w.on = 0;
        return;
    }
    if (S.front) {
        if (S.w.calls && !S.w.back_at) {
            S.w.back_at = now;
            hlog("keep front: %s is in front again %.1f s after the PS3 disc was seen (%.1f s after call %d)", S.w.title, secs(now, S.w.seen),
                 secs(now, S.w.last_call), S.w.calls);
        }
        S.w.away = 0;
    } else {
        if (!S.w.away) {
            S.w.away = now;
            if (S.w.back_at && (S.w.calls >= KF_MAX_CALLS || now - S.w.back_at > KF_FOLLOW_MS)) {
                hlog("keep front: app 0x%x took the front %.1f s after %s came back: taken as the player's: nothing more done", (unsigned)S.focus,
                     secs(now, S.w.back_at), S.w.title);
                S.w.on = 0;
                return;
            }
        }
        char t[32];
        memset(t, 0, sizeof(t));
        if (C.app_title(S.focus, t) && app_title_id(t)) {
            hlog("keep front: %s (app 0x%x) took the front %.1f s after the PS3 disc was seen: the player's: nothing more done", t, (unsigned)S.focus,
                 secs(now, S.w.seen));
            S.w.on = 0;
            return;
        }
        if (now - S.w.away >= KF_SETTLE_MS) {
            if (S.w.calls == 0) {
                call_back(now);
            } else if (S.w.calls < KF_MAX_CALLS) {
                if (S.w.back_at || now - S.w.last_call >= KF_RETRY_MS) call_back(now); /* (it came back and the console took it again; or it did not come) */
            } else if (!S.w.back_at && now - S.w.last_call >= KF_RETRY_MS) {
                hlog("keep front: %s did not come back in front after %d calls (%.1f s after the PS3 disc was seen): nothing more done", S.w.title,
                     S.w.calls, secs(now, S.w.seen));
                S.w.on = 0;
                return;
            }
        }
    }
    if (now >= S.w.until) {
        if (!S.w.calls && S.front)
            hlog("keep front: %s stayed in front for the %u s after the PS3 disc was seen: nothing done", S.w.title, KF_WINDOW_MS / 1000);
        else if (!S.w.calls)
            hlog("keep front: app 0x%x took the front %.1f s after the PS3 disc was seen, at the end of the %u s watched: left as it is",
                 (unsigned)S.focus, secs(S.w.away, S.w.seen), KF_WINDOW_MS / 1000);
        else if (!S.front)
            hlog("keep front: %s is not in front %.1f s after the PS3 disc was seen (%d call(s)): nothing more done", S.w.title, secs(now, S.w.seen),
                 S.w.calls);
        S.w.on = 0;
    }
}

/* ------------------------------------------------------------------ */
/* One look                                                            */
/* ------------------------------------------------------------------ */
void keep_front_tick(void) {
    if (!S.ready) keep_front_configure(NULL);
    const uint64_t now = C.now_ms();
    uint32_t f = 0;
    if (!C.focus(&f)) {
        S.focus_known = 0;
        S.front = 0;
    } else {
        const int changed = !S.focus_known || f != S.focus;
        if (changed && S.w.on)
            hlog("keep front: the app in front: 0x%x -> 0x%x, %.1f s after the PS3 disc was seen", (unsigned)S.focus, (unsigned)f, secs(now, S.w.seen));
        if (changed || S.w.on || now - S.checked_ms >= 2000) { /* (the running app is asked at a change, each look of a watch, else every 2 s) */
            const int was = S.front;
            S.front = ps5sx3_in_front(f);
            S.checked_ms = now;
            if (S.front) S.front_app = f;
            if (was && !S.front) S.left_ms = now;
        }
        if (S.front) S.left_ms = 0;
        S.focus = f;
        S.focus_known = 1;
    }
    const char *src = "";
    const uint64_t seen = new_sight(C.ps3_seen_ms ? *C.ps3_seen_ms : 0, C.ps3_mount_ms ? *C.ps3_mount_ms : 0, &src);
    if (seen && seen != S.handled) {
        S.handled = seen;
        disc_seen(seen, src);
    }
    if (S.w.on) watch(now);
}

/* ------------------------------------------------------------------ */
/* The thread                                                          */
/* ------------------------------------------------------------------ */
static void *kf_thread(void *arg) {
    (void)arg;
    while (!g_helper_stop) {
        keep_front_tick();
        usleep(KF_TICK_MS * 1000u);
    }
    return NULL;
}

void keep_front_start(volatile uint64_t *ps3_seen_ms, volatile uint64_t *ps3_mount_ms) {
    kf_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.ps3_seen_ms = ps3_seen_ms;
    cfg.ps3_mount_ms = ps3_mount_ms;
    keep_front_configure(&cfg);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10);
    pthread_t t;
    const int rc = pthread_create(&t, &attr, kf_thread, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) hlog("keep front: its thread did not start (pthread_create %d): a PS3 disc put in may leave the player on the home screen", rc);
    else pthread_detach(t);
}
