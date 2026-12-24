// RPCS3-PS5, PS5SX3 friends step 2 (AI-assisted): PS5SX3's own server for the friends (tools/ps5/social-worker): profiles (a picture and an
// About me), messages that wait for a friend who was offline, trophies for friends, what is played now (counts by game, a Discord channel).
//
// Signing in: the server gives a nonce (POST /v1/challenge), RPCS3's RPCN client asks RPCN for a ticket for the service "PS5SX3-SOCIAL" with
// the nonce as its cookie (rpcn_client::ps5_request_ticket), and the server checks RPCN's signature and takes the nonce once (POST
// /v1/session). Its answer, a session token, is kept in <RPCS3's config>/social/session.txt (with the RPCN ID it is for) for 30 days; the
// logs never get it. Everything here blocks: the launcher's friends thread calls it (ps5_launcher.cpp), and the playing reports go out on a
// game's presence thread (ps5_friends.h, report_playing).
//
// The bodies and answers are ps5_social_core.h's (tested on the host); this file sends them (ps5_updates.h's HTTPS client, Mozilla's CA
// list). <RPCS3's config>/social/server.txt, when there, names another server (tests).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5_social_core.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace rpcn
{
	class rpcn_client;
}

namespace ps5::social
{
	struct answer
	{
		int status = 0;     // 0: no answer came (error says why)
		std::string body;
		std::string error;  // the client's words, or the server's error
		bool ok() const { return status >= 200 && status < 300; }
	};

	class client
	{
	public:
		// Signed in as `npid`: the saved session when it is that account's and not near its end, else a new one through RPCN (`rpcn` signed
		// in). False with `error` (English) when not.
		bool sign_in(rpcn::rpcn_client* rpcn, const std::string& npid, std::string& error);
		bool signed_in() const { return !m_token.empty(); }
		const std::string& npid() const { return m_npid; }

		// The session dropped (the account changed, Delete my profile).
		void forget();

		// A request to the server (path "/v1/..."); a 401 signs in again once when an RPCN client is at hand.
		answer call(const std::string& method, const std::string& path, const std::string& body = {}, const std::string& content_type = "application/json");
		// (2026-11-22) a route that needs no sign-in (GET /v1/playing/summary), signed in or not
		answer call_public(const std::string& method, const std::string& path);

	private:
		answer send(const std::string& method, const std::string& path, const std::string& body, const std::string& content_type);
		bool new_session(std::string& error);

		rpcn::rpcn_client* m_rpcn = nullptr;
		std::string m_npid;
		std::string m_token;
		int64_t m_expires = 0;
	};

	// The server's address (k_server, or social/server.txt).
	std::string server();

	// Delete my profile keeps the console off the server for that account (<config>/social/left-<npid>), across restarts too, until the
	// player chooses "Use PS5SX3's server again": otherwise its next look, a minute later, would sign in and send the friends list and the
	// trophies again.
	bool has_left(const std::string& npid);
	void set_left(const std::string& npid, bool left);

	// A friend's picture as kept here: <config>/social/avatars/<npid>-<revision>.png (the server's picture as it came: PNG or JPEG).
	std::string avatar_path(const std::string& npid, int rev);

	// (2026-11-22, the owner: "my profile picture gets reverted to default sometimes") your picture as the server last said it, kept on the
	// console (<config>/social/me-<npid>.txt: the built-in picture's number and your own picture's revision): shown at once after a new
	// sign-in (back from a game, a reconnect) and while the server cannot be reached, instead of the letter until the server answers.
	void save_my_picture(const std::string& npid, int builtin, int rev);
	void load_my_picture(const std::string& npid, int& builtin, std::string& picture);

	// (2026-11-22, the owner: "count everyone anonymously") PS5SX3's players by game counts every console that plays, unless Settings >
	// Network Settings > "Count my games anonymously" is off: while a game runs, this console tells PS5SX3's server which game (its title ID
	// and name) every 4 minutes, with a random number of its own (<config>/social/anon-id.txt, made once; no RPCN ID, no name), and that it
	// stopped when the XMB is back. The server keeps only the number's hash, 10 minutes. No sign-in, no RPCN account needed.
	std::string anon_id();
	void anon_playing_start(const std::string& title_id, const std::string& title, bool counted);
	void anon_playing_stop();
	void set_anon_counted(bool counted);
	bool anon_counted();

	// Your own picture, made from a picture file (a game's ICON0.PNG, avatar.png or .jpg from a USB drive or the PS5SX3 folder): cut square
	// from its middle, made `side` pixels a side, as PNG (shelf_art.cpp, shelf::avatar_png). Empty with `error` for a file it cannot read.
	std::vector<uint8_t> avatar_from_file(const std::string& path, std::string& error);

	// Where a player puts a picture of their own for their profile: the first of avatar.png / avatar.jpg in the PS5SX3 folder or at a USB
	// drive's root; "" when there is none.
	std::string find_avatar_file();
}
