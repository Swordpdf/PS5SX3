/* PS5SX3 Helper: the write service (see write_service.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "write_service.h"
#include "helper.h"
#include "helper_platform.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/vfs.h> /* (the host tests: Linux's statfs names no type) */
#else
#include <sys/mount.h> /* statfs() and its f_fstypename */
#endif

#include "sys_calls.h"

_Static_assert(sizeof(ws_request) == 24, "ws_request is 24 bytes");
_Static_assert(sizeof(ws_reply) == 24, "ws_reply is 24 bytes");

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static volatile int g_port;
static volatile int g_conns;
static pthread_mutex_t g_conn_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_conn_serial;
static char g_root[600]; /* ws_config's root */
static char g_data_dir[600] = "/data"; /* TB14: ws_config's data_dir and mnt_dir */
static char g_mnt_dir[600] = "/mnt";

int write_service_port(void) { return g_port; }
int write_service_connections(void) { return g_conns; }

/* ------------------------------------------------------------------ */
/* Paths under the root                                                */
/* ------------------------------------------------------------------ */
/* 0 when `p` (n bytes, not NUL-terminated) is a path this service takes (write_service.h), EPERM otherwise. */
static int check_path(const char *p, size_t n) {
    if (n == 0 || n > WS_MAX_PATH || memchr(p, 0, n) || p[0] == '/' || p[n - 1] == '/') return EPERM;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || p[i] == '/') {
            const size_t len = i - start;
            if (len == 0) return EPERM;
            if (len == 1 && p[start] == '.') return EPERM;
            if (len == 2 && p[start] == '.' && p[start + 1] == '.') return EPERM;
            start = i + 1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* TB14: the game data folder on a drive (WS_ROOTS, WS_FSINFO)         */
/* ------------------------------------------------------------------ */
/* 1 when `path` starts with `dir` and goes on with a '/' (or ends there when `whole` is allowed). */
static int under(const char *path, const char *dir, int whole) {
    const size_t n = strlen(dir);
    if (n == 0 || strncmp(path, dir, n) != 0) return 0;
    return path[n] == '/' || (whole && path[n] == 0);
}

/* The length of the drive's own folder `path` starts with (<mnt>/usb<0-7> or <mnt>/ext<0-9>, then '/' or its end), or 0. */
static size_t mnt_drive_len(const char *path, const char *mnt) {
    const size_t n = strlen(mnt);
    if (!under(path, mnt, 0)) return 0;
    const char *d = path + n + 1;
    if ((strncmp(d, "usb", 3) == 0 && d[3] >= '0' && d[3] <= '7') || (strncmp(d, "ext", 3) == 0 && d[3] >= '0' && d[3] <= '9'))
        if (d[4] == '/' || d[4] == 0) return n + 5;
    return 0;
}

int ws_is_drive(const char *path, const char *data_dir, const char *mnt_dir) {
    const char *data = data_dir ? data_dir : "/data";
    const char *mnt = mnt_dir ? mnt_dir : "/mnt";
    if (!strcmp(path, data)) return 1;
    const size_t d = mnt_drive_len(path, mnt);
    return d && path[d] == 0;
}

int ws_root_allowed(const char *path, const char *root, const char *data_dir, const char *mnt_dir, size_t *drive_len) {
    const char *data = data_dir ? data_dir : "/data";
    const char *mnt = mnt_dir ? mnt_dir : "/mnt";
    const size_t n = strlen(path);
    if (n < 2 || n > WS_MAX_PATH || path[0] != '/' || check_path(path + 1, n - 1) != 0) return 0;
    if (root && root[0] && under(path, root, 1)) {
        if (drive_len) *drive_len = strlen(root);
        return 1; /* (the helper's own root: anything under it, as its other paths) */
    }
    /* version 11 (PS5SX3 TB15): PS5SX3's own root in the title's folder, and the copy of a root moved back there, while the helper's root
     * is on a drive */
    {
        char own[600];
        snprintf(own, sizeof(own), "%s/homebrew/" HELPER_TITLE_ID "/rpcs3", data);
        const size_t on = strlen(own);
        if (under(path, own, 1) || (!strncmp(path, own, on) && !strncmp(path + on, ".moving", 7) && (path[on + 7] == 0 || path[on + 7] == '/'))) {
            if (drive_len) *drive_len = strlen(data);
            return 1;
        }
    }
    size_t drive = 0;
    if (under(path, data, 0)) drive = strlen(data);
    else drive = mnt_drive_len(path, mnt);
    if (!drive || path[drive] != '/') return 0;
    /* a part named PS5SX3 below the drive */
    for (const char *p = path + drive; p && *p;) {
        p++; /* past its '/' */
        const char *slash = strchr(p, '/');
        const size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 6 && !strncmp(p, "PS5SX3", 6)) {
            if (drive_len) *drive_len = drive;
            return 1;
        }
        p = slash;
    }
    return 0;
}

