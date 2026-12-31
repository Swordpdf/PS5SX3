/* PS5SX3 Helper: logs/disc-state.txt, the disc in the drive as the shelf shows it ("disc in the drive", the Game column's first item).
 *
 * A text file of "key=value" lines, written whole each time (into disc-state.txt.tmp, then renamed over the old one), so a reader never
 * sees half of it. The shelf reads it once a second (rpcs3/ps5/shelf/shelf_disc.cpp, parse_disc_state) and believes it only while the
 * helper's heartbeat (the pid file's time) is fresh. The keys, in this order:
 *
 *   format=1
 *   state=none | detected | copying | decrypting | needs_key | ready | error | choose (version 13, TB15.2: the person is asked whether
 *                                     to play the disc from the drive or copy it; nothing is read from it until the title writes the choice.
 *                                     TB18.1: no longer written: the setting's "ask" is "play", see mode= below)
 *   title=Gran Turismo 5             (PARAM.SFO's TITLE; no line breaks)
 *   id=BCES00569                     (TITLE_ID)
 *   folder=Gran Turismo 5 (BCES00569) (the game's folder in the games folder)
 *   launch=Gran Turismo 5 (BCES00569) (ready: what to start, a folder or "<folder>.iso" of the games folder)
 *   done=1234567890                  (copying, decrypting: bytes done ...)
 *   total=14700000000                (... of these)
 *   percent=8
 *   rate_kbs=21800                   (copying, decrypting: the speed of the last ~8 s, in kB/s (1000 bytes); helper 9 from TB14.3 on: a
 *                                     reader that does not know it leaves it out, as every unknown key)
 *   eta_s=480                        (copying, decrypting: the seconds left at this run's average speed; written once the run has
 *                                     gone on for 10 s and its speed is known)
 *   slow=ps5sx2 | no_dev | no_udf | other   (copying, version 12 from TB15.1 on: the copy goes through the PS5's mount, ~5 MB/s instead of
 *                                     15-34 from /dev/cd0: PS5SX2's disc helper runs, /dev/cd0 does not open, the disc's file table does not
 *                                     read from it, or another reason (out of memory, reads of /dev/cd0 that fail); left out: not slow)
 *   key_name=Gran Turismo 5 (BCES00569).dkey   (the disc key's file name, in the games folder ...)
 *   key_alt=BCES00569.dkey                      (... or this one)
 *   games_dir=/data/homebrew/PPSA99303/rpcs3/games/  (version 11: the disc's own folder, the title's disc copy folder when it chose one)
 *   error=no_space | key_wrong | key_unreadable | read_failed | copy_failed | incomplete | no_files   (error: why)
 *         | folder_missing | folder_fat32  (version 11: the disc copy folder is not there, or on a FAT32 drive; detail= names it)
 *         | disc_busy  (version 12: not played from the drive while PS5SX2's disc helper runs)
 *   needed=...  free=...             (no_space: bytes; version 13, choose: what a copy would need and the free bytes where it would go)
 *   total=...                        (version 13, choose: the size of the disc's files, what a copy reads)
 *   ask=1                            (version 13, needs_key: the person is asked how to play the disc once its key is there)
 *   key_any=1                        (version 32, needs_key and a key error: a key file under any name is taken, in the games folder, the
 *                                     title's game folders or at the top of a drive, and the disc goes on by itself when one fits)
 *   key_used=BCES00569.dkey          (version 13, choose: the key file found and checked for an encrypted disc; left out for a plain one)
 *   detail=...                       (for the log: errno, the file)
 *   drive=usb  drive_name=PIONEER BD-RW BDR-XD07 1.00   (version 16: the disc is in an external (USB) drive, and its name; left out
 *                                     for the PS5's own drive)
 *   source=disc                      (version 12, ready: the game is played from the drive through the disc read service, disc_play.h;
 *                                     launch is then "@disc")
 *   mode=play | copy                 (TB18.1: what this time the disc is in does: play = played from the drive, copy = copied, or its
 *                                     finished copy played; the title's setting as it was when the disc went in, or the person's choice
 *                                     for this time (logs/disc-choice.txt, below). Left out by older helpers.)
 *   copied=1                         (TB18.1: a finished copy of the disc is there: the shelf offers to play it, or to copy the disc again)
 *   choice_at=1761555561234          (TB18.1: the at= of the person's choice for this time that was taken; left out while none was)
 *   since=<unix time the disc went in>  updated=<unix time of this write>  helper=<HELPER_VERSION>
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DISC_STATE_H
#define PS5SX3_DISC_STATE_H

#include <stdint.h>

typedef enum {
    DS_NONE,       /* no PS3 disc in the drive */
    DS_DETECTED,   /* a PS3 disc: its files are being looked at */
    DS_COPYING,    /* its files are being copied to the games folder */
    DS_DECRYPTING, /* the copy is being decrypted with the disc key */
    DS_NEEDS_KEY,  /* the disc is encrypted and its key is not in the games folder */
    DS_READY,      /* the game can start */
    DS_ERROR,      /* it stopped: `error` says why */
    DS_CHOOSE,     /* version 13 (TB15.2): waiting for the person's choice, play it from the drive or copy it (config/disc-play.txt); TB18.1:
                    * not entered any more (kept for the file's format) */
} disc_state_kind;

