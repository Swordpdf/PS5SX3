/* PS5SX3 Helper, version 19: the disc tile (see disc_tile.h for what it does and why).
 *
 * Copyright (C) 2026 swordpdf; after PS5SX2's disc tiles (disctile.c, payloads 171-171j).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "disc_tile.h"
#include "appdb_watch.h"
#include "disc_state.h"
#include "game_tile_ids.h" /* (version 23) */
#include "helper.h"
#include "helper_platform.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <sqlite3.h>

#include "sys_calls.h"

static const char *const k_ids[DT_NSLOTS] = {DT_ID_0, DT_ID_1, DT_ID_2, DT_ID_3};
#define DT_PROBE_ID "PPSA99339"      /* not a title: ShadowMount+ asked to uninstall it answers 409 while it is busy, else 404 */
#define DT_SYS_DISC_IDS "('NPXS40144','NPXS40148','NPXS40149','NPXS40150')" /* the system's "Unsupported Disc" tile and its cousins */
#define DT_GRACE_MS 20000u          /* a tile taken over from an earlier helper waits this long for its disc */
#define DT_OUT_MS 1000u             /* the disc service says "none" this long: the disc is out */
#define DT_RELAUNCH_MS 20000u       /* version 21: a tile's PS5SX3 back within this of closing: not a press */
#define DT_REQ_TTL_MS 60000u        /* version 21: a press's start request the title has not taken by then is removed */
#define DT_PRESS_MS 60000u          /* a press waits this long for its disc to be ready to start */
#define DT_READY_WAIT_MS 30000u     /* a registered tile not in the home screen's list by then is let through (logged) */

