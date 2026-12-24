/* PS5SX3 Installer: facts about the installed PS5SX3 app.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stddef.h>
#include <sys/types.h>

/* 1 = PS5SX3 is running, 0 = not, -1 = can't tell. The shell decides when it can be asked (plat_app_running);
 * otherwise the pid PS5SX3 writes at each start (<app>/rpcs3/logs/logger-run.txt, "pid=N"), unless that file is
 * older than the console's last start. *pid_out gets that pid when there is one. */
int app_running(pid_t *pid_out);

/* The build of the installed eboot.bin: its text "PS5SX3 TEST BUILD 9" or "PS5SX3 TEST BUILD 8.1"
 * (rpcs3/ps5/platform/ps5_testbuild.h). 0 when found. */
int app_installed_build(int *number, int *hotfix);

/* Version builds: the version of the installed eboot.bin, its text "PS5SX3 VERSION 1.0" (version builds only; test builds have
 * none). 0 when found; dst is empty otherwise. */
int app_installed_version(char *dst, size_t size);

/* "1.0", "1.0.1": 2 or 3 numbers of 1-4 digits, no leading zero, joined by dots (the title's ps5_selfupdate_manifest.h
 * has the same rule). */
int version_ok(const char *v);

/* <0, 0, >0 as test build (number, hotfix) a is older than, the same as, or newer than b. */
int build_compare(int a_number, int a_hotfix, int b_number, int b_hotfix);

/* "TB9", "TB8.1" */
void build_name(char *dst, size_t size, int number, int hotfix);
