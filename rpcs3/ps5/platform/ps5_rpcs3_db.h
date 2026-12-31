// RPCS3-PS5 (PS5SX3 TB21, AI-assisted; the owner: "can we also integrate downloading patches and configs from the rpcs3 repo from within
// the app?", then "Manual button" and "Yes, filtered like shipped"): System Update > Download patches and settings. RPCS3's two databases,
// fetched the way RPCS3's own Qt build fetches them:
//
//   - its game patches: https://rpcs3.net/compatibility?patch&api=v1&v=1.2 (the Patch Manager's "Download latest patches",
//     rpcs3qt/patch_manager_dialog.cpp): one JSON object, return_code (0 a new file, 1 the one named by &sha256= is the newest, -1 none
//     for that version, -2 maintenance, -3 a bad request), version ("1.2"), sha256 (of the file) and patch (the whole patch.yml as a string);
//   - its per-game config database: https://api.rpcs3.net/config/?api=v1 (rpcs3qt/config_database.cpp; what the title's game_configs_wiki
//     was made from, tools/ps5/make-wiki-configs.py): {"return_code": .., "timestamp": .., "games": {"<title ID>": {"config": "<yaml>"}}}.
//
// This header reads the two replies and turns the config database into the files the title ships (wiki_config_files: the same rules and the
// same bytes as make-wiki-configs.py, which tools/ps5/tests/test-rpcs3-db-ps5.sh checks on one made-up database with both). Plain C++, no
// RPCS3 dependency. The fetch, the checks and the files on the console: ps5_rpcs3_db.cpp.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/platform/ps5_selfupdate_manifest.h" // detail::json_reader

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ps5::rpcs3db
{
	inline constexpr const char* k_patch_url = "https://rpcs3.net/compatibility?patch&api=v1&v=";
	inline constexpr const char* k_config_url = "https://api.rpcs3.net/config/?api=v1";

	struct patch_reply
	{
		bool has_code = false;
		long long code = 0;
		std::string version;
		std::string sha256;
		std::string patch; // the patch.yml text (only with code 0)
	};

	struct config_database
	{
		bool has_code = false;
		long long code = 0;
		std::string timestamp;                                     // as the JSON writes it ("None" when there is none: the Python tool's words)
		std::vector<std::pair<std::string, std::string>> games;    // title ID, its config text ("" when the entry has none)
	};

	namespace detail
	{
		using reader = ps5::selfupdate::detail::json_reader;

		inline bool member_name(reader& r, std::string& key)
		{
			r.ws();
			return r.at < r.s.size() && r.s[r.at] == '"' && r.string(key);
		}

		inline bool colon(reader& r)
		{
			r.ws();

			if (r.at >= r.s.size() || r.s[r.at] != ':')
			{
				return r.fail("expected ':'");
			}

			r.at++;
			return true;
		}

		// After a member: true with `more` when a ',' follows, true without it at the '}' (consumed).
		inline bool next_member(reader& r, bool& more)
		{
			r.ws();

			if (r.at < r.s.size() && r.s[r.at] == ',')
			{
				r.at++;
				more = true;
				return true;
			}

			if (r.at < r.s.size() && r.s[r.at] == '}')
			{
				r.at++;
				more = false;
				return true;
			}

			return r.fail("expected ',' or '}'");
		}

		// '{' consumed; false at once (with `empty`) for "{}".
		inline bool open_object(reader& r, bool& empty)
		{
			r.ws();

			if (r.at >= r.s.size() || r.s[r.at] != '{')
			{
				return r.fail("expected an object");
			}

			r.at++;
			r.ws();
			empty = r.at < r.s.size() && r.s[r.at] == '}';

			if (empty)
			{
				r.at++;
			}

			return true;
		}

		inline bool to_code(const std::string& text, long long& out)
		{
			if (text.empty() || text.size() > 6)
			{
				return false;
			}

			long long v = 0;
			std::size_t i = text[0] == '-' ? 1 : 0;

			if (i == text.size())
			{
				return false;
			}

			for (; i < text.size(); i++)
			{
				if (text[i] < '0' || text[i] > '9')
				{
					return false;
				}

				v = v * 10 + (text[i] - '0');
			}

			out = text[0] == '-' ? -v : v;
			return true;
		}

		inline std::string why(const reader& r, const char* fallback)
		{
			return r.error.empty() ? std::string(fallback) : r.error;
		}
	}

	// The patch server's reply. False with `error` when it is not one JSON object of that form (members it does not know are skipped).
	inline bool parse_patch_reply(std::string_view json, patch_reply& out, std::string& error)
	{
		out = {};
		detail::reader r;
		r.s = json;
		bool empty = false;

		if (!detail::open_object(r, empty))
		{
			error = "the patch server's reply is not a JSON object";
			return false;
		}

		for (bool more = !empty; more;)
		{
			std::string key, text;
			char kind = 0;

			if (!detail::member_name(r, key) || !detail::colon(r) || !r.value(text, kind) || !detail::next_member(r, more))
			{
				error = "the patch server's reply can't be read (" + detail::why(r, "expected a member name") + ")";
				return false;
			}

			if (key == "return_code" && kind == 'n')
			{
				out.has_code = detail::to_code(text, out.code);
			}
			else if (key == "version" && kind == 's')
			{
				out.version = std::move(text);
			}
			else if (key == "sha256" && kind == 's')
			{
				out.sha256 = std::move(text);
			}
			else if (key == "patch" && kind == 's')
			{
				out.patch = std::move(text);
			}
		}

		if (!out.has_code)
		{
			error = "the patch server's reply has no return_code";
			return false;
		}

		return true;
	}

	// The config database. False with `error` when it is not one JSON object of that form.
	inline bool parse_config_database(std::string_view json, config_database& out, std::string& error)
	{
		out = {};
		out.timestamp = "None";
		detail::reader r;
		r.s = json;
		bool empty = false;
		bool games_seen = false;

		if (!detail::open_object(r, empty))
		{
			error = "the config database is not a JSON object";
			return false;
		}

		for (bool more = !empty; more;)
		{
			std::string key;

			if (!detail::member_name(r, key) || !detail::colon(r))
			{
				error = "the config database can't be read (" + detail::why(r, "expected a member name") + ")";
				return false;
			}

			r.ws();

			if (key == "games" && r.at < json.size() && json[r.at] == '{')
			{
				games_seen = true;
				bool none = false;
				detail::open_object(r, none);

				for (bool game_more = !none; game_more;)
				{
					std::string id;
					std::string config;

					if (!detail::member_name(r, id) || !detail::colon(r))
					{
						error = "the config database's games can't be read (" + detail::why(r, "expected a title ID") + ")";
						return false;
					}

					r.ws();

					if (r.at < json.size() && json[r.at] == '{')
					{
						bool fields_none = false;
						detail::open_object(r, fields_none);

						for (bool field_more = !fields_none; field_more;)
						{
							std::string field, text;
							char kind = 0;

							if (!detail::member_name(r, field) || !detail::colon(r) || !r.value(text, kind) || !detail::next_member(r, field_more))
							{
								error = "the config database's entry for " + id + " can't be read (" + detail::why(r, "expected a member name") + ")";
								return false;
							}

							if (field == "config" && kind == 's')
							{
								config = std::move(text);
							}
						}
					}
					else
					{
						std::string ignored;
						char kind = 0;

						if (!r.value(ignored, kind))
						{
							error = "the config database's entry for " + id + " can't be read (" + detail::why(r, "a bad value") + ")";
							return false;
						}
					}

					out.games.emplace_back(std::move(id), std::move(config));

					if (!detail::next_member(r, game_more))
					{
						error = "the config database's games can't be read (" + detail::why(r, "expected ',' or '}'") + ")";
						return false;
					}
				}
			}
			else
			{
				std::string text;
				char kind = 0;

				if (!r.value(text, kind))
				{
					error = "the config database can't be read (" + detail::why(r, "a bad value") + ")";
					return false;
				}

				if (key == "return_code" && kind == 'n')
				{
					out.has_code = detail::to_code(text, out.code);
				}
				else if (key == "timestamp" && (kind == 'n' || kind == 's'))
				{
					out.timestamp = text;
				}
			}

			bool more_after = false;

			if (!detail::next_member(r, more_after))
			{
				error = "the config database can't be read (" + detail::why(r, "expected ',' or '}'") + ")";
				return false;
			}

			more = more_after;
		}

		if (!games_seen && !(out.has_code && out.code < 0))
		{
			error = "the config database has no games";
			return false;
		}

		return true;
	}

	// ---- the config database filtered as tools/ps5/make-wiki-configs.py filters it (its comments say why each rule is there) ----

	namespace wiki
	{
		struct section_keys
		{
			const char* section;
			std::vector<const char*> keys;
		};

		inline const std::vector<section_keys>& allow()
		{
			static const std::vector<section_keys> list = {
				{"Video", {"Write Color Buffers", "Read Color Buffers", "Write Depth Buffer", "Read Depth Buffer", "Strict Rendering Mode",
					"Accurate ZCULL stats", "Relaxed ZCULL Sync", "Disable Vertex Cache", "Handle RSX Memory Tiling", "Allow Host GPU Labels",
					"Emulate Special Depth Comparison", "Disable Blit Engine Upscaling", "Vblank NTSC Fixup", "MSAA", "Frame limit"}},
				{"Core", {"SPU Block Size", "SPU XFloat Accuracy", "Accurate RSX reservation access", "Accurate SPU DMA", "Disable SPU GETLLAR Spin Optimization",
					"Max SPURS Threads", "MFC Commands Shuffling Limit", "SPU loop detection", "RSX FIFO Fetch Accuracy"}},
				{"VFS", {"Emulate BD-ROM Read Speed", "Emulate HDD Read Speed"}},
			};
			return list;
		}

		inline const std::set<std::string>& libraries()
		{
			static const std::set<std::string> list = {"libvdec.sprx:lle"};
			return list;
		}

		inline const std::set<std::string>& no_ps3_native()
		{
			static const std::set<std::string> list = {
				"BLES01815", "BLJS10120", "BLUS31006", "NPEB01310", "NPUB31136",
				"BLES01962", "BLJS10188", "BLUS31397", "NPEB01858", "NPUB31443",
				"BLES00246", "BLJM67001", "BLUS30109", "NPEB02182", "NPJB00698", "NPUB31633",
			};
			return list;
		}

		// Far Cry 3 and 4 (the copies the database gives "MFC Commands Shuffling Limit" to and that 1.0's reports show): without the option they run
		// well on the PS5, and RPCS3 says of it "Severely degrades performance". Left out until both ways have been compared on a console.
		inline const std::set<std::string>& no_mfc_shuffling()
		{
			static const std::set<std::string> list = {"BLES02011", "NPEB01096"};
			return list;
		}

		struct value
		{
			bool is_list = false;
			std::string text;
			std::vector<std::string> items;
		};

		using config = std::map<std::string, std::map<std::string, value>>;

		// Python's str.strip() for the characters a config line can hold.
		inline bool py_space(char c)
		{
			return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
		}

		inline std::string_view strip(std::string_view v)
		{
			while (!v.empty() && py_space(v.front()))
				v.remove_prefix(1);
			while (!v.empty() && py_space(v.back()))
				v.remove_suffix(1);
			return v;
		}

		inline std::string_view lstrip(std::string_view v)
		{
			while (!v.empty() && py_space(v.front()))
				v.remove_prefix(1);
			return v;
		}

		// make-wiki-configs.py's parse(): sections at column 0, keys at two spaces, list entries at four.
		inline config parse(std::string_view text)
		{
			config out;
			bool have_section = false, have_key = false;
			std::string section, key;

			for (std::size_t start = 0; start <= text.size();)
			{
				std::size_t end = text.find('\n', start);

				if (end == std::string_view::npos)
				{
					end = text.size();
				}

				const std::string_view line = text.substr(start, end - start);
				start = end + 1;

				if (strip(line).empty())
				{
					if (end == text.size())
						break;
					continue;
				}

				if (line.front() != ' ')
				{
					std::string_view s = line;

					while (!s.empty() && s.back() == ':')
					{
						s.remove_suffix(1); // rstrip(":")
					}

					section = std::string(strip(s));
					have_section = true;
					have_key = false;
					out[section];
				}
				else
				{
					std::size_t indent = 0;

					while (indent < line.size() && line[indent] == ' ')
					{
						indent++;
					}

					const std::string_view rest = lstrip(line);

					if (!rest.empty() && rest.front() == '-')
					{
						if (have_section && have_key && indent == 4)
						{
							value& v = out[section][key];

							if (!v.is_list)
							{
								v = value{};
								v.is_list = true;
							}

							v.items.emplace_back(strip(rest.substr(1)));
						}
					}
					else
					{
						// re.match(r"\s+([^:]+):\s*(.*)$", line): leading white space, a name without ':', then ':'
						std::size_t i = 0;

						while (i < line.size() && py_space(line[i]))
						{
							i++;
						}

						const std::size_t colon = line.find(':', i);

						// (the regex backtracks: a ':' right after two or more white-space characters matches too, with a blank name)
						if (i > 0 && colon != std::string_view::npos && (colon > i || i >= 2) && indent <= 2 && have_section)
						{
							key = colon > i ? std::string(strip(line.substr(i, colon - i))) : std::string();
							have_key = true;
							value v;
							v.text = std::string(strip(line.substr(colon + 1)));
							out[section][key] = std::move(v);
						}
					}
				}

				if (end == text.size())
				{
					break;
				}
			}

			return out;
		}

		// make-wiki-configs.py's yaml_value().
		inline std::string yaml_value(const std::string& v)
		{
			if (v == "true" || v == "false")
			{
				return v;
			}

			// re.fullmatch(r"-?\d+(\.\d+)?", v)
			{
				std::size_t i = v.size() && v[0] == '-' ? 1 : 0;
				const std::size_t digits_from = i;

				while (i < v.size() && v[i] >= '0' && v[i] <= '9')
					i++;

				bool number = i > digits_from;

				if (number && i < v.size() && v[i] == '.')
				{
					const std::size_t frac = ++i;

					while (i < v.size() && v[i] >= '0' && v[i] <= '9')
						i++;

					number = i > frac;
				}

				if (number && i == v.size())
				{
					return v;
				}
			}

			if (!v.empty() && v.front() == '"' && v.back() == '"')
			{
				return v;
			}

			std::string out = "\"";

			for (char c : v)
			{
				if (c == '"')
				{
					out += '\\';
				}

				out += c;
			}

			return out + "\"";
		}

		inline bool title_id(const std::string& id)
		{
			if (id.size() != 9)
			{
				return false;
			}

			for (std::size_t i = 0; i < 9; i++)
			{
				const char c = id[i];

				if (i < 4 ? !(c >= 'A' && c <= 'Z') : !(c >= '0' && c <= '9'))
				{
					return false;
				}
			}

			return true;
		}
	}

	// make-wiki-configs.py's make_files(): {"config_<ID>.yml": text} for every title ID with something left, in the same bytes.
	inline std::map<std::string, std::string> wiki_config_files(const config_database& db)
	{
		std::map<std::string, std::string> files;
		std::map<std::string, std::string> games; // sorted(db["games"].items()); a title ID twice: the last one, as json.load keeps it

		for (const auto& [id, cfg] : db.games)
		{
			games[id] = cfg;
		}

		for (const auto& [id, text] : games)
		{
			if (!wiki::title_id(id))
			{
				continue;
			}

			const wiki::config cfg = wiki::parse(text);
			std::vector<std::string> blocks;

			for (const wiki::section_keys& s : wiki::allow())
			{
				const auto sec = cfg.find(s.section);
				std::vector<std::string> lines;

				for (const char* k : s.keys)
				{
					if (sec == cfg.end())
					{
						break;
					}

					const auto it = sec->second.find(k);

					if (it == sec->second.end() || it->second.is_list)
					{
						continue;
					}

					if (std::string_view(s.section) == "Video" && std::string_view(k) == "Frame limit" &&
						(it->second.text != "PS3 Native" || wiki::no_ps3_native().count(id)))
					{
						continue;
					}

					if (std::string_view(k) == "MFC Commands Shuffling Limit" && wiki::no_mfc_shuffling().count(id))
					{
						continue;
					}

					lines.push_back("  " + std::string(k) + ": " + wiki::yaml_value(it->second.text));
				}

				if (std::string_view(s.section) == "Core" && sec != cfg.end())
				{
					const auto it = sec->second.find("Libraries Control");

					if (it != sec->second.end() && it->second.is_list)
					{
						std::vector<std::string> entries;

						for (const std::string& e : it->second.items)
						{
							if (wiki::libraries().count(e))
							{
								entries.push_back(e);
							}
						}

						if (!entries.empty())
						{
							lines.push_back("  Libraries Control:");

							for (const std::string& e : entries)
							{
								lines.push_back("    - " + e);
							}
						}
					}
				}

				if (!lines.empty())
				{
					blocks.push_back(std::string(s.section) + ":");
					blocks.insert(blocks.end(), lines.begin(), lines.end());
				}
			}

			if (blocks.empty())
			{
				continue;
			}

			std::string out = "# " + id + ": the settings the RPCS3 wiki recommends for this game (RPCS3's config database, api.rpcs3.net/config, version " +
				db.timestamp + "),\n# limited to the ones that mean the same on any GPU (tools/ps5/make-wiki-configs.py). Shipped settings and the launcher's "
				"options win over them.\n";

			for (const std::string& b : blocks)
			{
				out += b;
				out += '\n';
			}

			files["config_" + id + ".yml"] = std::move(out);
		}

		return files;
	}
}
