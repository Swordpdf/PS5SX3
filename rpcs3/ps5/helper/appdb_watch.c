/* PS5SX3 Helper, version 22: the app.db watch (see appdb_watch.h, and its DESCRIPTOR RULE before changing anything here).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "appdb_watch.h"
#include "helper.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(APPDB_WATCH_FAKE_KQ)
#define AW_HAVE_KQUEUE 1 /* (appdb_watch.h: the host tests' model of FreeBSD's) */
#elif defined(__FreeBSD__) || defined(__APPLE__)
#include <sys/event.h>
#include <time.h>
#define AW_HAVE_KQUEUE 1 /* the PS5 (prospero-clang defines __FreeBSD__) */
#else
#define AW_HAVE_KQUEUE 0 /* Linux: poll mode only (the host tests build both) */
#endif

#if defined(__APPLE__)
#define AW_MT_S(st) ((int64_t)(st).st_mtimespec.tv_sec)
#define AW_MT_NS(st) ((int64_t)(st).st_mtimespec.tv_nsec)
#else
#define AW_MT_S(st) ((int64_t)(st).st_mtim.tv_sec)
#define AW_MT_NS(st) ((int64_t)(st).st_mtim.tv_nsec)
#endif

#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

const char *g_appdb_watch_dir;
int g_appdb_watch_force_poll;

enum { AW_DB, AW_WAL, AW_JOURNAL, AW_SHM, AW_NFILES, AW_DIR = AW_NFILES };
#define AW_READ_BASE 100 /* a knote's udata: the added descriptors' (EVFILT_READ) are AW_READ_BASE + their index */

/* Helper 22: the caller's descriptors (its wake pipe) waited on next to app.db's events: kept across stop/start (appdb_watch_add_read). */
static struct {
    int fd;
    unsigned tag;
} g_reads[APPDB_WATCH_MAX_READS];
static int g_nreads;
static const char *const k_suffix[AW_NFILES] = {"", "-wal", "-journal", "-shm"};
#define AW_SHM_HDR 48 /* the wal-index header's first copy (iChange at 8, mxFrame at 16) */
#define AW_VNODE_NOTES (NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME)

typedef struct aw_stat {
    int there;
    uint64_t dev, ino;
    int64_t size, mt_s, mt_ns; /* (-shm: 0: SQLite writes it through mmap, its times say nothing) */
} aw_stat;

typedef struct aw_sig {
    aw_stat st[AW_NFILES];
    int counter_ok;
    uint32_t counter;          /* app.db's file change counter (offset 24) */
    int shm_ok;
    unsigned char shm[AW_SHM_HDR];
} aw_sig;

typedef struct aw_file {
    int fd; /* -1: none */
    uint64_t dev, ino;
    int in_kq;
} aw_file;

/* What lives as long as the process: the descriptors (never closed), the "once per run" log lines. */
enum {
    LOG_WAL = 1, LOG_JOURNAL = 2, LOG_SHM = 4, LOG_JOURNAL_FOLDER = 8, LOG_MAX_OPENS = 16, LOG_OPEN_FAIL = 32, LOG_EV_ERROR = 64,
    LOG_MISS = 128,
};
typedef struct aw_parked {
    int fd;
    uint64_t dev, ino;
} aw_parked;
static struct {
    aw_parked parked[APPDB_WATCH_MAX_OPENS];
    int nparked;
    int all[APPDB_WATCH_MAX_OPENS]; /* every descriptor opened (appdb_watch_test_fds) */
    int nall;
    unsigned opened, parks, reused, journal_lives;
    int journal_by_folder;
    unsigned logged;
} P;

/* One run (appdb_watch_start .. appdb_watch_stop). */
static struct {
    int started, mode;
    char dir[260];
    char path[AW_NFILES][300];
    int kq, dirfd;
    aw_file f[AW_NFILES];
    aw_stat fam[AW_NFILES];    /* there / inode of each name as last looked at (folder events, samples) */
    aw_stat failed[AW_NFILES]; /* a file that did not open (not tried again while it is the same file) */
    aw_sig sig;                /* the signature as of the last sample */
    int need_rescan;
    unsigned events_since_sample;
    int misses_row;
    uint64_t next_sample;      /* 0: now */
    uint64_t settle_until, settle_cap; /* the settle watch runs while now < settle_until (0: not running) */
    uint64_t follow[2];        /* the follow-up looks (0: none) */
    int due;                   /* a look to report (when the rate cap lets it) */
    int capped_counted;
    uint64_t ignore_until;     /* 0: no window */
    int ignore_dropped;
    aw_sig ignore_sig;
    int token_set, tokens;
    uint64_t token_at;
    /* helper 22: what appdb_watch_wait took from the kqueue for appdb_watch_check (and the reverse: read tags a check's drain met) */
    int saved_moved, saved_dir, saved_poll;
    unsigned saved_tags;
    appdb_watch_stats st;
} W = {.kq = -1, .dirfd = -1, .f = {{.fd = -1}, {.fd = -1}, {.fd = -1}, {.fd = -1}}};

