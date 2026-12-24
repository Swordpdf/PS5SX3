/* PS5SX3 Helper, version 22: the app.db watch. Wakes the tile thread within microseconds of SceShellCore writing the home screen's
 * database (/system_data/priv/mms/app.db), so the system's "Unsupported Disc" rows (NPXS4014x) it turns back on are hidden again before
 * the home screen draws them (the home UI reads the row ~100 ms after the shell's write; helper 21 looked every 250 ms at best).
 *
 * How (no trigger, no schema change, nothing in the shell; nothing written, no SQLite here):
 *   - kqueue EVFILT_VNODE (NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_DELETE | NOTE_RENAME, EV_CLEAR) on app.db, app.db-wal and
 *     app.db-journal (when they are there) and on the mms folder (a -wal / -journal / -shm that appears or goes, app.db replaced).
 *     A folder event counts only when one of app.db's own files appeared, went or was replaced (other databases' journals live there too).
 *   - Each change seen is a "look now" (appdb_watch_check returns 1), then two more looks 10 ms and 50 ms later: in WAL mode the shell
 *     writes the -wal before the wal-index (-shm) says the commit is there, so the first look can still read the old row.
 *   - The settle watch: after each change, app.db's signature (below) is sampled every 10 ms until it has been still for 100 ms (1 s at
 *     most): the commit point (WAL: the -shm header; rollback: the journal going, the change counter) gives one more look, without an event.
 *   - The signature: stat (there, inode, size, mtime) of app.db, app.db-wal and app.db-journal, the inode of app.db-shm, app.db's 4-byte
 *     file change counter (offset 24, raised by every commit in rollback mode) and the -shm's first 48 bytes (the wal-index header: its
 *     iChange and mxFrame move with every WAL commit), read with pread through the descriptors kept open. No lock taken, nothing written.
 *   - At most 50 looks a second (4 at once, then one every 20 ms): a burst of writes (an app install) is not a busy loop.
 *   - Our own writes: appdb_watch_ignore_until(t) right after the helper's own COMMIT: what is seen up to t is not reported, unless the
 *     signature moved since that call (the shell wrote after us): then it is; the settle watch runs from t for a commit that straddles t.
 *   - kqueue's self-check: every 2 s the signature is sampled; a change with no event since the last sample (twice in a row) means kqueue
 *     says nothing for this file system: the watch goes on in poll mode (logged).
 *   - Poll mode (no kqueue, kqueue() or the first EV_ADD failed, or the self-check gave up): the signature sampled every 25 ms (stats and
 *     two preads: microseconds, no drive, no lock).
 *   - Logs once per run: the mode and the files at the start, the journal kind app.db's header says (byte 18: 1 rollback, 2 WAL), each
 *     journal file the first time it is seen, a switch to poll mode, and a summary at appdb_watch_stop.
 *   - flags/noappdbwatch: no watch (appdb_watch_start returns APPDB_WATCH_OFF, appdb_watch_check always 0).
 *
 * THE DESCRIPTOR RULE (POSIX record locks): closing ANY descriptor of a file drops every fcntl lock this process holds on that file,
 * including the locks of an SQLite connection that is open in the process on another descriptor (SQLite's unix VFS defers its own closes
 * for this reason, but it cannot know of ours). So, while any SQLite connection to app.db may be open in the process:
 *   - app.db, app.db-wal, app.db-journal and app.db-shm are each opened once (O_RDONLY) and their descriptors are NEVER closed;
 *   - one that is deleted or replaced (NOTE_DELETE / NOTE_RENAME, or another inode under its name) is "parked": taken out of the kqueue,
 *     left open, and used again if its inode comes back under its name (a start after a stop). A parked descriptor is never closed;
 *   - appdb_watch_stop closes only the kqueue and the folder's descriptor (no lock lives on those) and parks the files' descriptors: it is
 *     safe to call with a connection open. The process's end closes them;
 *   - app.db-journal in DELETE mode comes and goes with every write: after it went 3 times it is no longer opened (the folder's events
 *     see it come and go), so the parked descriptors stay few; at most 24 descriptors of these files are ever opened in a process
 *     (after that: poll mode, which needs no new descriptor);
 *   - -shm is never in the kqueue (SQLite writes it through mmap: no event), only read.
 *
 * Threads: every call from one thread (the tile thread: the helper's SQLite is built THREADSAFE=0 and all app.db work stays there).
 * The wait (helper 22's wiring): appdb_watch_wait(timeout), ONE flat kqueue (the module's) holding the vnode knotes and, as EVFILT_READ,
 * the descriptors the thread adds with appdb_watch_add_read (its wake pipe). No kqueue is nested in another or polled (ShadowMount+ proves
 * this flat form on the PS5: its scanner's kqueue with vnode knotes and a wake pipe). The vnode events the wait takes are kept for
 * appdb_watch_check (the next check reports them); EVFILT_READ events a check's own drain meets are kept for the next wait. In poll mode
 * and when off the wait is poll() on the added descriptors. appdb_watch_fd() stays for the tests.
 *
 * Copyright (C) 2026 swordpdf
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef PS5SX3_APPDB_WATCH_H
#define PS5SX3_APPDB_WATCH_H

#include <stddef.h>
#include <stdint.h>

enum {
    APPDB_WATCH_OFF = 0,    /* flags/noappdbwatch (or not started) */
    APPDB_WATCH_POLL = 1,   /* the signature every 25 ms */
    APPDB_WATCH_KQUEUE = 2, /* kqueue events, the signature every 2 s as a self-check */
};

