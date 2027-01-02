/* PS5SX3 Helper: the console's side of helper_platform.h, and the calls only helper_main.c makes (helper_ps5.h).
 *
 * From the 2026-10-12 disc daemon (proven on a console with Gran Turismo 5 EU): the drive is the CAM pass device whose INQUIRY says
 * PS-SYSTEM (the PS5's own drive), asked through CAMIOCOMMAND; PS5SX3 is started and brought to the front with sceLncUtilLaunchApp, as
 * clicking its tile does (never fork or LoadExec: they panicked the kernel in the PS5SX2 disc daemon's tests). Version 16: every
 * optical drive (pass nodes of INQUIRY type 5): the PS5's own and external (USB) ones, each read through its cd node or its pass node.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "helper.h"
#include "helper_platform.h"
#include "helper_ps5.h"
#include "disc_tile.h"
#include "drive_read.h"

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

#include <cam/cam.h>
#include <cam/cam_ccb.h>
#include <cam/scsi/scsi_all.h>
#include <cam/scsi/scsi_message.h>
#include <cam/scsi/scsi_pass.h>

#include <ps5/kernel.h>
#include <ps5/klog.h>

#include "sys_calls.h"

int sceKernelSendNotificationRequest(int32_t device, void *req, size_t size, int32_t blocking);
int sceKernelSetProcessName(const char *name);

/* ------------------------------------------------------------------ */
/* Notification, kernel log, clock                                     */
/* ------------------------------------------------------------------ */
typedef struct { char unused[45]; char message[3075]; } notify_req_t;