static uint64_t min_u64(uint64_t a, uint64_t b) { return a < b ? a : b; }

static void log_once(unsigned bit, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void log_once(unsigned bit, const char *fmt, ...) {
    if (P.logged & bit) return;
    P.logged |= bit;
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    hlog("app.db watch: %s", buf);
}

/* ------------------------------------------------------------------ */
/* The signature                                                       */
/* ------------------------------------------------------------------ */
static void stat_name(int i, aw_stat *o) {
    memset(o, 0, sizeof(*o));
    struct stat st;
    if (stat(W.path[i], &st) != 0 || !S_ISREG(st.st_mode)) return;
    o->there = 1;
    o->dev = (uint64_t)st.st_dev;
    o->ino = (uint64_t)st.st_ino;
    if (i != AW_SHM) {
        o->size = (int64_t)st.st_size;
        o->mt_s = AW_MT_S(st);
        o->mt_ns = AW_MT_NS(st);
    }
}

static int same_file(const aw_stat *a, const aw_stat *b) {
    return a->there == b->there && (!a->there || (a->dev == b->dev && a->ino == b->ino));
}

static int stat_equal(const aw_stat *a, const aw_stat *b) {
    return same_file(a, b) && a->size == b->size && a->mt_s == b->mt_s && a->mt_ns == b->mt_ns;
}

static void sig_now(aw_sig *s) {
    memset(s, 0, sizeof(*s));
    for (int i = 0; i < AW_NFILES; i++) stat_name(i, &s->st[i]);
    unsigned char b[4];
    if (W.f[AW_DB].fd >= 0 && pread(W.f[AW_DB].fd, b, 4, 24) == 4) {
        s->counter_ok = 1;
        s->counter = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
    }
    if (W.f[AW_SHM].fd >= 0 && pread(W.f[AW_SHM].fd, s->shm, AW_SHM_HDR, 0) == AW_SHM_HDR) s->shm_ok = 1;
    else memset(s->shm, 0, sizeof(s->shm));
}

/* After a rescan: the parts read through the descriptors (one may be new) taken again, the stats left as sampled (a change meanwhile
 * still shows at the next sample). */
static void sig_refresh_fds(aw_sig *s) {
    aw_sig n;
    sig_now(&n);
    s->counter_ok = n.counter_ok;
    s->counter = n.counter;
    s->shm_ok = n.shm_ok;
    memcpy(s->shm, n.shm, sizeof(s->shm));
}

/* The files' part (what kqueue reports: write() and the folder's changes); the -shm header is written through mmap (no event). */
static int sig_files_equal(const aw_sig *a, const aw_sig *b) {
    for (int i = 0; i < AW_NFILES; i++)
        if (!stat_equal(&a->st[i], &b->st[i])) return 0;
    return a->counter_ok == b->counter_ok && a->counter == b->counter;
}

static int sig_equal(const aw_sig *a, const aw_sig *b) {
    return sig_files_equal(a, b) && a->shm_ok == b->shm_ok && (!a->shm_ok || memcmp(a->shm, b->shm, AW_SHM_HDR) == 0);
}

/* app.db's header: the journal kind (byte 18 / 19: 1 rollback, 2 WAL). */
static void read_header(void) {
    unsigned char h[20];
    if (W.f[AW_DB].fd < 0 || pread(W.f[AW_DB].fd, h, sizeof(h), 0) != (ssize_t)sizeof(h) || memcmp(h, "SQLite format 3", 16) != 0) return;
    const int was = W.st.header_journal;
    W.st.header_journal = h[18];
    if (was && was != h[18]) hlog("app.db watch: app.db's header says %s now (%d/%d)", h[18] == 2 ? "WAL" : "rollback journal", h[18], h[19]);
}

/* ------------------------------------------------------------------ */
/* kqueue                                                              */
/* ------------------------------------------------------------------ */
#if AW_HAVE_KQUEUE
static int kq_add(int fd, int slot) {
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, AW_VNODE_NOTES, 0, (void *)(intptr_t)slot);
    return kevent(W.kq, &ev, 1, NULL, 0, NULL) == 0;
}

