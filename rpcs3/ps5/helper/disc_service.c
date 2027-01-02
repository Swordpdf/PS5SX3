/* PS5SX3 Helper: the disc service (see disc_service.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "disc_service.h"
#include "disc_play.h"
#include "helper.h"
#include "helper_platform.h"

#define ISO_LOG(...) hlog(__VA_ARGS__)
#include "iso_decrypt.h"
#include "udf_tree.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* The marks a copy keeps (names of the 2026-10-12 disc daemon, kept: a console that ran it has folders with them). */
#define MARK_DECRYPTED ".rps5s3-decrypted"    /* the folder holds the decrypted game */
#define MARK_DONE_LIST ".rps5s3-decrypt-done" /* the files decrypted so far (iso_decrypt.h) */
#define MARK_UDF_NAMES "names: the disc's UDF view" /* a line of MARK_DECRYPTED: the copy's names are the UDF view's (helper 4) */

static const uint64_t kMargin = 512ull << 20; /* free space left over after a copy */

/* Version 16: the device the disc is read from, for the log: the drive's cd node, else its pass node; /dev/cd0 before a drive is known. */
static const char *dev_label(const disc_service *s) {
    return s->drive.dev[0] ? s->drive.dev : s->drive.pass[0] ? s->drive.pass : PLAT_DISC_DEV;
}
static const plat_drive *drive_of(const disc_service *s) { return s->drive.pass[0] ? &s->drive : NULL; }
static int external(const disc_service *s) { return s->drive.pass[0] && !s->drive.internal; }

/* ------------------------------------------------------------------ */
/* The state file                                                      */
/* ------------------------------------------------------------------ */
/* Version 19: what disc-state.txt says, for the disc tile's thread (disc_tile.h): a copy under a lock, with the disc's mount. */
static pthread_mutex_t g_pub_mu = PTHREAD_MUTEX_INITIALIZER;
static disc_status g_pub;
static char g_pub_mount[400];

void disc_service_published(disc_status *st, char *mount, size_t mount_max) {
    pthread_mutex_lock(&g_pub_mu);
    *st = g_pub;
    snprintf(mount, mount_max, "%s", g_pub_mount);
    pthread_mutex_unlock(&g_pub_mu);
}

void (*g_disc_publish_hook)(void);
void (*g_disc_ps3_hook)(void);

static void publish(const disc_service *s) {
    pthread_mutex_lock(&g_pub_mu);
    const int changed = g_pub.state != s->st.state || strcmp(g_pub.id, s->st.id) != 0;
    g_pub = s->st;
    snprintf(g_pub_mount, sizeof(g_pub_mount), "%s", s->table_only ? "" : s->root);
    pthread_mutex_unlock(&g_pub_mu);
    if (changed && g_disc_publish_hook) g_disc_publish_hook(); /* (version 22: the tile thread woken: a disc named comes to it at once) */
}

/* Version 22: what is known of the disc's kind (disc_service.h), for the tile thread */
static int g_kind;
static uint64_t g_kind_ms;
static void set_kind(int k) {
    __atomic_store_n(&g_kind_ms, k ? plat_now_ms() : 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_kind, k, __ATOMIC_RELEASE);
}
int disc_service_kind(uint64_t *since_ms) {
    const int k = __atomic_load_n(&g_kind, __ATOMIC_ACQUIRE);
    if (since_ms) *since_ms = __atomic_load_n(&g_kind_ms, __ATOMIC_RELAXED);
    return k;
}
static int kind_of_profile(int p) {
    switch (p) {
    case PROFILE_PS3_DVD:
    case PROFILE_PS3_BD: return DK_PS3;
    case PROFILE_PS1_CD:
    case PROFILE_PS2_CD:
    case PROFILE_PS2_DVD: return DK_PS2;
    case PROFILE_PS4_BD:
    case PROFILE_PS5_BD: return DK_GAME;
    default: return DK_OTHER;
    }
}

static void write_state(disc_service *s, int force) {
    const uint64_t now = plat_now_ms();
    if (force) publish(s);
    if (!force && s->last_write_ms && now - s->last_write_ms < 1000) return;
    if (!force) publish(s);
    s->last_write_ms = now;
    /* TB14.3: the speed, sampled at each write (about once a second, not at each read) */
    if (s->st.state == DS_COPYING || s->st.state == DS_DECRYPTING) {
        disc_rate_sample(&s->rate, now, s->st.done, s->st.total, &s->st.rate_bs, &s->st.eta_s);
    } else {
        s->st.rate_bs = 0;
        s->st.eta_s = -1;
    }
    if (disc_state_write(g_paths.state_file, &s->st, (int64_t)time(NULL)) != 0) {
        if (!s->write_failed) hlog("cannot write %s (errno %d)", g_paths.state_file, errno);
        s->write_failed = 1;
    } else {
        s->write_failed = 0;
    }
}

static void set_state(disc_service *s, disc_state_kind k) {
    /* a copy or a decryption begins (or is taken up from st.done): its speed counts from here */
    if ((k == DS_COPYING || k == DS_DECRYPTING) && k != s->st.state) disc_rate_reset(&s->rate, plat_now_ms(), s->st.done);
    s->st.state = k;
    write_state(s, 1);
}

static double gb(uint64_t bytes) { return (double)bytes / 1e9; }

/* It stopped: why goes to the state file (the shelf says it in the menu's language) and to a notification. */
static void fail(disc_service *s, const char *code, const char *detail) {
    snprintf(s->st.error, sizeof(s->st.error), "%s", code);
    snprintf(s->st.detail, sizeof(s->st.detail), "%s", detail ? detail : "");
    s->st.launch[0] = 0;
    set_state(s, DS_ERROR);
    s->phase = SV_DONE;
    hlog("stopped: %s%s%s", code, detail && detail[0] ? ": " : "", detail ? detail : "");
    const char *t = s->st.title[0] ? s->st.title : "the disc";
    if (!strcmp(code, "no_space"))
        hnotify("PS5SX3: not enough free space to copy %s (%.1f GB needed, %.1f GB free)", t, gb(s->st.needed), gb(s->st.free_bytes));
    else if (!strcmp(code, "key_wrong"))
        hnotify("PS5SX3: the disc key in the games folder does not fit %s", t);
    else if (!strcmp(code, "key_unreadable"))
        hnotify("PS5SX3: the disc key file of %s is not a disc key (32 hexadecimal characters)", t);
    else if (!strcmp(code, "read_failed"))
        hnotify("PS5SX3: the disc could not be read; clean it and put it in again");
    else if (!strcmp(code, "incomplete"))
        hnotify("PS5SX3: the copy of %s is incomplete; delete its folder in the games folder and put the disc in again", t);
    else if (!strcmp(code, "no_files"))
        hnotify("PS5SX3: the PS5 shows no PS3 game files on this disc");
    else if (!strcmp(code, "folder_missing"))
        hnotify("PS5SX3: the disc copy folder %s is not there (its drive is not connected?). Connect it, or choose another folder in Settings > "
                "Library Settings > Game folders", detail ? detail : "");
    else if (!strcmp(code, "folder_fat32"))
        hnotify("PS5SX3: the disc copy folder %s is on a FAT32 drive, which cannot hold files of 4 GB. Choose another folder in Settings > "
                "Library Settings > Game folders", detail ? detail : "");
    else if (!strcmp(code, "disc_busy"))
        hnotify("PS5SX3: %s cannot be played from the drive while PS5SX2's disc helper uses it", t);
    else
        hnotify("PS5SX3: the copy of %s stopped; put the disc in again to go on", t);
}

/* ------------------------------------------------------------------ */
/* Starting the game                                                   */
/* ------------------------------------------------------------------ */
static void request_launch(disc_service *s) {
    FILE *f = fopen(g_paths.request_file, "w");
    if (!f) { hlog("cannot write %s (errno %d)", g_paths.request_file, errno); return; }
    fprintf(f, "%s\n%s\n%s\n%s/\n", s->st.launch, s->st.id, s->st.title, s->games_dir); /* (version 11: the folder, fourth) */
    fclose(f);
    chmod(g_paths.request_file, 0666);
    s->wrote_request = 1;
    hlog("start request: %s (%s)", s->st.launch, s->st.id);
    hnotify("PS5SX3: starting %s", s->st.title);
    plat_launch_title("start PS5SX3 into the game");
    s->front_at_ms = plat_now_ms() + 6000;
}

/* Version 20: the disc tile is on (helper_main.c's tile thread: no flags/nodisctile): a disc put in, or a copy that finishes, starts nothing
 * and brings nothing to the front: the person presses the disc's tile (disc_tile.c) or picks the shelf's disc item. Off: as before. */
volatile int g_disc_tile_on;

/* The game can start. `fresh`: it was ready when the disc went in (the person put the disc in to play it now). */
static void ready(disc_service *s, const char *launch, int fresh) {
    /* version 11: where its copy is (the next time the disc goes in it is found there, whatever the disc copy folder says by then). TB18.1:
     * not a copy the person put in one of the title's game folders (it is looked for there each time, and its names are left as they are) */
    if (s->games_dir[0] && !(s->action == DA_USE && s->copy_strict)) helper_copy_record_set(g_paths.copies_file, s->st.id, s->games_dir);
    if (strcmp(launch, "@disc") != 0) { /* TB18.1: a finished copy is there now */
        s->st.copied = 1;
        snprintf(s->copy_dir, sizeof(s->copy_dir), "%s", s->games_dir);
    }
    snprintf(s->st.launch, sizeof(s->st.launch), "%s", launch);
    s->st.error[0] = 0;
    s->st.detail[0] = 0;
    set_state(s, DS_READY);
    s->phase = SV_DONE;
    hlog("ready: %s", launch);
    if (g_disc_tile_on) {
        hlog("the disc tile is on: nothing started; its tile (or the shelf's disc item) starts it");
        if (!fresh && !plat_app_running()) hnotify("PS5SX3: %s is ready. Press its tile to play it.", s->st.title); /* (a copy that finished) */
        return;
    }
    if (plat_app_running()) {
        /* Its shelf shows the disc (the Game column's first item) and Cross starts it. A disc just put in brings PS5SX3 to the front. */
        hlog("PS5SX3 is running: its shelf shows the disc, and Cross starts it");
        if (fresh) plat_launch_title("bring PS5SX3 to the front (its shelf shows the disc)");
        else hnotify("PS5SX3: %s is ready to play", s->st.title);
        return;
    }
    if (fresh || !plat_other_app_running()) {
        request_launch(s);
    } else {
        hnotify("PS5SX3: %s is ready. Start PS5SX3 to play it.", s->st.title);
    }
}

/* ------------------------------------------------------------------ */
/* Progress                                                            */
/* ------------------------------------------------------------------ */
static void show_progress(disc_service *s, uint64_t done, uint64_t total, const char *what) {
    s->st.done = done;
    s->st.total = total;
    s->st.percent = total ? (int)(done * 100 / total) : 0;
    write_state(s, 0);
    const int q = total ? (int)(done * 4 / total) : 0;
    if (q > s->quarter && q < 4) {
        s->quarter = q;
        if (!plat_app_running()) hnotify("PS5SX3: %s %s, %d%%", what, s->st.title, s->st.percent); /* (the shelf shows it while PS5SX3 runs) */
    }
}

static int other_helper(disc_service *s, uint64_t now);

/* ------------------------------------------------------------------ */
/* Version 12: the person's choice, play from the drive or copy        */
/* ------------------------------------------------------------------ */
volatile int g_copy_cancel;

/* Version 13, TB18.1: the setting for every disc put in. An older title's "ask" (TB15.2-TB18: the shelf asked) is "play": the question is
 * gone, and a disc that is not copied before the person says so is what "ask" was for. */
int disc_insert_mode(void) {
    FILE *f = fopen(g_paths.insert_file, "r");
    if (!f) return DI_COPY;
    char line[256];
    int mode = DI_COPY;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "when=", 5)) mode = !strcmp(line + 5, "ask") || !strcmp(line + 5, "play") ? DI_PLAY : DI_COPY;
    }
    fclose(f);
    return mode;
}

/* TB18.1: the person's choice for the disc in the drive, this time (logs/disc-choice.txt; DISC_CHOICE_NONE: none, or another time's). */
static int choice_now(const disc_service *s, uint64_t *at) {
    return disc_choice_read(g_paths.choice_file, s->st.id, s->st.since, at);
}

/* While a copy (or its decryption) runs: the person chose to play the disc from the drive this time? Looked at every 2 s or 16 MiB. */
static void watch_choice(disc_service *s) {
    const uint64_t now = plat_now_ms();
    if (now - s->choice_ms < 2000 && ++s->choice_calls < 16) return;
    s->choice_ms = now;
    s->choice_calls = 0;
    uint64_t at = 0;
    if (!g_copy_cancel && choice_now(s, &at) == DISC_CHOICE_PLAY && at != s->st.choice_at) {
        hlog("the person chose to play %s from the drive this time: the copy stops (its folder stays, and is taken up when the disc is copied again)",
             s->st.id);
        g_copy_cancel = 1;
    }
}

/* The copy's speed every 256 MiB read (TB11 told it every GB: where a copy slows down, a dirty part of the disc, a drive that keeps a low
 * speed), from the bytes read from the disc (its device's and its mount's; the files a copy taken up skips are not counted); and its first
 * and last quarter. Version 9: no speed command is sent to the drive (the 2026-10-22 probe: its default speed is its highest). */
static struct {
    uint64_t mark_read, mark_ms, to_read;
    uint64_t q1_ms, q4_from_read, q4_from_ms; /* when the first quarter was read; where and when the last one began */
} g_speed;

static double mbps(uint64_t bytes, uint64_t ms) { return ms ? (double)bytes / 1e6 / ((double)ms / 1000.0) : 0.0; }

static void copy_progress(void *ctx, uint64_t done, uint64_t total) {
    disc_service *s = (disc_service *)ctx;
    const uint64_t now = plat_now_ms();
    const uint64_t rd = s->last_copy.read_bytes + s->last_copy.dev_bytes;
    if (rd >= g_speed.mark_read + s->speed_log_step) {
        hlog("  copy speed: %.2f of %.2f GB, %.0f MiB read: the last %.0f MiB at %.1f MB/s%s%s%s", gb(done), gb(total), (double)rd / 1048576.0,
             (double)(rd - g_speed.mark_read) / 1048576.0, mbps(rd - g_speed.mark_read, now - g_speed.mark_ms),
             s->last_copy.read_bytes ? "" : " (", s->last_copy.read_bytes ? "" : dev_label(s), s->last_copy.read_bytes ? "" : ")");
        g_speed.mark_read = rd;
        g_speed.mark_ms = now;
    }
    if (g_speed.to_read) {
        if (!g_speed.q1_ms && rd * 4 >= g_speed.to_read) g_speed.q1_ms = now;
        if (!g_speed.q4_from_ms && rd * 4 >= g_speed.to_read * 3) { g_speed.q4_from_read = rd; g_speed.q4_from_ms = now; }
    }
    /* (version 9: the mount copy that follows the copy from the sectors counts the files again from 0: the shelf's bar does not go back) */
    if (total == s->st.total && done < s->st.done) done = s->st.done;
    show_progress(s, done, total, "copying");
    watch_choice(s);
    ds_tick(&s->speed, !s->other_helper); /* version 17 */
}

/* Version 29 (TB19.8): the decryption's speed every 256 MiB, as the copy's (2026-11-02: GT5's 14.74 GB took 668 s with no line between
 * "to decrypt" and "decrypted", so it looked stuck). decrypt_folder sets it going. */
static struct { uint64_t done, mark, mark_ms; } g_unlock_speed;

static void unlock_progress(void *ctx, uint64_t bytes) {
    disc_service *s = (disc_service *)ctx;
    g_unlock_speed.done += bytes;
    if (g_unlock_speed.done >= g_unlock_speed.mark + s->speed_log_step) {
        const uint64_t now = plat_now_ms();
        hlog("  decrypt speed: %.2f of %.2f GB: the last %.0f MiB at %.1f MB/s", gb(g_unlock_speed.done), gb(s->st.total),
             (double)(g_unlock_speed.done - g_unlock_speed.mark) / 1048576.0, mbps(g_unlock_speed.done - g_unlock_speed.mark, now - g_unlock_speed.mark_ms));
        g_unlock_speed.mark = g_unlock_speed.done;
        g_unlock_speed.mark_ms = now;
    }
    show_progress(s, s->st.done + bytes, s->st.total, "unlocking");
    watch_choice(s);
    ds_tick(&s->speed, !s->other_helper); /* version 17 */
}

static int stopping(void *ctx) { (void)ctx; return g_helper_stop || g_copy_cancel; }

static int is_ps3_profile(int p);
static int drive_profile(disc_service *s, const plat_drive *d);

/* A read of the disc failed: was it taken out? Its files gone from the mount say so without a word to the drive (TB13.2); otherwise the
 * drive is asked, unless PS5SX2's disc helper runs (then the files on the mount are all that is looked at). */
static int disc_gone(void *ctx) {
    disc_service *s = (disc_service *)ctx;
    if (s->root[0] && !plat_disc_files_there(s->root)) {
        hlog("a read failed and the disc's files are gone from %s: the disc is out", s->root);
        return 1;
    }
    if (external(s) && !plat_drive_present(&s->drive)) { /* version 16 */
        hlog("a read failed and the drive %s (%s) is gone: unplugged", s->drive.name, s->drive.what);
        return 1;
    }
    if (s->other_helper) return 0;
    const int p = drive_profile(s, drive_of(s));
    hlog("asked the drive after a failed read: %#x", (unsigned)(p & 0xFFFF));
    return p == PROFILE_NONE || p == 0 || p == PROFILE_NO_DRIVE || (is_ps3_profile(s->disc_prof) && p > 0 && !is_ps3_profile(p));
}

/* ------------------------------------------------------------------ */
/* The copy                                                            */
/* ------------------------------------------------------------------ */
/* Version 8: the disc's file table while a copy runs, for a read of the mount that fails: an encrypted disc's (read before its copy), or one
 * read from the disc at the first failed read. */
static const iso_tree_t *g_copy_tree;
static iso_tree_t g_own_tree;
static int g_own_tree_tried;
static int g_copy_tree_udf; /* version 12 (TB15): g_copy_tree is the disc's UDF view (its names are the disc's own) */
static int g_names_given;   /* version 12 (TB15): the last copy_disc gave the copy the disc's UDF names */
static int give_udf_names(const char *folder, const iso_tree_t *udf);
static int raw_rd(uint32_t lba, uint32_t count, uint8_t *buf);