int dt_is_tile_id(const char *tid) {
    if (!tid) return 0;
    if (gt_is_tile_id(tid)) return 1; /* version 23: the game tiles' IDs (game_tile.h) count as ours too */
    for (int i = 0; i < DT_NSLOTS; i++)
        if (strncmp(tid, k_ids[i], 9) == 0) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */
typedef struct {
    int used;              /* a folder of ours is there for a disc (made, or taken over from an earlier helper) */
    int adopted;           /* taken over */
    char id[32], title[256];
    int scan_pending;      /* ShadowMount+ has not taken the scan yet */
    uint64_t scan_next;
    int scan_tries;
    int scan_app;          /* TB18.1: an app ran at the last try (the next one at once when it closed) */
    int ready;             /* in the home screen's list and known to ShadowMount+ */
    uint64_t made_ms, scan_ms, ready_next, seen_ms; /* (seen: when the disc service named the disc) */
    int64_t seen_wall;     /* when the disc service named the disc (unix time) */
    int64_t since;         /* when the disc went in (unix time, the disc service's) */
    int rescanned;         /* the scan asked once more (ready_tick) */
    /* the removal */
    int removing;
    char why[96];
    uint64_t out_ms, rm_next;
    int rm_tries;
    int waiting_app;       /* its own PS5SX3 runs (1), its sandbox is there (2), taken as left behind (3): the folder stays until then */
    uint64_t app_gone_ms;  /* its sandbox first seen without the app running */
    int row_hidden;
} dt_slot;

typedef struct {
    int active, accepted, purges, rows_deleted;
    uint64_t out_ms, acc_ms, last_look;
} dt_gone;

static struct {
    int init;
    uint64_t start_ms;
    dt_slot s[DT_NSLOTS];
    dt_gone g[DT_NSLOTS];
    int next;              /* the ring's next slot */
    uint64_t none_since;   /* the disc service said "no disc" since (0: it names one) */
    uint64_t next_hide;
    int hid_system;        /* this run hid the system's disc tile */
    int shown_for_flag;    /* put back since nodisctile / disctile_nohide appeared */
    int backup_done;
    int quiet_done;
    char big_last[32];     /* the running big app at the last look */
    int big_seen;
    int platform_cols_said;
    uint64_t platform_next;
    uint64_t hide_seen_logged; /* the PS3 disc (its seen time) whose early hide was logged */
    uint64_t left_ms[DT_NSLOTS]; /* when each tile's PS5SX3 last closed after a press started a game in it (version 21) */
    int started_game[DT_NSLOTS]; /* a press wrote a start request for the tile's PS5SX3 that runs */
    uint64_t req_ms;       /* when the press's start request was written */
    struct {               /* a tile pressed (press_tick) */
        int active, slot, chose;
        char id[32];
        uint64_t until, chose_at;
    } press;
    char req_id[32];       /* the disc whose start request a press of its tile wrote */
    uint64_t build_retry;  /* a failed build is tried again from then on */
    char build_fail_id[32];
    char want_id[32];
    uint64_t want_ms;
    int64_t want_wall;
    int off_said, nohide_said;
    uint64_t stage_next;   /* the staged tile looked at again from then on */
    int stage_off_said, stage_room_said;
} G;

static void stage_stop_worker(void);
static void platform_reset(void);
static void gd_reset(void);
void disc_tile_reset(void) {
    stage_stop_worker();
    gd_reset(); /* (version 22: the guard stopped, its connection closed) */
    memset(&G, 0, sizeof(G));
    platform_reset();
}

/* ------------------------------------------------------------------ */
/* Small things                                                        */
/* ------------------------------------------------------------------ */
static const dt_config *C;
static volatile int g_stage_running, g_stage_cancel, g_stage_failed; /* the staging thread (version 21) */
static int valid_title_id(const char *id);

static uint64_t now_ms(void) { return C->now_ms ? C->now_ms() : plat_now_ms(); }
static int flag(const char *name) { return C->flag ? C->flag(name) : helper_flag(name); }
static int big_app(char out[32]) {
    memset(out, 0, 32);
    return C->big_app ? C->big_app(out) : plat_big_app(out);
}

/* A notification about the tiles: only with flag disctile_notify (PS5SX2's testers did not want popups for the tile mechanics). */
static void notify_tile(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void notify_tile(const char *fmt, ...) {
    char msg[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (flag("disctile_notify")) hnotify("%s", msg);
    else hlog("disc tile: (notification not shown, flag disctile_notify) %s", msg);
}

static int path_exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

static char *read_file(const char *path, size_t *n_out, size_t max) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *b = (char *)malloc(max + 1);
    if (!b) {
        fclose(f);
        return NULL;
    }
    const size_t n = fread(b, 1, max, f);
    fclose(f);
    b[n] = 0;
    if (n_out) *n_out = n;
    return b;
}

static int write_file(const char *path, const void *data, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    const int ok = fwrite(data, 1, n, f) == n;
    return (fclose(f) == 0 && ok) ? 0 : -1;
}

/* whole and atomic: a temporary file, then a rename */
static int write_file_atomic(const char *path, const void *data, size_t n) {
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (write_file(tmp, data, n) != 0) {
        unlink(tmp);
        return -1;
    }
    chmod(tmp, 0666);
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static void mkdirs(const char *path) {
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            mkdir(tmp, 0777);
            *p = '/';
        }
    mkdir(tmp, 0777);
}

/* Only below the homebrew folder, only one of our IDs' folders: a tree removed without following a link. */
static void rm_tree_in(const char *path, int depth) {
    struct stat st;
    if (depth > 12 || lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                dt_guard_yield(); /* (version 22: a tile's ~2000 links take seconds to remove: the guard looks meanwhile, every 5 ms at most) */
                char c[1200];
                if ((size_t)snprintf(c, sizeof(c), "%s/%s", path, e->d_name) >= sizeof(c)) continue;
                rm_tree_in(c, depth + 1);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void tile_dir(int slot, char *out, size_t max) { snprintf(out, max, "%s/%s", C->homebrew, k_ids[slot]); }

/* an app sandbox of the title (<sandbox>/<ID>_NNN): its app runs, or is being closed */
static int sandbox_present(const char *tid) {
    DIR *d = opendir(C->sandbox ? C->sandbox : "/mnt/sandbox");
    if (!d) return 0;
    int found = 0;
    struct dirent *e;
    while (!found && (e = readdir(d)) != NULL) found = strncmp(e->d_name, tid, 9) == 0 && e->d_name[9] == '_';
    closedir(d);
    return found;
}

static void rm_tile_folder(int slot) {
    char dir[600];
    tile_dir(slot, dir, sizeof(dir));
    rm_tree_in(dir, 0);
}

/* A copy whose bytes are read back and compared (PS5SX2 171d: a copy that came out mixed crashed a tile's app at its first instructions). */
static int copy_file(const char *from, const char *to) {
    FILE *in = fopen(from, "rb");
    if (!in) return -1;
    FILE *out = fopen(to, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    char *buf = (char *)malloc(1 << 20);
    int ok = buf != NULL;
    size_t n;
    unsigned mib = 0;
    while (ok && (n = fread(buf, 1, 1 << 20, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) ok = 0;
        if (g_helper_stop || g_stage_cancel) ok = 0;
        if (++mib % 4 == 0) dt_guard_yield(); /* (version 22: the guard looks meanwhile; nothing on the staging thread) */
    }
    if (ferror(in)) ok = 0;
    fclose(in);
    free(buf);
    return (fclose(out) == 0 && ok) ? 0 : -1;
}

static int files_equal(const char *a, const char *b) {
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    char *ba = (char *)malloc(1 << 16), *bb = (char *)malloc(1 << 16);
    int eq = fa && fb && ba && bb;
    while (eq) {
        if (g_helper_stop || g_stage_cancel) {
            eq = 0;
            break;
        }
        const size_t na = fread(ba, 1, 1 << 16, fa), nb = fread(bb, 1, 1 << 16, fb);
        if (na != nb || memcmp(ba, bb, na) != 0) eq = 0;
        else if (na == 0) break;
        dt_guard_yield(); /* (version 22) */
    }
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    free(ba);
    free(bb);
    return eq;
}

/* A file the tile runs (eboot.bin, sce_module/): copied with every execute bit and checked, or (flag disctile_link) hard-linked. */
static int put_exec_file(const char *from, const char *to, int link_mode) {
    if (link_mode) {
        if (link(from, to) == 0) {
            chmod(to, 0777); /* (the same file as PS5SX3's own: it runs from there already) */
            return 0;
        }
        hlog("disc tile: %s could not be linked (errno %d): copied", to, errno);
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        unlink(to);
        if (copy_file(from, to) == 0 && files_equal(from, to)) {
            chmod(to, 0777);
            return 0;
        }
        hlog("disc tile: the copy %s -> %s failed or differs (attempt %d)", from, to, attempt + 1);
    }
    unlink(to);
    return -1;
}

/* "<size> <mtime>" of PS5SX3's eboot.bin: a tile made from another one is made again */
static int eboot_sig(char *out, size_t max) {
    char p[600];
    struct stat st;
    snprintf(p, sizeof(p), "%s/eboot.bin", C->title_dir);
    if (stat(p, &st) != 0) return 0;
    snprintf(out, max, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    return 1;
}

static int valid_title_id(const char *id) {
    if (!id || strlen(id) != 9) return 0;
    for (int i = 0; i < 4; i++)
        if (id[i] < 'A' || id[i] > 'Z') return 0;
    for (int i = 4; i < 9; i++)
        if (id[i] < '0' || id[i] > '9') return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* ShadowMount+'s API                                                  */
/* ------------------------------------------------------------------ */
/* Version 22: a wait on the socket in 50 ms slices up to `deadline` (plat_now_ms), the guard looking in between (dt_guard_yield): 1 ready,
 * 0 the time is up, -1 an error */
static int smp_wait(int fd, short events, uint64_t deadline) {
    for (;;) {
        const uint64_t t = plat_now_ms();
        if (t >= deadline) return 0;
        const uint64_t left = deadline - t;
        struct pollfd p = {fd, events, 0};
        const int n = poll(&p, 1, (int)(left < 50 ? left : 50));
        if (n > 0) return 1;
        if (n < 0 && errno != EINTR) return -1;
        dt_guard_yield();
    }
}

static int smp_http(const char *method, const char *route, const char *body, char *reply, size_t reply_size) {
    if (reply_size) reply[0] = 0;
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(10101);
    sa.sin_addr.s_addr = htonl(0x7f000001u);
    /* version 22: not blocking (connect, send, recv within 5 s each, as before), so the tile thread's guard looks while ShadowMount+ answers */
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        int err = errno;
        socklen_t el = sizeof(err);
        if (err != EINPROGRESS || smp_wait(fd, POLLOUT, plat_now_ms() + 5000) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) != 0 || err != 0) {
            close(fd);
            return -1;
        }
    }
    char req[1200];
    const int n = snprintf(req, sizeof(req),
                           "%s %s HTTP/1.1\r\nHost: 127.0.0.1:10101\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                           method, route, strlen(body), body);
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        close(fd);
        return -1;
    }
    const uint64_t send_until = plat_now_ms() + 5000;
    for (int sent = 0; sent < n;) {
        const ssize_t w = send(fd, req + sent, (size_t)(n - sent), 0);
        if (w > 0) {
            sent += (int)w;
            continue;
        }
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && smp_wait(fd, POLLOUT, send_until) == 1) continue;
        close(fd);
        return -1;
    }
    char buf[2048];
    size_t got = 0;
    const uint64_t recv_until = plat_now_ms() + 5000;
    while (got < sizeof(buf) - 1) {
        const ssize_t r = recv(fd, buf + got, sizeof(buf) - 1 - got, 0);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r == 0) break;
        if ((errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && smp_wait(fd, POLLIN, recv_until) == 1) continue;
        break;
    }
    buf[got] = 0;
    close(fd);
    int code = 0;
    if (sscanf(buf, "HTTP/1.%*d %d", &code) != 1) code = 0;
    const char *json = strstr(buf, "\r\n\r\n");
    if (reply_size) snprintf(reply, reply_size, "%s", json ? json + 4 : "");
    return code;
}

static int smp(const char *method, const char *route, const char *body, char *reply, size_t reply_size) {
    const int code = C->smp ? C->smp(method, route, body, reply, reply_size) : smp_http(method, route, body, reply, reply_size);
    if (code <= 0) {
        static uint64_t said;
        const uint64_t t = now_ms();
        if (!said || t - said >= 30000) {
            said = t ? t : 1;
            hlog("disc tile: ShadowMount+'s API (127.0.0.1:10101) does not answer: is ShadowMount+ loaded? (said once in 30 s)");
        }
    }
    return code;
}

/* busy: it holds a title active, or scans (1), free (0), no answer (-1) */
static int smp_busy(void) {
    char reply[200];
    const int code = smp("POST", "/api/v1/games/uninstall", "{\"title_id\":\"" DT_PROBE_ID "\"}", reply, sizeof(reply));
    if (code <= 0) return -1;
    return code == 409 ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* ShadowMount+'s own popup: quiet_mode                                */
/* ------------------------------------------------------------------ */
/* The last uncommented "quiet_mode = v" line: its start and end; 1 for a true value, 0 for another, -1 for none. */
static int ini_quiet_line(const char *txt, size_t *start, size_t *end) {
    int val = -1;
    const size_t n = strlen(txt);
    size_t pos = 0;
    while (pos < n) {
        size_t eol = pos;
        while (eol < n && txt[eol] != '\n') eol++;
        const size_t next = eol < n ? eol + 1 : eol;
        const char *p = txt + pos, *e = txt + eol;
        while (p < e && (*p == ' ' || *p == '\t')) p++;
        if (e - p > 10 && *p != '#' && *p != ';' && strncasecmp(p, "quiet_mode", 10) == 0) {
            const char *q = p + 10;
            while (q < e && (*q == ' ' || *q == '\t')) q++;
            if (q < e && *q == '=') {
                q++;
                while (q < e && (*q == ' ' || *q == '\t')) q++;
                char v[16];
                size_t k = 0;
                while (q < e && *q != ' ' && *q != '\t' && *q != '\r' && *q != '#' && *q != ';' && k < sizeof(v) - 1) v[k++] = (char)tolower((unsigned char)*q++);
                v[k] = 0;
                val = (!strcmp(v, "1") || !strcmp(v, "true") || !strcmp(v, "yes") || !strcmp(v, "on")) ? 1 : 0;
                *start = pos;
                *end = next;
            }
        }
        pos = next;
    }
    return val;
}

/* quiet_mode=1 (ShadowMount+ applies a change of its config.ini at once), what it was kept; flag disctile_smnotify puts it back. Once a run,
 * before the first tile. Only that one line is touched. */
static void smp_quiet_ensure(void) {
    if (G.quiet_done) return;
    G.quiet_done = 1;
    if (!C->smp_config || !C->smp_config[0]) return;
    char was_file[700];
    snprintf(was_file, sizeof(was_file), "%s/smp-quiet-was.txt", C->work);
    const int keep = flag("disctile_smnotify");
    size_t n = 0, ls = 0, le = 0;
    char *cfg = read_file(C->smp_config, &n, 256 << 10);
    if (!cfg && keep) return;
    const int cur = cfg ? ini_quiet_line(cfg, &ls, &le) : -1;
    char *out = (char *)malloc(n + 64);
    if (!out) {
        free(cfg);
        return;
    }
    size_t o = 0;
    const char *what = NULL;
    if (!keep) {
        if (cur == 1 || !cfg) { /* quiet already, or no ShadowMount+ config to change */
            free(cfg);
            free(out);
            return;
        }
        if (!path_exists(was_file)) write_file(was_file, cur < 0 ? "absent\n" : "0\n", cur < 0 ? 7 : 2);
        if (cur >= 0) {
            memcpy(out, cfg, ls);
            o = ls;
            o += (size_t)snprintf(out + o, 64, "quiet_mode=1\n");
            memcpy(out + o, cfg + le, n - le);
            o += n - le;
        } else {
            memcpy(out, cfg, n);
            o = n;
            if (n && cfg[n - 1] != '\n') out[o++] = '\n';
            o += (size_t)snprintf(out + o, 32, "quiet_mode=1\n");
        }
        what = cur < 0 ? "quiet_mode=1 added (ShadowMount+'s \"Installing\" popup off; flag disctile_smnotify puts it back)"
                       : "quiet_mode 0 -> 1 (ShadowMount+'s \"Installing\" popup off; flag disctile_smnotify puts it back)";
    } else {
        char *was = read_file(was_file, NULL, 64);
        if (!was || cur != 1) { /* never changed by us, or changed since: left alone */
            free(was);
            free(cfg);
            free(out);
            return;
        }
        memcpy(out, cfg, ls);
        o = ls;
        if (strncmp(was, "absent", 6) != 0) o += (size_t)snprintf(out + o, 32, "quiet_mode=0\n");
        memcpy(out + o, cfg + le, n - le);
        o += n - le;
        free(was);
        unlink(was_file);
        what = "quiet_mode put back as it was (flag disctile_smnotify)";
    }
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.ps5sx3", C->smp_config);
    if (write_file(tmp, out, o) == 0 && (chmod(tmp, 0666), rename(tmp, C->smp_config) == 0)) hlog("disc tile: ShadowMount+ %s: %s", C->smp_config, what);
    else {
        unlink(tmp);
        hlog("disc tile: ShadowMount+'s %s could not be written (errno %d)", C->smp_config, errno);
    }
    free(cfg);
    free(out);
}

/* ------------------------------------------------------------------ */
/* /data/whitelist.txt                                                 */
/* ------------------------------------------------------------------ */
static int whitelist_has(const char *text, const char *tid) {
    const size_t l = strlen(tid);
    for (const char *p = text; (p = strstr(p, tid)) != NULL; p += l) {
        const int start = p == text || p[-1] == '\n' || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\r';
        const char e = p[l];
        if (start && (e == 0 || e == '\n' || e == '\r' || e == ' ' || e == '\t' || e == '#')) return 1;
    }
    return 0;
}

/* One line appended in one write (PS5SX2's helper appends to the same file: no rewrite of what is there). */
static void whitelist_add(const char *tid) {
    size_t n = 0;
    char *w = read_file(C->whitelist, &n, 256 << 10);
    if (w && whitelist_has(w, tid)) {
        free(w);
        return;
    }
    char line[32];
    const int k = snprintf(line, sizeof(line), "%s%s\n", w && n && w[n - 1] != '\n' ? "\n" : "", tid);
    free(w);
    const int fd = open(C->whitelist, O_WRONLY | O_APPEND | O_CREAT, 0666);
    if (fd < 0) {
        hlog("disc tile: %s cannot be written (errno %d): the tile's PS5SX3 may not be given /data", C->whitelist, errno);
        return;
    }
    const ssize_t wr = write(fd, line, (size_t)k);
    close(fd);
    if (wr == k) hlog("disc tile: %s added to %s", tid, C->whitelist);
}

/* ------------------------------------------------------------------ */
/* Version 22: the guard's state and the tile thread's one connection  */
/* ------------------------------------------------------------------ */
#define DT_MAX_TABLES 16
#define GD_MAX_ROWS 64
enum { MV_NONE = 0, MV_PS3, MV_PS2, MV_OTHER };                   /* the disc's mount: what its files say */
enum { GK_NONE = 0, GK_PS3, GK_PS2, GK_GAME, GK_OTHER };          /* the guard's verdict of the disc in */
enum { GM_IDLE = 0, GM_PREHIDE, GM_HIDE, GM_RESTORE, GM_LEAVE };   /* what it does with the system's rows */

typedef struct gd_row {
    int t;            /* its table (GD.tabs) */
    long long rowid;
    char id[12];
    int visible, disc; /* disc: -1 when the table has no discStatus column (firmware 2.50) */
} gd_row;

static struct {
    int started, active, nodbcache, rowlog, lockpeek_off, prehide_off, restore_off, watch;
    pthread_t thread;
    sqlite3 *db;
    int depth, in_tick, corrupt, close_due;
    uint64_t busy_deadline, reopen_at, corrupt_until; /* corrupt: app.db read as damaged (times); corrupt_until: the guard's 60 s pause */
    int busy_tries;
    /* the user tables and the statements (made again when the schema version changes) */
    int built, nt, schema, has_version;
    char tabs[DT_MAX_TABLES][64];
    int has_disc[DT_MAX_TABLES];
    sqlite3_stmt *s_begin, *s_begin_imm, *s_commit, *s_rollback, *s_schema, *s_snap, *s_nudge;
    sqlite3_stmt *s_hide[DT_MAX_TABLES], *s_prehide[DT_MAX_TABLES], *s_restore[DT_MAX_TABLES]; /* (NULL: none for that table) */
    uint64_t build_said;
    /* the rows as last read (and as our own writes left them) */
    gd_row prev[GD_MAX_ROWS];
    int nprev, have_prev, start_said;
    /* what asks for a look (dirty_ms: the first wake by app.db or the helper that no look has answered yet; 0 none) */
    int dirty;
    unsigned dirty_why;
    uint64_t dirty_ms, last_db_change, next_periodic, next_mount, next_ok, next_flags, next_other, next_quiet, next_timed, yield_next, next_disc;
    int read_busy, write_fails;
    uint64_t cut_short;
    /* the disc */
    uint64_t mnt_id, mv_ms, mnt_gone_ms; /* mnt_gone_ms: when a mount last went away */
    int mv, mv_reprobed, mv_log;
    char mnt_path[400];
    dt_disc disc;
    int have_disc;
    uint64_t disc_sig;
    int kind, mode, in, gen, ps3_said, mode_said, restores, restore_cap_said;
    char how[160];
    uint64_t in_ms, out_ms, ps3_ms, status_ms;
    /* the shell writing the rows back after our hide (a fight) */
    uint64_t rearm_t[16];
    int nrearm, fight, rewrites, gave_up;
    uint64_t last_hide_ms, fight_since, give_up_until;
    uint64_t fight_said[2]; /* in a fight: the hide line [0] and the rewrite line [1] logged once in 10 s, the others counted */
    unsigned fight_quiet[2];
    /* flags, PS5SX2's helper, the shutdown / rest gate */
    int f_off, f_nohide, other, quiet;
    unsigned quiet_missed;
    /* the backup of app.db at the start: 0 not started, 1 running, 2 done, 3 failed */
    int bk, bk_restarts, bk_prev_rem, bk_retried;
    sqlite3 *bk_to;
    sqlite3_backup *bk_b;
    uint64_t bk_t0, bk_next;
    /* app.db's locks (F_GETLK) */
    unsigned peeks, foreign, db_wakes;
    int nolock_said, peek_said;
    /* this insertion's summary, and the run's */
    struct {
        unsigned wakes[3], checks, rearms, hides, restores, busy, backoffs;
        uint64_t worst_ms;
        int64_t first_hide;
        int said;
    } sum;
    unsigned hides, rearms, restores_all, checks;
} GD;

static void addf(char *out, size_t max, size_t *k, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int hide_system_tile(void);
static int gd_on_thread(void) { /* (pthread_equal is not among the loader's imports: pthread_t compared as it is) */
    if (!GD.started) return 0;
    const pthread_t me = pthread_self();
    return memcmp(&me, &GD.thread, sizeof(me)) == 0;
}
static void gd_reset(void) {
    disc_tile_guard_end();
    memset(&GD, 0, sizeof(GD));
    g_disc_ps3_mount_ms = 0;
}
/* the guard keeps app.db's rows (not while it pauses after a damaged read: helper 21's hides and a connection per use meanwhile) */
static int gd_acting(void) { return GD.started && GD.active && !GD.corrupt_until; }

/* one busy handler for the cached connection: 2 ms steps until the deadline of the use at hand */
static int gd_busy(void *arg, int n) {
    (void)arg;
    if (n >= GD.busy_tries || now_ms() >= GD.busy_deadline) return 0;
    const struct timespec ts = {0, 2000000};
    nanosleep(&ts, NULL);
    return 1;
}
static void gd_cap(unsigned ms) {
    GD.busy_deadline = now_ms() + ms;
    GD.busy_tries = (int)(ms / 2) + 1;
}

static void gd_finalize_all(void) {
    sqlite3_stmt **all[] = {&GD.s_begin, &GD.s_begin_imm, &GD.s_commit, &GD.s_rollback, &GD.s_schema, &GD.s_snap, &GD.s_nudge};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        sqlite3_finalize(*all[i]);
        *all[i] = NULL;
    }
    for (int i = 0; i < DT_MAX_TABLES; i++) {
        sqlite3_finalize(GD.s_hide[i]);
        sqlite3_finalize(GD.s_prehide[i]);
        sqlite3_finalize(GD.s_restore[i]);
        GD.s_hide[i] = GD.s_prehide[i] = GD.s_restore[i] = NULL;
    }
    GD.built = 0;
}

static void bk_abort(const char *why);

/* the connection closed (the guard's end, the shutdown gate, an error, disctile_nodbcache): the backup first, then the statements. The
 * watch's descriptors of app.db stay open (appdb_watch.h: closing them would drop the locks of a connection that is open). */
static void gd_db_close(void) {
    if (!GD.db) return;
    bk_abort("the connection is closed");
    gd_finalize_all();
    if (sqlite3_close(GD.db) != SQLITE_OK) {
        hlog("disc tile: guard: app.db's connection did not close at once (%s): closed when its last statement goes", sqlite3_errmsg(GD.db));
        sqlite3_close_v2(GD.db);
    }
    GD.db = NULL;
    GD.have_prev = 0;
    GD.close_due = 0;
}

/* the tile thread's one connection to app.db (opened when needed; after each open: a look and a fresh baseline) */
static sqlite3 *gd_db(void) {
    if (GD.db) return GD.db;
    if (now_ms() < GD.reopen_at) return NULL;
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(C->app_db, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        static uint64_t said;
        const uint64_t t = now_ms();
        if (!said || t - said >= 60000) {
            said = t ? t : 1;
            hlog("disc tile: cannot open %s: %s (again in 5 s)", C->app_db, db ? sqlite3_errmsg(db) : "no memory");
        }
        if (db) sqlite3_close(db);
        GD.reopen_at = t + 5000;
        return NULL;
    }
    sqlite3_db_config(db, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, (int *)NULL); /* (never a checkpoint of the shell's WAL by us) */
    sqlite3_busy_handler(db, gd_busy, NULL);
    sqlite3_exec(db, "PRAGMA wal_autocheckpoint=0", NULL, NULL, NULL);
    GD.db = db;
    GD.built = 0;
    GD.have_prev = 0;
    GD.dirty = 1;
    return db;
}

/* after a use (and at the end of each look): no transaction left open, no statement left running; a transaction that will not end
 * closes the connection (the watch's descriptors stay: it is safe) */
static void gd_idle_check(const char *who) {
    if (!GD.db) return;
    int busy = 0;
    for (sqlite3_stmt *s = sqlite3_next_stmt(GD.db, NULL); s; s = sqlite3_next_stmt(GD.db, s))
        if (sqlite3_stmt_busy(s)) {
            busy++;
            sqlite3_reset(s);
        }
    const int open_txn = !sqlite3_get_autocommit(GD.db);
    if (open_txn) sqlite3_exec(GD.db, "ROLLBACK", NULL, NULL, NULL);
    if (open_txn || busy) {
        hlog("disc tile: guard: %s left %s%s%s on app.db: reset%s", who, open_txn ? "a transaction open" : "", open_txn && busy ? " and " : "",
             busy ? "a statement running" : "", open_txn ? " and rolled back" : "");
        if (!sqlite3_get_autocommit(GD.db)) {
            hlog("disc tile: guard: the transaction does not end: the connection is closed (opened again at the next look)");
            gd_db_close();
        }
    }
}

/* the slow path's cap on a busy app.db: as helper 21 (600 ms a write, 400 ms a read), 100 ms in the first 15 s of a disc */
static unsigned gd_slow_cap(int rw) {
    if (GD.in && now_ms() - GD.in_ms < 15000) return 100;
    return rw ? 600 : 400;
}

/* ------------------------------------------------------------------ */
/* The home screen's database (app.db)                                 */
/* ------------------------------------------------------------------ */
/* Version 22: on the tile thread, while the guard runs, every use is the guard's one connection (released with db_release); otherwise a
 * connection of its own (helper 21). Nothing while the console shuts down or rests. */
static sqlite3 *open_db(int rw) {
    if (GD.started && GD.quiet) return NULL;
    if (gd_acting() && !GD.nodbcache && gd_on_thread()) {
        sqlite3 *db = gd_db();
        if (!db) return NULL;
        GD.depth++;
        gd_cap(gd_slow_cap(rw));
        return db;
    }
    sqlite3 *db = NULL;
    if (sqlite3_open_v2(C->app_db, &db, rw ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        static uint64_t said;
        const uint64_t t = now_ms();
        if (!said || t - said >= 60000) {
            said = t ? t : 1;
            hlog("disc tile: cannot open %s: %s", C->app_db, db ? sqlite3_errmsg(db) : "no memory");
        }
        if (db) sqlite3_close(db);
        return NULL;
    }
    sqlite3_busy_timeout(db, rw ? 600 : 400); /* the shell holds it at times: the next look is a second away */
    return db;
}

/* the end of a use of open_db's connection */
static void db_release(sqlite3 *db) {
    if (!db) return;
    if (db == GD.db) {
        if (GD.depth > 0 && --GD.depth == 0) {
            gd_idle_check("the tile code");
            if (GD.close_due) gd_db_close();
        }
        return;
    }
    sqlite3_close(db); /* (a connection of its own: helper 21's way) */
}

static int exec(sqlite3 *db, const char *sql) {
    char *err = NULL;
    const int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        static char last[200];
        static uint64_t last_at;
        char cur[200];
        snprintf(cur, sizeof(cur), "%d %s | %.100s", rc, err ? err : "?", sql);
        const uint64_t t = now_ms();
        if (strcmp(cur, last) != 0 || t - last_at >= 600000) {
            snprintf(last, sizeof(last), "%s", cur);
            last_at = t;
            hlog("disc tile: sql failed (%d): %s | %.120s", rc, err ? err : "?", sql);
        }
        sqlite3_free(err);
        return 0;
    }
    return 1;
}

static long long db_int(sqlite3 *db, const char *sql, long long dflt) {
    long long v = dflt;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_type(st, 0) == SQLITE_NULL ? 0 : sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    return v;
}

static int table_has_column(sqlite3 *db, const char *table, const char *col) {
    char sql[160];
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    sqlite3_stmt *st = NULL;
    int has = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *name = (const char *)sqlite3_column_text(st, 1);
            if (name && strcasecmp(name, col) == 0) has = 1;
        }
        sqlite3_finalize(st);
    }
    return has;
}

static int table_exists(sqlite3 *db, const char *name) {
    char sql[200];
    snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='%s'", name);
    return db_int(db, sql, 0) > 0;
}

/* each console user's title table (tbl_iconinfo_<user>); -1 when the list could not be read (a busy database) */
static int icon_tables(sqlite3 *db, char names[][64], int max) {
    sqlite3_stmt *st = NULL;
    int n = 0;
    if (sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'tbl_iconinfo_%'", -1, &st, NULL) != SQLITE_OK) return -1;
    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && n < max) {
        const char *t = (const char *)sqlite3_column_text(st, 0);
        int ok = t && strlen(t) < 64;
        for (const char *q = t; ok && *q; q++) ok = isalnum((unsigned char)*q) || *q == '_';
        if (ok) snprintf(names[n++], 64, "%s", t);
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) return -1;
    return n;
}

/* the concept table of a user's title table (tbl_iconinfo_<n> -> tbl_concepticoninfo_<n>): the Games row is made of concepts */
static int concept_table_for(sqlite3 *db, const char *icon_table, char *out, size_t max) {
    snprintf(out, max, "tbl_concepticoninfo_%s", icon_table + strlen("tbl_iconinfo_"));
    return table_exists(db, out);
}

/* The shell's change counters raised as its own writes raise them, so that the home screen looks again at once. */
static void nudge(sqlite3 *db) {
    if (!flag("disctile_nudge")) return; /* (TB23: only with the flag: a write of its own to the shell's tbl_version) */
    if (table_exists(db, "tbl_version"))
        exec(db, "UPDATE tbl_version SET status=status+1 WHERE category IN ('appinfo_sync_index','table_access_index','conceptinfo_sync_index')");
}

/* Before this run's first change: a copy of the database (sqlite's backup, so a copy the shell writes to meanwhile is still whole):
 * app.db.last each run, app.db.bak the first time ever (never written over). */
static void bk_run(int all);
static void backup_once(sqlite3 *db) {
    if (G.backup_done) return;
    if (db && db == GD.db) { /* version 22: the job the guard started at the helper's start, finished now if it has not (failed: once more) */
        if (GD.bk != 2) bk_run(1);
        G.backup_done = 1; /* (made, or tried: as helper 21, one try a run) */
        return;
    }
    G.backup_done = 1;
    mkdirs(C->work);
    char last[700], bak[700];
    snprintf(last, sizeof(last), "%s/app.db.last", C->work);
    snprintf(bak, sizeof(bak), "%s/app.db.bak", C->work);
    unlink(last);
    sqlite3 *to = NULL;
    int ok = 0;
    if (sqlite3_open_v2(last, &to, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) == SQLITE_OK) {
        sqlite3_backup *b = sqlite3_backup_init(to, "main", db, "main");
        if (b) {
            const int rc = sqlite3_backup_step(b, -1);
            ok = sqlite3_backup_finish(b) == SQLITE_OK && rc == SQLITE_DONE;
        }
    }
    if (to) sqlite3_close(to);
    if (!ok) {
        unlink(last);
        hlog("disc tile: the copy of the home screen's database before the first change could not be made (it is changed all the same)");
        return;
    }
    chmod(last, 0666);
    if (!path_exists(bak) && copy_file(last, bak) == 0) chmod(bak, 0666);
    hlog("disc tile: a copy of %s before this run's first change: %s%s", C->app_db, last, path_exists(bak) ? "" : " (and app.db.bak)");
}

/* ------------------------------------------------------------------ */
/* Version 22: the system tile guard (disc_tile.h)                     */
/* ------------------------------------------------------------------ */
/* ---- the backup at the helper's start: a few pages a look (sqlite3_backup_step), app.db.last each run, app.db.bak the first time ---- */
static void bk_paths(char *last, char *bak, size_t n) {
    snprintf(last, n, "%s/app.db.last", C->work);
    snprintf(bak, n, "%s/app.db.bak", C->work);
}

static void bk_end(int ok, const char *why) {
    char last[700], bak[700];
    bk_paths(last, bak, sizeof(last));
    const int pages = GD.bk_b ? sqlite3_backup_pagecount(GD.bk_b) : 0;
    if (GD.bk_b) sqlite3_backup_finish(GD.bk_b);
    GD.bk_b = NULL;
    if (GD.bk_to) sqlite3_close(GD.bk_to);
    GD.bk_to = NULL;
    const uint64_t took = now_ms() - GD.bk_t0;
    if (!ok) {
        unlink(last);
        GD.bk = 3;
        hlog("disc tile: guard: the copy of %s %s was not made (%s; %d restart(s), %llu ms)%s", C->app_db,
             GD.bk_retried ? "(the one more try)" : "at the helper's start", why, GD.bk_restarts, (unsigned long long)took,
             GD.bk_retried ? ": none this run" : ": one more try, whole, before the tile code's first change (and the guard's while no app.db.bak exists)");
        return;
    }
    GD.bk = 2;
    G.backup_done = 1;
    chmod(last, 0666);
    const int had_bak = path_exists(bak);
    if (!had_bak && copy_file(last, bak) == 0) chmod(bak, 0666);
    hlog("disc tile: guard: a copy of %s at the helper's start: %s (%d page(s) in %llu ms, %d restart(s))%s", C->app_db, last, pages,
         (unsigned long long)took, GD.bk_restarts, had_bak ? "" : "; app.db.bak made from it (the first copy ever)");
}

static void bk_abort(const char *why) {
    if (GD.bk == 1) bk_end(0, why);
}

/* a step of the job (all: to its end now) */
static void bk_run(int all) {
    if (G.backup_done && GD.bk != 1) return;
    if (GD.bk == 3 && all && !GD.bk_retried && GD.db) { /* (the start's copy failed: one more try, whole, before a first change) */
        GD.bk_retried = 1;
        GD.bk = 0;
    }
    if (GD.bk == 2 || GD.bk == 3 || !GD.db) return;
    if (GD.bk == 0) {
        char last[700], bak[700];
        bk_paths(last, bak, sizeof(last));
        mkdirs(C->work);
        unlink(last);
        GD.bk_t0 = now_ms();
        GD.bk_restarts = 0;
        GD.bk_prev_rem = -1;
        if (sqlite3_open_v2(last, &GD.bk_to, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK ||
            !(GD.bk_b = sqlite3_backup_init(GD.bk_to, "main", GD.db, "main"))) {
            GD.bk = 1;
            bk_end(0, GD.bk_to ? sqlite3_errmsg(GD.bk_to) : "no memory");
            return;
        }
        GD.bk = 1;
    }
    for (int tries = 0; tries < (all ? 20 : 1); tries++) {
        gd_cap(all ? 600 : 20);
        const int rc = sqlite3_backup_step(GD.bk_b, all ? -1 : 64);
        const int rem = sqlite3_backup_remaining(GD.bk_b);
        if (GD.bk_prev_rem >= 0 && rem > GD.bk_prev_rem) GD.bk_restarts++; /* (the shell wrote meanwhile: it starts again) */
        GD.bk_prev_rem = rem;
        if (rc == SQLITE_DONE) {
            bk_end(1, "");
            return;
        }
        if (rc != SQLITE_OK && rc != SQLITE_BUSY && rc != SQLITE_LOCKED) {
            char why[120];
            snprintf(why, sizeof(why), "sqlite3_backup_step %d", rc);
            bk_end(0, why);
            return;
        }
        if (!all && (GD.bk_restarts > 20 || now_ms() - GD.bk_t0 > 3000)) {
            bk_end(0, GD.bk_restarts > 20 ? "more than 20 restarts: the shell writes too often" : "more than 3 s");
            return;
        }
    }
    if (all) bk_end(0, "busy");
    GD.bk_next = now_ms() + 5;
}

/* ---- the statements ---- */
static int gd_prep(const char *sql, sqlite3_stmt **st) {
    if (sqlite3_prepare_v3(GD.db, sql, -1, SQLITE_PREPARE_PERSISTENT, st, NULL) == SQLITE_OK) return 1;
    const uint64_t t = now_ms();
    if (!GD.build_said || t - GD.build_said >= 60000) {
        GD.build_said = t ? t : 1;
        hlog("disc tile: guard: a statement does not prepare (%s): %.160s", sqlite3_errmsg(GD.db), sql);
    }
    return 0;
}

/* the user tables, their columns, the statements: 1, 0 (busy: again later), -1 (a statement does not prepare: again in 60 s) */
static int gd_build(void) {
    gd_finalize_all();
    gd_cap(100);
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(GD.db, tabs, DT_MAX_TABLES);
    if (nt < 0) return 0;
    GD.nt = nt;
    for (int i = 0; i < nt; i++) {
        snprintf(GD.tabs[i], sizeof(GD.tabs[i]), "%s", tabs[i]);
        GD.has_disc[i] = table_has_column(GD.db, tabs[i], "discStatus");
    }
    GD.has_version = table_exists(GD.db, "tbl_version");
    GD.schema = (int)db_int(GD.db, "PRAGMA schema_version", -1);
    int ok = gd_prep("BEGIN", &GD.s_begin) && gd_prep("BEGIN IMMEDIATE", &GD.s_begin_imm) && gd_prep("COMMIT", &GD.s_commit) &&
             gd_prep("ROLLBACK", &GD.s_rollback) && gd_prep("PRAGMA schema_version", &GD.s_schema);
    if (ok && GD.has_version)
        ok = gd_prep("UPDATE tbl_version SET status=status+1 WHERE category IN ('appinfo_sync_index','table_access_index','conceptinfo_sync_index')",
                     &GD.s_nudge);
    static char sql[DT_MAX_TABLES * 160 + 64];
    size_t k = 0;
    sql[0] = 0;
    for (int i = 0; ok && i < nt; i++) {
        addf(sql, sizeof(sql), &k, "%sSELECT %d, rowid, titleId, visible, %s FROM %s WHERE titleId IN " DT_SYS_DISC_IDS, i ? " UNION ALL " : "", i,
             GD.has_disc[i] ? "discStatus" : "-1", tabs[i]);
        char one[400];
        /* (gd_hides / gd_restores say the same of a row: keep them together) */
        if (GD.has_disc[i]) {
            /* a PS3 disc: NPXS40144 (the "Unsupported Disc" tile the consoles' logs name) whatever its discStatus, its cousins only with
             * discStatus=1 (helper 21's rule: no log says what they show) */
            snprintf(one, sizeof(one), "UPDATE %s SET visible=0 WHERE visible=1 AND (titleId='NPXS40144' OR (titleId IN " DT_SYS_DISC_IDS
                     " AND discStatus=1))", tabs[i]);
            ok = gd_prep(one, &GD.s_hide[i]);
            /* the pre-hide (no disc, or one not known yet): NPXS40144 alone */
            snprintf(one, sizeof(one), "UPDATE %s SET visible=0 WHERE titleId='NPXS40144' AND visible=1", tabs[i]);
            if (ok) ok = gd_prep(one, &GD.s_prehide[i]);
            /* the system's tile put back for a disc that is not ours: the pre-hide undone (NPXS40144, its discStatus 1) */
            snprintf(one, sizeof(one), "UPDATE %s SET visible=1 WHERE titleId='NPXS40144' AND discStatus=1 AND visible=0", tabs[i]);
            if (ok) ok = gd_prep(one, &GD.s_restore[i]);
        } else {
            /* no discStatus column (firmware 2.50): helper 21's hide by the IDs alone while a PS3 disc is in; no pre-hide, no restore */
            snprintf(one, sizeof(one), "UPDATE %s SET visible=0 WHERE titleId IN " DT_SYS_DISC_IDS " AND visible=1", tabs[i]);
            ok = gd_prep(one, &GD.s_hide[i]);
        }
    }
    if (ok && nt > 0) ok = gd_prep(sql, &GD.s_snap);
    if (!ok) {
        gd_finalize_all();
        return -1;
    }
    GD.built = 1;
    GD.have_prev = 0;
    return 1;
}

static int gd_step(sqlite3_stmt *st) {
    const int rc = sqlite3_step(st);
    sqlite3_reset(st);
    return rc;
}

static void gd_rollback(void) {
    for (sqlite3_stmt *s = sqlite3_next_stmt(GD.db, NULL); s; s = sqlite3_next_stmt(GD.db, s)) sqlite3_reset(s);
    if (!sqlite3_get_autocommit(GD.db)) gd_step(GD.s_rollback);
    if (!sqlite3_get_autocommit(GD.db)) sqlite3_exec(GD.db, "ROLLBACK", NULL, NULL, NULL);
}

#define GD_SCHEMA_MOVED (-100)
/* one read transaction: the schema version, then the four IDs' rows of every user's table (one UNION ALL). SQLITE_OK, GD_SCHEMA_MOVED, or
 * SQLite's error (busy) */
static int gd_read(gd_row *rows, int *n) {
    *n = 0;
    gd_cap(100);
    int rc = gd_step(GD.s_begin);
    if (rc != SQLITE_DONE) return rc;
    rc = sqlite3_step(GD.s_schema);
    const int v = rc == SQLITE_ROW ? sqlite3_column_int(GD.s_schema, 0) : -1;
    sqlite3_reset(GD.s_schema);
    if (rc != SQLITE_ROW) {
        gd_rollback();
        return rc;
    }
    if (v != GD.schema) {
        gd_rollback();
        return GD_SCHEMA_MOVED;
    }
    if (GD.s_snap) {
        while ((rc = sqlite3_step(GD.s_snap)) == SQLITE_ROW) {
            if (*n >= GD_MAX_ROWS) continue;
            gd_row *r = &rows[(*n)++];
            r->t = sqlite3_column_int(GD.s_snap, 0);
            r->rowid = sqlite3_column_int64(GD.s_snap, 1);
            const unsigned char *id = sqlite3_column_text(GD.s_snap, 2);
            snprintf(r->id, sizeof(r->id), "%.11s", id ? (const char *)id : "?");
            r->visible = sqlite3_column_int(GD.s_snap, 3);
            r->disc = sqlite3_column_type(GD.s_snap, 4) == SQLITE_NULL ? 0 : sqlite3_column_int(GD.s_snap, 4);
        }
        sqlite3_reset(GD.s_snap);
        if (rc != SQLITE_DONE) {
            gd_rollback();
            return rc;
        }
    }
    rc = gd_step(GD.s_commit);
    if (rc != SQLITE_DONE) {
        gd_rollback();
        return rc;
    }
    return SQLITE_OK;
}

/* what a write does: the rows of a PS3 disc hidden, the pre-hide, the system's tile put back */
enum { GW_RESTORE = 0, GW_HIDE, GW_PREHIDE };
/* the rows each write is for (as gd_build's statements say them) */
static int gd_hides(const gd_row *r, int mode) {
    if (r->visible != 1) return 0;
    const int ps = !strcmp(r->id, "NPXS40144");
    if (mode == GM_HIDE) return !GD.has_disc[r->t] || ps || r->disc == 1;
    if (mode == GM_PREHIDE) return GD.has_disc[r->t] && ps;
    return 0;
}
static int gd_restores(const gd_row *r) { return r->visible == 0 && GD.has_disc[r->t] && r->disc == 1 && !strcmp(r->id, "NPXS40144"); }

/* one write transaction: every user's table hidden (GW_HIDE, GW_PREHIDE) or put back (GW_RESTORE), the shell's change counters raised.
 * SQLITE_OK or the error (the transaction rolled back) */
static int gd_write(int what, int *changed) {
    *changed = 0;
    gd_cap(25); /* (the whole write: BEGIN IMMEDIATE to COMMIT) */
    int rc = gd_step(GD.s_begin_imm);
    if (rc != SQLITE_DONE) return rc;
    for (int i = 0; i < GD.nt; i++) {
        sqlite3_stmt *st = what == GW_HIDE ? GD.s_hide[i] : what == GW_PREHIDE ? GD.s_prehide[i] : GD.s_restore[i];
        if (!st) continue;
        rc = gd_step(st);
        if (rc != SQLITE_DONE) {
            gd_rollback();
            *changed = 0;
            return rc;
        }
        *changed += sqlite3_changes(GD.db);
    }
    if (*changed && GD.s_nudge && flag("disctile_nudge")) (void)gd_step(GD.s_nudge); /* (the home screen looks again at once; TB23: with the flag) */
    rc = gd_step(GD.s_commit);
    if (rc != SQLITE_DONE) {
        gd_rollback();
        *changed = 0;
        return rc;
    }
    return SQLITE_OK;
}

/* ---- app.db's locks, looked at (F_GETLK takes none and drops none): who holds PENDING / RESERVED / a SHARED byte now ---- */
static int gd_peek(int *pid) {
    *pid = 0;
    if (GD.lockpeek_off) return -1;
    const int fd = appdb_watch_db_fd();
    if (fd < 0 || appdb_watch_journal_kind() == 2) return -1; /* (WAL: its locks live in -shm) */
    struct flock fl;
    memset(&fl, 0, sizeof(fl));
    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0x40000000; /* PENDING, RESERVED, then the 510 SHARED bytes */
    fl.l_len = 512;
    if (fcntl(fd, F_GETLK, &fl) != 0) {
        if (!GD.peek_said++) hlog("disc tile: guard: F_GETLK on app.db failed (errno %d): its locks are not looked at", errno);
        GD.lockpeek_off = 1;
        return -1;
    }
    GD.peeks++;
    if (fl.l_type == F_UNLCK) return 0;
    GD.foreign++;
    *pid = (int)fl.l_pid;
    return fl.l_start >= 0x40000002 ? 1 : fl.l_start == 0x40000001 ? 2 : 3;
}
static const char *peek_name(int k) { return k == 1 ? "SHARED" : k == 2 ? "RESERVED" : k == 3 ? "PENDING" : "none"; }

/* ---- the disc: its mount, what the disc service says ---- */
/* the console's: the mount's st_dev against its folder's (a stat each, no drive command); an id that changes with each mount */
static uint64_t gd_mount_default(char *path, size_t max) {
    const char *m = C->mnt_disc ? C->mnt_disc : "/mnt/disc";
    char parent[400];
    snprintf(parent, sizeof(parent), "%s", m);
    char *sl = strrchr(parent, '/');
    if (!sl) return 0;
    if (sl == parent) sl[1] = 0;
    else *sl = 0;
    struct stat a, b;
    if (stat(m, &a) != 0 || stat(parent, &b) != 0 || a.st_dev == b.st_dev) return 0;
    snprintf(path, max, "%s", m);
    return (uint64_t)a.st_dev + 1;
}

/* what a mount's files say: a PS3 game disc, a PS2 (or PS1) game disc, another */
static int gd_probe(const char *mnt) {
    static const char *const ps3[] = {"PS3_GAME/PARAM.SFO", "PS3_DISC.SFB"}, *const ps2[] = {"SYSTEM.CNF", "system.cnf"};
    char p[700];
    struct stat st;
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof(p), "%s/%s", mnt, ps3[i]);
        if (stat(p, &st) == 0) return MV_PS3;
    }
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof(p), "%s/%s", mnt, ps2[i]);
        if (stat(p, &st) == 0) return MV_PS2;
    }
    return MV_OTHER;
}
static const char *mv_name(int v) { return v == MV_PS3 ? "a PS3 disc's files" : v == MV_PS2 ? "a PS2 game's SYSTEM.CNF" : v == MV_OTHER ? "no PS3 or PS2 game's files" : "none"; }

static void gd_dirty(unsigned why, uint64_t at) {
    if ((why & (DT_WAKE_DB | DT_WAKE_PIPE)) && at && (!GD.dirty_ms || at < GD.dirty_ms)) GD.dirty_ms = at;
    GD.dirty = 1;
    GD.dirty_why |= why;
}

/* TB18.1: the mount's PS3 sight for keep_front.c (disc_tile.h) */
volatile uint64_t g_disc_ps3_mount_ms;

/* the mount looked at (every 100 ms): probed once per mount (a mount whose files say nothing: once more after 2 s) */
static void gd_mount_look(uint64_t now) {
    char path[400] = "";
    const uint64_t id = C->disc_mount ? C->disc_mount(path, sizeof(path)) : gd_mount_default(path, sizeof(path));
    if (!id) {
        if (GD.mnt_id) {
            GD.mnt_id = 0;
            GD.mv = MV_NONE;
            GD.mnt_gone_ms = now ? now : 1;
            gd_dirty(DT_WAKE_TIMER, now);
        }
        g_disc_ps3_mount_ms = 0;
        return;
    }
    if (id != GD.mnt_id) {
        GD.mnt_id = id;
        snprintf(GD.mnt_path, sizeof(GD.mnt_path), "%s", path);
        GD.mv = gd_probe(path);
        GD.mv_ms = now;
        GD.mv_reprobed = 0;
        GD.mv_log = 1;
        g_disc_ps3_mount_ms = GD.mv == MV_PS3 ? (now ? now : 1) : 0; /* (TB18.1: keep_front.c's sight of a disc whose drive gives no PS3 profile) */
        gd_dirty(DT_WAKE_TIMER, now);
        if (GD.mv == MV_PS3 && C->wake_disc) C->wake_disc(); /* (the disc service's look now: PS5SX2's helper stopped sooner) */
    } else if (GD.mv == MV_OTHER && !GD.mv_reprobed && now - GD.mv_ms >= 2000) {
        GD.mv_reprobed = 1;
        const int v = gd_probe(GD.mnt_path);
        if (v != MV_OTHER) {
            GD.mv = v;
            GD.mv_log = 1;
            if (v == MV_PS3) g_disc_ps3_mount_ms = now ? now : 1;
            if (v == MV_PS3 && C->wake_disc) C->wake_disc();
        }
        gd_dirty(DT_WAKE_TIMER, now);
    }
}

static int gd_other(uint64_t now) {
    if (now >= GD.next_other) {
        GD.next_other = now + 2000;
        GD.other = plat_other_disc_helper();
    }
    return GD.other;
}

/* the disc service's kind of the disc (0 none), except a kind of another's disc (2-4) set before the last mount went away while nothing is
 * mounted now: the disc service looks at a disc that is not ours every 3 s, so such a kind outlives its disc by up to 3 s */
static int gd_dkind(void) {
    const dt_disc *d = &GD.disc;
    if (!GD.have_disc) return 0;
    if (d->kind >= 2 && d->kind <= 4 && !GD.mnt_id && GD.mnt_gone_ms && d->kind_ms && d->kind_ms < GD.mnt_gone_ms) return 0;
    return d->kind;
}

/* the disc's kind, and how it is known */
static int gd_kind(uint64_t now, int any_status) {
    const dt_disc *d = &GD.disc;
    const int named = GD.have_disc && d->state != DS_NONE && valid_title_id(d->id);
    const int dk = gd_dkind();
    if (GD.mv == MV_PS3) return snprintf(GD.how, sizeof(GD.how), "its files on the mount (%s)", GD.mnt_path), GK_PS3;
    if (GD.mv == MV_PS2) return snprintf(GD.how, sizeof(GD.how), "a PS2 game's SYSTEM.CNF on the mount"), GK_PS2;
    if (GD.have_disc && (dk == 1 || d->ps3_seen_ms || named))
        return snprintf(GD.how, sizeof(GD.how), "the disc service (%s)", named ? "it named it" : "the drive's profile or the mount"), GK_PS3;
    if (dk == 2) return snprintf(GD.how, sizeof(GD.how), "the disc service: a PS1 or PS2 disc"), GK_PS2;
    if (dk == 3) return snprintf(GD.how, sizeof(GD.how), "the disc service: a PS4 or PS5 disc"), GK_GAME;
    if (dk == 4) return snprintf(GD.how, sizeof(GD.how), "the disc service: not a PS3 disc"), GK_OTHER;
    if (GD.mv == MV_OTHER && GD.mv_reprobed)
        return snprintf(GD.how, sizeof(GD.how), "no PS3_GAME, PS3_DISC.SFB or SYSTEM.CNF on its mount (looked at twice, 2 s apart)"), GK_OTHER;
    /* (discStatus 1 alone, with nothing mounted and nothing from the disc service, is never taken for another's disc: an audio CD while
     * PS5SX2's helper runs keeps the pre-hide; a stale discStatus can never show the tile with no disc in) */
    (void)now;
    (void)any_status;
    snprintf(GD.how, sizeof(GD.how), "%s", GD.in ? "not known yet" : "no disc in");
    return GK_NONE;
}
static const char *kind_name(int k) {
    return k == GK_PS3 ? "a PS3 disc" : k == GK_PS2 ? "a PS1/PS2 disc" : k == GK_GAME ? "a PS4/PS5 disc" : k == GK_OTHER ? "another disc" : "no disc known";
}
static const char *mode_name(int m) {
    return m == GM_PREHIDE ? "pre-hide" : m == GM_HIDE ? "hide (PS3)" : m == GM_RESTORE ? "the system's tile for that disc" :
           m == GM_LEAVE ? "left alone" : "off";
}

static int gd_mode(uint64_t now) {
    if (GD.f_off || GD.f_nohide) return GM_IDLE;
    switch (GD.kind) {
    case GK_PS3: return GM_HIDE;
    case GK_GAME: return GM_LEAVE; /* (a PS4/PS5 disc has its own tile: the rows left as the shell has them) */
    case GK_PS2:
        if (gd_other(now)) return GM_LEAVE; /* (PS5SX2's helper hides a PS2 disc's rows itself) */
        /* fall through */
    case GK_OTHER: return GD.restore_off ? GM_LEAVE : GM_RESTORE;
    default: return GD.prehide_off ? GM_IDLE : GM_PREHIDE;
    }
}

static void gd_say_summary(uint64_t now) {
    if (GD.sum.said || !GD.gen) return;
    GD.sum.said = 1;
    hlog("disc tile: guard: the insertion %llu s ago: %u look(s) (woken by app.db %u, the helper %u, a timer %u), the shell's rewrites %u, hides %u "
         "(first +%lld ms, worst %llu ms after the wake), restores %u, busy %u, back-offs %u; %s (%s): %s",
         (unsigned long long)((now - GD.in_ms) / 1000), GD.sum.checks, GD.sum.wakes[0], GD.sum.wakes[1], GD.sum.wakes[2], GD.sum.rearms, GD.sum.hides,
         (long long)GD.sum.first_hide, (unsigned long long)GD.sum.worst_ms, GD.sum.restores, GD.sum.busy, GD.sum.backoffs, kind_name(GD.kind), GD.how, mode_name(GD.mode));
}

/* a disc came (a generation starts) or went */
static void gd_edges(uint64_t now, int in_now) {
    if (in_now && !GD.in) {
        GD.in = 1;
        GD.gen++;
        GD.in_ms = now;
        GD.ps3_ms = GD.status_ms = 0;
        GD.ps3_said = GD.mode_said = GD.restores = GD.restore_cap_said = 0;
        GD.fight = GD.rewrites = GD.gave_up = GD.nrearm = 0;
        memset(&GD.sum, 0, sizeof(GD.sum));
        GD.sum.first_hide = -1;
    } else if (!in_now && GD.in) {
        gd_say_summary(now);
        GD.in = 0;
        GD.out_ms = now ? now : 1;
        GD.kind = GK_NONE;
        GD.fight = GD.rewrites = GD.gave_up = GD.nrearm = 0;
    }
}

static void gd_rows_text(const gd_row *rows, int n, char *out, size_t max) {
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++)
        addf(out, max, &k, "%s%s %s r%lld v%d d%d", i ? ", " : "", GD.tabs[rows[i].t] + strlen("tbl_iconinfo_"), rows[i].id, rows[i].rowid, rows[i].visible,
             rows[i].disc);
    if (!n) snprintf(out, max, "(none)");
}

