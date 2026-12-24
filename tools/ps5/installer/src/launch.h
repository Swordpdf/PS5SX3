/* PS5SX3 Installer: what PS5SX3 tells the installer when it starts it (Settings > System Update > Check for updates).
 *
 * The installer ELF ships in PS5SX3's folder (/app0/PS5SX3-Installer.elf). PS5SX3 reads it, finds the block below by its
 * marker (the marker, then zeros to the end of the block), fills it in, and streams the ELF to the console's ELF loader
 * (127.0.0.1:9021). The block is how the installer knows that PS5SX3 asked for it (start PS5SX3 again when done), which
 * process to wait for, and which latest.json PS5SX3 read. Sent by hand (a PC's payload sender), the block is empty.
 *
 * The same layout is in rpcs3/ps5/platform/ps5_selfupdate_manifest.h (struct installer_launch_block): change both,
 * and the marker's number, together.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdint.h>

#define INSTALLER_LAUNCH_MARKER "PS5SX3-INSTALLER-LAUNCH-1"
#define INSTALLER_LAUNCH_MAGIC 0x31495850u /* "PXI1" */
#define INSTALLER_LAUNCH_RELAUNCH 1u       /* flags: start PS5SX3 again once the install is done (or there was none) */
#define INSTALLER_LAUNCH_URL 512

typedef struct installer_launch {
  char marker[32];   /* INSTALLER_LAUNCH_MARKER, then zeros */
  uint32_t magic;    /* INSTALLER_LAUNCH_MAGIC once PS5SX3 filled the block; 0 in the file */
  uint32_t size;     /* sizeof(installer_launch) as PS5SX3 knows it */
  uint32_t flags;    /* INSTALLER_LAUNCH_* */
  int32_t app_pid;   /* PS5SX3's process: the installer waits until it is gone */
  int32_t app_build; /* the build PS5SX3 is (TB number and hotfix), for the log */
  int32_t app_hotfix;
  char manifest_url[INSTALLER_LAUNCH_URL]; /* the latest.json PS5SX3 read, or "" for the installer's own */
} installer_launch;

_Static_assert(sizeof(installer_launch) == 568, "the launch block's layout is shared with PS5SX3");
