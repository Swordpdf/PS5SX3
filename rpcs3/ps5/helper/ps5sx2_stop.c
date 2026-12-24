/* PS5SX3 Helper, version 21: PS5SX2's disc helper stopped when a PS3 disc goes in (the owner, 2026-10-26: "when a ps3 disc is detected,
 * ps5sx2 helper should be killed"). While it runs, it opens /dev/cd0 every second and asks the drive itself, so this helper leaves the
 * drive alone (TB13.2: the disc is found late, by its files on the mount; a copy goes through the mount at ~5 MB/s; no play from the
 * drive). PS5SX2's app loads its helper again when it starts (its build 179 on).
 *
 * Only a process positively identified as PS5SX2's helper is stopped: the pid its status file names (/data/PCSX2/logs/ps5sx2-helper.txt,
 * "pid=", "time=" written every second, "rev="), the file fresh (its time within 10 s of now), and that pid's process named
 * "payload.elf" (what the ELF loader's payloads are called; PS5SX2's helper does not name itself, the PS5SX3 Helper does:
 * PS5SX3Helper). Never ourselves, never an app (eboot.bin), never another name. Its PS2 tiles stay on the home screen: its own clean-up
 * runs when it is loaded again. Flag nokillps5sx2: left running (as versions 5-20 did).
 *
 * Version 22: SIGKILL, not SIGTERM first. PS5SX2's standalone payload runs show_system_tile() when it ends on SIGTERM (its disctile.c
 * 3185-3188: visible=1 on the system's disc tile rows, with a nudge of the home screen), which put the "Unsupported Disc" tile back right
 * after this helper hid it (SQLite rolls a half transaction back at the next open either way). Its PS2 tiles and its pid / status files
 * stay until PS5SX2 runs again (logged). Flag ps5sx2_sigterm: version 21's order (SIGTERM, 2 s, SIGKILL). And before any signal:
 *   - the console shuts down or rests (plat_quiet): not stopped (the disc service asks once per PS3 disc: it keeps running for this disc,
 *     and the drive is not asked while it runs; stopped at the next PS3 disc);
 *   - SceShellCore traced (ptrace: PS5SX2's DiscSpeed8 patch attaches and detaches again), whoever the tracer reads as (ki_tracer is not
 *     proven on the PS5: only logged): waited for (50 ms steps, 3 s at most); still traced after that: not stopped (a tracer that exits
 *     while it holds its tracee takes it down on FreeBSD: SceShellCore). The trace not read at all: stopped as before (logged).
 *
 * Version 27 (next to PS5SX2's disc helper 171k): that helper leaves a drive whose disc is not a PS2 disc alone until the disc goes (it is
 * not opened, not asked, not pinned to 8x) and says so in the same status file, every second and at each change:
 *     compat=1
 *     cd0=empty|looking|ps2|yield    (cd1..cd3 the same)
 *     usb=none|empty|looking|ps2|yield
 * (its ps5/disclaunch/disc_compat.h). ps5sx2_helper_yields() reads it: such a helper is never stopped, and while no drive holds a PS2
 * disc and one is yielded the drives are this helper's to ask (plat_other_disc_helper says 0). A helper without the compat line (171j and
 * before) is stopped as in version 22. Flag nokillps5sx2 as before.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "helper.h"
#include "helper_platform.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

const char *g_ps5sx2_status_file = "/data/PCSX2/logs/ps5sx2-helper.txt";
int g_ps5sx2_yield_wait_ms = 4000; /* version 27: how long ps3_seen waits for PS5SX2's helper to yield a PS3 disc's drive (the host tests' own) */

/* Version 27: 1 = PS5SX2's helper (fresh status file with compat=1) holds no drive with a PS2 disc and has yielded one: the drives are ours
 * to ask; 0 = compat=1, but it holds a PS2 disc or has yielded nothing (yet): leave the drives, never stop it; -1 = no fresh status file,
 * or one without the compat line (an older helper: version 22's rules). `what` (may be NULL) says it, for the log. */
int ps5sx2_helper_yields(char *what, size_t what_max) {
    if (what && what_max) what[0] = 0;
    FILE *f = fopen(g_ps5sx2_status_file, "r");
    if (!f) return -1;
    long long t = 0;
    int compat = 0, yield = 0, ps2 = 0;
    char rev[32] = "?", line[128], drives[160] = "";
    size_t dl = 0;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "time=", 5)) t = atoll(line + 5);
        else if (!strncmp(line, "rev=", 4)) snprintf(rev, sizeof(rev), "%.30s", line + 4);
        else if (!strncmp(line, "compat=", 7)) compat = atoi(line + 7);
        else if ((!strncmp(line, "cd", 2) && line[2] >= '0' && line[2] <= '9' && line[3] == '=') || !strncmp(line, "usb=", 4)) {
            const char *v = strchr(line, '=') + 1;
            if (!strcmp(v, "yield")) yield = 1;
            if (!strcmp(v, "ps2")) ps2 = 1;
            if (dl + strlen(line) + 2 < sizeof(drives)) dl += (size_t)snprintf(drives + dl, sizeof(drives) - dl, "%s%s", dl ? " " : "", line);
        }
    }
    fclose(f);
    const long long now = (long long)time(NULL);
    if (t <= 0 || now - t > 10 || t - now > 10 || compat < 1) return -1;
    const int r = !ps2 && yield;
    if (what && what_max)
        snprintf(what, what_max, "rev %s, compat %d (%s): %s", rev, compat, drives[0] ? drives : "no drive lines",
                 r ? "it leaves the drives to this helper" : ps2 ? "it holds a PS2 disc" : "it has yielded no drive");
    return r;
}

