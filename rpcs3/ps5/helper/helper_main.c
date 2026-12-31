/* PS5SX3 Helper: the program (see README.md and helper.h).
 *
 * PS5SX3 sends this ELF to the console's ELF loader (127.0.0.1:9021) when it starts and no helper of its version is running; it can also
 * be sent from a PC (then it works on /data/homebrew/PPSA99303/rpcs3, or, version 11, on the root the pointer rpcs3-location.txt there
 * names: a drive's PS5SX3/rpcs3). It stays until the console is turned off, or (version 11) until the pointer names another root than
 * its own (the title moved its data: the title starts a helper there):
 *   - one copy at a time: the pid file (logs/ps5sx3-helper.pid) names the copy that runs. A new copy writes its own pid there; the one
 *     before sees that within a second and leaves. A copy that does not leave within 10 s is ended, but only when its process carries our
 *     name (HELPER_PROC_NAME): the pid file's number alone never ends a process (it may be another program's by now).
 *   - the pid file's time is the heartbeat (touched every 3 s): the title believes the helper runs while it is fresh.
 *   - its services run on threads of their own: the disc service (disc_service.h) and, from version 3, the write service (write_service.h:
 *     127.0.0.1:9070 only, which PS5SX3's package installs write their files through); from version 12 the disc read service
 *     (disc_play.h: 127.0.0.1:9072 only, a PS3 disc's sectors for a game played from the drive).
 *   - version 19: the disc tile (disc_tile.h) on a thread of its own: a PS3 disc's game on the home screen in place of the system's
 *     "Unsupported Disc" tile.
 *   - version 22: the tile thread waits on one kqueue (appdb_watch.h: app.db's changes and its wake pipe) instead of sleeping 250 ms, so the
 *     guard of the system's tile (disc_tile.h) answers a write of the shell within a look; the disc service's thread wakes it when it names a
 *     disc or sees a PS3 one, and the tile thread wakes the disc thread when a PS3 disc's files are on the mount (PS5SX2's disc helper
 *     running: the disc service's mount look comes at once instead of up to 2 s later; the drive is never asked sooner).
 *   - version 23: the game tiles (game_tile.h) look on the tile thread, in its loop (their worker thread builds the tiles' folders).
 *   - nothing goes to stdout: that is the loader's connection, which the title closes once it has sent the ELF (stdin, stdout and stderr
 *     are /dev/null from the start, and SIGPIPE is ignored).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "appdb_watch.h"
#include "disc_play.h"
#include "disc_service.h"
#include "disc_tile.h"
#include "game_tile.h"
#include "helper.h"
#include "helper_platform.h"
#include "helper_ps5.h"
#include "keep_front.h"
#include "tile_data.h"
#include "write_service.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* The launch block (helper.h): in the file as built, found and filled in by the title. */
__attribute__((used, aligned(16))) volatile helper_launch g_launch = {HELPER_LAUNCH_MARKER, HELPER_VERSION, 0, 0, 0, "", ""};

static void quiet_stdio(void) {
    const int fd = open("/dev/null", O_RDWR);
    if (fd < 0) return;
    dup2(fd, 0);
    dup2(fd, 1);
    dup2(fd, 2);
    if (fd > 2) close(fd);
}

/* ------------------------------------------------------------------ */
/* The pid file                                                        */
/* ------------------------------------------------------------------ */
static int read_pid_file(void) {
    FILE *f = fopen(g_paths.pid_file, "r");
    if (!f) return 0;
    char line[128];
    int pid = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "pid=", 4)) pid = atoi(line + 4);
        else if (line[0] >= '0' && line[0] <= '9' && !pid) pid = atoi(line); /* (a bare number) */
    }
    fclose(f);
    return pid;
}

static void write_pid_file(void) {
    char tmp[620];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_paths.pid_file);
    FILE *f = fopen(tmp, "w");
    if (!f) { hlog("cannot write %s (errno %d)", tmp, errno); return; }
    fprintf(f, "pid=%d\nversion=%d\nstarted=%lld\nname=%s\n", (int)getpid(), HELPER_VERSION, (long long)time(NULL), HELPER_NAME);
    fclose(f);
    chmod(tmp, 0666);
    if (rename(tmp, g_paths.pid_file) != 0) hlog("cannot write %s (errno %d)", g_paths.pid_file, errno);
}

