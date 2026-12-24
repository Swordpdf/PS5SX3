/* PS5SX3 Helper (version 17): the PS5's own drive's speed for a PS3 Blu-ray, and how /dev/cd0 is read (see drive_speed.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "drive_speed.h"
#include "helper.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_ds_enabled = 1;
/* TB17.2: off unless flags/bdspeed is there (TB17.1's console logs: the 8.0 level read 15 MB/s where the drive's own CAV default reads
 * 18-34 MB/s; the read sizes made no difference). Host tests set g_ds_opt_in to 0. */
int g_ds_opt_in = 1;
int ds_wanted(void) { return g_ds_enabled && (!g_ds_opt_in || helper_flag(DS_FLAG_OPT_IN)); }

/* SceShellCore's speed table's Blu-ray levels (rotation 1 and 2; rotation 0 is the DVD's 2.0 / 3.2), highest first, 8.0 the drive's 8x. */
const ds_level g_ds_levels[DS_NLEVELS] = {
    {0x01, 0x00, 0x80, "8.0"},
    {0x01, 0x00, 0x60, "6.0"},
    {0x01, 0x00, 0x50, "5.0"},
    {0x02, 0x00, 0x50, "5.0 rotation 2"},
    {0x02, 0x00, 0x40, "4.0 rotation 2"},
};
const ds_level g_ds_default = {0x00, 0xFF, 0xFF, "the drive's own, max"};

static const char *const k_mode_name[3] = {"1 MiB", "64 KiB", "64 KiB x4"};

void ds_init(drive_speed *d) {
    memset(d, 0, sizeof(*d));
    d->level = -1;
    d->read_mode = PLAT_READ_64K;
}

int ds_is_bd(int p) { return p == PROFILE_PS3_BD || p == 0x0040 || p == 0x0041 || p == 0x0043; }

static int send_level(const ds_level *l) {
    const uint8_t cdb[12] = {0xDB, l->rot, l->hi, l->lo, 0, 0, 0, 0, 0, 0, 0, 0};
    return plat_drive_command(cdb);
}

static void say_refused(const char *what, const ds_level *l) {
    const uint32_t sense = plat_last_sense();
    hlog("drive speed: %s DB %02X %02X %02X (%s) refused (sense %X/%02X/%02X)", what, l->rot, l->hi, l->lo, l->name, (unsigned)(sense >> 16) & 15u,
         (unsigned)(sense >> 8) & 0xFFu, (unsigned)sense & 0xFFu);
}

/* The drive's own choice back (`why` for the log). */
static void restore(drive_speed *d, const char *why) {
    d->level = -1;
    if (send_level(&g_ds_default) == 0) hlog("drive speed: DB 00 FF FF (%s) sent back: %s", g_ds_default.name, why);
    else say_refused(why, &g_ds_default);
}

/* ---- the measurement: reads from /dev/cd0 in 1 MiB requests (what a copy asks), at `*pos` on ---- */
#define MIB (1u << 20)

/* `mib` MiB from `*pos` on; MB/s, or -1 when a read fails (the disc too small, an error). */
static double span(int fd, uint8_t *buf, uint64_t *pos, unsigned mib) {
    const uint64_t t0 = plat_now_ms();
    for (unsigned i = 0; i < mib; i++) {
        if (g_helper_stop) return -1;
        if (plat_disc_dev_pread(fd, buf, MIB, *pos) != (long)MIB) return -1;
        *pos += MIB;
    }
    uint64_t ms = plat_now_ms() - t0;
    if (!ms) ms = 1;
    return (double)mib * MIB / 1e6 / ((double)ms / 1000.0);
}

/* The drive spun up to what it reads at: 1 MiB windows until two in a row are within 15%. The last window's MB/s, or -1. */
static double warm_up(int fd, uint8_t *buf, uint64_t *pos) {
    double prev = 0;
    for (unsigned w = 0; w < DS_WARM_WINDOWS; w++) {
        const double s = span(fd, buf, pos, 1);
        if (s < 0) return -1;
        if (prev > 0 && s <= prev * 1.15 && s >= prev / 1.15) return s;
        prev = s;
    }
    return prev;
}