static const iso_file_t *copy_tree_file(const char *rel) {
    if (!g_copy_tree && !g_own_tree_tried) {
        g_own_tree_tried = 1;
        udf_info_t ui;
        if (udf_tree_read(&g_own_tree, raw_rd, &ui)) g_copy_tree = &g_own_tree, g_copy_tree_udf = 1;
        else if (tree_free(&g_own_tree), tree_read(&g_own_tree, raw_rd)) g_copy_tree = &g_own_tree, g_copy_tree_udf = 0;
        else tree_free(&g_own_tree);
        hlog("the disc's file table for the failed read: %s", g_copy_tree ? "read" : "it does not read either");
    }
    if (!g_copy_tree) return NULL;
    for (size_t i = 0; i < g_copy_tree->nfile; i++)
        if (!strcasecmp(g_copy_tree->file[i].path, rel)) return &g_copy_tree->file[i];
    return NULL;
}

/* A pread of the mount failed: the same piece read from the drive itself (READ(12) through the pass device, the drive retrying as it does),
 * at the sectors the disc's file table gives the file; the drive's sense logged. 1 when `buf` holds the piece. */
static int copy_read_failed(void *ctx, const char *src, uint64_t off, uint8_t *buf, size_t len, int err) {
    disc_service *s = (disc_service *)ctx;
    const size_t rl = strlen(s->root);
    const char *rel = !strncmp(src, s->root, rl) && src[rl] == '/' ? src + rl + 1 : src;
    if (s->other_helper) { hlog("read of %s failed (errno %d): the drive is not asked while PS5SX2's disc helper runs", rel, err); return 0; }
    const iso_file_t *f = copy_tree_file(rel);
    if (!f) { hlog("read of %s failed (errno %d): its place on the disc is not known, the drive is not asked", rel, err); return 0; }
    static uint8_t tmp[COPY_DISC_READ + 2048];
    uint64_t ext_at = 0;
    size_t filled = 0;
    for (uint32_t e = 0; e < f->next && filled < len; e++) {
        const iso_ext_t *x = &g_copy_tree->ext[f->ext0 + e];
        const uint64_t pos = off + filled;
        if (pos >= ext_at + x->size) { ext_at += x->size; continue; }
        const uint64_t in_ext = pos - ext_at;
        const size_t n = (size_t)(len - filled < x->size - in_ext ? len - filled : x->size - in_ext);
        if (x->lba == ISO_LBA_HOLE) {
            memset(buf + filled, 0, n);
        } else {
            const uint32_t lba = x->lba + (uint32_t)(in_ext / 2048), skip = (uint32_t)(in_ext % 2048);
            const uint32_t count = (uint32_t)((skip + n + 2047) / 2048);
            if (count * 2048u > sizeof(tmp)) return 0;
            int ok = 0;
            for (int t = 0; t < 2 && !ok; t++) {
                ok = plat_raw_read(lba, count, tmp) == 0;
                const uint32_t sense = plat_last_sense();
                hlog("read of %s at %llu failed (errno %d): the drive's own read of sectors %u..%u %s, sense %u/%02X/%02X", rel,
                     (unsigned long long)pos, err, lba, lba + count - 1, ok ? "worked" : "failed", sense >> 16 & 15, sense >> 8 & 0xFF, sense & 0xFF);
            }
            if (!ok) return 0;
            memcpy(buf + filled, tmp + skip, n);
        }
        filled += n;
        ext_at += x->size;
    }
    return filled == len;
}

/* ---- Version 9: the copy from the disc's sectors (disc_copy.h) ---- */
static int g_dev_fd = -1;
static const char *g_copy_tree_view = "UDF"; /* which table g_copy_tree is */

static long dev_read(void *ctx, uint8_t *buf, size_t n, uint64_t off) {
    (void)ctx;
    return plat_disc_dev_pread(g_dev_fd, buf, n, off);
}

/* The disc's table read through its device (no command to the drive). */
static int dev_rd(uint32_t lba, uint32_t count, uint8_t *buf) {
    const size_t want = (size_t)count * 2048;
    return plat_disc_dev_pread(g_dev_fd, buf, want, (uint64_t)lba * 2048) == (long)want ? 0 : -1;
}

/* A piece of the device that does not read: the drive's own READ(12) (two tries, the sense logged), as helper 8 does for the mount. */
static int dev_drive_read(void *ctx, uint32_t lba, uint32_t count, uint8_t *buf) {
    disc_service *s = (disc_service *)ctx;
    if (s->other_helper) { hlog("%s: sectors %u..%u: the drive is not asked while PS5SX2's disc helper runs", dev_label(s), lba, lba + count - 1); return 0; }
    for (int t = 0; t < 2; t++) {
        const int ok = plat_raw_read(lba, count, buf) == 0;
        const uint32_t sense = plat_last_sense();
        hlog("%s: sectors %u..%u: the drive's own read %s, sense %u/%02X/%02X", dev_label(s), lba, lba + count - 1, ok ? "worked" : "failed",
             sense >> 16 & 15, sense >> 8 & 0xFF, sense & 0xFF);
        if (ok) return 1;
    }
    return 0;
}

/* TB15.1: why the copy goes through the mount (disc-state.txt's slow=, the shelf says it), the first reason kept */
static void set_slow(disc_service *s, const char *why) {
    if (s->st.slow[0]) return;
    snprintf(s->st.slow, sizeof(s->st.slow), "%s", why);
    write_state(s, 1);
}

static int dev_leave(void *ctx) {
    disc_service *s = (disc_service *)ctx;
    if (!other_helper(s, plat_now_ms())) return 0;
    if (s->table_only) hlog("PS5SX2's disc helper runs now: %s is left to it; the copy goes on when the disc is looked at again", dev_label(s));
    else hlog("PS5SX2's disc helper runs now: %s is left to it, the mount copies the rest", dev_label(s));
    set_slow(s, "ps5sx2");
    return 1;
}

/* Version 14: the eject button pressed during the copy from the sectors. The system takes the disc's files off its mount first and then
 * ejects it, which it cannot do while /dev/cd0 is open (the reads would even go on: the disc is still in the drive). So the mount is
 * looked at before every 1 MiB read (a stat), and the copy stops "disc out" at once when the files are gone: copy_from_sectors closes the
 * device on its way out, and the copy goes on from where it stopped when the disc is put in again. */
static int dev_out(void *ctx) {
    disc_service *s = (disc_service *)ctx;
    if (s->table_only) {
        /* version 16: a disc without a mount (an external drive's): its drive unplugged (its nodes gone from /dev), a stat */
        if (plat_drive_present(&s->drive)) return 0;
        hlog("the drive %s (%s) is gone during the copy from %s (unplugged): the copy goes on when the disc is in again", s->drive.name,
             s->drive.what, dev_label(s));
        return 1;
    }
    if (!s->root[0] || plat_disc_files_there(s->root)) return 0;
    hlog("the disc's files are gone from %s during the copy from %s (the eject button): the device is closed now, the copy goes on "
         "when the disc is in again", s->root, dev_label(s));
    return 1;
}

/* ---- Version 29 (TB19.8): the copy decrypted as it is read ----
 * GT5 EU on 2026-11-02: 17.75 GB copied from the drive in 963 s, then its 14.74 GB of encrypted files read and written once more to decrypt
 * them, 668 s (22 MB/s: the second pass is the disc service's own reads and writes, not the AES), and room for its largest file (12.10 GB)
 * once more. Now the sectors are decrypted before they are written (the key and the region table are known before the copy: unlock()),
 * and each file that has encrypted sectors goes into the done list (MARK_DONE_LIST) before its first byte, so decrypt_folder finds it
 * done; it decrypts only what the mount copy wrote (the disc's ciphertext: files the table does not place, and those the check emptied). A
 * file the done list holds is never decrypted again; one the mount copy writes into is emptied and taken off it first. */
#define MARK_AS_READ ".rps5s3-decrypt-as-read" /* the copy in this folder is decrypted as it is read (it began so) */

static struct {
    const aes_dec_t *aes;
    const regions_t *reg;
    char folder[700], donefile[800];
    unsigned noted; /* files put in the done list by this copy */
} g_as_read;
static int g_as_read_on; /* set by unlock() while copy_disc runs */

static void as_read_decrypt(void *ctx, uint32_t lba, uint32_t count, uint8_t *buf) {
    (void)ctx;
    for (uint32_t i = 0; i < count; i++)
        if (sector_encrypted(g_as_read.reg, lba + i)) iso_dec_sector(g_as_read.aes, lba + i, buf + (size_t)i * 2048, buf + (size_t)i * 2048);
}

/* A file of the table with a sector in an encrypted region (as file_has_encrypted asks of the decryption's tree). */
static int raw_file_encrypted(const raw_file *f) {
    const regions_t *r = g_as_read.reg;
    for (uint32_t e = 0; e < f->next; e++) {
        const raw_ext *x = &f->ext[e];
        if (x->lba == RAW_HOLE) continue;
        const uint64_t ns = (x->size + 2047) / 2048;
        for (uint32_t i = 1; i < r->n; i += 2)
            if ((uint64_t)x->lba <= r->last[i] && (uint64_t)x->lba + ns > r->first[i]) return 1;
    }
    return 0;
}

/* Whether the done list `donefile` has the line `rel` (without regard to case, as the decryption looks it up). */
static int done_list_holds(const char *donefile, const char *rel) {
    char *d = slurp(donefile);
    int found = 0;
    for (char *s = d; s && *s && !found;) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        found = *s && !strcasecmp(s, rel);
        if (!e) break;
        s = e + 1;
    }
    free(d);
    return found;
}

/* The done list without the line `rel` (any case), written through a .tmp that takes its place once synced. 0, or -1. */
static int done_list_remove(const char *donefile, const char *rel) {
    char *d = slurp(donefile);
    if (!d) return -1;
    char tmp[900];
    snprintf(tmp, sizeof(tmp), "%s.tmp", donefile);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    int rc = fd >= 0 ? 0 : -1;
    for (char *s = d; rc == 0 && *s;) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        const size_t n = strlen(s);
        if (n && strcasecmp(s, rel) != 0 && (write(fd, "\n", 1) != 1 || write(fd, s, n) != (ssize_t)n || write(fd, "\n", 1) != 1)) rc = -1;
        if (!e) break;
        s = e + 1;
    }
    if (fd >= 0 && fsync(fd) != 0) rc = -1;
    if (fd >= 0 && close(fd) != 0) rc = -1;
    if (rc == 0 && rename(tmp, donefile) != 0) rc = -1;
    if (rc != 0) unlink(tmp);
    free(d);
    return rc;
}

/* The plan's `note` (disc_copy.h). A file without an encrypted sector is never in the list: decrypted or not, its bytes are the same. */
static int as_read_note(void *ctx, const raw_file *f, int what) {
    (void)ctx;
    if (!raw_file_encrypted(f)) return what == RAW_NOTE_ASK ? 1 : 0;
    if (what == RAW_NOTE_ASK) return done_list_holds(g_as_read.donefile, f->path);
    if (what == RAW_NOTE_TAKE_OFF) return done_list_remove(g_as_read.donefile, f->path);
    if (done_append(g_as_read.donefile, f->path) != 0) return -1;
    g_as_read.noted++;
    return 0;
}

/* The copy job's `mount_write`: a file the sectors wrote decrypted is emptied, then taken off the done list, before the mount copy writes the
 * disc's ciphertext into it (decrypt_folder decrypts it afterwards). */
static int as_read_mount_write(void *ctx, const char *dst) {
    (void)ctx;
    const size_t n = strlen(g_as_read.folder);
    if (strncmp(dst, g_as_read.folder, n) != 0 || dst[n] != '/' || !done_list_holds(g_as_read.donefile, dst + n + 1)) return 0;
    if (truncate(dst, 0) != 0 && errno != ENOENT) return -1;
    if (done_list_remove(g_as_read.donefile, dst + n + 1) != 0) return -1;
    hlog("copy: %s through the mount again (the disc's ciphertext): emptied, taken off the done list, decrypted after the copy", dst + n + 1);
    return 1;
}

static int dir_has_entries(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return 1; /* (a folder that does not list is not taken for an empty one) */
    struct dirent *de;
    int any = 0;
    while (!any && (de = readdir(d)) != NULL) any = strcmp(de->d_name, ".") && strcmp(de->d_name, "..");
    closedir(d);
    return any;
}

/* Whether the copy into `partial` is decrypted as it is read: a copy that begins now (the folder made, and marked first), or one that began
 * so (its mark). A copy an older helper began holds the disc's ciphertext and is decrypted after the copy, as before; so is every copy
 * with flags/disc_decrypt_after. */
static int decrypt_as_read(const char *partial) {
    char mark[800];
    snprintf(mark, sizeof(mark), "%s/" MARK_AS_READ, partial);
    if (helper_flag("disc_decrypt_after")) {
        hlog("copy: decrypted after the copy (flags/disc_decrypt_after)");
        return 0;
    }
    if (path_exists(mark)) {
        hlog("copy: decrypted as it is read (the copy began so)");
        return 1;
    }
    if (path_exists(partial) && dir_has_entries(partial)) {
        hlog("copy: the copy there was begun by an older helper (the disc's ciphertext): decrypted after the copy, as before");
        return 0;
    }
    if (mkdir(partial, 0777) != 0 && errno != EEXIST) {
        hlog("copy: mkdir(%s): errno %d", partial, errno);
        return 0;
    }
    static const char text[] = "this copy is decrypted as it is read (PS5SX3 Helper 29); " MARK_DONE_LIST " lists its files written decrypted\n";
    const int fd = open(mark, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    const int ok = fd >= 0 && write(fd, text, sizeof(text) - 1) == (ssize_t)(sizeof(text) - 1) && fsync(fd) == 0;
    if (fd >= 0 && close(fd) != 0 && ok) {
        unlink(mark);
        return 0;
    }
    if (!ok) {
        unlink(mark);
        hlog("copy: cannot write %s (errno %d): decrypted after the copy", mark, errno);
        return 0;
    }
    hlog("copy: decrypted as it is read (no second pass over the copy)");
    return 1;
}

/* The copy from the disc's sectors, before the mount copy (which finds its files complete and does what it left). COPY_OK or COPY_MOUNT
 * (the mount copy does it all, or the rest), else why the copy stopped. */
static int copy_from_sectors(disc_service *s, const char *partial) {
    copy_job *j = &s->last_copy;
    s->other_checked_ms = 0; /* (looked at now, not up to 10 s ago) */
    if (other_helper(s, plat_now_ms())) {
        if (s->table_only) {
            hlog("copy: not now (PS5SX2's disc helper runs: %s is not read while it does; the disc has no mount)", dev_label(s));
            snprintf(j->why, sizeof(j->why), "PS5SX2's disc helper runs");
            return COPY_STOPPED;
        }
        hlog("copy: through the mount (PS5SX2's disc helper runs: %s is not read while it does)", dev_label(s));
        set_slow(s, "ps5sx2");
        return COPY_MOUNT;
    }
    ds_disc_start(&s->speed, drive_of(s), s->disc_prof); /* version 17: the drive's speed and reads, before the copy reads it */
    g_dev_fd = plat_disc_dev_open(drive_of(s));
    if (g_dev_fd < 0) {
        if (s->table_only) {
            snprintf(j->why, sizeof(j->why), "%s does not open (errno %d)", dev_label(s), errno);
            hlog("copy: %s", j->why);
            return disc_gone(s) ? COPY_DISC_OUT : COPY_FAILED;
        }
        hlog("copy: through the mount (%s does not open: errno %d)", dev_label(s), errno);
        set_slow(s, "no_dev");
        return COPY_MOUNT;
    }
    const char *view = g_copy_tree_view;
    if (!g_copy_tree) {
        /* (a disc that is not encrypted: its table read now, through the device; helper 8's rescue of a failed mount read uses it too) */
        udf_info_t ui;
        g_own_tree_tried = 1;
        if (udf_tree_read(&g_own_tree, dev_rd, &ui)) {
            g_copy_tree = &g_own_tree;
            g_copy_tree_udf = 1;
            view = "UDF";
        } else {
            tree_free(&g_own_tree);
            if (tree_read(&g_own_tree, dev_rd)) {
                g_copy_tree = &g_own_tree;
                g_copy_tree_udf = 0;
                view = "ISO 9660";
                hlog("copy: the disc's UDF view does not read (%s): its ISO 9660 view places the files", ui.why);
            } else {
                tree_free(&g_own_tree);
                hlog("copy: through the mount (the disc's file table does not read from %s: UDF: %s; ISO 9660 neither)", dev_label(s), ui.why);
                plat_disc_dev_close(g_dev_fd);
                g_dev_fd = -1;
                set_slow(s, "no_udf");
                return COPY_MOUNT;
            }
        }
    }
    const iso_tree_t *t = g_copy_tree;
    _Static_assert(ISO_LBA_HOLE == RAW_HOLE, "the same mark for sectors not recorded");
    raw_file *rf = (raw_file *)calloc(t->nfile ? t->nfile : 1, sizeof(*rf));
    raw_ext *rx = (raw_ext *)calloc(t->next ? t->next : 1, sizeof(*rx));
    int rc = COPY_MOUNT;
    if (!rf || !rx) {
        hlog("copy: through the mount (out of memory for the disc's table)");
        set_slow(s, "other");
    } else {
        for (size_t i = 0; i < t->next; i++) { rx[i].lba = t->ext[i].lba; rx[i].size = t->ext[i].size; }
        for (size_t i = 0; i < t->nfile; i++) {
            rf[i].path = t->file[i].path;
            rf[i].size = t->file[i].size;
            rf[i].ext = rx + t->file[i].ext0;
            rf[i].next = t->file[i].next;
            rf[i].inl_lba = t->file[i].inl_lba;
            rf[i].inl_off = t->file[i].inl_off;
        }
        raw_plan p = {rf, t->nfile, dev_read, dev_drive_read, dev_leave, dev_out, dev_label(s), NULL, NULL};
        if (g_as_read_on) { /* version 29 */
            p.decrypt = as_read_decrypt;
            p.note = as_read_note;
        }
        hlog("copy: from the disc's sectors (%s, reads of 1 MiB in the disc's order), the files placed by its %s table (%zu files)%s", dev_label(s), view,
             t->nfile, s->table_only ? "; no mount: the table's own names and sizes" : "");
        const uint64_t t0 = plat_now_ms();
        rc = copy_tree_raw(s->table_only ? NULL : s->root, partial, &p, j);
        const uint64_t ms = plat_now_ms() - t0;
        hlog("copy: raw sectors: %.2f GB read from %s in %.0f s (%.1f MB/s), %llu read(s) of at most %u KiB; %llu file(s), %.2f GB "
             "written from them (%.2f GB of cut-off files not read again); %llu file(s) left to the mount; %u checked against the mount, %u not the same",
             gb(j->dev_bytes), dev_label(s), (double)ms / 1000.0, mbps(j->dev_bytes, ms), (unsigned long long)j->dev_reads, (unsigned)(j->dev_largest >> 10),
             (unsigned long long)j->raw_files, gb(j->raw_bytes), gb(j->raw_resumed), (unsigned long long)j->left_files, j->checked, j->mismatched);
        if (j->dev_errors) hlog("copy: %u read(s) of %s failed; %u piece(s) of 64 KiB given by the drive's own read", j->dev_errors, dev_label(s), j->dev_rescues);
        if (rc == COPY_MOUNT) {
            hlog("copy: the mount copies the rest (%s)", j->why);
            j->why[0] = 0;
            set_slow(s, "other"); /* (dev_leave said ps5sx2 already when that was why) */
        }
    }
    free(rf);
    free(rx);
    plat_disc_dev_close(g_dev_fd);
    g_dev_fd = -1;
    return rc;
}

/* Version 16: the tally of a disc without a mount, from its table (as copy_tally counts a mount: PS3_UPDATE left out at its top). 0, or -1
 * when there is no table or nothing in it. */
static int tally_table(const iso_tree_t *t, const char *dst, copy_job *j) {
    j->bytes = j->files = j->already = j->largest = 0;
    if (!t) { snprintf(j->why, sizeof(j->why), "no file table of the disc"); return -1; }
    for (size_t i = 0; i < t->nfile; i++) {
        const iso_file_t *f = &t->file[i];
        if (copy_skipped_path(f->path)) continue;
        j->files++;
        j->bytes += f->size;
        if (f->size > j->largest) j->largest = f->size;
        char p[1400];
        struct stat st;
        snprintf(p, sizeof(p), "%s/%s", dst, f->path);
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size == f->size) j->already += f->size;
    }
    if (!j->bytes) { snprintf(j->why, sizeof(j->why), "the disc's table lists no bytes"); return -1; }
    return 0;
}

