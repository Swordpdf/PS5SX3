/* PS5SX3 Helper: copying a disc's files, and the small things the disc service reads (PARAM.SFO, the disc key, names). Plain POSIX,
 * no console calls: the host tests run the same code (tools/ps5/tests/test-disc-helper-ps5.sh).
 *
 * The copy is by file (the 2026-10-12 disc daemon's, proven with Gran Turismo 5 EU): each file read from the PS5's mount of the disc in
 * preads of 64 KiB (version 7: 32 of the disc's 2048-byte sectors, at offsets that are whole sectors; a disc read through /dev/cd0
 * measured 23.6 MB/s in 64 KiB preads and ~5 MB/s in 1 MiB ones), gathered into 1 MiB and written so, into a folder that is renamed when
 * it is complete. A copy that stopped (the disc taken out, the power, a new copy of the
 * helper) is taken up where it was: a file already there with the disc's size is not read again, and (version 8) a file cut off is read
 * on from its size rounded down to 1 MiB. PS3_UPDATE (the firmware update the disc
 * carries) is not copied. While it copies the drive is not asked anything: only when a read fails is it asked once whether the disc is
 * still in (the PS5SX2 fork's finding: big reads and no polling of the drive during them).
 * Version 9: first the copy from the disc's sectors (copy_tree_raw, below: /dev/cd0 in 1 MiB reads gives the drive's speed, the mount
 * ~5 MB/s), then this mount copy for what that did not place, and to count it all.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DISC_COPY_H
#define PS5SX3_DISC_COPY_H

#include <stddef.h>
#include <stdint.h>

/* COPY_SHORT (version 8): every entry read, but fewer files or bytes than the tally found (the mount changed under the copy): the folder
 * stays and the next run takes it up. COPY_MOUNT (version 9, copy_tree_raw only): the disc's sectors are not to be read (any more): the
 * mount copy does the rest (`why` says why). */
enum { COPY_OK = 0, COPY_FAILED = -1, COPY_DISC_OUT = -2, COPY_STOPPED = -3, COPY_SHORT = -4, COPY_MOUNT = -5 };

enum {
    COPY_DISC_READ = 64 << 10, /* what one pread of the disc asks for (version 7) */
    COPY_WRITE = 1 << 20,      /* what is gathered before it is written (and progress is told) */
};

typedef struct copy_job {
    /* given */
    void (*progress)(void *ctx, uint64_t done, uint64_t total); /* after each piece (and each file found complete) */
    int (*disc_gone)(void *ctx);                                /* asked once when a read fails: 1 when the disc is out */
    /* Version 8: a pread of the mount failed (`err`): the piece (`len` bytes of `src` at `off`) asked of the drive itself, its sense
     * logged. 1 when `buf` holds it. Null: not asked. */
    int (*read_failed)(void *ctx, const char *src, uint64_t off, uint8_t *buf, size_t len, int err);
    /* Version 29 (TB19.8): asked before the mount copy writes into a file (`dst`, which it creates or takes up; not one complete already):
     * -1 stops the copy, 1 when the file was emptied (it held the disc's sectors decrypted, and the mount gives the ciphertext), 0
     * otherwise. Null: not asked. */
    int (*mount_write)(void *ctx, const char *dst);
    void *ctx;
    /* found (copy_tally) and done (copy_tree) */
    uint64_t bytes, files;  /* what is to be copied in all */
    uint64_t already;       /* of it, what an earlier run copied (files of the right size in the target) */
    uint64_t done;          /* copied so far, `already` included */
    uint64_t read_bytes;    /* read from the disc by this run */
    uint64_t largest;       /* the largest file */
    uint64_t preads;        /* preads of the disc by this run (version 7) */
    uint32_t largest_pread; /* the most one of them asked for (COPY_DISC_READ) */
    /* version 8 */
    uint64_t files_done;    /* files complete in the target after this run (those found complete included) */
    uint64_t resumed;       /* bytes of cut-off files taken up where they stopped (not read again) */
    uint32_t read_errors;   /* preads of the mount that failed */
    uint32_t raw_rescues;   /* of them, pieces the drive's own read gave */
    char why[400];          /* when it failed: what and where */
    /* version 9: the copy from the disc's sectors (copy_tree_raw; copy_tree leaves these as they are) */
    uint64_t dev_bytes;     /* read from the disc's device (/dev/cd0) by this run */
    uint64_t dev_reads;     /* its preads */
    uint32_t dev_largest;   /* the most one of them asked for */
    uint32_t dev_errors;    /* its preads that failed */
    uint32_t dev_rescues;   /* of their 64 KiB pieces, those the drive's own read (READ(12)) gave */
    uint64_t raw_files;     /* files written from the disc's sectors by this run */
    uint64_t raw_bytes;     /* bytes written so */
    uint64_t raw_resumed;   /* of the files cut off before, bytes not read again */
    uint64_t left_files;    /* files left to the mount copy (no place on the disc that fits, data in their entry, another size) */
    uint64_t extents;       /* extents of the files read from the sectors */
    uint32_t checked;       /* files compared with the mount afterwards */
    uint32_t mismatched;    /* of them, those that were not the mount's (removed: the mount copy copies them again) */
} copy_job;

