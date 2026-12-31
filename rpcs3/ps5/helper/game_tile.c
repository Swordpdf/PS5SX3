/* PS5SX3 Helper, version 23: game tiles (see game_tile.h for what they do and why).
 *
 * The parts: the request files (§3.1), the ledger (§3.4), the slots' phases (§4.4), the workers (TB18.1: the files' thread for copies,
 * links, art and the staged folder; ShadowMount+'s thread for its HTTP: never SQLite), upkeep (§4.8), removal (§4.9), the start (§4.10),
 * state.txt (§3.2). Everything but the workers runs on the tile thread, from game_tile_poll; the home screen's database is touched only
 * there, through tile_share.h, one write transaction a poll at most.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "game_tile.h"
#include "helper.h"
#include "helper_platform.h"
#include "sys_quiet.h"
#include "tile_share.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "sys_calls.h"

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

#define GT_PATH_MAX 900          /* a canonical path's absolute form, at most */
#define GT_PBUF 1024             /* buffers that hold one */
#define GT_REQ_BYTES 8192        /* a request file, at most */
#define GT_REQ_PENDING 128       /* request files waiting, at most (the oldest extras: failed:busy) */
#define GT_REQ_STALE_MS 600000ll /* a request older than this at the helper's start: failed:stale */
#define GT_REQ_KEEP 32           /* req lines in state.txt */
#define GT_REQ_KEEP_MS 600000u   /* ... kept this long */
#define GT_STATE_MAX 65536       /* state.txt, at most */
#define GT_ART_MAX (16u << 20)   /* a request's PNG, at most */
#define GT_SPACE_EXTRA (1ull << 30) /* free beside the eboot.bin copy for a build or a refresh */
#define GT_GONE_MS 1800000u      /* a game missing this long (2 looks or more) on a connected volume: its tile goes */
/* TB18.1 */
#define GT_STILL_MS 10500        /* ShadowMount+ takes a title folder once its sce_sys has been still 10 s: the first scan after that */
#define GT_SCAN_IDLE_MS 1000u    /* the first scan this long after the last app closed (helper 23: 3 s), then again every second while
                                  * ShadowMount+ is busy (409: it releases the closed app's runtime) or puts it off, 30 times (23: 5 s) */
#define GT_GONE_SETTLE_MS 10000u /* a removed tile's folder gone this long, no row and no /user/app/<ID>: gone, no uninstall needed */
#define GT_RESCAN_AGAIN_MS 45000u /* no row this long after ShadowMount+ took the scan (and the one scan more at 12 s): scanned again */
#define GT_STAGE_IDLE_MS 5000u   /* the next tile's folder is staged once no app has run this long */

enum { GP_FREE, GP_FOREIGN, GP_BUILD_WAIT, GP_BUILDING, GP_WAIT_SCAN, GP_REGISTERING, GP_OK, GP_REFRESHING, GP_REMOVING };
enum { RS_HIDE, RS_WAIT_APP, RS_WAIT_SANDBOX, RS_RM_FOLDER, RS_UNINSTALL, RS_PURGE, RS_DONE };
enum { GJ_NONE, GJ_BUILD, GJ_REFRESH, GJ_SCAN, GJ_RESCAN, GJ_INFO, GJ_UNINSTALL, GJ_STAGE };
enum { GJR_OK = 0, GJR_FAIL = -1, GJR_CANCEL = -2, GJR_STOPPED = -3 };

typedef struct {
    int ph;
    char id[12];
    /* the ledger */
    char path[GT_PBUF], kind[16], key[208], title_id[12], title[128], icon[GT_PBUF], pic[GT_PBUF], req[64], eboot[64];
    long long size;
    int registered, tries;
    long long added, missing_since;
    /* this run */
    char rm_req[64];       /* the remove request that is being followed */
    char detail[12];
    uint64_t since, next;  /* the phase's start; its next step */
    int said;              /* the waits logged (30 s, 120 s, then every 10 min) */
    int job;               /* the worker holds a job of this slot */
    int cancel_release;    /* a remove came during the build: the slot is let go once the worker stops */
    int rebuild;           /* the build makes a tile again (taken over, damaged) */
    int scan_tries, rescanned, show_due, zero_looks, info_http, ghost_tries;
    uint64_t scan_ms, rows_next, check_next, refresh_next, missing_ms;
    int missing_looks;
    /* the removal */
    int rm_step, rm_tries, purges, rows_deleted;
    uint64_t rm_next, hide_next, left_ms, acc_ms;
    uint64_t folder_gone_ms, gone_next, rmf_next; /* TB18.1: its folder went then; the next look whether the tile is gone; the next removal try */
    int rmf_tries;
    char why[100];
} gt_slot;

typedef struct {
    char name[64], result[24], path[GT_PBUF];
    long long wall;
    uint64_t ms;
} gt_reqline;

static struct {
    int init, adopted;
    uint64_t start_ms;
    gt_slot s[GT_NIDS];
    int next;                 /* the ring's position (next.txt) */
    gt_reqline req[GT_REQ_KEEP];
    uint64_t req_next, big_seen_ms, label_next, label_burst_until, gone_next, refresh_gap, free_next, flags_next;
    char big_last[32];
    long long free_mb;
    int db_used;              /* this poll's write transaction is taken */
    int f_off, f_removeall, f_noplatform, f_nopurge, f_nohide, f_norefresh, f_keepmissing, f_notify, f_noquiet, f_shared, f_nostage;
    int off_said, removeall_said, quiet_said;
    /* TB18.1: the staged folder (the next tile's, made beforehand) */
    uint64_t stage_next, stage_fail_until, dirs_next;
    int stage_room_said, stage_dropped;
} G;

static const dt_config *C;
static const gt_config *GC;
static char g_state_last[GT_STATE_MAX + 1024];

/* ------------------------------------------------------------------ */
/* Small things                                                        */
/* ------------------------------------------------------------------ */
static uint64_t now_ms(void) { return C->now_ms ? C->now_ms() : plat_now_ms(); }
static int flagf(const char *name) { return C->flag ? C->flag(name) : helper_flag(name); }
static int big_app(char out[32]) {
    memset(out, 0, 32);
    const int r = C->big_app ? C->big_app(out) : plat_big_app(out);
    out[31] = 0;
    if (!r) out[0] = 0;
    return out[0] != 0;
}
static const char *gt_dir(void) { return GC->dir && GC->dir[0] ? GC->dir : GT_DIR; }
static int max_tiles(void) { return GC->max_tiles > 0 ? GC->max_tiles : GT_MAX_TILES; }
static uint64_t free_bytes(const char *p) { return GC->free_bytes ? GC->free_bytes(p) : plat_free_bytes(p); }
static const char *data_dir(void) { return g_helper_data_dir ? g_helper_data_dir : "/data"; }
static const char *mnt_dir(void) { return g_helper_mnt_dir ? g_helper_mnt_dir : "/mnt"; }

static int path_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}
static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static char *read_file(const char *path, size_t *n_out, size_t max) {
    const int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    char *b = (char *)malloc(max + 1);
    if (!b) {
        close(fd);
        return NULL;
    }
    size_t n = 0;
    while (n < max) {
        const ssize_t r = read(fd, b + n, max - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    close(fd);
    b[n] = 0;
    if (n_out) *n_out = n;
    return b;
}

static int write_file(const char *path, const void *data, size_t n, int mode) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    int ok = 1;
    for (size_t o = 0; ok && o < n;) {
        const ssize_t w = write(fd, (const char *)data + o, n - o);
        if (w <= 0) ok = 0;
        else o += (size_t)w;
    }
    (void)fchmod(fd, (mode_t)mode); /* (the umask) */
    return (close(fd) == 0 && ok) ? 0 : -1;
}

/* whole and atomic: <path>.tmp, then a rename */
static int write_atomic(const char *path, const void *data, size_t n, int mode) {
    char tmp[GT_PBUF + 16];
    if ((size_t)snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= sizeof(tmp)) return -1;
    if (write_file(tmp, data, n, mode) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* made with every permission bit (the title writes requests/); an existing one is changed only when it lacks some (requests_tick calls it
 * every second: no write to the folder's inode each time) */
static void mkdir_open(const char *p) {
    struct stat st;
    if (mkdir(p, 0777) != 0 && (stat(p, &st) != 0 || !S_ISDIR(st.st_mode) || (st.st_mode & 0777) == 0777)) return;
    chmod(p, 0777);
}

static int ends_with(const char *s, const char *suf) {
    const size_t n = strlen(s), k = strlen(suf);
    return n >= k && !strcmp(s + n - k, suf);
}

static void tile_dir(const gt_slot *t, char *out, size_t max) { snprintf(out, max, "%s/%s", C->homebrew, t->id); }
static void ledger_path(const gt_slot *t, char *out, size_t max) { snprintf(out, max, "%s/slots/%s.txt", gt_dir(), t->id); }
static int ring_of(const gt_slot *t) { return (int)(t - G.s); }

/* A field for state.txt: TAB, CR and LF become spaces; an empty one is "-". */
static size_t put_field(char *out, size_t room, const char *v) {
    if (!room) return 0;
    if (!v || !v[0]) v = "-";
    size_t k = 0;
    for (; *v && k + 1 < room; v++) out[k++] = (*v == '\t' || *v == '\r' || *v == '\n') ? ' ' : *v;
    out[k] = 0;
    return k;
}

static void notify_gt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void notify_gt(const char *fmt, ...) {
    char msg[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (G.f_notify) hnotify("%s", msg);
    else hlog("game tile: (notification not shown, flag gametile_notify) %s", msg);
}

/* "<size> <mtime>" of a title folder's eboot.bin (the worker's own look: not the disc tile's) */
static int sig_of(const char *title_dir, char *out, size_t max) {
    char p[GT_PBUF];
    struct stat st;
    snprintf(p, sizeof(p), "%s/eboot.bin", title_dir);
    if (stat(p, &st) != 0) return 0;
    snprintf(out, max, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Canonical paths (§3.0)                                              */
/* ------------------------------------------------------------------ */
/* an absolute path normalised ("//" collapsed, the trailing '/' gone); 0 for a "." or ".." part, a control byte, DEL, or more than 900 bytes */
static int norm_abs(const char *in, char *out, size_t max) {
    if (!in || in[0] != '/') return 0;
    size_t k = 0;
    for (const char *p = in; *p; p++) {
        const unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch == 0x7f) return 0;
        if (ch == '/' && k > 0 && out[k - 1] == '/') continue;
        if (k + 1 >= max || k >= GT_PATH_MAX + 1) return 0;
        out[k++] = (char)ch;
    }
    while (k > 1 && out[k - 1] == '/') k--;
    out[k] = 0;
    if (k > GT_PATH_MAX) return 0;
    for (const char *p = out + 1; *p;) { /* (the parts) */
        const char *slash = strchr(p, '/');
        const size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if ((len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!slash) break;
        p = slash + 1;
    }
    return 1;
}

int gt_expand(const char *canon, const char *root, char *out, size_t max) {
    char tmp[GT_PBUF * 2];
    if (!canon || !canon[0]) return 0;
    if (!strncmp(canon, "@root", 5)) {
        if ((canon[5] != 0 && canon[5] != '/') || !root || root[0] != '/') return 0;
        if ((size_t)snprintf(tmp, sizeof(tmp), "%s%s", root, canon + 5) >= sizeof(tmp)) return 0;
    } else if ((size_t)snprintf(tmp, sizeof(tmp), "%s", canon) >= sizeof(tmp)) {
        return 0;
    }
    return norm_abs(tmp, out, max);
}

int gt_canon(const char *in, const char *root, const char *homebrew, const char *gtdir, char *out, size_t max) {
    char abs[GT_PBUF], rt[GT_PBUF];
    if (!gt_expand(in, root, abs, sizeof(abs))) return 0;
    if (root && root[0] == '/' && norm_abs(root, rt, sizeof(rt)) && hp_under(abs, rt, 1)) {
        if ((size_t)snprintf(out, max, "@root%s", abs + strlen(rt)) >= max) return 0;
        return 1;
    }
    char tiles[GT_PBUF];
    snprintf(tiles, sizeof(tiles), "%s/PPSA993", homebrew ? homebrew : "/data/homebrew");
    const int in_data = hp_under(abs, data_dir(), 0) && strncmp(abs, tiles, strlen(tiles)) != 0 && !hp_under(abs, gtdir ? gtdir : GT_DIR, 1);
    const size_t d = hp_drive_len(abs, mnt_dir());
    if (!in_data && !(d && abs[d] == '/')) return 0;
    if ((size_t)snprintf(out, max, "%s", abs) >= max) return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Text checks                                                         */
/* ------------------------------------------------------------------ */
static int valid_title_id(const char *id) {
    if (!id || strlen(id) != 9) return 0;
    for (int i = 0; i < 4; i++)
        if (id[i] < 'A' || id[i] > 'Z') return 0;
    for (int i = 4; i < 9; i++)
        if (id[i] < '0' || id[i] > '9') return 0;
    return 1;
}

static int valid_key(const char *k) {
    const size_t n = strlen(k);
    if (n < 1 || n > 200) return 0;
    for (; *k; k++)
        if ((unsigned char)*k < 0x20 || *k == 0x7f) return 0;
    return 1;
}

/* the length of the UTF-8 character at s (1-4), 0 when it is not one */
static int utf8_len(const unsigned char *s) {
    if (s[0] < 0x80) return 1;
    int n = (s[0] & 0xE0) == 0xC0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : (s[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!n || (n == 2 && s[0] < 0xC2) || (n == 4 && s[0] > 0xF4)) return 0;
    for (int i = 1; i < n; i++)
        if ((s[i] & 0xC0) != 0x80) return 0;
    if (n == 3 && ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] >= 0xA0))) return 0;
    if (n == 4 && ((s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] >= 0x90))) return 0;
    return n;
}

/* control bytes and TAB as spaces, bad UTF-8 as '?', at most 127 bytes (whole characters), no spaces at the ends */
static void clean_title(const char *in, char *out, size_t max) {
    size_t k = 0;
    const size_t lim = max - 1 < 127 ? max - 1 : 127;
    for (const unsigned char *p = (const unsigned char *)in; *p;) {
        int n = utf8_len(p);
        if (n == 1 && (*p < 0x20 || *p == 0x7f)) {
            if (k + 1 > lim) break;
            out[k++] = ' ';
            p++;
            continue;
        }
        if (!n) {
            if (k + 1 > lim) break;
            out[k++] = '?';
            p++;
            continue;
        }
        if (k + (size_t)n > lim) break;
        memcpy(out + k, p, (size_t)n);
        k += (size_t)n;
        p += n;
    }
    out[k] = 0;
    while (k > 0 && out[k - 1] == ' ') out[--k] = 0;
    size_t lead = 0;
    while (out[lead] == ' ') lead++;
    if (lead) memmove(out, out + lead, k - lead + 1);
}

static const char *base_name(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* the game at an absolute path: 1 an image (a regular file of size > 0), 2 a folder (PS3_GAME/PARAM.SFO or PARAM.SFO), 0 none */
static int game_at(const char *abs, long long *size) {
    struct stat st;
    if (stat(abs, &st) != 0) return 0;
    if (S_ISREG(st.st_mode)) {
        if (size) *size = (long long)st.st_size;
        return st.st_size > 0 ? 1 : 0;
    }
    if (!S_ISDIR(st.st_mode)) return 0;
    char p[GT_PBUF + 32];
    snprintf(p, sizeof(p), "%s/PS3_GAME/PARAM.SFO", abs);
    if (path_exists(p)) return 2;
    snprintf(p, sizeof(p), "%s/PARAM.SFO", abs);
    return path_exists(p) ? 2 : 0;
}

/* a request's picture: a canonical path to a PNG that dt_png_ok takes, 16 MB at most; else "" */
static void art_path(const char *in, char *out, size_t max) {
    char canon[GT_PBUF], abs[GT_PBUF];
    struct stat st;
    out[0] = 0;
    if (!in || !in[0] || !gt_canon(in, C->root, C->homebrew, gt_dir(), canon, sizeof(canon)) || !gt_expand(canon, C->root, abs, sizeof(abs))) return;
    if (stat(abs, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > GT_ART_MAX || !dt_png_ok(abs)) return;
    snprintf(out, max, "%s", canon);
}

/* ------------------------------------------------------------------ */
/* state.txt's req lines                                               */
/* ------------------------------------------------------------------ */
static void req_note(const char *name, const char *result, const char *path) {
    if (!name || !name[0]) return;
    const uint64_t now = now_ms();
    gt_reqline *r = NULL;
    for (int i = 0; i < GT_REQ_KEEP; i++)
        if (G.req[i].name[0] && !strcmp(G.req[i].name, name)) r = &G.req[i];
    if (!r) { /* a free line, else the oldest */
        for (int i = 0; i < GT_REQ_KEEP && !r; i++)
            if (!G.req[i].name[0]) r = &G.req[i];
        if (!r) {
            r = &G.req[0];
            for (int i = 1; i < GT_REQ_KEEP; i++)
                if (G.req[i].ms < r->ms) r = &G.req[i];
        }
        memset(r, 0, sizeof(*r));
        snprintf(r->name, sizeof(r->name), "%s", name);
        r->wall = (long long)time(NULL);
    }
    snprintf(r->result, sizeof(r->result), "%s", result);
    if (path && path[0]) snprintf(r->path, sizeof(r->path), "%s", path);
    r->ms = now ? now : 1;
}

/* ------------------------------------------------------------------ */
/* The ledger (§3.4)                                                   */
/* ------------------------------------------------------------------ */
static int ledger_write(gt_slot *t, const char *state) {
    char *buf = (char *)malloc(8192);
    if (!buf) return -1;
    const int n = snprintf(buf, 8192,
                           "v=1\nstate=%s\npath=%s\nkind=%s\nsize=%lld\nkey=%s\ntitle_id=%s\ntitle=%s\nicon=%s\npic=%s\nreq=%s\neboot=%s\nregistered=%d\n"
                           "missing_since=%lld\ntries=%d\nadded=%lld\n",
                           state, t->path, t->kind, t->size, t->key, t->title_id, t->title, t->icon, t->pic, t->req, t->eboot, t->registered, t->missing_since,
                           t->tries, t->added);
    char p[GT_PBUF];
    ledger_path(t, p, sizeof(p));
    const int rc = n > 0 && n < 8192 ? write_atomic(p, buf, (size_t)n, 0666) : -1;
    free(buf);
    if (rc != 0) hlog("game tile: %s: its ledger %s cannot be written (errno %d)", t->id, p, errno);
    return rc;
}

/* key=value lines (CR dropped): the value of `key`, or NULL; values are copied out with snprintf */
static const char *kv(const char *text, const char *key, char *out, size_t max) {
    const size_t kl = strlen(key);
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        const char *found = NULL;
        if (len > kl && !strncmp(line, key, kl) && line[kl] == '=') found = line + kl + 1;
        if (found) { /* (the last one wins: keep looking) */
            size_t vl = len - kl - 1;
            if (vl && found[vl - 1] == '\r') vl--;
            snprintf(out, max, "%.*s", (int)vl, found);
        }
        line = end ? end + 1 : NULL;
    }
    return out;
}

static int kv_has(const char *text, const char *key) {
    const size_t kl = strlen(key);
    for (const char *line = text; line && *line;) {
        if (!strncmp(line, key, kl) && line[kl] == '=') return 1;
        line = strchr(line, '\n');
        if (line) line++;
    }
    return 0;
}

/* fields of a ledger or a marker into the slot; 1 when they make a tile (a canonical path, a key) */
static int fields_from(gt_slot *t, const char *text) {
    char v[GT_PBUF], canon[GT_PBUF];
    v[0] = 0;
    kv(text, "path", v, sizeof(v));
    if (!gt_canon(v, C->root, C->homebrew, gt_dir(), canon, sizeof(canon))) return 0;
    snprintf(t->path, sizeof(t->path), "%s", canon);
    v[0] = 0;
    kv(text, "key", v, sizeof(v));
    if (!valid_key(v)) return 0;
    snprintf(t->key, sizeof(t->key), "%s", v);
    v[0] = 0;
    kv(text, "kind", v, sizeof(v));
    snprintf(t->kind, sizeof(t->kind), "%s", (!strcmp(v, "Disc image") || !strcmp(v, "Game folder") || !strcmp(v, "Installed")) ? v : "");
    v[0] = 0;
    kv(text, "size", v, sizeof(v));
    t->size = atoll(v);
    v[0] = 0;
    kv(text, "title_id", v, sizeof(v));
    snprintf(t->title_id, sizeof(t->title_id), "%s", valid_title_id(v) ? v : "");
    v[0] = 0;
    kv(text, "title", v, sizeof(v));
    clean_title(v, t->title, sizeof(t->title));
    if (!t->title[0]) snprintf(t->title, sizeof(t->title), "%s", t->title_id[0] ? t->title_id : "PS3 game");
    v[0] = 0;
    kv(text, "icon", v, sizeof(v));
    if (!gt_canon(v, C->root, C->homebrew, gt_dir(), t->icon, sizeof(t->icon))) t->icon[0] = 0;
    v[0] = 0;
    kv(text, "pic", v, sizeof(v));
    if (!gt_canon(v, C->root, C->homebrew, gt_dir(), t->pic, sizeof(t->pic))) t->pic[0] = 0;
    v[0] = 0;
    kv(text, "req", v, sizeof(v));
    snprintf(t->req, sizeof(t->req), "%.63s", v);
    for (char *c = t->req; *c; c++)
        if ((unsigned char)*c < 0x20) *c = ' ';
    v[0] = 0;
    kv(text, "eboot", v, sizeof(v));
    snprintf(t->eboot, sizeof(t->eboot), "%.60s", v);
    v[0] = 0;
    kv(text, "registered", v, sizeof(v));
    t->registered = atoi(v) == 1;
    v[0] = 0;
    kv(text, "missing_since", v, sizeof(v));
    t->missing_since = atoll(v);
    v[0] = 0;
    kv(text, "tries", v, sizeof(v));
    t->tries = atoi(v);
    if (t->tries < 0 || t->tries > 10) t->tries = 0;
    v[0] = 0;
    kv(text, "added", v, sizeof(v));
    t->added = atoll(v);
    if (!t->added) {
        v[0] = 0;
        kv(text, "made", v, sizeof(v));
        t->added = atoll(v);
    }
    return 1;
}

static void ring_save(void) {
    char p[GT_PBUF], v[16];
    snprintf(p, sizeof(p), "%s/next.txt", gt_dir());
    const int n = snprintf(v, sizeof(v), "%d\n", G.next);
    write_atomic(p, v, (size_t)n, 0666);
}

/* ------------------------------------------------------------------ */
/* The workers                                                         */
/* ------------------------------------------------------------------ */
/* TB18.1: two threads, one job each at a time: the files' (a build, a refresh, the staged folder: up to tens of seconds) and ShadowMount+'s
 * (a scan with its busy probe, an info, an uninstall: a second at most). Helper 23 had one thread for both, so a tile's scan or info waited
 * behind another tile's build (a TB18 console: on the home screen 30.8 s after the scan, its info not asked while the next tile was made). */
enum { WK_FILES, WK_SMP, WK_N };

typedef struct {
    int type, ring, shared, noquiet, wk;
    int stage; /* GJ_BUILD: the staged folder was whole when the job was posted: it is taken (else, or when that fails, the slow way);
                * GJ_STAGE: 1 the staged folder only removed */
    char id[12];
    const dt_config *c;
    const gt_config *g;
    char dir[GT_PBUF], title_dir[GT_PBUF], root[GT_PBUF], gtdir[GT_PBUF];
    char canon[GT_PBUF], game[GT_PBUF], kind[16], key[208], title_id[12], title[128], icon[GT_PBUF], pic[GT_PBUF];
    long long size, made;
    /* the answer */
    int rc, http, linked, missed, copied, link_err, staged; /* staged: 1 the staged folder taken, -1 it could not be (stage_why) */
    uint64_t ms_exec, ms_links, ms_art, ms_all, still_ms;   /* still_ms: sce_sys has been still 10 s that much later */
    char reply[512], why[160], sig[64], used[300], stage_why[160];
} gt_job;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int running, stop, has, done;
    volatile int cancel;
    gt_job job;
} gt_worker;

static gt_worker WK[WK_N] = {{.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER},
                             {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER}};

static int wk_for(int type) { return type == GJ_BUILD || type == GJ_REFRESH || type == GJ_STAGE ? WK_FILES : WK_SMP; }

int game_tile_worker_busy(void) {
    int b = 0;
    for (int k = 0; k < WK_N; k++) {
        pthread_mutex_lock(&WK[k].mu);
        b |= WK[k].has && !WK[k].done;
        pthread_mutex_unlock(&WK[k].mu);
    }
    return b;
}

static int worker_free(int k) {
    pthread_mutex_lock(&WK[k].mu);
    const int f = !WK[k].has;
    pthread_mutex_unlock(&WK[k].mu);
    return f;
}

/* the files' worker makes or refreshes this slot's folder: stopped at its next piece */
static void cancel_files_job(const gt_slot *t) {
    pthread_mutex_lock(&WK[WK_FILES].mu);
    if (WK[WK_FILES].has && WK[WK_FILES].job.ring == ring_of(t)) WK[WK_FILES].cancel = 1;
    pthread_mutex_unlock(&WK[WK_FILES].mu);
}

/* the worker stops between its pieces: 1 cancelled (the tile thread), 2 stopped (the helper leaves, the console goes quiet, the disc tile
 * takes the copies), 0 go on */
static int w_stop(const gt_job *j) {
    if (WK[j->wk].cancel) return 1;
    if (g_helper_stop || WK[j->wk].stop || dts_stage_cancelled()) return 2;
    if (!j->noquiet && (j->g->quiet ? j->g->quiet() : sys_quiet())) return 2;
    return 0;
}
static int w_stop_rc(const gt_job *j) {
    const int s = w_stop(j);
    return s == 1 ? GJR_CANCEL : s == 2 ? GJR_STOPPED : GJR_OK;
}

/* the worker's own clocks (the tile thread's now_ms is the test's virtual one): how long its pieces took; the wall clock in ms */
static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}
static int64_t wall_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* `n` bytes, fewer only at the end of the file; -1 on an error (errno) */
static ssize_t read_full(int fd, void *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        const ssize_t r = read(fd, (char *)buf + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return -1;
        if (r == 0) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}
static int write_full(int fd, const void *buf, size_t n) {
    for (size_t o = 0; o < n;) {
        const ssize_t w = write(fd, (const char *)buf + o, n - o);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            if (w == 0) errno = EIO;
            return -1;
        }
        o += (size_t)w;
    }
    return 0;
}

/* a hash of the bytes read in 1 MiB pieces (the same pieces for the original and the copy: read_full) */
static uint64_t hash_add(uint64_t h, const unsigned char *p, size_t n) {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001b3ull;
        h ^= h >> 32;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* a copy to a new name (never into an existing file): the bytes read back are not compared (the files the tile runs go through
 * w_copy_exec, which compares them) */
static int w_copy(const gt_job *j, const char *from, const char *to, int mode) {
    const int in = open(from, O_RDONLY);
    if (in < 0) return -1;
    unlink(to);
    const int out = open(to, O_WRONLY | O_CREAT | O_EXCL, mode);
    if (out < 0) {
        close(in);
        return -1;
    }
    char *buf = (char *)malloc(1 << 20);
    int ok = buf != NULL;
    ssize_t r = 0; /* (read below only when the buffer came) */
    while (ok && (r = read_full(in, buf, 1 << 20)) > 0) {
        if (write_full(out, buf, (size_t)r) != 0) ok = 0;
        if (w_stop(j)) ok = 0;
    }
    if (r < 0) ok = 0;
    free(buf);
    close(in);
    fchmod(out, (mode_t)mode);
    if (close(out) != 0) ok = 0;
    if (!ok) unlink(to);
    return ok ? 0 : -1;
}

/* One try of w_copy_exec: 0 done, -1 failed (`why`), -2 stopped. */
static int w_copy_exec_once(const gt_job *j, const char *src, const char *dst, unsigned char *buf, char *why, size_t wn) {
    struct stat s0, s1;
    const int in = open(src, O_RDONLY);
    if (in < 0) {
        snprintf(why, wn, "it does not open (errno %d)", errno);
        return -1;
    }
    if (fstat(in, &s0) != 0 || !S_ISREG(s0.st_mode)) {
        snprintf(why, wn, "it is not a regular file");
        close(in);
        return -1;
    }
    unlink(dst);
    const int out = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0777);
    if (out < 0) {
        snprintf(why, wn, "the copy cannot be made (errno %d)", errno);
        close(in);
        return -1;
    }
    uint64_t h = 1469598103934665603ull, total = 0;
    int ok = 1, stopped = 0;
    for (;;) {
        const ssize_t n = read_full(in, buf, 1 << 20);
        if (n < 0) {
            snprintf(why, wn, "reading it failed after %llu MB (errno %d)", (unsigned long long)(total >> 20), errno);
            ok = 0;
            break;
        }
        if (n == 0) break;
        h = hash_add(h, buf, (size_t)n);
        if (write_full(out, buf, (size_t)n) != 0) {
            snprintf(why, wn, "writing the copy failed after %llu MB (errno %d)", (unsigned long long)(total >> 20), errno);
            ok = 0;
            break;
        }
        total += (uint64_t)n;
        if (w_stop(j)) {
            stopped = 1;
            ok = 0;
            break;
        }
    }
    fchmod(out, 0777); /* (every execute bit: the console's umask takes some at the open) */
    if (close(out) != 0 && ok) {
        snprintf(why, wn, "closing the copy failed (errno %d)", errno);
        ok = 0;
    }
    close(in);
    if (ok && (stat(src, &s1) != 0 || s1.st_size != s0.st_size || s1.st_mtime != s0.st_mtime || (uint64_t)s0.st_size != total)) {
        snprintf(why, wn, "it changed while it was copied (%lld bytes, %llu copied)", (long long)s0.st_size, (unsigned long long)total);
        ok = 0;
    }
    if (ok) { /* read back */
        const int rb = open(dst, O_RDONLY);
        uint64_t h2 = 1469598103934665603ull, back = 0;
        if (rb < 0) {
            snprintf(why, wn, "the copy does not open to be read back (errno %d)", errno);
            ok = 0;
        }
        while (ok) {
            const ssize_t n = read_full(rb, buf, 1 << 20);
            if (n < 0) {
                snprintf(why, wn, "reading the copy back failed after %llu MB (errno %d)", (unsigned long long)(back >> 20), errno);
                ok = 0;
                break;
            }
            if (n == 0) break;
            h2 = hash_add(h2, buf, (size_t)n);
            back += (uint64_t)n;
            if (w_stop(j)) {
                stopped = 1;
                ok = 0;
            }
        }
        if (rb >= 0) close(rb);
        if (ok && (back != total || h2 != h)) {
            snprintf(why, wn, "the copy reads back different (%llu of %llu bytes, %s)", (unsigned long long)back, (unsigned long long)total,
                     back != total ? "another size" : "other bytes");
            ok = 0;
        }
    }
    if (!ok) unlink(dst);
    return ok ? 0 : stopped ? -2 : -1;
}

/* TB18.1: a file the tile runs (eboot.bin, sce_module's), copied to `dst` (a new name) with every execute bit, read back and compared (a
 * hash of what was read against one of what reads back: the original is read once, not twice as put_exec_file does), two tries (PS5SX2
 * 171d: a copy that came out mixed crashed a tile). Helper 23 used the disc tile's put_exec_file, which said only "failed or differs":
 * `why` says what failed, with its errno (a TB18 console: 13 copies failed, the reason unknown). 0 done, -1 failed, -2 stopped. */
static int w_copy_exec(const gt_job *j, const char *src, const char *dst, char *why, size_t wn) {
    unsigned char *buf = (unsigned char *)malloc(1 << 20);
    if (!buf) {
        snprintf(why, wn, "no memory for the copy");
        return -1;
    }
    int rc = -1;
    for (int attempt = 1; attempt <= 2 && rc == -1; attempt++) {
        rc = w_copy_exec_once(j, src, dst, buf, why, wn);
        if (rc == -1) hlog("game tile: %s: the copy %s -> %s: %s (try %d of 2)", j->id, src, dst, why, attempt);
    }
    free(buf);
    if (rc == -2) snprintf(why, wn, "stopped");
    return rc;
}

/* PS5SX3's folder into the tile's: each file hard-linked; a name that is the same file already is left. Never an existing file of the
 * tile opened for writing (PS5SX3's own files are behind those links), never mirror(). Not: sce_sys*, eboot.bin, sce_module, rpcs3* (the
 * root, the pointer), ps5sx3-*, dot names. Depth 4, 50000 files (j->linked counts them, j->copied the copies).
 * `fresh` (TB18.1: a new folder, a build's or the staging's): a file is linked straight to its name (link() never writes into a file that
 * is there: EEXIST, and the careful way), its kind from readdir (lstat only when it does not say): one call a file where helper 23 made
 * five (lstat twice, unlink, link, rename: 2110 files took most of a build's 24-55 s on TB18 consoles). Else (a refresh, in place): linked
 * to <name>.gtl and renamed in. A file that does not link is copied (<name>.gtc, renamed in) and the first errno is kept for the log. */
/* Version 32: `own` as in disc_tile.c's mirror: what is not PS5SX3's own is linked or left out, never copied. */
static int w_link_tree(gt_job *j, const char *from, const char *to, int depth, int own, int fresh) {
    DIR *d = opendir(from);
    if (!d) return 1;
    int failed = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && !w_stop(j)) {
        const char *nm = e->d_name;
        if (nm[0] == '.') continue;
        if (depth == 0 && (!strncmp(nm, "sce_sys", 7) || !strcmp(nm, "eboot.bin") || !strcmp(nm, "sce_module") || !strncmp(nm, "rpcs3", 5) ||
                           !strncmp(nm, "ps5sx3-", 7)))
            continue;
        if (ends_with(nm, ".gtl") || ends_with(nm, ".gtc") || ends_with(nm, ".gtn")) continue;
        char a[GT_PBUF + 300], b[GT_PBUF + 300], tmp[GT_PBUF + 320];
        if ((size_t)snprintf(a, sizeof(a), "%s/%s", from, nm) >= sizeof(a) || (size_t)snprintf(b, sizeof(b), "%s/%s", to, nm) >= sizeof(b)) continue;
        struct stat st, sb;
        memset(&st, 0, sizeof(st));
        int kind = 0; /* 1 a folder, 2 a file (a link, a FIFO or a socket: not taken) */
        if (e->d_type == DT_DIR) kind = 1;
        else if (e->d_type == DT_REG) kind = 2;
        else if (e->d_type == DT_UNKNOWN) {
            if (lstat(a, &st) != 0) continue;
            kind = S_ISDIR(st.st_mode) ? 1 : S_ISREG(st.st_mode) ? 2 : 0;
        }
        if (depth == 0) {
            if (!st.st_ino && lstat(a, &st) != 0) continue;
            own = helper_title_part(nm, kind == 1, (long long)st.st_size);
            if (!own && stat(to, &sb) == 0 && sb.st_dev != st.st_dev) { /* another drive: nothing links */
                hlog("game tile: %s: %s/%s is not PS5SX3's: left out of the tile", j->id, from, nm);
                continue;
            }
        }
        if (kind == 1) {
            if (depth >= 4) continue;
            if (!fresh && lstat(b, &sb) == 0 && !S_ISDIR(sb.st_mode)) {
                failed++;
                continue;
            }
            mkdir_open(b);
            failed += w_link_tree(j, a, b, depth + 1, own, fresh);
            continue;
        }
        if (kind != 2) continue;
        if (++j->linked > 50000) break;
        if (fresh) {
            if (link(a, b) == 0) continue;
            if (errno != EEXIST) {
                if (!own) continue;
                if (!j->link_err) j->link_err = errno ? errno : -1;
                snprintf(tmp, sizeof(tmp), "%s.gtc", b);
                if (w_copy(j, a, tmp, 0666) == 0 && rename(tmp, b) == 0) {
                    j->copied++;
                    continue;
                }
                unlink(tmp);
                failed++;
                continue;
            }
            /* (there already: the careful way below) */
        }
        if (!st.st_ino && lstat(a, &st) != 0) continue;
        const int have_b = lstat(b, &sb) == 0;
        if (have_b && sb.st_dev == st.st_dev && sb.st_ino == st.st_ino) continue;
        if (have_b && S_ISDIR(sb.st_mode)) {
            failed++;
            continue;
        }
        snprintf(tmp, sizeof(tmp), "%s.gtl", b);
        unlink(tmp);
        if (link(a, tmp) == 0) {
            if (rename(tmp, b) == 0) continue;
            unlink(tmp);
            failed++;
            continue;
        }
        if (!own) continue;
        if (!j->link_err) j->link_err = errno ? errno : -1;
        snprintf(tmp, sizeof(tmp), "%s.gtc", b);
        if (w_copy(j, a, tmp, 0666) == 0 && rename(tmp, b) == 0) {
            j->copied++;
            continue;
        }
        unlink(tmp);
        failed++;
    }
    closedir(d);
    return failed;
}

/* What is left of a folder that did not go: "<the first thing in it> (errno N)" (that thing removed once more to learn why), "" when it
 * went meanwhile. Never follows a link. */
static void left_of(const char *dir, char *out, size_t max) {
    char p[GT_PBUF + 400];
    snprintf(p, sizeof(p), "%s", dir);
    out[0] = 0;
    for (int depth = 0; depth < 8; depth++) {
        struct stat st;
        if (lstat(p, &st) != 0) return;
        if (!S_ISDIR(st.st_mode)) {
            const int e = unlink(p) == 0 ? 0 : errno;
            snprintf(out, max, "%s (%s, errno %d)", p + strlen(dir) + (p[strlen(dir)] == '/'), e ? "it does not go" : "it went now", e);
            return;
        }
        DIR *d = opendir(p);
        if (!d) {
            snprintf(out, max, "%s (it does not open, errno %d)", p[strlen(dir)] ? p + strlen(dir) + 1 : ".", errno);
            return;
        }
        struct dirent *e;
        char next[300] = "";
        while ((e = readdir(d)) != NULL)
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
                snprintf(next, sizeof(next), "%s", e->d_name);
                break;
            }
        closedir(d);
        if (!next[0]) {
            const int r = rmdir(p) == 0 ? 0 : errno;
            snprintf(out, max, "%s (an empty folder: %s, errno %d)", p[strlen(dir)] ? p + strlen(dir) + 1 : ".", r ? "it does not go" : "it went now", r);
            return;
        }
        const size_t l = strlen(p);
        if (l + 1 + strlen(next) + 1 > sizeof(p)) return;
        snprintf(p + l, sizeof(p) - l, "/%s", next);
    }
}

/* Flag gametile_shared (experimental): eboot.bin and sce_module's files hard-linked to one copy per PS5SX3 version
 * (<gtdir>/eboot/<size>-<mtime>/), never to PPSA99303's own inode. 0 when `dst` is that link. */
static int w_shared_put(const gt_job *j, const char *rel, const char *dst) {
    char vdir[GT_PBUF + 80], src[GT_PBUF + 300], sh[GT_PBUF + 400], tmp[GT_PBUF + 420], sig[64], why[160];
    snprintf(sig, sizeof(sig), "%s", j->sig);
    for (char *c = sig; *c; c++)
        if (*c == ' ') *c = '-';
    snprintf(vdir, sizeof(vdir), "%s/eboot", j->gtdir);
    mkdir_open(vdir);
    snprintf(vdir, sizeof(vdir), "%s/eboot/%s", j->gtdir, sig);
    mkdir_open(vdir);
    snprintf(tmp, sizeof(tmp), "%s/sce_module", vdir);
    mkdir_open(tmp);
    snprintf(src, sizeof(src), "%s/%s", j->title_dir, rel);
    snprintf(sh, sizeof(sh), "%s/%s", vdir, rel);
    struct stat ss, sv;
    if (stat(src, &ss) != 0) return -1;
    if (stat(sh, &sv) != 0 || sv.st_size != ss.st_size) {
        snprintf(tmp, sizeof(tmp), "%s.gtn", sh);
        if (w_copy_exec(j, src, tmp, why, sizeof(why)) != 0 || rename(tmp, sh) != 0) {
            unlink(tmp);
            return -1;
        }
    }
    if (stat(sh, &sv) != 0 || (sv.st_dev == ss.st_dev && sv.st_ino == ss.st_ino)) return -1;
    snprintf(tmp, sizeof(tmp), "%s.gtl", dst);
    unlink(tmp);
    if (link(sh, tmp) != 0) return -1;
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* a file the tile runs, to `dst` (a new name): copied and compared (w_copy_exec), or with gametile_shared linked to the version's copy.
 * 0 done, -1 failed (`why`), -2 stopped. */
static int w_put(const gt_job *j, const char *rel, const char *dst, char *why, size_t wn) {
    char src[GT_PBUF + 300];
    snprintf(src, sizeof(src), "%s/%s", j->title_dir, rel);
    if (j->shared) {
        if (w_shared_put(j, rel, dst) == 0) return 0;
        hlog("game tile: %s: %s could not be linked to the shared copy (gametile_shared): copied", j->id, rel);
    }
    return w_copy_exec(j, src, dst, why, wn);
}

/* the marker (§3.3) in `dir`, through a temporary file and a rename */
static int w_marker_in(const gt_job *j, const char *dir, const char *sig) {
    char mk[4200], p[GT_PBUF + 40];
    const int n = snprintf(mk, sizeof(mk),
                           "ps5sx3-game-tile 1\ntile=%s\npath=%s\nkind=%s\nsize=%lld\nkey=%s\ntitle_id=%s\ntitle=%s\neboot=%s\nmade=%lld\nhelper=%d\n", j->id, j->canon,
                           j->kind, j->size, j->key, j->title_id, j->title, sig, j->made, HELPER_VERSION);
    if (n <= 0 || n > 4096) return -1;
    snprintf(p, sizeof(p), "%s/" GT_MARKER, dir);
    return write_atomic(p, mk, (size_t)n, 0666);
}
static int w_marker(const gt_job *j, const char *sig) { return w_marker_in(j, j->dir, sig); }

/* the game's art: the request's PNGs, then a folder game's own PS3_GAME/ICON0.PNG|PIC1.PNG (or ICON0.PNG|PIC1.PNG) */
static void w_art_source(const gt_job *j, const char *req, const char *name, char *out, size_t max) {
    out[0] = 0;
    char p[GT_PBUF + 40];
    struct stat st;
    if (req[0] && gt_expand(req, j->root, p, sizeof(p)) && stat(p, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size <= GT_ART_MAX && dt_png_ok(p)) {
        snprintf(out, max, "%s", p);
        return;
    }
    if (!is_dir(j->game)) return;
    snprintf(p, sizeof(p), "%s/PS3_GAME/%s", j->game, name);
    if (!dt_png_ok(p)) snprintf(p, sizeof(p), "%s/%s", j->game, name);
    if (dt_png_ok(p)) snprintf(out, max, "%s", p);
}

static void w_gone_gtn(const gt_job *j) {
    char p[GT_PBUF + 300];
    snprintf(p, sizeof(p), "%s/eboot.bin.gtn", j->dir);
    unlink(p);
    snprintf(p, sizeof(p), "%s/sce_module", j->dir);
    DIR *d = opendir(p);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (!ends_with(e->d_name, ".gtn")) continue;
        char q[GT_PBUF + 600];
        snprintf(q, sizeof(q), "%s/%s", p, e->d_name);
        unlink(q);
    }
    if (d) closedir(d);
}

/* eboot.bin and sce_module's files into j->dir (`suffix` "": their names; ".gtn": beside them, for a refresh); j->why says what failed */
static int w_exec_files(gt_job *j, const char *suffix) {
    char dst[GT_PBUF + 300], p[GT_PBUF + 40], why[160];
    const uint64_t t0 = mono_ms();
    snprintf(dst, sizeof(dst), "%s/eboot.bin%s", j->dir, suffix);
    if (w_put(j, "eboot.bin", dst, why, sizeof(why)) != 0) {
        snprintf(j->why, sizeof(j->why), "eboot.bin: %.140s", why);
        return -1;
    }
    snprintf(p, sizeof(p), "%s/sce_module", j->dir);
    mkdir_open(p);
    snprintf(p, sizeof(p), "%s/sce_module", j->title_dir);
    DIR *d = opendir(p);
    int ok = 1;
    struct dirent *e;
    while (ok && d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || ends_with(e->d_name, ".gtn")) continue;
        char rel[400], src[GT_PBUF + 400];
        struct stat st;
        snprintf(rel, sizeof(rel), "sce_module/%.300s", e->d_name);
        snprintf(src, sizeof(src), "%s/%s", j->title_dir, rel);
        if (lstat(src, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        snprintf(dst, sizeof(dst), "%s/%s%s", j->dir, rel, suffix);
        if (w_put(j, rel, dst, why, sizeof(why)) != 0) {
            ok = 0;
            snprintf(j->why, sizeof(j->why), "%.40s: %.110s", rel, why);
        }
        if (w_stop(j)) ok = 0;
    }
    if (d) closedir(d);
    j->ms_exec = mono_ms() - t0;
    return ok ? 0 : -1;
}

/* how long until `sys` (a sce_sys) has been still GT_STILL_MS (ShadowMount+ takes a title folder only then): 0 when it has */
static uint64_t still_wait_ms(const gt_job *j, const char *sys) {
    struct stat st;
    if (stat(sys, &st) != 0) return 0;
    const int64_t m = (int64_t)st.st_mtim.tv_sec * 1000 + st.st_mtim.tv_nsec / 1000000, c = (int64_t)st.st_ctim.tv_sec * 1000 + st.st_ctim.tv_nsec / 1000000;
    const int64_t w = (m > c ? m : c) + GT_STILL_MS - (j->g->wall_ms ? j->g->wall_ms() : wall_ms());
    return w <= 0 ? 0 : w > GT_STILL_MS ? (uint64_t)GT_STILL_MS : (uint64_t)w;
}

/* ------------------------------------------------------------------ */
/* The staged folder (TB18.1)                                          */
/* ------------------------------------------------------------------ */
/* A build made everything anew: the 115 MB eboot.bin copy read back, ~2110 links, the art, then sce_sys renamed in, which ShadowMount+
 * takes only once it has been still 10 s: TB18 consoles' builds took 24-55 s and their tiles came 11.8-14.8 s after the scan. So, as the
 * disc tile's staged tile (version 20) and PS5SX2's (171): while game tiles are in use and no app runs, the next tile's folder is made
 * beforehand in <gtdir>/stage/next (on /data, as the homebrew folder: it moves with a rename; outside every ShadowMount+ scan path):
 * PS5SX3's files, rpcs3-root.txt and a sce_sys with placeholders (a param.json for the spare PPSA99340, PS5SX3's icon0.png, a plain
 * pic0.dds). A build then writes only the CONTENTS of those three files (sce_sys keeps its change time: ShadowMount+ takes it at its
 * next scan) and the marker, and renames the folder to <homebrew>/<ID>: a second or two. next.ok (written last) says what it is for
 * ("<eboot size> <mtime>|<root>|copy|shared"). The cost: ~125 MB of /data while game tiles are in use. Flag gametile_nostage: none. */
static void stage_paths(const char *gtdir, char *dir, size_t dn, char *ok, size_t on) {
    snprintf(dir, dn, "%s/stage/next", gtdir);
    snprintf(ok, on, "%s/stage/next.ok", gtdir);
}

static void stage_want(const char *sig, const char *root, int shared, char *out, size_t max) {
    snprintf(out, max, "%s|%s|%s", sig, root, shared ? "shared" : "copy");
}

/* the staged folder is whole and for this PS5SX3 (its eboot.bin's size and time), root and gametile_shared: next.ok's first line says
 * so, its eboot.bin is there at that size, sce_sys has its three files and each is its own (one link: it is written over in place), no
 * marker (a take cut short). `why` says what is not so. Any thread. */
static int stage_ok(const char *gtdir, const char *sig, const char *root, int shared, char *why, size_t wn) {
    char dir[GT_PBUF + 40], okf[GT_PBUF + 40], want[GT_PBUF + 100], p[GT_PBUF + 80];
    struct stat st;
    stage_paths(gtdir, dir, sizeof(dir), okf, sizeof(okf));
    stage_want(sig, root, shared, want, sizeof(want));
    char *t = read_file(okf, NULL, 4096);
    if (!t) {
        snprintf(why, wn, "none staged");
        return 0;
    }
    char *nl = strchr(t, '\n');
    if (nl) *nl = 0;
    const int same = !strcmp(t, want);
    free(t);
    if (!same) {
        snprintf(why, wn, "the staged one is for another PS5SX3, root or way");
        return 0;
    }
    snprintf(p, sizeof(p), "%s/eboot.bin", dir);
    if (stat(p, &st) != 0 || !S_ISREG(st.st_mode) || (long long)st.st_size != atoll(sig)) {
        snprintf(why, wn, "the staged eboot.bin is missing or of another size");
        return 0;
    }
    static const char *const sysf[] = {"sce_sys/param.json", "sce_sys/icon0.png", "sce_sys/pic0.dds"};
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), "%s/%s", dir, sysf[i]);
        if (lstat(p, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
            snprintf(why, wn, "the staged %s is missing or not its own", sysf[i]);
            return 0;
        }
    }
    snprintf(p, sizeof(p), "%s/" GT_MARKER, dir);
    if (lstat(p, &st) == 0) {
        snprintf(why, wn, "the staged folder has a marker (a take cut short)");
        return 0;
    }
    return 1;
}

static void rm_local(const char *path, int depth);

/* next.ok first (nothing takes it from then on), then the folder */
static void stage_drop(const char *gtdir) {
    char dir[GT_PBUF + 40], okf[GT_PBUF + 40];
    stage_paths(gtdir, dir, sizeof(dir), okf, sizeof(okf));
    unlink(okf);
    rm_local(dir, 0);
}

/* An existing file of ours written over, in place (its folder keeps its change time); never one with another link, never through a link. */
static int write_in_place(const char *path, const void *data, size_t n) {
    const int fd = open(path, O_WRONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        close(fd);
        errno = EPERM;
        return -1;
    }
    int rc = ftruncate(fd, 0) == 0 && write_full(fd, data, n) == 0 ? 0 : -1;
    const int e = errno;
    if (close(fd) != 0) rc = -1;
    else if (rc) errno = e;
    return rc;
}

static int copy_in_place(const char *from, const char *to) {
    size_t n = 0;
    char *b = read_file(from, &n, GT_ART_MAX);
    if (!b) return -1;
    const int rc = write_in_place(to, b, n);
    free(b);
    return rc;
}

/* GJ_STAGE: the next tile's folder made (or, j->stage, only removed). */
static int w_stage(gt_job *j) {
    char okf[GT_PBUF + 40], base[GT_PBUF + 20], sys[GT_PBUF + 80], p[GT_PBUF + 120], q[GT_PBUF + 120], want[GT_PBUF + 100], left[300];
    stage_paths(j->gtdir, j->dir, sizeof(j->dir), okf, sizeof(okf));
    stage_drop(j->gtdir);
    if (j->stage) return GJR_OK;
    if (!sig_of(j->title_dir, j->sig, sizeof(j->sig))) {
        snprintf(j->why, sizeof(j->why), "PS5SX3's eboot.bin is not there");
        return GJR_FAIL;
    }
    snprintf(base, sizeof(base), "%s/stage", j->gtdir);
    mkdir_open(base);
    if (path_exists(j->dir)) {
        left_of(j->dir, left, sizeof(left));
        snprintf(j->why, sizeof(j->why), "the old one does not go: %.120s", left);
        return GJR_FAIL;
    }
    if (mkdir(j->dir, 0777) != 0) {
        snprintf(j->why, sizeof(j->why), "its folder (errno %d)", errno);
        return GJR_FAIL;
    }
    chmod(j->dir, 0777);
    int rc = GJR_OK;
    if (w_exec_files(j, "") != 0) rc = w_stop(j) ? w_stop_rc(j) : GJR_FAIL;
    if (rc == GJR_OK) {
        const uint64_t t1 = mono_ms();
        j->missed = w_link_tree(j, j->title_dir, j->dir, 0, 1, 1);
        j->ms_links = mono_ms() - t1;
        if (w_stop(j)) rc = w_stop_rc(j);
    }
    if (rc == GJR_OK) {
        char line[GT_PBUF + 4];
        const int n = snprintf(line, sizeof(line), "%s\n", j->root);
        snprintf(p, sizeof(p), "%s/rpcs3-root.txt", j->dir);
        if (write_atomic(p, line, (size_t)n, 0666) != 0) {
            snprintf(j->why, sizeof(j->why), "rpcs3-root.txt (errno %d)", errno);
            rc = GJR_FAIL;
        }
    }
    if (rc == GJR_OK) { /* the placeholders: each a file of its own */
        snprintf(sys, sizeof(sys), "%s/sce_sys", j->dir);
        mkdir_open(sys);
        /* (written over whole when taken; never PPSA99303's: the spare PPSA99340, outside every scan path) */
        static const char k_placeholder[] = "{\n  \"titleId\": \"PPSA99340\",\n  \"titleName\": \"PS5SX3 game tile (made beforehand)\"\n}\n";
        snprintf(q, sizeof(q), "%s/param.json", sys);
        int ok = write_file(q, k_placeholder, sizeof(k_placeholder) - 1, 0666) == 0;
        snprintf(p, sizeof(p), "%s/sce_sys/icon0.png", j->title_dir);
        snprintf(q, sizeof(q), "%s/icon0.png", sys);
        ok = ok && w_copy(j, p, q, 0666) == 0;
        snprintf(q, sizeof(q), "%s/pic0.dds", sys);
        ok = ok && !w_stop(j) && dt_write_plain_pic(q) == 0;
        chmod(q, 0666);
        if (!ok) {
            rc = w_stop(j) ? w_stop_rc(j) : GJR_FAIL;
            if (rc == GJR_FAIL) snprintf(j->why, sizeof(j->why), "its sce_sys placeholders (errno %d)", errno);
        }
    }
    if (rc == GJR_OK) {
        char line[GT_PBUF + 200];
        stage_want(j->sig, j->root, j->shared, want, sizeof(want));
        const int n = snprintf(line, sizeof(line), "%s\nfiles=%d\ncopied=%d\n", want, j->linked, j->copied);
        if (n <= 0 || (size_t)n >= sizeof(line) || write_atomic(okf, line, (size_t)n, 0666) != 0) {
            snprintf(j->why, sizeof(j->why), "next.ok (errno %d)", errno);
            rc = GJR_FAIL;
        }
    }
    if (rc == GJR_FAIL) stage_drop(j->gtdir); /* (stopped: left without next.ok, removed by the next staging; the helper may be leaving) */
    return rc;
}

/* The staged folder made this tile's folder (j->dir, removed already). GJR_FAIL: not taken (j->stage_why; the slow way follows). */
static int w_take_stage(gt_job *j) {
    char sdir[GT_PBUF + 40], okf[GT_PBUF + 40], sys[GT_PBUF + 80], p[GT_PBUF + 120], q[GT_PBUF + 120];
    stage_paths(j->gtdir, sdir, sizeof(sdir), okf, sizeof(okf));
    j->staged = -1;
    if (!stage_ok(j->gtdir, j->sig, j->root, j->shared, j->stage_why, sizeof(j->stage_why))) return GJR_FAIL;
    const uint64_t t0 = mono_ms();
    {
        char *t = read_file(okf, NULL, 4096), v[32] = "";
        if (t) kv(t, "files", v, sizeof(v));
        j->linked = atoi(v); /* (what the staging linked, for the log) */
        free(t);
    }
    unlink(okf); /* (taken: a take cut short is never taken again; the next staging removes it) */
    snprintf(sys, sizeof(sys), "%s/sce_sys", sdir);
    snprintf(p, sizeof(p), "%s/sce_sys/param.json", j->title_dir);
    char *pj = read_file(p, NULL, 64 << 10);
    char *out = (char *)malloc(80 << 10);
    int ok = out && dts_param_json(pj ? pj : dts_param_fallback(), j->id, j->ring, j->title, out, 80 << 10);
    free(pj);
    snprintf(q, sizeof(q), "%s/param.json", sys);
    ok = ok && write_in_place(q, out, strlen(out)) == 0;
    free(out);
    if (!ok) {
        snprintf(j->stage_why, sizeof(j->stage_why), "its param.json could not be written over (errno %d)", errno);
        stage_drop(j->gtdir);
        return GJR_FAIL;
    }
    char icon_src[GT_PBUF + 40], pic_src[GT_PBUF + 40], icon[GT_PBUF + 80], pic[GT_PBUF + 80], what[64] = "";
    w_art_source(j, j->icon, "ICON0.PNG", icon_src, sizeof(icon_src));
    w_art_source(j, j->pic, "PIC1.PNG", pic_src, sizeof(pic_src));
    snprintf(icon, sizeof(icon), "%s/icon0.png", sys);
    snprintf(pic, sizeof(pic), "%s/pic0.dds", sys);
    const int tried = icon_src[0] || pic_src[0];
    const int made = tried ? dt_make_art(icon_src[0] ? icon_src : NULL, pic_src[0] ? pic_src : NULL, icon, pic, what, sizeof(what)) : 0;
    if (w_stop(j)) {
        stage_drop(j->gtdir);
        return w_stop_rc(j);
    }
    if (tried && !(made & 1)) { /* (a picture begun and not finished: PS5SX3's own icon again, in place) */
        snprintf(p, sizeof(p), "%s/sce_sys/icon0.png", j->title_dir);
        if (copy_in_place(p, icon) != 0) {
            snprintf(j->stage_why, sizeof(j->stage_why), "its icon0.png could not be written over (errno %d)", errno);
            stage_drop(j->gtdir);
            return GJR_FAIL;
        }
    }
    if (tried && !(made & 2) && dt_write_plain_pic(pic) != 0) hlog("game tile: %s: no pic0.dds (a plain one could not be written either)", j->id);
    if (!made) snprintf(j->used, sizeof(j->used), "PS5SX3's own icon, a plain background");
    else snprintf(j->used, sizeof(j->used), "%s from %s%s", what, icon_src[0] ? icon_src : pic_src, made & 2 ? "" : " (plain background)");
    j->ms_art = mono_ms() - t0;
    if (w_marker_in(j, sdir, j->sig) != 0) {
        snprintf(j->stage_why, sizeof(j->stage_why), "the marker (errno %d)", errno);
        stage_drop(j->gtdir);
        return GJR_FAIL;
    }
    if (rename(sdir, j->dir) != 0) {
        snprintf(j->stage_why, sizeof(j->stage_why), "the rename to %s (errno %d)", j->dir, errno);
        stage_drop(j->gtdir);
        return GJR_FAIL;
    }
    chmod(j->dir, 0777);
    snprintf(sys, sizeof(sys), "%s/sce_sys", j->dir);
    j->still_ms = still_wait_ms(j, sys);
    j->staged = 1;
    return GJR_OK;
}

static int w_build(gt_job *j) {
    if (!sig_of(j->title_dir, j->sig, sizeof(j->sig))) {
        snprintf(j->why, sizeof(j->why), "PS5SX3's eboot.bin is not there");
        return GJR_FAIL;
    }
    char sys_new[GT_PBUF + 40], sys[GT_PBUF + 40], p[GT_PBUF + 80], q[GT_PBUF + 80], left[300];
    dts_rm_tree(j->c, j->dir);
    if (path_exists(j->dir)) { /* TB18.1: said (helper 23 went on to mkdir: "its folder (errno 17)") */
        left_of(j->dir, left, sizeof(left));
        snprintf(j->why, sizeof(j->why), "its old folder does not go: %.120s", left);
        return GJR_FAIL;
    }
    if (j->stage) {
        const int r = w_take_stage(j);
        if (r != GJR_FAIL) return r; /* (taken, or stopped) */
        dts_rm_tree(j->c, j->dir);   /* (a take that failed after its rename) */
    }
    if (mkdir(j->dir, 0777) != 0) {
        snprintf(j->why, sizeof(j->why), "its folder (errno %d)", errno);
        return GJR_FAIL;
    }
    chmod(j->dir, 0777);
    snprintf(sys_new, sizeof(sys_new), "%s/sce_sys.new", j->dir);
    snprintf(sys, sizeof(sys), "%s/sce_sys", j->dir);
    mkdir_open(sys_new); /* (first: a folder with it and without sce_sys is ours, half made) */
    if (w_exec_files(j, "") != 0) return w_stop(j) ? w_stop_rc(j) : GJR_FAIL;
    if (w_stop(j)) return w_stop_rc(j);
    const uint64_t t1 = mono_ms();
    j->missed = w_link_tree(j, j->title_dir, j->dir, 0, 1, 1);
    j->ms_links = mono_ms() - t1;
    if (w_stop(j)) return w_stop_rc(j);
    {
        char line[GT_PBUF + 4];
        const int n = snprintf(line, sizeof(line), "%s\n", j->root);
        snprintf(p, sizeof(p), "%s/rpcs3-root.txt", j->dir);
        if (write_atomic(p, line, (size_t)n, 0666) != 0) {
            snprintf(j->why, sizeof(j->why), "rpcs3-root.txt (errno %d)", errno);
            return GJR_FAIL;
        }
    }
    const uint64_t t2 = mono_ms();
    /* sce_sys.new: param.json, icon0.png, pic0.dds */
    snprintf(p, sizeof(p), "%s/sce_sys/param.json", j->title_dir);
    char *pj = read_file(p, NULL, 64 << 10);
    char *out = (char *)malloc(80 << 10);
    int ok = out && dts_param_json(pj ? pj : dts_param_fallback(), j->id, j->ring, j->title, out, 80 << 10);
    free(pj);
    snprintf(q, sizeof(q), "%s/param.json", sys_new);
    ok = ok && write_file(q, out, strlen(out), 0666) == 0;
    free(out);
    if (!ok) {
        snprintf(j->why, sizeof(j->why), "param.json (errno %d)", errno);
        return GJR_FAIL;
    }
    char icon_src[GT_PBUF + 40], pic_src[GT_PBUF + 40], icon[GT_PBUF + 80], pic[GT_PBUF + 80], what[64] = "";
    w_art_source(j, j->icon, "ICON0.PNG", icon_src, sizeof(icon_src));
    w_art_source(j, j->pic, "PIC1.PNG", pic_src, sizeof(pic_src));
    snprintf(icon, sizeof(icon), "%s/icon0.png", sys_new);
    snprintf(pic, sizeof(pic), "%s/pic0.dds", sys_new);
    const int made = dt_make_art(icon_src[0] ? icon_src : NULL, pic_src[0] ? pic_src : NULL, icon, pic, what, sizeof(what));
    if (w_stop(j)) return w_stop_rc(j);
    if (!(made & 1)) {
        snprintf(p, sizeof(p), "%s/sce_sys/icon0.png", j->title_dir);
        if (w_copy(j, p, icon, 0666) != 0) {
            snprintf(j->why, sizeof(j->why), "icon0.png (no art, and PS5SX3's own icon0.png does not copy)");
            return w_stop(j) ? w_stop_rc(j) : GJR_FAIL;
        }
    }
    if (!(made & 2) && dt_write_plain_pic(pic) != 0) hlog("game tile: %s: no pic0.dds (a plain one could not be written either)", j->id);
    chmod(icon, 0666);
    chmod(pic, 0666);
    if (!made) snprintf(j->used, sizeof(j->used), "PS5SX3's own icon, a plain background");
    else snprintf(j->used, sizeof(j->used), "%s from %s%s", what, icon_src[0] ? icon_src : pic_src, made & 2 ? "" : " (plain background)");
    j->ms_art = mono_ms() - t2;
    if (w_marker(j, j->sig) != 0) {
        snprintf(j->why, sizeof(j->why), GT_MARKER " (errno %d)", errno);
        return GJR_FAIL;
    }
    if (w_stop(j)) return w_stop_rc(j);
    if (rename(sys_new, sys) != 0) { /* LAST: ShadowMount+ never sees half a sce_sys */
        snprintf(j->why, sizeof(j->why), "sce_sys (rename, errno %d)", errno);
        return GJR_FAIL;
    }
    chmod(sys, 0777);
    j->still_ms = still_wait_ms(j, sys);
    return GJR_OK;
}

static int w_refresh(gt_job *j) {
    if (!sig_of(j->title_dir, j->sig, sizeof(j->sig))) {
        snprintf(j->why, sizeof(j->why), "PS5SX3's eboot.bin is not there");
        return GJR_FAIL;
    }
    w_gone_gtn(j);
    if (w_exec_files(j, ".gtn") != 0) {
        const int rc = w_stop(j) ? w_stop_rc(j) : GJR_FAIL;
        w_gone_gtn(j);
        return rc;
    }
    j->missed = w_link_tree(j, j->title_dir, j->dir, 0, 1, 0);
    if (w_stop(j)) { /* (its PS5SX3 started, the helper leaves, the console goes quiet: nothing renamed) */
        const int rc = w_stop_rc(j);
        w_gone_gtn(j);
        return rc;
    }
    /* the renames: sce_module's files, then eboot.bin LAST */
    char p[GT_PBUF + 40];
    snprintf(p, sizeof(p), "%s/sce_module", j->dir);
    DIR *d = opendir(p);
    int ok = 1;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (!ends_with(e->d_name, ".gtn")) continue;
        char a[GT_PBUF + 400], b[GT_PBUF + 400];
        snprintf(a, sizeof(a), "%s/%s", p, e->d_name);
        snprintf(b, sizeof(b), "%s/%.*s", p, (int)(strlen(e->d_name) - 4), e->d_name);
        if (rename(a, b) != 0) ok = 0;
    }
    if (d) closedir(d);
    char a[GT_PBUF + 40], b[GT_PBUF + 40];
    snprintf(a, sizeof(a), "%s/eboot.bin.gtn", j->dir);
    snprintf(b, sizeof(b), "%s/eboot.bin", j->dir);
    if (!ok || rename(a, b) != 0) {
        snprintf(j->why, sizeof(j->why), "the renames (errno %d)", errno);
        w_gone_gtn(j);
        return GJR_FAIL;
    }
    if (w_marker(j, j->sig) != 0) hlog("game tile: %s: the marker's eboot= could not be written", j->id);
    return GJR_OK;
}

static void w_smp(gt_job *j) {
    char body[64];
    if (j->type == GJ_SCAN) {
        j->http = dts_smp(j->c, "POST", "/api/v1/games/uninstall", "{\"title_id\":\"PPSA99339\"}", j->reply, sizeof(j->reply));
        if (j->http == 409) { /* (busy: it holds a title active, or scans) */
            j->rc = GJR_FAIL;
            snprintf(j->why, sizeof(j->why), "busy (409)");
            return;
        }
    }
    if (j->type == GJ_SCAN || j->type == GJ_RESCAN) {
        j->http = dts_smp(j->c, "POST", "/api/v1/scan", "{\"reset_attempts\":true}", j->reply, sizeof(j->reply));
    } else {
        snprintf(body, sizeof(body), "{\"title_id\":\"%.9s\"}", j->id);
        j->http = dts_smp(j->c, "POST", j->type == GJ_INFO ? "/api/v1/games/info" : "/api/v1/games/uninstall", body, j->reply, sizeof(j->reply));
    }
    j->rc = GJR_OK;
}

static void *worker_main(void *arg) {
    gt_worker *w = (gt_worker *)arg;
    pthread_mutex_lock(&w->mu);
    for (;;) {
        while (!(w->has && !w->done) && !w->stop && !g_helper_stop) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 200 * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }
            pthread_cond_timedwait(&w->cv, &w->mu, &ts);
        }
        if (w->stop || g_helper_stop) break;
        pthread_mutex_unlock(&w->mu);
        gt_job *j = &w->job;
        const uint64_t t0 = mono_ms();
        if (w_stop(j)) {
            j->rc = w_stop_rc(j);
        } else if (j->type == GJ_BUILD) {
            j->rc = w_build(j);
            if (j->rc == GJR_FAIL || j->rc == GJR_CANCEL) dts_rm_tree(j->c, j->dir);
        } else if (j->type == GJ_REFRESH) {
            j->rc = w_refresh(j);
        } else if (j->type == GJ_STAGE) {
            j->rc = w_stage(j);
        } else {
            w_smp(j);
        }
        j->ms_all = mono_ms() - t0;
        pthread_mutex_lock(&w->mu);
        w->done = 1;
    }
    w->running = 0;
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

