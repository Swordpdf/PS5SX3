/* PS5SX3 Helper: a PS3 disc's file table from its UDF view.
 *
 * The PS5 mounts a PS3 BD through its UDF file system (/mnt/disc), so the copy (disc_copy.c) has the names the disc's UDF view records:
 * Dragon Ball: Raging Blast 2's PS3_GAME/USRDIR/data/PS3/movie/c_Pin001-003.m2v and st_pack_battle_character_pt_ps3.afs. The ISO 9660
 * view the same disc carries spells some of them otherwise (level 2: upper case, '-' made '_', cut at 31 characters:
 * DATA/PS3/MOVIE/C_PIN001_003.M2V, ST_PACK_BATTLE_CHARACTER_PT_PS), and on some discs leaves files out altogether (Dragon Age II: 2,713
 * records for 5,072 files). So the decryption's table (iso_decrypt.h) is read from the UDF view: the same iso_tree_t as tree_read fills,
 * each file's path with the UDF names as they are recorded (in UTF-8), its size, and its extents as disc sectors.
 *
 * What it reads (ECMA-167 and OSTA UDF 2.01 to 2.60; PS3 BDs have UDF 2.50 with a Metadata Partition, others a physical partition alone):
 *   - the Anchor Volume Descriptor Pointer at sector 256, then the Main Volume Descriptor Sequence (the Reserve one when the main does not
 *     read): the Partition Descriptors (number, first sector), the Logical Volume Descriptor (2048-byte blocks, the File Set Descriptor's
 *     place, the partition maps: type 1, and type 2 "*UDF Metadata Partition" with its metadata file and mirror file);
 *   - a metadata partition's blocks through its metadata file's extents; when the metadata file, or anything read through it, does not
 *     read, all of it once more through the mirror file;
 *   - the File Set Descriptor, the root directory, and each directory's File Identifier Descriptors (deleted and parent entries left out;
 *     names in OSTA CS0, 8-bit or 16-bit UCS-2 big endian), each File Entry or Extended File Entry with its allocation descriptors (short,
 *     long or extended; continued in Allocation Extent Descriptors) or with its data in the entry itself.
 * A file whose data is in its entry has no sectors (nothing to decrypt: no extents). An extent that is not recorded has none either: it is
 * an ISO_LBA_HOLE extent, which the file reads as zeros.
 *
 * Every descriptor's tag is checked (identifier, checksum, CRC, location) and every length, count and depth is bounded: a damaged disc
 * makes udf_tree_read return 0 with the reason, never crash or hang (the helper then uses the ISO 9660 view). No console calls in here
 * (the sectors come through iso_read_fn); tested on a PC with images made by tools/ps5/host/make-test-iso.py --udf
 * (tools/ps5/tests/test-disc-helper-ps5.sh).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_UDF_TREE_H
#define PS5SX3_UDF_TREE_H

#include "iso_decrypt.h"

#include <stdarg.h>

#define UDF_MAX_DIR_BYTES (32u << 20)      /* one directory */
#define UDF_MAX_ALL_DIR_BYTES (512u << 20) /* all of them together */
enum {
    kUdfMaxMaps = 8,          /* partition maps, and partition descriptors */
    kUdfMaxRuns = 65536,      /* pieces of a metadata file */
    kUdfMaxDepth = 64,        /* folders inside each other */
    kUdfMaxEntries = 4000000, /* file identifiers of all directories together */
    kUdfMaxFiles = 2000000,
    kUdfMaxAds = 65536,       /* extents of one entry (a 64 GB file in 1 GB extents is 64) */
    kUdfMaxAeds = 8192,       /* Allocation Extent Descriptors of one entry */
    kUdfAhead = 32,           /* sectors read at once */
};

enum { UDF_PHYS = 1, UDF_META = 2 };

typedef struct {
    int metadata;            /* the volume has a metadata partition (UDF 2.50 and later) */
    int mirror;              /* its files were read through the metadata partition's mirror file */
    int reserve;             /* its volume descriptors were read from the Reserve sequence */
    unsigned dirs;           /* folders */
    unsigned embedded;       /* files whose data is in their entry */
    unsigned holes;          /* files with extents that are not recorded */
    char why[200];           /* what did not read (with `mirror`: what the metadata file did not) */
} udf_info_t;

typedef struct { uint32_t first, n, lba; } udf_run_t; /* blocks first..first+n-1 of a metadata partition are at sectors lba.. */

typedef struct {
    int kind;                /* UDF_PHYS, UDF_META; 0: a kind this reader does not know (an error only when something is in it) */
    uint16_t number;         /* the number of its Partition Descriptor (not the map's index) */
    uint32_t start, len;     /* UDF_PHYS: its first sector, its length in blocks */
    uint32_t phys;           /* UDF_META: the map of the physical partition it lies in */
    uint32_t file, mirror;   /* UDF_META: the blocks of that partition with its metadata file's entry and its mirror file's */
    udf_run_t *run;          /* UDF_META: where its blocks are */
    uint32_t nrun;
} udf_map_t;

