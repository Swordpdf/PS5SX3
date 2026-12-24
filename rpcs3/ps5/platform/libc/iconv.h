// RPCS3-PS5: <iconv.h> for the PS5 build.
//
// The console's libc has no iconv. RPCS3 uses it in one place, cellL10n's text conversions; this folder is on
// that code's include path in the PS5 build and ps5_iconv.cpp implements it (see there for what it converts).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void* iconv_t;

iconv_t iconv_open(const char* tocode, const char* fromcode);
size_t iconv(iconv_t cd, char** inbuf, size_t* inbytesleft, char** outbuf, size_t* outbytesleft);
int iconv_close(iconv_t cd);

#ifdef __cplusplus
}
#endif
