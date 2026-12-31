/* PS5SX3 Helper: logs/disc-state.txt (see disc_state.h).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "disc_state.h"
#include "helper.h"

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *disc_state_name(disc_state_kind k) {
    switch (k) {
    case DS_DETECTED: return "detected";
    case DS_COPYING: return "copying";
    case DS_DECRYPTING: return "decrypting";
    case DS_NEEDS_KEY: return "needs_key";
    case DS_READY: return "ready";
    case DS_ERROR: return "error";
    case DS_CHOOSE: return "choose";
    case DS_NONE:
    default: return "none";
    }
}

/* A value on one line: line breaks (and other control characters) become spaces. */
static void put(FILE *f, const char *key, const char *value) {
    fprintf(f, "%s=", key);
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) fputc(*p < 0x20 || *p == 0x7f ? ' ' : *p, f);
    fputc('\n', f);
}

void disc_rate_reset(disc_rate *r, uint64_t now_ms, uint64_t bytes) {
    memset(r, 0, sizeof(*r));
    r->start_ms = now_ms;
    r->start_bytes = bytes;
    r->t_ms[0] = now_ms;
    r->bytes[0] = bytes;
    r->n = 1;
}

void disc_rate_sample(disc_rate *r, uint64_t now_ms, uint64_t bytes, uint64_t total, uint64_t *rate_bs, int64_t *eta_s) {
    *rate_bs = 0;
    *eta_s = -1;
    if (r->n == 0 || bytes < r->bytes[r->head] || now_ms < r->t_ms[r->head]) disc_rate_reset(r, now_ms, bytes); /* (went back: a new run) */
    if (now_ms != r->t_ms[r->head]) {
        r->head = (r->head + 1) % DISC_RATE_SAMPLES;
        r->t_ms[r->head] = now_ms;
        r->bytes[r->head] = bytes;
        if (r->n < DISC_RATE_SAMPLES) r->n++;
    }
    /* the window's oldest sample: the newest one at least DISC_RATE_WINDOW_MS old, or the oldest one kept */
    int old = r->head;
    for (int k = 1; k < r->n; k++) {
        old = (r->head - k + DISC_RATE_SAMPLES) % DISC_RATE_SAMPLES;
        if (now_ms - r->t_ms[old] >= DISC_RATE_WINDOW_MS) break;
    }
    if (old != r->head && now_ms > r->t_ms[old]) *rate_bs = (bytes - r->bytes[old]) * 1000 / (now_ms - r->t_ms[old]);
    const uint64_t ran = now_ms - r->start_ms;
    if (ran >= DISC_RATE_ETA_AFTER_MS && bytes > r->start_bytes) {
        const uint64_t avg = (bytes - r->start_bytes) * 1000 / ran; /* bytes a second, over this run */
        if (avg) *eta_s = total > bytes ? (int64_t)((total - bytes + avg - 1) / avg) : 0;
    }
}