static void kq_del(int fd) {
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_DELETE, 0, 0, NULL);
    (void)kevent(W.kq, &ev, 1, NULL, 0, NULL);
}

/* helper 22: an added descriptor (a pipe) in the kqueue: EVFILT_READ, level-triggered (readable until the caller drains it) */
static int kq_add_read(int k) {
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)g_reads[k].fd, EVFILT_READ, EV_ADD, 0, 0, (void *)(intptr_t)(AW_READ_BASE + k));
    return kevent(W.kq, &ev, 1, NULL, 0, NULL) == 0;
}
#endif

/* Poll mode from now on: the kqueue closed (no lock lives on it), the files' descriptors stay where they are. */
static void switch_to_poll(const char *why) {
    if (W.mode != APPDB_WATCH_KQUEUE) return;
#if AW_HAVE_KQUEUE
    for (int i = 0; i < AW_NFILES; i++) W.f[i].in_kq = 0;
    if (W.kq >= 0) close(W.kq);
    W.kq = -1;
    if (W.dirfd >= 0) close(W.dirfd);
    W.dirfd = -1;
#endif
    W.mode = APPDB_WATCH_POLL;
    W.st.mode = W.mode;
    W.next_sample = 0;
    hlog("app.db watch: poll mode from now on (every %d ms): %s", APPDB_WATCH_POLL_MS, why);
}

/* ------------------------------------------------------------------ */
/* The descriptors (THE DESCRIPTOR RULE: none of them is ever closed)  */
/* ------------------------------------------------------------------ */
/* Parks name i's descriptor: out of the kqueue, kept open. `gone`: its file was deleted or replaced (not a stop). */
static void file_park(int i, int gone) {
    aw_file *f = &W.f[i];
    if (f->fd < 0) return;
#if AW_HAVE_KQUEUE
    if (f->in_kq && W.kq >= 0) kq_del(f->fd);
#endif
    if (P.nparked < APPDB_WATCH_MAX_OPENS) P.parked[P.nparked++] = (aw_parked){f->fd, f->dev, f->ino};
    P.parks++;
    f->fd = -1;
    f->dev = f->ino = 0;
    f->in_kq = 0;
    if (gone && i == AW_JOURNAL && ++P.journal_lives >= APPDB_WATCH_JOURNAL_LIVES && !P.journal_by_folder) {
        P.journal_by_folder = 1;
        log_once(LOG_JOURNAL_FOLDER, "app.db-journal came and went %u times (a rollback journal in DELETE mode): no longer opened, its "
                 "coming and going is seen through the folder", P.journal_lives);
    }
}

/* A descriptor of name i for the file `want` describes: a parked one of that file taken back, else opened. 0 done, -1 no file (it went
 * meanwhile), -2 it does not open, -3 the descriptor limit. */
static int file_open(int i, const aw_stat *want) {
    aw_file *f = &W.f[i];
    for (int k = 0; k < P.nparked; k++) {
        if (P.parked[k].dev != want->dev || P.parked[k].ino != want->ino) continue;
        f->fd = P.parked[k].fd;
        f->dev = P.parked[k].dev;
        f->ino = P.parked[k].ino;
        P.parked[k] = P.parked[--P.nparked];
        P.reused++;
        return 0;
    }
    if (P.opened >= APPDB_WATCH_MAX_OPENS) {
        log_once(LOG_MAX_OPENS, "%u descriptors of app.db's files opened in this process: no more are opened", P.opened);
        return -3;
    }
    const int fd = open(W.path[i], O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) return -1;
        log_once(LOG_OPEN_FAIL, "%s does not open (errno %d)", W.path[i], errno);
        return -2;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd); /* (not a regular file: no SQLite lock can live on it) */
        return -1;
    }
    P.opened++;
    if (P.nall < APPDB_WATCH_MAX_OPENS) P.all[P.nall++] = fd;
    W.st.opened = P.opened;
    f->fd = fd;
    f->dev = (uint64_t)st.st_dev;
    f->ino = (uint64_t)st.st_ino;
    return 0;
}

/* The descriptors follow the names: a name whose file went or was replaced parks its descriptor, a file there without one gets one (and,
 * in kqueue mode, its knote; -shm never). */
