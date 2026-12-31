/* PS5SX3 Helper: the disc service. A PS3 disc put in is copied to <root>/games/<Title> (<ID>)/, decrypted there with its disc key when it
 * is encrypted, and started in PS5SX3; the shelf follows it through logs/disc-state.txt (disc_state.h).
 *
 * One disc at a time, looked at every 2 seconds while the drive is idle (MMC GET CONFIGURATION: a small command the drive answers from
 * its own state):
 *   - its profile tells a PS3 disc (Sony's 0xFF70 / 0xFF71) from the others. A PS1, PS2, PS4 or PS5 disc is left alone at once: its files
 *     are not looked at and the drive is asked nothing more than whether it is still in (every 3 seconds). A disc with a plain profile (a
 *     DVD or BD burned on a PC) is looked at only through the PS5's mount: a PS2 game's SYSTEM.CNF there, or no PS3_GAME/PARAM.SFO after
 *     30 seconds, and it is left alone too.
 *   - a PS3 disc's PARAM.SFO names the game's folder, "<Title> (<ID>)". Its EBOOT.BIN on the mount tells whether the disc is encrypted.
 *   - version 11 (PS5SX3 TB15): "the games folder" below is the disc's own: the folder its copy is in already (done, or a copy that
 *     stopped: logs/disc-copies.txt keeps each disc's folder), else the title's disc copy folder (config/disc-copy-folder.txt) when it is set and
 *     the helper may write there (helper_copy_dir_allowed), else <root>/games. A disc copy folder that is not there, or on a FAT32 drive,
 *     stops the disc with an error (folder_missing, folder_fat32) instead of a copy elsewhere. Its disc key is looked for there and in
 *     <root>/games.
 *   - the game is ready when the folder is there (decrypted: its .rps5s3-decrypted mark), or when "<Title> (<ID>).iso" is there with its
 *     key. Otherwise the disc is copied into the hidden ".<Title> (<ID>).partial" (the shelf's scan does not list it), decrypted there
 *     when it is encrypted (and its names given the disc's own case), and renamed when it is all done (disc_copy.h, iso_decrypt.h). An encrypted disc waits for its key file
 *     (<Title> (<ID>).dkey or <ID>.dkey, in the games folder) before anything is copied, and goes on by itself when the file appears;
 *     the key is checked against the disc first, so a wrong key is said at once, not after the copy.
 *   - ready, while PS5SX3 is not running: logs/disc-launch.txt names the game and PS5SX3 is started into it, when the disc has just gone
 *     in or no other app runs (one whose copy finishes while another app runs gets a notification instead). While PS5SX3 runs, its
 *     shelf shows the disc and Cross starts it; a disc put in then brings PS5SX3 to the front, without starting anything.
 *   - the disc taken out: a start request PS5SX3 did not pick up is removed, and the state goes back to "none".
 *   - TB13.2: a PS3 disc that waits for its key, or is done (ready, or stopped), is watched through its files on the PS5's mount, not
 *     through the drive: the drive is asked nothing while the disc sits there, so nothing of ours is in flight when it is taken out. Its
 *     files gone, it is out; and after any disc goes out the drive is left alone for 5 s. A PS3 profile that turns into another kind
 *     (a drive that answers 0x43 when it is empty, as one 4.03 console's did) is a disc taken out too.
 *   - TB13.2: while PS5SX2's disc helper runs (it opens /dev/cd0 every second and asks the drive itself), the drive is not asked at all:
 *     a PS3 disc is found by its files on the PS5's mount and is out when they are gone. Only a copy's decryption reads the drive then.
 *   - Version 9: the copy reads the disc's sectors from its device (/dev/cd0, preads of 1 MiB in the disc's order) and writes each file
 *     from its extents (the disc's UDF table, else its ISO 9660 one; disc_copy.h copy_tree_raw); the mount copy then finds those files
 *     complete and copies what the table did not place. The mount copy does it all when PS5SX2's disc helper runs (the device is left to
 *     it, also when it shows up during the copy), when the device does not open, when no table reads, or when the disc's sectors of the
 *     game's executable are not what the mount shows. No speed command is sent to the drive (versions 7 and 8 sent SET STREAMING and the
 *     vendor 8x command: the 2026-10-22 probe found its default speed to be its highest). The log has the copy's speed every 256 MiB
 *     read, its first and last quarter (the start of the disc is its inner part, where a drive that spins at one speed reads slowest) and
 *     in all.
 *   - Version 12 (TB15): a disc the person chose to play from the drive (the shelf's "Play from disc": <root>/config/disc-play.txt) is not
 *     copied: an encrypted one waits for its key as for a copy and is checked against it, then the disc read service serves its sectors
 *     (disc_play.h) and the state is "ready" with launch=@disc and source=disc; the title reads the disc through it. A copy that runs when
 *     the person chooses so stops (its folder stays and is taken up when the person goes back to copying); a disc that plays goes back to
 *     the copy when the person chooses that. The disc is withdrawn from the read service when it goes out and before a copy reads it.
 *     Not while PS5SX2's disc helper runs (error disc_busy): the drive is its then.
 *   - Version 13 (TB15.2): what a disc with no choice of its own does is the title's setting (config/disc-insert.txt, "when=ask|copy|play";
 *     no file: copy). With "ask", a disc that has no copy (done, or one that stopped: its folder in the games folder) is not copied: an
 *     encrypted one waits for its key (needs_key, ask=1) and has it checked, then the state is "choose" (with the size of its files, what
 *     a copy would need and the free space where it would go) and nothing more is read from the drive until the title writes the person's
 *     choice into disc-play.txt (or the setting changes); then it goes on as above. A disc with a choice of its own, or with a copy, is
 *     not asked about.
 *   - Version 16 (PS5SX3 TB16.5): external drives (a USB Blu-ray drive, for a Digital Edition or a PS5 whose own drive is broken; see
 *     helper_platform.h for how one shows up). While no disc is followed, every drive is asked its profile at each look (2 s); a PS3
 *     profile, else a plain one (a PC drive names a PS3 disc BD-ROM), is a candidate, the PS5's own drive first when both have one (both
 *     logged); the disc is then followed in that drive alone until it goes out. A disc in an external drive is found by its PS5 mount when
 *     there is one (the PS5 is not known to mount it), else by its own file table read from the drive (UDF, else ISO 9660:
 *     PS3_GAME/PARAM.SFO in it), and then everything reads that table: PARAM.SFO, the executable's first bytes, the sizes, the copy (from
 *     the sectors only, files whose data is in their UDF entry written from there), the disc read service. While it waits (key, choice,
 *     done) the external drive is asked its profile every 2 s (it is not the PS5's own, which TB13.2 leaves alone). Unplugged (its nodes
 *     gone from /dev) it is a disc taken out: a copy stops "disc out" and goes on when the disc is in again; a disc played from it is
 *     withdrawn. disc-state.txt says drive=usb and the drive's name. While PS5SX2's disc helper runs no drive is asked (it reads USB
 *     drives too): a disc in an external drive is let go.
 *   - Version 17 (PS5SX3 TB17.1): when the helper first reads a disc in the PS5's own drive (a copy from its sectors, or play from the
 *     disc), a Blu-ray's drive is asked for its top speed level and /dev/cd0's reads are measured (drive_speed.h); a level kept is sent
 *     again every 60 s while the disc is in (also while it waits or plays: the one command the drive gets then, not while PS5SX2's disc
 *     helper runs) and taken back once the disc has gone out and the quiet time is over, or when the helper leaves.
 *   - TB18.1 (the owner, 2026-10-27: a disc switched to "copy" on the shelf stayed "copy" every time it went in again, and one whose games
 *     were copied to a USB drive started copying again right away): every disc put in starts in the title's setting as it is then
 *     (config/disc-insert.txt: "play", the title's default, or "copy"; an older title's "ask" is "play"; no file: "copy", as before). The
 *     person's choice on the shelf (or a press of the disc's tile) holds for that time only: logs/disc-choice.txt names the disc and the
 *     time it went in (disc_state.h); config/disc-play.txt, which kept a choice for every time a disc went in, is not read any more (the
 *     title puts it aside). A finished copy of the disc (its folder decrypted here, or one that needs no key, or its image with its key) in
 *     its recorded folder, the disc copy folder, <root>/games or one of the title's game folders (config/disc-game-folders.txt; there it
 *     must name the disc's title ID and hold every file of the disc with its size) is never copied again by itself: it is played, whatever
 *     the setting, unless the person chose to play the disc from the drive this time; a copy that stopped is taken up only when the disc
 *     is to be copied. "again" copies it anew into its hidden .partial, and the finished copy is replaced only once the new one is done.
 *     disc-state.txt says mode=play|copy, copied=1 and choice_at=.
 *   - Version 32: an encrypted disc's key is found under any name, not only <Title> (<ID>).dkey, .key and <ID>.dkey: every .dkey and .key file
 *     (.dkey.txt and .key.txt too) of the games folder, of the title's game folders (config/disc-game-folders.txt), of RPCS3's folder for keys
 *     (<root>/data/redump) and at the top of the drives (/mnt/usb0-7, /mnt/ext0-9), and in the folders there that are named after keys, is
 *     tried on the first 16 bytes of the disc's EBOOT.BIN. A key that is not the disc's, or not a key, no longer ends it: the disc goes on by
 *     itself once one fits. The drive is asked nothing while it waits, as before. disc-state.txt says key_any=1.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_DISC_SERVICE_H
#define PS5SX3_DISC_SERVICE_H

#include "disc_copy.h"
#include "disc_state.h"
#include "drive_speed.h"
#include "helper_platform.h"

#include <stdint.h>

typedef enum {
    SV_IDLE,      /* no disc */
    SV_SETTLE,    /* a disc just went in: a few seconds for the PS5 to mount it */
    SV_FIND,      /* looking for its files */
    SV_NOT_OURS,  /* not a PS3 disc: left alone until it goes */
    SV_WAIT_KEY,  /* an encrypted PS3 disc whose key is not there yet */
    SV_DONE,      /* ready, or stopped with an error: nothing more until it goes (or the person chooses another way for it, TB18.1) */
} sv_phase;

