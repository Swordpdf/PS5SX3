/* PS5SX3 Helper: decrypting a copy of a PS3 disc's files in place.
 *
 * The PS5 shows an encrypted PS3 disc's files as they sit on the disc, so a copy of them is ciphertext. The disc's sectors are encrypted
 * region by region (AES-128-CBC, one CBC chain per 2048-byte sector, the IV being the sector number); the key is the disc's .dkey.
 * Given the disc's layout (read from the disc itself) and the key, every file of such a copy can be turned back into what the game
 * expects, without reading the whole disc again. Same scheme as RPCS3's Loader/ISO.cpp.
 *
 * No console calls in here (the helper passes in how to read raw sectors and how to report), so it is tested on a PC with a made-up
 * image (tools/ps5/tests/test-disc-helper-ps5.sh).
 *
 * PS5SX3 TB10 (from the 2026-10-12 disc daemon, which decrypted Gran Turismo 5 EU on a console):
 *   - a run that is cut off (power, the disc taken out, a new copy of the helper) can be taken up again at any point: a file is decrypted
 *     into <file>.dec, synced, written into the done list, and only then renamed over the ciphertext. A done file whose .dec is still there
 *     is renamed when the plan is made; a .dec of a file that is not done is a piece of a cut-off run and is removed.
 *   - the key is checked against the disc's own sector of EBOOT.BIN (not the copy's, which may be decrypted already), and a game whose
 *     executable is a plain ELF (homebrew, the host tests) counts as well as a SELF.
 *   - the progress goes to a callback with the caller's pointer (no globals).
 * The second TB10 helper: the table is the disc's UDF view, the names the copy has (udf_tree.h); this file's tree_read (ISO 9660) is what
 * is left when that does not read, and copy_reconcile finds the copied files whose names its level-2 spelling does not match. A file is
 * looked for in the done list without regard to case.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_ISO_DECRYPT_H
#define PS5SX3_ISO_DECRYPT_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* ---- AES-128 decryption (AES-NI: the PS5's CPU has it) ---- */
#define ISO_AES __attribute__((target("aes,sse2")))

typedef struct { __m128i rk[11]; } aes_dec_t;

ISO_AES static inline __m128i aes_expand_step(__m128i k, __m128i gen) {
    gen = _mm_shuffle_epi32(gen, 0xff);
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
    k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
    return _mm_xor_si128(k, gen);
}

ISO_AES static void aes_dec_init(aes_dec_t *c, const uint8_t key[16]) {
    __m128i e[11];
    e[0] = _mm_loadu_si128((const __m128i *)key);
#define ISO_EXP(i, rc) e[i] = aes_expand_step(e[(i) - 1], _mm_aeskeygenassist_si128(e[(i) - 1], rc))
    ISO_EXP(1, 0x01); ISO_EXP(2, 0x02); ISO_EXP(3, 0x04); ISO_EXP(4, 0x08); ISO_EXP(5, 0x10);
    ISO_EXP(6, 0x20); ISO_EXP(7, 0x40); ISO_EXP(8, 0x80); ISO_EXP(9, 0x1b); ISO_EXP(10, 0x36);
#undef ISO_EXP
    c->rk[0] = e[10];
    for (int i = 1; i < 10; i++) c->rk[i] = _mm_aesimc_si128(e[10 - i]);
    c->rk[10] = e[0];
}

/* CBC decrypt `len` bytes (a multiple of 16); in and out may be the same buffer. */
ISO_AES static void aes_cbc_dec(const aes_dec_t *c, const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t len) {
    __m128i prev = _mm_loadu_si128((const __m128i *)iv);
    for (size_t o = 0; o < len; o += 16) {
        const __m128i ct = _mm_loadu_si128((const __m128i *)(in + o));
        __m128i x = _mm_xor_si128(ct, c->rk[0]);
        for (int r = 1; r < 10; r++) x = _mm_aesdec_si128(x, c->rk[r]);
        x = _mm_aesdeclast_si128(x, c->rk[10]);
        _mm_storeu_si128((__m128i *)(out + o), _mm_xor_si128(x, prev));
        prev = ct;
    }
}

/* One disc sector: IV = 12 zero bytes + the sector number, big endian. */
static void iso_dec_sector(const aes_dec_t *c, uint32_t lba, const uint8_t *in, uint8_t *out) {
    uint8_t iv[16] = {0};
    iv[12] = (uint8_t)(lba >> 24); iv[13] = (uint8_t)(lba >> 16); iv[14] = (uint8_t)(lba >> 8); iv[15] = (uint8_t)lba;
    aes_cbc_dec(c, iv, in, out, 2048);
}