/* Copies the disc into `partial`. `to_decrypt`: the copy is decrypted next, which needs room for its largest file once more. 1 when the
 * copy is complete. */
static int copy_disc(disc_service *s, const char *partial, int to_decrypt) {
    copy_job *j = &s->last_copy;
    memset(j, 0, sizeof(*j));
    g_names_given = 0;
    j->progress = copy_progress;
    j->disc_gone = disc_gone;
    j->read_failed = copy_read_failed;
    j->mount_write = g_as_read_on ? as_read_mount_write : NULL; /* version 29 */
    j->ctx = s;
    if (s->table_only && !g_copy_tree) { /* version 16: no mount: the disc's own table (unlock() set the one it read) */
        g_copy_tree = (const iso_tree_t *)s->table;
        g_copy_tree_udf = s->table_udf;
        g_copy_tree_view = s->table_udf ? "UDF" : "ISO 9660";
    }
    if (s->table_only ? tally_table(g_copy_tree, partial, j) != 0 : copy_tally(s->root, partial, j) != 0 || !j->bytes) {
        hlog("%s: nothing to copy (%llu bytes, %llu files) %s", s->root, (unsigned long long)j->bytes, (unsigned long long)j->files, j->why);
        fail(s, "read_failed", j->why);
        return 0;
    }
    const uint64_t avail = plat_free_bytes(s->games_dir);
    /* (version 29: a copy decrypted as it is read needs no room for its largest file once more; what the mount copies is checked then) */
    const uint64_t need = j->bytes - j->already + (to_decrypt && !g_as_read_on ? j->largest : 0) + kMargin;
    hlog("copy %s: %llu files, %.2f GB (%.2f GB there from before); %.2f GB free", s->st.folder, (unsigned long long)j->files, gb(j->bytes),
         gb(j->already), avail == UINT64_MAX ? -1.0 : gb(avail));
    if (j->already == j->bytes) {
        /* every file is there with its size (a copy that stopped before, at its decryption: the first TB10 helper's "incomplete") */
        hlog("the copy has every file of the disc already: nothing is read");
        g_names_given = !to_decrypt && give_udf_names(partial, NULL);
        return 1;
    }
    if (avail != UINT64_MAX && avail < need) {
        s->st.needed = need;
        s->st.free_bytes = avail;
        fail(s, "no_space", "");
        return 0;
    }
    /* version 11: the copy keeps this folder until it is done, whatever the disc copy folder is set to meanwhile */
    if (helper_copy_record_set(g_paths.copies_file, s->st.id, s->games_dir) != 0) hlog("cannot write %s (errno %d)", g_paths.copies_file, errno);
    s->quarter = (int)(j->already * 4 / j->bytes);
    s->st.done = j->already;
    s->st.total = j->bytes;
    s->st.percent = (int)(j->already * 100 / j->bytes);
    s->st.slow[0] = 0; /* (copy_from_sectors says why when the copy goes through the mount) */
    set_state(s, DS_COPYING);
    hnotify("PS5SX3: copying %s from the disc (%.1f GB). It can be played when the copy is done.", s->st.title, gb(j->bytes - j->already));
    if (ds_wanted() && !external(s) && ds_is_bd(s->disc_prof))
        hlog("drive speed: a Blu-ray in the PS5's own drive: its top level asked before its sectors are read (version 17; flags/" DS_FLAG_NO_SPEED ": not)");
    else
        hlog("drive speed: left as the drive sets it (no speed command: its default is its highest)");
    const uint64_t t0 = plat_now_ms();
    memset(&g_speed, 0, sizeof(g_speed));
    g_speed.mark_ms = t0;
    g_speed.to_read = j->bytes - j->already;
    g_own_tree_tried = 0;
    /* Version 9: the files from the disc's sectors first; the mount copy then finds them complete, and copies what that left (or all of
     * it, when the sectors were not used) and checks the files and bytes against the tally. */
    int rc = copy_from_sectors(s, partial);
    if (s->table_only) {
        /* version 16: no mount to copy through: the sectors did it all, or the copy stopped */
        if (rc == COPY_MOUNT) {
            if (!j->why[0]) snprintf(j->why, sizeof(j->why), "the disc's sectors could not be used and the disc has no mount");
            rc = COPY_FAILED;
        }
    } else if (rc == COPY_OK || rc == COPY_MOUNT) {
        rc = copy_tree(s->root, partial, j);
    }
    const uint64_t t1 = plat_now_ms();
    /* Version 12 (TB15): a copy that is not decrypted next gets the disc's UDF names here (decrypt_folder gives them to the others): the
     * mount may show a name in the ISO 9660 view's upper case (Up, BLUS30305: WALE/GLOBAL_SCENES/BULK.HO for the disc's
     * WALE/Global_Scenes/BULK.ho, which the game asks for and did not find). */
    g_names_given = rc == COPY_OK && !to_decrypt && give_udf_names(partial, g_copy_tree && g_copy_tree_udf ? g_copy_tree : NULL);
    if (g_copy_tree == &g_own_tree) tree_free(&g_own_tree);
    g_copy_tree = NULL;
    g_copy_tree_udf = 0;
    g_copy_tree_view = "UDF";
    if (j->resumed || j->read_errors)
        hlog("copy: %.2f GB of cut-off files taken up where they stopped; %u failed read(s) of the mount, %u given by the drive's own read",
             gb(j->resumed), j->read_errors, j->raw_rescues);
    const double secs = (double)(t1 - t0) / 1000.0;
    const uint64_t read_all = j->read_bytes + j->dev_bytes;
    hlog("disc reads: %llu pread(s) of at most %u KiB", (unsigned long long)j->preads, (unsigned)(j->largest_pread >> 10));
    if (rc == COPY_OK) {
        hlog("copy done: %.2f GB read in %.0f s (%.1f MB/s overall)", gb(read_all), secs, mbps(read_all, t1 - t0));
        if (g_speed.q1_ms && g_speed.q4_from_ms && read_all > g_speed.q4_from_read)
            hlog("copy speed: first quarter read %.1f MB/s, last quarter %.1f MB/s (%s)", mbps(g_speed.to_read / 4, g_speed.q1_ms - t0),
                 mbps(read_all - g_speed.q4_from_read, t1 - g_speed.q4_from_ms),
                 j->dev_bytes ? "the disc's sectors in their order: its inner part first, its outer part last"
                              : "the files in the order the mount lists them: mostly the disc's inner part first, its outer part last");
        return 1;
    }
    hlog("copy stopped (%s) after %.0f s, %.2f of %.2f GB; the folder stays and is taken up again next time%s%s",
         rc == COPY_DISC_OUT ? "disc out" : rc == COPY_STOPPED ? (g_copy_cancel ? "the disc is to be played from the drive" : "the helper is stopping") :
         rc == COPY_SHORT ? "short" : "error", secs,
         gb(j->done), gb(j->bytes), j->why[0] ? ": " : "", j->why);
    /* (a short copy is taken up like a cut-off one: "put the disc in again", never "delete its folder") */
    if (rc == COPY_FAILED || rc == COPY_SHORT) fail(s, "copy_failed", j->why);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Decrypting the copy                                                 */
/* ------------------------------------------------------------------ */
static int raw_rd(uint32_t lba, uint32_t count, uint8_t *buf) {
    for (int tries = 0; tries < 3; tries++)
        if (plat_raw_read(lba, count, buf) == 0) return 0;
    hlog("raw read of %u sector(s) at %u failed", count, lba);
    return -1;
}

/* ---- Version 16: a disc without a mount (an external drive's): its own file table ---- */
static const iso_file_t *table_find(const iso_tree_t *t, const char *rel) {
    for (size_t i = 0; t && i < t->nfile; i++)
        if (!strcasecmp(t->file[i].path, rel)) return &t->file[i];
    return NULL;
}

/* Up to `max` bytes of a table file from its start, read from the disc (sector by sector; its entry's sector for data in its entry). 1
 * when anything was read. */
static int table_read(const iso_tree_t *t, const char *rel, uint8_t *buf, size_t max, size_t *got) {
    *got = 0;
    const iso_file_t *f = table_find(t, rel);
    if (!f) return 0;
    const size_t want = (size_t)(f->size < max ? f->size : max);
    uint8_t sec[2048];
    if (!f->next) {
        if (!f->inl_lba || f->inl_off + want > 2048 || raw_rd(f->inl_lba, 1, sec) != 0) return 0;
        memcpy(buf, sec + f->inl_off, want);
        *got = want;
        return want > 0;
    }
    for (uint32_t e = 0; e < f->next && *got < want; e++) {
        const iso_ext_t *x = &t->ext[f->ext0 + e];
        for (uint64_t in = 0; in < x->size && *got < want; in += 2048) {
            const size_t n = (size_t)(want - *got < 2048 ? want - *got : 2048);
            if (x->lba == ISO_LBA_HOLE) memset(sec, 0, sizeof(sec));
            else if (raw_rd(x->lba + (uint32_t)(in / 2048), 1, sec) != 0) return *got > 0;
            const size_t take = (size_t)(x->size - in < n ? x->size - in : n);
            memcpy(buf + *got, sec, take);
            *got += take;
        }
    }
    return *got > 0;
}

/* A small file of the disc: from its mount, or (no mount) from its table. */
static int disc_small_file(const disc_service *s, const char *rel, uint8_t *buf, size_t max, size_t *got) {
    if (s->table_only) return table_read((const iso_tree_t *)s->table, rel, buf, max, got);
    char p[700];
    snprintf(p, sizeof(p), "%s/%s", s->root, rel);
    return read_small_file(p, buf, max, got);
}

/* The game's executable on the disc: 1 encrypted, 0 readable (a SELF or an ELF), -1 not found (disc_executable_encrypted for a mount). */
static int disc_enc(const disc_service *s) {
    if (!s->table_only) return disc_executable_encrypted(s->root);
    uint8_t b[4] = {0};
    size_t n = 0;
    if (!table_read((const iso_tree_t *)s->table, "PS3_GAME/USRDIR/EBOOT.BIN", b, sizeof(b), &n) || n < 4) return -1;
    const int self = b[0] == 'S' && b[1] == 'C' && b[2] == 'E' && b[3] == 0;
    const int elf = b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F';
    return self || elf ? 0 : 1;
}

static void table_drop(disc_service *s) {
    if (s->table) {
        tree_free((iso_tree_t *)s->table);
        free(s->table);
    }
    s->table = NULL;
    s->table_only = 0;
    s->table_udf = 0;
}

/* The file table of the disc in an external drive that the PS5 does not mount: 1 a PS3 game's (PS3_GAME/PARAM.SFO; kept in s->table), 2 a
 * PS2 game's (SYSTEM.CNF at its top), 0 another disc's, -1 it does not read (yet). */
static int table_look(disc_service *s) {
    table_drop(s);
    iso_tree_t *t = (iso_tree_t *)calloc(1, sizeof(iso_tree_t));
    if (!t) return -1;
    udf_info_t ui;
    int udf = 0;
    if (udf_tree_read(t, raw_rd, &ui)) {
        udf = 1;
    } else {
        tree_free(t);
        memset(t, 0, sizeof(*t));
        if (!tree_read(t, raw_rd)) {
            tree_free(t);
            free(t);
            hlog("the disc in %s: its file table does not read (UDF: %s; ISO 9660 neither)", s->drive.name, ui.why);
            return -1;
        }
    }
    const int ps3 = table_find(t, "PS3_GAME/PARAM.SFO") != NULL;
    const int ps2 = !ps3 && table_find(t, "SYSTEM.CNF") != NULL;
    hlog("the disc in %s: its %s table: %zu files%s", s->drive.name, udf ? "UDF" : "ISO 9660", t->nfile,
         ps3 ? ", PS3_GAME/PARAM.SFO among them" : ps2 ? ", a PS2 game's SYSTEM.CNF" : ", no PS3_GAME/PARAM.SFO");
    if (!ps3) {
        tree_free(t);
        free(t);
        return ps2 ? 2 : 0;
    }
    s->table = t;
    s->table_udf = udf;
    s->table_only = 1;
    return 1;
}

typedef struct {
    regions_t reg;
    iso_tree_t tree;
    int udf;             /* the table is the disc's UDF view (the names the PS5's mount shows); 0: its ISO 9660 view */
    aes_dec_t aes;
    dec_ctx_t c;
    int key_ok;          /* version 29: decrypt_check_key's answer (1: EBOOT.BIN opens with the key) */
} disc_layout;

/* The disc's file table: its UDF view (udf_tree.h), which has the names the copy has (the PS5 mounts the disc's UDF view), and every
 * file; its ISO 9660 view only when the UDF view does not read (a level-2 view whose names copy_reconcile then finds in the copy). */
static int read_tree(disc_layout *L) {
    udf_info_t ui;
    if (udf_tree_read(&L->tree, raw_rd, &ui)) {
        L->udf = 1;
        hlog("the disc's UDF view: %u folders%s%s%s", ui.dirs, ui.metadata ? ", a metadata partition" : "", ui.reserve ? ", the reserve volume descriptors" : "",
             ui.embedded ? ", files with their data in their entry" : "");
        if (ui.mirror) hlog("its metadata file did not read (%s): its mirror file did", ui.why);
        return 1;
    }
    hlog("the disc's UDF view does not read (%s): its ISO 9660 view is used", ui.why);
    L->udf = 0;
    return tree_read(&L->tree, raw_rd);
}

/* The disc's layout and the key, checked against the disc. 1 when the key opens it. */
static int read_layout(disc_service *s, const char *key_path, disc_layout *L) {
    memset(L, 0, sizeof(*L));
    uint8_t key[16];
    if (!read_disc_key(key_path, key)) {
        char look[160];
        disc_key_look(key_path, look, sizeof(look)); /* (version 32: 81 consoles had such a file with 1.0, and no log said what it was) */
        hlog("the key file is not a key: %s", look);
        fail(s, "key_unreadable", key_path);
        return 0;
    }
    uint8_t sec0[2048];
    if (raw_rd(0, 1, sec0) != 0 || !regions_parse(sec0, &L->reg)) {
        fail(s, "read_failed", "the disc's first sector is not a PS3 disc's region table");
        return 0;
    }
    if (!read_tree(L)) {
        fail(s, "read_failed", "the disc's file list");
        return 0;
    }
    hlog("disc layout: %u regions, %zu files (%s)", L->reg.n, L->tree.nfile, L->udf ? "UDF" : "ISO 9660");
    for (uint32_t i = 0; i < L->reg.n && i < 12; i++) hlog("  region %u: sectors %u..%u %s", i, L->reg.first[i], L->reg.last[i], (i & 1) ? "encrypted" : "plain");
    aes_dec_init(&L->aes, key);
    L->c.aes = &L->aes;
    L->c.reg = &L->reg;
    L->c.rd = raw_rd;
    L->c.progress = unlock_progress;
    L->c.aborted = stopping;
    L->c.ctx = s;
    const int key_ok = decrypt_check_key(&L->c, &L->tree);
    if (key_ok == 0) {
        hlog("the key does not open this disc: EBOOT.BIN does not come out as a SELF");
        tree_free(&L->tree);
        fail(s, "key_wrong", key_path);
        return 0;
    }
    hlog("key check: %s", key_ok > 0 ? "EBOOT.BIN opens" : "could not be tried");
    L->key_ok = key_ok;
    return 1;
}

/* The entry of `dir` that is `name` without regard to case, in `out`. 1 when there is one. */
static int name_in_dir(const char *dir, const char *name, char *out, size_t max) {
    DIR *d = opendir(dir);
    int found = 0;
    if (d) {
        struct dirent *de;
        while (!found && (de = readdir(d)) != NULL)
            if (strcasecmp(de->d_name, name) == 0) { snprintf(out, max, "%s", de->d_name); found = 1; }
        closedir(d);
    }
    return found;
}

static int has_upper(const char *s) {
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z') return 1;
    return 0;
}

/* PS5SX3 TB23 (AI-assisted): the folder of a multi-game disc's other game (Fighting Edition, BLES02129: PS3_GM01, PS3_GM02 beside PS3_GAME):
 * "PS3_GM" and two digits, as RPCS3 and the shelf look for it (in capitals). */
static int extra_game_dir(const char *name, size_t len) {
    return len == 8 && !strncasecmp(name, "PS3_GM", 6) && name[6] >= '0' && name[6] <= '9' && name[7] >= '0' && name[7] <= '9';
}

/* The names a PS3 game is started by (RPCS3 looks for them so: PS3_DISC.SFB beside PS3_GAME, PS3_GAME/PARAM.SFO, its USRDIR/EBOOT.BIN).
 * PS5SX3 TB23: and each other game's of a multi-game disc (PS3_GM01/PARAM.SFO, PS3_GM01/USRDIR/EBOOT.BIN). */
static int boot_path(const char *rel) {
    if (!strcasecmp(rel, "PS3_DISC.SFB") || !strcasecmp(rel, "PS3_GAME/PARAM.SFO") || !strcasecmp(rel, "PS3_GAME/USRDIR/EBOOT.BIN")) return 1;
    const char *slash = strchr(rel, '/');
    return slash && extra_game_dir(rel, (size_t)(slash - rel)) && (!strcasecmp(slash + 1, "PARAM.SFO") || !strcasecmp(slash + 1, "USRDIR/EBOOT.BIN"));
}

/* The copy's names as the disc has them: RPCS3 looks for the disc's own names (PS3_GAME/USRDIR/EBOOT.BIN, and the game for its files) on a
 * file system that minds case.
 *   - With the UDF table the copy has them already (the PS5's mount shows the disc's UDF view): a part of a path is renamed only where
 *     the copy has it in another case (normally nothing).
 *   - The ISO 9660 table's names are not always the disc's (level 2 has upper case only: data/PS3/movie is DATA/PS3/MOVIE there), so a
 *     copy of the PS5's UDF mount (its PS3_GAME folder in upper case) keeps its names, and only the names the game is started by are
 *     given the disc's case. A copy whose PS3_GAME folder is in lower case is of a mount that showed the ISO 9660 view so (cd9660 does):
 *     its names that are all in lower case get the ISO 9660 spelling, as the first TB10 helper did. A name with a capital letter in it is
 *     never given the ISO 9660 spelling.
 * The number renamed. */
static unsigned fix_case(const char *folder, const iso_tree_t *t, int udf) {
    char top[300] = "";
    const int lower_mount = !udf && name_in_dir(folder, "PS3_GAME", top, sizeof(top)) && !has_upper(top);
    unsigned renamed = 0;
    for (size_t i = 0; i < t->nfile; i++) {
        const int boot = boot_path(t->file[i].path);
        if (!udf && !boot && !lower_mount) continue;
        char cur[1400];
        snprintf(cur, sizeof(cur), "%s", folder);
        const char *p = t->file[i].path;
        while (*p) {
            const char *e = strchr(p, '/');
            const size_t len = e ? (size_t)(e - p) : strlen(p);
            char part[300], want[1400];
            if (len == 0 || len >= sizeof(part)) break;
            memcpy(part, p, len);
            part[len] = 0;
            snprintf(want, sizeof(want), "%s/%s", cur, part);
            if (!path_exists(want)) {
                char actual[300] = {0};
                if (!name_in_dir(cur, part, actual, sizeof(actual))) break; /* not in the copy (PS3_UPDATE) */
                if (!udf && !boot && has_upper(actual)) break;            /* the disc's own name (the mount's) */
                char from[1400];
                snprintf(from, sizeof(from), "%s/%s", cur, actual);
                if (rename(from, want) != 0) { hlog("rename(%s -> %s): errno %d", from, want, errno); break; }
                ++renamed;
                hlog("  renamed %s to the disc's name %s", from, part); /* (each one: version 12, TB15) */
            }
            snprintf(cur, sizeof(cur), "%s", want);
            p += len;
            if (*p == '/') p++;
        }
    }
    return renamed;
}

/* ---- The copy's files and the table's ---- */
typedef struct {
    char **v;
    size_t n, cap;
} path_set;

static int path_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static void path_set_add(path_set *ps, const char *rel) {
    if (ps->n == ps->cap) {
        const size_t cap = ps->cap ? ps->cap * 2 : 256;
        char **v = (char **)realloc(ps->v, cap * sizeof(*v));
        if (!v) return;
        ps->v = v;
        ps->cap = cap;
    }
    char *d = strdup(rel);
    if (d) ps->v[ps->n++] = d;
}

static void path_set_free(path_set *ps) {
    for (size_t i = 0; i < ps->n; i++) free(ps->v[i]);
    free(ps->v);
    memset(ps, 0, sizeof(*ps));
}

/* Each table file in the copy. One that copy_path does not find under the table's name and copy_reconcile finds under another spelling
 * takes that spelling in the table, so it is decrypted (and found the same way by a run taken up later). `listed` gets the copy's path of
 * each one found, relative to `folder`. The number found under another spelling. */
static unsigned match_copy_names(const char *folder, iso_tree_t *t, int udf, path_set *listed) {
    unsigned n = 0;
    const size_t fl = strlen(folder);
    for (size_t i = 0; i < t->nfile; i++) {
        iso_file_t *f = &t->file[i];
        if (strncasecmp(f->path, "PS3_UPDATE/", 11) == 0) continue; /* not copied */
        char path[1400], rel[1100], a[1400], b[1400];
        if (copy_path(folder, f->path, path, sizeof(path))) {
            if (strlen(path) > fl) path_set_add(listed, path + fl + 1);
            continue;
        }
        if (!copy_reconcile(folder, f->path, f->size, udf ? NAME_UDF : NAME_ISO9660, rel, sizeof(rel))) continue;
        char *dup = strdup(rel);
        if (!dup) continue;
        if (++n <= 20) hlog("  %s is in the copy as %s", name_show(f->path, a, sizeof(a)), name_show(rel, b, sizeof(b)));
        free(f->path);
        f->path = dup;
        path_set_add(listed, rel);
    }
    qsort(listed->v, listed->n, sizeof(char *), path_cmp);
    return n;
}

/* The copy's files that the table does not list (the helper's own marks and .dec pieces aside): each one logged (the first 20). */
static void unlisted_walk(const char *folder, const char *rel, const path_set *listed, int depth, unsigned *n) {
    char dir[1400];
    snprintf(dir, sizeof(dir), "%s%s%s", folder, rel[0] ? "/" : "", rel);
    DIR *d = depth < 64 ? opendir(dir) : NULL;
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *nm = de->d_name;
        const size_t L = strlen(nm);
        if (!strcmp(nm, ".") || !strcmp(nm, "..") || (!rel[0] && !strncmp(nm, ".rps5s3-", 8)) || (L > 4 && !strcmp(nm + L - 4, ".dec"))) continue;
        char sub[1100], full[1400];
        snprintf(sub, sizeof(sub), "%s%s%s", rel, rel[0] ? "/" : "", nm);
        snprintf(full, sizeof(full), "%s/%s", dir, nm);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            unlisted_walk(folder, sub, listed, depth + 1, n);
        } else if (S_ISREG(st.st_mode)) {
            const char *key = sub;
            if (listed->n && bsearch(&key, listed->v, listed->n, sizeof(char *), path_cmp)) continue;
            char shown[1400];
            if (++*n <= 20) hlog("  %s: in the copy (%lld bytes), not in the disc's table", name_show(sub, shown, sizeof(shown)), (long long)st.st_size);
        }
    }
    closedir(d);
}

