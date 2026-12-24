/* PS5SX3 Helper, version 23: the console's shutdown watch (sys_quiet.h), a copy of PS5SX2's kp.c kp_quiet() (helper 171e).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "sys_quiet.h"
#include "helper.h"
#include "helper_platform.h"

#include <pthread.h>
#include <stdint.h>

int sceKernelOpenEventFlag(intptr_t *ef, const char *name);
int sceKernelPollEventFlag(intptr_t ef, uint64_t bit_pattern, unsigned int wait_mode, uint64_t *result_pattern);

#define SQ_SHUTDOWN_ON_GOING 100u
#define SQ_SUSPEND_ON_GOING 300u
#define SQ_MAIN_ON_STANDBY 500u
#define SQ_SHELLUI_SHUTDOWN_IN_PROGRESS 0x0000000000200000ULL
#define SQ_WAITMODE_OR 2u

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static intptr_t g_info = -1, g_status = -1;
static int g_info_open, g_status_open, g_quiet, g_open_said, g_shell_said;
static unsigned g_state = 0xffffffffu;
static uint64_t g_next_open_ms, g_next_poll_ms;

static const char *state_name(unsigned s) {
    switch (s) {
    case 0: return "INVALID";
    case 10: return "INITIALIZING";
    case 100: return "SHUTDOWN_ON_GOING";
    case 200: return "POWER_SAVING";
    case 300: return "SUSPEND_ON_GOING";
    case 500: return "MAIN_ON_STANDBY";
    case 1000: return "WORKING";
    default: return "other";
    }
}

static int poll_locked(uint64_t t) {
    if (!g_info_open && t >= g_next_open_ms) {
        const int rc = sceKernelOpenEventFlag(&g_info, "SceSystemStateMgrInfo");
        if (rc >= 0) {
            g_info_open = 1;
        } else {
            g_next_open_ms = t + 5000;
            if (!g_open_said) {
                g_open_said = 1;
                hlog("shutdown watch: SceSystemStateMgrInfo does not open (rc 0x%08x): the watch is off; tried again every 5 s", (unsigned)rc);
            }
        }
    }
    if (!g_status_open && g_info_open && t >= g_next_open_ms) {
        if (sceKernelOpenEventFlag(&g_status, "SceSystemStateMgrStatus") >= 0) g_status_open = 1;
        else g_next_open_ms = t + 5000;
    }
    int quiet = 0;
    if (g_info_open) {
        uint64_t pat = 0;
        if (sceKernelPollEventFlag(g_info, UINT64_MAX, SQ_WAITMODE_OR, &pat) == 0) {
            const unsigned st = (unsigned)(pat & 0xffffu);
            quiet = st == SQ_SHUTDOWN_ON_GOING || st == SQ_SUSPEND_ON_GOING || st == SQ_MAIN_ON_STANDBY;
            if (st != g_state) {
                hlog("shutdown watch: system state %u (%s) -> %u (%s)%s", g_state, g_state == 0xffffffffu ? "first look" : state_name(g_state), st, state_name(st),
                     quiet ? ": the game tiles go quiet" : "");
                g_state = st;
            }
        }
    }
    if (g_status_open) {
        uint64_t pat = 0;
        const int shell = sceKernelPollEventFlag(g_status, UINT64_MAX, SQ_WAITMODE_OR, &pat) == 0 && (pat & SQ_SHELLUI_SHUTDOWN_IN_PROGRESS);
        if (shell && !g_shell_said) hlog("shutdown watch: SceSystemStateMgrStatus: the shell's shutdown is in progress: the game tiles go quiet");
        g_shell_said = shell;
        if (shell) quiet = 1;
    }
    return quiet;
}

int sys_quiet(void) {
    pthread_mutex_lock(&g_mu);
    const uint64_t t = plat_now_ms();
    if (t >= g_next_poll_ms) { /* (ten looks a second at most, whoever asks) */
        g_next_poll_ms = t + 100;
        g_quiet = poll_locked(t);
    }
    const int q = g_quiet;
    pthread_mutex_unlock(&g_mu);
    return q;
}