void plat_notify_text(const char *text) {
    static notify_req_t req;
    memset(&req, 0, sizeof(req));
    snprintf(req.message, sizeof(req.message), "%s", text);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

void plat_klog(const char *line) { klog_printf("%s", line); }

uint64_t plat_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ------------------------------------------------------------------ */
/* The drives (version 16: the PS5's own and external ones, through    */
/* their pass nodes; helper_platform.h)                                */
/* ------------------------------------------------------------------ */
static uint32_t g_raw_sense; /* key << 16 | ASC << 8 | ASCQ of the last failed command, 0 when none came */

static int g_raw_errno; /* errno of the last CAMIOCOMMAND that failed itself (the command did not reach the drive), 0 when none */

static uint32_t g_raw_short; /* version 16: bytes the last command that "completed" fell short by (a USB drive's 0 bytes) */

static int scsi(int pass, const uint8_t *cdb, int cdb_len, uint32_t dir, uint8_t *data, uint32_t len, uint32_t timeout_ms) {
    union ccb ccb;
    memset(&ccb, 0, sizeof(ccb));
    cam_fill_csio(&ccb.csio, 1, NULL, dir | CAM_DEV_QFRZDIS, MSG_SIMPLE_Q_TAG, data, len, SSD_FULL_SIZE, (uint8_t)cdb_len, timeout_ms);
    memcpy(ccb.csio.cdb_io.cdb_bytes, cdb, (size_t)cdb_len);
    g_raw_sense = 0;
    g_raw_errno = 0;
    g_raw_short = 0;
    if (ioctl(pass, CAMIOCOMMAND, &ccb) != 0) { g_raw_errno = errno; return -1; }
    if ((ccb.ccb_h.status & CAM_STATUS_MASK) == CAM_REQ_CMP) {
        g_raw_short = ccb.csio.resid <= len ? ccb.csio.resid : len;
        return 0;
    }
    if (ccb.ccb_h.status & CAM_AUTOSNS_VALID) {
        const uint8_t *sd = (const uint8_t *)&ccb.csio.sense_data;
        g_raw_sense = (uint32_t)(sd[2] & 15) << 16 | (uint32_t)sd[12] << 8 | sd[13];
    }
    return -1;
}

/* What a pass node is (asked once): 1 the PS5's own optical drive, 2 another optical drive, 3 not an optical drive (a USB disk). */
typedef struct {
    char name[16];  /* "pass1" */
    int kind;
    char what[48];
    int unit;
} pass_info;
static pass_info g_pass[16];
static int g_npass;
static plat_drive g_list[PLAT_MAX_DRIVES];
static int g_nlist;
static uint64_t g_list_ms;         /* when /dev was looked at last (0: never, or to be looked at again at the next call) */
static int g_said_no_internal;

static int node_unit(const char *name, const char *prefix) {
    const size_t n = strlen(prefix);
    if (strncmp(name, prefix, n) != 0 || !name[n]) return -1;
    int u = 0;
    for (const char *p = name + n; *p; p++) {
        if (*p < '0' || *p > '9' || u > 100000) return -1;
        u = u * 10 + (*p - '0');
    }
    return u;
}

static void trimmed(char *dst, size_t dmax, const uint8_t *src, size_t n) {
    size_t k = n < dmax - 1 ? n : dmax - 1;
    memcpy(dst, src, k);
    dst[k] = 0;
    while (k > 0 && (dst[k - 1] == ' ' || dst[k - 1] == 0)) dst[--k] = 0;
    for (size_t i = 0; i < k; i++)
        if ((unsigned char)dst[i] < 0x20 || (unsigned char)dst[i] > 0x7e) dst[i] = '?';
}

/* INQUIRY of a pass node: its kind (0: it did not open or answer: asked again at the next look). */
static int pass_kind(const char *path, char *what, size_t wmax) {
    const int fd = open(path, O_RDWR);
    if (fd < 0) return 0;
    uint8_t inq[36] = {0};
    const uint8_t c[6] = {0x12, 0, 0, 0, sizeof(inq), 0};
    const int ok = scsi(fd, c, 6, CAM_DIR_IN, inq, sizeof(inq), 5000) == 0;
    close(fd);
    if (!ok) return 0;
    char v[9], m[17], r[5];
    trimmed(v, sizeof(v), inq + 8, 8);
    trimmed(m, sizeof(m), inq + 16, 16);
    trimmed(r, sizeof(r), inq + 32, 4);
    snprintf(what, wmax, "%s %s %s", v, m, r);
    if ((inq[0] & 0x1f) != 5) return 3;
    char id[25] = {0};
    memcpy(id, inq + 8, 24);
    return strstr(id, "PS-SYSTEM") != NULL ? 1 : 2;
}

static int int_cmp(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* /dev looked at: the pass nodes (each asked INQUIRY once), the cd nodes, and the drives they make. A drive's cd node is the cd node in
 * the same place of the cd nodes' order as its pass node in the optical pass nodes' (the cd and pass drivers number a device's nodes in
 * the order the devices came: cd0 + pass0 the PS5's own, cd1 + pass1 a USB drive on the PS5SX2 tests' console); when there are fewer cd
 * nodes than optical drives, the last drives have none (the cd driver did not attach to them) and are read through their pass node. The
 * cd node is checked when it is opened (plat_disc_dev_open). */
static void drives_scan(void) {
    g_list_ms = plat_now_ms();
    if (!g_list_ms) g_list_ms = 1;
    int cd[32], ncd = 0, pu[32], npu = 0;
    DIR *d = opendir("/dev");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        int u;
        if ((u = node_unit(e->d_name, "cd")) >= 0 && ncd < 32) cd[ncd++] = u;
        else if ((u = node_unit(e->d_name, "pass")) >= 0 && npu < 32) pu[npu++] = u;
    }
    closedir(d);
    qsort(cd, (size_t)ncd, sizeof(int), int_cmp);
    qsort(pu, (size_t)npu, sizeof(int), int_cmp);
    /* the pass nodes known: those gone from /dev forgotten (a drive plugged in again is asked again) */
    pass_info keep[16];
    int nkeep = 0;
    for (int i = 0; i < npu && nkeep < 16; i++) {
        char name[16];
        snprintf(name, sizeof(name), "pass%d", pu[i]);
        pass_info *known = NULL;
        for (int k = 0; k < g_npass; k++)
            if (!strcmp(g_pass[k].name, name)) known = &g_pass[k];
        pass_info pi;
        if (known && known->kind) {
            pi = *known;
        } else {
            memset(&pi, 0, sizeof(pi));
            snprintf(pi.name, sizeof(pi.name), "%s", name);
            pi.unit = pu[i];
            char path[32];
            snprintf(path, sizeof(path), "/dev/%s", name);
            pi.kind = pass_kind(path, pi.what, sizeof(pi.what));
            if (pi.kind == 2 || pi.kind == 3) hlog("drive: %s is %s (%s)", path, pi.kind == 2 ? "an external optical drive" : "not an optical drive", pi.what);
        }
        keep[nkeep++] = pi;
    }
    memcpy(g_pass, keep, sizeof(keep));
    g_npass = nkeep;
    /* the drives */
    plat_drive list[PLAT_MAX_DRIVES];
    int n = 0, optical = 0;
    memset(list, 0, sizeof(list));
    for (int pass = 1; pass <= 2; pass++) /* the PS5's own first */
        for (int k = 0; k < g_npass && n < PLAT_MAX_DRIVES; k++) {
            if (g_pass[k].kind != pass) continue;
            plat_drive *dr = &list[n++];
            snprintf(dr->pass, sizeof(dr->pass), "/dev/%s", g_pass[k].name);
            snprintf(dr->what, sizeof(dr->what), "%s", g_pass[k].what);
            dr->internal = pass == 1;
        }
    for (int k = 0; k < g_npass; k++) optical += g_pass[k].kind == 1 || g_pass[k].kind == 2;
    /* the cd nodes: /dev/cd0 the PS5's own drive's (as in versions 9-15: it attaches first, when the console starts), the others the
     * external drives' in their pass nodes' order */
    int cd_from = 0, has_internal = 0;
    for (int i = 0; i < n; i++) has_internal |= list[i].internal;
    for (int i = 0; i < n; i++) {
        if (list[i].internal) {
            if (ncd && cd[0] == 0) snprintf(list[i].dev, sizeof(list[i].dev), "/dev/cd0");
            continue;
        }
    }
    if (has_internal && ncd && cd[0] == 0) cd_from = 1;
    for (int i = 0, rank = cd_from; i < n; i++) {
        if (list[i].internal) {
            snprintf(list[i].name, sizeof(list[i].name), "%s", list[i].dev[0] ? list[i].dev + 5 : list[i].pass + 5);
            list[i].max_read = list[i].dev[0] ? (1u << 20) : (64u << 10);
            continue;
        }
        if (rank < ncd) snprintf(list[i].dev, sizeof(list[i].dev), "/dev/cd%d", cd[rank]);
        rank++;
        snprintf(list[i].name, sizeof(list[i].name), "%s", list[i].dev[0] ? list[i].dev + 5 : list[i].pass + 5);
        list[i].max_read = list[i].dev[0] ? (1u << 20) : (64u << 10);
        for (int o = 0; o < g_nlist; o++) /* (a limit learnt before is kept) */
            if (!strcmp(g_list[o].pass, list[i].pass) && !strcmp(g_list[o].dev, list[i].dev) && g_list[o].max_read < list[i].max_read)
                list[i].max_read = g_list[o].max_read;
    }
    /* what changed, in the log */
    int changed = n != g_nlist;
    for (int i = 0; i < n; i++) {
        int was = 0;
        for (int o = 0; o < g_nlist; o++) was |= !strcmp(g_list[o].pass, list[i].pass) && !strcmp(g_list[o].dev, list[i].dev);
        if (was) continue;
        changed = 1;
        if (list[i].internal)
            hlog("drive: %s is the PS5's own drive (%s), its device %s", list[i].pass, list[i].what, list[i].dev[0] ? list[i].dev : "(none: read through the pass node)");
        else
            hlog("drive: an external drive: %s (%s), %s", list[i].what, list[i].pass,
                 list[i].dev[0] ? list[i].dev : "no cd node (the cd driver did not attach to it): read through its pass node in 64 KiB pieces");
    }
    for (int o = 0; o < g_nlist; o++) {
        int still = 0;
        for (int i = 0; i < n; i++) still |= !strcmp(g_list[o].pass, list[i].pass);
        if (!still) hlog("drive: %s (%s, %s) is gone (unplugged)", g_list[o].name, g_list[o].what, g_list[o].internal ? "the PS5's own" : "external");
    }
    if (changed && optical > ncd && n) hlog("drive: %d optical drive(s), %d cd node(s): %s", optical, ncd, "the last drive(s) without one are read through their pass node");
    int internal = 0;
    for (int i = 0; i < n; i++) internal |= list[i].internal;
    if (!internal && !g_said_no_internal) hlog("no drive of the PS5's own (looked again every 10 s)");
    g_said_no_internal = !internal;
    memcpy(g_list, list, sizeof(list));
    g_nlist = n;
}

int plat_drives(plat_drive *out, int max, int force) {
    const uint64_t now = plat_now_ms();
    if (force || !g_list_ms || now - g_list_ms >= 10000) drives_scan();
    const int n = g_nlist < max ? g_nlist : max;
    for (int i = 0; out && i < n; i++) out[i] = g_list[i];
    return n;
}

static plat_drive g_use;
static int g_use_set;
static int g_drive = -1;     /* the drive in use's pass node, opened for a poll's commands and closed after it (version 14) */
static int g_raw_cd = -1;    /* version 16: an external drive's cd node, for its raw reads (closed with it) */
static int g_use12 = 0;      /* version 16: the external drive in use refused READ(10): READ(12) */

/* The drive the commands go to: the one chosen, else the PS5's own (NULL: none). */
static const plat_drive *cur_drive(void) {
    if (g_use_set) return &g_use;
    if (!g_list_ms) drives_scan();
    for (int i = 0; i < g_nlist; i++)
        if (g_list[i].internal) return &g_list[i];
    return NULL;
}

/* Version 14: nothing of ours stays open on the drive between polls (helper_platform.h). */
void plat_drive_rest(void) {
    if (g_drive >= 0) close(g_drive);
    g_drive = -1;
    if (g_raw_cd >= 0) close(g_raw_cd);
    g_raw_cd = -1;
}

void plat_drive_use(const plat_drive *d) {
    const int same = d ? g_use_set && !strcmp(g_use.pass, d->pass) && !strcmp(g_use.dev, d->dev) : !g_use_set;
    if (!same) {
        plat_drive_rest();
        g_use12 = 0;
    }
    if (d) g_use = *d;
    g_use_set = d != NULL;
}

int plat_drive_present(const plat_drive *d) {
    struct stat st;
    if (!d || !d->pass[0] || stat(d->pass, &st) != 0) return 0;
    return !d->dev[0] || stat(d->dev, &st) == 0;
}

/* The drive in use's pass node (opened for this poll). */
static int drive_pass(void) {
    if (g_drive >= 0) return g_drive;
    const plat_drive *d = cur_drive();
    if (!d) return -1;
    g_drive = open(d->pass, O_RDWR);
    static char said[32];
    if (g_drive < 0 && strcmp(said, d->pass)) {
        hlog("drive: %s does not open (errno %d): /dev is looked at again (every 10 s)", d->pass, errno);
        snprintf(said, sizeof(said), "%s", d->pass);
    } else if (g_drive >= 0) {
        said[0] = 0;
    }
    return g_drive;
}

int plat_drive_profile(void) {
    const int pass = drive_pass();
    if (pass < 0) return PROFILE_NO_DRIVE;
    uint8_t h[8] = {0};
    const uint8_t c[10] = {0x46, 0x00, 0, 0, 0, 0, 0, 0, sizeof(h), 0};
    if (scsi(pass, c, 10, CAM_DIR_IN, h, sizeof(h), 10000) != 0) return (g_raw_sense & 0xFFFF00u) == 0x023A00u ? PROFILE_NONE : PROFILE_UNKNOWN;
    return h[6] << 8 | h[7];
}

uint32_t plat_last_sense(void) { return g_raw_sense; }

/* PS5SX3 TB19 (version 26): a plain MMC command of 6, 10 or 12 bytes through the drive in use's pass node (helper_platform.h). */
int plat_drive_ask(const uint8_t *cdb, int cdb_len, uint8_t *data, uint32_t len, uint32_t *got) {
    if (got) *got = 0;
    const int pass = drive_pass();
    if (pass < 0) { g_raw_sense = 0; return -2; }
    const int rc = scsi(pass, cdb, cdb_len, len ? CAM_DIR_IN : CAM_DIR_NONE, data, len, 10000);
    if (rc != 0) return g_raw_errno ? -2 : -1;
    if (got) *got = len - g_raw_short;
    return 0;
}

/* Version 17: a command without data through the drive in use's pass node (DiscSpeed8's push: the cd driver answers CAMIOCOMMAND on
 * /dev/cd0 with ENOTTY, so the pass node is the way). */
int plat_drive_command(const uint8_t cdb[12]) {
    const int pass = drive_pass();
    if (pass < 0) return -1;
    return scsi(pass, cdb, 12, CAM_DIR_NONE, NULL, 0, 10000) == 0 ? 0 : -1;
}

/* READ(12) (the PS5's own drive; an external one that refused READ(10)) or READ(10) of `count` sectors through a pass node; every byte
 * must come (version 16; `strict`: an external drive's, not the PS5's own, read as before). 0 on success. */
static int pass_read(int pass, int use12, uint32_t lba, uint32_t count, uint8_t *buf, int strict) {
    int rc;
    if (use12) {
        const uint8_t c[12] = {0xA8, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba,
                               (uint8_t)(count >> 24), (uint8_t)(count >> 16), (uint8_t)(count >> 8), (uint8_t)count, 0, 0};
        rc = scsi(pass, c, 12, CAM_DIR_IN, buf, count * 2048u, 30000);
    } else {
        const uint8_t c[10] = {0x28, 0, (uint8_t)(lba >> 24), (uint8_t)(lba >> 16), (uint8_t)(lba >> 8), (uint8_t)lba, 0, (uint8_t)(count >> 8),
                               (uint8_t)count, 0};
        rc = scsi(pass, c, 10, CAM_DIR_IN, buf, count * 2048u, 30000);
    }
    if (rc == 0 && strict && g_raw_short) {
        hlog("READ(%d) of %u sector(s) at %u: \"complete\" but %u of %u bytes did not come", use12 ? 12 : 10, count, lba, g_raw_short, count * 2048u);
        return -1;
    }
    return rc;
}

/* An external drive's sectors through its pass node, in pieces of 32 (64 KiB): READ(10), READ(12) once READ(10) is refused (5/20/00). */
static int ext_pass_read(int pass, int *use12, uint32_t lba, uint32_t count, uint8_t *buf) {
    while (count) {
        const uint32_t n = count < 32 ? count : 32;
        int rc = pass_read(pass, *use12, lba, n, buf, 1);
        if (rc != 0 && !*use12 && (g_raw_sense & 0xFFFF00u) == 0x052000u) {
            hlog("READ(10) refused (sense 5/20/00): READ(12) from now on");
            *use12 = 1;
            rc = pass_read(pass, 1, lba, n, buf, 1);
        }
        if (rc != 0) return -1;
        lba += n;
        count -= n;
        buf += (size_t)n * 2048u;
    }
    return 0;
}

int plat_raw_read(uint32_t lba, uint32_t count, uint8_t *buf) {
    const plat_drive *d = cur_drive();
    if (d && !d->internal) {
        /* version 16: an external drive: its cd node (preads, as its copy reads it), else its pass node */
        if (d->dev[0]) {
            g_raw_sense = 0;
            if (g_raw_cd < 0) g_raw_cd = open(d->dev, O_RDONLY);
            if (g_raw_cd < 0) { hlog("raw read: %s does not open (errno %d)", d->dev, errno); return -1; }
            const long got = plat_disc_dev_pread(g_raw_cd, buf, (size_t)count * 2048u, (uint64_t)lba * 2048u);
            if (got == (long)count * 2048) return 0;
            hlog("raw read of %u sector(s) at %u from %s: %s %d", count, lba, d->dev, got < 0 ? "errno" : "got", got < 0 ? errno : (int)got);
            return -1;
        }
        const int pass = drive_pass();
        if (pass < 0) return -1;
        const int rc = ext_pass_read(pass, &g_use12, lba, count, buf);
        if (rc != 0 && g_raw_errno) hlog("READ of %u sector(s) at %u through %s: not sent, errno %d", count, lba, d->pass, g_raw_errno);
        else if (rc != 0) hlog("READ of %u sector(s) at %u through %s: sense %#x", count, lba, d->pass, g_raw_sense);
        return rc;
    }
    const int pass = drive_pass();
    if (pass < 0) return -1;
    const int rc = pass_read(pass, 1, lba, count, buf, 0); /* (the PS5's own drive: as versions 8-15 read it) */
    if (rc != 0 && g_raw_errno) hlog("READ(12) of %u sector(s) at %u: not sent, errno %d", count, lba, g_raw_errno);
    else if (rc != 0) hlog("READ(12) of %u sector(s) at %u: sense %#x", count, lba, g_raw_sense);
    return rc;
}

/* ---- the disc's device (version 9; version 16: any drive's) ---- */
enum { kMinRead = DRIVE_MIN_READ };
typedef struct {
    int used, pass, use12;
    int internal;  /* version 17: the PS5's own drive's cd node: read as plat_internal_read_mode says */
    uint32_t max;
    char key[32];  /* the drive's pass node: a limit learnt is kept in its plat_drive */
    char name[16];
} dev_mode;
static dev_mode g_fdm[256];

static dev_mode *fd_mode(int fd) { return fd >= 0 && fd < 256 && g_fdm[fd].used ? &g_fdm[fd] : NULL; }

int plat_disc_dev_open(const plat_drive *d) {
    if (!d) {
        if (!g_list_ms) drives_scan();
        for (int i = 0; i < g_nlist && !d; i++)
            if (g_list[i].internal) d = &g_list[i];
    }
    if (!d) return open(PLAT_DISC_DEV, O_RDONLY); /* (as before version 16) */
    int fd = -1, pass = 0;
    if (d->dev[0]) {
        fd = open(d->dev, O_RDONLY);
        if (fd < 0) return -1;
        /* an external drive's cd node is its own? (its pass node, as CAM says; the PS5's own drive's /dev/cd0 is read as before) */
        union ccb c;
        memset(&c, 0, sizeof(c));
        c.ccb_h.func_code = XPT_GDEVLIST;
        if (!d->internal && ioctl(fd, CAMGETPASSTHRU, &c) == 0 && c.cgdl.status != CAM_GDEVLIST_ERROR && c.cgdl.periph_name[0]) {
            char p[48];
            snprintf(p, sizeof(p), "/dev/%.16s%u", c.cgdl.periph_name, c.cgdl.unit_number);
            if (strcmp(p, d->pass) != 0) {
                hlog("drive: %s is %s's cd node, not %s's: %s is read through its pass node", d->dev, p, d->pass, d->what);
                close(fd);
                fd = -1;
            }
        }
        if (fd >= 0 && !d->internal) {
            unsigned sec = 0;
            off_t media = 0;
            if (ioctl(fd, DIOCGSECTORSIZE, &sec) == 0 && sec && sec != 2048) hlog("drive: %s: sectors of %u bytes, not 2048", d->dev, sec);
            if (ioctl(fd, DIOCGMEDIASIZE, &media) == 0) {
                static off_t said;
                if (media != said) hlog("drive: %s (%s): the disc is %lld bytes", d->dev, d->what, (long long)media);
                said = media;
            }
        }
    }
    if (fd < 0) {
        fd = open(d->pass, O_RDWR);
        if (fd < 0) return -1;
        pass = 1;
    }
    if (fd < 256) {
        dev_mode *m = &g_fdm[fd];
        memset(m, 0, sizeof(*m));
        m->used = 1;
        m->pass = pass;
        m->use12 = d->internal; /* (the PS5's own drive takes READ(12); others are asked READ(10) first) */
        m->internal = d->internal && !pass;
        m->max = pass ? kMinRead : (d->max_read >= kMinRead ? d->max_read : kMinRead);
        snprintf(m->key, sizeof(m->key), "%s", d->pass);
        snprintf(m->name, sizeof(m->name), "%s", d->name);
    }
    return fd;
}

static long cd_pread(void *ctx, void *buf, size_t n, uint64_t off) { return (long)pread(*(const int *)ctx, buf, n, (off_t)off); }

/* Version 17: how /dev/cd0 is read (helper_platform.h) */
static volatile int g_internal_mode = PLAT_READ_1M; /* TB17.2: 1 MiB as in versions 9-16 unless flags/bdspeed measures another */
void plat_internal_read_mode(int mode) { g_internal_mode = mode == PLAT_READ_1M || mode == PLAT_READ_64K_QUEUED ? mode : PLAT_READ_64K; }
int plat_internal_read_mode_now(void) { return g_internal_mode; }

long plat_disc_dev_pread(int fd, void *buf, size_t n, uint64_t off) {
    dev_mode *m = fd_mode(fd);
    if (!m) return (long)pread(fd, buf, n, (off_t)off);
    uint8_t *b = (uint8_t *)buf;
    if (m->pass) {
        if (n % 2048 || off % 2048) { errno = EINVAL; return -1; }
        if (ext_pass_read(fd, &m->use12, (uint32_t)(off / 2048), (uint32_t)(n / 2048), b) != 0) { errno = EIO; return -1; }
        return (long)n;
    }
    if (m->internal) {
        /* version 17: the PS5's own drive, in pieces of 64 KiB (one after another, or several asked at once), or in 1 MiB as before */
        const int mode = g_internal_mode;
        if (mode == PLAT_READ_64K_QUEUED) return drive_read_queued(cd_pread, &fd, b, n, off, DRIVE_PIECE, DRIVE_QUEUE_DEPTH);
        if (mode == PLAT_READ_64K) {
            uint32_t piece = DRIVE_PIECE;
            return drive_read_split(cd_pread, &fd, b, n, off, &piece, m->name);
        }
    }
    const uint32_t was = m->max;
    const long got = drive_read_split(cd_pread, &fd, b, n, off, &m->max, m->name);
    if (m->max != was) { /* (a limit learnt is kept for the drive: its next opens start there) */
        for (int i = 0; i < g_nlist; i++)
            if (!strcmp(g_list[i].pass, m->key)) g_list[i].max_read = m->max;
        if (g_use_set && !strcmp(g_use.pass, m->key)) g_use.max_read = m->max;
    }
    return got;
}

void plat_disc_dev_close(int fd) {
    if (fd < 0) return;
    if (fd < 256) g_fdm[fd].used = 0;
    close(fd);
}

/* ------------------------------------------------------------------ */
/* The disc's files                                                    */
/* ------------------------------------------------------------------ */
static int has_ps3(const char *root) {
    char p[400];
    snprintf(p, sizeof(p), "%s/PS3_GAME/PARAM.SFO", root);
    struct stat st;
    return stat(p, &st) == 0;
}

static int has_ps2(const char *root) {
    char p[400];
    snprintf(p, sizeof(p), "%s/SYSTEM.CNF", root);
    struct stat st;
    return stat(p, &st) == 0;
}

/* Version 16: a mount from `from` belongs to another drive than the one in use (an external drive's cd node). */
static int other_drives_mount(const char *from, const plat_drive *use) {
    for (int i = 0; i < g_nlist; i++) {
        const plat_drive *d = &g_list[i];
        if (!d->dev[0] || (use && !strcmp(d->pass, use->pass))) continue;
        if (!strcmp(from, d->dev)) return 1;
    }
    return 0;
}

int plat_find_disc_root(char *out, size_t max, int log_all) {
    static const char *const fixed[] = {"/mnt/disc", "/mnt/cd0", "/mnt/bd", "/mnt/dvd", "/mnt/cdrom", "/disc"};
    const plat_drive *use = cur_drive();
    const int external = use && !use->internal;
    struct stat st;
    int ps2 = 0;
    for (size_t i = 0; !external && i < sizeof(fixed) / sizeof(fixed[0]); i++) {
        const int there = stat(fixed[i], &st) == 0;
        if (log_all) hlog("  %s: %s", fixed[i], there ? (has_ps3(fixed[i]) ? "has PS3_GAME/PARAM.SFO" : "there, no PS3_GAME/PARAM.SFO") : "not there");
        if (!there) continue;
        struct statfs sf;
        if (g_nlist > 1 && statfs(fixed[i], &sf) == 0 && other_drives_mount(sf.f_mntfromname, use)) {
            if (log_all) hlog("  %s: a mount of %s, another drive's", fixed[i], sf.f_mntfromname);
            continue;
        }
        if (has_ps3(fixed[i])) { snprintf(out, max, "%s", fixed[i]); return 1; }
        ps2 |= has_ps2(fixed[i]);
    }
    struct statfs *fs = NULL;
    const int n = getmntinfo(&fs, MNT_NOWAIT);
    int found = 0;
    for (int i = 0; i < n && fs; i++) {
        int disc_like = strncmp(fs[i].f_mntfromname, "/dev/cd", 7) == 0 || strstr(fs[i].f_fstypename, "cd9660") != NULL ||
                        strstr(fs[i].f_fstypename, "udf") != NULL;
        /* version 16: the drive in use's own (an external drive: only the mounts of its cd node) */
        const int mine = external ? (use->dev[0] && !strcmp(fs[i].f_mntfromname, use->dev)) : !other_drives_mount(fs[i].f_mntfromname, use);
        if (log_all && (disc_like || strncmp(fs[i].f_mntonname, "/mnt", 4) == 0))
            hlog("  mount %s on %s (%s)%s%s", fs[i].f_mntfromname, fs[i].f_mntonname, fs[i].f_fstypename, disc_like ? " [disc-like]" : "",
                 disc_like && !mine ? " [another drive's]" : "");
        disc_like &= mine;
        if (!found && disc_like) {
            if (has_ps3(fs[i].f_mntonname)) { snprintf(out, max, "%s", fs[i].f_mntonname); found = 1; }
            else ps2 |= has_ps2(fs[i].f_mntonname);
        }
    }
    if (log_all) {
        DIR *d = opendir("/mnt");
        if (d) {
            struct dirent *e;
            char names[400] = {0};
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                if (strlen(names) + strlen(e->d_name) + 2 < sizeof(names)) { strcat(names, e->d_name); strcat(names, " "); }
            }
            closedir(d);
            hlog("  /mnt holds: %s", names[0] ? names : "(nothing)");
        } else {
            hlog("  /mnt: errno %d", errno);
        }
    }
    return found ? 1 : ps2 ? 2 : 0;
}

