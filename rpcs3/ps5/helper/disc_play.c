/* PS5SX3 Helper: the disc read service (see disc_play.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "disc_play.h"
#include "helper.h"
#include "helper_platform.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

_Static_assert(sizeof(dp_request) == 24, "dp_request is 24 bytes");
_Static_assert(sizeof(dp_reply) == 24, "dp_reply is 24 bytes");

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define BLOCK_BYTES ((size_t)DP_BLOCK_SECTORS * 2048u)
#define PIECE_BYTES ((size_t)64u << 10)
#define NO_BLOCK UINT32_MAX
#define STATS_EVERY_MS 60000u
#define MAX_ERROR_LINES 20u

enum { B_EMPTY = 0, B_LOADING = 1, B_READY = 2 };

typedef struct blk {
    uint32_t index;   /* the disc's block (NO_BLOCK: none) */
    int state;
    int ahead;        /* read ahead and not asked for yet */
    uint32_t len;     /* bytes held (the disc's last block may be short) */
    uint64_t used;    /* LRU tick */
    uint8_t *data;    /* BLOCK_BYTES, allocated when first needed */
} blk;

typedef struct session {
    dp_disc d;            /* first: its layout is 16-aligned in an aligned allocation */
    uint32_t gen;
    int refs;             /* the published pointer's, and each read's in progress */
    int withdrawn;
    int fd;               /* the disc's device: opened at a read, closed DP_DEV_IDLE_MS after the last (version 14), with the session */
    uint64_t dev_used_ms; /* version 14: when the last read of the device ended */
    uint32_t nblocks;     /* the disc's blocks */
    blk *cache;
    uint32_t cache_max, cache_n;
    int grow_failed;
    uint64_t tick;
    uint32_t last_block;      /* the last block a DP_READ asked for (NO_BLOCK: none yet) */
    uint32_t ahead_next, ahead_until;
    int demand_waiting;       /* DP_READs waiting for the drive: the read-ahead gives way */
    uint64_t last_dev_end;    /* where the last device read ended (bytes) */
    uint64_t start_ms, last_log_ms;
    unsigned error_lines;
    /* TB18: the last read of the device that failed, for the [DISCPLAY] error line (g_lock): the piece that did not come, the errno of its
     * last try (0: a short read), how long the block's read took, and whether its second try went through a new open of the device */
    uint64_t fail_lba;
    uint32_t fail_count;
    int fail_err;
    uint64_t fail_ms;
    int fail_reopened;
    dp_stats st;
    pthread_mutex_t dev_lock; /* one read of the device at a time */
} session;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static session *g_cur;
static uint32_t g_gen;
static volatile int g_port;
static int g_conns;
static unsigned g_conn_serial;

int disc_play_port(void) { return g_port; }

static double mb(uint64_t bytes) { return (double)bytes / 1e6; }

/* ------------------------------------------------------------------ */
/* Sessions                                                            */
/* ------------------------------------------------------------------ */
static void session_free(session *s) {
    if (s->fd >= 0) plat_disc_dev_close(s->fd);
    free(s->d.tree);
    for (uint32_t i = 0; i < DP_MAX_CACHE_MIB; i++) free(s->cache[i].data);
    free(s->cache);
    pthread_mutex_destroy(&s->dev_lock);
    free(s);
}

/* (g_lock held) */
static void session_unref_locked(session *s) {
    if (--s->refs == 0) session_free(s);
}

static void session_unref(session *s) {
    pthread_mutex_lock(&g_lock);
    session_unref_locked(s);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
}

/* The published session with a reference taken, when its generation is `gen` (0: any). */
static session *session_get(uint32_t gen16, int match) {
    pthread_mutex_lock(&g_lock);
    session *s = g_cur;
    if (s && match && (s->gen & 0xFFFFu) != gen16) s = NULL;
    if (s) s->refs++;
    pthread_mutex_unlock(&g_lock);
    return s;
}