/* Opens the absolute folder `path` from "/" a part at a time, O_NOFOLLOW (a symbolic link on the way is refused); the parts that start at
 * `keep` bytes or later are made when missing and `mkdirs`. The descriptor, or -errno. */
static int open_absolute(const char *path, size_t keep, int mkdirs) {
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;
    const char *p = path + 1;
    while (*p) {
        const char *slash = strchr(p, '/');
        const size_t len = slash ? (size_t)(slash - p) : strlen(p);
        char name[WS_MAX_PATH + 1];
        memcpy(name, p, len);
        name[len] = 0;
        int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && mkdirs && (size_t)(p - path) >= keep) {
            if (mkdirat(fd, name, 0777) != 0 && errno != EEXIST) { const int e = errno; close(fd); return -e; }
            next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next >= 0) {
                fchmod(next, 0777);
                hlog("write service: made the folder %.*s", (int)((size_t)(p - path) + len), path);
            }
        }
        if (next < 0) { const int e = errno; close(fd); return -e; }
        close(fd);
        fd = next;
        p = slash ? slash + 1 : p + len;
    }
    return fd;
}

/* The folder `rel`'s last part is in, opened from the root with O_NOFOLLOW at every step (made on the way when `mkdirs`), and the last
 * part's place in `rel` (*leaf). The descriptor, or -errno. `rel` is a checked, NUL-terminated path. */
static int open_parent(int rootfd, const char *rel, int mkdirs, const char **leaf) {
    int fd = dup(rootfd);
    if (fd < 0) return -errno;
    const char *part = rel;
    for (;;) {
        const char *slash = strchr(part, '/');
        if (!slash) break;
        char name[WS_MAX_PATH + 1];
        const size_t len = (size_t)(slash - part);
        memcpy(name, part, len);
        name[len] = 0;
        int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && mkdirs) {
            if (mkdirat(fd, name, 0777) != 0 && errno != EEXIST) { const int e = errno; close(fd); return -e; }
            next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next >= 0) fchmod(next, 0777);
        }
        if (next < 0) { const int e = errno; close(fd); return -e; }
        close(fd);
        fd = next;
        part = slash + 1;
    }
    *leaf = part;
    return fd;
}

/* ------------------------------------------------------------------ */
/* One connection                                                      */
/* ------------------------------------------------------------------ */
typedef struct conn {
    int sock;
    unsigned id;
    int rootfd;
    int extra[WS_MAX_ROOTS]; /* TB14: the WS_ROOTS folders ("@1/" .. "@4/"), -1: none */
    int files[WS_MAX_FILES]; /* -1: free */
    uint8_t *buf;            /* the request's data (WS_MAX_DATA at most) */
    size_t cap;
    uint64_t opened, written, writes;
    uint64_t start_ms;
} conn;