/* a job handed to its worker (started the first time); 0 when that worker is busy or does not start. `t` NULL: the staging's. */
static int post_job(gt_slot *t, int type, int stage) {
    gt_worker *w = &WK[wk_for(type)];
    pthread_mutex_lock(&w->mu);
    if (w->has) {
        pthread_mutex_unlock(&w->mu);
        return 0;
    }
    gt_job *j = &w->job;
    memset(j, 0, sizeof(*j));
    j->type = type;
    j->wk = (int)(w - WK);
    j->ring = t ? ring_of(t) : -1;
    j->stage = stage;
    j->c = C;
    j->g = GC;
    j->shared = G.f_shared;
    j->noquiet = G.f_noquiet;
    snprintf(j->title_dir, sizeof(j->title_dir), "%s", C->title_dir);
    snprintf(j->root, sizeof(j->root), "%s", C->root);
    snprintf(j->gtdir, sizeof(j->gtdir), "%s", gt_dir());
    if (t) {
        snprintf(j->id, sizeof(j->id), "%s", t->id);
        tile_dir(t, j->dir, sizeof(j->dir));
        snprintf(j->canon, sizeof(j->canon), "%s", t->path);
        if (!gt_expand(t->path, C->root, j->game, sizeof(j->game))) j->game[0] = 0;
        snprintf(j->kind, sizeof(j->kind), "%s", t->kind);
        snprintf(j->key, sizeof(j->key), "%s", t->key);
        snprintf(j->title_id, sizeof(j->title_id), "%s", t->title_id);
        snprintf(j->title, sizeof(j->title), "%s", t->title);
        snprintf(j->icon, sizeof(j->icon), "%s", t->icon);
        snprintf(j->pic, sizeof(j->pic), "%s", t->pic);
        j->size = t->size;
        j->made = t->added ? t->added : (long long)time(NULL);
    } else {
        snprintf(j->id, sizeof(j->id), "staging");
    }
    w->cancel = 0;
    w->done = 0;
    w->has = 1;
    int ok = 1;
    if (!w->running) {
        w->stop = 0;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 2u << 20);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        pthread_t th;
        const int rc = pthread_create(&th, &at, worker_main, w);
        pthread_attr_destroy(&at);
        if (rc != 0) {
            hlog("game tile: no worker thread (pthread_create %d): tried again later", rc);
            w->has = 0;
            ok = 0;
        } else {
            w->running = 1;
        }
    }
    if (ok) pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
    if (ok && t) t->job = 1;
    return ok;
}