/* Decrypts the copy in `folder` (taking up a run that was cut off), gives its names the disc's case and marks it. 1 when the folder holds
 * the decrypted game. */
static int decrypt_folder(disc_service *s, disc_layout *L, const char *folder) {
    char donefile[700], marker[700];
    snprintf(donefile, sizeof(donefile), "%s/" MARK_DONE_LIST, folder);
    snprintf(marker, sizeof(marker), "%s/" MARK_DECRYPTED, folder);
    L->c.dir = folder;
    path_set listed = {0};
    const unsigned respelt = match_copy_names(folder, &L->tree, L->udf, &listed);
    if (respelt) hlog("files of the disc's table found in the copy under another spelling: %u", respelt);
    unsigned unlisted = 0;
    unlisted_walk(folder, "", &listed, 0, &unlisted);
    path_set_free(&listed);
    if (unlisted) hlog("files in the copy that the disc's %s table does not list: %u%s", L->udf ? "UDF" : "ISO 9660", unlisted,
                       L->udf ? "" : " (they are not decrypted)");
    dec_plan_t plan;
    if (!decrypt_plan(&L->c, &L->tree, donefile, &plan)) { fail(s, "copy_failed", "out of memory"); return 0; }
    hlog("to decrypt: %u files, %.2f GB (largest %.2f GB); %u decrypted before (%u finished now); %u missing from the copy", plan.nfiles,
         gb(plan.total), gb(plan.maxfile), plan.done_before, plan.finished, plan.bad);
    int ok = 0;
    if (plan.bad) {
        hlog("the copy is incomplete: %u file(s) of the disc not in it, %u of another size; %u file(s) in it not in the disc's table",
             plan.missing, plan.wrong_size, unlisted);
        const char *name = strrchr(folder, '/');
        fail(s, "incomplete", name ? name + 1 : folder);
    } else if (plan.nfiles == 0) {
        ok = 1;
    } else {
        const uint64_t avail = plat_free_bytes(s->games_dir);
        if (avail != UINT64_MAX && avail < plan.maxfile + kMargin) {
            s->st.needed = plan.maxfile + kMargin;
            s->st.free_bytes = avail;
            fail(s, "no_space", "");
        } else {
            s->quarter = 0;
            s->st.done = 0;
            s->st.total = plan.total;
            s->st.percent = 0;
            set_state(s, DS_DECRYPTING);
            memset(&g_unlock_speed, 0, sizeof(g_unlock_speed)); /* version 29 */
            g_unlock_speed.mark_ms = plat_now_ms();
            if (!plat_app_running()) hnotify("PS5SX3: unlocking the copy of %s with its disc key (%.1f GB)", s->st.title, gb(plan.total));
            const uint64_t t0 = plat_now_ms();
            const int rc = decrypt_run(&L->c, &L->tree, &plan, donefile);
            const double secs = (double)(plat_now_ms() - t0) / 1000.0;
            if (rc == 0) {
                hlog("decrypted %.2f GB in %.0f s (%.1f MB/s)", gb(plan.total), secs, secs > 0 ? (double)plan.total / 1e6 / secs : 0.0);
                ok = 1;
            } else if (rc == -2) {
                hlog("decrypting stopped: %s (taken up again next time)", g_copy_cancel ? "the disc is to be played from the drive" : "the helper is stopping");
            } else if (rc == -3) {
                fail(s, "read_failed", "a sector of the disc");
            } else {
                fail(s, "copy_failed", "decrypting a file of the copy");
            }
        }
    }
    plan_free(&plan);
    if (ok) {
        const unsigned renamed = fix_case(folder, &L->tree, L->udf);
        hlog("names given the disc's case: %u", renamed);
        FILE *m = fopen(marker, "w");
        if (m) { fprintf(m, "decrypted by the PS5SX3 Helper\n%s", L->udf ? MARK_UDF_NAMES "\n" : ""); fclose(m); }
    }
    return ok;
}

/* A copy marked decrypted whose names were never checked against the disc's UDF view (helper version 1, or the ISO 9660 view only): the
 * first TB10 helper gave every name that the PS5's mount showed in lower case the ISO 9660 spelling (data_ps3.psarc -> DATA_PS3.PSARC,
 * Game_PS3.ini stayed GAME_PS3.INI), and the game, asking for its own names on a file system that minds case, finds none of its files
 * (PS5SX3 TB10-TB11: Killzone 3 BCUS98234/BCES01007 copies on three consoles: every /dev_bdvd open ENOENT, then the game's own fatal
 * error 6 frames in, or a hang). With the disc in the drive, the UDF view's names are given back (fix_case renames where the case alone
 * differs), and the mark says so; a disc whose UDF view does not read is left as it is. */
static void check_copy_names(const char *folder) {
    char marker[760];
    snprintf(marker, sizeof(marker), "%s/" MARK_DECRYPTED, folder);
    char *mark = slurp(marker);
    const int checked = mark && strstr(mark, MARK_UDF_NAMES) != NULL;
    free(mark);
    if (checked) return;
    disc_layout L;
    memset(&L, 0, sizeof(L));
    if (!read_tree(&L)) return;
    if (!L.udf) {
        hlog("the copy's names are not checked: the disc has no UDF view that reads");
        tree_free(&L.tree);
        return;
    }
    const unsigned renamed = fix_case(folder, &L.tree, 1);
    tree_free(&L.tree);
    hlog("the copy's names checked against the disc's UDF view: %u given the disc's case%s", renamed,
         renamed ? " (a copy of the first TB10 helper, whose names the game did not find)" : "");
    FILE *m = fopen(marker, "w");
    if (m) { fputs("decrypted by the PS5SX3 Helper\n" MARK_UDF_NAMES "\n", m); fclose(m); }
}

/* Version 12 (TB15): the copies (not decrypted ones: their MARK_DECRYPTED says so) whose names were checked against the disc's UDF view,
 * one folder a line in logs/disc-names.txt (a list of the helper's own, so that nothing is added to the game's folder). */
static void names_list(char *out, size_t max) { snprintf(out, max, "%s/disc-names.txt", g_paths.logs); }

static int names_checked(const char *folder) {
    char path[700];
    names_list(path, sizeof(path));
    char *text = slurp(path);
    int found = 0;
    for (char *line = text; line && *line && !found;) {
        char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        found = len == strlen(folder) && !strncmp(line, folder, len);
        line = end ? end + 1 : line + len;
    }
    free(text);
    return found;
}

static void names_mark(const char *folder) {
    char path[700];
    names_list(path, sizeof(path));
    FILE *f = fopen(path, "a");
    if (!f) { hlog("cannot write %s (errno %d)", path, errno); return; }
    fprintf(f, "%s\n", folder);
    fclose(f);
}

/* The copy in `folder` given the disc's UDF names (fix_case: only renames, where the case alone differs; nothing is deleted). `udf`: the
 * disc's UDF table when the copy read it already, else it is read from the disc now. 1 when the names were checked; 0 when the disc's UDF
 * view does not read (the copy keeps its names). */
static int give_udf_names(const char *folder, const iso_tree_t *udf) {
    iso_tree_t own;
    memset(&own, 0, sizeof(own));
    if (!udf) {
        udf_info_t ui;
        memset(&ui, 0, sizeof(ui));
        if (!udf_tree_read(&own, raw_rd, &ui)) {
            tree_free(&own);
            hlog("the copy's names are not checked against the disc's UDF view: it does not read (%s)", ui.why);
            return 0;
        }
        udf = &own;
    }
    const unsigned renamed = fix_case(folder, udf, 1);
    hlog("the copy's names checked against the disc's UDF view: %u renamed to the disc's case", renamed);
    if (udf == &own) tree_free(&own);
    return 1;
}

/* ------------------------------------------------------------------ */
/* A PS3 disc                                                          */
/* ------------------------------------------------------------------ */
typedef struct {
    char final_dir[700], partial[700], legacy_partial[700];
    char iso[700], key[6][700]; /* (version 11: its three names in the disc's folder, then in <root>/games) */
} game_paths;

static const char *find_key(const game_paths *g) {
    for (int i = 0; i < 6; i++)
        if (g->key[i][0] && path_exists(g->key[i])) return g->key[i];
    return NULL;
}

/* The disc key's three names in `dir` (into k[0..2]) and, when `dir` is not <root>/games, there too (k[3..5]; else empty). */
static void key_names(const disc_service *s, const char *dir, char k[6][700]) {
    const char *dirs[2] = {dir, strcmp(dir, g_paths.games) ? g_paths.games : NULL};
    for (int d = 0; d < 2; d++) {
        if (!dirs[d]) { k[3][0] = k[4][0] = k[5][0] = 0; continue; }
        snprintf(k[d * 3 + 0], 700, "%s/%s", dirs[d], s->st.key_name);
        snprintf(k[d * 3 + 1], 700, "%s/%s.key", dirs[d], s->st.folder);
        snprintf(k[d * 3 + 2], 700, "%s/%s", dirs[d], s->st.key_alt);
    }
}

/* ---- Version 32: the disc's key under any name (AI-assisted) ----
 * Key files are named after the game and its region where they come from ("Gran Turismo 5 (Europe) (En,Fr,...).dkey"), and people put all the
 * keys they have in at once. A disc's key was only taken under its three names in the games folder, though: 83 consoles with PS5SX3 1.0 said
 * "this disc needs its disc key" with more than 300 files in that folder. So every key file is tried, as the shelf does for a disc image
 * (Loader/ISO_keys.h). The disc itself says which is its own: its EBOOT.BIN must come out as an executable (and read_layout checks the key once
 * more on the disc's sectors). */
enum { KEYS_AGAIN_MS = 10000, KEYS_LATER_MS = 60000, KEYS_EAGER_MS = 15 * 60000 }; /* looked through again this often; after 15 minutes: this */

static int is_key_file(const char *name) {
    static const char *const ext[] = {".dkey", ".key", ".dkey.txt", ".key.txt"}; /* (.txt: Windows hides it) */
    const size_t len = strlen(name);
    if (name[0] == '.') return 0; /* (a Mac's "._" files) */
    for (size_t i = 0; i < sizeof(ext) / sizeof(ext[0]); i++) {
        const size_t e = strlen(ext[i]);
        if (len > e && !strcasecmp(name + len - e, ext[i])) return 1;
    }
    return 0;
}

/* A folder of keys: "keys", "Dkey", "Disc Keys (TXT)". */
static int named_after_keys(const char *name) {
    for (; *name; name++)
        if (!strncasecmp(name, "key", 3)) return 1;
    return 0;
}

/* The key in `path` opens the disc: what EBOOT.BIN starts with comes out as an executable. (The sector's number is in the last 4 bytes of the
 * IV alone, so the first 12 come out right without it.) */
static int key_fits(const disc_service *s, const char *path) {
    static const uint8_t iv[16];
    uint8_t key[16], out[16];
    aes_dec_t aes;
    if (!s->exe_head_read || !read_disc_key(path, key)) return 0;
    aes_dec_init(&aes, key);
    aes_cbc_dec(&aes, iv, s->exe_head, out, sizeof(out));
    return iso_plain_executable(out, sizeof(out));
}

static uint64_t mark_add(uint64_t h, const void *data, size_t n) {
    for (const unsigned char *p = data; n--; p++) h = (h ^ *p) * 1099511628211ull;
    return h;
}

/* A file as it is now, by its name, size and time (0: not there). */
static uint64_t file_mark(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    const int64_t v[2] = {(int64_t)st.st_size, (int64_t)st.st_mtime};
    return mark_add(mark_add(1469598103934665603ull, path, strlen(path)), v, sizeof(v)) | 1;
}

