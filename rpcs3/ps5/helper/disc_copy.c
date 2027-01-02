/* PS5SX3 Helper: copying a disc's files (see disc_copy.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "disc_copy.h"
#include "helper.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum { kCopyBuf = COPY_WRITE, kDiscRead = COPY_DISC_READ };
_Static_assert(kCopyBuf % kDiscRead == 0 && kDiscRead % 2048 == 0, "whole disc sectors in each pread, whole preads in the buffer");
static uint8_t g_buf[kCopyBuf];

int path_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

int path_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static int skip_top(const char *name) { return strcasecmp(name, "PS3_UPDATE") == 0; }

int copy_skipped_path(const char *rel) { return strncasecmp(rel, "PS3_UPDATE/", 11) == 0; }

/* The disc's mount, read (the host tests put a pread of their own here that fails or takes the disc out where they want). */
#ifdef DISC_COPY_TEST_HOOKS
ssize_t test_disc_pread(int fd, void *buf, size_t n, off_t off);
#define disc_pread test_disc_pread
#else
#define disc_pread pread
#endif

/* An entry of the disc's mount that does not read (TB14.2: the mount gone after a read error): the disc out, or an error. Never skipped:
 * a skipped entry made a copy that missed files "done". */
static int entry_failed(copy_job *j, const char *what, const char *path, int err) {
    snprintf(j->why, sizeof(j->why), "%s(%s): errno %d", what, path, err);
    return j->disc_gone && j->disc_gone(j->ctx) ? COPY_DISC_OUT : COPY_FAILED;
}

