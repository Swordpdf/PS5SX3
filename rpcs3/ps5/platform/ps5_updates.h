// RPCS3-PS5: game updates from Sony's update server, found and fetched the way a PS3 does it (see ps5_updates.cpp).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace ps5::updates
{
	struct package
	{
		std::string version;    // "01.09"
		u64 size = 0;           // bytes
		std::string sha1;       // 40 hex digits: the SHA-1 of the package without its last 32 bytes
		std::string url;        // http://b0.ww.np.dl.playstation.net/tppkg/np/<ID>/...
		std::string system_ver; // the PS3 firmware it asks for ("03.5500"), or empty
	};

	struct list
	{
		bool ok = false;               // the server answered (no updates is an answer too)
		std::string error;             // why not
		std::string title;             // the game's name, when the list gives it
		std::vector<package> packages; // in the list's order: the oldest first
	};

	// A title ID's update list: https://a0.ww.np.dl.playstation.net/tpl/np/<ID>/<ID>-ver.xml, its server checked against Sony's
	// certificate (SCEI DNAS Root 05). For tests, PS5_UPDATES_LIST_URL (a format with the title ID twice as %s) and
	// PS5_UPDATES_CA_FILE (a PEM file) stand in for the server and the certificate.
	list fetch_list(const std::string& title_id, const std::function<bool()>& cancelled);

	// Downloads a package into `path` (written as path + ".part", renamed when it is whole) and checks its size and SHA-1 against the
	// list and against the package's own footer, the way PS3GameUpdateDownloader does. progress(bytes so far, total). False with
	// `error` when it did not come down whole and right, or `cancelled` said stop. After 1.0: what came before a stop or a broken connection stays
	// as path + ".part", and the next try goes on behind it (progress() first says how much that is); anything wrong is removed. (AI-assisted)
	bool download(const package& p, const std::string& path, const std::function<void(u64 done, u64 total)>& progress,
		const std::function<bool()>& cancelled, std::string& error);

	// "01.09" as a number (1.09); -1 for something that is not a version.
	double version_number(const std::string& v);

	// PS5SX3 TB10: a small document over HTTPS (at most `max_bytes`) with the same client, its server checked against Mozilla's CA list
	// instead of Sony's root (the list the session reports trust, session_logger/lg_cacert.pem; PS5_SELFUPDATE_CA_FILE adds a PEM file
	// for tests), redirects followed to https:// addresses only (three at most). True with `body` when the last answer was 200; `status`
	// is the last answer's HTTP status (0 when none came), `error` says why not. The self-update check reads latest.json with it.
	bool fetch_https(const std::string& url, usz max_bytes, std::string& body, int& status, std::string& error, const std::function<bool()>& cancelled);

	// PS5SX3 friends: one request of any method to an https:// address with the same client and checks (Mozilla's CA list), with header lines
	// of its own (each ending "\r\n") and a body; never redirected. True when an answer came, whatever its status (`status`; its body in
	// `body`, at most `max_bytes`); false with `error` when none did.
	bool request_https(const std::string& method, const std::string& url, const std::string& headers, const std::string& request_body, usz max_bytes,
		std::string& body, int& status, std::string& error, const std::function<bool()>& cancelled);
}