/* Reads n bytes within timeout_ms (looking at g_helper_stop every second while nothing comes). 0, or -1 when the peer left, the time ran
 * out or the helper is stopping. */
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
    ws_reply r;
    r.magic = WS_REP_MAGIC;
    r.err = err;
    r.handle = handle;
    r.len = len;
    r.value = value;
    if (send_full(c->sock, &r, sizeof(r)) != 0) return -1;
    return len ? send_full(c->sock, data, len) : 0;
}

static int *file_of(conn *c, uint32_t handle) {
    if (handle == 0 || handle > WS_MAX_FILES || c->files[handle - 1] < 0) return NULL;
    return &c->files[handle - 1];
}

/* TB14: the folder a checked path of this connection is under, and the path past it: "@<n>/..." is under the n-th WS_ROOTS folder, any
 * other under the root. -1 when "@<n>" names none (or nothing follows it). */
static int base_of(conn *c, const char *rel, const char **rest) {
    if (rel[0] == '@' && rel[1] >= '1' && rel[1] <= '0' + WS_MAX_ROOTS && rel[2] == '/') {
        *rest = rel + 3;
        return c->extra[rel[1] - '1'];
    }
    if (rel[0] == '@' && rel[1] >= '0' && rel[1] <= '9' && (rel[2] == '/' || rel[2] == 0)) return -1; /* ("@5/...", a lone "@1") */
    *rest = rel;
    return c->rootfd;
}

static int parent_of(conn *c, const char *rel, int mkdirs, const char **leaf) {
    const char *rest = NULL;
    const int base = base_of(c, rel, &rest);
    if (base < 0) return -EPERM;
    return open_parent(base, rest, mkdirs, leaf);
}

static int do_open(conn *c, const ws_request *q, uint32_t *handle) {
    const char *leaf = NULL;
    const int dfd = parent_of(c, (const char *)c->buf, (q->flags & WS_MKDIRS) != 0, &leaf);
    if (dfd < 0) return -dfd;
    int slot = -1;
    for (int i = 0; i < WS_MAX_FILES; i++)
        if (c->files[i] < 0) { slot = i; break; }
    if (slot < 0) { close(dfd); return EMFILE; }
    int flags = O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
    if (q->flags & WS_CREATE) flags |= O_CREAT;
    if (q->flags & WS_TRUNC) flags |= O_TRUNC;
    if (q->flags & WS_EXCL) flags |= O_EXCL;
    const int fd = openat(dfd, leaf, flags, 0666);
    const int e = errno;
    close(dfd);
    if (fd < 0) return e;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); return EINVAL; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    if (q->flags & WS_CREATE) fchmod(fd, 0666); /* (the title, which may run as another user, reads, rewrites and removes it) */
    c->files[slot] = fd;
    c->opened++;
    *handle = (uint32_t)slot + 1;
    return 0;
}

static int do_write(conn *c, const ws_request *q, uint64_t *done) {
    int *fd = file_of(c, q->handle);
    if (!fd) return EBADF;
    const uint8_t *p = c->buf;
    size_t left = q->len;
    uint64_t at = q->offset;
    *done = 0;
    while (left) {
        const ssize_t w = pwrite(*fd, p, left, (off_t)at);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return errno;
        if (w == 0) return ENOSPC;
        p += w;
        left -= (size_t)w;
        at += (uint64_t)w;
        *done += (uint64_t)w;
    }
    c->written += q->len;
    c->writes++;
    return 0;
}

static int do_mkdir(conn *c) {
    const char *leaf = NULL;
    const int dfd = parent_of(c, (const char *)c->buf, 1, &leaf);
    if (dfd < 0) return -dfd;
    int e = 0;
    if (mkdirat(dfd, leaf, 0777) != 0) {
        e = errno;
        struct stat st;
        if (e == EEXIST && fstatat(dfd, leaf, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode)) e = 0;
    } else {
        const int nfd = openat(dfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd >= 0) { fchmod(nfd, 0777); close(nfd); }
    }
    close(dfd);
    return e;
}