typedef struct { uint32_t len, lbn; uint16_t pref; uint8_t type; } udf_ad_t;

typedef struct {
    uint8_t blk[2048];       /* the entry's block (data recorded in the entry is here) */
    uint32_t pref, lbn;      /* where it is */
    uint8_t ftype;           /* ICB file type: 4 directory, 5 file, 250 / 251 metadata file and its mirror */
    uint8_t adtype;          /* 0 short_ad, 1 long_ad, 2 extended_ad, 3 the data in the entry itself */
    uint64_t size;           /* information length */
    uint32_t data_off;       /* adtype 3: where the data starts in blk */
    udf_ad_t *ad;            /* the data's extents, continuations followed */
    uint32_t nad, capad;
} udf_entry_t;

typedef struct {
    int have_lvd;
    uint32_t lvd_vdsn, npd;
    uint8_t lvd[2048];
    struct { uint16_t number; uint32_t start, len, vdsn; } pd[kUdfMaxMaps];
} udf_vds_t;

typedef struct {
    iso_read_fn rd;
    iso_tree_t *t;
    udf_info_t *info;
    udf_map_t map[kUdfMaxMaps];
    uint32_t nmap;
    uint32_t fsd_pref, fsd_lbn;
    uint64_t entries, dir_bytes;
    char path[1024];         /* the folder being read, relative to the root */
    udf_vds_t vds;
    uint32_t cache_lba, cache_n;
    uint8_t blk[2048], aed[2048];
    uint8_t cache[kUdfAhead * 2048];
} udf_ctx_t;

static uint16_t udf_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint64_t udf_le64(const uint8_t *p) { return (uint64_t)le32p(p) | (uint64_t)le32p(p + 4) << 32; }

/* Keeps the first reason (what went wrong first is what to say). 0. */
static int udf_fail(udf_ctx_t *u, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int udf_fail(udf_ctx_t *u, const char *fmt, ...) {
    if (!u->info->why[0]) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(u->info->why, sizeof(u->info->why), fmt, ap);
        va_end(ap);
    }
    return 0;
}

/* CRC-ITU-T (x^16 + x^12 + x^5 + 1, from 0), as ECMA-167 3/7.2.6 has it. */
static uint16_t udf_crc(const uint8_t *p, size_t n) {
    uint16_t crc = 0;
    while (n--) {
        crc ^= (uint16_t)(*p++ << 8);
        for (int i = 0; i < 8; i++) crc = (uint16_t)(crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1);
    }
    return crc;
}

/* A descriptor's tag (ECMA-167 3/7.2): its checksum, its CRC (over as much of the descriptor as `avail` holds; one that says it is longer
 * is not checked, as Linux does) and, with `check_loc`, the block it says it is in. Its identifier, or -1. */
static int udf_tag(udf_ctx_t *u, const uint8_t *d, size_t avail, uint32_t loc, int check_loc) {
    uint8_t sum = 0;
    for (int i = 0; i < 16; i++)
        if (i != 4) sum = (uint8_t)(sum + d[i]);
    const int id = udf_le16(d);
    char where[64];
    if (check_loc) snprintf(where, sizeof(where), "at block %u", loc);
    else snprintf(where, sizeof(where), "in folder \"%.40s\"", u->path);
    if (sum != d[4]) { udf_fail(u, "descriptor %d %s: its tag checksum is wrong", id, where); return -1; }
    const uint32_t crclen = udf_le16(d + 10);
    if (crclen && 16 + (size_t)crclen <= avail && udf_crc(d + 16, crclen) != udf_le16(d + 8)) {
        udf_fail(u, "descriptor %d %s: its CRC is wrong", id, where);
        return -1;
    }
    if (check_loc && le32p(d + 12) != loc) { udf_fail(u, "descriptor %d at block %u says it is at %u", id, loc, le32p(d + 12)); return -1; }
    return id;
}

/* One sector, through a window read ahead (a folder's entries are usually in a row). `ahead`: the sectors from `lba` on that belong to the
 * same piece of the disc, which the window does not go past. */
static int udf_sector(udf_ctx_t *u, uint32_t lba, uint32_t ahead, uint8_t *out) {
    if (u->cache_n && lba >= u->cache_lba && lba - u->cache_lba < u->cache_n) {
        memcpy(out, u->cache + (size_t)(lba - u->cache_lba) * 2048, 2048);
        return 1;
    }
    uint32_t n = ahead < kUdfAhead ? ahead : kUdfAhead;
    if (n == 0) n = 1;
    u->cache_n = 0;
    if (u->rd(lba, n, u->cache) != 0) {
        if (n == 1 || u->rd(lba, 1, u->cache) != 0) return udf_fail(u, "sector %u does not read", lba);
        n = 1;
    }
    u->cache_lba = lba;
    u->cache_n = n;
    memcpy(out, u->cache, 2048);
    return 1;
}

