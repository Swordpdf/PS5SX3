// RPCS3-PS5, PS5SX3 friends: see ps5_friends.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_friends.h"

#include "ps5/platform/ps5_platform.h"
#include "Emu/Cell/Modules/sceNp.h"
#include "Utilities/File.h"
#include "Utilities/StrUtil.h"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <map>
#include <mutex>

LOG_CHANNEL(friends_log, "FRIENDS");

namespace ps5::friends
{
	namespace
	{
		std::atomic<bool> g_presence{true};
		std::atomic<bool> g_offline{false};
		std::atomic<bool> g_notify{true};
		std::atomic<bool> g_in_game{false};
		std::mutex g_mutex; // the blocked list, the listener, the files
		std::string g_blocked;
		chat_listener g_listener = nullptr;
		void* g_listener_param = nullptr;

		std::string chat_dir(std::string_view account)
		{
			if (!shelf::valid_rpcn_npid(account))
			{
				return {};
			}

			return fs::get_config_dir(true) + "rpcn_chat/" + std::string(account) + "/";
		}
	}

	// ---- (2026-11-22) Players Met
	namespace
	{
		std::mutex g_met_mutex;
		std::string g_met_account;              // (g_met_mutex) whose list g_met is
		std::vector<shelf::met_player> g_met;   // (g_met_mutex) as in its file
		bool g_met_loaded = false;

		std::string met_dir()
		{
			return fs::get_config_dir(true) + "rpcn_met/";
		}

		void met_load(std::string_view account) // (g_met_mutex)
		{
			if (g_met_loaded && g_met_account == account)
			{
				return;
			}

			g_met_account = std::string(account);
			g_met.clear();
			g_met_loaded = true;

			if (fs::file f(met_dir() + g_met_account + ".txt"); f)
			{
				g_met = shelf::met_parse(f.to_string());
			}
		}
	}

	void met_player(std::string_view own_npid, std::string_view npid, std::string_view game)
	{
		if (!shelf::valid_rpcn_npid(own_npid) || !shelf::valid_rpcn_npid(npid) || npid == own_npid)
		{
			return;
		}

		std::lock_guard lock(g_met_mutex);
		met_load(own_npid);

		if (!shelf::met_add(g_met, {std::string(npid), shelf::chat_clean(game), static_cast<int64_t>(std::time(nullptr))}))
		{
			return;
		}

		std::string text;

		for (const shelf::met_player& m : g_met)
		{
			text += shelf::met_encode(m) + "\n";
		}

		fs::create_path(met_dir());
		fs::write_file(met_dir() + g_met_account + ".txt", fs::rewrite, text);
	}

	std::vector<shelf::met_player> met_players(std::string_view account)
	{
		if (!shelf::valid_rpcn_npid(account))
		{
			return {};
		}

		std::lock_guard lock(g_met_mutex);
		met_load(account);
		return g_met;
	}

	void set_options(bool presence, bool appear_offline, bool notify, std::string_view blocked_csv)
	{
		g_presence = presence;
		g_offline = appear_offline;
		g_notify = notify;
		std::lock_guard lock(g_mutex);
		g_blocked = shelf::join_names(shelf::split_names(blocked_csv));
	}

	bool presence_shown()
	{
		return g_presence && !g_offline;
	}

	bool appear_offline()
	{
		return g_offline;
	}

	bool notify_on()
	{
		return g_notify;
	}

	bool is_blocked(std::string_view npid)
	{
		std::lock_guard lock(g_mutex);
		return shelf::has_name(g_blocked, npid);
	}

	void set_in_game(bool in_game)
	{
		g_in_game = in_game;
	}

	namespace
	{
		std::atomic<playing_reporter> g_reporter{nullptr};
	}

	void set_playing_reporter(playing_reporter reporter)
	{
		g_reporter = reporter;
	}

	bool reports_playing()
	{
		return g_reporter.load() != nullptr;
	}

	void report_playing(const std::string& title_id, const std::string& title)
	{
		if (const playing_reporter r = g_reporter.load())
		{
			r(title_id, title);
		}
	}

	std::string chat_path(std::string_view account, std::string_view friend_npid)
	{
		const std::string dir = chat_dir(account);
		const std::string name = shelf::chat_file_name(friend_npid);
		return dir.empty() || name.empty() ? std::string() : dir + name;
	}

	namespace
	{
		// (g_mutex held)
		std::vector<shelf::chat_message> load_locked(const std::string& path)
		{
			fs::file f(path);
			return f ? shelf::chat_parse(f.to_string()) : std::vector<shelf::chat_message>{};
		}

		bool save_locked(std::string_view account, const std::string& path, const std::vector<shelf::chat_message>& messages)
		{
			fs::create_path(chat_dir(account));
			const std::string tmp = path + ".tmp";

			if (!fs::write_file(tmp, fs::rewrite, shelf::chat_serialize(messages)) || !fs::rename(tmp, path, true))
			{
				friends_log.error("a conversation could not be written (%s)", fs::g_tls_error);
				return false;
			}

			return true;
		}
	}