/* The copy that ran before this one leaves (it sees the pid file name this one), or is ended when it is ours and does not. */
static void take_over(void) {
    const int old = read_pid_file();
    write_pid_file();
    if (old <= 0 || old == (int)getpid()) return;
    char comm[32] = {0};
    if (!ps5_proc_name(old, comm, sizeof(comm))) { hlog("the helper before (pid %d) is not running", old); return; }
    if (strcmp(comm, HELPER_PROC_NAME) != 0) {
        /* (another program's now, after a restart; or a copy of ours that could not take our name: it sees the pid file and leaves) */
        hlog("pid %d of the pid file runs as '%s', not as a helper of ours: left alone", old, comm);
        return;
    }
    hlog("the helper before (pid %d) runs: waiting for it to leave", old);
    for (int i = 0; i < 100; i++) {
        usleep(100 * 1000);
        if (!ps5_proc_name(old, comm, sizeof(comm)) || strcmp(comm, HELPER_PROC_NAME) != 0) { hlog("pid %d left", old); return; }
    }
    hlog("the helper before (pid %d) did not leave: SIGKILL rc=%d", old, kill(old, SIGKILL));
}

/* ------------------------------------------------------------------ */
/* The services                                                        */
/* ------------------------------------------------------------------ */
/* Version 22: the wake pipes (made before any thread starts, non-blocking both ends, never closed) */
static int g_tile_wake[2] = {-1, -1}, g_disc_wake[2] = {-1, -1};

static void make_pipe(int p[2], const char *what) {
    if (pipe(p) != 0) {
        hlog("the %s wake pipe was not made (errno %d): that thread looks on its timer alone", what, errno);
        p[0] = p[1] = -1;
        return;
    }
    for (int i = 0; i < 2; i++) {
        const int fl = fcntl(p[i], F_GETFL, 0);
        if (fl >= 0) fcntl(p[i], F_SETFL, fl | O_NONBLOCK);
    }
}
static void wake_fd(int fd) {
    if (fd < 0) return;
    const char c = 1;
    (void)!write(fd, &c, 1); /* (a full pipe already wakes it) */
}
static void drain_fd(int fd) {
    char b[64];
    while (fd >= 0 && read(fd, b, sizeof(b)) > 0) {
    }
}
static void helper_wake_tile(void) { wake_fd(g_tile_wake[1]); }
static void helper_wake_disc(void) { wake_fd(g_disc_wake[1]); }

static disc_service g_disc;
static volatile int g_disc_running;

static void *disc_thread(void *arg) {
    (void)arg;
    disc_service_init(&g_disc);
    while (!g_helper_stop) {
        const unsigned ms = disc_service_poll(&g_disc);
        /* version 22: the wait (100 ms steps as before) ends early only when the tile thread saw a PS3 disc's files and the disc service's
         * next look asks the drive nothing (disc_service_wake); a wake that came too soon after the last look is kept (25 ms steps) */
        const uint64_t until = plat_now_ms() + ms;
        int kept = 0;
        while (!g_helper_stop) {
            const uint64_t t = plat_now_ms();
            if (t >= until) break;
            if (kept) {
                const int w = disc_service_wake(&g_disc);
                if (w > 0) break;
                if (w == 0) kept = 0;
            }
            int left = (int)(until - t < 100 ? until - t : 100);
            if (kept && left > 25) left = 25;
            if (g_disc_wake[0] < 0) {
                usleep((useconds_t)left * 1000);
                continue;
            }
            struct pollfd p = {g_disc_wake[0], POLLIN, 0};
            if (poll(&p, 1, left) > 0) {
                drain_fd(g_disc_wake[0]);
                const int w = disc_service_wake(&g_disc);
                if (w > 0) break;
                if (w < 0) kept = 1;
            }
        }
    }
    disc_service_end(&g_disc); /* version 17: a speed level kept for the disc in the drive is taken back */
    g_disc_running = 0;
    return NULL;
}

static volatile int g_write_running;

