// PS5SX3 title runtime (rpcs3/ps5/platform/runtime): what a PS5 title needs beside the console's libc and libkernel, written for this port.
//
//   heap/       malloc's memory: dlmalloc 2.8.6 in direct memory (ps5_title_heap.h)
//   threads/    every thread's stack in direct memory (ps5_thread_stacks.h)
//   libc/       the libc functions a title cannot import, or that the console refuses in a title (ps5rt_*.cpp); the link binds each
//               libc name to its ps5rt_ function (bindings.txt, read by tools/ps5/link-title.sh)
//
// The few settings the title gives the runtime at its start are here.
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// The folder getcwd() reports (an absolute path; "/" until set).
void ps5rt_set_cwd(const char* path);

// A folder the title may write to, for open_memstream's backing files (TMPDIR when it is set; "/data" until set).
void ps5rt_set_temp_folder(const char* path);

#ifdef __cplusplus
}
#endif
