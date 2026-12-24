/* PS5SX3 Helper, version 23: the console's shutdown watch (after PS5SX2's helper kp.c, 171e). 1 while the console is shutting down, going
 * to rest mode or suspending (the event flag SceSystemStateMgrInfo: SHUTDOWN_ON_GOING, SUSPEND_ON_GOING, MAIN_ON_STANDBY, the way
 * ShadowMount+ reads it), or while the shell's shutdown is in progress (SceSystemStateMgrStatus); 0 otherwise, and 0 when the flags cannot be
 * opened (looked for again every 5 s). The game tiles (game_tile.c) then take no request, write nothing, ask neither the home screen's
 * database nor ShadowMount+ anything, and their worker stops at its next piece. The flags are polled at most every 100 ms, whoever asks;
 * safe from any thread. The host tests give their own (gt_config.quiet).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_SYS_QUIET_H
#define PS5SX3_SYS_QUIET_H

int sys_quiet(void);

#endif