static void *write_thread(void *arg) {
    (void)arg;
    const ws_config cfg = {g_paths.root, WS_PORT, WS_SPARE_PORT, 12000, NULL, NULL};
    write_service_run(&cfg);
    g_write_running = 0;
    return NULL;
}

static volatile int g_play_running;

/* Version 12: the disc read service (disc_play.h), for a PS3 disc played from the drive. */
static void *play_thread(void *arg) {
    (void)arg;
    const dp_config cfg = {DP_PORT, DP_SPARE_PORT, 12000};
    disc_play_run(&cfg);
    g_play_running = 0;
    return NULL;
}

static volatile int g_tile_running;

/* What the disc service says of the disc, for the disc tile (version 22: locals of the tile thread; the guard asks for it too). */
static void fill_disc(dt_disc *d) {
    disc_status st;
    char mount[400];
    g_disc_tile_on = !helper_flag("nodisctile"); /* version 20: the disc service starts nothing while the tile is on */
    disc_service_published(&st, mount, sizeof(mount));
    memset(d, 0, sizeof(*d));
    d->state = (int)st.state;
    snprintf(d->id, sizeof(d->id), "%s", st.id);
    snprintf(d->title, sizeof(d->title), "%s", st.title);
    snprintf(d->folder, sizeof(d->folder), "%s", st.folder);
    snprintf(d->launch, sizeof(d->launch), "%s", st.launch);
    snprintf(d->games_dir, sizeof(d->games_dir), "%s", st.games_dir);
    for (size_t n = strlen(d->games_dir); n > 1 && d->games_dir[n - 1] == '/'; n--) d->games_dir[n - 1] = 0;
    snprintf(d->mount, sizeof(d->mount), "%s", mount);
    snprintf(d->error, sizeof(d->error), "%s", st.error);
    snprintf(d->detail, sizeof(d->detail), "%s", st.detail);
    d->percent = st.percent;
    d->since = st.since;
    d->ps3_seen_ms = g_disc_ps3_seen_ms; /* version 21 */
    d->kind = disc_service_kind(&d->kind_ms); /* version 22 */
}

/* Version 32 (AI-assisted): the folder the tiles are copies of (helper_title_dir), looked for again every 2 s: a third of the consoles of
 * PS5SX3 1.0 have PS5SX3 on a USB drive or in another folder than /data/homebrew, and none of them could get a tile. The string is never
 * freed: the tiles' own threads may still read the one before. */
static void tile_source(dt_config *cfg) {
    const char *const dir = helper_title_dir();
    if (cfg->title_dir && !strcmp(dir, cfg->title_dir)) return;
    const int elsewhere = strcmp(dir, HELPER_TITLE_DIR) != 0;
    if (elsewhere && mkdir(cfg->homebrew, 0777) == 0) chmod(cfg->homebrew, 0777); /* (the tiles go there: it may never have been needed) */
    hlog("the home screen tiles are copies of %s%s", dir, elsewhere ? " (PS5SX3 is not in " HELPER_TITLE_DIR ")" : "");
    cfg->title_dir = dir;
}

/* Version 19: the disc tile (disc_tile.h), from what the disc service says of the disc. Version 22: one turn (disc_tile_turn: the guard's
 * look, the tile's every 250 ms) after each wait on the one kqueue (app.db's events and the wake pipe). Version 23: the game tiles
 * (game_tile.h) look in the same loop every 250 ms, after the turn; their wait is part of the kqueue wait's timeout. */