static const gd_row *gd_find(const gd_row *rows, int n, const gd_row *r) {
    for (int i = 0; i < n; i++)
        if (rows[i].t == r->t && rows[i].rowid == r->rowid) return &rows[i];
    return NULL;
}

/* the look: the disc, the rows, what to do, the write, then the log (nothing logged before the write) */
/* in a fight with the shell: a line of kind k logged at most once in 10 s (1: not now, counted) */
static int gd_fight_quiet(int k, uint64_t now) {
    if (!GD.fight || GD.rowlog) return 0;
    if (GD.fight_said[k] && now - GD.fight_said[k] < 10000) {
        GD.fight_quiet[k]++;
        return 1;
    }
    GD.fight_said[k] = now ? now : 1;
    return 0;
}

static void gd_check(uint64_t wake_ms, uint64_t now) {
    const unsigned why = GD.dirty_why;
    /* the first wake (app.db, the helper) not answered yet: a look put off (busy, a back-off, the fight's pace, a reopen) counts from it */
    const uint64_t wake0 = GD.dirty_ms && GD.dirty_ms < wake_ms ? GD.dirty_ms : wake_ms;
    GD.dirty = 0;
    GD.dirty_why = 0;
    GD.dirty_ms = 0;
    const int quiet_mode = GD.f_off || GD.f_nohide;
    if (quiet_mode && !GD.rowlog) return; /* (no SQL while it is switched off) */
    if (GD.db && GD.depth == 0) { /* app.db replaced under the connection (a new file by its name): opened anew */
        int moved = 0;
        if (sqlite3_file_control(GD.db, "main", SQLITE_FCNTL_HAS_MOVED, &moved) == SQLITE_OK && moved) {
            hlog("disc tile: guard: app.db was replaced (another file by its name): its connection opened anew");
            gd_db_close();
        }
    }
    if (!gd_db()) {
        gd_dirty(why, wake0);
        GD.next_ok = now + 1000;
        return;
    }
    if (!GD.built) {
        const int b = gd_build();
        if (b <= 0) {
            gd_dirty(why, wake0);
            GD.next_ok = now + (b == 0 ? 50 : 60000);
            if (b == 0) GD.sum.busy++;
            return;
        }
    }
    int holder_pid = 0;
    const int holder = (why & DT_WAKE_DB) ? gd_peek(&holder_pid) : -1;
    static gd_row cur[GD_MAX_ROWS];
    int n = 0;
    const uint64_t t0 = now_ms();
    int rc = gd_read(cur, &n);
    if (rc == GD_SCHEMA_MOVED) {
        const int b = gd_build();
        rc = b > 0 ? gd_read(cur, &n) : SQLITE_BUSY;
    }
    if (rc != SQLITE_OK) {
        GD.read_busy++;
        GD.sum.busy++;
        gd_dirty(why, wake0);
        GD.next_ok = now + (GD.read_busy <= 1 ? 10 : 50);
        if (rc == SQLITE_CORRUPT || rc == SQLITE_NOTADB) {
            /* (one damaged read must not end the guard for the run: a 60 s pause, twice; the third time it stops. Meanwhile the tile code
             * goes helper 21's way: its hides, a connection per use. The watch stops too: its events would else wake the thread at once.) */
            GD.corrupt++;
            gd_db_close();
            appdb_watch_stop();
            if (GD.corrupt >= 3) {
                GD.active = 0;
                hlog("disc tile: guard: app.db read as damaged (%d) a third time: the guard stops for this run (helper 21's hides, a connection "
                     "per use)", rc);
            } else {
                GD.corrupt_until = now + 60000;
                hlog("disc tile: guard: app.db reads as damaged (%d): no look or write of the guard for 60 s (%d of 3); helper 21's hides and a "
                     "connection per use meanwhile", rc, GD.corrupt);
            }
        } else if (rc == SQLITE_IOERR || rc == SQLITE_READONLY || rc == SQLITE_CANTOPEN) {
            gd_db_close();
            GD.reopen_at = now + 5000;
        }
        return;
    }
    GD.read_busy = 0;
    const uint64_t t_read = now_ms() - t0;
    GD.checks++;
    GD.sum.checks++;
    if (why & DT_WAKE_DB) GD.sum.wakes[0]++;
    if (why & DT_WAKE_PIPE) GD.sum.wakes[1]++;
    if (!(why & (DT_WAKE_DB | DT_WAKE_PIPE))) GD.sum.wakes[2]++;

    /* the disc */
    int any_status = 0;
    for (int i = 0; i < n; i++) any_status |= cur[i].disc == 1;
    const dt_disc *d = &GD.disc;
    const int in_now = GD.mv != MV_NONE || (GD.have_disc && (gd_dkind() || d->ps3_seen_ms || d->state != DS_NONE)) || any_status;
    gd_edges(now, in_now);
    if (GD.in && any_status && !GD.status_ms) GD.status_ms = now;
    const int kind_was = GD.kind;
    GD.kind = GD.in ? gd_kind(now, any_status) : GK_NONE;
    if (!GD.in) gd_kind(now, 0);
    GD.mode = gd_mode(now);
    const int ps3_now = GD.kind == GK_PS3 && kind_was != GK_PS3 && !GD.ps3_ms;
    if (ps3_now) GD.ps3_ms = now;

    /* what changed since the last read (not by us) */
    char trans[600] = "";
    size_t tk = 0;
    int rearms = 0, status_moves = 0, vis_moves = 0;
    if (GD.have_prev) {
        for (int i = 0; i < n; i++) {
            const gd_row *p = gd_find(GD.prev, GD.nprev, &cur[i]);
            const int was_v = p ? p->visible : -1, was_d = p ? p->disc : -9;
            if (p && was_v == cur[i].visible && was_d == cur[i].disc) continue;
            if (cur[i].visible == 1 && was_v != 1 && gd_hides(&cur[i], GM_HIDE)) rearms++; /* (a row a hide is for: the fight counts these) */
            else if (was_v != cur[i].visible) vis_moves++;
            if (was_d != cur[i].disc) status_moves++;
            addf(trans, sizeof(trans), &tk, "%s%s %s r%lld: visible %d->%d, discStatus %d->%d", tk ? "; " : "", GD.tabs[cur[i].t] + strlen("tbl_iconinfo_"),
                 cur[i].id, cur[i].rowid, was_v, cur[i].visible, was_d == -9 ? -1 : was_d, cur[i].disc);
        }
    }

    /* what to do */
    int need_hide = 0, need_restore = 0;
    for (int i = 0; i < n; i++) {
        if (gd_hides(&cur[i], GD.mode)) need_hide = 1;
        if (gd_restores(&cur[i])) need_restore = 1;
    }
    need_restore &= GD.mode == GM_RESTORE;
    /* the shell writing them back after our hides again and again (a fight): 6 bursts in 10 s -> one hide every 250 ms at most; 60 s of it
     * or 60 rewrites -> given up for 5 min (logged); 10 s without one ends it */
    if (rearms && GD.last_hide_ms && now - GD.last_hide_ms <= 10000 && need_hide) {
        if (!GD.nrearm || now - GD.rearm_t[(GD.nrearm - 1) % 16] > 500) GD.rearm_t[GD.nrearm++ % 16] = now; /* (one burst counts once) */
        int recent = 0;
        for (int i = 0; i < 16 && i < GD.nrearm; i++) recent += now - GD.rearm_t[i] <= 10000;
        if (GD.fight) GD.rewrites++;
        else if (recent >= 6) {
            GD.fight = 1;
            GD.fight_since = now;
            GD.rewrites = 0;
            hlog("disc tile: guard: the shell set the rows back to visible=1 %d times in 10 s after our hides: one hide every 250 ms at most from now on",
                 recent);
        }
    }
    if (GD.fight && !GD.gave_up && GD.nrearm && now - GD.rearm_t[(GD.nrearm - 1) % 16] > 10000) {
        GD.fight = GD.rewrites = 0;
        hlog("disc tile: guard: no rewrite by the shell for 10 s: the hides at once again");
    }
    if (GD.fight && !GD.gave_up && (now - GD.fight_since >= 60000 || GD.rewrites >= 60)) {
        GD.gave_up = 1;
        GD.give_up_until = now + 300000;
        hlog("disc tile: guard: GIVING UP on the system's disc tile (%d rewrite(s) by the shell, %llu s of it): no hide until the disc changes or 5 min",
             GD.rewrites, (unsigned long long)((now - GD.fight_since) / 1000));
    }
    if (GD.gave_up && now >= GD.give_up_until) GD.gave_up = GD.fight = GD.rewrites = GD.nrearm = 0;
    if (need_hide && GD.gave_up) need_hide = 0;
    if (need_hide && GD.fight && now - GD.last_hide_ms < 250) {
        need_hide = 0;
        gd_dirty(why, wake0);
        GD.next_ok = GD.last_hide_ms + 250;
    }
    if (need_restore && GD.restores >= 3) {
        need_restore = 0;
        if (!GD.restore_cap_said) {
            GD.restore_cap_said = 1;
            hlog("disc tile: guard: the system's disc tile put back 3 times for this disc and hidden again by someone: left as it is");
        }
    }
    if (G.backup_done == 0 && (need_hide || need_restore) && GD.bk != 2) { /* (the first change ever: a backup first, as helper 21) */
        char last[700], bak[700];
        bk_paths(last, bak, sizeof(last));
        if (!path_exists(bak)) bk_run(1);
    }

    /* the write */
    int changed = 0;
    uint64_t t_write = 0;
    int wrc = SQLITE_OK;
    const uint64_t w0 = now_ms();
    if (need_hide || need_restore) {
        wrc = gd_write(!need_hide ? GW_RESTORE : GD.mode == GM_HIDE ? GW_HIDE : GW_PREHIDE, &changed);
        t_write = now_ms() - w0;
        if (wrc == SQLITE_OK) {
            appdb_watch_ignore_until(now_ms() + 5); /* (our own write: not a reason for a look) */
            GD.write_fails = 0;
            for (int i = 0; i < n; i++) { /* (the baseline as our write left it) */
                if (need_hide && gd_hides(&cur[i], GD.mode)) cur[i].visible = 0;
                else if (!need_hide && gd_restores(&cur[i])) cur[i].visible = 1;
            }
        } else {
            static const unsigned back[] = {25, 50, 100, 200, 400, 800};
            const unsigned b = back[GD.write_fails < 5 ? GD.write_fails : 5];
            GD.write_fails++;
            GD.sum.backoffs++;
            gd_dirty(why, wake0);
            GD.next_ok = now_ms() + b;
        }
    }
    memcpy(GD.prev, cur, sizeof(gd_row) * (size_t)n);
    GD.nprev = n;
    const int first_look = !GD.have_prev;
    GD.have_prev = 1;

    /* the log, after the write */
    const uint64_t done = now_ms();
    char rows[700];
    if (first_look && !GD.start_said) {
        GD.start_said = 1;
        gd_rows_text(cur, n, rows, sizeof(rows));
        hlog("disc tile: guard: the system's disc tile rows at the start (before any write of ours): %s", rows);
    }
    if (holder > 0 && GD.rowlog)
        hlog("disc tile: guard: app.db's %s lock held by pid %d when the watch woke us", peek_name(holder), holder_pid);
    if (rearms || status_moves || vis_moves || (GD.rowlog && tk)) {
        GD.rearms += (unsigned)rearms;
        GD.sum.rearms += (unsigned)rearms;
        if (!(rearms && !status_moves && !vis_moves && gd_fight_quiet(1, now))) {
            char since[120], quiet[80] = "";
            if (GD.in) snprintf(since, sizeof(since), "a disc in (%s, +%llu ms after it came)", kind_name(GD.kind), (unsigned long long)(now - GD.in_ms));
            else if (GD.out_ms) snprintf(since, sizeof(since), "no disc in, %.1f s after the last disc went out", (double)(now - GD.out_ms) / 1000.0);
            else snprintf(since, sizeof(since), "no disc in, none out since the helper started");
            if (GD.fight_quiet[1]) snprintf(quiet, sizeof(quiet), "; %u more such rewrite(s) in the fight not logged", GD.fight_quiet[1]);
            GD.fight_quiet[1] = 0;
            hlog("disc tile: guard: %s by the shell: %s (%s; seen %llu ms after the wake%s)", rearms ? "the rows set visible=1 again" : "the rows changed",
                 trans, since, (unsigned long long)(t0 > wake0 ? t0 - wake0 : 0), quiet);
        }
    }
    if (holder < 0 && !GD.nolock_said && GD.db_wakes >= 20 && GD.foreign == 0 && GD.peeks > 0) {
        GD.nolock_said = 1;
        hlog("disc tile: guard: 20 wakes by app.db and the shell's writes took no POSIX lock we could see (F_GETLK): our writes may not be kept "
             "apart from the shell's (a finding for the owner)");
    }
    if (ps3_now) {
        const int hidden_now = changed && need_hide;
        int still = 0;
        for (int i = 0; i < n; i++) still |= gd_hides(&cur[i], GM_HIDE);
        hlog("disc tile: guard: a PS3 disc (%s), +%llu ms after the first sign of a disc: the system's disc tile %s", GD.how,
             (unsigned long long)(now - GD.in_ms),
             hidden_now ? "hidden now (below)" : still ? "NOT hidden yet (switched off, or busy)" : "was already hidden (the pre-hide): nothing to draw");
    }
    if (!GD.mode_said && GD.in && (GD.mode == GM_RESTORE || GD.mode == GM_LEAVE)) {
        GD.mode_said = 1;
        hlog("disc tile: guard: %s (%s): %s; no pre-hide until it is out", kind_name(GD.kind), GD.how,
             GD.mode == GM_RESTORE ? "the system's disc tile works for it as the system means it (NPXS40144 shown again when its discStatus is 1)"
             : GD.kind == GK_GAME  ? "the rows left as the shell has them (a PS4/PS5 disc has its own tile)"
             : GD.restore_off      ? "left alone (flag disctile_norestore)"
                                   : "left to PS5SX2's disc helper (it hides a PS2 disc's tile itself)");
    }
    if (wrc != SQLITE_OK) {
        if (GD.write_fails == 1 || GD.write_fails % 20 == 0)
            hlog("disc tile: guard: the %s did not go through (%d %s, %llu ms; %s lock held by pid %d): again in a moment", need_hide ? "hide" : "restore", wrc,
                 sqlite3_errstr(wrc), (unsigned long long)t_write, peek_name(holder), holder_pid);
    } else if (changed) {
        const uint64_t lat = done >= wake0 ? done - wake0 : 0;
        const char *by = (why & DT_WAKE_DB) ? "app.db" : (why & DT_WAKE_PIPE) ? "the helper (the disc service, the tile code)" : "a timer";
        if (need_hide) {
            GD.hides++;
            GD.sum.hides++;
            GD.last_hide_ms = done;
            if (GD.sum.first_hide < 0 && GD.in) GD.sum.first_hide = (int64_t)(done - GD.in_ms);
            if (lat > GD.sum.worst_ms) GD.sum.worst_ms = lat;
            char ctx[200];
            if (GD.mode == GM_HIDE)
                snprintf(ctx, sizeof(ctx), "a PS3 disc (%s), +%llu ms after it came%s", GD.how, (unsigned long long)(done - GD.in_ms),
                         GD.ps3_ms ? "" : "");
            else if (GD.in) snprintf(ctx, sizeof(ctx), "pre-hide: a disc in, not known yet, +%llu ms after it came", (unsigned long long)(done - GD.in_ms));
            else if (GD.out_ms) snprintf(ctx, sizeof(ctx), "pre-hide: no disc in, %.1f s after the last disc went out", (double)(done - GD.out_ms) / 1000.0);
            else snprintf(ctx, sizeof(ctx), "pre-hide: no disc in");
            char ps3[80] = "", quiet[80] = "";
            if (GD.ps3_ms && GD.mode == GM_HIDE) snprintf(ps3, sizeof(ps3), ", %llu ms after the PS3 signal", (unsigned long long)(done - GD.ps3_ms));
            if (!gd_fight_quiet(0, done)) {
                if (GD.fight_quiet[0]) snprintf(quiet, sizeof(quiet), " (%u more hide(s) in the fight not logged)", GD.fight_quiet[0]);
                GD.fight_quiet[0] = 0;
                hlog("disc tile: guard: the system's \"Unsupported Disc\" tile hidden (%d row(s)) %llu ms after the wake by %s%s (read %llu ms, write+commit "
                     "%llu ms); %s%s", changed, (unsigned long long)lat, by, ps3, (unsigned long long)t_read, (unsigned long long)t_write, ctx, quiet);
            }
        } else {
            GD.restores++;
            GD.restores_all++;
            GD.sum.restores++;
            hlog("disc tile: guard: the system's disc tile put back for %s (%s): %d row(s) with discStatus 1, %llu ms after the wake (write+commit %llu ms)",
                 kind_name(GD.kind), GD.how, changed, (unsigned long long)lat, (unsigned long long)t_write);
        }
    }
    (void)first_look;
}

