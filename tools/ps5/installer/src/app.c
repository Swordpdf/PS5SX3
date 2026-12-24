/* PS5SX3 Installer: facts about the installed PS5SX3 app.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "app.h"

#include "fsx.h"
#include "paths.h"
#include "plat.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int app_running(pid_t *pid_out) {
  if (pid_out)
    *pid_out = 0;
  const int shell = plat_app_running();
  /* PS5SX3 writes "pid=N" into logs/logger-run.txt at each start (ps5_session_report.cpp); the file stays. */
  long pid = 0;
  time_t mt = 0;
  sbuf b;
  sb_init(&b);
  if (fs_read_file(g_p.app_run, 4096, &b) == 0) {
    const char *p = b.data ? b.data : "";
    for (const char *line = p; *line;) {
      if (!strncmp(line, "pid=", 4)) {
        char *end = NULL;
        pid = strtol(line + 4, &end, 10);
        if (end == line + 4 || pid <= 0 || pid > 0x7fffffff)
          pid = 0;
        break;
      }
      const char *nl = strchr(line, '\n');
      if (!nl)
        break;
      line = nl + 1;
    }
    mt = fs_mtime(g_p.app_run);
  } else if (shell < 0 && fs_exists(g_p.app_run)) {
    sb_free(&b);
    return -1;
  }
  sb_free(&b);
  /* One written before the PS5 last started names a process of an earlier boot, and its number may now belong to
   * something else. */
  const time_t boot = plat_boot_time();
  if (pid > 0 && boot > 0 && mt > 0 && mt + 5 < boot)
    pid = 0;
  if (pid_out)
    *pid_out = (pid_t)pid;
  if (shell >= 0)
    return shell;
  return pid > 0 ? plat_pid_alive((pid_t)pid) : 0;
}

/* Reads the installed eboot.bin for the C string that starts with `marker` and that `take` accepts (it gets the text
 * after the marker and the end of what is in memory; 0 = taken). 0 when one was taken. */
static int scan_eboot(const char *marker, int (*take)(const char *s, const char *end, void *ctx), void *ctx) {
  char path[PATH_LEN];
  if (path_join(path, sizeof(path), g_p.app, "eboot.bin") != 0)
    return -1;
  const int fd = open(path, O_RDONLY);
  if (fd < 0)
    return -1;
  const size_t ml = strlen(marker);
  static char buf[(1 << 20) + 128];
  size_t keep = 0;
  int found = -1;
  for (;;) {
    const ssize_t r = read(fd, buf + keep, (1 << 20));
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      break;
    const size_t have = keep + (size_t)r;
    size_t from = 0;
    const char *hit;
    while (found != 0 && (hit = mem_find(buf + from, have - from, marker, ml)) != NULL) {
      if (take(hit + ml, buf + have, ctx) == 0)
        found = 0;
      from = (size_t)(hit - buf) + 1;
    }
    if (found == 0)
      break;
    /* keep the end in case the text straddles two reads */
    keep = have < 128 ? have : 128;
    memmove(buf, buf + have - keep, keep);
  }
  close(fd);
  return found;
}

struct build_ctx {
  int *number, *hotfix;
};

/* "9" or "8.1", then the end of the C string */
static int take_build(const char *s, const char *end, void *ctx) {
  struct build_ctx *b = ctx;
  long n = 0, h = 0;
  int digits = 0, hdigits = 0;
  const char *c = s;
  while (c < end && isdigit((unsigned char)*c) && digits < 6) {
    n = n * 10 + (*c - '0');
    c++;
    digits++;
  }
  if (digits && c < end && *c == '.') {
    c++;
    while (c < end && isdigit((unsigned char)*c) && hdigits < 6) {
      h = h * 10 + (*c - '0');
      c++;
      hdigits++;
    }
    if (!hdigits)
      digits = 0;
  }
  if (!digits || c >= end || *c != '\0')
    return -1;
  *b->number = (int)n;
  *b->hotfix = (int)h;
  return 0;
}

int app_installed_build(int *number, int *hotfix) {
  struct build_ctx b = {number, hotfix};
  return scan_eboot("PS5SX3 TEST BUILD ", take_build, &b);
}

struct version_ctx {
  char *dst;
  size_t size;
};

/* "1.0" or "1.0.1", then the end of the C string */
static int take_version(const char *s, const char *end, void *ctx) {
  struct version_ctx *v = ctx;
  const char *c = s;
  while (c < end && c - s < 16 && (isdigit((unsigned char)*c) || *c == '.'))
    c++;
  if (c == s || c >= end || *c != '\0' || (size_t)(c - s) >= v->size)
    return -1;
  char text[17];
  memcpy(text, s, (size_t)(c - s));
  text[c - s] = '\0';
  if (!version_ok(text))
    return -1;
  str_copy(v->dst, v->size, text);
  return 0;
}

int app_installed_version(char *dst, size_t size) {
  if (size)
    dst[0] = '\0';
  struct version_ctx v = {dst, size};
  return scan_eboot("PS5SX3 VERSION ", take_version, &v);
}

int version_ok(const char *v) {
  int parts = 0;
  const char *p = v;
  for (;;) {
    const char *from = p;
    while (isdigit((unsigned char)*p))
      p++;
    if (p == from || p - from > 4 || (*from == '0' && p - from > 1))
      return 0;
    parts++;
    if (*p == '\0')
      return parts >= 2 && parts <= 3;
    if (*p != '.' || parts == 3)
      return 0;
    p++;
  }
}

int build_compare(int a_number, int a_hotfix, int b_number, int b_hotfix) {
  if (a_number != b_number)
    return a_number < b_number ? -1 : 1;
  if (a_hotfix != b_hotfix)
    return a_hotfix < b_hotfix ? -1 : 1;
  return 0;
}

void build_name(char *dst, size_t size, int number, int hotfix) {
  if (hotfix)
    snprintf(dst, size, "TB%d.%d", number, hotfix);
  else
    snprintf(dst, size, "TB%d", number);
}