	std::vector<shelf::chat_message> load_chat(std::string_view account, std::string_view friend_npid)
	{
		const std::string path = chat_path(account, friend_npid);

		if (path.empty())
		{
			return {};
		}

		std::lock_guard lock(g_mutex);
		return load_locked(path);
	}

	bool save_chat(std::string_view account, std::string_view friend_npid, const std::vector<shelf::chat_message>& messages)
	{
		const std::string path = chat_path(account, friend_npid);

		if (path.empty())
		{
			return false;
		}

		std::lock_guard lock(g_mutex);
		return save_locked(account, path, messages);
	}

	bool append_chat(std::string_view account, std::string_view friend_npid, const shelf::chat_message& message)
	{
		const std::string path = chat_path(account, friend_npid);

		if (path.empty())
		{
			return false;
		}

		// (read and written whole under the lock, so that a message coming in and the XMB's own change cannot lose each other: it is at most
		// k_chat_keep short lines, and the oldest go)
		std::lock_guard lock(g_mutex);
		std::vector<shelf::chat_message> messages = load_locked(path);

		if (!shelf::chat_append(messages, message))
		{
			return false;
		}

		return save_locked(account, path, messages);
	}

	std::vector<shelf::chat_message> mark_chat_read(std::string_view account, std::string_view friend_npid)
	{
		const std::string path = chat_path(account, friend_npid);

		if (path.empty())
		{
			return {};
		}

		std::lock_guard lock(g_mutex);
		std::vector<shelf::chat_message> messages = load_locked(path);

		if (shelf::chat_mark_read(messages))
		{
			save_locked(account, path, messages);
		}

		return messages;
	}

	void set_chat_listener(chat_listener listener, void* param)
	{
		std::lock_guard lock(g_mutex);
		g_listener = listener;
		g_listener_param = param;
	}

	// ---- (2026-11-22) game invites
	namespace
	{
		constexpr size_t k_invites_max = 20;
		constexpr int64_t k_invite_seconds = 3600;

		std::mutex g_inv_mutex;
		std::vector<game_invite> g_invites; // (g_inv_mutex) the newest first
		uint64_t g_inv_next = 1;
		std::optional<game_invite> g_boot;  // (g_inv_mutex) the one the game that starts gets
		std::string g_boot_title;
		invite_listener g_inv_listener = nullptr;
		void* g_inv_param = nullptr;

		std::mutex g_comid_mutex;
		std::map<std::string, std::pair<std::string, std::string>> g_comids; // (g_comid_mutex) comid -> (title ID, name)
		bool g_comids_loaded = false;

		std::string comids_path()
		{
			return fs::get_config_dir(true) + "rpcn_comids.txt";
		}

