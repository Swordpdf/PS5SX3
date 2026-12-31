/* PS5SX3 Helper (version 11, PS5SX3 TB15): where its files are when the title moved them, and where a disc copy may go (helper.h).
 *
 *   - The root on a drive: the pointer rpcs3-location.txt in the title's folder names it (rpcs3/ps5/filesystem/ps5_paths.h has its
 *     format: where=, id=, fs=). The helper reads it when the title did not send a root (sent from a PC), and every few seconds while it
 *     runs: a pointer that names another root than its own is a root the title moved, and the helper leaves (the title starts one there).
 *   - The disc copy folder: the title's "Disc copies go to" setting, in <root>/config/disc-copy-folder.txt ("folder=/mnt/usb0/PS3ISO").
 *     The helper copies a PS3 disc there when the folder is one it may write to (helper_copy_dir_allowed), is there, and is not on a FAT32
 *     drive; otherwise it says why (disc-state.txt's error) instead of copying elsewhere.
 *   - The copies: <root>/logs/disc-copies.txt, a line "<TITLE ID> <folder>" for each disc copied (or being copied): a copy that stopped
 *     goes on in its own folder, and a copy that is done is found there, whatever the setting says now.
 *   - PS5SX3's own folder, for the home screen tiles made of it (version 31: helper_title_dir).
 * Plain POSIX: the host tests run it as it is (test-disc-helper-ps5.sh).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "helper.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *g_helper_data_dir;
const char *g_helper_mnt_dir;
const char *g_helper_title_dirs[2] = {HELPER_TITLE_DIR, HELPER_TITLE_MOUNT};

const char *helper_title_dir(void) {
    for (size_t i = 0; i < sizeof(g_helper_title_dirs) / sizeof(g_helper_title_dirs[0]); i++) {
        char p[700];
        struct stat st;
        snprintf(p, sizeof(p), "%s/eboot.bin", g_helper_title_dirs[i]);
        if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) return g_helper_title_dirs[i];
    }
    return g_helper_title_dirs[0];
}

int helper_title_part(const char *name, int is_dir, long long size) {
    static const char *const folders[] = {"Icons", "cheats", "game_configs", "game_configs_wiki", "game_patches", "licenses"};
    if (!is_dir) return size <= (16ll << 20); /* ps5-defaults.yml, the installer, the helper: 2 MB at most */
    for (size_t i = 0; i < sizeof(folders) / sizeof(folders[0]); i++)
        if (!strcmp(name, folders[i])) return 1;
    return 0;
}

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

int helper_flag(const char *name) {
    if (!g_paths.root[0] || !name || !name[0]) return 0;
    char p[700];
    struct stat st;
    static const char *const forms[] = {"%s/flags/%s", "%s/flags/%s.txt", "%s/%s", "%s/%s.txt"};
    for (size_t i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        snprintf(p, sizeof(p), forms[i], g_paths.root, name);
        if (stat(p, &st) == 0) return 1;
    }
    return 0;
}

/* Up to max-1 bytes of a small file, NUL-ended; 1 when it opened. */
static int read_text(const char *path, char *buf, size_t max) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    const size_t n = fread(buf, 1, max - 1, f);
    buf[n] = 0;
    fclose(f);
    return 1;
}

/* The value of "key=" in key=value lines (spaces around both trimmed, '#' lines left out), into out; 1 when found. */
static int value_of(const char *text, const char *key, char *out, size_t max) {
    const size_t klen = strlen(key);
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        size_t a = 0;
        while (a < len && (line[a] == ' ' || line[a] == '\t')) a++;
        if (len - a > klen && line[a] != '#' && !strncmp(line + a, key, klen)) {
            size_t b = a + klen;
            while (b < len && (line[b] == ' ' || line[b] == '\t')) b++;
            if (b < len && line[b] == '=') {
                b++;
                while (b < len && (line[b] == ' ' || line[b] == '\t')) b++;
                size_t e = len;
                while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t' || line[e - 1] == '\r')) e--;
                snprintf(out, max, "%.*s", (int)(e - b), line + b);
                return 1;
            }
        }
        line = end ? end + 1 : NULL;
    }
    return 0;
}

static void strip_slashes(char *p) {
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
}

int hp_clean_abs(const char *path) {
    const size_t n = strlen(path);
    if (n < 2 || n > 1000 || path[0] != '/' || path[n - 1] == '/') return 0;
    for (const char *p = path + 1;;) {
        const char *slash = strchr(p, '/');
        const size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) return 0;
        if (!slash) return 1;
        p = slash + 1;
    }
}