/* the guard's flags (once a second at most, after any write) */
static void gd_flags(uint64_t now) {
    if (now < GD.next_flags) return;
    GD.next_flags = now + 1000;
    const int pre = !flag("disctile_prehide"), res = flag("disctile_norestore"), row = flag("disctile_rowlog"), peek = flag("disctile_nolockpeek");
    const int moved = pre != GD.prehide_off || res != GD.restore_off;
    if (pre != GD.prehide_off) hlog("disc tile: guard: the pre-hide %s (flag disctile_prehide; TB23: off without it)", pre ? "off" : "on");
    if (res != GD.restore_off) hlog("disc tile: guard: the system's tile for others' discs %s (flag disctile_norestore)", res ? "left alone" : "put back");
    if (row != GD.rowlog) hlog("disc tile: guard: every change of the rows logged: %s (flag disctile_rowlog)", row ? "on" : "off");
    GD.prehide_off = pre;
    GD.restore_off = res;
    GD.rowlog = row;
    if (peek) GD.lockpeek_off = 1;
    if (moved) gd_dirty(DT_WAKE_TIMER, now);
}

int disc_tile_guard_start(const dt_config *c) {
    C = c;
    if (GD.started) return GD.active;
    const uint64_t now = now_ms();
    GD.started = 1;
    GD.thread = pthread_self();
    GD.active = !flag("disctile_noguard");
    GD.sum.first_hide = -1;
    if (!GD.active) {
        hlog("disc tile: guard: off (flag disctile_noguard): the system's disc tile is hidden as helper 21 did (while a PS3 disc is in, its looks)");
        return 0;
    }
    GD.nodbcache = flag("disctile_nodbcache");
    GD.prehide_off = !flag("disctile_prehide"); /* (TB23: opt-in, a write to app.db with no PS3 disc in) */
    GD.restore_off = flag("disctile_norestore");
    GD.rowlog = flag("disctile_rowlog");
    GD.lockpeek_off = flag("disctile_nolockpeek");
    GD.f_off = flag("nodisctile"); /* (disc_tile_poll keeps these two; read here too: the first look comes before its first call) */
    GD.f_nohide = flag("disctile_nohide");
    GD.next_flags = now + 1000;
    GD.watch = appdb_watch_start(); /* (first: its descriptors are open before any connection) */
    gd_dirty(DT_WAKE_TIMER, now);
    GD.next_periodic = now + 1000;
    GD.quiet = 0;
    if (!GD.nodbcache) gd_db();
    const int jk = appdb_watch_journal_kind();
    hlog("disc tile: guard (helper %d): the system's \"Unsupported Disc\" rows kept hidden while no disc is in (pre-hide %s) and while a PS3 disc is "
         "in; others' discs: %s; the app.db watch: %s; app.db: %s; its locks looked at: %s; one connection: %s; backup at the start: %s",
         HELPER_VERSION, GD.prehide_off ? "OFF, flag disctile_noprehide" : "on", GD.restore_off ? "left alone (flag disctile_norestore)" : "their tile put back",
         GD.watch == APPDB_WATCH_KQUEUE ? "kqueue" : GD.watch == APPDB_WATCH_POLL ? "poll mode" : "off (the rows read every 250 ms)",
         jk == 2 ? "WAL" : jk == 1 ? "rollback journal" : "journal kind not read", GD.lockpeek_off ? "no" : "yes (F_GETLK)",
         GD.nodbcache ? "no (flag disctile_nodbcache)" : GD.db ? "yes" : "not open yet", G.backup_done ? "done before" : "a few pages a look");
    return 1;
}

void disc_tile_guard_poke(void) {
    if (!gd_acting() || !C) return;
    gd_dirty(DT_WAKE_DB, now_ms());
    GD.last_db_change = now_ms(); /* (the backup waits for 300 ms without a change) */
}

void disc_tile_guard_tick(const dt_config *c, unsigned why, uint64_t wake_ms) {
    if (!GD.started || !GD.active || GD.in_tick || GD.depth || !gd_on_thread()) return;
    C = c;
    GD.in_tick = 1;
    uint64_t now = now_ms();
    /* 0: the shutdown / rest gate (no SQL, no look at the mount, the watch stopped) */
    if (now >= GD.next_quiet) {
        GD.next_quiet = now + 50;
        const int q = plat_quiet();
        if (q && !GD.quiet) {
            GD.quiet = 1;
            gd_db_close();
            appdb_watch_stop();
            hlog("disc tile: guard: the console shuts down or rests: app.db left alone, its watch stopped");
        } else if (!q && GD.quiet) {
            GD.quiet = 0;
            if (!GD.corrupt_until) GD.watch = appdb_watch_start(); /* (in the pause after a damaged read: at its end) */
            gd_dirty(DT_WAKE_TIMER, now);
            hlog("disc tile: guard: the console is back: the watch started again, the rows read now (%u wake(s) not answered meanwhile)", GD.quiet_missed);
            GD.quiet_missed = 0;
        }
    }
    if (GD.quiet) {
        if (why) GD.quiet_missed++;
        GD.in_tick = 0;
        return;
    }
    /* 0b: app.db read as damaged: 60 s without a look of the guard (helper 21's hides meanwhile), then the watch and the connection anew */
    if (GD.corrupt_until) {
        if (now < GD.corrupt_until) {
            GD.in_tick = 0;
            return;
        }
        GD.corrupt_until = 0;
        GD.watch = appdb_watch_start();
        gd_dirty(DT_WAKE_TIMER, now);
        hlog("disc tile: guard: 60 s after app.db read as damaged: the guard looks again (its watch started, its connection opened anew)");
    }
    /* 1: app.db's watch (a change: a look now; the follow-ups and the settle watch are the module's) */
    int db_change = 0;
    if (GD.watch != APPDB_WATCH_OFF && appdb_watch_check(now)) {
        db_change = 1;
        gd_dirty(DT_WAKE_DB, wake_ms ? wake_ms : now);
        GD.last_db_change = now;
        GD.db_wakes++;
        if (GD.next_ok > now && GD.write_fails && now - GD.cut_short >= 50) { /* (a change may end a back-off: once per 50 ms) */
            GD.cut_short = now;
            GD.next_ok = now;
        }
    } else if (GD.watch == APPDB_WATCH_OFF && now >= GD.next_timed) {
        GD.next_timed = now + 250;
        gd_dirty(DT_WAKE_TIMER, now);
    }
    if (why & DT_WAKE_PIPE) gd_dirty(DT_WAKE_PIPE, wake_ms ? wake_ms : now);
    /* 2: the disc service and the mount */
    if (C->disc_now && ((why & DT_WAKE_PIPE) || now >= GD.next_disc)) { /* (the disc service's word: at its wake, else every 100 ms) */
        GD.next_disc = now + 100;
        C->disc_now(&GD.disc);
        GD.have_disc = 1;
    }
    const uint64_t sig = (uint64_t)GD.disc.kind << 56 ^ (uint64_t)GD.disc.state << 48 ^ GD.disc.ps3_seen_ms ^ (uint64_t)(unsigned char)GD.disc.id[4] << 40;
    if (sig != GD.disc_sig) {
        GD.disc_sig = sig;
        gd_dirty(DT_WAKE_PIPE, now);
    }
    if (now >= GD.next_mount || db_change) { /* (every 100 ms, and at once when app.db changed: the shell writes the rows as a disc mounts) */
        GD.next_mount = now + 100;
        gd_mount_look(now);
    }
    /* 3: at least once a second (the pre-hide's promise) */
    if (now >= GD.next_periodic) {
        GD.next_periodic = now + 1000;
        gd_dirty(DT_WAKE_TIMER, now);
    }
    /* 4: the look */
    if (GD.dirty && now >= GD.next_ok) gd_check(wake_ms ? wake_ms : now, now);
    /* 5: after any write: the flags, the backup's step, the summary, the connection idle */
    now = now_ms();
    if (GD.mv_log) { /* (logged after the look: nothing before a write) */
        GD.mv_log = 0;
        hlog("disc tile: guard: the disc's mount %s: %s%s", GD.mnt_path, mv_name(GD.mv), GD.mv_reprobed ? " (looked at again 2 s later)" : "");
    }
    gd_flags(now);
    if (GD.bk == 1 && now - GD.bk_t0 > 3000) bk_abort("more than 3 s"); /* (also when its steps were put off: the shell writing, a look due) */
    /* (flag disctile_nodbcache: the connection closes after each look, so the copy is made whole, at once) */
    if (GD.db && GD.bk <= 1 && !G.backup_done && !GD.dirty && now - GD.last_db_change >= 300 && now >= GD.bk_next) bk_run(GD.nodbcache);
    if (GD.in && !GD.sum.said && now - GD.in_ms >= 15000) gd_say_summary(now);
    gd_idle_check("the guard");
    if (GD.nodbcache && GD.db) gd_db_close();
    GD.in_tick = 0;
}

uint64_t disc_tile_guard_due(void) {
    if (!GD.started || !GD.active) return UINT64_MAX;
    const uint64_t now = now_ms();
    if (GD.quiet || GD.corrupt_until) return now + 50; /* (the shutdown / rest gate looked at; the pause's end) */
    uint64_t t = GD.next_periodic;
    if (GD.next_mount < t) t = GD.next_mount;
    if (GD.next_quiet < t) t = GD.next_quiet;
    if (GD.dirty) t = GD.next_ok < t ? GD.next_ok : t;
    if (GD.watch == APPDB_WATCH_OFF) {
        if (GD.next_timed < t) t = GD.next_timed;
    } else {
        const uint64_t w = appdb_watch_next_recheck_ms();
        if (w < t) t = w;
    }
    /* the backup's next step: not before the tick would take it (300 ms without a change of app.db, its step's time, no look pending) */
    if ((GD.bk == 0 || GD.bk == 1) && !G.backup_done && GD.db) {
        uint64_t b = GD.last_db_change + 300;
        if (GD.bk == 1 && GD.bk_next > b) b = GD.bk_next;
        if (GD.dirty && GD.next_ok > b) b = GD.next_ok;
        if (b < t) t = b > now ? b : now + 5;
    }
    return t;
}

void disc_tile_guard_end(void) {
    if (!GD.started) return;
    if (GD.active) {
        if (GD.in) gd_say_summary(now_ms());
        gd_db_close();
        appdb_watch_stop();
        hlog("disc tile: guard: stopped: %u look(s), %u hide(s), %u row rewrite(s) by the shell seen, %u restore(s); app.db's locks looked at %u time(s), "
             "another process's lock seen %u time(s); the rows stay as they are (hidden while no disc is in: the shell sets them again itself)",
             GD.checks, GD.hides, GD.rearms, GD.restores_all, GD.peeks, GD.foreign);
    }
    GD.started = 0;
}

void dt_guard_yield(void) {
    if (!gd_acting() || GD.in_tick || GD.depth || !gd_on_thread() || !C) return;
    if (GD.db && !sqlite3_get_autocommit(GD.db)) return;
    const uint64_t now = now_ms();
    if (now < GD.yield_next) return;
    GD.yield_next = now + 5; /* (a look of the guard: its watch drained without waiting, the rows read only when something is due) */
    disc_tile_guard_tick(C, 0, now);
}

/* the tile code's own hides: the guard looks at once (helper 21's own when the guard is off) */
static void hide_or_poke(void) {
    if (gd_acting()) disc_tile_guard_poke();
    else hide_system_tile();
}

/* the system's disc tile hidden: visible = 0 for its rows that say a disc is in. Returns the rows changed. */
static int hide_system_tile(void) {
    sqlite3 *db = open_db(1);
    if (!db) return 0;
    char tabs[DT_MAX_TABLES][64], disc[DT_MAX_TABLES][24];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    int need = 0, changed = 0;
    for (int i = 0; i < nt; i++) {
        /* (firmware 2.50's table has no discStatus column: the row is looked for by its title ID alone) */
        snprintf(disc[i], sizeof(disc[i]), "%s", table_has_column(db, tabs[i], "discStatus") ? " AND discStatus=1" : "");
        char sql[300];
        snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE titleId IN " DT_SYS_DISC_IDS " AND visible=1%s", tabs[i], disc[i]);
        if (db_int(db, sql, 0) > 0) need = 1;
    }
    if (need) {
        backup_once(db);
        if (exec(db, "BEGIN IMMEDIATE")) {
            for (int i = 0; i < nt; i++) {
                char sql[300];
                snprintf(sql, sizeof(sql), "UPDATE %s SET visible=0 WHERE titleId IN " DT_SYS_DISC_IDS " AND visible=1%s", tabs[i], disc[i]);
                if (exec(db, sql)) changed += sqlite3_changes(db);
            }
            if (changed) nudge(db);
            if (!exec(db, "COMMIT")) {
                exec(db, "ROLLBACK");
                changed = 0;
            }
        }
    }
    db_release(db);
    if (changed) {
        G.hid_system = 1;
        hlog("disc tile: the system's \"Unsupported Disc\" tile hidden (%d row(s))", changed);
    }
    return changed;
}

/* ... and put back (visible = 1) for a disc that is in (rows that say so; without discStatus only when one is in) */
static void show_system_tile(int disc_present) {
    sqlite3 *db = open_db(1);
    if (!db) return;
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    int changed = 0;
    if (nt > 0) backup_once(db);
    if (nt > 0 && exec(db, "BEGIN IMMEDIATE")) {
        for (int i = 0; i < nt; i++) {
            const int has_disc = table_has_column(db, tabs[i], "discStatus");
            if (!has_disc && !disc_present) continue;
            char sql[300];
            snprintf(sql, sizeof(sql), "UPDATE %s SET visible=1 WHERE titleId IN " DT_SYS_DISC_IDS " AND visible=0%s", tabs[i], has_disc ? " AND discStatus=1" : "");
            if (exec(db, sql)) changed += sqlite3_changes(db);
        }
        if (changed) nudge(db);
        if (!exec(db, "COMMIT")) {
            exec(db, "ROLLBACK");
            changed = 0;
        }
    }
    db_release(db);
    if (changed) hlog("disc tile: the system's disc tile shown again (%d row(s))", changed);
}

/* One of OUR tiles' rows hidden (visible = 0) or shown again. Returns the rows changed. */
static int set_tile_row_visible(const char *tid, int visible) {
    if (!dt_is_tile_id(tid)) return 0;
    sqlite3 *db = open_db(1);
    if (!db) return 0;
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    int need = 0, changed = 0;
    for (int i = 0; i < nt; i++) {
        char sql[240];
        snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE titleId='%.9s' AND visible=%d", tabs[i], tid, visible ? 0 : 1);
        if (db_int(db, sql, 0) > 0) need = 1;
    }
    if (need) {
        backup_once(db);
        if (exec(db, "BEGIN IMMEDIATE")) {
            for (int i = 0; i < nt; i++) {
                char sql[240];
                snprintf(sql, sizeof(sql), "UPDATE %s SET visible=%d WHERE titleId='%.9s' AND visible=%d", tabs[i], visible ? 1 : 0, tid, visible ? 0 : 1);
                if (exec(db, sql)) changed += sqlite3_changes(db);
            }
            if (changed) nudge(db);
            if (!exec(db, "COMMIT")) {
                exec(db, "ROLLBACK");
                changed = 0;
            }
        }
    }
    db_release(db);
    return changed;
}

/* The rows of a title in the home screen's tables: -1 when the database could not be read (a busy answer is not "no row"). */
/* Version 21: the PS3 label on our tile (the owner: "add the ps3 icon to the tile too"). The home screen's label comes from tbl_iconinfo's
 * platform column (PS5SX2 171c, a tester's app.db: 0 PS5, 1 PS4, 2 PS3 - the shell's own value for PS3 titles - and -1 the system's disc
 * tiles); ShadowMount+'s registration gives a homebrew folder 0. So platform = 2 for OUR tile's rows only (in every user's table that has
 * the column), set when the tile is on the home screen and looked at again every 3 s (read-only first) in case the shell writes its own
 * back. Nothing else is changed (no other column is known to carry it; the columns named like it are logged once, for the next look).
 * Flag disctile_noplatform keeps the shell's value.
 *
 * TB17.6 (the owner: "the ps3 icon appears the first time the tile is created but when they quit the game and go back to the home screen
 * it shows a ps5 icon"). TB17.4's console logs: the shell wrote the row's platform back to 0 each time the tile's PS5SX3 closed (in the
 * table of the user who played only; never while it ran) and this helper set 2 again 0.2-2 s later: too late, the home screen had read
 * the row at the close. Now:
 *  - the database keeps the label itself: for every user's title table two triggers (the shell's insert of a row, its update of the
 *    platform column) make platform 2 again at once, inside the shell's own write, for our title IDs' rows only. Made at the helper's
 *    first look (PS5SX3's own label, below) and when a tile is made (before the shell's insert: the label is there at its first read);
 *    taken out when nothing of ours is to be labelled (no tile, flag noapplabel) and with flag disctile_notrigger (the looks alone) or
 *    disctile_noplatform (nothing). The system's own databases next to app.db use triggers (FW 4.03's template_content.db has 15): its
 *    SQLite reads them.
 *  - the concept row (the Games row is made of concept rows) gets primaryTitlePlatform 2 the same way, only when this console's rows show
 *    that column is the title's own platform (every concept row agrees with its title row, one at least with a platform other than 0).
 *  - when a tile's PS5SX3 closes: looked at at every look (250 ms) for 10 s; what the rows say logged at the first look and at the end,
 *    and how long after the close a value had to be set back.
 *  - once a run: the columns about the platform or badge, a line a table (the single line was cut at 600 characters), the values the
 *    shell gives by the title IDs' first four letters, whether the concept rows mirror them, the database's own triggers and journal mode.
 *  - PS5SX3's own tile (PPSA99303, the owner: "the ps3 little icon should also be applied to the app itself") the same way: its rows
 *    (there long before the helper: the installer, ShadowMount+ or a package put them there) labelled from the helper's first look on,
 *    looked at every 3 s with a disc or without, at every look for 10 s after PS5SX3 closes; its triggers stay while the helper runs and
 *    after it (platform_tick says why). Flag noapplabel leaves PS5SX3 itself out (disctile_noplatform: everything). Which IDs are ours:
 *    k_label (label_on, label_sql). */
#define DT_TRIG "ps5sx3_ps3label_"  /* (our triggers' names begin so: 16 characters) */
#define DT_PLAT_FAST_MS 10000u     /* after a tile's PS5SX3 closed: its label looked at at every look this long */

static struct {
    int trig;              /* our triggers in app.db: 0 not known (a helper's start), 1 none, 2 there */
    int mirror;            /* concept rows' primaryTitlePlatform: 0 not looked at, 1 left alone, 2 the title's own platform (set too) */
    char closed_id[16];    /* the title of ours whose PS5SX3 closed last */
    uint64_t closed_ms, fast_until, drop_next, busy_said, app_next;
    int first_said, end_said, fixes;
    char said[8][10];      /* the titles whose rows were logged once on the home screen */
} P;

static void platform_reset(void) { memset(&P, 0, sizeof(P)); }