static int tally_dir(const char *src, const char *dst, int top, copy_job *j) {
    DIR *d = opendir(src);
    if (!d) {
        snprintf(j->why, sizeof(j->why), "opendir(%s): errno %d", src, errno);
        return -1;
    }
    struct dirent *e;
    int rc = 0;
    for (;;) {
        errno = 0;
        if ((e = readdir(d)) == NULL) {
            if (errno) { snprintf(j->why, sizeof(j->why), "readdir(%s): errno %d", src, errno); rc = -1; }
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[1024], t[1024];
        snprintf(s, sizeof(s), "%s/%s", src, e->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, e->d_name);
        struct stat st;
        if (stat(s, &st) != 0) {
            snprintf(j->why, sizeof(j->why), "stat(%s): errno %d", s, errno);
            rc = -1;
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            if (top && skip_top(e->d_name)) continue;
            if ((rc = tally_dir(s, t, 0, j)) != 0) break;
        } else if (S_ISREG(st.st_mode)) {
            j->files++;
            j->bytes += (uint64_t)st.st_size;
            if ((uint64_t)st.st_size > j->largest) j->largest = (uint64_t)st.st_size;
            struct stat dt;
            if (stat(t, &dt) == 0 && S_ISREG(dt.st_mode) && dt.st_size == st.st_size) j->already += (uint64_t)st.st_size;
        }
    }
    closedir(d);
    return rc;
}

int copy_tally(const char *src, const char *dst, copy_job *j) {
    j->bytes = j->files = j->already = j->largest = 0;
    return tally_dir(src, dst, 1, j);
}

/* A pread of the disc's mount failed (TB14.2: an EIO, then the drive's profile 0 and the mount gone within seconds while the helper read
 * the same place again four times). The mount is not hammered: the piece is asked of the drive itself (read_failed: a raw READ(12), the
 * drive's sense logged); when that does not give it, a pause and one more read of the mount. 1 when `buf` holds the piece. */
static int read_rescue(copy_job *j, int in, const char *src, uint8_t *buf, size_t want, uint64_t at, int err, int *rc) {
    if (j->read_failed && j->read_failed(j->ctx, src, at, buf, want, err)) {
        j->raw_rescues++;
        hlog("read(%s) at %llu: the drive's own read gave the piece; the copy goes on", src, (unsigned long long)at);
        return 1;
    }
    if (j->disc_gone && j->disc_gone(j->ctx)) { *rc = COPY_DISC_OUT; return 0; }
    usleep(1000 * 1000);
    const ssize_t got = disc_pread(in, buf, want, (off_t)at);
    if (got == (ssize_t)want) {
        hlog("read(%s) at %llu: read on the second try", src, (unsigned long long)at);
        return 1;
    }
    const int err2 = got < 0 ? errno : 0;
    hlog("read(%s) at %llu: failed again (errno %d)", src, (unsigned long long)at, err2);
    *rc = j->disc_gone && j->disc_gone(j->ctx) ? COPY_DISC_OUT : COPY_FAILED;
    return 0;
}

/* Where a cut-off copy of a file is taken up (TB14.2): its size rounded down to 1 MiB (whole sectors: a disc file starts on a sector),
 * when the 64 KiB before that point are the disc's; 0 otherwise. */
static uint64_t resume_point(int in, const char *dst, uint64_t have, uint64_t size) {
    const uint64_t at = have / kCopyBuf * kCopyBuf;
    if (at == 0 || at >= size || at % 2048) return 0;
    const int fd = open(dst, O_RDONLY);
    if (fd < 0) return 0;
    static uint8_t mine[kDiscRead];
    const ssize_t a = pread(fd, mine, kDiscRead, (off_t)(at - kDiscRead));
    close(fd);
    if (a != kDiscRead) return 0;
    const ssize_t b = disc_pread(in, g_buf, kDiscRead, (off_t)(at - kDiscRead));
    if (b != kDiscRead) return at; /* (the disc did not answer: what was written came from it) */
    return memcmp(mine, g_buf, kDiscRead) == 0 ? at : 0;
}

/* One file; a file already there with the same size is left (a copy taken up again); one cut off is taken up where it stopped. */
static int copy_file(const char *src, const char *dst, uint64_t size, copy_job *j) {
    struct stat dst_st;
    int have = stat(dst, &dst_st) == 0 && S_ISREG(dst_st.st_mode);
    if (have && (uint64_t)dst_st.st_size == size) {
        j->done += size;
        j->files_done++;
        if (j->progress) j->progress(j->ctx, j->done, j->bytes);
        return COPY_OK;
    }
    if (j->mount_write) { /* version 29: a file the sectors wrote decrypted is not taken up with the mount's ciphertext */
        const int m = j->mount_write(j->ctx, dst);
        if (m < 0) {
            snprintf(j->why, sizeof(j->why), "%s: the copy's done list cannot be written", dst);
            return COPY_FAILED;
        }
        if (m > 0) have = 0;
    }
    const int in = open(src, O_RDONLY);
    if (in < 0) return entry_failed(j, "open", src, errno);
    uint64_t off = have && (uint64_t)dst_st.st_size < size ? resume_point(in, dst, (uint64_t)dst_st.st_size, size) : 0;
    const int out = open(dst, off ? O_WRONLY : O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0 || (off && (ftruncate(out, (off_t)off) != 0 || lseek(out, (off_t)off, SEEK_SET) != (off_t)off))) {
        snprintf(j->why, sizeof(j->why), "create(%s): errno %d", dst, errno);
        if (out >= 0) close(out);
        close(in);
        return COPY_FAILED;
    }
    if (off) {
        hlog("taking up %s at %.1f of %.1f MiB", src, (double)off / 1048576.0, (double)size / 1048576.0);
        j->resumed += off;
        j->done += off;
    }
    /* The disc in preads of 64 KiB (each at a whole sector of the file: a disc file starts on a sector), gathered into 1 MiB, which is
     * written and told as progress. */
    int rc = COPY_OK;
    while (off < size) {
        if (g_helper_stop || g_copy_cancel) { rc = COPY_STOPPED; break; }
        const size_t batch = size - off < kCopyBuf ? (size_t)(size - off) : kCopyBuf;
        size_t filled = 0;
        while (filled < batch) {
            const size_t want = batch - filled < kDiscRead ? batch - filled : kDiscRead;
            const uint64_t at = off + filled;
            ssize_t got = disc_pread(in, g_buf + filled, want, (off_t)at);
            j->preads++;
            if (want > j->largest_pread) j->largest_pread = (uint32_t)want;
            if (got <= 0) {
                const int err = got < 0 ? errno : 0;
                hlog("read(%s) at %llu: errno %d", src, (unsigned long long)at, err);
                j->read_errors++;
                if (!read_rescue(j, in, src, g_buf + filled, want, at, err, &rc)) {
                    snprintf(j->why, sizeof(j->why), "%s: stopped at %llu of %llu bytes (errno %d)", src, (unsigned long long)at,
                             (unsigned long long)size, err);
                    break;
                }
                got = (ssize_t)want;
            }
            filled += (size_t)got;
            j->read_bytes += (uint64_t)got;
        }
        const uint8_t *p = g_buf;
        size_t todo = rc == COPY_OK ? filled : 0;
        while (todo > 0) {
            const ssize_t w = write(out, p, todo);
            if (w < 0) {
                snprintf(j->why, sizeof(j->why), "write(%s): errno %d", dst, errno);
                rc = COPY_FAILED;
                break;
            }
            p += w;
            todo -= (size_t)w;
        }
        if (rc) break;
        off += filled;
        j->done += filled;
        if (j->progress) j->progress(j->ctx, j->done, j->bytes);
    }
    close(in);
    if (close(out) != 0 && rc == COPY_OK) {
        snprintf(j->why, sizeof(j->why), "close(%s): errno %d", dst, errno);
        rc = COPY_FAILED;
    }
    if (rc == COPY_OK) j->files_done++;
    return rc;
}

static int copy_dir(const char *src, const char *dst, int top, copy_job *j) {
    if (mkdir(dst, 0777) != 0 && errno != EEXIST) {
        snprintf(j->why, sizeof(j->why), "mkdir(%s): errno %d", dst, errno);
        return COPY_FAILED;
    }
    DIR *d = opendir(src);
    if (!d) return entry_failed(j, "opendir", src, errno);
    struct dirent *e;
    int rc = COPY_OK;
    while (rc == COPY_OK) {
        errno = 0;
        if ((e = readdir(d)) == NULL) {
            if (errno) rc = entry_failed(j, "readdir", src, errno);
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[1024], t[1024];
        snprintf(s, sizeof(s), "%s/%s", src, e->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, e->d_name);
        struct stat st;
        if (stat(s, &st) != 0) { rc = entry_failed(j, "stat", s, errno); break; }
        if (S_ISDIR(st.st_mode)) {
            if (top && skip_top(e->d_name)) { hlog("not copied: %s (the console update the disc carries)", e->d_name); continue; }
            rc = copy_dir(s, t, 0, j);
        } else if (S_ISREG(st.st_mode)) {
            rc = copy_file(s, t, (uint64_t)st.st_size, j);
        }
        if (rc == COPY_OK && (g_helper_stop || g_copy_cancel)) rc = COPY_STOPPED;
    }
    closedir(d);
    return rc;
}

int copy_tree(const char *src, const char *dst, copy_job *j) {
    j->done = 0;
    j->read_bytes = 0;
    j->preads = 0;
    j->largest_pread = 0;
    j->files_done = j->resumed = 0;
    j->read_errors = j->raw_rescues = 0;
    j->why[0] = 0;
    const int rc = copy_dir(src, dst, 1, j);
    if (rc != COPY_OK) return rc;
    /* TB14.2: what was copied is what the tally found, or it is not done (a mount that went away part way showed fewer files) */
    if (j->files_done != j->files || j->done != j->bytes) {
        snprintf(j->why, sizeof(j->why), "the copy is short: %llu of %llu files, %llu of %llu bytes", (unsigned long long)j->files_done,
                 (unsigned long long)j->files, (unsigned long long)j->done, (unsigned long long)j->bytes);
        return j->disc_gone && j->disc_gone(j->ctx) ? COPY_DISC_OUT : COPY_SHORT;
    }
    return COPY_OK;
}

/* ==================================================================== */
/* Version 9: the copy from the disc's sectors (disc_copy.h)            */
/* ==================================================================== */
enum {
    kWinSectors = 512,    /* 1 MiB: one pread of the disc's device */
    kRawPiece = 32,       /* 64 KiB: what a failed pread is read again in (READ(12) through the pass device takes no more) */
    kRawFds = 8,          /* files written at once (a file's extents may lie between another's) */
    kRawSample = 64,      /* files compared with the mount after the copy (all of them when one of these is not the mount's) */
    kRawCheck = 64 << 10, /* bytes compared at each end of a file */
};
enum { RM_LEFT, RM_SKIP, RM_EMPTY, RM_ORDER, RM_FILE, RM_INLINE }; /* to the mount; complete; empty; extents in the disc's order; in the
                                                                * file's; version 16, no mount: its data in its entry */

typedef struct {
    char *rel;          /* the mount's path, relative to its root */
    uint64_t size;      /* the mount's size */
    const raw_file *f;  /* its place on the disc */
    uint64_t from;      /* where this run writes it from */
    uint64_t at;        /* written up to */
    uint32_t first_lba; /* its first sector (the order things are read in) */
    int slot;           /* its open file (-1: none) */
    uint8_t mode;
    uint8_t touched;    /* this run wrote into it */
    uint8_t noted;      /* version 29: in the done list (the plan's `note`) before this run wrote into it */
    const char *left;   /* RM_LEFT: why */
} rawent;

typedef struct { uint32_t lba, ent; uint64_t off, len; } rawpiece;

typedef struct {
    const raw_plan *p;
    copy_job *j;
    const char *src, *dst;
    rawent *e;
    size_t n, cap;
    uint32_t win_lba, win_n, end_lba;
    struct { int fd; size_t ent; uint64_t used; } slot[kRawFds];
    uint64_t tick;
    int left_device; /* version 16: the plan's `leave` said so (PS5SX2's disc helper) */
} rawctx;

static const char *dev_name(const rawctx *r) { return r->p->dev && r->p->dev[0] ? r->p->dev : "/dev/cd0"; }

static uint8_t g_win[kWinSectors * 2048];
static uint8_t g_cmp_a[kRawCheck], g_cmp_b[kRawCheck];
static uint8_t g_dec[kWinSectors * 2048]; /* version 29: sectors of the window decrypted before they are written */

static uint64_t nsec(uint64_t bytes) { return (bytes + 2047) / 2048; }

/* Version 29: the sector that holds byte `off` of `f` (RAW_HOLE where it has none, and past its extents). Every extent but the last is
 * whole sectors (raw_mode), so a byte's sector is its extent's first plus its sectors in. */
static uint32_t raw_lba_at(const raw_file *f, uint64_t off) {
    uint64_t at = 0;
    for (uint32_t i = 0; i < f->next; i++) {
        const raw_ext *x = &f->ext[i];
        if (off < at + x->size) return x->lba == RAW_HOLE ? RAW_HOLE : x->lba + (uint32_t)((off - at) / 2048);
        at += x->size;
    }
    return RAW_HOLE;
}

static int raw_add(rawctx *r, const char *rel, uint64_t size) {
    if (r->n == r->cap) {
        const size_t cap = r->cap ? r->cap * 2 : 1024;
        rawent *e = (rawent *)realloc(r->e, cap * sizeof(*e));
        if (!e) return 0;
        r->e = e;
        r->cap = cap;
    }
    rawent *e = &r->e[r->n];
    memset(e, 0, sizeof(*e));
    e->rel = strdup(rel);
    if (!e->rel) return 0;
    e->size = size;
    e->slot = -1;
    r->n++;
    return 1;
}

/* The mount's folders (made in the target, as copy_dir makes them) and files, PS3_UPDATE left out at its top. Nothing of its files is read.
 * An entry that does not read is never skipped (copy_dir's rule). */
static int raw_walk(rawctx *r, const char *rel, int top) {
    char sdir[1024], ddir[1024];
    snprintf(sdir, sizeof(sdir), "%s%s%s", r->src, rel[0] ? "/" : "", rel);
    snprintf(ddir, sizeof(ddir), "%s%s%s", r->dst, rel[0] ? "/" : "", rel);
    if (mkdir(ddir, 0777) != 0 && errno != EEXIST) {
        snprintf(r->j->why, sizeof(r->j->why), "mkdir(%s): errno %d", ddir, errno);
        return COPY_FAILED;
    }
    DIR *d = opendir(sdir);
    if (!d) return entry_failed(r->j, "opendir", sdir, errno);
    int rc = COPY_OK;
    while (rc == COPY_OK) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) rc = entry_failed(r->j, "readdir", sdir, errno);
            break;
        }
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char sub[1024], s[1100];
        snprintf(sub, sizeof(sub), "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
        snprintf(s, sizeof(s), "%s/%s", r->src, sub);
        struct stat st;
        if (stat(s, &st) != 0) { rc = entry_failed(r->j, "stat", s, errno); break; }
        if (S_ISDIR(st.st_mode)) {
            if (top && skip_top(de->d_name)) continue;
            rc = raw_walk(r, sub, 0);
        } else if (S_ISREG(st.st_mode) && !raw_add(r, sub, (uint64_t)st.st_size)) {
            snprintf(r->j->why, sizeof(r->j->why), "out of memory");
            rc = COPY_FAILED;
        }
    }
    closedir(d);
    return rc;
}

