/* PS5SX3 Helper: what the disc service asks of the console. helper_ps5.c answers on the console (the drive through its CAM pass device,
 * the mounts, the system's launcher calls); the host tests answer with a made-up drive (tools/ps5/tests/dischelper/fake_platform.c).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_HELPER_PLATFORM_H
#define PS5SX3_HELPER_PLATFORM_H

#include <stddef.h>
#include <stdint.h>

/* The drive's current profile (MMC GET CONFIGURATION): Sony's 0xFF70 PS3 DVD, 0xFF71 PS3 BD, 0xFF60/0xFF61 PS2, 0xFF50 PS1, 0xFF80 PS4,
 * 0xFF90 PS5, or a plain one (0x0008 CD-ROM, 0x0010 DVD-ROM, 0x0040 BD-ROM, 0 none). */
enum {
    PROFILE_PS1_CD = 0xFF50,
    PROFILE_PS2_CD = 0xFF60,
    PROFILE_PS2_DVD = 0xFF61,
    PROFILE_PS3_DVD = 0xFF70,
    PROFILE_PS3_BD = 0xFF71,
    PROFILE_PS4_BD = 0xFF80,
    PROFILE_PS5_BD = 0xFF90,
    PROFILE_UNNAMED = 0xFE00, /* PS5SX3 TB19: an external drive that names no profile (GET CONFIGURATION: 0) with a disc in (TEST UNIT
                               * READY: ready): a plain disc, looked at through its own file table (disc_service.c ext_media) */
    PROFILE_NONE = -1,     /* sense 02/3A: no disc */
    PROFILE_UNKNOWN = -2,  /* not ready (spinning up), or the command failed */
    PROFILE_NO_DRIVE = -3, /* the console has no drive of its own (a Digital Edition without one): looked for again now and then */
};

/* Version 16 (PS5SX3 TB16.5): the console's optical drives, the PS5's own and external ones (a USB Blu-ray drive on a Digital Edition or
 * beside a broken drive). What the PS5SX2 tests found (its disc speed test ELFs, 2026-10-16, and its disc daemon live-2..5): a USB optical
 * drive attaches through umass and CAM like the PS5's own, as a pass node (INQUIRY peripheral type 5, any vendor; the PS5's own says
 * PS-SYSTEM) and, when the cd driver attaches to it, a cd node (a TSSTcorp SU-208GB: /dev/cd1 + /dev/pass1 next to the PS5's cd0 +
 * pass0, read with preads like cd0; a Pioneer BDR-UD03 on a 4.03 console: pass1 only, "cd1: failed to attach"). A drive is read through
 * its cd node when it has one, else through its pass node (READ(10) / READ(12) of at most 64 KiB, the bytes that came checked: a USB
 * drive answered "complete" with nothing transferred). */
#define PLAT_MAX_DRIVES 4
typedef struct plat_drive {
    char name[16];      /* "cd0", or the pass node's name ("pass1") for a drive the cd driver did not attach to */
    char dev[32];       /* "/dev/cd0"; "" when it has no cd node (read through `pass`) */
    char pass[32];      /* "/dev/pass0" */
    char what[48];      /* INQUIRY: vendor, model, revision ("SONY PS-SYSTEM 502R") */
    int internal;       /* the PS5's own drive (PS-SYSTEM) */
    uint32_t max_read;  /* the most one read of it asks for (1 MiB through a cd node, 64 KiB through the pass node; less when the
                         * drive refused bigger ones) */
} plat_drive;

/* The drives (the PS5's own first, then the others in their pass nodes' order), `max` at most; their number. /dev is looked at again at
 * most every 10 s (`force`: now); a pass node is asked INQUIRY once (again only after it went from /dev). */
int plat_drives(plat_drive *out, int max, int force);
/* The drive the calls below without a drive of their own go to (plat_drive_profile, plat_raw_read, plat_last_sense, plat_drive_rest,
 * plat_find_disc_root); NULL: the PS5's own (what versions 15 and before always used). Only the disc service's thread calls these. */
void plat_drive_use(const plat_drive *d);
/* 1 while the drive's nodes are in /dev (0: unplugged). A stat, nothing asked of the drive. */
int plat_drive_present(const plat_drive *d);

int plat_drive_profile(void);

