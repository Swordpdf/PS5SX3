// RPCS3-PS5 (m80): the session logger's loop: which runs are over, the outbox, the uploads (see lg.h).
//
// The relay (a Cloudflare Worker) answers 201 when a report went to the channel. 400, 413 and 415 (and any other 4xx
// but 408 and 429) refuse the report for good: it is kept as logger-rejected-* (the last 10) and not sent again.
// 408, 429, 5xx (503 "relay not configured" included) and a network or TLS failure leave it in the outbox for later:
// a minute, then twice as long each time up to an hour, and at once when a new report comes.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "lg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

lg_config g_lg;

#define STATE_KEEP 32

typedef struct lg_state
{
	long long started[STATE_KEEP];
	int pid[STATE_KEEP];
	int count;
	int shelf_skipped;
} lg_state;

void lg_path(char* out, size_t size, const char* name)
{
	snprintf(out, size, "%s%s", g_lg.logs, name);
}

int lg_switch(const char* name)
{
	char path[512];
	lg_path(path, sizeof(path), name);
	return lg_exists(path);
}

// The first line of a small file, trimmed, printable ASCII only (it goes into an HTTP header).
static void first_line(const char* name, char* out, size_t size)
{
	char path[512];
	lg_path(path, sizeof(path), name);
	lg_buf b = {0};
	out[0] = 0;

	if (lg_read_capped(path, 4096, 0, &b) == 0 && b.len)
	{
		size_t n = 0;

		for (size_t i = 0; i < b.len && b.p[i] != '\n' && b.p[i] != '\r' && n + 1 < size; i++)
		{
			const unsigned char c = (unsigned char)b.p[i];
			out[n++] = c >= 32 && c < 127 ? (char)c : '?';
		}

		while (n && out[n - 1] == ' ')
		{
			n--;
		}

		out[n] = 0;
	}

	lg_buf_free(&b);
}

void lg_config_init(const char* root, const char* relay_default, int in_title, int title_pid)
{
	memset(&g_lg, 0, sizeof(g_lg));
	snprintf(g_lg.root, sizeof(g_lg.root), "%s", root);
	snprintf(g_lg.logs, sizeof(g_lg.logs), "%s/logs/", root);
	g_lg.in_title = in_title;
	g_lg.title_pid = title_pid;
	snprintf(g_lg.relay_url, sizeof(g_lg.relay_url), "%s", relay_default ? relay_default : "");

	// The host tests name their relay (a host build has none of its own).
	const char* test_url = lg_plat_test_env("LOGGER_RELAY_URL");

	if (test_url)
	{
		snprintf(g_lg.relay_url, sizeof(g_lg.relay_url), "%s", test_url);
	}

	char other[256];
	first_line("logger-upload-url.txt", other, sizeof(other));

	if (other[0])
	{
		if (strncmp(other, "https://", 8) == 0)
		{
			snprintf(g_lg.relay_url, sizeof(g_lg.relay_url), "%s", other);
		}
		else
		{
			lg_log("logger-upload-url.txt does not hold an https:// address; the built-in relay stays");
		}
	}
}

static void console_id(char* out, size_t size)
{
	first_line("logger-console-id.txt", out, size);

	if (strlen(out) == 16 && strspn(out, "0123456789abcdef") == 16)
	{
		return;
	}

	unsigned char r[8];
	char path[512], text[18];
	lg_plat_seed(r, sizeof(r));

	for (int i = 0; i < 8; i++)
	{
		snprintf(text + i * 2, 3, "%02x", r[i]);
	}

	text[16] = '\n';
	lg_path(path, sizeof(path), "logger-console-id.txt");
	lg_write_atomic(path, text, 17);
	snprintf(out, size, "%.16s", text);
}

