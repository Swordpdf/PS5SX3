/* PS5SX3 Helper (version 17): the PS5's own drive's speed for a PS3 Blu-ray, and how its device (/dev/cd0) is read. Plain C on
 * helper_platform.h: the host tests run it with a made-up drive that takes some speed commands and refuses others
 * (tools/ps5/tests/dischelper/fake_platform.c).
 *
 * The speed (from the owner's DiscSpeed8 tool, 2026-10-21, and a PS5SX2 test of 2026-10-26): the PS5's drive (SONY PS-SYSTEM 502R/503R)
 * takes Sony's vendor command DB <rotation> <word-hi> <word-lo> through its pass node; SceShellCore's setSpeed builds it from a table
 * whose entry 8, word 0x0080 "8.0" with rotation 1, is the drive's 8x level (the shell itself only ever applies lower entries). For a DVD
 * the drive takes only DB 00 00 20 (2.0) and DB 00 00 32 (3.2): DB 01 00 80 was refused with sense 5/24/00 on a PS2 DVD. So only a
 * Blu-ray (Sony's PS3 BD profile 0xFF71, or a plain BD-ROM 0x40 / BD-R 0x41 / BD-RE 0x43) in the PS5's own drive is asked, when the
 * helper first reads the disc (a copy from its sectors, or play from the disc): DB 01 00 80 first, then the table's other Blu-ray levels
 * highest first (6.0 and 5.0 with rotation 1, 5.0 and 4.0 with rotation 2); the first the drive takes is kept, each refusal logged with
 * its sense. The drive idles down and spins up again while it reads, so the speed is measured after a warm-up (1 MiB windows until two
 * in a row are within 15%): the last warm-up window before the level is "before", a span of DS_SPAN_MIB after it the level's. A level
 * that reads slower than DS_SLOWER_PCT % of before is taken back at once (the 2026-10-22 probe found the drive's default as fast as it
 * goes, the vendor command matching or slowing it on that disc). A level kept is sent again every DS_RESEND_MS while the disc is in (the
 * shell's own setSpeed may set another after us: a disc key update, its readSpeed) and the drive's own choice (DB 00 FF FF, the table's
 * "max" entry: what MMC calls the drive's optimal speed) is sent back after: when the disc has gone out (once the drive may be asked
 * again), when flags/nobdspeed appears, and when the helper leaves with the disc in.
 *
 * The reads (helper_platform.h PLAT_READ_*): DiscSpeed8 measured a disc at 23.6 MB/s through /dev/cd0 in 64 KiB preads and at ~5 MB/s
 * in 1 MiB ones ("the cd driver handles big preads badly"); the helper's 2026-10-22 probe had 15-34 MB/s with either. So it is measured
 * on each disc in the PS5's own drive (a DVD too): DS_SPAN_MIB in 64 KiB preads, in 64 KiB preads DRIVE_QUEUE_DEPTH at once, and in
 * 1 MiB preads; the fastest is used for the copy and for play from the disc (64 KiB on a tie within 5%, then the queued ones). Without a
 * measurement (the disc too small, a read that fails, the device that does not open) it is 64 KiB. External drives are not touched:
 * their own speed, and the reads drive_read.h learns for them.
 *
 * Flags (helper_flag: <root>/flags/<name>, .txt too): nobdspeed, no speed command at all (a level kept is taken back within 60 s);
 * nodisc64k, /dev/cd0 read in 1 MiB as in versions 9-16 and no read measurement.
 *
 * The log ("drive speed: ..." lines): each level asked and the drive's answer, then one line for the disc, e.g.
 *   drive speed: PS3 BD in cd0: level 8.0 (DB 01 00 80) kept, 23.4 MB/s in reads of 64 KiB (64 KiB 23.4, 64 KiB x4 22.9, 1 MiB 5.1 MB/s;
 *   before the level 11.2 MB/s)
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DRIVE_SPEED_H
#define PS5SX3_DRIVE_SPEED_H

#include "helper_platform.h"

#include <stdint.h>

#define DS_FLAG_OPT_IN   "bdspeed"   /* TB17.2: the whole of version 17's speed level and read measurement is off without it */
#define DS_FLAG_NO_SPEED "nobdspeed"
#define DS_FLAG_NO_64K   "nodisc64k"
#define DS_RESEND_MS     60000u
#define DS_SLOWER_PCT    85u
#define DS_WARM_WINDOWS  8u   /* 1 MiB each, at most */
#define DS_SPAN_MIB      6u   /* each timed span */

typedef struct ds_level {
    uint8_t rot, hi, lo;
    const char *name;
} ds_level;
#define DS_NLEVELS 5
extern const ds_level g_ds_levels[DS_NLEVELS]; /* asked in this order */
extern const ds_level g_ds_default;            /* DB 00 FF FF: the drive's own choice */

typedef struct drive_speed {
    int set_up;          /* the disc in the drive was looked at (once a disc) */
    int level;           /* the g_ds_levels entry kept, -1 none */
    uint64_t sent_ms;    /* when it was last sent */
    unsigned resends, resend_fails;
    int restore_due;     /* a level was kept for a disc that went out: the drive's own choice is sent back once it may be asked */
    int read_mode;       /* PLAT_READ_* chosen for the disc */
    double before_mbs;   /* the drive's speed before the level (0: not measured) */
    double mode_mbs[3];  /* each PLAT_READ_* measured (0: not) */
    int refused[DS_NLEVELS];
} drive_speed;

/* 1; the host tests' older parts set 0 (their discs are a few MiB, their reads counted one by one). */
extern int g_ds_enabled;
extern int g_ds_opt_in;
int ds_wanted(void);

void ds_init(drive_speed *d);
/* A Blu-ray's profile: Sony's PS3 BD, BD-ROM, BD-R, BD-RE. */
int ds_is_bd(int profile);
/* The helper is about to read the disc in `drive` (NULL: the PS5's own) whose profile is `profile`: the speed and the reads, once a disc
 * (the drive in use must be `drive`: plat_drive_use). */
void ds_disc_start(drive_speed *d, const plat_drive *drive, int profile);
/* While the disc is in (a copy's progress, the disc service's looks): a level kept sent again when DS_RESEND_MS have gone by, unless
 * `may_ask` is 0 (PS5SX2's disc helper runs); flags/nobdspeed looked at then. */
void ds_tick(drive_speed *d, int may_ask);
/* The disc went out: a level kept is to be taken back (ds_idle), and the next disc is looked at again. */
void ds_disc_out(drive_speed *d);
/* The drive may be asked again (no disc followed, no quiet time, PS5SX2's disc helper not running; the drive in use the PS5's own). */
void ds_idle(drive_speed *d);
/* The helper leaves: a level kept is taken back now. */
void ds_end(drive_speed *d);

#endif