void disc_play_stats_text(const dp_stats *s, uint64_t elapsed_ms, char *out, size_t max) {
    const uint64_t blocks = s->hits + s->misses;
    snprintf(out, max,
             "%llu read(s), %.1f MB given in %.0f s; cache: %llu of %llu block(s) found (%.0f%%), %u of %u MiB held; read ahead: %llu block(s), "
             "%llu used; drive: %llu read(s), %.1f MB in %.1f s (%.1f MB/s while reading), %llu seek(s), slowest %llu ms; %llu error(s), "
             "%llu piece(s) read again",
             (unsigned long long)s->requests, mb(s->sectors_out * 2048u), (double)elapsed_ms / 1000.0, (unsigned long long)s->hits,
             (unsigned long long)blocks, blocks ? 100.0 * (double)s->hits / (double)blocks : 0.0, s->cache_blocks, s->cache_max,
             (unsigned long long)s->ahead_reads, (unsigned long long)s->ahead_used, (unsigned long long)s->dev_reads, mb(s->dev_bytes),
             (double)s->dev_ms / 1000.0, s->dev_ms ? mb(s->dev_bytes) / ((double)s->dev_ms / 1000.0) : 0.0, (unsigned long long)s->seeks,
             (unsigned long long)s->slowest_ms, (unsigned long long)s->errors, (unsigned long long)s->retries);
}

/* (g_lock held) */
static void stats_snapshot_locked(const session *s, dp_stats *out) {
    *out = s->st;
    out->cache_blocks = s->cache_n;
    out->cache_max = s->cache_max;
}

static void log_stats(session *s, const char *when) {
    dp_stats st;
    pthread_mutex_lock(&g_lock);
    stats_snapshot_locked(s, &st);
    s->last_log_ms = plat_now_ms();
    const uint64_t ran = s->last_log_ms - s->start_ms;
    pthread_mutex_unlock(&g_lock);
    char line[900];
    disc_play_stats_text(&st, ran, line, sizeof(line));
    hlog("[DISCPLAY] %s (%s): %s", s->d.id, when, line);
}

void disc_play_publish(const dp_disc *d) {
    disc_play_withdraw("another disc is published");
    session *s = (session *)aligned_alloc(16, (sizeof(session) + 15) & ~(size_t)15);
    if (!s) { free(d->tree); hlog("[DISCPLAY] %s: no memory to serve the disc", d->id); return; }
    memset(s, 0, sizeof(*s));
    memcpy(&s->d, d, sizeof(*d));
    s->d.id[sizeof(s->d.id) - 1] = 0;
    s->d.title[sizeof(s->d.title) - 1] = 0;
    s->d.root[sizeof(s->d.root) - 1] = 0;
    s->fd = -1;
    s->refs = 1;
    s->nblocks = (uint32_t)((d->sectors + DP_BLOCK_SECTORS - 1) / DP_BLOCK_SECTORS);
    s->cache_max = DP_CACHE_MIB;
    s->cache = (blk *)calloc(DP_MAX_CACHE_MIB, sizeof(blk));
    if (!s->cache) { free(d->tree); free(s); hlog("[DISCPLAY] %s: no memory to serve the disc", d->id); return; }
    for (uint32_t i = 0; i < DP_MAX_CACHE_MIB; i++) s->cache[i].index = NO_BLOCK;
    s->last_block = NO_BLOCK;
    s->start_ms = s->last_log_ms = plat_now_ms();
    pthread_mutex_init(&s->dev_lock, NULL);
    pthread_mutex_lock(&g_lock);
    s->gen = ++g_gen;
    if ((s->gen & 0xFFFFu) == 0) s->gen = ++g_gen; /* (a read names the generation's low 16 bits, never 0) */
    g_cur = s;
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    hlog("[DISCPLAY] serving %s \"%s\" from the drive%s%s: %llu sectors (%.2f GB), %s; generation %u; %s", s->d.id, s->d.title,
         s->d.drive.pass[0] && !s->d.drive.internal ? " " : "", s->d.drive.pass[0] && !s->d.drive.internal ? s->d.drive.what : "",
         (unsigned long long)s->d.sectors, (double)s->d.sectors * 2048.0 / 1e9, s->d.encrypted ? "encrypted (decrypted with its key as it is read)" : "not encrypted",
         s->gen, s->d.tree ? "its UDF file table for the title" : "no file table (the title reads the disc's ISO 9660 view)");
}