static void addf(char *out, size_t max, size_t *k, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void addf(char *out, size_t max, size_t *k, const char *fmt, ...) {
    if (*k + 1 >= max) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(out + *k, max - *k, fmt, ap);
    va_end(ap);
    if (n > 0) *k = *k + (size_t)n < max ? *k + (size_t)n : max - 1;
}

/* The title IDs that carry the PS3 label ("ours"): PS5SX3 itself (TB17.6, the owner: "the ps3 little icon should also be applied to the
 * app itself"; flag noapplabel leaves it out), its disc tiles and (version 25, the owner: "created tiles should also have the ps3 little
 * icon") the game tiles made with Add to Home Screen. Every one is PPSA and five digits. */
static const struct {
    int lo, hi, app, game, on;
} k_label[] = {
    {99303, 99303, 1, 0, 1},                             /* PS5SX3 itself (HELPER_TITLE_ID) */
    {99331, 99334, 0, 0, 1},                             /* the disc tiles (DT_ID_0..3) */
    {99300 + GT_ID_FIRST, 99300 + GT_ID_LAST, 0, 1, 1}, /* the game tiles (game_tile_ids.h: PPSA99341-PPSA99388) */
};
#define DT_NLABEL ((int)(sizeof(k_label) / sizeof(k_label[0])))

/* (version 25: up to 24 the game tiles got the label from game_tile.c's look every 30 s, and only while no app was in front, so the
 * shell's own write of platform 0 (an app closing, the home screen's refresh) left them without it most of the time; in the triggers'
 * list they keep it as the disc tiles do. Flag gametile_noplatform still leaves them alone.) */
static int label_range_on(int r) {
    /* PS5SX3 TB23 (helper 30): the #bugs forum (2026-11-09..17) has the PS5 rebuilding its database after PS5SX3, and the reports'
     * rebuild rate was higher after runs that wrote to app.db (4.8% after a run that wrote nothing, 19% after triggers only, 51% after
     * label writes; not proven the cause). The labels were made opt-in for that, then on again (the owner: "the ps3 badge is gone from
     * the app and it shows ps5 instead", "On for everyone"): flags noapplabel and gametile_noplatform still leave them out. The
     * tbl_version nudge and the pre-hide stay opt-in (disctile_nudge, disctile_prehide). */
    return k_label[r].on && !(k_label[r].app && flag("noapplabel")) && !(k_label[r].game && flag("gametile_noplatform"));
}

/* one of ours, its label on now */
static int label_on(const char *tid) {
    if (!tid || strncmp(tid, "PPSA", 4) != 0) return 0;
    int n = 0;
    for (int i = 4; i < 9; i++) {
        if (!isdigit((unsigned char)tid[i])) return 0;
        n = n * 10 + (tid[i] - '0');
    }
    for (int r = 0; r < DT_NLABEL; r++)
        if (n >= k_label[r].lo && n <= k_label[r].hi) return label_range_on(r);
    return 0;
}

/* the same in SQL for a column: (col GLOB 'PPSA[0-9]x5' AND (col BETWEEN 'PPSA99303' AND 'PPSA99303' OR ...)); "0" for none */
static void label_sql(const char *col, char *out, size_t max) {
    size_t k = 0;
    int n = 0;
    out[0] = 0;
    for (int r = 0; r < DT_NLABEL; r++) {
        if (!label_range_on(r)) continue;
        if (!n++) addf(out, max, &k, "(%s GLOB 'PPSA[0-9][0-9][0-9][0-9][0-9]' AND (", col);
        else addf(out, max, &k, " OR ");
        addf(out, max, &k, "%s BETWEEN 'PPSA%05d' AND 'PPSA%05d'", col, k_label[r].lo, k_label[r].hi);
    }
    if (n) addf(out, max, &k, "))");
    else snprintf(out, max, "0");
}

static int said_has(const char *tid) {
    for (int i = 0; i < 8; i++)
        if (!strncmp(P.said[i], tid, 9) && P.said[i][0]) return 1;
    return 0;
}
static void said_set(const char *tid, int on) {
    for (int i = 0; i < 8; i++) {
        if (!on && !strncmp(P.said[i], tid, 9)) P.said[i][0] = 0;
        if (on && !P.said[i][0]) {
            snprintf(P.said[i], sizeof(P.said[i]), "%.9s", tid);
            return;
        }
    }
}

/* one column of one row as text: "-" no such table or column, "none" no such row, "null" */
static void col_text(sqlite3 *db, const char *table, const char *col, const char *where, char *out, size_t max) {
    snprintf(out, max, "-");
    if (!table[0] || !table_exists(db, table) || !table_has_column(db, table, col)) return;
    char sql[300];
    snprintf(sql, sizeof(sql), "SELECT %s FROM %s WHERE %s LIMIT 1", col, table, where);
    sqlite3_stmt *st = NULL;
    snprintf(out, max, "?");
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) return;
    const int rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        const unsigned char *t = sqlite3_column_text(st, 0);
        snprintf(out, max, "%s", t ? (const char *)t : "null");
    } else if (rc == SQLITE_DONE) {
        snprintf(out, max, "none");
    }
    sqlite3_finalize(st);
}

/* what our tile's rows say (for the log): per user its title row (platform, badge, utm platform/badge, last access) and its concept row
 * (primaryTitlePlatform, the classic ones); then its content row */
static void tile_values(sqlite3 *db, const char *tid, char tabs[][64], int nt, char *out, size_t max) {
    char w[64], cw[64];
    snprintf(w, sizeof(w), "titleId='%.9s'", tid);
    snprintf(cw, sizeof(cw), "primaryTitleId='%.9s'", tid);
    size_t k = 0;
    out[0] = 0;
    for (int i = 0; i < nt; i++) {
        char p[24], b[24], u[24], ub[24], la[40], ct[80] = "", cp[24], cc[24], cu[24];
        col_text(db, tabs[i], "platform", w, p, sizeof(p));
        col_text(db, tabs[i], "contentBadgeType", w, b, sizeof(b));
        col_text(db, tabs[i], "utmPlatform", w, u, sizeof(u));
        col_text(db, tabs[i], "utmContentBadgeType", w, ub, sizeof(ub));
        col_text(db, tabs[i], "lastAccessTime", w, la, sizeof(la));
        concept_table_for(db, tabs[i], ct, sizeof(ct));
        col_text(db, ct, "primaryTitlePlatform", cw, cp, sizeof(cp));
        col_text(db, ct, "classicGamePlatform", cw, cc, sizeof(cc));
        col_text(db, ct, "ucmClassicGamePlatform", cw, cu, sizeof(cu));
        addf(out, max, &k, "%s%s: platform %s, badge %s, utm %s/%s, last access %s, concept %s (classic %s/%s)", i ? "; " : "",
             tabs[i] + strlen("tbl_iconinfo_"), p, b, u, ub, la, cp, cc, cu);
    }
    char p[24], b[24];
    col_text(db, "tbl_contentinfo", "platform", w, p, sizeof(p));
    col_text(db, "tbl_contentinfo", "contentBadgeType", w, b, sizeof(b));
    addf(out, max, &k, "; content: platform %s, badge %s", p, b);
}

/* the concept table of a title table when our label goes into it too (P.mirror) */
static int concept_label_table(sqlite3 *db, const char *icon_table, char *ct, size_t max) {
    return P.mirror == 2 && concept_table_for(db, icon_table, ct, max) && table_has_column(db, ct, "primaryTitlePlatform") &&
           table_has_column(db, ct, "primaryTitleId");
}

/* once a run: what the database says about platforms (no names: the title IDs' first four letters) */
static void platform_census(sqlite3 *db, char tabs[][64], int nt) {
    char lab[400], ilab[400], line[520], cur[64] = "";
    label_sql("titleId", lab, sizeof(lab));
    label_sql("i.titleId", ilab, sizeof(ilab));
    size_t k = 0;
    int any = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT m.name, p.name FROM sqlite_master m JOIN pragma_table_info(m.name) p WHERE m.type='table' AND "
                               "(p.name LIKE '%platform%' OR p.name LIKE '%badge%') ORDER BY m.name", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(st, 0), *c = (const char *)sqlite3_column_text(st, 1);
            if (!t || !c) continue;
            if (strcmp(t, cur) != 0) {
                if (k) hlog("disc tile: the home screen's database: columns about the platform or badge: %s", line);
                snprintf(cur, sizeof(cur), "%s", t);
                k = 0;
                addf(line, sizeof(line), &k, "%s:", t);
            }
            addf(line, sizeof(line), &k, " %s", c);
            any = 1;
        }
        sqlite3_finalize(st);
    }
    if (k) hlog("disc tile: the home screen's database: columns about the platform or badge: %s", line);
    if (!any) hlog("disc tile: the home screen's database: columns about the platform or badge: (none found)");
    for (int i = 0; i <= nt; i++) { /* (the title tables, then the content table) */
        const char *t = i < nt ? tabs[i] : "tbl_contentinfo";
        if (!table_exists(db, t) || !table_has_column(db, t, "platform") || !table_has_column(db, t, "titleId")) continue;
        char sql[700], prev[24] = "";
        snprintf(sql, sizeof(sql), "SELECT platform, substr(titleId,1,4), COUNT(*) FROM %s WHERE NOT %s GROUP BY 1,2 ORDER BY 1,2", t, lab);
        k = 0;
        line[0] = 0;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const unsigned char *pv = sqlite3_column_text(st, 0), *px = sqlite3_column_text(st, 1);
                char pt[24], pre[8];
                snprintf(pt, sizeof(pt), "%s", pv ? (const char *)pv : "null");
                snprintf(pre, sizeof(pre), "%s", px ? (const char *)px : "");
                for (char *q = pre; *q; q++)
                    if (!isalnum((unsigned char)*q)) *q = '?';
                if (strcmp(pt, prev) != 0) addf(line, sizeof(line), &k, "%splatform %s:", k ? "; " : "", pt);
                else addf(line, sizeof(line), &k, ",");
                addf(line, sizeof(line), &k, " %s %d", pre, sqlite3_column_int(st, 2));
                snprintf(prev, sizeof(prev), "%s", pt);
            }
            sqlite3_finalize(st);
        }
        hlog("disc tile: the home screen's database: %s's platform values by the title IDs' first letters (ours left out): %s", t, k ? line : "(no rows)");
    }
    int mirror = 2, looked = 0;
    for (int i = 0; i < nt; i++) {
        char ct[80] = "", sql[900];
        if (!concept_table_for(db, tabs[i], ct, sizeof(ct)) || !table_has_column(db, ct, "primaryTitlePlatform") || !table_has_column(db, ct, "primaryTitleId") ||
            !table_has_column(db, tabs[i], "platform")) {
            mirror = 1;
            continue;
        }
        snprintf(sql, sizeof(sql), "SELECT COUNT(*), TOTAL(c.primaryTitlePlatform IS i.platform), TOTAL(c.primaryTitlePlatform IS i.platform AND i.platform<>0) "
                                   "FROM %s c JOIN %s i ON i.titleId=c.primaryTitleId WHERE NOT %s", ct, tabs[i], ilab);
        long long m = -1, same = 0, other = 0;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) {
                m = sqlite3_column_int64(st, 0);
                same = sqlite3_column_int64(st, 1);
                other = sqlite3_column_int64(st, 2);
            }
            sqlite3_finalize(st);
        }
        looked = 1;
        hlog("disc tile: the home screen's database: %s: primaryTitlePlatform is the title row's platform in %lld of %lld concept row(s) (%lld of them "
             "a platform other than 0)", ct, same, m, other);
        if (!(m > 0 && same == m && other > 0)) mirror = 1;
    }
    P.mirror = looked ? mirror : 1;
    char jm[24] = "?";
    if (sqlite3_prepare_v2(db, "PRAGMA journal_mode", -1, &st, NULL) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0)) snprintf(jm, sizeof(jm), "%s", (const char *)sqlite3_column_text(st, 0));
        sqlite3_finalize(st);
    }
    k = 0;
    line[0] = 0;
    int own = 0;
    if (sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='trigger' AND substr(name,1,16)<>'" DT_TRIG "'", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *t = (const char *)sqlite3_column_text(st, 0);
            if (own++ < 8 && t) addf(line, sizeof(line), &k, "%s%.40s", k ? " " : " (", t);
        }
        sqlite3_finalize(st);
    }
    if (k) addf(line, sizeof(line), &k, ")");
    hlog("disc tile: the home screen's database: %d trigger(s) of its own%s, journal mode %s; our tiles' concept rows %s", own, line, jm,
         P.mirror == 2 ? "get primaryTitlePlatform 2 too" : "are left as the shell writes them");
}

/* our triggers: for every user's title table (and its concept table when P.mirror says so), the shell's insert of a row and its update
 * of the platform column make it 2 again for our titles' rows (label_sql: nobody else's). Returns how many there are to be; *have: how
 * many are there as they are to be. With `make` each one missing, or there in another form (an older list of IDs, flag noapplabel),
 * is made anew. */
static int trig_sql(sqlite3 *db, char tabs[][64], int nt, int make, int *have) {
    *have = 0;
    int want = 0;
    for (int i = 0; i < nt; i++) {
        const char *sfx = tabs[i] + strlen("tbl_iconinfo_");
        char ct[80] = "";
        const int has_c = concept_label_table(db, tabs[i], ct, sizeof(ct));
        for (int c = 0; c < 2; c++) {
            if (c ? !has_c : !table_has_column(db, tabs[i], "platform")) continue;
            const char *t = c ? ct : tabs[i], *col = c ? "primaryTitlePlatform" : "platform", *idc = c ? "primaryTitleId" : "titleId";
            char newid[40], cond[600];
            snprintf(newid, sizeof(newid), "NEW.%s", idc);
            label_sql(newid, cond, sizeof(cond));
            if (!strcmp(cond, "0")) continue;
            for (int ins = 0; ins < 2; ins++) {
                char name[100], sql[1500], q[200];
                snprintf(name, sizeof(name), DT_TRIG "%s%s_%s", c ? "c" : "t", ins ? "i" : "u", sfx);
                snprintf(sql, sizeof(sql),
                         "CREATE TRIGGER %s AFTER %s%s ON %s FOR EACH ROW WHEN %s AND (NEW.%s IS NULL OR NEW.%s<>2) "
                         "BEGIN UPDATE %s SET %s=2 WHERE %s=NEW.%s AND (%s IS NULL OR %s<>2); END",
                         name, ins ? "INSERT" : "UPDATE OF ", ins ? "" : col, t, cond, col, col, t, col, idc, idc, col, col);
                want++;
                snprintf(q, sizeof(q), "SELECT sql FROM sqlite_master WHERE type='trigger' AND name='%s'", name);
                sqlite3_stmt *st = NULL;
                int there = 0, same = 0;
                if (sqlite3_prepare_v2(db, q, -1, &st, NULL) == SQLITE_OK) {
                    if (sqlite3_step(st) == SQLITE_ROW) {
                        const unsigned char *s = sqlite3_column_text(st, 0);
                        there = 1;
                        same = s && !strcmp((const char *)s, sql);
                    }
                    sqlite3_finalize(st);
                }
                if (same) {
                    (*have)++;
                    continue;
                }
                if (!make) continue;
                char drop[140];
                snprintf(drop, sizeof(drop), "DROP TRIGGER IF EXISTS %s", name);
                if ((!there || exec(db, drop)) && exec(db, sql)) (*have)++;
            }
        }
    }
    return want;
}

/* our triggers out of the database */
static void platform_triggers_drop(const char *why) {
    sqlite3 *db = open_db(1);
    if (!db) return;
    static char names[4 * DT_MAX_TABLES][64];
    int n = 0, ok = 0, dropped = 0;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='trigger' AND substr(name,1,16)='" DT_TRIG "'", -1, &st, NULL) == SQLITE_OK) {
        int rc;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW && n < 4 * DT_MAX_TABLES) {
            const char *t = (const char *)sqlite3_column_text(st, 0);
            int good = t && strlen(t) < 64;
            for (const char *q = t; good && *q; q++) good = isalnum((unsigned char)*q) || *q == '_';
            if (good) snprintf(names[n++], 64, "%s", t);
        }
        ok = rc == SQLITE_DONE || rc == SQLITE_ROW;
        sqlite3_finalize(st);
    }
    if (ok && n) {
        ok = 0;
        if (exec(db, "BEGIN IMMEDIATE")) {
            for (int i = 0; i < n; i++) {
                char sql[120];
                snprintf(sql, sizeof(sql), "DROP TRIGGER IF EXISTS %s", names[i]);
                if (exec(db, sql)) dropped++;
            }
            ok = exec(db, "COMMIT");
            if (!ok) {
                exec(db, "ROLLBACK");
                dropped = 0;
            }
        }
    }
    db_release(db);
    if (ok) P.trig = 1;
    if (dropped) hlog("disc tile: the PS3 label's %d trigger(s) taken out of the home screen's database (%s)", dropped, why);
}

/* a title of ours closed (a tile's PS5SX3, or PS5SX3 itself): the shell writes the title's row again now (TB17.4: its platform 0 each time) */
static void platform_closed(const char *tid, uint64_t now) {
    if (flag("disctile_noplatform") || !label_on(tid)) return;
    snprintf(P.closed_id, sizeof(P.closed_id), "%.9s", tid);
    P.closed_ms = now ? now : 1;
    P.fast_until = now + DT_PLAT_FAST_MS;
    P.first_said = P.end_said = P.fixes = 0;
    G.platform_next = 0;
    P.app_next = 0;
    hlog("disc tile: %.9s's PS5SX3 closed: its PS3 label looked at at every look for %u s (the shell writes the title's row when it closes)", tid,
         DT_PLAT_FAST_MS / 1000);
}

static void tile_platform(const char *tid);

/* each look: PS5SX3's own label (TB17.6: every 3 s, disc or none; at every look for 10 s after it closed), and our triggers taken out
 * when nothing of ours is to be labelled (no tile, and flag noapplabel) or a flag says so. PS5SX3's own triggers are not taken out when
 * the helper leaves: its leaving is mostly no leaving at all (the console turned off, rest mode, killed), the shell writes PS5SX3's row
 * at its close and at times the helper does not run, and a trigger left behind can only ever set our own titles' platform to 2. The
 * next helper makes them again in the form it wants (an older list of IDs is made anew) or takes them out (the flags). */
static void platform_tick(uint64_t now, const char *big) {
    for (int s = 0; s < DT_NSLOTS; s++) /* (a tile ID made again for another disc: its rows logged again) */
        if (!G.s[s].used) said_set(k_ids[s], 0);
    if (G.big_seen && !strncmp(G.big_last, HELPER_TITLE_ID, 9) && strncmp(big, HELPER_TITLE_ID, 9) != 0) platform_closed(HELPER_TITLE_ID, now);
    const int noplat = flag("disctile_noplatform"), notrig = flag("disctile_notrigger"), app = label_on(HELPER_TITLE_ID);
    if (app && !noplat && now >= P.app_next) {
        tile_platform(HELPER_TITLE_ID);
        P.app_next = now + (!strncmp(P.closed_id, HELPER_TITLE_ID, 9) && now < P.fast_until ? 0 : 3000);
    }
    if (P.trig == 1 || now < P.drop_next) return;
    int any = app;
    for (int s = 0; s < DT_NSLOTS; s++) any |= G.s[s].used || G.s[s].removing;
    if (any && !noplat && !notrig) return;
    platform_triggers_drop(noplat ? "flag disctile_noplatform" : notrig ? "flag disctile_notrigger" : P.trig ? "no tile of ours left, flag noapplabel" :
                           "nothing of ours to label at the helper's start, flag noapplabel");
    if (P.trig != 1) P.drop_next = now + 2000;
}

static void tile_platform(const char *tid) {
    if (!label_on(tid) || flag("disctile_noplatform")) return;
    sqlite3 *db = open_db(1);
    if (!db) return;
    const uint64_t now = now_ms();
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    if (nt < 0) {
        if (!P.busy_said || now - P.busy_said >= 60000) {
            P.busy_said = now ? now : 1;
            hlog("disc tile: %s: the PS3 label not looked at: the home screen's database is busy (again at the next look)", tid);
        }
        db_release(db);
        return;
    }
    if (!G.platform_cols_said) { /* (once a run) */
        G.platform_cols_said = 1;
        platform_census(db, tabs, nt);
    }
    static char vals[560];
    const int after = P.closed_ms && !strncmp(P.closed_id, tid, 9);
    const double since = after && now >= P.closed_ms ? (double)(now - P.closed_ms) / 1000.0 : 0.0;
    const int trig_on = !flag("disctile_notrigger"); /* (TB23: opt-in for a while, on again with the labels) */
    int trig_have = 0, trig_now = 0, made_n = 0;
    const int trig_want = trig_on ? trig_sql(db, tabs, nt, 0, &trig_have) : 0;
    if (after && !P.first_said) {
        P.first_said = 1;
        tile_values(db, tid, tabs, nt, vals, sizeof(vals));
        hlog("disc tile: %s: %.1f s after its PS5SX3 closed (triggers %d of %d): %s", tid, since, trig_have, trig_want, vals);
    }
    /* what is not 2: the title rows, then the concept rows (when they mirror the title's platform) */
    char before[2][240] = {"", ""};
    size_t bk[2] = {0, 0};
    int need = 0, changed[2] = {0, 0}, made = 0;
    for (int c = 0; c < 2; c++)
        for (int i = 0; i < nt; i++) {
            char ct[80] = "", sql[300];
            if (c ? !concept_label_table(db, tabs[i], ct, sizeof(ct)) : !table_has_column(db, tabs[i], "platform")) continue;
            const char *t = c ? ct : tabs[i], *col = c ? "primaryTitlePlatform" : "platform", *idc = c ? "primaryTitleId" : "titleId";
            snprintf(sql, sizeof(sql), "SELECT %s FROM %s WHERE %s='%.9s' AND (%s IS NULL OR %s<>2)", col, t, idc, tid, col, col);
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    need = 1;
                    addf(before[c], sizeof(before[c]), &bk[c], "%s%s %d", bk[c] ? ", " : "", t, sqlite3_column_int(st, 0));
                }
                sqlite3_finalize(st);
            }
        }
    if (need || trig_have < trig_want) {
        backup_once(db);
        if (exec(db, "BEGIN IMMEDIATE")) {
            for (int c = 0; c < 2; c++)
                for (int i = 0; i < nt; i++) {
                    char ct[80] = "", sql[300];
                    if (c ? !concept_label_table(db, tabs[i], ct, sizeof(ct)) : !table_has_column(db, tabs[i], "platform")) continue;
                    const char *t = c ? ct : tabs[i], *col = c ? "primaryTitlePlatform" : "platform", *idc = c ? "primaryTitleId" : "titleId";
                    snprintf(sql, sizeof(sql), "UPDATE %s SET %s=2 WHERE %s='%.9s' AND (%s IS NULL OR %s<>2)", t, col, idc, tid, col, col);
                    if (exec(db, sql)) changed[c] += sqlite3_changes(db);
                }
            if (trig_have < trig_want) {
                trig_sql(db, tabs, nt, 1, &made_n);
                made = 1;
            }
            if (changed[0] + changed[1]) nudge(db);
            if (!exec(db, "COMMIT")) {
                exec(db, "ROLLBACK");
                changed[0] = changed[1] = made = 0;
            }
        }
    }
    trig_now = trig_have;
    if (made) trig_sql(db, tabs, nt, 0, &trig_now);
    if (trig_on && trig_want > 0 && trig_now >= trig_want) P.trig = 2;
    if (made)
        hlog("disc tile: the PS3 label kept by the home screen's database itself: %d of %d trigger(s) make platform 2 again whenever the shell "
             "writes our tiles' rows (flag disctile_notrigger: none)", trig_now, trig_want);
    if (changed[0] + changed[1]) {
        char ctx[80] = "", big[32];
        if (after) snprintf(ctx, sizeof(ctx), ", %.1f s after its PS5SX3 closed", since);
        else if (big_app(big) && !strncmp(big, tid, 9)) snprintf(ctx, sizeof(ctx), ", while its PS5SX3 runs");
        if (after && now < P.fast_until + 1000) P.fixes++;
        char cpart[300] = "";
        if (changed[1]) snprintf(cpart, sizeof(cpart), "%sconcept %s -> 2 (%d row(s))", changed[0] ? "; " : "", before[1], changed[1]);
        if (changed[0])
            hlog("disc tile: %s labelled PS3 on the home screen: platform %s -> 2 (%d row(s))%s%s", tid, before[0], changed[0], cpart, ctx);
        else
            hlog("disc tile: %s labelled PS3 on the home screen: %s%s", tid, cpart, ctx);
    }
    if (!said_has(tid)) { /* (once a title, when its rows are there) */
        char w[64], p[24];
        snprintf(w, sizeof(w), "titleId='%.9s'", tid);
        col_text(db, nt > 0 ? tabs[0] : "", "platform", w, p, sizeof(p));
        if (strcmp(p, "none") != 0 && strcmp(p, "-") != 0 && strcmp(p, "?") != 0) {
            said_set(tid, 1);
            tile_values(db, tid, tabs, nt, vals, sizeof(vals));
            hlog("disc tile: %s on the home screen (triggers %d of %d): %s", tid, trig_now, trig_want, vals);
        }
    }
    if (after && !P.end_said && now >= P.fast_until) {
        P.end_said = 1;
        tile_values(db, tid, tabs, nt, vals, sizeof(vals));
        hlog("disc tile: %s: %u s after its PS5SX3 closed: set back %d time(s) meanwhile (triggers %d of %d): %s", tid, DT_PLAT_FAST_MS / 1000, P.fixes, trig_now,
             trig_want, vals);
    }
    db_release(db);
}