/* The files under the disc's own names as they are now, by what they hold too (0: none there). */
static uint64_t named_mark(const disc_service *s) {
    char k[6][700];
    uint64_t sum = 0;
    key_names(s, s->games_dir[0] ? s->games_dir : g_paths.games, k);
    for (int i = 0; i < 6; i++) {
        uint8_t b[64];
        size_t n = 0;
        const uint64_t mark = k[i][0] ? file_mark(k[i]) : 0;
        if (mark) sum += mark_add(mark, b, read_small_file(k[i], b, sizeof(b), &n) ? n : 0) | 1;
    }
    return sum;
}

/* The key files of `dir`, and (`top`) of its folders named after keys: counted, and with `trying` tried until one fits (s->key_found). */
typedef struct { uint64_t sum; unsigned files; } key_list;

static int keys_in(disc_service *s, const char *dir, int top, int trying, key_list *l) {
    DIR *d = opendir(dir);
    const struct dirent *e;
    int found = 0;
    if (!d) return 0;
    while (!found && !g_helper_stop && (e = readdir(d)) != NULL) {
        char p[1200];
        const int key = is_key_file(e->d_name);
        if (e->d_name[0] == '.' || (!key && !(top && named_after_keys(e->d_name)))) continue;
        if ((size_t)snprintf(p, sizeof(p), "%s/%s", dir, e->d_name) >= sizeof(p)) continue;
        if (path_is_dir(p)) {
            if (top) found = keys_in(s, p, 0, trying, l);
        } else if (key) {
            l->files++;
            if (!trying) {
                l->sum += file_mark(p);
            } else if (key_fits(s, p)) {
                snprintf(s->key_found, sizeof(s->key_found), "%s", p);
                found = 1;
            }
        }
    }
    closedir(d);
    return found;
}

/* All the folders a key may be in: the games folder first, then the title's game folders, RPCS3's folder for keys, and the drives' tops. */
static int keys_walk(disc_service *s, int trying, key_list *l) {
    static char dir[HELPER_MAX_GAME_FOLDERS + 24][600]; /* (the disc service's thread alone looks here) */
    const char *mnt = g_helper_mnt_dir ? g_helper_mnt_dir : "/mnt";
    int n = 0, found = 0;
    snprintf(dir[n++], 600, "%s", s->games_dir[0] ? s->games_dir : g_paths.games);
    snprintf(dir[n++], 600, "%s", g_paths.games);
    n += helper_game_folders(g_paths.folders_file, g_paths.root, dir + n, HELPER_MAX_GAME_FOLDERS);
    snprintf(dir[n++], 600, "%s/data/redump", g_paths.root);
    for (int i = 0; i < 8; i++) snprintf(dir[n++], 600, "%s/usb%d", mnt, i);
    for (int i = 0; i < 10; i++) snprintf(dir[n++], 600, "%s/ext%d", mnt, i);
    memset(l, 0, sizeof(*l));
    for (int i = 0; i < n && !found; i++) {
        int seen = 0;
        for (int k = 0; k < i && !seen; k++) seen = !strcmp(dir[k], dir[i]);
        if (!seen) found = keys_in(s, dir[i], 1, trying, l);
    }
    return found;
}

/* The disc's key under another name, or NULL. The files are read only when one is new or has changed since they were tried on this disc; how soon
 * they are looked for again follows from how long the look took (a slow drive with thousands of files). */
static const char *any_key(disc_service *s) {
    if (!s->exe_head_read) return NULL;
    if (s->key_found[0] && key_fits(s, s->key_found)) return s->key_found;
    s->key_found[0] = 0;
    key_list l;
    const uint64_t t0 = plat_now_ms();
    keys_walk(s, 0, &l);
    const uint64_t now = plat_now_ms();
    uint64_t wait = (now - t0) * 50;
    const uint64_t least = now - s->keys_since_ms < KEYS_EAGER_MS ? KEYS_AGAIN_MS : KEYS_LATER_MS;
    if (wait < least) wait = least;
    s->keys_at_ms = now + wait;
    if (!l.files || l.sum == s->keys_sum) return NULL;
    s->keys_sum = l.sum;
    const int found = keys_walk(s, 1, &l);
    hlog("the disc's key under another name: %u key file(s) tried in %.1f s, %s%s", l.files, (double)(plat_now_ms() - now) / 1000.0,
         found ? "this one opens the disc: " : "none of them opens the disc", found ? s->key_found : "");
    return found ? s->key_found : NULL;
}

/* Version 11: the game is in `dir` already: its copy (done, or one that stopped), or its disc image. */
static int game_in(const char *dir, const char *folder) {
    char p[900];
    const char *const forms[] = {"%s/%s", "%s/.%s.partial", "%s/%s.partial", "%s/%s.iso"};
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        snprintf(p, sizeof(p), forms[i], dir, folder);
        if (path_exists(p)) return 1;
    }
    return 0;
}

/* Version 11: the disc's folder (s->games_dir): where its copy is already (done or in progress: a copy keeps its folder), else the title's
 * disc copy folder, else <root>/games. -1 when the disc copy folder cannot be used: fail() has said why. */
static int choose_games_dir_how(disc_service *s, int quiet) {
    char chosen[600] = "", recorded[600] = "";
    if (helper_copy_folder(g_paths.copy_folder_file, chosen, sizeof(chosen)) &&
        !helper_copy_dir_allowed(chosen, g_paths.root, g_helper_data_dir, g_helper_mnt_dir)) {
        hlog("the disc copy folder %s is not one the helper writes to: %s is used", chosen, g_paths.games);
        chosen[0] = 0;
    }
    if (helper_copy_record_get(g_paths.copies_file, s->st.id, recorded, sizeof(recorded)) &&
        (!helper_copy_dir_allowed(recorded, g_paths.root, g_helper_data_dir, g_helper_mnt_dir) || !game_in(recorded, s->st.folder))) {
        hlog("the copy of %s that %s named is not there any more", s->st.id, g_paths.copies_file);
        helper_copy_record_set(g_paths.copies_file, s->st.id, NULL);
        recorded[0] = 0;
    }
    const char *const where[] = {recorded, chosen, g_paths.games};
    for (size_t i = 0; i < sizeof(where) / sizeof(where[0]); i++) {
        if (where[i][0] && game_in(where[i], s->st.folder)) {
            snprintf(s->games_dir, sizeof(s->games_dir), "%s", where[i]);
            if (i == 0 || where[i] != g_paths.games) hlog("the disc's folder: %s (%s)", s->games_dir, i == 0 ? "its copy is there, done or in progress" : "its copy is there");
            return 0;
        }
    }
    if (chosen[0]) {
        char type[64] = "";
        snprintf(s->st.games_dir, sizeof(s->st.games_dir), "%s/", chosen);
        if (!path_is_dir(chosen)) {
            if (!quiet) fail(s, "folder_missing", chosen);
            return -1;
        }
        if (plat_fs_type(chosen, type, sizeof(type)) && (strstr(type, "msdos") || !strcasecmp(type, "vfat") || !strcasecmp(type, "fat32"))) {
            hlog("the disc copy folder %s is on a %s drive: no file of 4 GB or more fits", chosen, type);
            if (!quiet) fail(s, "folder_fat32", chosen);
            return -1;
        }
        snprintf(s->games_dir, sizeof(s->games_dir), "%s", chosen);
        hlog("the disc's folder: %s (the disc copy folder; file system %s)", chosen, type[0] ? type : "not known");
        return 0;
    }
    snprintf(s->games_dir, sizeof(s->games_dir), "%s", g_paths.games);
    mkdir(g_paths.games, 0777);
    return 0;
}

/* (version 12, a disc played from the drive: -1 without a word when the disc copy folder cannot be used) */
static int choose_games_dir(disc_service *s) { return choose_games_dir_how(s, 0); }
static int choose_games_dir_quiet(disc_service *s) { return choose_games_dir_how(s, 1); }

/* Whether the copy in `folder` has its EBOOT.BIN in the done list (decrypted by us). */
static int done_list_has_eboot(const char *folder) {
    char donefile[700];
    snprintf(donefile, sizeof(donefile), "%s/" MARK_DONE_LIST, folder);
    char *done = slurp(donefile);
    const int has = done && strstr(done, "\nPS3_GAME/USRDIR/EBOOT.BIN\n") != NULL;
    free(done);
    return has;
}

/* ---- Version 12: the disc played from the drive (disc_play.h) ---- */
typedef struct {
    regions_t reg;
    aes_dec_t aes;
} play_layout;
_Static_assert(sizeof(play_layout) <= DP_LAYOUT_MAX, "the layout fits dp_disc");

static void play_decrypt(const void *layout, uint32_t lba, uint32_t count, uint8_t *buf) {
    const play_layout *L = (const play_layout *)layout;
    for (uint32_t i = 0; i < count; i++)
        if (sector_encrypted(&L->reg, lba + i)) iso_dec_sector(&L->aes, lba + i, buf + (size_t)i * 2048, buf + (size_t)i * 2048);
}

/* The disc's size in sectors: the end of its last region (sector 0), or its ISO 9660 volume's size (sector 16), the larger. 0 when neither
 * reads. */
static uint64_t disc_sectors(const regions_t *reg, int have_reg) {
    uint64_t n = have_reg && reg->n ? (uint64_t)reg->last[reg->n - 1] + 1 : 0;
    uint8_t pvd[2048];
    if (raw_rd(16, 1, pvd) == 0 && pvd[0] == 1 && !memcmp(pvd + 1, "CD001", 5)) {
        const uint64_t v = le32p(pvd + 80);
        if (v > n) n = v;
    }
    return n;
}

/* ---- the disc's file table for the title (disc_play.h, DP_TREE) ---- */
typedef struct { char *p; size_t n, cap; int failed; } tbuf;

static void tb_add(tbuf *b, const void *data, size_t n) {
    if (b->failed) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 65536;
        while (cap < b->n + n + 1) cap *= 2;
        char *p = cap <= (64u << 20) ? (char *)realloc(b->p, cap) : NULL;
        if (!p) { b->failed = 1; return; }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, data, n);
    b->n += n;
}

static void tb_printf(tbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tb_printf(tbuf *b, const char *fmt, ...) {
    char line[1400];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= (int)sizeof(line)) { b->failed = 1; return; }
    tb_add(b, line, (size_t)n);
}

/* The UDF table `t` as DP_TREE's text; a file whose data is in its entry is read from the disc's mount `root`. NULL (why in `why`) when a
 * file cannot be given so: the title then reads the disc's own ISO 9660 view. */
static char *tree_text(const iso_tree_t *t, const char *root, size_t *len, char *why, size_t why_max) {
    tbuf b = {0};
    tb_add(&b, DP_TREE_MAGIC, strlen(DP_TREE_MAGIC));
    unsigned inline_files = 0;
    for (size_t i = 0; i < t->nfile && !b.failed; i++) {
        const iso_file_t *f = &t->file[i];
        if (strchr(f->path, '\n') || strchr(f->path, '\r')) { snprintf(why, why_max, "a name with a line break"); b.failed = 1; break; }
        size_t inl = 0;
        uint8_t *data = NULL;
        if (f->next == 0 && f->size > 0) {
            /* (its data is in its UDF entry: the PS5's mount shows it) */
            char path[1400];
            snprintf(path, sizeof(path), "%s/%s", root, f->path);
            data = f->size <= (1u << 20) ? (uint8_t *)malloc((size_t)f->size) : NULL;
            size_t got = 0;
            if (data && !root[0]) { /* version 16: no mount: from its entry's sector */
                uint8_t sec[2048];
                if (f->inl_lba && f->inl_off + f->size <= 2048 && raw_rd(f->inl_lba, 1, sec) == 0) {
                    memcpy(data, sec + f->inl_off, (size_t)f->size);
                    got = (size_t)f->size;
                }
            }
            if (!data || (!got && (!root[0] || !read_small_file(path, data, (size_t)f->size, &got))) || got != f->size) {
                snprintf(why, why_max, "%s (its data in its entry) does not read from the mount", f->path);
                free(data);
                b.failed = 1;
                break;
            }
            inl = got;
            inline_files++;
        }
        tb_printf(&b, "F %llu %u %zu %s\n", (unsigned long long)f->size, f->next, inl, f->path);
        for (uint32_t e = 0; e < f->next; e++) tb_printf(&b, "%u %llu\n", t->ext[f->ext0 + e].lba, (unsigned long long)t->ext[f->ext0 + e].size);
        if (inl) { tb_add(&b, data, inl); tb_add(&b, "\n", 1); }
        free(data);
    }
    /* version 16: the folders with nothing in them (no file's path names them) */
    for (size_t i = 0; i < t->nedir && !b.failed; i++) {
        if (strchr(t->edir[i], '\n') || strchr(t->edir[i], '\r')) { snprintf(why, why_max, "a name with a line break"); b.failed = 1; break; }
        tb_printf(&b, "D %s\n", t->edir[i]);
    }
    tb_add(&b, "END\n", 4);
    if (b.failed) {
        if (!why[0]) snprintf(why, why_max, "too big, or out of memory");
        free(b.p);
        return NULL;
    }
    *len = b.n;
    hlog("play from the drive: the disc's UDF table for the title: %zu files, %u with their data in their entry, %zu empty folder(s), %.1f KB", t->nfile,
         inline_files, t->nedir, (double)b.n / 1000.0);
    return b.p;
}

/* The person chose to play this disc from the drive: nothing is copied; the disc read service serves its sectors (decrypted with `key_path`
 * when `enc`), and it is ready as "@disc". */
static void play_from_disc(disc_service *s, const char *key_path, int enc, int fresh) {
    s->other_checked_ms = 0; /* (looked at now) */
    if (other_helper(s, plat_now_ms())) {
        hlog("play from the drive: not while PS5SX2's disc helper runs (the drive is its then)");
        fail(s, "disc_busy", "PS5SX2's disc helper runs");
        return;
    }
    ds_disc_start(&s->speed, drive_of(s), s->disc_prof); /* version 17: the drive's speed and reads, before the game reads it */
    dp_disc *d = (dp_disc *)aligned_alloc(16, (sizeof(dp_disc) + 15) & ~(size_t)15);
    if (!d) { fail(s, "read_failed", "out of memory"); return; }
    memset(d, 0, sizeof(*d));
    uint8_t sec0[2048];
    regions_t reg;
    memset(&reg, 0, sizeof(reg));
    const int have_reg = raw_rd(0, 1, sec0) == 0 && regions_parse(sec0, &reg);
    if (enc > 0) {
        disc_layout *L = (disc_layout *)malloc(sizeof(disc_layout));
        if (!L) { free(d); fail(s, "read_failed", "out of memory"); return; }
        if (!read_layout(s, key_path, L)) { free(L); free(d); return; } /* (the key checked against the disc; fail() said why) */
        if (L->udf) {
            char why[300] = "";
            d->tree = tree_text(&L->tree, s->root, &d->tree_len, why, sizeof(why));
            if (!d->tree) hlog("play from the drive: no file table for the title (%s): it reads the disc's ISO 9660 view", why);
        } else {
            hlog("play from the drive: the disc's UDF view does not read: the title reads its ISO 9660 view (names may differ from the PS5's)");
        }
        tree_free(&L->tree);
        play_layout *P = (play_layout *)d->layout;
        P->reg = L->reg;
        P->aes = L->aes;
        reg = L->reg;
        free(L);
        d->encrypted = 1;
        d->decrypt = play_decrypt;
    }
    if (enc <= 0) {
        iso_tree_t t;
        udf_info_t ui;
        if (udf_tree_read(&t, raw_rd, &ui)) {
            char why[300] = "";
            d->tree = tree_text(&t, s->root, &d->tree_len, why, sizeof(why));
            if (!d->tree) hlog("play from the drive: no file table for the title (%s): it reads the disc's ISO 9660 view", why);
            tree_free(&t);
        } else {
            hlog("play from the drive: the disc's UDF view does not read (%s): the title reads its ISO 9660 view (names may differ from the PS5's)", ui.why);
        }
    }
    d->sectors = disc_sectors(&reg, have_reg || enc > 0);
    if (d->sectors < 32) {
        free(d->tree);
        free(d);
        fail(s, "read_failed", "the disc's size (its first sectors do not read)");
        return;
    }
    snprintf(d->id, sizeof(d->id), "%s", s->st.id);
    snprintf(d->title, sizeof(d->title), "%s", s->st.title);
    snprintf(d->root, sizeof(d->root), "%s", s->root);
    d->drive = s->drive; /* version 16: the drive it is in */
    hlog("play from the drive: %s, %llu sectors (%.2f GB), %s (%s%s%s)", s->st.id, (unsigned long long)d->sectors, gb(d->sectors * 2048ull),
         enc > 0 ? "decrypted with its key as it is read" : "not encrypted", dev_label(s), external(s) ? ", " : "", external(s) ? s->drive.what : "");
    disc_play_publish(d);
    free(d);
    s->st.play = 1;
    ready(s, "@disc", fresh);
}

static void needs_key(disc_service *s) {
    s->st.launch[0] = 0;
    set_state(s, DS_NEEDS_KEY);
    s->phase = SV_WAIT_KEY;
    hlog("the disc is encrypted and its key is not in the games folder: waiting for %s (or %s) in %s%s", s->st.key_name, s->st.key_alt, s->games_dir,
         s->exe_head_read ? ", or for a key file under any name" : "");
    if (s->exe_head_read) /* version 32 */
        hnotify("PS5SX3: this PS3 disc needs its disc key (a .dkey file, any name): put it in %s/ or at the top of a USB drive", s->games_dir);
    else
        hnotify("PS5SX3: this PS3 disc needs its disc key. Put %s (or %s) in %s/", s->st.key_name, s->st.key_alt, s->games_dir);
}

/* TB18.1: a tree of ours removed (the finished copy a copy made again replaced): no link followed, nothing outside it touched. */
static void rm_tree(const char *path, int depth, unsigned *files) {
    struct stat st;
    if (depth > 48 || lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
                char c[1400];
                if ((size_t)snprintf(c, sizeof(c), "%s/%s", path, e->d_name) >= sizeof(c)) continue;
                rm_tree(c, depth + 1, files);
            }
            closedir(d);
        }
        rmdir(path);
    } else if (unlink(path) == 0) {
        (*files)++;
    }
}

/* TB18.1: the copy in `partial`, done, put where the game's folder `final` is: renamed in when there is none. Otherwise (the disc copied
 * again, or a folder of its name that was not a finished copy: helpers 9-23 stopped "copy_failed" there) what is there is renamed aside
 * first (".<folder>.old" beside it), the new copy renamed in, and only then the old one removed; a rename that fails puts it back. 0, or -1
 * after fail() said why. */