static void worker_stop(void) {
    for (int k = 0; k < WK_N; k++) {
        pthread_mutex_lock(&WK[k].mu);
        if (WK[k].running) {
            WK[k].stop = 1;
            WK[k].cancel = 1;
            pthread_cond_broadcast(&WK[k].cv);
        }
        pthread_mutex_unlock(&WK[k].mu);
    }
    for (int i = 0; i < 1500; i++) {
        int r = 0;
        for (int k = 0; k < WK_N; k++) {
            pthread_mutex_lock(&WK[k].mu);
            r |= WK[k].running;
            pthread_mutex_unlock(&WK[k].mu);
        }
        if (!r) break;
        usleep(10 * 1000);
    }
    for (int k = 0; k < WK_N; k++) {
        pthread_mutex_lock(&WK[k].mu);
        if (WK[k].running) hlog("game tile: the %s worker did not stop within 15 s", k == WK_FILES ? "files'" : "ShadowMount+'s");
        WK[k].has = 0;
        WK[k].done = 0;
        WK[k].stop = 0;
        WK[k].cancel = 0;
        pthread_mutex_unlock(&WK[k].mu);
    }
}

/* ------------------------------------------------------------------ */
/* Slots                                                               */
/* ------------------------------------------------------------------ */
static int active(const gt_slot *t) { return t->ph >= GP_BUILD_WAIT && t->ph <= GP_REMOVING; }
static int counts(const gt_slot *t) { return active(t) && t->ph != GP_REMOVING && !t->cancel_release; }
static int own(const gt_slot *t, const char *big) { return big[0] && !strncmp(big, t->id, 9); }
static int idle_for(const char *big, uint64_t now, uint64_t ms) { return !big[0] && now - G.big_seen_ms >= ms; }