/* Version 16, no mount: the table's files (PS3_UPDATE left out at its top), their folders made in the target. */
static int table_walk(rawctx *r) {
    if (mkdir(r->dst, 0777) != 0 && errno != EEXIST) {
        snprintf(r->j->why, sizeof(r->j->why), "mkdir(%s): errno %d", r->dst, errno);
        return COPY_FAILED;
    }
    for (size_t i = 0; i < r->p->nfile; i++) {
        const raw_file *f = &r->p->file[i];
        if (!f->path || !f->path[0] || copy_skipped_path(f->path)) continue;
        char dir[1100];
        snprintf(dir, sizeof(dir), "%s/%s", r->dst, f->path);
        for (char *sl = dir + strlen(r->dst) + 1; (sl = strchr(sl, '/')) != NULL; sl++) {
            *sl = 0;
            const int ok = mkdir(dir, 0777) == 0 || errno == EEXIST;
            *sl = '/';
            if (!ok) {
                snprintf(r->j->why, sizeof(r->j->why), "mkdir(%s): errno %d", dir, errno);
                return COPY_FAILED;
            }
        }
        if (!raw_add(r, f->path, f->size)) {
            snprintf(r->j->why, sizeof(r->j->why), "out of memory");
            return COPY_FAILED;
        }
        r->e[r->n - 1].f = f;
    }
    return COPY_OK;
}