void disc_play_withdraw(const char *why) {
    pthread_mutex_lock(&g_lock);
    session *s = g_cur;
    if (!s) { pthread_mutex_unlock(&g_lock); return; }
    g_cur = NULL;
    s->withdrawn = 1;
    s->refs++; /* (kept until its numbers are logged) */
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    log_stats(s, why);
    /* A read of the drive in progress ends first (a pread over a disc that went out fails at once): the disc service reads the drive next.
     * Bounded: a read that hangs in the drive is left to finish on its own (the session goes with its last reference). */
    pthread_mutex_lock(&g_lock);
    session_unref_locked(s); /* the published pointer's */
    int waited = 0;
    while (s->refs > 1 && waited < 100) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&g_cond, &g_lock, &ts);
        waited++;
    }
    if (s->refs > 1) hlog("[DISCPLAY] %s: a read of the drive still runs after 10 s: left to end on its own", s->d.id);
    session_unref_locked(s);
    pthread_mutex_unlock(&g_lock);
}

int disc_play_active(void) {
    pthread_mutex_lock(&g_lock);
    const int on = g_cur != NULL;
    pthread_mutex_unlock(&g_lock);
    return on;
}

uint32_t disc_play_generation(void) {
    pthread_mutex_lock(&g_lock);
    const uint32_t gen = g_cur ? g_cur->gen : 0;
    pthread_mutex_unlock(&g_lock);
    return gen;
}

void disc_play_stats(dp_stats *out) {
    memset(out, 0, sizeof(*out));
    pthread_mutex_lock(&g_lock);
    if (g_cur) stats_snapshot_locked(g_cur, out);
    pthread_mutex_unlock(&g_lock);
}

/* ------------------------------------------------------------------ */
/* Reading the drive                                                   */
/* ------------------------------------------------------------------ */
static void sleep_ms(unsigned ms) { usleep(ms * 1000u); }

/* Version 16: the disc is still there: its files on its mount, or (no mount: an external drive's disc) its drive's nodes in /dev. */
static int disc_here(const session *s) { return s->d.root[0] ? plat_disc_files_there(s->d.root) : plat_drive_present(&s->d.drive); }

static const char *dev_label(const session *s) {
    return s->d.drive.dev[0] ? s->d.drive.dev : s->d.drive.pass[0] ? s->d.drive.pass : PLAT_DISC_DEV;
}