/* Starts the watch (once; again after appdb_watch_stop): the mode. Opens the files that are there; app.db missing is not an error (the
 * folder's events or the next sample open it when it comes). */
int appdb_watch_start(void);
/* The kqueue's descriptor to wait on (readable: call appdb_watch_check), -1 in poll mode or when off. */
int appdb_watch_fd(void);
/* Drains the events / samples the signature when due, at `now_ms` (plat_now_ms). 1: app.db may have changed: read the rows now.
 * Rate-capped (APPDB_WATCH_BURST at once, then one per APPDB_WATCH_REFILL_MS); a capped look is not lost, it comes at
 * appdb_watch_next_recheck_ms(). */
int appdb_watch_check(uint64_t now_ms);
/* When appdb_watch_check should be called next without an event: a follow-up look (+10, +50 ms), a capped look, the end of an ignore
 * window, the next sample (settle 10 ms, poll 25 ms, kqueue self-check 2 s). 0: now; UINT64_MAX: nothing planned (off). */
uint64_t appdb_watch_next_recheck_ms(void);
/* The helper's own write: called right after its COMMIT (the events of that write are queued by then). Changes seen until `until_ms`
 * are taken as ours; at `until_ms` the signature is compared with the one taken here: moved -> reported (someone wrote after us), still
 * -> the settle watch runs from there. Calling it again (before and after a write) keeps the last call's signature. Keep the window
 * short (a few ms past the commit). */
void appdb_watch_ignore_until(uint64_t until_ms);
/* Stops: the kqueue and the folder's descriptor closed, the files' descriptors parked (THE DESCRIPTOR RULE above), the summary logged. */
void appdb_watch_stop(void);

/* Helper 22: a descriptor of the caller's (a wake pipe's read end; never closed while added) waited on next to app.db's events, reported
 * as `tag` (a bit, not APPDB_WATCH_READY_DB) by appdb_watch_wait. Kept across appdb_watch_stop / appdb_watch_start and a switch to poll
 * mode (added again). 0 on success, -1 when APPDB_WATCH_MAX_READS are added. */
#define APPDB_WATCH_MAX_READS 4
#define APPDB_WATCH_READY_DB  0x80000000u /* appdb_watch_wait: app.db's knotes fired (call appdb_watch_check) */
int appdb_watch_add_read(int fd, unsigned tag);
/* Helper 22: waits up to `timeout_ms` (0: a look; negative: 0) for app.db's events or an added descriptor: the tags of the descriptors
 * that are readable, | APPDB_WATCH_READY_DB when app.db's knotes fired (kept for appdb_watch_check); 0 on the timeout. */
unsigned appdb_watch_wait(int timeout_ms);
/* Helper 22: app.db's own descriptor (O_RDONLY, NEVER closed: the caller uses it for F_GETLK and pread only), -1 when none is open. */
int appdb_watch_db_fd(void);
/* Helper 22: app.db's journal kind from its header (byte 18): 1 rollback, 2 WAL, 0 not read. */
int appdb_watch_journal_kind(void);

#define APPDB_WATCH_POLL_MS       25   /* poll mode's sample */
#define APPDB_WATCH_SETTLE_STEP_MS 10  /* the settle watch's sample */
#define APPDB_WATCH_SETTLE_MS     100  /* ... until the signature was still this long */
#define APPDB_WATCH_SETTLE_WAL_MS 300  /* ... in WAL mode (header byte 18 = 2): a loaded /system_data fsync between the -wal frames and the
                                        * -shm header can take longer than 100 ms, and the -shm header is the WAL commit's only signal */