static int do_rename(conn *c, uint32_t len) {
    const char *from = (const char *)c->buf;
    const size_t from_len = strnlen(from, len);
    if (from_len >= len) return EPERM; /* (no NUL between the two) */
    const char *to = from + from_len + 1;
    const size_t to_len = len - from_len - 1;
    if (check_path(from, from_len) || check_path(to, to_len)) return EPERM;
    c->buf[len] = 0;
    const char *from_leaf = NULL, *to_leaf = NULL;
    const int from_dir = parent_of(c, from, 0, &from_leaf);
    if (from_dir < 0) return -from_dir;
    const int to_dir = parent_of(c, to, 0, &to_leaf);
    if (to_dir < 0) { close(from_dir); return -to_dir; }
    const int e = renameat(from_dir, from_leaf, to_dir, to_leaf) == 0 ? 0 : errno;
    close(from_dir);
    close(to_dir);
    return e;
}

/* TB14: WS_ROOTS. The folders in the request's data (each ended by a NUL), checked and opened; the bits of the ones taken in *taken. */
static int do_roots(conn *c, const ws_request *q, uint64_t *taken) {
    for (int i = 0; i < WS_MAX_ROOTS; i++)
        if (c->extra[i] >= 0) { close(c->extra[i]); c->extra[i] = -1; }
    *taken = 0;
    int first_err = 0;
    size_t at = 0;
    for (int i = 0; at < q->len; i++) {
        const char *path = (const char *)c->buf + at;
        const size_t n = strnlen(path, q->len - at);
        if (n == q->len - at || i >= WS_MAX_ROOTS) { if (!first_err) first_err = EINVAL; break; } /* (no NUL at its end, or too many) */
        at += n + 1;
        size_t drive = 0;
        if (!ws_root_allowed(path, g_root, g_data_dir, g_mnt_dir, &drive)) {
            hlog("write service: connection %u: %s is not a folder PS5SX3's game data may be in: refused", c->id, path);
            if (!first_err) first_err = EPERM;
            continue;
        }
        const int fd = open_absolute(path, drive + 1, (q->flags & WS_MKDIRS) != 0);
        if (fd < 0) {
            hlog("write service: connection %u: %s does not open (errno %d)", c->id, path, -fd);
            if (!first_err) first_err = -fd;
            continue;
        }
        /* version 32: one that is there but closed to the title, which runs as another user (a player made it with a file manager) */
        struct stat st;
        if ((q->flags & WS_MKDIRS) && fstat(fd, &st) == 0 && (st.st_mode & 0777) != 0777 && fchmod(fd, 0777) == 0) {
            const unsigned was = (unsigned)(st.st_mode & 0777);
            if (fstat(fd, &st) == 0 && (st.st_mode & 0777) == 0777) hlog("write service: %s was closed to PS5SX3 (mode %03o): opened", path, was);
        }
        c->extra[i] = fd;
        *taken |= 1ull << i;
    }
    return first_err;
}

/* Version 15: whether this process can make, write and delete a file in `path` (the drive's top, or a game data folder): 1, or 0 with
 * *err the errno of the step that failed. A title's own look at /mnt/ext1 failed where this process (and the homebrew that keeps games
 * there) writes (PS5SX3 TB16: "Extended storage 2: Read-only"). */
static int write_probe(const char *path, int *err) {
    *err = 0;
    /* (the folder opened from "/" with O_NOFOLLOW at every step, as WS_ROOTS opens its folders: never written through a link) */
    const int dir = open_absolute(path, strlen(path) + 1, 0);
    if (dir < 0) {
        *err = -dir;
        return 0;
    }
    char name[64];
    snprintf(name, sizeof(name), ".ps5sx3-helper-probe-%d.tmp", (int)getpid());
    (void)unlinkat(dir, name, 0);
    const int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) {
        *err = errno;
        close(dir);
        return 0;
    }
    const char one = 'P';
    int ok = write(fd, &one, 1) == 1;
    if (!ok) *err = errno ? errno : EIO;
    if (close(fd) != 0 && ok) {
        ok = 0;
        *err = errno;
    }
    if (unlinkat(dir, name, 0) != 0 && ok) {
        ok = 0;
        *err = errno;
    }
    close(dir);
    return ok;
}