		bool upper_digits(std::string_view s)
		{
			return std::all_of(s.begin(), s.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); });
		}

		bool comid_ok(std::string_view c)
		{
			return c.size() == 12 && c[9] == '_' && upper_digits(c.substr(0, 9)) && upper_digits(c.substr(10));
		}

		bool title_id_ok(std::string_view t)
		{
			return t.size() == 9 && upper_digits(t);
		}

		std::string one_line(std::string_view s, size_t max)
		{
			std::string out(s.substr(0, max));
			std::replace_if(out.begin(), out.end(), [](char c) { return c == '\t' || c == '\n' || c == '\r'; }, ' ');
			return out;
		}

		void comids_load() // (g_comid_mutex)
		{
			if (g_comids_loaded)
			{
				return;
			}

			g_comids_loaded = true;
			fs::file f(comids_path());

			if (!f)
			{
				return;
			}

			for (const std::string& line : fmt::split(f.to_string(), {"\n"}))
			{
				// "<comid>\t<title ID>\t<name>"
				const std::vector<std::string> parts = fmt::split(line, {"\t"}, false);

				if (parts.size() >= 2 && comid_ok(parts[0]) && title_id_ok(parts[1]))
				{
					g_comids[parts[0]] = {parts[1], parts.size() >= 3 ? parts[2] : std::string()};
				}
			}
		}
	}

	void learn_comid(std::string_view comid, std::string_view title_id, std::string_view title)
	{
		if (!comid_ok(comid) || !title_id_ok(title_id))
		{
			return;
		}

		const std::string name = one_line(title, 128);
		std::lock_guard lock(g_comid_mutex);
		comids_load();
		std::pair<std::string, std::string>& e = g_comids[std::string(comid)];

		if (e.first == title_id && e.second == name)
		{
			return;
		}

		e = {std::string(title_id), name};
		std::string text;

		for (const auto& [c, v] : g_comids)
		{
			text += c + "\t" + v.first + "\t" + v.second + "\n";
		}

		fs::write_file(comids_path(), fs::rewrite, text);
	}

	std::pair<std::string, std::string> game_of_comid(std::string_view comid)
	{
		std::lock_guard lock(g_comid_mutex);
		comids_load();
		const auto it = g_comids.find(std::string(comid));
		return it == g_comids.end() ? std::pair<std::string, std::string>{} : it->second;
	}

	std::vector<shelf::game_invite> invites(int64_t now_unix)
	{
		std::vector<shelf::game_invite> out;
		std::lock_guard lock(g_inv_mutex);
		std::erase_if(g_invites, [&](const game_invite& g) { return now_unix - g.info.time > k_invite_seconds; });

		for (const game_invite& g : g_invites)
		{
			shelf::game_invite i = g.info;

			if (i.title_id.empty() || i.game.empty())
			{
				// (the game may have been learnt since: the friend's invite came before it was ever online here)
				const auto [t, n] = game_of_comid(i.comid);
				i.title_id = i.title_id.empty() ? t : i.title_id;
				i.game = i.game.empty() ? n : i.game;
			}

			out.push_back(std::move(i));
		}

		return out;
	}

	void drop_invite(uint64_t id)
	{
		std::lock_guard lock(g_inv_mutex);
		std::erase_if(g_invites, [&](const game_invite& g) { return g.info.id == id; });
	}

	void set_invite_listener(invite_listener listener, void* param)
	{
		std::lock_guard lock(g_inv_mutex);
		g_inv_listener = listener;
		g_inv_param = param;
	}

	bool set_boot_invite(uint64_t id, std::string_view title_id)
	{
		std::lock_guard lock(g_inv_mutex);
		const auto it = std::find_if(g_invites.begin(), g_invites.end(), [&](const game_invite& g) { return g.info.id == id; });

		if (it == g_invites.end() || !title_id_ok(title_id))
		{
			return false;
		}

		g_boot = *it;
		g_boot_title = title_id;
		g_invites.erase(it); // (used)
		return true;
	}

	std::optional<game_invite> boot_invite(std::string_view title_id)
	{
		std::lock_guard lock(g_inv_mutex);
		return g_boot && g_boot_title == title_id ? g_boot : std::nullopt;
	}

	void clear_boot_invite()
	{
		std::lock_guard lock(g_inv_mutex);
		g_boot.reset();
		g_boot_title.clear();
	}

	bool on_message(std::string_view own_npid, const std::string& sender, std::string_view comid, std::string_view subject, std::string_view body,
		bool from_friend, int64_t now_unix, uint16_t main_type, uint16_t sub_type, uint32_t features, std::string_view data,
		std::string_view presence_title)
	{
		if (!shelf::is_ps5sx3_chat(comid, subject))
		{
			// (2026-11-22) A game's message. A player blocked: nowhere (a game neither). A friend's invite: kept for Game Invites too.
			if (is_blocked(sender))
			{
				friends_log.notice("a game message from a player blocked was dropped");
				return true;
			}

			const bool invite = main_type == SCE_NP_BASIC_MESSAGE_MAIN_TYPE_INVITE ||
				(main_type == SCE_NP_BASIC_MESSAGE_MAIN_TYPE_CUSTOM_DATA && (features & SCE_NP_BASIC_MESSAGE_FEATURES_BOOTABLE));

			if (invite && from_friend && shelf::valid_rpcn_npid(sender) && comid_ok(comid) && data.size() <= SCE_NP_BASIC_MAX_INVITATION_DATA_SIZE)
			{
				game_invite g;
				g.info.name = sender;
				g.info.comid = std::string(comid);
				g.info.time = now_unix;
				const auto [title_id, name] = game_of_comid(comid);
				g.info.title_id = title_id;
				g.info.game = !presence_title.empty() ? one_line(presence_title, 128) : name;
				g.main_type = main_type;
				g.sub_type = sub_type;
				g.features = features;
				g.subject = std::string(subject.substr(0, 64));
				g.body = std::string(body.substr(0, 512));
				g.data.assign(data.begin(), data.end());

				std::lock_guard lock(g_inv_mutex);
				std::erase_if(g_invites, [&](const game_invite& x) { return x.info.name == sender && x.info.comid == comid; }); // (the newer one)
				g.info.id = g_inv_next++;
				g_invites.insert(g_invites.begin(), g);

				if (g_invites.size() > k_invites_max)
				{
					g_invites.resize(k_invites_max);
				}

				if (g_inv_listener)
				{
					g_inv_listener(g_inv_param, g.info);
				}

				friends_log.notice("a game invite from a friend was kept (%u bytes of data)", static_cast<unsigned>(data.size()));
			}

			return false;
		}

		// (the log: that one came and what became of it, never who sent it or what it says)
		if (!from_friend || is_blocked(sender) || !shelf::valid_rpcn_npid(sender))
		{
			friends_log.notice("a PS5SX3 message from a player who is no friend (or blocked) was dropped");
			return true;
		}

		shelf::chat_message m;
		m.time = now_unix;
		m.st = shelf::chat_message::state::unread;
		m.text = shelf::chat_clean(body);

		if (m.text.empty())
		{
			return true;
		}

		append_chat(own_npid, sender, m);
		friends_log.notice("a PS5SX3 message from a friend came in");

		{
			std::lock_guard lock(g_mutex);

			if (g_listener)
			{
				g_listener(g_listener_param, sender, m);
			}
		}

		if (g_in_game && g_notify)
		{
			ps5::platform::notify(sender + ": " + m.text);
		}

		return true;
	}
}
