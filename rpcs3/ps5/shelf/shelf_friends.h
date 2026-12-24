// RPCS3-PS5 launcher ("the shelf"), PS5SX3 friends (AI-assisted; the owner, 2026-11-21: "now i wanna make a friends list system for ps5sx3"):
// the parts of the Friends column, its messages and its presence that read no file and know no RPCN client.
//
//   - What a friend is doing, from RPCN's presence: PS5SX3 sends its own (the XMB, or the game it runs: ps5/platform/ps5_friends.h), RPCS3 and
//     the games theirs (a title, a status line).
//   - Messages: PS5SX3's own short messages between RPCN friends. RPCN carries them as an NP message (SendMessage) with PS5SX3's title ID as the
//     communication ID and a subject of its own, hands them only to someone online at that moment and keeps nothing, so each console keeps its
//     conversations in a file of its own (a line a message) and says "not delivered" for a friend who was offline.
//   - The players the person blocked (RPCN's own block does nothing yet): kept as a setting, a list of RPCN IDs.
//   - The Friends column's items.
//
// tools/ps5/tests/test-rpcn-ps5.sh tests them (rpcn/friends_test.cpp).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "shelf_rpcn.h"
#include "shelf_state.h"
#include "shelf_trophies.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shelf
{
	// PS5SX3's title ID as an NP communication ID (9 of A-Z 0-9, "_", 2 digits: what RPCN takes): the presence PS5SX3 sends in the XMB and for a
	// game that has no NP communication ID of its own, and its messages.
	inline constexpr std::string_view k_friends_comid = "PPSA99303_00";
	// The presence PS5SX3 sends while the XMB shows: RPCS3's friends list on a PC shows its title ("Online - PS5SX3").
	inline constexpr std::string_view k_presence_xmb_title = "PS5SX3";
	inline constexpr std::string_view k_presence_xmb_status = "In the XMB";
	// The subject of PS5SX3's messages (with k_friends_comid: what tells them from a game's).
	inline constexpr std::string_view k_chat_subject = "PS5SX3 chat";
	// A message's text: at most this many bytes (cut on a character's boundary).
	inline constexpr size_t k_chat_max_bytes = 200;
	// The messages kept of a conversation (the oldest go).
	inline constexpr size_t k_chat_keep = 200;

	// ---- what a friend is doing ----

	enum class friend_activity : uint8_t
	{
		offline,
		online,  // online, with no presence (RPCS3 on a PC between games, a game that sets none)
		xmb,     // PS5SX3's XMB
		playing  // a game: its title
	};

	inline friend_activity activity_of(bool online, std::string_view title, std::string_view status)
	{
		if (!online)
		{
			return friend_activity::offline;
		}

		if (title == k_presence_xmb_title && status == k_presence_xmb_status)
		{
			return friend_activity::xmb;
		}

		return title.empty() ? friend_activity::online : friend_activity::playing;
	}

	// ---- messages (chat_message: shelf_rpcn.h) ----

	// A message's text as it is sent and kept: control characters (a line end, a tab) become spaces, blanks at its ends go, and it is cut at
	// k_chat_max_bytes on a character's boundary (a broken UTF-8 sequence is dropped).
	inline std::string chat_clean(std::string_view text)
	{
		std::string out;
		out.reserve(std::min(text.size(), k_chat_max_bytes));

		for (size_t i = 0; i < text.size();)
		{
			const unsigned char c = static_cast<unsigned char>(text[i]);
			size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;

			if (len == 0 || i + len > text.size())
			{
				i++; // a stray continuation byte, a cut sequence
				continue;
			}

			bool whole = true;

			for (size_t k = 1; k < len; k++)
			{
				whole = whole && (static_cast<unsigned char>(text[i + k]) & 0xC0) == 0x80;
			}

			if (!whole)
			{
				i++;
				continue;
			}

			if (out.size() + len > k_chat_max_bytes)
			{
				break;
			}

			if (len == 1 && (c < 0x20 || c == 0x7F))
			{
				out.push_back(' ');
			}
			else
			{
				out.append(text.substr(i, len));
			}

			i += len;
		}

		const size_t first = out.find_first_not_of(' ');

		if (first == std::string::npos)
		{
			return {};
		}

		return out.substr(first, out.find_last_not_of(' ') - first + 1);
	}

	// The message's line in a conversation's file: "<unix time>[.<server id>] <u|r|s|x|q> <text>" (the text is chat_clean's: no line end in
	// it; the server id, 2026-11-22, only for a message left on PS5SX3's server, for its receipt).
	inline std::string chat_encode_line(const chat_message& m)
	{
		const char st = m.st == chat_message::state::unread ? 'u' : m.st == chat_message::state::read ? 'r' : m.st == chat_message::state::sent ? 's' :
			m.st == chat_message::state::queued ? 'q' : 'x';
		return std::to_string(m.time) + (m.server_id > 0 ? "." + std::to_string(m.server_id) : std::string()) + ' ' + st + ' ' + chat_clean(m.text);
	}

	inline std::optional<chat_message> chat_decode_line(std::string_view line)
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
		{
			line.remove_suffix(1);
		}

		const size_t sp = line.find(' ');

		if (sp == 0 || sp == std::string_view::npos || sp > 39 || line.size() < sp + 3 || line[sp + 2] != ' ')
		{
			return std::nullopt;
		}

		chat_message m;
		const size_t dot = std::min(line.find('.'), sp);

		// (the time, then the server id after a '.': each 1 to 19 digits)
		if (dot == 0 || dot > 19 || (dot < sp && (sp - dot - 1 == 0 || sp - dot - 1 > 19)))
		{
			return std::nullopt;
		}

		for (size_t i = 0; i < sp; i++)
		{
			if (i == dot)
			{
				continue;
			}

			if (line[i] < '0' || line[i] > '9')
			{
				return std::nullopt;
			}

			int64_t& n = i < dot ? m.time : m.server_id;
			n = n * 10 + (line[i] - '0');
		}

		switch (line[sp + 1])
		{
		case 'u': m.st = chat_message::state::unread; break;
		case 'r': m.st = chat_message::state::read; break;
		case 's': m.st = chat_message::state::sent; break;
		case 'x': m.st = chat_message::state::not_delivered; break;
		case 'q': m.st = chat_message::state::queued; break;
		default: return std::nullopt;
		}

		m.text = chat_clean(line.substr(sp + 3));

		if (m.text.empty())
		{
			return std::nullopt;
		}

		return m;
	}

	// A conversation's file: its lines that read as messages, in the file's order (the oldest first), the last k_chat_keep of them.
	inline std::vector<chat_message> chat_parse(std::string_view file_text)
	{
		std::vector<chat_message> out;

		for (size_t pos = 0; pos < file_text.size();)
		{
			const size_t nl = file_text.find('\n', pos);
			const std::string_view line = file_text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);

			if (std::optional<chat_message> m = chat_decode_line(line))
			{
				out.push_back(std::move(*m));
			}

			pos = nl == std::string_view::npos ? file_text.size() : nl + 1;
		}

		if (out.size() > k_chat_keep)
		{
			out.erase(out.begin(), out.end() - static_cast<std::ptrdiff_t>(k_chat_keep));
		}

		return out;
	}

	inline std::string chat_serialize(const std::vector<chat_message>& messages)
	{
		std::string out;

		for (const chat_message& m : messages)
		{
			out += chat_encode_line(m);
			out += '\n';
		}

		return out;
	}

	// A message added at the end of a conversation; the oldest go past `keep`. False (nothing added) for an empty text.
	inline bool chat_append(std::vector<chat_message>& messages, chat_message m, size_t keep = k_chat_keep)
	{
		m.text = chat_clean(m.text);

		if (m.text.empty())
		{
			return false;
		}

		messages.push_back(std::move(m));

		if (messages.size() > keep)
		{
			messages.erase(messages.begin(), messages.end() - static_cast<std::ptrdiff_t>(keep));
		}

		return true;
	}

	inline int chat_unread(const std::vector<chat_message>& messages)
	{
		return static_cast<int>(std::count_if(messages.begin(), messages.end(), [](const chat_message& m) { return m.st == chat_message::state::unread; }));
	}

	// The conversation seen: its unread messages become read. True when one did.
	inline bool chat_mark_read(std::vector<chat_message>& messages)
	{
		bool changed = false;

		for (chat_message& m : messages)
		{
			if (m.st == chat_message::state::unread)
			{
				m.st = chat_message::state::read;
				changed = true;
			}
		}

		return changed;
	}

	// An NP message that is PS5SX3's own: its communication ID and its subject.
	inline bool is_ps5sx3_chat(std::string_view comid, std::string_view subject)
	{
		return comid == k_friends_comid && subject == k_chat_subject;
	}

	// A conversation's file name: the friend's RPCN ID (checked, it is a path's part) and ".txt"; empty for anything else.
	inline std::string chat_file_name(std::string_view npid)
	{
		return valid_rpcn_npid(npid) ? std::string(npid) + ".txt" : std::string();
	}

	// ---- the players blocked: a setting, their RPCN IDs with commas between ----

	inline std::vector<std::string> split_names(std::string_view csv)
	{
		std::vector<std::string> out;

		for (size_t pos = 0; pos <= csv.size();)
		{
			const size_t comma = csv.find(',', pos);
			const std::string_view name = csv.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);

			if (valid_rpcn_npid(name) && std::find(out.begin(), out.end(), name) == out.end())
			{
				out.emplace_back(name);
			}

			if (comma == std::string_view::npos)
			{
				break;
			}

			pos = comma + 1;
		}

		return out;
	}

	inline std::string join_names(const std::vector<std::string>& names)
	{
		std::string out;

		for (const std::string& n : names)
		{
			if (valid_rpcn_npid(n))
			{
				out += (out.empty() ? "" : ",") + n;
			}
		}

		return out;
	}

	inline bool has_name(std::string_view csv, std::string_view name)
	{
		const std::vector<std::string> names = split_names(csv);
		return std::find(names.begin(), names.end(), name) != names.end();
	}

	inline std::string with_name(std::string_view csv, std::string_view name, bool present)
	{
		std::vector<std::string> names = split_names(csv);
		names.erase(std::remove(names.begin(), names.end(), name), names.end());

		if (present && valid_rpcn_npid(name))
		{
			names.emplace_back(name);
		}

		return join_names(names);
	}

	// ---- the Friends column ----

	// The column's items, in order: you (the account, its settings), Add Friend, Messages (once signed in), the requests received (what there is
	// to answer), the friends (online first: rpcn_sort_friends), the requests sent.
	struct friends_item
	{
		enum class kind : uint8_t { me, add, messages, invites, feed, met, received, friend_entry, sent }; // (invites, feed, met: 2026-11-22)
		kind type = kind::me;
		std::string name; // an RPCN ID (received, friend_entry, sent)
		bool operator==(const friends_item&) const = default;
	};

	inline std::vector<friends_item> friends_items(const rpcn_friends_view& v)
	{
		using kind = friends_item::kind;
		std::vector<friends_item> items{{kind::me, {}}, {kind::add, {}}};

		if (v.state != rpcn_friends_view::phase::ready)
		{
			return items;
		}

		items.push_back({kind::messages, {}});

		if (!v.invites.empty())
		{
			items.push_back({kind::invites, {}}); // (2026-11-22) Game Invites, while there are some
		}

		if (!v.feed.empty())
		{
			items.push_back({kind::feed, {}});
		}

		if (!v.met.empty())
		{
			items.push_back({kind::met, {}});
		}

		for (const std::string& n : v.received)
		{
			items.push_back({kind::received, n});
		}

		for (const rpcn_friend& f : v.friends)
		{
			items.push_back({kind::friend_entry, f.name});
		}

		for (const std::string& n : v.sent)
		{
			items.push_back({kind::sent, n});
		}

		return items;
	}

	// Where the focus goes when the column's items change: on the same item when it is still there (a request accepted: on the friend it became),
	// else the row it was on (the last one at most).
	inline int friends_item_row(const std::vector<friends_item>& items, const friends_item& was, int was_row)
	{
		for (size_t i = 0; i < items.size(); i++)
		{
			if (items[i] == was)
			{
				return static_cast<int>(i);
			}
		}

		if (was.type == friends_item::kind::received || was.type == friends_item::kind::sent)
		{
			for (size_t i = 0; i < items.size(); i++)
			{
				if (items[i].type == friends_item::kind::friend_entry && items[i].name == was.name)
				{
					return static_cast<int>(i);
				}
			}
		}

		return std::clamp(was_row, 0, std::max(0, static_cast<int>(items.size()) - 1));
	}

	// ---- (2026-11-22, the owner: "Players Met") someone from an online room of yours ----------------------------------------------------

	// A file's line: "<unix time> <RPCN ID> <the game's title>" (the newest first in the file; k_met_keep of them).
	inline constexpr size_t k_met_keep = 50;

	inline std::string met_encode(const met_player& m)
	{
		return std::to_string(m.time) + ' ' + m.name + ' ' + chat_clean(m.game);
	}

	inline std::optional<met_player> met_decode(std::string_view line)
	{
		while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
		{
			line.remove_suffix(1);
		}

		const size_t a = line.find(' ');
		const size_t b = a == std::string_view::npos ? a : line.find(' ', a + 1);

		if (a == 0 || a == std::string_view::npos || a > 19 || b == std::string_view::npos)
		{
			return std::nullopt;
		}

		met_player m;

		for (size_t i = 0; i < a; i++)
		{
			if (line[i] < '0' || line[i] > '9')
			{
				return std::nullopt;
			}

			m.time = m.time * 10 + (line[i] - '0');
		}

		m.name = std::string(line.substr(a + 1, b - a - 1));
		m.game = chat_clean(line.substr(b + 1));
		return valid_rpcn_npid(m.name) ? std::optional<met_player>(std::move(m)) : std::nullopt;
	}

	inline std::vector<met_player> met_parse(std::string_view text)
	{
		std::vector<met_player> out;

		for (size_t pos = 0; pos < text.size() && out.size() < k_met_keep;)
		{
			const size_t nl = text.find('\n', pos);

			if (std::optional<met_player> m = met_decode(text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos)))
			{
				out.push_back(std::move(*m));
			}

			pos = nl == std::string_view::npos ? text.size() : nl + 1;
		}

		return out;
	}

	// One more met: true when the list changed (someone new, another game, or 10 minutes since they were noted); they go first.
	inline bool met_add(std::vector<met_player>& list, const met_player& m)
	{
		for (auto it = list.begin(); it != list.end(); ++it)
		{
			if (it->name == m.name)
			{
				if (it->game == m.game && m.time - it->time < 600)
				{
					return false;
				}

				list.erase(it);
				break;
			}
		}

		list.insert(list.begin(), m);

		if (list.size() > k_met_keep)
		{
			list.resize(k_met_keep);
		}

		return true;
	}

	// ---- (2026-11-22) friends play this: a game's line in the XMB -------------------------------------------------------------------------

	// Friends playing a game now (their presence's title is the game's), and friends who have trophies in one of its sets (step 2, who
	// share them), the ones playing now left out.
	struct friends_play
	{
		std::vector<std::string> now;
		std::vector<std::string> before;
	};

	inline friends_play friends_playing(const rpcn_friends_view& v, std::string_view title, const std::vector<std::string>& set_ids)
	{
		friends_play out;

		for (const rpcn_friend& f : v.friends)
		{
			if (f.online && !title.empty() && f.game == title)
			{
				out.now.push_back(f.name);
			}
		}

		for (const std::string& id : set_ids)
		{
			if (const auto it = v.friends_games.find(id); it != v.friends_games.end())
			{
				for (const std::string& n : it->second)
				{
					if (std::find(out.now.begin(), out.now.end(), n) == out.now.end() && std::find(out.before.begin(), out.before.end(), n) == out.before.end())
					{
						out.before.push_back(n);
					}
				}
			}
		}

		return out;
	}

	// ---- (2026-11-22, the owner: "Friends' game settings") a game's Game Settings shared with friends ------------------------------------

	// The firmware libraries' value as Game Settings keeps it: "<name>.sprx:lle" or ":hle" entries, separated by commas, no spaces.
	inline bool libs_value_ok(std::string_view v)
	{
		if (v.empty() || v.size() > 200)
		{
			return false;
		}

		for (size_t pos = 0;;)
		{
			const size_t comma = v.find(',', pos);
			const std::string_view e = v.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
			const size_t colon = e.rfind(':');

			if (colon == std::string_view::npos || (e.substr(colon + 1) != "lle" && e.substr(colon + 1) != "hle") || colon < 6 ||
				e.substr(colon - 5, 5) != ".sprx")
			{
				return false;
			}

			for (size_t i = 0; i < colon; i++)
			{
				const char c = e[i];

				if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.'))
				{
					return false;
				}
			}

			if (comma == std::string_view::npos)
			{
				return true;
			}

			pos = comma + 1;
		}
	}

	// What of a game's choices can be shared, or taken from a friend: an option of the sheet (`defs`) on one of its own values (not Game
	// default's ""), and the firmware libraries' list. Anything else (an option another build has, a value this build does not offer) is left out.
	inline std::map<std::string, std::string> shareable_options(const std::map<std::string, std::string>& options, const std::vector<option_def>& defs)
	{
		std::map<std::string, std::string> out;

		for (const auto& [id, value] : options)
		{
			if (id == libs_option_id)
			{
				if (libs_value_ok(value))
				{
					out[id] = value;
				}

				continue;
			}

			for (const option_def& d : defs)
			{
				if (d.id == id)
				{
					if (!value.empty() && std::any_of(d.choices.begin(), d.choices.end(), [&](const option_choice& c) { return c.value == value; }))
					{
						out[id] = value;
					}

					break;
				}
			}
		}

		return out;
	}

	// "Resolution scale 200%, Frame rate limit 60 fps, Firmware libraries 2": each option's name and choice (through `tr`, the menu's
	// language), in the sheet's order, the libraries' count last.
	inline std::string options_words(const std::map<std::string, std::string>& options, const std::vector<option_def>& defs,
		const std::function<std::string(const std::string&)>& tr)
	{
		std::string out;
		const auto add = [&](const std::string& w) { out += (out.empty() ? "" : ", ") + w; };

		for (const option_def& d : defs)
		{
			if (const auto it = options.find(d.id); it != options.end())
			{
				for (const option_choice& c : d.choices)
				{
					if (c.value == it->second)
					{
						add(tr(d.label) + " " + tr(c.label));
						break;
					}
				}
			}
		}

		if (const auto it = options.find(libs_option_id); it != options.end())
		{
			add(tr("Firmware libraries") + " " + std::to_string(1 + std::count(it->second.begin(), it->second.end(), ',')));
		}

		return out;
	}

	// The shelf hands a game's settings to the launcher (ui_action::text) as "<id>=<value>" lines; the launcher makes the server's body of them.
	inline std::string options_text(const std::map<std::string, std::string>& options)
	{
		std::string out;

		for (const auto& [id, value] : options)
		{
			out += id + "=" + value + "\n";
		}

		return out;
	}

	inline std::map<std::string, std::string> options_of_text(std::string_view text)
	{
		std::map<std::string, std::string> out;

		for (size_t pos = 0; pos < text.size();)
		{
			const size_t nl = std::min(text.find('\n', pos), text.size());
			const std::string_view line = text.substr(pos, nl - pos);

			if (const size_t eq = line.find('='); eq != std::string_view::npos && eq > 0)
			{
				out[std::string(line.substr(0, eq))] = std::string(line.substr(eq + 1));
			}

			pos = nl + 1;
		}

		return out;
	}

	// ---- PS5SX3 friends step 2: pictures, trophies ----

	// The built-in pictures (drawn by the shelf: shelf_ui.cpp draw_builtin_avatar): "builtin:<n>" for n below this.
	inline constexpr int k_builtin_avatars = 32;

	// A profile's picture as the server names it: {built-in number or -1, the uploaded picture's revision or -1}.
	inline std::pair<int, int> avatar_ref(std::string_view s)
	{
		const auto number = [](std::string_view digits) -> int
		{
			if (digits.empty() || digits.size() > 6 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; }))
			{
				return -1;
			}

			int v = 0;

			for (char c : digits)
			{
				v = v * 10 + (c - '0');
			}

			return v;
		};

		if (s.starts_with("builtin:"))
		{
			const int n = number(s.substr(8));
			return {n >= 0 && n < k_builtin_avatars ? n : -1, -1};
		}

		if (s.starts_with("upload:"))
		{
			return {-1, number(s.substr(7))};
		}

		return {-1, -1};
	}

	namespace detail
	{
		inline constexpr std::string_view k_b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	}

	inline std::string base64_encode(const std::vector<uint8_t>& bytes)
	{
		std::string out;

		for (size_t i = 0; i < bytes.size(); i += 3)
		{
			const uint32_t v = (uint32_t{bytes[i]} << 16) | (i + 1 < bytes.size() ? uint32_t{bytes[i + 1]} << 8 : 0) | (i + 2 < bytes.size() ? bytes[i + 2] : 0);
			out += detail::k_b64[(v >> 18) & 63];
			out += detail::k_b64[(v >> 12) & 63];
			out += i + 1 < bytes.size() ? detail::k_b64[(v >> 6) & 63] : '=';
			out += i + 2 < bytes.size() ? detail::k_b64[v & 63] : '=';
		}

		return out;
	}

	inline std::optional<std::vector<uint8_t>> base64_decode(std::string_view s)
	{
		std::vector<uint8_t> out;
		uint32_t acc = 0;
		int bits = 0;

		for (char c : s)
		{
			if (c == '=')
			{
				break;
			}

			const size_t v = detail::k_b64.find(c);

			if (v == std::string_view::npos)
			{
				return std::nullopt;
			}

			acc = (acc << 6) | static_cast<uint32_t>(v);
			bits += 6;

			if (bits >= 8)
			{
				bits -= 8;
				out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
			}
		}

		return out;
	}

	// The trophies earned (their IDs, 0 to 511) as a bit set in base64 (bit i of byte i / 8 for ID i), and the question whether one is in it.
	inline std::string trophy_bits(const std::vector<int>& ids)
	{
		int top = -1;

		for (int id : ids)
		{
			top = id >= 0 && id < 512 ? std::max(top, id) : top;
		}

		std::vector<uint8_t> bytes(static_cast<size_t>(top / 8 + 1), 0);

		for (int id : ids)
		{
			if (id >= 0 && id < 512)
			{
				bytes[static_cast<size_t>(id / 8)] |= static_cast<uint8_t>(1u << (id % 8));
			}
		}

		return top < 0 ? std::string() : base64_encode(bytes);
	}

	inline bool trophy_bit(std::string_view bits, int id)
	{
		const std::optional<std::vector<uint8_t>> bytes = base64_decode(bits);
		return bytes && id >= 0 && static_cast<size_t>(id / 8) < bytes->size() && ((*bytes)[static_cast<size_t>(id / 8)] >> (id % 8)) & 1;
	}

	// The summary of the console's trophies a friend gets: a game per set with at least one trophy earned, the newest earned first.
	inline std::vector<trophy_game> trophy_summary(const std::vector<trophy_set>& sets)
	{
		std::vector<trophy_game> out;

		for (const trophy_set& s : sets)
		{
			if (s.unlocked() == 0 || s.id.size() != 12)
			{
				continue;
			}

			trophy_game g;
			g.id = s.id;
			g.title = s.title;
			g.earned = s.unlocked();
			g.total = s.count();
			g.last = s.last_unlocked();
			std::vector<int> ids;

			for (const trophy_entry& t : s.trophies)
			{
				if (t.unlocked)
				{
					g.points += trophy_points(t.grade);
					g.platinum = g.platinum || t.grade == trophy_grade::platinum;
					ids.push_back(t.id);
				}
			}

			g.bits = trophy_bits(ids);
			out.push_back(std::move(g));
		}

		std::stable_sort(out.begin(), out.end(), [](const trophy_game& a, const trophy_game& b) { return a.last > b.last; });
		return out;
	}

	// The PS3's trophy level from all the points earned (its steps: 1 to 12 by 0, 200, 600, 1200, 2400, 4000, 6000, 8000, 10000, 12000,
	// 14000, 16000 points, then a level each 8000).
	inline int trophy_level(int points)
	{
		static constexpr int k_steps[] = {0, 200, 600, 1200, 2400, 4000, 6000, 8000, 10000, 12000, 14000, 16000};
		int level = 1;

		for (int i = 1; i < 12; i++)
		{
			level = points >= k_steps[i] ? i + 1 : level;
		}

		return points >= 16000 ? 12 + (points - 16000) / 8000 : level;
	}

	// Your trophies of a set next to a friend's: for each trophy of your copy of the game, whether you and they earned it.
	struct trophy_row
	{
		int id = 0;
		bool mine = false;
		bool theirs = false;
	};

	inline std::vector<trophy_row> trophy_compare(const trophy_set& mine, const trophy_game& theirs)
	{
		std::vector<trophy_row> rows;

		for (const trophy_entry& t : mine.trophies)
		{
			rows.push_back({t.id, t.unlocked, trophy_bit(theirs.bits, t.id)});
		}

		return rows;
	}

	// The Messages page's conversations: the friends with a message, the newest conversation first, then the friends without one (by the column's
	// order). `last` is each conversation's newest message's time (0: none).
	inline std::vector<std::string> chat_order(const std::vector<rpcn_friend>& friends, const std::map<std::string, int64_t>& last)
	{
		std::vector<std::string> out;

		for (const rpcn_friend& f : friends)
		{
			out.push_back(f.name);
		}

		const auto time_of = [&](const std::string& n)
		{
			const auto it = last.find(n);
			return it == last.end() ? int64_t{0} : it->second;
		};

		std::stable_sort(out.begin(), out.end(), [&](const std::string& a, const std::string& b) { return time_of(a) > time_of(b); });
		return out;
	}
}