/* TB14: WS_FSINFO: what statfs() says of a drive or a game data folder. Version 15: its size and free bytes in the text too (a title's
 * statvfs() of /mnt/usb<n> and /mnt/ext<n> answers with its own root's numbers: PS5SX3 TB16 showed "16 GB free" for every drive), the
 * read-only flag of the mount and whether this process can write there (write_probe). */
static int do_fsinfo(conn *c, const ws_request *q, uint64_t *free_bytes, char *text, size_t max) {
    c->buf[q->len] = 0;
    const char *path = (const char *)c->buf;
    if (strlen(path) != q->len) return EPERM;
    if (!ws_is_drive(path, g_data_dir, g_mnt_dir) && !ws_root_allowed(path, g_root, g_data_dir, g_mnt_dir, NULL)) return EPERM;
    struct stat st;
    if (stat(path, &st) != 0) return errno;
    if (!S_ISDIR(st.st_mode)) return ENOTDIR;
    struct statfs fs;
    if (statfs(path, &fs) != 0) return errno;
    const uint64_t bsize = (uint64_t)fs.f_bsize;
    const uint64_t avail = (int64_t)fs.f_bavail > 0 ? (uint64_t)fs.f_bavail * bsize : 0;
    const uint64_t total = (uint64_t)fs.f_blocks * bsize;
    *free_bytes = avail;
    int werr = 0;
    const int writable = write_probe(path, &werr);
#if defined(__linux__)
    /* (the host tests: the type by its magic number, named as FreeBSD names it; ST_RDONLY is 1 in Linux's f_flags) */
    const unsigned long magic = (unsigned long)fs.f_type;
    const char *type = magic == 0x4d44 ? "msdosfs" : magic == 0x2011BAB0ul ? "exfat" : magic == 0xEF53 ? "ext4" : magic == 0x01021994 ? "tmpfs" :
                       magic == 0x9123683Eul ? "btrfs" : magic == 0x58465342 ? "xfs" : magic == 0x794c7630 ? "overlay" : "other";
    const int ro = (fs.f_flags & 1) ? 1 : 0;
    const char *from = "";
#else
    const char *type = fs.f_fstypename;
    const int ro = (fs.f_flags & MNT_RDONLY) ? 1 : 0;
    const char *from = fs.f_mntfromname;
#endif
    /* (the fields before from=, which may be long: a cut text keeps them) */
    snprintf(text, max, "type=%s;block=%llu;total=%llu;free=%llu;ro=%d;writable=%d;werr=%d;from=%s", type, (unsigned long long)bsize,
             (unsigned long long)total, (unsigned long long)avail, ro, writable, werr, from);
    return 0;
}

/* The longest data an op takes (a longer request closes the connection). */
static uint32_t max_len(uint16_t op) {
    switch (op) {
    case WS_OPEN:
    case WS_MKDIR: return WS_MAX_PATH;
    case WS_RENAME: return 2 * WS_MAX_PATH + 1;
    case WS_ROOTS: return WS_MAX_ROOTS * (WS_MAX_PATH + 1);
    case WS_FSINFO: return WS_MAX_PATH;
    case WS_WRITE: return WS_MAX_DATA;
    default: return 0;
    }
}