static int db_take(void) {
    if (G.db_used) return 0;
    G.db_used = 1;
    return 1;
}

static void set_phase(gt_slot *t, int ph, const char *detail, uint64_t now) {
    t->ph = ph;
    t->since = now;
    t->said = 0;
    snprintf(t->detail, sizeof(t->detail), "%s", detail ? detail : "-");
}

/* no timeouts: the waits are logged at 30 s, 120 s, then every 10 min */
static void wait_log(gt_slot *t, uint64_t now, const char *what) {
    const uint64_t age = now - t->since;
    const uint64_t due = t->said == 0 ? 30000 : t->said == 1 ? 120000 : 120000 + (uint64_t)(t->said - 1) * 600000;
    if (age < due) return;
    t->said++;
    hlog("game tile: %s (%s) still %s after %llu s", t->id, t->title, what, (unsigned long long)(age / 1000));
}

static void slot_clear(gt_slot *t) {
    char id[12];
    snprintf(id, sizeof(id), "%s", t->id);
    memset(t, 0, sizeof(*t));
    snprintf(t->id, sizeof(t->id), "%s", id);
}

/* the slot let go: its folder removed, the ledger "free", the requests answered */
static void release(gt_slot *t, const char *result, const char *why) {
    char dir[GT_PBUF];
    tile_dir(t, dir, sizeof(dir));
    if (path_exists(dir)) dts_rm_tree(C, dir);
    t->registered = 0;
    ledger_write(t, "free");
    hlog("game tile: %s (\"%s\", %s) let go: %s", t->id, t->title, t->path, why);
    req_note(t->req, result, t->path);
    if (t->rm_req[0]) req_note(t->rm_req, !strcmp(result, "removed") ? "removed" : result, t->path);
    slot_clear(t);
    t->ph = GP_FREE;
}