int hp_under(const char *path, const char *dir, int whole) {
    const size_t n = strlen(dir);
    if (n == 0 || strncmp(path, dir, n) != 0) return 0;
    return path[n] == '/' || (whole && path[n] == 0);
}

size_t hp_drive_len(const char *path, const char *mnt) {
    const size_t n = strlen(mnt);
    if (!hp_under(path, mnt, 0)) return 0;
    const char *d = path + n + 1;
    if ((strncmp(d, "usb", 3) == 0 && d[3] >= '0' && d[3] <= '7') || (strncmp(d, "ext", 3) == 0 && d[3] >= '0' && d[3] <= '9'))
        if (d[4] == '/' || d[4] == 0) return n + 5;
    return 0;
}

/* A root on a drive: clean, under a drive, with a part named PS5SX3 below it (as the title's ps5::paths::detail::valid_data_root). */
static int valid_data_root(const char *path, const char *mnt) {
    if (!hp_clean_abs(path)) return 0;
    const size_t d = hp_drive_len(path, mnt);
    if (!d || path[d] != '/') return 0;
    char tail[1100];
    snprintf(tail, sizeof(tail), "%s/", path + d);
    return strstr(tail, "/PS5SX3/") != NULL;
}

/* The id in "<root's parent>/ps5sx3-data.txt", or "". */
static void read_data_id(const char *root, char *out, size_t max) {
    out[0] = 0;
    char file[1100], text[4096];
    snprintf(file, sizeof(file), "%s", root);
    char *slash = strrchr(file, '/');
    if (!slash || slash == file) return;
    snprintf(slash, sizeof(file) - (size_t)(slash - file), "/ps5sx3-data.txt");
    if (read_text(file, text, sizeof(text))) value_of(text, "id", out, max);
}

int helper_root_from_pointer(const char *title_dir, const char *mnt, char *out, size_t max, char *why, size_t why_max) {
    char file[700], text[8192], where[600] = "", id[80] = "";
    snprintf(out, max, "%s/rpcs3", title_dir);
    if (why && why_max) why[0] = 0;
    snprintf(file, sizeof(file), "%s/" HELPER_POINTER_NAME, title_dir);
    if (!read_text(file, text, sizeof(text))) {
        if (why) snprintf(why, why_max, "no %s", file);
        return HP_NO_POINTER;
    }
    value_of(text, "where", where, sizeof(where));
    value_of(text, "id", id, sizeof(id));
    strip_slashes(where);
    if (!where[0] || !strcmp(where, "console")) {
        if (why) snprintf(why, why_max, "%s says the console's storage", file);
        return HP_CONSOLE;
    }
    if (!valid_data_root(where, mnt)) {
        if (why) snprintf(why, why_max, "%s names %s, which is not a drive's PS5SX3 folder: not used", file, where);
        return HP_NO_POINTER;
    }
    char found[600] = "";
    if (is_dir(where)) {
        char there[80];
        read_data_id(where, there, sizeof(there));
        if (!id[0] || !there[0] || !strcmp(there, id)) {
            snprintf(out, max, "%s", where);
            if (why) snprintf(why, why_max, "on a drive, as %s says", file);
            return HP_DRIVE;
        }
    }
    /* the id on another drive (the drive came back on another USB port) */
    if (id[0]) {
        static const char *const drives[] = {"usb0", "usb1", "usb2", "usb3", "usb4", "usb5", "usb6", "usb7", "ext0", "ext1"};
        for (size_t i = 0; i < sizeof(drives) / sizeof(drives[0]) && !found[0]; i++) {
            char cand[600], there[80];
            snprintf(cand, sizeof(cand), "%s/%s/PS5SX3/rpcs3", mnt, drives[i]);
            if (!strcmp(cand, where) || !is_dir(cand)) continue;
            read_data_id(cand, there, sizeof(there));
            if (!strcmp(there, id)) snprintf(found, sizeof(found), "%s", cand);
        }
    }
    if (found[0]) {
        snprintf(out, max, "%s", found);
        if (why) snprintf(why, why_max, "found on another drive by its id (%s names %s)", file, where);
        return HP_DRIVE;
    }
    if (is_dir(where)) {
        snprintf(out, max, "%s", where);
        if (why) snprintf(why, why_max, "on a drive, as %s says (its id is another one's)", file);
        return HP_DRIVE;
    }
    if (why) snprintf(why, why_max, "%s names %s, which is not there (its drive is not connected?)", file, where);
    return HP_MISSING;
}