static int db_has_title(const char *tid) {
    sqlite3 *db = open_db(0);
    if (!db) return -1;
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    if (nt <= 0) {
        db_release(db);
        return nt == 0 ? 0 : -1;
    }
    int rows = 0, failed = 0;
    for (int i = 0; i < nt; i++) {
        char sql[200];
        snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE titleId='%.9s'", tabs[i], tid);
        const long long v = db_int(db, sql, -1);
        if (v < 0) failed = 1;
        else rows += (int)v;
    }
    db_release(db);
    return (failed && rows == 0) ? -1 : rows;
}

static int safe_db_word(const char *s) {
    if (!s || !s[0]) return 0;
    for (; *s; s++)
        if (!(isalnum((unsigned char)*s) || *s == ':' || *s == '_' || *s == '-')) return 0;
    return 1;
}

/* The rows a removed tile leaves (PS5SX2 171d: the shell keeps them until a restart; a slot used again showed the old name and picture):
 * the title row and concept row of every user, its tbl_contentinfo row and its concept's tbl_conceptmetadata row. Only one of OUR IDs,
 * only once its folder and /user/app/<ID> are gone (the callers). The number deleted, -1 when the database could not be opened. */
static int purge_title_rows(const char *tid) {
    if (!dt_is_tile_id(tid) || flag("disctile_nopurge")) return 0;
    sqlite3 *db = open_db(1);
    if (!db) return -1;
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    int n_icon = 0, n_concept = 0, n_content = 0, n_meta = 0;
    if (nt > 0) backup_once(db);
    if (nt > 0 && exec(db, "BEGIN IMMEDIATE")) {
        char cids[400] = ""; /* the title's concepts, as an SQL list */
        size_t cl = 0;
        for (int i = 0; i < nt; i++) {
            if (!table_has_column(db, tabs[i], "localConceptId")) continue;
            char sql[300];
            snprintf(sql, sizeof(sql), "SELECT localConceptId FROM %s WHERE titleId='%.9s'", tabs[i], tid);
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char *c = (const char *)sqlite3_column_text(st, 0);
                    char quoted[100];
                    if (!c || !safe_db_word(c) || strlen(c) > 90) continue;
                    snprintf(quoted, sizeof(quoted), "'%s'", c);
                    if (!strstr(cids, quoted) && cl + strlen(quoted) + 2 < sizeof(cids)) cl += (size_t)snprintf(cids + cl, sizeof(cids) - cl, "%s%s", cl ? "," : "", quoted);
                }
                sqlite3_finalize(st);
            }
        }
        for (int i = 0; i < nt; i++) {
            char sql[700], ct[80];
            snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE titleId='%.9s'", tabs[i], tid);
            if (exec(db, sql)) n_icon += sqlite3_changes(db);
            if (concept_table_for(db, tabs[i], ct, sizeof(ct)) && table_has_column(db, ct, "primaryTitleId")) {
                snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE primaryTitleId='%.9s'%s%s%s", ct, tid, cids[0] ? " OR localConceptId IN (" : "", cids, cids[0] ? ")" : "");
                if (exec(db, sql)) n_concept += sqlite3_changes(db);
            }
        }
        if (table_exists(db, "tbl_contentinfo") && table_has_column(db, "tbl_contentinfo", "titleId")) {
            char sql[200];
            snprintf(sql, sizeof(sql), "DELETE FROM tbl_contentinfo WHERE titleId='%.9s'", tid);
            if (exec(db, sql)) n_content += sqlite3_changes(db);
        }
        if (cids[0] && table_exists(db, "tbl_conceptmetadata") && table_has_column(db, "tbl_conceptmetadata", "localConceptId")) {
            char sql[600];
            snprintf(sql, sizeof(sql), "DELETE FROM tbl_conceptmetadata WHERE localConceptId IN (%s)", cids);
            if (exec(db, sql)) n_meta += sqlite3_changes(db);
        }
        if (n_icon + n_concept + n_content + n_meta > 0) nudge(db);
        if (!exec(db, "COMMIT")) {
            exec(db, "ROLLBACK");
            n_icon = n_concept = n_content = n_meta = 0;
        }
    }
    db_release(db);
    const int total = n_icon + n_concept + n_content + n_meta;
    if (total > 0)
        hlog("disc tile: the leftover rows of the removed tile %s deleted: %d title row(s), %d concept row(s), %d content row(s), %d concept metadata row(s)", tid,
             n_icon, n_concept, n_content, n_meta);
    return total;
}

/* ------------------------------------------------------------------ */
/* The slots                                                           */
/* ------------------------------------------------------------------ */
static int user_app_there(int s) {
    char p[600];
    snprintf(p, sizeof(p), "%s/%s", C->user_app, k_ids[s]);
    return path_exists(p);
}

/* nothing of the slot's title ID left where the shell keeps a title's picture and name */
static int slot_clean(int s) {
    char p[600];
    snprintf(p, sizeof(p), "%s/%s", C->user_appmeta, k_ids[s]);
    return !user_app_there(s) && !path_exists(p);
}

static int slot_free(int s) { return !G.s[s].used && !G.s[s].removing; }

/* the ghosts of free slots' titles (rows left by a removal not followed to its end, by another helper or a crash) */
static void purge_free_slots(const char *why) {
    for (int s = 0; s < DT_NSLOTS; s++) {
        char dir[600];
        tile_dir(s, dir, sizeof(dir));
        if (!slot_free(s) || path_exists(dir) || user_app_there(s)) continue;
        if (db_has_title(k_ids[s]) > 0) {
            hlog("disc tile: %s is free but the home screen's database still has rows of it (%s): deleted", k_ids[s], why);
            purge_title_rows(k_ids[s]);
        }
    }
}

static void ring_load(void) {
    char p[700];
    snprintf(p, sizeof(p), "%s/next-slot.txt", C->work);
    char *t = read_file(p, NULL, 32);
    if (t) {
        const int v = atoi(t);
        G.next = v >= 0 ? v % DT_NSLOTS : 0;
        free(t);
    }
}

static void ring_save(void) {
    char p[700], v[16];
    snprintf(p, sizeof(p), "%s/next-slot.txt", C->work);
    const int n = snprintf(v, sizeof(v), "%d\n", G.next);
    write_file_atomic(p, v, (size_t)n);
}

/* ------------------------------------------------------------------ */
/* param.json                                                          */
/* ------------------------------------------------------------------ */
/* PS5SX3's own sce_sys/param.json (TB17), for a title folder that has none */
static const char k_param_fallback[] =
    "{\n  \"ageLevel\": {\n    \"default\": 0\n  },\n  \"applicationCategoryType\": 0,\n  \"applicationDrmType\": \"free\",\n  \"attribute\": 0,\n"
    "  \"attribute2\": 0,\n  \"attribute3\": 524352,\n  \"conceptId\": \"99303\",\n  \"contentBadgeType\": 1,\n"
    "  \"contentId\": \"UP9000-PPSA99303_00-RPCS3PS500000001\",\n  \"contentVersion\": \"01.000.000\",\n  \"downloadDataSize\": 256,\n"
    "  \"gameIntent\": {\n    \"permittedIntents\": [\n      {\n        \"intentType\": \"launchActivity\"\n      }\n    ]\n  },\n"
    "  \"localizedParameters\": {\n    \"defaultLanguage\": \"en-US\",\n    \"en-US\": {\n      \"titleName\": \"PS5SX3\"\n    }\n  },\n"
    "  \"masterVersion\": \"01.00\",\n  \"pubtools\": {\n    \"creationDate\": \"2026-09-29 00:00:00\",\n    \"loudnessSnd0\": \"-28.00\",\n"
    "    \"toolVersion\": \"2.00\"\n  },\n  \"requiredSystemSoftwareVersion\": \"0x0000000000000000\",\n  \"sdkVersion\": \"0x0000000000000000\",\n"
    "  \"titleId\": \"PPSA99303\",\n  \"versionFileUri\": \"\"\n}\n";

/* a title for a JSON string: quotes, backslashes and control characters escaped, at most `limit` bytes of the title (cut at a whole UTF-8
 * character), never an empty one */
static void json_title(char *dst, size_t size, const char *src, size_t limit) {
    size_t n = strlen(src);
    if (n > limit) {
        n = limit;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--; /* not inside a character */
    }
    size_t k = 0;
    for (size_t i = 0; i < n && k + 8 < size; i++) {
        const unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[k++] = '\\';
            dst[k++] = (char)c;
        } else if (c < 0x20 || c == 0x7f) {
            dst[k++] = ' ';
        } else {
            dst[k++] = (char)c;
        }
    }
    while (k > 0 && dst[k - 1] == ' ') k--;
    dst[k] = 0;
    if (!k) snprintf(dst, size, "PS3 disc");
}

/* every string value of `"key":` in `in` replaced by `val` (already escaped); NULL when out of memory */
static char *json_set_all(const char *in, const char *key, const char *val) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const size_t vl = strlen(val);
    size_t cap = strlen(in) + 1 + 8 * (vl + 8);
    char *out = (char *)malloc(cap);
    if (!out) return NULL;
    size_t o = 0;
    const char *p = in;
    for (;;) {
        const char *k = strstr(p, pat);
        const char *q = k ? k + strlen(pat) : NULL;
        while (q && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
        if (q && *q == ':') {
            q++;
            while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        } else {
            q = NULL;
        }
        if (!k || !q || *q != '"') {
            if (!k) {
                const size_t rest = strlen(p);
                if (o + rest + 1 > cap) { free(out); return NULL; }
                memcpy(out + o, p, rest + 1);
                return out;
            }
            /* the key without a string value: copied as it is */
            const size_t part = (size_t)(k - p) + strlen(pat);
            if (o + part + 1 > cap) { free(out); return NULL; }
            memcpy(out + o, p, part);
            o += part;
            p = k + strlen(pat);
            continue;
        }
        const char *vs = q + 1, *ve = vs;
        while (*ve && *ve != '"') ve += (*ve == '\\' && ve[1]) ? 2 : 1;
        if (!*ve) { free(out); return NULL; }
        const size_t head = (size_t)(vs - p);
        if (o + head + vl + 1 > cap) {
            cap = o + head + vl + strlen(ve) + 64;
            char *bigger = (char *)realloc(out, cap);
            if (!bigger) { free(out); return NULL; }
            out = bigger;
        }
        memcpy(out + o, p, head);
        o += head;
        memcpy(out + o, val, vl);
        o += vl;
        p = ve; /* the closing quote is copied with the rest */
    }
}

static char *replace_all(const char *s, const char *from, const char *to) {
    const size_t fl = strlen(from), tl = strlen(to);
    size_t count = 0;
    for (const char *p = s; (p = strstr(p, from)) != NULL; p += fl) count++;
    char *out = (char *)malloc(strlen(s) + count * (tl > fl ? tl - fl : 0) + 1);
    if (!out) return NULL;
    char *o = out;
    for (const char *p = s;;) {
        const char *q = strstr(p, from);
        if (!q) {
            strcpy(o, p);
            break;
        }
        memcpy(o, p, (size_t)(q - p));
        o += q - p;
        memcpy(o, to, tl);
        o += tl;
        p = q + fl;
    }
    return out;
}

int dt_param_json(const char *in, const char *tid, int slot, const char *title, char *out, size_t max) {
    if (!in || !dt_is_tile_id(tid)) return 0;
    char name[400], content[64], concept[16];
    json_title(name, sizeof(name), title ? title : "", 120);
    snprintf(content, sizeof(content), "UP9000-%.9s_00-PS5SX3DISCTILE%02d", tid, slot + 1);
    snprintf(concept, sizeof(concept), "%.5s", tid + 4);
    char *a = json_set_all(in, "titleName", name);
    char *b = a ? json_set_all(a, "contentId", content) : NULL;
    char *c = b ? json_set_all(b, "conceptId", concept) : NULL;
    char *d = c ? json_set_all(c, "titleId", tid) : NULL;
    char *e = d ? replace_all(d, HELPER_TITLE_ID, tid) : NULL; /* (anything else that names PS5SX3's ID) */
    const int ok = e && strlen(e) < max;
    if (ok) snprintf(out, max, "%s", e);
    free(a);
    free(b);
    free(c);
    free(d);
    free(e);
    return ok;
}

/* ------------------------------------------------------------------ */
/* Making a tile                                                       */
/* ------------------------------------------------------------------ */
/* PS5SX3's folder mirrored into the tile's: every file hard-linked (no space), a file that does not link copied; not its root (rpcs3*),
 * sce_sys, eboot.bin, sce_module (done apart), hidden names, links. Version 32: `own`: it belongs to PS5SX3 (helper_title_part, asked at the
 * top); what does not is linked or left out, never copied. Returns the files that could not be put there. */
static int mirror(const char *from, const char *to, int depth, int own, int *count) {
    DIR *d = opendir(from);
    if (!d) return 1;
    int failed = 0;
    struct stat sf, stt;
    const int apart = depth == 0 && stat(from, &sf) == 0 && stat(to, &stt) == 0 && sf.st_dev != stt.st_dev; /* another drive: nothing links */
    struct dirent *e;
    while ((e = readdir(d)) != NULL && !g_helper_stop && !g_stage_cancel) {
        const char *nm = e->d_name;
        if (nm[0] == '.') continue;
        dt_guard_yield(); /* (version 22: the slow way links ~2000 files: the guard looks meanwhile) */
        if (depth == 0 && (!strcmp(nm, "sce_sys") || !strcmp(nm, "eboot.bin") || !strcmp(nm, "sce_module") || !strncmp(nm, "rpcs3", 5) ||
                           !strcmp(nm, DT_MARKER)))
            continue;
        char a[1200], b[1200];
        if ((size_t)snprintf(a, sizeof(a), "%s/%s", from, nm) >= sizeof(a) || (size_t)snprintf(b, sizeof(b), "%s/%s", to, nm) >= sizeof(b)) continue;
        struct stat st;
        if (lstat(a, &st) != 0) continue;
        if (depth == 0) {
            own = helper_title_part(nm, S_ISDIR(st.st_mode), (long long)st.st_size);
            if (apart && !own) {
                hlog("disc tile: %s/%s is not PS5SX3's: left out of the tile", from, nm);
                continue;
            }
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth >= 4) continue;
            mkdir(b, 0777);
            chmod(b, 0777);
            failed += mirror(a, b, depth + 1, own, count);
        } else if (S_ISREG(st.st_mode)) {
            if (++*count > 50000) break;
            if (link(a, b) == 0 || !own) continue;
            if (copy_file(a, b) == 0) {
                chmod(b, 0666);
            } else {
                unlink(b);
                failed++;
            }
        }
    }
    closedir(d);
    return failed;
}

/* the disc's pictures: the copy's (decrypted) first, then the disc's mount; a file that is not a PNG this code reads is passed over */
static void art_source(const dt_disc *d, const char *name, char *out, size_t max) {
    out[0] = 0;
    char p[1200];
    if (d->games_dir[0] && d->folder[0]) {
        snprintf(p, sizeof(p), "%s/%s/PS3_GAME/%s", d->games_dir, d->folder, name);
        if (dt_png_ok(p)) {
            snprintf(out, max, "%s", p);
            return;
        }
    }
    if (d->mount[0]) {
        snprintf(p, sizeof(p), "%s/PS3_GAME/%s", d->mount, name);
        if (dt_png_ok(p)) snprintf(out, max, "%s", p);
    }
}

static int make_sce_sys(const char *sys, int slot, const dt_disc *d, char *used, size_t used_n) {
    char p[700], q[700];
    snprintf(p, sizeof(p), "%s/sce_sys/param.json", C->title_dir);
    char *pj = read_file(p, NULL, 64 << 10);
    if (!pj) hlog("disc tile: %s cannot be read: PS5SX3's param.json as built is used", p);
    char *out = (char *)malloc(80 << 10);
    int ok = out && dt_param_json(pj ? pj : k_param_fallback, k_ids[slot], slot, d->title[0] ? d->title : d->id, out, 80 << 10);
    free(pj);
    snprintf(q, sizeof(q), "%s/param.json", sys);
    ok = ok && write_file(q, out, strlen(out)) == 0;
    free(out);
    if (!ok) return 0;
    chmod(q, 0666);
    char icon_src[1200], pic_src[1200], icon[700], pic[700];
    art_source(d, "ICON0.PNG", icon_src, sizeof(icon_src));
    art_source(d, "PIC1.PNG", pic_src, sizeof(pic_src));
    snprintf(icon, sizeof(icon), "%s/icon0.png", sys);
    snprintf(pic, sizeof(pic), "%s/pic0.dds", sys);
    char what[64] = "";
    dt_guard_yield(); /* (version 22: the guard looks before and after the pictures) */
    const int made = dt_make_art(icon_src[0] ? icon_src : NULL, pic_src[0] ? pic_src : NULL, icon, pic, what, sizeof(what));
    dt_guard_yield();
    if (!(made & 1)) {
        snprintf(p, sizeof(p), "%s/sce_sys/icon0.png", C->title_dir);
        if (copy_file(p, icon) != 0) {
            hlog("disc tile: no picture for the tile (the disc's could not be read, PS5SX3's %s neither)", p);
            return 0;
        }
        snprintf(used, used_n, "PS5SX3's own icon (the disc's ICON0.PNG / PIC1.PNG %s)", d->mount[0] || d->games_dir[0] ? "did not read as PNG" : "not reachable");
    } else {
        snprintf(used, used_n, "%s from %s%s", what, icon_src[0] ? icon_src : pic_src, made & 2 ? ", pic0.dds" : "");
    }
    chmod(icon, 0666);
    if (made & 2) chmod(pic, 0666);
    return 1;
}

static int fill_folder(const char *dir, int link_mode, int *count, const char **why);
static int write_marker(const char *dir, const dt_disc *d, const char *sig, int link_mode);
static int stage_take(int slot, const dt_disc *d, int link_mode, const char *sig);

static int build_tile(int slot, const dt_disc *d) {
    const char *tid = k_ids[slot];
    const int link_mode = flag("disctile_link");
    char dir[600], sig[64] = "";
    tile_dir(slot, dir, sizeof(dir));
    if (!eboot_sig(sig, sizeof(sig))) {
        hlog("disc tile: PS5SX3's %s/eboot.bin is not there: no tile", C->title_dir);
        return 0;
    }
    /* room for the copy of eboot.bin (and some) */
    const long long eb = atoll(sig);
    const uint64_t room = plat_free_bytes(C->homebrew);
    if (!link_mode && room != UINT64_MAX && room < (uint64_t)eb + (256ull << 20)) {
        hlog("disc tile: not enough free space in %s for the copy of PS5SX3's eboot.bin (%lld MB): no tile", C->homebrew, eb >> 20);
        return 0;
    }
    rm_tree_in(dir, 0);
    if (stage_take(slot, d, link_mode, sig)) return 1;
    if (mkdir(dir, 0777) != 0) {
        hlog("disc tile: %s cannot be made (errno %d)", dir, errno);
        return 0;
    }
    chmod(dir, 0777);
    int count = 0;
    const char *why = "";
    dt_guard_yield();
    int ok = fill_folder(dir, link_mode, &count, &why);
    dt_guard_yield();
    /* sce_sys made beside and renamed in: ShadowMount+ never sees half of it (it waits for it to be still for 10 s) */
    char sys_tmp[700], sys[700], used[300] = "";
    snprintf(sys_tmp, sizeof(sys_tmp), "%s/sce_sys.new", dir);
    snprintf(sys, sizeof(sys), "%s/sce_sys", dir);
    if (ok) {
        mkdir(sys_tmp, 0777);
        chmod(sys_tmp, 0777);
        if (!make_sce_sys(sys_tmp, slot, d, used, sizeof(used))) {
            ok = 0;
            why = "sce_sys";
        }
    }
    if (ok && !write_marker(dir, d, sig, link_mode)) {
        ok = 0;
        why = DT_MARKER;
    }
    if (ok && rename(sys_tmp, sys) != 0) {
        ok = 0;
        why = "sce_sys (rename)";
    }
    if (!ok || g_helper_stop) {
        hlog("disc tile: %s for %s could not be made (%s): its folder is taken away again", tid, d->id, g_helper_stop ? "the helper leaves" : why);
        rm_tree_in(dir, 0);
        return 0;
    }
    chmod(sys, 0777);
    hlog("disc tile: %s made for \"%s\" (%s): eboot.bin %s, %d file(s) of PS5SX3 linked, art: %s", tid, d->title, d->id,
         link_mode ? "hard-linked (flag disctile_link)" : "copied (rpcs3-root.txt names the root)", count, used);
    return 1;
}

/* PS5SX3's files put into a tile's folder `dir` (made already): eboot.bin and sce_module copied (or linked), the rest hard-linked,
 * rpcs3-root.txt naming the root (copy mode). 1 when it went; `why` names what failed. */
static int fill_folder(const char *dir, int link_mode, int *count, const char **why) {
    char p[1200], q[1200];
    int ok = 1;
    snprintf(p, sizeof(p), "%s/eboot.bin", C->title_dir);
    snprintf(q, sizeof(q), "%s/eboot.bin", dir);
    if (put_exec_file(p, q, link_mode) != 0) {
        ok = 0;
        *why = "eboot.bin";
    }
    snprintf(q, sizeof(q), "%s/sce_module", dir);
    mkdir(q, 0777);
    chmod(q, 0777);
    snprintf(p, sizeof(p), "%s/sce_module", C->title_dir);
    DIR *dd = ok ? opendir(p) : NULL;
    if (dd) {
        struct dirent *e;
        while (ok && (e = readdir(dd)) != NULL) {
            if (e->d_name[0] == '.') continue;
            char a[1200], b[1200];
            snprintf(a, sizeof(a), "%s/sce_module/%s", C->title_dir, e->d_name);
            snprintf(b, sizeof(b), "%s/sce_module/%s", dir, e->d_name);
            struct stat st;
            if (lstat(a, &st) == 0 && S_ISREG(st.st_mode) && put_exec_file(a, b, link_mode) != 0) {
                ok = 0;
                *why = "sce_module";
            }
        }
        closedir(dd);
    }
    const int missed = ok ? mirror(C->title_dir, dir, 0, 1, count) : 0;
    if (missed) hlog("disc tile: %d of PS5SX3's files could not be put into the tile's folder (it runs without them)", missed);
    if (ok && !link_mode) { /* the copy is another eboot.bin than PS5SX3's: the root named */
        char line[600];
        const int n = snprintf(line, sizeof(line), "%s\n", C->root);
        snprintf(q, sizeof(q), "%s/rpcs3-root.txt", dir);
        if (write_file(q, line, (size_t)n) != 0) {
            ok = 0;
            *why = "rpcs3-root.txt";
        }
        chmod(q, 0666);
    }
    return ok && !g_helper_stop;
}

/* ps5sx3-disc-tile.txt: what the tile is for (the next helper takes it over by it) */
static int write_marker(const char *dir, const dt_disc *d, const char *sig, int link_mode) {
    char q[1200];
    {
        char mk[1400];
        const int n = snprintf(mk, sizeof(mk), "id=%s\ntitle=%s\neboot=%s\nmode=%s\nmade=%lld\nhelper=%d\n", d->id, d->title, sig, link_mode ? "link" : "copy",
                               (long long)time(NULL), HELPER_VERSION);
        snprintf(q, sizeof(q), "%s/" DT_MARKER, dir);
        for (char *c = mk; *c; c++)
            if (*c == '\r') *c = ' ';
        const int ok = write_file(q, mk, (size_t)n) == 0;
        chmod(q, 0666);
        return ok;
    }
}

