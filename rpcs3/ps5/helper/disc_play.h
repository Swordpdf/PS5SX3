/* PS5SX3 Helper: the disc read service (version 12, PS5SX3 TB15): a PS3 game played from the disc in the drive, without copying it first.
 *
 * The title is not known to be able to read the drive (whether its sandbox even shows /dev/cd0 is not known: it logs what it sees; the
 * PS5's own mount of the disc, /mnt/disc, shows an encrypted disc's files encrypted and reads at ~5 MB/s); this process can (/dev/cd0, the
 * drive's 15-34 MB/s, the 2026-10-22 probe and helpers 9-10's copies). So the helper serves the disc's sectors,
 * decrypted with the person's disc key, and the title reads the disc as a disc image through them (rpcs3/ps5/filesystem/ps5_disc_play.h:
 * a file of a virtual device that RPCS3's Loader/ISO.cpp opens like any .iso).
 *
 * Who publishes the disc: the disc service (disc_service.c), when the person chose "Play from disc" for it (<root>/config/disc-play.txt;
 * TB18.1: the setting for every disc put in, config/disc-insert.txt, or the person's choice for that time, logs/disc-choice.txt) and the
 * disc is ready for it (its key checked against it when it is encrypted). It withdraws the disc when it goes out, when the person
 * goes back to copying it, and before anything else reads the drive. Only one disc at a time; each one published gets a new generation
 * number, which every read names: a read of a disc that is not the one published any more is ESTALE.
 *
 * Where it listens: 127.0.0.1 only, port DP_PORT (DP_SPARE_PORT when it stays taken). Up to DP_MAX_CONN connections, a thread each.
 *
 * The protocol (little-endian, the write service's header layout with magics of its own): a request is a dp_request and nothing after it;
 * every request gets one dp_reply and `len` bytes after it. One request at a time on a connection.
 *   DP_OPEN   offset = the title's wish for the helper's cache in MiB (0: DP_CACHE_MIB) -> value = HELPER_VERSION, handle = the disc's
 *             generation, data = "id=<ID>\ntitle=<TITLE>\nsectors=<N>\nencrypted=<0|1>\ncache_mib=<M>\n". ENODEV when no disc is published.
 *   DP_READ   offset = the first sector (LBA), handle = how many (1 .. DP_MAX_SECTORS), flags = the generation's low 16 bits -> data = the
 *             sectors, decrypted where the disc is encrypted. ESTALE: another disc (or none) is published now; ENODEV: the disc went out;
 *             EIO: the drive could not read them (after retries); EINVAL: past the disc's end, or a count out of range.
 *   DP_STATS  -> data = a line of what this disc's reads did (the [DISCPLAY] line of the helper's log).
 *   DP_TREE   offset = a byte of the disc's file table, handle = how many bytes at most (1 MiB) -> value = the table's size, data = that
 *             piece. ENOENT when the disc has none (its UDF view did not read: the title then reads the disc's own ISO 9660 view).
 *
 * The file table (DP_TREE): the disc's UDF view, the names and every file the PS5's own mount shows (a PS3 BD's ISO 9660 view has level-2
 * names, upper case and cut at 31 characters, and on some discs leaves files out: Dragon Ball: Raging Blast 2, Dragon Age II), so that
 * the title can give RPCS3's ISO reader those names (ps5_disc_play.cpp lays a Joliet view of them over the image). Lines:
 *   "PS5SX3-DISC-TREE 1\n"
 *   "F <size> <extents> <inline> <path>\n" for each file (path in UTF-8, relative to the disc's root), then
 *   "<lba> <bytes>\n" for each of its extents (lba 4294967294: not recorded, zeros), then, when <inline> is not 0, that many bytes of
 *   the file's data and "\n" (a file whose data is in its UDF entry: read from the disc's mount when the disc is published);
 *   from version 16, "D <path>\n" for each folder with nothing in it (after the files: no file's path names it; Prince of Persia stats
 *   PS3_GAME/USRDIR/POP0_ISO, an empty folder, and ends at once when it is not there; a title older than TB16.5 does not take these
 *   lines and reads the disc's ISO 9660 view instead);
 *   "END\n".
 *
 * The reads: the disc in blocks of 1 MiB (DP_BLOCK_SECTORS sectors, the drive's best pread size on the 2026-10-22 probe), kept in an LRU
 * cache of up to DP_CACHE_MIB (blocks allocated as they are needed; fewer when memory runs out). A read that runs on from the one before
 * (the next block) starts a read-ahead of the next DP_READ_AHEAD blocks on a thread of its own, which gives the drive up as soon as a
 * read waits for it (at most one block's read in its way). A pread that fails is read again in 64 KiB pieces; a piece that fails is read
 * once more after DP_RETRY_MS; then the read is EIO, or ENODEV when the disc's files are gone from its mount (it was taken out). Nothing
 * else is asked of the drive (no commands through the pass device), and nothing is written to it.
 *
 * Version 14: the device is open only while it is read: it is closed DP_DEV_IDLE_MS after the last read (a game that reads again opens it
 * again), at once when the disc's files go from its mount (the eject button: the cd driver keeps the tray locked while its device is
 * open, so a device we held open kept the disc in), and after a read of it that fails (a unit attention: an eject request, a disc
 * changed). A read never opens it while the disc's files are gone from its mount (ENODEV).
 *
 * Version 16: the disc's drive is the one the disc service found it in (dp_disc.drive: the PS5's own, or an external one, read through
 * its cd node or its pass node, plat_disc_dev_open); a disc without a mount (an external drive's) is there while its drive's nodes are.
 *
 * TB18 (no protocol change): a piece's second try goes through a new open of the device (a descriptor opened before a unit attention reads
 * nothing; the read that meets one is given, not EIO), and the error line says which piece did not come, its errno and how long the
 * block's read took (a bad spot: EIO after the drive's own retries, seconds; a descriptor the driver no longer reads: ENXIO at once).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DISC_PLAY_H
#define PS5SX3_DISC_PLAY_H

#include "helper_platform.h"

#include <stddef.h>
#include <stdint.h>

#define DP_PORT          9072
#define DP_SPARE_PORT    9073
#define DP_REQ_MAGIC     0x51443553u /* "S5DQ" */
#define DP_REP_MAGIC     0x41443553u /* "S5DA" */
#define DP_MAX_CONN      8
#define DP_BLOCK_SECTORS 512u                       /* 1 MiB */
#define DP_MAX_SECTORS   DP_BLOCK_SECTORS            /* the most one DP_READ asks for */
#define DP_CACHE_MIB     256u
#define DP_MIN_CACHE_MIB 16u
#define DP_MAX_CACHE_MIB 512u
#define DP_READ_AHEAD    4u                          /* blocks */
#define DP_RETRY_MS      1000u
#define DP_IDLE_MS       (30u * 60u * 1000u)         /* a connection that says nothing for this long is closed */
#define DP_DEV_IDLE_MS   2000u                       /* version 14: /dev/cd0 closed after this long without a read of it */
#define DP_LAYOUT_MAX    4096u

