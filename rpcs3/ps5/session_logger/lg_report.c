// RPCS3-PS5 (m80): the report of one run of the title (see lg.h).
//
// The run's files: the title writes logger-run.txt at its start (pid, start time, a random nonce, the build) and keeps
// the two before as logger-run.1.txt and logger-run.2.txt, rotated with RPCS3.log and TTY.log: the run in
// logger-run.N.txt has its RPCS3.log in RPCS3.N.log. Each start appends to boot.log: the run's
// part starts at the "==== RPCS3-PS5 session ====" header before the line "[RPCS3-PS5][REPORT] this run: pid P, nonce
// N" and ends at the next header. PS5SX3 (2026-11-22): a start that finds boot.log at 4 MiB or more makes it boot.old.log
// and carries its last sessions over (ps5_log.cpp), so a run not in boot.log is looked for in boot.old.log. hang.log likewise has one block per run, from "==== hang watch on (a new run of the
// title, pid P)". The game sessions of the run are the logs/sessions/ files whose names fall within the run.
//
// How a run ended, the most serious first:
//   crash     a [CRASH] or [FATAL] report, a game that hit a fatal error, or an exit status other than 0
//   hang      a hang watch snapshot (frames stopped, or the log's lock held) during the run
//   no-start  a game did not boot
//   killed    no "leaving the title" line: closed from the PS button, killed, or the power went
//   ok        "leaving the title (status 0)"
//   no-logs   nothing of the run was found
// with "+note" when the tester left a note (logger-note.txt).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "lg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BOOT_SEARCH (48u << 20)   // boot.log's last 48 MB are searched for the run
#define BOOT_CAP (2u << 20)       // the run's part of boot.log in the report
#define BOOT_HEAD (512u << 10)
#define RPCS3_HEAD (512u << 10)   // RPCS3.log: its start (version, settings, the game's boot) ...
#define RPCS3_TAIL (2u << 20)     // ... its end ...
#define RPCS3_WHOLE (3u << 20)    // ... (or all of it when it is this small), and a summary of what is between
#define SUMMARY_LINES 300
#define FATAL_WINDOWS 3             // the places in the part between with a fatal line, whole: at most so many, ...
#define FATAL_BEFORE (96ll << 10)   // ... from so much before the first fatal line of a place ...
#define FATAL_AFTER (16ll << 10)    // ... to so much after its last, ...
#define FATAL_WINDOW (256ll << 10)  // ... each at most this long
#define CONFIG_BLOCKS 4             // the configurations in the part between: at most so many, the last ones, ...
#define CONFIG_BLOCK (32ll << 10)   // ... each at most this long (1.0: 8 KB)
#define MESSAGE_LINES 8             // the lines after a fatal line of boot.log that belong to its message
#define HANG_CAP (512u << 10)

static const char* const k_session_header = "==== RPCS3-PS5 session ====";

// The console's libc has no timegm(): days since 1970 from the civil date (Howard Hinnant's algorithm), UTC.
static long long lg_timegm(const struct tm* t)
{
	long long y = (long long)t->tm_year + 1900;
	const long long m = (long long)t->tm_mon + 1;
	y -= m <= 2;
	const long long era = (y >= 0 ? y : y - 399) / 400;
	const long long yoe = y - era * 400;
	const long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + t->tm_mday - 1;
	const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return (era * 146097 + doe - 719468) * 86400 + t->tm_hour * 3600 + t->tm_min * 60 + t->tm_sec;
}

int lg_read_run(int index, lg_run* run)
{
	char name[64], path[512];
	snprintf(name, sizeof(name), index ? "logger-run.%d.txt" : "logger-run.txt", index);
	lg_path(path, sizeof(path), name);
	lg_buf b = {0};

	if (lg_read_capped(path, 8192, 0, &b) != 0 || !b.len)
	{
		lg_buf_free(&b);
		return -1;
	}

	memset(run, 0, sizeof(*run));
	run->index = index;

	for (char* line = strtok(b.p, "\r\n"); line; line = strtok(NULL, "\r\n"))
	{
		char* eq = strchr(line, '=');

		if (!eq)
		{
			continue;
		}

		*eq = 0;
		const char* v = eq + 1;

		if (!strcmp(line, "pid")) run->pid = atoi(v);
		else if (!strcmp(line, "started")) run->started = atoll(v);
		else if (!strcmp(line, "boot")) run->boot = atoll(v);
		else if (!strcmp(line, "nonce")) snprintf(run->nonce, sizeof(run->nonce), "%s", v);
		else if (!strcmp(line, "build")) snprintf(run->build, sizeof(run->build), "%s", v);
		else if (!strcmp(line, "title")) snprintf(run->title_id, sizeof(run->title_id), "%s", v);
	}

	lg_buf_free(&b);
	return run->pid > 0 && run->started > 0 && run->nonce[0] ? 0 : -1;
}

// ---- redaction

