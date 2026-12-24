/* PS5SX3 Installer: every file and folder it uses, with plat_root() in front.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#define PATH_LEN 1024

typedef struct {
  char data[PATH_LEN];     /* /data */
  char app[PATH_LEN];      /* /data/homebrew/PPSA99303: the app (eboot.bin, sce_sys, ...) */
  char app_user[PATH_LEN]; /* /data/homebrew/PPSA99303/rpcs3, or (TB15) the drive's folder rpcs3-location.txt names: the person's games, saves
                             and settings (never touched) */
  char work[PATH_LEN];     /* /data/PS5SX3-Installer: everything of ours */

  char log[PATH_LEN];          /* installer.log */
  char install_lock[PATH_LEN]; /* install.lock (one install at a time) */
  char journal[PATH_LEN];      /* journal.txt: an install in progress */
  char manifest[PATH_LEN];     /* manifest.txt: the files we installed, with SHA-256 */
  char installed[PATH_LEN];    /* installed.txt: the last install */
  char download[PATH_LEN];     /* download/ */
  char staging[PATH_LEN];      /* staging/ */
  char backup[PATH_LEN];       /* backup/<time>_before_<build>/: the files an install replaced or retired */
  char rollback[PATH_LEN];     /* rollback/: new files taken out again by an undo, and old journals */
  char notes[PATH_LEN];        /* release-notes/<build>/ */
  char app_run[PATH_LEN];      /* <app_user>/logs/logger-run.txt: PS5SX3's pid, written at each of its starts */

  /* Switches (files the person creates) */
  char reinstall[PATH_LEN];    /* reinstall: install even if up to date (used once) */
  char relaunch[PATH_LEN];     /* relaunch: start PS5SX3 when done, as when PS5SX3 started the installer (used once) */
  char manifest_url[PATH_LEN]; /* manifest-url.txt: another latest.json (testing) */
} paths_t;

extern paths_t g_p;

int paths_init(void);