void copy_tally_plan(const raw_plan *p, const char *dst, copy_job *j) {
    j->bytes = j->files = j->already = j->largest = 0;
    for (size_t i = 0; i < p->nfile; i++) {
        const raw_file *f = &p->file[i];
        if (!f->path || !f->path[0] || copy_skipped_path(f->path)) continue;
        j->files++;
        j->bytes += f->size;
        if (f->size > j->largest) j->largest = f->size;
        char t[1100];
        struct stat st;
        snprintf(t, sizeof(t), "%s/%s", dst, f->path);
        if (stat(t, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size == f->size) j->already += f->size;
    }
}

/* ---- the table's files by path ---- */
static const raw_plan *g_sort_plan;
static int cmp_exact(const void *a, const void *b) {
    return strcmp(g_sort_plan->file[*(const uint32_t *)a].path, g_sort_plan->file[*(const uint32_t *)b].path);
}
static int cmp_nocase(const void *a, const void *b) {
    return strcasecmp(g_sort_plan->file[*(const uint32_t *)a].path, g_sort_plan->file[*(const uint32_t *)b].path);
}

/* The table's file that is `rel` (`nocase`: without regard to case, and only when one file is so). */
static const raw_file *find_file(const raw_plan *p, const uint32_t *idx, const char *rel, int nocase) {
    size_t lo = 0, hi = p->nfile;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const char *m = p->file[idx[mid]].path;
        if ((nocase ? strcasecmp(m, rel) : strcmp(m, rel)) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo == p->nfile) return NULL;
    const char *m = p->file[idx[lo]].path;
    if (nocase ? strcasecmp(m, rel) : strcmp(m, rel)) return NULL;
    if (nocase && lo + 1 < p->nfile && !strcasecmp(p->file[idx[lo + 1]].path, rel)) return NULL;
    return &p->file[idx[lo]];
}

/* ---- the disc's device, through a window of 1 MiB ---- */
static int win_fill(rawctx *r, uint32_t lba) {
    copy_job *j = r->j;
    if (g_helper_stop || g_copy_cancel) return COPY_STOPPED;
    if (r->p->leave && r->p->leave(j->ctx)) {
        snprintf(j->why, sizeof(j->why), "PS5SX2's disc helper runs: the disc's device is left to it");
        r->left_device = 1;
        return COPY_MOUNT;
    }
    if (r->p->out && r->p->out(j->ctx)) {
        snprintf(j->why, sizeof(j->why), "the disc went out (the eject button, or its drive unplugged): %s left at sector %u", dev_name(r), lba);
        return COPY_DISC_OUT;
    }
    uint32_t n = r->end_lba > lba ? r->end_lba - lba : 1;
    if (n > kWinSectors) n = kWinSectors;
    r->win_n = 0;
    const size_t want = (size_t)n * 2048;
    long got = r->p->dev_read(j->ctx, g_win, want, (uint64_t)lba * 2048);
    j->dev_reads++;
    if (want > j->dev_largest) j->dev_largest = (uint32_t)want;
    if (got != (long)want) {
        j->dev_errors++;
        hlog("%s: a read of %u sector(s) at %u failed (%s %d): read again in 64 KiB pieces", dev_name(r), n, lba, got < 0 ? "errno" : "got",
             got < 0 ? errno : (int)got);
        for (uint32_t k = 0; k < n; k += kRawPiece) {
            const uint32_t c = n - k < kRawPiece ? n - k : kRawPiece, l = lba + k;
            uint8_t *b = g_win + (size_t)k * 2048;
            got = r->p->dev_read(j->ctx, b, (size_t)c * 2048, (uint64_t)l * 2048);
            j->dev_reads++;
            if (got == (long)c * 2048) continue;
            const int err = got < 0 ? errno : 0;
            if (r->p->drive_read && r->p->drive_read(j->ctx, l, c, b)) {
                j->dev_rescues++;
                hlog("%s: sectors %u..%u given by the drive's own read; the copy goes on", dev_name(r), l, l + c - 1);
                continue;
            }
            if (j->disc_gone && j->disc_gone(j->ctx)) {
                snprintf(j->why, sizeof(j->why), "%s: sectors %u..%u do not read (errno %d): the disc is out", dev_name(r), l, l + c - 1, err);
                return COPY_DISC_OUT;
            }
            usleep(1000 * 1000);
            got = r->p->dev_read(j->ctx, b, (size_t)c * 2048, (uint64_t)l * 2048);
            j->dev_reads++;
            if (got == (long)c * 2048) {
                hlog("%s: sectors %u..%u read on the second try", dev_name(r), l, l + c - 1);
                continue;
            }
            snprintf(j->why, sizeof(j->why), "%s: sectors %u..%u do not read (errno %d)", dev_name(r), l, l + c - 1, got < 0 ? errno : 0);
            return j->disc_gone && j->disc_gone(j->ctx) ? COPY_DISC_OUT : COPY_FAILED;
        }
    }
    r->win_lba = lba;
    r->win_n = n;
    j->dev_bytes += want;
    return COPY_OK;
}

/* Sector `lba` in the window: where, and how many sectors from it are there. */
static int win_get(rawctx *r, uint32_t lba, const uint8_t **at, uint32_t *avail) {
    if (!r->win_n || lba < r->win_lba || lba - r->win_lba >= r->win_n) {
        const int rc = win_fill(r, lba);
        if (rc != COPY_OK) return rc;
    }
    *at = g_win + (size_t)(lba - r->win_lba) * 2048;
    *avail = r->win_n - (lba - r->win_lba);
    return COPY_OK;
}

/* `len` bytes of a table file from `off`, from the disc's sectors (zeros where it has none). */
static int raw_file_bytes(rawctx *r, const raw_file *f, uint64_t off, uint8_t *out, size_t len) {
    uint64_t ext_at = 0;
    size_t filled = 0;
    for (uint32_t i = 0; i < f->next && filled < len; i++) {
        const raw_ext *x = &f->ext[i];
        const uint64_t ext_end = ext_at + x->size;
        while (filled < len && off + filled < ext_end) {
            const uint64_t in = off + filled - ext_at; /* (off + filled >= ext_at: the extents before were read to their end, or skipped) */
            size_t n = (size_t)(len - filled < ext_end - (off + filled) ? len - filled : ext_end - (off + filled));
            if (x->lba == RAW_HOLE) {
                memset(out + filled, 0, n);
            } else {
                const uint8_t *src;
                uint32_t avail;
                const int rc = win_get(r, x->lba + (uint32_t)(in / 2048), &src, &avail);
                if (rc != COPY_OK) return rc;
                const size_t skip = (size_t)(in % 2048);
                if (n > (size_t)avail * 2048 - skip) n = (size_t)avail * 2048 - skip;
                memcpy(out + filled, src + skip, n);
            }
            filled += n;
        }
        ext_at = ext_end;
    }
    return filled == len ? COPY_OK : COPY_FAILED;
}

/* Version 29: the same bytes as a copy decrypted as it is read writes them: each sector of the disc decrypted whole (the file's last one
 * too, of which the file holds only a part), zeros where it has none. */
static int dec_file_bytes(rawctx *r, const raw_file *f, uint64_t off, uint8_t *out, size_t len) {
    uint8_t sec[2048];
    for (size_t filled = 0; filled < len;) {
        const uint64_t at = off + filled;
        const size_t skip = (size_t)(at % 2048);
        const size_t n = len - filled < 2048 - skip ? len - filled : 2048 - skip;
        const uint32_t lba = raw_lba_at(f, at);
        if (lba == RAW_HOLE) {
            memset(out + filled, 0, n);
        } else {
            const uint8_t *src;
            uint32_t avail;
            const int rc = win_get(r, lba, &src, &avail);
            if (rc != COPY_OK) return rc;
            memcpy(sec, src, 2048);
            r->p->decrypt(r->j->ctx, lba, 1, sec);
            memcpy(out + filled, sec + skip, n);
        }
        filled += n;
    }
    return COPY_OK;
}

/* Reads for `f` are not made past its last sector. */
static void end_at_file(rawctx *r, const raw_file *f) {
    r->end_lba = 0;
    for (uint32_t x = 0; x < f->next; x++)
        if (f->ext[x].lba != RAW_HOLE && f->ext[x].lba + (uint32_t)nsec(f->ext[x].size) > r->end_lba)
            r->end_lba = f->ext[x].lba + (uint32_t)nsec(f->ext[x].size);
}

/* ---- the target files ---- */
static void ent_path(const rawctx *r, const rawent *e, char *out, size_t max) { snprintf(out, max, "%s/%s", r->dst, e->rel); }

static int slot_close(rawctx *r, int k) {
    if (r->slot[k].fd < 0) return COPY_OK;
    rawent *e = &r->e[r->slot[k].ent];
    const int rc = close(r->slot[k].fd);
    r->slot[k].fd = -1;
    e->slot = -1;
    if (rc != 0) {
        snprintf(r->j->why, sizeof(r->j->why), "close(%s/%s): errno %d", r->dst, e->rel, errno);
        return COPY_FAILED;
    }
    return COPY_OK;
}

/* Writes into entry `i` at its end (each file is written in its own order, so a file cut off holds what the disc has up to its size). */
static int ent_write(rawctx *r, size_t i, const uint8_t *data, size_t n) {
    rawent *e = &r->e[i];
    if (e->slot < 0) {
        if (r->p->decrypt && r->p->note && !e->noted && (e->mode == RM_ORDER || e->mode == RM_FILE)) {
            /* version 29: the done list holds the file before its first decrypted byte (a file it holds is never decrypted again) */
            if (r->p->note(r->j->ctx, e->f, RAW_NOTE_ADD) != 0) {
                snprintf(r->j->why, sizeof(r->j->why), "%s: the copy's done list cannot be written", e->rel);
                return COPY_FAILED;
            }
            e->noted = 1;
        }
        int k = 0;
        for (int s = 0; s < kRawFds; s++) {
            if (r->slot[s].fd < 0) { k = s; break; }
            if (r->slot[s].used < r->slot[k].used) k = s;
        }
        if (r->slot[k].fd >= 0 && slot_close(r, k) != COPY_OK) return COPY_FAILED;
        char path[1100];
        ent_path(r, e, path, sizeof(path));
        const int fd = open(path, O_WRONLY | O_CREAT, 0666);
        if (fd < 0 || ftruncate(fd, (off_t)e->at) != 0 || lseek(fd, (off_t)e->at, SEEK_SET) != (off_t)e->at) {
            snprintf(r->j->why, sizeof(r->j->why), "create(%s): errno %d", path, errno);
            if (fd >= 0) close(fd);
            return COPY_FAILED;
        }
        r->slot[k].fd = fd;
        r->slot[k].ent = i;
        e->slot = k;
        e->touched = 1;
    }
    r->slot[e->slot].used = ++r->tick;
    const int fd = r->slot[e->slot].fd;
    while (n) {
        const ssize_t w = write(fd, data, n);
        if (w <= 0) {
            snprintf(r->j->why, sizeof(r->j->why), "write(%s/%s): errno %d", r->dst, e->rel, errno);
            return COPY_FAILED;
        }
        data += w;
        n -= (size_t)w;
        e->at += (uint64_t)w;
        r->j->done += (uint64_t)w;
        r->j->raw_bytes += (uint64_t)w;
    }
    if (e->at == e->size) {
        r->j->raw_files++;
        return slot_close(r, e->slot);
    }
    return COPY_OK;
}

static uint8_t g_zero[64 << 10];

/* Bytes [off, off+len) of entry `i`, which start at sector `lba` (RAW_HOLE: zeros), written into it. */
static int ent_copy(rawctx *r, size_t i, uint32_t lba, uint64_t off, uint64_t len) {
    rawent *e = &r->e[i];
    if (off < e->at) { /* (a part written already: two extents over the same sectors) */
        if (off + len <= e->at) return COPY_OK;
        const uint64_t d = e->at - off;
        if (d % 2048) { off = UINT64_MAX; } /* (not a whole sector on: left to the mount below) */
        else {
            if (lba != RAW_HOLE) lba += (uint32_t)(d / 2048);
            off += d;
            len -= d;
        }
    }
    if (off != e->at) {
        snprintf(r->j->why, sizeof(r->j->why), "%s: its extents are not in its order at byte %llu", e->rel, (unsigned long long)off);
        return COPY_MOUNT;
    }
    uint64_t done = 0;
    while (done < len) {
        size_t m;
        int rc;
        if (lba == RAW_HOLE) {
            m = (size_t)(len - done < sizeof(g_zero) ? len - done : sizeof(g_zero));
            rc = ent_write(r, i, g_zero, m);
        } else {
            const uint8_t *src;
            uint32_t avail;
            if ((rc = win_get(r, lba + (uint32_t)(done / 2048), &src, &avail)) != COPY_OK) return rc;
            m = (size_t)avail * 2048;
            if (m > len - done) m = (size_t)(len - done);
            if (r->p->decrypt) { /* version 29: the sectors decrypted whole, then written (the file's last one in part) */
                const uint32_t ns = (uint32_t)nsec(m);
                memcpy(g_dec, src, (size_t)ns * 2048);
                r->p->decrypt(r->j->ctx, lba + (uint32_t)(done / 2048), ns, g_dec);
                src = g_dec;
            }
            rc = ent_write(r, i, src, m);
        }
        if (rc != COPY_OK) return rc;
        done += m;
        if (r->j->progress) r->j->progress(r->j->ctx, r->j->done, r->j->bytes);
    }
    return COPY_OK;
}

/* ---- the plan ---- */
/* Whether the table's file `f` can be read from the disc's sectors as the mount's file of `size` bytes; its mode, or RM_LEFT with why. */
static int raw_mode(const raw_file *f, uint64_t size, const char **why, uint32_t *first) {
    if (f->size != size) { *why = "another size in the disc's table"; return RM_LEFT; }
    if (!f->next) { *why = "its data is in its entry"; return RM_LEFT; }
    uint64_t sum = 0, prev_end = 0;
    int order = 1;
    *first = RAW_HOLE;
    for (uint32_t i = 0; i < f->next; i++) {
        const raw_ext *x = &f->ext[i];
        if (i + 1 < f->next && x->size % 2048) { *why = "an extent that is not whole sectors"; return RM_LEFT; }
        sum += x->size;
        if (x->lba == RAW_HOLE) { order = 0; continue; }
        if ((uint64_t)x->lba + nsec(x->size) >= RAW_HOLE) { *why = "sectors past any disc"; return RM_LEFT; }
        if (*first == RAW_HOLE) *first = x->lba;
        if (x->lba < prev_end) order = 0;
        prev_end = x->lba + nsec(x->size);
    }
    if (sum != size) { *why = "its extents do not hold its size"; return RM_LEFT; }
    if (*first == RAW_HOLE) *first = 0;
    return order ? RM_ORDER : RM_FILE;
}

/* A file cut off: from its size rounded down to 1 MiB when the 64 KiB before that are the disc's; 0 otherwise (or `rc` on a read error). */
static uint64_t raw_resume(rawctx *r, rawent *e, uint64_t have, int *rc) {
    const uint64_t at = have / kCopyBuf * kCopyBuf;
    *rc = COPY_OK;
    if (at == 0 || at >= e->size) return 0;
    char path[1100];
    ent_path(r, e, path, sizeof(path));
    const int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    const ssize_t a = pread(fd, g_cmp_a, kRawCheck, (off_t)(at - kRawCheck));
    close(fd);
    if (a != kRawCheck) return 0;
    /* (version 29: a copy decrypted as it is read compares the sectors decrypted) */
    if ((*rc = (r->p->decrypt ? dec_file_bytes : raw_file_bytes)(r, e->f, at - kRawCheck, g_cmp_b, kRawCheck)) != COPY_OK) return 0;
    return memcmp(g_cmp_a, g_cmp_b, kRawCheck) == 0 ? at : 0;
}

static int piece_cmp(const void *a, const void *b) {
    const rawpiece *x = (const rawpiece *)a, *y = (const rawpiece *)b;
    if (x->lba != y->lba) return x->lba < y->lba ? -1 : 1;
    if (x->ent != y->ent) return x->ent < y->ent ? -1 : 1;
    return x->off < y->off ? -1 : x->off > y->off;
}

static const rawctx *g_sort_ctx;
static int ent_lba_cmp(const void *a, const void *b) {
    const rawent *x = &g_sort_ctx->e[*(const size_t *)a], *y = &g_sort_ctx->e[*(const size_t *)b];
    return x->first_lba < y->first_lba ? -1 : x->first_lba > y->first_lba;
}

/* Compares `len` bytes at `off` of entry `i`'s copy with the mount's file (open as `in`): 1 the same, 0 not, -1 the mount did not read. */
static int ent_same(int in, int out, uint64_t off, size_t len) {
    const ssize_t a = disc_pread(in, g_cmp_a, len, (off_t)off);
    if (a != (ssize_t)len) return -1;
    const ssize_t b = pread(out, g_cmp_b, len, (off_t)off);
    return b == (ssize_t)len && memcmp(g_cmp_a, g_cmp_b, len) == 0;
}

/* Version 29, a copy decrypted as it is read: `len` bytes at `off` of entry `e`: the mount's against the disc's sectors where the table
 * places them (the mount shows the ciphertext), then the copy's against those sectors decrypted. 1 the same, 0 not, -1 not compared
 * (`rc`: the disc out, or the copy stopped). */
static int ent_same_dec(rawctx *r, const rawent *e, int in, int out, uint64_t off, size_t len, int *rc) {
    if (disc_pread(in, g_cmp_a, len, (off_t)off) != (ssize_t)len) return -1;
    int drc = raw_file_bytes(r, e->f, off, g_cmp_b, len);
    if (drc == COPY_OK && memcmp(g_cmp_a, g_cmp_b, len) != 0) return 0;
    if (drc == COPY_OK) drc = dec_file_bytes(r, e->f, off, g_cmp_b, len);
    if (drc != COPY_OK) {
        if (drc == COPY_DISC_OUT || drc == COPY_STOPPED) *rc = drc;
        return -1;
    }
    return pread(out, g_cmp_a, len, (off_t)off) == (ssize_t)len && memcmp(g_cmp_a, g_cmp_b, len) == 0;
}

/* Entry `i` against the mount: its first and last 64 KiB (all of it when smaller). 1 the same, 0 not, -1 not compared; `rc` disc out. */
static int ent_check(rawctx *r, size_t i, int *rc) {
    rawent *e = &r->e[i];
    char s[1100], t[1100];
    snprintf(s, sizeof(s), "%s/%s", r->src, e->rel);
    ent_path(r, e, t, sizeof(t));
    *rc = COPY_OK;
    const int in = open(s, O_RDONLY);
    if (in < 0) {
        if (r->j->disc_gone && r->j->disc_gone(r->j->ctx)) *rc = COPY_DISC_OUT;
        return -1;
    }
    const int out = open(t, O_RDONLY);
    int same = out < 0 ? 0 : 1;
    const size_t first = (size_t)(e->size < kRawCheck ? e->size : kRawCheck);
    if (r->p->decrypt) {
        end_at_file(r, e->f);
        if (same) same = ent_same_dec(r, e, in, out, 0, first, rc);
        if (same == 1 && e->size > kRawCheck) same = ent_same_dec(r, e, in, out, e->size - kRawCheck, kRawCheck, rc);
    } else {
        if (same) same = ent_same(in, out, 0, first);
        if (same == 1 && e->size > kRawCheck) same = ent_same(in, out, e->size - kRawCheck, kRawCheck);
    }
    if (out >= 0) close(out);
    close(in);
    if (same < 0 && r->j->disc_gone && r->j->disc_gone(r->j->ctx)) *rc = COPY_DISC_OUT;
    return same;
}

/* The files written by this run against the mount: a sample, all of them when one of it is not the same. One that is not is emptied (the
 * mount copy copies it again). */
static int raw_verify(rawctx *r) {
    size_t *w = (size_t *)malloc((r->n ? r->n : 1) * sizeof(size_t));
    if (!w) return COPY_OK;
    size_t nw = 0;
    for (size_t i = 0; i < r->n; i++)
        if (r->e[i].touched && r->e[i].at == r->e[i].size && (r->e[i].mode == RM_ORDER || r->e[i].mode == RM_FILE)) w[nw++] = i;
    g_sort_ctx = r;
    qsort(w, nw, sizeof(size_t), ent_lba_cmp); /* (the mount read in the disc's order) */
    uint8_t *done = (uint8_t *)calloc(nw ? nw : 1, 1);
    int rc = COPY_OK, all = nw <= kRawSample;
    for (int round = 0; round < 2 && rc == COPY_OK; round++) {
        if (round == 1 && (all || !r->j->mismatched)) break;
        if (round == 1) hlog("check: a file of the sample was not the mount's: every file written is compared");
        for (size_t k = 0; k < nw && rc == COPY_OK; k++) {
            const rawent *e = &r->e[w[k]];
            const int boot = !strcasecmp(e->rel, "PS3_GAME/USRDIR/EBOOT.BIN") || !strcasecmp(e->rel, "PS3_GAME/PARAM.SFO");
            if (done && done[k]) continue;
            if (round == 0 && !all && !boot && (k * kRawSample) / nw == ((k + 1) * kRawSample) / nw) continue; /* (evenly spread) */
            if (done) done[k] = 1;
            if (g_helper_stop || g_copy_cancel) { rc = COPY_STOPPED; break; }
            const int same = ent_check(r, w[k], &rc);
            r->j->checked++;
            if (same == 0) {
                r->j->mismatched++;
                char t[1100];
                ent_path(r, e, t, sizeof(t));
                hlog("check: %s is not the mount's: emptied, the mount copy copies it again", e->rel);
                if (truncate(t, 0) != 0) unlink(t);
                /* (version 29: emptied first, then off the done list: what the mount copy writes is decrypted afterwards) */
                if (e->noted && r->p->note && r->p->note(r->j->ctx, e->f, RAW_NOTE_TAKE_OFF) != 0) {
                    snprintf(r->j->why, sizeof(r->j->why), "%s: the copy's done list cannot be written", e->rel);
                    rc = COPY_FAILED;
                }
                r->j->done -= e->size < r->j->done ? e->size : r->j->done;
            } else if (same < 0 && rc == COPY_OK) {
                hlog("check: %s could not be read on the mount to compare", e->rel);
            }
        }
    }
    free(done);
    free(w);
    return rc;
}

int copy_tree_raw(const char *src, const char *dst, const raw_plan *p, copy_job *j) {
    rawctx r;
    memset(&r, 0, sizeof(r));
    r.p = p;
    r.j = j;
    r.src = src;
    r.dst = dst;
    for (int k = 0; k < kRawFds; k++) r.slot[k].fd = -1;
    j->done = 0;
    j->dev_bytes = j->dev_reads = 0;
    j->dev_largest = j->dev_errors = j->dev_rescues = 0;
    j->raw_files = j->raw_bytes = j->raw_resumed = j->left_files = j->extents = 0;
    j->checked = j->mismatched = 0;
    j->why[0] = 0;
    uint32_t *idx = (uint32_t *)malloc((p->nfile ? p->nfile : 1) * sizeof(uint32_t));
    uint32_t *idx_nc = (uint32_t *)malloc((p->nfile ? p->nfile : 1) * sizeof(uint32_t));
    rawpiece *pc = NULL;
    int rc = idx && idx_nc ? COPY_OK : COPY_FAILED;
    if (rc != COPY_OK) snprintf(j->why, sizeof(j->why), "out of memory");
    if (rc == COPY_OK) rc = src ? raw_walk(&r, "", 1) : table_walk(&r);

    /* Each of the mount's files: its place in the table (the same path, else the one path that is the same without regard to case), how
     * it reads, and what of it the target has already. */
    size_t npc = 0, nraw = 0, nleft_logged = 0;
    uint64_t resumed_files = 0;
    if (rc == COPY_OK) {
        for (size_t i = 0; i < p->nfile; i++) idx[i] = idx_nc[i] = (uint32_t)i;
        g_sort_plan = p;
        qsort(idx, p->nfile, sizeof(uint32_t), cmp_exact);
        qsort(idx_nc, p->nfile, sizeof(uint32_t), cmp_nocase);
        for (size_t i = 0; i < r.n && rc == COPY_OK; i++) {
            rawent *e = &r.e[i];
            char t[1100];
            ent_path(&r, e, t, sizeof(t));
            struct stat st;
            const int have = stat(t, &st) == 0 && S_ISREG(st.st_mode);
            if (have && (uint64_t)st.st_size == e->size) { e->mode = RM_SKIP; j->done += e->size; continue; }
            if (e->size == 0) { e->mode = RM_EMPTY; continue; }
            if (src) { /* (no mount: the entry is the table's own file already) */
                e->f = find_file(p, idx, e->rel, 0);
                if (!e->f) e->f = find_file(p, idx_nc, e->rel, 1);
            }
            if (!e->f) e->left = "not in the disc's table";
            else e->mode = (uint8_t)raw_mode(e->f, e->size, &e->left, &e->first_lba);
            if (!src && e->mode == RM_LEFT && e->f && !e->f->next && e->f->inl_lba && e->f->size == e->size && e->f->inl_off + e->size <= 2048) {
                e->mode = RM_INLINE; /* (version 16: written from its entry's sector) */
                e->first_lba = e->f->inl_lba;
                nraw++;
                continue;
            }
            if (e->mode == RM_LEFT) {
                j->left_files++;
                if (++nleft_logged <= 10) hlog("  %s: to the mount copy (%s)", e->rel, e->left);
                continue;
            }
            nraw++;
            j->extents += e->f->next;
            /* (version 29: a copy decrypted as it is read takes up only a file it began itself, or one without an encrypted sector: one
             * the mount copy began holds the ciphertext, which decrypted sectors must not follow) */
            if (have && (uint64_t)st.st_size < e->size && (!p->decrypt || (p->note && p->note(j->ctx, e->f, RAW_NOTE_ASK) == 1))) {
                end_at_file(&r, e->f);
                e->from = raw_resume(&r, e, (uint64_t)st.st_size, &rc);
                if (e->from) {
                    resumed_files++;
                    j->raw_resumed += e->from;
                    j->done += e->from;
                    hlog("taking up %s at %.1f of %.1f MiB", e->rel, (double)e->from / 1048576.0, (double)e->size / 1048576.0);
                }
            }
            e->at = e->from;
        }
    }
    if (rc == COPY_OK)
        hlog("copy: raw sectors from %s (%llu extents, %llu files; %llu complete already or empty, %llu taken up, %llu left to the mount)",
             dev_name(&r), (unsigned long long)j->extents, (unsigned long long)nraw, (unsigned long long)(r.n - nraw - j->left_files),
             (unsigned long long)resumed_files, (unsigned long long)j->left_files);
    /* version 16, no mount: what the sectors cannot give is not copied at all (nothing would copy it after) */
    if (rc == COPY_OK && !src && j->left_files) {
        for (size_t i = 0; i < r.n; i++)
            if (r.e[i].mode == RM_LEFT) {
                snprintf(j->why, sizeof(j->why), "%s cannot be read from the disc's sectors (%s), and the PS5 shows no mount of this disc", r.e[i].rel,
                         r.e[i].left ? r.e[i].left : "?");
                break;
            }
        rc = COPY_FAILED;
    }

    /* The disc's sectors are what the mount shows: the first 64 KiB of the game's executable (else of the first file) compared. */
    if (rc == COPY_OK && nraw && src) {
        size_t c = r.n;
        for (size_t i = 0; i < r.n; i++) {
            if (r.e[i].mode != RM_ORDER && r.e[i].mode != RM_FILE) continue;
            if (!strcasecmp(r.e[i].rel, "PS3_GAME/USRDIR/EBOOT.BIN")) { c = i; break; }
            if (c == r.n || r.e[i].first_lba < r.e[c].first_lba) c = i;
        }
        rawent *e = &r.e[c];
        const size_t len = (size_t)(e->size < kRawCheck ? e->size : kRawCheck);
        end_at_file(&r, e->f);
        char s[1100];
        snprintf(s, sizeof(s), "%s/%s", src, e->rel);
        const int in = open(s, O_RDONLY);
        const ssize_t a = in >= 0 ? disc_pread(in, g_cmp_a, len, 0) : -1;
        if (in >= 0) close(in);
        int drc = COPY_OK;
        if (a != (ssize_t)len) {
            if (j->disc_gone && j->disc_gone(j->ctx)) {
                snprintf(j->why, sizeof(j->why), "%s: the mount is gone", e->rel);
                rc = COPY_DISC_OUT;
            } else {
                snprintf(j->why, sizeof(j->why), "%s does not read on the mount, to compare the disc's sectors with", e->rel);
                rc = COPY_MOUNT;
            }
        } else if ((drc = raw_file_bytes(&r, e->f, 0, g_cmp_b, len)) != COPY_OK) {
            rc = drc == COPY_DISC_OUT || drc == COPY_STOPPED ? drc : COPY_MOUNT;
            if (rc == COPY_MOUNT) snprintf(j->why, sizeof(j->why), "the disc's sectors of %s do not read from %s", e->rel, dev_name(&r));
        } else if (memcmp(g_cmp_a, g_cmp_b, len) != 0) {
            snprintf(j->why, sizeof(j->why), "the disc's sectors of %s are not what the mount shows", e->rel);
            rc = COPY_MOUNT;
        } else {
            hlog("check: the disc's sectors of %s are what the mount shows", e->rel);
        }
    }

    /* Empty files; then the files whose extents are in the disc's order, all of them read in that order (one pass over the disc); then
     * the others (extents out of order, sectors not recorded), each in its own order. */
    for (size_t i = 0; i < r.n && rc == COPY_OK; i++) {
        if (r.e[i].mode != RM_EMPTY) continue;
        char t[1100];
        ent_path(&r, &r.e[i], t, sizeof(t));
        const int fd = open(t, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0 || close(fd) != 0) { snprintf(j->why, sizeof(j->why), "create(%s): errno %d", t, errno); rc = COPY_FAILED; }
    }
    for (size_t i = 0; i < r.n && rc == COPY_OK; i++) { /* version 16: files whose data is in their entry (no mount) */
        rawent *e = &r.e[i];
        if (e->mode != RM_INLINE) continue;
        const uint8_t *at;
        uint32_t avail;
        e->at = 0;
        r.end_lba = e->f->inl_lba + 1;
        if ((rc = win_get(&r, e->f->inl_lba, &at, &avail)) == COPY_OK) rc = e->size ? ent_write(&r, i, at + e->f->inl_off, (size_t)e->size) : COPY_OK;
        if (rc == COPY_OK && j->progress) j->progress(j->ctx, j->done, j->bytes);
    }
    if (rc == COPY_OK) {
        size_t cap = 0;
        for (size_t i = 0; i < r.n; i++)
            if (r.e[i].mode == RM_ORDER) cap += r.e[i].f->next;
        pc = (rawpiece *)malloc((cap ? cap : 1) * sizeof(*pc));
        if (!pc) { snprintf(j->why, sizeof(j->why), "out of memory"); rc = COPY_FAILED; }
        r.end_lba = 0;
        for (size_t i = 0; rc == COPY_OK && i < r.n; i++) {
            const rawent *e = &r.e[i];
            if (e->mode != RM_ORDER) continue;
            uint64_t off = 0;
            for (uint32_t x = 0; x < e->f->next; x++) {
                const raw_ext *ex = &e->f->ext[x];
                const uint64_t end = off + ex->size;
                if (end > e->from && ex->size) {
                    const uint64_t skip = e->from > off ? e->from - off : 0; /* (a whole number of sectors: from is a whole MiB) */
                    rawpiece *q = &pc[npc++];
                    q->lba = ex->lba + (uint32_t)(skip / 2048);
                    q->ent = (uint32_t)i;
                    q->off = off + skip;
                    q->len = ex->size - skip;
                    if (q->lba + (uint32_t)nsec(q->len) > r.end_lba) r.end_lba = q->lba + (uint32_t)nsec(q->len);
                }
                off = end;
            }
        }
        qsort(pc, npc, sizeof(*pc), piece_cmp);
        for (size_t k = 0; k < npc && rc == COPY_OK; k++) rc = ent_copy(&r, pc[k].ent, pc[k].lba, pc[k].off, pc[k].len);
    }
    for (size_t i = 0; i < r.n && rc == COPY_OK; i++) {
        rawent *e = &r.e[i];
        if (e->mode != RM_FILE) continue;
        uint64_t off = 0;
        for (uint32_t x = 0; x < e->f->next && rc == COPY_OK; x++) {
            const raw_ext *ex = &e->f->ext[x];
            const uint64_t end = off + ex->size;
            if (ex->lba != RAW_HOLE) r.end_lba = ex->lba + (uint32_t)nsec(ex->size);
            if (end > e->from) {
                const uint64_t skip = e->from > off ? e->from - off : 0;
                rc = ent_copy(&r, i, ex->lba == RAW_HOLE ? RAW_HOLE : ex->lba + (uint32_t)(skip / 2048), off + skip, ex->size - skip);
            }
            off = end;
        }
    }
    for (size_t i = 0; i < r.n && rc == COPY_OK; i++) {
        const rawent *e = &r.e[i];
        if ((e->mode == RM_ORDER || e->mode == RM_FILE || e->mode == RM_INLINE) && e->at != e->size) {
            snprintf(j->why, sizeof(j->why), "%s: %llu of %llu bytes from its extents", e->rel, (unsigned long long)e->at, (unsigned long long)e->size);
            rc = COPY_MOUNT;
        }
    }
    for (int k = 0; k < kRawFds; k++) {
        const int c = slot_close(&r, k);
        if (rc == COPY_OK) rc = c;
    }
    if (rc == COPY_OK && src) rc = raw_verify(&r);
    if (!src && rc == COPY_MOUNT) rc = r.left_device ? COPY_STOPPED : COPY_FAILED; /* (version 16: no mount to do the rest) */
    if (rc == COPY_OK && !src) {
        /* version 16, no mount: every file of the table in the target with its size */
        uint64_t whole = 0;
        for (size_t i = 0; i < r.n && rc == COPY_OK; i++) {
            char t[1100];
            struct stat st;
            ent_path(&r, &r.e[i], t, sizeof(t));
            if (stat(t, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != r.e[i].size) {
                snprintf(j->why, sizeof(j->why), "the copy is short: %s is not there with its %llu bytes", r.e[i].rel, (unsigned long long)r.e[i].size);
                rc = COPY_SHORT;
            }
            whole++;
        }
        if (rc == COPY_OK) j->files_done = whole;
    }
    if (rc == COPY_OK && j->checked)
        hlog("check: %u file(s) compared with the mount, %u not the same", j->checked, j->mismatched);
    for (size_t i = 0; i < r.n; i++) free(r.e[i].rel);
    free(r.e);
    free(pc);
    free(idx);
    free(idx_nc);
    return rc;
}

/* ---- small readers ---- */
int read_small_file(const char *path, uint8_t *buf, size_t max, size_t *got) {
    *got = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    *got = fread(buf, 1, max, f);
    fclose(f);
    return *got > 0;
}

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int sfo_get(const uint8_t *b, size_t n, const char *key, char *out, size_t max) {
    if (n < 20 || memcmp(b, "\0PSF", 4) != 0 || max == 0) return 0;
    const uint32_t kt = le32(b + 8), dt = le32(b + 12), cnt = le32(b + 16);
    for (uint32_t i = 0; i < cnt && i < 4096; i++) {
        const size_t at = 20 + (size_t)i * 16;
        if (at + 16 > n) break;
        const uint8_t *e = b + at;
        const uint32_t ko = (uint32_t)e[0] | (uint32_t)e[1] << 8;
        const uint32_t len = le32(e + 4);
        const uint32_t doff = le32(e + 12);
        if ((size_t)kt + ko >= n || (size_t)dt + doff + len > n) continue;
        if (strncmp((const char *)b + kt + ko, key, n - kt - ko) != 0) continue;
        size_t m = len < max - 1 ? len : max - 1;
        memcpy(out, b + dt + doff, m);
        out[m] = 0;
        return 1;
    }
    return 0;
}

void clean_name(const char *in, char *out, size_t max) {
    size_t o = 0;
    size_t i = 0;
    while (in[i] == ' ' || in[i] == '.') i++;
    for (; in[i] && o + 4 < max; i++) {
        const char c = in[i];
        if (c == ':' && in[i + 1] == ' ') { memcpy(out + o, " -", 2); o += 2; continue; }
        if (strchr("/\\:*?\"<>|", c) || (unsigned char)c < 32 || c == 0x7f) continue;
        out[o++] = c;
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;
    out[o] = 0;
}

/* What a key file holds, as the shelf reads a disc image's (Loader/ISO_keys.h, parse_key): the key's 16 bytes, or 32 hexadecimal digits with
 * line breaks and a UTF-8 BOM around them, "0x" before them, spaces, tabs or dashes between them. Version 32: and UTF-16 text (what Windows
 * PowerShell writes a line to a file as). */
int read_disc_key(const char *path, uint8_t key[16]) {
    uint8_t b[260];
    size_t n = 0, s = 0;
    if (!read_small_file(path, b, sizeof(b), &n) || n == sizeof(b)) return 0;
    if (n == 16) { memcpy(key, b, 16); return 1; }
    if (n > 2 && ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF))) { /* UTF-16: each digit with a 0 beside it */
        size_t o = 0;
        for (size_t i = 2; i < n; i++)
            if (b[i]) b[o++] = b[i];
        n = o;
    } else if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
        s = 3;
    }
    while (s < n && (b[s] == ' ' || b[s] == '\t' || b[s] == '\r' || b[s] == '\n')) s++;
    while (n > s && (b[n - 1] == ' ' || b[n - 1] == '\t' || b[n - 1] == '\r' || b[n - 1] == '\n' || b[n - 1] == 0)) n--;
    if (n - s > 2 && b[s] == '0' && (b[s + 1] == 'x' || b[s + 1] == 'X')) s += 2;
    unsigned digits = 0;
    for (; s < n; s++) {
        const int ch = b[s];
        const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
        if (d < 0 && (ch == ' ' || ch == '\t' || ch == '-')) continue;
        if (d < 0 || digits == 32) return 0;
        if (digits % 2) key[digits / 2] |= (uint8_t)d;
        else key[digits / 2] = (uint8_t)(d << 4);
        digits++;
    }
    return digits == 32;
}