/* The home screen may have the tile: registered, made again in place (taken over, damaged, its folder gone), or installed by ShadowMount+.
 * Such a tile is never just let go while it waits for its build or is being built: its removal goes the whole way (hidden, uninstalled,
 * its rows deleted), else its rows stayed on the home screen with no folder behind them (ghost rows). */
static int maybe_installed(const gt_slot *t) {
    char p[GT_PBUF];
    snprintf(p, sizeof(p), "%s/%s", C->user_app, t->id);
    return t->registered || t->rebuild || path_exists(p);
}

static void start_remove(gt_slot *t, const char *why, uint64_t now) {
    if (t->ph == GP_REMOVING) return;
    if (t->ph == GP_BUILD_WAIT && !t->job && !maybe_installed(t)) {
        release(t, "removed", why);
        return;
    }
    if (t->job) cancel_files_job(t); /* (a build or refresh of it running: stopped) */
    if (t->ph == GP_BUILDING) {
        t->cancel_release = 1;
        snprintf(t->why, sizeof(t->why), "%s", why); /* (job_done: the removal goes on with it, when the tile may be installed) */
        hlog("game tile: %s (\"%s\") goes while it is being made (%s): the build is stopped", t->id, t->title, why);
        return;
    }
    ledger_write(t, "removing");
    set_phase(t, GP_REMOVING, "smp", now);
    t->rm_step = RS_HIDE;
    t->rm_tries = 0;
    t->rm_next = now;
    t->hide_next = now;
    t->purges = t->rows_deleted = 0;
    t->left_ms = 0;
    t->folder_gone_ms = t->gone_next = t->rmf_next = 0;
    t->rmf_tries = 0;
    snprintf(t->why, sizeof(t->why), "%s", why);
    hlog("game tile: %s (\"%s\", %s) goes: %s", t->id, t->title, t->path, why);
}

/* ------------------------------------------------------------------ */
/* Requests (§3.1)                                                     */
/* ------------------------------------------------------------------ */
typedef struct {
    int op; /* 1 add, 2 remove, 0 bad */
    char path[GT_PBUF], kind[16], key[260], title_id[16], title[400], icon[GT_PBUF], pic[GT_PBUF], tile[16], from[64];
    long long size;
    int too_long;
} gt_req;

/* r-<13 digits>-<pid>-<3 digits>.txt */
static int req_name_ok(const char *n, long long *ms) {
    if (strncmp(n, "r-", 2) != 0) return 0;
    const char *p = n + 2;
    for (int i = 0; i < 13; i++)
        if (p[i] < '0' || p[i] > '9') return 0;
    if (p[13] != '-') return 0;
    if (ms) *ms = atoll(p);
    p += 14;
    int k = 0;
    while (p[k] >= '0' && p[k] <= '9') k++;
    if (k < 1 || k > 10 || p[k] != '-') return 0;
    p += k + 1;
    for (int i = 0; i < 3; i++)
        if (p[i] < '0' || p[i] > '9') return 0;
    return !strcmp(p + 3, ".txt");
}

static void copy_val(char *out, size_t max, const char *v, size_t vl, int *too_long) {
    if (vl >= max) {
        if (too_long) *too_long = 1;
        vl = max - 1;
    }
    memcpy(out, v, vl);
    out[vl] = 0;
}

/* the request's text (UTF-8, LF; CR dropped): 0 when it is not a request of version 1 */
static int parse_request(const char *text, size_t n, gt_req *r) {
    memset(r, 0, sizeof(*r));
    if (strlen(text) != n) return 0; /* (a NUL in it) */
    const char *line = text;
    int first = 1;
    while (line && *line) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        char buf[GT_REQ_BYTES + 1];
        size_t k = 0;
        for (size_t i = 0; i < len; i++)
            if (line[i] != '\r') buf[k++] = line[i];
        buf[k] = 0;
        line = end ? end + 1 : NULL;
        if (first) {
            if (strcmp(buf, "ps5sx3-game-tile-request 1") != 0) return 0;
            first = 0;
            continue;
        }
        char *eq = strchr(buf, '=');
        if (!eq) continue;
        *eq = 0;
        const char *v = eq + 1;
        const size_t vl = strlen(v);
        if (!strcmp(buf, "op")) r->op = !strcmp(v, "add") ? 1 : !strcmp(v, "remove") ? 2 : -1;
        else if (!strcmp(buf, "path")) copy_val(r->path, sizeof(r->path), v, vl, &r->too_long);
        else if (!strcmp(buf, "kind")) copy_val(r->kind, sizeof(r->kind), v, vl, NULL);
        else if (!strcmp(buf, "size")) r->size = strtoll(v, NULL, 10);
        else if (!strcmp(buf, "key")) copy_val(r->key, sizeof(r->key), v, vl, NULL);
        else if (!strcmp(buf, "title_id")) copy_val(r->title_id, sizeof(r->title_id), v, vl, NULL);
        else if (!strcmp(buf, "title")) copy_val(r->title, sizeof(r->title), v, vl, NULL);
        else if (!strcmp(buf, "icon")) copy_val(r->icon, sizeof(r->icon), v, vl, NULL);
        else if (!strcmp(buf, "pic")) copy_val(r->pic, sizeof(r->pic), v, vl, NULL);
        else if (!strcmp(buf, "tile")) copy_val(r->tile, sizeof(r->tile), v, vl, NULL);
        else if (!strcmp(buf, "from")) copy_val(r->from, sizeof(r->from), v, vl, NULL);
    }
    if (first) return 0;
    if (r->op < 0) r->op = 0;
    if (r->size < 0) r->size = 0;
    return 1;
}

static gt_slot *slot_by_path(const char *canon, int with_removing) {
    for (int i = 0; i < GT_NIDS; i++) {
        gt_slot *t = &G.s[i];
        if (active(t) && (with_removing || (t->ph != GP_REMOVING && !t->cancel_release)) && !strcmp(t->path, canon)) return t;
    }
    return NULL;
}

static int user_has(const char *base, const char *tid) {
    char p[GT_PBUF];
    snprintf(p, sizeof(p), "%s/%s", base, tid);
    return path_exists(p);
}

/* §4.4: a FREE ID from the ring (-1 none left, -2 the database is busy: again at the next poll) */
static int alloc_slot(void) {
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < GT_NIDS; k++) {
            const int i = (G.next + k) % GT_NIDS;
            gt_slot *t = &G.s[i];
            if (t->ph != GP_FREE && t->ph != GP_FOREIGN) continue;
            char dir[GT_PBUF], lp[GT_PBUF];
            tile_dir(t, dir, sizeof(dir));
            if (path_exists(dir) || user_has(C->user_app, t->id)) continue;
            const int meta = user_has(C->user_appmeta, t->id);
            if (pass == 0) {
                if (meta) continue;
                const int rows = dts_rows(C, t->id);
                if (rows < 0) return -2;
                if (rows > 0) continue;
                return i;
            }
            ledger_path(t, lp, sizeof(lp));
            if (!path_exists(lp)) continue; /* (not ours: its rows are somebody else's) */
            int rows = dts_rows(C, t->id);
            if (rows < 0) return -2;
            if (rows > 0) {
                if (G.f_nopurge) continue;
                if (!db_take()) return -2;
                const int r = dts_purge_checked(C, t->id);
                if (r == -2) continue;
                if (r < 0) return -2;
                rows = dts_rows(C, t->id);
                if (rows < 0) return -2;
                if (rows > 0) continue;
                hlog("game tile: %s used again: its leftover rows deleted first", t->id);
            }
            return i;
        }
    return -1;
}

#define GT_RETRY "retry"

static const char *apply_add(const gt_req *r, const char *name, uint64_t now, char *canon_out) {
    char canon[GT_PBUF], abs[GT_PBUF];
    canon_out[0] = 0;
    if (G.f_off || G.f_removeall) return "failed:disabled";
    if (!valid_key(r->key)) return "failed:badrequest";
    if (r->too_long || !gt_canon(r->path, C->root, C->homebrew, gt_dir(), canon, sizeof(canon)) || !gt_expand(canon, C->root, abs, sizeof(abs)))
        return "failed:badpath";
    snprintf(canon_out, GT_PBUF, "%s", canon);
    long long size = 0;
    const int kind = game_at(abs, &size);
    if (!kind) return "failed:nogame";
    gt_slot *have = slot_by_path(canon, 0);
    if (have) return "exists";
    int n = 0;
    for (int i = 0; i < GT_NIDS; i++) n += counts(&G.s[i]);
    if (n >= max_tiles()) return "failed:limit";
    const int ring = alloc_slot();
    if (ring == -2) return GT_RETRY;
    if (ring < 0) return "failed:limit";
    gt_slot *t = &G.s[ring];
    slot_clear(t);
    snprintf(t->path, sizeof(t->path), "%s", canon);
    snprintf(t->kind, sizeof(t->kind), "%s",
             (!strcmp(r->kind, "Disc image") || !strcmp(r->kind, "Game folder") || !strcmp(r->kind, "Installed")) ? r->kind : kind == 1 ? "Disc image" : "Game folder");
    t->size = kind == 1 ? size : 0; /* (the file's own size: the request's is the title's look) */
    snprintf(t->key, sizeof(t->key), "%s", r->key);
    snprintf(t->title_id, sizeof(t->title_id), "%s", valid_title_id(r->title_id) ? r->title_id : "");
    clean_title(r->title, t->title, sizeof(t->title));
    if (!t->title[0]) clean_title(base_name(canon), t->title, sizeof(t->title));
    if (!t->title[0]) snprintf(t->title, sizeof(t->title), "%s", t->title_id[0] ? t->title_id : "PS3 game");
    art_path(r->icon, t->icon, sizeof(t->icon));
    art_path(r->pic, t->pic, sizeof(t->pic));
    snprintf(t->req, sizeof(t->req), "%s", name);
    t->added = (long long)time(NULL);
    if (ledger_write(t, "want") != 0) {
        slot_clear(t);
        return "failed:build";
    }
    set_phase(t, GP_BUILD_WAIT, "queued", now);
    t->next = now;
    G.next = (ring + 1) % GT_NIDS;
    ring_save();
    hlog("game tile: %s for \"%s\" (%s, %s, key %s): to be made (request %s%s%s)", t->id, t->title, t->path, t->kind, t->key, name, r->from[0] ? " from " : "",
         r->from[0] ? r->from : "");
    return "queued";
}

static const char *apply_remove(const gt_req *r, const char *name, uint64_t now, char *canon_out) {
    gt_slot *t = NULL;
    canon_out[0] = 0;
    if (r->tile[0]) {
        if (!gt_is_tile_id(r->tile) || strlen(r->tile) != 9) return "failed:badrequest";
        for (int i = 0; i < GT_NIDS; i++)
            if (!strcmp(G.s[i].id, r->tile) && active(&G.s[i])) t = &G.s[i];
    } else {
        char canon[GT_PBUF];
        if (r->too_long || !gt_canon(r->path, C->root, C->homebrew, gt_dir(), canon, sizeof(canon))) return "failed:badpath";
        snprintf(canon_out, GT_PBUF, "%s", canon);
        t = slot_by_path(canon, 0);
        if (!t) t = slot_by_path(canon, 1);
    }
    if (!t) return "notfound";
    snprintf(canon_out, GT_PBUF, "%s", t->path);
    snprintf(t->rm_req, sizeof(t->rm_req), "%s", name);
    if (t->ph == GP_REMOVING) return "queued";
    if (t->ph == GP_BUILD_WAIT && !t->job && !maybe_installed(t)) {
        t->rm_req[0] = 0;
        release(t, "removed", "removed from the shelf before it was made");
        return "removed";
    }
    start_remove(t, "removed from the shelf", now);
    return "queued";
}

/* one request file taken: read, applied, answered, removed. 0 when it is to be taken again (the database was busy) */
static int take_request(const char *dir, const char *name, uint64_t now) {
    char path[GT_PBUF + 80], canon[GT_PBUF] = "";
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    struct stat st;
    if (lstat(path, &st) != 0) return 1;
    const char *result;
    if (!S_ISREG(st.st_mode)) {
        hlog("game tile: request %s is not a regular file: removed", name);
        result = "failed:badrequest";
    } else {
        size_t n = 0;
        char *text = read_file(path, &n, GT_REQ_BYTES + 1);
        gt_req *r = (gt_req *)malloc(sizeof(gt_req));
        if (!text || !r || n > GT_REQ_BYTES || !parse_request(text, n, r) || !r->op) {
            result = "failed:badrequest";
        } else if (r->op == 1) {
            result = apply_add(r, name, now, canon);
        } else {
            result = apply_remove(r, name, now, canon);
        }
        free(text);
        free(r);
        if (!strcmp(result, GT_RETRY)) return 0;
        if (!strcmp(result, "failed:badrequest")) hlog("game tile: request %s cannot be read as a request: removed", name);
        else if (strncmp(result, "queued", 6) != 0) hlog("game tile: request %s: %s%s%s", name, result, canon[0] ? " " : "", canon);
    }
    req_note(name, result, canon);
    return -1; /* (the caller writes state.txt, then removes the file) */
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static void state_flush(uint64_t now, int force);

/* the request folder's files of the pattern, sorted (the oldest first); their number */
static int list_requests(const char *dir, char ***out) {
    *out = NULL;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0, cap = 0;
    char **v = NULL;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && n < 4096) {
        if (e->d_name[0] == '.' || !req_name_ok(e->d_name, NULL)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **bigger = (char **)realloc(v, (size_t)cap * sizeof(char *));
            if (!bigger) break;
            v = bigger;
        }
        v[n] = strdup(e->d_name);
        if (v[n]) n++;
    }
    closedir(d);
    if (n > 1) qsort(v, (size_t)n, sizeof(char *), cmp_names);
    *out = v;
    return n;
}

static void free_names(char **v, int n) {
    for (int i = 0; i < n; i++) free(v[i]);
    free(v);
}

static void ensure_dirs(void) {
    char p[GT_PBUF];
    mkdir_open(gt_dir());
    snprintf(p, sizeof(p), "%s/requests", gt_dir());
    mkdir_open(p);
    snprintf(p, sizeof(p), "%s/slots", gt_dir());
    mkdir(p, 0777);
}

