/* PS5SX3 Installer: its own log (/data/PS5SX3-Installer/installer.log) and the notifications.
 *
 * From the PS5SX2 Installer 1.3 (Swordpdf/PS5SX2, ps5/installer, by swordpdf), adapted for PS5SX3.
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* A notification on the PS5, also written to the log. */
void notify(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