/* What a game's executable starts with once it is readable: a SELF ("SCE\0", every disc), or an ELF (homebrew, the host tests). */
static int iso_plain_executable(const uint8_t *b, size_t n) {
    return n >= 4 && ((b[0] == 'S' && b[1] == 'C' && b[2] == 'E' && b[3] == 0) || (b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F'));
}

/* ---- The disc: regions and files ---- */
typedef struct {
    uint32_t n;                 /* regions (2 * count - 1) */
    uint32_t first[255], last[255];  /* in sectors, inclusive */
} regions_t;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32p(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Sector 0 of the disc: region count, then the region borders. Even regions are plain, odd ones encrypted (as RPCS3 reads them). */
static int regions_parse(const uint8_t *sec0, regions_t *r) {
    const uint32_t count = be32(sec0);
    if (count < 1 || count > 127) return 0;
    r->n = count * 2 - 1;
    for (uint32_t i = 0; i < r->n; i++) {
        const uint32_t word = be32(sec0 + 12 + 4 * i);
        r->last[i] = word - (i & 1u);
        r->first[i] = i == 0 ? 0 : r->last[i - 1] + 1;
    }
    return 1;
}

static int sector_encrypted(const regions_t *r, uint32_t lba) {
    for (uint32_t i = 1; i < r->n; i += 2)
        if (lba >= r->first[i] && lba <= r->last[i]) return 1;
    return 0;
}

/* An extent with no sectors on the disc: UDF's "not recorded" (udf_tree.h). The file reads as zeros there; nothing to decrypt. */
#define ISO_LBA_HOLE 0xFFFFFFFEu
/* (functions some of the programs that include this do not use) */
#define ISO_UNUSED __attribute__((unused))

typedef struct { uint32_t lba; uint64_t size; } iso_ext_t;
typedef struct {
    char *path;          /* relative to the disc's root, no leading slash */
    uint32_t ext0, next; /* its extents in iso_tree_t.ext */
    uint64_t size;
    int open;            /* last record had "more extents" */
    uint32_t inl_lba, inl_off; /* version 16: a UDF file whose data is in its entry (no extents): the entry's sector and where the data
                                * starts in it (0, 0: none; udf_tree.h) */
} iso_file_t;
typedef struct {
    iso_file_t *file; size_t nfile, capfile;
    iso_ext_t *ext;   size_t next, capext;
    /* Version 16: the folders with nothing in them (UDF view only: udf_tree.h), relative to the disc's root. A file's path names the
     * folders it is in; an empty folder is named by nothing else, and a game may look for one (Prince of Persia: PS3_GAME/USRDIR/POP0_ISO,
     * which it stats, and ends when it is not there). */
    char **edir;      size_t nedir, capedir;
} iso_tree_t;

/* How the helper reads raw sectors of the disc: 0 on success. */
typedef int (*iso_read_fn)(uint32_t lba, uint32_t count, uint8_t *buf);

static void tree_free(iso_tree_t *t) {
    for (size_t i = 0; i < t->nfile; i++) free(t->file[i].path);
    for (size_t i = 0; i < t->nedir; i++) free(t->edir[i]);
    free(t->file); free(t->ext); free(t->edir);
    memset(t, 0, sizeof(*t));
}

static int tree_add_ext(iso_tree_t *t, uint32_t lba, uint64_t size) {
    if (t->next == t->capext) {
        const size_t cap = t->capext ? t->capext * 2 : 1024;
        iso_ext_t *p = (iso_ext_t *)realloc(t->ext, cap * sizeof(*p));
        if (!p) return 0;
        t->ext = p; t->capext = cap;
    }
    t->ext[t->next].lba = lba; t->ext[t->next].size = size; t->next++;
    return 1;
}

static int tree_dir(iso_tree_t *t, iso_read_fn rd, uint32_t lba, uint32_t size, const char *prefix, int depth) {
    if (depth > 24 || size == 0 || size > (32u << 20)) return 0;
    const uint32_t nsec = (size + 2047) / 2048;
    uint8_t *buf = (uint8_t *)malloc((size_t)nsec * 2048);
    if (!buf) return 0;
    for (uint32_t s = 0; s < nsec; s += 32) {
        const uint32_t n = nsec - s < 32 ? nsec - s : 32;
        if (rd(lba + s, n, buf + (size_t)s * 2048) != 0) { free(buf); return 0; }
    }
    int ok = 1;
    size_t pos = 0;
    while (ok && pos < size) {
        const uint8_t len = buf[pos];
        if (len == 0) { pos = (pos / 2048 + 1) * 2048; continue; }
        if (len < 34 || pos + len > (size_t)nsec * 2048) { ok = 0; break; }
        const uint8_t *r = buf + pos;
        pos += len;
        const uint8_t nl = r[32];
        if (33u + nl > len) { ok = 0; break; }
        if (nl == 1 && (r[33] == 0 || r[33] == 1)) continue; /* . and .. */
        char name[256];
        memcpy(name, r + 33, nl);
        name[nl] = 0;
        size_t L = strlen(name);
        if (L >= 2 && name[L - 2] == ';' && name[L - 1] == '1') name[L -= 2] = 0;
        if (L > 1 && name[L - 1] == '.') name[--L] = 0;
        if (!L || strchr(name, '/') || !strcmp(name, "..")) { ok = 0; break; }
        char path[1024];
        snprintf(path, sizeof(path), "%s%s%s", prefix, prefix[0] ? "/" : "", name);
        const uint32_t elba = le32p(r + 2), esize = le32p(r + 10);
        const uint8_t flags = r[25];
        if (flags & 2) {
            ok = tree_dir(t, rd, elba, esize, path, depth + 1);
            continue;
        }
        /* a further extent of the file just before (same name, that one had "more extents") */
        if (t->nfile && t->file[t->nfile - 1].open && !strcmp(t->file[t->nfile - 1].path, path)) {
            iso_file_t *f = &t->file[t->nfile - 1];
            if (!tree_add_ext(t, elba, esize)) { ok = 0; break; }
            f->next++; f->size += esize; f->open = (flags & 0x80) != 0;
            continue;
        }
        if (t->nfile == t->capfile) {
            const size_t cap = t->capfile ? t->capfile * 2 : 512;
            iso_file_t *p = (iso_file_t *)realloc(t->file, cap * sizeof(*p));
            if (!p) { ok = 0; break; }
            t->file = p; t->capfile = cap;
        }
        iso_file_t *f = &t->file[t->nfile];
        f->path = strdup(path);
        f->ext0 = (uint32_t)t->next; f->next = 1; f->size = esize; f->open = (flags & 0x80) != 0; f->inl_lba = f->inl_off = 0;
        if (!f->path || !tree_add_ext(t, elba, esize)) { free(f->path); ok = 0; break; }
        t->nfile++;
    }
    free(buf);
    return ok;
}

/* Reads the ISO 9660 tree from the volume descriptor at sector 16. */
static int tree_read(iso_tree_t *t, iso_read_fn rd) {
    uint8_t pvd[2048];
    memset(t, 0, sizeof(*t));
    if (rd(16, 1, pvd) != 0) return 0;
    if (pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) return 0;
    const uint8_t *root = pvd + 156;
    if (!tree_dir(t, rd, le32p(root + 2), le32p(root + 10), "", 0)) { tree_free(t); return 0; }
    return 1;
}

/* ---- Decrypting the copy ---- */

/* The copy's path for a disc path. The PS5 shows some names in lower case, so each part is matched without regard to case. 1 when it exists. */
static int copy_path(const char *dir, const char *rel, char *out, size_t max) {
    snprintf(out, max, "%s", dir);
    const char *p = rel;
    while (*p) {
        const char *e = strchr(p, '/');
        const size_t L = e ? (size_t)(e - p) : strlen(p);
        char part[300];
        if (L == 0 || L >= sizeof(part)) return 0;
        memcpy(part, p, L);
        part[L] = 0;
        char cand[1400];
        struct stat st;
        snprintf(cand, sizeof(cand), "%s/%s", out, part);
        if (stat(cand, &st) != 0) {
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

/* ---- A copied file whose name is not the table's ----
 * The copy has the names of the PS5's mount of the disc (its UDF view). A table read from the ISO 9660 view has the level-2 spelling of
 * some of them: upper case, each character other than A-Z, 0-9, '_' and '.' a '_', cut short (Dragon Ball: Raging Blast 2's
 * c_Pin001-003.m2v is C_PIN001_003.M2V there, st_pack_battle_character_pt_ps3.afs is ST_PACK_BATTLE_CHARACTER_PT_PS). A table read from
 * the UDF view has the disc's own names, but a name with characters beyond ASCII may come out otherwise on the mount (Latin-1 bytes, '?'
 * for a character that does not fit). copy_reconcile finds such a file: in the same folder (each folder found the same way), the one
 * entry whose name stands for the table's and whose size is the table's. */
enum { NAME_ISO9660 = 1, NAME_UDF = 2 };

/* `name` as ISO 9660 level 2 writes it, a character at a time (a UTF-8 sequence is one): A-Z 0-9 _ . kept (a-z made upper case), the
 * others '_'. */
static void name_key_iso(const char *name, char *out, size_t max) {
    size_t o = 0;
    int more = 0; /* bytes of the UTF-8 sequence still to come */
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 1 < max; p++) {
        unsigned c = *p;
        if (more && (c & 0xC0) == 0x80) { more--; continue; }
        more = (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : 0;
        if (c >= 'a' && c <= 'z') c -= 32;
        out[o++] = (char)((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ? c : '_');
    }
    out[o] = 0;
}

/* `name` with its letters in lower case and each run of bytes beyond ASCII (or '?') one '?': what a name of the UDF view and the mount's
 * spelling of it have in common, whichever way the mount spells characters beyond ASCII. */
static void name_key_udf(const char *name, char *out, size_t max) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 1 < max; p++) {
        if (*p >= 0x80 || *p == '?') {
            if (!o || out[o - 1] != '?') out[o++] = '?';
            continue;
        }
        out[o++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    }
    out[o] = 0;
}

/* Does the copy's `name` stand for the table's `want`? ISO 9660: `name` written the ISO 9660 way and cut to the length of `want` is
 * `want`. UDF: the two are the same but for their characters beyond ASCII. */
static int name_stands_for(const char *name, const char *want, int how) {
    char a[600], b[600];
    if (how == NAME_ISO9660) {
        name_key_iso(name, a, sizeof(a));
        name_key_iso(want, b, sizeof(b));
        const size_t n = strlen(b);
        return n > 0 && strlen(a) >= n && strncmp(a, b, n) == 0;
    }
    name_key_udf(name, a, sizeof(a));
    name_key_udf(want, b, sizeof(b));
    return a[0] && strcmp(a, b) == 0;
}

/* The entry of folder `dir` that is `part` of a table path: `part` itself, the same in another case, or the one entry whose name stands
 * for it (a file: of `size` bytes); a folder when `want_dir`. 1 and its name in `out`. */
static int copy_pick(const char *dir, const char *part, int want_dir, uint64_t size, int how, char *out, size_t max) {
    char p[1400];
    struct stat st;
    snprintf(p, sizeof(p), "%s/%s", dir, part);
    if (stat(p, &st) == 0 && (want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))) { snprintf(out, max, "%s", part); return 1; }
    DIR *d = opendir(dir);
    if (!d) return 0;
    char same_case[300] = "", loose[300] = "";
    unsigned nloose = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        const int ci = strcasecmp(de->d_name, part) == 0;
        if (!ci && !name_stands_for(de->d_name, part, how)) continue;
        snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
        if (stat(p, &st) != 0 || !(want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))) continue;
        if (ci) {
            if (!same_case[0]) snprintf(same_case, sizeof(same_case), "%s", de->d_name);
        } else if ((want_dir || (uint64_t)st.st_size == size) && ++nloose == 1) {
            snprintf(loose, sizeof(loose), "%s", de->d_name);
        }
    }
    closedir(d);
    const char *pick = same_case[0] ? same_case : nloose == 1 ? loose : NULL;
    if (!pick) return 0;
    snprintf(out, max, "%s", pick);
    return 1;
}

/* The path in the copy (relative to `dir`) of table file `rel` of `size` bytes that copy_path does not find, `how` telling which view the
 * table's names are from. 1 and the path in `out` when there is one such file and one only. */
ISO_UNUSED static int copy_reconcile(const char *dir, const char *rel, uint64_t size, int how, char *out, size_t max) {
    char cur[1400];
    snprintf(cur, sizeof(cur), "%s", dir);
    size_t o = 0;
    const char *p = rel;
    while (*p) {
        const char *e = strchr(p, '/');
        const size_t L = e ? (size_t)(e - p) : strlen(p);
        char part[300], got[300];
        if (L == 0 || L >= sizeof(part)) return 0;
        memcpy(part, p, L);
        part[L] = 0;
        if (!copy_pick(cur, part, e != NULL, size, how, got, sizeof(got))) return 0;
        const size_t cl = strlen(cur), gl = strlen(got);
        if (o + 1 + gl >= max || cl + 1 + gl >= sizeof(cur)) return 0;
        snprintf(out + o, max - o, "%s%s", o ? "/" : "", got);
        o += (o ? 1 : 0) + gl;
        snprintf(cur + cl, sizeof(cur) - cl, "/%s", got);
        p += L;
        if (*p == '/') p++;
    }
    return o > 0;
}

/* A name for the log, its bytes beyond printable ASCII as \xNN: the log shows how it is spelt whatever reads it. */
ISO_UNUSED static const char *name_show(const char *in, char *out, size_t max) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 5 < max; p++) {
        if (*p >= 0x20 && *p < 0x7f) out[o++] = (char)*p;
        else o += (size_t)snprintf(out + o, max - o, "\\x%02x", *p);
    }
    out[o] = 0;
    return out;
}

typedef struct {
    const aes_dec_t *aes;
    const regions_t *reg;
    iso_read_fn rd;      /* raw sector reads: the key check, and the last, part-filled sector of a file */
    const char *dir;     /* the copy's folder */
    void (*progress)(void *ctx, uint64_t bytes); /* called with the bytes just done */
    int (*aborted)(void *ctx);                    /* the helper is stopping */
    void *ctx;
} dec_ctx_t;

static uint32_t file_lba_at(const iso_tree_t *t, const iso_file_t *f, uint64_t sector_index) {
    uint64_t s = sector_index;
    for (uint32_t e = 0; e < f->next; e++) {
        const iso_ext_t *x = &t->ext[f->ext0 + e];
        const uint64_t ns = (x->size + 2047) / 2048;
        if (s < ns) return x->lba == ISO_LBA_HOLE ? ISO_LBA_HOLE : x->lba + (uint32_t)s;
        s -= ns;
    }
    return 0xFFFFFFFFu;
}

static int file_has_encrypted(const iso_tree_t *t, const iso_file_t *f, const regions_t *r) {
    for (uint32_t e = 0; e < f->next; e++) {
        const iso_ext_t *x = &t->ext[f->ext0 + e];
        const uint64_t ns = (x->size + 2047) / 2048;
        if (x->lba == ISO_LBA_HOLE) continue;
        for (uint32_t i = 1; i < r->n; i += 2) {
            if ((uint64_t)x->lba <= r->last[i] && (uint64_t)x->lba + ns > r->first[i]) return 1;
        }
    }
    return 0;
}

#ifndef ISO_LOG
#define ISO_LOG(...) ((void)0)
#endif

/* The done list: every file decrypted, as a line between line breaks. Written (and synced) before the file's .dec takes its place. */
static int done_append(const char *donefile, const char *rel) {
    const int fd = open(donefile, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return -1;
    char line[1100];
    const int n = snprintf(line, sizeof(line), "\n%s\n", rel);
    int rc = n > 0 && n < (int)sizeof(line) && write(fd, line, (size_t)n) == (ssize_t)n ? 0 : -1;
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    if (close(fd) != 0) rc = -1;
    return rc;
}

enum { kDecChunkSectors = 512 };
static uint8_t g_dec_chunk[kDecChunkSectors * 2048];

/* One file: the copy at dir/path is rewritten through path.dec with its encrypted sectors decrypted, written into the done list, then
 * renamed over the ciphertext. 0 on success, -2 when stopped, -3 when a raw read failed, -1 otherwise. */
static int decrypt_file(const dec_ctx_t *c, const iso_tree_t *t, const iso_file_t *f, const char *donefile) {
    char path[1400], tmp[1410];
    if (!copy_path(c->dir, f->path, path, sizeof(path))) return -1;
    snprintf(tmp, sizeof(tmp), "%s.dec", path);
    struct stat st;
    if (stat(path, &st) != 0 || (uint64_t)st.st_size != f->size) return -1;
    const int in = open(path, O_RDONLY);
    if (in < 0) return -1;
    const int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); return -1; }
    uint64_t off = 0;
    int rc = 0;
    while (off < f->size && !rc) {
        const uint64_t left = f->size - off;
        const size_t want = left < sizeof(g_dec_chunk) ? (size_t)left : sizeof(g_dec_chunk);
        size_t got = 0;
        while (got < want) {
            const ssize_t n = pread(in, g_dec_chunk + got, want - got, (off_t)(off + got));
            if (n <= 0) { rc = -1; break; }
            got += (size_t)n;
        }
        if (rc) break;
        for (size_t s = 0; s * 2048 < want; s++) {
            const uint32_t lba = file_lba_at(t, f, off / 2048 + s);
            if (lba == 0xFFFFFFFFu) { rc = -1; break; }
            if (lba == ISO_LBA_HOLE || !sector_encrypted(c->reg, lba)) continue; /* (a hole: zeros, not on the disc) */
            uint8_t *p = g_dec_chunk + s * 2048;
            const size_t have = want - s * 2048 < 2048 ? want - s * 2048 : 2048;
            if (have == 2048) {
                iso_dec_sector(c->aes, lba, p, p);
            } else { /* the file's last sector is only partly in the copy: its tail comes from the disc */
                uint8_t raw[2048];
                if (c->rd(lba, 1, raw) != 0) { rc = -3; break; }
                iso_dec_sector(c->aes, lba, raw, raw);
                memcpy(p, raw, have);
            }
        }
        if (rc) break;
        for (size_t w = 0; w < want;) {
            const ssize_t n = pwrite(out, g_dec_chunk + w, want - w, (off_t)(off + w));
            if (n <= 0) { rc = -1; break; }
            w += (size_t)n;
        }
        if (rc) break;
        off += want;
        if (c->progress) c->progress(c->ctx, want);
        if (c->aborted && c->aborted(c->ctx)) { rc = -2; break; }
    }
    close(in);
    if (rc == 0 && fsync(out) != 0) rc = -1;
    if (close(out) != 0 && rc == 0) rc = -1;
    if (rc == 0 && done_append(donefile, f->path) != 0) { ISO_LOG("cannot write %s", donefile); rc = -1; }
    if (rc == 0 && rename(tmp, path) != 0) rc = -1; /* (a done file whose .dec is left is renamed by the next plan) */
    if (rc != 0) unlink(tmp);
    return rc;
}

