/* PS5SX3 Installer: the latest build as latest.json announces it, and its download.
 *
 *   {"build": "TB10", "number": 10, "hotfix": 0, "zip": "https://...", "size": 61234567, "sha256": "<64 hex>",
 *    "notes": "...", "version": "1.0"}
 *
 * Version builds: "version" is the name people see; a version that isn't digits and dots is left out (the build is shown).
 *
 * The update Worker (tools/ps5/update-worker) serves it; tools/ps5/update-worker/publish.py writes it after checking
 * that the zip's address really gives those bytes. The zip may be anywhere with a direct HTTPS download (GitHub release
 * assets, Dropbox with ?dl=1): redirects are followed to https:// addresses only, at most MAX_REDIRECTS of them, and a
 * download whose size or SHA-256 isn't the manifest's is refused.
 *
 * From the PS5SX2 Installer 1.3's github.h (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
  char build[33];       /* "TB10", "TB10.1": TB<number>[.<hotfix>] (a version build too: the number every installer compares) */
  char version[17];     /* "1.0", "1.0.1": what people see (version builds); empty when latest.json has none */
  char shown[33];       /* the version, or the build (test builds): what the messages name */
  int number;           /* 10 */
  int hotfix;           /* 0 (none), 1, ... */
  char zip_url[2048];   /* https:// */
  char zip_name[201];   /* the file's name in the download folder: "PS5SX3-TB10.zip" */
  long long zip_size;
  char zip_sha256[65];  /* lowercase hex */
  char notes[1024];     /* printable ASCII ("?" for other characters), may be empty */
  char source[1100];    /* where latest.json came from (for the log) */
} release_info;

/* Reads latest.json from `url`; 0 = found; -1 = err_get() has a sentence for the person. */
int manifest_fetch(const char *url, release_info *out);

/* The checks of manifest_fetch on a document already read (public for the tests' sake). */
int manifest_parse(const char *text, size_t len, release_info *out);

typedef void (*dl_progress_fn)(void *ctx, uint64_t got, uint64_t total);

/* Downloads the zip to dest (via dest.part), checks its size and SHA-256; 0 on success. */
int manifest_download(const release_info *rel, const char *dest, dl_progress_fn progress, void *ctx);