static void *tile_thread(void *arg) {
    (void)arg;
    char work[600];
    snprintf(work, sizeof(work), "%s/disc-tiles", g_paths.logs);
    dt_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.homebrew = "/data/homebrew";
    tile_source(&cfg);
    cfg.root = g_paths.root;
    cfg.request_file = g_paths.request_file;
    cfg.work = work;
    cfg.app_db = "/system_data/priv/mms/app.db";
    cfg.whitelist = "/data/whitelist.txt";
    cfg.user_app = "/user/app";
    cfg.user_appmeta = "/user/appmeta";
    cfg.smp_config = "/data/shadowmount/config.ini";
    cfg.sandbox = "/mnt/sandbox";
    cfg.stage = "/data/ps5sx3-disc-tile-stage"; /* version 20: the next tile made beforehand (outside every ShadowMount+ scan path) */
    cfg.disc_now = fill_disc;     /* version 22 */
    cfg.mnt_disc = "/mnt/disc";
    cfg.wake_disc = helper_wake_disc;
    if (g_tile_wake[0] >= 0) appdb_watch_add_read(g_tile_wake[0], DT_WAKE_PIPE);
    static dt_turn turn; /* (its dt_disc: 2 KiB, off the stack) */
    gt_config gcfg; /* version 23: the game tiles (game_tile.h): their look on this thread, in this loop (after the turn, below) */
    game_tile_config_init(&gcfg);
    uint64_t next_game = 0, next_source = plat_now_ms() + 2000;
    unsigned wait = 0, zeros = 0, floor_ms = 0;
    uint64_t zeros_t0 = plat_now_ms();
    while (!g_helper_stop) {
        const unsigned r = appdb_watch_wait((int)(wait > floor_ms ? wait : floor_ms));
        const uint64_t wake = plat_now_ms();
        unsigned why = 0;
        if (r & DT_WAKE_PIPE) {
            drain_fd(g_tile_wake[0]);
            why |= DT_WAKE_PIPE;
        }
        if (r & APPDB_WATCH_READY_DB) why |= DT_WAKE_DB;
        if (g_helper_stop) break;
        if (wake >= next_source) {
            tile_source(&cfg);
            next_source = wake + 2000;
        }
        wait = disc_tile_turn(&cfg, &turn, why, wake);
        /* version 23: the game tiles' look, every 250 ms: after the turn (the guard's look first: a write of the shell is answered before
         * theirs) and on this thread (their app.db work is the guard's one connection: tile_share.h). The turn's wait is old after it:
         * the next turn comes at once (the guard looks again and counts its wait anew). */
        const uint64_t gnow = plat_now_ms();
        if (gnow >= next_game) {
            game_tile_poll(&cfg, &gcfg);
            next_game = plat_now_ms() + 250;
            wait = 0;
        } else if (next_game - gnow < wait) {
            wait = (unsigned)(next_game - gnow);
        }
        /* a loop that never waits (a timer always due): more than 500 turns without a wait in a second: 10 ms at least, said once */
        if (wake - zeros_t0 >= 1000) {
            zeros_t0 = wake;
            zeros = 0;
            floor_ms = 0;
        }
        if (wait == 0 && ++zeros > 500 && !floor_ms) {
            static int said;
            if (!said++) hlog("the tile thread turned more than 500 times in a second without a wait: 10 ms between turns for the rest of the second (said once)");
            floor_ms = 10;
        }
    }
    disc_tile_end(&cfg);
    game_tile_end(&cfg, &gcfg);
    g_tile_running = 0;
    return NULL;
}

static int start_thread(void *(*fn)(void *), const char *name) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, fn == tile_thread ? 2u << 20 : 1u << 20); /* (the tile's pictures and SQLite: 2 MiB) */
    pthread_t t;
    const int rc = pthread_create(&t, &attr, fn, NULL);
    pthread_attr_destroy(&attr);
    if (rc != 0) hlog("the %s service did not start (pthread_create %d)", name, rc);
    else pthread_detach(t);
    return rc == 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
#ifdef SIGSYS
    signal(SIGSYS, SIG_IGN); /* (a system call the console lacks fails with ENOSYS instead of ending the helper: the write service's *at calls) */
