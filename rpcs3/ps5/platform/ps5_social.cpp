// RPCS3-PS5, PS5SX3 friends step 2: see ps5_social.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_social.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/shelf/shelf_art.h"
#include "Emu/NP/rpcn_client.h"
#include "Utilities/File.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <random>
#include <thread>

namespace ps5::social
{
	namespace
	{
		std::string social_dir()
		{
			return ps5::paths::config_dir() + "social/";
		}

		std::string session_file()
		{
			return social_dir() + "session.txt";
		}

		int64_t now()
		{
			return static_cast<int64_t>(std::time(nullptr));
		}

		std::string left_file(const std::string& npid)
		{
			std::string safe;

			for (const char c : npid)
			{
				safe += (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' ? c : '_';
			}

			return social_dir() + "left-" + safe;
		}
	}

	bool has_left(const std::string& npid)
	{
		return !npid.empty() && fs::is_file(left_file(npid));
	}

	void set_left(const std::string& npid, bool left)
	{
		if (npid.empty())
		{
			return;
		}

		if (!left)
		{
			fs::remove_file(left_file(npid));
			return;
		}

		fs::create_path(social_dir());

		if (!fs::write_file(left_file(npid), fs::rewrite, std::string("Delete my profile: off PS5SX3's server until Use PS5SX3's server again\n")))
		{
			ps5::log::warning("SOCIAL", "staying off the server could not be kept (for this run only)");
		}
	}

	std::string server()
	{
		if (fs::file f(social_dir() + "server.txt"); f)
		{
			std::string s = f.to_string();

			while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '/'))
			{
				s.pop_back();
			}

			if (s.starts_with("https://") && s.size() < 200 && s.find_first_of(" \t\"") == std::string::npos)
			{
				return s;
			}
		}