static int is_alnum(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int is_hex(char c)
{
	return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// An IPv4 address at p (four numbers of 0 to 255, not part of a longer dotted number): its length, or 0.
static size_t ipv4_len(const char* p, const char* end, const char* start)
{
	if (p > start && (p[-1] == '.' || is_alnum(p[-1])))
	{
		return 0;
	}

	const char* q = p;

	for (int part = 0; part < 4; part++)
	{
		int value = 0, digits = 0;

		while (q < end && *q >= '0' && *q <= '9' && digits < 4)
		{
			value = value * 10 + (*q - '0');
			q++;
			digits++;
		}

		if (!digits || digits > 3 || value > 255)
		{
			return 0;
		}

		if (part < 3)
		{
			if (q >= end || *q != '.')
			{
				return 0;
			}

			q++;
		}
	}

	// "1.2.3.4.5" (a version) and "1.2.3.4a" are not addresses.
	if (q < end && (is_alnum(*q) || (*q == '.' && q + 1 < end && q[1] >= '0' && q[1] <= '9')))
	{
		return 0;
	}

	return (size_t)(q - p);
}

// An IPv6 or MAC address at p: hex digits and colons, at least two colons, groups of 4 digits at most, and either "::",
// five colons or more (a MAC, a full IPv6), or three colons and a letter among the digits ("fe80:1:2:abcd"). Clock times
// ("21:49:16", "0:00:12.345") are not taken.
static size_t ipv6_len(const char* p, const char* end, const char* start)
{
	if (p > start && (is_alnum(p[-1]) || p[-1] == ':' || p[-1] == '.'))
	{
		return 0;
	}

	const char* q = p;
	int colons = 0, group = 0, letters = 0, double_colon = 0;

	while (q < end && (is_hex(*q) || *q == ':'))
	{
		if (*q == ':')
		{
			colons++;
			double_colon |= q + 1 < end && q[1] == ':';
			group = 0;
		}
		else
		{
			letters |= !(*q >= '0' && *q <= '9');

			if (++group > 4)
			{
				return 0;
			}
		}

		q++;
	}

	if (q < end && (is_alnum(*q) || *q == '_'))
	{
		return 0;
	}

	const size_t len = (size_t)(q - p);
	return colons >= 2 && len >= 3 && (double_colon || colons >= 5 || (colons >= 3 && letters)) ? len : 0;
}

static int hex_value(char c)
{
	return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// The secret as a crash dump prints memory: hex digits in words with a space between them, 16 bytes to a line that begins with its offset
// ("[0x10] "). Returns the length of the text from p that spells the secret, or its first 4 bytes and more where the dump ends in the middle
// of it; 0: it does not. (AI-assisted)
static size_t hex_secret_len(const char* p, const char* end, const char* secret, size_t secret_len)
{
	const char* q = p;
	const char* last = p;
	size_t i = 0;

	while (i < secret_len)
	{
		if (end - q >= 2 && hex_value(q[0]) >= 0 && hex_value(q[1]) >= 0)
		{
			if (hex_value(q[0]) * 16 + hex_value(q[1]) != (unsigned char)secret[i])
			{
				return 0;
			}

			last = q += 2;
			i++;
			continue;
		}

		if (!i || q == end)
		{
			break;
		}

		if (*q == ' ')
		{
			q++;
			continue;
		}

		// The next line of the same dump
		if (*q == '\n' && end - q > 3 && q[1] == '[' && q[2] == '0' && q[3] == 'x')
		{
			const char* s = q + 4;

			while (s < end && s - q < 12 && is_hex(*s))
			{
				s++;
			}

			if (s < end && *s == ']')
			{
				q = s + 1;
				continue;
			}
		}

		break;
	}

	return i == secret_len || i >= 4 ? (size_t)(last - p) : 0;
}

void lg_redact(lg_buf* b, const char* const* secrets, int count)
{
	if (!b->len)
	{
		return;
	}

	lg_buf out = {0};
	const char* p = b->p;
	const char* end = b->p + b->len;
	const char* copied = p;

	while (p < end)
	{
		size_t n = 0;
		const char* with = NULL;

		for (int i = 0; i < count && !n; i++)
		{
			const size_t sl = strlen(secrets[i]);

			if (sl >= 4 && (size_t)(end - p) >= sl && *p == secrets[i][0] && memcmp(p, secrets[i], sl) == 0)
			{
				n = sl;
				with = "<hidden>";
			}
			else if (sl >= 4 && is_hex(*p) && (n = hex_secret_len(p, end, secrets[i], sl)))
			{
				with = "<hidden>";
			}
		}

		if (!n && is_hex(*p))
		{
			if ((n = ipv6_len(p, end, b->p)))
			{
				with = "x:x:x:x";
			}
			else if (*p >= '0' && *p <= '9' && (n = ipv4_len(p, end, b->p)))
			{
				with = "x.x.x.x";
			}
		}

		if (n)
		{
			lg_buf_add(&out, copied, (size_t)(p - copied));
			lg_buf_str(&out, with);
			p += n;
			copied = p;
			continue;
		}

		p++;
	}

	if (out.failed)
	{
		lg_buf_free(&out);
		return;
	}

	lg_buf_add(&out, copied, (size_t)(end - copied));
	lg_buf_free(b);
	*b = out;
}

// ---- RPCS3.log's summary

typedef struct summary_entry
{
	unsigned long long hash;
	unsigned count;
	char text[240];
} summary_entry;

static int by_count(const void* a, const void* b)
{
	const summary_entry* x = (const summary_entry*)a;
	const summary_entry* y = (const summary_entry*)b;
	return x->count != y->count ? (x->count < y->count ? 1 : -1) : strcmp(x->text, y->text);
}

// A line of RPCS3.log: "·W 0:01:02.345678 {PPU[0x1000000] main_thread} SYS: text". Its level, and its text without
// the time and the thread (the same message from another thread or at another time is the same message).
static int summary_key(const char* line, size_t len, char* level, const char** text, size_t* text_len)
{
	if (len < 4 || (unsigned char)line[0] != 0xC2 || (unsigned char)line[1] != 0xB7)
	{
		return 0;
	}

	*level = line[2];

	if (!strchr("EFWU!", *level))
	{
		return 0;
	}

	const char* p = line + 3;
	const char* end = line + len;

	while (p < end && *p == ' ')
	{
		p++;
	}

	while (p < end && *p != ' ')
	{
		p++; // the time
	}

	while (p < end && *p == ' ')
	{
		p++;
	}

	if (p < end && *p == '{')
	{
		const char* close = memchr(p, '}', (size_t)(end - p));

		if (close)
		{
			p = close + 1;

			while (p < end && *p == ' ')
			{
				p++;
			}
		}
	}

	*text = p;
	*text_len = (size_t)(end - p);
	return 1;
}

void lg_log_summary(const char* path, long long from, long long to, lg_buf* out)
{
	enum { slots = 4096 };
	summary_entry* table = (summary_entry*)calloc(slots, sizeof(summary_entry));
	FILE* f = fopen(path, "rb");

	if (!table || !f)
	{
		free(table);

		if (f)
		{
			fclose(f);
		}

		return;
	}

	fseek(f, (long)from, SEEK_SET);
	char line[4096];
	long long at = from;
	unsigned long long lines = 0, counted = 0, dropped = 0;
	unsigned used = 0;

	// The first line may start before `from`: it is skipped.
	if (from > 0 && fgets(line, sizeof(line), f))
	{
		at += (long long)strlen(line);
	}

	while (at < to && fgets(line, sizeof(line), f))
	{
		size_t len = strlen(line);
		at += (long long)len;
		lines++;

		while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		{
			len--;
		}

		char level;
		const char* text;
		size_t text_len;

		if (!summary_key(line, len, &level, &text, &text_len))
		{
			continue;
		}

		unsigned long long h = 1469598103934665603ull ^ (unsigned char)level;

		for (size_t i = 0; i < text_len; i++)
		{
			h = (h ^ (unsigned char)text[i]) * 1099511628211ull;
		}

		h |= 1;
		counted++;
		unsigned slot = (unsigned)(h % slots);

		for (unsigned probe = 0; probe < slots; probe++, slot = (slot + 1) % slots)
		{
			if (table[slot].hash == h)
			{
				table[slot].count++;
				break;
			}

			if (!table[slot].hash)
			{
				if (used >= slots * 3 / 4)
				{
					dropped++;
					break;
				}

				table[slot].hash = h;
				table[slot].count = 1;
				snprintf(table[slot].text, sizeof(table[slot].text), "%c %.*s", level, (int)(text_len > 230 ? 230 : text_len), text);
				used++;
				break;
			}
		}
	}

	fclose(f);
	qsort(table, slots, sizeof(summary_entry), by_count);
	lg_buf_printf(out, "%llu lines, %llu of them warnings or errors: %u distinct%s; each once, the most frequent first (count, level, text):\n", lines,
		counted, used, dropped ? " (and more that did not fit in the table)" : "");

	for (unsigned i = 0; i < used && i < SUMMARY_LINES; i++)
	{
		lg_buf_printf(out, "%8ux %s\n", table[i].count, table[i].text);
	}

	if (used > SUMMARY_LINES)
	{
		lg_buf_printf(out, "[... %u more distinct lines ...]\n", used - SUMMARY_LINES);
	}

	free(table);
}

// The start of one of RPCS3's log records, "·F 0:01:02.345678 ...": its level, or 0 for a line that belongs to the record before.
static char record_level(const char* line, size_t len)
{
	return len > 3 && (unsigned char)line[0] == 0xC2 && (unsigned char)line[1] == 0xB7 ? line[2] : 0;
}

typedef struct
{
	long long from, to;
} log_place;

static void add_log_place(FILE* f, log_place place, const char* what, lg_buf* out)
{
	char line[4096];
	fseek(f, (long)(place.from > 0 ? place.from - 1 : 0), SEEK_SET);
	int starts = place.from <= 0 || fgetc(f) == '\n'; // a place that starts inside a line starts with the next one
	lg_buf_printf(out, "[... of the bytes left out, the %lld %s: ...]\n", place.to - place.from, what);

	for (long long at = place.from; at < place.to && fgets(line, sizeof(line), f);)
	{
		const size_t len = strlen(line);

		if (starts)
		{
			lg_buf_add(out, line, len);
		}

		starts |= len && line[len - 1] == '\n';
		at += (long long)len;
	}

	if (out->len && out->p[out->len - 1] != '\n')
	{
		lg_buf_str(out, "\n");
	}
}

// The places in the part of RPCS3.log that is left out which say why a game failed (AI-assisted):
//   - of a run that crashed, what RPCS3 writes around its fatal line: before it the thread's registers, call stack, last calls and code (11 to
//     21 KB for a PPU thread, about 54 KB for the RSX, 52 KB for a group of SPU threads; 112 of 117 dumps of 1.0 begin at most 82 KB before
//     the fatal line, and the main thread's last calls, at their start, add up to 7 KB), after it the other threads' fatal lines. A player
//     who starts another game after the crash pushes all of it out of the log's end: 312 of the 1,831 crash reports of 1.0 with a fatal
//     line had lost it. The first FATAL_WINDOWS of them;
//   - the configuration each game started with ("Used configuration:"), which is written once at its start: a run's second game has it here
//     when the log is long (in a sample of 70 bad reports of 1.0, 11 did not have the last game's, 3 not the failed game's). The last
//     CONFIG_BLOCKS of them.
// A dump can also begin in this part and have its fatal line in the log's end: so much is looked through for fatal lines as well.
static void middle_places(const char* path, long long from, long long to, int crashed, lg_buf* out)
{
	log_place w[FATAL_WINDOWS], c[CONFIG_BLOCKS];
	int count = 0, full = !crashed, configs = 0, in_config = 0;
	FILE* f = fopen(path, "rb");

	if (!f)
	{
		return;
	}

	fseek(f, (long)from, SEEK_SET);
	char line[4096];
	int starts = from <= 0; // `line` is the start of a line (a longer one comes in pieces, the first one may start before `from`)

	for (long long at = from; at < to + (full ? 0 : FATAL_BEFORE) && fgets(line, sizeof(line), f);)
	{
		const size_t len = strlen(line);
		const char level = starts ? record_level(line, len) : 0;

		if (level && in_config)
		{
			in_config = 0;
			c[(configs - 1) % CONFIG_BLOCKS].to = at < to ? at : to;
		}

		if (level && at < to && strstr(line, "SYS: Used configuration:"))
		{
			in_config = 1;
			c[configs % CONFIG_BLOCKS].from = at;
			c[configs++ % CONFIG_BLOCKS].to = to;
		}

		if (level == 'F' && !full)
		{
			const int same_place = count && at - FATAL_BEFORE <= w[count - 1].to;

			if (same_place && at + FATAL_AFTER - w[count - 1].from <= FATAL_WINDOW)
			{
				w[count - 1].to = at + FATAL_AFTER;
			}
			else if (count == FATAL_WINDOWS && at >= w[count - 1].to)
			{
				full = 1;
			}
			else if (!count || at >= w[count - 1].to)
			{
				const long long least = count ? w[count - 1].to : from;
				const long long first = at - FATAL_BEFORE > least ? at - FATAL_BEFORE : least;

				if (first < to)
				{
					w[count].from = first;
					w[count++].to = at + FATAL_AFTER;
				}
			}
		}

		starts = len && line[len - 1] == '\n';
		at += (long long)len;
	}

	// In the order of the log; a configuration inside one of the places around a fatal line is there already
	for (int i = 0, k = configs > CONFIG_BLOCKS ? configs - CONFIG_BLOCKS : 0; i < count || k < configs;)
	{
		log_place config = k < configs ? c[k % CONFIG_BLOCKS] : (log_place){to, to};

		if (i < count && w[i].from <= config.from)
		{
			log_place fatal = w[i++];
			fatal.to = fatal.to < to ? fatal.to : to;
			add_log_place(f, fatal, "around a fatal line", out);

			while (k < configs && c[k % CONFIG_BLOCKS].to <= fatal.to)
			{
				k++;
			}

			continue;
		}

		config.to = config.to - config.from > CONFIG_BLOCK ? config.from + CONFIG_BLOCK : config.to;
		add_log_place(f, config, "with the configuration a game started with", out);
		k++;
	}

	fclose(f);
}

// ---- the run's part of boot.log

typedef struct slice
{
	lg_buf text;     // the run's part (whole, before any cap)
	int found;
} slice;

static void find_boot_part_in(const char* name, const lg_run* run, slice* s)
{
	char path[512], marker[128];
	lg_path(path, sizeof(path), name);
	lg_buf tail = {0};
	long long offset = 0;
	memset(s, 0, sizeof(*s));

	if (lg_read_tail(path, BOOT_SEARCH, &tail, &offset) != 0 || !tail.len)
	{
		lg_buf_free(&tail);
		return;
	}

	snprintf(marker, sizeof(marker), "[RPCS3-PS5][REPORT] this run: pid %d, nonce %s", run->pid, run->nonce);
	const char* at = lg_find_line(tail.p, tail.len, marker);

	if (!at)
	{
		lg_buf_free(&tail);
		return;
	}

	// Back to the header before it, on to the next one.
	const char* start = tail.p;
	const size_t hl = strlen(k_session_header);

	for (const char* p = at; p >= tail.p; p--)
	{
		if ((p == tail.p || p[-1] == '\n') && (size_t)(tail.p + tail.len - p) >= hl && memcmp(p, k_session_header, hl) == 0)
		{
			start = p;
			break;
		}
	}

	const char* next = lg_find_line(at, (size_t)(tail.p + tail.len - at), k_session_header);
	const char* end = next ? next : tail.p + tail.len;
	lg_buf_add(&s->text, start, (size_t)(end - start));
	s->found = 1;
	lg_buf_free(&tail);
}

static void find_boot_part(const lg_run* run, slice* s)
{
	find_boot_part_in("boot.log", run, s);

	if (!s->found)
	{
		find_boot_part_in("boot.old.log", run, s);
	}
}

// The run's block of hang.log.
static void find_hang_part(const lg_run* run, lg_buf* out)
{
	char path[512], marker[96];
	lg_path(path, sizeof(path), "hang.log");
	lg_buf all = {0};
	long long offset = 0;

	if (lg_read_tail(path, 8u << 20, &all, &offset) != 0 || !all.len)
	{
		lg_buf_free(&all);
		return;
	}

	snprintf(marker, sizeof(marker), "(a new run of the title, pid %d)", run->pid);
	const char* at = NULL;

	// The last block of that pid (pids come back after a reboot).
	for (const char* p = all.p; (p = lg_find_line(p, (size_t)(all.p + all.len - p), marker)); p++)
	{
		at = p;
	}

	if (at)
	{
		while (at > all.p && at[-1] != '\n')
		{
			at--;
		}

		// The next run's header is looked for from the line after this run's own (hang.log's lines start with "[+0.4 s] ", so a
		// search from at + 1 would find this very line again and return an empty block).
		const char* eol = (const char*)memchr(at, '\n', (size_t)(all.p + all.len - at));
		const char* from = eol ? eol + 1 : all.p + all.len;
		const char* next = lg_find_line(from, (size_t)(all.p + all.len - from), "==== hang watch on");

		while (next && next > at && next[-1] != '\n')
		{
			next--;
		}

		lg_buf_add(out, at, (size_t)((next ? next : all.p + all.len) - at));
	}

	lg_buf_free(&all);
}

static int contains(const lg_buf* b, const char* needle)
{
	return lg_find_line(b->p, b->len, needle) != NULL;
}

static void first_line_with(const lg_buf* b, const char* needle, char* out, size_t size)
{
	const char* at = lg_find_line(b->p, b->len, needle);

	if (at)
	{
		lg_line_at(b->p, b->len, at, out, size);
	}
}

static void last_line_with(const lg_buf* b, const char* needle, char* out, size_t size)
{
	const char* last = NULL;

	for (const char* p = b->p; p && (p = lg_find_line(p, (size_t)(b->p + b->len - p), needle)); p++)
	{
		last = p;
	}

	if (last)
	{
		lg_line_at(b->p, b->len, last, out, size);
	}
}

// Why a run that ended in "crash" or "hang" did: the kind of the first fatal line, so that the reports can be sorted into what is
// the game's (it used memory that is not there), what RPCS3 does not implement, what the console refused, and what is a missing
// file of the tester's. "crash" alone says none of that. Only the report's header carries it ("Cause:"); "Ended:" stays as it was.
static void classify_cause(const lg_buf* b, const lg_buf* hang, const char* end, char* out, size_t size)
{
	out[0] = 0;

	if (!strcmp(end, "hang"))
	{
		// RPCS3-PS5 (AI-assisted): in 382 of 1.0's 1,751 reports of stopped frames they had come again before the run ended.
		const char* last = NULL;

		for (const char* p = hang->p; p && (p = lg_find_line(p, (size_t)(hang->p + hang->len - p), "no frame flipped for")); p++)
		{
			last = p;
		}

		const int again = last && lg_find_line(last, (size_t)(hang->p + hang->len - last), "frames again (");
		snprintf(out, size, contains(b, "leaving the title (status 0)") ?
			"stall: frames stopped for a while, and the run then ended normally" : again ?
			"stall: frames stopped for a while and came again before the run was closed from the console or killed" :
			"hang: frames stopped, and the run did not end normally (closed from the console or killed)");
		return;
	}

	if (strcmp(end, "crash"))
	{
		return;
	}

	const char* fatal = lg_find_line(b->p, b->len, "][FATAL]");
	const char* crash = lg_find_line(b->p, b->len, "[RPCS3-PS5][CRASH]");
	const char* at = !fatal ? crash : !crash ? fatal : (fatal < crash ? fatal : crash);
	char line[400] = "";

	if (at)
	{
		lg_line_at(b->p, b->len, at, line, sizeof(line));
	}

	if (strstr(line, "Stopping the emulator took too long"))
	{
		snprintf(out, size, "stop-deadlock: the game was closed and a thread did not stop in time");
	}
	else if (strstr(line, "committing") || strstr(line, "direct memory exhausted"))
	{
		snprintf(out, size, "console-memory: the console refused memory (see the [MEM] lines)");
	}
	else if (strstr(line, "license file"))
	{
		snprintf(out, size, "license: a game license file (.rap) is missing on this console");
	}
	else if (strstr(line, "Access violation") || strstr(line, "thread fault report"))
	{
		snprintf(out, size, "game-fault: the game used memory that is not mapped, and RPCS3 stopped that thread");
	}
	else if (strstr(line, "Thread terminated due to fatal error"))
	{
		snprintf(out, size, "emulation-fatal: RPCS3 reached something it does not implement or a check failed");
	}
	else if (!at && contains(b, "leaving the title (status 4)"))
	{
		// PS5SX3 TB13: the stop watchdog's longer wait ran out and the title closed itself (no fatal line any more).
		snprintf(out, size, "stop-deadlock: the game was closed, a thread did not stop in time, and the title closed itself");
	}
	else if (!at && contains(b, "leaving the title (status "))
	{
		snprintf(out, size, "exit-status: the title left with an error status and no fatal line");
	}
	else
	{
		snprintf(out, size, "unclassified");
	}
}

// The text after `key` on a line ("[RPCS3-PS5][PS5] system software 11.590.001, TSC ..." -> "11.590.001"), up to a stop
// character.
static void value_after(const lg_buf* b, const char* key, const char* stops, char* out, size_t size)
{
	out[0] = 0;
	const char* at = lg_find_line(b->p, b->len, key);

	if (!at)
	{
		return;
	}

	at += strlen(key);
	size_t n = 0;

	while (at + n < b->p + b->len && !strchr(stops, at[n]) && at[n] != '\n' && at[n] != '\r' && n + 1 < size)
	{
		n++;
	}

	memcpy(out, at, n);
	out[n] = 0;
}

// RPCS3-PS5 (AI-assisted): what the run still waited for when it ended: the rest of the last line with `begins`, or "" when a line with `ends`,
// the game's start in place or another game's follows it.
static void waited_at_end(const lg_buf* b, const char* begins, const char* ends, char* out, size_t size)
{
	const char* last = NULL;
	out[0] = 0;

	for (const char* p = b->p; p && (p = lg_find_line(p, (size_t)(b->p + b->len - p), begins)); p++)
	{
		last = p;
	}

	if (last)
	{
		const size_t at = (size_t)(last - b->p);
		const lg_buf from = {.p = b->p + at, .len = b->len - at};

		if (!contains(&from, ends) && !contains(&from, "[GAME] the game started again in place") && !contains(&from, " booted: "))
		{
			value_after(&from, begins, "", out, size);
		}
	}
}

// The console's exact firmware ("14.42"): the title's own line of this session, else the last one of the PS5SX3 Helper's log. "" when
// neither has one. (The "system software" number is rounded: platform/ps5_console_fw.h.)
static void exact_firmware(const lg_buf* b, char* out, size_t size)
{
	static const char key[] = "console firmware ";
	value_after(b, "[RPCS3-PS5][PS5] console firmware ", " ", out, size);

	if (out[0] >= '0' && out[0] <= '9')
	{
		return;
	}

	out[0] = 0;
	char path[600];
	lg_path(path, sizeof(path), "ps5sx3-helper.log");
	lg_buf h = {0};

	if (lg_read_capped(path, 1u << 20, 0, &h) == 0)
	{
		const char* last = NULL;

		for (const char* p = h.p; p && (p = lg_find_line(p, (size_t)(h.p + h.len - p), key)); p++)
		{
			last = p;
		}

		if (last)
		{
			const size_t at = (size_t)(last - h.p);
			const lg_buf from = {.p = h.p + at, .len = h.len - at};
			value_after(&from, key, " ", out, size);

			if (out[0] < '0' || out[0] > '9')
			{
				out[0] = 0;
			}
		}
	}

	lg_buf_free(&h);
}

// ---- the parts of the report

static void section(lg_buf* out, const char* name, const char* what, const lg_buf* text)
{
	lg_buf_printf(out, "\n===== %s (%s): %zu bytes =====\n", name, what, text->len);
	lg_buf_add(out, text->p, text->len);

	if (text->len && text->p[text->len - 1] != '\n')
	{
		lg_buf_str(out, "\n");
	}

	lg_buf_printf(out, "===== end of %s =====\n", name);
}

// PS5SX3 TB15: the lines of `b` that hold `needle` (each cut at 1000 bytes), until `cap` bytes of them.
static void lines_with(const lg_buf* b, const char* needle, lg_buf* out, size_t cap)
{
	for (const char* p = b->p; p && p < b->p + b->len && out->len < cap;)
	{
		const char* nl = (const char*)memchr(p, '\n', (size_t)(b->p + b->len - p));
		const size_t ll = nl ? (size_t)(nl - p) : (size_t)(b->p + b->len - p);

		if (lg_find_line(p, ll, needle))
		{
			lg_buf_printf(out, "%.*s\n", (int)(ll > 1000 ? 1000 : ll), p);
		}

		p = nl ? nl + 1 : NULL;
	}
}

static void capped(const lg_buf* in, size_t cap, size_t head, lg_buf* out)
{
	if (in->len <= cap)
	{
		lg_buf_add(out, in->p, in->len);
		return;
	}

	lg_buf_add(out, in->p, head);
	lg_buf_printf(out, "\n[... %zu bytes left out ...]\n", in->len - cap);
	lg_buf_add(out, in->p + in->len - (cap - head), cap - head);
}

static void file_section(lg_buf* out, const char* name, const char* path, size_t cap, size_t head, const char* what)
{
	lg_buf text = {0};
	const long long size = lg_file_size(path);

	if (size < 0)
	{
		lg_buf_printf(out, "\n===== %s: not there =====\n", name);
		return;
	}

	lg_read_capped(path, cap, head, &text);
	section(out, name, what, &text);
	lg_buf_free(&text);
}

// The values of config/rpcn.yml (the RPCN account's name, password and token): never in a report.
static int rpcn_secrets(char values[][160], int max)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/config/rpcn.yml", g_lg.root);
	lg_buf b = {0};
	int n = 0;

	if (lg_read_capped(path, 64 << 10, 0, &b) == 0 && b.len)
	{
		for (char* line = strtok(b.p, "\r\n"); line && n < max; line = strtok(NULL, "\r\n"))
		{
			char* colon = strchr(line, ':');

			if (!colon)
			{
				continue;
			}

			char* v = colon + 1;

			while (*v == ' ' || *v == '"' || *v == '\'')
			{
				v++;
			}

			size_t len = strlen(v);

			while (len && (v[len - 1] == ' ' || v[len - 1] == '"' || v[len - 1] == '\''))
			{
				len--;
			}

			// PS5SX3 TB9: only the account's own values (NPID, Password, Token, Email). Every value of 4 characters or more used to
			// go, and rpcn.yml's switches ("IPv6 support: true", "Use RPCN: false") then hid every true/false in the report, the
			// game's settings included ("Write Color Buffers: <hidden>").
			const int secret_key = strncmp(line, "NPID", 4) == 0 || strncmp(line, "Password", 8) == 0 || strncmp(line, "Token", 5) == 0 ||
				strncmp(line, "Email", 5) == 0;

			if (secret_key && len >= 4 && len < 160)
			{
				memcpy(values[n], v, len);
				values[n][len] = 0;
				n++;
			}
		}
	}

	lg_buf_free(&b);
	return n;
}

// The game sessions (logs/sessions/<YYYYMMDD-HHMMSS>_<ID>.log) that started within the run.
static void add_game_sessions(lg_buf* out, long long from, long long to, lg_buf* names)
{
	char dir[512];
	lg_path(dir, sizeof(dir), "sessions");
	static char list[256][128];
	int count = 0;
	lg_list(dir, "", ".log", list, 256, &count);
	size_t total = 0;

	for (int i = 0; i < count; i++)
	{
		struct tm tm;
		memset(&tm, 0, sizeof(tm));

		if (sscanf(list[i], "%4d%2d%2d-%2d%2d%2d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6)
		{
			continue;
		}

		tm.tm_year -= 1900;
		tm.tm_mon -= 1;
		const long long t = lg_timegm(&tm);

		if (t + 5 < from || (to && t > to + 5) || total > (256u << 10))
		{
			continue;
		}

		char path[700];
		snprintf(path, sizeof(path), "%s/%s", dir, list[i]);
		lg_buf text = {0};
		lg_read_capped(path, 128 << 10, 32 << 10, &text);
		char name[160];
		snprintf(name, sizeof(name), "sessions/%s", list[i]);
		section(out, name, "a game session of this run: frame rate, stutters, CPU and memory, how it ended", &text);
		total += text.len;
		lg_buf_printf(names, ", %s", name);
		lg_buf_free(&text);

		// The same session's table, a row a second (fps, frame times, drops and stutters, CPU by kind of thread and the busiest
		// thread, memory and GPU memory, what the row cost; the first line names the columns): all of it up to 300 KB, otherwise
		// its first lines (the column names) and its last 300 KB.
		char csv_path[700], csv_name[160];
		snprintf(csv_path, sizeof(csv_path), "%s/%s", dir, list[i]);
		size_t stem = strlen(csv_path);

		if (stem > 4)
		{
			memcpy(csv_path + stem - 4, ".csv", 5);
			snprintf(csv_name, sizeof(csv_name), "sessions/%s", list[i]);
			memcpy(csv_name + strlen(csv_name) - 4, ".csv", 5);
			lg_buf csv = {0};

			if (lg_read_capped(csv_path, 300 << 10, 2 << 10, &csv) == 0 && csv.len)
			{
				section(out, csv_name, "that session, a row a second: the columns are named in the first line", &csv);
				lg_buf_printf(names, ", %s", csv_name);
			}

			lg_buf_free(&csv);
		}
	}
}

int lg_report_build(const lg_run* run, int shelf_skipped, const char* tester, const char* console_id, const char* note, lg_buf* out,
	lg_report_info* info)
{
	memset(info, 0, sizeof(*info));
	snprintf(info->build, sizeof(info->build), "%s", run->build[0] ? run->build : "unknown");

	slice boot;
	find_boot_part(run, &boot);
	lg_buf hang = {0};
	find_hang_part(run, &hang);

	char rpcs3_name[32], tty_name[32], rpcs3_path[512], tty_path[512];
	snprintf(rpcs3_name, sizeof(rpcs3_name), run->index ? "RPCS3.%d.log" : "RPCS3.log", run->index);
	snprintf(tty_name, sizeof(tty_name), run->index ? "TTY.%d.log" : "TTY.log", run->index);
	lg_path(rpcs3_path, sizeof(rpcs3_path), rpcs3_name);
	lg_path(tty_path, sizeof(tty_path), tty_name);
	const long long rpcs3_size = lg_file_size(rpcs3_path);
	const long long ended = lg_file_mtime(rpcs3_path);

	// ---- what the run's part of boot.log says
	const lg_buf* b = &boot.text;
	int rank = 0; // 0 ok, 1 killed, 2 no-start, 3 hang, 4 crash
	const char* end = "ok";
	char line[300] = "";
	char games[1024] = "";
	char last_game[200] = "";
	char last_game_shown[240] = ""; // PS5SX3 TB13: with " (own config)" for a game that ran on a configuration file of its own

	if (!boot.found && rpcs3_size < 0)
	{
		end = "no-logs";
		rank = 5;
		snprintf(info->end_line, sizeof(info->end_line), "neither boot.log's part of this run (pid %d) nor %s was found", run->pid, rpcs3_name);
	}
	else
	{
		static const char* const crash_marks[] = {"[RPCS3-PS5][CRASH]", "[RPCS3-PS5][FATAL]", "the game hit a fatal error", "RPCS3 logged a fatal error",
			"leaving the title (status 1)", "leaving the title (status 3)",
			"[STOP][ERROR] Stopping the emulator took too long", "leaving the title (status 4)"}; // PS5SX3 TB13: the stop watchdog closed the title

		for (size_t i = 0; i < sizeof(crash_marks) / sizeof(crash_marks[0]) && rank < 4; i++)
		{
			if (contains(b, crash_marks[i]))
			{
				rank = 4;
				end = "crash";
				first_line_with(b, crash_marks[i], info->end_line, sizeof(info->end_line));
			}
		}

		// A snapshot of the hang watch that is not its test ("Hang Watch Test Seconds").
		const lg_buf* h = hang.len ? &hang : b;
		const char* stall = lg_find_line(h->p, h->len, "no frame flipped for");

		if (!stall)
		{
			stall = lg_find_line(h->p, h->len, "the log has been locked for");
		}

		if (rank < 3 && stall)
		{
			rank = 3;
			end = "hang";
			lg_line_at(h->p, h->len, stall, info->end_line, sizeof(info->end_line));
		}

		if (rank < 2 && (contains(b, " did not boot: ") || contains(b, "did not start after")))
		{
			rank = 2;
			end = "no-start";
			first_line_with(b, contains(b, " did not boot: ") ? " did not boot: " : "did not start after", info->end_line, sizeof(info->end_line));
		}

		if (rank < 1 && boot.found && !contains(b, "leaving the title (status "))
		{
			rank = 1;
			end = "killed";
			snprintf(info->end_line, sizeof(info->end_line), "no closing line in boot.log: closed from the PS button, killed, or the power went");
		}

		if (rank == 0)
		{
			last_line_with(b, "leaving the title (status ", info->end_line, sizeof(info->end_line));
		}

		// The games: "[RPCS3-PS5][GAME] RPCS3: BLES01807 booted: Grand Theft Auto V".
		for (const char* p = b->p; p && (p = lg_find_line(p, (size_t)(b->p + b->len - p), "[GAME] RPCS3: ")); p++)
		{
			lg_line_at(b->p, b->len, p, line, sizeof(line));
			const char* name = strstr(line, "[GAME] RPCS3: ");
			const char* booted = name ? strstr(name, " booted: ") : NULL;

			if (!booted)
			{
				continue;
			}

			name += strlen("[GAME] RPCS3: ");
			char game[200];
			snprintf(game, sizeof(game), "%.*s %s", (int)(booted - name), name, booted + strlen(" booted: "));
			info->games++;
			snprintf(last_game, sizeof(last_game), "%s", game);

			// PS5SX3 TB13: the launcher's line when the game ran on a configuration file of its own, without its recommended settings
			// (ps5_launcher_defaults.cpp, shelf::defaults_words): "own config" next to it in the header.
			char own_line[160];
			snprintf(own_line, sizeof(own_line), "recommended settings for %.*s: off: the game has a configuration file of its own", (int)(booted - name), name);
			char shown[240];
			snprintf(shown, sizeof(shown), "%s%s", game, booted > name && contains(b, own_line) ? " (own config)" : "");
			snprintf(last_game_shown, sizeof(last_game_shown), "%s", shown);

			if (strlen(games) + strlen(shown) + 4 < sizeof(games))
			{
				if (games[0])
				{
					strcat(games, "; ");
				}

				strcat(games, shown);
			}
		}

		// A program booted without a game title line (a boot.txt test, an ELF).
		if (!info->games && contains(b, "booted: title ID '"))
		{
			info->games = 1;
			snprintf(last_game, sizeof(last_game), "a program without a title (boot.txt)");
			snprintf(last_game_shown, sizeof(last_game_shown), "%s", last_game);
		}
	}

	info->cause[0] = 0;

	if (boot.found)
	{
		classify_cause(b, &hang, end, info->cause, sizeof(info->cause));
	}

	if (boot.found && rank < 2)
	{
		// RPCS3-PS5 (AI-assisted): the player saw a picture that stood still, or none yet, and left (ps5_hangwatch.cpp: no freeze)
		char waited[100];
		waited_at_end(b, "[HANG] the game waits for RPCS3's compiler ", "[HANG] RPCS3's compiler is waited for no more", waited, sizeof(waited));

		if (waited[0])
		{
			snprintf(info->cause, sizeof(info->cause), "compiler: closed while the game waited for RPCS3's compiler %.*s", (int)strcspn(waited, ":"), waited);
		}
	}

	if (boot.found && rank != 2 && rank != 4)
	{
		// RPCS3-PS5 (AI-assisted): a message of the game that nobody answered (cellMsgDialog.cpp) says more than that the frames stopped
		char message[140];
		waited_at_end(b, "[GAME] the game waits for a button: ", "[GAME] the game's message is closed", message, sizeof(message));

		if (message[0])
		{
			snprintf(info->cause, sizeof(info->cause), "message: waiting for a button: %.128s", message);
		}
	}

	snprintf(info->end, sizeof(info->end), "%s%s", end, note && note[0] ? "+note" : "");
	snprintf(info->game, sizeof(info->game), "%s", last_game);
	info->problem = rank > 0 && rank < 5 ? 1 : rank == 5;

	// ---- the header
	char started[32], ended_text[32], sw[64] = "", exact[32] = "", fw[64] = "", mhz[64] = "";
	lg_utc(run->started, started, sizeof(started));
	lg_utc(ended > 0 ? ended : 0, ended_text, sizeof(ended_text));
	value_after(b, "[RPCS3-PS5][PS5] system software ", ",", sw, sizeof(sw));
	exact_firmware(b, exact, sizeof(exact));
	value_after(b, "[RPCS3-PS5][SYS] Firmware version: ", "", fw, sizeof(fw));

	if (!fw[0] && contains(b, "PS3 firmware not installed"))
	{
		snprintf(fw, sizeof(fw), "not installed");
	}

	value_after(b, "before the game: CPU 0 ", ",", mhz, sizeof(mhz));

	lg_buf_str(out, LG_MAGIC_LINE "\n");
	lg_buf_printf(out, "Sent by: PS5SX3 session logger %s, %s\n", LG_VERSION,
		g_lg.in_title ? "by PS5SX3 itself at its next start (no ELF loader answered, or this run ended before the logger ran)"
		              : "automatically after PS5SX3 closed");
	lg_buf_printf(out, "Build: %s\n", info->build);
	lg_buf_printf(out, "Ended: %s%s%s\n", info->end, info->end_line[0] ? " - " : "", info->end_line);

	if (info->cause[0])
	{
		lg_buf_printf(out, "Cause: %s\n", info->cause);
	}
	lg_buf_printf(out, "Game: %s\n", last_game_shown[0] ? last_game_shown : rank == 5 ? "unknown (this session's logs weren't found)" : "none (the shelf only)");

	if (info->games > 1 && games[0])
	{
		lg_buf_printf(out, "Games (in order): %s\n", games);
	}

	lg_buf_printf(out, "Session: pid %d, started %s UTC, ended %s%s", run->pid, started, ended_text, ended > 0 ? " UTC" : "");

	if (ended > run->started)
	{
		lg_buf_printf(out, " (%lld min %lld s)", (ended - run->started) / 60, (ended - run->started) % 60);
	}

	lg_buf_printf(out, "\nTester: %s  Console ID: %s\n", tester && tester[0] ? tester : "(no logger-tester-name.txt)", console_id && console_id[0] ? console_id : "-");
	lg_buf_printf(out, "System: PS5 system software %s (exact firmware: %s); CPU 0 at %s MHz (3500 a PS5, more a PS5 Pro in its high CPU mode); PS3 firmware %s\n",
		sw[0] ? sw : "unknown", exact[0] ? exact : "unknown", mhz[0] ? mhz : "?", fw[0] ? fw : "unknown");

	lg_buf names = {0};
	lg_buf_printf(&names, "%s%s%s, %s, %s", boot.found ? "boot.log (this session's part)" : "no part of boot.log", rpcs3_size >= 0 ? ", " : "",
		rpcs3_size >= 0 ? rpcs3_name : "", lg_file_size(tty_path) >= 0 ? tty_name : "no TTY log", hang.len ? "hang.log (this session's part)" : "no hang.log part");

	if (shelf_skipped > 0)
	{
		lg_buf_printf(out, "Not sent since the last report: %d session(s) that only showed the shelf and ended normally\n", shelf_skipped);
	}

	if (note && note[0])
	{
		lg_buf_printf(out, "Tester note: %s\n", note);
	}

	lg_buf body = {0};

	// ---- the sections
	{
		// Every crash and fatal line of the run first (the boot.log part below may be cut), with the rest of its message: the lines after
		// it without a tag of their own ("(in file ...RSXFIFO.cpp:935[:6], in function ...)": which check failed; AI-assisted).
		lg_buf crash = {0};
		int rest = 0;

		for (const char* p = b->p; p && p < b->p + b->len;)
		{
			const char* nl = (const char*)memchr(p, '\n', (size_t)(b->p + b->len - p));
			const size_t ll = nl ? (size_t)(nl - p) : (size_t)(b->p + b->len - p);

			if (lg_find_line(p, ll, "[RPCS3-PS5][CRASH]") || lg_find_line(p, ll, "][FATAL]"))
			{
				rest = MESSAGE_LINES;
				lg_buf_printf(&crash, "%.*s\n", (int)(ll > 1000 ? 1000 : ll), p);
			}
			else if (rest && ll && strncmp(p, "[RPCS3-PS5]", 11) && strncmp(p, "====", 4))
			{
				rest--;
				lg_buf_printf(&crash, "%.*s\n", (int)(ll > 1000 ? 1000 : ll), p);
			}
			else
			{
				rest = 0;
			}

			if (crash.len > (256u << 10))
			{
				break;
			}

			p = nl ? nl + 1 : NULL;
		}

		if (crash.len)
		{
			section(&body, "crash and fatal lines", "from boot.log; addresses as they were, for tools/ps5/symbolize-crash.py with this build's unstripped ELF",
				&crash);
		}

		lg_buf_free(&crash);
	}

	// PS5SX3 TB15: a PS3 disc played from the drive: the title's [DISCPLAY] lines (the disc, the reads, the cache, the time the game waited,
	// errors) and the PS5SX3 Helper's (its cache, the drive's reads, seeks, MB/s), together: the boot.log part and the helper's log below
	// may be cut.
	{
		lg_buf dp = {0};
		lines_with(b, "[DISCPLAY]", &dp, 64 << 10);
		char helper_log[600];
		lg_path(helper_log, sizeof(helper_log), "ps5sx3-helper.log");
		lg_buf h = {0};

		if (dp.len && lg_read_capped(helper_log, 1u << 20, 0, &h) == 0 && h.len)
		{
			lg_buf mine = {0};
			lines_with(&h, "[DISCPLAY]", &mine, 64 << 10);

			if (mine.len)
			{
				lg_buf_str(&dp, "-- ps5sx3-helper.log:\n");
				lg_buf_add(&dp, mine.p, mine.len);
			}

			lg_buf_free(&mine);
		}

		lg_buf_free(&h);

		if (dp.len)
		{
			section(&body, "disc play", "a PS3 disc played from the drive: PS5SX3's [DISCPLAY] lines, then the PS5SX3 Helper's", &dp);
		}

		lg_buf_free(&dp);
	}

	if (boot.found)
	{
		lg_buf part = {0};
		capped(b, BOOT_CAP, BOOT_HEAD, &part);
		section(&body, "boot.log", "this session's part: every [RPCS3-PS5] line", &part);
		lg_buf_free(&part);
	}

	if (hang.len)
	{
		lg_buf part = {0};
		capped(&hang, HANG_CAP, 64 << 10, &part);
		section(&body, "hang.log", "this session's part: where each thread was when frames stopped", &part);
		lg_buf_free(&part);
	}

	add_game_sessions(&body, run->started, ended > 0 ? ended : 0, &names);

	if (rpcs3_size >= 0)
	{
		lg_buf text = {0};

		if (rpcs3_size <= (long long)RPCS3_WHOLE)
		{
			lg_read_capped(rpcs3_path, RPCS3_WHOLE, 0, &text);
		}
		else
		{
			// Its start, a summary of what is between, its end.
			lg_buf part = {0};
			lg_read_capped(rpcs3_path, RPCS3_HEAD + RPCS3_TAIL, RPCS3_HEAD, &part);
			const char* cut = strstr(part.p ? part.p : "", "\n[... ");
			const size_t head_len = cut ? (size_t)(cut - part.p) + 1 : part.len;
			lg_buf_add(&text, part.p, head_len);
			lg_buf_printf(&text, "\n[... %lld bytes left out; what they hold, summarised: ...]\n", rpcs3_size - (long long)(RPCS3_HEAD + RPCS3_TAIL));
			lg_log_summary(rpcs3_path, RPCS3_HEAD, rpcs3_size - RPCS3_TAIL, &text);

			middle_places(rpcs3_path, RPCS3_HEAD, rpcs3_size - RPCS3_TAIL, !strcmp(end, "crash"), &text);
			lg_buf_str(&text, "[... the end of the log: ...]\n");

			if (cut)
			{
				const char* tail = strchr(cut + 1, '\n');
				tail = tail ? strchr(tail + 1, '\n') : NULL;

				if (tail)
				{
					lg_buf_add(&text, tail + 1, (size_t)(part.p + part.len - tail - 1));
				}
			}

			lg_buf_free(&part);
		}

		section(&body, rpcs3_name, "RPCS3's own log of this session", &text);
		lg_buf_free(&text);
	}

	file_section(&body, tty_name, tty_path, 64 << 10, 0, "what the game printed, its end");

	// PS5SX3 TB10: the PS5SX3 Helper's own log (a PS3 disc's copy, its key, the decryption), its end: why a disc stopped is only there
	// (TB10's first day: copies that stopped "incomplete" showed only "error" in the reports).
	{
		char helper_log[600];
		lg_path(helper_log, sizeof(helper_log), "ps5sx3-helper.log");

		if (lg_file_size(helper_log) > 0)
		{
			file_section(&body, "ps5sx3-helper.log", helper_log, 48 << 10, 0, "the PS5SX3 Helper's log (PS3 discs: the copy, the key, the decryption), its end");
		}
	}

	// The settings: ps5.yml, and each game's own configuration.
	{
		char path[600];
		snprintf(path, sizeof(path), "%s/config/ps5.yml", g_lg.root);
		file_section(&body, "config/ps5.yml", path, 64 << 10, 32 << 10, "the PS5 settings and the ones every game shares");

		char seen[512] = "";

		for (const char* p = b->p; p && (p = lg_find_line(p, (size_t)(b->p + b->len - p), "booted: title ID '")); p++)
		{
			char id[16] = "";
			sscanf(p + strlen("booted: title ID '"), "%15[A-Z0-9]", id);

			if (id[0] && !strstr(seen, id) && strlen(seen) + strlen(id) + 2 < sizeof(seen))
			{
				strcat(seen, id);
				strcat(seen, " ");
				char name[64];
				snprintf(name, sizeof(name), "config/custom_configs/config_%s.yml", id);
				snprintf(path, sizeof(path), "%s/%s", g_lg.root, name);

				if (lg_exists(path))
				{
					file_section(&body, name, path, 64 << 10, 32 << 10, "this game's own settings");
				}
			}
		}
	}

	lg_buf_printf(out, "Logs: %s\n", names.p ? names.p : "");
	lg_buf_free(&names);
	lg_buf_str(out, "IP and MAC addresses in this report are replaced with x.x.x.x and x:x:x:x; config/rpcn.yml is never included and its values are hidden, in memory dumps too.\n");
	lg_buf_add(out, body.p, body.len);
	lg_buf_free(&body);
	lg_buf_str(out, "\n===== end of the report =====\n");

	// ---- privacy, then the size
	char secrets[16][160];
	const char* list[16];
	const int count = rpcn_secrets(secrets, 16);

	for (int i = 0; i < count; i++)
	{
		list[i] = secrets[i];
	}

	lg_redact(out, list, count);

	if (out->len > LG_REPORT_MAX)
	{
		out->len = LG_REPORT_MAX - 64;
		out->p[out->len] = 0;
		lg_buf_str(out, "\n[... the report was cut at 8 MB ...]\n");
	}

	lg_buf_free(&boot.text);
	lg_buf_free(&hang);
	return out->failed ? -1 : 0;
}
