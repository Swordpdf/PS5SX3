// RPCS3-PS5 (m80): the session logger, the part that sends a report of each run of the title to the testers' relay.
//
// One run of the title (one process, from its start to its end) is a session. When it ends (Exit PS5SX3, a crash, a
// hang, the PS button, a power cut), the logger builds one plain-text report of it from <root>/logs (this session's
// part of boot.log, its RPCS3.log and TTY.log, its hang watch snapshots, its game sessions' logs, the game's settings)
// and POSTs it to the relay (a Cloudflare Worker that puts it in a Discord channel). A report that cannot go out waits
// in the outbox and goes out later.
//
// The same C code runs in three places:
//   - a small resident program the title sends to the console's ELF loader (127.0.0.1:9021) at its start, the way it
//     sends the toast relay (lg_main_payload.c): it watches the title's process, so it can report a run the moment it
//     ends, a crash and the PS button included;
//   - the title itself, when no ELF loader answers: at its next start it reports the runs before it (lg_title.cpp);
//   - a Linux program for the host tests (lg_main_host.c, tools/ps5/host/test-session-logger.sh).
//
// Everything the logger keeps is in <root>/logs, in files whose names start with "logger" (no folder of its own):
//   logger-run.txt (.1, .2)   the title's runs (written and rotated by the title along with RPCS3.log and TTY.log)
//   logger.lock               held (flock) by the logger that runs; a second one leaves
//   logger-state.txt          the runs already reported, and the shelf-only sessions not sent since the last report
//   logger-console-id.txt     a random ID made once (16 hex digits; not a hardware ID)
//   logger-outbox-*.txt/.meta the reports waiting to go out (20 and 60 MB at most: the oldest go first)
//   logger-rejected-*.txt     reports the relay refused (the last 10)
//   logger.log (.1)           what the logger did
// and the switches a tester makes: logger-no-upload (nothing is built or sent), logger-send-shelf-logs (send the
// sessions that only showed the shelf too), logger-tester-name.txt (a name shown with the reports), logger-note.txt (a
// note for the next report, removed once it is in one), logger-upload-url.txt (another relay).
//
// Privacy: config/rpcn.yml is never read into a report (its values are only read to be blanked out wherever they
// appear), and IPv4, IPv6 and MAC addresses are replaced in every line before a report is queued.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LG_VERSION "1.0"
// WIRE VALUE (not a name): the first line of every report. The relay (a Cloudflare Worker) routes a report to its Discord channel by
// exactly these 21 bytes and the log agent's analysers match them. The project is now called PS5SX3 (formerly RPS5S3), but every console, every
// older build and every report waiting in an outbox keeps sending "RPS5S3 session report", so it stays. To change it: make the relay and the
// analysers accept both lines first, ship that, then change this line and the length check below (never take the old line out of them).
#define LG_MAGIC_LINE "RPS5S3 session report"
#ifdef __cplusplus
static_assert(sizeof(LG_MAGIC_LINE) == 22, "the relay matches the first 21 bytes of a report: change the relay with this line");
#else
_Static_assert(sizeof(LG_MAGIC_LINE) == 22, "the relay matches the first 21 bytes of a report: change the relay with this line");
#endif
#define LG_REPORT_MAX (8u << 20)
#define LG_OUTBOX_MAX_FILES 20
#define LG_OUTBOX_MAX_BYTES (60u << 20)
#define LG_REJECTED_KEEP 10
#define LG_POLL_SECONDS 5
#define LG_RUNS 3 // logger-run.txt, .1, .2: as many as RPCS3.log's rotation keeps

// ---- a growing buffer
typedef struct lg_buf
{
	char* p;
	size_t len;
	size_t cap;
	int failed; // an allocation failed: the text is cut there
} lg_buf;