/* ---- Version 9: the copy from the disc's sectors ----
 * The PS5's mount of a PS3 disc reads at ~5 MB/s whatever is asked of it; its device (/dev/cd0) reads at the drive's speed (15-34 MB/s in
 * 64 KiB to 1 MiB preads, PS5 drive PS-SYSTEM 502R, 2026-10-22 probe). So the files are written from the disc's sectors: every extent of
 * every file (the disc's UDF table, else its ISO 9660 one), read in the disc's order in preads of 1 MiB and written into the files where
 * they belong. The names, the folders and the sizes are the mount's (it is walked as copy_tree walks it, nothing read of its files), so
 * the copy is the one the mount copy makes; a file the table does not place (another name or size, data in its entry) is left to the
 * mount copy, which runs after it anyway (copy_tree: it finds the complete files, copies what is missing and counts it all). */
typedef struct { uint32_t lba; uint64_t size; } raw_ext; /* lba RAW_HOLE: not recorded (zeros) */
#define RAW_HOLE 0xFFFFFFFEu
typedef struct {
    const char *path;       /* relative to the disc's root, the table's spelling */
    uint64_t size;
    const raw_ext *ext;     /* its extents in the file's order; none: its data is in its entry (left to the mount) */
    uint32_t next;
    uint32_t inl_lba, inl_off; /* version 16: data in its entry: the entry's sector and where in it (a copy without a mount writes it) */
} raw_file;
typedef struct {
    const raw_file *file;
    size_t nfile;
    /* the disc's device: a pread of `n` bytes at byte `off` (whole sectors); what pread returns */
    long (*dev_read)(void *ctx, uint8_t *buf, size_t n, uint64_t off);
    /* a piece of the device that does not read: `count` sectors at `lba` (at most 32) asked of the drive itself (READ(12)), its sense
     * logged. 1 when `buf` holds them. Null: not asked. */
    int (*drive_read)(void *ctx, uint32_t lba, uint32_t count, uint8_t *buf);
    /* asked between reads: 1 when the device is to be left (PS5SX2's disc helper runs now); the mount copy does the rest */
    int (*leave)(void *ctx);
    /* version 14: asked before every read: 1 when the disc was taken out (its files gone from the PS5's mount: the eject button), the copy
     * stops COPY_DISC_OUT at once (the device is not read again; the caller closes it). Null: not asked. */
    int (*out)(void *ctx);
    /* version 16: the device's name for the log ("/dev/cd1"); NULL: /dev/cd0 */
    const char *dev;
    /* Version 29 (TB19.8): the copy decrypted as it is read. `decrypt`: `count` whole sectors at `lba` in `buf`, decrypted in place where
     * the disc encrypts them. `note`, for a file of the table: RAW_NOTE_ADD before the sectors write its first byte in this run (the
     * done list then holds it as decrypted; 0 when it does), RAW_NOTE_TAKE_OFF after the check emptied it (the mount copy copies it again,
     * as the disc's ciphertext; 0 when done), RAW_NOTE_ASK before a file cut off is taken up (1 when it may be: the sectors wrote it
     * decrypted, or it has no encrypted sector). Null `decrypt`: the files are written as the device gives them (decrypted afterwards). */
    void (*decrypt)(void *ctx, uint32_t lba, uint32_t count, uint8_t *buf);
    int (*note)(void *ctx, const raw_file *f, int what);
} raw_plan;
enum { RAW_NOTE_TAKE_OFF = 0, RAW_NOTE_ADD = 1, RAW_NOTE_ASK = 2 };