/* Block `b` of the disc into `buf` (dev_lock held by the caller). 0, or EIO / ENODEV. */
static int read_block_dev(session *s, uint32_t b, uint8_t *buf, uint32_t *len) {
    const uint64_t off = (uint64_t)b * BLOCK_BYTES;
    const uint64_t end = s->d.sectors * 2048u;
    const size_t n = (size_t)(end - off < BLOCK_BYTES ? end - off : BLOCK_BYTES);
    *len = (uint32_t)n;
    if (s->fd < 0) {
        /* version 14: never opened again for a disc whose files went from its mount (the eject button): the open would lock the tray */
        if (!disc_here(s)) return ENODEV;
        s->fd = plat_disc_dev_open(s->d.drive.pass[0] ? &s->d.drive : NULL);
        if (s->fd < 0) {
            const int e = errno;
            hlog("[DISCPLAY] %s: %s does not open (errno %d)", s->d.id, dev_label(s), e);
            return disc_here(s) ? EIO : ENODEV;
        }
    }
    const uint64_t t0 = plat_now_ms();
    int rc = 0, fail_err = 0, reopened = 0, first_err = 0;
    uint64_t fail_lba = 0;
    uint32_t fail_count = 0;
    errno = 0;
    const long got = plat_disc_dev_pread(s->fd, buf, n, off);
    uint64_t reads = 1;
    if (got != (long)n) {
        first_err = got < 0 ? errno : 0;
        /* in pieces of 64 KiB, each one read once more after a pause. TB18: that second try goes through a new open of the device. A
         * tester's TB15.2 logs (helper 13, which kept /dev/cd0 open for as long as the disc was served): at a game's second start every
         * read failed at once, sector 0 too, until the disc was taken out; FreeBSD's cd driver fails the reads of a descriptor opened before
         * a unit attention (a reset, a medium change) and checks the medium again at an open. Version 14 closes the device after a read
         * that fails and after 2 s without one, so the next read was given; with this the read that met it is given too. A bad spot on
         * the disc fails both tries as before. */
        for (size_t at = 0; at < n && !rc; at += PIECE_BYTES) {
            const size_t pn = n - at < PIECE_BYTES ? n - at : PIECE_BYTES;
            int ok = 0, err = 0;
            for (int t = 0; t < 2 && !ok; t++) {
                if (t) {
                    if (s->withdrawn || g_helper_stop || !disc_here(s)) break;
                    pthread_mutex_lock(&g_lock);
                    s->st.retries++;
                    pthread_mutex_unlock(&g_lock);
                    sleep_ms(DP_RETRY_MS);
                    if (!disc_here(s)) break; /* (the disc went out during the pause: not opened again, it would lock the tray) */
                    plat_disc_dev_close(s->fd);
                    s->fd = plat_disc_dev_open(s->d.drive.pass[0] ? &s->d.drive : NULL);
                    if (s->fd < 0) {
                        err = errno;
                        hlog("[DISCPLAY] %s: %s does not open again (errno %d)", s->d.id, dev_label(s), err);
                        break;
                    }
                    reopened = 1;
                }
                reads++;
                errno = 0;
                const long pg = plat_disc_dev_pread(s->fd, buf + at, pn, off + at);
                ok = pg == (long)pn;
                if (!ok) err = pg < 0 ? errno : 0;
                else if (t) {
                    pthread_mutex_lock(&g_lock);
                    const int say = s->error_lines++ < MAX_ERROR_LINES;
                    pthread_mutex_unlock(&g_lock);
                    if (say)
                        hlog("[DISCPLAY] %s: sectors %llu..%llu: given at the second try, through a new open of %s (the first: errno %d)", s->d.id,
                             (unsigned long long)((off + at) / 2048u), (unsigned long long)((off + at + pn) / 2048u - 1), dev_label(s), first_err);
                }
            }
            if (!ok) {
                rc = disc_here(s) ? EIO : ENODEV;
                fail_err = err;
                fail_lba = (off + at) / 2048u;
                fail_count = (uint32_t)(pn / 2048u);
            }
        }
    }
    const uint64_t t1 = plat_now_ms(), ms = t1 - t0;
    s->dev_used_ms = t1;
    if (rc) {
        /* version 14: a read that failed (the disc going out, a unit attention for an eject request): the device is closed at once, and
         * opened again by the next read while the disc's files are on its mount */
        if (s->fd >= 0) plat_disc_dev_close(s->fd);
        s->fd = -1;
    }
    pthread_mutex_lock(&g_lock);
    if (rc) {
        s->fail_lba = fail_lba;
        s->fail_count = fail_count;
        s->fail_err = fail_err;
        s->fail_ms = ms;
        s->fail_reopened = reopened;
    }
    s->st.dev_reads += reads;
    if (!rc) s->st.dev_bytes += n;
    s->st.dev_ms += ms;
    if (ms > s->st.slowest_ms) s->st.slowest_ms = ms;
    if (off != s->last_dev_end) s->st.seeks++;
    s->last_dev_end = off + n;
    pthread_mutex_unlock(&g_lock);
    if (!rc && s->d.encrypted && s->d.decrypt) s->d.decrypt(s->d.layout, b * DP_BLOCK_SECTORS, (uint32_t)(n / 2048u), buf);
    return rc;
}

int disc_play_rest(void) {
    pthread_mutex_lock(&g_lock);
    session *s = g_cur;
    if (!s || s->fd < 0) { pthread_mutex_unlock(&g_lock); return 0; }
    s->refs++;
    pthread_mutex_unlock(&g_lock);
    int closed = 0;
    /* (a read in progress holds dev_lock: the device is looked at again in a second) */
    if (pthread_mutex_trylock(&s->dev_lock) == 0) {
        if (s->fd >= 0) {
            const int gone = !disc_here(s);
            const uint64_t now = plat_now_ms();
            if (gone || now - s->dev_used_ms >= DP_DEV_IDLE_MS) {
                plat_disc_dev_close(s->fd);
                s->fd = -1;
                closed = 1;
                if (gone) {
                    if (s->d.root[0])
                        hlog("[DISCPLAY] %s: the disc's files are gone from %s (the eject button): %s closed at once", s->d.id, s->d.root, dev_label(s));
                    else
                        hlog("[DISCPLAY] %s: the drive %s is gone (unplugged): closed at once", s->d.id, s->d.drive.what);
                    pthread_mutex_lock(&g_lock);
                    s->ahead_until = s->ahead_next; /* (no more read ahead) */
                    pthread_mutex_unlock(&g_lock);
                }
            }
        }
        pthread_mutex_unlock(&s->dev_lock);
    }
    session_unref(s);
    return closed;
}

int disc_play_dev_open(void) {
    pthread_mutex_lock(&g_lock);
    const int on = g_cur && g_cur->fd >= 0;
    pthread_mutex_unlock(&g_lock);
    return on;
}

