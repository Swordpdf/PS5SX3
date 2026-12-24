// RPCS3-PS5 (PS5SX3 TB21, AI-assisted): System Update > Download patches and settings (ps5_rpcs3_db_fetch.h says where the files go and how
// they are used; ps5_rpcs3_db.h reads the replies). The checks before anything is written: the patch server's reply is for this patch engine's
// version (1.2), its sha256 is the text's, RPCS3's own patch loader reads the text (as RPCS3's Patch Manager checks it) and it has patches for
// at least 100 executables; the config database reads and gives at least 100 games' files. A download that fails leaves what was there.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_rpcs3_db_fetch.h"
#include "ps5/platform/ps5_rpcs3_db.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/logging/ps5_log.h"

#include "Crypto/utils.h"
#include "Utilities/File.h"
#include "Utilities/bin_patch.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <sstream>

namespace ps5::rpcs3db
{
	namespace
	{
		constexpr usz k_patch_max = 32u << 20;    // the reply is about 1.3 MB (patch.yml 1.18 MB in 2026-10, as one JSON string)
		constexpr usz k_config_max = 96u << 20;   // the whole config database
		constexpr std::size_t k_least_hashes = 100;
		constexpr std::size_t k_least_configs = 100;

		std::string lower(std::string s)
		{
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return s;
		}

		std::string today()
		{
			const std::time_t now = std::time(nullptr);
			std::tm tm{};
			gmtime_r(&now, &tm);
			char text[32];
			std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M UTC", &tm);
			return text;
		}

		bool write_whole(const std::string& path, const std::string& text)
		{
			fs::pending_file file(path);
			return file.file && file.file.write(text.data(), text.size()) == text.size() && file.commit();
		}

		std::string fs_error()
		{
			return fmt::format("%s", fs::g_tls_error);
		}

		std::string fetched_words(int status, const std::string& error)
		{
			return error.empty() ? fmt::format("HTTP %d", status) : error;
		}

		void get_patches(outcome& out, const std::function<bool()>& cancelled)
		{
			const std::string path = downloaded_patch_file();
			std::string url = std::string(k_patch_url) + patch_engine_version;
			std::string have;

			if (const fs::file file(path); file)
			{
				const std::string text = file.to_string();
				have = lower(sha256_get_hash(text.data(), text.size(), true));
				url += "&sha256=" + have;
			}

			std::string body, error;
			int status = 0;
			ps5::log::info("RPCS3DB", "patches: asking %s", url.c_str());

			if (!ps5::updates::fetch_https(url, k_patch_max, body, status, error, cancelled))
			{
				out.cancelled = cancelled && cancelled();
				out.patch_error = "the patch server did not answer (" + fetched_words(status, error) + ")";
				return;
			}

			patch_reply reply;

			if (!parse_patch_reply(body, reply, error))
			{
				out.patch_error = error;
				return;
			}

			if (reply.code == 1)
			{
				out.patches = outcome::state::up_to_date;
				ps5::log::info("RPCS3DB", "patches: the downloaded patch.yml (%s) is the newest", have.c_str());
				return;
			}

			if (reply.code != 0)
			{
				out.patch_error = reply.code == -1 ? "the server has no patches for patch engine " + std::string(patch_engine_version) :
					reply.code == -2 ? std::string("the patch server is under maintenance") : fmt::format("the patch server refused the request (%d)", reply.code);
				return;
			}

			if (reply.version != patch_engine_version)
			{
				out.patch_error = "the patches are for patch engine " + reply.version + ", not " + patch_engine_version;
				return;
			}

			const std::string sha = lower(sha256_get_hash(reply.patch.data(), reply.patch.size(), true));

			if (sha != lower(reply.sha256))
			{
				out.patch_error = "the patches came down damaged (their sha256 is " + sha + ", the server's " + reply.sha256 + ")";
				return;
			}

			patch_engine::patch_map map;
			std::stringstream log;

			if (!patch_engine::load(map, "From Download", reply.patch, true, &log) || map.size() < k_least_hashes)
			{
				out.patch_error = fmt::format("the patches can't be read as a patch file (%u executables; %s)", map.size(), log.str().substr(0, 200));
				return;
			}

			if (!fs::create_path(fs::get_parent_dir(path)) || !write_whole(path, reply.patch))
			{
				out.patch_error = "the patches could not be saved in " + path + " (" + fs_error() + ")";
				return;
			}

			out.patches = outcome::state::updated;
			out.patch_hashes = map.size();
			ps5::log::info("RPCS3DB", "patches: %s saved (%zu bytes, sha256 %s, patches for %zu executables)", path.c_str(), reply.patch.size(), sha.c_str(), map.size());
		}

