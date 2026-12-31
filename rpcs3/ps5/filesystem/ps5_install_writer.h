// RPCS3-PS5 (PS5SX3 TB9): where an install's files are written: the writer of a package install (Crypto/unpkg.cpp).
//
// What the console does to a title's writes (the testers' TB1-TB8 session reports; ps5_fswrites.h): a title writes at full speed for a
// while, then about 2 MiB a second, whatever the way of writing, and the allowance refills only while the title does not write. In the
// 133 package installs of 1.5 GiB or more of the reports, the speed fell after a median of about 2 GiB (37 MiB/s before, the median) to
// 2.07 MiB/s (the median of the plateau; 124 of the 133 slowed down): Max Payne 3 (13.9 GB) took 1 h 40 min, God of War: Ascension
// (34.9 GB) 4 h 26 min. Each write() call costs about 3.3 ms whatever its size, so big pieces matter while the allowance lasts; and the
// writes of another process (an FTP payload) do not spend the title's allowance, which is what a helper process would do with these files.
//
// So the install hands its files to a writer: make_dir, create, write (pieces, in order), close, and finish (everything written, one
// sync). The title's own writer (the local backend, here) writes on threads of its own ("PKG Writer n") while the install's threads read
// and decrypt the next pieces, in pieces of 8 MiB, with no sync per file and one sync at the end. PS5SX3 TB11: the helper backend, the
// same lanes with each lane's files opened, written and closed by the PS5SX3 Helper (a process the ELF loader started, whose writes the
// console does not slow down) over its write service (rpcs3/ps5/helper/write_service.h), when it answers; see make_writer() below.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"
#include "ps5/filesystem/ps5_hdd0.h"
#include "Utilities/File.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::install
{
	// A buffer of the writer's for one piece of a file: take() gives it, the caller puts `size` bytes in it, write() (or release()) gives
	// it back. `capacity` is piece_size() and some room after it (a decrypter that works in 16-byte blocks may write a little past the
	// piece's data).
	struct piece
	{
		u8* data = nullptr;
		usz size = 0;
		usz capacity = 0;
		u32 slot = 0;
	};

	// How far an install's writes are, all its files together.
	struct counters
	{
		u64 queued = 0;   // bytes handed to the writer
		u64 written = 0;  // bytes the storage took
		u64 files = 0;    // files created
		u64 waiting = 0;  // pieces handed to the writer and not written yet
	};

	class writer
	{
	public:
		virtual ~writer() = default;

		// Who writes, for the log: "the title" or "the helper".
		virtual std::string_view name() const = 0;

		// The size of the pieces take() gives.
		virtual usz piece_size() const = 0;

		// A folder and its parents, there when the call returns. False when it cannot be made (error() says why).
		virtual bool make_dir(const std::string& path) = 0;

		// Starts a file of about `size` bytes: creates it, or empties the file that is there when `overwrite` (without it, a file that is
		// there is an error, as fs::write_new). The file's number (never 0), or 0 when the writer has failed; a creation that fails later,
		// on the writer's side, fails the writer (failed(), finish()).
		virtual u32 create(const std::string& path, u64 size, bool overwrite) = 0;

		// A buffer for the next piece. Waits while every buffer is on its way to the storage: the writer sets the install's pace.
		virtual piece take() = 0;

		// Writes p.size bytes at `offset` of the file, after the pieces given before it, and gives the buffer back. A piece of a file that
		// failed, or given after abort(), is given back unwritten.
		virtual void write(u32 file, u64 offset, piece&& p) = 0;

		// Gives back a buffer that is not written (a read that ended the file).
		virtual void release(piece&& p) = 0;

		// The file has all its pieces: closed once they are written.
		virtual void close(u32 file) = 0;

		// Waits until every piece is written and every file closed, then syncs once. True when nothing failed and nothing was dropped.
		virtual bool finish() = 0;

		// Drops what waits (the install was stopped and its files are removed): finish() still waits for what is being written.
		virtual void abort() = 0;

		virtual bool failed() const = 0;
		virtual std::string error() const = 0; // the first failure, for the log
		virtual bool no_room() const { return false; } // it failed because the storage has no room for more
		virtual counters count() const = 0;

		// For the line at the end of the install: what was written, and what the console's calls took.
		virtual std::string summary() const = 0;
	};

	struct options
	{
		u32 lanes = 4;                          // files written at once (each file on one lane: its pieces in order)
		u32 buffers = 0;                        // pieces in flight at most, all lanes together (0: twice the lanes, and two; fewer for
		                                        // a small install, see expected_bytes)
		usz piece = 8u << 20;                   // the size of a piece
		u64 expected_bytes = 0;                 // about what the install writes (0: unknown): no more buffers than its pieces and one
		std::string label;                      // the install, for the log ("BLUS30127", or a package's file name)
		std::function<void(u64 bytes)> on_written; // called on a writing thread when a piece is on the storage
	};

	// The helper backend's terms (PS5SX3 Helper version 3 and later). The title sends the helper ELF to the ELF loader
	// (127.0.0.1:9021) once a run; the rest of that connection is the helper's stdin and stdout (its configuration line in, its log
	// lines out); the writes go over the helper's own service port, which several connections can use and a title that restarts can
	// reconnect to. Not 9078/9079: another PS5 port of RPCS3 uses the same title ID and folder, and its helper listens there.
	struct helper_terms
	{
		u16 port = 9070;             // the helper's service port
		u16 spare_port = 9071;       // when a helper of another version holds the first and does not quit
		u32 answer_ms = 3000;        // its answer to the version request must come within this
		u32 retry_ms = 10000;        // a helper that did not answer is not asked again before this (the title writes meanwhile)
		usz max_piece = 8u << 20;    // the most data a write message carries (the helper may ask for less)
		u64 window = 64ull << 20;    // the bytes the title may have sent and not seen written (one piece a lane: 4 x 8 MiB)

		// PS5SX3: the title's root by the name the helper has for it (the title's /app0 is a folder of /data there); empty: `title_root` below.
		// Only a helper of this root is used: two of them run when one was started for another folder (sent by an autoloader, it works on the
		// folder of the installed title, while PS5SX3 runs from /data/rpcs3), the first holds `port`, the other `spare_port`, and the paths
		// are sent without the root. (AI-assisted)
		std::string root;
	};

	// The helper's writer is used for the installs from now on (the launcher calls this when ps5.yml lets the PS5SX3 Helper run):
	// `title_root` is the title's root as the title sees it (ps5::paths::root()); the paths under it go to the helper relative to it, the
	// others are written by the title. An empty root: never the helper.
	void use_helper(std::string title_root, helper_terms terms = {});

	// PS5SX3 TB14: folders outside the title's root that the helper writes to as well: the game data folder (dev_hdd0) on a USB drive or extended
	// storage (ps5_hdd0.h). A helper of version 6 or later is told them on each connection (write_service.h WS_ROOTS: it checks them and makes
	// them when missing); the paths under them then go to it as "@<n>/...". An older helper, or one that refuses them: the title writes there
	// itself, as for any path outside the root (the [HDD0] log says which). Empty: none.
	void set_helper_roots(std::vector<std::string> folders);

	// PS5SX3 TB14: what the helper said of those folders the last time one was asked: 1 it writes there, 0 not asked yet, -1 it does not.
	int helper_roots_state();

	// PS5SX3 TB14: the type of the file system at `path` (a drive's own folder, or a game data folder) as the helper's statfs() names it
	// ("exfatfs", "msdosfs", "ufs"; write_service.h WS_FSINFO, helper version 6), and its free bytes; "" and `why` when the helper does not
	// answer or is older. A title cannot ask statfs() itself (ps5_fsinfo.h).
	std::string helper_fs_type(const std::string& path, u64* free_bytes, std::string& why);

	// PS5SX3 TB16.1: all of WS_FSINFO's answer (ps5_hdd0.h helper_fs: helper version 15 adds the size, the read-only flag and the helper's own
	// write there). A title's statvfs() of a drive gives its own root's numbers, and its own write at a drive's top may fail where the
	// helper's does not. Not answered (`why` set) when the helper is not used, does not answer or is older than version 6.
	ps5::hdd0::helper_fs helper_fs_info(const std::string& path, std::string& why);

	// The helper makes these folders where they are not there (write_service.h WS_ROOTS), open to the title: the top of extended storage takes
	// no folder from a title, while one that is there and open is the title's to use. False (`why` set) when it did not. (AI-assisted)
	bool helper_makes_folders(const std::vector<std::string>& folders, std::string& why);

	// PS5SX3 TB19.8: the console's own storage (/data) as the helper sees it: its free bytes, -1 when the helper does not answer. A title's
	// statvfs() answers 64 GB total and 16 GB free for every place on every console (TB19.7: 400 reports of 400, the console's storage
	// too, one console's 633 GB free among them), so it is no measure of the console's room either.
	long long console_free_bytes();

	// Whether `bytes` more cannot fit on the storage `path` is on: more than the free bytes the PS5SX3 Helper counts there, less what the PS5
	// keeps for itself once that is known (note_no_room). `words` gets the numbers, for the log. False when nobody can say (no helper).
	// (AI-assisted)
	bool no_room_for(const std::string& path, u64 bytes, std::string& words);

	// The PS5 refused a write on the storage `path` is on for want of room: what the helper still counts as free there is what the PS5 keeps
	// for itself (1 to 5 GB on most consoles seen; more than 8 GB is not taken for that), for no_room_for in this run. Logged. (AI-assisted)
	void note_no_room(const std::string& path);

	// PS5SX3 TB12.1: whether the title's own files go through the helper too (title_files() as fs's remote writer) while use_helper() names
	// one. Off by default (ps5.yml "Helper File Writes"); package installs and savestates use the helper either way.
	void set_title_file_routing(bool on);

	// The writer for an install: the helper's when use_helper() was called and the helper answers its version request (version 3 or
	// later) within helper_terms::answer_ms, on its port or the spare one; the title's own otherwise (and the helper asked again after
	// helper_terms::retry_ms at the earliest). The PKG log says which (and the summary how much each wrote).
	std::unique_ptr<writer> make_writer(options opt);

	// PS5SX3 TB13: waits (at most `wait_ms`, asking every half second, while `stop` does not say true) until the helper use_helper() named answers
	// its version request as one with the write service, on its port or the spare one. True at once when it does; false (and `why` says why)
	// when use_helper() named none, or it did not answer in time. A helper that answers is asked again at once by the next make_writer() (the
	// wait after a helper that did not answer, helper_terms::retry_ms, is taken off). For the launcher, which starts the helper and waits for it
	// before a package pass, so that an install does not start with the title's own (slow) writes while the helper is still on its way.
	bool helper_answers(u32 wait_ms, const std::function<bool()>& stop, std::string* why = nullptr);

	// The title's own writer, whatever the settings (the tests use it).
	std::unique_ptr<writer> make_local_writer(options opt);

	// What the install in progress has written: zeros when none runs. One install at a time (the latest writer made).
	struct activity
	{
		bool active = false;
		std::string backend;
		u64 written = 0;     // bytes on the storage since its writer was made
		u64 queued = 0;      // bytes handed to its writer
		u64 waiting = 0;     // pieces waiting to be written
		u64 write_calls = 0; // the console's write calls so far (with the helper: its write requests, each answered once written)
		u64 write_ns = 0;    // the time they took
		u64 files = 0;       // files created
		u64 create_calls = 0; // the console's file creations so far (the title's writer)
		u64 create_ns = 0;    // the time they took
	};

	activity current();

	// Follows the install in progress (current()) from its waiting loop: every 10 s the log line "<label>: N MiB written, X MiB/s over the
	// last 10 s", and once, when the console slows the writes down, a line that says so. Slowed down: less than 10 MiB/s over the last 10 s
	// while pieces waited for the storage in at least 8 of those 10 s (the reading and decrypting were ahead: the writes were the limit,
	// not a slow USB drive) and the console's write calls took a quarter of a second or more each (not the cost of many small files), from
	// the install's 10th second on.
	class monitor
	{
	public:
		explicit monitor(std::string label, std::string log_area = "PKG");

		// Call often (the waiting loops tick every 5 to 20 ms). True when the slowdown was seen now (once).
		bool tick();

		bool slowed() const { return m_slowed_at_mib != umax; }
		u64 slowed_at_mib() const { return m_slowed_at_mib; }
		double rate() const { return m_rate; }    // MiB/s over the last 10 s (0 for the first 10 s: see rate_so_far())
		double rate_so_far() const;               // MiB/s from the start to the last sample
		u64 written() const { return m_written; } // bytes, at the last sample (once a second; current() has them as they are)
		double seconds() const;

	private:
		struct sample
		{
			double t;
			u64 written;
			bool waiting;
			u64 write_calls;
			u64 write_ns;
			u64 files;
			u64 create_calls;
			u64 create_ns;
		};

		std::string m_label;
		std::string m_area;
		double m_start;
		double m_next_line = 10.0;
		double m_next_sample = 0.0;
		u64 m_written = 0;
		double m_written_t = 0.0;
		double m_rate = 0.0;
		u64 m_slowed_at_mib = umax;
		std::vector<sample> m_samples; // one a second, the last 11 seconds
	};

	// PS5SX3 TB15: what the console's notifications say while a disc's own packages go in at its first start (Emu/System.cpp: PKGDIR,
	// INSDIR, PS3_EXTRA; rpcs3::utils::install_pkg). Nothing is drawn then: the launcher's screen is gone and the game's is not there yet,
	// so the screen stays black for the whole install. A tester's Resistance 3 (BCES01118, an ISO: 1.9 GB written in its first 48 s, the
	// writes slowing down) was closed after about a minute twice and reported as a black screen; every kill starts the install again.
	// One notice when the install starts (how much), one a minute with how far it is (all the packages together, by their sizes), one at
	// the end. The texts are ASCII (the notification's font).
	class disc_install_notices
	{
	public:
		// `label`: the title ID (or "the disc"); `sizes`: each package's size in bytes, in the order they are installed (0 when unknown).
		disc_install_notices(std::string label, std::vector<u64> sizes);

		std::string start() const;

		// While package `index` is at `percent` (0-100) of its own, `seconds` after the object was made: a notice once a minute (the
		// first a minute after the start), empty when none is due.
		std::string tick(double seconds, usz index, u32 percent);

		// How far all the packages together are, 0-100.
		u32 overall(usz index, u32 percent) const;

		std::string done() const;

		// The install the PS5 build's install_pkg reports to: set by a scope around each package (ps5_callbacks.cpp), null otherwise.
		static disc_install_notices* active();
		usz index() const { return m_index; }
		double seconds() const; // since the object was made (steady clock)

		class scope
		{
		public:
			scope(disc_install_notices& n, usz index);
			~scope();
			scope(const scope&) = delete;
			scope& operator=(const scope&) = delete;
		};

	private:
		std::string m_label;
		std::vector<u64> m_sizes;
		u64 m_total = 0;
		usz m_index = 0;
		double m_next = 60.0;
		double m_made;
	};

	// PS5SX3 TB12: one file written through the PS5SX3 Helper, for a writer that is not an install: a savestate (Emu/System.cpp writes the state
	// into a temporary file next to its name, syncs it and renames it; the title's own writes of a 186 MiB state took 93 s at the console's
	// ~2 MiB/s, in bursts, with nothing on the screen). How it went, for the log and for the caller's check before the rename.
	struct helper_file_status
	{
		std::atomic<u64> by_helper{0}; // bytes the helper confirmed written
		std::atomic<u64> by_title{0};  // bytes the title wrote (the helper stopped answering in the middle: the title wrote the rest)
		std::atomic<bool> dropped{false};
		std::atomic<bool> failed{false};

		void fail(std::string why)
		{
			std::lock_guard lock(m_mutex);

			if (!failed.exchange(true))
			{
				m_error = std::move(why);
			}
		}

		std::string error() const
		{
			std::lock_guard lock(m_mutex);
			return m_error;
		}

	private:
		mutable std::mutex m_mutex;
		std::string m_error;
	};

	// The file at `path` (there already: the caller created it, empty) opened for writing by the helper, as an fs::file whose write(), seek(),
	// size(), trunc() and sync() go to the helper's write service (one connection of its own; the pieces at most the helper's WS_MAX_DATA)
	// and whose reads are the title's own. Used when use_helper() was called, `path` is under that root and the helper answers its version
	// request within helper_terms::answer_ms (and is not asked again within retry_ms after it did not, as for an install). An empty
	// fs::file otherwise, and `why` says why: the caller keeps its own file. When the connection fails in the middle (the helper gone, or
	// no answer for 120 s) the title opens the file again (nothing cut) and writes the rest itself from the piece the helper had not
	// confirmed. An error the helper reports (ENOSPC, EIO) is kept in `status` (failed, error()) and the writes after it are dropped: the
	// caller checks status before it renames the file into place.
	fs::file open_helper_file(const std::string& path, std::shared_ptr<helper_file_status>& status, std::string& why);

	// PS5SX3 TB12: the title's own files through the PS5SX3 Helper (fs::remote_writer, Utilities/File.h). Past its first ~1.3 GiB, a
	// title's create, close (its write buffer written out), rename and mkdir under its folder take ~1 s each and its data ~0.5 MiB/s
	// (Devil May Cry 4's game-data install ~3 h, Max Payne 3's 2 h); the helper's do not. use_helper() sets this one in Utilities/File.cpp
	// (use_helper({}) takes it out); it covers the paths under the title's root. One connection to the helper's write service for every
	// thread (a mutex; the calls are short, one request at a time), each call answered within title_call_ms or the connection is dropped
	// (a game thread waits no longer for a hung helper), made again after title_idle_ms without a call (the helper closes a connection
	// idle for 10 min) and not tried again within helper_terms::retry_ms after it failed (longer after each failure in a row, up to
	// 5 min); a file opened over an earlier connection is opened again over the new one, only when the file at its path is still the
	// one the title has (its device and inode). Every call the helper does not answer with success is made by the title itself.
	//
	// PS5SX3 TB13: up to 6 connections instead of one under a mutex (the mutex is never held in a call to the helper): a file's handle is on
	// the connection that opened it, and its writes wait for that one at most title_wait_ms while another thread's call on it ends (else the
	// title writes the file itself from then on); other calls take any idle connection, or make one. Calls are answered within
	// title_call_ms (writes go in pieces of 1 MiB at most). A file is checked against the title's descriptor (its fstat) when it is opened
	// again, by the title's own fstat of the path (TB12's lstat-after-open comparison seems to have failed for every file on the
	// console: see Utilities/File.cpp). A close is sent with the connection's next call (the title's close never waits).
	fs::remote_writer& title_files();

	constexpr u32 title_call_ms = 3000;
	constexpr u32 title_wait_ms = 1000;
	constexpr u32 title_idle_ms = 5 * 60 * 1000;

	// PS5SX3 TB13: the emulator stops (Emulator::Kill, `true`) or a game is loaded (Emulator::Load, `false`). While stopping, the calls in
	// progress return at once (their connections are shut down: what they did there is checked, or done again, by the title) and the title
	// makes every call itself, so no thread waits on the helper while the emulator joins its threads. Logs what title_files() did so far.
	void title_files_stop(bool stopping);

	// What title_files() did so far (the log, the tests).
	struct title_files_counts
	{
		u64 opened = 0;      // files opened (or created) by the helper
		u64 reopened = 0;    // files opened again over a new connection
		u64 writes = 0;      // write requests answered
		u64 bytes = 0;       // bytes written (also ps5::fswrites::helper_total())
		u64 mkdirs = 0;
		u64 renames = 0;
		u64 syncs = 0;
		u64 refused = 0;     // calls the helper answered with an error (the title made them)
		u64 connects = 0;    // connections made
		u64 dropped = 0;     // connections that failed in a call (the helper gone or too slow)
		u64 unanswered = 0;  // calls that ended without an answer (a failed connection, a stop)
		u64 mismatched = 0;  // files not opened again because another file is at their path
		u64 waits = 0;       // calls the title made because no connection was free within title_wait_ms
	};

	title_files_counts title_files_count();
}