/* (g_lock held) The entry holding block `b`, or NULL. */
static blk *find_locked(session *s, uint32_t b) {
    for (uint32_t i = 0; i < s->cache_max; i++)
        if (s->cache[i].index == b && s->cache[i].state != B_EMPTY) return &s->cache[i];
    return NULL;
}

/* (g_lock held) An entry for a new block: an empty one with its memory, new memory while the cache may grow, else the least recently used
 * ready one. NULL when every entry is being read. */
static blk *claim_locked(session *s) {
    blk *lru = NULL;
    for (uint32_t i = 0; i < s->cache_max; i++) {
        blk *e = &s->cache[i];
        if (e->state == B_EMPTY && e->data) return e;
    }
    if (!s->grow_failed && s->cache_n < s->cache_max) {
        for (uint32_t i = 0; i < s->cache_max; i++) {
            blk *e = &s->cache[i];
            if (e->state == B_EMPTY && !e->data) {
                e->data = (uint8_t *)malloc(BLOCK_BYTES);
                if (e->data) { s->cache_n++; return e; }
                s->grow_failed = 1;
                hlog("[DISCPLAY] %s: no memory for more of the cache: %u MiB it is", s->d.id, s->cache_n);
                break;
            }
        }
    }
    for (uint32_t i = 0; i < s->cache_max; i++) {
        blk *e = &s->cache[i];
        if (e->state == B_READY && e->data && (!lru || e->used < lru->used)) lru = e;
    }
    return lru;
}

/* Block `b` from the cache, or read now. `out` (may be NULL: a read ahead) gets `count` sectors from sector `first` of the block. 0, or an
 * errno (EIO, ENODEV, ENOMEM). */
static int get_block(session *s, uint32_t b, int ahead, uint8_t *out, uint32_t first, uint32_t count) {
    pthread_mutex_lock(&g_lock);
    for (;;) {
        if (s->withdrawn) { pthread_mutex_unlock(&g_lock); return ENODEV; }
        blk *e = find_locked(s, b);
        if (e && e->state == B_READY) {
            e->used = ++s->tick;
            if (!ahead) {
                s->st.hits++;
                if (e->ahead) { s->st.ahead_used++; e->ahead = 0; }
                memcpy(out, e->data + (size_t)first * 2048u, (size_t)count * 2048u);
            }
            pthread_mutex_unlock(&g_lock);
            return 0;
        }
        if (e && e->state == B_LOADING) {
            if (ahead) { pthread_mutex_unlock(&g_lock); return 0; } /* (someone reads it already) */
            pthread_cond_wait(&g_cond, &g_lock);
            continue;
        }
        if (ahead && s->demand_waiting) { pthread_mutex_unlock(&g_lock); return EAGAIN; }
        e = claim_locked(s);
        if (!e) {
            if (s->cache_n == 0) { pthread_mutex_unlock(&g_lock); return ENOMEM; }
            pthread_cond_wait(&g_cond, &g_lock);
            continue;
        }
        e->index = b;
        e->state = B_LOADING;
        e->ahead = ahead;
        if (!ahead) s->demand_waiting++;
        pthread_mutex_unlock(&g_lock);

        pthread_mutex_lock(&s->dev_lock);
        uint32_t len = 0;
        const int rc = s->withdrawn ? ENODEV : read_block_dev(s, b, e->data, &len);
        pthread_mutex_unlock(&s->dev_lock);

        pthread_mutex_lock(&g_lock);
        if (!ahead) s->demand_waiting--;
        if (rc) {
            e->state = B_EMPTY;
            e->index = NO_BLOCK;
            e->ahead = 0;
        } else {
            e->state = B_READY;
            e->len = len;
            e->used = ++s->tick;
            if (ahead) {
                s->st.ahead_reads++;
            } else {
                s->st.misses++;
                memcpy(out, e->data + (size_t)first * 2048u, (size_t)count * 2048u);
            }
        }
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
        return rc;
    }
}

