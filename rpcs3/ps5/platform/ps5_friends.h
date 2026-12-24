// RPCS3-PS5, PS5SX3 friends (AI-assisted; the owner, 2026-11-21: "now i wanna make a friends list system for ps5sx3"): what the launcher and a
// game share of the friends. The shelf's settings (the launcher hands them over before each game and whenever they change), the conversations'
// files, and PS5SX3's own messages, whichever RPCN connection they come on.
//
//   - Settings: "Show what I'm playing", "Appear offline", "Friend notifications", and the players blocked (shelf_ui.cpp's setting rows).
//   - Conversations: <RPCS3's config>/rpcn_chat/<account>/<friend>.txt, a line a message (shelf_friends.h). They stay on the console: RPCN keeps
//     nothing. The logs never get a message's text or another player's RPCN ID.
//   - Messages: Emu/NP/rpcn_client.cpp hands every NP message that comes in to on_message first. PS5SX3's own (shelf::is_ps5sx3_chat) stop
//     there: a friend's is kept in the conversation's file, the launcher is told (set_chat_listener: the XMB shows it), and in a game a PS5
//     notification says it; one from anyone else (RPCN lets anyone message anyone) or from a player blocked is dropped. A game never sees them.
//   - A game's presence: Emu/NP/np_handler.cpp signs in with the saved account some seconds into every game (with the game's NP connection on)
//     and says the game's title (with the game's own NP communication ID, else PS5SX3's), when "Show what I'm playing" is on and the game said
//     nothing itself. presence_shown() is that switch.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_friends.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ps5::friends
{
	// The shelf's settings (on by default: what you play is shown; notifications on).
	void set_options(bool presence, bool appear_offline, bool notify, std::string_view blocked_csv);
	bool presence_shown();  // "Show what I'm playing" on and "Appear offline" off
	bool appear_offline();
	bool notify_on();
	bool is_blocked(std::string_view npid);

	// A conversation's file (its folder made when needed). Empty / false for an account or a friend that is no RPCN ID.
	std::string chat_path(std::string_view account, std::string_view friend_npid);
	std::vector<shelf::chat_message> load_chat(std::string_view account, std::string_view friend_npid);
	bool save_chat(std::string_view account, std::string_view friend_npid, const std::vector<shelf::chat_message>& messages);
	bool append_chat(std::string_view account, std::string_view friend_npid, const shelf::chat_message& message);
	// The conversation seen: its unread messages read (in the file too); the conversation as it is now.
	std::vector<shelf::chat_message> mark_chat_read(std::string_view account, std::string_view friend_npid);

	// The launcher's ear for messages (null: none). Called on RPCN's reader thread, with a lock held that set_chat_listener takes too: it must
	// only queue what it is given.
	using chat_listener = void (*)(void* param, const std::string& from, const shelf::chat_message& message);
	void set_chat_listener(chat_listener listener, void* param);

	// An NP message that came in. True when it was PS5SX3's own (handled here, whatever became of it): it goes no further.
	// (2026-11-22) and its kind (main type, sub type, features), its data, and the game the sender's presence says when it is that message's.
	bool on_message(std::string_view own_npid, const std::string& sender, std::string_view comid, std::string_view subject, std::string_view body,
		bool from_friend, int64_t now_unix, uint16_t main_type = 1, uint16_t sub_type = 0, uint32_t features = 0, std::string_view data = {},
		std::string_view presence_title = {});

	// (2026-11-22, the owner: "Join and invite") A game's invite from a friend: an INVITE message, or a bootable CUSTOM_DATA one. Kept here in
	// memory (RPCN keeps nothing, and the XMB's RPCN connection goes when a game starts): the newest 20, an hour at most, one per friend and
	// game. A running game still gets it as before (on_message says false for it). The XMB lists them (Friends > Game Invites); Cross there
	// starts the game with it (set_boot_invite), and the game finds it: cellGameBootCheck says it was started from an invite, and np_handler
	// puts it in the game's messages as the selected invitation. A player who is blocked: their game messages go nowhere, a game's neither.
	struct game_invite
	{
		shelf::game_invite info;
		uint16_t main_type = 0;
		uint16_t sub_type = 0;
		uint32_t features = 0;
		std::string subject;
		std::string body;
		std::vector<uint8_t> data;
	};

	std::vector<shelf::game_invite> invites(int64_t now_unix); // the newest first
	void drop_invite(uint64_t id);
	// Told of each invite kept, on RPCN's reader thread with a lock held that set_invite_listener takes too: it must only queue it.
	using invite_listener = void (*)(void* param, const shelf::game_invite& invite);
	void set_invite_listener(invite_listener listener, void* param);
	bool set_boot_invite(uint64_t id, std::string_view title_id);     // false: it is gone
	std::optional<game_invite> boot_invite(std::string_view title_id); // the invite the game `title_id` was started with
	void clear_boot_invite();

	// A game's NP communication ID with its title ID and name, learnt when a game says it (np_handler.cpp) and kept in
	// <config>/rpcn_comids.txt: an invite names only the communication ID.
	void learn_comid(std::string_view comid, std::string_view title_id, std::string_view title);
	std::pair<std::string, std::string> game_of_comid(std::string_view comid); // (title ID, name), empty when not known

	// Whether a game runs (a message's PS5 notification is for then; the XMB shows its own card).
	void set_in_game(bool in_game);

	// PS5SX3 friends step 2: what is played now, for PS5SX3's server (its counts by game, its Discord channel). The launcher sets the reporter
	// when the player shares it (ps5_social.h); a game's presence thread (Emu/NP/np_handler.cpp) reports every few minutes while it runs.
	// (2026-11-22, the owner: "Players Met") Someone in an online room with you (RPCS3's room cache, np_cache.cpp, calls it for every member):
	// kept per account in <config>/rpcn_met/<your RPCN ID>.txt, the newest 50, with the game and when; never logged. Not you, and the same
	// player in the same game noted once in ten minutes.
	void met_player(std::string_view own_npid, std::string_view npid, std::string_view game);
	std::vector<shelf::met_player> met_players(std::string_view account);

	using playing_reporter = void (*)(const std::string& title_id, const std::string& title);
	void set_playing_reporter(playing_reporter reporter);
	bool reports_playing();
	void report_playing(const std::string& title_id, const std::string& title);
}
