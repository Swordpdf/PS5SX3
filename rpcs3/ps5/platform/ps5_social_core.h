// RPCS3-PS5, PS5SX3 friends step 2 (AI-assisted): what the console says to PS5SX3's own server (tools/ps5/social-worker) and reads from it,
// without the network: a small JSON reader and writer, the requests' bodies, and the answers taken apart into the shelf's types
// (shelf_rpcn.h: friend_profile, trophy_game, social_view). ps5_social.cpp sends them.
//
// Pure (no file, no network): tools/ps5/tests/test-social-ps5.sh tests it.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_friends.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ps5::social
{
	// The server's address (the update Worker's account: ps5sx2.workers.dev) and the service its RPCN tickets are asked for.
	inline constexpr std::string_view k_server = "https://ps5sx3-social.ps5sx2.workers.dev";
	inline constexpr std::string_view k_service_id = "PS5SX3-SOCIAL";

	// ---- JSON ----

	struct json
	{
		enum class kind : uint8_t { null, boolean, number, string, array, object };
		kind type = kind::null;
		bool b = false;
		double n = 0;
		std::string s;
		std::vector<json> a;
		std::vector<std::pair<std::string, json>> o;

		const json* get(std::string_view key) const
		{
			for (const auto& [k, v] : o)
			{
				if (k == key)
				{
					return &v;
				}
			}

			return nullptr;
		}

		std::string str(std::string_view key) const
		{
			const json* v = get(key);
			return v && v->type == kind::string ? v->s : std::string();
		}

		int64_t num(std::string_view key, int64_t fallback = 0) const
		{
			const json* v = get(key);
			return v && v->type == kind::number ? static_cast<int64_t>(v->n) : fallback;
		}

		bool flag(std::string_view key, bool fallback = false) const
		{
			const json* v = get(key);
			return v && v->type == kind::boolean ? v->b : fallback;
		}
	};

	namespace detail
	{
		struct reader
		{
			std::string_view t;
			size_t i = 0;
			int depth = 0;

			void ws()
			{
				while (i < t.size() && (t[i] == ' ' || t[i] == '\n' || t[i] == '\r' || t[i] == '\t'))
				{
					i++;
				}
			}

			bool lit(std::string_view w)
			{
				if (t.substr(i, w.size()) != w)
				{
					return false;
				}

				i += w.size();
				return true;
			}

			static void put_utf8(std::string& out, uint32_t cp)
			{
				if (cp < 0x80)
				{
					out += static_cast<char>(cp);
				}
				else if (cp < 0x800)
				{
					out += static_cast<char>(0xC0 | (cp >> 6));
					out += static_cast<char>(0x80 | (cp & 0x3F));
				}
				else if (cp < 0x10000)
				{
					out += static_cast<char>(0xE0 | (cp >> 12));
					out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
					out += static_cast<char>(0x80 | (cp & 0x3F));
				}
				else
				{
					out += static_cast<char>(0xF0 | (cp >> 18));
					out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
					out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
					out += static_cast<char>(0x80 | (cp & 0x3F));
				}
			}

			bool hex4(uint32_t& v)
			{
				if (i + 4 > t.size())
				{
					return false;
				}

				v = 0;

				for (int k = 0; k < 4; k++)
				{
					const char c = t[i++];
					v = v * 16 + static_cast<uint32_t>(c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99);

					if (v >= 0x10000)
					{
						return false;
					}
				}

				return true;
			}

			bool string(std::string& out)
			{
				if (!lit("\""))
				{
					return false;
				}

				while (i < t.size())
				{
					const char c = t[i++];

					if (c == '"')
					{
						return true;
					}

					if (static_cast<unsigned char>(c) < 0x20)
					{
						return false;
					}

					if (c != '\\')
					{
						out += c;
						continue;
					}

					if (i >= t.size())
					{
						return false;
					}

					switch (const char e = t[i++])
					{
					case '"': out += '"'; break;
					case '\\': out += '\\'; break;
					case '/': out += '/'; break;
					case 'b': out += '\b'; break;
					case 'f': out += '\f'; break;
					case 'n': out += '\n'; break;
					case 'r': out += '\r'; break;
					case 't': out += '\t'; break;
					case 'u':
					{
						uint32_t cp = 0;

						if (!hex4(cp))
						{
							return false;
						}

						if (cp >= 0xD800 && cp < 0xDC00 && lit("\\u"))
						{
							uint32_t lo = 0;

							if (!hex4(lo) || lo < 0xDC00 || lo >= 0xE000)
							{
								return false;
							}

							cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
						}

						put_utf8(out, cp);
						break;
					}
					default:
						(void)e;
						return false;
					}
				}

				return false;
			}

			bool value(json& v)
			{
				if (++depth > 32)
				{
					return false;
				}

				ws();
				bool ok = false;

				if (i >= t.size())
				{
					ok = false;
				}
				else if (t[i] == '{')
				{
					i++;
					v.type = json::kind::object;
					ws();
					ok = lit("}");

					while (!ok)
					{
						std::string key;
						json item;
						ws();

						if (!string(key))
						{
							break;
						}

						ws();

						if (!lit(":") || !value(item))
						{
							break;
						}

						v.o.emplace_back(std::move(key), std::move(item));
						ws();

						if (lit("}"))
						{
							ok = true;
						}
						else if (!lit(","))
						{
							break;
						}
					}
				}
				else if (t[i] == '[')
				{
					i++;
					v.type = json::kind::array;
					ws();
					ok = lit("]");

					while (!ok)
					{
						json item;

						if (!value(item))
						{
							break;
						}

						v.a.push_back(std::move(item));
						ws();

						if (lit("]"))
						{
							ok = true;
						}
						else if (!lit(","))
						{
							break;
						}
					}
				}
				else if (t[i] == '"')
				{
					v.type = json::kind::string;
					ok = string(v.s);
				}
				else if (lit("true") || lit("false"))
				{
					v.type = json::kind::boolean;
					v.b = t[i - 1] == 'e' && t[i - 2] == 'u';
					ok = true;
				}
				else if (lit("null"))
				{
					ok = true;
				}
				else
				{
					const size_t start = i;

					while (i < t.size() && (t[i] == '-' || t[i] == '+' || t[i] == '.' || t[i] == 'e' || t[i] == 'E' || (t[i] >= '0' && t[i] <= '9')))
					{
						i++;
					}

					const std::string num(t.substr(start, i - start));
					char* end = nullptr;
					v.type = json::kind::number;
					v.n = num.empty() ? 0 : std::strtod(num.c_str(), &end);
					ok = !num.empty() && end == num.c_str() + num.size();
				}

				depth--;
				return ok;
			}
		};
	}

	inline std::optional<json> parse_json(std::string_view text)
	{
		detail::reader r{text};
		json v;

		if (!r.value(v))
		{
			return std::nullopt;
		}

		r.ws();
		return r.i == text.size() ? std::optional<json>(std::move(v)) : std::nullopt;
	}

	// A string as JSON (quoted, escaped).
	inline std::string quote(std::string_view s)
	{
		std::string out = "\"";

		for (const char c : s)
		{
			switch (c)
			{
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (static_cast<unsigned char>(c) < 0x20)
				{
					char u[8];
					std::snprintf(u, sizeof(u), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
					out += u;
				}
				else
				{
					out += c;
				}
			}
		}

		return out + "\"";
	}

	// ---- the requests' bodies ----

	inline std::string session_body(const std::vector<uint8_t>& ticket)
	{
		return "{\"ticket\":" + quote(shelf::base64_encode(ticket)) + "}";
	}

	inline std::string friends_body(const std::vector<std::string>& names)
	{
		std::string out = "{\"friends\":[";

		for (size_t i = 0; i < names.size(); i++)
		{
			out += (i ? "," : "") + quote(names[i]);
		}

		return out + "]}";
	}

	// A profile change: only what is given goes.
	struct me_change
	{
		std::optional<std::string> about;
		std::optional<int> builtin;          // a built-in picture (-1: none)
		std::optional<bool> share_trophies;
		std::optional<bool> share_playing;
		std::optional<bool> discord;
	};

	inline std::string me_body(const me_change& c)
	{
		std::string out;
		const auto add = [&](std::string_view key, const std::string& value) { out += (out.empty() ? "{" : ",") + quote(key) + ":" + value; };

		if (c.about)
		{
			add("about", quote(*c.about));
		}

		if (c.builtin)
		{
			add("avatar", quote(*c.builtin >= 0 ? "builtin:" + std::to_string(*c.builtin) : std::string()));
		}

		if (c.share_trophies)
		{
			add("share_trophies", *c.share_trophies ? "true" : "false");
		}

		if (c.share_playing)
		{
			add("share_playing", *c.share_playing ? "true" : "false");
		}

		if (c.discord)
		{
			add("discord", *c.discord ? "true" : "false");
		}

		return out.empty() ? "{}" : out + "}";
	}

	inline std::string mail_body(std::string_view to, std::string_view text)
	{
		return "{\"to\":" + quote(to) + ",\"text\":" + quote(text) + "}";
	}

	// The messages taken (ids), and (2026-11-22) the receipts taken.
	inline std::string ack_body(const std::vector<int64_t>& ids, const std::vector<int64_t>& receipts = {})
	{
		const auto list = [](const std::vector<int64_t>& v)
		{
			std::string out = "[";

			for (size_t i = 0; i < v.size(); i++)
			{
				out += (i ? "," : "") + std::to_string(v[i]);
			}

			return out + "]";
		};

		return "{\"ids\":" + list(ids) + (receipts.empty() ? std::string() : ",\"receipts\":" + list(receipts)) + "}";
	}

	inline std::string trophies_body(const std::vector<shelf::trophy_game>& games)
	{
		std::string out = "{\"games\":[";

		for (size_t i = 0; i < games.size(); i++)
		{
			const shelf::trophy_game& g = games[i];
			out += (i ? "," : "") + std::string("{\"id\":") + quote(g.id) + ",\"title\":" + quote(g.title) + ",\"earned\":" + std::to_string(g.earned) +
				",\"total\":" + std::to_string(g.total) + ",\"points\":" + std::to_string(g.points) + ",\"platinum\":" + (g.platinum ? "true" : "false") +
				",\"last\":" + std::to_string(g.last) + ",\"bits\":" + quote(g.bits) + "}";
		}

		return out + "]}";
	}

	// (2026-11-22) `anon`: the console's anonymous number when it is counted anonymously too (the server then counts it once); "" none.
	inline std::string playing_body(std::string_view title_id, std::string_view title, std::string_view anon = {})
	{
		return "{\"title_id\":" + quote(title_id) + ",\"title\":" + quote(title) + (anon.empty() ? std::string() : ",\"anon\":" + quote(anon)) + "}";
	}

	// ---- the answers ----

	// An answer's error ({"error": "..."}), or "" when it has none.
	inline std::string error_of(std::string_view body)
	{
		const std::optional<json> v = parse_json(body);
		return v && v->type == json::kind::object ? v->str("error") : std::string();
	}

	struct session
	{
		std::string token; // 64 hex digits
		std::string npid;
		int64_t expires = 0;
	};

	inline std::optional<session> parse_session(std::string_view body)
	{
		const std::optional<json> v = parse_json(body);

		if (!v || v->type != json::kind::object)
		{
			return std::nullopt;
		}

		session s{v->str("token"), v->str("npid"), v->num("expires")};

		if (s.token.size() != 64 || !std::all_of(s.token.begin(), s.token.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }) ||
			!shelf::valid_rpcn_npid(s.npid))
		{
			return std::nullopt;
		}

		return s;
	}

	// A profile from the server: its RPCN ID, and the profile with the picture's revision (an uploaded one: -1 none), the picture's file left
	// for the caller.
	struct profile
	{
		std::string npid;
		shelf::friend_profile p;
		int picture_rev = -1;
	};

	inline profile profile_of(const json& v)
	{
		profile out;
		out.npid = v.str("npid");
		out.p.about = shelf::chat_clean(v.str("about"));
		const auto [builtin, rev] = shelf::avatar_ref(v.str("avatar"));
		out.p.builtin = builtin;
		out.picture_rev = rev;
		out.p.shares_trophies = v.flag("share_trophies");

		// (2026-11-22) play time, with the trophies
		if (const json* st = v.get("stats"); st && st->type == json::kind::object)
		{
			out.p.play_seconds = st->num("total");

			if (const json* games = st->get("games"); games && games->type == json::kind::array)
			{
				for (const json& g : games->a)
				{
					std::string title = shelf::chat_clean(g.str("title"));
					const int64_t seconds = g.num("seconds");

					if (!title.empty() && seconds >= 0 && out.p.most_played.size() < 5)
					{
						out.p.most_played.emplace_back(std::move(title), seconds);
					}
				}
			}
		}

		return out;
	}

	// (2026-11-22) Play time for the profile: the total, and the most played games (title, seconds; `top` of them, the most first). The same
	// title twice (a disc and a digital copy) counts once with their times together; a title is cut to 120 bytes (the server takes 128).
	struct play_stats
	{
		int64_t total = 0;
		std::vector<std::pair<std::string, int64_t>> games;
		bool operator==(const play_stats&) const = default;
	};

	inline play_stats summarize_play(const std::vector<std::pair<std::string, int64_t>>& per_game, size_t top = 5)
	{
		std::map<std::string, int64_t> by_title;
		play_stats out;

		for (const auto& [title, seconds] : per_game)
		{
			std::string t = shelf::chat_clean(title);

			while (t.size() > 120)
			{
				t.pop_back();

				while (!t.empty() && (static_cast<unsigned char>(t.back()) & 0xC0) == 0x80)
				{
					t.pop_back();
				}

				if (!t.empty() && static_cast<unsigned char>(t.back()) >= 0xC0)
				{
					t.pop_back();
				}
			}

			if (seconds > 0 && !t.empty())
			{
				by_title[t] += seconds;
				out.total += seconds;
			}
		}

		std::vector<std::pair<std::string, int64_t>> v(by_title.begin(), by_title.end());
		std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
		v.resize(std::min(top, v.size()));
		out.games = std::move(v);
		return out;
	}

	inline std::string stats_body(const play_stats& s)
	{
		std::string out = "{\"total\":" + std::to_string(s.total) + ",\"games\":[";

		for (size_t i = 0; i < s.games.size(); i++)
		{
			out += (i ? "," : "") + std::string("{\"title\":") + quote(s.games[i].first) + ",\"seconds\":" + std::to_string(s.games[i].second) + "}";
		}

		return out + "]}";
	}

	// (2026-11-22) PUT /v1/configs/<title ID>: a game's settings to share ({"options":{"res_scale":"200"}}).
	inline std::string settings_body(const std::map<std::string, std::string>& options)
	{
		std::string out = "{\"options\":{";
		bool first = true;

		for (const auto& [id, value] : options)
		{
			out += (first ? "" : ",") + quote(id) + ":" + quote(value);
			first = false;
		}

		return out + "}}";
	}

	// GET /v1/configs/<title ID>: yours (when shared) and your friends' (the newest first). False for an answer that is not one.
	inline bool parse_shares(std::string_view body, std::optional<shelf::shared_settings>& mine, std::vector<shelf::shared_settings>& friends)
	{
		mine.reset();
		friends.clear();
		const std::optional<json> v = parse_json(body);

		if (!v || v->type != json::kind::object)
		{
			return false;
		}

		const auto read = [](const json& j, const std::string& name) -> std::optional<shelf::shared_settings>
		{
			const json* o = j.type == json::kind::object ? j.get("options") : nullptr;

			if (!o || o->type != json::kind::object)
			{
				return std::nullopt;
			}

			shelf::shared_settings s;
			s.name = name;
			s.updated = j.num("updated");

			for (const auto& [id, value] : o->o)
			{
				if (value.type == json::kind::string && !id.empty() && id.size() <= 40 && value.s.size() <= 200 && s.options.size() < 64)
				{
					s.options[id] = value.s;
				}
			}

			return s;
		};

		if (const json* m = v->get("mine"); m && m->type == json::kind::object)
		{
			mine = read(*m, {});
		}

		if (const json* list = v->get("friends"); list && list->type == json::kind::array)
		{
			for (const json& e : list->a)
			{
				const std::string name = e.type == json::kind::object ? e.str("npid") : std::string();

				if (std::optional<shelf::shared_settings> s = shelf::valid_rpcn_npid(name) ? read(e, name) : std::nullopt)
				{
					friends.push_back(std::move(*s));
				}
			}
		}

		return true;
	}

	// (2026-11-22) GET /v1/friends/feed: friends' games by their latest trophy (good items only, 40 at most).
	inline std::vector<shelf::feed_item> parse_feed(std::string_view body)
	{
		std::vector<shelf::feed_item> out;
		const std::optional<json> v = parse_json(body);
		const json* list = v ? v->get("items") : nullptr;

		if (list && list->type == json::kind::array)
		{
			for (const json& e : list->a)
			{
				if (e.type != json::kind::object || out.size() >= 40)
				{
					continue;
				}

				shelf::feed_item f;
				f.name = e.str("npid");
				f.set_id = e.str("id");
				f.title = shelf::chat_clean(e.str("title"));
				f.earned = static_cast<int>(e.num("earned"));
				f.total = static_cast<int>(e.num("total"));
				const json* pl = e.get("platinum");
				f.platinum = pl && pl->type == json::kind::boolean && pl->b;
				f.last = e.num("last");

				if (shelf::valid_rpcn_npid(f.name) && !f.title.empty() && f.title.size() <= 128 && f.set_id.size() <= 12 && f.earned > 0 &&
					f.earned <= f.total && f.total <= 512 && f.last > 0)
				{
					out.push_back(std::move(f));
				}
			}
		}

		return out;
	}

	// (2026-11-22) GET /v1/friends/games: a trophy set's ID -> the friends with trophies in it (who share them).
	inline std::map<std::string, std::vector<std::string>> parse_friends_games(std::string_view body)
	{
		std::map<std::string, std::vector<std::string>> out;
		const std::optional<json> v = parse_json(body);
		const json* list = v ? v->get("games") : nullptr;

		if (list && list->type == json::kind::array)
		{
			for (const json& g : list->a)
			{
				const std::string id = g.str("id");
				const json* names = g.get("friends");

				if (id.empty() || id.size() > 12 || !names || names->type != json::kind::array)
				{
					continue;
				}

				for (const json& n : names->a)
				{
					if (n.type == json::kind::string && shelf::valid_rpcn_npid(n.s))
					{
						out[id].push_back(n.s);
					}
				}
			}
		}

		return out;
	}

	inline std::vector<profile> parse_profiles(std::string_view body)
	{
		std::vector<profile> out;
		const std::optional<json> v = parse_json(body);
		const json* list = v ? v->get("profiles") : nullptr;

		if (list && list->type == json::kind::array)
		{
			for (const json& p : list->a)
			{
				if (p.type == json::kind::object && shelf::valid_rpcn_npid(p.str("npid")))
				{
					out.push_back(profile_of(p));
				}
			}
		}

		return out;
	}

	// Your own profile (GET or PUT /v1/me) into the view's social part.
	inline bool parse_me(std::string_view body, shelf::social_view& view, int& picture_rev)
	{
		const std::optional<json> v = parse_json(body);

		if (!v || v->type != json::kind::object || !shelf::valid_rpcn_npid(v->str("npid")))
		{
			return false;
		}

		const profile p = profile_of(*v);
		const std::string picture = view.me.picture;
		view.me = p.p;
		view.me.picture = p.picture_rev >= 0 ? picture : std::string();
		picture_rev = p.picture_rev;
		view.share_playing = v->flag("share_playing");
		view.discord = v->flag("discord");
		return true;
	}

	struct mail
	{
		int64_t id = 0;
		std::string from;
		std::string text;
		int64_t sent = 0;
	};

	inline std::vector<mail> parse_mail(std::string_view body)
	{
		std::vector<mail> out;
		const std::optional<json> v = parse_json(body);
		const json* list = v ? v->get("messages") : nullptr;

		if (list && list->type == json::kind::array)
		{
			for (const json& m : list->a)
			{
				mail x{m.num("id"), m.str("from"), shelf::chat_clean(m.str("text")), m.num("sent")};

				if (x.id > 0 && shelf::valid_rpcn_npid(x.from) && !x.text.empty())
				{
					out.push_back(std::move(x));
				}
			}
		}

		return out;
	}

	// (2026-11-22) A receipt in GET /v1/mail's answer: my message `id` (POST /v1/mail's id) was taken by `to`'s console.
	struct receipt
	{
		int64_t id = 0;
		std::string to;
	};

	inline std::vector<receipt> parse_receipts(std::string_view body)
	{
		std::vector<receipt> out;
		const std::optional<json> v = parse_json(body);
		const json* list = v ? v->get("receipts") : nullptr;

		if (list && list->type == json::kind::array)
		{
			for (const json& r : list->a)
			{
				receipt x{r.num("id"), r.str("to")};

				if (x.id > 0 && shelf::valid_rpcn_npid(x.to))
				{
					out.push_back(std::move(x));
				}
			}
		}

		return out;
	}

	// POST /v1/mail's answer: the message's id on the server (0 when none).
	inline int64_t parse_posted_id(std::string_view body)
	{
		const std::optional<json> v = parse_json(body);
		const int64_t id = v ? v->num("id") : 0;
		return id > 0 ? id : 0;
	}

	// A receipt for `id`: the queued message with that server id becomes sent ("Delivered", as a message RPCN handed over shows). False
	// when the conversation has none (taken already, or the conversation's file was cleared).
	inline bool mark_delivered(std::vector<shelf::chat_message>& chat, int64_t id)
	{
		for (shelf::chat_message& m : chat)
		{
			if (m.server_id == id && m.st == shelf::chat_message::state::queued)
			{
				m.st = shelf::chat_message::state::sent;
				m.server_id = 0;
				return true;
			}
		}

		return false;
	}

	// (2026-11-22) Every message to a friend also goes to PS5SX3's server: RPCN takes one for a friend who looks online and can still never
	// hand it over (a console stuck while it closes a game, one just closing). The server's copy of a message that did come over RPCN is
	// not shown twice: true, with that message marked in `used`, when `chat` (the conversation as kept) has a message received with the
	// same text within an hour of the copy (the consoles' and the server's clocks may differ). Each received message stands for one copy
	// at most, so the same words sent twice still show twice.
	inline bool take_copy(const std::vector<shelf::chat_message>& chat, std::vector<bool>& used, std::string_view text, int64_t sent)
	{
		used.resize(chat.size(), false);

		for (size_t i = 0; i < chat.size(); i++)
		{
			const shelf::chat_message& m = chat[i];
			const int64_t apart = m.time > sent ? m.time - sent : sent - m.time;

			if (!used[i] && !m.mine() && m.text == text && apart <= 3600)
			{
				used[i] = true;
				return true;
			}
		}

		return false;
	}

	// A request's path as the log may name it: the route's own words, and "<id>" for any other part (an RPCN ID, as in /v1/trophies/<npid>
	// or /v1/avatar/<npid>/<n>); no query. Logs never name another player.
	inline std::string log_path(std::string_view path)
	{
		static constexpr std::string_view words[] = {"v1", "me", "avatar", "friends", "profiles", "mail", "ack", "trophies", "playing", "summary",
			"session", "challenge"};
		path = path.substr(0, path.find('?'));
		std::string out;

		for (size_t i = 0; i < path.size();)
		{
			if (path[i] == '/')
			{
				out += '/';
				i++;
				continue;
			}

			const size_t end = std::min(path.find('/', i), path.size());
			const std::string_view part = path.substr(i, end - i);
			out += std::find(std::begin(words), std::end(words), part) != std::end(words) ? std::string(part) : std::string("<id>");
			i = end;
		}

		return out;
	}

	inline std::vector<shelf::trophy_game> parse_trophies(std::string_view body)
	{
		std::vector<shelf::trophy_game> out;
		const std::optional<json> v = parse_json(body);
		const json* list = v ? v->get("games") : nullptr;

		if (list && list->type == json::kind::array)
		{
			for (const json& g : list->a)
			{
				shelf::trophy_game t;
				t.id = g.str("id");
				t.title = shelf::chat_clean(g.str("title"));
				t.earned = static_cast<int>(g.num("earned"));
				t.total = static_cast<int>(g.num("total"));
				t.points = static_cast<int>(g.num("points"));
				t.platinum = g.flag("platinum");
				t.last = g.num("last");
				t.bits = g.str("bits");

				if (t.id.size() == 12 && t.total > 0 && t.earned >= 0 && t.earned <= t.total)
				{
					out.push_back(std::move(t));
				}
			}
		}

		return out;
	}

	inline bool parse_summary(std::string_view body, shelf::social_view& view)
	{
		const std::optional<json> v = parse_json(body);

		if (!v || v->type != json::kind::object)
		{
			return false;
		}

		view.players = static_cast<int>(v->num("players", -1));
		view.top_games.clear();
		view.top_game_ids.clear();
		view.summary_updated = v->num("updated", 0);

		if (const json* list = v->get("games"); list && list->type == json::kind::array)
		{
			for (const json& g : list->a)
			{
				view.top_games.emplace_back(shelf::chat_clean(g.str("title")), static_cast<int>(g.num("players")));
				const std::string id = g.str("title_id");
				view.top_game_ids.push_back(id.size() == 9 && std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }) ? id : std::string());
			}
		}

		// (2026-11-22) other networks' players (two at most, six games each)
		view.networks.clear();

		if (const json* nets = v->get("networks"); nets && nets->type == json::kind::array)
		{
			for (const json& n : nets->a)
			{
				shelf::network_count c;
				c.name = n.type == json::kind::object ? shelf::chat_clean(n.str("name")) : std::string();
				c.site = n.type == json::kind::object ? shelf::chat_clean(n.str("site")) : std::string();
				c.players = n.type == json::kind::object ? static_cast<int>(n.num("players", -1)) : -1;
				c.updated = n.type == json::kind::object ? n.num("updated", 0) : 0;

				if (const json* sup = n.type == json::kind::object ? n.get("supported") : nullptr; sup && sup->type == json::kind::array)
				{
					for (const json& e : sup->a)
					{
						std::vector<std::string> names;
						const std::string title = e.type == json::kind::object ? shelf::chat_clean(e.str("title")) : std::string();

						if (title.empty() || title.size() > 80 || c.supported.size() >= 64)
						{
							continue;
						}

						names.push_back(title);

						if (const json* al = e.get("aliases"); al && al->type == json::kind::array)
						{
							for (const json& a : al->a)
							{
								if (a.type == json::kind::string && !a.s.empty() && a.s.size() <= 80 && names.size() < 8)
								{
									names.push_back(shelf::chat_clean(a.s));
								}
							}
						}

						c.supported.push_back(std::move(names));
					}
				}

				if (c.name.empty() || c.name.size() > 40 || c.site.size() > 60 || c.players < 0 || view.networks.size() == 2)
				{
					continue;
				}

				if (const json* games = n.get("games"); games && games->type == json::kind::array)
				{
					for (const json& g : games->a)
					{
						const std::string title = g.type == json::kind::object ? shelf::chat_clean(g.str("title")) : std::string();

						if (!title.empty() && title.size() <= 80 && c.games.size() < 6)
						{
							c.games.emplace_back(title, static_cast<int>(g.num("players")));
						}
					}
				}

				view.networks.push_back(std::move(c));
			}
		}

		return true;
	}
}
