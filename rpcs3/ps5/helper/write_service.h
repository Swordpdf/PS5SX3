/* PS5SX3 Helper: the write service. PS5SX3 (the title) hands it the files of a package install, so that they are written by this process,
 * which the console does not slow down the way it slows a title's writes after its first ~2 GB (ps5_install_writer.h, helper_terms).
 *
 * Where it listens: 127.0.0.1 only (never another interface), port 9070; 9071 when 9070 stays taken (another copy of the helper that does
 * not leave, or another program). Up to WS_MAX_CONN connections at once, each served by a thread of its own; the title opens one per
 * writing lane of an install and closes them at its end.
 *
 * The protocol (little-endian, both sides being x86-64): a request is a ws_request header and `len` bytes after it; every request gets one
 * ws_reply header and `len` bytes after that. One request at a time on a connection (the next is sent when the reply has come).
 *   WS_PING     -> value = HELPER_VERSION, handle = the most data a WRITE may carry (WS_MAX_DATA), data = the helper's root (no '/' at
 *                  its end). The title uses the service when value >= 3 (WS_MIN_VERSION).
 *   WS_OPEN     data = a path relative to the root; flags WS_CREATE | WS_TRUNC | WS_EXCL | WS_MKDIRS (the parents made first) -> handle.
 *                  Only a regular file is opened (not a folder, a FIFO or a device), for writing; one it creates gets mode 0666.
 *   WS_WRITE    handle, offset, data = the bytes (1 .. WS_MAX_DATA) -> value = the bytes written (all of them, or err set).
 *   WS_TRUNCATE handle, offset = the new size.
 *   WS_FSYNC    handle.
 *   WS_CLOSE    handle (err = close()'s error, the handle is gone either way).
 *   WS_MKDIR    data = a path relative to the root: the folder and its parents (mode 0777).
 *   WS_RENAME   data = "<from>\0<to>", both relative to the root.
 *   WS_ROOTS    (version 6, PS5SX3 TB14) data = up to WS_MAX_ROOTS absolute folders, each ended by a NUL: the game data folder (PS3
 *                  dev_hdd0) the player put on a USB drive or extended storage, which this connection may write to as well. Each is checked
 *                  (ws_root_allowed below) and opened from "/" a folder at a time with O_NOFOLLOW; with WS_MKDIRS the folders under the
 *                  drive are made when missing. -> value = a bit per folder taken (bit 0 the first), err = 0 when all were taken, else the
 *                  errno of the first refused. A path of this connection that starts with "@<n>/" (n = 1 .. WS_MAX_ROOTS) is then under
 *                  the n-th of them instead of the root ("@1/game/BLUS30127/USRDIR/EBOOT.BIN"); before, or after a refusal, such a path
 *                  is EPERM. A later WS_ROOTS replaces the list.
 *   WS_FSINFO   (version 6) data = an absolute path: a drive's own folder (/data, /mnt/usb<n>, /mnt/ext<n>) or a folder WS_ROOTS would
 *                  take. -> value = its file system's free bytes, data = "type=<f_fstypename>;from=<f_mntfromname>;block=<f_bsize>"
 *                  (what a title cannot ask: statfs() is out of its reach, ps5_fsinfo.h). err ENOENT when it is not there.
 *                  Version 15 (HELPER_VERSION, PS5SX3 TB16.1): data = "type=<f_fstypename>;block=<f_bsize>;total=<f_blocks * f_bsize>;
 *                  free=<f_bavail * f_bsize>;ro=<1 when mounted read-only>;writable=<1 when this process made, wrote and deleted a file
 *                  there, else 0>;werr=<the errno of the step that failed, else 0>;from=<f_mntfromname>" (a title's statvfs() of a drive
 *                  answers with the title's own root's numbers, and its writes there may fail where the helper's do not). An older
 *                  helper's text has type, from and block only: the title then knows no size nor write answer of the helper's.
 * err is 0 or the errno of the failure (the console's numbers; a path refused is EPERM, an unknown handle EBADF, a bad op EINVAL).
 *
 * Paths: relative to the root (the title maps its own view of the root away, so /app0 roots work too), at most WS_MAX_PATH bytes, no
 * NUL, no '/' at either end, no empty, "." or ".." part. Each folder on the way is opened with O_NOFOLLOW from the root's own descriptor
 * (openat), and so is the file: a symbolic link anywhere under the root is refused (ELOOP or EMLINK), never followed outside it.
 *
 * Bounds: a header whose magic is wrong, or a length past its op's limit, closes the connection (an HTTP request from a web page starts
 * with "POST", never the magic). A request must come within WS_IDLE_MS of the last reply (an install's lane between two pieces), and
 * its data within WS_DATA_MS once its header is there; a connection that misses either is closed. WS_MAX_FILES files open per
 * connection. A connection that ends closes the files it left open. The helper leaving (g_helper_stop) ends every connection within a
 * second, after the request in progress.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_WRITE_SERVICE_H
#define PS5SX3_WRITE_SERVICE_H

#include <stddef.h>
#include <stdint.h>

#define WS_PORT        9070
#define WS_SPARE_PORT  9071
#define WS_MIN_VERSION 3
#define WS_ROOTS_VERSION 6 /* WS_ROOTS and WS_FSINFO */
#define WS_MAX_ROOTS   4