static int put_in_place(disc_service *s, const char *partial, const char *final) {
    char why[1600];
    if (!path_exists(final)) {
        if (rename(partial, final) == 0) return 0;
        snprintf(why, sizeof(why), "rename(%s -> %s): errno %d", partial, final, errno);
        fail(s, "copy_failed", why);
        return -1;
    }
    char old[900];
    snprintf(old, sizeof(old), "%s/.%s.old", s->games_dir, s->st.folder);
    unsigned n = 0;
    if (path_exists(old)) {
        rm_tree(old, 0, &n);
        hlog("%s, left by a replacement that was cut off, removed (%u file(s))", old, n);
        n = 0;
    }
    if (rename(final, old) != 0) {
        snprintf(why, sizeof(why), "rename(%s -> %s): errno %d", final, old, errno);
        fail(s, "copy_failed", why);
        return -1;
    }
    if (rename(partial, final) != 0) {
        const int e = errno;
        if (rename(old, final) != 0) hlog("what was in %s could not be put back (errno %d): it is %s", final, errno, old);
        snprintf(why, sizeof(why), "rename(%s -> %s): errno %d", partial, final, e);
        fail(s, "copy_failed", why);
        return -1;
    }
    rm_tree(old, 0, &n);
    hlog("the new copy is %s; the %s it replaced was removed (%u file(s))%s", final, s->action == DA_AGAIN ? "finished copy" : "folder",
         n, path_exists(old) ? ", but not all of it: what is left is in the hidden folder beside it" : "");
    return 0;
}

/* An encrypted disc with its key: checked, copied when it is not, decrypted, renamed into place. TB18.1: `again`, the disc copied again
 * although a finished copy is there: copied anew into the hidden .partial, which replaces the finished copy once it is done
 * (put_in_place). */
static void unlock(disc_service *s, const game_paths *g, const char *key_path, int fresh, int again) {
    disc_layout L;
    if (!read_layout(s, key_path, &L)) return;
    if (!again && path_is_dir(g->final_dir)) {
        /* A copy of the disc made before TB10 (renamed when complete, decrypted afterwards), or one made elsewhere. */
        if (copy_executable_encrypted(g->final_dir) == 0 && !done_list_has_eboot(g->final_dir)) {
            hlog("%s holds a game that is not encrypted and was not decrypted here: used as it is", g->final_dir);
            tree_free(&L.tree);
            ready(s, s->st.folder, fresh);
            return;
        }
        hlog("a copy of the disc is in the games folder: decrypting it with the key");
        const int ok = decrypt_folder(s, &L, g->final_dir);
        tree_free(&L.tree);
        if (ok) ready(s, s->st.folder, 0);
        return;
    }
    if (!path_exists(g->partial) && path_is_dir(g->legacy_partial)) {
        hlog("taking up the copy %s as %s", g->legacy_partial, g->partial);
        if (rename(g->legacy_partial, g->partial) != 0) hlog("rename: errno %d", errno);
    }
    g_copy_tree = &L.tree;
    g_copy_tree_udf = L.udf;
    g_copy_tree_view = L.udf ? "UDF" : "ISO 9660";
    /* version 29 (TB19.8): the copy decrypted as it is read, with the key read_layout checked */
    memset(&g_as_read, 0, sizeof(g_as_read));
    g_as_read.aes = &L.aes;
    g_as_read.reg = &L.reg;
    snprintf(g_as_read.folder, sizeof(g_as_read.folder), "%s", g->partial);
    snprintf(g_as_read.donefile, sizeof(g_as_read.donefile), "%s/" MARK_DONE_LIST, g->partial);
    if (L.key_ok > 0) g_as_read_on = decrypt_as_read(g->partial);
    else hlog("copy: decrypted after the copy (the key could not be tried on EBOOT.BIN)");
    const int copied = copy_disc(s, g->partial, 1);
    if (g_as_read_on && g_as_read.noted)
        hlog("copy: %u file(s) with encrypted sectors written decrypted (in the done list)", g_as_read.noted);
    g_as_read_on = 0;
    g_copy_tree = NULL;
    if (!copied) { tree_free(&L.tree); return; }
    const int ok = decrypt_folder(s, &L, g->partial);
    tree_free(&L.tree);
    if (!ok) return;
    if (put_in_place(s, g->partial, g->final_dir) != 0) return;
    ready(s, s->st.folder, 0);
}

/* ---- TB18.1: a finished copy of the disc, and what this time does ---- */
/* The copy in `folder` names the disc's title ID in its PARAM.SFO (a copy found in one of the title's game folders). */
static int copy_is_disc(const disc_service *s, const char *folder) {
    char p[1000], raw[32] = "", id[32] = "";
    uint8_t sfo[8192];
    size_t n = 0;
    snprintf(p, sizeof(p), "%s/PS3_GAME/PARAM.SFO", folder);
    if (!read_small_file(p, sfo, sizeof(sfo), &n) || !sfo_get(sfo, n, "TITLE_ID", raw, sizeof(raw))) return 0;
    for (size_t i = 0, o = 0; raw[i] && o + 1 < sizeof(id); i++)
        if ((raw[i] >= 'A' && raw[i] <= 'Z') || (raw[i] >= '0' && raw[i] <= '9')) id[o++] = raw[i];
    return !strcmp(id, s->st.id);
}

/* The copy in `folder` has every file of the disc (PS3_UPDATE aside, as a copy leaves it) with its size: the copy's file check, for a copy
 * the helper did not make there. */
static int copy_complete(disc_service *s, const char *folder) {
    copy_job *j = (copy_job *)calloc(1, sizeof(copy_job));
    if (!j) return 0;
    const int rc = s->table_only ? tally_table((const iso_tree_t *)s->table, folder, j) : copy_tally(s->root, folder, j);
    const int ok = rc == 0 && j->bytes && j->already == j->bytes;
    hlog("the copy %s: %.2f of the disc's %.2f GB there in files of the disc's sizes (%llu files)%s", folder, gb(j->already), gb(j->bytes),
         (unsigned long long)j->files, ok ? "" : ": not a finished copy");
    free(j);
    return ok;
}

/* A finished copy of the disc in `dir`: its folder (decrypted here: its mark; a disc that is not encrypted: its PARAM.SFO, as a copy is
 * renamed into place only when it is complete; one made elsewhere that is not encrypted), or its image with its key. `strict` (one of the
 * title's game folders, where the helper did not copy): the copy also names the disc's title ID and has every file of the disc with its
 * size. 1 with what to start in `launch`. */
static int finished_in(disc_service *s, const char *dir, int enc, int strict, char *launch, size_t max) {
    char final[900], p[1000];
    snprintf(final, sizeof(final), "%s/%s", dir, s->st.folder);
    if (path_is_dir(final)) {
        snprintf(p, sizeof(p), "%s/" MARK_DECRYPTED, final);
        int ok = path_exists(p);
        if (!ok) {
            snprintf(p, sizeof(p), "%s/PS3_GAME/PARAM.SFO", final);
            ok = path_exists(p) && (enc <= 0 || (copy_executable_encrypted(final) == 0 && !done_list_has_eboot(final)));
        }
        if (ok && strict) ok = copy_is_disc(s, final) && copy_complete(s, final);
        if (ok) {
            snprintf(launch, max, "%s", s->st.folder);
            return 1;
        }
    }
    snprintf(p, sizeof(p), "%s/%s.iso", dir, s->st.folder);
    if (path_exists(p)) {
        char k[6][700];
        key_names(s, dir, k);
        for (int i = 0; i < 6; i++) {
            if (k[i][0] && path_exists(k[i])) {
                snprintf(launch, max, "%s.iso", s->st.folder);
                return 1;
            }
        }
    }
    return 0;
}

/* Where a finished copy of the disc is (s->copy_dir, s->copy_strict): the folder its record names, the disc copy folder, <root>/games, then
 * the title's game folders (config/disc-game-folders.txt: a copy the person put there, or one whose record went while its drive was out).
 * 1 with what to start in `launch`. */
static int find_finished(disc_service *s, int enc, char *launch, size_t max) {
    char recorded[600] = "", chosen[600] = "";
    s->copy_dir[0] = 0;
    s->copy_strict = 0;
    if (helper_copy_record_get(g_paths.copies_file, s->st.id, recorded, sizeof(recorded)) &&
        !helper_copy_dir_allowed(recorded, g_paths.root, g_helper_data_dir, g_helper_mnt_dir))
        recorded[0] = 0;
    if (helper_copy_folder(g_paths.copy_folder_file, chosen, sizeof(chosen)) &&
        !helper_copy_dir_allowed(chosen, g_paths.root, g_helper_data_dir, g_helper_mnt_dir))
        chosen[0] = 0;
    const char *const own[3] = {recorded, chosen, g_paths.games};
    for (int i = 0; i < 3; i++) {
        int seen = !own[i][0];
        for (int k = 0; k < i && !seen; k++) seen = !strcmp(own[k], own[i]);
        if (!seen && finished_in(s, own[i], enc, 0, launch, max)) {
            snprintf(s->copy_dir, sizeof(s->copy_dir), "%s", own[i]);
            return 1;
        }
    }
    static char folders[HELPER_MAX_GAME_FOLDERS][600];
    const int n = helper_game_folders(g_paths.folders_file, g_paths.root, folders, HELPER_MAX_GAME_FOLDERS);
    for (int i = 0; i < n; i++) {
        int seen = 0;
        for (int k = 0; k < 3 && !seen; k++) seen = own[k][0] && !strcmp(own[k], folders[i]);
        if (seen || !finished_in(s, folders[i], enc, 1, launch, max)) continue;
        snprintf(s->copy_dir, sizeof(s->copy_dir), "%s", folders[i]);
        s->copy_strict = 1;
        hlog("a finished copy of %s in the game folder %s (config/disc-game-folders.txt): %s", s->st.id, folders[i], launch);
        return 1;
    }
    return 0;
}

static const char *action_text(disc_action a) {
    switch (a) {
    case DA_DRIVE: return "played from the drive";
    case DA_USE: return "its finished copy is played (nothing copied)";
    case DA_COPY: return "copied";
    case DA_AGAIN: return "copied again (the finished copy is replaced once the new one is done)";
    default: return "?";
    }
}

static void handle_disc_body(disc_service *s, int fresh) {
    char sfo_path[460];
    uint8_t sfo[8192];
    size_t n = 0;
    snprintf(sfo_path, sizeof(sfo_path), "%s/PS3_GAME/PARAM.SFO", s->table_only ? "(the disc's table)" : s->root);
    char raw_id[32] = {0}, title[200] = {0}, ver[16] = {0};
    /* version 16: the drive it is in, for the shelf */
    snprintf(s->st.drive, sizeof(s->st.drive), "%s", external(s) ? "usb" : "");
    snprintf(s->st.drive_name, sizeof(s->st.drive_name), "%s", external(s) ? s->drive.what : "");
    if (!disc_small_file(s, "PS3_GAME/PARAM.SFO", sfo, sizeof(sfo), &n) || !sfo_get(sfo, n, "TITLE_ID", raw_id, sizeof(raw_id))) {
        hlog("%s: no TITLE_ID in PARAM.SFO (%zu bytes read)", sfo_path, n);
        fail(s, "read_failed", "PARAM.SFO");
        return;
    }
    char id[16] = {0};
    for (size_t i = 0, o = 0; raw_id[i] && o + 1 < sizeof(id); i++)
        if ((raw_id[i] >= 'A' && raw_id[i] <= 'Z') || (raw_id[i] >= '0' && raw_id[i] <= '9')) id[o++] = raw_id[i];
    if (!id[0]) { fail(s, "read_failed", "PARAM.SFO's TITLE_ID"); return; }
    if (!sfo_get(sfo, n, "TITLE", title, sizeof(title)) || !title[0]) snprintf(title, sizeof(title), "%s", id);
    sfo_get(sfo, n, "APP_VER", ver, sizeof(ver));
    char clean[160];
    clean_name(title, clean, sizeof(clean));
    if (!clean[0]) snprintf(clean, sizeof(clean), "%s", id);

    snprintf(s->st.title, sizeof(s->st.title), "%s", title);
    snprintf(s->st.id, sizeof(s->st.id), "%s", id);
    snprintf(s->st.folder, sizeof(s->st.folder), "%s (%s)", clean, id);
    snprintf(s->st.key_name, sizeof(s->st.key_name), "%s.dkey", s->st.folder);
    snprintf(s->st.key_alt, sizeof(s->st.key_alt), "%s.dkey", id);
    if (fresh) s->st.since = (int64_t)time(NULL);
    hlog("PS3 disc: %s \"%s\" (version %s) at %s%s%s", id, title, ver[0] ? ver : "?", s->table_only ? "its table, no mount: " : s->root,
         s->table_only ? dev_label(s) : "", external(s) ? (s->table_only ? " (an external drive)" : " (in an external drive)") : "");
    /* Version 12: the drive is the disc service's again (a copy reads it next, or the disc is published once more) */
    if (disc_play_active()) disc_play_withdraw("the disc is looked at again");
    s->st.play = 0;
    g_copy_cancel = 0;
    s->choice_ms = plat_now_ms();
    s->choice_calls = 0;
    s->st.asking = 0;
    s->st.key_used[0] = 0;

    /* TB18.1: this time's way. The setting as it was when the disc went in (a change of it counts from the next disc), unless the person
     * chose another for this time (the shelf's disc item, or a press of its tile). A finished copy is never copied again by itself: it is
     * played (with either setting), unless the person chose to play the disc from the drive this time, or to copy it again. */
    if (fresh || s->setting < 0) {
        s->setting = disc_insert_mode();
        hlog("the setting for a PS3 disc put in: %s", s->setting == DI_PLAY ? "play it from the drive" : "copy it to the disc copy folder");
    }
    uint64_t at = 0;
    s->choice = choice_now(s, &at);
    s->st.choice_at = s->choice != DISC_CHOICE_NONE ? at : 0;
    const int enc = disc_enc(s);
    if (fresh) { /* version 32: another disc, or this one in again: every key file is new to it */
        s->key_found[0] = 0;
        s->keys_sum = 0;
        s->keys_since_ms = plat_now_ms();
    }
    s->exe_head_read = enc > 0 && (s->table_only ? table_read((const iso_tree_t *)s->table, "PS3_GAME/USRDIR/EBOOT.BIN", s->exe_head, 16, &n) && n == 16 :
                                                   disc_executable_head(s->root, s->exe_head));
    s->st.key_any = s->exe_head_read;
    hlog("the disc's EBOOT.BIN: %s", enc > 0 ? "encrypted (the disc needs its key)" : enc == 0 ? "readable" : "not found");
    char launch[300] = "";
    const int fin = find_finished(s, enc, launch, sizeof(launch));
    s->st.copied = fin;
    disc_action a;
    if (s->choice == DISC_CHOICE_PLAY) a = DA_DRIVE;
    else if (s->choice == DISC_CHOICE_AGAIN) a = fin ? DA_AGAIN : DA_COPY;
    else if (fin) a = DA_USE;
    else if (s->choice == DISC_CHOICE_COPY || s->setting == DI_COPY) a = DA_COPY;
    else a = DA_DRIVE;
    s->action = a;
    snprintf(s->st.mode, sizeof(s->st.mode), "%s", a == DA_DRIVE ? "play" : "copy");
    hlog("this time: %s (%s%s); a finished copy: %s%s%s", action_text(a), s->choice != DISC_CHOICE_NONE ? "the person's choice for this time: " : "the setting",
         s->choice != DISC_CHOICE_NONE ? disc_choice_name(s->choice) : "", fin ? s->copy_dir : "none", fin ? "/" : "", fin ? launch : "");

    if (a == DA_USE) {
        snprintf(s->games_dir, sizeof(s->games_dir), "%s", s->copy_dir);
        snprintf(s->st.games_dir, sizeof(s->st.games_dir), "%s/", s->games_dir);
        if (s->st.state != DS_DETECTED) set_state(s, DS_DETECTED);
        char final[900], mark[1000];
        snprintf(final, sizeof(final), "%s/%s", s->games_dir, s->st.folder);
        snprintf(mark, sizeof(mark), "%s/" MARK_DECRYPTED, final);
        if (strcmp(launch, s->st.folder) != 0) {
            hlog("%s.iso is in the games folder with its key", s->st.folder);
        } else if (s->copy_strict) {
            hlog("%s is in the game folder %s (a copy put there: its names are left as they are)", s->st.folder, s->games_dir);
        } else if (path_exists(mark)) {
            hlog("%s is in the games folder, decrypted", s->st.folder);
            check_copy_names(final);
        } else if (enc <= 0) {
            hlog("%s is in the games folder", s->st.folder);
            /* version 12 (TB15): a copy made before its names were checked (a copy of the mount whose names were the ISO 9660 view's), once */
            if (!names_checked(final) && give_udf_names(final, NULL)) names_mark(final);
        } else {
            hlog("%s holds a game that is not encrypted (made elsewhere): used as it is", final);
        }
        char part[1000];
        snprintf(part, sizeof(part), "%s/.%s.partial", s->games_dir, s->st.folder);
        if (path_is_dir(part)) hlog("(a copy that stopped is in %s too: \"Copy again\" takes it up; it is not taken up by itself)", part);
        ready(s, launch, fresh);
        return;
    }
    if (a == DA_DRIVE) {
        /* (played from the drive: the disc copy folder is not asked for; its key is looked for in <root>/games and where a copy of the disc
         * is) */
        if (choose_games_dir_quiet(s) != 0) snprintf(s->games_dir, sizeof(s->games_dir), "%s", g_paths.games);
    } else if (a == DA_AGAIN && !s->copy_strict && helper_copy_dir_allowed(s->copy_dir, g_paths.root, g_helper_data_dir, g_helper_mnt_dir)) {
        /* (the copy made again goes where the finished one is, which it replaces once done; a copy the person put in one of the title's game
         * folders is left as it is: the new one goes where a copy goes) */
        snprintf(s->games_dir, sizeof(s->games_dir), "%s", s->copy_dir);
    } else if (choose_games_dir(s) != 0) {
        return;
    }
    snprintf(s->st.games_dir, sizeof(s->st.games_dir), "%s/", s->games_dir);
    if (s->st.state != DS_DETECTED) set_state(s, DS_DETECTED);

    game_paths g;
    const char *games = s->games_dir;
    snprintf(g.final_dir, sizeof(g.final_dir), "%s/%s", games, s->st.folder);
    snprintf(g.partial, sizeof(g.partial), "%s/.%s.partial", games, s->st.folder);
    snprintf(g.legacy_partial, sizeof(g.legacy_partial), "%s/%s.partial", games, s->st.folder);
    snprintf(g.iso, sizeof(g.iso), "%s/%s.iso", games, s->st.folder);
    key_names(s, games, g.key);
    const char *key = find_key(&g);
    if (enc > 0) { /* version 32: the key under one of its names, unless it is not the disc's and one that is lies there under any name */
        s->named_mark = named_mark(s);
        const char *fits = NULL;
        for (int i = 0; i < 6 && !fits; i++)
            if (g.key[i][0] && key_fits(s, g.key[i])) fits = g.key[i];
        if (!fits) fits = any_key(s);
        if (fits) key = fits;
    }

    if (a == DA_DRIVE) {
        /* Version 12: played from the drive (an encrypted disc needs its key for that too) */
        if (enc > 0 && !key) { needs_key(s); return; }
        if (key && enc > 0) hlog("disc key: %s", key);
        play_from_disc(s, key, enc, fresh);
        return;
    }
    const int again = a == DA_AGAIN;
    if (again && strcmp(s->copy_dir, s->games_dir) != 0)
        hlog("copy again: the finished copy in %s stays where it is (%s); the new one goes to %s", s->copy_dir,
             s->copy_strict ? "a copy put in one of the game folders is left as it is" : "the helper does not copy into that folder", s->games_dir);
    if (enc <= 0) {
        if (!path_exists(g.partial) && path_is_dir(g.legacy_partial)) {
            hlog("taking up the copy %s as %s", g.legacy_partial, g.partial);
            if (rename(g.legacy_partial, g.partial) != 0) hlog("rename: errno %d", errno);
        }
        if (!copy_disc(s, g.partial, 0)) return;
        if (put_in_place(s, g.partial, g.final_dir) != 0) return;
        if (g_names_given) names_mark(g.final_dir);
        ready(s, s->st.folder, 0);
        return;
    }
    if (!key) {
        needs_key(s);
        return;
    }
    hlog("disc key: %s", key);
    unlock(s, &g, key, fresh, again);
}