/* Version 27: waited for (100 ms steps, g_ps5sx2_yield_wait_ms at most) while PS5SX2's helper is a compat one that has not yielded yet;
 * what ps5sx2_helper_yields said last. */
int ps5sx2_helper_wait_yield(char *what, size_t what_max) {
    int y = ps5sx2_helper_yields(what, what_max);
    for (int waited = 0; y == 0 && waited < g_ps5sx2_yield_wait_ms; waited += 100) {
        usleep(100 * 1000);
        y = ps5sx2_helper_yields(what, what_max);
    }
    return y;
}

#define PS5SX2_HELPER_COMM "payload.elf"

/* 1 while the process is there under that name */
static int still_there(int pid) {
    char comm[64];
    return plat_proc_name(pid, comm, sizeof(comm)) && !strcmp(comm, PS5SX2_HELPER_COMM);
}

int ps5sx2_helper_stop(char *what, size_t what_max) {
    what[0] = 0;
    FILE *f = fopen(g_ps5sx2_status_file, "r");
    if (!f) return 0; /* (no PS5SX2 helper of build 179 or later has run: nothing named to stop) */
    int pid = 0;
    long long t = 0;
    char rev[32] = "?", line[128];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "pid=", 4)) pid = atoi(line + 4);
        else if (!strncmp(line, "time=", 5)) t = atoll(line + 5);
        else if (!strncmp(line, "rev=", 4)) snprintf(rev, sizeof(rev), "%.30s", line + 4);
    }
    fclose(f);
    const long long now = (long long)time(NULL);
    if (pid <= 1 || t <= 0 || now - t > 10 || t - now > 10) {
        if (pid > 1) snprintf(what, what_max, "its status file names pid %d (rev %s) but is %lld s old: not running, nothing stopped", pid, rev, now - t);
        return 0;
    }
    if (pid == (int)getpid()) {
        snprintf(what, what_max, "its status file names our own pid %d: nothing stopped", pid);
        return -1;
    }
    char comm[64] = "";
    if (!plat_proc_name(pid, comm, sizeof(comm))) {
        snprintf(what, what_max, "pid %d (rev %s) of its status file is not running: nothing stopped", pid, rev);
        return 0;
    }
    if (strcmp(comm, PS5SX2_HELPER_COMM) != 0) {
        snprintf(what, what_max, "pid %d of its status file runs as '%s', not as PS5SX2's helper ('" PS5SX2_HELPER_COMM "'): left alone", pid, comm);
        return -1;
    }
    if (plat_quiet()) { /* (version 22) */
        snprintf(what, what_max, "pid %d (rev %s) runs, but the console shuts down or rests: not stopped now", pid, rev);
        return 0;
    }
    /* (any tracer: if ki_tracer reads wrong on the PS5, a positive pid that is not PS5SX2's must not let the SIGKILL through) */
    int tracer = 0, traced = plat_proc_traced("SceShellCore", &tracer);
    if (traced < 0) hlog("PS5SX2's disc helper (pid %d): whether SceShellCore is traced could not be read: stopped all the same (as version 21)", pid);
    if (traced == 1) {
        hlog("SceShellCore is traced (tracer pid %d as read%s): waiting for it to be let go before PS5SX2's disc helper (pid %d) is stopped (3 s at most)",
             tracer, tracer == pid ? ": PS5SX2's helper, its DiscSpeed8 patch" : "", pid);
        for (int i = 0; i < 60 && traced == 1; i++) {
            usleep(50 * 1000);
            traced = plat_proc_traced("SceShellCore", &tracer);
        }
        if (traced == 1) {
            snprintf(what, what_max, "pid %d (rev %s): SceShellCore is still traced (tracer %d) 3 s later: not stopped (again at the next PS3 disc)", pid,
                     rev, tracer);
            return -1;
        }
    }
    if (helper_flag("ps5sx2_sigterm")) { /* version 21's order */
        hlog("PS5SX2's disc helper (pid %d, '%s', rev %s) runs and a PS3 disc is in: stopping it (SIGTERM, flag ps5sx2_sigterm: its payload puts the "
             "system's disc tile back as it ends)", pid, comm, rev);
        plat_kill(pid, SIGTERM);
        for (int i = 0; i < 20 && still_there(pid); i++) usleep(100 * 1000);
        if (still_there(pid)) {
            hlog("PS5SX2's disc helper (pid %d) is still there 2 s after SIGTERM: SIGKILL", pid);
            plat_kill(pid, SIGKILL);
            for (int i = 0; i < 20 && still_there(pid); i++) usleep(100 * 1000);
        }
    } else {
        hlog("PS5SX2's disc helper (pid %d, '%s', rev %s) runs and a PS3 disc is in: stopping it (SIGKILL: on SIGTERM its payload would put the "
             "system's disc tile back; its PS2 tiles and pid/status files stay until PS5SX2 runs again)", pid, comm, rev);
        plat_kill(pid, SIGKILL);
        for (int i = 0; i < 20 && still_there(pid); i++) usleep(100 * 1000);
    }
    if (still_there(pid)) {
        snprintf(what, what_max, "pid %d (rev %s) did not go even after SIGKILL: it still runs", pid, rev);
        return -1;
    }
    snprintf(what, what_max, "pid %d (rev %s) stopped: the drive is this helper's now (PS5SX2's app loads its helper again when it starts)", pid, rev);
    return 1;
}