int plat_disc_files_there(const char *root) { return root && root[0] && has_ps3(root); }

/* PS5SX2's disc helper (its disc daemon, alone or in the merged "PS5SX2 Disc Helper") writes the time into this file every second. */
#define PS5SX2_DISC_ALIVE "/data/PCSX2/logs/disc-auto-alive.txt"

static long long g_other_stopped_at; /* version 21: when this helper stopped PS5SX2's (its alive stamps up to then are its last) */
void plat_other_disc_helper_stopped(void) { g_other_stopped_at = (long long)time(NULL); }
int plat_proc_name(int pid, char *out, size_t max) { return ps5_proc_name(pid, out, max); }
int plat_kill(int pid, int sig) { return kill(pid, sig); }

int plat_other_disc_helper(void) {
    FILE *f = fopen(PS5SX2_DISC_ALIVE, "r");
    if (!f) return 0;
    long long t = 0;
    const int got = fscanf(f, "%lld", &t);
    fclose(f);
    const long long now = (long long)time(NULL);
    if (!(got == 1 && t > 0 && t > g_other_stopped_at && now - t <= 15 && t - now <= 15)) return 0;
    /* version 27: PS5SX2's helper 171k+ says it has left the drives (no PS2 disc in any, one yielded): not "running" for the drive */
    return ps5sx2_helper_yields(NULL, 0) == 1 ? 0 : 1;
}