/* Where block `lbn` of partition (map) `pref` is on the disc, and how many blocks from it are in a row there. */
static int udf_map(udf_ctx_t *u, uint32_t pref, uint32_t lbn, uint32_t *lba, uint32_t *ahead) {
    if (pref >= u->nmap) return udf_fail(u, "partition %u (the volume has %u)", pref, u->nmap);
    const udf_map_t *m = &u->map[pref];
    if (m->kind == UDF_PHYS) {
        if ((uint64_t)m->start + lbn >= 0xFFFFFF00u) return udf_fail(u, "block %u of partition %u is past any disc", lbn, pref);
        *lba = m->start + lbn;
        *ahead = lbn < m->len ? m->len - lbn : 1;
        return 1;
    }
    if (m->kind == UDF_META) {
        for (uint32_t i = 0; i < m->nrun; i++) {
            const udf_run_t *r = &m->run[i];
            if (lbn >= r->first && lbn - r->first < r->n) {
                *lba = r->lba + (lbn - r->first);
                *ahead = r->n - (lbn - r->first);
                return 1;
            }
        }
        return udf_fail(u, "block %u of the metadata partition is not in its metadata file", lbn);
    }
    return udf_fail(u, "partition %u is of a kind this reader does not know", pref);
}

static int udf_block(udf_ctx_t *u, uint32_t pref, uint32_t lbn, uint8_t *out) {
    uint32_t lba, ahead;
    return udf_map(u, pref, lbn, &lba, &ahead) && udf_sector(u, lba, ahead, out);
}

/* ---- Entries ---- */
static int udf_ad_push(udf_ctx_t *u, udf_entry_t *e, uint32_t type, uint32_t pref, uint32_t lbn, uint32_t len) {
    if (e->nad == e->capad) {
        if (e->capad >= kUdfMaxAds) return udf_fail(u, "an entry with more than %d extents", kUdfMaxAds);
        const uint32_t cap = e->capad ? e->capad * 2 : 16;
        udf_ad_t *p = (udf_ad_t *)realloc(e->ad, cap * sizeof(*p));
        if (!p) return udf_fail(u, "out of memory");
        e->ad = p;
        e->capad = cap;
    }
    udf_ad_t *a = &e->ad[e->nad++];
    a->len = len;
    a->lbn = lbn;
    a->pref = (uint16_t)pref;
    a->type = (uint8_t)type;
    return 1;
}

/* The allocation descriptors at `p` (`n` bytes) of entry `e`, and those of the Allocation Extent Descriptors they go on in. */
static int udf_ads(udf_ctx_t *u, udf_entry_t *e, const uint8_t *p, uint32_t n) {
    const uint32_t sz = e->adtype == 0 ? 8 : e->adtype == 1 ? 16 : 20;
    unsigned aeds = 0;
    while (n >= sz) {
        const uint32_t raw = le32p(p), len = raw & 0x3FFFFFFFu, type = raw >> 30;
        uint32_t lbn, pref;
        if (e->adtype == 0) { lbn = le32p(p + 4); pref = e->pref; }       /* short_ad: in the entry's partition */
        else if (e->adtype == 1) { lbn = le32p(p + 4); pref = udf_le16(p + 8); }
        else { lbn = le32p(p + 12); pref = udf_le16(p + 16); }           /* extended_ad */
        p += sz;
        n -= sz;
        if (len == 0) break; /* the end of the list */
        if (type == 3) {
            /* the list goes on in an Allocation Extent Descriptor (one block) */
            if (++aeds > kUdfMaxAeds) return udf_fail(u, "an entry with more than %d allocation extents", kUdfMaxAeds);
            if (!udf_block(u, pref, lbn, u->aed)) return 0;
            if (udf_tag(u, u->aed, 2048, lbn, 1) != 258) return udf_fail(u, "no allocation extent descriptor at block %u of partition %u", lbn, pref);
            const uint32_t l = le32p(u->aed + 20);
            if (l > 2048 - 24 || 24 + l > len) return udf_fail(u, "the allocation extent descriptor at block %u runs past its block", lbn);
            p = u->aed + 24;
            n = l;
            continue;
        }
        if (!udf_ad_push(u, e, type, pref, lbn, len)) return 0;
    }
    return 1;
}