/* ---- The whole copy ---- */
typedef struct {
    unsigned char *todo;   /* per file of the tree: 1 when it is to be decrypted */
    uint64_t total, maxfile;
    unsigned nfiles, bad;  /* files to do; files that should be there and are not (or not the right size) */
    unsigned missing, wrong_size; /* the bad ones: not in the copy; there with another size */
    unsigned done_before;  /* files the done list has (a run before this one decrypted them) */
    unsigned finished;     /* of those, files whose .dec was still to be renamed (renamed now) */
    char *done;            /* the done list (its line breaks made ends of strings) */
    char **done_line;      /* its lines, sorted without regard to case */
    size_t ndone;
} dec_plan_t;

static char *slurp(const char *path) {
    FILE *f = fopen(path, "rb");
    char *b = NULL;
    long n = 0;
    if (f) {
        if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0 && (b = (char *)malloc((size_t)n + 2))) {
            const size_t got = fread(b, 1, (size_t)n, f);
            b[got] = 0;
        }
        fclose(f);
    }
    if (!b) { b = (char *)malloc(2); if (b) b[0] = 0; }
    return b;
}

static int done_cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

/* The done list's lines, sorted. A file is looked for in it without regard to case: a table read another time may spell a name in another
 * case (a helper before TB10's second one wrote the ISO 9660 spelling, this one writes the UDF view's), and a file decrypted twice is lost. */