static void rescan(void) {
    W.need_rescan = 0;
    W.st.rescans++;
    for (int i = 0; i < AW_NFILES; i++) {
        aw_stat s;
        stat_name(i, &s);
        aw_file *f = &W.f[i];
        if (f->fd >= 0 && (!s.there || s.dev != f->dev || s.ino != f->ino)) file_park(i, 1);
        if (!s.there || f->fd >= 0) continue;
        if (i == AW_JOURNAL && P.journal_by_folder) continue;
        if (W.failed[i].there && same_file(&W.failed[i], &s)) continue;
        const int rc = file_open(i, &s);
        if (rc == -2 || rc == -3) W.failed[i] = s;
        if (rc == -3 || (rc == -2 && (i == AW_DB || i == AW_WAL))) {
            switch_to_poll(rc == -3 ? "the descriptor limit" : "a file of app.db does not open");
            continue;
        }
        if (rc != 0) continue;
        if (i == AW_DB) read_header();
        if (i == AW_WAL) log_once(LOG_WAL, "app.db-wal seen (WAL mode): watched");
        if (i == AW_JOURNAL) log_once(LOG_JOURNAL, "app.db-journal seen (a rollback journal): watched");
        if (i == AW_SHM) log_once(LOG_SHM, "app.db-shm seen: its wal-index header is read for the signature");
#if AW_HAVE_KQUEUE
        if (W.mode == APPDB_WATCH_KQUEUE && i != AW_SHM) {
            if (kq_add(f->fd, i)) f->in_kq = 1;
            else {
                char why[120];
                snprintf(why, sizeof(why), "EV_ADD on %s failed (errno %d)", W.path[i], errno);
                switch_to_poll(why);
            }
        }
#endif
    }
}

#if AW_HAVE_KQUEUE
/* A folder event: 1 when one of app.db's own names appeared, went or is another file now. */
static int family_moved(void) {
    int moved = 0;
    for (int i = 0; i < AW_NFILES; i++) {
        aw_stat s;
        stat_name(i, &s);
        if (!same_file(&s, &W.fam[i])) moved = 1;
        W.fam[i] = s;
    }
    return moved;
}
#endif

/* ------------------------------------------------------------------ */
/* Events and samples                                                  */
/* ------------------------------------------------------------------ */
#if AW_HAVE_KQUEUE
/* Events taken from the kqueue (by a drain or by appdb_watch_wait): app.db's files changed (*moved), the folder's event (*dir), the added
 * descriptors that are readable (W.saved_tags, for the next wait). -1: the watch went to poll mode (a look, to be safe). */
static int absorb(const struct kevent *ev, int n, int *moved, int *dir) {
    for (int k = 0; k < n; k++) {
        const int slot = (int)(intptr_t)ev[k].udata;
        if (slot >= AW_READ_BASE && slot < AW_READ_BASE + APPDB_WATCH_MAX_READS) {
            if (slot - AW_READ_BASE < g_nreads) W.saved_tags |= g_reads[slot - AW_READ_BASE].tag;
            continue;
        }
        W.st.events++;
        W.events_since_sample++;
        if (ev[k].flags & EV_ERROR) {
            log_once(LOG_EV_ERROR, "an event with EV_ERROR (slot %d, error %ld)", slot, (long)ev[k].data);
            W.need_rescan = 1;
            *moved = 1;
            continue;
        }
        if (slot == AW_DIR) {
            W.st.dir_events++;
            if (ev[k].fflags & (NOTE_DELETE | NOTE_RENAME)) {
                switch_to_poll("the folder itself was moved or deleted");
                return -1;
            }
            *dir = 1;
            continue;
        }
        if (slot < 0 || slot >= AW_NFILES) continue;
        *moved = 1;
        if (ev[k].fflags & (NOTE_DELETE | NOTE_RENAME)) W.need_rescan = 1;
    }
    return 0;
}
#endif