int helper_root_follows_pointer(const char *title_dir, const char *mnt, const char *root) {
    char own[700];
    snprintf(own, sizeof(own), "%s/rpcs3", title_dir);
    return !strcmp(root, own) || valid_data_root(root, mnt);
}

int helper_copy_dir_allowed(const char *path, const char *root, const char *data_dir, const char *mnt_dir) {
    const char *data = data_dir ? data_dir : "/data";
    const char *mnt = mnt_dir ? mnt_dir : "/mnt";
    if (!hp_clean_abs(path)) return 0;
    if (root && root[0] && hp_under(path, root, 1)) return 1; /* the root's own folders (games/, iso/) */
    if (hp_under(path, data, 0)) return 1;                    /* a folder of the console's storage (not /data itself) */
    const size_t d = hp_drive_len(path, mnt);
    return d && (path[d] == '/' || path[d] == 0);             /* a drive, or a folder of one (TB19.4: the Game folders page offers a whole drive) */
}

int helper_copy_folder(const char *config_file, char *out, size_t max) {
    char text[4096];
    out[0] = 0;
    if (!read_text(config_file, text, sizeof(text)) || !value_of(text, "folder", out, max)) return 0;
    strip_slashes(out);
    return out[0] != 0;
}

int helper_game_folders(const char *file, const char *root, char out[][600], int max) {
    static char text[32768]; /* (the disc service's thread alone reads it) */
    int n = 0;
    if (max <= 0 || !read_text(file, text, sizeof(text))) return 0;
    for (const char *line = text; line && *line && n < max;) {
        const char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        char one[700];
        snprintf(one, sizeof(one), "%.*s", (int)(len < sizeof(one) - 1 ? len : sizeof(one) - 1), line);
        line = end ? end + 1 : NULL;
        char folder[600];
        if (len >= sizeof(one) - 1 || !value_of(one, "folder", folder, sizeof(folder))) continue;
        strip_slashes(folder);
        if (!helper_copy_dir_allowed(folder, root, g_helper_data_dir, g_helper_mnt_dir)) continue;
        int seen = 0;
        for (int i = 0; i < n && !seen; i++) seen = !strcmp(out[i], folder);
        if (!seen) snprintf(out[n++], 600, "%s", folder);
    }
    return n;
}

int helper_copy_record_get(const char *file, const char *id, char *folder, size_t max) {
    char text[65536];
    folder[0] = 0;
    if (!id[0] || !read_text(file, text, sizeof(text))) return 0;
    const size_t idlen = strlen(id);
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len > idlen + 1 && !strncmp(line, id, idlen) && line[idlen] == ' ') {
            snprintf(folder, max, "%.*s", (int)(len - idlen - 1), line + idlen + 1);
            size_t n = strlen(folder);
            while (n && (folder[n - 1] == '\r' || folder[n - 1] == ' ')) folder[--n] = 0;
            return folder[0] != 0;
        }
        line = end ? end + 1 : NULL;
    }
    return 0;
}

int helper_copy_record_set(const char *file, const char *id, const char *folder) {
    char text[65536] = "", out[66000] = "";
    if (!id[0]) return -1;
    read_text(file, text, sizeof(text));
    const size_t idlen = strlen(id);
    size_t at = 0;
    int had = 0;
    for (const char *line = text; line && *line;) {
        const char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len > idlen && !strncmp(line, id, idlen) && line[idlen] == ' ') had = 1;
        else if (len && at + len + 2 < sizeof(out)) {
            memcpy(out + at, line, len);
            at += len;
            out[at++] = '\n';
        }
        line = end ? end + 1 : NULL;
    }
    if (!had && (!folder || !folder[0])) return 0; /* (nothing to remove: the file is not written) */
    if (folder && folder[0]) at += (size_t)snprintf(out + at, sizeof(out) - at, "%s %s\n", id, folder);
    if (at >= sizeof(out)) return -1;
    if (!at) return unlink(file) == 0 || errno == ENOENT ? 0 : -1;
    char tmp[700];
    snprintf(tmp, sizeof(tmp), "%s.tmp", file);
    FILE *f = fopen(tmp, "w");
    if (!f) return -1;
    const int ok = fwrite(out, 1, at, f) == at;
    if (fclose(f) != 0 || !ok || rename(tmp, file) != 0) {
        unlink(tmp);
        return -1;
    }
    chmod(file, 0666);
    return 0;
}
