/* PS5SX3 Helper (versions 16, 17): a read of a disc's device in pieces no bigger than its drive takes. Plain C, no console calls: helper_ps5.c
 * reads a cd node so, and the host tests' made-up USB drive (tools/ps5/tests/dischelper/fake_platform.c) with a limit of its own.
 *
 * A drive is asked for reads of at most `*max` bytes (1 MiB for a cd node to begin with: the PS5's own drive takes it). One that refuses a
 * read of more than 64 KiB as too big (EINVAL, E2BIG, EFBIG, ENOMEM: what a USB bridge's or umass's transfer limit gives) gets half of it
 * from then on, down to 64 KiB (the PS5's own drive's limit for a command through its pass node), said once in the log. Any other failure
 * is the read's: what came before it is returned (a short read), or -1 with errno.
 *
 * Version 17: drive_read_queued, the PS5's own drive's /dev/cd0 read in pieces of 64 KiB with DRIVE_QUEUE_DEPTH of them asked at once
 * (helper_platform.h PLAT_READ_64K_QUEUED): the cd driver has the next piece queued when one ends, so no time passes between them while
 * the helper's thread comes back for the next. The pieces are handed out in the disc's order (each reader takes the next one), so the
 * drive sees them ascending, at most DRIVE_QUEUE_DEPTH - 1 ahead. A piece that fails: what came before it is returned, or -1 with errno.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DRIVE_READ_H
#define PS5SX3_DRIVE_READ_H

#include "helper.h"

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define DRIVE_MIN_READ (64u << 10)
#define DRIVE_PIECE (64u << 10)  /* version 17: the PS5's own drive's pieces (PLAT_READ_64K, PLAT_READ_64K_QUEUED) */
#define DRIVE_QUEUE_DEPTH 4u     /* version 17: pieces asked at once (PLAT_READ_64K_QUEUED) */

/* One read of the device: what pread gives. */
typedef long (*drive_read_fn)(void *ctx, void *buf, size_t n, uint64_t off);

static inline int drive_read_too_big(int err) { return err == EINVAL || err == E2BIG || err == EFBIG || err == ENOMEM; }

/* `n` bytes at `off` into `buf` through `rd`, in pieces of at most `*max` (lowered as above; `name` for the log). The bytes read. */
static inline long drive_read_split(drive_read_fn rd, void *ctx, uint8_t *buf, size_t n, uint64_t off, uint32_t *max, const char *name) {
    size_t done = 0;
    if (*max < DRIVE_MIN_READ) *max = DRIVE_MIN_READ;
    while (done < n) {
        const size_t want = n - done < *max ? n - done : *max;
        const long got = rd(ctx, buf + done, want, off + done);
        if (got == (long)want) { done += want; continue; }
        const int err = errno;
        if (got < 0 && want > DRIVE_MIN_READ && drive_read_too_big(err)) {
            const uint32_t was = (uint32_t)want;
            *max = was / 2 >= DRIVE_MIN_READ ? was / 2 : DRIVE_MIN_READ;
            hlog("drive %s: a read of %u KiB refused (errno %d): reads of %u KiB from now on", name, was >> 10, err, *max >> 10);
            continue;
        }
        if (got > 0) return (long)(done + (size_t)got);
        errno = err;
        return done ? (long)done : -1;
    }
    return (long)done;
}

/* ---- version 17: pieces asked at once ---- */
typedef struct drive_queue {
    drive_read_fn rd;
    void *ctx;
    uint8_t *buf;
    size_t n;
    uint64_t off;
    size_t piece;
    unsigned pieces;
    unsigned next;     /* the next piece to ask for (taken atomically) */
    pthread_mutex_t lock;
    unsigned bad;      /* the first piece that failed (pieces: none) */
    long bad_got;      /* what it gave */
    int bad_err;
} drive_queue;

static inline void *drive_queue_reader(void *arg) {
    drive_queue *q = (drive_queue *)arg;
    for (;;) {
        const unsigned i = __atomic_fetch_add(&q->next, 1u, __ATOMIC_SEQ_CST);
        if (i >= q->pieces) break;
        pthread_mutex_lock(&q->lock);
        const unsigned bad = q->bad;
        pthread_mutex_unlock(&q->lock);
        if (i > bad) break; /* (past a piece that failed: of no use) */
        const size_t at = (size_t)i * q->piece, want = q->n - at < q->piece ? q->n - at : q->piece;
        const long got = q->rd(q->ctx, q->buf + at, want, q->off + at);
        if (got == (long)want) continue;
        const int err = errno;
        pthread_mutex_lock(&q->lock);
        if (i < q->bad) { q->bad = i; q->bad_got = got; q->bad_err = err; }
        pthread_mutex_unlock(&q->lock);
    }
    return NULL;
}

/* `n` bytes at `off` into `buf` through `rd` (which must be callable from several threads at once: pread is), in pieces of `piece`, `depth`
 * of them asked at once (this thread and depth - 1 others; fewer when a thread does not start). The bytes read (a short read: up to the
 * first piece that failed), or -1 with errno. */
static inline long drive_read_queued(drive_read_fn rd, void *ctx, uint8_t *buf, size_t n, uint64_t off, size_t piece, unsigned depth) {
    if (!piece) piece = DRIVE_PIECE;
    if (n <= piece || depth < 2) {
        size_t done = 0;
        while (done < n) {
            const size_t want = n - done < piece ? n - done : piece;
            const long got = rd(ctx, buf + done, want, off + done);
            if (got == (long)want) { done += want; continue; }
            if (got > 0) return (long)(done + (size_t)got);
            return done ? (long)done : -1;
        }
        return (long)done;
    }
    drive_queue q;
    q.rd = rd;
    q.ctx = ctx;
    q.buf = buf;
    q.n = n;
    q.off = off;
    q.piece = piece;
    q.pieces = (unsigned)((n + piece - 1) / piece);
    q.next = 0;
    q.bad = q.pieces;
    q.bad_got = 0;
    q.bad_err = 0;
    pthread_mutex_init(&q.lock, NULL);
    if (depth > q.pieces) depth = q.pieces;
    if (depth > 16) depth = 16;
    pthread_t t[16];
    unsigned started = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 10);
    for (unsigned k = 1; k < depth; k++)
        if (pthread_create(&t[started], &attr, drive_queue_reader, &q) == 0) started++;
    pthread_attr_destroy(&attr);
    drive_queue_reader(&q);
    for (unsigned k = 0; k < started; k++) pthread_join(t[k], NULL);
    pthread_mutex_destroy(&q.lock);
    if (q.bad >= q.pieces) return (long)n;
    const size_t before = (size_t)q.bad * piece + (q.bad_got > 0 ? (size_t)q.bad_got : 0);
    if (before) return (long)before;
    errno = q.bad_err ? q.bad_err : EIO;
    return -1;
}

#endif