/* Version 32: what a file that is not a key holds, for the log: its size and its kind, never what it says. */
void disc_key_look(const char *path, char *out, size_t max) {
    uint8_t b[260];
    size_t n = 0;
    unsigned hex = 0, text = 0, zero = 0;
    struct stat st;
    const long long size = stat(path, &st) == 0 ? (long long)st.st_size : -1;
    if (!read_small_file(path, b, sizeof(b), &n)) n = 0;
    for (size_t i = 0; i < n; i++) {
        hex += (b[i] >= '0' && b[i] <= '9') || (b[i] >= 'a' && b[i] <= 'f') || (b[i] >= 'A' && b[i] <= 'F');
        text += (b[i] >= 32 && b[i] < 127) || b[i] == '\r' || b[i] == '\n' || b[i] == '\t';
        zero += b[i] == 0;
    }
    snprintf(out, max, "%lld bytes, %s, %u hexadecimal digit(s) among the first %zu", size,
             n == 0 ? "nothing read" : n > 3 && !memcmp(b, "PK\3\4", 4) ? "a zip file" : n > 1 && b[0] == 0x1F && b[1] == 0x8B ? "a gzip file (an .ird?)" :
             b[0] == '<' ? "a web page" : zero == n ? "all zeros" : text == n ? "text" : "not text", hex, n);
}

