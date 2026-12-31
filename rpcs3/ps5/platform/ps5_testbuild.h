// RPCS3-PS5: the build's name, shown in Settings > System Update and Settings > About, written to boot.log at the start, and shown by a test
// build as a watermark in every game (video/ps5_watermark.cpp). One place to change it.
//
// The updater counts builds by number: every PS5SX3 and every installer already on a console compares latest.json's "number" and "hotfix"
// with its own, so PS5SX3_TEST_BUILD goes up by one for each build that goes out (TB25 = 25) and PS5SX3_TEST_BUILD_HOTFIX names a hotfix
// of it (TB25.1 = 25, 1).
//
// PS5SX3 TB25 (2026-12-07): the names can be versions too (1.0, 1.1, and 1.0.1 for a hotfix): PS5SX3_RELEASE_NAMING 1 shows
// "PS5SX3 1.0" with PS5SX3_VERSION_MAJOR / _MINOR (the number underneath still goes up by one). PS5SX3 1.0 (2026-12-24) is build 27: TB26
// under its new name; PS5SX3 1.10 is build 28, and TB29 is a test build of the work after it. Every tool reads both (the installer from 1.2, publish.py, the triage tools).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#define PS5SX3_TEST_BUILD 29

// A hotfix of that build (TB8.1: 1), 0 for none: the watermark and the session report say "8.1" / "TB8.1".
#define PS5SX3_TEST_BUILD_HOTFIX 1

// 0: a test build ("PS5SX3 TEST BUILD 25", reports "TB25"); 1: a version ("PS5SX3 1.0", reports "v1.0").
#define PS5SX3_RELEASE_NAMING 0

// The version people would see with PS5SX3_RELEASE_NAMING 1: major.minor[.hotfix]
#define PS5SX3_VERSION_MAJOR 1
#define PS5SX3_VERSION_MINOR 10

#define PS5SX3_STR2_(x) #x
#define PS5SX3_STR_(x) PS5SX3_STR2_(x)

// The markers in eboot.bin that tools read (ps5_selfupdate.cpp keeps them in the binary), never shown to anybody:
// - "PS5SX3 TEST BUILD 25" (or "25.1"): every installer since TB10 (tools/ps5/installer/src/app.c) and publish.py read the build number
//   from this exact text up to its end, so it keeps its words;
// - with PS5SX3_RELEASE_NAMING 1 only, "PS5SX3 VERSION 1.0": what the installer (1.2 and later) shows for the installed build, and what
//   publish.py writes as latest.json's "version". A test build has none, and everything shows "TB25".
#if PS5SX3_TEST_BUILD_HOTFIX
#define PS5SX3_TEST_BUILD_TEXT "PS5SX3 TEST BUILD " PS5SX3_STR_(PS5SX3_TEST_BUILD) "." PS5SX3_STR_(PS5SX3_TEST_BUILD_HOTFIX)
#else
#define PS5SX3_TEST_BUILD_TEXT "PS5SX3 TEST BUILD " PS5SX3_STR_(PS5SX3_TEST_BUILD)
#endif

#if PS5SX3_RELEASE_NAMING
// "1.0", or "1.0.1" for a hotfix
#if PS5SX3_TEST_BUILD_HOTFIX
#define PS5SX3_VERSION PS5SX3_STR_(PS5SX3_VERSION_MAJOR) "." PS5SX3_STR_(PS5SX3_VERSION_MINOR) "." PS5SX3_STR_(PS5SX3_TEST_BUILD_HOTFIX)
#else
#define PS5SX3_VERSION PS5SX3_STR_(PS5SX3_VERSION_MAJOR) "." PS5SX3_STR_(PS5SX3_VERSION_MINOR)
#endif
#define PS5SX3_VERSION_TEXT "PS5SX3 " PS5SX3_VERSION
#define PS5SX3_REPORT_PREFIX "v"
#define PS5SX3_VERSION_MARKER "PS5SX3 VERSION " PS5SX3_VERSION
// A release shows no watermark over a game, however it was built: 1.10 went out with one because the CMake option is on by default.
#ifndef PS5SX3_NO_WATERMARK
#define PS5SX3_NO_WATERMARK 1
#endif
#else
// "TB25", or "TB25.1" for a hotfix (Settings > System Update; the session reports)
#if PS5SX3_TEST_BUILD_HOTFIX
#define PS5SX3_VERSION "TB" PS5SX3_STR_(PS5SX3_TEST_BUILD) "." PS5SX3_STR_(PS5SX3_TEST_BUILD_HOTFIX)
#else
#define PS5SX3_VERSION "TB" PS5SX3_STR_(PS5SX3_TEST_BUILD)
#endif
#define PS5SX3_VERSION_TEXT PS5SX3_TEST_BUILD_TEXT
#define PS5SX3_REPORT_PREFIX ""
#define PS5SX3_VERSION_MARKER ""
#endif

// An opt-in variant of the same build ("fast": compiled without the stack protector), so that its watermark, its log and its session
// reports ("TB25fast") tell it apart, and so that it reads its own list of builds (latest-fast.json, written by publish.py --channel
// fast). Empty for the normal build. The fast line's copy of this file is the only source file where the two differ.
#define PS5SX3_TEST_BUILD_VARIANT ""

// What the build shows (watermark, Settings > About > Version, the log's BUILD line): "PS5SX3 TEST BUILD 25" (or "PS5SX3 1.0"), and
// " fast" after it for the fast variant.
#define PS5SX3_TEST_BUILD_LABEL PS5SX3_VERSION_TEXT

// The update list this build reads: latest.json, or latest-<variant>.json.
#define PS5SX3_MANIFEST_NAME "latest.json"

// The build word of the session reports (the logs channel's message lines and the triage tools read it): "TB25", "TB25.1", "TB25fast"
// (with PS5SX3_RELEASE_NAMING 1: "v1.0", "v1.0.1", "v1.0fast").
#define PS5SX3_REPORT_BUILD PS5SX3_REPORT_PREFIX PS5SX3_VERSION PS5SX3_TEST_BUILD_VARIANT

// The line under it, in smaller text: where testers go with their questions and logs.
#include "ps5/platform/ps5_credits.h"
#define PS5SX3_TEST_DISCORD_TEXT PS5SX3_DISCORD_MARK_TEXT