/* ------------------------------------------------------------------ */
/* The read ahead                                                      */
/* ------------------------------------------------------------------ */
static void *ahead_thread(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_lock);
    while (!g_helper_stop) {
        session *s = g_cur;
        if (!s || s->withdrawn || s->ahead_next >= s->ahead_until || s->ahead_next >= s->nblocks) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_cond_timedwait(&g_cond, &g_lock, &ts);
            continue;
        }
        if (s->demand_waiting) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 20 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_cond, &g_lock, &ts);
            continue;
        }
        const uint32_t b = s->ahead_next++;
        if (find_locked(s, b)) continue;
        s->refs++;
        pthread_mutex_unlock(&g_lock);
        const int rc = get_block(s, b, 1, NULL, 0, 0);
        pthread_mutex_lock(&g_lock);
        if (rc == EAGAIN && s->ahead_next == b + 1) s->ahead_next = b; /* (a read came first: this block later) */
        else if (rc && rc != EAGAIN) s->ahead_until = s->ahead_next; /* (the drive failed here: no more read ahead until the next read) */
        session_unref_locked(s);
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Connections                                                         */
/* ------------------------------------------------------------------ */
typedef struct conn {
    int sock;
    unsigned id;
    uint8_t *buf; /* BLOCK_BYTES: a reply's sectors */
} conn;

static int read_full(int fd, void *buf, size_t n, unsigned timeout_ms) {
    uint8_t *p = (uint8_t *)buf;
    unsigned waited = 0;
    while (n) {
        struct pollfd pfd = {fd, POLLIN, 0};
        const int r = poll(&pfd, 1, 1000);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) {
            waited += 1000;
            if (g_helper_stop || waited >= timeout_ms) return -1;
            continue;
        }
        const ssize_t got = recv(fd, p, n, 0);
        if (got < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (got <= 0) return -1;
        p += got;
        n -= (size_t)got;
        waited = 0;
    }
    return 0;
}

static int send_full(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n) {
        const ssize_t sent = send(fd, p, n, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return -1;
        p += sent;
        n -= (size_t)sent;
    }
    return 0;
}

static int reply(conn *c, int err, uint32_t handle, uint64_t value, const void *data, uint32_t len) {
    dp_reply r;
    r.magic = DP_REP_MAGIC;
    r.err = err;
    r.handle = handle;
    r.len = len;
    r.value = value;
    if (send_full(c->sock, &r, sizeof(r)) != 0) return -1;
    return len ? send_full(c->sock, data, len) : 0;
}

static int do_open(conn *c, const dp_request *q) {
    session *s = session_get(0, 0);
    if (!s) return reply(c, ENODEV, 0, HELPER_VERSION, NULL, 0);
    uint64_t want = q->offset ? q->offset : DP_CACHE_MIB;
    if (want < DP_MIN_CACHE_MIB) want = DP_MIN_CACHE_MIB;
    if (want > DP_MAX_CACHE_MIB) want = DP_MAX_CACHE_MIB;
    pthread_mutex_lock(&g_lock);
    if ((uint32_t)want > s->cache_max) s->cache_max = (uint32_t)want; /* (only ever more: what is held stays) */
    const uint32_t cache = s->cache_max;
    pthread_mutex_unlock(&g_lock);
    char text[600];
    const int n = snprintf(text, sizeof(text), "id=%s\ntitle=%s\nsectors=%llu\nencrypted=%d\ncache_mib=%u\ntree=%llu\n", s->d.id, s->d.title,
                           (unsigned long long)s->d.sectors, s->d.encrypted ? 1 : 0, cache, (unsigned long long)(s->d.tree ? s->d.tree_len : 0));
    hlog("[DISCPLAY] %s: connection %u: PS5SX3 reads the disc (cache %u MiB)", s->d.id, c->id, cache);
    const uint32_t gen = s->gen;
    session_unref(s);
    return reply(c, 0, gen, HELPER_VERSION, text, (uint32_t)(n < (int)sizeof(text) ? n : (int)sizeof(text) - 1));
}

