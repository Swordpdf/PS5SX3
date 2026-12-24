/* PS5SX3 Helper: the console calls only helper_main.c makes (helper_ps5.c).
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_HELPER_PS5_H
#define PS5SX3_HELPER_PS5_H

#include <stddef.h>
#include <stdint.h>

/* The rights the drive and the system's launcher calls need, our process's name (HELPER_PROC_NAME), the launcher calls. */
void ps5_helper_init(void);

/* A process's name (kern.proc.pid's ki_comm); 0 when no such process runs. */
int ps5_proc_name(int pid, char *out, size_t max);

/* keep_front.c: the running big app's app ID (sceLncUtilGetAppIdOfRunningBigApp; 0: none or not known), and an app's title ID
 * (sceLncUtilGetAppTitleId: 1, 0 when not known). */
uint32_t ps5_big_app_id(void);
int ps5_app_title(uint32_t app_id, char out[32]);

#endif
