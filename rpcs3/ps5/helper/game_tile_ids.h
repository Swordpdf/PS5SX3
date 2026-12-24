/* PS5SX3 Helper, version 23: the game tiles' title IDs (game_tile.h), shared by disc_tile.c and game_tile.c. The title mirrors these numbers
 * in rpcs3/ps5/launcher/ps5_launcher_hometile.h: they must match.
 *
 * The reserved range is PPSA99340-PPSA99389; 99340 and 99389 are spares and never used. The tiles take PPSA99341-PPSA99388 (48 IDs, a ring:
 * the home screen keeps a title's picture by its ID, so a freed ID is used again last). PS5SX2 uses 99203, 99230-38, 99251-60, 99261-90 and
 * 99299; PS5SX3 is 99303, its disc tiles 99331-34, ShadowMount+'s busy probe 99339.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_GAME_TILE_IDS_H
#define PS5SX3_GAME_TILE_IDS_H

#include <string.h>

#define GT_ID_FIRST 41
#define GT_ID_LAST 88
#define GT_NIDS 48
#define GT_MAX_TILES 16

/* 1 when `t` (9 characters at least) is one of the game tiles' title IDs (PPSA99341-PPSA99388). */
static inline int gt_is_tile_id(const char *t) {
    if (!t || strncmp(t, "PPSA993", 7) != 0 || t[7] < '0' || t[7] > '9' || t[8] < '0' || t[8] > '9') return 0;
    int n = (t[7] - '0') * 10 + (t[8] - '0');
    return n >= GT_ID_FIRST && n <= GT_ID_LAST;
}

#endif