enum { DP_OPEN = 1, DP_READ = 2, DP_STATS = 3, DP_TREE = 4 };
#define DP_TREE_MAGIC "PS5SX3-DISC-TREE 1\n"

typedef struct dp_request {
    uint32_t magic; /* DP_REQ_MAGIC */
    uint16_t op;
    uint16_t flags;
    uint32_t handle;
    uint32_t len;   /* 0: nothing follows a request */
    uint64_t offset;
} dp_request;       /* 24 bytes */

typedef struct dp_reply {
    uint32_t magic; /* DP_REP_MAGIC */
    int32_t err;
    uint32_t handle;
    uint32_t len;
    uint64_t value;
} dp_reply;         /* 24 bytes */

/* A disc to serve, as the disc service publishes it (copied: the publisher's own memory is not kept). */
typedef struct dp_disc {
    char id[32];
    char title[256];
    char root[400];        /* the disc's mount: its files gone from there, it is out (version 16: "" for a disc without a mount, an
                            * external drive's: it is out when the drive's nodes are gone from /dev, or the disc service withdraws it) */
    plat_drive drive;      /* version 16: the drive it is in (pass "": the PS5's own) */
    uint64_t sectors;      /* the disc's size in sectors */
    int encrypted;
    /* Decrypts `count` sectors from `lba` in place (null for a disc that is not encrypted); `layout` is this struct's own copy. */
    void (*decrypt)(const void *layout, uint32_t lba, uint32_t count, uint8_t *buf);
    char *tree;            /* the file table (DP_TREE), malloc'd: disc_play_publish takes it (frees it with the disc); NULL: none */
    size_t tree_len;
    _Alignas(16) unsigned char layout[DP_LAYOUT_MAX]; /* the publisher's: the regions and the key schedule */
} dp_disc;

/* What this disc's reads did (DP_STATS, the log). */
typedef struct dp_stats {
    uint64_t requests, sectors_out;   /* DP_READs answered, sectors given */
    uint64_t hits, misses;            /* blocks found in the cache, blocks read for a DP_READ */
    uint64_t ahead_reads, ahead_used; /* blocks read ahead, and of them those a DP_READ found */
    uint64_t dev_reads, dev_bytes, dev_ms; /* preads of the device, their bytes and time */
    uint64_t seeks;                   /* device reads that did not start where the one before ended */
    uint64_t errors, retries;         /* DP_READs answered EIO/ENODEV; pieces read again */
    uint64_t slowest_ms;              /* the slowest block read */
    uint32_t cache_blocks, cache_max; /* blocks held now, and the most the cache may hold */
} dp_stats;

typedef struct dp_config {
    int port;           /* DP_PORT (0: any free port, the tests) */
    int spare_port;     /* DP_SPARE_PORT (-1: none) */
    unsigned bind_wait_ms;
} dp_config;

/* Serves until g_helper_stop (the disc read service's thread). 0 when it stopped, -1 when it could listen on neither port. */
int disc_play_run(const dp_config *cfg);
int disc_play_port(void);

/* The disc service: a disc to serve from now on (a new generation; the one before withdrawn; its `tree` is the service's from then on, also
 * when it cannot be served), or none any more (`why` for the log). Withdraw waits for a read of the drive in progress to end (a pread that
 * fails because the disc went out ends at once). */
void disc_play_publish(const dp_disc *d);
void disc_play_withdraw(const char *why);
/* 1 while a disc is published. */
int disc_play_active(void);
/* The generation published now (0: none). */
uint32_t disc_play_generation(void);
/* This disc's numbers so far (zeros when none is published). */
void disc_play_stats(dp_stats *out);
/* Version 14 (the eject button): called by the service's thread every second, and by the tests. Closes the disc's device when no read of
 * it came for DP_DEV_IDLE_MS, or at once when the disc's files are gone from its mount (the eject button: the system takes them off the
 * mount, then ejects, which it cannot do while the device is open). A read that comes later opens it again (unless the files are gone).
 * 1 when it closed the device. */
int disc_play_rest(void);
/* Version 14: 1 while the published disc's device is open. */
int disc_play_dev_open(void);
/* The [DISCPLAY] line of `s` (for the log, DP_STATS). */
void disc_play_stats_text(const dp_stats *s, uint64_t elapsed_ms, char *out, size_t max);

#endif