/* ------------------------------------------------------------------ */
/* The staged tile (version 20)                                        */
/* ------------------------------------------------------------------ */
/* ShadowMount+ takes a title folder only once its sce_sys has been still for 10 s, and the copy of eboot.bin takes seconds more. So, while
 * no disc is in, the next tile's folder is made beforehand in <stage>/next (/data/ps5sx3-disc-tile-stage: on /data like the homebrew folder,
 * so it moves with a rename, and outside every ShadowMount+ scan path): PS5SX3's files and a sce_sys with placeholders (param.json,
 * PS5SX3's icon, a plain pic0.dds). When a disc goes in, only the CONTENTS of those three files are written (the sce_sys folder's change
 * time stays old), the marker added, and the folder renamed to /data/homebrew/PPSA9933N: ShadowMount+ takes it at its next scan, as PS5SX2's
 * staged tiles (171). <stage>/next.ok ("<eboot size> <mtime>|<copy|link>|<root>", written last) says it is whole and for what; anything
 * else, and the slow way is taken. Flag disctile_nostage: no staging. The cost: ~115 MB (the eboot.bin copy) kept on /data. */
static void stage_paths(char *dir, size_t dn, char *ok, size_t on) {
    snprintf(dir, dn, "%s/next", C->stage);
    snprintf(ok, on, "%s/next.ok", C->stage);
}

static void stage_want(char *out, size_t max, const char *sig, int link_mode) { snprintf(out, max, "%s|%s|%s", sig, link_mode ? "link" : "copy", C->root); }

static int stage_valid(const char *sig, int link_mode) {
    if (!C->stage || !C->stage[0]) return 0;
    char dir[700], okf[700], want[800], p[800];
    stage_paths(dir, sizeof(dir), okf, sizeof(okf));
    stage_want(want, sizeof(want), sig, link_mode);
    char *t = read_file(okf, NULL, 900);
    const int ok = t && !strcmp(t, want);
    free(t);
    snprintf(p, sizeof(p), "%s/sce_sys/param.json", dir);
    return ok && path_exists(p);
}

static void stage_drop(void) {
    char dir[700], okf[700];
    stage_paths(dir, sizeof(dir), okf, sizeof(okf));
    unlink(okf);
    rm_tree_in(dir, 0);
}

/* Version 21: the staging runs on a thread of its own. On a console it took 35 s (the 115 MB eboot.bin copied and read back, 2053 files
 * linked: the TB17.4 owner's log), and on the tile thread it held up everything else: a press of a tile was seen only after it, the
 * title had passed its look for the start request by then and the shelf showed for half a minute. A tile that has to be made while the
 * staging runs stops it (g_stage_cancel, looked at between the pieces of every copy and file). */
static struct {
    char sig[64];
    int link_mode;
    uint64_t t0;
} g_stage_job;

static void *stage_work(void *arg) {
    (void)arg;
    const int link_mode = g_stage_job.link_mode;
    char dir[700], okf[700], sys[800], p[900], q[900];
    stage_paths(dir, sizeof(dir), okf, sizeof(okf));
    stage_drop();
    mkdirs(C->stage);
    chmod(C->stage, 0777);
    int count = 0, ok = mkdir(dir, 0777) == 0;
    const char *why = "its folder";
    if (ok) {
        chmod(dir, 0777);
        ok = fill_folder(dir, link_mode, &count, &why);
    }
    snprintf(sys, sizeof(sys), "%s/sce_sys", dir);
    if (ok && mkdir(sys, 0777) != 0) {
        ok = 0;
        why = "sce_sys";
    }
    if (ok) {
        chmod(sys, 0777);
        static char pj_out[80 << 10];
        snprintf(p, sizeof(p), "%s/sce_sys/param.json", C->title_dir);
        char *pj = read_file(p, NULL, 64 << 10);
        ok = dt_param_json(pj ? pj : k_param_fallback, k_ids[0], 0, "PS3 disc", pj_out, sizeof(pj_out));
        free(pj);
        snprintf(q, sizeof(q), "%s/param.json", sys);
        ok = ok && write_file(q, pj_out, strlen(pj_out)) == 0;
        chmod(q, 0666);
        snprintf(p, sizeof(p), "%s/sce_sys/icon0.png", C->title_dir);
        snprintf(q, sizeof(q), "%s/icon0.png", sys);
        ok = ok && copy_file(p, q) == 0;
        chmod(q, 0666);
        snprintf(q, sizeof(q), "%s/pic0.dds", sys);
        ok = ok && !g_stage_cancel && dt_write_plain_pic(q) == 0;
        chmod(q, 0666);
        if (!ok) why = "its sce_sys placeholders";
    }
    char want[800];
    stage_want(want, sizeof(want), g_stage_job.sig, link_mode);
    if (ok && !g_stage_cancel) ok = write_file(okf, want, strlen(want)) == 0;
    if (g_stage_cancel) {
        hlog("disc tile: the staging stopped: a tile is made now (it is staged again later)");
        stage_drop();
    } else if (!ok || g_helper_stop) {
        hlog("disc tile: the next tile could not be staged in %s (%s): tried again in 5 min; a disc gets its tile the slow way", dir, why);
        stage_drop();
        g_stage_failed = 1;
    } else {
        hlog("disc tile: the next tile staged in %s (%.1f s, on its own thread, %d file(s) linked): a disc's tile comes without ShadowMount+'s 10 s wait",
             dir, (double)(now_ms() - g_stage_job.t0) / 1000.0, count);
    }
    g_stage_running = 0;
    return NULL;
}

/* the staging thread stopped (when it runs) and waited for (10 s at most) */
static void stage_stop_worker(void) {
    if (!g_stage_running) return;
    g_stage_cancel = 1;
    for (int i = 0; i < 1000 && g_stage_running; i++) {
        usleep(10 * 1000);
        if (!g_helper_stop) dt_guard_yield(); /* (version 22: up to 10 s: the guard looks meanwhile) */
    }
    g_stage_cancel = 0;
}

int disc_tile_stage_busy(void) { return g_stage_running; }

/* Started while no tile has to be made (disc_tile_poll); the work is stage_work's. */
static void stage_build(uint64_t now) {
    if (!C->stage || !C->stage[0] || g_stage_running || now < G.stage_next) return;
    if (g_stage_failed) {
        g_stage_failed = 0;
        G.stage_next = now + 300000;
        return;
    }
    if (flag("disctile_nostage")) {
        if (!G.stage_off_said) {
            G.stage_off_said = 1;
            stage_drop();
            hlog("disc tile: flag disctile_nostage: no staged tile (the tile's folder is made when the disc goes in)");
        }
        G.stage_next = now + 10000;
        return;
    }
    G.stage_off_said = 0;
    G.stage_next = now + 10000; /* (looked at every 10 s; a failure is tried again in 5 min) */
    const int link_mode = flag("disctile_link");
    char sig[64] = "";
    if (!eboot_sig(sig, sizeof(sig)) || stage_valid(sig, link_mode)) return;
    const long long eb = atoll(sig);
    const uint64_t room = plat_free_bytes(C->homebrew);
    if (!link_mode && room != UINT64_MAX && room < (uint64_t)eb + (1ull << 30)) {
        if (!G.stage_room_said) hlog("disc tile: not staged: less than 1 GB beside the copy of eboot.bin free in %s", C->homebrew);
        G.stage_room_said = 1;
        G.stage_next = now + 300000;
        return;
    }
    G.stage_room_said = 0;
    snprintf(g_stage_job.sig, sizeof(g_stage_job.sig), "%s", sig);
    g_stage_job.link_mode = link_mode;
    g_stage_job.t0 = now_ms();
    g_stage_cancel = 0;
    g_stage_running = 1;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 1u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    const int rc = pthread_create(&th, &at, stage_work, NULL);
    pthread_attr_destroy(&at);
    if (rc != 0) {
        hlog("disc tile: no thread for the staging (pthread_create %d): staged here", rc);
        stage_work(NULL);
    }
}

/* The staged folder for this disc: the three sce_sys files written over (not made: the folder's change time stays old), the marker, the
 * folder renamed into place. 0: not staged (or it failed: the slow way, which makes the folder afresh). */