static void serve(conn *c) {
    for (;;) {
        ws_request q;
        if (read_full(c->sock, &q, sizeof(q), WS_IDLE_MS) != 0) return;
        if (q.magic != WS_REQ_MAGIC) { hlog("write service: connection %u: not our protocol: closed", c->id); return; }
        const uint32_t limit = max_len(q.op);
        if (q.len > limit || (q.op == WS_WRITE && q.len == 0)) {
            reply(c, EMSGSIZE, q.handle, 0, NULL, 0);
            hlog("write service: connection %u: op %u with %u bytes: closed", c->id, q.op, q.len);
            return;
        }
        if (q.len) {
            if (c->cap < (size_t)q.len + 1) {
                const size_t want = q.op == WS_WRITE ? (size_t)WS_MAX_DATA + 1 : (size_t)q.len + 1;
                uint8_t *nb = (uint8_t *)realloc(c->buf, want);
                if (!nb) { reply(c, ENOMEM, q.handle, 0, NULL, 0); hlog("write service: connection %u: no memory for %u bytes", c->id, q.len); return; }
                c->buf = nb;
                c->cap = want;
            }
            if (read_full(c->sock, c->buf, q.len, WS_DATA_MS) != 0) return;
        }
        int err = 0;
        uint32_t handle = q.handle;
        uint64_t value = 0;
        switch (q.op) {
        case WS_PING: {
            const uint32_t n = (uint32_t)strlen(g_root);
            if (reply(c, 0, WS_MAX_DATA, HELPER_VERSION, g_root, n) != 0) return;
            continue;
        }
        case WS_OPEN:
            err = check_path((const char *)c->buf, q.len);
            if (!err) { c->buf[q.len] = 0; err = do_open(c, &q, &handle); }
            break;
        case WS_WRITE: err = do_write(c, &q, &value); break;
        case WS_TRUNCATE: {
            int *fd = file_of(c, q.handle);
            err = !fd ? EBADF : ftruncate(*fd, (off_t)q.offset) == 0 ? 0 : errno;
            break;
        }
        case WS_FSYNC: {
            int *fd = file_of(c, q.handle);
            err = !fd ? EBADF : fsync(*fd) == 0 ? 0 : errno;
            break;
        }
        case WS_CLOSE: {
            int *fd = file_of(c, q.handle);
            if (!fd) err = EBADF;
            else { err = close(*fd) == 0 ? 0 : errno; *fd = -1; }
            break;
        }
        case WS_MKDIR:
            err = check_path((const char *)c->buf, q.len);
            if (!err) { c->buf[q.len] = 0; err = do_mkdir(c); }
            break;
        case WS_RENAME: err = q.len ? do_rename(c, q.len) : EPERM; break;
        case WS_ROOTS: err = do_roots(c, &q, &value); break;
        case WS_FSINFO: {
            char text[700];
            err = q.len ? do_fsinfo(c, &q, &value, text, sizeof(text)) : EPERM;
            if (reply(c, err, handle, value, err ? NULL : text, err ? 0 : (uint32_t)strlen(text)) != 0) return;
            continue;
        }
        default: err = EINVAL; break;
        }
        if (reply(c, err, handle, value, NULL, 0) != 0) return;
    }
}