uint64_t plat_free_bytes(const char *path) {
    struct statfs fs;
    if (statfs(path, &fs) != 0) return UINT64_MAX;
    return (uint64_t)fs.f_bavail * (uint64_t)fs.f_bsize;
}

int plat_fs_type(const char *path, char *out, size_t max) {
    struct statfs fs;
    if (statfs(path, &fs) != 0) return 0;
    snprintf(out, max, "%s", fs.f_fstypename);
    return out[0] != 0;
}

/* ------------------------------------------------------------------ */
/* PS5SX3: running, starting it, bringing it to the front              */
/* ------------------------------------------------------------------ */
typedef struct { uint32_t size; int user_id; uint32_t app_opt; uint64_t crash_report; uint64_t check_flag; } lnc_app_param_t;
typedef uint32_t (*GetBigApp_t)(void);
typedef int (*GetTitle_t)(uint32_t, char *);
typedef int (*LaunchApp_t)(const char *, const char **, lnc_app_param_t *);
typedef int (*UsrInit_t)(void *);
typedef int (*UsrFg_t)(int *);

static GetBigApp_t p_bigapp;
static GetTitle_t p_title;
static LaunchApp_t p_launch;
static UsrFg_t p_fguser;

static void load_lnc(void) {
    void *h = dlopen("libSceSystemService.sprx", RTLD_NOW | RTLD_GLOBAL);
    if (h) {
        p_bigapp = (GetBigApp_t)dlsym(h, "sceLncUtilGetAppIdOfRunningBigApp");
        p_title = (GetTitle_t)dlsym(h, "sceLncUtilGetAppTitleId");
        p_launch = (LaunchApp_t)dlsym(h, "sceLncUtilLaunchApp");
    }
    void *u = dlopen("libSceUserService.sprx", RTLD_NOW | RTLD_GLOBAL);
    if (u) {
        UsrInit_t init = (UsrInit_t)dlsym(u, "sceUserServiceInitialize");
        p_fguser = (UsrFg_t)dlsym(u, "sceUserServiceGetForegroundUser");
        if (init) { const int rc = init(NULL); hlog("sceUserServiceInitialize = 0x%08x", (unsigned)rc); }
    }
    hlog("lnc: bigapp %p title %p launch %p fguser %p", (void *)p_bigapp, (void *)p_title, (void *)p_launch, (void *)p_fguser);
}

