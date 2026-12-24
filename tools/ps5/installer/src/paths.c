/* PS5SX3 Installer: every file and folder it uses.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "paths.h"

#include "config.h"
#include "fsx.h"
#include "plat.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

paths_t g_p;

/* The value of "key=" in a pointer's or an id file's key=value lines (spaces trimmed, '#' lines left out), into out; 1 when found. */
static int value_of(const char *text, const char *key, char *out, size_t max) {
  const size_t klen = strlen(key);
  for (const char *line = text; line && *line;) {
    const char *end = strchr(line, '\n');
    size_t len = end ? (size_t)(end - line) : strlen(line);
    while (len && (line[len - 1] == '\r' || line[len - 1] == ' ' || line[len - 1] == '\t'))
      len--;
    size_t a = 0;
    while (a < len && (line[a] == ' ' || line[a] == '\t'))
      a++;
    if (line[a] != '#' && len - a > klen && !strncmp(line + a, key, klen)) {
      size_t b = a + klen;
      while (b < len && line[b] == ' ')
        b++;
      if (b < len && line[b] == '=') {
        b++;
        while (b < len && line[b] == ' ')
          b++;
        snprintf(out, max, "%.*s", (int)(len - b), line + b);
        return 1;
      }
    }
    line = end ? end + 1 : NULL;
  }
  return 0;
}

static int read_value(const char *file, const char *key, char *out, size_t max) {
  sbuf b;
  sb_init(&b);
  out[0] = 0;
  const int ok = fs_read_file(file, 65536, &b) == 0 && b.data && value_of(b.data, key, out, max);
  sb_free(&b);
  return ok;
}

/* A drive's PS5SX3 data folder: /mnt/usb0-7 or /mnt/ext0-1, a part named PS5SX3 below it, no "..". */
static int drive_root(const char *where) {
  if (strncmp(where, "/mnt/", 5) != 0 || strstr(where, "/../") || strstr(where, "/./") || !strstr(where, "/PS5SX3/"))
    return 0;
  const char *d = where + 5;
  return ((!strncmp(d, "usb", 3) && d[3] >= '0' && d[3] <= '7') || (!strncmp(d, "ext", 3) && (d[3] == '0' || d[3] == '1'))) && d[4] == '/';
}

/* PS5SX3 TB15: the person's data (RPCS3's root) may be on a drive: the pointer rpcs3-location.txt next to eboot.bin names it
 * (rpcs3/ps5/filesystem/ps5_paths.h: where=, id=). Its folder, or the one with its id on another drive, is app_user then. The installer only
 * reads PS5SX3's pid file there; it never writes anything on the drive, nor the pointer. */
static void follow_pointer(void) {
  char file[PATH_LEN], where[PATH_LEN], id[128] = "", dir[PATH_LEN];
  if (path_join(file, sizeof(file), g_p.app, "rpcs3-location.txt") != 0 || !read_value(file, "where", where, sizeof(where)))
    return;
  size_t n = strlen(where);
  while (n > 1 && where[n - 1] == '/')
    where[--n] = 0;
  if (!strcmp(where, "console") || !drive_root(where))
    return;
  read_value(file, "id", id, sizeof(id));
  snprintf(dir, sizeof(dir), "%s%s", plat_root(), where);
  if (!fs_is_dir(dir) && id[0]) {
    static const char *const drives[] = {"usb0", "usb1", "usb2", "usb3", "usb4", "usb5", "usb6", "usb7", "ext0", "ext1"};
    for (size_t i = 0; i < sizeof(drives) / sizeof(drives[0]); i++) {
      char cand[PATH_LEN], idf[PATH_LEN], there[128];
      snprintf(cand, sizeof(cand), "%s/mnt/%s/PS5SX3/rpcs3", plat_root(), drives[i]);
      snprintf(idf, sizeof(idf), "%s/mnt/%s/PS5SX3/ps5sx3-data.txt", plat_root(), drives[i]);
      if (fs_is_dir(cand) && read_value(idf, "id", there, sizeof(there)) && !strcmp(there, id)) {
        snprintf(dir, sizeof(dir), "%s", cand);
        break;
      }
    }
  }
  if (!fs_is_dir(dir))
    return; /* (its drive is not connected: PS5SX3 runs from the console's folder then, as it does) */
  snprintf(g_p.app_user, sizeof(g_p.app_user), "%s", dir);
  path_join(g_p.app_run, PATH_LEN, g_p.app_user, "logs/logger-run.txt");
}

static int root_join(char *dst, const char *logical) {
  const int n = snprintf(dst, PATH_LEN, "%s%s", plat_root(), logical);
  if (n < 0 || n >= PATH_LEN) {
    err_set("path too long: %s", logical);
    return -1;
  }
  return 0;
}

static int work_join(char *dst, const char *name) { return path_join(dst, PATH_LEN, g_p.work, name); }

int paths_init(void) {
  memset(&g_p, 0, sizeof(g_p));
  if (root_join(g_p.data, P_DATA) || root_join(g_p.app, P_APP) || root_join(g_p.work, P_WORK) ||
      path_join(g_p.app_user, PATH_LEN, g_p.app, APP_USER_DIR) ||
      path_join(g_p.app_run, PATH_LEN, g_p.app_user, "logs/logger-run.txt"))
    return -1;
  follow_pointer();
  if (work_join(g_p.log, "installer.log") || work_join(g_p.install_lock, "install.lock") ||
      work_join(g_p.journal, "journal.txt") || work_join(g_p.manifest, "manifest.txt") ||
      work_join(g_p.installed, "installed.txt") || work_join(g_p.download, "download") ||
      work_join(g_p.staging, "staging") || work_join(g_p.backup, "backup") || work_join(g_p.rollback, "rollback") ||
      work_join(g_p.notes, "release-notes") || work_join(g_p.reinstall, "reinstall") ||
      work_join(g_p.relaunch, "relaunch") || work_join(g_p.manifest_url, "manifest-url.txt"))
    return -1;
  return 0;
}