/* PS5SX3 TB19 (version 26): a plain MMC command (TEST UNIT READY, GET CONFIGURATION, READ CAPACITY, GET EVENT STATUS NOTIFICATION,
 * START STOP UNIT) of `cdb_len` (6, 10, 12) bytes through the drive in use's pass node; `len` bytes of data in (0: none), `got` the bytes
 * that came. 0 when the drive took it, -1 when it refused it (its sense in plat_last_sense), -2 when it did not reach the drive. An
 * external drive whose GET CONFIGURATION names no profile is asked this way whether a disc is in (disc_service.c ext_media). */
int plat_drive_ask(const uint8_t *cdb, int cdb_len, uint8_t *data, uint32_t len, uint32_t *got);

/* Raw 2048-byte sectors of the disc (READ(12) through the pass device; version 16: an external drive's through its cd node when it has
 * one, else READ(10)/(12) of at most 64 KiB through its pass node). 0 on success. */
int plat_raw_read(uint32_t lba, uint32_t count, uint8_t *buf);
/* Version 8: the sense of the last command that failed (key << 16 | ASC << 8 | ASCQ), 0 when none came. */
uint32_t plat_last_sense(void);
/* Version 14: closes what the commands above opened (the drive's pass node): called after every poll of the disc service, so nothing of
 * ours is open on the drive between polls. The next command opens it again. */
void plat_drive_rest(void);

/* Version 9: the disc's device (/dev/cd0), opened read-only for a copy and closed after it: the copy reads the disc's sectors there in
 * preads of 1 MiB (the 2026-10-22 probe: 15-34 MB/s, as fast as the drive reads, where the PS5's mount of the disc gives ~5 MB/s). No
 * command is sent to the drive through it. -1 (errno set) when it does not open. (Version 9 sends no speed commands any more: the probe
 * found the drive's default speed to be its highest; the vendor speed command matched or slowed it, SET CD SPEED is refused. Version
 * 17 asks for a PS3 Blu-ray's top level again, measured and taken back when it is slower: drive_speed.h.)
 * Version 14 (the PS5SX3 TB15.2 eject report: the eject button took the disc off the shelf but did not eject it while PS5SX3 ran):
 * FreeBSD's cd driver sends PREVENT MEDIUM REMOVAL when its device is opened and ALLOW only at its last close, and the PS5's is taken to
 * do the same, so the eject button cannot eject while we hold it open: the helper never keeps it open while nothing reads it (a disc played from the drive
 * closes it after DP_DEV_IDLE_MS without a read), and closes it at once when the disc's files go from its mount (what the eject button does
 * first) or a read of it fails. The helper itself never sends PREVENT/ALLOW MEDIUM REMOVAL. */
#define PLAT_DISC_DEV "/dev/cd0"
/* Version 16: the device of drive `d` (NULL: the PS5's own, /dev/cd0): its cd node, or for a drive without one (or whose cd node turns
 * out to be another drive's) its pass node, read with READ(10)/(12). plat_disc_dev_pread reads in pieces of the drive's max_read; a
 * drive that refuses a read of more than 64 KiB (EINVAL, E2BIG, EFBIG, ENOMEM) gets half of it from then on (logged), down to 64 KiB.
 * A read that gives fewer bytes than asked is a failed read. */
int plat_disc_dev_open(const plat_drive *d);
long plat_disc_dev_pread(int fd, void *buf, size_t n, uint64_t off);
void plat_disc_dev_close(int fd);

/* Version 17: how the PS5's own drive's cd node (/dev/cd0) is read (external drives keep their own reads and the limits drive_read.h
 * learns): PLAT_READ_1M one pread of up to 1 MiB (versions 9-16), PLAT_READ_64K preads of 64 KiB one after another (what DiscSpeed8
 * measured fastest: 23.6 MB/s, where 1 MiB preads gave ~5), PLAT_READ_64K_QUEUED preads of 64 KiB, DRIVE_QUEUE_DEPTH of them in flight
 * at once (drive_read.h drive_read_queued). Applies to the reads from now on, also through a descriptor already open; the default is
 * PLAT_READ_64K. Set by the disc service's thread (drive_speed.h); the disc read service's reads follow it. */
