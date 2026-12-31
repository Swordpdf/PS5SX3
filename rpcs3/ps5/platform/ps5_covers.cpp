// RPCS3-PS5 (PS5SX3 2026-11-22, AI-assisted): LaunchBox images for games the shelf does not have (ps5_covers.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_covers.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_updates.h"
#include "Utilities/File.h"

#include <sys/stat.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <thread>

namespace ps5::covers
{
	namespace
	{
		std::mutex s_mutex;
		std::condition_variable s_wake;
		std::deque<std::pair<std::string, std::string>> s_queue;   // (key, LaunchBox file)
		std::vector<std::pair<std::string, std::string>> s_done;   // (key, path or "")
		std::set<std::string> s_asked;
		bool s_started = false;
		bool s_stopped = false; // (429: no more downloads in this run)

		bool flag_on(const std::string& name)
		{
			const std::string& root = ps5::paths::root();

			for (const std::string& p : {root + "/flags/" + name, root + "/flags/" + name + ".txt", root + "/" + name, root + "/" + name + ".txt"})
			{
				struct stat st;

				if (::stat(p.c_str(), &st) == 0)
				{
					return true;
				}
			}

			return false;
		}

		bool key_ok(const std::string& key)
		{
			return !key.empty() && key.size() <= 120 && std::all_of(key.begin(), key.end(), [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); });
		}

		bool file_ok(const std::string& file)
		{
			return !file.empty() && file.size() <= 120 && file.find('/') == std::string::npos && file.find("..") == std::string::npos &&
				(file.ends_with(".png") || file.ends_with(".jpg") || file.ends_with(".jpeg"));
		}

		void answer(const std::string& key, const std::string& path)
		{
			std::lock_guard lock(s_mutex);
			s_done.emplace_back(key, path);
		}

		[[noreturn]] void run()
		{
			const std::string dir = fs::get_config_dir(true) + "covers/";
			fs::create_path(dir);

			while (true)
			{
				std::pair<std::string, std::string> job;
				{
					std::unique_lock lock(s_mutex);
					s_wake.wait(lock, [] { return !s_queue.empty(); });
					job = std::move(s_queue.front());
					s_queue.pop_front();
				}

				const auto& [key, file] = job;
				const std::string ext = file.ends_with(".png") ? ".png" : ".jpg";
				const std::string path = dir + key + ext;

				if (fs::stat_t st{}; fs::get_stat(path, st) && st.size > 0)
				{
					answer(key, path);
					continue;
				}

				if (fs::is_file(dir + key + ".none") || s_stopped)
				{
					answer(key, {});
					continue;
				}

				std::string body, error;
				int status = 0;
				const bool ok = ps5::updates::request_https("GET", "https://images.launchbox-app.com/" + file, {}, {}, 8 * 1024 * 1024, body, status, error, [] { return false; });

				if (ok && status == 200 && !body.empty())
				{
					// (the storage is full: no picture, rather than one cut short that would stay)
					const bool written = fs::write_file(path, fs::rewrite, body);

					if (!written)
					{
						fs::remove_file(path);
					}

					ps5::log::info("COVERS", "LaunchBox image for %s: %zu bytes%s", key.c_str(), body.size(), written ? "" : ", not written");
					answer(key, written ? path : std::string());
				}
				else
				{
					if (status == 404)
					{
						fs::write_file(dir + key + ".none", fs::rewrite, std::string());
					}
					else if (status == 429)
					{
						s_stopped = true;
						ps5::log::warning("COVERS", "LaunchBox says too many requests: no more images in this run");
					}
					else
					{
						ps5::log::warning("COVERS", "LaunchBox image for %s: %d %s", key.c_str(), status, error.c_str());
					}

					answer(key, {});
				}
			}
		}
	}

	void want(const std::string& key, const std::string& file)
	{
		std::lock_guard lock(s_mutex);

		if (!key_ok(key) || !s_asked.insert(key).second)
		{
			return;
		}

		if (!file_ok(file) || flag_on("nolaunchbox"))
		{
			s_done.emplace_back(key, std::string());
			return;
		}

		s_queue.emplace_back(key, file);

		if (!s_started)
		{
			s_started = true;
			std::thread(run).detach();
		}

		s_wake.notify_one();
	}

	std::vector<std::pair<std::string, std::string>> take()
	{
		std::lock_guard lock(s_mutex);
		std::vector<std::pair<std::string, std::string>> out = std::move(s_done);
		s_done.clear();
		return out;
	}
}