/* `rel` under `dir`, each part matched without regard to case (the PS5 shows some names of a disc in lower case). 1 when it is there. */
static int find_nocase(const char *dir, const char *rel, char *out, size_t max) {
    snprintf(out, max, "%s", dir);
    const char *p = rel;
    while (*p) {
        const char *e = strchr(p, '/');
        const size_t L = e ? (size_t)(e - p) : strlen(p);
        char part[256], cand[1200];
        if (L == 0 || L >= sizeof(part)) return 0;
        memcpy(part, p, L);
        part[L] = 0;
        snprintf(cand, sizeof(cand), "%s/%s", out, part);
        if (!path_exists(cand)) {
            DIR *d = opendir(out);
            int found = 0;
            if (d) {
                struct dirent *de;
                while (!found && (de = readdir(d)) != NULL) {
                    if (strcasecmp(de->d_name, part) == 0) { snprintf(cand, sizeof(cand), "%s/%s", out, de->d_name); found = 1; }
                }
                closedir(d);
            }
            if (!found) return 0;
        }
        snprintf(out, max, "%s", cand);
        p += L;
        if (*p == '/') p++;
    }
    return 1;
}

static int executable_encrypted(const char *root) {
    char p[1200];
    if (!find_nocase(root, "PS3_GAME/USRDIR/EBOOT.BIN", p, sizeof(p))) return -1;
    uint8_t b[4] = {0};
    size_t n = 0;
    if (!read_small_file(p, b, sizeof(b), &n) || n < 4) return -1;
    const int self = b[0] == 'S' && b[1] == 'C' && b[2] == 'E' && b[3] == 0;
    const int elf = b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F';
    return self || elf ? 0 : 1;
}

int disc_executable_encrypted(const char *disc_root) { return executable_encrypted(disc_root); }
int copy_executable_encrypted(const char *folder) { return executable_encrypted(folder); }

int disc_executable_head(const char *disc_root, uint8_t head[16]) {
    char p[1200];
    size_t n = 0;
    return find_nocase(disc_root, "PS3_GAME/USRDIR/EBOOT.BIN", p, sizeof(p)) && read_small_file(p, head, 16, &n) && n == 16;
}