typedef struct disc_status {
    disc_state_kind state;
    char title[256];
    char id[32];
    char folder[256];
    char launch[300];
    uint64_t done, total;
    int percent;
    char key_name[300];
    char key_alt[64];
    char key_used[300]; /* version 13, choose: the key file found and checked for an encrypted disc (its name only); "" for a plain one */
    char games_dir[600];
    char error[32];
    uint64_t needed, free_bytes;
    char detail[300];
    int64_t since;
    uint64_t rate_bs; /* copying, decrypting: bytes a second over the last ~8 s (0: not known yet) */
    int64_t eta_s;    /* ... and the seconds left at the run's average speed (-1: not known yet) */
    int play;         /* version 12: ready to be played from the drive (launch=@disc, source=disc) */
    char slow[16];    /* copying (TB15.1): why the copy goes through the mount (slow=), "" when it does not */
    int asking;       /* version 13 (TB15.2): needs_key, and then the person is asked (ask=1) */
    int key_any;      /* version 32: a key under any name is looked for (key_any=1) */
    char drive[8];    /* version 16: "usb" when the disc is in an external drive ("": the PS5's own) */
    char drive_name[48]; /* ... and its name (INQUIRY) */
    /* TB18.1 */
    char mode[8];       /* "play" or "copy" (mode=): what this time the disc is in does; "" before it is known */
    int copied;         /* a finished copy of the disc is there (copied=1) */
    uint64_t choice_at; /* the at= of the person's choice for this time that was taken (choice_at=); 0: none */
} disc_status;

/* The speed of a copy or a decryption, for rate_kbs and eta_s: a sample of the bytes done at each write of the state file (about once a
 * second), the last DISC_RATE_SAMPLES of them, and where and when the run began. Pure arithmetic: the host test runs it with made-up times. */
#define DISC_RATE_SAMPLES 16
#define DISC_RATE_WINDOW_MS 8000u  /* the speed shown: over the samples of the last 8 s */
#define DISC_RATE_ETA_AFTER_MS 10000u /* no time left before the run has gone on for 10 s */
typedef struct disc_rate {
    uint64_t t_ms[DISC_RATE_SAMPLES], bytes[DISC_RATE_SAMPLES];
    int n, head;
    uint64_t start_ms, start_bytes;
} disc_rate;

/* A new run (a copy or a decryption begins, or is taken up) at `bytes` already done. */
void disc_rate_reset(disc_rate *r, uint64_t now_ms, uint64_t bytes);
/* A sample at `now_ms` with `bytes` of `total` done: `rate_bs` and `eta_s` (as in disc_status) from it. */
void disc_rate_sample(disc_rate *r, uint64_t now_ms, uint64_t bytes, uint64_t total, uint64_t *rate_bs, int64_t *eta_s);

const char *disc_state_name(disc_state_kind k);

/* Writes the file (atomically, as above). 0 on success. */
int disc_state_write(const char *path, const disc_status *st, int64_t now);

/* TB18.1: logs/disc-choice.txt, the person's choice for the PS3 disc in the drive for the time it is in (the shelf's disc item, or a press of
 * its home screen tile; config/disc-play.txt's choice for every time a disc went in is retired). "key=value" lines, written whole and
 * renamed in:
 *   id=BLUS30443          the disc's TITLE_ID
 *   since=1761555555      disc-state.txt's since: the time it went in (a choice made for another time it was in is not this one's)
 *   choice=play | copy | again   play it from the drive; copy it (a finished copy of it is played instead); copy it again (a finished copy
 *                         is replaced once the new copy is done)
 *   at=1761555561234      when it was made (ms): each choice made has its own, the same one made again too (0 or none: read as 1)
 * The disc service looks at it every 2 s while the disc is in, and takes a choice whose at= it has not taken yet (disc-state.txt's
 * choice_at= says which it took). */
enum { DISC_CHOICE_NONE = -1, DISC_CHOICE_PLAY = 0, DISC_CHOICE_COPY = 1, DISC_CHOICE_AGAIN = 2 };
/* "play", "copy", "again"; "none" */
const char *disc_choice_name(int choice);
/* The choice in `path` for the disc `id` in for the time `since`: DISC_CHOICE_PLAY, _COPY or _AGAIN, with its at= in `*at` (may be NULL);
 * DISC_CHOICE_NONE when there is none, or it is another disc's or another time's, or it does not read. */
int disc_choice_read(const char *path, const char *id, int64_t since, uint64_t *at);
/* Writes it (whole, renamed in, 0666). 0 on success. */
int disc_choice_write(const char *path, const char *id, int64_t since, int choice, uint64_t at);

#endif