/* The running big app's title ID; 0 when none runs (or the system does not say). */
static int big_app_title(char out[32]) {
    if (!p_bigapp || !p_title) return 0;
    const uint32_t id = p_bigapp();
    if (id == 0 || id == 0xffffffffu) return 0;
    memset(out, 0, 32);
    return p_title(id, out) == 0 && out[0];
}

int plat_big_app(char out[32]) { return big_app_title(out); }

/* (version 19: a disc tile's copy of PS5SX3, disc_tile.h, is PS5SX3) */
static int is_ps5sx3(const char *t) { return strncmp(t, HELPER_TITLE_ID, 9) == 0 || dt_is_tile_id(t); }

int plat_app_running(void) {
    char t[32];
    return big_app_title(t) && is_ps5sx3(t);
}

int plat_other_app_running(void) {
    char t[32];
    return big_app_title(t) && !is_ps5sx3(t);
}

/* Launching the title that is already running is what clicking its tile does: the shell switches to it. Never fork here. Version 19: when
 * a disc tile's PS5SX3 runs, that one (another start of PS5SX3 would have the shell ask to close it). */
void plat_launch_title(const char *why) {
    if (!p_launch) { hlog("%s: no sceLncUtilLaunchApp", why); return; }
    char tid[32] = HELPER_TITLE_ID, run[32];
    if (big_app_title(run) && dt_is_tile_id(run)) snprintf(tid, sizeof(tid), "%.9s", run);
    int user = -1;
    if (p_fguser) p_fguser(&user);
    lnc_app_param_t prm;
    memset(&prm, 0, sizeof(prm));
    prm.size = sizeof(prm);
    prm.user_id = user;
    const int rc = p_launch(tid, NULL, &prm);
    hlog("%s: sceLncUtilLaunchApp(%s, user %d) = 0x%08x", why, tid, user, (unsigned)rc);
}