static void state_load(lg_state* s)
{
	char path[512];
	lg_path(path, sizeof(path), "logger-state.txt");
	lg_buf b = {0};
	memset(s, 0, sizeof(*s));

	if (lg_read_capped(path, 16384, 0, &b) == 0 && b.len)
	{
		for (char* line = strtok(b.p, "\r\n"); line; line = strtok(NULL, "\r\n"))
		{
			long long started = 0;
			int pid = 0;

			if (sscanf(line, "reported %lld %d", &started, &pid) == 2 && s->count < STATE_KEEP)
			{
				s->started[s->count] = started;
				s->pid[s->count] = pid;
				s->count++;
			}
			else
			{
				sscanf(line, "shelf_skipped %d", &s->shelf_skipped);
			}
		}
	}

	lg_buf_free(&b);
}

static void state_save(const lg_state* s)
{
	char path[512];
	lg_path(path, sizeof(path), "logger-state.txt");
	lg_buf b = {0};

	for (int i = 0; i < s->count; i++)
	{
		lg_buf_printf(&b, "reported %lld %d\n", s->started[i], s->pid[i]);
	}

	lg_buf_printf(&b, "shelf_skipped %d\n", s->shelf_skipped);
	lg_write_atomic(path, b.p, b.len);
	lg_buf_free(&b);
}

static int state_has(const lg_state* s, const lg_run* run)
{
	for (int i = 0; i < s->count; i++)
	{
		if (s->started[i] == run->started && s->pid[i] == run->pid)
		{
			return 1;
		}
	}

	return 0;
}

static void state_add(lg_state* s, const lg_run* run)
{
	if (s->count == STATE_KEEP)
	{
		memmove(s->started, s->started + 1, sizeof(s->started[0]) * (STATE_KEEP - 1));
		memmove(s->pid, s->pid + 1, sizeof(s->pid[0]) * (STATE_KEEP - 1));
		s->count--;
	}

	s->started[s->count] = run->started;
	s->pid[s->count] = run->pid;
	s->count++;
}

// ---- the outbox

static void remove_pair(const char* name_txt)
{
	char path[512], meta[512];
	lg_path(path, sizeof(path), name_txt);
	snprintf(meta, sizeof(meta), "%.*s.meta", (int)(strlen(path) - 4), path);
	unlink(path);
	unlink(meta);
}

static void trim(const char* prefix, int max_files, long long max_bytes)
{
	static char names[256][128];
	int count = 0;
	lg_list(g_lg.logs, prefix, ".txt", names, 256, &count);
	long long total = 0;

	for (int i = 0; i < count; i++)
	{
		char path[512];
		lg_path(path, sizeof(path), names[i]);
		total += lg_file_size(path);
	}

	// The oldest first (the names start with the date); one is always kept.
	for (int i = 0; i < count - 1 && (count - i > max_files || total > max_bytes); i++)
	{
		char path[512];
		lg_path(path, sizeof(path), names[i]);
		total -= lg_file_size(path);
		lg_log("%s: dropped (the %s keeps %d files and %lld MB at most)", names[i], prefix, max_files, max_bytes >> 20);
		remove_pair(names[i]);
	}
}

static int outbox_add(const lg_run* run, const lg_buf* report, const lg_report_info* info)
{
	char stamp[32], name[128], path[512], meta_path[512];
	lg_stamp(run->started, stamp, sizeof(stamp));
	snprintf(name, sizeof(name), "logger-outbox-%s-%d", stamp, run->pid);
	snprintf(path, sizeof(path), "%s%s.txt", g_lg.logs, name);
	snprintf(meta_path, sizeof(meta_path), "%s%s.meta", g_lg.logs, name);
	lg_buf meta = {0};
	lg_buf_printf(&meta, "build=%s\nend=%s\ngame=%s\npid=%d\nstarted=%lld\n", info->build, info->end, info->game, run->pid, run->started);
	const int bad = lg_write_atomic(meta_path, meta.p, meta.len) || lg_write_atomic(path, report->p, report->len);
	lg_buf_free(&meta);

	if (bad)
	{
		lg_log("%s: could not be written", name);
		return -1;
	}

	trim("logger-outbox-", LG_OUTBOX_MAX_FILES, LG_OUTBOX_MAX_BYTES);
	return 0;
}