static int do_read(conn *c, const dp_request *q) {
    session *s = session_get(q->flags, 1);
    if (!s) return reply(c, ESTALE, 0, 0, NULL, 0);
    const uint64_t lba = q->offset;
    const uint32_t count = q->handle;
    if (count == 0 || count > DP_MAX_SECTORS || lba >= s->d.sectors || count > s->d.sectors - lba) {
        session_unref(s);
        return reply(c, EINVAL, count, 0, NULL, 0);
    }
    const uint32_t b0 = (uint32_t)(lba / DP_BLOCK_SECTORS), b1 = (uint32_t)((lba + count - 1) / DP_BLOCK_SECTORS);
    pthread_mutex_lock(&g_lock);
    s->st.requests++;
    /* the same block or the next: reading on (the read ahead follows); elsewhere: a seek (the read ahead of the old place stops) */
    const int on = s->last_block != NO_BLOCK && (b0 == s->last_block || b0 == s->last_block + 1);
    if (on) {
        if (s->ahead_next < b1 + 1) s->ahead_next = b1 + 1;
        if (s->ahead_until < b1 + 1 + DP_READ_AHEAD) s->ahead_until = b1 + 1 + DP_READ_AHEAD;
        pthread_cond_broadcast(&g_cond);
    } else {
        s->ahead_next = s->ahead_until = b1 + 1;
    }
    s->last_block = b1;
    pthread_mutex_unlock(&g_lock);

    int err = 0;
    uint32_t done = 0;
    for (uint32_t b = b0; b <= b1 && !err; b++) {
        const uint64_t from = b == b0 ? lba - (uint64_t)b * DP_BLOCK_SECTORS : 0;
        const uint64_t left = count - done;
        const uint32_t n = (uint32_t)(DP_BLOCK_SECTORS - from < left ? DP_BLOCK_SECTORS - from : left);
        err = get_block(s, b, 0, c->buf + (size_t)done * 2048u, (uint32_t)from, n);
        done += n;
    }
    if (err) {
        pthread_mutex_lock(&g_lock);
        s->st.errors++;
        const int say = s->error_lines++ < MAX_ERROR_LINES;
        /* TB18: what the drive's last failed read was (the errno tells a bad spot on the disc, EIO after the drive's own retries, from a
         * descriptor the cd driver no longer reads, ENXIO at once; the time, how long the drive tried) */
        const uint64_t fl = s->fail_lba, fms = s->fail_ms;
        const uint32_t fc = s->fail_count;
        const int fe = s->fail_err, fr = s->fail_reopened;
        pthread_mutex_unlock(&g_lock);
        if (say && err == EIO && fc)
            hlog("[DISCPLAY] %s: sectors %llu..%llu: the drive could not read them (sectors %llu..%llu did not come: errno %d, the block's read "
                 "took %llu ms%s)", s->d.id, (unsigned long long)lba, (unsigned long long)(lba + count - 1), (unsigned long long)fl,
                 (unsigned long long)(fl + fc - 1), fe, (unsigned long long)fms,
                 fr ? ", read again through a new open of the device" : "");
        else if (say)
            hlog("[DISCPLAY] %s: sectors %llu..%llu: %s", s->d.id, (unsigned long long)lba, (unsigned long long)(lba + count - 1),
                 err == ENODEV ? "the disc is out" : err == ENOMEM ? "no memory" : "the drive could not read them");
    } else {
        pthread_mutex_lock(&g_lock);
        s->st.sectors_out += count;
        pthread_mutex_unlock(&g_lock);
    }
    if (plat_now_ms() - s->last_log_ms >= STATS_EVERY_MS) log_stats(s, "so far");
    session_unref(s);
    return err ? reply(c, err, count, 0, NULL, 0) : reply(c, 0, count, lba, c->buf, count * 2048u);
}

static int do_tree(conn *c, const dp_request *q) {
    session *s = session_get(0, 0);
    if (!s) return reply(c, ENODEV, 0, 0, NULL, 0);
    int rc;
    if (!s->d.tree) {
        rc = reply(c, ENOENT, 0, 0, NULL, 0);
    } else if (q->offset > s->d.tree_len) {
        rc = reply(c, EINVAL, 0, s->d.tree_len, NULL, 0);
    } else {
        size_t n = s->d.tree_len - (size_t)q->offset;
        const size_t most = q->handle && q->handle < BLOCK_BYTES ? q->handle : BLOCK_BYTES;
        if (n > most) n = most;
        rc = reply(c, 0, (uint32_t)n, s->d.tree_len, s->d.tree + q->offset, (uint32_t)n); /* (the table does not change while published) */
    }
    session_unref(s);
    return rc;
}

static int do_stats(conn *c) {
    session *s = session_get(0, 0);
    if (!s) return reply(c, ENODEV, 0, 0, NULL, 0);
    dp_stats st;
    pthread_mutex_lock(&g_lock);
    stats_snapshot_locked(s, &st);
    const uint64_t ran = plat_now_ms() - s->start_ms;
    pthread_mutex_unlock(&g_lock);
    char line[900];
    disc_play_stats_text(&st, ran, line, sizeof(line));
    session_unref(s);
    return reply(c, 0, 0, st.requests, line, (uint32_t)strlen(line));
}