/* ------------------------------------------------------------------ */
/* For helper_main.c                                                   */
/* ------------------------------------------------------------------ */
void ps5_helper_init(void) {
    uint8_t all[16];
    memset(all, 0xff, sizeof(all));
    kernel_set_ucred_authid(getpid(), 0x4800000000010003ull);
    kernel_set_ucred_caps(getpid(), all);
    const int rc = sceKernelSetProcessName(HELPER_PROC_NAME);
    char comm[32] = {0};
    ps5_proc_name(getpid(), comm, sizeof(comm));
    hlog("process name: sceKernelSetProcessName = 0x%08x, now '%s'", (unsigned)rc, comm);
    /* version 31: the exact firmware (a title's sceKernelGetSystemSwVersion is rounded: 14.09 for more than one 14.x). The session report
     * reads the version after "console firmware " (session_logger/lg_report.c). */
    const uint32_t fw = kernel_get_fw_version();
    if (fw >> 24) hlog("console firmware %x.%02x (the payload SDK's kernel_get_fw_version 0x%08x)", (unsigned)(fw >> 24), (unsigned)((fw >> 16) & 0xff), (unsigned)fw);
    else hlog("console firmware unknown (the payload SDK's kernel_get_fw_version 0x%08x)", (unsigned)fw);
    load_lnc();
}