		void get_configs(outcome& out, const std::function<bool()>& cancelled)
		{
			std::string body, error;
			int status = 0;
			ps5::log::info("RPCS3DB", "settings: asking %s", k_config_url);

			if (!ps5::updates::fetch_https(k_config_url, k_config_max, body, status, error, cancelled))
			{
				out.cancelled = cancelled && cancelled();
				out.config_error = "the config database did not answer (" + fetched_words(status, error) + ")";
				return;
			}

			config_database db;

			if (!parse_config_database(body, db, error))
			{
				out.config_error = error;
				return;
			}

			body = {};

			if (db.has_code && db.code < 0)
			{
				out.config_error = db.code == -2 ? std::string("the config database is under maintenance") : fmt::format("the config database refused the request (%d)", db.code);
				return;
			}

			const std::map<std::string, std::string> files = wiki_config_files(db);

			if (files.size() < k_least_configs)
			{
				out.config_error = fmt::format("the config database gave settings for only %u games (of %u)", files.size(), db.games.size());
				return;
			}

			// Written whole beside the folder, then put in its place: a download that stops halfway leaves the old one (or none).
			const std::string dir = downloaded_configs_dir();
			std::string parent = dir;
			parent.pop_back();
			const std::string fresh = parent + ".new/";
			const std::string old = parent + ".old/";
			fs::remove_all(fresh, true, true);

			if (!fs::create_path(fresh))
			{
				out.config_error = "the settings could not be saved in " + fresh + " (" + fs_error() + ")";
				return;
			}

			for (const auto& [name, text] : files)
			{
				if (cancelled && cancelled())
				{
					out.cancelled = true;
					fs::remove_all(fresh, true, true);
					out.config_error = "stopped";
					return;
				}

				if (!fs::write_file(fresh + name, fs::rewrite, text.data(), text.size()))
				{
					out.config_error = "the settings could not be saved in " + fresh + name + " (" + fs_error() + ")";
					fs::remove_all(fresh, true, true);
					return;
				}
			}

			const std::string done = fmt::format("RPCS3's config database (%s), version %s, downloaded %s: %u games' settings, filtered as the title's "
				"game_configs_wiki (ps5_rpcs3_db.h). Delete this folder to use the title's own again.\n", k_config_url, db.timestamp, today(), files.size());

			if (!fs::write_file(fresh + k_configs_done, fs::rewrite, done.data(), done.size()))
			{
				out.config_error = "the settings could not be saved in " + fresh + " (" + fs_error() + ")";
				fs::remove_all(fresh, true, true);
				return;
			}

			fs::remove_all(old, true, true);
			const bool had = fs::is_dir(parent);

			if ((had && !fs::rename(parent, parent + ".old", false)) || !fs::rename(parent + ".new", parent, false))
			{
				out.config_error = "the settings could not be put in place in " + dir + " (" + fs_error() + ")";

				if (had && !fs::is_dir(parent))
				{
					fs::rename(parent + ".old", parent, false);
				}

				fs::remove_all(fresh, true, true);
				return;
			}

			fs::remove_all(old, true, true);
			out.configs = true;
			out.config_files = files.size();
			out.config_timestamp = db.timestamp;
			ps5::log::info("RPCS3DB", "settings: %s: %zu games' settings (config database version %s, %zu games in it)", dir.c_str(), files.size(),
				db.timestamp.c_str(), db.games.size());
		}
	}

	outcome download_all(const std::function<bool()>& cancelled)
	{
		outcome out;
		get_patches(out, cancelled);

		if (!out.cancelled && !(cancelled && cancelled()))
		{
			get_configs(out, cancelled);
		}
		else
		{
			out.cancelled = true;
		}

		ps5::log::info("RPCS3DB", "download: patches %s%s, settings %s%s", out.patches == outcome::state::updated ? "updated" :
			out.patches == outcome::state::up_to_date ? "already the newest" : "not updated: ", out.patch_error.c_str(), out.configs ? "updated" : "not updated: ",
			out.config_error.c_str());
		return out;
	}
}