void ds_disc_start(drive_speed *d, const plat_drive *drive, int profile) {
    if (!ds_wanted() || d->set_up) return;
    d->set_up = 1;
    d->level = -1;
    d->resends = d->resend_fails = 0;
    memset(d->mode_mbs, 0, sizeof(d->mode_mbs));
    memset(d->refused, 0, sizeof(d->refused));
    d->before_mbs = 0;
    const char *name = drive && drive->name[0] ? drive->name : "cd0";
    if (drive && !drive->internal) {
        hlog("drive speed: %s is an external drive: its own speed, and its reads as it takes them", name);
        return;
    }
    const int no64 = helper_flag(DS_FLAG_NO_64K), nospeed = helper_flag(DS_FLAG_NO_SPEED), bd = ds_is_bd(profile);
    const int base = no64 ? PLAT_READ_1M : PLAT_READ_64K;
    d->read_mode = base;
    plat_internal_read_mode(base);
    if (no64) hlog("drive speed: flags/" DS_FLAG_NO_64K ": %s read in 1 MiB (as before version 17), not measured", name);
    if (bd && nospeed) hlog("drive speed: flags/" DS_FLAG_NO_SPEED ": no speed level asked of %s", name);
    if (!bd) hlog("drive speed: profile %#x is not a Blu-ray's: no speed level asked of %s", (unsigned)(profile & 0xFFFF), name);
    const int want_speed = bd && !nospeed;
    if (!want_speed && no64) return;

    uint8_t *buf = (uint8_t *)malloc(MIB);
    const int fd = buf ? plat_disc_dev_open(drive) : -1;
    if (fd < 0) hlog("drive speed: %s does not open (errno %d): nothing measured", drive && drive->dev[0] ? drive->dev : PLAT_DISC_DEV, errno);
    uint64_t pos = 0;
    int measured = 0;
    if (fd >= 0) {
        plat_internal_read_mode(base);
        d->before_mbs = warm_up(fd, buf, &pos);
        measured = d->before_mbs > 0;
        if (!measured) d->before_mbs = 0;
    }

    /* the speed: the first level the drive takes */
    if (want_speed) {
        for (int i = 0; i < DS_NLEVELS && d->level < 0 && !g_helper_stop; i++) {
            if (send_level(&g_ds_levels[i]) == 0) {
                d->level = i;
                d->sent_ms = plat_now_ms();
                hlog("drive speed: DB %02X %02X %02X (%s) taken by %s", g_ds_levels[i].rot, g_ds_levels[i].hi, g_ds_levels[i].lo, g_ds_levels[i].name,
                     name);
            } else {
                d->refused[i] = 1;
                say_refused("level", &g_ds_levels[i]);
            }
        }
        if (d->level < 0) hlog("drive speed: no Blu-ray level taken by %s: it reads at its own speed", name);
        if (d->level >= 0 && measured && warm_up(fd, buf, &pos) < 0) measured = 0;
    }

    /* the reads: each way timed */
    int chosen = base;
    if (measured) {
        static const int order[3] = {PLAT_READ_64K, PLAT_READ_64K_QUEUED, PLAT_READ_1M};
        for (int k = 0; k < 3 && measured; k++) {
            const int m = order[k];
            if (no64 && m != PLAT_READ_1M) continue;
            plat_internal_read_mode(m);
            const double s = span(fd, buf, &pos, DS_SPAN_MIB);
            if (s < 0) { measured = 0; break; }
            d->mode_mbs[m] = s;
        }
        if (!measured) {
            memset(d->mode_mbs, 0, sizeof(d->mode_mbs));
            hlog("drive speed: the disc in %s did not read through the measurement: reads of %s", name, k_mode_name[base]);
        } else if (!no64) {
            for (int k = 1; k < 3; k++)
                if (d->mode_mbs[order[k]] > d->mode_mbs[chosen] * 1.05) chosen = order[k];
        }
    }
    d->read_mode = chosen;
    plat_internal_read_mode(chosen);

    /* a level slower than the drive was without it: taken back */
    char note[96] = "";
    if (d->level >= 0 && measured && d->before_mbs > 0 && d->mode_mbs[base] < d->before_mbs * DS_SLOWER_PCT / 100.0) {
        snprintf(note, sizeof(note), "; it read slower (%.1f MB/s) than before it: taken back", d->mode_mbs[base]);
        restore(d, "the level read slower than the drive without it");
    }
    if (fd >= 0) plat_disc_dev_close(fd);
    free(buf);

    char lvl[64];
    if (!want_speed) snprintf(lvl, sizeof(lvl), "no level asked");
    else if (d->level >= 0) snprintf(lvl, sizeof(lvl), "level %s (DB %02X %02X %02X) kept", g_ds_levels[d->level].name, g_ds_levels[d->level].rot,
                                     g_ds_levels[d->level].hi, g_ds_levels[d->level].lo);
    else snprintf(lvl, sizeof(lvl), "%s", note[0] ? "level taken back" : "no level taken");
    if (measured) {
        char each[160] = "";
        size_t at = 0;
        for (int m = 0; m < 3; m++) {
            static const int show[3] = {PLAT_READ_64K, PLAT_READ_64K_QUEUED, PLAT_READ_1M};
            if (d->mode_mbs[show[m]] <= 0) continue;
            at += (size_t)snprintf(each + at, sizeof(each) - at, "%s%s %.1f", at ? ", " : "", k_mode_name[show[m]], d->mode_mbs[show[m]]);
            if (at >= sizeof(each)) break;
        }
        char before[64] = "";
        if (want_speed) snprintf(before, sizeof(before), "; before the level %.1f MB/s", d->before_mbs);
        hlog("drive speed: %s in %s: %s, %.1f MB/s in reads of %s (%s MB/s%s)%s", ds_is_bd(profile) ? "a Blu-ray" : "a DVD", name, lvl,
             d->mode_mbs[chosen], k_mode_name[chosen], each, before, note);
    } else {
        hlog("drive speed: %s in %s: %s, reads of %s (not measured)", ds_is_bd(profile) ? "a Blu-ray" : "a DVD", name, lvl, k_mode_name[chosen]);
    }
}

