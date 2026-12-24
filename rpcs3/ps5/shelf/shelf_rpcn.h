// RPCS3-PS5 launcher ("the shelf"), PS5SX3 TB19.7 (AI-assisted): the RPCN account page's parts that read no file and know no RPCN client.
//
//   - The checks of the page's fields: the server, the username and the token as RPCS3's own RPCN dialog checks them
//     (rpcs3qt/rpcn_settings_dialog.cpp), and the DNS server: RPCS3's Net: DNS address, the server a game is told to ask (cellNetCtl's primary
//     and secondary DNS) and that its lookups go to (sys_net sends them there; np_dnshook answers the IP swap list's names itself). PS5SX3
//     TB23: and the secondary DNS server, Net: Secondary DNS address (PS5SX3's own; Emu/NP/np_dns_fallback.h), or none.
//   - The DNS server's line in a configuration's text: read (config.yml's, ps5.yml's) and set (config.yml's, the one line changed in place, so
//     that the rest of RPCS3's file stays byte for byte as it was).
//   - The friends list as the page shows it (rpcn_friends_view, which the launcher makes from RPCS3's RPCN client, ps5_launcher.cpp) and its rows.
//
// tools/ps5/tests/test-rpcn-ps5.sh tests them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shelf
{
	// RPCS3's default DNS server (Emu/system_config.h, Net: DNS address).
	inline constexpr std::string_view k_default_dns = "8.8.8.8";

	// The server: a host name or an IPv4 address, with a port (":3657") or without.
	inline bool valid_rpcn_host(std::string_view host)
	{
		if (host.empty() || host.size() > 253 || host.front() == '.' || host.front() == ':' || host.back() == '.' || host.back() == ':')
		{
			return false;
		}

		const size_t colon = host.find(':');
		if (colon != std::string_view::npos && host.find(':', colon + 1) != std::string_view::npos)
		{
			return false;
		}

		for (size_t i = 0; i < (colon == std::string_view::npos ? host.size() : colon); i++)
		{
			const char c = host[i];
			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-'))
			{
				return false;
			}
		}

		if (colon != std::string_view::npos)
		{
			uint32_t port = 0;
			if (colon + 1 == host.size()) return false;
			for (size_t i = colon + 1; i < host.size(); i++)
			{
				if (host[i] < '0' || host[i] > '9') return false;
				port = port * 10 + static_cast<uint32_t>(host[i] - '0');
				if (port > 65535) return false;
			}
			if (!port) return false;
		}

		return true;
	}

	// A username, and the RPCN ID of a friend to add: 3 to 16 of a-z A-Z 0-9 - _.
	inline bool valid_rpcn_npid(std::string_view npid)
	{
		if (npid.size() < 3 || npid.size() > 16) return false;
		return std::all_of(npid.begin(), npid.end(), [](char c)
		{
			return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
		});
	}

	// The token RPCN e-mails: empty, or 16 of 0-9 A-Z.
	inline bool valid_rpcn_token(std::string_view token)
	{
		return token.empty() || (token.size() == 16 && std::all_of(token.begin(), token.end(), [](char c)
		{
			return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z');
		}));
	}

	// The DNS server field as RPCS3 will read it: four numbers 0 to 255 with dots between and no leading zero (inet_pton's form; for anything
	// else RPCS3 logs an error and keeps 8.8.8.8), of a server a game can send its lookups to: not 0.x.x.x, not 127.x.x.x (the console itself),
	// not multicast or reserved (224 and up). Blanks around it are dropped; empty, or "default" in any case, is RPCS3's 8.8.8.8. nullopt for
	// anything else.
	inline std::optional<std::string> dns_server_value(std::string_view text)
	{
		while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
		{
			text.remove_prefix(1);
		}

		while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
		{
			text.remove_suffix(1);
		}

		const auto is_default = [](std::string_view s)
		{
			constexpr std::string_view word = "default";
			return s.size() == word.size() && std::equal(s.begin(), s.end(), word.begin(), [](char a, char b)
			{
				return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
			});
		};

		if (text.empty() || is_default(text))
		{
			return std::string(k_default_dns);
		}

		unsigned parts[4]{};
		size_t count = 0;
		size_t i = 0;

		while (true)
		{
			const size_t start = i;
			unsigned value = 0;

			while (i < text.size() && text[i] >= '0' && text[i] <= '9' && i - start < 3)
			{
				value = value * 10 + static_cast<unsigned>(text[i] - '0');
				i++;
			}

			const size_t digits = i - start;

			if (count == 4 || digits == 0 || value > 255 || (digits > 1 && text[start] == '0') || (i < text.size() && text[i] >= '0' && text[i] <= '9'))
			{
				return std::nullopt;
			}

			parts[count++] = value;

			if (i == text.size())
			{
				break;
			}

			if (text[i] != '.')
			{
				return std::nullopt;
			}

			i++;
		}

		if (count != 4 || parts[0] == 0 || parts[0] == 127 || parts[0] >= 224)
		{
			return std::nullopt;
		}

		return std::string(text);
	}

	// PS5SX3 TB23 (AI-assisted, the owner: "some games that run online on custom servers need a secondary dns to be set. can we add that
	// functionality to the xmb?"): the secondary DNS server field, Net: Secondary DNS address. An address is checked as the DNS server's is
	// (dns_server_value); empty, or "none", "off" or "default" in any case, is none. "" for none, nullopt for anything else.
	inline std::optional<std::string> secondary_dns_value(std::string_view text)
	{
		while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
		{
			text.remove_prefix(1);
		}

		while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
		{
			text.remove_suffix(1);
		}

		const auto is = [text](std::string_view word)
		{
			return text.size() == word.size() && std::equal(text.begin(), text.end(), word.begin(), [](char a, char b)
			{
				return (a >= 'A' && a <= 'Z' ? static_cast<char>(a - 'A' + 'a') : a) == b;
			});
		};

		if (text.empty() || is("none") || is("off") || is("default"))
		{
			return std::string();
		}

		return dns_server_value(text);
	}

	namespace detail
	{
		// A line of a configuration's text: where it starts and how long it is without its line end, and where the next one starts.
		struct config_line
		{
			size_t begin = 0;
			size_t length = 0;
			size_t next = 0;
		};

		inline std::vector<config_line> config_lines(std::string_view text)
		{
			std::vector<config_line> lines;

			for (size_t pos = 0; pos < text.size();)
			{
				const size_t nl = text.find('\n', pos);
				const size_t end = nl == std::string_view::npos ? text.size() : nl;
				const size_t length = end > pos && text[end - 1] == '\r' ? end - pos - 1 : end - pos;
				lines.push_back({pos, length, nl == std::string_view::npos ? text.size() : nl + 1});
				pos = lines.back().next;
			}

			return lines;
		}

		inline size_t config_indent(std::string_view line)
		{
			size_t n = 0;

			while (n < line.size() && line[n] == ' ')
			{
				n++;
			}

			return n;
		}

		// Nothing but blanks, or a comment.
		inline bool config_blank(std::string_view line)
		{
			const size_t first = line.find_first_not_of(" \t");
			return first == std::string_view::npos || line[first] == '#';
		}

		// For a line (its indent taken off) "key: value  # comment": the value, without the comment, the blanks and one pair of quotes around
		// it; nullopt when the line is not that key's.
		inline std::optional<std::string_view> config_key_value(std::string_view line, std::string_view key)
		{
			if (line.size() <= key.size() || !line.starts_with(key) || line[key.size()] != ':')
			{
				return std::nullopt;
			}

			std::string_view value = line.substr(key.size() + 1);

			if (!value.empty() && value.front() != ' ' && value.front() != '\t')
			{
				return std::nullopt; // "key:x" is no key of a map
			}

			while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
			{
				value.remove_prefix(1);
			}

			if (value.starts_with('#'))
			{
				return std::string_view(); // only a comment after it
			}

			if (!value.empty() && (value.front() == '"' || value.front() == '\''))
			{
				const size_t close = value.find(value.front(), 1);
				return close == std::string_view::npos ? value.substr(1) : value.substr(1, close - 1);
			}

			if (const size_t hash = value.find(" #"); hash != std::string_view::npos)
			{
				value = value.substr(0, hash);
			}

			while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
			{
				value.remove_suffix(1);
			}

			return value;
		}

		// Where a top-level section ("Net:") is: its header line, the lines of its body (indented, blank or comment lines after it) and the indent
		// of its keys (2 when it has none yet). `plain` is false for a header with something after the colon (a flow map "Net: {...}", "Net: ~"),
		// which is not changed.
		struct config_section
		{
			bool found = false;
			bool plain = true;
			size_t header = 0;
			size_t end = 0; // one past its last line
			size_t indent = 2;
		};

		inline config_section find_config_section(std::string_view text, const std::vector<config_line>& lines, std::string_view section)
		{
			config_section s;

			for (size_t i = 0; i < lines.size(); i++)
			{
				const std::string_view line = text.substr(lines[i].begin, lines[i].length);
				const std::optional<std::string_view> value = config_key_value(line, section);

				if (!value && line != std::string(section) + ":")
				{
					continue;
				}

				s.found = true;
				s.header = i;
				s.plain = !value || value->empty();
				s.end = i + 1;
				bool indent_known = false;

				while (s.end < lines.size())
				{
					const std::string_view body = text.substr(lines[s.end].begin, lines[s.end].length);

					if (config_blank(body))
					{
						s.end++;
						continue;
					}

					const size_t indent = config_indent(body);

					if (indent == 0)
					{
						break;
					}

					if (!indent_known)
					{
						s.indent = indent;
						indent_known = true;
					}

					s.end++;
				}

				// Blank and comment lines at its end belong to what follows.
				while (s.end > s.header + 1 && config_blank(text.substr(lines[s.end - 1].begin, lines[s.end - 1].length)))
				{
					s.end--;
				}

				return s;
			}

			return s;
		}
	}

	// A key of a top-level section of a configuration's text (config.yml's or ps5.yml's, RPCS3's "Section: / Key: value" layout), as it is
	// written there ("" for an empty value); nullopt when the text does not set it.
	inline std::optional<std::string> config_text_value(std::string_view text, std::string_view section, std::string_view key)
	{
		const std::vector<detail::config_line> lines = detail::config_lines(text);
		const detail::config_section s = detail::find_config_section(text, lines, section);

		if (!s.found || !s.plain)
		{
			return std::nullopt;
		}

		for (size_t i = s.header + 1; i < s.end; i++)
		{
			const std::string_view line = text.substr(lines[i].begin, lines[i].length);

			if (!detail::config_blank(line) && detail::config_indent(line) == s.indent)
			{
				if (const std::optional<std::string_view> value = detail::config_key_value(line.substr(s.indent), key))
				{
					return std::string(*value);
				}
			}
		}

		return std::nullopt;
	}

	// The text with the section's key set to `value` (a plain word: no quoting is added): its line changed in place when it is there, else a
	// line put under the section's header, else the section added at the end. The line ends of the text are kept (a new line gets "\r\n" in a
	// text that has them). nullopt when the section's header is not a plain "Section:" (it is left alone then).
	inline std::optional<std::string> config_text_with(std::string_view text, std::string_view section, std::string_view key, std::string_view value)
	{
		const std::vector<detail::config_line> lines = detail::config_lines(text);
		const detail::config_section s = detail::find_config_section(text, lines, section);
		const std::string_view eol = text.find("\r\n") != std::string_view::npos ? "\r\n" : "\n";

		if (s.found && !s.plain)
		{
			return std::nullopt;
		}

		const std::string entry = std::string(s.found ? s.indent : 2, ' ') + std::string(key) + ": " + std::string(value);
		std::string out;

		if (!s.found)
		{
			out = text;

			if (!out.empty() && out.back() != '\n')
			{
				out += eol;
			}

			return out + std::string(section) + ":" + std::string(eol) + entry + std::string(eol);
		}

		for (size_t i = s.header + 1; i < s.end; i++)
		{
			const std::string_view line = text.substr(lines[i].begin, lines[i].length);

			if (!detail::config_blank(line) && detail::config_indent(line) == s.indent && detail::config_key_value(line.substr(s.indent), key))
			{
				out = text.substr(0, lines[i].begin);
				out += entry;
				out += text.substr(lines[i].begin + lines[i].length);
				return out;
			}
		}

		// Under the header (a header on the text's last line, without a line end, gets one first).
		const detail::config_line& header = lines[s.header];
		out = text.substr(0, header.next);

		if (header.next == header.begin + header.length)
		{
			out += eol;
		}

		out += entry;
		out += eol;
		out += text.substr(header.next);
		return out;
	}

	// PS5SX3 TB21 (AI-assisted, the owner: "setting dns in the xmb is also broken - it doesnt work the way it does when editing the yml file";
	// "Write full Net block"): the account page's network settings as people write them in ps5.yml by hand: Net: Internet enabled: Connected
	// (RPCS3's default is Disconnected, and with it the game never reads its DNS server), DNS address, and with an RPCN account PSN status: RPCN.
	// The text with those keys set and every other byte kept; nullopt when the Net section is not RPCS3's plain layout (left alone then).
	// PS5SX3 TB23: and with `dns2` given, the secondary DNS server, Net: Secondary DNS address: set to it, or to "" (none) when it is empty
	// and the text names one (no line is added for none).
	inline std::optional<std::string> config_text_with_net(std::string_view text, std::string_view dns, bool rpcn,
		std::optional<std::string_view> dns2 = std::nullopt)
	{
		// (each new key goes under the header: put in back to front, so they read Internet enabled, DNS address, Secondary DNS address,
		// PSN status)
		std::optional<std::string> out(std::in_place, text);

		if (rpcn)
		{
			out = config_text_with(*out, "Net", "PSN status", "RPCN");
		}

		if (out && dns2 && (!dns2->empty() || !config_text_value(*out, "Net", "Secondary DNS address").value_or(std::string()).empty()))
		{
			out = config_text_with(*out, "Net", "Secondary DNS address", dns2->empty() ? std::string_view("\"\"") : *dns2);
		}

		if (out)
		{
			out = config_text_with(*out, "Net", "DNS address", dns);
		}

		if (out)
		{
			out = config_text_with(*out, "Net", "Internet enabled", "Connected");
		}

		return out;
	}

	// ---- the friends list ----

	struct rpcn_friend
	{
		std::string name;
		bool online = false;
		// PS5SX3 friends: what RPCN's presence says the friend is doing (shelf_friends.h, activity_of): a game's title (or PS5SX3's own in the
		// XMB), and its status line; empty while the friend sends none.
		std::string game;
		std::string status;
	};

	// PS5SX3 friends: a message of a conversation (shelf_friends.h has the rest: its line in the conversation's file, the checks).
	struct chat_message
	{
		enum class state : uint8_t
		{
			unread,        // received, not seen yet
			read,          // received and seen
			sent,          // sent while the friend was online, or (2026-11-22) a queued one their console took: "Delivered"
			not_delivered, // the friend was offline: RPCN hands it to nobody
			queued         // PS5SX3 friends step 2: the friend was offline, PS5SX3's server keeps it for them
		};

		int64_t time = 0; // unix seconds
		state st = state::read;
		std::string text;
		int64_t server_id = 0; // (2026-11-22) a queued message's id on PS5SX3's server: its receipt turns it to sent (0: none)

		bool mine() const { return st == state::sent || st == state::not_delivered || st == state::queued; }
		bool operator==(const chat_message&) const = default;
	};

	// PS5SX3 friends (2026-11-22, the owner: "can we also allow usb keyboards"): a key typed on a USB keyboard while the friends page's
	// keyboard is open (ps5/input/ps5_usb_keyboard.h reads them; ui::type_keys takes them): a character, or one of the editing keys.
	struct typed_key
	{
		enum class kind : uint8_t
		{
			text,      // `text`: one character, UTF-8
			backspace,
			enter,     // as Options: send, accept
			escape,    // as Circle: close the keyboard
			up,        // (2026-11-22) the arrows: on Messages, as the direction buttons; nothing while typing
			down,
			left,
			right,
			tab        // (2026-11-22) in the XMB, as Triangle (Options)
		};

		kind type = kind::text;
		std::string text;
	};

	// PS5SX3 friends step 2 (PS5SX3's own server, tools/ps5/social-worker): a game's trophies as a player's console summed them, for their friends.
	struct trophy_game
	{
		std::string id;     // the NP communication ID of its set, "NPWR05432_00"
		std::string title;
		int earned = 0;
		int total = 0;
		int points = 0;     // the PS3's weights (shelf::trophy_points)
		bool platinum = false;
		int64_t last = 0;   // unix seconds of the last one earned
		std::string bits;   // the trophies earned (their IDs) as a bit set, base64 (shelf_friends.h: trophy_bits)
		bool operator==(const trophy_game&) const = default;
	};

	// What a friend's profile says (or yours): a picture (one of the built-in ones, or a picture of their own, kept as a file here), About me.
	struct friend_profile
	{
		std::string about;
		int builtin = -1;             // a built-in picture's number (shelf_friends.h: k_builtin_avatars), -1 none
		std::string picture;          // a picture of their own: its file on this console ("" none, or not here yet)
		bool shares_trophies = false;
		std::vector<trophy_game> trophies; // when they share them (the newest first)
		int64_t play_seconds = -1;          // (2026-11-22) play time in PS5SX3, with the trophies (-1: not known or not shared)
		std::vector<std::pair<std::string, int64_t>> most_played; // title, seconds: the most played first
		bool operator==(const friend_profile&) const = default;
	};

	// (2026-11-22, the owner: RPCN's and PS Rewired's OK) another network's players now: its name, where the counts come from (shown as the
	// credit), how many are on, and its PS3 games with players (the most first).
	struct network_count
	{
		std::string name;
		std::string site;
		int players = -1;
		std::vector<std::pair<std::string, int>> games;
		int64_t updated = 0; // when PS5SX3's server read them (unix seconds; 0 not known)
		std::vector<std::vector<std::string>> supported; // (2026-11-22) the games it runs online: each one's title, then its other names
		bool operator==(const network_count&) const = default;
	};

	// PS5SX3's server as the list has it: not used (no account, Appear offline), signing in, ready, or why not.
	struct social_view
	{
		enum class phase : uint8_t { off, signing_in, ready, failed };
		phase state = phase::off;
		std::string message;                                  // why not (English: the server's or the client's words)
		friend_profile me;                                    // your own profile as the server has it
		bool share_playing = false;                           // counted in "PS5SX3 players by game"
		bool discord = false;                                 // listed in the Discord channel
		int players = -1;                                     // PS5SX3 players playing now (who share it; -1 not known)
		std::vector<std::pair<std::string, int>> top_games;   // the games they play, the most played first
		std::vector<std::string> top_game_ids;                // (2026-11-22) their title IDs, as top_games ("" not known)
		int64_t summary_updated = 0;                          // (2026-11-22) when the server counted them (unix seconds; 0 not known)
		// (2026-11-22) other networks' players now, as PS5SX3's server counted them (PS Rewired; RPCN once it gives an endpoint): two at most
		std::vector<network_count> networks;
		bool left = false;                                    // Delete my profile was chosen: off the server until "Use PS5SX3's server again"
	};

	// (2026-11-22, the owner: "A Friends column row") What's New: a friend's game by its latest trophy.
	struct feed_item
	{
		std::string name;   // the friend's RPCN ID
		std::string set_id; // the trophy set ("NPWR05432_00")
		std::string title;
		int earned = 0;
		int total = 0;
		bool platinum = false;
		int64_t last = 0;    // the latest trophy (unix seconds)
		bool operator==(const feed_item&) const = default;
	};

	// (2026-11-22, the owner: "Players Met") someone from an online room of yours: their RPCN ID, the game, when (unix seconds).
	struct met_player
	{
		std::string name;
		std::string game;
		int64_t time = 0;
		bool operator==(const met_player&) const = default;
	};

	// (2026-11-22, the owner: "Join and invite") a friend's game invite as the Friends column lists it (ps5_friends.h keeps the invite itself).
	struct game_invite
	{
		uint64_t id = 0;
		std::string name;     // the friend's RPCN ID
		std::string comid;    // the game's NP communication ID ("NPWR00153_00")
		std::string title_id; // the game, when PS5SX3 knows that communication ID (the game was online here before); else ""
		std::string game;     // its name (the friend's presence when the invite came, or as learnt); else ""
		int64_t time = 0;     // unix seconds
		bool operator==(const game_invite&) const = default;
	};

	// (2026-11-22, the owner: "Friends' game settings") a game's Game Settings as someone shared them on PS5SX3's server.
	struct shared_settings
	{
		std::string name;                           // the friend's RPCN ID ("" for yours)
		std::map<std::string, std::string> options; // option id -> value, as Game Settings keeps them (shelf_state.h)
		int64_t updated = 0;                        // unix seconds
		bool operator==(const shared_settings&) const = default;
	};

	// The friends list as the launcher has it for the page (set_rpcn_friends): whether it is signed in, and the three lists of RPCS3's client.
	struct rpcn_friends_view
	{
		enum class phase : uint8_t
		{
			closed,     // not asked for (or let go: the page closed, the account changed)
			signing_in, // connecting and signing in with the saved account
			ready,      // signed in: the lists are the server's
			not_set_up, // no username or password saved
			failed      // the connection or the sign-in failed (`message` says why)
		};

		phase state = phase::closed;
		std::string account;               // the username it signs in as
		std::string message;               // what the last step came to, in the menu's language (empty: nothing to say)
		bool message_success = false;
		bool busy = false;                 // a request is on its way to the server
		std::vector<std::string> received; // friend requests from others
		std::vector<rpcn_friend> friends;  // online ones first (rpcn_sort_friends)
		std::vector<std::string> sent;     // requests the account sent that are not answered yet
		// PS5SX3 friends: the conversations with the friends (by RPCN ID, the oldest message first), and how long RPCN took to answer the last
		// look at it (ms; -1 not measured).
		std::map<std::string, std::vector<chat_message>> chats;
		int ping_ms = -1;
		// PS5SX3 friends step 2: PS5SX3's server (profiles, messages that wait, trophies, playing now), and the friends' profiles from it.
		social_view social;
		std::map<std::string, friend_profile> profiles;
		std::vector<met_player> met;                                          // (2026-11-22) Players Met, the newest first
		std::vector<game_invite> invites;                                     // (2026-11-22) Game Invites, the newest first
		std::vector<feed_item> feed;                                          // (2026-11-22) What's New, the newest first
		std::map<std::string, std::vector<std::string>> friends_games;       // (2026-11-22) a trophy set's ID -> friends with trophies in it
		// (2026-11-22) Friends' Settings for one game (its page asks for them): its title ID, the answer on its way or failed, yours when you
		// share them, your friends' (the newest first).
		std::string shares_title;
		bool shares_loading = false;
		bool shares_failed = false;
		std::optional<shared_settings> shares_mine;
		std::vector<shared_settings> shares;
	};

	// RPCS3's friends list's order: the online friends, then the others, each by name (case aside).
	inline void rpcn_sort_friends(std::vector<rpcn_friend>& friends)
	{
		const auto lower = [](const std::string& s)
		{
			std::string out = s;
			std::transform(out.begin(), out.end(), out.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
			return out;
		};

		std::stable_sort(friends.begin(), friends.end(), [&](const rpcn_friend& a, const rpcn_friend& b)
		{
			if (a.online != b.online)
			{
				return a.online;
			}

			return lower(a.name) < lower(b.name);
		});
	}

	// A row of the page's friends panel.
	struct rpcn_friend_row
	{
		enum class kind : uint8_t { add, heading, received, friend_entry, sent };

		kind type = kind::add;
		std::string text; // a heading's English title; an entry's name
		bool online = false;
		int count = 0;    // a heading: the entries under it
	};

	// The panel's rows: "Add friend", then each list that has entries, under its heading: the requests received (what there is to answer), the
	// friends, the requests sent. Only "Add friend" before the list is signed in.
	inline std::vector<rpcn_friend_row> rpcn_friend_rows(const rpcn_friends_view& view)
	{
		using kind = rpcn_friend_row::kind;
		std::vector<rpcn_friend_row> rows{{kind::add, "Add friend", false, 0}};

		if (view.state != rpcn_friends_view::phase::ready)
		{
			return rows;
		}

		if (!view.received.empty())
		{
			rows.push_back({kind::heading, "Friend requests", false, static_cast<int>(view.received.size())});

			for (const std::string& name : view.received)
			{
				rows.push_back({kind::received, name, false, 0});
			}
		}

		if (!view.friends.empty())
		{
			rows.push_back({kind::heading, "Friends", false, static_cast<int>(view.friends.size())});

			for (const rpcn_friend& f : view.friends)
			{
				rows.push_back({kind::friend_entry, f.name, f.online, 0});
			}
		}

		if (!view.sent.empty())
		{
			rows.push_back({kind::heading, "Requests sent", false, static_cast<int>(view.sent.size())});

			for (const std::string& name : view.sent)
			{
				rows.push_back({kind::sent, name, false, 0});
			}
		}

		return rows;
	}

	// The row of `rows` that is the entry `type` / `name` (its place may change as the lists do), or -1.
	inline int rpcn_find_friend_row(const std::vector<rpcn_friend_row>& rows, rpcn_friend_row::kind type, std::string_view name)
	{
		for (size_t i = 0; i < rows.size(); i++)
		{
			if (rows[i].type == type && (type == rpcn_friend_row::kind::add || rows[i].text == name))
			{
				return static_cast<int>(i);
			}
		}

		return -1;
	}

	// The next row from `from` in the direction `step` (+1 down, -1 up) that is not a heading, or `from` when there is none.
	inline int rpcn_step_friend_row(const std::vector<rpcn_friend_row>& rows, int from, int step)
	{
		for (int i = from + step; i >= 0 && i < static_cast<int>(rows.size()); i += step)
		{
			if (rows[static_cast<size_t>(i)].type != rpcn_friend_row::kind::heading)
			{
				return i;
			}
		}

		return from;
	}
}