static int done_index(dec_plan_t *p) {
    size_t n = 1;
    for (const char *s = p->done; *s; s++) n += *s == '\n';
    p->done_line = (char **)calloc(n, sizeof(char *));
    if (!p->done_line) return 0;
    for (char *s = p->done; *s;) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        if (*s && p->ndone < n) p->done_line[p->ndone++] = s;
        if (!e) break;
        s = e + 1;
    }
    qsort(p->done_line, p->ndone, sizeof(char *), done_cmp);
    return 1;
}

static int done_has(const dec_plan_t *p, const char *path) {
    return p->ndone && bsearch(&path, p->done_line, p->ndone, sizeof(char *), done_cmp) != NULL;
}

static void plan_free(dec_plan_t *p) { free(p->todo); free(p->done); free(p->done_line); memset(p, 0, sizeof(*p)); }

static int decrypt_plan(const dec_ctx_t *c, const iso_tree_t *t, const char *donefile, dec_plan_t *p) {
    memset(p, 0, sizeof(*p));
    p->todo = (unsigned char *)calloc(t->nfile ? t->nfile : 1, 1);
    p->done = slurp(donefile);
    if (!p->todo || !p->done || !done_index(p)) { plan_free(p); return 0; }
    for (size_t i = 0; i < t->nfile; i++) {
        const iso_file_t *f = &t->file[i];
        if (!file_has_encrypted(t, f, c->reg)) continue;
        char path[1400], tmp[1410];
        struct stat st;
        const int have = copy_path(c->dir, f->path, path, sizeof(path)) && stat(path, &st) == 0;
        if (done_has(p, f->path)) {
            /* Decrypted by a run before: its .dec, when it is still there, did not take the ciphertext's place yet. */
            p->done_before++;
            snprintf(tmp, sizeof(tmp), "%s.dec", path);
            struct stat dst;
            if (have && stat(tmp, &dst) == 0 && (uint64_t)dst.st_size == f->size) {
                if (rename(tmp, path) == 0) p->finished++;
                else ISO_LOG("%s: renaming its .dec failed (errno %d)", f->path, errno);
            }
            continue;
        }
        if (!have || (uint64_t)st.st_size != f->size) {
            if (strncasecmp(f->path, "PS3_UPDATE/", 11) != 0) { /* the copy leaves the console update out on purpose */
                p->bad++;
                if (have) p->wrong_size++;
                else p->missing++;
                char shown[1400];
                if (p->bad <= 20 && have)
                    ISO_LOG("%s: %llu bytes in the copy, %llu on the disc (wrong size)", name_show(f->path, shown, sizeof(shown)),
                            (unsigned long long)st.st_size, (unsigned long long)f->size);
                else if (p->bad <= 20)
                    ISO_LOG("%s: not in the copy (%llu bytes on the disc)", name_show(f->path, shown, sizeof(shown)), (unsigned long long)f->size);
                (void)shown;
            }
            continue;
        }
        snprintf(tmp, sizeof(tmp), "%s.dec", path);
        unlink(tmp); /* a piece of a run that was cut off */
        p->todo[i] = 1;
        p->nfiles++;
        p->total += f->size;
        if (f->size > p->maxfile) p->maxfile = f->size;
    }
    return 1;
}