/* The File Entry or Extended File Entry at block `lbn` of partition `pref` (through Indirect Entries), with its extents. */
static int udf_entry(udf_ctx_t *u, uint32_t pref, uint32_t lbn, udf_entry_t *e) {
    e->nad = 0;
    for (int hop = 0;; hop++) {
        if (!udf_block(u, pref, lbn, e->blk)) return 0;
        const int id = udf_tag(u, e->blk, 2048, lbn, 1);
        if (id == 261 || id == 266) break;
        if (id == 259 && hop < 8) { /* an Indirect Entry (ICB strategy 4096): the entry is where it points */
            lbn = le32p(e->blk + 40);
            pref = udf_le16(e->blk + 44);
            continue;
        }
        if (id >= 0) udf_fail(u, "block %u of partition %u: descriptor %d where a file entry should be", lbn, pref, id);
        return 0;
    }
    const uint8_t *b = e->blk;
    const int ext = udf_le16(b) == 266;
    const uint32_t base = ext ? 216 : 176;
    const uint32_t lea = le32p(b + (ext ? 208 : 168)), lad = le32p(b + (ext ? 212 : 172));
    if (lea > 2048 - base || lad > 2048 - base - lea) return udf_fail(u, "the entry at block %u of partition %u runs past its block", lbn, pref);
    const uint16_t strategy = udf_le16(b + 20);
    if (strategy != 4 && strategy != 4096) return udf_fail(u, "the entry at block %u of partition %u: ICB strategy %u", lbn, pref, strategy);
    e->pref = pref;
    e->lbn = lbn;
    e->ftype = b[27];
    e->adtype = (uint8_t)(udf_le16(b + 34) & 7);
    e->size = udf_le64(b + 56);
    e->data_off = base + lea;
    if (e->adtype == 3) {
        if (e->size > lad) return udf_fail(u, "the entry at block %u of partition %u holds %u bytes of its %llu", lbn, pref, lad, (unsigned long long)e->size);
        return 1;
    }
    if (e->adtype > 2) return udf_fail(u, "the entry at block %u of partition %u: allocation descriptors of type %u", lbn, pref, e->adtype);
    return udf_ads(u, e, b + base + lea, lad);
}

/* ---- Files and folders ---- */

/* Recorded data of partition `pref` from block `lbn` on, as extents of disc sectors (a metadata partition's blocks may lie in pieces). */
static int udf_extent(udf_ctx_t *u, iso_file_t *f, uint32_t pref, uint32_t lbn, uint64_t bytes) {
    while (bytes) {
        if (pref >= u->nmap) return udf_fail(u, "%s: an extent in partition %u (the volume has %u)", u->path, pref, u->nmap);
        uint64_t take = bytes;
        uint32_t lba, ahead;
        if (u->map[pref].kind == UDF_PHYS) {
            if ((uint64_t)u->map[pref].start + lbn + (bytes + 2047) / 2048 >= 0xFFFFFF00u) return udf_fail(u, "%s: sectors past any disc", u->path);
            lba = u->map[pref].start + lbn;
        } else {
            if (!udf_map(u, pref, lbn, &lba, &ahead)) return 0;
            if ((uint64_t)ahead * 2048 < take) take = (uint64_t)ahead * 2048;
        }
        if (!tree_add_ext(u->t, lba, take)) return udf_fail(u, "out of memory");
        f->next++;
        bytes -= take;
        lbn += (uint32_t)(take / 2048);
    }
    return 1;
}

static int udf_file(udf_ctx_t *u, const udf_entry_t *e) {
    iso_tree_t *t = u->t;
    if (t->nfile >= (size_t)kUdfMaxFiles) return udf_fail(u, "more than %d files", kUdfMaxFiles);
    if (e->size > (1ull << 50)) return udf_fail(u, "%s: %llu bytes", u->path, (unsigned long long)e->size);
    if (t->nfile == t->capfile) {
        const size_t cap = t->capfile ? t->capfile * 2 : 512;
        iso_file_t *p = (iso_file_t *)realloc(t->file, cap * sizeof(*p));
        if (!p) return udf_fail(u, "out of memory");
        t->file = p;
        t->capfile = cap;
    }
    iso_file_t *f = &t->file[t->nfile];
    memset(f, 0, sizeof(*f));
    f->ext0 = (uint32_t)t->next;
    f->size = e->size;
    int hole = 0;
    if (e->adtype != 3) {
        uint64_t left = e->size;
        for (uint32_t i = 0; i < e->nad && left; i++) {
            const udf_ad_t *a = &e->ad[i];
            const uint64_t bytes = a->len < left ? a->len : left;
            if (bytes < left && (a->len & 2047)) return udf_fail(u, "%s: an extent of %u bytes before its end", u->path, a->len);
            if (a->type != 0) { /* not recorded: no sectors, zeros */
                if (!tree_add_ext(t, ISO_LBA_HOLE, bytes)) return udf_fail(u, "out of memory");
                f->next++;
                hole = 1;
            } else if (!udf_extent(u, f, a->pref, a->lbn, bytes)) {
                return 0;
            }
            left -= bytes;
        }
        if (left) return udf_fail(u, "%s: its extents hold %llu of its %llu bytes", u->path, (unsigned long long)(e->size - left), (unsigned long long)e->size);
    }
    f->path = strdup(u->path);
    if (!f->path) return udf_fail(u, "out of memory");
    t->nfile++;
    if (e->adtype == 3) {
        u->info->embedded++;
        /* version 16: where its data is (a disc read without the PS5's mount, a USB drive's, copies it from there) */
        uint32_t lba = 0, ahead = 0;
        char keep[sizeof(u->info->why)];
        memcpy(keep, u->info->why, sizeof(keep));
        if (e->data_off + e->size <= 2048 && udf_map(u, e->pref, e->lbn, &lba, &ahead)) {
            f->inl_lba = lba;
            f->inl_off = e->data_off;
        }
        memcpy(u->info->why, keep, sizeof(keep)); /* (not an error of the disc's table: the file is only not read from there) */
    }
    if (hole) u->info->holes++;
    return 1;
}