/* Writes the files of `src` (the disc's mount) into `dst` from the disc's sectors as `p` places them, skipping the complete ones and taking
 * up the cut-off ones (from their size rounded down to 1 MiB, when the 64 KiB before that are the disc's). First the disc's sectors of
 * one file are compared with the mount's; afterwards a sample of the files written (all of them when one of the sample does not match):
 * a file that is not the mount's is emptied, and the mount copy copies it again. COPY_OK when every file it could place is written
 * (copy_tree then does the rest and counts it all), COPY_MOUNT when the sectors are not to be used (any more), or why it stopped.
 * j->progress, j->disc_gone and j->ctx are used as copy_tree uses them.
 * Version 29: with the plan's `decrypt`, the sectors of each file are decrypted before they are written; the checks compare the mount with
 * the disc's sectors (both the ciphertext) and the copy with those sectors decrypted, and a file cut off is taken up only as `note`
 * allows. */
int copy_tree_raw(const char *src, const char *dst, const raw_plan *p, copy_job *j);

/* Version 16 (a disc in a USB drive, which the PS5 is not known to mount): `src` NULL: no mount. The files are the table's own (its names,
 * its sizes; PS3_UPDATE left out at its top; a file whose data is in its entry written from there), nothing is compared with a mount and
 * nothing is left to a mount copy: a file the sectors cannot give stops the copy (COPY_FAILED, `why` names it). COPY_OK only when every
 * file of the table is in `dst` with its size. COPY_MOUNT from a plan's `leave` (PS5SX2's disc helper) is returned as COPY_STOPPED. */
/* Counts the table's files as copy_tally counts a mount's (PS3_UPDATE left out at its top), and what of them `dst` has already. */
void copy_tally_plan(const raw_plan *p, const char *dst, copy_job *j);
/* 1 when `rel` is under the disc's top PS3_UPDATE folder (not copied). */
int copy_skipped_path(const char *rel);

/* Version 12: set while a copy (or its decryption) is to stop because the person chose to play the disc from the drive: the copy ends
 * COPY_STOPPED, as when the helper stops (defined in disc_service.c). */
extern volatile int g_copy_cancel;

/* Counts what `src` holds (PS3_UPDATE left out at its top) and what of it `dst` has already (a file of the same size). -1 when `src`
 * cannot be read. */
int copy_tally(const char *src, const char *dst, copy_job *j);

/* Copies `src` into `dst` (made when it is not there), skipping the files that are complete. COPY_OK (version 8: only when the files and
 * bytes the tally found are all there), or why it stopped. An entry of `src` that does not read is never skipped. */
int copy_tree(const char *src, const char *dst, copy_job *j);

/* ---- small readers ---- */
int path_exists(const char *path);
int path_is_dir(const char *path);
/* Up to `max` bytes of a file; 1 when it read anything. */
int read_small_file(const char *path, uint8_t *buf, size_t max, size_t *got);
/* A string value of a PARAM.SFO in memory; 1 when the key is there. */
int sfo_get(const uint8_t *b, size_t n, const char *key, char *out, size_t max);
/* A game's name for a folder: ": " -> " - ", no / \ : * ? " < > | or control characters, no dots or spaces at the start or the end. */
void clean_name(const char *in, char *out, size_t max);
/* A disc key file: 32 hexadecimal digits (disc_copy.c has what may be around and between them), or the key's 16 bytes. 1 when it is one. */
int read_disc_key(const char *path, uint8_t key[16]);
/* Version 32: what a file that is not one holds, for the log. */
void disc_key_look(const char *path, char *out, size_t max);
/* The first bytes of a game's executable on the disc's mount: 1 when they are neither a SELF nor an ELF (the disc is encrypted), 0 when
 * they are, -1 when it cannot be read. */
int disc_executable_encrypted(const char *disc_root);
/* The same for a copy (a folder of the games folder): 1 encrypted, 0 readable, -1 not there. */
int copy_executable_encrypted(const char *folder);
/* Version 32: the first 16 bytes of the game's executable on the disc's mount, which a key is tried on. 1 when they were read. */
int disc_executable_head(const char *disc_root, uint8_t head[16]);

#endif