/* TB18.1: what was done with the disc in the drive (disc_service.c handle_disc) */
typedef enum {
    DA_NONE,  /* not decided yet */
    DA_DRIVE, /* played from the drive (the disc read service) */
    DA_USE,   /* its finished copy played (nothing copied) */
    DA_COPY,  /* copied (a copy that stopped taken up), then played from the copy */
    DA_AGAIN, /* copied again although a finished copy is there: the finished copy replaced once the new one is done */
} disc_action;

typedef struct disc_service {
    sv_phase phase;
    int last_prof;        /* the profile seen last (for the log) */
    int disc_prof;        /* the profile of the disc in the drive */
    int none_polls;       /* "no disc" answers in a row */
    int ps3_profile;      /* the profile itself says PS3 */
    uint64_t since_ms;
    int logged_10, logged_40;
    char root[400];       /* the disc's mount */
    disc_status st;       /* what disc-state.txt says */
    uint64_t last_write_ms;
    disc_rate rate;       /* the speed of the copy or the decryption that runs (rate_kbs, eta_s) */
    int write_failed;
    int quarter;          /* the last quarter of a copy or a decryption told in a notification */
    uint64_t front_at_ms; /* when to bring PS5SX3 to the front once more after starting it (0: no) */
    int wrote_request;    /* logs/disc-launch.txt was written for the disc in the drive */
    copy_job last_copy;   /* the last copy (the tests look at it) */
    uint64_t settle_ms, find_ps3_ms, find_other_ms; /* 3 s, 90 s, 30 s */
    /* TB13.2 (a kernel panic when a PS3 disc waiting for its key was taken out on a 4.03 console, PS5SX2's disc helper loaded too): */
    uint64_t quiet_ms;        /* after a disc goes out, the drive is not asked anything for this long (5 s): the console is busy with it */
    uint64_t quiet_until_ms;  /* (0: no quiet time) */
    int other_helper;         /* PS5SX2's disc helper runs: the drive is not asked while it does (plat_other_disc_helper) */
    uint64_t last_poll_ms;    /* version 22: when the last look began (disc_service_wake) */
    int woken;                /* version 22: the look at hand was brought forward by disc_service_wake (the mount's way only) */
    uint64_t other_checked_ms;
    uint64_t speed_log_step;  /* the copy's speed is logged every this many bytes read (256 MiB) */
    char games_dir[600];      /* version 11: the folder of the disc in the drive (its copy's), no '/' at its end */
    int told_root_missing;    /* version 11: g_helper_root_missing said in the log */
    /* Version 12 (TB15): the disc played from the drive (disc_play.h) when the person chose so for it. TB18.1: for the time it is in */
    uint64_t choice_ms;       /* when a copy last looked at the choice */
    unsigned choice_calls;    /* the copy's progress calls since then */
    /* TB18.1: the setting when the disc went in, the person's choice for this time, and what was done */
    int setting;              /* DI_PLAY or DI_COPY (disc_insert_mode() when the disc went in) */
    int choice;               /* DISC_CHOICE_* of the person's choice taken for this time (DISC_CHOICE_NONE: none) */
    disc_action action;       /* what handle_disc did */
    char copy_dir[600];       /* a finished copy of the disc: the folder it is in ("" none) */
    int copy_strict;          /* ... found in one of the title's game folders (checked file by file; its names are left as they are) */
    /* Version 16 (PS5SX3 TB16.5): the drives (helper_platform.h plat_drives) */
    plat_drive drive;         /* the drive the service follows (pass "": none found yet, the PS5's own is asked) */
    int ndrives;              /* the drives the last look found */
    int table_only;           /* the disc in `drive` has no mount (a USB drive's): its files are its own file table's (`table`) */
    void *table;              /* (iso_tree_t *) that table: its UDF view, else its ISO 9660 view */
    int table_udf;
    char passed_over[PLAT_MAX_DRIVES][32]; /* drives whose disc is not a PS3 game's, left for another drive's (their pass node), until
                                            * their disc goes */
    char prof_pass[PLAT_MAX_DRIVES][32];   /* each drive's last profile, for the log */
    int prof_seen[PLAT_MAX_DRIVES];
    char both_said[80];       /* "discs in two drives" said for these two (the log) */
    drive_speed speed;        /* version 17: the PS5's own drive's speed level and reads for the disc in it (drive_speed.h) */
    /* Version 32: the disc's key under any name (disc_service.c any_key) */
    uint8_t exe_head[16];     /* the first 16 bytes of the disc's EBOOT.BIN, encrypted: a key is tried on them */
    int exe_head_read;        /* ... they are (0: a key is only looked for under the disc's own names) */
    char key_found[1200];     /* the key file that fits ("": none found so) */
    uint64_t keys_sum;        /* the key files tried on this disc, none of which fits: their names, sizes and times */
    uint64_t keys_since_ms, keys_at_ms; /* since when the disc waits, and when the folders are looked through again */
    uint64_t named_mark;      /* the files under the disc's own names when it was looked at last ... */
    uint64_t named_seen;      /* ... and at the last look for them (a file still being written changes from one look to the next) */
    /* PS5SX3 TB19 (version 26): an external drive whose GET CONFIGURATION names no profile (disc_service.c ext_media) */
    char media_said[320];     /* what its last look at the media found, as logged (logged again when it changes) */
    char started_pass[32];    /* the drive sent START UNIT for "initializing command required" (once until its disc goes) */
} disc_service;

