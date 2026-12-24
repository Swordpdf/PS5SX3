/* PS5SX3 Installer: fixed names and limits.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#define INSTALLER_NAME "PS5SX3 Installer"
#define INSTALLER_VERSION "1.2"
#define INSTALLER_UA "PS5SX3-Installer/" INSTALLER_VERSION

/* Where builds are announced: latest.json, served by the update Worker (tools/ps5/update-worker) from Workers KV.
 * `make ps5 MANIFEST_URL=...` builds another address in; /data/PS5SX3-Installer/manifest-url.txt overrides it on one
 * console, and so does the address PS5SX3 hands over when it starts the installer (launch.h). */
#ifndef MANIFEST_URL_DEFAULT
#define MANIFEST_URL_DEFAULT "https://ps5sx3-updates.ps5sx2.workers.dev/latest.json"
#endif

#define TITLE_ID "PPSA99303"

/* Logical paths; plat_root() is put in front of them (empty on the PS5, a test folder on the host). */
#define P_DATA "/data"
#define P_APP "/data/homebrew/" TITLE_ID
#define P_WORK "/data/PS5SX3-Installer"

/* The person's own folder inside the app folder: RPCS3's root (games, saves, configuration, logs). A zip that holds
 * it, or another file that belongs to one console, is refused; nothing under it is ever written, moved or deleted. (PS5SX3 TB15: the root may
 * be on a drive, named by rpcs3-location.txt in the app folder: paths.c reads PS5SX3's pid file there, and nothing else.) */
#define APP_USER_DIR "rpcs3"

/* Limits for what we accept. */
#define MAX_MANIFEST_BYTES (64u << 10)
#define MAX_ZIP_BYTES (1024ull << 20)
#define MAX_UNZIPPED_BYTES (2048ull << 20)
#define MAX_ZIP_ENTRIES 20000
#define MAX_ENTRY_NAME 512
#define MIN_FREE_MARGIN (64ull << 20)
#define MAX_REDIRECTS 5

/* PS5SX3 started the installer and closes itself: how long the installer waits for it to be gone. */
#define APP_EXIT_WAIT_SECONDS 90