#define WS_REQ_MAGIC   0x57483553u /* "S5HW" */
#define WS_REP_MAGIC   0x52483553u /* "S5HR" */
#define WS_MAX_DATA    (8u << 20)
#define WS_MAX_PATH    1024u
#define WS_MAX_CONN    16
#define WS_MAX_FILES   64
#define WS_IDLE_MS     (10u * 60u * 1000u)
#define WS_DATA_MS     30000u

enum {
    WS_PING = 1,
    WS_OPEN = 2,
    WS_WRITE = 3,
    WS_TRUNCATE = 4,
    WS_FSYNC = 5,
    WS_CLOSE = 6,
    WS_MKDIR = 7,
    WS_RENAME = 8,
    WS_ROOTS = 9,
    WS_FSINFO = 10,
};

enum {
    WS_CREATE = 1,
    WS_TRUNC = 2,
    WS_EXCL = 4,
    WS_MKDIRS = 8,
};

typedef struct ws_request {
    uint32_t magic;  /* WS_REQ_MAGIC */
    uint16_t op;
    uint16_t flags;
    uint32_t handle;
    uint32_t len;    /* bytes after the header */
    uint64_t offset;
} ws_request;        /* 24 bytes */

typedef struct ws_reply {
    uint32_t magic;  /* WS_REP_MAGIC */
    int32_t err;     /* 0, or an errno */
    uint32_t handle;
    uint32_t len;    /* bytes after the header */
    uint64_t value;
} ws_reply;          /* 24 bytes */

typedef struct ws_config {
    const char *root;      /* the folder every path is under (g_paths.root on the console) */
    int port;              /* WS_PORT (0: any free port, for the tests) */
    int spare_port;        /* WS_SPARE_PORT (-1: none) */
    unsigned bind_wait_ms; /* how long to wait for `port` before the spare (a copy of the helper before this one leaving: 12 s) */
    const char *data_dir;  /* TB14: the console's storage, "/data" when null (the host tests give a folder of theirs) */
    const char *mnt_dir;   /* TB14: where the drives are mounted (usb0..7, ext0..9), "/mnt" when null */
} ws_config;

/* TB14: 1 when `path` may be a WS_ROOTS folder: absolute, at most WS_MAX_PATH bytes, no empty, "." or ".." part, no '/' at its end, and
 *   - under `root` (the helper's own root), or
 *   - (version 11) <data_dir>/homebrew/PPSA99303/rpcs3 or rpcs3.moving, or under them (PS5SX3's own root in the title's folder, and the
 *     copy of a root moved back there), or
 *   - under <data_dir>/, <mnt_dir>/usb<0-7>/ or <mnt_dir>/ext<0-9>/ with a part named "PS5SX3" below the drive (PS5SX3's own folder:
 *     a drive's other files are never the helper's to write).
 * `data_dir` and `mnt_dir` null: "/data" and "/mnt". *drive_len is set to the length of the drive's own folder ("/mnt/usb0") or of `root`. */
int ws_root_allowed(const char *path, const char *root, const char *data_dir, const char *mnt_dir, size_t *drive_len);

/* TB14: 1 when `path` is a drive's own folder (<data_dir>, <mnt_dir>/usb<0-7>, <mnt_dir>/ext<0-9>), which WS_FSINFO answers for. */
int ws_is_drive(const char *path, const char *data_dir, const char *mnt_dir);

/* Runs the service until g_helper_stop (the write service's thread). 0 when it stopped, -1 when it could listen on neither port. */
int write_service_run(const ws_config *cfg);

/* The port it listens on once it does (0 before; for the log and the tests). */
int write_service_port(void);

/* Connections being served now (the tests). */
int write_service_connections(void);

#endif