static void meta_value(const lg_buf* meta, const char* key, char* out, size_t size)
{
	char k[32];
	snprintf(k, sizeof(k), "%s=", key);
	out[0] = 0;
	const char* at = meta->p ? strstr(meta->p, k) : NULL;

	if (at && (at == meta->p || at[-1] == '\n'))
	{
		at += strlen(k);
		size_t n = 0;

		while (at[n] && at[n] != '\n' && n + 1 < size)
		{
			const unsigned char c = (unsigned char)at[n];
			out[n] = c >= 32 && c < 127 ? (char)c : '?'; // an HTTP header holds ASCII
			n++;
		}

		out[n] = 0;
	}
}

static int s_notified;

// Once per process, when sending can never work (not for a network that is down: the console may be offline).
static void cannot_work(const char* why)
{
	lg_log("reports cannot be sent: %s", why);

	if (!s_notified)
	{
		s_notified = 1;
		lg_plat_notify("PS5SX3 cannot send its session reports (see logs/logger.log)");
	}
}

int lg_flush(int* retry_later)
{
	*retry_later = 0;

	if (lg_switch("logger-no-upload"))
	{
		return 0;
	}

	static char names[64][128];
	int count = 0;
	lg_list(g_lg.logs, "logger-outbox-", ".txt", names, 64, &count);

	if (!count)
	{
		return 0;
	}

	if (!g_lg.relay_url[0])
	{
		*retry_later = 1;
		return 0; // no relay in this build (a host build): the reports wait
	}

	char cid[24], tester[48];
	console_id(cid, sizeof(cid));
	first_line("logger-tester-name.txt", tester, sizeof(tester));
	int sent = 0;

	for (int i = 0; i < count; i++)
	{
		char path[512], meta_path[512];
		lg_path(path, sizeof(path), names[i]);
		snprintf(meta_path, sizeof(meta_path), "%.*s.meta", (int)(strlen(path) - 4), path);
		lg_buf report = {0}, meta = {0};

		if (lg_read_capped(path, LG_REPORT_MAX + 4096, LG_REPORT_MAX, &report) != 0 || !report.len)
		{
			lg_buf_free(&report);
			remove_pair(names[i]);
			continue;
		}

		lg_read_capped(meta_path, 4096, 0, &meta);
		char build[96], end[48], game[128], h[8][200];
		meta_value(&meta, "build", build, sizeof(build));
		meta_value(&meta, "end", end, sizeof(end));
		meta_value(&meta, "game", game, sizeof(game));
		const char* headers[8];
		snprintf(h[0], sizeof(h[0]), "Content-Type: text/plain; charset=utf-8");
		snprintf(h[1], sizeof(h[1]), "X-PS5SX2-App: PS5SX3");
		snprintf(h[2], sizeof(h[2]), "X-PS5SX2-Console: %s", cid);
		snprintf(h[3], sizeof(h[3]), "X-PS5SX2-Build: %s", build[0] ? build : "unknown");
		snprintf(h[4], sizeof(h[4]), "X-PS5SX2-End: %s", end[0] ? end : "ok");
		snprintf(h[5], sizeof(h[5]), "X-PS5SX2-Game: %s", game);
		snprintf(h[6], sizeof(h[6]), "X-PS5SX2-Tester: %s", tester);
		snprintf(h[7], sizeof(h[7]), "X-PS5SX2-Installer: PS5SX3-lg %s", LG_VERSION);

		for (int k = 0; k < 8; k++)
		{
			headers[k] = h[k];
		}

		lg_http_result r;
		const int rc = lg_https_post(g_lg.relay_url, headers, 8, report.p, report.len, &r);
		lg_buf_free(&report);
		lg_buf_free(&meta);

		if (rc != 0)
		{
			lg_log("%s: not sent: %s", names[i], r.error);

			if (strstr(r.error, "CA list") || strstr(r.error, "not an https"))
			{
				cannot_work(r.error);
			}

			*retry_later = 1;
			break;
		}

		if (r.status >= 200 && r.status < 300)
		{
			lg_log("%s: sent (%d)", names[i], r.status);
			remove_pair(names[i]);
			sent++;
		}
		else if (r.status >= 400 && r.status < 500 && r.status != 408 && r.status != 429)
		{
			char from[512], to[512];
			lg_log("%s: refused by the relay (%d %s): kept as logger-rejected-*", names[i], r.status, r.body);
			snprintf(from, sizeof(from), "%s", path);
			snprintf(to, sizeof(to), "%slogger-rejected-%s", g_lg.logs, names[i] + strlen("logger-outbox-"));
			rename(from, to);
			snprintf(from, sizeof(from), "%s", meta_path);
			snprintf(to, sizeof(to), "%slogger-rejected-%.*s.meta", g_lg.logs, (int)(strlen(names[i]) - strlen("logger-outbox-") - 4),
				names[i] + strlen("logger-outbox-"));
			rename(from, to);
			trim("logger-rejected-", LG_REJECTED_KEEP, 1ll << 40);
		}
		else
		{
			lg_log("%s: the relay is busy or not ready (%d %s): it waits in the outbox", names[i], r.status, r.body);
			*retry_later = 1;
			break;
		}
	}

	return sent;
}

