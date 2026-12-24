/* PS5SX3 Installer: reading the release zip (miniz), with strict checks on every entry.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3: a test build's zip
 * has no folder around everything (PPSA99303/... and the texts at its top, as tools/ps5's packaging writes it).
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
  unsigned index;
  char *name;      /* as in the zip, without a trailing '/' */
  const char *rel; /* the same ("PPSA99303/eboot.bin", "README-SETUP.txt") */
  int is_dir;
  uint64_t size;
} zentry;

typedef struct zarch zarch;

/* Opens and checks the whole zip: no absolute paths, no "..", no links, no duplicates, no file that is also a folder,
 * no encryption, sizes within limits. NULL on error (err_get()). */
zarch *zip_open_checked(const char *path);
void zip_close(zarch *z);
size_t zip_count(const zarch *z);
const zentry *zip_entry(const zarch *z, size_t i);
uint64_t zip_total_size(const zarch *z);
/* Extracts one file to dest (created, CRC-32 checked by miniz, fsync'ed); 0 on success. */
int zip_extract(zarch *z, const zentry *e, const char *dest);