		return std::string(k_server);
	}

	void client::forget()
	{
		m_token.clear();
		m_expires = 0;
		fs::remove_file(session_file());
	}

	bool client::sign_in(rpcn::rpcn_client* rpcn, const std::string& npid, std::string& error)
	{
		m_rpcn = rpcn;

		if (!shelf::valid_rpcn_npid(npid))
		{
			error = "no RPCN account";
			return false;
		}

		if (m_npid != npid)
		{
			m_token.clear();
			m_npid = npid;
		}

		// A session saved for this account that has a day or more left.
		if (m_token.empty())
		{
			if (fs::file f(session_file()); f)
			{
				const std::string text = f.to_string();
				char who[32] = {};
				char token[80] = {};
				long long expires = 0;

				if (std::sscanf(text.c_str(), "%31s %79s %lld", who, token, &expires) == 3 && npid == who && std::strlen(token) == 64 && expires > now() + 86400)
				{
					m_token = token;
					m_expires = expires;
				}
			}
		}

		if (!m_token.empty() && m_expires > now() + 86400)
		{
			return true;
		}

		return new_session(error);
	}

	bool client::new_session(std::string& error)
	{
		m_token.clear();

		if (!m_rpcn || !m_rpcn->is_authentified())
		{
			error = "RPCN is not signed in";
			return false;
		}

		const answer c = send("POST", "/v1/challenge", "{}", "application/json");
		const std::optional<json> cj = c.ok() ? parse_json(c.body) : std::nullopt;
		const std::string nonce = cj ? cj->str("nonce") : std::string();

		if (nonce.size() != 32)
		{
			error = c.status ? "the server gave no nonce (" + std::to_string(c.status) + (c.error.empty() ? "" : ": " + c.error) + ")" : c.error;
			return false;
		}

		const std::optional<std::vector<u8>> ticket = m_rpcn->ps5_request_ticket(k_service_id, std::vector<u8>(nonce.begin(), nonce.end()));

		if (!ticket)
		{
			error = "RPCN gave no ticket";
			return false;
		}

		const answer s = send("POST", "/v1/session", session_body(*ticket), "application/json");
		const std::optional<session> got = s.ok() ? parse_session(s.body) : std::nullopt;

		if (!got || got->npid != m_npid)
		{
			error = s.status ? "the server refused the sign-in (" + std::to_string(s.status) + (s.error.empty() ? "" : ": " + s.error) + ")" : s.error;
			return false;
		}

		m_token = got->token;
		m_expires = got->expires;
		fs::create_path(social_dir());

		if (!fs::write_file(session_file(), fs::rewrite, fmt::format("%s %s %lld\n", m_npid, m_token, static_cast<long long>(m_expires))))
		{
			ps5::log::warning("SOCIAL", "the session could not be kept (signed in for this run only)");
		}

		ps5::log::stage("social: signed in to PS5SX3's server");
		return true;
	}

	answer client::send(const std::string& method, const std::string& path, const std::string& body, const std::string& content_type)
	{
		answer a;
		std::string headers;

		if (!m_token.empty())
		{
			headers += "Authorization: Bearer " + m_token + "\r\n";
		}

		if (method != "GET")
		{
			headers += "Content-Type: " + content_type + "\r\n";
		}

		if (!ps5::updates::request_https(method, server() + path, headers, body, 1024 * 1024, a.body, a.status, a.error, [] { return false; }))
		{
			a.status = 0;
			return a;
		}

		if (!a.ok())
		{
			a.error = error_of(a.body);
		}

		return a;
	}

	answer client::call_public(const std::string& method, const std::string& path)
	{
		answer a = send(method, path, {}, "application/json");

		if (!a.ok())
		{
			ps5::log::warning("SOCIAL", "%s %s: %d %s", method.c_str(), log_path(path).c_str(), a.status, a.error.c_str());
		}

		return a;
	}

	// ---- (2026-11-22) counted anonymously
	namespace
	{
		std::mutex s_anon_mutex;
		std::condition_variable s_anon_wake;
		std::string s_anon_title_id;  // (s_anon_mutex) the game running, "" none
		std::string s_anon_title;
		uint64_t s_anon_gen = 0;      // (s_anon_mutex) changes with each game
		bool s_anon_stop_due = false; // (s_anon_mutex) "it stopped" to say
		bool s_anon_running = false;  // (s_anon_mutex) the thread
		std::atomic<bool> s_anon_on{true};

		bool anon_post(const std::string& path, const std::string& body)
		{
			std::string out, error;
			int status = 0;
			const bool ok = ps5::updates::request_https("POST", server() + path, "Content-Type: application/json\r\n", body, 4096, out, status, error,
				[] { return false; }) && status == 200;

			if (!ok)
			{
				// (the log: which call and how it went; never the number)
				ps5::log::warning("SOCIAL", "POST %s: %d %s", path.c_str(), status, error.c_str());
			}

			return ok;
		}

		[[noreturn]] void anon_run()
		{
			std::unique_lock lock(s_anon_mutex);

			while (true)
			{
				if (s_anon_stop_due)
				{
					s_anon_stop_due = false;
					lock.unlock();
					anon_post("/v1/anon/stop", "{\"id\":" + quote(anon_id()) + "}");
					lock.lock();
					continue;
				}

				if (s_anon_title_id.empty())
				{
					s_anon_wake.wait(lock, [] { return s_anon_stop_due || !s_anon_title_id.empty(); });
					continue;
				}

				const uint64_t gen = s_anon_gen;
				const std::string body = "{\"id\":" + quote(anon_id()) + ",\"title_id\":" + quote(s_anon_title_id) + ",\"title\":" + quote(s_anon_title) + "}";
				lock.unlock();

				if (anon_post("/v1/anon/playing", body))
				{
					ps5::log::info("SOCIAL", "this console is counted anonymously in PS5SX3's players by game");
				}

				lock.lock();
				s_anon_wake.wait_for(lock, std::chrono::minutes(4), [&] { return s_anon_stop_due || s_anon_gen != gen; });
			}
		}

		bool hex32(const std::string& s)
		{
			return s.size() == 32 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
		}
	}

	std::string anon_id()
	{
		static std::mutex mutex;
		static std::string id;
		std::lock_guard lock(mutex);

		if (!id.empty())
		{
			return id;
		}

		const std::string path = social_dir() + "anon-id.txt";

		if (fs::file f(path); f)
		{
			std::string s = f.to_string();

			while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
			{
				s.pop_back();
			}

			if (hex32(s))
			{
				id = s;
				return id;
			}
		}

		// A new number: random, nothing about the console or the player in it.
		std::random_device rd;
		uint64_t mix = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
		char buf[33];

		for (int i = 0; i < 4; i++)
		{
			mix = mix * 6364136223846793005ull + 1442695040888963407ull;
			const uint32_t v = static_cast<uint32_t>(rd()) ^ static_cast<uint32_t>(mix >> 32);
			std::snprintf(buf + i * 8, 9, "%08x", v);
		}

		id.assign(buf, 32);
		fs::create_path(social_dir());
		fs::write_file(path, fs::rewrite, id + "\n");
		return id;
	}

	void set_anon_counted(bool counted)
	{
		s_anon_on = counted;
	}

	bool anon_counted()
	{
		return s_anon_on;
	}

	void anon_playing_start(const std::string& title_id, const std::string& title, bool counted)
	{
		s_anon_on = counted;
		std::lock_guard lock(s_anon_mutex);

		if (!counted || title_id.empty())
		{
			s_anon_stop_due = s_anon_stop_due || !s_anon_title_id.empty();
			s_anon_title_id.clear();
			s_anon_wake.notify_all();
			return;
		}

		s_anon_title_id = title_id;
		s_anon_title = title;
		s_anon_gen++;

		if (!s_anon_running)
		{
			s_anon_running = true;
			std::thread(anon_run).detach();
		}

		s_anon_wake.notify_all();
	}

	void anon_playing_stop()
	{
		std::lock_guard lock(s_anon_mutex);

		if (!s_anon_title_id.empty())
		{
			s_anon_title_id.clear();
			s_anon_stop_due = true;
			s_anon_wake.notify_all();
		}
	}

	answer client::call(const std::string& method, const std::string& path, const std::string& body, const std::string& content_type)
	{
		if (m_token.empty())
		{
			answer a;
			a.error = "not signed in to PS5SX3's server";
			return a;
		}

		answer a = send(method, path, body, content_type);

		if (a.status == 401 && m_rpcn)
		{
			std::string error;

			if (new_session(error))
			{
				a = send(method, path, body, content_type);
			}
		}

		// (the log: the call and how it went, never the token or what was sent)
		if (!a.ok())
		{
			ps5::log::warning("SOCIAL", "%s %s: %d %s", method.c_str(), log_path(path).c_str(), a.status, a.error.c_str());
		}

		return a;
	}

	std::string avatar_path(const std::string& npid, int rev)
	{
		return shelf::valid_rpcn_npid(npid) && rev >= 0 ? social_dir() + "avatars/" + npid + "-" + std::to_string(rev) + ".png" : std::string();
	}

	void save_my_picture(const std::string& npid, int builtin, int rev)
	{
		if (!shelf::valid_rpcn_npid(npid))
		{
			return;
		}

		const std::string path = social_dir() + "me-" + npid + ".txt";
		const std::string text = std::to_string(builtin) + " " + std::to_string(rev) + "\n";
		std::string was;

		if (fs::file f(path); f)
		{
			was = f.to_string();
		}

		if (was != text)
		{
			fs::create_path(social_dir());
			fs::write_file(path, fs::rewrite, text);
		}
	}

	void load_my_picture(const std::string& npid, int& builtin, std::string& picture)
	{
		builtin = -1;
		picture.clear();

		if (!shelf::valid_rpcn_npid(npid))
		{
			return;
		}

		std::string text;

		if (fs::file f(social_dir() + "me-" + npid + ".txt"); f)
		{
			text = f.to_string();
		}

		int b = -1;
		int rev = -1;

		if (std::sscanf(text.c_str(), "%d %d", &b, &rev) != 2)
		{
			return;
		}

		builtin = b >= 0 && b < shelf::k_builtin_avatars ? b : -1;

		if (const std::string path = avatar_path(npid, rev); !path.empty() && fs::is_file(path))
		{
			picture = path;
		}
	}

	std::vector<uint8_t> avatar_from_file(const std::string& path, std::string& error)
	{
		fs::file f(path);

		if (!f || f.size() > 8 * 1024 * 1024)
		{
			error = f ? "the picture is over 8 MB" : "the picture could not be read";
			return {};
		}

		const std::vector<uint8_t> bytes = f.to_vector<uint8_t>();
		return shelf::avatar_png(bytes, 128, error);
	}

	std::string find_avatar_file()
	{
		std::vector<std::string> places = {ps5::paths::emulator_dir()};

		for (int i = 0; i < 8; i++)
		{
			places.push_back(fmt::format("/mnt/usb%d/", i));
			places.push_back(fmt::format("/mnt/usb%d/PS5SX3/", i));
		}

		for (const std::string& dir : places)
		{
			for (const char* name : {"avatar.png", "avatar.jpg", "avatar.jpeg"})
			{
				if (fs::is_file(dir + name))
				{
					return dir + name;
				}
			}
		}

		return {};
	}
}