void disc_service_init(disc_service *s);

/* Version 13: the title's setting for a disc put in (<root>/config/disc-insert.txt, "when=..."); DI_COPY without the file. TB18.1: "PS3
 * discs" (Play from disc, the title's default, or Copy to storage), for every disc put in; an older title's "ask" is DI_PLAY (the
 * question is gone: the shelf's disc item and its tile play the disc, and its options copy it). Version 12's per-disc choices
 * (config/disc-play.txt) are not read any more: the person's choice holds for the time the disc is in (logs/disc-choice.txt, disc_state.h). */
enum { DI_COPY = 0, DI_PLAY = 1 };
int disc_insert_mode(void);

/* One look at the drive and what follows from it (a copy or a decryption runs inside this call, stopping when g_helper_stop is set).
 * Returns the milliseconds to wait before the next. Version 14: the drive's pass node is closed when it returns (plat_drive_rest). */
unsigned disc_service_poll(disc_service *s);
/* Version 17: the helper leaves (its disc thread, after its last poll): a speed level kept for the disc in the drive is taken back. */
void disc_service_end(disc_service *s);
/* Version 19: what disc-state.txt said last (the state of the disc service's own thread, copied under a lock) and the disc's mount ("" for
 * a disc without one), for the disc tile's thread (disc_tile.h). */