int ps5_proc_name(int pid, char *out, size_t max) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    /* version 22: on the stack (it was one static buffer: the disc thread's PS5SX2 stop and the main thread's take-over could share it) */
    unsigned char buf[8192] __attribute__((aligned(16)));
    size_t len = sizeof(buf);
    memset(buf, 0, sizeof(buf));
    if (sysctl(mib, 4, buf, &len, NULL, 0) != 0 || len == 0) return 0;
    const struct kinfo_proc *kp = (const struct kinfo_proc *)buf;
    if (kp->ki_pid != pid) return 0;
    snprintf(out, max, "%s", kp->ki_comm);
    return 1;
}

/* keep_front.c: the running big app's app ID (0: none, or not known), and an app's title ID (1; 0 when not known). */
uint32_t ps5_big_app_id(void) {
    if (!p_bigapp) return 0;
    const uint32_t id = p_bigapp();
    return id == 0xffffffffu ? 0 : id;
}

int ps5_app_title(uint32_t app_id, char out[32]) {
    memset(out, 0, 32);
    return p_title && app_id && p_title(app_id, out) == 0 && out[0];
}

/* ------------------------------------------------------------------ */
/* Version 22: a process being traced; the shutdown / rest gate        */
/* ------------------------------------------------------------------ */
#define HP_P_TRACED 0x00800 /* sys/proc.h's P_TRACED (ki_flag) */