void lg_buf_add(lg_buf* b, const void* data, size_t len);
void lg_buf_str(lg_buf* b, const char* s);
void lg_buf_printf(lg_buf* b, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void lg_buf_free(lg_buf* b);

// ---- files and time (lg_util.c)
long long lg_file_size(const char* path); // -1 when it is not there
long long lg_file_mtime(const char* path); // -1 when it is not there
int lg_exists(const char* path);
// The whole file when it has at most `cap` bytes; otherwise its first `head` bytes, a line saying how much was left out,
// and its last bytes up to `cap`. 0, or -1 when it cannot be read.
int lg_read_capped(const char* path, size_t cap, size_t head, lg_buf* out);
// The file's last `max` bytes (all of it when smaller); *offset gets where they start in the file.
int lg_read_tail(const char* path, size_t max, lg_buf* out, long long* offset);
int lg_write_atomic(const char* path, const void* data, size_t len);
int lg_append(const char* path, const void* data, size_t len);
// The names in `dir` that start with `prefix` and end with `suffix`, sorted; *count gets how many (at most max).
int lg_list(const char* dir, const char* prefix, const char* suffix, char (*names)[128], int max, int* count);
int lg_lock(const char* path); // the descriptor of the held lock; -1 when another holds it (-2: an error)
void lg_unlock(int fd);
long long lg_now(void);
void lg_utc(long long t, char* out, size_t size);   // "2026-10-09 21:49:16"
void lg_stamp(long long t, char* out, size_t size); // "20261009-214916"
void lg_sleep_ms(unsigned ms);
void lg_log(const char* fmt, ...) __attribute__((format(printf, 1, 2))); // a line of logs/logger.log
const char* lg_find_line(const char* text, size_t len, const char* needle); // the first line holding needle
void lg_line_at(const char* text, size_t len, const char* at, char* out, size_t size); // the line `at` is in, trimmed

// ---- the platform (lg_plat_ps5.c, lg_plat_host.c, lg_title.cpp)
int lg_plat_seed(unsigned char* out, unsigned size); // wolfSSL's seed: 0 on success
void lg_plat_notify(const char* text);
int lg_plat_pid_alive(int pid); // 1 alive, 0 gone, -1 cannot tell
long long lg_plat_boot_time(void); // when the console started (Unix time), 0 when it cannot tell
const char* lg_plat_test_env(const char* name); // the host tests' settings; always NULL on the console
void lg_plat_log_line(const char* line); // the title also puts the logger's lines in boot.log

// ---- the ELF loader's program's start: the title writes this into the program's file before it sends it (the program
// cannot see the title's /app0: the title names the places its root may be, and the nonce of its run tells which is it)
#define LG_LAUNCH_MARKER "PS5SX3-SESSION-LOGGER-1"
#define LG_LAUNCH_MAGIC 0x3153474cu // "LGS1"
#define LG_LAUNCH_ROOTS 4

typedef struct lg_launch
{
	char marker[32];
	uint32_t magic;
	uint32_t roots_count;
	char nonce[40];
	char roots[LG_LAUNCH_ROOTS][256];
} lg_launch;

// ---- configuration
typedef struct lg_config
{
	char root[256];       // RPCS3's root, as this process sees it
	char logs[300];       // <root>/logs/
	char relay_url[256];  // the relay, or "" (then reports only wait in the outbox)
	int in_title;         // the title reports the runs before it (no ELF loader)
	int title_pid;        // the title's own pid when in_title (that run is not over)
	long long title_started; // and its start (logger-run.txt's started=), 0: not known. TB13.2: after a restart the title often has the
	                         // same pid as a run before the restart (a kernel panic's run), which then was never reported
} lg_config;

extern lg_config g_lg;

// Sets the root and the relay (the built-in one, or logger-upload-url.txt's; the host tests' environment on the host).
void lg_config_init(const char* root, const char* relay_default, int in_title, int title_pid);
void lg_config_set_title_started(long long started); // the title's run's start (lg_config::title_started)
void lg_path(char* out, size_t size, const char* name); // <logs>/<name>
int lg_switch(const char* name); // the switch file is there

// ---- the title's runs (logger-run.txt, written by the title)
typedef struct lg_run
{
	int index;          // 0: logger-run.txt, 1: logger-run.1.txt, 2: ...
	int pid;
	long long started;  // Unix time
	long long boot;     // the console's start, as the title saw it (0: unknown)
	char nonce[40];     // the title's random word of that run
	char build[200];    // rpcs3::get_verbose_version()
	char title_id[16];  // the title's own ID (PPSA99303)
} lg_run;

int lg_read_run(int index, lg_run* run); // 0, or -1 when that file is not there or not a run

// ---- the report (lg_report.c)
typedef struct lg_report_info
{
	char end[48];        // ok, crash, hang, no-start, killed, no-logs (and "+note")
	char end_line[300];  // the line that says so
	char cause[160];     // for crash and hang: what kind (game-fault, emulation-fatal, console-memory, stall ...); message; compiler; or ""
	char game[200];      // the last game of the session ("BLES01807 Grand Theft Auto V"), or ""
	char build[200];
	int games;           // game sessions in the run
	int problem;         // anything but a normal end
} lg_report_info;

// The report of `run` into `out` (redacted, at most LG_REPORT_MAX). 0, or -1 when nothing could be read at all.
int lg_report_build(const lg_run* run, int shelf_skipped, const char* tester, const char* console_id, const char* note, lg_buf* out,
	lg_report_info* info);

// Replaces IPv4, IPv6 and MAC addresses, and each of `secrets` (strings of 4 characters or more), in place.
void lg_redact(lg_buf* b, const char* const* secrets, int count);

// The de-duplicated summary of a part of RPCS3.log: each distinct warning or error once, with its count (public for the tests).
void lg_log_summary(const char* path, long long from, long long to, lg_buf* out);

// ---- sending (lg_https.c)
typedef struct lg_http_result
{
	int status;          // the HTTP status, or 0 when no answer came
	char error[200];     // what went wrong before an answer
	char body[300];      // the start of the answer's body
} lg_http_result;

int lg_https_post(const char* url, const char* const* headers, int header_count, const char* body, size_t len, lg_http_result* result);
void lg_https_cleanup(void);

// ---- the loop (lg_logger.c)
int lg_scan(int* reported);   // reports the runs that are over and not reported yet; queued reports
int lg_flush(int* retry_later); // sends the outbox; sent reports
void lg_resident(void);       // the ELF loader's program: forever
int lg_run_once(void);        // the title's fallback: the runs before this one, and the outbox, once
int lg_run_over(const lg_run* run); // 1 when that run is over (it can be reported)

#ifdef __cplusplus
}
#endif