/* The kqueue drained (with what appdb_watch_wait took and kept): 1 when app.db's files changed. */
static int drain(void) {
    int moved = W.saved_moved, dir = W.saved_dir;
    W.saved_moved = W.saved_dir = 0;
    if (W.saved_poll) {
        W.saved_poll = 0;
        return 1; /* (the wait's kevent failed or the folder went: poll mode; a look, to be safe) */
    }
#if AW_HAVE_KQUEUE
    if (W.mode != APPDB_WATCH_KQUEUE || W.kq < 0) return moved;
    struct kevent ev[16];
    const struct timespec zero = {0, 0};
    for (int round = 0; round < 8; round++) {
        const int n = kevent(W.kq, NULL, 0, ev, 16, &zero);
        if (n < 0) {
            if (errno == EINTR) continue;
            char why[80];
            snprintf(why, sizeof(why), "kevent failed (errno %d)", errno);
            switch_to_poll(why);
            return 1; /* (a look, to be safe) */
        }
        if (absorb(ev, n, &moved, &dir) < 0) return 1;
        if (n < 16) break;
    }
    if (dir) {
        if (family_moved()) {
            moved = 1;
            W.need_rescan = 1;
        } else if (!moved) W.st.dir_ignored++;
    }
#else
    (void)dir;
#endif
    return moved;
}

/* The signature sampled: 1 when it moved since the last sample. In kqueue mode outside the settle watch it is the self-check. */
static int sample(int settling) {
    W.st.samples++;
    aw_sig s;
    sig_now(&s);
    int moved = !sig_equal(&s, &W.sig);
    for (int i = 0; i < AW_NFILES; i++) {
        const aw_file *f = &W.f[i];
        const int want_fd = s.st[i].there && !(i == AW_JOURNAL && P.journal_by_folder) && !(W.failed[i].there && same_file(&W.failed[i], &s.st[i]));
        if (want_fd != (f->fd >= 0) || (f->fd >= 0 && (s.st[i].dev != f->dev || s.st[i].ino != f->ino))) W.need_rescan = 1;
        W.fam[i] = s.st[i];
    }
    if (W.mode == APPDB_WATCH_KQUEUE && !settling) {
        if (!sig_files_equal(&s, &W.sig)) {
            if (drain()) moved = 1; /* (a write between the last drain and the stats: its event is there by now) */
            if (W.mode == APPDB_WATCH_KQUEUE && W.events_since_sample == 0) {
                W.st.misses++;
                log_once(LOG_MISS, "kqueue did not report a change of app.db's files (the self-check)");
                if (++W.misses_row >= APPDB_WATCH_MISSES) switch_to_poll("kqueue missed changes twice in a row");
            } else W.misses_row = 0;
        } else if (W.events_since_sample) W.misses_row = 0;
    }
    W.events_since_sample = 0;
    W.sig = s;
    return moved;
}

static void settle(uint64_t now, int restart_cap) {
    if (restart_cap || !W.settle_until) W.settle_cap = now + APPDB_WATCH_SETTLE_MAX_MS;
    const uint64_t still = W.st.header_journal == 2 ? APPDB_WATCH_SETTLE_WAL_MS : APPDB_WATCH_SETTLE_MS; /* (helper 22: WAL 300 ms) */
    const uint64_t until = min_u64(now + still, W.settle_cap);
    if (until > W.settle_until) W.settle_until = until;
    W.next_sample = min_u64(W.next_sample, now + APPDB_WATCH_SETTLE_STEP_MS);
}

/* A change seen: `full` (an event, a poll or self-check sample): a look now, the follow-ups, the settle watch; a move the settle watch
 * saw: a look. Inside an ignore window: noted only. */
static void on_change(uint64_t now, int full) {
    W.st.changes++;
    if (!full) W.st.settle_moves++;
    if (W.ignore_until && now < W.ignore_until) {
        W.st.ignored++;
        W.ignore_dropped = 1;
        return;
    }
    W.due = 1;
    if (full) {
        W.follow[0] = now + APPDB_WATCH_FOLLOW1_MS;
        W.follow[1] = now + APPDB_WATCH_FOLLOW2_MS;
    }
    settle(now, full);
}

/* The end of an ignore window: anything seen in it gives one look (the shell may have written right after us: it cannot be told
 * apart); the follow-ups too when the signature moved since appdb_watch_ignore_until; the settle watch from here. */
static void end_ignore(uint64_t now) {
    if (!W.ignore_until || now < W.ignore_until) return;
    W.ignore_until = 0;
    if (!W.ignore_dropped) return;
    W.ignore_dropped = 0;
    aw_sig s;
    sig_now(&s);
    W.due = 1;
    if (!sig_equal(&s, &W.ignore_sig)) {
        W.follow[0] = now + APPDB_WATCH_FOLLOW1_MS;
        W.follow[1] = now + APPDB_WATCH_FOLLOW2_MS;
    } else W.st.own_dropped++;
    settle(now, 1);
}