/* The disc's EBOOT.BIN (the game's executable), or null. */
static const iso_file_t *tree_eboot(const iso_tree_t *t) {
    for (size_t i = 0; i < t->nfile; i++)
        if (strcasecmp(t->file[i].path, "PS3_GAME/USRDIR/EBOOT.BIN") == 0) return &t->file[i];
    return NULL;
}

/* Does the key open this disc? EBOOT.BIN's first sector, read from the disc and decrypted, must be a SELF (or an ELF). 1 yes, 0 no,
 * -1 could not tell (no EBOOT.BIN, or not in an encrypted region, or the read failed). */
static int decrypt_check_key(const dec_ctx_t *c, const iso_tree_t *t) {
    const iso_file_t *f = tree_eboot(t);
    if (!f || f->size < 16) return -1;
    const uint32_t lba = file_lba_at(t, f, 0);
    if (lba == 0xFFFFFFFFu || lba == ISO_LBA_HOLE || !sector_encrypted(c->reg, lba)) return -1;
    uint8_t sec[2048];
    if (c->rd(lba, 1, sec) != 0) return -1;
    iso_dec_sector(c->aes, lba, sec, sec);
    return iso_plain_executable(sec, sizeof(sec));
}

/* Runs the plan. 0 when every file is done; -2 stopped; -3 a raw read failed; -1 a file failed. */
static int decrypt_run(const dec_ctx_t *c, const iso_tree_t *t, const dec_plan_t *p, const char *donefile) {
    unsigned n = 0;
    for (size_t i = 0; i < t->nfile; i++) {
        if (!p->todo[i]) continue;
        const iso_file_t *f = &t->file[i];
        const int rc = decrypt_file(c, t, f, donefile);
        if (rc != 0) { if (rc != -2) ISO_LOG("%s: decrypting failed (%d)", f->path, rc); return rc == -2 || rc == -3 ? rc : -1; }
        n++;
    }
    ISO_LOG("decrypted %u file(s)", n);
    return 0;
}

#endif