static void *conn_thread(void *arg) {
    conn *c = (conn *)arg;
    c->rootfd = open(g_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (c->rootfd < 0) {
        hlog("write service: connection %u: the root %s does not open (errno %d)", c->id, g_root, errno);
    } else {
        serve(c);
        close(c->rootfd);
    }
    int left_open = 0;
    for (int i = 0; i < WS_MAX_FILES; i++)
        if (c->files[i] >= 0) { close(c->files[i]); left_open++; }
    for (int i = 0; i < WS_MAX_ROOTS; i++)
        if (c->extra[i] >= 0) close(c->extra[i]);
    close(c->sock);
    const double secs = (double)(plat_now_ms() - c->start_ms) / 1000.0;
    if (c->opened || c->written)
        hlog("write service: connection %u ended: %llu file(s), %.1f MB in %llu write(s), %.0f s (%.1f MB/s)%s", c->id,
             (unsigned long long)c->opened, (double)c->written / 1e6, (unsigned long long)c->writes, secs,
             secs > 0 ? (double)c->written / 1e6 / secs : 0.0, left_open ? " (files left open were closed)" : "");
    free(c->buf);
    free(c);
    pthread_mutex_lock(&g_conn_lock);
    g_conns--;
    pthread_mutex_unlock(&g_conn_lock);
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

int write_service_run(const ws_config *cfg) {
    int lfd = -1;
    snprintf(g_root, sizeof(g_root), "%s", cfg->root);
    snprintf(g_data_dir, sizeof(g_data_dir), "%s", cfg->data_dir ? cfg->data_dir : "/data");
    snprintf(g_mnt_dir, sizeof(g_mnt_dir), "%s", cfg->mnt_dir ? cfg->mnt_dir : "/mnt");
    size_t rn = strlen(g_root);
    while (rn > 1 && g_root[rn - 1] == '/') g_root[--rn] = 0;
    const uint64_t t0 = plat_now_ms();
    while (!g_helper_stop) {
        lfd = listen_on(cfg->port);
        if (lfd >= 0) break;
        const int e = errno;
        if (plat_now_ms() - t0 >= cfg->bind_wait_ms) {
            if (cfg->spare_port > 0) lfd = listen_on(cfg->spare_port);
            if (lfd < 0) {
                hlog("write service: cannot listen on 127.0.0.1:%d (errno %d)%s: package installs are written by PS5SX3 itself", cfg->port, e,
                     cfg->spare_port > 0 ? " nor on the spare port" : "");
                return -1;
            }
            break;
        }
        usleep(500 * 1000);
    }
    if (lfd < 0) return 0;
    hlog("write service: listening on 127.0.0.1:%d for PS5SX3's package installs (root %s)", g_port, cfg->root);

    while (!g_helper_stop) {
        struct pollfd pfd = {lfd, POLLIN, 0};
        const int r = poll(&pfd, 1, 1000);
        if (r <= 0) continue;
        const int s = accept(lfd, NULL, NULL);
        if (s < 0) continue;
#ifdef SO_NOSIGPIPE
        { const int one = 1; setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)); }
#endif
        { const int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); }
        pthread_mutex_lock(&g_conn_lock);
        const int full = g_conns >= WS_MAX_CONN;
        if (!full) g_conns++;
        const unsigned id = ++g_conn_serial;
        pthread_mutex_unlock(&g_conn_lock);
        if (full) { hlog("write service: %d connections already: connection %u closed", WS_MAX_CONN, id); close(s); continue; }
        conn *c = (conn *)calloc(1, sizeof(conn));
        if (!c) { close(s); pthread_mutex_lock(&g_conn_lock); g_conns--; pthread_mutex_unlock(&g_conn_lock); continue; }
        c->sock = s;
        c->id = id;
        c->rootfd = -1;
        c->start_ms = plat_now_ms();
        for (int i = 0; i < WS_MAX_FILES; i++) c->files[i] = -1;
        for (int i = 0; i < WS_MAX_ROOTS; i++) c->extra[i] = -1;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256u << 10);
        pthread_t t;
        const int rc = pthread_create(&t, &attr, conn_thread, c);
        pthread_attr_destroy(&attr);
        if (rc != 0) {
            hlog("write service: no thread for connection %u (%d)", id, rc);
            close(s);
            free(c);
            pthread_mutex_lock(&g_conn_lock);
            g_conns--;
            pthread_mutex_unlock(&g_conn_lock);
            continue;
        }
        pthread_detach(t);
    }
    close(lfd);
    for (int i = 0; i < 50 && g_conns > 0; i++) usleep(100 * 1000); /* (each sees the stop within a second) */
    hlog("write service: stopped%s", g_conns > 0 ? " (connections still busy)" : "");
    g_port = 0;
    return 0;
}