/* TB18.1: one request at each look (250 ms; helper 23: once a second), the folders made again once a second */
static void requests_tick(uint64_t now) {
    if (now >= G.dirs_next) {
        G.dirs_next = now + 1000;
        ensure_dirs();
    }
    char dir[GT_PBUF];
    snprintf(dir, sizeof(dir), "%s/requests", gt_dir());
    char **v;
    const int n = list_requests(dir, &v);
    int first = 0;
    if (n > GT_REQ_PENDING) { /* (the oldest extras) */
        for (; first < n - GT_REQ_PENDING; first++) {
            char p[GT_PBUF + 80];
            snprintf(p, sizeof(p), "%s/%s", dir, v[first]);
            req_note(v[first], "failed:busy", "");
            unlink(p);
        }
        hlog("game tile: %d request files waiting: the %d oldest dropped (failed:busy)", n, first);
        state_flush(now, 0);
    }
    if (first < n) {
        const int rc = take_request(dir, v[first], now);
        if (rc < 0) {
            char p[GT_PBUF + 80];
            snprintf(p, sizeof(p), "%s/%s", dir, v[first]);
            state_flush(now, 0); /* (the answer is there before the file goes: the title reads "taken" from its going) */
            unlink(p);
        }
    }
    free_names(v, n);
}

/* ------------------------------------------------------------------ */
/* Upkeep helpers                                                      */
/* ------------------------------------------------------------------ */
/* the folder whole: eboot.bin (1 MB at least, the ledger's size or PPSA99303's), param.json, icon0.png, the marker */
static int folder_ok(const gt_slot *t, const char *cur_sig, char *why, size_t wn) {
    char dir[GT_PBUF], p[GT_PBUF + 40];
    struct stat st;
    tile_dir(t, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/eboot.bin", dir);
    if (stat(p, &st) != 0 || st.st_size < (1 << 20)) {
        snprintf(why, wn, "eboot.bin missing or too small");
        return 0;
    }
    const long long a = atoll(t->eboot), b = atoll(cur_sig);
    if (st.st_size != a && st.st_size != b) {
        snprintf(why, wn, "eboot.bin of another size (%lld)", (long long)st.st_size);
        return 0;
    }
    static const char *const need[] = {"sce_sys/param.json", "sce_sys/icon0.png", GT_MARKER};
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), "%s/%s", dir, need[i]);
        if (!path_exists(p)) {
            snprintf(why, wn, "%s missing", need[i]);
            return 0;
        }
    }
    return 1;
}

static void root_fix(const gt_slot *t, const char *big) {
    if (g_helper_root_missing || own(t, big)) return;
    char dir[GT_PBUF], p[GT_PBUF + 40], want[GT_PBUF + 4];
    tile_dir(t, dir, sizeof(dir));
    snprintf(p, sizeof(p), "%s/rpcs3-root.txt", dir);
    const int n = snprintf(want, sizeof(want), "%s\n", C->root);
    char *have = read_file(p, NULL, 2048);
    if (!have || strcmp(have, want) != 0) {
        if (write_atomic(p, want, (size_t)n, 0666) == 0) hlog("game tile: %s: rpcs3-root.txt now names %s", t->id, C->root);
    }
    free(have);
}

/* 1 the game's volume is there, 0 it is not connected */
static int volume_there(const char *canon, const char *abs) {
    if (!strncmp(canon, "@root", 5)) return !g_helper_root_missing && is_dir(C->root);
    if (hp_under(abs, data_dir(), 0)) return 1;
    const size_t d = hp_drive_len(abs, mnt_dir());
    if (!d) return 0;
    char drive[GT_PBUF];
    snprintf(drive, sizeof(drive), "%.*s", (int)d, abs);
    struct stat sd, sm;
    return stat(drive, &sd) == 0 && S_ISDIR(sd.st_mode) && stat(mnt_dir(), &sm) == 0 && sd.st_dev != sm.st_dev;
}

/* a drive's game also looked for under the other drives' folders (a USB drive renumbered), with the same size for an image */
static int found_elsewhere(const gt_slot *t, const char *abs) {
    const size_t d = hp_drive_len(abs, mnt_dir());
    if (!d) return 0;
    const char *rest = abs + d;
    for (int k = 0; k < 18; k++) {
        char p[GT_PBUF + 40];
        snprintf(p, sizeof(p), "%s/%s%d%s", mnt_dir(), k < 8 ? "usb" : "ext", k < 8 ? k : k - 8, rest);
        if (!strcmp(p, abs)) continue;
        long long size = 0;
        const int g = game_at(p, &size);
        if (g == 2 || (g == 1 && (!t->size || size == t->size))) return 1;
    }
    return 0;
}

static void gone_look(gt_slot *t, uint64_t now) {
    if (strcmp(t->kind, "Disc image") != 0 && strcmp(t->kind, "Game folder") != 0) return; /* (never Installed: dev_hdd0 may move) */
    char abs[GT_PBUF];
    if (!gt_expand(t->path, C->root, abs, sizeof(abs))) return;
    if (game_at(abs, NULL) || found_elsewhere(t, abs)) {
        if (t->missing_ms || t->missing_since) hlog("game tile: %s: its game is there again (%s)", t->id, t->path);
        t->missing_ms = 0;
        t->missing_looks = 0;
        if (t->missing_since) {
            t->missing_since = 0;
            ledger_write(t, "want");
        }
        snprintf(t->detail, sizeof(t->detail), "-");
        return;
    }
    if (!volume_there(t->path, abs)) {
        snprintf(t->detail, sizeof(t->detail), "offline");
        return;
    }
    snprintf(t->detail, sizeof(t->detail), "missing");
    if (!t->missing_ms) {
        t->missing_ms = now ? now : 1;
        t->missing_looks = 0;
        if (!t->missing_since) {
            t->missing_since = (long long)time(NULL);
            ledger_write(t, "want");
        }
        hlog("game tile: %s: its game is not there (%s): the tile goes if it stays so for 30 min%s", t->id, t->path,
             G.f_keepmissing ? " (not: flag gametile_keepmissing)" : "");
    }
    t->missing_looks++;
    if (now - t->missing_ms >= GT_GONE_MS && t->missing_looks >= 2 && !G.f_keepmissing) start_remove(t, "its game is gone", now);
}

/* An ID of ours let go with rows of it left in the home screen's database (a removal that let go after 90 s: the database busy at its
 * purges): deleted at an idle look (every 10 min), 3 tries a run each; never with gametile_nopurge, never a real game's concept
 * (dts_purge_checked), never while its folder or /user/app/<ID> is there. One a look. */