void ds_tick(drive_speed *d, int may_ask) {
    if (d->level < 0 || !may_ask) return;
    const uint64_t now = plat_now_ms();
    if (now - d->sent_ms < DS_RESEND_MS) return;
    d->sent_ms = now;
    if (helper_flag(DS_FLAG_NO_SPEED)) {
        restore(d, "flags/" DS_FLAG_NO_SPEED " is there now");
        return;
    }
    const ds_level *l = &g_ds_levels[d->level];
    if (send_level(l) == 0) {
        d->resends++;
        d->resend_fails = 0;
        if (d->resends == 1 || d->resends % 10 == 0)
            hlog("drive speed: DB %02X %02X %02X (%s) sent again (%u time(s); every %u s while the disc is in)", l->rot, l->hi, l->lo, l->name, d->resends,
                 DS_RESEND_MS / 1000);
        return;
    }
    say_refused("sent again:", l);
    if (++d->resend_fails >= 3) {
        hlog("drive speed: refused 3 times in a row: not sent again for this disc");
        d->level = -1;
    }
}

void ds_disc_out(drive_speed *d) {
    if (d->level >= 0) d->restore_due = 1;
    d->level = -1;
    d->set_up = 0;
}

void ds_idle(drive_speed *d) {
    if (!d->restore_due) return;
    d->restore_due = 0;
    restore(d, "the disc went out (the shell sets the next disc's own)");
}

void ds_end(drive_speed *d) {
    if (d->level >= 0) restore(d, "the helper leaves with the disc in");
    d->restore_due = 0;
}
