/* PS5SX3 Helper: its paths and its log (see helper.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "helper.h"
#include "helper_platform.h"

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

helper_paths g_paths;
volatile int g_helper_stop;
volatile int g_helper_root_missing;

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

void helper_paths_init(helper_paths *p, const char *root) {
    memset(p, 0, sizeof(*p));
    snprintf(p->root, sizeof(p->root), "%s", root);
    size_t n = strlen(p->root);
    while (n > 1 && p->root[n - 1] == '/') p->root[--n] = 0;
    snprintf(p->logs, sizeof(p->logs), "%s/logs", p->root);
    snprintf(p->games, sizeof(p->games), "%s/games", p->root);
    snprintf(p->log_file, sizeof(p->log_file), "%s/ps5sx3-helper.log", p->logs);
    snprintf(p->pid_file, sizeof(p->pid_file), "%s/ps5sx3-helper.pid", p->logs);
    snprintf(p->state_file, sizeof(p->state_file), "%s/disc-state.txt", p->logs);
    snprintf(p->request_file, sizeof(p->request_file), "%s/disc-launch.txt", p->logs);
    snprintf(p->copy_folder_file, sizeof(p->copy_folder_file), "%s/config/disc-copy-folder.txt", p->root);
    snprintf(p->insert_file, sizeof(p->insert_file), "%s/config/disc-insert.txt", p->root);
    snprintf(p->copies_file, sizeof(p->copies_file), "%s/disc-copies.txt", p->logs);
    snprintf(p->choice_file, sizeof(p->choice_file), "%s/disc-choice.txt", p->logs);
    snprintf(p->folders_file, sizeof(p->folders_file), "%s/config/disc-game-folders.txt", p->root);
}

static void put_line(const char *text) {
    char line[700];
    snprintf(line, sizeof(line), "[ps5sx3-helper] %s\n", text);
    plat_klog(line);
    if (!g_paths.log_file[0]) return;
    pthread_mutex_lock(&g_log_lock);
    FILE *f = fopen(g_paths.log_file, "a");
    if (f) {
        const time_t now = time(NULL);
        struct tm tm;
        char when[32] = "";
        if (gmtime_r(&now, &tm)) strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
        fprintf(f, "%s %s\n", when, text);
        fclose(f);
    }
    pthread_mutex_unlock(&g_log_lock);
}

void hlog(const char *fmt, ...) {
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    put_line(buf);
}

void hnotify(const char *fmt, ...) {
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    plat_notify_text(buf);
    char line[620];
    snprintf(line, sizeof(line), "notification: %s", buf);
    put_line(line);
}

void hlog_rotate(void) {
    struct stat st;
    if (stat(g_paths.log_file, &st) == 0 && st.st_size > 512 * 1024) {
        char old[620];
        snprintf(old, sizeof(old), "%s.1", g_paths.log_file);
        unlink(old);
        rename(g_paths.log_file, old);
    }
}

/* ---- version 8: the helper's end in its log (TB14.2: a helper died mid-copy and left no trace) ---- */
static char *put_num(char *p, long long v) {
    char t[24];
    int n = 0;
    const int neg = v < 0;
    unsigned long long u = neg ? (unsigned long long)(-(v + 1)) + 1 : (unsigned long long)v;
    do { t[n++] = (char)('0' + u % 10); u /= 10; } while (u && n < (int)sizeof(t));
    if (neg) *p++ = '-';
    while (n) *p++ = t[--n];
    return p;
}

static char *put_str(char *p, const char *s, const char *end) {
    while (*s && p < end) *p++ = *s++;
    return p;
}

static const char *sig_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGILL: return "SIGILL";
    case SIGFPE: return "SIGFPE";
    case SIGABRT: return "SIGABRT";
    case SIGTRAP: return "SIGTRAP";
    case SIGTERM: return "SIGTERM";
    case SIGINT: return "SIGINT";
    case SIGHUP: return "SIGHUP";
    case SIGQUIT: return "SIGQUIT";
    case SIGUSR1: return "SIGUSR1";
    case SIGUSR2: return "SIGUSR2";
    default: return "a signal";
    }
}

/* Only write(2), open(2), time(3) and getpid(2) here: what a signal handler may call. The line has the epoch time, not the date. */
static void on_fatal(int sig) {
    char line[256];
    char *p = line, *const end = line + sizeof(line) - 2;
    p = put_str(p, "[unix time ", end);
    p = put_num(p, (long long)time(NULL));
    p = put_str(p, "] the helper (pid ", end);
    p = put_num(p, (long long)getpid());
    p = put_str(p, ") ends on ", end);
    p = put_str(p, sig_name(sig), end);
    p = put_str(p, " (signal ", end);
    p = put_num(p, sig);
    p = put_str(p, ")", end);
    *p++ = '\n';
    if (g_paths.log_file[0]) {
        const int fd = open(g_paths.log_file, O_WRONLY | O_APPEND | O_CREAT, 0666);
        if (fd >= 0) {
            (void)!write(fd, line, (size_t)(p - line));
            close(fd);
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void on_exit_logged(void) { hlog("exit: the helper ends (pid %d)", (int)getpid()); }

void hlog_watch_end(void) {
    static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGTERM, SIGINT, SIGHUP, SIGQUIT, SIGUSR1, SIGUSR2};
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_fatal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESETHAND | SA_NODEFER;
        sigaction(sigs[i], &sa, NULL);
    }
    atexit(on_exit_logged);
}