#define APPDB_WATCH_SETTLE_MAX_MS 1000 /* ... and no longer than this after the change that started it */
#define APPDB_WATCH_FOLLOW1_MS    10   /* the follow-up looks after a change */
#define APPDB_WATCH_FOLLOW2_MS    50
#define APPDB_WATCH_VERIFY_MS     2000 /* kqueue mode's self-check */
#define APPDB_WATCH_MISSES        2    /* self-check misses in a row before poll mode */
#define APPDB_WATCH_BURST         4    /* the rate cap: looks at once ... */
#define APPDB_WATCH_REFILL_MS     20   /* ... then one per 20 ms (50 a second) */
#define APPDB_WATCH_JOURNAL_LIVES 3    /* app.db-journal deleted this often: no longer opened */
#define APPDB_WATCH_MAX_OPENS     24   /* the files' descriptors opened in a process at most */

/* The folder (the console's: "/system_data/priv/mms"; the host tests give their own before appdb_watch_start). */
extern const char *g_appdb_watch_dir;
/* For the tests: poll mode even where kqueue is there. */
extern int g_appdb_watch_force_poll;

/* What the watch counted (the summary line; the tests). */
typedef struct appdb_watch_stats {
    int mode;
    unsigned events;       /* kevents drained */
    unsigned dir_events;   /* of them, the folder's */
    unsigned dir_ignored;  /* folder events that were not app.db's files */
    unsigned changes;      /* changes seen (events, samples) */
    unsigned settle_moves; /* of them, seen by the settle watch */
    unsigned reports;      /* appdb_watch_check returned 1 */
    unsigned capped;       /* looks put off by the rate cap */
    unsigned ignored;      /* changes inside an ignore window */
    unsigned own_dropped;  /* ignore windows that ended with the signature still (our own write only) */
    unsigned samples;
    unsigned misses;       /* self-check: a change kqueue did not report */
    unsigned rescans;
    unsigned opened;       /* descriptors of the files opened (this process) */
    unsigned parked;       /* descriptors parked (this process) */
    unsigned reused;       /* parked descriptors taken back */
    unsigned journal_lives;
    int journal_by_folder; /* app.db-journal no longer opened */
    int header_journal;    /* app.db's byte 18: 1 rollback, 2 WAL, 0 not read */
} appdb_watch_stats;
void appdb_watch_get_stats(appdb_watch_stats *out);

/* For the tests: every descriptor of app.db's files the module opened in this process (open and parked); their number. */
int appdb_watch_test_fds(int *out, int max);
/* For the tests, between scenarios (stopped only): the process's descriptor bookkeeping and "once" log lines forgotten (the
 * descriptors are NOT closed: they stay open to the test process's end). */
void appdb_watch_test_forget(void);

#ifdef APPDB_WATCH_FAKE_KQ
/* The host tests' kqueue (Linux has none: tools/ps5/tests/dischelper/appdb_watch_test.c models FreeBSD's EVFILT_VNODE): FreeBSD's
 * struct kevent and constants, as the PS5 payload SDK's sys/event.h has them. */
#include <time.h>
struct kevent {
    uintptr_t ident;
    short filter;
    unsigned short flags;
    unsigned int fflags;
    intptr_t data;
    void *udata;
};
#define EVFILT_READ (-1)
#define EVFILT_VNODE (-4)
#define EV_ADD    0x0001
#define EV_DELETE 0x0002
#define EV_CLEAR  0x0020
#define EV_ERROR  0x4000
#define NOTE_DELETE 0x0001
#define NOTE_WRITE  0x0002
#define NOTE_EXTEND 0x0004
#define NOTE_ATTRIB 0x0008
#define NOTE_LINK   0x0010
#define NOTE_RENAME 0x0020
#define EV_SET(kevp_, a, b, c, d, e, f) do { \
    (kevp_)->ident = (a); (kevp_)->filter = (b); (kevp_)->flags = (c); (kevp_)->fflags = (d); (kevp_)->data = (e); (kevp_)->udata = (f); \
} while (0)
int kqueue(void);
int kevent(int kq, const struct kevent *changes, int nchanges, struct kevent *events, int nevents, const struct timespec *timeout);
#endif

#endif