static void ghost_look(void) {
    if (G.f_nopurge) return;
    for (int i = 0; i < GT_NIDS; i++) {
        gt_slot *t = &G.s[i];
        if (t->ph != GP_FREE || t->ghost_tries >= 3) continue;
        char dir[GT_PBUF], lp[GT_PBUF];
        tile_dir(t, dir, sizeof(dir));
        ledger_path(t, lp, sizeof(lp));
        if (!path_exists(lp) || path_exists(dir) || user_has(C->user_app, t->id) || dts_rows(C, t->id) <= 0) continue;
        if (!db_take()) return;
        t->ghost_tries++;
        const int del = dts_purge_checked(C, t->id);
        hlog("game tile: %s was let go with rows of it left in the home screen's list: %d deleted (try %d)", t->id, del, t->ghost_tries);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* The workers' answers                                                */
/* ------------------------------------------------------------------ */
/* an uninstall that is final: any answer but 409, 5xx or none; TB18.1: and ShadowMount+'s "No such file or directory" whatever its code
 * (TB18 consoles: 404 with it, the tile gone already) */
static int remove_final(int code, const char *reply) { return (code > 0 && code != 409 && code < 500) || (code > 0 && strstr(reply, "No such file or directory")); }

#define GT_READY_WAIT_MS 30000u /* rows of the tile this long after the scan, ShadowMount+'s info not 200: on the home screen all the same */

/* the tile is on the home screen (its rows, and ShadowMount+'s info 200 or GT_READY_WAIT_MS of rows without it: the disc tile's rule) */
static void went_on(gt_slot *t, uint64_t now, int info_late) {
    set_phase(t, GP_OK, "-", now);
    t->registered = 1;
    t->show_due = 1;
    t->zero_looks = 0;
    t->rows_next = now + 60000;
    t->check_next = now + 60000;
    ledger_write(t, "want");
    req_note(t->req, "added", t->path);
    G.label_next = now;
    hlog("game tile: %s (\"%s\") is on the home screen %.1f s after the scan%s", t->id, t->title, (double)(now - t->scan_ms) / 1000.0,
         info_late ? " (its rows are there; ShadowMount+'s info never said 200)" : "");
    if (info_late) hlog("game tile: %s: ShadowMount+'s info answered HTTP %d (an older ShadowMount+?)", t->id, t->info_http);
    notify_gt("%s is on the home screen.", t->title);
}

static void stage_answer(const gt_job *j, uint64_t now) {
    if (j->stage) {
        if (path_exists(j->dir)) {
            char left[300];
            left_of(j->dir, left, sizeof(left));
            G.stage_fail_until = now + 300000;
            hlog("game tile: the staged folder does not go (%s): tried again in 5 min", left[0] ? left : "it went now");
        } else {
            hlog("game tile: the staged folder removed (%s)", G.stage_dropped == 1 ? "no game tile is left" : "game tiles are off, or flag gametile_nostage");
        }
        return;
    }
    if (j->rc == GJR_OK) {
        G.stage_fail_until = 0;
        hlog("game tile: the next tile's folder made beforehand in %.1f s (eboot.bin and sce_module %.1f s, %d file(s) of PS5SX3 linked in %.1f s%s): "
             "the next tile is made from it in a second or two",
             (double)j->ms_all / 1000.0, (double)j->ms_exec / 1000.0, j->linked, (double)j->ms_links / 1000.0, j->copied ? ", some copied: a link failed" : "");
        if (j->copied) hlog("game tile: the staging: %d file(s) copied, a link failed (errno %d)", j->copied, j->link_err);
    } else if (j->rc == GJR_FAIL) {
        G.stage_fail_until = now + 300000;
        hlog("game tile: the next tile's folder could not be made beforehand (%s): tried again in 5 min (tiles are made the slow way meanwhile)", j->why);
    }
}

static void job_answer(gt_job *j, uint64_t now) {
    const int type = j->type;
    if (type == GJ_STAGE) {
        stage_answer(j, now);
        return;
    }
    gt_slot *t = &G.s[j->ring];
    t->job = 0;
    if (type == GJ_BUILD) {
        if (t->ph != GP_BUILDING) {
        } else if (j->rc == GJR_OK && !t->cancel_release) {
            snprintf(t->eboot, sizeof(t->eboot), "%s", j->sig);
            t->tries = 0;
            ledger_write(t, "want");
            dts_whitelist_add(C, t->id);
            dts_smp_quiet(C);
            char how[300];
            if (j->staged == 1)
                snprintf(how, sizeof(how), "from the staged folder (%d file(s) of PS5SX3 linked beforehand; the art %.1f s)", j->linked, (double)j->ms_art / 1000.0);
            else
                snprintf(how, sizeof(how), "(%d file(s) of PS5SX3 linked%s; eboot.bin and sce_module %.1f s, the links %.1f s, the art %.1f s)", j->linked,
                         j->missed ? ", some could not be put there" : "", (double)j->ms_exec / 1000.0, (double)j->ms_links / 1000.0, (double)j->ms_art / 1000.0);
            hlog("game tile: %s made for \"%s\" in %.1f s %s; art: %s%s", t->id, t->title, (double)(now - t->since) / 1000.0, how, j->used,
                 G.big_last[0] ? ": it appears once PS5SX3 is closed" : "");
            if (j->staged < 0 && strcmp(j->stage_why, "none staged") != 0) hlog("game tile: %s: the staged folder was not used (%s): made the slow way", t->id, j->stage_why);
            if (j->copied) hlog("game tile: %s: %d file(s) of PS5SX3 copied, not linked: a link failed (errno %d)", t->id, j->copied, j->link_err);
            set_phase(t, GP_WAIT_SCAN, "app", now);
            t->scan_tries = 0;
            t->next = now + j->still_ms; /* (TB18.1: ShadowMount+ takes it once its sce_sys has been still 10 s: the scan then, not one too early) */
            if (j->still_ms && !G.big_last[0])
                hlog("game tile: %s: ShadowMount+ asked in %.1f s (it takes a folder once its sce_sys has been still 10 s)", t->id, (double)j->still_ms / 1000.0);
            t->rebuild = 0;
            G.stage_next = now + 2000; /* (the next one made beforehand soon) */
        } else if (t->cancel_release || j->rc == GJR_CANCEL) {
            if (maybe_installed(t)) { /* (made again in place when it went: its removal goes the whole way) */
                char why[100];
                snprintf(why, sizeof(why), "%s", t->why[0] ? t->why : "removed while it was being made again");
                t->cancel_release = 0;
                set_phase(t, GP_BUILD_WAIT, "-", now);
                start_remove(t, why, now);
            } else {
                release(t, "removed", "removed from the shelf while it was being made");
            }
        } else if (j->rc == GJR_STOPPED) {
            hlog("game tile: %s: the build stopped (the console goes quiet, the helper leaves, or a disc tile is made): tried again", t->id);
            set_phase(t, GP_BUILD_WAIT, "retry", now);
            t->next = now + 2000;
        } else {
            t->tries++;
            hlog("game tile: %s for \"%s\" could not be made (%s), try %d", t->id, t->title, j->why, t->tries);
            if (t->tries >= 3) {
                if (maybe_installed(t)) {
                    set_phase(t, GP_OK, "-", now); /* (so that start_remove does the removal) */
                    start_remove(t, "its folder could not be made again", now);
                } else {
                    release(t, "failed:build", "it could not be made");
                }
            } else {
                ledger_write(t, "want");
                set_phase(t, GP_BUILD_WAIT, "retry", now);
                t->next = now + (t->tries == 1 ? 30000 : 120000);
            }
        }
    } else if (type == GJ_REFRESH) {
        if (t->ph == GP_REFRESHING) {
            set_phase(t, GP_OK, "-", now);
            if (j->rc == GJR_OK) {
                snprintf(t->eboot, sizeof(t->eboot), "%s", j->sig);
                ledger_write(t, "want");
                hlog("game tile: %s refreshed in place after a PS5SX3 update (eboot %s, %d file(s) linked)", t->id, j->sig, j->linked);
            } else if (j->rc == GJR_FAIL) {
                t->refresh_next = now + 600000;
                hlog("game tile: %s: the refresh failed (%s): tried again in 10 min", t->id, j->why);
            } else {
                hlog("game tile: %s: the refresh stopped (%s): nothing renamed, tried again later", t->id, j->rc == GJR_CANCEL ? "its PS5SX3 started" : "quiet or leaving");
            }
            G.refresh_gap = now + 3000;
        }
    } else if (type == GJ_SCAN || type == GJ_RESCAN) {
        if (j->rc == GJR_STOPPED) {
            t->next = now + 1000;
        } else if (type == GJ_RESCAN) {
            hlog("game tile: %s is not in the home screen's list 12 s after the scan: ShadowMount+ asked to scan once more (HTTP %d)", t->id, j->http);
        } else if (t->ph == GP_WAIT_SCAN) {
            t->scan_tries++;
            const int took = j->rc == GJR_OK && j->http >= 200 && j->http < 300 && !strstr(j->reply, "\"scan_deferred\":true");
            if (took) {
                hlog("game tile: %s: ShadowMount+ took the scan (HTTP %d) after %d try(ies)", t->id, j->http, t->scan_tries);
                set_phase(t, GP_REGISTERING, "-", now);
                t->scan_ms = now;
                t->rescanned = 0;
                t->next = now + 500;
            } else {
                /* TB18.1: again in 1 s, 30 times (helper 23: 5 s): ShadowMount+ is busy for a few seconds after an app closed (409: the
                 * closed app's runtime is released), and the tile comes at its first free moment; then every 5 s to 2 min, then 30 s */
                snprintf(t->detail, sizeof(t->detail), "smp");
                t->next = now + (t->scan_tries < 30 ? GT_SCAN_IDLE_MS : t->scan_tries < 50 ? 5000 : 30000);
                if (t->scan_tries == 1 || t->scan_tries % 10 == 0)
                    hlog("game tile: %s: the scan again later (try %d): ShadowMount+ %s, HTTP %d", t->id, t->scan_tries,
                         j->rc == GJR_FAIL ? "is busy (409)" : j->http <= 0 ? "does not answer" : "put it off", j->http);
            }
        }
    } else if (type == GJ_INFO) {
        if (t->ph == GP_REGISTERING && j->rc == GJR_OK) {
            t->info_http = j->http;
            if (j->http == 200) went_on(t, now, 0);
        }
    } else if (type == GJ_UNINSTALL) {
        if (t->ph == GP_REMOVING && t->rm_step == RS_UNINSTALL) {
            if (j->rc == GJR_STOPPED) {
                t->rm_next = now + 1000;
            } else {
                t->rm_tries++;
                const int code = j->http;
                if (remove_final(code, j->reply) || (code >= 500 && t->rm_tries >= 40)) {
                    t->acc_ms = now ? now : 1;
                    t->rm_step = RS_PURGE;
                    hlog("game tile: %s uninstalled (%s): HTTP %d %.120s, %.1f s after it was to go, %d pass(es)", t->id, t->why, code, j->reply,
                         (double)(now - t->since) / 1000.0, t->rm_tries);
                } else {
                    const uint64_t wait = t->rm_tries < 20 ? 500 : t->rm_tries < 40 ? 2000 : t->rm_tries < 70 ? 5000 : 20000;
                    t->rm_next = now + wait;
                    snprintf(t->detail, sizeof(t->detail), "smp");
                    if (t->rm_tries <= 2 || t->rm_tries % 25 == 0)
                        hlog("game tile: %s: uninstall HTTP %d %.120s (try %d; asked again in %.1f s)", t->id, code, code > 0 ? j->reply : "", t->rm_tries,
                             (double)wait / 1000.0);
                }
            }
        }
    }
}

static void job_done(uint64_t now) {
    for (int k = 0; k < WK_N; k++) {
        gt_worker *w = &WK[k];
        pthread_mutex_lock(&w->mu);
        const int ready = w->has && w->done;
        pthread_mutex_unlock(&w->mu);
        if (!ready) continue;
        job_answer(&w->job, now);
        pthread_mutex_lock(&w->mu);
        w->has = 0;
        w->done = 0;
        pthread_mutex_unlock(&w->mu);
    }
}

/* ------------------------------------------------------------------ */
/* The phases                                                          */
/* ------------------------------------------------------------------ */
static long long title_eboot_size(void) {
    char p[GT_PBUF];
    struct stat st;
    snprintf(p, sizeof(p), "%s/eboot.bin", C->title_dir);
    return stat(p, &st) == 0 ? (long long)st.st_size : 0;
}

static int room_ok(void) {
    const uint64_t f = free_bytes(C->homebrew);
    return f == UINT64_MAX || f >= (uint64_t)title_eboot_size() + GT_SPACE_EXTRA;
}

/* the staged folder is there for this PS5SX3, root and way (`why`: what is not so) */
static int stage_ready(const char *sig, char *why, size_t wn) {
    if (G.f_nostage || !sig[0]) {
        snprintf(why, wn, "%s", G.f_nostage ? "flag gametile_nostage" : "no eboot.bin");
        return 0;
    }
    return stage_ok(gt_dir(), sig, C->root, G.f_shared, why, wn);
}

static void tick_build_wait(gt_slot *t, uint64_t now, const char *big, int db, const char *sig) {
    if (G.f_off || now < t->next || (db & 5) || t->job || !worker_free(WK_FILES)) return;
    if (own(t, big)) { /* (made again in place: never while its own PS5SX3 runs from that folder - a helper started again during a game) */
        wait_log(t, now, "waiting for its PS5SX3 to close before its folder is made again");
        return;
    }
    char why[160];
    const int stage = stage_ready(sig, why, sizeof(why)); /* (TB18.1: its eboot.bin copy is made already: no room needed for another) */
    if (!stage && !G.f_nostage && strcmp(why, "none staged") != 0) hlog("game tile: %s: the staged folder is not used (%s): made the slow way", t->id, why);
    if (!stage && !room_ok()) {
        if (t->rebuild || t->registered) {
            if (strcmp(t->detail, "nospace") != 0) hlog("game tile: %s: not enough free space to make its folder again: tried again in 10 min", t->id);
            snprintf(t->detail, sizeof(t->detail), "nospace");
            t->next = now + 600000;
            return;
        }
        hlog("game tile: not enough free space in %s for the copy of PS5SX3's eboot.bin and 1 GB beside it: no tile for \"%s\"", C->homebrew, t->title);
        release(t, "failed:nospace", "not enough free space");
        return;
    }
    if (post_job(t, GJ_BUILD, stage)) {
        set_phase(t, GP_BUILDING, "copying", now);
        hlog("game tile: %s: making its folder (\"%s\")%s", t->id, t->title, stage ? " from the staged folder" : "");
    }
}

static void tick_wait_scan(gt_slot *t, uint64_t now, const char *big, int db) {
    if (big[0]) {
        snprintf(t->detail, sizeof(t->detail), "app");
        wait_log(t, now, "waiting for the apps to close (ShadowMount+ registers nothing while one runs)");
        return;
    }
    if (!idle_for(big, now, GT_SCAN_IDLE_MS)) return; /* (TB18.1: 1 s, was 3 s; ShadowMount+'s 409 says when it is still busy) */
    snprintf(t->detail, sizeof(t->detail), "smp");
    if (G.f_off || (db & 1) || now < t->next || t->job || !worker_free(WK_SMP)) return;
    wait_log(t, now, "waiting for ShadowMount+'s scan");
    post_job(t, GJ_SCAN, 0);
}

static void tick_registering(gt_slot *t, uint64_t now, const char *big, int db) {
    if (big[0]) {
        hlog("game tile: %s: an app started before the tile was on the home screen: the scan is asked again once it closes", t->id);
        set_phase(t, GP_WAIT_SCAN, "app", now);
        t->next = now;
        return;
    }
    if (G.f_off || now < t->next) return;
    t->next = now + 500; /* (TB18.1: twice a second, was once) */
    const int rows = dts_rows(C, t->id);
    if (rows > 0 && !t->job && now - t->scan_ms >= GT_READY_WAIT_MS) { /* (ShadowMount+ without the info route, or one that never says 200) */
        went_on(t, now, 1);
        return;
    }
    if (rows > 0 && !t->job && worker_free(WK_SMP)) post_job(t, GJ_INFO, 0);
    else if (rows == 0 && !t->rescanned && now - t->scan_ms >= 12000 && !(db & 1) && !t->job && worker_free(WK_SMP)) {
        t->rescanned = 1;
        post_job(t, GJ_RESCAN, 0);
    } else if (rows == 0 && t->rescanned && now - t->scan_ms >= GT_RESCAN_AGAIN_MS && !t->job) {
        /* TB18.1: ShadowMount+ took the scan, and the one more, and the tile never came: asked again from the start (helper 23 waited for ever) */
        hlog("game tile: %s: still not in the home screen's list %.0f s after ShadowMount+ took the scan: the scan is asked again", t->id,
             (double)(now - t->scan_ms) / 1000.0);
        set_phase(t, GP_WAIT_SCAN, "smp", now);
        t->next = now;
        return;
    }
    wait_log(t, now, "registering");
}

/* TB18.1: the tile is not on the home screen any more and nothing of it is installed: its folder gone for 10 s (a registration under way
 * when it went has ended by then), no /user/app/<ID>, no row in the users' tables. Then no uninstall is needed: TB18 consoles' removals
 * waited for one up to 91 min (it needs 6 s without any app; the shelf is one) while ShadowMount+ had nothing of the tile, or answered
 * "No such file or directory" when it came. */
static int tile_gone(const gt_slot *t, uint64_t now) {
    char dir[GT_PBUF];
    tile_dir(t, dir, sizeof(dir));
    if (!t->folder_gone_ms || now - t->folder_gone_ms < GT_GONE_SETTLE_MS || path_exists(dir) || user_has(C->user_app, t->id)) return 0;
    return dts_rows(C, t->id) == 0;
}

static void tick_removing(gt_slot *t, uint64_t now, const char *big, int db) {
    if (t->job) return; /* (its build or refresh stops first) */
    if (!G.f_nohide && t->rm_step < RS_PURGE && now >= t->hide_next && db_take()) {
        dts_visible(C, t->id, 0);
        t->hide_next = now + 2000;
    }
    if (t->rm_step == RS_HIDE) t->rm_step = RS_WAIT_APP;
    if (t->rm_step == RS_WAIT_APP) {
        if (own(t, big)) {
            if (strcmp(t->detail, "app") != 0) hlog("game tile: %s: its PS5SX3 runs: the tile is hidden and goes when that PS5SX3 is closed", t->id);
            snprintf(t->detail, sizeof(t->detail), "app");
            wait_log(t, now, "waiting for its PS5SX3 to close");
            return;
        }
        t->rm_step = RS_WAIT_SANDBOX;
        t->left_ms = now ? now : 1;
    }
    if (t->rm_step == RS_WAIT_SANDBOX) {
        if (own(t, big)) {
            t->rm_step = RS_WAIT_APP;
            return;
        }
        if (dts_sandbox(C, t->id) && now - t->left_ms < 60000) {
            if (strcmp(t->detail, "app") != 0) hlog("game tile: %s: its app sandbox is still there: the removal waits for it (60 s at most)", t->id);
            snprintf(t->detail, sizeof(t->detail), "app");
            return;
        }
        t->rm_step = RS_RM_FOLDER;
    }
    if (t->rm_step == RS_RM_FOLDER) {
        if (now < t->rmf_next) return;
        char dir[GT_PBUF];
        tile_dir(t, dir, sizeof(dir));
        if (path_exists(dir)) dts_rm_tree(C, dir); /* before the uninstall: no scan takes it up again meanwhile */
        if (path_exists(dir)) {
            /* TB18.1: a folder that does not go is said, and tried again every 5 s; the uninstall waits for it (a scan would take it up again).
             * Helper 23 went on: a TB18 console's next build met two such folders ("its folder (errno 17)") and the next helper removed them. */
            char left[300];
            left_of(dir, left, sizeof(left));
            if (t->rmf_tries++ % 12 == 0) hlog("game tile: %s: its folder does not go (try %d): %s", t->id, t->rmf_tries, left[0] ? left : "it went now");
            t->rmf_next = now + 5000;
            if (path_exists(dir)) return;
        }
        t->folder_gone_ms = now ? now : 1;
        t->gone_next = now + GT_GONE_SETTLE_MS;
        t->rm_step = RS_UNINSTALL;
    }
    if (t->rm_step == RS_UNINSTALL && now >= t->gone_next) {
        t->gone_next = now + 2000;
        if (tile_gone(t, now)) {
            hlog("game tile: %s: not on the home screen any more (no row, not installed) %.1f s after its folder went: no uninstall needed", t->id,
                 (double)(now - t->folder_gone_ms) / 1000.0);
            if (!G.f_nopurge && db_take()) { /* (what the users' tables do not show: its concept, content and metadata rows) */
                const int del = dts_purge_checked(C, t->id);
                if (del > 0) t->rows_deleted += del;
            }
            t->acc_ms = now ? now : 1;
            t->rm_step = RS_PURGE;
        }
    }
    if (t->rm_step == RS_UNINSTALL) {
        snprintf(t->detail, sizeof(t->detail), "%s", big[0] ? "app" : "smp");
        if (!idle_for(big, now, 6000)) {
            wait_log(t, now, "waiting for the apps to close before the uninstall");
            return;
        }
        if ((db & 1) || now < t->rm_next || !worker_free(WK_SMP)) return;
        wait_log(t, now, "waiting for ShadowMount+'s uninstall");
        post_job(t, GJ_UNINSTALL, 0);
        return;
    }
    if (t->rm_step == RS_PURGE) {
        snprintf(t->detail, sizeof(t->detail), "smp");
        int rows = dts_rows(C, t->id);
        const uint64_t age = now - t->acc_ms;
        if (rows < 0) { /* (the database busy: at the next look; TB18.1: let go after 90 s all the same, as with rows left) */
            if (age <= 90000) return;
            hlog("game tile: %s: the home screen's list could not be read for %.0f s after the uninstall: let go all the same", t->id, (double)age / 1000.0);
            t->rm_step = RS_DONE;
        }
        if (rows > 0) {
            const int due = (t->purges == 0 && age >= 1500) || (t->purges == 1 && age >= 10000) || (t->purges == 2 && age >= 30000);
            char dir[GT_PBUF];
            tile_dir(t, dir, sizeof(dir));
            if (!(due && !path_exists(dir) && (!user_has(C->user_app, t->id) || age >= 8000))) {
                if (!G.f_nohide && now >= t->hide_next && db_take()) { /* (hidden still, between the purges: the shell may show them again) */
                    dts_visible(C, t->id, 0);
                    t->hide_next = now + 2000;
                }
            } else {
                if (G.f_nopurge) {
                    t->purges++;
                } else if (db_take()) { /* (else the poll's write is taken: at the next one) */
                    t->purges++;
                    const int del = dts_purge_checked(C, t->id);
                    if (del > 0) t->rows_deleted += del;
                    if (del == -2) t->purges = 3; /* (a real game's concept: never) */
                    rows = dts_rows(C, t->id);
                    if (rows < 0) return;
                }
            }
        }
        if (rows == 0) {
            hlog("game tile: %s: gone from the home screen's list %.1f s after it was to go (%d leftover row(s) deleted)", t->id, (double)(now - t->since) / 1000.0,
                 t->rows_deleted);
            t->rm_step = RS_DONE;
        } else if (rows > 0 && age > 90000) {
            hlog("game tile: %s: STILL in the home screen's list %.0f s after the uninstall (rows %d, purged %d time(s)): let go all the same", t->id,
                 (double)age / 1000.0, rows, t->purges);
            t->rm_step = RS_DONE;
        }
    }
    if (t->rm_step == RS_DONE) {
        char title[128];
        snprintf(title, sizeof(title), "%s", t->title);
        release(t, "removed", t->why[0] ? t->why : "removed");
        notify_gt("%s was taken off the home screen.", title);
    }
}

static void tick_ok(gt_slot *t, uint64_t now, const char *big, int db, const char *sig) {
    if (t->show_due && db_take()) {
        dts_visible(C, t->id, 1); /* (an ID used before may have been left hidden) */
        t->show_due = 0;
    }
    if (big[0]) return; /* (upkeep only while no app runs) */
    if (now >= t->rows_next) {
        t->rows_next = now + 60000;
        const int rows = dts_rows(C, t->id);
        if (rows == 0) t->zero_looks++;
        else if (rows > 0) t->zero_looks = 0;
        if (t->zero_looks >= 3 && !G.f_off) {
            hlog("game tile: %s (\"%s\") is not in the home screen's list (3 looks): registered again", t->id, t->title);
            t->registered = 0;
            ledger_write(t, "want");
            set_phase(t, GP_WAIT_SCAN, "smp", now);
            t->scan_tries = 0;
            t->next = now;
            return;
        }
    }
    if (now >= t->check_next) {
        t->check_next = now + 60000;
        char why[120];
        if (!folder_ok(t, sig, why, sizeof(why))) {
            if (G.f_off) return;
            hlog("game tile: %s's folder is damaged (%s): made again in the same slot", t->id, why);
            t->rebuild = 1;
            set_phase(t, GP_BUILD_WAIT, "queued", now);
            t->next = now;
            return;
        }
        root_fix(t, big);
    }
    if (!G.f_off && !G.f_norefresh && sig[0] && strcmp(t->eboot, sig) != 0 && now >= t->refresh_next && now >= G.refresh_gap && !db &&
        idle_for(big, now, 10000) && !t->job && worker_free(WK_FILES)) {
        if (!room_ok()) {
            t->refresh_next = now + 600000;
            hlog("game tile: %s: not enough free space for the refresh after the PS5SX3 update: tried again in 10 min", t->id);
            return;
        }
        if (post_job(t, GJ_REFRESH, 0)) {
            set_phase(t, GP_REFRESHING, "-", now);
            hlog("game tile: %s: refreshed after a PS5SX3 update (eboot %s -> %s)", t->id, t->eboot, sig);
        }
    }
}

/* TB18.1: the next tile's folder made beforehand (the staged folder, w_stage): while game tiles are in use (one at least), once no app
 * has run for 5 s, the disc tile does nothing and no tile waits for its build or refresh, with room for the eboot.bin copy and 1 GB
 * beside it. Removed (on the files' worker) when no tile is left, with nogametile, gametile_removeall or gametile_nostage. */
static void stage_tick(uint64_t now, const char *big, int db, const char *sig) {
    if (now < G.stage_next) return;
    G.stage_next = now + 2000;
    int in_use = 0, busy = 0;
    for (int i = 0; i < GT_NIDS; i++) {
        const gt_slot *t = &G.s[i];
        in_use += counts(t);
        if (t->ph == GP_BUILD_WAIT || t->ph == GP_BUILDING || t->ph == GP_REFRESHING) busy = 1;
        if (t->ph == GP_OK && !G.f_norefresh && sig[0] && strcmp(t->eboot, sig) != 0 && now >= t->refresh_next) busy = 1;
    }
    if (G.f_off || G.f_removeall || G.f_nostage || !in_use) {
        char dir[GT_PBUF + 40], okf[GT_PBUF + 40];
        stage_paths(gt_dir(), dir, sizeof(dir), okf, sizeof(okf));
        if ((path_exists(dir) || path_exists(okf)) && now >= G.stage_fail_until && worker_free(WK_FILES)) {
            G.stage_dropped = !in_use ? 1 : 2;
            post_job(NULL, GJ_STAGE, 1);
        }
        return;
    }
    if (!sig[0] || busy || db || !idle_for(big, now, GT_STAGE_IDLE_MS) || now < G.stage_fail_until || !worker_free(WK_FILES)) return;
    char why[160];
    if (stage_ready(sig, why, sizeof(why))) return;
    if (!room_ok()) {
        if (!G.stage_room_said) hlog("game tile: the next tile's folder is not made beforehand: less than its eboot.bin copy and 1 GB free in %s", C->homebrew);
        G.stage_room_said = 1;
        return;
    }
    G.stage_room_said = 0;
    if (post_job(NULL, GJ_STAGE, 0)) hlog("game tile: the next tile's folder is made beforehand (%s)", why);
}

/* ------------------------------------------------------------------ */
/* state.txt (§3.2)                                                    */
/* ------------------------------------------------------------------ */
static const char *status_of(const gt_slot *t) {
    switch (t->ph) {
    case GP_BUILD_WAIT:
    case GP_BUILDING: return "building";
    case GP_WAIT_SCAN: return "waiting";
    case GP_REGISTERING: return "registering";
    case GP_OK: return "ok";
    case GP_REFRESHING: return "refreshing";
    case GP_REMOVING: return "removing";
    default: return NULL;
    }
}

static void state_flush(uint64_t now, int force) {
    static char body[GT_STATE_MAX];
    char head[400];
    int count = 0;
    for (int i = 0; i < GT_NIDS; i++) count += counts(&G.s[i]);
    if (now >= G.free_next) {
        G.free_next = now + 30000;
        const uint64_t f = free_bytes(C->homebrew);
        G.free_mb = f == UINT64_MAX ? -1 : (long long)(f >> 20);
    }
    const int hl = snprintf(head, sizeof(head), "ps5sx3-game-tiles\t1\thelper=%d\tpid=%d\tenabled=%d\tmax=%d\tcount=%d\tfree_mb=%lld", HELPER_VERSION, (int)getpid(),
                            !G.f_off && !G.f_removeall, max_tiles(), count, G.free_mb);
    size_t k = 0;
    const size_t room = GT_STATE_MAX - (size_t)hl - 40;
    for (int i = 0; i < GT_NIDS; i++) {
        const gt_slot *t = &G.s[i];
        const char *st = status_of(t);
        if (!st) continue;
        char line[2400];
        size_t l = 0;
        l += (size_t)snprintf(line + l, sizeof(line) - l, "tile\t%s\t%s\t", t->id, st);
        const char *detail = t->ph == GP_BUILD_WAIT ? (!t->tries && !strcmp(t->detail, "queued") ? "queued" : "retry") : t->ph == GP_BUILDING ? "copying" : t->detail;
        if (t->ph == GP_REGISTERING || t->ph == GP_REFRESHING) detail = "-";
        l += put_field(line + l, sizeof(line) - l, detail);
        line[l++] = '\t';
        l += put_field(line + l, sizeof(line) - l, t->path);
        line[l++] = '\t';
        l += put_field(line + l, sizeof(line) - l, t->key);
        line[l++] = '\t';
        l += put_field(line + l, sizeof(line) - l, t->title);
        line[l++] = '\n';
        if (k + l >= room) break;
        memcpy(body + k, line, l);
        k += l;
    }
    /* the req lines, the newest first, 10 min */
    int order[GT_REQ_KEEP], no = 0;
    for (int i = 0; i < GT_REQ_KEEP; i++)
        if (G.req[i].name[0] && now - G.req[i].ms <= GT_REQ_KEEP_MS) order[no++] = i;
        else if (G.req[i].name[0]) memset(&G.req[i], 0, sizeof(G.req[i]));
    for (int a = 1; a < no; a++)
        for (int b = a; b > 0 && G.req[order[b]].ms > G.req[order[b - 1]].ms; b--) {
            const int x = order[b];
            order[b] = order[b - 1];
            order[b - 1] = x;
        }
    for (int i = 0; i < no; i++) {
        const gt_reqline *r = &G.req[order[i]];
        char line[1400];
        size_t l = (size_t)snprintf(line, sizeof(line), "req\t");
        l += put_field(line + l, sizeof(line) - l, r->name);
        line[l++] = '\t';
        l += put_field(line + l, sizeof(line) - l, r->result);
        line[l++] = '\t';
        l += put_field(line + l, sizeof(line) - l, r->path);
        l += (size_t)snprintf(line + l, sizeof(line) - l, "\t%lld\n", r->wall);
        if (l >= sizeof(line) - 1 || k + l >= room) break;
        memcpy(body + k, line, l);
        k += l;
    }
    body[k] = 0;
    /* written only when it changed (time= aside) */
    static char key[GT_STATE_MAX + 400];
    const size_t kl = (size_t)hl + k;
    memcpy(key, head, (size_t)hl);
    memcpy(key + hl, body, k + 1);
    if (!force && !strcmp(key, g_state_last)) return;
    char *file = (char *)malloc(GT_STATE_MAX + 64);
    if (!file) return;
    const int fl = snprintf(file, GT_STATE_MAX + 64, "%s\ttime=%lld\n%s", head, (long long)time(NULL), body);
    char p[GT_PBUF];
    snprintf(p, sizeof(p), "%s/state.txt", gt_dir());
    if (fl > 0 && fl <= GT_STATE_MAX && write_atomic(p, file, (size_t)fl, 0666) == 0) memcpy(g_state_last, key, kl + 1);
    free(file);
}

/* ------------------------------------------------------------------ */
/* The start (§4.10)                                                   */
/* ------------------------------------------------------------------ */
/* a tile folder's leftovers of an interrupted copy, link or write: *.gtn, *.gtl, *.gtc, *.tmp */
static int clean_strays(const char *dir, int depth) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *nm = e->d_name;
        if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
        char p[GT_PBUF + 300];
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", dir, nm) >= sizeof(p)) continue;
        struct stat st;
        if (lstat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth < 5) n += clean_strays(p, depth + 1);
        } else if (ends_with(nm, ".gtn") || ends_with(nm, ".gtl") || ends_with(nm, ".gtc") || ends_with(nm, ".tmp")) {
            if (unlink(p) == 0) n++;
        }
    }
    closedir(d);
    return n;
}