static void refill(uint64_t now) {
    if (!W.token_set) {
        W.token_set = 1;
        W.tokens = APPDB_WATCH_BURST;
        W.token_at = now;
        return;
    }
    if (now <= W.token_at) return;
    if (W.tokens >= APPDB_WATCH_BURST) {
        W.token_at = now;
        return;
    }
    const uint64_t n = (now - W.token_at) / APPDB_WATCH_REFILL_MS;
    if (!n) return;
    if ((uint64_t)W.tokens + n >= APPDB_WATCH_BURST) {
        W.tokens = APPDB_WATCH_BURST;
        W.token_at = now;
    } else {
        W.tokens += (int)n;
        W.token_at += n * APPDB_WATCH_REFILL_MS;
    }
}

/* ------------------------------------------------------------------ */
/* The API                                                             */
/* ------------------------------------------------------------------ */
int appdb_watch_start(void) {
    if (W.started) return W.mode;
    memset(&W, 0, sizeof(W));
    W.kq = W.dirfd = -1;
    for (int i = 0; i < AW_NFILES; i++) W.f[i].fd = -1;
    const char *dir = g_appdb_watch_dir && g_appdb_watch_dir[0] ? g_appdb_watch_dir : "/system_data/priv/mms";
    snprintf(W.dir, sizeof(W.dir), "%s", dir);
    for (int i = 0; i < AW_NFILES; i++) snprintf(W.path[i], sizeof(W.path[i]), "%s/app.db%s", W.dir, k_suffix[i]);
    W.started = 1;
    if (helper_flag("noappdbwatch")) {
        W.mode = W.st.mode = APPDB_WATCH_OFF;
        hlog("app.db watch: off (flags/noappdbwatch)");
        return W.mode;
    }
    W.mode = APPDB_WATCH_POLL;
    char why[160] = "";
#if AW_HAVE_KQUEUE
    if (g_appdb_watch_force_poll) snprintf(why, sizeof(why), "the tests' choice");
    else if ((W.dirfd = open(W.dir, O_RDONLY | O_DIRECTORY)) < 0) snprintf(why, sizeof(why), "%s does not open (errno %d)", W.dir, errno);
    else if ((W.kq = kqueue()) < 0) snprintf(why, sizeof(why), "kqueue() failed (errno %d)", errno);
    else if (!kq_add(W.dirfd, AW_DIR)) {
        snprintf(why, sizeof(why), "EV_ADD on %s failed (errno %d)", W.dir, errno);
        close(W.kq);
        W.kq = -1;
    } else W.mode = APPDB_WATCH_KQUEUE;
    for (int k = 0; W.mode == APPDB_WATCH_KQUEUE && k < g_nreads; k++) /* (helper 22: the caller's wake pipe, in the same flat kqueue) */
        if (!kq_add_read(k)) {
            snprintf(why, sizeof(why), "EV_ADD (EVFILT_READ) of descriptor %d failed (errno %d)", g_reads[k].fd, errno);
            close(W.kq); /* (a kqueue: no lock lives on it) */
            W.kq = -1;
            W.mode = APPDB_WATCH_POLL;
        }
    if (W.mode != APPDB_WATCH_KQUEUE && W.dirfd >= 0) {
        close(W.dirfd); /* (a folder: no lock lives on it) */
        W.dirfd = -1;
    }
#else
    snprintf(why, sizeof(why), "no kqueue on this system");
#endif
    W.st.mode = W.mode;
    rescan(); /* (after the folder's knote: a file made from here on is seen) */
    if (W.mode != APPDB_WATCH_KQUEUE && !why[0]) snprintf(why, sizeof(why), "kqueue gave up at the start: the line before");
    for (int i = 0; i < AW_NFILES; i++) stat_name(i, &W.fam[i]);
    sig_now(&W.sig);
    W.next_sample = 0;
    char files[120] = "";
    for (int i = 0; i < AW_NFILES; i++)
        if (W.f[i].fd >= 0) snprintf(files + strlen(files), sizeof(files) - strlen(files), "%sapp.db%s", files[0] ? ", " : "", k_suffix[i]);
    const char *hdr = W.st.header_journal == 2 ? "WAL" : W.st.header_journal == 1 ? "rollback journal" : "not read";
    if (W.mode == APPDB_WATCH_KQUEUE)
        hlog("app.db watch: kqueue on %s and %s (app.db's header: %s); the signature every %d ms as a self-check", files[0] ? files : "no file yet",
             W.dir, hdr, APPDB_WATCH_VERIFY_MS);
    else
        hlog("app.db watch: poll mode, every %d ms (%s); open: %s (app.db's header: %s)", APPDB_WATCH_POLL_MS, why, files[0] ? files : "no file yet", hdr);
    return W.mode;
}