// ---- the runs

typedef struct pending_run
{
	int pid;
	long long started;
	long long gone_since; // when it was first seen over (it is reported a poll later: its last lines land meanwhile)
} pending_run;

static pending_run s_pending[LG_RUNS];

void lg_config_set_title_started(long long started)
{
	g_lg.title_started = started;
}

int lg_run_over(const lg_run* run)
{
	if (g_lg.in_title)
	{
		// The title runs alone: every run but this one is over. This one is its pid AND its start: a run before a restart (a kernel
		// panic's) often had the same pid, and was taken for this one and never reported (TB13.2).
		return run->pid != g_lg.title_pid || (g_lg.title_started && run->started != g_lg.title_started) ||
			run->started < lg_now() - 7 * 24 * 3600;
	}

	const long long boot = lg_plat_boot_time();

	if (boot && run->started + 5 < boot)
	{
		return 1; // before the console's last start
	}

	return lg_plat_pid_alive(run->pid) == 0;
}

int lg_scan(int* reported)
{
	*reported = 0;
	lg_state st;
	state_load(&st);
	int queued = 0, changed = 0;
	char cid[24] = "", tester[48] = "";

	// The oldest run first.
	for (int index = LG_RUNS - 1; index >= 0; index--)
	{
		lg_run run;

		if (lg_read_run(index, &run) != 0 || state_has(&st, &run) || !lg_run_over(&run))
		{
			continue;
		}

		// The ELF loader's program waits a poll before it reports a run that just ended (the host tests' single pass does not).
		if (!g_lg.in_title && !lg_plat_test_env("LOGGER_ONCE"))
		{
			pending_run* p = NULL;

			for (int i = 0; i < LG_RUNS; i++)
			{
				if (s_pending[i].pid == run.pid && s_pending[i].started == run.started)
				{
					p = &s_pending[i];
				}
			}

			if (!p)
			{
				for (int i = 0; i < LG_RUNS; i++)
				{
					if (s_pending[i].gone_since + 3600 < lg_now())
					{
						s_pending[i].pid = run.pid;
						s_pending[i].started = run.started;
						s_pending[i].gone_since = lg_now();
						break;
					}
				}

				continue;
			}

			if (lg_now() - p->gone_since < 3)
			{
				continue;
			}
		}

		state_add(&st, &run);
		changed = 1;
		(*reported)++;

		if (lg_switch("logger-no-upload"))
		{
			lg_log("run of pid %d: not reported (logger-no-upload)", run.pid);
			continue;
		}

		if (!cid[0])
		{
			console_id(cid, sizeof(cid));
			first_line("logger-tester-name.txt", tester, sizeof(tester));
		}

		char note_path[512];
		lg_path(note_path, sizeof(note_path), "logger-note.txt");
		lg_buf note = {0};
		lg_read_capped(note_path, 2000, 2000, &note);

		for (size_t i = 0; i < note.len; i++)
		{
			note.p[i] = note.p[i] == '\n' || note.p[i] == '\r' ? ' ' : note.p[i];
		}

		lg_buf report = {0};
		lg_report_info info;
		const int built = lg_report_build(&run, st.shelf_skipped, tester, cid, note.p, &report, &info);

		if (built == 0 && !info.problem && !info.games && !note.len && !lg_switch("logger-send-shelf-logs"))
		{
			st.shelf_skipped++;
			lg_log("run of pid %d: only the shelf, ended normally: counted, not sent (%d since the last report; logger-send-shelf-logs sends these too)",
				run.pid, st.shelf_skipped);
		}
		else if (built == 0 && outbox_add(&run, &report, &info) == 0)
		{
			lg_log("run of pid %d: report queued: %s, %s, %zu bytes", run.pid, info.end, info.game[0] ? info.game : "no game", report.len);
			st.shelf_skipped = 0;
			queued++;

			if (note.len)
			{
				unlink(note_path);
			}
		}
		else
		{
			lg_log("run of pid %d: no report could be made", run.pid);
		}

		lg_buf_free(&note);
		lg_buf_free(&report);
	}

	if (changed)
	{
		state_save(&st);
	}

	return queued;
}

