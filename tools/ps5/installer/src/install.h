/* PS5SX3 Installer: install the latest build safely.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

enum {
  INSTALL_DONE = 0,     /* a new build was installed */
  INSTALL_NOTHING = 1,  /* up to date (or newer), or another install is running */
  INSTALL_FAILED = -1,  /* nothing changed, or everything was put back */
};

/* Reads latest.json (manifest_url, or "" for the usual one: manifest-url.txt, then the built-in address) and installs
 * the build it names when it is newer than the installed one. */
int install_run(const char *manifest_url);

/* An install that stopped half-way (power cut, crash) is undone from its journal. Call with the lock held. */
int install_recover(void);