static void *conn_thread(void *arg) {
    conn *c = (conn *)arg;
    for (;;) {
        dp_request q;
        if (read_full(c->sock, &q, sizeof(q), DP_IDLE_MS) != 0) break;
        if (q.magic != DP_REQ_MAGIC || q.len != 0) break; /* (a web page's request, or another protocol: the connection goes) */
        int rc;
        switch (q.op) {
        case DP_OPEN: rc = do_open(c, &q); break;
        case DP_READ: rc = do_read(c, &q); break;
        case DP_STATS: rc = do_stats(c); break;
        case DP_TREE: rc = do_tree(c, &q); break;
        default: rc = reply(c, EINVAL, 0, 0, NULL, 0); break;
        }
        if (rc != 0) break;
    }
    close(c->sock);
    free(c->buf);
    free(c);
    pthread_mutex_lock(&g_lock);
    g_conns--;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Listening                                                           */
/* ------------------------------------------------------------------ */
static int listen_on(int port) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); /* 127.0.0.1 only */
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 16) != 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &len) == 0) g_port = ntohs(a.sin_port);
    return fd;
}

int disc_play_run(const dp_config *cfg) {
    int lfd = -1;
    const uint64_t t0 = plat_now_ms();
    while (!g_helper_stop) {
        lfd = listen_on(cfg->port);
        if (lfd >= 0) break;
        const int e = errno;
        if (plat_now_ms() - t0 >= cfg->bind_wait_ms) {
            if (cfg->spare_port > 0) lfd = listen_on(cfg->spare_port);
            if (lfd < 0) {
                hlog("[DISCPLAY] cannot listen on 127.0.0.1:%d (errno %d)%s: discs cannot be played from the drive", cfg->port, e,
                     cfg->spare_port > 0 ? " nor on the spare port" : "");
                return -1;
            }
            break;
        }
        usleep(500 * 1000);
    }
    if (lfd < 0) return 0;
    hlog("disc read service: listening on 127.0.0.1:%d (PS3 discs played from the drive)", g_port);

    pthread_t ahead;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10);
    const int ahead_ok = pthread_create(&ahead, &attr, ahead_thread, NULL) == 0;
    pthread_attr_destroy(&attr);
    if (!ahead_ok) hlog("disc read service: no thread for the read ahead");
    uint64_t rested_ms = plat_now_ms();

    while (!g_helper_stop) {
        struct pollfd pfd = {lfd, POLLIN, 0};
        const int r = poll(&pfd, 1, 1000);
        const uint64_t now = plat_now_ms();
        if (now - rested_ms >= 1000) {
            rested_ms = now;
            (void)disc_play_rest(); /* version 14: the device closed when nothing reads it, or when the disc goes out */
        }
        if (r <= 0) continue;
        const int s = accept(lfd, NULL, NULL);
        if (s < 0) continue;
#ifdef SO_NOSIGPIPE
        { const int one = 1; setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); }
#endif
        { const int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); }
        pthread_mutex_lock(&g_lock);
        const int full = g_conns >= DP_MAX_CONN;
        if (!full) g_conns++;
        const unsigned id = ++g_conn_serial;
        pthread_mutex_unlock(&g_lock);
        if (full) { hlog("disc read service: %d connections already: connection %u closed", DP_MAX_CONN, id); close(s); continue; }
        conn *c = (conn *)calloc(1, sizeof(conn));
        uint8_t *buf = (uint8_t *)malloc(BLOCK_BYTES);
        pthread_t t;
        int rc = -1;
        if (c && buf) {
            c->sock = s;
            c->id = id;
            c->buf = buf;
            pthread_attr_init(&attr);
            pthread_attr_setstacksize(&attr, 256u << 10);
            rc = pthread_create(&t, &attr, conn_thread, c);
            pthread_attr_destroy(&attr);
        }
        if (rc != 0) {
            hlog("disc read service: no %s for connection %u", c && buf ? "thread" : "memory", id);
            close(s);
            free(c);
            free(buf);
            pthread_mutex_lock(&g_lock);
            g_conns--;
            pthread_mutex_unlock(&g_lock);
            continue;
        }
        pthread_detach(t);
    }
    close(lfd);
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
    if (ahead_ok) pthread_join(ahead, NULL);
    for (int i = 0; i < 50 && g_conns > 0; i++) usleep(100 * 1000);
    hlog("disc read service: stopped");
    g_port = 0;
    return 0;
}