int disc_state_write(const char *path, const disc_status *st, int64_t now) {
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fprintf(f, "format=1\n");
    put(f, "state", disc_state_name(st->state));
    if (st->state != DS_NONE) {
        put(f, "title", st->title);
        put(f, "id", st->id);
        put(f, "folder", st->folder);
        if (st->launch[0]) put(f, "launch", st->launch);
        if (st->state == DS_COPYING || st->state == DS_DECRYPTING) {
            fprintf(f, "done=%llu\ntotal=%llu\npercent=%d\n", (unsigned long long)st->done, (unsigned long long)st->total, st->percent);
            if (st->rate_bs) fprintf(f, "rate_kbs=%llu\n", (unsigned long long)(st->rate_bs / 1000));
            if (st->eta_s >= 0) fprintf(f, "eta_s=%lld\n", (long long)st->eta_s);
            if (st->state == DS_COPYING && st->slow[0]) put(f, "slow", st->slow);
        }
        put(f, "key_name", st->key_name);
        put(f, "key_alt", st->key_alt);
        put(f, "games_dir", st->games_dir);
        if (st->state == DS_CHOOSE) /* version 13: the disc's size, and what a copy would need where it would go */
            fprintf(f, "total=%llu\nneeded=%llu\nfree=%llu\n", (unsigned long long)st->total, (unsigned long long)st->needed,
                    (unsigned long long)st->free_bytes);
        if (st->state == DS_CHOOSE && st->key_used[0]) put(f, "key_used", st->key_used); /* version 13: the key found (encrypted) */
        if (st->state == DS_NEEDS_KEY && st->asking) fputs("ask=1\n", f);
        if (st->key_any && (st->state == DS_NEEDS_KEY || (st->state == DS_ERROR && !strncmp(st->error, "key_", 4)))) fputs("key_any=1\n", f); /* version 32 */
        if (st->state == DS_ERROR) {
            put(f, "error", st->error);
            if (st->needed) fprintf(f, "needed=%llu\nfree=%llu\n", (unsigned long long)st->needed, (unsigned long long)st->free_bytes);
        }
        if (st->detail[0]) put(f, "detail", st->detail);
        if (st->play && st->state == DS_READY) fputs("source=disc\n", f);
        if (st->mode[0]) put(f, "mode", st->mode); /* TB18.1 */
        if (st->copied) fputs("copied=1\n", f);
        if (st->choice_at) fprintf(f, "choice_at=%llu\n", (unsigned long long)st->choice_at);
        if (st->drive[0]) { /* version 16 */
            put(f, "drive", st->drive);
            if (st->drive_name[0]) put(f, "drive_name", st->drive_name);
        }
        fprintf(f, "since=%lld\n", (long long)st->since);
    }
    fprintf(f, "updated=%lld\nhelper=%d\n", (long long)now, HELPER_VERSION);
    const int bad = ferror(f);
    if (fclose(f) != 0 || bad) { unlink(tmp); return -1; }
    chmod(tmp, 0666);
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}

/* ---- TB18.1: logs/disc-choice.txt (disc_state.h) ---- */
const char *disc_choice_name(int choice) {
    switch (choice) {
    case DISC_CHOICE_PLAY: return "play";
    case DISC_CHOICE_COPY: return "copy";
    case DISC_CHOICE_AGAIN: return "again";
    default: return "none";
    }
}

/* A whole number of digits only (1 when it is one). */
static int choice_num(const char *v, uint64_t *out) {
    uint64_t n = 0;
    if (!*v) return 0;
    for (; *v; v++) {
        if (*v < '0' || *v > '9' || n > (UINT64_MAX - 9) / 10) return 0;
        n = n * 10 + (uint64_t)(*v - '0');
    }
    *out = n;
    return 1;
}

int disc_choice_read(const char *path, const char *id, int64_t since, uint64_t *at) {
    if (at) *at = 0;
    if (!path || !id || !id[0]) return DISC_CHOICE_NONE;
    FILE *f = fopen(path, "r");
    if (!f) return DISC_CHOICE_NONE;
    char line[256], fid[64] = "";
    uint64_t fsince = 0, fat = 0, n = 0;
    int has_since = 0, choice = DISC_CHOICE_NONE;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        const char *k = line, *v = eq + 1;
        if (!strcmp(k, "id")) snprintf(fid, sizeof(fid), "%s", v);
        else if (!strcmp(k, "since")) has_since = choice_num(v, &fsince);
        else if (!strcmp(k, "at")) fat = choice_num(v, &n) ? n : 0;
        else if (!strcmp(k, "choice"))
            choice = !strcmp(v, "play") ? DISC_CHOICE_PLAY : !strcmp(v, "copy") ? DISC_CHOICE_COPY : !strcmp(v, "again") ? DISC_CHOICE_AGAIN : DISC_CHOICE_NONE;
    }
    fclose(f);
    if (choice == DISC_CHOICE_NONE || strcmp(fid, id) != 0 || !has_since || since < 0 || fsince != (uint64_t)since) return DISC_CHOICE_NONE;
    if (at) *at = fat ? fat : 1;
    return choice;
}

int disc_choice_write(const char *path, const char *id, int64_t since, int choice, uint64_t at) {
    if (!path || !id || !id[0] || choice < DISC_CHOICE_PLAY || choice > DISC_CHOICE_AGAIN) return -1;
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    fputs("# PS5SX3: the choice for the PS3 disc in the drive, for this time it is in (the shelf's disc item, or its home screen tile)\n", f);
    put(f, "id", id);
    fprintf(f, "since=%lld\nchoice=%s\nat=%llu\n", (long long)since, disc_choice_name(choice), (unsigned long long)(at ? at : 1));
    const int bad = ferror(f);
    if (fclose(f) != 0 || bad) { unlink(tmp); return -1; }
    chmod(tmp, 0666);
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}