int appdb_watch_fd(void) {
    return W.started && W.mode == APPDB_WATCH_KQUEUE ? W.kq : -1;
}

int appdb_watch_check(uint64_t now) {
    if (!W.started || W.mode == APPDB_WATCH_OFF) return 0;
    refill(now);
    int change = 0, settle_move = 0;
    if (drain()) {
        change = 1;
        if (W.need_rescan) rescan();
        /* the settle watch measures from here: a WAL commit's -shm header written after the event (no event of its own) moves it */
        sig_now(&W.sig);
        W.events_since_sample = 0;
    } else if (W.need_rescan) {
        rescan();
        sig_refresh_fds(&W.sig);
    }
    if (now >= W.next_sample) {
        const int settling = W.settle_until && now < W.settle_until;
        if (sample(settling)) {
            if (settling) settle_move = 1;
            else change = 1;
        }
        if (W.need_rescan) {
            rescan();
            sig_refresh_fds(&W.sig); /* (a descriptor taken: the next sample compares like with like) */
        }
        uint64_t step = W.mode == APPDB_WATCH_KQUEUE ? APPDB_WATCH_VERIFY_MS : APPDB_WATCH_POLL_MS;
        if (W.settle_until && now < W.settle_until) step = APPDB_WATCH_SETTLE_STEP_MS;
        W.next_sample = now + step;
    }
    if (change) on_change(now, 1);
    else if (settle_move) on_change(now, 0);
    end_ignore(now);
    for (int k = 0; k < 2; k++) {
        if (W.follow[k] && now >= W.follow[k]) {
            W.follow[k] = 0;
            W.due = 1;
        }
    }
    if (W.settle_until && now >= W.settle_until) W.settle_until = W.settle_cap = 0;
    if (!W.due) return 0;
    if (W.tokens > 0) {
        W.tokens--;
        W.due = 0;
        W.capped_counted = 0;
        W.st.reports++;
        return 1;
    }
    if (!W.capped_counted) {
        W.capped_counted = 1;
        W.st.capped++;
    }
    return 0;
}

uint64_t appdb_watch_next_recheck_ms(void) {
    if (!W.started || W.mode == APPDB_WATCH_OFF) return UINT64_MAX;
    uint64_t t = W.next_sample;
    if (W.due) t = min_u64(t, W.tokens > 0 ? 0 : W.token_at + APPDB_WATCH_REFILL_MS);
    for (int k = 0; k < 2; k++)
        if (W.follow[k]) t = min_u64(t, W.follow[k]);
    if (W.ignore_until) t = min_u64(t, W.ignore_until);
    return t;
}

void appdb_watch_ignore_until(uint64_t until_ms) {
    if (!W.started || W.mode == APPDB_WATCH_OFF) return;
    W.ignore_until = until_ms ? until_ms : 1;
    sig_now(&W.ignore_sig);
}

void appdb_watch_stop(void) {
    if (!W.started) return;
    if (W.mode != APPDB_WATCH_OFF) {
        hlog("app.db watch: stopped (%s): %u event(s) (%u of the folder, %u not app.db's), %u change(s) (%u by the settle watch), %u look(s), "
             "%u put off by the rate cap, %u in ignore windows (%u ours only), %u sample(s), %u self-check miss(es); descriptors: %u opened, "
             "%u parked, %u taken back%s",
             W.mode == APPDB_WATCH_KQUEUE ? "kqueue" : "poll mode", W.st.events, W.st.dir_events, W.st.dir_ignored, W.st.changes,
             W.st.settle_moves, W.st.reports, W.st.capped, W.st.ignored, W.st.own_dropped, W.st.samples, W.st.misses, P.opened,
             P.parks, P.reused, P.journal_by_folder ? "; app.db-journal seen through the folder" : "");
    }
    for (int i = 0; i < AW_NFILES; i++) file_park(i, 0);
#if AW_HAVE_KQUEUE
    if (W.kq >= 0) close(W.kq); /* (the kqueue and the folder: no lock lives on them) */
#endif
    if (W.dirfd >= 0) close(W.dirfd);
    W.kq = W.dirfd = -1;
    W.started = 0;
    W.mode = APPDB_WATCH_OFF;
    /* what a wait took and kept for the next check goes too: stopped (the shutdown / rest gate), every wait would else report a change at
     * once and the tile thread would turn without waiting until the watch starts again (the wake pipe is level-triggered: nothing lost) */
    W.saved_moved = W.saved_dir = W.saved_poll = 0;
    W.saved_tags = 0;
}