void lg_resident(void)
{
	char lock_path[512];
	lg_path(lock_path, sizeof(lock_path), "logger.lock");
	const int lock = lg_lock(lock_path);

	if (lock < 0)
	{
		lg_log("another logger is running (logger.lock): this one leaves");
		return;
	}

	lg_log("logger %s running (relay %s)", LG_VERSION, g_lg.relay_url[0] ? "set" : "none: the reports only wait in the outbox");

	if (lg_plat_pid_alive((int)getpid()) != 1)
	{
		cannot_work("this system does not say whether a process runs (kill(pid, 0)); runs are reported at the title's next start");
	}

	unsigned backoff = 60;
	long long next_flush = 0;
	const char* once = lg_plat_test_env("LOGGER_ONCE");

	for (;;)
	{
		int reported = 0, retry = 0;

		if (lg_scan(&reported) > 0)
		{
			next_flush = 0;
			backoff = 60;
		}

		if (lg_now() >= next_flush)
		{
			lg_flush(&retry);

			if (retry)
			{
				next_flush = lg_now() + backoff;
				backoff = backoff * 2 > 3600 ? 3600 : backoff * 2;
			}
			else
			{
				next_flush = lg_now() + 3600;
				backoff = 60;
			}

			lg_https_cleanup();
		}

		if (once)
		{
			break;
		}

		lg_sleep_ms(LG_POLL_SECONDS * 1000);
	}

	lg_unlock(lock);
}

int lg_run_once(void)
{
	char lock_path[512];
	lg_path(lock_path, sizeof(lock_path), "logger.lock");
	const int lock = lg_lock(lock_path);

	if (lock < 0)
	{
		return 0; // the ELF loader's program runs: it reports
	}

	int reported = 0, retry = 0;
	const int queued = lg_scan(&reported);
	const int sent = lg_flush(&retry);
	lg_https_cleanup();
	lg_unlock(lock);

	if (reported || sent)
	{
		lg_log("the title's own pass: %d run(s) over, %d report(s) queued, %d sent%s", reported, queued, sent, retry ? ", the rest wait in the outbox" : "");
	}

	return queued;
}