enum { PLAT_READ_1M = 0, PLAT_READ_64K = 1, PLAT_READ_64K_QUEUED = 2 };
void plat_internal_read_mode(int mode);
int plat_internal_read_mode_now(void);
/* Version 17: a command without data (Sony's vendor speed command DB <rotation> <word-hi> <word-lo>, drive_speed.h) to the drive in use
 * through its pass node: 0 when the drive took it, -1 when it refused it (plat_last_sense) or it did not reach the drive. */
int plat_drive_command(const uint8_t cdb[12]);

/* Where the disc's files are mounted: 1 and the folder in `out` when a mount has PS3_GAME/PARAM.SFO; 2 when the disc's mount has a PS2
 * game's SYSTEM.CNF and no PS3 game (not ours); 0 when no such mount is there (yet). `log_all` logs what the system shows. Version 16:
 * the drive in use's mounts only (the PS5's own: /mnt/disc and the like and the mounts of its cd node, not another drive's; an external
 * drive: the mounts of its own cd node; whether the PS5 mounts a disc in a USB drive at all is not known: without a mount the disc
 * service reads the disc's own file table, disc_service.h). */
int plat_find_disc_root(char *out, size_t max, int log_all);

/* TB13.2: the disc's files are still on its mount `root` (its PS3_GAME/PARAM.SFO is there): a stat, nothing asked of the drive. */
int plat_disc_files_there(const char *root);

/* TB13.2: another disc program runs that asks the drive itself (version 16: any drive; it reads USB drives too): PS5SX2's disc helper (its logs/disc-auto-alive.txt, which it stamps with the
 * time every second, is fresh). */
int plat_other_disc_helper(void);

/* Free bytes where `path` is, UINT64_MAX when the system does not say. */
uint64_t plat_free_bytes(const char *path);
/* Version 11: the file system's type where `path` is (statfs's f_fstypename: "msdosfs", "exfatfs", "ufs"), 1; 0 when it is not known. */
int plat_fs_type(const char *path, char *out, size_t max);

/* PS5SX3 is the running big app (in front or not). Version 19: a disc tile's PS5SX3 (disc_tile.h, PPSA99331-34) counts as PS5SX3. */
int plat_app_running(void);
/* A big app other than PS5SX3 runs (a game, a media app): a game whose copy just finished is not started over it. */
int plat_other_app_running(void);
/* Starts PS5SX3 (it reads logs/disc-launch.txt when it starts), or brings it to the front when it runs: what clicking its tile does.
 * Version 19: a disc tile's PS5SX3 that runs is the one brought to the front. */
void plat_launch_title(const char *why);
/* Version 19: the running big app's title ID into `out` (32 bytes, "PPSA99303"), 1; 0 when none runs or the system does not say. */
int plat_big_app(char out[32]);
/* Version 21: a process's name (kinfo_proc's ki_comm) into `out`, 1; 0 when no such process. */
int plat_proc_name(int pid, char *out, size_t max);
/* Version 21: a signal to a process (kill(2)); 0 when sent. */
int plat_kill(int pid, int sig);
/* Version 21: PS5SX2's disc helper was stopped (ps5sx2_stop.c): plat_other_disc_helper() no longer takes its last stamps for a live one. */
void plat_other_disc_helper_stopped(void);
/* Version 22: the process named `name` ("SceShellCore") is being traced (ptrace: P_TRACED): 1 and its tracer's pid in *tracer (0 when the
 * system does not say), 0 when it is not, -1 when it is not found or the system does not say. (PS5SX2's helper attaches to SceShellCore
 * for its DiscSpeed8 patch and detaches again: it is not killed while it is attached.) */
int plat_proc_traced(const char *name, int *tracer);
/* Version 22: the console shuts down or goes to rest (SceSystemStateMgrInfo: SHUTDOWN_ON_GOING, SUSPEND_ON_GOING, MAIN_ON_STANDBY; or
 * SceSystemStateMgrStatus's shell shutdown bit), as PS5SX2's helper reads it (its kp.c): 1 while so. Looked at ten times a second at most,
 * whoever asks (any thread). Flag helper_noquiet: always 0. */
int plat_quiet(void);

void plat_notify_text(const char *text);
void plat_klog(const char *line);

/* A clock in milliseconds that only goes forward. */
uint64_t plat_now_ms(void);

#endif