int appdb_watch_add_read(int fd, unsigned tag) {
    for (int k = 0; k < g_nreads; k++)
        if (g_reads[k].fd == fd) {
            g_reads[k].tag = tag;
            return 0;
        }
    if (fd < 0 || g_nreads >= APPDB_WATCH_MAX_READS) return -1;
    g_reads[g_nreads].fd = fd;
    g_reads[g_nreads].tag = tag;
    g_nreads++;
#if AW_HAVE_KQUEUE
    if (W.started && W.mode == APPDB_WATCH_KQUEUE && W.kq >= 0 && !kq_add_read(g_nreads - 1)) {
        char why[120];
        snprintf(why, sizeof(why), "EV_ADD (EVFILT_READ) of descriptor %d failed (errno %d)", fd, errno);
        switch_to_poll(why);
    }
#endif
    return 0;
}

/* poll() on the added descriptors (poll mode, off, or a kqueue that failed) */
static unsigned wait_poll(int timeout_ms) {
    struct pollfd p[APPDB_WATCH_MAX_READS];
    for (int k = 0; k < g_nreads; k++) {
        p[k].fd = g_reads[k].fd;
        p[k].events = POLLIN;
        p[k].revents = 0;
    }
    unsigned ready = 0;
    const int n = poll(g_nreads ? p : NULL, (nfds_t)g_nreads, timeout_ms);
    for (int k = 0; n > 0 && k < g_nreads; k++)
        if (p[k].revents & (POLLIN | POLLHUP | POLLERR)) ready |= g_reads[k].tag;
    return ready;
}

unsigned appdb_watch_wait(int timeout_ms) {
    if (timeout_ms < 0) timeout_ms = 0;
    unsigned ready = W.saved_tags;
    W.saved_tags = 0;
    if (W.started && (W.saved_moved || W.saved_dir || W.saved_poll)) ready |= APPDB_WATCH_READY_DB;
    if (ready) timeout_ms = 0;
#if AW_HAVE_KQUEUE
    if (W.started && W.mode == APPDB_WATCH_KQUEUE && W.kq >= 0) {
        struct kevent ev[16];
        const struct timespec ts = {timeout_ms / 1000, (long)(timeout_ms % 1000) * 1000000L};
        const int n = kevent(W.kq, NULL, 0, ev, 16, &ts);
        if (n < 0 && errno != EINTR) {
            char why[80];
            snprintf(why, sizeof(why), "kevent (the wait) failed (errno %d)", errno);
            switch_to_poll(why);
            W.saved_poll = 1;
            return ready | APPDB_WATCH_READY_DB | wait_poll(0);
        }
        if (n > 0) {
            int moved = 0, dir = 0;
            if (absorb(ev, n, &moved, &dir) < 0) W.saved_poll = 1;
            W.saved_moved |= moved;
            W.saved_dir |= dir;
        }
        ready |= W.saved_tags;
        W.saved_tags = 0;
        if (W.saved_moved || W.saved_dir || W.saved_poll) ready |= APPDB_WATCH_READY_DB;
        return ready;
    }
#endif
    return ready | wait_poll(timeout_ms);
}

int appdb_watch_db_fd(void) { return W.started ? W.f[AW_DB].fd : -1; }

int appdb_watch_journal_kind(void) {
    if (W.started) read_header(); /* (a pread of 20 bytes through the kept descriptor: a change is logged) */
    return W.st.header_journal;
}

void appdb_watch_get_stats(appdb_watch_stats *out) {
    *out = W.st;
    out->mode = W.started ? W.mode : APPDB_WATCH_OFF;
    out->opened = P.opened;
    out->parked = P.parks;
    out->reused = P.reused;
    out->journal_lives = P.journal_lives;
    out->journal_by_folder = P.journal_by_folder;
}

int appdb_watch_test_fds(int *out, int max) {
    int n = 0;
    for (int k = 0; k < P.nall && n < max; k++) out[n++] = P.all[k];
    return n;
}

void appdb_watch_test_forget(void) {
    if (W.started) return;
    memset(&P, 0, sizeof(P)); /* (the descriptors stay open: the test process keeps them to its end) */
    g_nreads = 0;
}