#endif
    quiet_stdio();

    helper_launch launch;
    memcpy(&launch, (const void *)&g_launch, sizeof(launch));
    launch.root[sizeof(launch.root) - 1] = 0;
    launch.sender[sizeof(launch.sender) - 1] = 0;
    const int from_title = launch.magic == HELPER_LAUNCH_MAGIC && launch.size == sizeof(launch) && launch.root[0] == '/';
    /* Version 11: not sent by the title: the root the pointer names (a drive's), else the usual one. */
    char pointed[600], why[900];
    const int pointer = helper_root_from_pointer(HELPER_TITLE_DIR, "/mnt", pointed, sizeof(pointed), why, sizeof(why));
    helper_paths_init(&g_paths, from_title ? launch.root : pointed);
    g_helper_root_missing = from_title ? (launch.flags & HELPER_FLAG_ROOT_MISSING) != 0 : pointer == HP_MISSING;
    mkdir(g_paths.root, 0777);
    mkdir(g_paths.logs, 0777);
    hlog_rotate();
    hlog_watch_end();
    hlog("%s %d starting: pid %d, root %s (%s%s%s)", HELPER_NAME, HELPER_VERSION, (int)getpid(), g_paths.root,
         from_title ? "from the title" : "not sent by the title: ", from_title && launch.sender[0] ? ", sent by " : "",
         from_title ? launch.sender : why);
    if (g_helper_root_missing) hlog("the drive PS5SX3's data is on is not connected (%s): no PS3 disc is copied", from_title ? "the title says so" : why);
    ps5_helper_init();
    take_over();

    g_disc_tile_on = !helper_flag("nodisctile"); /* (before the disc service's first look) */
    make_pipe(g_tile_wake, "tile thread's"); /* version 22 */
    make_pipe(g_disc_wake, "disc thread's");
    g_disc_publish_hook = helper_wake_tile; /* (a disc named, or a PS3 disc seen: the tile thread at once) */
    g_disc_ps3_hook = helper_wake_tile;
    g_disc_running = start_thread(disc_thread, "disc");
    g_write_running = start_thread(write_thread, "write");
    g_play_running = start_thread(play_thread, "disc read");
    g_tile_running = start_thread(tile_thread, "disc tile");

    /* a PS3 disc put in does not take the player out of PS5SX3 (keep_front.h; flags/nokeepfront); TB18.1: also a disc whose drive gives no
     * PS3 profile (a burned one, an external drive's), seen by its files on the PS5's mount (the guard's look, disc_tile.h) */
    keep_front_start(&g_disc_ps3_seen_ms, &g_disc_ps3_mount_ms);
    tile_data_start(); /* version 27: /data in the sandbox of a tile's PS5SX3 (tile_data.h) */

    /* The heartbeat, and the watch for a newer copy (and, version 11, for a root the title moved). */
    time_t last_beat = 0, last_pointer = time(NULL);
    for (;;) {
        sleep(1);
        const int pid = read_pid_file();
        if (pid > 0 && pid != (int)getpid()) {
            hlog("another copy of the helper (pid %d) took over: leaving", pid);
            break;
        }
        const time_t now = time(NULL);
        if (now - last_pointer >= 5) {
            last_pointer = now;
            const int rc = helper_root_from_pointer(HELPER_TITLE_DIR, "/mnt", pointed, sizeof(pointed), why, sizeof(why));
            const int busy = g_disc.st.state == DS_COPYING || g_disc.st.state == DS_DECRYPTING;
            if ((rc == HP_DRIVE || rc == HP_CONSOLE) && strcmp(pointed, g_paths.root) != 0 && !busy &&
                helper_root_follows_pointer(HELPER_TITLE_DIR, "/mnt", g_paths.root)) {
                hlog("PS5SX3's data is at %s now (%s), not at %s: leaving (PS5SX3 starts a helper there)", pointed, why, g_paths.root);
                break;
            }
        }
        if (pid <= 0) {
            write_pid_file(); /* (taken away: written again) */
            last_beat = now;
        } else if (now - last_beat >= 3) {
            if (utimes(g_paths.pid_file, NULL) != 0) hlog("heartbeat: utimes errno %d", errno);
            last_beat = now;
        }
    }
    g_helper_stop = 1;
    helper_wake_tile(); /* (version 22: the waits end at once) */
    helper_wake_disc();
    for (int i = 0; i < 70 && (g_disc_running || g_write_running || g_play_running || g_tile_running); i++) usleep(100 * 1000);
    hlog("left%s%s%s%s", g_disc_running ? " (the disc service was still busy)" : "", g_write_running ? " (the write service was still busy)" : "",
         g_play_running ? " (the disc read service was still busy)" : "", g_tile_running ? " (the disc tile was still busy)" : "");
    return 0;
}
