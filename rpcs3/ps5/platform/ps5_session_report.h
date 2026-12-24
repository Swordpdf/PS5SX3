// RPCS3-PS5: the session report uploader, the title's side (the code that builds and sends a report is rpcs3/ps5/session_logger).
//
// Each start of the title is a run. begin() writes logs/logger-run.txt for it (the title rotates it with RPCS3.log: logger-run.1.txt
// is the run before) and puts the line "[REPORT] this run: pid P, nonce N" in boot.log, which is how the report finds the run's part of
// that log. start_upload() then reports the runs before this one (a crash, a hang, the PS button, a power cut: the run is over by the
// next start) to the testers' relay, a Cloudflare Worker that puts each report in a Discord channel, and goes on trying the reports
// that could not go out. A report that cannot go out waits in logs/logger-outbox-*.
//
// On by default in a testing build, with a notice the first time. A tester switches it off by creating logs/logger-no-upload (nothing
// is built or sent), or ps5.yml "Log Upload: false". IP and MAC addresses are removed from every report, and config/rpcn.yml is
// never read into one. logs/logger-tester-name.txt (a name shown with the reports) and logs/logger-note.txt (a note for the next
// report) are the testers' other switches. See rpcs3/ps5/session_logger/lg.h for all of them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>

namespace ps5::sessionreport
{
	// ps5.yml "Log Upload" (default true). Read before start_upload().
	void set_enabled(bool enabled);

	// Writes logger-run.txt for this run and the boot.log marker. Call after the old run files were rotated and boot.log is open.
	// `build` is what the run calls itself in a report (RPCS3's version and the test build).
	void begin(const std::string& build);

	// Starts the thread that reports the earlier runs and sends the outbox: once a short while after the start, then every ten minutes.
	void start_upload();
} // namespace ps5::sessionreport