/* Version 16: the folder u->path has nothing in it: it goes in the table's empty folders (iso_tree_t.edir), since no file's path names it. */
static int udf_empty_dir(udf_ctx_t *u) {
    iso_tree_t *t = u->t;
    if (t->nedir >= (size_t)kUdfMaxFiles) return udf_fail(u, "more than %d empty folders", kUdfMaxFiles);
    if (t->nedir == t->capedir) {
        const size_t cap = t->capedir ? t->capedir * 2 : 16;
        char **p = (char **)realloc(t->edir, cap * sizeof(*p));
        if (!p) return udf_fail(u, "out of memory");
        t->edir = p;
        t->capedir = cap;
    }
    char *path = strdup(u->path);
    if (!path) return udf_fail(u, "out of memory");
    t->edir[t->nedir++] = path;
    return 1;
}

/* An OSTA CS0 name (UDF 2.1.1: compression 8, one byte a character; 16, UCS-2 big endian) in UTF-8. 0 when it is none. */
static int udf_name(const uint8_t *id, uint32_t n, char *out, size_t max) {
    if (n < 2 || (id[0] != 8 && id[0] != 16) || (id[0] == 16 && (n - 1) % 2)) return 0;
    size_t o = 0;
    for (uint32_t i = 1; i < n;) {
        uint32_t cp;
        if (id[0] == 8) {
            cp = id[i++];
        } else {
            cp = (uint32_t)id[i] << 8 | id[i + 1];
            i += 2;
            if (cp >= 0xDC00 && cp < 0xE000) return 0;
            if (cp >= 0xD800 && cp < 0xDC00) { /* a pair (UTF-16) */
                if (i + 1 >= n) return 0;
                const uint32_t lo = (uint32_t)id[i] << 8 | id[i + 1];
                if (lo < 0xDC00 || lo >= 0xE000) return 0;
                i += 2;
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
        }
        if (cp == 0 || cp == '/' || o + 5 > max) return 0;
        if (cp < 0x80) {
            out[o++] = (char)cp;
        } else if (cp < 0x800) {
            out[o++] = (char)(0xC0 | cp >> 6);
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[o++] = (char)(0xE0 | cp >> 12);
            out[o++] = (char)(0x80 | (cp >> 6 & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char)(0xF0 | cp >> 18);
            out[o++] = (char)(0x80 | (cp >> 12 & 0x3F));
            out[o++] = (char)(0x80 | (cp >> 6 & 0x3F));
            out[o++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[o] = 0;
    return strcmp(out, ".") != 0 && strcmp(out, "..") != 0;
}

/* A folder's data: its File Identifier Descriptors. */
static int udf_dir_data(udf_ctx_t *u, const udf_entry_t *e, uint8_t *d, size_t size) {
    size_t off = 0;
    for (uint32_t i = 0; i < e->nad && off < size; i++) {
        const udf_ad_t *a = &e->ad[i];
        const size_t bytes = a->len < size - off ? a->len : size - off;
        if (bytes < size - off && (a->len & 2047)) return udf_fail(u, "%s: an extent of %u bytes before its end", u->path, a->len);
        if (a->type != 0) return udf_fail(u, "%s: a folder whose data is not recorded", u->path);
        if ((uint64_t)a->lbn + (bytes + 2047) / 2048 > 0xFFFFFFFFu) return udf_fail(u, "%s: blocks past the partition", u->path);
        for (size_t b = 0; b < bytes; b += 2048) {
            if (!udf_block(u, a->pref, a->lbn + (uint32_t)(b / 2048), u->blk)) return 0;
            memcpy(d + off + b, u->blk, bytes - b < 2048 ? bytes - b : 2048);
        }
        off += bytes;
    }
    if (off < size) return udf_fail(u, "%s: its extents hold %zu of its %zu bytes", u->path, off, size);
    return 1;
}

static int udf_dir(udf_ctx_t *u, const udf_entry_t *e, int depth) {
    if (depth > kUdfMaxDepth) return udf_fail(u, "%s: folders more than %d deep", u->path, kUdfMaxDepth);
    if (e->size > UDF_MAX_DIR_BYTES || u->dir_bytes + e->size > UDF_MAX_ALL_DIR_BYTES)
        return udf_fail(u, "%s: a folder of %llu bytes", u->path, (unsigned long long)e->size);
    u->dir_bytes += e->size;
    u->info->dirs++;
    const size_t size = (size_t)e->size;
    uint8_t *d = (uint8_t *)malloc(size ? size : 1);
    udf_entry_t *c = (udf_entry_t *)calloc(1, sizeof(*c));
    int ok = d && c ? 1 : udf_fail(u, "out of memory");
    if (ok && e->adtype == 3) memcpy(d, e->blk + e->data_off, size);
    else if (ok) ok = udf_dir_data(u, e, d, size);
    const size_t plen = strlen(u->path);
    size_t pos = 0;
    unsigned children = 0; /* its files and folders (version 16: an empty folder is recorded, iso_tree_t.edir) */
    while (ok && pos < size) {
        const uint8_t *f = d + pos;
        if (size - pos < 38) { ok = udf_fail(u, "%s: a file identifier cut off at byte %zu", u->path, pos); break; }
        const uint32_t lfi = f[19], liu = udf_le16(f + 36);
        const size_t flen = (38 + (size_t)liu + lfi + 3) & ~(size_t)3;
        if (flen > size - pos) { ok = udf_fail(u, "%s: a file identifier cut off at byte %zu", u->path, pos); break; }
        if (udf_tag(u, f, flen, 0, 0) != 257) { ok = udf_fail(u, "%s: no file identifier at byte %zu", u->path, pos); break; }
        pos += flen;
        if (++u->entries > (uint64_t)kUdfMaxEntries) { ok = udf_fail(u, "more than %d file identifiers", kUdfMaxEntries); break; }
        const uint8_t chars = f[18];
        if (chars & 0x1C) continue; /* deleted (4), the parent (8), a stream's (16): not a file of the folder */
        char name[800];
        if (!udf_name(f + 38 + liu, lfi, name, sizeof(name))) { ok = udf_fail(u, "%s: a name that is not OSTA CS0 (%u bytes)", u->path, lfi); break; }
        if (plen + 1 + strlen(name) >= sizeof(u->path)) { ok = udf_fail(u, "%s: a path longer than %zu bytes", u->path, sizeof(u->path) - 1); break; }
        snprintf(u->path + plen, sizeof(u->path) - plen, "%s%s", plen ? "/" : "", name);
        ok = udf_entry(u, udf_le16(f + 28), le32p(f + 24), c);
        if (ok && (chars & 2) && c->ftype != 4) ok = udf_fail(u, "%s: a folder whose entry is of type %u", u->path, c->ftype);
        else if (ok && !(chars & 2) && c->ftype != 5) ok = udf_fail(u, "%s: an entry of type %u", u->path, c->ftype);
        else if (ok) ok = (chars & 2) ? udf_dir(u, c, depth + 1) : udf_file(u, c);
        if (ok) u->path[plen] = 0; /* (on failure the path stays: the reason names it) */
        children++;
    }
    if (ok && !children && plen) ok = udf_empty_dir(u);
    if (c) free(c->ad);
    free(c);
    free(d);
    return ok;
}

/* ---- The volume ---- */

/* A Volume Descriptor Sequence: its Partition Descriptors and its Logical Volume Descriptor (of each, the one with the highest Volume
 * Descriptor Sequence Number). */
static int udf_vds(udf_ctx_t *u, uint32_t loc, uint32_t len) {
    udf_vds_t *v = &u->vds;
    memset(v, 0, sizeof(*v));
    uint32_t n = len / 2048 < 256 ? len / 2048 : 256, hops = 0, reads = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (++reads > 1024 || (uint64_t)loc + i >= 0xFFFFFF00u) return udf_fail(u, "the volume descriptor sequence at sector %u does not end", loc);
        if (!udf_sector(u, loc + i, n - i, u->blk)) return 0;
        const uint8_t *b = u->blk;
        if (udf_le16(b) == 0) break; /* an unrecorded sector ends it */
        const int id = udf_tag(u, b, 2048, loc + i, 1);
        if (id < 0) return 0;
        if (id == 8) break; /* the Terminating Descriptor */
        if (id == 1 || id == 4 || id == 7) continue; /* primary volume, implementation use, unallocated space */
        if (id == 3) { /* a Volume Descriptor Pointer: the sequence goes on elsewhere */
            if (++hops > 8) return udf_fail(u, "volume descriptor pointers in a loop");
            loc = le32p(b + 24);
            n = le32p(b + 20) / 2048 < 256 ? le32p(b + 20) / 2048 : 256;
            i = (uint32_t)-1;
            continue;
        }
        if (id == 5) {
            const uint32_t vdsn = le32p(b + 16);
            const uint16_t num = udf_le16(b + 22);
            uint32_t k = 0;
            while (k < v->npd && v->pd[k].number != num) k++;
            if (k == v->npd) {
                if (v->npd == kUdfMaxMaps) return udf_fail(u, "more than %d partition descriptors", kUdfMaxMaps);
                v->npd++;
            } else if (vdsn < v->pd[k].vdsn) {
                continue;
            }
            v->pd[k].number = num;
            v->pd[k].vdsn = vdsn;
            v->pd[k].start = le32p(b + 188);
            v->pd[k].len = le32p(b + 192);
            continue;
        }
        if (id == 6) {
            if (!v->have_lvd || le32p(b + 16) >= v->lvd_vdsn) {
                memcpy(v->lvd, b, 2048);
                v->lvd_vdsn = le32p(b + 16);
                v->have_lvd = 1;
            }
            continue;
        }
        return udf_fail(u, "descriptor %d in the volume descriptor sequence (sector %u)", id, loc + i);
    }
    if (!v->have_lvd || !v->npd) return udf_fail(u, "the volume descriptor sequence at sector %u has no %s", loc, v->have_lvd ? "partition" : "logical volume");
    return 1;
}

static int udf_volume(udf_ctx_t *u) {
    if (!udf_sector(u, 256, 1, u->blk)) return 0;
    if (udf_tag(u, u->blk, 2048, 256, 1) != 2) return udf_fail(u, "no anchor volume descriptor pointer at sector 256");
    const uint32_t mlen = le32p(u->blk + 16), mloc = le32p(u->blk + 20), rlen = le32p(u->blk + 24), rloc = le32p(u->blk + 28);
    if (!udf_vds(u, mloc, mlen)) {
        if (!udf_vds(u, rloc, rlen)) return 0;
        u->info->reserve = 1;
    }
    const uint8_t *l = u->vds.lvd;
    if (le32p(l + 212) != 2048) return udf_fail(u, "logical blocks of %u bytes", le32p(l + 212));
    const uint32_t mtl = le32p(l + 264), npm = le32p(l + 268);
    if (mtl > 2048 - 440 || npm == 0 || npm > kUdfMaxMaps) return udf_fail(u, "%u partition maps in %u bytes", npm, mtl);
    uint32_t off = 0;
    for (uint32_t i = 0; i < npm; i++) {
        const uint8_t *m = l + 440 + off;
        if (off + 2 > mtl || m[1] < 2 || off + m[1] > mtl) return udf_fail(u, "partition map %u runs past the map table", i);
        udf_map_t *p = &u->map[i];
        if (m[0] == 1 && m[1] == 6) {
            p->kind = UDF_PHYS;
            p->number = udf_le16(m + 4);
        } else if (m[0] == 2 && m[1] == 64) {
            if (memcmp(m + 5, "*UDF Metadata Partition", 23) == 0) {
                p->kind = UDF_META;
                p->number = udf_le16(m + 38);
                p->file = le32p(m + 40);
                p->mirror = le32p(m + 44);
                u->info->metadata = 1;
            } /* (else a virtual or a sparable partition, of written discs: an error only when something is in it) */
        } else {
            return udf_fail(u, "partition map %u is of type %u, %u bytes", i, m[0], m[1]);
        }
        off += m[1];
    }
    u->nmap = npm;
    for (uint32_t i = 0; i < npm; i++) { /* maps name partitions by their descriptors' numbers */
        udf_map_t *p = &u->map[i];
        if (p->kind == UDF_PHYS) {
            uint32_t k = 0;
            while (k < u->vds.npd && u->vds.pd[k].number != p->number) k++;
            if (k == u->vds.npd) return udf_fail(u, "partition map %u: no descriptor of partition %u", i, p->number);
            p->start = u->vds.pd[k].start;
            p->len = u->vds.pd[k].len;
        }
    }
    for (uint32_t i = 0; i < npm; i++) {
        udf_map_t *p = &u->map[i];
        if (p->kind != UDF_META) continue;
        uint32_t k = 0;
        while (k < npm && !(u->map[k].kind == UDF_PHYS && u->map[k].number == p->number)) k++;
        if (k == npm) return udf_fail(u, "the metadata partition is in partition %u, which no map has", p->number);
        p->phys = k;
    }
    u->fsd_lbn = le32p(l + 252);
    u->fsd_pref = udf_le16(l + 256);
    return 1;
}

/* A metadata partition's blocks: where its metadata file's extents are (or its mirror file's). */
static int udf_metadata(udf_ctx_t *u, udf_map_t *m, int mirror) {
    free(m->run);
    m->run = NULL;
    m->nrun = 0;
    udf_entry_t *e = (udf_entry_t *)calloc(1, sizeof(*e));
    if (!e) return udf_fail(u, "out of memory");
    int ok = udf_entry(u, m->phys, mirror ? m->mirror : m->file, e);
    if (ok && e->ftype != (mirror ? 251 : 250)) ok = udf_fail(u, "the metadata %sfile's entry is of type %u", mirror ? "mirror " : "", e->ftype);
    if (ok && e->adtype == 3) ok = udf_fail(u, "a metadata file in its entry");
    if (ok && !(m->run = (udf_run_t *)calloc(e->nad ? e->nad : 1, sizeof(udf_run_t)))) ok = udf_fail(u, "out of memory");
    uint64_t first = 0, left = e->size;
    for (uint32_t i = 0; ok && i < e->nad && left; i++) {
        const udf_ad_t *a = &e->ad[i];
        const uint64_t bytes = a->len < left ? a->len : left, nb = (bytes + 2047) / 2048;
        if (bytes < left && (a->len & 2047)) { ok = udf_fail(u, "the metadata file: an extent of %u bytes", a->len); break; }
        if (first + nb > 0xFFFFFFFFu || m->nrun >= (uint32_t)kUdfMaxRuns) { ok = udf_fail(u, "the metadata file: too long"); break; }
        if (a->type == 0) {
            if (a->pref >= u->nmap || u->map[a->pref].kind != UDF_PHYS) { ok = udf_fail(u, "the metadata file: an extent in partition %u", a->pref); break; }
            const udf_map_t *pm = &u->map[a->pref];
            if ((uint64_t)pm->start + a->lbn + nb >= 0xFFFFFF00u) { ok = udf_fail(u, "the metadata file: sectors past any disc"); break; }
            udf_run_t *r = &m->run[m->nrun++];
            r->first = (uint32_t)first;
            r->n = (uint32_t)nb;
            r->lba = pm->start + a->lbn;
        }
        first += nb;
        left -= bytes;
    }
    free(e->ad);
    free(e);
    return ok;
}

/* The metadata partitions' blocks, the File Set Descriptor and every file under its root. */
static int udf_files(udf_ctx_t *u, int mirror) {
    for (uint32_t i = 0; i < u->nmap; i++)
        if (u->map[i].kind == UDF_META && !udf_metadata(u, &u->map[i], mirror)) return 0;
    if (!udf_block(u, u->fsd_pref, u->fsd_lbn, u->blk)) return 0;
    const int id = udf_tag(u, u->blk, 2048, u->fsd_lbn, 1);
    if (id != 256) return id < 0 ? 0 : udf_fail(u, "block %u of partition %u: descriptor %d where the file set descriptor should be", u->fsd_lbn, u->fsd_pref, id);
    const uint32_t root_lbn = le32p(u->blk + 404), root_pref = udf_le16(u->blk + 408);
    udf_entry_t *e = (udf_entry_t *)calloc(1, sizeof(*e));
    if (!e) return udf_fail(u, "out of memory");
    u->path[0] = 0;
    int ok = udf_entry(u, root_pref, root_lbn, e);
    if (ok && e->ftype != 4) ok = udf_fail(u, "the root is an entry of type %u", e->ftype);
    if (ok) ok = udf_dir(u, e, 0);
    free(e->ad);
    free(e);
    return ok;
}

/* Reads the disc's UDF file table into `t` (as tree_read does its ISO 9660 one). 1 on success; 0 with info->why saying what did not read. */
ISO_UNUSED static int udf_tree_read(iso_tree_t *t, iso_read_fn rd, udf_info_t *info) {
    memset(t, 0, sizeof(*t));
    memset(info, 0, sizeof(*info));
    udf_ctx_t *u = (udf_ctx_t *)calloc(1, sizeof(*u));
    if (!u) {
        snprintf(info->why, sizeof(info->why), "out of memory");
        return 0;
    }
    u->rd = rd;
    u->t = t;
    u->info = info;
    const int volume = udf_volume(u);
    int ok = volume && udf_files(u, 0);
    if (!ok && volume) {
        int mirror = 0;
        for (uint32_t i = 0; i < u->nmap; i++)
            if (u->map[i].kind == UDF_META && u->map[i].mirror != 0xFFFFFFFFu && u->map[i].mirror != u->map[i].file) mirror = 1;
        if (mirror) {
            tree_free(t);
            info->dirs = info->embedded = info->holes = 0;
            u->entries = u->dir_bytes = 0;
            ok = udf_files(u, 1);
            info->mirror = ok;
        }
    }
    for (uint32_t i = 0; i < kUdfMaxMaps; i++) free(u->map[i].run);
    free(u);
    if (!ok) tree_free(t);
    else if (!info->mirror) info->why[0] = 0;
    return ok;
}

#endif