void disc_service_published(disc_status *st, char *mount, size_t mount_max);
/* Version 20: the disc tile is on (set by helper_main.c from flags/nodisctile): a disc put in or a copy finished starts nothing, brings
 * nothing to the front; 0 (the default, the host tests): as before. */
extern volatile int g_disc_tile_on;
/* Version 21: when a PS3 disc was first seen (plat_now_ms; 0: none), before the disc service names it (the disc tile hides the system's tile).
 */
extern volatile uint64_t g_disc_ps3_seen_ms;

/* Version 22: what the disc service knows of the disc in the drive it follows, for the disc tile's guard of the system's "Unsupported
 * Disc" tile (disc_tile.h): DK_NONE nothing (no disc, or not looked at yet), DK_PS3 a PS3 disc (its profile or its files), DK_PS2 a PS1 or
 * PS2 disc (Sony's profile, or a PS2 game's SYSTEM.CNF), DK_GAME a PS4 or PS5 disc (Sony's profile: the system's own game tile, not the
 * "Unsupported Disc" one), DK_OTHER another disc that is not ours (no PS3_GAME/PARAM.SFO, an unknown Sony profile). Set by the disc
 * service's thread, read by any (disc_service_kind); cleared when the disc goes out. */
enum { DK_NONE = 0, DK_PS3 = 1, DK_PS2 = 2, DK_GAME = 3, DK_OTHER = 4 };
int disc_service_kind(uint64_t *since_ms);
/* Version 22: called (when set) after each new state is published (disc_service_published) and when a PS3 disc is first seen: the
 * helper wakes the tile thread (helper_main.c). Called on the disc service's thread, outside its locks. */
extern void (*g_disc_publish_hook)(void);
extern void (*g_disc_ps3_hook)(void);
/* Version 22: the tile thread's guard saw a PS3 disc's files on the mount: 1 when the disc service's next look may come now (it asks the
 * drive nothing: PS5SX2's disc helper runs, the disc is found by its mount, the look at most every 250 ms; that look goes the mount's way
 * even if PS5SX2's helper has just gone), -1 when it may come but not yet (less than 250 ms after the last look: the caller asks again
 * until its wait ends), 0 when it keeps its wait (the drive's own looks are never brought forward: TB13.2). The disc thread calls it when
 * its wake pipe is written. */
int disc_service_wake(disc_service *s);

#endif