/* One look at the disc (`fresh`: the first since it went in). A copy or a decryption that stopped without an error (the person chose to play
 * the disc from the drive this time, the disc out, the helper leaving) leaves the disc to the next look, watched through its files as a
 * disc that is done. */
static void handle_disc(disc_service *s, int fresh) {
    handle_disc_body(s, fresh);
    if (s->st.state == DS_COPYING || s->st.state == DS_DECRYPTING) s->phase = SV_DONE;
    /* version 32: a file that is not the disc's key, or not a key, is not the end: the disc waits for another one */
    if (s->st.state == DS_ERROR && !strncmp(s->st.error, "key_", 4) && s->exe_head_read) s->phase = SV_WAIT_KEY;
}

/* ------------------------------------------------------------------ */
/* The loop                                                            */
/* ------------------------------------------------------------------ */
static const char *profile_name(int p) {
    switch (p) {
    case PROFILE_PS3_DVD: return "PS3 DVD";
    case PROFILE_PS3_BD: return "PS3 BD";
    case PROFILE_PS1_CD: return "PS1 CD";
    case PROFILE_PS2_CD: return "PS2 CD";
    case PROFILE_PS2_DVD: return "PS2 DVD";
    case PROFILE_PS4_BD: return "PS4 BD";
    case PROFILE_PS5_BD: return "PS5 BD";
    case 0x0008: return "CD-ROM";
    case 0x0010: return "DVD-ROM";
    case 0x0040: return "BD-ROM";
    case 0x0000: return "no current profile";
    case PROFILE_UNNAMED: return "a disc (the drive names no profile)";
    case PROFILE_NONE: return "no disc";
    case PROFILE_NO_DRIVE: return "no drive";
    case 0xFFFF: return "incompatible disc";
    case PROFILE_UNKNOWN: return "not ready";
    default: return "other";
    }
}

static int is_ps3_profile(int p) { return p == PROFILE_PS3_DVD || p == PROFILE_PS3_BD; }
/* A plain MMC profile (CD, DVD, BD, HD DVD: below Sony's 0xFF00 range): a disc burned on a PC, looked at through the mount only. */
static int is_plain_profile(int p) { return p > 0 && p < 0xFF00; }

/* PS5SX3 TB19 (version 26): a TB18.4 tester's external drive (ASUS BW-16D1H-U, PS5 Slim, 13.60) answered GET CONFIGURATION with profile 0
 * ("no current profile") from the moment it was found, with a PS3 disc put in too: no "disc in" in 13 minutes. PS5SX2's disc helper,
 * which reads the same drive and disc, never asks an external drive its profile: it sends TEST UNIT READY every 3 s and reads the disc
 * once the drive is ready. Two ways a drive gives 0 with a disc in: (a) a unit attention it keeps (a reset, the medium changed): GET
 * CONFIGURATION, INQUIRY and GET EVENT STATUS are answered past it (MMC) and do not take it, TEST UNIT READY does, and some drives
 * do not load the disc for the host until it is taken; (b) a USB bridge that "completes" GET CONFIGURATION with no bytes (as a Pioneer
 * did with READ(10), version 16), which reads as 0. So when an external drive gives 0, it is asked as PS5SX2 asks it: TEST UNIT READY
 * (a unit attention taken, up to 3 times), GET CONFIGURATION again (its header and the bytes that came, for the log), READ CAPACITY
 * when ready, and GET EVENT STATUS NOTIFICATION's media status (for the log). Ready: the profile it names now, else PROFILE_UNNAMED (a
 * plain disc, read through its own file table); 02/3A: no disc; 02/04 or a unit attention left: not ready yet; anything else: 0, as
 * before. 02/04/02 (initializing command required) gets START UNIT once until the disc goes. What each look found is logged when it
 * changes. The PS5's own drive, and an external drive that names a profile, are asked as before. Flag noextmedia: not. */