/* a folder under <gtdir>/eboot or <gtdir>/stage only: removed without following a link */
static void rm_local(const char *path, int depth) {
    struct stat st;
    if (depth > 8 || lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char c[GT_PBUF + 300];
            if ((size_t)snprintf(c, sizeof(c), "%s/%s", path, e->d_name) < sizeof(c)) rm_local(c, depth + 1);
        }
        if (d) closedir(d);
        rmdir(path);
    } else {
        unlink(path);
    }
}

/* gametile_shared: the version folders no tile links to any more (their eboot.bin has one link) */
static void shared_cleanup(const char *sig) {
    char base[GT_PBUF], cur[64];
    snprintf(base, sizeof(base), "%s/eboot", gt_dir());
    snprintf(cur, sizeof(cur), "%s", sig);
    for (char *c = cur; *c; c++)
        if (*c == ' ') *c = '-';
    DIR *d = opendir(base);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, cur)) continue;
        char p[GT_PBUF + 300], q[GT_PBUF + 320];
        snprintf(p, sizeof(p), "%s/%s", base, e->d_name);
        snprintf(q, sizeof(q), "%s/eboot.bin", p);
        struct stat st;
        if (lstat(q, &st) == 0 && st.st_nlink > 1) continue;
        rm_local(p, 0);
        hlog("game tile: the shared eboot copy %s removed (no tile links to it)", p);
    }
    if (d) closedir(d);
}

static void adopt(uint64_t now) {
    G.adopted = 1;
    ensure_dirs();
    char p[GT_PBUF], sig[64] = "";
    dts_eboot_sig(C, sig, sizeof(sig));
    snprintf(p, sizeof(p), "%s/next.txt", gt_dir());
    char *nt = read_file(p, NULL, 32);
    if (nt) {
        const int v = atoi(nt);
        G.next = v >= 0 ? v % GT_NIDS : 0;
        free(nt);
    }
    /* stale requests */
    {
        char dir[GT_PBUF];
        snprintf(dir, sizeof(dir), "%s/requests", gt_dir());
        char **v;
        const int n = list_requests(dir, &v);
        const long long wall = (long long)time(NULL) * 1000;
        for (int i = 0; i < n; i++) {
            long long ms = 0;
            req_name_ok(v[i], &ms);
            if (wall - ms <= GT_REQ_STALE_MS) continue;
            char q[GT_PBUF + 80];
            snprintf(q, sizeof(q), "%s/%s", dir, v[i]);
            unlink(q);
            req_note(v[i], "failed:stale", "");
            hlog("game tile: request %s is older than 10 min: dropped (failed:stale)", v[i]);
        }
        free_names(v, n);
    }
    char said[600] = "";
    size_t sl = 0;
    int taken = 0;
    for (int i = 0; i < GT_NIDS; i++) {
        gt_slot *t = &G.s[i];
        slot_clear(t);
        snprintf(t->id, sizeof(t->id), "PPSA993%02d", GT_ID_FIRST + i);
        char dir[GT_PBUF], lp[GT_PBUF], mk[GT_PBUF + 40], sys[GT_PBUF + 40], sysn[GT_PBUF + 40];
        tile_dir(t, dir, sizeof(dir));
        ledger_path(t, lp, sizeof(lp));
        snprintf(mk, sizeof(mk), "%s/" GT_MARKER, dir);
        snprintf(sys, sizeof(sys), "%s/sce_sys", dir);
        snprintf(sysn, sizeof(sysn), "%s/sce_sys.new", dir);
        char *ledger = read_file(lp, NULL, 16384);
        char *marker = read_file(mk, NULL, 4096);
        char st[16] = "";
        if (ledger) kv(ledger, "state", st, sizeof(st));
        const int folder = is_dir(dir);
        const int has_ledger = ledger && kv_has(ledger, "state");
        const int marker_ok = marker && !strncmp(marker, "ps5sx3-game-tile 1\n", 19);
        const char *what = NULL;
        if (!folder) {
            if (!has_ledger || !strcmp(st, "free")) {
                t->ph = GP_FREE;
                if (has_ledger && user_has(C->user_app, t->id)) {
                    fields_from(t, ledger);
                    t->ph = GP_OK;
                    start_remove(t, "still installed without its folder", now);
                    what = "removing";
                }
            } else if (!strcmp(st, "removing")) {
                fields_from(t, ledger);
                t->ph = GP_OK;
                start_remove(t, "its removal had not finished", now);
                what = "removing";
            } else {
                char abs[GT_PBUF];
                if (fields_from(t, ledger) && gt_expand(t->path, C->root, abs, sizeof(abs)) && game_at(abs, NULL)) {
                    set_phase(t, GP_BUILD_WAIT, "queued", now);
                    t->rebuild = 1;
                    t->next = now;
                    what = "made again (no folder)";
                } else {
                    t->ph = GP_OK;
                    start_remove(t, "no folder and its game is not there", now);
                    what = "removing";
                }
            }
        } else if ((!has_ledger || !strcmp(st, "free")) && !marker && !path_exists(sysn)) { /* (a "free" ID of ours someone else's folder took since) */
            t->ph = GP_FOREIGN;
            hlog("game tile: %s is not ours (a folder without our marker%s): left alone", t->id, has_ledger ? ", the ID let go" : " or ledger");
        } else if (has_ledger && !strcmp(st, "removing")) {
            fields_from(t, ledger);
            t->ph = GP_OK;
            start_remove(t, "its removal had not finished", now);
            what = "removing";
        } else if (has_ledger && !strcmp(st, "free")) {
            fields_from(t, ledger);
            t->ph = GP_OK;
            start_remove(t, "a folder of a tile that was let go", now);
            what = "removing";
        } else {
            int ok = has_ledger ? fields_from(t, ledger) : 0;
            if (!ok && marker_ok) {
                ok = fields_from(t, marker);
                char tile[16] = "";
                kv(marker, "tile", tile, sizeof(tile));
                if (ok && strcmp(tile, t->id) != 0) ok = 0;
                if (ok) {
                    t->registered = 0;
                    hlog("game tile: %s: its ledger made again from its marker", t->id);
                    ledger_write(t, "want");
                }
            }
            if (!ok) {
                t->ph = GP_OK;
                start_remove(t, "a folder of ours that cannot be read", now);
                what = "removing";
            } else {
                const int n = clean_strays(dir, 0);
                if (n) hlog("game tile: %s: %d leftover temporary file(s) removed", t->id, n);
                char why[120];
                if (path_exists(sysn) && !path_exists(sys)) {
                    set_phase(t, GP_BUILD_WAIT, "queued", now);
                    t->rebuild = 1;
                    t->next = now;
                    what = "made again (half made)";
                } else if (!folder_ok(t, sig, why, sizeof(why))) {
                    set_phase(t, GP_BUILD_WAIT, "queued", now);
                    t->rebuild = 1;
                    t->next = now;
                    hlog("game tile: %s: %s", t->id, why);
                    what = "made again (damaged)";
                } else {
                    if (t->registered) {
                        set_phase(t, GP_OK, "-", now);
                        t->rows_next = now + 5000;
                        t->check_next = now + 60000;
                    } else {
                        set_phase(t, GP_WAIT_SCAN, "smp", now);
                        t->next = now;
                    }
                    dts_whitelist_add(C, t->id);
                    root_fix(t, "");
                    what = t->registered ? "ok" : "to be registered";
                }
            }
        }
        free(ledger);
        free(marker);
        if (what) {
            taken++;
            if (sl + 80 < sizeof(said)) sl += (size_t)snprintf(said + sl, sizeof(said) - sl, "%s%s %s", sl ? ", " : "", t->id, what);
        }
    }
    shared_cleanup(sig);
    hlog("game tile: %d tile(s) taken over (%s)", taken, sl ? said : "none");
    G.gone_next = now + 120000;
    G.label_next = now + 5000;
    G.stage_next = now + 10000; /* (TB18.1: the staged folder looked at once the tiles have settled) */
}

/* ------------------------------------------------------------------ */
/* The look                                                            */
/* ------------------------------------------------------------------ */
static void flags_refresh(uint64_t now) {
    if (G.flags_next && now < G.flags_next) return;
    G.flags_next = now + 1000;
    G.f_off = flagf("nogametile");
    G.f_removeall = flagf("gametile_removeall");
    /* (PS5SX3 TB23: opt-in for a while with helper 30, on again by default, the owner: "On for everyone"; see disc_tile.c label_range_on) */
    G.f_noplatform = flagf("gametile_noplatform") || flagf("disctile_noplatform");
    G.f_nopurge = flagf("gametile_nopurge");
    G.f_nohide = flagf("gametile_nohide");
    G.f_norefresh = flagf("gametile_norefresh");
    G.f_keepmissing = flagf("gametile_keepmissing");
    G.f_notify = flagf("gametile_notify");
    G.f_noquiet = flagf("gametile_noquiet");
    G.f_shared = flagf("gametile_shared");
    G.f_nostage = flagf("gametile_nostage");
    if (G.f_off != G.off_said) hlog("game tile: flag nogametile %s", G.f_off ? "on: no new tiles (removals still finish; the tiles there keep working)" : "off");
    G.off_said = G.f_off;
}

static void label_tick(uint64_t now, const char *big) {
    if (G.f_off || G.f_noplatform || big[0]) return;
    const int burst = now < G.label_burst_until;
    if (!burst && now < G.label_next) return;
    const char *ids[GT_NIDS];
    int n = 0;
    for (int i = 0; i < GT_NIDS; i++)
        if (G.s[i].ph == GP_OK || G.s[i].ph == GP_REFRESHING) ids[n++] = G.s[i].id;
    if (!n || !db_take()) return;
    G.label_next = now + 30000;
    dts_label_ps3(C, ids, n);
}

void game_tile_config_init(gt_config *g) {
    memset(g, 0, sizeof(*g));
    g->dir = GT_DIR;
    g->max_tiles = GT_MAX_TILES;
}

void game_tile_poll(const dt_config *c, const gt_config *g) {
    C = c;
    GC = g;
    const uint64_t now = now_ms();
    if (!G.init) {
        G.init = 1;
        G.start_ms = now;
        G.big_seen_ms = now;
        for (int i = 0; i < GT_NIDS; i++) snprintf(G.s[i].id, sizeof(G.s[i].id), "PPSA993%02d", GT_ID_FIRST + i);
    }
    flags_refresh(now);
    const int quiet = G.f_noquiet ? 0 : (g->quiet ? g->quiet() : sys_quiet());
    if (quiet) {
        if (!G.quiet_said) hlog("game tile: the console shuts down or goes to rest: nothing is done until it works again");
        G.quiet_said = 1;
        return;
    }
    if (G.quiet_said) hlog("game tile: the console works again");
    G.quiet_said = 0;
    if (now - G.start_ms < 3000) return;
    G.db_used = 0;
    char big[32];
    big_app(big);
    if (big[0]) G.big_seen_ms = now;
    if (!G.adopted) {
        adopt(now);
        state_flush(now, 1);
        snprintf(G.big_last, sizeof(G.big_last), "%s", big);
        return;
    }
    if (gt_is_tile_id(G.big_last) && strcmp(big, G.big_last) != 0) G.label_burst_until = now + 10000; /* (the shell writes platform 0 back at close) */
    job_done(now);
    for (int i = 0; i < GT_NIDS; i++) /* (a refresh stops when its tile's PS5SX3 starts: nothing renamed) */
        if (G.s[i].ph == GP_REFRESHING && G.s[i].job && own(&G.s[i], big)) cancel_files_job(&G.s[i]);
    const int db = disc_tile_busy();
    if (G.f_removeall) {
        if (!G.removeall_said) hlog("game tile: flag gametile_removeall: every game tile goes");
        G.removeall_said = 1;
        for (int i = 0; i < GT_NIDS; i++)
            if (active(&G.s[i]) && G.s[i].ph != GP_REMOVING && !G.s[i].cancel_release) start_remove(&G.s[i], "flag gametile_removeall", now);
    } else {
        G.removeall_said = 0;
    }
    requests_tick(now);
    char sig[64] = "";
    dts_eboot_sig(C, sig, sizeof(sig));
    const int gone_due = now >= G.gone_next && !big[0];
    if (gone_due) G.gone_next = now + 600000;
    for (int i = 0; i < GT_NIDS; i++) {
        gt_slot *t = &G.s[i];
        switch (t->ph) {
        case GP_BUILD_WAIT: tick_build_wait(t, now, big, db, sig); break;
        case GP_WAIT_SCAN: tick_wait_scan(t, now, big, db); break;
        case GP_REGISTERING: tick_registering(t, now, big, db); break;
        case GP_OK:
            if (gone_due) gone_look(t, now);
            if (t->ph == GP_OK) tick_ok(t, now, big, db, sig);
            break;
        case GP_REMOVING: tick_removing(t, now, big, db); break;
        default: break;
        }
    }
    if (gone_due) ghost_look();
    label_tick(now, big);
    stage_tick(now, big, db, sig);
    state_flush(now, 0);
    snprintf(G.big_last, sizeof(G.big_last), "%s", big);
}

void game_tile_end(const dt_config *c, const gt_config *g) {
    C = c;
    GC = g;
    worker_stop();
    int n = 0;
    for (int i = 0; i < GT_NIDS; i++) n += active(&G.s[i]);
    hlog("game tile: the helper leaves; %d tile(s) stay for the next helper (their ledgers and markers)", n);
}

void game_tile_reset(void) {
    worker_stop();
    memset(&G, 0, sizeof(G));
    g_state_last[0] = 0;
}