static int stage_take(int slot, const dt_disc *d, int link_mode, const char *sig) {
    stage_stop_worker(); /* (a staging that runs is stopped: the slow way, now) */
    if (!stage_valid(sig, link_mode)) return 0;
    char dir[700], okf[700], sys[800], target[600], used[300] = "";
    stage_paths(dir, sizeof(dir), okf, sizeof(okf));
    snprintf(sys, sizeof(sys), "%s/sce_sys", dir);
    tile_dir(slot, target, sizeof(target));
    unlink(okf);
    const int ok = make_sce_sys(sys, slot, d, used, sizeof(used)) && write_marker(dir, d, sig, link_mode) && rename(dir, target) == 0;
    if (!ok) {
        hlog("disc tile: the staged folder could not be used (errno %d): the slow way", errno);
        stage_drop();
        rm_tree_in(target, 0);
        return 0;
    }
    G.stage_next = now_ms() + 2000; /* (the next one staged in a moment, as PS5SX2 does) */
    hlog("disc tile: %s made for \"%s\" (%s) from the staged folder: eboot.bin %s, art: %s", k_ids[slot], d->title, d->id,
         link_mode ? "hard-linked (flag disctile_link)" : "copied (rpcs3-root.txt names the root)", used);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Registration and readiness                                          */
/* ------------------------------------------------------------------ */
static void scan_tick(int s, uint64_t now) {
    dt_slot *t = &G.s[s];
    if (!t->scan_pending) return;
    /* TB18.1: while an app runs (PS5SX3 in front: ShadowMount+ answers 409 "game_active" until it closes) every 5 s as before; the app
     * closed since the last try: at once; no app: every second (ShadowMount+ releases the closed app's runtime for a few seconds). TB18
     * consoles: a disc put in while PS5SX3 was in front waited up to 5 s more after the close for the next try (1-249 tries). */
    char big[32];
    const int app = big_app(big);
    if (now < t->scan_next && !(t->scan_app && !app)) return;
    t->scan_app = app;
    char reply[512] = "";
    const int busy = smp_busy();
    const int code = busy == 1 ? 409 : smp("POST", "/api/v1/scan", "{\"reset_attempts\":true}", reply, sizeof(reply));
    t->scan_tries++;
    if (busy != 1 && code > 0 && code < 300 && !strstr(reply, "\"scan_deferred\":true")) {
        t->scan_pending = 0;
        t->scan_ms = now;
        t->ready_next = now + 500;
        hlog("disc tile: %s: ShadowMount+ took the scan (HTTP %d) after %d try(ies)", k_ids[s], code, t->scan_tries);
        return;
    }
    t->scan_next = now + (app ? (t->scan_tries < 120 ? 5000 : 30000) : t->scan_tries < 300 ? 1000 : 5000); /* (ShadowMount+ puts scans off
                                                                                                                * while a game runs: PS5SX3 too) */
    if (t->scan_tries == 1 || t->scan_tries % 10 == 0)
        hlog("disc tile: %s: the scan again later (try %d): ShadowMount+ %s, HTTP %d %.80s", k_ids[s], t->scan_tries,
             busy == 1 ? "is busy (it holds a title active, 409)" : code <= 0 ? "does not answer" : "put it off", code, code > 0 ? reply : "");
}

static void ready_tick(int s, uint64_t now) {
    dt_slot *t = &G.s[s];
    if (t->ready || t->scan_pending || now < t->ready_next) return;
    t->ready_next = now + 1000;
    const char *tid = k_ids[s];
    const int rows = db_has_title(tid);
    int info = 0;
    if (rows > 0) {
        char body[64], reply[300];
        snprintf(body, sizeof(body), "{\"title_id\":\"%s\"}", tid);
        info = smp("POST", "/api/v1/games/info", body, reply, sizeof(reply));
    }
    if (rows == 0 && !t->rescanned && now - t->scan_ms >= 12000) {
        /* ShadowMount+ takes a folder once its sce_sys has been still for 10 s: one more scan after that, in case the first came too early */
        char reply[300] = "";
        t->rescanned = 1;
        const int code = smp("POST", "/api/v1/scan", "{\"reset_attempts\":true}", reply, sizeof(reply));
        hlog("disc tile: %s is not in the home screen's list 12 s after the scan: ShadowMount+ asked to scan once more (HTTP %d)", tid, code);
    }
    const int late = now - t->scan_ms >= DT_READY_WAIT_MS;
    if ((rows > 0 && info == 200) || late) {
        t->ready = 1;
        if (late && !(rows > 0 && info == 200))
            hlog("disc tile: %s is not in the home screen's list %u s after the scan (rows %d, ShadowMount+ info HTTP %d): pressing it may fail", tid,
                 DT_READY_WAIT_MS / 1000, rows, info);
        else
            hlog("disc tile: %s is on the home screen %lld s after the disc went in: the disc service named it after %lld s, then the folder was ready "
                 "after %.1f s, ShadowMount+ took the scan after %.1f s, the row was there after %.1f s",
                 tid, t->since > 0 ? (long long)(time(NULL) - t->since) : -1LL, t->since > 0 ? (long long)(t->seen_wall - t->since) : -1LL,
                 (double)(t->made_ms - t->seen_ms) / 1000.0, (double)(t->scan_ms - t->seen_ms) / 1000.0, (double)(now - t->seen_ms) / 1000.0);
        set_tile_row_visible(tid, 1); /* (a slot used before may have been left hidden by a removal that did not finish) */
        tile_platform(tid);
        if (!flag("disctile_nohide")) hide_or_poke();
        notify_tile("PS3 disc: %s. Its tile is on the home screen.", t->title);
    }
}

/* ------------------------------------------------------------------ */
/* Removal                                                             */
/* ------------------------------------------------------------------ */
static void start_remove(int s, const char *why, uint64_t now) {
    dt_slot *t = &G.s[s];
    if (t->removing) return;
    t->removing = 1;
    t->used = 0;
    t->ready = 0;
    t->scan_pending = 0;
    t->rm_next = now;
    t->rm_tries = 0;
    t->out_ms = now;
    t->waiting_app = 0;
    t->row_hidden = 0;
    snprintf(t->why, sizeof(t->why), "%s", why);
    hlog("disc tile: %s (%s, %s) goes: %s", k_ids[s], t->id[0] ? t->id : "?", t->title[0] ? t->title : "?", why);
}

/* 200 (asked for), 404 (not installed) and the other answers that will not change are final; 409, no answer and 5xx are asked again */
static int remove_final(int code) { return code > 0 && code != 409 && code < 500; }

static void remove_tick(int s, uint64_t now, const char *big) {
    dt_slot *t = &G.s[s];
    if (!t->removing) return;
    const char *tid = k_ids[s];
    if (!t->row_hidden) t->row_hidden = set_tile_row_visible(tid, 0) > 0 || db_has_title(tid) >= 0; /* (done, or nothing to hide; a busy database: again) */
    if (strncmp(big, tid, 9) == 0) { /* its own PS5SX3 runs: its files stay */
        if (!t->waiting_app) hlog("disc tile: %s: its PS5SX3 runs: the tile is hidden and goes when that PS5SX3 is closed", tid);
        t->waiting_app = 1;
        t->app_gone_ms = 0;
        return;
    }
    /* Its app sandbox (<sandbox>/<ID>_NNN) still there: the shell is closing it, or the system did not say it runs. Waited for, but not
     * for ever once it is not the running big app: a sandbox can stay behind (PS5SX2's testers: its helper's /data mount kept them). */
    if (sandbox_present(tid)) {
        if (!t->app_gone_ms) t->app_gone_ms = now ? now : 1;
        if (now - t->app_gone_ms < 60000) {
            if (t->waiting_app != 2) hlog("disc tile: %s: its app sandbox is still there: the removal waits for it (60 s at most)", tid);
            t->waiting_app = 2;
            return;
        }
        if (t->waiting_app != 3) hlog("disc tile: %s: its app sandbox is still there 60 s later: taken as left behind, the tile goes", tid);
        t->waiting_app = 3;
    }
    if (now < t->rm_next) return;
    rm_tile_folder(s); /* before the uninstall: no scan takes it up again meanwhile */
    char body[64], reply[512] = "";
    snprintf(body, sizeof(body), "{\"title_id\":\"%s\"}", tid);
    const int code = smp("POST", "/api/v1/games/uninstall", body, reply, sizeof(reply));
    t->rm_tries++;
    if (remove_final(code) || (code >= 500 && t->rm_tries >= 40)) {
        t->removing = 0;
        t->id[0] = 0;
        dt_gone *g = &G.g[s];
        memset(g, 0, sizeof(*g));
        g->active = 1;
        g->accepted = 1;
        g->out_ms = t->out_ms;
        g->acc_ms = now;
        hlog("disc tile: %s removed (%s): uninstall HTTP %d %.120s, %.1f s after it was to go, %d pass(es)", tid, t->why, code, reply,
             (double)(now - t->out_ms) / 1000.0, t->rm_tries);
        return;
    }
    const uint64_t wait = t->rm_tries < 20 ? 500 : t->rm_tries < 40 ? 2000 : t->rm_tries < 70 ? 5000 : 20000;
    t->rm_next = now + wait;
    if (t->rm_tries <= 2 || t->rm_tries % 25 == 0)
        hlog("disc tile: %s: uninstall HTTP %d %.120s (try %d; asked again in %.1f s)", tid, code, code > 0 ? reply : "", t->rm_tries, (double)wait / 1000.0);
}

/* After the uninstall: the rows the shell leaves are deleted (1.5 s, 10 s, 30 s after it, once the folder and /user/app/<ID> are gone or 8 s
 * have passed); the log says when the list lost the title. */
static void gone_tick(int s, uint64_t now) {
    dt_gone *g = &G.g[s];
    if (!g->active) return;
    if (G.s[s].used || G.s[s].removing) {
        g->active = 0;
        return;
    }
    if (now - g->last_look < 500) return;
    g->last_look = now;
    const char *tid = k_ids[s];
    int rows = db_has_title(tid);
    if (rows < 0) return;
    if (rows > 0) {
        const uint64_t age = now - g->acc_ms;
        const int due = (g->purges == 0 && age >= 1500) || (g->purges == 1 && age >= 10000) || (g->purges == 2 && age >= 30000);
        char dir[600];
        tile_dir(s, dir, sizeof(dir));
        if (due && !path_exists(dir) && (!user_app_there(s) || age >= 8000)) {
            g->purges++;
            const int del = purge_title_rows(tid);
            if (del > 0) g->rows_deleted += del;
            rows = db_has_title(tid);
            if (rows < 0) return;
        }
    }
    if (rows == 0) {
        hlog("disc tile: %s: gone from the home screen's list %.1f s after it was to go (%d leftover row(s) deleted)", tid, (double)(now - g->out_ms) / 1000.0,
             g->rows_deleted);
        g->active = 0;
        return;
    }
    set_tile_row_visible(tid, 0);
    if (now - g->acc_ms > 90000) {
        hlog("disc tile: %s: STILL in the home screen's list %.0f s after the uninstall (rows %d, purged %d time(s))", tid, (double)(now - g->acc_ms) / 1000.0, rows,
             g->purges);
        g->active = 0;
    }
}

/* ------------------------------------------------------------------ */
/* The tile pressed                                                    */
/* ------------------------------------------------------------------ */
static void request_launch(const dt_disc *d) {
    if (path_exists(C->request_file)) {
        hlog("disc tile: a start request is there already (%s): left as it is", C->request_file);
        return;
    }
    char text[1600];
    const int n = snprintf(text, sizeof(text), "%s\n%s\n%s\n%s/\n", d->launch, d->id, d->title, d->games_dir);
    if (n <= 0 || (size_t)n >= sizeof(text) || write_file_atomic(C->request_file, text, (size_t)n) != 0) {
        hlog("disc tile: cannot write %s (errno %d)", C->request_file, errno);
        return;
    }
    snprintf(G.req_id, sizeof(G.req_id), "%s", d->id);
    G.req_ms = now_ms();
    hlog("disc tile: start request for the tile's PS5SX3: %s (%s)", d->launch, d->id);
}

static void tile_started(const char *big, const dt_disc *d) {
    int s = -1;
    for (int i = 0; i < DT_NSLOTS; i++)
        if (strncmp(big, k_ids[i], 9) == 0) s = i;
    if (s < 0) return;
    const dt_slot *t = &G.s[s];
    if (!t->used || strcmp(t->id, d->id) != 0) {
        hlog("disc tile: %s's PS5SX3 started, but its disc (%s) is not the one in the drive (%s): it opens on its shelf", k_ids[s], t->id[0] ? t->id : "none",
             d->id[0] ? d->id : "none");
        return;
    }
    /* Version 21: the same tile's PS5SX3 coming back within DT_RELAUNCH_MS of its last one closing is not a press for the game (the
     * TB17.4 owner: leaving the game, the tile's PS5SX3 came straight back - pid 110 ended 19:05:30, pid 111 started 19:05:39, the helper
     * took that start for a press and the game started again): it opens on its shelf. A press later than that starts the game again. */
    const uint64_t now = now_ms();
    if (G.left_ms[s] && now - G.left_ms[s] < DT_RELAUNCH_MS) {
        hlog("disc tile: %s's PS5SX3 came back %.1f s after it closed: taken as the way back from the game, not a press: it opens on its shelf", k_ids[s],
             (double)(now - G.left_ms[s]) / 1000.0);
        G.left_ms[s] = 0;
        return;
    }
    /* The owner's rule (helper 19, TB17.3): the tile plays the disc from the drive unless it is copied, as long as its key is there (or
     * it needs none). press_tick decides, now and at each look until the game can start (or DT_PRESS_MS). */
    memset(&G.press, 0, sizeof(G.press));
    G.press.active = 1;
    G.press.slot = s;
    snprintf(G.press.id, sizeof(G.press.id), "%s", d->id);
    G.press.until = now_ms() + DT_PRESS_MS;
    hlog("disc tile: %s pressed (%s, the disc %s)", k_ids[s], d->id, disc_state_name((disc_state_kind)d->state));
}

/* the person's choice for the disc, made as the shelf's disc item makes it: for this time it is in (TB18.1: logs/disc-choice.txt with the
 * time it went in, disc_state.h; config/disc-play.txt, which kept a choice for every time a disc went in, is not written any more): the disc
 * service then plays it from the drive (@disc) */
static int choose_play(const dt_disc *d) {
    char dir[700], path[800];
    snprintf(dir, sizeof(dir), "%s/logs", C->root);
    snprintf(path, sizeof(path), "%s/disc-choice.txt", dir);
    mkdirs(dir);
    /* (its at: the time in ms, past the last one this helper made: each choice made is a new one for the disc service) */
    static uint64_t last_at;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    uint64_t at = (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
    if (at <= last_at) at = last_at + 1;
    last_at = at;
    const int ok = disc_choice_write(path, d->id, d->since, DISC_CHOICE_PLAY, at) == 0;
    if (ok) hlog("disc tile: %s: \"play from the drive\" chosen for this time it is in (%s), as the shelf's disc item chooses it", d->id, path);
    else hlog("disc tile: %s cannot be written (errno %d)", path, errno);
    return ok;
}

/* A press, followed until the game can start:
 *   a finished copy (ready, its folder or image)       -> that copy starts;
 *   ready from the drive (@disc)                       -> the disc starts;
 *   no finished copy, the key there or none needed     -> "play from the drive" chosen for this time it is in (TB18.1: also over
 *     (choose: the question; error: a copy that stopped)  a copy that stopped), then the disc starts once it is @disc;
 *   a copy running (copying, decrypting)               -> not stopped: PS5SX3 opens on its shelf with its progress;
 *   the key missing (needs_key)                        -> PS5SX3 opens on its shelf, which says so. */
static void press_tick(const dt_disc *d, uint64_t now, const char *big) {
    if (!G.press.active) return;
    const char *tid = k_ids[G.press.slot];
    if (strncmp(big, tid, 9) != 0) {
        hlog("disc tile: %s's press: its PS5SX3 is not the running app any more: nothing started", tid);
        G.press.active = 0;
        return;
    }
    if (strcmp(d->id, G.press.id) != 0) {
        hlog("disc tile: %s's press: its disc is not in the drive any more: nothing started", tid);
        G.press.active = 0;
        return;
    }
    switch (d->state) {
    case DS_READY:
        if (!d->launch[0]) break;
        if (G.press.chose && strcmp(d->launch, "@disc") != 0) break; /* (the copy's launch from before the choice was taken up) */
        hlog("disc tile: %s's press: %s ready (%s), %.1f s after the press: the game starts", tid, strcmp(d->launch, "@disc") ? "its copy is" : "the disc is played from the drive,",
             d->launch, (double)(now + DT_PRESS_MS - G.press.until) / 1000.0);
        request_launch(d);
        G.started_game[G.press.slot] = 1;
        G.press.active = 0;
        return;
    case DS_COPYING:
    case DS_DECRYPTING:
        hlog("disc tile: %s's press: a copy of %s is running (%s, %d%%): it is not stopped; PS5SX3 opens on its shelf with its progress", tid, d->id,
             disc_state_name((disc_state_kind)d->state), d->percent);
        G.press.active = 0;
        return;
    case DS_NEEDS_KEY:
        hlog("disc tile: %s's press: %s is encrypted and its key is not in the games folder: PS5SX3 opens on its shelf, which says so", tid, d->id);
        G.press.active = 0;
        return;
    case DS_CHOOSE:
    case DS_ERROR:
        if (G.press.chose) {
            if (d->state == DS_ERROR && G.press.chose_at && now - G.press.chose_at > 6000) {
                hlog("disc tile: %s's press: %s cannot be played from the drive (%s%s%s): PS5SX3 opens on its shelf", tid, d->id, d->error, d->detail[0] ? ": " : "",
                     d->detail);
                G.press.active = 0;
                return;
            }
            break;
        }
        if (d->state == DS_ERROR && !strcmp(d->error, "key_wrong")) {
            hlog("disc tile: %s's press: the key in the games folder does not fit %s: PS5SX3 opens on its shelf, which says so", tid, d->id);
            G.press.active = 0;
            return;
        }
        hlog("disc tile: %s's press: no finished copy of %s, %s: it is played from the drive", tid, d->id,
             d->state == DS_CHOOSE ? "the disc waits for the question (its key checked, or none needed)" : "a copy that stopped");
        if (!choose_play(d)) {
            G.press.active = 0;
            return;
        }
        G.press.chose = 1;
        G.press.chose_at = now ? now : 1;
        break;
    default: /* (detected: still being looked at) */
        break;
    }
    if (now >= G.press.until) {
        hlog("disc tile: %s's press: the disc was not ready to start within %u s (it is %s): PS5SX3 opens on its shelf", tid, DT_PRESS_MS / 1000,
             disc_state_name((disc_state_kind)d->state));
        G.press.active = 0;
    }
}

/* the start request a press wrote, when its disc went out before PS5SX3 took it */
static void drop_request(void) {
    if (!G.req_id[0]) return;
    char *t = read_file(C->request_file, NULL, 2048);
    if (t) {
        const char *l2 = strchr(t, '\n');
        if (l2 && strncmp(l2 + 1, G.req_id, strlen(G.req_id)) == 0 && (l2[1 + strlen(G.req_id)] == '\n' || l2[1 + strlen(G.req_id)] == '\r')) {
            unlink(C->request_file);
            hlog("disc tile: the start request of the tile's press was not taken before the disc went out: removed");
        }
        free(t);
    }
    G.req_id[0] = 0;
}

/* ------------------------------------------------------------------ */
/* The start: tiles an earlier helper left                             */
/* ------------------------------------------------------------------ */
static void startup(uint64_t now) {
    G.init = 1;
    G.start_ms = now;
    mkdirs(C->work);
    ring_load();
    char sig[64] = "";
    eboot_sig(sig, sizeof(sig));
    for (int s = 0; s < DT_NSLOTS; s++) {
        char dir[600], mk[700];
        tile_dir(s, dir, sizeof(dir));
        if (!path_exists(dir)) {
            if (user_app_there(s)) { /* installed, its folder gone: an earlier helper's removal that did not finish */
                G.s[s].used = 1;
                start_remove(s, "still installed without its folder (an earlier helper's removal)", now);
            }
            continue;
        }
        snprintf(mk, sizeof(mk), "%s/" DT_MARKER, dir);
        char *m = read_file(mk, NULL, 4096);
        const int had_marker = m != NULL;
        char id[32] = "", title[256] = "", eboot[64] = "", sys[700];
        snprintf(sys, sizeof(sys), "%s/sce_sys/param.json", dir);
        for (char *line = m, *next = NULL; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            if (!strncmp(line, "id=", 3)) snprintf(id, sizeof(id), "%s", line + 3);
            else if (!strncmp(line, "title=", 6)) snprintf(title, sizeof(title), "%s", line + 6);
            else if (!strncmp(line, "eboot=", 6)) snprintf(eboot, sizeof(eboot), "%s", line + 6);
        }
        free(m);
        dt_slot *t = &G.s[s];
        snprintf(t->id, sizeof(t->id), "%s", id);
        snprintf(t->title, sizeof(t->title), "%s", title);
        if (valid_title_id(id) && path_exists(sys) && sig[0] && !strcmp(eboot, sig)) {
            t->used = 1;
            t->adopted = 1;
            t->made_ms = now;
            t->seen_ms = now;
            t->seen_wall = (int64_t)time(NULL);
            t->scan_pending = 1; /* (asked once more: an earlier helper may not have had its scan taken) */
            t->scan_next = now;
            hlog("disc tile: %s of an earlier helper taken over (%s, %s)", k_ids[s], id, title);
        } else {
            t->used = 1; /* so that start_remove does its work */
            start_remove(s, !had_marker ? "a folder of ours without its marker (a tile not finished)"
                                         : !strcmp(eboot, sig) ? "left by an earlier helper, not whole" : "made from another PS5SX3 eboot.bin", now);
        }
    }
    purge_free_slots("the helper starts");
}

/* ------------------------------------------------------------------ */
/* The look                                                            */
/* ------------------------------------------------------------------ */
void disc_tile_poll(const dt_config *c, const dt_disc *d) {
    C = c;
    const uint64_t now = now_ms();
    if (!G.init) startup(now);
    const int off = flag("nodisctile");
    const int nohide = flag("disctile_nohide");
    if (GD.f_off != off || GD.f_nohide != nohide) gd_dirty(DT_WAKE_TIMER, now); /* (the guard looks again at once) */
    GD.f_off = off; /* (version 22: the guard's copy of these two flags, read here every 250 ms on the same thread) */
    GD.f_nohide = nohide;
    if (!c->disc_now) {
        GD.disc = *d;
        GD.have_disc = 1;
    }
    const char *want = !off && d->state != DS_NONE && valid_title_id(d->id) ? d->id : NULL;
    if (want) G.none_since = 0;
    else if (!G.none_since) G.none_since = now ? now : 1;
    const int out_long = !want && now - G.none_since >= DT_OUT_MS;
    const int grace = now - G.start_ms < DT_GRACE_MS;
    char big[32];
    if (!big_app(big)) big[0] = 0;

    if (off && !G.off_said) hlog("disc tile: flag nodisctile: no tile; a tile there goes");
    G.off_said = off;

    /* the tiles that are not wanted go */
    for (int s = 0; s < DT_NSLOTS; s++) {
        dt_slot *t = &G.s[s];
        if (!t->used || t->removing) continue;
        if (want && !strcmp(t->id, want)) continue;
        if (!want && !off && (!out_long || (t->adopted && grace))) continue;
        start_remove(s, off ? "flag nodisctile" : want ? "another disc is in" : "the disc is out", now);
    }
    for (int s = 0; s < DT_NSLOTS; s++) remove_tick(s, now, big);
    for (int s = 0; s < DT_NSLOTS; s++) gone_tick(s, now);
    platform_tick(now, big); /* (TB17.6: PS5SX3's own label; the PS3 label's triggers taken out when nothing of ours is left) */
    if (!want && out_long) drop_request();
    if (G.req_id[0] && now - G.req_ms >= DT_REQ_TTL_MS) { /* (version 21: never left for a later start of the shelf to take) */
        hlog("disc tile: the start request of the press (%s) was not taken by PS5SX3 within %u s: removed", G.req_id, DT_REQ_TTL_MS / 1000);
        drop_request();
    }
    if (want && strcmp(G.want_id, want) != 0) { /* (for the log's times: when the disc service named this disc) */
        snprintf(G.want_id, sizeof(G.want_id), "%s", want);
        G.want_ms = now;
        G.want_wall = (int64_t)time(NULL);
    }
    if (!want) G.want_id[0] = 0;
    int have_tile = 0;

    /* the wanted one */
    if (want) {
        int have = -1;
        for (int s = 0; s < DT_NSLOTS; s++)
            if (G.s[s].used && !G.s[s].removing && !strcmp(G.s[s].id, want)) have = s;
        if (have < 0 && !(strcmp(G.build_fail_id, want) == 0 && now < G.build_retry)) {
            if (!nohide) hide_or_poke(); /* from the moment the disc is known (PS5SX2's testers saw both tiles side by side otherwise) */
            purge_free_slots("a PS3 disc is in");
            int slot = -1;
            for (int pass = 0; pass < 2 && slot < 0; pass++)
                for (int k = 0; k < DT_NSLOTS && slot < 0; k++) {
                    const int s = (G.next + k) % DT_NSLOTS;
                    if (slot_free(s) && (pass == 1 || slot_clean(s))) slot = s;
                }
            if (slot < 0) {
                hlog("disc tile: no free tile ID for %s (all four still being removed)", want);
                snprintf(G.build_fail_id, sizeof(G.build_fail_id), "%s", want);
                G.build_retry = now + 5000;
            } else {
                smp_quiet_ensure();
                const uint64_t t0 = now_ms();
                if (build_tile(slot, d)) {
                    dt_slot *t = &G.s[slot];
                    memset(t, 0, sizeof(*t));
                    t->used = 1;
                    snprintf(t->id, sizeof(t->id), "%s", want);
                    snprintf(t->title, sizeof(t->title), "%s", d->title);
                    t->made_ms = now_ms();
                    t->seen_ms = G.want_ms;
                    t->seen_wall = G.want_wall;
                    t->since = d->since;
                    t->scan_pending = 1;
                    t->scan_next = t->made_ms;
                    G.next = (slot + 1) % DT_NSLOTS;
                    ring_save();
                    whitelist_add(k_ids[slot]);
                    tile_platform(k_ids[slot]); /* (TB17.6: the label's triggers there before the shell writes the tile's rows) */
                    G.build_fail_id[0] = 0;
                    hlog("disc tile: %s made in %.1f s (%.1f s after the disc service named the disc)", k_ids[slot], (double)(t->made_ms - t0) / 1000.0,
                         (double)(t->made_ms - t->seen_ms) / 1000.0);
                    have = slot;
                } else {
                    snprintf(G.build_fail_id, sizeof(G.build_fail_id), "%s", want);
                    G.build_retry = now_ms() + 60000;
                }
            }
        }
        if (have >= 0) {
            have_tile = 1;
            snprintf(G.s[have].title, sizeof(G.s[have].title), "%s", d->title[0] ? d->title : G.s[have].title);
            if (G.s[have].ready && now >= G.platform_next) { /* (version 21: the PS3 label kept; TB17.6: every look for 10 s after its PS5SX3 closed) */
                tile_platform(k_ids[have]);
                G.platform_next = now + (now < P.fast_until ? 0 : 3000);
            }
            scan_tick(have, now_ms());
            ready_tick(have, now_ms());
        }
    }

    /* version 20: the next tile made beforehand, as PS5SX2 stages its tiles from its start: whenever no tile has to be made now and nothing
     * is being removed (3 s after the helper started: the disc service's first look comes first) */
    if ((want ? have_tile : out_long) && now - G.start_ms >= 3000) {
        int busy = 0;
        for (int s = 0; s < DT_NSLOTS; s++) busy |= G.s[s].removing;
        if (!busy) stage_build(now_ms());
    }

    /* the system's disc tile: hidden while our disc is in, looked at every second; put back when switched off with a disc in */
    /* Version 21 (PS5SX2's timing): from the moment the disc service sees a PS3 disc (its profile, before the 3 s it lets the disc settle and
     * before PARAM.SFO names it), looked at every 250 ms (a read-only look: no write lock while there is nothing to hide) until it is
     * named, then every second. */
    /* Version 22: the guard does this (disc_tile.h); these looks only with flag disctile_noguard. */
    const int early = !off && d->ps3_seen_ms != 0;
    if (!gd_acting() && (want || early) && !nohide && now >= G.next_hide) {
        const int hid = hide_system_tile();
        if (hid && early && G.hide_seen_logged != d->ps3_seen_ms) {
            G.hide_seen_logged = d->ps3_seen_ms;
            const uint64_t t = now_ms();
            hlog("disc tile: the system's disc tile hidden %llu ms after the PS3 disc was seen%s", (unsigned long long)(t > d->ps3_seen_ms ? t - d->ps3_seen_ms : 0),
                 want ? "" : " (before the disc service named it)");
        }
        G.next_hide = now + (want && G.hide_seen_logged ? 1000 : 250);
    }
    /* (also when an earlier helper hid it: once each time a flag appears while a PS3 disc is in) */
    if ((off || nohide) && d->state != DS_NONE && !G.shown_for_flag) {
        show_system_tile(1);
        G.shown_for_flag = 1;
        G.hid_system = 0;
    }
    if (!off && !nohide) G.shown_for_flag = 0;
    if (nohide && !G.nohide_said) hlog("disc tile: flag disctile_nohide: the system's disc tile is left alone");
    G.nohide_said = nohide;

    /* a tile's PS5SX3 came up: the disc's game is started when it is ready */
    /* (not at the first look: a helper started while a tile's PS5SX3 has run for a while must not start a game in it) */
    if (G.big_seen && strcmp(big, G.big_last) != 0) {
        for (int s = 0; s < DT_NSLOTS; s++) /* (a tile's PS5SX3 that a press started a game in closed: when) */
            if (!strncmp(G.big_last, k_ids[s], 9)) {
                G.left_ms[s] = G.started_game[s] ? (now ? now : 1) : 0;
                G.started_game[s] = 0;
                platform_closed(k_ids[s], now); /* (TB17.6) */
            }
        if (dt_is_tile_id(big)) tile_started(big, d);
        for (int s = 0; s < DT_NSLOTS; s++) /* (another app, or none: a scan ShadowMount+ put off is asked again now) */
            if (G.s[s].used && G.s[s].scan_pending) G.s[s].scan_next = now;
    }
    press_tick(d, now_ms(), big);
    snprintf(G.big_last, sizeof(G.big_last), "%s", big);
    G.big_seen = 1;
}

void disc_tile_end(const dt_config *c) {
    C = c;
    stage_stop_worker();
    for (int s = 0; s < DT_NSLOTS; s++) {
        if (G.s[s].used) hlog("disc tile: the helper leaves; %s (%s) stays for the next helper", k_ids[s], G.s[s].id);
        else if (G.s[s].removing) hlog("disc tile: the helper leaves; %s was being removed: the next helper finishes it", k_ids[s]);
    }
    disc_tile_guard_end(); /* (version 22: its connection closed, then its watch stopped; the rows left as they are) */
}

/* Version 22: the tile thread's turn (disc_tile.h) */
unsigned disc_tile_turn(const dt_config *c, dt_turn *t, unsigned why, uint64_t wake_ms) {
    C = c;
    if (!t->started) {
        t->started = 1;
        disc_tile_guard_start(c);
    }
    const uint64_t now = now_ms();
    if (wake_ms && now - wake_ms > 20 && now - t->late_said >= 10000) {
        t->late_said = now ? now : 1;
        hlog("disc tile: the tile thread's turn began %llu ms after its wake (said once in 10 s)", (unsigned long long)(now - wake_ms));
    }
    disc_tile_guard_tick(c, why, wake_ms);
    const uint64_t t1 = now_ms();
    if (t1 >= t->next_slow || ((why & DT_WAKE_PIPE) && t1 - t->last_slow >= 50)) {
        if (c->disc_now) c->disc_now(&t->d);
        disc_tile_poll(c, &t->d);
        t->last_slow = now_ms();
        t->next_slow = t->last_slow + 250;
        disc_tile_guard_tick(c, 0, t->last_slow);
    }
    uint64_t due = t->next_slow;
    const uint64_t g = disc_tile_guard_due();
    if (g < due) due = g;
    const uint64_t t2 = now_ms();
    return due <= t2 ? 0 : (unsigned)(due - t2 < 250 ? due - t2 : 250);
}

/* ------------------------------------------------------------------ */
/* Version 23: what the game tiles (game_tile.c) borrow (tile_share.h) */
/* ------------------------------------------------------------------ */
/* Small wrappers only: nothing above changes. The ones that use C set it to `c` and are called from the tile thread alone, with the cfg
 * disc_tile_poll gets; the worker-safe ones touch neither C nor G. Version 22 + 23: a use of open_db's connection ends with db_release
 * (on the tile thread it is the guard's one connection: never closed here). */
#include "tile_share.h"

int dts_rows(const dt_config *c, const char *tid) {
    C = c;
    return db_has_title(tid);
}

int dts_visible(const dt_config *c, const char *tid, int vis) {
    C = c;
    return set_tile_row_visible(tid, vis);
}

/* A concept row of the tile's concepts that names another title (a real game's concept number "993nn") keeps the purge from running:
 * purge_title_rows deletes concept rows and their metadata by localConceptId. A read-only look; -2 when skipped. */
int dts_purge_checked(const dt_config *c, const char *tid) {
    C = c;
    if (!dt_is_tile_id(tid)) return 0;
    sqlite3 *db = open_db(0);
    if (!db) return -1;
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    if (nt < 0) {
        db_release(db);
        return -1;
    }
    char cids[400] = "";
    size_t cl = 0;
    for (int i = 0; i < nt; i++) {
        if (!table_has_column(db, tabs[i], "localConceptId")) continue;
        char sql[300];
        snprintf(sql, sizeof(sql), "SELECT localConceptId FROM %s WHERE titleId='%.9s'", tabs[i], tid);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) continue;
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *cid = (const char *)sqlite3_column_text(st, 0);
            char quoted[100];
            if (!cid || !safe_db_word(cid) || strlen(cid) > 90) continue;
            snprintf(quoted, sizeof(quoted), "'%s'", cid);
            if (!strstr(cids, quoted) && cl + strlen(quoted) + 2 < sizeof(cids)) cl += (size_t)snprintf(cids + cl, sizeof(cids) - cl, "%s%s", cl ? "," : "", quoted);
        }
        sqlite3_finalize(st);
    }
    char other[32] = "";
    for (int i = 0; cids[0] && !other[0] && i < nt; i++) {
        char ct[80], sql[600];
        if (!concept_table_for(db, tabs[i], ct, sizeof(ct)) || !table_has_column(db, ct, "primaryTitleId")) continue;
        snprintf(sql, sizeof(sql), "SELECT primaryTitleId FROM %s WHERE localConceptId IN (%s)", ct, cids);
        sqlite3_stmt *st = NULL;
        if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) continue;
        while (!other[0] && sqlite3_step(st) == SQLITE_ROW) {
            const char *p = (const char *)sqlite3_column_text(st, 0);
            if (p && p[0] && !dt_is_tile_id(p)) snprintf(other, sizeof(other), "%.20s", p);
        }
        sqlite3_finalize(st);
    }
    db_release(db);
    if (other[0]) {
        hlog("disc tile: %s's leftover rows not deleted: its concept (%s) is also %s's", tid, cids, other);
        return -2;
    }
    return purge_title_rows(tid);
}

int dts_label_ps3(const dt_config *c, const char *const *tids, int n) {
    C = c;
    char list[16 * 64] = "";
    size_t k = 0;
    for (int i = 0; i < n && k + 16 < sizeof(list); i++)
        if (dt_is_tile_id(tids[i])) k += (size_t)snprintf(list + k, sizeof(list) - k, "%s'%.9s'", k ? "," : "", tids[i]);
    if (!k) return 0;
    sqlite3 *db = open_db(1);
    if (!db) return -1;
    char tabs[DT_MAX_TABLES][64];
    const int nt = icon_tables(db, tabs, DT_MAX_TABLES);
    int need = 0, changed = 0, has[DT_MAX_TABLES];
    for (int i = 0; i < nt; i++) {
        has[i] = table_has_column(db, tabs[i], "platform");
        if (!has[i]) continue;
        char sql[1300];
        snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM %s WHERE titleId IN (%s) AND (platform IS NULL OR platform<>2)", tabs[i], list);
        if (db_int(db, sql, 0) > 0) need = 1;
    }
    if (need) {
        backup_once(db);
        if (exec(db, "BEGIN IMMEDIATE")) {
            for (int i = 0; i < nt; i++) {
                if (!has[i]) continue;
                char sql[1300];
                snprintf(sql, sizeof(sql), "UPDATE %s SET platform=2 WHERE titleId IN (%s) AND (platform IS NULL OR platform<>2)", tabs[i], list);
                if (exec(db, sql)) changed += sqlite3_changes(db);
            }
            if (changed) nudge(db);
            if (!exec(db, "COMMIT")) {
                exec(db, "ROLLBACK");
                changed = -1;
            }
        } else {
            changed = -1;
        }
    }
    db_release(db);
    if (changed > 0) hlog("game tile: labelled PS3 on the home screen: platform -> 2 (%d row(s) of %s)", changed, list);
    return changed;
}

int dts_param_json(const char *in, const char *tid, int ring, const char *title, char *out, size_t max) {
    if (!dt_param_json(in, tid, ring, title, out, max)) return 0;
    char *r = replace_all(out, "PS5SX3DISCTILE", "PS5SX3GAMETILE");
    const int ok = r && strlen(r) < max;
    if (ok) snprintf(out, max, "%s", r);
    free(r);
    return ok;
}

const char *dts_param_fallback(void) { return k_param_fallback; }

int dts_put_exec(const char *from, const char *to) { return put_exec_file(from, to, 0); }

void dts_rm_tree(const dt_config *c, const char *dir) {
    const size_t hl = strlen(c->homebrew);
    if (strncmp(dir, c->homebrew, hl) != 0 || dir[hl] != '/' || strlen(dir + hl + 1) != 9 || !gt_is_tile_id(dir + hl + 1)) {
        hlog("disc tile: %s is not a game tile's folder: not removed", dir);
        return;
    }
    rm_tree_in(dir, 0);
}

int dts_sandbox(const dt_config *c, const char *tid) {
    C = c;
    return sandbox_present(tid);
}

void dts_whitelist_add(const dt_config *c, const char *tid) {
    C = c;
    whitelist_add(tid);
}

void dts_smp_quiet(const dt_config *c) {
    C = c;
    smp_quiet_ensure();
}

int dts_smp(const dt_config *c, const char *method, const char *route, const char *body, char *reply, size_t n) {
    return c->smp ? c->smp(method, route, body, reply, n) : smp_http(method, route, body, reply, n);
}

int dts_eboot_sig(const dt_config *c, char *out, size_t max) {
    C = c;
    return eboot_sig(out, max);
}

int disc_tile_busy(void) {
    int b = 0;
    if (G.press.active || G.req_id[0]) b |= 1;
    if (G.want_id[0]) {
        int have = 0;
        for (int s = 0; s < DT_NSLOTS; s++) have |= G.s[s].used && !G.s[s].removing && !strcmp(G.s[s].id, G.want_id);
        if (!have) b |= 1;
    }
    for (int s = 0; s < DT_NSLOTS; s++)
        if (G.s[s].removing || G.g[s].active || (G.s[s].used && !G.s[s].ready)) b |= 2;
    if (g_stage_running) b |= 4;
    return b;
}

int dts_stage_cancelled(void) { return g_stage_cancel; }
