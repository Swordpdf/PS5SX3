/* PS5SX3 Installer: a payload ELF for the console's ELF loader, separate from PS5SX3 itself.
 *
 * Every time it is sent to the console it reads latest.json and installs the build it names when that is newer
 * than the installed one (install.c). PS5SX3 sends it itself (Settings > System Update > Check for updates) with
 * the launch block filled in (launch.h): then the installer first waits for PS5SX3 to close, and starts PS5SX3 again
 * when the install is done or there was nothing to install. It can also be sent by hand from a PC like any payload.
 * PS5SX3 has its own session logger: this program keeps and sends no logs but its own installer.log.
 *
 * Switches (files in /data/PS5SX3-Installer): reinstall (install even when up to date; used once), relaunch (start
 * PS5SX3 when done, as when PS5SX3 sends it; used once), manifest-url.txt (another latest.json, for testing).
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "config.h"
#include "fsx.h"
#include "install.h"
#include "launch.h"
#include "log.h"
#include "paths.h"
#include "plat.h"
#include "tls.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Filled in by PS5SX3 in the ELF it sends (launch.h); all zeros but the marker in the file. In .data, never optimized
 * away, and read through volatile: the compiler can't know its bytes change before the program starts. */
__attribute__((used, aligned(16))) volatile installer_launch g_launch = {INSTALLER_LAUNCH_MARKER, 0, 0, 0, 0, 0, 0, ""};

/* 1 when PS5SX3 filled the block in (a copy in *out), 0 when it is the file's own. */
static int read_launch(installer_launch *out) {
  memset(out, 0, sizeof(*out));
  const volatile unsigned char *src = (const volatile unsigned char *)&g_launch;
  unsigned char *dst = (unsigned char *)out;
  for (size_t i = 0; i < sizeof(*out); i++)
    dst[i] = src[i];
  if (out->magic != INSTALLER_LAUNCH_MAGIC)
    return 0;
  if (out->size != sizeof(installer_launch)) {
    log_line("launch block: size %u, this installer knows %zu: ignored", (unsigned)out->size, sizeof(installer_launch));
    return 0;
  }
  out->manifest_url[sizeof(out->manifest_url) - 1] = '\0';
  if (out->manifest_url[0] && strncmp(out->manifest_url, "https://", 8) != 0) {
    log_line("launch block: the latest.json address isn't https://: the usual one is used");
    out->manifest_url[0] = '\0';
  }
  return 1;
}

/* PS5SX3 started the installer and closes itself: waits until its process is gone and the shell no longer has it
 * as the running app. 0 when it is gone, -1 when it is still there after the time allowed. */
static int wait_for_app(pid_t pid) {
  const char *t = plat_test_env("PS5SX3_TEST_EXIT_WAIT");
  const uint64_t limit_ms = (uint64_t)(t ? strtol(t, NULL, 10) : APP_EXIT_WAIT_SECONDS) * 1000u;
  const uint64_t start = mono_ms();
  int told = 0;
  for (;;) {
    const int alive = plat_pid_alive(pid);
    const int shell = plat_app_running();
    if (alive != 1 && shell != 1) {
      log_line("PS5SX3 (pid %d) has closed after %.1f s (process %s, shell %s)", (int)pid,
               (double)(mono_ms() - start) / 1000.0, alive == 0 ? "gone" : "unknown",
               shell == 0 ? "has another app or none" : "can't be asked");
      return 0;
    }
    const uint64_t waited = mono_ms() - start;
    if (waited >= limit_ms)
      return -1;
    if (!told && waited >= 3000) {
      told = 1;
      notify("PS5SX3 Installer: waiting for PS5SX3 to close...");
    }
    sleep_ms(500);
  }
}

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  plat_init();
  if (paths_init() != 0) {
    plat_notify_text("PS5SX3 Installer can't start: a path is too long");
    return 1;
  }
  if (fs_mkdirs(g_p.work, 0777) != 0) {
    char msg[600];
    snprintf(msg, sizeof(msg), "PS5SX3 Installer can't write to /data (%s)", err_get());
    plat_notify_text(msg);
    return 1;
  }
  /* Our folders must be real folders: a link would send our writes and clean-ups somewhere else. */
  {
    const char *const own[] = {g_p.work, g_p.download, g_p.staging, g_p.backup, g_p.rollback, g_p.notes};
    for (size_t i = 0; i < sizeof(own) / sizeof(own[0]); i++) {
      struct stat st;
      if (lstat(own[i], &st) == 0 && !S_ISDIR(st.st_mode)) {
        char msg[PATH_LEN + 160];
        snprintf(msg, sizeof(msg),
                 "PS5SX3 Installer: %s is a link or a file, not a folder. Remove it, then send the installer again.",
                 own[i]);
        plat_notify_text(msg);
        return 1;
      }
    }
  }
  log_line("---- %s %s started (pid %d)", INSTALLER_NAME, INSTALLER_VERSION, (int)getpid());

  installer_launch launch;
  const int from_app = read_launch(&launch);
  int relaunch = from_app && (launch.flags & INSTALLER_LAUNCH_RELAUNCH);
  if (from_app) {
    char build[40];
    if (launch.app_hotfix)
      snprintf(build, sizeof(build), "TB%d.%d", (int)launch.app_build, (int)launch.app_hotfix);
    else
      snprintf(build, sizeof(build), "TB%d", (int)launch.app_build);
    log_line("started by PS5SX3 %s (pid %d), latest.json %s, start it again when done: %s", build,
             (int)launch.app_pid, launch.manifest_url[0] ? launch.manifest_url : "(the usual one)",
             relaunch ? "yes" : "no");
  }
  if (!relaunch && fs_exists(g_p.relaunch)) {
    char used[PATH_LEN + 8];
    snprintf(used, sizeof(used), "%s.used", g_p.relaunch);
    rename(g_p.relaunch, used);
    relaunch = 1;
    log_line("the 'relaunch' switch: PS5SX3 is started when done");
  }

  int rc = INSTALL_FAILED;
  const int tls_ok = tls_global_init() == 0;
  if (!tls_ok) {
    notify("PS5SX3 Installer: %s", err_get());
  } else if (from_app && launch.app_pid > 0 && wait_for_app((pid_t)launch.app_pid) != 0) {
    notify("PS5SX3 didn't close, so nothing was installed: close it, then try the update again");
    log_line("PS5SX3 (pid %d) still runs after the time allowed: no install", (int)launch.app_pid);
  } else {
    rc = install_run(from_app ? launch.manifest_url : "");
  }

  if (relaunch && (rc == INSTALL_DONE || rc == INSTALL_NOTHING)) {
    notify("Starting PS5SX3...");
    char why[200];
    const int lr = plat_launch_app(why, sizeof(why));
    log_line("start PS5SX3: %s%s", why, lr == 0 ? "" : " (failed)");
    if (lr != 0)
      notify("PS5SX3 Installer: PS5SX3 couldn't be started (%s): start it from the home screen", why);
  } else if (relaunch) {
    log_line("PS5SX3 is not started again: the update didn't go through (see above)");
  }

  log_line("---- done (%s)", rc == INSTALL_DONE ? "installed" : rc == INSTALL_NOTHING ? "nothing to install" : "failed");
  if (tls_ok)
    tls_global_free();
  return 0;
}