static int ext_media(disc_service *s, const plat_drive *d) {
    char said[sizeof(s->media_said)];
    size_t n = 0;
#define MEDIA_SAY(...) do { if (n < sizeof(said)) n += (size_t)snprintf(said + n, sizeof(said) - n, __VA_ARGS__); } while (0)
    /* TEST UNIT READY */
    int tur = -2, ua = 0;
    uint32_t tsense = 0;
    for (int i = 0; i < 3; i++) {
        const uint8_t c[6] = {0x00, 0, 0, 0, 0, 0};
        tur = plat_drive_ask(c, 6, NULL, 0, NULL);
        tsense = tur == -1 ? plat_last_sense() : 0;
        if (tur != -1 || (tsense >> 16) != 6) break;
        ua++;
    }
    if (tur == 0) MEDIA_SAY("TEST UNIT READY: ready");
    else if (tur == -1) MEDIA_SAY("TEST UNIT READY: sense %X/%02X/%02X", tsense >> 16, (tsense >> 8) & 0xFF, tsense & 0xFF);
    else MEDIA_SAY("TEST UNIT READY: not sent");
    if (ua) MEDIA_SAY(" (after %d unit attention(s) taken)", ua);
    /* GET CONFIGURATION again (the header: its data length and the current profile) */
    uint8_t h[8] = {0};
    uint32_t got = 0;
    const uint8_t gc[10] = {0x46, 0x00, 0, 0, 0, 0, 0, 0, sizeof(h), 0};
    const int gr = plat_drive_ask(gc, 10, h, sizeof(h), &got);
    const int p = gr == 0 && got >= 8 ? h[6] << 8 | h[7] : 0;
    if (gr == 0)
        MEDIA_SAY("; GET CONFIGURATION: profile %#x, data length %u, %u of 8 bytes came", (unsigned)p,
                  (unsigned)h[0] << 24 | (unsigned)h[1] << 16 | (unsigned)h[2] << 8 | h[3], got);
    else if (gr == -1) MEDIA_SAY("; GET CONFIGURATION: sense %X/%02X/%02X", plat_last_sense() >> 16, (plat_last_sense() >> 8) & 0xFF, plat_last_sense() & 0xFF);
    /* READ CAPACITY (ready only: it needs the disc) */
    if (tur == 0) {
        uint8_t rc[8] = {0};
        const uint8_t c[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        const int r = plat_drive_ask(c, 10, rc, sizeof(rc), &got);
        if (r == 0 && got >= 8)
            MEDIA_SAY("; READ CAPACITY: %u sectors of %u bytes", ((unsigned)rc[0] << 24 | (unsigned)rc[1] << 16 | (unsigned)rc[2] << 8 | rc[3]) + 1u,
                      (unsigned)rc[4] << 24 | (unsigned)rc[5] << 16 | (unsigned)rc[6] << 8 | rc[7]);
        else if (r == 0) MEDIA_SAY("; READ CAPACITY: %u of 8 bytes came", got);
        else if (r == -1) MEDIA_SAY("; READ CAPACITY: sense %X/%02X/%02X", plat_last_sense() >> 16, (plat_last_sense() >> 8) & 0xFF, plat_last_sense() & 0xFF);
    }
    /* GET EVENT STATUS NOTIFICATION, polled, media class: its media status (the event itself is left out: it is taken by the asking) */
    {
        uint8_t ev[8] = {0};
        const uint8_t c[10] = {0x4A, 0x01, 0, 0, 0x10, 0, 0, 0, sizeof(ev), 0};
        const int r = plat_drive_ask(c, 10, ev, sizeof(ev), &got);
        if (r == 0 && got >= 6 && (ev[2] & 7) == 4)
            MEDIA_SAY("; media status: %s, %s", ev[5] & 2 ? "a disc in" : "no disc", ev[5] & 1 ? "tray open" : "tray closed");
        else if (r == 0) MEDIA_SAY("; media status: not given (class %u, %u bytes)", ev[2] & 7, got);
        else if (r == -1) MEDIA_SAY("; media status: sense %X/%02X/%02X", plat_last_sense() >> 16, (plat_last_sense() >> 8) & 0xFF, plat_last_sense() & 0xFF);
    }
    int prof = 0;
    if (tur == 0) prof = p > 0 ? p : PROFILE_UNNAMED;
    else if (tur == -1 && (tsense & 0xFFFF00u) == 0x023A00u) prof = PROFILE_NONE;
    else if (tur == -1 && ((tsense >> 16) == 2 || (tsense >> 16) == 6)) prof = PROFILE_UNKNOWN;
    if (prof == PROFILE_NONE) s->started_pass[0] = 0;
    if (tur == -1 && tsense == 0x020402u && strcmp(s->started_pass, d->pass)) {
        const uint8_t c[6] = {0x1B, 0, 0, 0, 0x01, 0}; /* START STOP UNIT: start (no eject, no load) */
        const int r = plat_drive_ask(c, 6, NULL, 0, NULL);
        snprintf(s->started_pass, sizeof(s->started_pass), "%s", d->pass);
        MEDIA_SAY("; START UNIT sent: %s", r == 0 ? "taken" : "refused");
    }
    MEDIA_SAY(" -> %s", profile_name(prof));
#undef MEDIA_SAY
    if (strcmp(said, s->media_said)) {
        snprintf(s->media_said, sizeof(s->media_said), "%s", said);
        hlog("drive %s (%s): GET CONFIGURATION names no profile; asked as PS5SX2 asks it: %s", d->name, d->what, said);
    }
    return prof;
}

/* The profile of drive `d` (the drive in use; NULL: the PS5's own), for an external one also when it names none (ext_media). */
static int drive_profile(disc_service *s, const plat_drive *d) {
    const int p = plat_drive_profile();
    if (p != 0 || !d || d->internal || !d->pass[0] || helper_flag("noextmedia")) return p;
    return ext_media(s, d);
}

static void disc_out(disc_service *s) {
    g_disc_ps3_seen_ms = 0;
    set_kind(DK_NONE); /* (version 22) */
    hlog("disc out%s%s; the drive is left alone for %u s", external(s) ? " of " : "", external(s) ? s->drive.name : "", (unsigned)(s->quiet_ms / 1000));
    disc_play_withdraw("the disc went out"); /* version 12: a game that reads it gets "the disc is out" */
    table_drop(s); /* version 16 */
    ds_disc_out(&s->speed); /* version 17: a speed level kept is taken back once the drive may be asked again (poll_once) */
    /* TB18.1: the person's choice was for this time: the next disc (this one in again too) starts in the setting */
    if (s->st.id[0] && disc_choice_read(g_paths.choice_file, s->st.id, s->st.since, NULL) != DISC_CHOICE_NONE) {
        unlink(g_paths.choice_file);
        hlog("the person's choice for this time (%s) is over: the next time a disc goes in, the setting decides again", g_paths.choice_file);
    }
    s->setting = -1;
    s->choice = DISC_CHOICE_NONE;
    s->action = DA_NONE;
    s->copy_dir[0] = 0;
    s->copy_strict = 0;
    s->quiet_until_ms = plat_now_ms() + s->quiet_ms;
    s->root[0] = 0;
    s->none_polls = 0;
    if (s->wrote_request && path_exists(g_paths.request_file)) {
        unlink(g_paths.request_file);
        hlog("removed the start request PS5SX3 had not picked up");
    }
    s->wrote_request = 0;
    s->front_at_ms = 0;
    s->phase = SV_IDLE;
    s->disc_prof = 0;
    memset(&s->st, 0, sizeof(s->st));
    s->st.state = DS_NONE;
    write_state(s, 1);
}

void disc_service_init(disc_service *s) {
    memset(s, 0, sizeof(*s));
    s->phase = SV_IDLE;
    s->last_prof = PROFILE_UNKNOWN - 100;
    s->settle_ms = 3000;
    s->find_ps3_ms = 90000;
    s->find_other_ms = 30000;
    s->quiet_ms = 5000;
    s->speed_log_step = 256ull << 20;
    s->table = NULL;
    s->setting = -1;
    s->choice = DISC_CHOICE_NONE;
    s->action = DA_NONE;
    ds_init(&s->speed);
    s->st.state = DS_NONE;
    write_state(s, 1); /* (what a helper before this one wrote is over) */
}

/* An encrypted disc waits for its key: the key file put in the games folder (its three names). Version 32: a file there is taken once it stays
 * the same from one look to the next (one that is still being sent over the network was read half written, and the disc then stayed stopped),
 * and a key under any other name is looked for too, less often. */
static unsigned wait_key(disc_service *s) {
    const uint64_t named = named_mark(s);
    int there = named && named != s->named_mark && named == s->named_seen;
    s->named_seen = named;
    if (!there && s->exe_head_read && plat_now_ms() >= s->keys_at_ms) there = any_key(s) != NULL;
    if (there) {
        hlog("the disc key is there now");
        handle_disc(s, 0);
    }
    return 2000;
}

/* TB13.2: PS5SX2's disc helper runs (looked at every 10 s); a change is logged. */
/* Version 21: when a PS3 disc was first seen (plat_now_ms; 0: none): the disc tile hides the system's disc tile from then on, before the
 * disc is named (disc_tile.h). */
volatile uint64_t g_disc_ps3_seen_ms;

/* Version 21: a PS3 disc seen (its profile, or its files on the mount while PS5SX2's disc helper runs): the disc tile told, and PS5SX2's
 * disc helper stopped (ps5sx2_stop.c; flags/nokillps5sx2: not), after which the drive is this helper's (other_helper looked at again). */
static void ps3_seen(disc_service *s, uint64_t now) {
    g_disc_ps3_seen_ms = plat_now_ms();
    set_kind(DK_PS3); /* (version 22) */
    if (g_disc_ps3_hook) g_disc_ps3_hook();
    if (helper_flag("nokillps5sx2")) {
        if (plat_other_disc_helper()) hlog("PS5SX2's disc helper runs: left running (flags/nokillps5sx2)");
        return;
    }
    char what[400];
    /* Version 27: PS5SX2's helper 171k and later leaves a disc that is not a PS2 disc alone and says so (its status file's compat=1): never
     * stopped. It sees the PS3 disc by the same mount (or by its sectors) within a second; waited for up to 4 s. */
    const int y = ps5sx2_helper_wait_yield(what, sizeof(what));
    if (y >= 0) {
        hlog("PS5SX2's disc helper: %s: left running (version 27: it yields a drive whose disc is not a PS2 disc)%s", what,
             y == 1 ? "; the drive is this helper's" : "; the drive is still not asked (the mount's way)");
        s->other_checked_ms = 0;
        other_helper(s, now);
        return;
    }
    const int r = ps5sx2_helper_stop(what, sizeof(what));
    if (what[0]) hlog("PS5SX2's disc helper: %s", what);
    if (r == 1) {
        plat_other_disc_helper_stopped();
        s->other_checked_ms = 0;
        other_helper(s, now);
    }
}

static int other_helper(disc_service *s, uint64_t now) {
    /* version 27: a compat PS5SX2 helper (171k+) is looked at every second: its yield starts when it sees a PS3 disc and ends 5 s after the
     * disc goes, and this helper must not ask the drive once it holds it again */
    const uint64_t every = ps5sx2_helper_yields(NULL, 0) >= 0 ? 1000 : 10000;
    if (s->other_checked_ms && now - s->other_checked_ms < every) return s->other_helper;
    s->other_checked_ms = now;
    const int on = plat_other_disc_helper();
    if (on != s->other_helper) {
        char why[300];
        if (!on && ps5sx2_helper_yields(why, sizeof(why)) == 1) hlog("PS5SX2's disc helper runs, but leaves the drives to this helper: %s", why);
        else if (on) hlog("PS5SX2's disc helper runs too (it asks the drive itself): the drive is not asked while it runs; a PS3 disc is found by "
                     "its files on the PS5's mount");
        else hlog("PS5SX2's disc helper is not running (any more): the drive is asked again");
        s->other_helper = on;
    }
    return on;
}

/* TB13.2: one look while PS5SX2's disc helper runs: nothing asked of the drive; a PS3 disc is its files on a mount. */
static unsigned poll_by_mount(disc_service *s, uint64_t now) {
    char root[sizeof(s->root)];
    switch (s->phase) {
    case SV_IDLE:
    case SV_NOT_OURS: {
        const int found = plat_find_disc_root(root, sizeof(root), 0);
        if (found != 1) return 2000;
        snprintf(s->root, sizeof(s->root), "%s", root);
        s->disc_prof = PROFILE_PS3_BD; /* (not asked: what a PS3 disc's files on the mount stand for) */
        s->ps3_profile = 1;
        s->none_polls = 0;
        s->since_ms = now;
        s->logged_10 = s->logged_40 = 0;
        s->phase = SV_SETTLE;
        hlog("disc in: PS3 game files on %s (the drive is not asked while PS5SX2's disc helper runs); %u s for it to settle", root,
             (unsigned)(s->settle_ms / 1000));
        ps3_seen(s, now);
        return 1000;
    }
    case SV_SETTLE:
    case SV_FIND:
        if (!s->root[0] || !plat_disc_files_there(s->root)) {
            hlog("the disc's files are gone from %s", s->root[0] ? s->root : "the mount");
            disc_out(s);
            return 1000;
        }
        if (s->phase == SV_SETTLE && now - s->since_ms < s->settle_ms) return 1000;
        s->phase = SV_FIND;
        handle_disc(s, 1);
        return 2000;
    case SV_WAIT_KEY:
    case SV_DONE:
    default:
        /* (with its root these are watched before; a disc stopped before its files were found waits until they show) */
        if (plat_find_disc_root(root, sizeof(root), 0) != 1) {
            disc_out(s);
            return 1000;
        }
        return 2000;
    }
}

/* Version 16: a disc without a mount (an external drive's) that waits (key, choice) or is done: still in? Its drive asked its profile (2 s;
 * not the PS5's own drive, which TB13.2 leaves alone), unless PS5SX2's disc helper runs (then it is let go). */
static int table_disc_there(disc_service *s, uint64_t now) {
    if (other_helper(s, now)) {
        hlog("PS5SX2's disc helper runs: the disc in %s (%s) is let go (no drive is asked while it runs)", s->drive.name, s->drive.what);
        return 0;
    }
    if (!plat_drive_present(&s->drive)) {
        hlog("the drive %s (%s) is gone (unplugged)", s->drive.name, s->drive.what);
        (void)plat_drives(NULL, 0, 1);
        return 0;
    }
    plat_drive_use(&s->drive);
    const int p = drive_profile(s, &s->drive);
    if (p == PROFILE_NO_DRIVE) { hlog("the drive %s (%s) does not answer: gone", s->drive.name, s->drive.what); return 0; }
    if (p == PROFILE_NONE || p == 0) {
        if (++s->none_polls < 2) return 1;
        hlog("the disc was taken out of %s", s->drive.name);
        return 0;
    }
    s->none_polls = 0;
    return 1;
}

static int passed_over(const disc_service *s, const char *pass) {
    for (int i = 0; i < PLAT_MAX_DRIVES; i++)
        if (s->passed_over[i][0] && !strcmp(s->passed_over[i], pass)) return 1;
    return 0;
}

static void pass_over(disc_service *s, const char *pass, int on) {
    for (int i = 0; i < PLAT_MAX_DRIVES; i++) {
        if (!on && !strcmp(s->passed_over[i], pass)) s->passed_over[i][0] = 0;
        if (on && passed_over(s, pass)) return;
    }
    for (int i = 0; on && i < PLAT_MAX_DRIVES; i++)
        if (!s->passed_over[i][0]) { snprintf(s->passed_over[i], sizeof(s->passed_over[i]), "%s", pass); return; }
}

/* Version 16: the drive to follow while no disc is (SV_IDLE), or while the one followed holds a disc that is not ours (SV_NOT_OURS). With
 * one drive (or none) it is that drive and nothing more is asked. With several, each is asked its profile: a PS3 profile, else a plain one,
 * is a candidate (not a drive passed over: its disc was not ours, until it goes), the PS5's own drive first when both have one (said in
 * the log). The profile of the drive followed (PROFILE_UNKNOWN - 50: not asked). */
static int pick_drive(disc_service *s) {
    plat_drive list[PLAT_MAX_DRIVES];
    const int n = plat_drives(list, PLAT_MAX_DRIVES, 0);
    s->ndrives = n;
    if (n <= 1) {
        if (n == 1 && (strcmp(list[0].pass, s->drive.pass) || strcmp(list[0].dev, s->drive.dev))) {
            if (!list[0].internal || s->drive.pass[0]) hlog("the disc service follows %s (%s)", list[0].name, list[0].what);
            s->drive = list[0];
        }
        if (n == 0) memset(&s->drive, 0, sizeof(s->drive));
        plat_drive_use(drive_of(s));
        return PROFILE_UNKNOWN - 50;
    }
    int prof[PLAT_MAX_DRIVES], best = -1, best_rank = 0, cur = -1, ncand = 0;
    for (int i = 0; i < n; i++) {
        plat_drive_use(&list[i]);
        prof[i] = drive_profile(s, &list[i]);
        int k = -1;
        for (int j = 0; j < PLAT_MAX_DRIVES && k < 0; j++)
            if (!strcmp(s->prof_pass[j], list[i].pass)) k = j;
        for (int j = 0; j < PLAT_MAX_DRIVES && k < 0; j++)
            if (!s->prof_pass[j][0]) { k = j; snprintf(s->prof_pass[j], sizeof(s->prof_pass[j]), "%s", list[i].pass); s->prof_seen[j] = PROFILE_UNKNOWN - 100; }
        if (k >= 0 && s->prof_seen[k] != prof[i]) {
            s->prof_seen[k] = prof[i];
            hlog("drive %s (%s, %s): profile %#x (%s)", list[i].name, list[i].what, list[i].internal ? "the PS5's own" : "external",
                 (unsigned)(prof[i] & 0xFFFF), profile_name(prof[i]));
        }
        if (prof[i] == PROFILE_NONE || prof[i] == 0 || prof[i] == PROFILE_NO_DRIVE) pass_over(s, list[i].pass, 0);
        if (!strcmp(list[i].pass, s->drive.pass)) cur = i;
        if (s->phase == SV_NOT_OURS && i == cur) continue; /* (its disc is not ours) */
        const int rank = passed_over(s, list[i].pass) ? 0 : is_ps3_profile(prof[i]) ? 2 : is_plain_profile(prof[i]) ? 1 : 0;
        if (rank) ncand++;
        if (rank > best_rank) { best_rank = rank; best = i; } /* (the PS5's own is first in the list: it wins a tie) */
    }
    if (ncand > 1) {
        char both[80];
        snprintf(both, sizeof(both), "%s+%s", list[0].pass, list[1].pass);
        if (strcmp(both, s->both_said)) {
            snprintf(s->both_said, sizeof(s->both_said), "%s", both);
            hlog("discs in more than one drive: %s (%s) is followed (the PS5's own drive first, a PS3 profile before a plain one); the other waits "
                 "until this disc goes out", list[best].name, list[best].what);
        }
    } else {
        s->both_said[0] = 0;
    }
    if (s->phase == SV_NOT_OURS) {
        if (best < 0) { plat_drive_use(drive_of(s)); return cur >= 0 ? prof[cur] : PROFILE_UNKNOWN - 50; }
        /* another drive has a disc that may be ours: the disc that is not stays passed over until it goes */
        hlog("the disc in %s is not ours; %s (%s) has one: followed now", s->drive.name, list[best].name, list[best].what);
        pass_over(s, s->drive.pass, 1);
        s->phase = SV_IDLE;
    }
    int chosen = best;
    if (chosen < 0) chosen = cur >= 0 ? cur : 0; /* (no disc to look at: the drive followed stays, else the PS5's own) */
    if (strcmp(list[chosen].pass, s->drive.pass) || strcmp(list[chosen].dev, s->drive.dev)) {
        if (best >= 0 || s->drive.pass[0]) hlog("the disc service follows %s (%s, %s)", list[chosen].name, list[chosen].what, list[chosen].internal ? "the PS5's own drive" : "an external drive");
        s->drive = list[chosen];
    }
    plat_drive_use(&s->drive);
    return prof[chosen];
}

static unsigned poll_once(disc_service *s) {
    if (g_helper_stop) return 100;
    if (g_helper_root_missing) {
        /* version 11: the title runs without the drive its data is on: a copy would go into a root that is not the person's */
        if (!s->told_root_missing) hlog("the drive PS5SX3's data is on is not connected: PS3 discs are not copied until it is back");
        s->told_root_missing = 1;
        return 5000;
    }
    const uint64_t now = plat_now_ms();
    if (s->front_at_ms && now >= s->front_at_ms) {
        s->front_at_ms = 0;
        plat_launch_title("keep PS5SX3 in front");
    }

    /* TB13.2: a PS3 disc waiting for its key, or done, is watched through its files on the mount: the drive is asked nothing while it sits
     * there, so nothing of ours is in flight when it is taken out (a 4.03 console panicked when one was taken out while the helper asked
     * the drive every 2 s and PS5SX2's disc helper opened /dev/cd0 every second). */
    if ((s->phase == SV_WAIT_KEY || s->phase == SV_DONE) && (s->root[0] || s->table_only)) {
        if (s->table_only ? !table_disc_there(s, now) : !plat_disc_files_there(s->root)) {
            if (!s->table_only) hlog("the disc's files are gone from %s: the disc was taken out", s->root);
            disc_out(s);
            return 1000;
        }
        uint64_t at = 0;
        int chosen;
        if (s->st.id[0] && (chosen = choice_now(s, &at)) != DISC_CHOICE_NONE && at != s->st.choice_at) {
            /* Version 12, TB18.1: the person chose a way for the disc in the drive, this time (play it from the drive, copy it, copy it
             * again); a choice made again is taken again too (a copy again after one that was done) */
            hlog("the person chose for %s, this time: %s", s->st.id, chosen == DISC_CHOICE_PLAY ? "play it from the drive" :
                 chosen == DISC_CHOICE_COPY ? "copy it (or play its finished copy)" : "copy it again");
            s->st.choice_at = at; /* (taken once, also when the look at the disc stops short) */
            handle_disc(s, 0);
            return 2000;
        }
        if (s->speed.level >= 0) { /* version 17: the speed level kept, sent again every 60 s (not while PS5SX2's disc helper runs) */
            const int may = !other_helper(s, now);
            plat_drive_use(drive_of(s));
            ds_tick(&s->speed, may);
        }
        return s->phase == SV_WAIT_KEY ? wait_key(s) : 2000;
    }
    if (s->quiet_until_ms) {
        if (now < s->quiet_until_ms) return 1000;
        s->quiet_until_ms = 0;
    }
    /* (version 22: a look the tile thread brought forward (disc_service_wake) goes the mount's way as the last look said: its 10 s look at
     * PS5SX2's helper waits for a look on the timer, so a woken look never asks the drive) */
    if (s->woken ? s->other_helper : other_helper(s, now)) {
        /* version 16: PS5SX2's disc helper reads external drives too: a disc in one is let go, and only the PS5's own drive's mount is looked at */
        if (external(s)) {
            if (s->phase != SV_IDLE) {
                hlog("PS5SX2's disc helper runs: the disc in %s (%s) is let go (no drive is asked while it runs)", s->drive.name, s->drive.what);
                disc_out(s);
            }
            memset(&s->drive, 0, sizeof(s->drive));
        }
        plat_drive_use(NULL);
        return poll_by_mount(s, now);
    }
    if (s->phase == SV_IDLE && s->speed.restore_due) {
        /* version 17: the disc whose speed level was kept went out: the drive's own choice back (the PS5's own drive, as the level was) */
        plat_drive_use(drive_of(s));
        ds_idle(&s->speed);
    }

    /* version 16: while no disc is followed, which drive (each one asked when there are several) */
    int prof = PROFILE_UNKNOWN - 50;
    if (s->phase == SV_IDLE || s->phase == SV_NOT_OURS) prof = pick_drive(s);
    else plat_drive_use(drive_of(s));
    if (prof == PROFILE_UNKNOWN - 50) prof = drive_profile(s, drive_of(s));
    if (prof != s->last_prof) {
        hlog("drive profile: %#x (%s)", (unsigned)(prof & 0xFFFF), profile_name(prof));
        s->last_prof = prof;
    }
    if (prof == PROFILE_NO_DRIVE) {
        if (external(s) && s->phase != SV_IDLE) {
            /* version 16: an external drive unplugged with its disc: the disc is out (a copy goes on when it is in again) */
            hlog("the drive %s (%s) is gone (unplugged)", s->drive.name, s->drive.what);
            disc_out(s);
            (void)plat_drives(NULL, 0, 1);
            return 1000;
        }
        return external(s) ? 2000 : 30000; /* (an external drive unplugged: the drives looked at again soon; none of the PS5's own: as before) */
    }
    if (prof == PROFILE_UNKNOWN) return 1000; /* not ready, or spinning up: keep what is known */

    /* A disc taken out shows as "no disc" (sense 02/3A) or as profile 0 ("no current profile"): either way the next disc is a new one. */
    if (prof == PROFILE_NONE || prof == 0) {
        if (++s->none_polls >= 2 && s->phase != SV_IDLE) disc_out(s);
        return s->phase == SV_IDLE ? 2000 : 1000;
    }
    s->none_polls = 0;
    if (s->phase != SV_IDLE && prof != s->disc_prof) {
        /* Only "no disc" takes a disc out (above). A disc whose profile turns into a PS3 one (a drive that names the disc after it has
         * spun up) is looked at as a PS3 disc. */
        hlog("drive profile with the disc in: %s, was %s", profile_name(prof), profile_name(s->disc_prof));
        if (is_ps3_profile(s->disc_prof) && !is_ps3_profile(prof)) {
            /* TB13.2: a PS3 disc does not turn into another kind: it was taken out (a drive that answers 0x43 when empty, a 4.03 console's) */
            disc_out(s);
            return 1000;
        }
        s->disc_prof = prof;
        if (is_ps3_profile(prof)) {
            if (s->phase == SV_NOT_OURS) s->phase = SV_IDLE;
            else if (s->phase == SV_SETTLE || s->phase == SV_FIND) s->ps3_profile = 1;
        }
    }

    switch (s->phase) {
    case SV_IDLE:
        s->disc_prof = prof;
        s->since_ms = now;
        s->logged_10 = s->logged_40 = 0;
        if (!is_ps3_profile(prof) && !is_plain_profile(prof)) {
            hlog("disc in: %s, not a PS3 disc: left alone", profile_name(prof));
            g_disc_ps3_seen_ms = 0;
            set_kind(kind_of_profile(prof)); /* (version 22) */
            s->phase = SV_NOT_OURS;
            return 3000;
        }
        s->ps3_profile = is_ps3_profile(prof);
        hlog("disc in: %s; %u s for it to settle", profile_name(prof), (unsigned)(s->settle_ms / 1000));
        if (s->ps3_profile) ps3_seen(s, now);
        s->phase = SV_SETTLE;
        return 1000;
    case SV_SETTLE:
        if (now - s->since_ms >= s->settle_ms) {
            s->since_ms = now;
            s->phase = SV_FIND;
            hlog("looking for the disc's files");
        }
        return 1000;
    case SV_FIND: {
        char root[sizeof(s->root)];
        const int found = plat_find_disc_root(root, sizeof(root), 0);
        const uint64_t waited = now - s->since_ms;
        if (found == 2) {
            hlog("the disc has a PS2 game's SYSTEM.CNF: not a PS3 disc, left alone");
            set_kind(DK_PS2); /* (version 22) */
            s->phase = SV_NOT_OURS;
            return 3000;
        }
        if (found != 1 && external(s)) {
            /* version 16: an external drive's disc the PS5 does not mount: its own file table, read from the drive */
            const int t = table_look(s);
            if (t == 1) {
                s->root[0] = 0;
                hlog("PS3 disc in the external drive %s (%s), no mount of it: its files are read from its own table", s->drive.name, s->drive.what);
                handle_disc(s, 1);
                return 2000;
            }
            if (t == 0 || t == 2) {
                hlog("%s: not a PS3 game disc, left alone", t == 2 ? "a PS2 game's disc" : "no PS3_GAME/PARAM.SFO on this disc");
                set_kind(t == 2 ? DK_PS2 : DK_OTHER); /* (version 22) */
                s->phase = SV_NOT_OURS;
                return 3000;
            }
            if (waited >= s->find_other_ms) {
                hlog("the disc in %s does not read after %u s: left alone", s->drive.name, (unsigned)(waited / 1000));
                s->phase = SV_NOT_OURS;
            }
            return 1000;
        }
        if (found != 1) {
            if (!s->logged_10 && waited >= 10000) {
                s->logged_10 = 1;
                hlog("no PS3 files after 10 s; what the system shows:");
                (void)plat_find_disc_root(root, sizeof(root), 1);
            }
            if (!s->logged_40 && waited >= 40000) {
                s->logged_40 = 1;
                hlog("no PS3 files after 40 s; what the system shows:");
                (void)plat_find_disc_root(root, sizeof(root), 1);
            }
            if (waited >= (s->ps3_profile ? s->find_ps3_ms : s->find_other_ms)) {
                if (s->ps3_profile) {
                    hlog("no PS3_GAME/PARAM.SFO under any mount after %u s: the PS5 does not show this disc's files", (unsigned)(waited / 1000));
                    s->st.since = (int64_t)time(NULL);
                    fail(s, "no_files", "");
                } else {
                    hlog("no PS3_GAME/PARAM.SFO on this disc: not a PS3 game disc, left alone");
                    set_kind(DK_OTHER); /* (version 22) */
                    s->phase = SV_NOT_OURS;
                }
            }
            return 1000;
        }
        snprintf(s->root, sizeof(s->root), "%s", root);
        handle_disc(s, 1);
        return 2000;
    }
    case SV_WAIT_KEY:
        return wait_key(s);
    case SV_NOT_OURS:
        return 3000;
    case SV_DONE:
    default:
        return 2000;
    }
}

/* Version 14: whatever the look did, the drive's pass node is closed after it (plat_drive_rest): nothing of ours stays open on the drive
 * between polls. (/dev/cd0 is opened only by a copy, closed when it ends, and by the disc read service, disc_play.c.) */
unsigned disc_service_poll(disc_service *s) {
    s->last_poll_ms = plat_now_ms();
    const unsigned ms = poll_once(s);
    s->woken = 0;
    plat_drive_rest();
    return ms;
}

int disc_service_wake(disc_service *s) {
    if (!s->other_helper || (s->phase != SV_IDLE && s->phase != SV_NOT_OURS)) return 0; /* (only the mount's look: never the drive's) */
    if (plat_now_ms() - s->last_poll_ms < 250) return -1; /* (kept by the caller: taken 250 ms after the last look) */
    s->woken = 1; /* (that look keeps the mount's way: PS5SX2's helper not looked at again in it, so it cannot turn into the drive's) */
    return 1;
}

void disc_service_end(disc_service *s) {
    if (s->speed.level < 0) return;
    if (other_helper(s, plat_now_ms())) return; /* (the drive is not asked while PS5SX2's disc helper runs) */
    plat_drive_use(drive_of(s));
    ds_end(&s->speed);
    plat_drive_rest();
}