int plat_proc_traced(const char *name, int *tracer) {
    *tracer = 0;
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || len == 0) return -1;
    len += len / 4 + 16384; /* (processes may start meanwhile) */
    unsigned char *buf = (unsigned char *)malloc(len);
    if (!buf) return -1;
    int r = -1;
    if (sysctl(mib, 4, buf, &len, NULL, 0) == 0) {
        for (size_t off = 0; off + sizeof(struct kinfo_proc) <= len;) {
            const struct kinfo_proc *kp = (const struct kinfo_proc *)(buf + off);
            const size_t step = kp->ki_structsize > 0 ? (size_t)kp->ki_structsize : sizeof(struct kinfo_proc);
            if (step < 64) break; /* (not a list we understand) */
            if (!strncmp(kp->ki_comm, name, sizeof(kp->ki_comm))) {
                r = (kp->ki_flag & HP_P_TRACED) != 0;
                if (r && step >= sizeof(struct kinfo_proc)) *tracer = kp->ki_tracer;
                break;
            }
            off += step;
        }
    }
    free(buf);
    return r;
}

/* PS5SX2 171e's kp_quiet (its kp.c), for this helper: the system state event flags, ten looks a second at most, whoever asks. */
typedef intptr_t hp_evf_t;
int sceKernelOpenEventFlag(hp_evf_t *ef, const char *name);
int sceKernelPollEventFlag(hp_evf_t ef, uint64_t bit_pattern, unsigned int wait_mode, uint64_t *result_pattern);
#define HP_STATE_SHUTDOWN_ON_GOING 100u
#define HP_STATE_SUSPEND_ON_GOING 300u
#define HP_STATE_MAIN_ON_STANDBY 500u
#define HP_STATUS_SHELL_SHUTDOWN 0x0000000000200000ULL
#define HP_WAITMODE_OR 2u

static pthread_mutex_t g_quiet_mu = PTHREAD_MUTEX_INITIALIZER;
static hp_evf_t g_q_info = -1, g_q_status = -1;
static int g_q_info_open, g_q_status_open, g_q_said, g_q_quiet, g_q_off = -1;
static unsigned g_q_state = 0xffffffffu;
static uint64_t g_q_next_open, g_q_next_poll, g_q_flag_next;

int plat_quiet(void) {
    pthread_mutex_lock(&g_quiet_mu);
    const uint64_t t = plat_now_ms();
    if (g_q_off < 0 || t >= g_q_flag_next) { /* (flags/helper_noquiet, looked at every 10 s) */
        const int off = helper_flag("helper_noquiet");
        if (off && g_q_off != 1) hlog("flag helper_noquiet: the shutdown / rest gate is off");
        g_q_off = off;
        g_q_flag_next = t + 10000;
    }
    if (g_q_off) {
        g_q_quiet = 0;
    } else if (t >= g_q_next_poll) {
        g_q_next_poll = t + 100;
        if (!g_q_info_open && t >= g_q_next_open) {
            const int rc = sceKernelOpenEventFlag(&g_q_info, "SceSystemStateMgrInfo");
            if (rc >= 0) g_q_info_open = 1;
            else {
                g_q_next_open = t + 5000;
                if (!g_q_said) {
                    g_q_said = 1;
                    hlog("the shutdown / rest gate: SceSystemStateMgrInfo does not open (0x%08x): tried again every 5 s", (unsigned)rc);
                }
            }
        }
        if (!g_q_status_open && g_q_info_open && t >= g_q_next_open) {
            if (sceKernelOpenEventFlag(&g_q_status, "SceSystemStateMgrStatus") >= 0) g_q_status_open = 1;
            else g_q_next_open = t + 5000;
        }
        int quiet = 0;
        uint64_t pat = 0;
        if (g_q_info_open && sceKernelPollEventFlag(g_q_info, UINT64_MAX, HP_WAITMODE_OR, &pat) == 0) {
            const unsigned st = (unsigned)(pat & 0xffffu);
            quiet = st == HP_STATE_SHUTDOWN_ON_GOING || st == HP_STATE_SUSPEND_ON_GOING || st == HP_STATE_MAIN_ON_STANDBY;
            if (st != g_q_state) {
                if (g_q_state != 0xffffffffu || quiet) hlog("the system's state: %u -> %u%s", g_q_state, st, quiet ? " (shutdown or rest: quiet)" : "");
                g_q_state = st;
            }
        }
        pat = 0;
        if (g_q_status_open && sceKernelPollEventFlag(g_q_status, UINT64_MAX, HP_WAITMODE_OR, &pat) == 0 && (pat & HP_STATUS_SHELL_SHUTDOWN)) {
            if (!quiet && !g_q_quiet) hlog("the shell's shutdown is in progress (SceSystemStateMgrStatus): quiet");
            quiet = 1;
        }
        g_q_quiet = quiet;
    }
    const int q = g_q_quiet;
    pthread_mutex_unlock(&g_quiet_mu);
    return q;
}
