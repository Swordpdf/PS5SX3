// RPCS3-PS5: the launcher (see ps5_launcher.h).
//
// One "session" is the launcher on the screen: the display is opened, the interface runs on it (pads in, frames out, the scanner's
// results taken as they come) until the person chooses a game or quits, and the display is closed again. A game is booted by the
// program around the launcher (hooks::run_game), with the display free for RPCS3's own renderer; when it ends, the next session
// opens the display again. Everything the launcher shows was made by the code in shelf/ (which the preview tool runs on a desktop).
//
// Copyright (C) 2026 swordpdf, Phillow, Bushigan
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher.h"
#include "ps5_launcher_audio.h"
#include "ps5_launcher_cache.h"
#include "ps5_launcher_disc.h"
#include "ps5_launcher_display.h"
#include "ps5_launcher_framegen.h"
#include "ps5_launcher_gameboot.h"
#include "ps5_launcher_gamedata.h"
#include "ps5_launcher_hometile.h"
#include "ps5_launcher_trophies.h"
#include "ps5_launcher_uninstall.h"
#include "ps5_launcher_versions.h"

#include "ps5/filesystem/ps5_fsinfo.h"
#include "ps5/filesystem/ps5_hdd0.h"
#include "ps5/filesystem/ps5_disc_play.h"
#include "ps5/filesystem/ps5_drive_wait.h"
#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/filesystem/ps5_rootloc.h"
#include "ps5/input/ps5_pad_service.h"
#include "ps5/input/ps5_usb_keyboard.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_custom_config.h"
#include "ps5/audio/ps5_audio_backend.h"
#include "ps5/platform/ps5_game_audio.h"
#include "ps5/platform/ps5_game_language.h"
#include "ps5/platform/ps5_game_options.h"
#include "ps5/platform/ps5_firmware.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/ps5_pkg.h"
#include "ps5/platform/ps5_pkg_start.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/platform/ps5_title_quirks.h" // TB23: disc_empty_dir
#include "ps5/platform/ps5_boot_update.h" // TB23: update_game_now in the boot
#include "ps5/platform/ps5_selfupdate.h"
#include "ps5/platform/ps5_rpcs3_db_fetch.h"
#include "ps5/platform/ps5_testbuild.h"
#include "ps5/platform/ps5_credits.h"
#include "ps5/platform/ps5_trophies.h"
#include "ps5/platform/ps5_yml_retire.h"
#include "ps5/platform/ps5_friends.h" // PS5SX3 friends
#include "ps5/platform/ps5_social.h"  // PS5SX3 friends step 2
#include "ps5/platform/ps5_covers.h" // (2026-11-22) LaunchBox images

#include "ps5/shelf/shelf_art.h"
#include "ps5/shelf/shelf_fonts.h"
#include "ps5/shelf/shelf_padmap.h"
#include "ps5/shelf/shelf_paint.h"
#include "ps5/shelf/shelf_rpcn.h"
#include "ps5/shelf/shelf_scan.h"
#include "ps5/shelf/shelf_uninstall.h"
#include "ps5/shelf/shelf_state.h"
#include "ps5/shelf/shelf_ui.h"
#include "ps5/video/ps5_hud.h"
#include "ps5/video/ps5_system_dialog.h"

#include "Utilities/Thread.h"
#include "Emu/System.h" // PS5SX3 TB23: Emulator::SetGameDir (a multi-game disc's game)
#include "Emu/system_utils.hpp"
#include "Emu/NP/rpcn_client.h"
#include "Emu/NP/rpcn_config.h"
#include "Emu/NP/np_helpers.h" // PS5SX3 friends: string_to_communication_id
#include "rpcs3_version.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <sys/stat.h>
#include <thread>

// (2026-11-22, the owner: "QR + browser") the PS5's own web browser (SceShellCore's, libSceSystemService), as PS5SX2 opens it
extern "C" int sceSystemServiceLaunchWebBrowser(const char* url, void* param);

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#pragma clang diagnostic ignored "-Wextern-c-compat"
#pragma clang diagnostic ignored "-Wunsafe-buffer-usage"
#endif
#include <wolfssl/openssl/evp.h>
#include <wolfssl/wolfcrypt/pwdbased.h>
#ifdef __clang__
#pragma clang diagnostic pop
#endif

namespace ps5::launcher
{
	namespace
	{
		// PS5SX3 TB13: a line of the package and update passes in the menu's language: each of its parts ("; " between them) that is one of the
		// menu's texts; the others (a game's name, counts) stay English.
		std::string localized_line(shelf::lang language, const std::string& line)
		{
			std::string out;
			size_t pos = 0;

			while (pos <= line.size())
			{
				const size_t end = std::min(line.find("; ", pos), line.size());
				const std::string part = line.substr(pos, end - pos);
				const std::string_view text = part.empty() ? std::string_view() : shelf::translate(language, part);
				out += pos == 0 ? "" : "; ";
				out += text.empty() ? part : std::string(text);
				pos = end + 2;
			}

			return out;
		}

		using clock = std::chrono::steady_clock;
		using namespace std::chrono_literals;

		// (The account page's checks of the server, the username and the token are shelf::valid_rpcn_host, _npid and _token: shelf_rpcn.h.)

		// PS5SX3 TB19.7: the account page's DNS server is RPCS3's Net: DNS address in config.yml. RPCS3 reads config.yml at every boot
		// (Emulator::Init), so the next game gets it: np_handler tells the game it is its DNS server (cellNetCtl) and sys_net sends the game's
		// lookups there (np_dnshook answers the IP swap list's names itself). Only while the game's network is on (Net: Internet enabled). ps5.yml's
		// own Net: DNS address is applied over config.yml and wins (the page says so), a game's own configuration file over both. RPCN's own
		// connection does not use it: rpcn_client's getaddrinfo is the console's resolver (ps5/platform/libc/ps5_netdb.cpp).
		std::string config_file_text(const std::string& path)
		{
			const fs::file file(path);
			return file && file.size() < (4u << 20) ? file.to_string() : std::string();
		}

		std::string config_yml_path()
		{
			return fs::get_config_dir(true) + "config.yml"; // the file Emulator::Init reads
		}

		// ps5.yml's DNS server, when it sets one.
		std::optional<std::string> ps5_yml_dns_server()
		{
			std::optional<std::string> dns = shelf::config_text_value(config_file_text(ps5::paths::ps5_config_file()), "Net", "DNS address");
			return dns && !dns->empty() ? dns : std::nullopt;
		}

		// The DNS server the games get: ps5.yml's (applied over config.yml at every boot), else config.yml's, else RPCS3's 8.8.8.8. PS5SX3 TB21: the
		// page shows this one (it showed config.yml's, while a Net block of ps5.yml's own set another).
		std::string saved_dns_server()
		{
			if (const std::optional<std::string> yml = ps5_yml_dns_server())
			{
				return *yml;
			}

			const std::optional<std::string> dns = shelf::config_text_value(config_file_text(config_yml_path()), "Net", "DNS address");
			return dns && !dns->empty() ? *dns : std::string(shelf::k_default_dns);
		}

		// PS5SX3 TB23: the secondary DNS server the games get (Net: Secondary DNS address, Emu/NP/np_dns_fallback.h): ps5.yml's when it has the
		// line (an empty one is none), else config.yml's; "" for none.
		std::string saved_secondary_dns_server()
		{
			if (const std::optional<std::string> yml = shelf::config_text_value(config_file_text(ps5::paths::ps5_config_file()), "Net", "Secondary DNS address"))
			{
				return *yml;
			}

			return shelf::config_text_value(config_file_text(config_yml_path()), "Net", "Secondary DNS address").value_or(std::string());
		}

		// PS5SX3 TB21 (AI-assisted, the owner: "setting dns in the xmb is also broken - it doesnt work the way it does when editing the yml
		// file"; "Write full Net block"): the page wrote only Net: DNS address, into config.yml. RPCS3's Net: Internet enabled is Disconnected by
		// default, and np_handler reads the DNS server only with the network on, so nothing changed for the games; and ps5.yml's own Net block,
		// which people write by hand, is applied over config.yml and won. Now the page writes that same block into ps5.yml: Internet enabled:
		// Connected, DNS address, and with an RPCN account PSN status: RPCN (shelf::config_text_with_net; every other line of the file is kept).
		// The file written beside it and renamed over it. False when ps5.yml could not be read or written, or its Net section is not in RPCS3's
		// plain layout (a flow map: left alone). PS5SX3 TB23: and the secondary DNS server, `dns2` ("" none: the line is emptied when there is one).
		bool save_net_settings(const std::string& dns, const std::string& dns2, bool rpcn)
		{
			const std::string path = ps5::paths::ps5_config_file();
			std::string text;

			if (const fs::file file(path); file)
			{
				text = file.to_string();
			}
			else if (fs::is_file(path))
			{
				return false;
			}

			const std::optional<std::string> changed = shelf::config_text_with_net(text, dns, rpcn, std::string_view(dns2));

			if (!changed)
			{
				return false;
			}

			if (*changed == text)
			{
				return true;
			}

			fs::pending_file temp(path);
			return temp.file && temp.file.write(changed->data(), changed->size()) == changed->size() && temp.commit();
		}

		bool derive_rpcn_password(std::string_view password, std::string& derived)
		{
			constexpr std::string_view salt = "No matter where you go, everybody's connected.";
			std::array<unsigned char, SHA3_256_DIGEST_LENGTH> digest{};
			if (wc_PBKDF2(digest.data(), reinterpret_cast<const unsigned char*>(password.data()), static_cast<int>(password.size()),
				reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()), 200'000, static_cast<int>(digest.size()), WC_SHA3_256) != 0)
			{
				return false;
			}

			constexpr char hex[] = "0123456789ABCDEF";
			derived.resize(digest.size() * 2);
			for (size_t i = 0; i < digest.size(); i++)
			{
				derived[i * 2] = hex[digest[i] >> 4];
				derived[i * 2 + 1] = hex[digest[i] & 15];
			}
			std::fill(digest.begin(), digest.end(), 0);
			return true;
		}

		// ---- the controllers ----

		uint32_t map_buttons(const sce_pad_data& d)
		{
			namespace sb = ps5::input::sce_pad_button;
			namespace ub = shelf::button;

			uint32_t out = 0;
			const auto has = [&](uint32_t bit) { return (d.buttons & bit) != 0; };

			out |= has(sb::up) ? ub::up : 0;
			out |= has(sb::down) ? ub::down : 0;
			out |= has(sb::left) ? ub::left : 0;
			out |= has(sb::right) ? ub::right : 0;
			out |= has(sb::cross) ? ub::cross : 0;
			out |= has(sb::circle) ? ub::circle : 0;
			out |= has(sb::square) ? ub::square : 0;
			out |= has(sb::triangle) ? ub::triangle : 0;
			out |= has(sb::l1) ? ub::l1 : 0;
			out |= has(sb::r1) ? ub::r1 : 0;
			out |= (has(sb::l2) || d.l2 > 170) ? ub::l2 : 0;
			out |= (has(sb::r2) || d.r2 > 170) ? ub::r2 : 0;
			out |= has(sb::options) ? ub::options : 0;
			out |= has(sb::touch_pad) ? ub::touch : 0;
			return out;
		}

		// What the pads hold now: any pad's buttons, and the left stick of the pad that moves it furthest. A pad the system has taken
		// (its menu is open) reads as nothing.
		shelf::input_state read_pads()
		{
			auto& service = ps5::input::pad_service::get();
			service.refresh_users();

			shelf::input_state in;
			float strongest = 0.0f;

			for (int slot = 0; slot < ps5::input::max_pads; slot++)
			{
				const ps5::input::pad_sample sample = service.read(slot);

				if (!sample.valid || !sample.connected || (sample.data.buttons & ps5::input::sce_pad_button::intercepted))
				{
					continue;
				}

				in.held |= map_buttons(sample.data);

				const float x = std::clamp((static_cast<float>(sample.data.left_stick_x) - 128.0f) / 127.0f, -1.0f, 1.0f);
				const float y = std::clamp((static_cast<float>(sample.data.left_stick_y) - 128.0f) / 127.0f, -1.0f, 1.0f);
				const float size = std::max(std::fabs(x), std::fabs(y));

				if (size > strongest)
				{
					strongest = size;
					in.lx = x;
					in.ly = y;
				}
			}

			return in;
		}

		// Leaving a game: Touch Pad and Options (Select and Start on a PS3 pad) held together for two seconds. It is asked for while
		// the game runs, from the loop that serves it.
		class leave_chord
		{
		public:
			bool operator()()
			{
				namespace sb = ps5::input::sce_pad_button;
				constexpr uint32_t both = sb::touch_pad | sb::options;

				bool held = false;
				auto& service = ps5::input::pad_service::get();

				for (int slot = 0; slot < ps5::input::max_pads && !held; slot++)
				{
					const ps5::input::pad_sample sample = service.read(slot);
					held = sample.valid && sample.connected && (sample.data.buttons & both) == both;
				}

				const auto now = clock::now();

				if (!held)
				{
					m_holding = false;
					m_told = false;
					return false;
				}

				if (!m_holding)
				{
					m_holding = true;
					m_since = now;
				}

				const auto held_for = now - m_since;

				if (held_for >= 700ms && !m_told)
				{
					m_told = true;
					ps5::platform::notify("Keep holding Touch Pad + Options to leave the game");
				}

				return held_for >= 2s;
			}

		private:
			bool m_holding = false;
			bool m_told = false;
			clock::time_point m_since;
		};

		// ---- the scan, on a thread of its own ----

		// The library's background work: a job on a thread of its own (the new packages, the scan, the game updates), which hands
		// over a library each time it has one (deliver) without waiting for the person.
		class scanner
		{
		public:
			struct context
			{
				const std::atomic<bool>& cancel;
				std::function<void(std::vector<shelf::game_entry>)> deliver;
			};

			~scanner()
			{
				stop();
			}

			// PS5SX3 TB13: a job that still runs is told to stop and is NOT waited for here: the new job's thread waits for it before it begins.
			// (A package install stopped with the title's own writes took minutes to wind down, ~1 s for each file it closed, and "Scan for
			// games", a folder added or a deletion that ended waited for it on the main thread: the shelf froze, the tester's "crash".) Each
			// job has its own stop, and what a job that was replaced delivers is dropped.
			void start(std::function<void(context&)> job)
			{
				if (m_cancel)
				{
					*m_cancel = true;
				}

				auto cancel = std::make_shared<std::atomic<bool>>(false);
				m_cancel = cancel;
				u64 generation = 0;

				{
					std::lock_guard lock(m_mutex);
					generation = ++m_generation;
					m_have = false;
					m_busy = true;
					m_result.clear();
				}

				// (held as a shared_ptr<void>, whose deleter is the thread's: a capture of the thread's own type makes named_thread's constraints recurse)
				std::shared_ptr<void> previous(std::move(m_thread));

				m_thread = std::make_unique<named_thread<std::function<void()>>>("Launcher scan", [this, job = std::move(job), cancel, generation, previous]() mutable
				{
					if (previous)
					{
						const auto t0 = clock::now();
						previous.reset(); // (waits for the job before this one, told to stop)
						const double waited = std::chrono::duration<double>(clock::now() - t0).count();

						if (waited >= 1.0)
						{
							ps5::log::info("LAUNCHER", "scan: the job before this one took %.1f s to stop", waited);
						}
					}

					context ctx{*cancel, [this, generation](std::vector<shelf::game_entry> games)
					{
						std::lock_guard lock(m_mutex);

						if (generation == m_generation)
						{
							m_result = std::move(games);
							m_have = true;
						}
					}};

					if (!cancel->load())
					{
#ifdef RPCS3_PLATFORM_PS5
						// (AI-assisted) A full storage does not end the job: TB16.5 asked that for the look for games alone, and a package, an
						// update, a licence or the notes about them still ended this thread at the first write the PS5 refused ("Launcher scan:
						// Thread terminated ... errno=28"): the library never came, or the install panel stayed up and took every button. Each
						// write of a job says so itself when it came short (the firmware's too: ps5_firmware.cpp).
						const fs::cache_writes full_storage_is_not_fatal;
#endif
						job(ctx);
					}

					std::lock_guard lock(m_mutex);

					if (generation == m_generation)
					{
						m_busy = false;
					}
				});
			}

			// The job is still running.
			bool busy() const
			{
				std::lock_guard lock(m_mutex);
				return m_busy;
			}

			// True once when the job's thread ended on an error of RPCS3's (its reason is in the log): that job is over and never says so, and the
			// shelf would wait for it until the title is closed. (AI-assisted)
			bool failed()
			{
				std::lock_guard lock(m_mutex);

				if (!m_busy || !m_thread || *m_thread != thread_state::errored)
				{
					return false;
				}

				m_busy = false;
				return true;
			}

			// The newest library the job delivered, once (the job may still be working on the next).
			bool take(std::vector<shelf::game_entry>& out)
			{
				std::lock_guard lock(m_mutex);

				if (!m_have)
				{
					return false;
				}

				out = std::move(m_result);
				m_result.clear();
				m_have = false;
				return true;
			}

			// Stops the job and waits for it (what the scan read stays remembered; a package being installed stops between two files, or in
			// the middle of one when its folder was new: PS5SX3 TB13). Before a game starts, and when the launcher ends.
			void stop()
			{
				if (m_cancel)
				{
					*m_cancel = true;
				}

				m_thread.reset();

				std::lock_guard lock(m_mutex);
				++m_generation;
				m_busy = false;
				m_have = false;
				m_result.clear();
			}

		private:
			mutable std::mutex m_mutex;
			std::shared_ptr<std::atomic<bool>> m_cancel; // the newest job's stop
			u64 m_generation = 0;                        // the newest job's number (what an older one delivers is dropped)
			bool m_have = false;
			bool m_busy = false;
			std::vector<shelf::game_entry> m_result;
			std::unique_ptr<named_thread<std::function<void()>>> m_thread;
		};

		class rpcn_tester
		{
		public:
			~rpcn_tester()
			{
				m_thread.reset();
			}

			bool start(std::string host, std::string npid, shelf::lang language)
			{
				{
					std::lock_guard lock(m_mutex);
					if (m_busy) return false;
				}
				m_thread.reset();
				{
					std::lock_guard lock(m_mutex);
					m_busy = true;
					m_ready = false;
					m_success = false;
					m_result.clear();
				}

				m_thread = std::make_unique<named_thread<std::function<void()>>>("RPCN account test", [this, host = std::move(host), npid = std::move(npid), language]()
				{
					std::string result;
					bool success = false;
					ps5::log::stage("RPCN account test: connecting to %s as %s", host.c_str(), npid.c_str());

					const auto client = rpcn::rpcn_client::get_instance(0);
					if (const rpcn::rpcn_state state = client->wait_for_connection(); state != rpcn::rpcn_state::failure_no_failure)
					{
						result = shelf::formats(language).rpcn_connection_failed + rpcn::rpcn_state_to_string(state);
					}
					else if (const rpcn::rpcn_state state = client->wait_for_authentified(); state != rpcn::rpcn_state::failure_no_failure)
					{
						result = shelf::formats(language).rpcn_login_rejected + rpcn::rpcn_state_to_string(state);
					}
					else
					{
						success = true;
						result = shelf::format_text(shelf::formats(language).rpcn_valid, npid.c_str(), host.c_str());
					}

					ps5::log::stage("RPCN account test: %s", success ? "authenticated" : "failed");
					{
						std::lock_guard lock(m_mutex);
						m_result = std::move(result);
						m_success = success;
						m_ready = true;
						m_busy = false;
					}
				});
				return true;
			}

			bool take(std::string& result, bool& success)
			{
				std::lock_guard lock(m_mutex);
				if (!m_ready) return false;
				result = std::move(m_result);
				success = m_success;
				m_ready = false;
				return true;
			}

		private:
			std::mutex m_mutex;
			bool m_busy = false;
			bool m_ready = false;
			bool m_success = false;
			std::string m_result;
			std::unique_ptr<named_thread<std::function<void()>>> m_thread;
		};

		// PS5SX3 friends: the shelf's friends settings (shelf_ui.cpp's setting rows and the players blocked), as ps5_friends has them for the
		// launcher and the games.
		struct friend_options
		{
			bool presence = true;
			bool offline = false;
			bool notify = true;
			bool dnd = false; // (2026-11-22) Do not disturb while playing: no PS5 notification for a message in a game
			std::string blocked;
			bool operator==(const friend_options&) const = default;
		};

		friend_options read_friend_options(const shelf::user_state& state)
		{
			friend_options o;
			o.presence = state.setting("friends_presence", "on") != "off";
			o.offline = state.setting("friends_offline", "off") == "on";
			o.notify = state.setting("friends_notify", "on") != "off";
			o.dnd = state.setting("friends_dnd", "off") == "on";
			o.blocked = state.setting("friends_blocked", "");
			return o;
		}

		void apply_friend_options(const friend_options& o)
		{
			ps5::friends::set_options(o.presence, o.offline, o.notify && !o.dnd, o.blocked); // (ps5_friends' notify is the in-game one)
		}

		// PS5SX3 friends step 2: every trophy set of the library's games once (a set two games share, a disc's and its update's, counts once).
		std::vector<shelf::trophy_set> all_trophy_sets(const std::map<std::string, std::vector<shelf::trophy_set>>& by_game)
		{
			std::vector<shelf::trophy_set> out;
			std::set<std::string> seen;

			for (const auto& [key, sets] : by_game)
			{
				for (const shelf::trophy_set& s : sets)
				{
					if (seen.insert(s.id).second)
					{
						out.push_back(s);
					}
				}
			}

			return out;
		}

		// PS5SX3 TB19.7: the account page's friends (shelf_rpcn.h): RPCS3's own RPCN client, signed in with the saved account (config/rpcn.yml), on a
		// thread of its own: the lists of friends and of the requests received and sent, and a friend request sent (Add friend), accepted, rejected or
		// taken back, a friend removed, as RPCS3's friends dialog does them (rpcs3qt/rpcn_settings_dialog.cpp: add_friend, remove_friend). The jobs
		// run one at a time, in order; the client's own news (a request that comes in, a friend who comes online, the server's word of a removal)
		// reads the lists again. A request sent is listed from here on (the server tells only the one it is for), an entry removed is left out until
		// the server's word comes. The interface gets a copy of what there is to show (take). close() lets the client go after the job on its way,
		// without waiting (a game starts); stop() waits for that (the account is saved: the next sign-in is with it, and the account test must not
		// find this client signed in with the old one, rpcn_client being one instance while anything holds it). The log has each step, never a
		// password or a token, nor the other players' RPCN IDs (the logs go to the testers' channel; only the account's own ID is hidden there).
		//
		// PS5SX3 friends (AI-assisted; shelf_friends.h, ps5/platform/ps5_friends.h): and the XMB's Friends column. While the XMB shows, the list stays
		// signed in (set_stay: unless Appear offline is on; the account page's closing then lets go of it, page_closed), with each friend's presence
		// (what they play), and says "In the XMB" itself when the friends may see what is played. It carries PS5SX3's messages: one sent is kept in
		// the conversation's file as delivered (the friend was online) or not delivered (RPCN hands it to nobody then); one that comes is kept by
		// ps5_friends (RPCN's reader thread) and told here (on_chat). It measures how long RPCN takes to answer (Online Status), rejects the requests
		// of the players blocked at once, and has notices for the XMB's cards (take_notices): a friend came online, started a game, wrote, asks.
		// The log never has a message's text either.
		class rpcn_friends
		{
		public:
			struct notice
			{
				enum class kind { online, playing, message, request, invite };
				kind type = kind::online;
				std::string name;
				std::string detail; // the game, the message
			};

			~rpcn_friends()
			{
				stop();
			}

			// Sign in when it is not (again after a failure), and read the lists: the friends panel or the Friends column opened, Triangle on it,
			// the XMB's own sign-in a few seconds into its session.
			void open(shelf::lang language)
			{
				push(job::kind::open, {}, {}, language);
			}

			// A friend request to `name`, or the acceptance of the one `name` sent.
			void add(const std::string& name, shelf::lang language)
			{
				push(job::kind::add, name, {}, language);
			}

			// The friend `name` removed, the request `name` sent rejected, or the one sent to `name` taken back.
			void remove(const std::string& name, shelf::lang language)
			{
				push(job::kind::remove, name, {}, language);
			}

			// PS5SX3 friends: a message to the friend `name`, the conversation with `name` seen, a new look at RPCN's answer time, and the presence
			// said again after a setting changed (or the connection let go: Appear offline).
			void send(const std::string& name, const std::string& text, shelf::lang language)
			{
				push(job::kind::send, name, text, language);
			}

			void read(const std::string& name)
			{
				push(job::kind::read, name, {}, shelf::lang::en);
			}

			void status(shelf::lang language)
			{
				push(job::kind::status, {}, {}, language);
			}

			void presence_changed(shelf::lang language)
			{
				push(job::kind::presence, {}, {}, language);
			}

			// PS5SX3 friends step 2 (PS5SX3's server, ps5/platform/ps5_social.h): your About me, a built-in picture (-1: none), a picture file
			// (a game's icon, avatar.png), a switch ("share_trophies", "share_playing", "discord"), everything kept of you deleted, and a
			// friend's trophies asked for (their profile page opened).
			void social_about(const std::string& text, shelf::lang language)
			{
				push(job::kind::social_about, {}, text, language);
			}

			void social_builtin(int number, shelf::lang language)
			{
				push(job::kind::social_builtin, {}, {}, language, number);
			}

			void social_picture(const std::string& path, shelf::lang language)
			{
				push(job::kind::social_picture, path, {}, language);
			}

			void social_switch(const std::string& which, bool on, shelf::lang language)
			{
				push(job::kind::social_switch, which, {}, language, on ? 1 : 0);
			}

			void social_delete(shelf::lang language)
			{
				push(job::kind::social_delete, {}, {}, language);
			}

			void social_rejoin(shelf::lang language)
			{
				push(job::kind::social_rejoin, {}, {}, language);
			}

			void social_friend(const std::string& name, shelf::lang language)
			{
				push(job::kind::social_friend, name, {}, language);
			}

			// (2026-11-22, the owner: "Friends' game settings") the game `title_id`'s: asked for (its page opened), and yours shared (`body`,
			// ps5::social::settings_body) or not any more (""), then asked for again.
			void social_shares(const std::string& title_id)
			{
				push(job::kind::social_shares, title_id, {}, shelf::lang::en);
			}

			void social_share(const std::string& title_id, const std::string& body)
			{
				push(job::kind::social_share, title_id, body, shelf::lang::en);
			}

			// The console's trophies (the launcher reads them for the shelf): their summary goes to the server when it changed and is shared.
			// (2026-11-22) Play time for the profile (the launcher sums it every 10 s): sent with the trophies when it changed.
			void set_stats(ps5::social::play_stats stats)
			{
				std::lock_guard lock(m_mutex);

				if (!(stats == m_stats))
				{
					m_stats = std::move(stats);
					m_stats_new = true;
				}
			}

			void set_trophies(std::vector<shelf::trophy_set> sets)
			{
				{
					std::lock_guard lock(m_mutex);
					m_trophy_sets = std::move(sets);
					m_trophies_new = true;
				}

				m_wake.notify_all();
			}

			// The XMB stays signed in (Appear offline off).
			void set_stay(bool stay)
			{
				m_stay = stay;
			}

			// The account page closed: its connection is let go unless the XMB stays signed in.
			void page_closed()
			{
				if (!m_stay)
				{
					close();
				}
			}

			void close()
			{
				if (m_thread)
				{
					push(job::kind::close, {}, {}, shelf::lang::en);
				}
			}

			// Told to end, without waiting: ended() says when stop() has nothing left to wait for. (AI-assisted)
			void end()
			{
				{
					std::lock_guard lock(m_mutex);
					m_quit = true;
				}

				m_wake.notify_all();
			}

			bool ended() const
			{
				return !m_thread || *m_thread > thread_state::aborting;
			}

			void stop()
			{
				end();
				m_thread.reset(); // (a request on its way is waited for)

				std::lock_guard lock(m_mutex);
				m_quit = false;
				m_jobs.clear();
				m_news.clear();
				m_chat_in.clear();
				m_notices.clear();
				m_pending = 0;

				if (m_view.state != shelf::rpcn_friends_view::phase::closed || m_view.busy)
				{
					m_view = {};
					m_changed = true;
				}
			}

			bool take(shelf::rpcn_friends_view& out)
			{
				std::lock_guard lock(m_mutex);

				if (!m_changed)
				{
					return false;
				}

				out = m_view;
				m_changed = false;
				return true;
			}

			bool take_notices(std::vector<notice>& out)
			{
				std::lock_guard lock(m_mutex);
				out = std::move(m_notices);
				m_notices.clear();
				return !out.empty();
			}

		private:
			struct job
			{
				enum class kind { open, add, remove, close, send, read, status, presence, social_about, social_builtin, social_picture, social_switch,
					social_delete, social_rejoin, social_friend, social_shares, social_share };
				kind type = kind::open;
				std::string name;
				std::string text;
				shelf::lang language = shelf::lang::en;
				int number = -1;
			};

			struct news
			{
				rpcn::NotificationType type{};
				std::string name;
				bool online = false;
			};

			void push(job::kind type, std::string name, std::string text, shelf::lang language, int number = -1)
			{
				{
					std::lock_guard lock(m_mutex);
					m_jobs.push_back({type, std::move(name), std::move(text), language, number});

					if (type == job::kind::add || type == job::kind::remove)
					{
						m_pending++;
						m_view.busy = true;
						m_changed = true;
					}
				}

				if (!m_thread)
				{
					m_thread = std::make_unique<named_thread<std::function<void()>>>("RPCN friends", [this]() { run(); });
				}

				m_wake.notify_all();
			}

			// The client's news, on its own thread (with its friends lock held: nothing here calls back into it).
			static void on_news(void* param, rpcn::NotificationType type, const std::string& name, bool online)
			{
				rpcn_friends* self = static_cast<rpcn_friends*>(param);
				{
					std::lock_guard lock(self->m_mutex);
					self->m_news.push_back({type, name, online});
				}
				self->m_wake.notify_all();
			}

			// PS5SX3 friends step 2: what a game plays, for PS5SX3's server (a game's presence thread calls it every few minutes: ps5_friends.h),
			// with the session the XMB kept (no RPCN sign-in of its own: without a saved session nothing is said).
			static void report_playing(const std::string& title_id, const std::string& title)
			{
				static std::mutex mutex;
				static ps5::social::client c;
				std::lock_guard lock(mutex);
				std::string error;

				if (c.sign_in(nullptr, g_cfg_rpcn.npid.to_string(), error))
				{
					c.call("PUT", "/v1/playing", ps5::social::playing_body(title_id, title, ps5::social::anon_counted() ? ps5::social::anon_id() : std::string()));
				}
			}

			// PS5SX3 friends: a friend's message that came (ps5_friends kept it already), on RPCN's reader thread with ps5_friends' lock held.
			static void on_chat(void* param, const std::string& from, const shelf::chat_message& message)
			{
				rpcn_friends* self = static_cast<rpcn_friends*>(param);
				{
					std::lock_guard lock(self->m_mutex);
					self->m_chat_in.emplace_back(from, message);
				}
				self->m_wake.notify_all();
			}

			// (2026-11-22) a friend's game invite (ps5_friends kept it), on RPCN's reader thread with ps5_friends' invite lock held.
			static void on_invite(void* param, const shelf::game_invite& invite)
			{
				rpcn_friends* self = static_cast<rpcn_friends*>(param);
				{
					std::lock_guard lock(self->m_mutex);
					self->m_invites_in.push_back(invite);
				}
				self->m_wake.notify_all();
			}

		public:
			// (2026-11-22) the Game Invites list changed here (one taken off, one used): the page's list again.
			void invites_changed()
			{
				{
					std::lock_guard lock(m_mutex);
					m_invites_dirty = true;
				}
				m_wake.notify_all();
			}

		private:

			void run()
			{
				using phase = shelf::rpcn_friends_view::phase;
				std::shared_ptr<rpcn::rpcn_client> client;
				std::set<std::string> sent_here;    // requests sent from the page, not answered yet
				std::set<std::string> removed_here; // entries removed from the page, until the server's word of it
				rpcn::friend_data data;             // the client's lists as last read
				shelf::rpcn_friends_view view;      // what the interface is given (publish)
				std::string account;                // the account signed in as (the conversations' folder)
				const SceNpCommunicationId comid = np::string_to_communication_id(shelf::k_friends_comid).value_or(SceNpCommunicationId{});

				const auto publish = [&](bool job_done)
				{
					std::lock_guard lock(m_mutex);

					if (job_done && m_pending > 0)
					{
						m_pending--;
					}

					m_view = view;
					m_view.busy = m_pending > 0;
					m_changed = true;
				};

				const auto notice_of = [&](notice::kind type, const std::string& name, const std::string& detail)
				{
					if (ps5::friends::notify_on())
					{
						std::lock_guard lock(m_mutex);
						m_notices.push_back({type, name, detail});
					}
				};

				const auto let_go = [&]()
				{
					if (client)
					{
						ps5::friends::set_chat_listener(nullptr, nullptr);
						ps5::friends::set_invite_listener(nullptr, nullptr);
						client->remove_friend_cb(&rpcn_friends::on_news, this);
						client.reset();
						ps5::log::stage("RPCN friends: the connection is let go");
					}

					sent_here.clear();
					removed_here.clear();
					data = {};
					std::lock_guard lock(m_mutex);
					m_chat_in.clear();
					m_invites_in.clear();
				};

				// The lists as the client has them, with what the page did that the server has not said yet; each friend's presence.
				const auto read_lists = [&]()
				{
					client->get_friends(data);
					view.received.clear();
					view.friends.clear();
					view.sent.clear();

					for (const std::string& name : data.requests_received)
					{
						if (!removed_here.contains(name) && !ps5::friends::is_blocked(name))
						{
							view.received.push_back(name);
						}
					}

					for (const auto& [name, online] : data.friends)
					{
						sent_here.erase(name);

						if (!removed_here.contains(name))
						{
							view.friends.push_back({name, online.online, online.online ? online.pr_title : std::string(), online.online ? online.pr_status : std::string()});
						}
					}

					shelf::rpcn_sort_friends(view.friends);
					std::set<std::string> sent = data.requests_sent;
					sent.insert(sent_here.begin(), sent_here.end());

					for (const std::string& name : sent)
					{
						if (!removed_here.contains(name) && !data.friends.contains(name) && !data.requests_received.contains(name))
						{
							view.sent.push_back(name);
						}
					}

					view.met = ps5::friends::met_players(account); // (2026-11-22) Players Met

					// PS5SX3 friends: the friends' conversations (a friend no more keeps a file nobody shows)
					for (auto it = view.chats.begin(); it != view.chats.end();)
					{
						it = data.friends.contains(it->first) ? std::next(it) : view.chats.erase(it);
					}
				};

				// PS5SX3 friends: "In the XMB" when the friends may see what is played, else nothing (a presence said before is taken back).
				const auto say_presence = [&](bool take_back)
				{
					if (!client || !client->is_authentified() || comid.data[0] == 0)
					{
						return;
					}

					if (ps5::friends::presence_shown())
					{
						client->send_presence(comid, std::string(shelf::k_presence_xmb_title), std::string(shelf::k_presence_xmb_status), "", {});
						ps5::log::stage("RPCN friends: presence \"In the XMB\" said");
					}
					else if (take_back)
					{
						client->send_presence(comid, "", "", "", {});
						ps5::log::stage("RPCN friends: presence taken back");
					}
				};

				// PS5SX3 friends: how long RPCN takes to answer (its network time asked for).
				const auto measure = [&]()
				{
					if (!client || !client->is_authentified())
					{
						return;
					}

					const auto t0 = std::chrono::steady_clock::now();
					const u64 network_time = client->get_network_time(0x5F5F0001u);
					const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
					view.ping_ms = network_time ? static_cast<int>(std::min<long long>(ms, 99999)) : -1;
					ps5::log::stage("RPCN friends: RPCN answered in %d ms", view.ping_ms);
				};

				// ---- PS5SX3 friends step 2: PS5SX3's server (ps5/platform/ps5_social.h) ----
				ps5::social::client social;
				std::vector<std::string> social_friends_sent; // the friends list as the server last had it
				std::string trophies_sent;                    // the trophies' summary as the server last had it
				ps5::social::play_stats my_stats;             // (2026-11-22) play time (set_stats), and its body as the server last had it
				std::string stats_sent;
				std::vector<shelf::trophy_set> my_sets;       // the console's trophies (set_trophies)
				int polls = 0;

				// A picture of the server's kept as a file here (a friend's, or yours): its path, or "" when it could not be had.
				const auto fetch_picture = [&](const std::string& npid, int rev) -> std::string
				{
					const std::string path = ps5::social::avatar_path(npid, rev);

					if (path.empty() || fs::is_file(path))
					{
						return path;
					}

					const ps5::social::answer a = social.call("GET", "/v1/avatar/" + npid);

					if (!a.ok() || a.body.size() < 32 || a.body.size() > 65536)
					{
						return {};
					}

					const std::string dir = fs::get_parent_dir(path) + "/";
					fs::create_path(dir);

					// (the player's older pictures go)
					std::vector<std::string> older;

					for (const auto& e : fs::dir(dir))
					{
						if (e.name.starts_with(npid + "-"))
						{
							older.push_back(dir + e.name);
						}
					}

					for (const std::string& f : older)
					{
						fs::remove_file(f);
					}

					return fs::write_file(path, fs::rewrite, a.body) ? path : std::string();
				};

				// Your profile as the server answered it (GET or PUT /v1/me), your picture kept here, and the playing reports while you share them.
				const auto apply_me = [&](const ps5::social::answer& a) -> bool
				{
					int rev = -1;

					if (!a.ok() || !ps5::social::parse_me(a.body, view.social, rev))
					{
						view.social.message = a.error.empty() ? "PS5SX3's server did not answer" : a.error;
						return false;
					}

					view.social.message.clear();

					// (2026-11-22: a picture that could not be had now keeps the one shown; the choice kept for the next sign-in)
					if (std::string got = rev >= 0 ? fetch_picture(account, rev) : std::string(); !got.empty() || rev < 0)
					{
						view.social.me.picture = std::move(got);
					}

					ps5::social::save_my_picture(account, view.social.me.builtin, rev);
					ps5::friends::set_playing_reporter(view.social.share_playing || view.social.discord ? &rpcn_friends::report_playing : nullptr);
					return true;
				};

				// Signed in to the server (after RPCN), the friends list sent when it changed, the friends' profiles and pictures (the first time
				// and every fifth look), the messages that waited for you (kept here, then taken off the server), your trophies' summary when it
				// changed and you share it. `full`: your own profile read again too.
				const auto social_poll = [&](bool full)
				{
					if (!client || !client->is_authentified() || view.state != phase::ready || ps5::friends::appear_offline())
					{
						return;
					}

					// (2026-11-22) Players Met as the games left it (a room's players come in while a game runs: np_cache.cpp, np_gui_cache.cpp)
					if (std::vector<shelf::met_player> met = ps5::friends::met_players(account); met != view.met)
					{
						view.met = std::move(met);
						publish(false);
					}

					// (2026-11-22) Game Invites: the old ones go after an hour
					if (std::vector<shelf::game_invite> inv = ps5::friends::invites(std::time(nullptr)); inv != view.invites)
					{
						view.invites = std::move(inv);
						publish(false);
					}

					// (Delete my profile, this run or an earlier one: the console stays off the server until "Use PS5SX3's server again")
					if (view.social.left || ps5::social::has_left(account))
					{
						if (!view.social.left)
						{
							view.social = {};
							view.social.left = true;
							publish(false);
						}

						return;
					}

					if (!social.signed_in() || full)
					{
						std::string error;

						if (!social.signed_in())
						{
							view.social.state = shelf::social_view::phase::signing_in;
							publish(false);
						}

						if (!social.sign_in(client.get(), account, error))
						{
							view.social.state = shelf::social_view::phase::failed;
							view.social.message = error;
							ps5::log::warning("LAUNCHER", "RPCN friends: PS5SX3's server: %s", error.c_str());
							publish(false);
							return;
						}

						full = true;
					}

					view.social.state = shelf::social_view::phase::ready;
					std::vector<std::string> names;

					for (const shelf::rpcn_friend& f : view.friends)
					{
						names.push_back(f.name);
					}

					std::sort(names.begin(), names.end());

					if (names != social_friends_sent && social.call("PUT", "/v1/friends", ps5::social::friends_body(names)).ok())
					{
						social_friends_sent = names;
					}

					if (full)
					{
						// (2026-11-22, the owner: "count everyone anonymously") the profile's old "Count me in" switch follows Settings > Network
						// Settings > Count my games anonymously, so off is off for the counts on both ways
						if (apply_me(social.call("GET", "/v1/me")) && view.social.share_playing != ps5::social::anon_counted())
						{
							apply_me(social.call("PUT", "/v1/me", std::string("{\"share_playing\":") + (ps5::social::anon_counted() ? "true" : "false") + "}"));
						}

						social.call("DELETE", "/v1/playing"); // (in the XMB: not playing)
					}

					// (2026-11-22) which friends have which games (their shared trophies): a game's line in the XMB ("Ellie has played this")
					if (full || polls % 5 == 0)
					{
						if (const ps5::social::answer g = social.call("GET", "/v1/friends/games"); g.ok())
						{
							view.friends_games = ps5::social::parse_friends_games(g.body);
						}

						if (const ps5::social::answer fd = social.call("GET", "/v1/friends/feed"); fd.ok())
						{
							view.feed = ps5::social::parse_feed(fd.body); // (2026-11-22) What's New
						}
					}

					if (full || polls % 5 == 0)
					{
						for (size_t i = 0; i < names.size(); i += 100)
						{
							std::string list;

							for (size_t k = i; k < std::min(names.size(), i + 100); k++)
							{
								list += (list.empty() ? "" : ",") + names[k];
							}

							const ps5::social::answer a = social.call("GET", "/v1/profiles?npids=" + list);

							if (!a.ok())
							{
								break;
							}

							for (ps5::social::profile& p : ps5::social::parse_profiles(a.body))
							{
								if (p.npid == account)
								{
									continue;
								}

								shelf::friend_profile& fp = view.profiles[p.npid];
								std::vector<shelf::trophy_game> kept = std::move(fp.trophies);
								fp = p.p;
								fp.trophies = fp.shares_trophies ? std::move(kept) : std::vector<shelf::trophy_game>{};
								fp.picture = p.picture_rev >= 0 ? fetch_picture(p.npid, p.picture_rev) : std::string();
							}
						}
					}

					if (const ps5::social::answer m = social.call("GET", "/v1/mail"); m.ok())
					{
						std::vector<int64_t> ids;
						size_t copies = 0;
						// (per friend: the conversation as kept, and which of its received messages already stood for a server copy)
						std::map<std::string, std::pair<std::vector<shelf::chat_message>, std::vector<bool>>> kept;

						for (const ps5::social::mail& x : ps5::social::parse_mail(m.body))
						{
							ids.push_back(x.id);

							if (!data.friends.contains(x.from) || ps5::friends::is_blocked(x.from))
							{
								continue;
							}

							// (every message goes to the server too: the copy of one that came over RPCN is not shown again)
							auto k = kept.find(x.from);

							if (k == kept.end())
							{
								k = kept.emplace(x.from, std::make_pair(ps5::friends::load_chat(account, x.from), std::vector<bool>{})).first;
							}

							if (ps5::social::take_copy(k->second.first, k->second.second, x.text, x.sent))
							{
								copies++;
								continue;
							}

							const shelf::chat_message cm{x.sent, shelf::chat_message::state::unread, x.text};
							ps5::friends::append_chat(account, x.from, cm);
							shelf::chat_append(view.chats[x.from], cm);
							notice_of(notice::kind::message, x.from, x.text);
						}

						// (2026-11-22) receipts: a message of mine that waited on the server and their console took shows "Delivered" now
						std::vector<int64_t> receipts;
						size_t delivered = 0;

						for (const ps5::social::receipt& r : ps5::social::parse_receipts(m.body))
						{
							receipts.push_back(r.id);
							std::vector<shelf::chat_message> chat = ps5::friends::load_chat(account, r.to);

							if (ps5::social::mark_delivered(chat, r.id) && ps5::friends::save_chat(account, r.to, chat))
							{
								view.chats[r.to] = std::move(chat);
								delivered++;
							}
						}

						if (!ids.empty() || !receipts.empty())
						{
							social.call("POST", "/v1/mail/ack", ps5::social::ack_body(ids, receipts));
						}

						if (!ids.empty())
						{
							ps5::log::stage("RPCN friends: %zu message(s) from PS5SX3's server taken (%zu of them had come over RPCN already)", ids.size(),
								copies);
						}

						if (delivered)
						{
							ps5::log::stage("RPCN friends: %zu message(s) that waited on PS5SX3's server delivered", delivered);
						}
					}

					{
						std::lock_guard lock(m_mutex);

						if (m_trophies_new)
						{
							my_sets = m_trophy_sets;
							m_trophies_new = false;
						}
					}

					if (view.social.me.shares_trophies && !my_sets.empty())
					{
						const std::string body = ps5::social::trophies_body(shelf::trophy_summary(my_sets));

						if (body != trophies_sent && social.call("PUT", "/v1/trophies", body).ok())
						{
							trophies_sent = body;
						}
					}

					// (2026-11-22) play time: your own as summed here (the page shows it), and to the server with the trophies when it changed
					{
						std::lock_guard lock(m_mutex);

						if (m_stats_new)
						{
							my_stats = m_stats;
							m_stats_new = false;
						}
					}

					view.social.me.play_seconds = my_stats.total;
					view.social.me.most_played = my_stats.games;

					if (view.social.me.shares_trophies && my_stats.total > 0)
					{
						const std::string body = ps5::social::stats_body(my_stats);

						if (body != stats_sent && social.call("PUT", "/v1/stats", body).ok())
						{
							stats_sent = body;
						}
					}

					polls++;
					publish(false);
				};

				// Signed in with the saved account, or the view says why not. A client that lost its connection is let go and made again.
				const auto sign_in = [&](shelf::lang language) -> bool
				{
					if (client && client->is_connected() && client->is_authentified())
					{
						return true;
					}

					let_go();
					const shelf::lang_formats& f = shelf::formats(language);
					const std::string npid = g_cfg_rpcn.npid.to_string(); // (not get_npid(): it would make one up and write rpcn.yml)
					view = {};
					view.account = npid;
					account = npid;
					// (2026-11-22, the owner: "my profile picture gets reverted to default sometimes") your picture at once, as the server last
					// said it, not the letter until it answers again
					ps5::social::load_my_picture(npid, view.social.me.builtin, view.social.me.picture);

					if (npid.empty() || g_cfg_rpcn.get_password().empty())
					{
						// Without them RPCS3's client would sign in as a made-up username.
						ps5::log::stage("RPCN friends: no account saved (a username and a password are needed): not signed in");
						view.state = phase::not_set_up;
						return false;
					}

					view.state = phase::signing_in;
					publish(false);
					ps5::log::stage("RPCN friends: signing in to %s as %s", g_cfg_rpcn.get_host().c_str(), npid.c_str());

					client = rpcn::rpcn_client::get_instance(0);
					client->register_friend_cb(&rpcn_friends::on_news, this);
					std::string why;
					std::string why_english;

					if (const rpcn::rpcn_state state = client->wait_for_connection(); state != rpcn::rpcn_state::failure_no_failure)
					{
						why_english = "connection failed: " + rpcn::rpcn_state_to_string(state);
						why = f.rpcn_connection_failed + rpcn::rpcn_state_to_string(state);
					}
					else if (const rpcn::rpcn_state state = client->wait_for_authentified(); state != rpcn::rpcn_state::failure_no_failure)
					{
						why_english = "login rejected: " + rpcn::rpcn_state_to_string(state);
						why = f.rpcn_login_rejected + rpcn::rpcn_state_to_string(state);
					}

					if (!why.empty())
					{
						ps5::log::warning("LAUNCHER", "RPCN friends: %s", why_english.c_str());
						let_go();
						view.state = phase::failed;
						view.message = why;
						return false;
					}

					view.state = phase::ready;

					// PS5SX3 friends: the messages that come are told here; the conversations kept, the presence, the answer time.
					ps5::friends::set_chat_listener(&rpcn_friends::on_chat, this);
					ps5::friends::set_invite_listener(&rpcn_friends::on_invite, this);
					view.invites = ps5::friends::invites(std::time(nullptr)); // (2026-11-22: the ones that came while a game ran)
					client->get_friends(data);

					for (const auto& [name, online] : data.friends)
					{
						if (std::vector<shelf::chat_message> chat = ps5::friends::load_chat(account, name); !chat.empty())
						{
							view.chats[name] = std::move(chat);
						}
					}

					// The requests of the players blocked, rejected now.
					for (const std::string& name : data.requests_received)
					{
						if (ps5::friends::is_blocked(name) && client->remove_friend(name))
						{
							ps5::log::stage("RPCN friends: a request from a player blocked was rejected");
						}
					}

					say_presence(false);
					measure();
					return true;
				};

				// PS5SX3 friends step 2: a look at PS5SX3's server every minute, whatever else comes (waiting messages, receipts, profiles; new
				// trophies go with it). 2026-11-22: it was "a minute with nothing else to do": a friend's presence or messages kept putting it
				// off, and a receipt waited on the server unseen; and new trophies woke this thread again at once while the look could not be
				// made (Appear offline, no account), a loop without a pause.
				auto next_poll = std::chrono::steady_clock::now() + std::chrono::seconds(60);

				while (true)
				{
					job j;
					bool have_job = false;
					bool poll_due = false;
					std::vector<news> got;
					std::vector<std::pair<std::string, shelf::chat_message>> chats_in;
					std::vector<shelf::game_invite> invites_in; // (2026-11-22)
					bool invites_dirty = false;
					{
						std::unique_lock lock(m_mutex);
						m_wake.wait_until(lock, next_poll, [&]()
						{
							return m_quit || !m_jobs.empty() || !m_news.empty() || !m_chat_in.empty() || !m_invites_in.empty() || m_invites_dirty;
						});

						if (m_quit)
						{
							break;
						}

						got = std::move(m_news);
						m_news.clear();
						chats_in = std::move(m_chat_in);
						m_chat_in.clear();
						invites_in = std::move(m_invites_in);
						m_invites_in.clear();
						invites_dirty = std::exchange(m_invites_dirty, false);

						if (got.empty() && chats_in.empty() && !m_jobs.empty())
						{
							j = std::move(m_jobs.front());
							m_jobs.pop_front();
							have_job = true;
						}

						poll_due = std::chrono::steady_clock::now() >= next_poll;
					}

					if (poll_due)
					{
						next_poll = std::chrono::steady_clock::now() + std::chrono::seconds(60);
						social_poll(false);

						if (!have_job && got.empty() && chats_in.empty() && invites_in.empty() && !invites_dirty)
						{
							continue;
						}
					}

					if (!invites_in.empty() || invites_dirty)
					{
						// (2026-11-22) Game Invites: the list as ps5_friends keeps it, and a card for each one that came.
						view.invites = ps5::friends::invites(std::time(nullptr));

						for (const shelf::game_invite& inv : invites_in)
						{
							notice_of(notice::kind::invite, inv.name, inv.game);
						}

						if (client && view.state == phase::ready)
						{
							publish(false);
						}

						if (!have_job && got.empty() && chats_in.empty())
						{
							continue;
						}
					}

					if (!chats_in.empty())
					{
						// PS5SX3 friends: a friend's message (kept by ps5_friends already): the conversation and a card.
						for (auto& [from, message] : chats_in)
						{
							shelf::chat_append(view.chats[from], message);
							notice_of(notice::kind::message, from, message.text);
						}

						if (client && view.state == phase::ready)
						{
							publish(false);
						}

						if (got.empty())
						{
							continue;
						}
					}

					if (!got.empty())
					{
						// The server's word on an entry ends what the page kept of it.
						std::map<std::string, std::pair<bool, std::string>> before; // (PS5SX3 friends: online, game, for the cards)

						for (const shelf::rpcn_friend& fr : view.friends)
						{
							before[fr.name] = {fr.online, fr.game};
						}

						for (const news& n : got)
						{
							removed_here.erase(n.name);

							if (n.type == rpcn::NotificationType::FriendLost)
							{
								sent_here.erase(n.name);
							}

							// PS5SX3 friends: a request from a player blocked is rejected at once.
							if (n.type == rpcn::NotificationType::FriendQuery && client && ps5::friends::is_blocked(n.name) && client->remove_friend(n.name))
							{
								ps5::log::stage("RPCN friends: a request from a player blocked was rejected");
							}
						}

						if (client && view.state == phase::ready)
						{
							read_lists();
							publish(false);

							// PS5SX3 friends: the cards (a friend came online, started a game; a request came).
							for (const news& n : got)
							{
								const auto now_it = std::find_if(view.friends.begin(), view.friends.end(), [&](const shelf::rpcn_friend& fr) { return fr.name == n.name; });
								const auto was = before.find(n.name);

								if (n.type == rpcn::NotificationType::FriendStatus && n.online && now_it != view.friends.end() && (was == before.end() || !was->second.first))
								{
									notice_of(notice::kind::online, n.name, {});
								}
								else if (n.type == rpcn::NotificationType::FriendPresenceChanged && now_it != view.friends.end() &&
									shelf::activity_of(now_it->online, now_it->game, now_it->status) == shelf::friend_activity::playing &&
									(was == before.end() || was->second.second != now_it->game))
								{
									notice_of(notice::kind::playing, n.name, now_it->game);
								}
								else if (n.type == rpcn::NotificationType::FriendQuery && std::find(view.received.begin(), view.received.end(), n.name) != view.received.end())
								{
									notice_of(notice::kind::request, n.name, {});
								}
							}
						}

						continue;
					}

					if (!have_job)
					{
						continue;
					}

					const shelf::lang_formats& f = shelf::formats(j.language);

					switch (j.type)
					{
					case job::kind::open:
					{
						if (sign_in(j.language))
						{
							read_lists();
							view.message.clear();
							ps5::log::stage("RPCN friends: list read: %zu friend(s), %zu request(s) received, %zu sent", view.friends.size(),
								view.received.size(), view.sent.size());
							publish(false);
							social_poll(!social.signed_in()); // PS5SX3 friends step 2
						}

						publish(false);
						break;
					}
					case job::kind::social_about:
					case job::kind::social_builtin:
					case job::kind::social_picture:
					case job::kind::social_switch:
					{
						// PS5SX3 friends step 2: your profile changed on PS5SX3's server (signed in first when it is not).
						if (!sign_in(j.language))
						{
							publish(false);
							break;
						}

						social_poll(false);

						if (view.social.state != shelf::social_view::phase::ready)
						{
							publish(false);
							break;
						}

						ps5::social::me_change c;

						if (j.type == job::kind::social_about)
						{
							c.about = shelf::chat_clean(j.text);
						}
						else if (j.type == job::kind::social_builtin)
						{
							c.builtin = j.number;
						}
						else if (j.type == job::kind::social_switch)
						{
							(j.name == "share_trophies" ? c.share_trophies : j.name == "share_playing" ? c.share_playing : c.discord) = j.number == 1;
						}

						if (j.type == job::kind::social_picture)
						{
							std::string error;
							const std::vector<uint8_t> png = ps5::social::avatar_from_file(j.name, error);
							const ps5::social::answer a = png.empty() ? ps5::social::answer{} :
								social.call("PUT", "/v1/me/avatar", std::string(png.begin(), png.end()), "image/png");
							int rev = -1;
							shelf::social_view tmp = view.social;

							if (!png.empty() && a.ok() && ps5::social::parse_me(a.body, tmp, rev) && rev >= 0)
							{
								// (the picture just sent is the one kept here)
								fs::create_path(fs::get_parent_dir(ps5::social::avatar_path(account, rev)) + "/");
								fs::write_file(ps5::social::avatar_path(account, rev), fs::rewrite, std::string(png.begin(), png.end()));
							}

							if (png.empty())
							{
								view.social.message = error;
							}
							else
							{
								apply_me(a);
							}
						}
						else
						{
							apply_me(social.call("PUT", "/v1/me", ps5::social::me_body(c)));

							if (j.type == job::kind::social_switch && j.name == "share_trophies" && j.number == 1)
							{
								trophies_sent.clear(); // (sent again now that they are shared)
								social_poll(false);
							}
						}

						ps5::log::stage("RPCN friends: your profile on PS5SX3's server changed (%s)", view.social.message.empty() ? "done" : "refused");
						publish(false);
						break;
					}
					case job::kind::social_delete:
					{
						// PS5SX3 friends step 2: everything PS5SX3's server keeps of you (profile, picture, friends list, messages, trophies) deleted.
						if (social.signed_in() && social.call("DELETE", "/v1/me").ok())
						{
							social.forget();
							social_friends_sent.clear();
							trophies_sent.clear();
							ps5::social::set_left(account, true);
							ps5::social::save_my_picture(account, -1, -1); // (no picture shown for a profile deleted)
							view.social = {};
							view.social.message = "deleted";
							view.social.left = true;
							view.profiles.clear(); // (the friends' profiles came from the server too)
							ps5::friends::set_playing_reporter(nullptr);
							ps5::log::stage("RPCN friends: everything PS5SX3's server kept of the account deleted (off the server until it is chosen again)");
						}

						publish(false);
						break;
					}
					case job::kind::social_rejoin:
					{
						// PS5SX3 friends step 2: after a delete, the server used again: a new sign-in, a new (empty) profile, the lists sent again.
						ps5::social::set_left(account, false);
						view.social = {};
						ps5::log::stage("RPCN friends: PS5SX3's server used again");
						social_poll(true);
						publish(false);
						break;
					}
					case job::kind::social_friend:
					{
						// PS5SX3 friends step 2: a friend's trophies (their profile page opened), when they share them.
						if (social.signed_in() && data.friends.contains(j.name))
						{
							const ps5::social::answer a = social.call("GET", "/v1/trophies/" + j.name);
							view.profiles[j.name].trophies = a.ok() ? ps5::social::parse_trophies(a.body) : std::vector<shelf::trophy_game>{};
							publish(false);
						}

						break;
					}
					case job::kind::social_shares:
					case job::kind::social_share:
					{
						// (2026-11-22) Friends' game settings: yours shared (or not any more), then the game's asked for; its page shows them.
						const bool title_ok = j.name.size() == 9 && std::all_of(j.name.begin(), j.name.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); });
						view.shares_title = j.name;
						view.shares_loading = true;
						view.shares_failed = false;

						if (j.type == job::kind::social_shares)
						{
							view.shares_mine.reset();
							view.shares.clear();
						}

						publish(false);
						bool ok = title_ok && social.signed_in();

						if (ok && j.type == job::kind::social_share)
						{
							ok = social.call(j.text.empty() ? "DELETE" : "PUT", "/v1/configs/" + j.name, j.text).ok();
						}

						const ps5::social::answer a = ok ? social.call("GET", "/v1/configs/" + j.name) : ps5::social::answer{};
						view.shares_loading = false;
						view.shares_failed = !ok || !a.ok() || !ps5::social::parse_shares(a.body, view.shares_mine, view.shares);
						ps5::log::stage("RPCN friends: game settings %s for %s (%s)", j.type == job::kind::social_shares ? "asked for" :
							j.text.empty() ? "not shared any more" : "shared", title_ok ? j.name.c_str() : "?", view.shares_failed ? "failed" : "done");
						publish(false);
						break;
					}
					case job::kind::add:
					{
						if (!sign_in(j.language))
						{
							publish(true);
							break;
						}

						const bool accepting = data.requests_received.contains(j.name);
						const std::optional<rpcn::ErrorType> error = client->add_friend(j.name);
						bool ok = false;

						if (!error)
						{
							view.message = f.rpcn_friend_no_answer;
						}
						else
						{
							switch (*error)
							{
							case rpcn::ErrorType::NoError:
								ok = true;
								view.message = shelf::format_text(accepting ? f.rpcn_friend_accepted : f.rpcn_friend_sent, j.name.c_str());
								removed_here.erase(j.name);

								if (!accepting)
								{
									sent_here.insert(j.name);
								}

								break;
							case rpcn::ErrorType::NotFound: view.message = shelf::format_text(f.rpcn_friend_not_found, j.name.c_str()); break;
							case rpcn::ErrorType::InvalidInput: view.message = f.rpcn_friend_self; break;
							case rpcn::ErrorType::Blocked: view.message = shelf::format_text(f.rpcn_friend_blocked, j.name.c_str()); break;
							case rpcn::ErrorType::AlreadyFriend: view.message = shelf::format_text(f.rpcn_friend_already, j.name.c_str()); break;
							default: view.message = shelf::format_text(f.rpcn_friend_refused, j.name.c_str()); break;
							}
						}

						view.message_success = ok;
						ps5::log::stage("RPCN friends: %s: %s", accepting ? "a friend request accepted" : "a friend request sent",
							ok ? "done" : !error ? "no answer from the server" : fmt::format("refused (%s)", *error).c_str());
						read_lists();
						publish(true);
						break;
					}
					case job::kind::remove:
					{
						if (!sign_in(j.language))
						{
							publish(true);
							break;
						}

						const bool is_friend = data.friends.contains(j.name);
						const bool received = !is_friend && data.requests_received.contains(j.name);
						const char* what = is_friend ? "a friend removed" : received ? "a friend request rejected" : "a friend request taken back";
						const bool ok = client->remove_friend(j.name);

						if (ok)
						{
							removed_here.insert(j.name);
							sent_here.erase(j.name);
							view.message = shelf::format_text(is_friend ? f.rpcn_friend_removed : received ? f.rpcn_friend_rejected : f.rpcn_friend_cancelled, j.name.c_str());
						}
						else
						{
							view.message = client->is_connected() ? shelf::format_text(f.rpcn_friend_refused, j.name.c_str()) : std::string(f.rpcn_friend_no_answer);
						}

						view.message_success = ok;
						ps5::log::stage("RPCN friends: %s: %s", what, ok ? "done" : "refused or no answer from the server");
						read_lists();
						publish(true);
						break;
					}
					case job::kind::send:
					{
						// PS5SX3 friends: a message to a friend, kept as delivered (the friend was online: RPCN hands it over) or not delivered.
						shelf::chat_message m;
						m.time = static_cast<int64_t>(std::time(nullptr));
						m.text = shelf::chat_clean(j.text);

						if (m.text.empty() || !sign_in(j.language) || !data.friends.contains(j.name))
						{
							publish(false);
							break;
						}

						client->get_friends(data);
						const auto fr = data.friends.find(j.name);
						bool sent = false;

						if (fr != data.friends.end() && fr->second.online)
						{
							message_data md;
							md.commId = comid;
							md.mainType = SCE_NP_BASIC_MESSAGE_MAIN_TYPE_GENERAL;
							md.subject = std::string(shelf::k_chat_subject);
							md.body = m.text;
							sent = client->send_message(md, {j.name});
						}

						// PS5SX3 friends step 2: a friend who is offline gets it from PS5SX3's server once they sign in.
						// (2026-11-22: to a friend RPCN calls online too: RPCN can take a message and never hand it over, to a console stuck
						// while it closes a game or one just closing; their console skips the copy of one that came: ps5::social::take_copy)
						bool queued = false;
						int64_t posted = 0;

						if (social.signed_in())
						{
							const ps5::social::answer a = social.call("POST", "/v1/mail", ps5::social::mail_body(j.name, m.text));
							queued = a.ok();
							posted = queued ? ps5::social::parse_posted_id(a.body) : 0;
						}

						m.st = sent ? shelf::chat_message::state::sent : queued ? shelf::chat_message::state::queued : shelf::chat_message::state::not_delivered;
						// (a waiting one keeps its server id: the receipt from their console turns it to "Delivered")
						m.server_id = m.st == shelf::chat_message::state::queued ? posted : 0;
						ps5::friends::append_chat(account, j.name, m);
						shelf::chat_append(view.chats[j.name], m);
						ps5::log::stage("RPCN friends: a message %s", sent ? (queued ? "sent (a copy on PS5SX3's server too)" : "sent") :
							queued ? "left on PS5SX3's server (the friend is offline)" : "kept as not delivered (the friend is offline)");
						publish(false);
						break;
					}
					case job::kind::read:
					{
						if (!account.empty() && data.friends.contains(j.name))
						{
							view.chats[j.name] = ps5::friends::mark_chat_read(account, j.name);
							publish(false);
						}

						break;
					}
					case job::kind::status:
					{
						// Online Status: a new look (signed in first when it is not, unless Appear offline is on).
						if (client && client->is_authentified())
						{
							measure();
						}
						else if (!ps5::friends::appear_offline() && sign_in(j.language))
						{
							read_lists();
						}

						// PS5SX3 friends step 2: PS5SX3 players by game. (2026-11-22: every console's, counted anonymously; signed in or not)
						if (const ps5::social::answer a = social.signed_in() ? social.call("GET", "/v1/playing/summary") :
							social.call_public("GET", "/v1/playing/summary"); a.ok())
						{
							ps5::social::parse_summary(a.body, view.social);
						}

						publish(false);
						break;
					}
					case job::kind::presence:
					{
						// A setting changed: Appear offline lets go; otherwise signed in, and the presence said (or taken back).
						if (ps5::friends::appear_offline())
						{
							if (client)
							{
								let_go();
								view = {};
								view.account = account;
								publish(false);
							}
						}
						else if (client && client->is_authentified())
						{
							say_presence(true);
						}
						else if (m_stay && sign_in(j.language))
						{
							read_lists();
							publish(false);
						}

						break;
					}
					case job::kind::close:
						let_go();
						view = {};
						publish(false);
						break;
					}
				}

				let_go();
			}

			std::mutex m_mutex;
			std::condition_variable m_wake;
			bool m_quit = false;
			std::atomic<bool> m_stay{false}; // PS5SX3 friends: the XMB stays signed in
			std::deque<job> m_jobs;
			std::vector<news> m_news;
			std::vector<std::pair<std::string, shelf::chat_message>> m_chat_in; // PS5SX3 friends: messages that came (on_chat)
			std::vector<shelf::game_invite> m_invites_in;                       // (2026-11-22) game invites that came (on_invite)
			bool m_invites_dirty = false;                                       // (2026-11-22) the list changed here (invites_changed)
			std::vector<notice> m_notices;                                      // PS5SX3 friends: the cards to show
			std::vector<shelf::trophy_set> m_trophy_sets;                       // PS5SX3 friends step 2: the console's trophies (set_trophies)
			bool m_trophies_new = false;
			ps5::social::play_stats m_stats;                                    // (2026-11-22) play time (set_stats)
			bool m_stats_new = false;
			int m_pending = 0; // requests (add, remove) not done yet
			bool m_changed = false;
			shelf::rpcn_friends_view m_view;
			std::unique_ptr<named_thread<std::function<void()>>> m_thread;
		};

		// PS5SX3 TB10: the look at latest.json (Settings > System Update, ps5/platform/ps5_selfupdate.h), on a thread of its own: once, a few
		// seconds after the launcher first shows (unless Check at start is off), and whenever the person asks. One at a time; a look the person
		// asks for while one runs takes that one's answer.
		class self_updater
		{
		public:
			~self_updater()
			{
				m_cancel = true;
				m_thread.reset();
			}

			void start(bool asked)
			{
				{
					std::lock_guard lock(m_mutex);

					if (m_busy)
					{
						m_asked = m_asked || asked;
						return;
					}
				}

				m_thread.reset();

				{
					std::lock_guard lock(m_mutex);
					m_busy = true;
					m_ready = false;
					m_asked = asked;
				}

				m_thread = std::make_unique<named_thread<std::function<void()>>>("Update check", [this]()
				{
					ps5::selfupdate::check_result result = ps5::selfupdate::check([this]() { return m_cancel.load() || ps5::platform::exit_requested(); });
					std::lock_guard lock(m_mutex);
					m_result = std::move(result);
					m_ready = true;
					m_busy = false;
				});
			}

			bool take(ps5::selfupdate::check_result& out, bool& asked)
			{
				std::lock_guard lock(m_mutex);

				if (!m_ready)
				{
					return false;
				}

				out = std::move(m_result);
				asked = m_asked;
				m_ready = false;
				return true;
			}

		private:
			std::mutex m_mutex;
			std::atomic<bool> m_cancel{false};
			bool m_busy = false;
			bool m_ready = false;
			bool m_asked = false;
			ps5::selfupdate::check_result m_result;
			std::unique_ptr<named_thread<std::function<void()>>> m_thread;
		};

		// PS5SX3 TB21 (AI-assisted; the owner: "integrate downloading patches and configs from the rpcs3 repo from within the app", "Manual
		// button", "Yes, filtered like shipped"): Settings > System Update > Download patches and settings (ps5/platform/ps5_rpcs3_db_fetch.h),
		// on a thread of its own, one at a time, only when the person asks.
		class db_downloader
		{
		public:
			~db_downloader()
			{
				m_cancel = true;
				m_thread.reset();
			}

			void start()
			{
				{
					std::lock_guard lock(m_mutex);

					if (m_busy)
					{
						return;
					}
				}

				m_thread.reset();

				{
					std::lock_guard lock(m_mutex);
					m_busy = true;
					m_ready = false;
				}

				m_thread = std::make_unique<named_thread<std::function<void()>>>("Patch download", [this]()
				{
					ps5::rpcs3db::outcome result = ps5::rpcs3db::download_all([this]() { return m_cancel.load() || ps5::platform::exit_requested(); });
					std::lock_guard lock(m_mutex);
					m_result = std::move(result);
					m_ready = true;
					m_busy = false;
				});
			}

			bool take(ps5::rpcs3db::outcome& out)
			{
				std::lock_guard lock(m_mutex);

				if (!m_ready)
				{
					return false;
				}

				out = std::move(m_result);
				m_ready = false;
				return true;
			}

		private:
			std::mutex m_mutex;
			std::atomic<bool> m_cancel{false};
			bool m_busy = false;
			bool m_ready = false;
			ps5::rpcs3db::outcome m_result;
			std::unique_ptr<named_thread<std::function<void()>>> m_thread;
		};

		// The answer's words: the patches' part, then the settings' part.
		std::string db_words(const ps5::rpcs3db::outcome& o, shelf::lang language)
		{
			const shelf::lang_formats& f = shelf::formats(language);
			using state = ps5::rpcs3db::outcome::state;
			const std::string patches = o.patches == state::updated ? shelf::format_text(f.db_patches_updated, std::to_string(o.patch_hashes).c_str()) :
				o.patches == state::up_to_date ? std::string(f.db_patches_current) : shelf::format_text(f.db_patches_failed, o.patch_error.c_str());
			const std::string configs = o.configs ? shelf::format_text(f.db_configs_updated, std::to_string(o.config_files).c_str()) :
				shelf::format_text(f.db_configs_failed, (o.config_error.empty() ? std::string("-") : o.config_error).c_str());
			return patches + "; " + configs;
		}

		// The account page's Save account and Test account. PS5SX3 TB19.7: with the DNS server (TB21: ps5.yml's Net block); every field is checked before anything
		// is written, the DNS server is written first (one that cannot be leaves the account as it was). Save account with no account typed and none
		// saved (no username, password or token) saves the DNS server alone (`account_saved` false then).
		std::string save_rpcn_account(const shelf::ui_action& action, shelf::lang language, bool& success, bool& account_saved)
		{
			const shelf::lang_formats& f = shelf::formats(language);
			success = false;
			account_saved = false;

			g_cfg_rpcn.load();
			const bool dns_only = action.kind == shelf::ui_action::type::rpcn_save && action.rpcn_npid.empty() && action.rpcn_token.empty() &&
				!action.rpcn_password_changed && g_cfg_rpcn.npid.to_string().empty();
			std::string password;

			if (!dns_only)
			{
				if (!shelf::valid_rpcn_host(action.rpcn_host))
				{
					return f.rpcn_invalid_host;
				}
				if (!shelf::valid_rpcn_npid(action.rpcn_npid))
				{
					return f.rpcn_bad_username;
				}
				if (!shelf::valid_rpcn_token(action.rpcn_token))
				{
					return f.rpcn_bad_token;
				}
			}

			// The DNS server as the page was given it (config.yml's, even one RPCS3 would not take: it is not the person's doing here) is neither
			// checked nor written again.
			const std::string dns_before = saved_dns_server();
			const bool dns_typed = action.rpcn_dns != dns_before;
			const std::optional<std::string> dns = dns_typed ? shelf::dns_server_value(action.rpcn_dns) : std::optional<std::string>(dns_before);

			if (!dns)
			{
				return f.rpcn_bad_dns;
			}

			// PS5SX3 TB23: the secondary DNS server, checked and kept the same way ("" none).
			const std::string dns2_before = saved_secondary_dns_server();
			const bool dns2_typed = action.rpcn_dns2 != dns2_before;
			const std::optional<std::string> dns2 = dns2_typed ? shelf::secondary_dns_value(action.rpcn_dns2) : std::optional<std::string>(dns2_before);

			if (!dns2)
			{
				return f.rpcn_bad_dns2;
			}

			if (!dns_only)
			{
				password = g_cfg_rpcn.get_password();
				if (action.rpcn_password_changed)
				{
					if (action.rpcn_password.empty())
					{
						return f.rpcn_empty_password;
					}
					if (!derive_rpcn_password(action.rpcn_password, password))
					{
						return f.rpcn_password_failed;
					}
				}
				if (password.empty())
				{
					return f.rpcn_enter_password;
				}
			}

			const bool dns_changed = dns_typed && *dns != dns_before;
			const bool dns2_changed = dns2_typed && *dns2 != dns2_before;
			const std::string dns2_message = dns2->empty() ? std::string(f.rpcn_dns2_removed) : shelf::format_text(f.rpcn_dns2_saved, dns2->c_str());

			// PS5SX3 TB21: every save writes the Net block into ps5.yml (save_net_settings: the game's network on, the DNS server, and RPCN as the
			// PSN status when an account is saved), so a save on this page does what the hand-written block does.
			if (!save_net_settings(*dns, *dns2, !dns_only))
			{
				std::fill(password.begin(), password.end(), '\0');
				ps5::log::warning("LAUNCHER", "RPCN account manager: the network settings could not be written to %s: nothing saved", ps5::paths::ps5_config_file().c_str());
				return f.rpcn_dns_save_failed;
			}

			ps5::log::stage("RPCN account manager: ps5.yml's Net: Internet enabled: Connected, DNS address %s (it was %s), Secondary DNS address %s (it was %s)%s",
				dns->c_str(), dns_before.c_str(), dns2->empty() ? "none" : dns2->c_str(), dns2_before.empty() ? "none" : dns2_before.c_str(),
				dns_only ? "" : ", PSN status: RPCN");

			std::string message;

			if (dns_only)
			{
				ps5::log::stage("RPCN account manager: no account typed or saved: only the DNS server (%s) is saved", dns_changed ? "changed" : "unchanged");
				// (TB23: only the secondary's text when only the secondary changed)
				message = dns2_changed && !dns_changed ? dns2_message : shelf::format_text(f.rpcn_dns_saved, dns->c_str());

				if (dns2_changed && dns_changed)
				{
					message += "; " + dns2_message;
				}
			}
			else
			{
				g_cfg_rpcn.set_host(action.rpcn_host);
				g_cfg_rpcn.set_npid(action.rpcn_npid);
				g_cfg_rpcn.set_password(password);
				g_cfg_rpcn.set_token(action.rpcn_token);
				g_cfg_rpcn.save();
				std::fill(password.begin(), password.end(), '\0');
				ps5::log::stage("RPCN account manager: configuration saved for %s on %s (secrets omitted)", action.rpcn_npid.c_str(), action.rpcn_host.c_str());
				account_saved = true;
				message = f.rpcn_saved;

				if (dns_changed)
				{
					message += "; " + shelf::format_text(f.rpcn_dns_saved, dns->c_str());
				}

				if (dns2_changed)
				{
					message += "; " + dns2_message;
				}
			}

			// (TB21: ps5.yml is where the DNS server goes now, so it no longer wins over the page; f.rpcn_dns_overridden is not said any more)
			success = true;
			return message;
		}

		// PS5SX3 TB13: which games run on a configuration file of their own (their recommended settings are off): the XMB says so in amber under
		// the focused one's name. Looked at whenever the library is given to the interface, and after Restore recommended settings.
		void mark_own_configs(std::vector<shelf::game_entry>& games)
		{
			for (shelf::game_entry& g : games)
			{
				g.own_config = has_own_configuration(g);
			}
		}

		// PS5SX3 TB14: while the game data folder's drive is not connected no game starts (its saves, updates and installed games are there; a game
		// started meanwhile would make new ones elsewhere): every game says why (game_entry::problem, which the shelf shows and refuses a start
		// with). Its installed games are not listed meanwhile (the scan finds no dev_hdd0/game). Undone when the drive is back.
		// (PS5SX3 TB15: `text` is which drive: the game data's, or that of all of PS5SX3's data)
		void mark_game_data(std::vector<shelf::game_entry>& games, bool missing, const char* text)
		{
			for (shelf::game_entry& g : games)
			{
				const bool ours = g.problem == k_game_data_missing || g.problem == k_data_missing;

				if (missing && (g.problem.empty() || ours))
				{
					g.problem = text;
				}
				else if (!missing && ours)
				{
					g.problem.clear();
				}
			}
		}

		bool same_library(const std::vector<shelf::game_entry>& a, const std::vector<shelf::game_entry>& b)
		{
			return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const shelf::game_entry& x, const shelf::game_entry& y)
			{
				return x.key == y.key && x.title == y.title && x.path == y.path && x.version == y.version && x.size_bytes == y.size_bytes &&
					x.icon_path == y.icon_path && x.pic_path == y.pic_path && x.problem == y.problem && x.resolutions == y.resolutions &&
					x.trophy_sets == y.trophy_sets && x.update_version == y.update_version && x.version_pinned == y.version_pinned && x.game_dir == y.game_dir;
			});
		}

		// ---- the console's clock ----

		// Seconds the console's clock is ahead of UTC (its time zone and daylight saving), or 0 when the console does not say.
		int64_t console_clock_offset()
		{
			const int64_t utc = std::time(nullptr);
			int64_t local = utc;
			sce_kernel_timesec timesec[2] = {};
			uint64_t dst[2] = {};

			if (sceKernelConvertUtcToLocaltime(utc, &local, &timesec[0], &dst[0]) != 0)
			{
				return 0;
			}

			return local - utc;
		}

		bool console_clock_is_12h()
		{
			int32_t value[4] = {1, 0, 0, 0};
			return sceSystemServiceParamGetInt(3, &value[0]) == 0 && value[0] == 0;
		}

		// The console's system language (id 1: SceSystemParamLang), -1 when the console does not say. The menu's "Same as the console"
		// follows it when the menu has it (shelf::lang_of_console).
		int console_system_language()
		{
			int32_t value[4] = {1, 0, 0, 0};
			return sceSystemServiceParamGetInt(1, &value[0]) == 0 ? value[0] : -1;
		}

		// A Japanese/Korean/Chinese title needs a font Inter has no glyphs for. The PS3 firmware the person installed has one; it is read
		// from there when it is (nothing of it is kept or copied).
		std::vector<uint8_t> find_fallback_font()
		{
			const std::string dir = ps5::paths::emulator_dir() + "dev_flash/data/font/";

			for (const auto& entry : fs::dir(dir))
			{
				if (entry.is_directory)
				{
					continue;
				}

				std::string name = entry.name;
				std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });

				if (name.starts_with("SCE-PS3-SR-R-JPN") && name.ends_with(".TTF"))
				{
					if (const fs::file f(dir + entry.name); f && f.size() > 0 && f.size() < (64u << 20))
					{
						std::vector<uint8_t> data(static_cast<size_t>(f.size()));

						if (f.read_at(0, data.data(), data.size()) == data.size())
						{
							ps5::log::info("LAUNCHER", "fallback font for other scripts: %s (%zu bytes)", entry.name.c_str(), data.size());
							return data;
						}
					}
				}
			}

			return {};
		}

		// ---- the disc request ----
		// The PS5SX3 Helper (rpcs3/ps5/helper; TB10, from the 2026-10-12 disc daemon DiscLaunchPS3.elf) copies a PS3 disc's game to
		// <root>/games/<Title> (<ID>)/ and, when PS5SX3 is not running, writes logs/disc-launch.txt (line 1 that folder's name inside the games
		// folder, line 2 the title ID, line 3 the title) and starts the title. The launcher starts that game as soon as it sees the file (when it
		// starts, or while the shelf is up) as if it had been picked on the shelf. While PS5SX3 runs, the shelf's disc item starts it instead
		// (ps5_launcher_disc.h).
		constexpr int k_disc_request = -2; // session_result::game when the request or the shelf's disc item, not a game of the library, chose the game

		std::string disc_request_file()
		{
			return ps5::paths::logs_dir() + "disc-launch.txt";
		}

		bool disc_request_pending()
		{
			struct stat st{};
			return ::stat(disc_request_file().c_str(), &st) == 0 && st.st_size > 0;
		}

		// Reads the request and renames it to disc-launch.txt.last (it is used once, whatever it says). false when it names no game folder
		// of the games folder that holds a PS3 game (disc_game_of).
		bool take_disc_request(shelf::game_entry& game)
		{
			const std::string file = disc_request_file();
			std::FILE* f = std::fopen(file.c_str(), "rb");

			if (!f)
			{
				return false;
			}

			char buf[1024] = {};
			const size_t got = std::fread(buf, 1, sizeof(buf) - 1, f);
			std::fclose(f);
			std::rename(file.c_str(), (file + ".last").c_str());

			std::vector<std::string> lines;
			std::string cur;

			for (size_t i = 0; i < got; i++)
			{
				if (buf[i] == '\n')
				{
					lines.push_back(cur);
					cur.clear();
				}
				else if (buf[i] != '\r')
				{
					cur += buf[i];
				}
			}

			if (!cur.empty())
			{
				lines.push_back(cur);
			}

			lines.resize(std::max<size_t>(lines.size(), 4));
			std::string why;

			// (PS5SX3 TB15: helper 11's fourth line is the folder it copied the disc to)
			if (!disc_game_of(lines[0], lines[1], lines[2], game, why, lines[3]))
			{
				ps5::log::warning("LAUNCHER", "disc request: %s", why.c_str());
				return false;
			}

			return true;
		}

		// ---- the program ----

		enum class exit_kind
		{
			launch,
			quit,
			leaving, // the title was asked to leave
			failed   // the display stopped working
		};

		struct session_result
		{
			exit_kind kind = exit_kind::quit;
			int game = -1;
			shelf::lang language = shelf::lang::en; // the menu's language when the session ended (a game's trophy notifications use it)
		};

		struct program
		{
			explicit program(const settings& s)
				: cfg(s)
			{
			}

			settings cfg; // ps5.yml's, and the folders added on the shelf (TB8: they change while the launcher runs)
			shelf::user_state state;
			std::vector<shelf::game_entry> games;

			// The packages and updates: what is being installed (written by the scan's thread), the lines to say when a pass ends, the
			// person's stop, and what was said about packages that did not install (once a run).
			struct packages_state
			{
				std::mutex mutex;
				package_progress progress;
				std::vector<std::string> toasts;
				std::vector<std::string> unreadable_images; // the last scan's disc images that are no PS3 game's (AI-assisted)
				bool stopped_by_person = false;
				std::atomic<bool> stop{false};
				// After 1.0 (AI-assisted): the titles whose updates were looked for in this run, those a start left for the home screen
				// (update_game_now), and whether Sony's server could not be reached from the home screen: nobody waits for it again then
				std::set<std::string> updates_looked;
				std::set<std::string> updates_left;
				bool no_update_server = false;
			} packages;
			std::set<std::string> told;
			bool packages_stopped = false; // the person stopped installing: not again until "Scan for games" or the next start
			u32 drives_seen = 0;           // the drives that were connected when games were looked for last (connected_drives)
			u32 drives_noted = 0;          // the ones the log named last, and how often it did in this run (note_drives)
			int drive_notes = 0;
			std::atomic<bool> updates_done{false}; // PS5SX3 TB23: the scan's update pass ended (not cut by a game's start) in this run
			std::atomic<bool> no_firmware{false};  // the last scan found no PS3 firmware (ui::set_firmware_missing)
			std::atomic<bool> bad_pup{false};      // ... and the PS3UPDAT.PUP it found cannot be used

			// The games' trophies (game key -> their sets), read on the scan's thread after each scan, and whether the interface has the
			// newest yet. Every session's interface is given them when it starts (a session after a game reads them again).
			struct trophies_state
			{
				std::mutex mutex;
				std::map<std::string, std::vector<shelf::trophy_set>> by_game;
				bool fresh = false;
			} trophies;
			bool told_popups = false; // an unknown "trophy_popups" setting was logged
			// ps5.yml's "Trophy Popups", as the title set it before the launcher started: what a game gets while the launcher's own setting
			// is not set (a "system" default there would overrule the file for every game the launcher starts).
			ps5::trophies::popups yml_popups = ps5::trophies::popups::system;

			scanner scan;
			uninstaller uninstall; // TB9: the Delete Game page's plan and the deletion, on a thread of their own
			cache_clearer caches;  // PS5SX3 TB15: Clear caches' sizes and the clear, on a thread of their own
			// PS5SX3 TB15.3: Game version: the card's versions (on a thread of their own), the facts the card was made from, and how a change
			// (on the scan's job) ended.
			version_lister versions;
			shelf::version_facts version_facts;
			struct version_change_state
			{
				std::mutex mutex;
				bool done = false;
				version_switch_result result;
				std::string title;
			} version_change;
			rpcn_tester rpcn_test;
			rpcn_friends friends; // PS5SX3 TB19.7: the account page's friends list
			std::atomic<bool> browser_busy = false; // (2026-11-22) the PS5's browser being opened (Online Status, Square)
			std::atomic<int> browser_result = 0;    // 1 opened, 2 refused (a toast says so), 0 nothing new
			// TB10: Settings > System Update: the look at latest.json, whether the one at start was made, and the last look's answer (the
			// installer reads the same latest.json).
			self_updater updater;
			db_downloader db; // TB21: System Update > Download patches and settings
			bool update_check_started = false;
			ps5::selfupdate::check_result update;
			bool update_known = false;
			sound_player sounds;
			shelf::text_atlas atlas;
			std::vector<uint8_t> fallback_font;
			bool cyrillic = false; // the menu's own fonts draw Russian (text_atlas::face_has): it is offered then
			bool greek = false;    // and Greek
			bool splash_hidden = false;
			std::string notice; // shown on the next screen
			bool notice_problem = false; // PS5SX3 TB9: the notice is why a start failed, in game_entry::problem's words (the menu translates it)
			// PS5SX3 TB10: the PS5SX3 Helper and the PS3 disc in the drive (ps5_launcher_disc.h); the game the shelf's disc item chose while the
			// library did not have its copy yet; the disc whose copy a scan was started for; what the log said of the disc last.
			disc_watch disc;
			// PS5SX3 TB14: where the game data folder is (Settings > Library Settings > Game data location; ps5_launcher_gamedata.h).
			game_data gd;
			bool gd_said = false; // the start's word about a drive that is not connected, or a move that stopped, was said
			shelf::game_entry disc_pick;
			bool have_disc_pick = false;
			std::string disc_scanned_for;
			std::string disc_said;
			clock::time_point last_save = clock::now();
			// PS5SX3 game tiles (ps5_launcher_hometile.h): the shelf's requests to the PS5SX3 Helper and what it says of the tiles.
			hometile::client tiles;
		};

		// ---- PS5SX3 game tiles (ps5_launcher_hometile.h) ----

		// The menu's language as the shelf draws it (shelf::ui::language()), before the shelf is up: a notice made at the start is in it.
		shelf::lang menu_language(const program& app)
		{
			const shelf::lang console = shelf::lang_of_console(console_system_language());
			const std::string setting = app.state.setting("language", "system");
			const shelf::lang chosen = setting == "system" ? console : shelf::lang_from_code(setting, console);
			return (!shelf::lang_is_cyrillic(chosen) || app.cyrillic) && (!shelf::lang_is_greek(chosen) || app.greek) ? chosen : shelf::lang::en;
		}

		// Who asks the helper (the request's "from", for its log): this title's ID, a tile's own in a tile's process.
		std::string tile_requester()
		{
			const hometile::marker& m = hometile::own();
			return m.present && m.valid ? m.tile : std::string("PPSA99303");
		}

		// Unix time in milliseconds (a request file's name).
		int64_t wall_ms()
		{
			return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
		}

		// A PS5SX3 Helper with game tiles runs (its state.txt is trusted, requests are taken).
		bool home_tile_helper_ok()
		{
			const helper_status s = read_helper_status();
			return s.alive && s.version >= hometile::k_helper_version;
		}

		// The title was started from a game's home screen tile (its marker): its game, without the shelf (true); or the shelf, on the game, with
		// what to say (its game is not there, the way back from a game of the tile, gametile_noboot, a marker that cannot be read).
		bool take_tile_start(program& app, shelf::game_entry& game)
		{
			hometile::start_env env;
			env.root = ps5::paths::root();
			env.installed_dir = rpcs3::utils::get_hdd0_game_dir();
			env.art_base = [](const std::string& key) { return library_dir() + "art/" + shelf::safe_file_name(key); };
			env.run_file = hometile::run_file();
			env.now = static_cast<int64_t>(std::time(nullptr));
			env.noboot = hometile::flag(env.root, "gametile_noboot");
			const hometile::marker& m = hometile::own();
			const hometile::start_result r = hometile::decide_start(m, env);
			ps5::log::info("HOMETILE", "started from home screen tile %s: %s", m.valid ? m.tile.c_str() : "(its marker)", r.log.c_str());

			if (r.kind == hometile::start_kind::boot)
			{
				game = r.game;
				return true;
			}

			if (!r.focus_key.empty())
			{
				app.state.set_selected(r.focus_key);
			}

			if (!r.notice.empty())
			{
				app.notice = localized_line(menu_language(app), r.notice);
				app.notice_problem = false;
			}

			return false;
		}

		// Refused in a tile's process: its files are links and copies of PS5SX3's, which may be older than PS5SX3's own.
		constexpr const char* k_tile_refusal = "Open PS5SX3 itself for this: it was started from a home screen tile.";

		// (AI-assisted) What helps when the storage has no room for a package or an update (their own lines say which one it was).
		constexpr const char* k_no_room = "There is not enough free space: free some, or move the game data to a drive (Settings > Library Settings > Game data location)";

		// (AI-assisted) What a PS3 game says without the PS3 firmware: that the file for it is missing, or that the one found cannot be used.
		const char* firmware_problem(const program& app)
		{
			return app.bad_pup ? shelf::k_problem_bad_firmware_file : k_no_firmware;
		}

		// ---- PS5SX3 TB15: the disc copy folder ----
		// Where the PS5SX3 Helper copies PS3 discs: a setting of the shelf (Settings > Library Settings > Game folders, the square button on a
		// folder; user_state "disc_copy_folder", empty for the games folder), not a path of ps5_paths.h (those are the root's own folders,
		// fixed for a run). Only a folder of the Game folders page can be chosen, so the scan finds every copy; the title hands it to the
		// helper in config/disc-copy-folder.txt (helper 11; an older helper copies to <root>/games as before).
		std::string slashed(std::string s)
		{
			if (s.empty() || s.back() != '/')
			{
				s += '/';
			}

			return s;
		}

		std::string disc_copy_folder(const program& app)
		{
			const std::string chosen = app.state.setting("disc_copy_folder", "");
			return chosen.empty() ? ps5::paths::games_dir() : slashed(chosen);
		}

		std::string disc_copy_file()
		{
			return ps5::paths::config_dir() + "disc-copy-folder.txt";
		}

		// The setting written for the helper (and checked: a folder that is there but no longer a game folder goes back to the games folder,
		// since no scan would find its copies; one whose drive is out stays, and the helper says so when a disc goes in).
		void apply_disc_copy_folder(program& app, bool at_start)
		{
			std::string chosen = disc_copy_folder(app);
			const std::vector<shelf::game_folder> list = folder_list(app.cfg);
			const bool listed = std::any_of(list.begin(), list.end(), [&](const shelf::game_folder& f) { return f.path == chosen; });

			if (chosen != ps5::paths::games_dir() && !listed && fs::is_dir(chosen))
			{
				ps5::log::warning("DISC", "the disc copy folder %s is not one of the game folders any more: PS3 discs are copied to %s again", chosen.c_str(),
					ps5::paths::games_dir().c_str());
				app.state.set_setting("disc_copy_folder", "");
				chosen = ps5::paths::games_dir();
			}

			if (chosen == ps5::paths::games_dir())
			{
				fs::remove_file(disc_copy_file());
			}
			else
			{
				std::string folder = chosen;
				folder.pop_back();
				const std::string text = "# PS5SX3: where the PS5SX3 Helper copies PS3 discs (Settings > Library Settings > Game folders, the square button).\n"
					"# The title writes it; without it the discs go to the games folder.\nfolder=" + folder + "\n";

				if (!fs::write_file(disc_copy_file(), fs::rewrite, text))
				{
					ps5::log::error("DISC", "%s could not be written: %s", disc_copy_file().c_str(), fmt::format("%s", fs::g_tls_error).c_str());
				}
			}

			ps5::log::info("DISC", "PS3 disc copies go to %s%s%s", chosen.c_str(), chosen == ps5::paths::games_dir() ? " (the games folder)" : "",
				at_start ? "" : " from now on (a copy that has begun goes on where it is)");
		}

		// PS5SX3 TB15.2: Settings > Library Settings > When a PS3 disc goes in (user_state "disc_insert": ask, the default, copy or play), for
		// the helper (version 13) in config/disc-insert.txt; written when it differs from the file (at the start, and when the person changes it).
		// TB18.1: "PS3 discs", play (the default) or copy, for every disc put in; a state file's old "ask" is play.
		void apply_disc_insert(const program& app)
		{
			const std::string want = disc_insert_value(app.state.setting("disc_insert", k_disc_insert_default));
			static std::string s_written;

			if (want == s_written)
			{
				return;
			}

			if (disc_insert_mode() == want || write_disc_insert(want))
			{
				s_written = want;
			}
		}

		// The Game folders page's list, with the disc copy folder: which one it is, each one's free space, and why a copy may not go there (a
		// FAT32 drive, as the helper names its type). The disc copy folders the title takes from the helper are the list's.
		std::vector<shelf::game_folder> folder_page(const program& app)
		{
			std::vector<shelf::game_folder> list = folder_list(app.cfg);
			const std::string chosen = disc_copy_folder(app);
			std::map<std::string, std::string> types;
			std::map<std::string, long long> frees;
			std::vector<std::string> allowed;
			bool shown = false;
			long long console_free = -2; // TB19.8: the helper's figure for the console's storage (asked once, when a folder is there)

			for (shelf::game_folder& f : list)
			{
				f.disc_copies = f.path == chosen;
				shown = shown || f.disc_copies;

				if (!f.found)
				{
					continue;
				}

				allowed.push_back(f.path);
				f.free_bytes = static_cast<uint64_t>(std::max<long long>(0, ps5::fsinfo::free_bytes(f.path)));

				if (ps5::hdd0::drive_of(f.path).empty())
				{
					// (the title's statvfs() says 16 GB free on every console: the helper's figure where it answers)
					if (console_free == -2)
					{
						console_free = ps5::install::console_free_bytes();
					}

					if (console_free >= 0)
					{
						f.free_bytes = static_cast<uint64_t>(console_free);
					}
				}

				if (const std::string drive = ps5::hdd0::drive_of(f.path); !drive.empty())
				{
					if (!types.contains(drive))
					{
						std::string why;
						const ps5::hdd0::helper_fs h = ps5::install::helper_fs_info(drive, why);
						types[drive] = h.type;
						frees[drive] = h.answered ? h.free_bytes : -1;
					}

					// PS5SX3 TB16.1: the helper's free bytes (a title's statvfs() of a drive gives its root's numbers: none rather than those)
					if (frees[drive] >= 0)
					{
						f.free_bytes = static_cast<uint64_t>(frees[drive]);
					}
					else if (ps5::hdd0::same_numbers(f.path, ps5::paths::root()))
					{
						f.free_bytes = 0;
					}

					if (types[drive].find("msdos") != std::string::npos)
					{
						f.copies_why = "FAT32 drives cannot hold files of 4 GB or more: choose a folder on another drive.";
					}
				}
			}

			// (a disc copy folder whose drive is out: on the page, said not to be there)
			if (!shown)
			{
				shelf::game_folder f;
				f.path = chosen;
				f.found = false;
				f.disc_copies = true;
				list.push_back(f);
			}

			set_disc_copy_folders(allowed);
			write_disc_game_folders(allowed); // PS5SX3 TB18.1: a finished copy of a disc in one of them is not copied again
			return list;
		}

		// (AI-assisted) The USB drives and extended storages that are connected now, one bit each in ps5::hdd0::drive_list()'s order.
		u32 connected_drives()
		{
			u32 drives = 0;
			u32 bit = 1;

			for (const std::string& drive : ps5::hdd0::drive_list())
			{
				drives |= ps5::hdd0::mounted(drive) ? bit : 0;
				bit <<= 1;
			}

			return drives;
		}

		// (AI-assisted) The log says when a drive comes or goes. With 1.0, half of the games on a USB drive that were "not found" at their start had been
		// listed less than a minute and a half before, and nothing told whether the drive had been pulled out or had dropped out by itself.
		void note_drives(program& app, u32 drives)
		{
			if (drives == app.drives_noted || app.drive_notes >= 60)
			{
				return;
			}

			std::string changes;
			u32 bit = 1;

			for (const std::string& drive : ps5::hdd0::drive_list())
			{
				if ((drives ^ app.drives_noted) & bit)
				{
					changes += (changes.empty() ? "" : ", ") + drive + (drives & bit ? " is there" : " is gone");
				}

				bit <<= 1;
			}

			app.drives_noted = drives;
			app.drive_notes++;
			ps5::log::stage("launcher: drives: %s", changes.c_str());
		}

		// The games' trophies: every set of the trophy folder, matched to the games just found (their TROPDIR, and the sets their title IDs
		// registered), for the interface. On the scan's thread: the console's file system can be slow. The job is stopped from the frame
		// loop ("Scan for games", a game starting), which waits for the thread: a stop is looked at before each set, and a read that was
		// stopped is not handed over (the interface keeps the sets it has).
		void read_trophies(program& app, const std::vector<shelf::game_entry>& games, const std::string& trophy_root, const std::atomic<bool>& cancel)
		{
			const auto start = clock::now();
			const std::map<std::string, shelf::trophy_set> sets = read_trophy_sets(trophy_root, &cancel);

			if (cancel.load())
			{
				ps5::log::info("LAUNCHER", "trophies: stopped after %zu set(s)", sets.size());
				return;
			}

			std::map<std::string, std::vector<shelf::trophy_set>> by_game = match_trophies(games, sets, ps5::trophies::remembered_sets());
			ps5::log::info("LAUNCHER", "trophies: %zu set(s), %zu game(s) with trophies, in %.2f s", sets.size(), by_game.size(),
				std::chrono::duration<double>(clock::now() - start).count());

			std::lock_guard lock(app.trophies.mutex);
			app.trophies.by_game = std::move(by_game);
			app.trophies.fresh = true;
		}

		// After 1.0: a look for updates on the home screen ended (packages_state). (AI-assisted)
		void note_updates_looked(program& app, const update_pass& pass)
		{
			std::lock_guard lock(app.packages.mutex);
			app.packages.no_update_server = pass.unreachable;

			if (!pass.stopped)
			{
				app.packages.updates_looked.insert(pass.looked_ids.begin(), pass.looked_ids.end());
				std::erase_if(app.packages.updates_left, [&](const std::string& id) { return pass.looked_ids.contains(id); });
			}
		}

		// The library is looked at again: first the new packages are installed (unless the person stopped that in this run), then the
		// games are found and shown, with their trophies, then (when `check_updates`, and the settings allow it) every game's updates are
		// fetched and installed, and the library is found again with them. A session after a game starts here too, so what the game
		// earned is read.
		//
		// PS5SX3 TB13: `by_person`: the person's "Scan for games". A big package (or update) waits for the PS5SX3 Helper (ps5_pkg_start.h): the
		// pass waits for it a few seconds with the panel saying so; when it does not answer, the pass the launcher starts by itself leaves the
		// package for later and says so, and the person's installs it with the title's own writes (and says that is slow).
		void start_scan(program& app, bool check_updates, bool by_person = false)
		{
			app.drives_seen = connected_drives();
			note_drives(app, app.drives_seen);

			// (TB14: not while the game data's drive is not connected, nor while the game data moves: they install into it)
			const bool game_data_ok = !app.gd.missing() && !app.gd.moving();
			const bool packages = app.cfg.install_packages && !app.packages_stopped && game_data_ok;
			const bool updates = check_updates && app.cfg.game_updates && app.state.setting("updates", "on") != "off" && !app.packages_stopped && game_data_ok;
			const std::string trophy_root = trophy_dir();
			app.packages.stop = false;

			// (TB13: the job's own copy of the settings: a job told to stop may still be ending while the shelf changes the folders)
			const settings cfg = app.cfg;

			// PS5SX3 TB18.1: the updates stop at the last version a game's frame-rate patch fits, unless the person turned its Recommended settings
			// off or chose a version for it: its options as they are now (the job's own copy, as the settings'), asked for on the job's thread.
			const frame_rate_source frame_rate = [states = app.state](const shelf::game_entry& game) { return frame_rate_facts_for(game, states.find(game.key)); };

			// After 1.0: the disc in the drive, when it is ready to be played from there. It is no game of the library, so nobody asked for its updates,
			// and it ran its own version for good: Battlefield 3 and Gran Turismo 5 hung or crashed in 15 of 24 such sessions in 1.0's reports. Its
			// updates are looked for here too, once a run, whatever the scan was started for (refresh_disc starts one for it). (AI-assisted)
			const bool more_updates = app.cfg.game_updates && app.state.setting("updates", "on") != "off" && !app.packages_stopped && game_data_ok;
			const shelf::disc_view& drive = app.disc.view();
			std::vector<shelf::game_entry> discs;
			shelf::game_entry disc;
			std::string why;

			if (drive.st == shelf::disc_view::state::ready && drive.from_disc && disc_game_of(drive.launch, drive.id, drive.title, disc, why))
			{
				discs.push_back(disc);
			}

			if (by_person)
			{
				std::lock_guard lock(app.packages.mutex);
				app.packages.updates_looked.clear();
				app.packages.no_update_server = false;
			}

			app.scan.start([&app, cfg, packages, updates, trophy_root, by_person, frame_rate, more_updates, discs](scanner::context& ctx)
			{
				if (by_person)
				{
					app.told.clear(); // (AI-assisted) who asks for the look again is told again what still stands in the way
				}

				const auto stop = [&]() { return ctx.cancel.load() || app.packages.stop.load() || ps5::platform::exit_requested(); };
				const auto report = [&](const package_progress& progress)
				{
					std::lock_guard lock(app.packages.mutex);
					app.packages.progress = progress;
				};
				const auto say = [&](const std::string& line, bool stopped)
				{
					std::lock_guard lock(app.packages.mutex);
					app.packages.progress = {};

					if (!line.empty())
					{
						app.packages.toasts.push_back(line);
					}

					app.packages.stopped_by_person |= stopped && app.packages.stop.load();
				};

#ifdef RPCS3_PLATFORM_PS5
				const fs::cache_writes storage; // whether a write of this job found the storage full (every job has such a scope: scanner::start)
#endif
				const auto say_no_room = [&](bool no_room)
				{
#ifdef RPCS3_PLATFORM_PS5
					no_room |= storage.full();
#endif

					if (no_room && app.told.insert("no-room").second)
					{
						ps5::log::warning("LAUNCHER", "the storage has no room for everything this look for games had to write");
						say(k_no_room, false);
					}
				};

				// Without the firmware a game ends at its first frame (RPCS3's on-screen fonts are the firmware's): the shelf says so instead.
				// (PS5SX3 TB16.2: a PS3 game's only, game_needs_firmware: a test program or homebrew starts without it.)
				const auto scan = [&](const std::set<std::string>& fresh_ids)
				{
					shelf::scan_report r;
					shelf::scan_config scan_cfg = make_scan_config(cfg);
					scan_cfg.fresh_ids = fresh_ids;
#ifdef RPCS3_PLATFORM_PS5
					// PS5SX3 TB16.5: what the scan writes (what it remembers of the games, their art, their settings files) is a cache:
					// on a full storage it is left out (fs::write_file says false), not "Verification failed" on this thread, which the
					// shelf then waited for for ever (a TB16.3 tester's console after GTA IV: "Launcher scan: Thread terminated ... errno=28").
					const fs::cache_writes full_storage_is_not_fatal;
#endif
					std::vector<shelf::game_entry> games = shelf::scan_games(scan_cfg, &r, &ctx.cancel);
					ps5::log::info("LAUNCHER", "scan: %zu game(s) (%zu read, %zu remembered, %zu rejected)%s in %.2f s", r.games, r.read, r.remembered, r.rejected,
						r.duplicates ? fmt::format(" (%zu found again through another path: listed once)", r.duplicates).c_str() : "", r.seconds);
					{
						std::lock_guard lock(app.packages.mutex);
						app.packages.unreadable_images = std::move(r.unreadable_images);
					}
#ifndef RPCS3_PS5_HOST
					// PS5SX3 TB18.1: a PS1 Classic runs in the PS3 firmware's PS1 emulator: without it, it says so (RPCS3 would say "did not boot:
					// Invalid file or folder"). Before the PS3 games' line, which one whose ID is a PSN title's (NPUJ00001) would get otherwise.
					for (shelf::game_entry& g : games)
					{
						if (g.problem.empty() && ps1_emulator_missing(g))
						{
							g.problem = shelf::k_problem_no_ps1_emulator;
						}
					}

					app.no_firmware = !firmware_installed() && !firmware_check_off();

					if (app.no_firmware)
					{
						for (shelf::game_entry& g : games)
						{
							if (g.problem.empty() && game_needs_firmware(g))
							{
								g.problem = firmware_problem(app);
							}
						}
					}
#endif

					// PS5SX3 TB13: a game whose install did not end (its folder holds part of it) is not offered as finished.
					if (packages)
					{
						const std::vector<std::string> unfinished = ps5::pkg::unfinished_installs();

						for (shelf::game_entry& g : games)
						{
							if (g.problem.empty() && g.kind == "Installed" && std::find(unfinished.begin(), unfinished.end(), g.title_id) != unfinished.end())
							{
								g.problem = k_unfinished_install;
							}
						}

						if (!unfinished.empty())
						{
							ps5::log::info("LAUNCHER", "scan: %zu game(s) whose installation did not end (shown as such until their package goes in)", unfinished.size());
						}
					}

					std::vector<std::string> ids;

					for (const shelf::game_entry& g : games)
					{
						ids.push_back(g.title_id);
					}

					keep_title_settings(ids, &ctx.cancel);
					return games;
				};

				// What a scan found goes to the loop, then the trophies of those games.
				const auto deliver = [&](const std::vector<shelf::game_entry>& games)
				{
					ctx.deliver(games);

					if (!ctx.cancel.load())
					{
						read_trophies(app, games, trophy_root, ctx.cancel);
					}
				};

				// PS5SX3 TB13: before a package the title would be slow to write (ps5_pkg_start.h), the PS5SX3 Helper: asked at once, then waited
				// for (the shelf started it just before; at most helper_wait_ms, then helper_recheck_ms for the next ones), with the panel saying so.
				bool helper_missed = false;
				bool told_title = false;
				const install_gate gate = [&](u64 bytes) -> bool
				{
					namespace start = ps5::pkg::start;

					if (!start::needs_helper(bytes))
					{
						return true;
					}

					std::string why;
					bool answers = cfg.disc_helper && ps5::install::helper_answers(0, stop, &why);

					if (!answers && cfg.disc_helper && !stop())
					{
						const u32 wait_ms = helper_missed ? start::helper_recheck_ms : start::helper_wait_ms;
						package_progress waiting;
						waiting.active = true;
						waiting.kicker = "STARTING THE PS5SX3 HELPER";
						waiting.title = "Starting the helper\xE2\x80\xA6";
						waiting.status = "Waiting for the PS5SX3 Helper\xE2\x80\xA6";
						waiting.note = "Packages are written by the PS5SX3 Helper, whose writes the PS5 does not slow down.";
						report(waiting);
						ps5::log::stage("packages: waiting for the PS5SX3 Helper (at most %.1f s) before a package of %llu MiB", wait_ms / 1000.0,
							static_cast<unsigned long long>(bytes >> 20));
						const auto t0 = clock::now();
						answers = ps5::install::helper_answers(wait_ms, stop, &why);
						report(package_progress{});
						ps5::log::info("PKG", "the PS5SX3 Helper %s after %.1f s%s%s", answers ? "answered" : "did not answer",
							std::chrono::duration<double>(clock::now() - t0).count(), answers ? "" : ": ", answers ? "" : why.c_str());
					}
					else if (!cfg.disc_helper)
					{
						why = "ps5.yml's Disc Helper is false";
					}

					helper_missed = !answers;

					if (stop())
					{
						return false; // (the pass ends as stopped)
					}

					switch (start::decide({by_person, answers, bytes}))
					{
					case start::verdict::install:
						return true;
					case start::verdict::install_title:
						ps5::log::warning("PKG", "a package of %llu MiB is installed with the title's own writes (Scan for games; the PS5SX3 Helper: %s)",
							static_cast<unsigned long long>(bytes >> 20), why.c_str());

						if (!told_title)
						{
							told_title = true;
							std::lock_guard lock(app.packages.mutex);
							app.packages.toasts.push_back("The PS5SX3 Helper did not start: the package is installed with PS5SX3's own writes, which the PS5 slows down after the first GB or so");
						}

						return true;
					case start::verdict::pending:
						ps5::log::info("PKG", "a package of %llu MiB waits: the PS5SX3 Helper does not answer (%s), and the pass was not the person's",
							static_cast<unsigned long long>(bytes >> 20), why.c_str());
						return false;
					}

					return false;
				};

				std::set<std::string> changed;
				keep_title_patches(); // (first: packages can take minutes)

				// An update that the last run was closed in: the game is as it was before it, before the first look for games. Once: later in this
				// run such a record can be that of an install that is still going on.
				if (static bool s_cuts = false; !std::exchange(s_cuts, true))
				{
					versions_after_cuts();
				}

				if (packages)
				{
					// PS5SX3 TB18.1: the library, for the pass to see whether a disc game's disc carries data of its own (its updates and DLC then
					// wait for its first start): asked for only when one never started has an update or DLC to go in. What this scan reads it
					// remembers, so the scan after the pass reads nothing of it again. (And for an update in a folder of a game with a frame-rate
					// patch of some versions only: its own version, frame_rate.)
					const library_source library = [&]() { return scan({}); };
					const package_pass pass = install_new_packages(cfg, stop, report, app.told, gate, library, frame_rate);
					say(pass.summary, pass.stopped);
					say_no_room(pass.no_room);
					app.bad_pup = pass.bad_pup;
					changed = pass.installed_ids;
				}

				std::vector<shelf::game_entry> games = scan(changed);
				deliver(games);

				if (updates && !stop())
				{
					const update_pass pass = update_games(games, stop, report, app.told, gate, frame_rate);
					say(pass.summary, pass.stopped);
					say_no_room(pass.no_room);
					app.updates_done = !pass.stopped; // PS5SX3 TB23 (update_game_now)

					if (pass.installed && !ctx.cancel.load())
					{
						deliver(scan(pass.updated_ids));
					}

					note_updates_looked(app, pass);
				}

				// After 1.0: the updates of the disc in the drive, and those a start left for the home screen (AI-assisted)
				if (more_updates && !stop())
				{
					std::vector<shelf::game_entry> rest;
					bool no_server = false;
					{
						std::lock_guard lock(app.packages.mutex);
						const auto left = [&](const shelf::game_entry& g) { return app.packages.updates_left.contains(g.title_id); };
						const auto open = [&](const shelf::game_entry& g) { return left(g) || !app.packages.updates_looked.contains(g.title_id); };
						std::copy_if(discs.begin(), discs.end(), std::back_inserter(rest), open);
						std::copy_if(games.begin(), games.end(), std::back_inserter(rest), left);
						no_server = app.packages.no_update_server;
					}

					if (!rest.empty() && !no_server)
					{
						const update_pass pass = update_games(rest, stop, report, app.told, gate, frame_rate);
						say(pass.summary, pass.stopped);

						if (pass.installed && !ctx.cancel.load())
						{
							deliver(scan(pass.updated_ids));
						}

						note_updates_looked(app, pass);
					}
				}

				// PS5SX3 TB13: what stopped installs left (moved aside in one rename), deleted a file at a time until this job is told to stop.
				if (packages && !ctx.cancel.load())
				{
					ps5::pkg::empty_partials([&]() { return ctx.cancel.load() || ps5::platform::exit_requested(); });
					drop_old_downloads();
				}
			});
		}

		// PS5SX3 TB15.3: Game version's change (ps5_launcher_versions.h) on the scan's job: its downloads and installs show on the install panel (Circle
		// stops them, as a package's), the end is handed to the loop (program::version_change), which says it and looks at the library again. A big
		// update waits for the PS5SX3 Helper as the person's own Scan for games does (ps5_pkg_start.h): with the title's writes when it does not answer.
		void start_version_change(program& app, const shelf::version_facts& facts, const shelf::version_row& row)
		{
			app.packages.stop = false;
			const settings cfg = app.cfg;

			app.scan.start([&app, cfg, facts, row](scanner::context& ctx)
			{
				const auto stop = [&]() { return ctx.cancel.load() || app.packages.stop.load() || ps5::platform::exit_requested(); };
				const auto report = [&](const package_progress& progress)
				{
					std::lock_guard lock(app.packages.mutex);
					app.packages.progress = progress;
				};
				const install_gate gate = [&](u64 bytes) -> bool
				{
					namespace start = ps5::pkg::start;

					if (!start::needs_helper(bytes))
					{
						return true;
					}

					std::string why;
					const bool answers = cfg.disc_helper && ps5::install::helper_answers(start::helper_wait_ms, stop, &why);

					if (!answers)
					{
						ps5::log::warning("VER", "an update of %llu MiB is installed with the title's own writes (the PS5SX3 Helper: %s)",
							static_cast<unsigned long long>(bytes >> 20), cfg.disc_helper ? why.c_str() : "ps5.yml's Disc Helper is false");
					}

					return !stop() && start::decide({true, answers, bytes}) != start::verdict::pending;
				};

				const version_switch_result r = switch_game_version(facts, row, stop, report, gate);

				{
					std::lock_guard lock(app.packages.mutex);
					app.packages.progress = {};
				}

				std::lock_guard lock(app.version_change.mutex);
				app.version_change.done = true;
				app.version_change.result = r;
				app.version_change.title = facts.title;
			});
		}

		// Before a game: how its trophies are announced (Settings, "Trophy pop-ups": the words of ps5::trophies::parse_popups; ps5.yml's
		// "Trophy Popups" while it is not set), in the menu's language.
		void apply_trophy_settings(program& app, shelf::lang language)
		{
			const char* yml = ps5::trophies::popups_name(app.yml_popups);
			const std::string word = app.state.setting("trophy_popups", yml);
			ps5::trophies::popups popups = app.yml_popups;

			if (!ps5::trophies::parse_popups(word, popups) && !app.told_popups)
			{
				app.told_popups = true;
				ps5::log::warning("LAUNCHER", "the trophy_popups setting is \"%s\", not system, overlay, both or off: %s (ps5.yml)", word.c_str(), yml);
			}

			ps5::trophies::set_popups(popups);
			ps5::trophies::set_language(language);
		}

		// PS5SX3 TB11 (the owner): before a game, whether it gets the in-game overlay (Settings > Display Settings > "In-game overlay": On, the
		// default, or Off; ps5/video/ps5_hud.h). Any other word is On.
		// PS5SX3 TB21 (AI-assisted; the owner: "can we also add button mapping in the xmb? that works for all games or per game?"): the shelf's
		// Button Mapping as the input configurations RPCS3 reads at the game's boot (shelf/shelf_padmap.h): every game's map as
		// config/input_configs/global/Default.yml; for a game with a map of its own, every game's with the game's over it as
		// config/input_configs/<title ID>/Default.yml (RPCS3 reads that one instead of the global one). Files the launcher wrote start with
		// shelf::padmap::k_marker; one without it is the person's own and is left as it is (logged: the shelf's map does not reach that game).
		void apply_button_mapping(const program& app, const hooks& h, const shelf::game_entry& game)
		{
			namespace pm = shelf::padmap;
			const pm::map every = pm::from_text(app.state.setting(pm::k_setting, ""));
			pm::map own;
			bool has_own = false;

			if (const shelf::game_state* st = app.state.find(game.key))
			{
				if (const auto it = st->options.find(pm::k_setting); it != st->options.end())
				{
					own = pm::from_text(it->second, true);
					has_own = !own.empty();
				}
			}

			const std::string dir = fs::get_config_dir(true) + "input_configs/";

			const auto place = [&](const std::string& path, bool wanted, const pm::map& m, const char* what)
			{
				const fs::file file(path);
				const bool exists = static_cast<bool>(file) || fs::is_file(path);
				const std::string now = file && file.size() < (1u << 20) ? file.to_string() : std::string();
				const std::string text = wanted ? pm::input_config_text(m, what) : std::string();
				const pm::file_step step = pm::decide(exists, now, wanted, text);

				switch (step)
				{
				case pm::file_step::keep:
					break;
				case pm::file_step::write:
				{
					fs::create_path(fs::get_parent_dir(path));
					const bool ok = fs::write_file(path + ".tmp", fs::rewrite, text.data(), text.size()) && fs::rename(path + ".tmp", path, true);
					ps5::log::info("LAUNCHER", "button mapping: %s %s %s (%s)", what, ok ? "written to" : "could not be written to", path.c_str(), pm::to_text(m).c_str());
					break;
				}
				case pm::file_step::remove:
					ps5::log::info("LAUNCHER", "button mapping: %s none: %s %s", what, path.c_str(), fs::remove_file(path) ? "removed" : "could not be removed");
					break;
				case pm::file_step::theirs:
					if (wanted)
					{
						ps5::log::warning("LAUNCHER", "button mapping: %s not applied: %s is a file of your own (no launcher mark), RPCS3 reads it as it is", what, path.c_str());
					}
					break;
				}

				return step;
			};

			const pm::file_step global_step = place(dir + "global/Default.yml", pm::changes(every), every, "every game's map");
			pm::file_step game_step = pm::file_step::keep;
			pm::map game_map = every;

			if (shelf::standard_title_id(game.title_id))
			{
				const pm::map both = pm::over(every, own);
				// (a game's map that puts every button back still needs its file: without one RPCS3 reads the global one)
				game_step = place(dir + game.title_id + "/Default.yml", has_own && (pm::changes(both) || pm::changes(every)), both, "this game's map");

				if (has_own)
				{
					game_map = both;
				}
			}

			// PS5SX3 TB23 (#bugs, 2026-11-15: the USB guitar did not follow the map): the USB pads get the map the DualSense players get
			// (ps5_usb_pad_handler applies it to the players it gives them), none where RPCS3 reads a file of the person's own
			if (h.set_usb_button_map)
			{
				const bool theirs = game_step == pm::file_step::theirs || (!has_own && global_step == pm::file_step::theirs);
				std::vector<std::pair<std::string, std::string>> pairs = theirs ? std::vector<std::pair<std::string, std::string>>{} : pm::usb_pairs(game_map);

				if (!pairs.empty())
				{
					std::string text;

					for (const auto& [key, button] : pairs)
					{
						text += (text.empty() ? "" : ", ") + key + " <- " + button;
					}

					ps5::log::info("LAUNCHER", "button mapping for the USB pads: %s", text.c_str());
				}

				h.set_usb_button_map(std::move(pairs));
			}
		}

		// PS5SX3 TB23 (AI-assisted): before a game folder's boot, the empty folder its disc has and needs when the folder lost it (copy tools
		// leave empty folders out; ps5_title_quirks.h disc_empty_dir: Assassin's Creed's ASSASSIN_ISO, Prince of Persia's POP0_ISO). A disc image
		// keeps its own.
		void ensure_disc_empty_dir(const shelf::game_entry& game)
		{
			const std::string_view rel = ps5::quirks::disc_empty_dir(game.title_id);

			if (rel.empty() || game.kind != "Game folder")
			{
				return;
			}

			std::string base = game.path;

			if (!base.ends_with('/'))
			{
				base += '/';
			}

			// (the folder RPCS3 boots: a disc's top, with PS3_GAME/ in it, or PS3_GAME itself)
			std::string dir = base + std::string(rel);

			if (!fs::is_dir(base + "PS3_GAME") && fs::is_dir(base + "USRDIR") && rel.starts_with("PS3_GAME/"))
			{
				dir = base + std::string(rel.substr(9));
			}

			if (fs::is_dir(dir))
			{
				return;
			}

			const bool ok = fs::create_path(dir);
			ps5::log::info("LAUNCHER", "%s: the empty folder %s its disc has was not in the game folder (a copy left it out): %s", game.title_id.c_str(),
				dir.c_str(), ok ? "made" : "could not be made (the game may end before its first frame)");
		}

		// PS5SX3 TB23 (AI-assisted; a tester via the owner, 2026-11-21: games did not update until after a first boot, so their modules were
		// compiled twice): the scan's update pass stops when a game starts (app.scan.stop), so a game started before the pass reached it booted
		// at its old version. The game about to start gets its update pass now, with the same rules (a version chosen in Game version, the
		// frame-rate patch's hold, a disc game's own data first, Settings' Game updates); and a disc game's first start gets it right after
		// its disc's own data went in, or was looked for (in_boot: Emu::Load through ps5_boot_update.h), before anything compiles. After 1.0: a start
		// that just installed gigabytes of that data (own_data) waits for all of them, any other one only for what is in within a minute. (AI-assisted)
		void update_game_now(program& app, const shelf::game_entry& game, bool in_boot, bool own_data = false)
		{
			const bool game_data_ok = !app.gd.missing() && !app.gd.moving();

			if (!app.cfg.game_updates || app.state.setting("updates", "on") == "off" || app.packages_stopped || !game_data_ok ||
				game.title_id.size() != 9 || shelf::is_ps1_classic(game))
			{
				if (in_boot)
				{
					ps5::log::info("UPD", "%s: at its first start from the disc its updates are not looked for (%s)", game.title_id.c_str(),
						app.packages_stopped ? "installing was stopped" : "Settings > Game updates, or the game data's place");
				}

				return;
			}

			const frame_rate_source frame_rate = [&app](const shelf::game_entry& g) { return frame_rate_facts_for(g, app.state.find(g.key)); };
			// After 1.0: the screen is black meanwhile. A server that says nothing is waited for 5 s and no longer, the one with the lists and then the one
			// with the packages (1.0's games stood here for up to 36 s; of 107 lists that came, all but one were there in 3 s). (AI-assisted)
			const auto t0 = std::chrono::steady_clock::now();
			auto asked = t0;
			bool silent = true; // nothing has come of the server asked last
			bool gave_up = false;
			const auto stop = [&]()
			{
				gave_up = gave_up || (silent && std::chrono::steady_clock::now() - asked > std::chrono::seconds(5));
				return gave_up || app.packages.stop.load() || ps5::platform::exit_requested();
			};
			double next_notice = 0.0;
			const auto report = [&](const package_progress& progress)
			{
				const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
				silent = silent && progress.permille == 0 && progress.kicker.starts_with("DOWNLOADING") && progress.status.starts_with("Downloading");

				// The launcher's display is let go of by now: what the black screen waits for, then once a minute how far it is (as for a disc's
				// own data: ps5_install_writer.h, disc_install_notices)
				if (progress.kicker.starts_with("DOWNLOADING") && secs >= next_notice)
				{
					ps5::platform::notify(next_notice == 0.0 ? "RPCS3: " + game.title + ": its update is downloaded before it starts (the screen stays black until it is in)"
						: fmt::format("RPCS3: %s: update %d of %d is %d%% downloaded after %.0f min (the screen stays black until it is in)", game.title,
							progress.index, progress.count, progress.permille / 10, secs / 60.0));
					next_notice = secs + 60.0;
				}
			};
			const install_gate gate = [&](u64 bytes) -> bool
			{
				namespace start = ps5::pkg::start;
				silent = false; // (the list came; the wait for the PS5SX3 Helper has its own end)
				const struct ask_next { decltype(silent)& s; decltype(asked)& at; ~ask_next() { s = true; at = std::chrono::steady_clock::now(); } } then{silent, asked};

				if (!start::needs_helper(bytes))
				{
					return true;
				}

				std::string why;
				const bool answers = app.cfg.disc_helper && ps5::install::helper_answers(start::helper_wait_ms, stop, &why);
				return start::decide({true, answers, bytes}) != start::verdict::pending; // (the person's start: the title's writes if need be)
			};

#ifdef RPCS3_PLATFORM_PS5
			const fs::cache_writes full_storage_is_not_fatal; // (AI-assisted) as in the scan's jobs: the game starts without the update then
#endif
			std::set<std::string> told; // (nothing is shown here: the home screen says what does not come in)
			const update_pass pass = update_games({game}, stop, report, told, gate, frame_rate, !own_data);
			ps5::log::info("UPD", "%s %s: %s (%.1f s)", own_data ? "after its disc's own data, before its executable," :
				in_boot ? "at its first start from the disc, before its executable," : "before its start,",
				game.title_id.c_str(), gave_up && !pass.installed ? "no answer from Sony's update server: it starts at the version it has" : pass.summary.empty() ? "nothing to do" : pass.summary.c_str(),
				std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());

			if (pass.installed)
			{
				ps5::platform::notify("RPCS3: " + game.title + ": its update is in before it starts");
			}

			// After 1.0: no start of this run waits for it again, and what did not come in comes in on the home screen. A start fetched everything
			// before: 567 MB on a black screen, and the log of that console ends in it. (AI-assisted)
			if (pass.left_bytes)
			{
				ps5::platform::notify(fmt::format("RPCS3: %s starts without its update (%s): PS5SX3 gets it on its home screen", game.title, shelf::format_size(pass.left_bytes)));
			}

			std::lock_guard lock(app.packages.mutex);
			app.packages.updates_looked.insert(pass.looked_ids.begin(), pass.looked_ids.end());

			if (pass.left_bytes || pass.failed || pass.unreachable || pass.stopped)
			{
				app.packages.updates_left.insert(game.title_id);
			}
		}

		void apply_hud_setting(const program& app)
		{
			const bool on = app.state.setting("hud", "on") != "off";
			ps5_hud_set_player_choice(on);

			if (!on)
			{
				ps5::log::info("LAUNCHER", "in-game overlay: off (Settings): no FPS and RES box forced");
			}
		}

		// The frame generation row's default (what a game gets while the row is not set): ps5.yml's "Frame Generation" when it sets it, else
		// Auto (TB8, ps5_launcher_framegen.h).
		std::string frame_generation_default(const program& app)
		{
			return app.cfg.frame_generation ? (*app.cfg.frame_generation ? "on" : "off") : "auto";
		}

		// Before a game: whether it gets frame generation (Settings > Display > "Frame generation": Auto, On or Off). TB8: Auto decides by the display's
		// refresh rate and ps5.yml's "Frame Generation Auto Off" (the title ships the list), and the log says why. PS5SX3 TB17.4: the game's own
		// row of Game Settings ("Frame generation", opt.frame_gen) wins over all of them.
		// PS5SX3 TB17.7: except for a game ps5.yml's "Frame Generation Off Required" lists (its frames stop with it): off whatever is chosen.
		// PS5SX3 TB18: and below 100 Hz for a game "Frame Generation Off Required Below 100 Hz" lists (there it runs at half speed with it).
		void apply_frame_generation(const program& app, const hooks& h, double refresh_hz, const shelf::game_entry& game)
		{
			const shelf::game_state* st = app.state.find(game.key);
			const auto game_option = [&](const char* id) -> std::string
			{
				if (!st)
				{
					return {};
				}

				const auto it = st->options.find(id);
				return it == st->options.end() ? std::string() : it->second;
			};

			const std::string chosen = app.state.setting("frame_gen", std::string()); // (empty: the row is not set)
			const std::string word = chosen.empty() ? frame_generation_default(app) : chosen;
			const framegen_decision d = decide_game_frame_generation(game_option("frame_gen"), word, chosen.empty() && app.cfg.frame_generation.has_value(),
				refresh_hz, game.title_id, app.cfg.frame_generation_auto_off, app.cfg.have_auto_off, app.cfg.frame_generation_off_required,
				app.cfg.frame_generation_off_below_100hz, app.cfg.frame_generation_auto_on);

			if (h.set_frame_generation)
			{
				h.set_frame_generation(d.on, d.auto_may_change, d.chosen);
			}

			// TB18: Auto at a display below 100 Hz starts it off and decides in the run (ps5_launcher_framegen.h, auto_judge); a person's On too
			ps5::log::info("LAUNCHER", "frame generation for this game: %s (%s)%s", d.on ? "on" : d.auto_may_change ? "off at the start" : "off", d.reason.c_str(),
				h.set_frame_generation ? "" : " (no renderer with it here)");

			// PS5SX3 clean-licence build (2026-12-03, AI-assisted): FSR3 is the only method. A method an earlier build saved (the game's own row, Settings >
			// Display's row, ps5.yml's "Frame Generation Method") that is not FSR3, MihawkGen or Lossless Scaling, is reported, and FSR3 runs.
			const framegen_method_decision m = decide_frame_generation_method(game_option("frame_gen_method"), app.state.setting("frame_gen_method", std::string()),
				app.cfg.frame_generation_method);

			if (m.method != "fsr3")
			{
				ps5::log::warning("LAUNCHER", "frame generation method \"%s\" (%s) is not in this build: FSR3", m.method.c_str(), m.source.c_str());
			}
		}

		// PS5SX3 TB19: before a game, whether its main PPU thread gets a CPU of its own (ps5_launcher_switches.h): the game's row in Game Settings
		// ("Dedicated PPU core", opt.ppu_core), else ps5.yml's Dedicated PPU Core, else Settings > Display Settings' row, else ps5.yml's Dedicated PPU
		// Core Games. The program applies it once the game has booted, and a game with Title Steps of its own keeps those (its log says so).
		void apply_dedicated_ppu_core(const program& app, const hooks& h, const shelf::game_entry& game)
		{
			const shelf::game_state* st = app.state.find(game.key);
			std::string game_choice; // (empty: Game default)

			if (const auto it = st ? st->options.find("ppu_core") : std::map<std::string, std::string>::const_iterator{}; st && it != st->options.end())
			{
				game_choice = it->second;
			}
			const switch_decision d = decide_dedicated_ppu_core(game_choice, app.cfg.dedicated_ppu_core, app.state.setting("ppu_core", std::string()), game.title_id,
				app.cfg.dedicated_ppu_core_games);

			if (h.set_dedicated_ppu_core)
			{
				h.set_dedicated_ppu_core(d);
			}

			ps5::log::info("LAUNCHER", "dedicated PPU core for this game: %s (%s)%s", d.on ? "wanted" : "off", d.source.c_str(),
				d.on ? "; applied once the game has booted, unless it has Title Steps of its own" : "");
		}

		// PS5SX3 TB19: before a game (after its configuration file is written), RPCS3's Multithreaded RSX for it (ps5_launcher_switches.h): the
		// game's row in Game Settings ("Multithreaded RSX", opt.mtrsx), else ps5.yml's Multithreaded RSX, else Settings > Display Settings' row,
		// else ps5.yml's Multithreaded RSX Games; but a configuration file of the game's that sets it (the one RPCS3 reads: <game path>.yml or
		// config_<ID>.yml, the person's own or the launcher's with the title's game_configs in it) wins, and the log says so.
		void apply_multithreaded_rsx(const program& app, const shelf::game_entry& game)
		{
			const shelf::game_state* st = app.state.find(game.key);
			std::string game_choice; // (empty: Game default)

			if (st)
			{
				if (const auto it = st->options.find("mtrsx"); it != st->options.end())
				{
					game_choice = it->second;
				}
			}

			const switch_decision d = decide_multithreaded_rsx(game_choice, app.cfg.multithreaded_rsx, app.state.setting("mtrsx", std::string()), game.title_id,
				app.cfg.multithreaded_rsx_games);
			std::optional<bool> file_value;
			std::string file_path;

			for (const std::string& path : shelf::game_config_paths(custom_config_dir(), game.title_id, game.path))
			{
				const fs::file file = path.empty() ? fs::file() : fs::file(path);
				const std::string text = file ? file.to_string() : std::string();

				if (!file || ps5::config::blank_config_text(text))
				{
					continue; // (RPCS3 reads the first file that is there and not empty)
				}

				if (bool value = false; ps5::mtrsx::sets_multithreaded_rsx(text, value))
				{
					file_value = value;
					file_path = path;
				}

				break;
			}

			const mtrsx_run run = finish_multithreaded_rsx(d, file_value, file_path);
			ps5::mtrsx::set_wanted(run.set, run.on, run.from);
			ps5::log::info("LAUNCHER", "multithreaded RSX for this game: %s (%s)", run.on ? "on" : "off", run.from.c_str());
		}

		// PS5SX3 TB8: before a game, the language it is told the PS3 is set to (Settings > System Settings > "Game language"; "Same as the console"
		// follows the PS5's system language, shelf::decide_game_language). Handed to RPCS3's configuration for the boot (ps5_game_language.h);
		// ps5.yml's System: Language and the game's own configuration file win over it, and the log says so.
		void apply_game_language(const program& app, const shelf::game_entry& game)
		{
			const std::string setting = app.state.setting("game_lang", "system");
			// PS5SX3 TB18.10: a console language the game does not list in its PARAM.SFO (TITLE_xx) is English instead, as on a PS3. (A disc played
			// from the drive is not read: its image's device is made after this, by discplay::begin; its language is kept.)
			const std::optional<uint32_t> titled = ps5::discplay::is_image_path(game.path) ? std::nullopt : shelf::title_languages(game.path);
			const shelf::game_language decided = shelf::for_game(shelf::for_game_languages(shelf::decide_game_language(setting, console_system_language()),
				setting, game.title_id, titled), game.title_id); // TB14.1
			const std::string name = ps5::gamelang::language_name(decided.cell);
			ps5::gamelang::set_wanted(decided.cell);
			std::string value;

			if (ps5::gamelang::ps5_yml_language(value))
			{
				ps5::log::info("LAUNCHER", "game language: %s, from ps5.yml (System: Language); the shelf's Game language (%s: %s) is not used", value.c_str(),
					name.c_str(), decided.why.c_str());
				return;
			}

			// The game's own configuration: RPCS3 reads <game path>.yml, else config/custom_configs/config_<ID>.yml (the first that reads; a file the
			// launcher wrote never sets the language).
			for (const std::string& path : shelf::game_config_paths(custom_config_dir(), game.title_id, game.path))
			{
				const fs::file file = path.empty() ? fs::file() : fs::file(path);

				const std::string text = file ? file.to_string() : std::string();

				if (!file || ps5::config::blank_config_text(text)) // PS5SX3 TB19: an empty file is skipped, as the boot skips it
				{
					continue;
				}

				if (ps5::gamelang::sets_language(text, value))
				{
					ps5::log::info("LAUNCHER", "game language: %s, from the game's own configuration %s (System: Language); the shelf's Game language (%s: %s) is not used",
						value.c_str(), path.c_str(), name.c_str(), decided.why.c_str());
					return;
				}

				break;
			}

			ps5::log::info("LAUNCHER", "game language: %s (%s)", name.c_str(), decided.why.c_str());
		}

		void apply_display_setting(const shelf::user_state& state, display& disp)
		{
			const std::string hz = state.setting("display_hz", "auto");
			disp.set_preferred_refresh(hz == "60" ? 60.0 : hz == "120" ? 120.0 : 0.0);
		}

		void save_state(program& app, bool force)
		{
			if (app.state.dirty() && (force || clock::now() - app.last_save >= 5s))
			{
				app.state.save(state_file());
				app.last_save = clock::now();
			}
		}

		// The launcher ends, and the title with it. After 1.0: what still works in the background is told at once (all of it looks at
		// exit_requested()). It was told one after the other, as the program's parts go, and each was waited for: a look for updates held the title for
		// seconds with no picture, and a scan that waited behind it even began to install a package. All 12 of 1.0's reports with such a wait end in
		// it: the person closed the title. What does not hear it (RPCN's sign-in at a server that does not answer, the walk over the game data) is left
		// behind after a moment; a deletion, a move of the game data and a change of an installed game's files (game_files_change) are still waited for.
		// (AI-assisted)
		void leave(const program& app)
		{
			ps5::platform::request_exit();

			if (any_game_running() || app.uninstall.deleting() || app.caches.clearing() || app.gd.busy())
			{
				return;
			}

			pthread_t thread{};

			if (::pthread_create(&thread, nullptr, [](void*) -> void*
			{
				std::this_thread::sleep_for(5s);

				while (game_files_change::any())
				{
					std::this_thread::sleep_for(100ms);
				}

				ps5::log::warning("LAUNCHER", "the title leaves without what still works in the background (the \"is too sleepy\" lines name it)");
				ps5::platform::exit_title(0);
			}, nullptr) == 0)
			{
				::pthread_detach(thread);
			}
		}

		session_result run_session(display& disp, program& app)
		{
			session_result result;

			shelf::art_cache art(disp.renderer(), true);
			shelf::ui ui(art, app.state);

			ui.set_clock_offset(console_clock_offset());
			ui.set_clock_12h(console_clock_is_12h());
			const int console_language = console_system_language();
			const shelf::lang console_lang = shelf::lang_of_console(console_language);
			ui.set_console_language(console_lang);
			ui.set_scripts(app.cyrillic, app.greek);
			ui.set_setting_default("trophy_popups", ps5::trophies::popups_name(app.yml_popups));
			ui.set_setting_default("game_notifications", app.cfg.game_notifications ? "on" : "off");
			ui.set_setting_default("frame_gen", frame_generation_default(app));
			// PS5SX3 TB19: ps5.yml's Dedicated PPU Core, when it sets it, is what every game gets (it wins over the row): the row shows it
			if (app.cfg.dedicated_ppu_core)
			{
				ui.set_setting_default("ppu_core", *app.cfg.dedicated_ppu_core ? "on" : "off");
			}

			if (app.cfg.multithreaded_rsx)
			{
				ui.set_setting_default("mtrsx", *app.cfg.multithreaded_rsx ? "on" : "off");
			}
			// (English: 1 or 18; another the menu does not have is named by its id)
			const std::string console_words = console_lang != shelf::lang::en || console_language == 1 || console_language == 18 ? std::string(shelf::lang_english(console_lang))
				: fmt::format("one the menu does not have (%d)", console_language);
			ps5::log::info("LAUNCHER", "menu language: %s (setting \"%s\"; the console's language is %s)", shelf::lang_english(ui.language()),
				app.state.setting("language", "system").c_str(), console_words.c_str());
			ui.set_about({
				{"Version", fmt::format("RPCS3 %s (PS5), %s", rpcs3::get_verbose_version(), PS5SX3_TEST_BUILD_LABEL)},
				// One row each: a long row is cut to the card's width, and the last name went with it.
				{"Credits", PS5SX3_CREDIT_1},
				{"Credits", PS5SX3_CREDIT_2},
				{"Credits", PS5SX3_CREDIT_3},
				{"Credits", PS5SX3_CREDIT_4},
				{"Discord", PS5SX3_DISCORD_MARK_TEXT},
				{"Display", disp.describe()},
				{"Games", game_folders(app.cfg).empty() ? ps5::paths::games_dir() : game_folders(app.cfg).front()},
				{"Files", ps5::paths::root()},
			});
			// TB10: Settings > System Update: this build, and a newer one an earlier look found.
			ui.set_this_build(ps5::selfupdate::this_build());

			if (app.update_known)
			{
				ui.set_update_known(ps5::selfupdate::display_name(app.update.latest), app.update.latest.notes);
			}

			// The account page's fields. The NPID is read as it is: get_npid() would make up a random one and write rpcn.yml when there is
			// none, at every start of a console that never set an account. PS5SX3 TB19.7: and the DNS server, config.yml's.
			g_cfg_rpcn.load();
			ui.set_rpcn_account(g_cfg_rpcn.get_host(), g_cfg_rpcn.npid.to_string(), !g_cfg_rpcn.get_password().empty(), g_cfg_rpcn.get_token(),
				saved_dns_server(), saved_secondary_dns_server());

			{
				std::vector<std::string> places = game_folders(app.cfg);
				places.resize(std::min<size_t>(places.size(), 4));
				ui.set_places(places);
			}

			// TB8: the Game folders page (Settings > Library Settings) and its picker, which looks at the console's storage.
			ui.set_game_folders(folder_page(app));
#ifdef RPCS3_PS5_HOST
			// The host harness: the console's storage (its /data and drives) is a folder of the test's when PS5_HOST_STORAGE names one (its data/,
			// mnt/usb0/, ...), the places named by their real paths, so that a folder picked there is one the scan finds.
			{
				const char* storage = std::getenv("PS5_HOST_STORAGE");
				const std::string root = storage ? storage : "";
				ui.set_folder_provider([root](const std::string& dir)
				{
					shelf::folder_listing listing = shelf::look_at(dir, dir.empty() ? root : std::string());

					for (shelf::storage_place& place : listing.places)
					{
						place.path = root + place.path;
					}

					return listing;
				});
			}
#else
			ui.set_folder_provider([](const std::string& dir) { return shelf::look_at(dir); });
#endif

			// PS5SX3 TB14: Settings > Library Settings > Game data location: the places (looked at when the card opens), and the place in use.
			ui.set_game_data_provider([&app]() { return app.gd.view(); });
			ui.set_game_data_now(app.gd.now(), app.gd.missing());
			app.gd.measure();

			if (!app.gd_said)
			{
				app.gd_said = true;

				if (app.gd.missing())
				{
					ui.show_toast(localized_line(ui.language(), app.gd.missing_text()), 9.0f);
				}
				else if (app.gd.start_pending())
				{
					ui.show_toast(localized_line(ui.language(), "A move of the game data did not finish: Settings > Library Settings > Game data location goes on with it."), 8.0f);
				}
			}

			// TB8: a game's Patches page (Triangle's column): its patches as it will boot, a change written to patch_config.yml at once.
			ui.set_patch_provider([&app](const shelf::game_entry& game) { return game_patches_page(game, app.state.find(game.key)); },
				[](const shelf::game_entry& game, int index, bool on, std::string& error) { return switch_game_patch(game, index, on, error); });

			mark_own_configs(app.games);
			mark_versions(app.games); // (PS5SX3 TB15.3)
			mark_game_data(app.games, app.gd.missing(), app.gd.missing_text());
			ui.set_games(&app.games);
			ui.set_library_provider([](const shelf::game_entry& game, bool recommended_on) { return firmware_libraries_for(game, recommended_on); }); // the options sheet's "Firmware libraries"
			ui.set_defaults_provider([](const shelf::game_entry& game, const shelf::game_state* state) { return decide_game_defaults(game, state).info; }); // and its line about the recommended settings
			ui.set_scanning(app.scan.busy());

			// PS5SX3 TB10: the PS3 disc in the drive, the Game column's first item while the PS5SX3 Helper says there is one (ps5_launcher_disc.h). Its
			// game is an index in the library: given again whenever the library is.
			app.have_disc_pick = false;
			const auto refresh_disc = [&]()
			{
				shelf::disc_view disc;
				apply_disc_insert(app); // (TB15.2: the setting changed on the Library Settings page: the helper sees it within 2 s)
				app.disc.poll(app.games, disc);
				const shelf::disc_view& now = app.disc.view();
				const std::string said = fmt::format("%s %s %s %s %d %s %d", shelf::disc_state_name(now.st), now.id, now.error, now.launch, now.game, now.mode, now.copied ? 1 : 0);

				if (said != app.disc_said)
				{
					app.disc_said = said;
					// (PS5SX3 TB18.1: and what this time does: the helper's mode=, and whether a finished copy is there)
					ps5::log::info("LAUNCHER", "the disc in the drive: %s%s%s%s%s%s%s", shelf::disc_state_name(now.st), now.title.empty() ? "" : fmt::format(", \"%s\" (%s)", now.title, now.id).c_str(),
						now.error.empty() ? "" : ", ", now.error.c_str(), now.st == shelf::disc_view::state::ready ? fmt::format(", %s", now.launch).c_str() : "",
						now.st == shelf::disc_view::state::ready ? (now.game >= 0 ? " (in the library)" : " (not in the library yet)") : "",
						now.mode.empty() ? "" : fmt::format("; this time: %s%s", now.mode == "play" ? "from the disc" : "copy", now.copied ? ", a finished copy there" : "").c_str());

					if (!now.id.empty())
					{
						keep_title_settings({now.id}); // (its game may not be in the library)
					}
				}

				ui.set_disc(now);

				// A copy that is ready and not in the library yet: the library is looked at again (once for it).
				// (After 1.0: and once for each disc that is played from the drive, whose `launch` is always the same: for its updates)
				const std::string ready_disc = now.from_disc ? now.launch + " " + now.id : now.launch;

				if (now.st == shelf::disc_view::state::ready && now.game < 0 && app.disc_scanned_for != ready_disc && !app.scan.busy())
				{
					app.disc_scanned_for = ready_disc;
					ps5::log::info("LAUNCHER", "the disc's copy %s is ready: looking for games again", now.launch.c_str());
					start_scan(app, false);
					ui.set_scanning(true);
				}
			};
			refresh_disc();

			// PS5SX3 game tiles: what the PS5SX3 Helper says of the games' home screen tiles (its state.txt, when it changed), the shelf's own
			// requests (taken, or taken back after 15 s), mapped to the games by their canonical paths; once a second, as the disc's.
			const auto refresh_home_tiles = [&]()
			{
				const auto now = clock::now();
				const int64_t wall = static_cast<int64_t>(std::time(nullptr));
				const std::string& root = ps5::paths::root();
				app.tiles.refresh(home_tile_helper_ok(), now, wall);
				ui.set_home_tiles(app.tiles.view(app.games, root, hometile::flag(root, "nogametile"), now, wall));
			};
			refresh_home_tiles();

			{
				std::lock_guard lock(app.trophies.mutex);
				ui.set_trophies(app.trophies.by_game);
				app.friends.set_trophies(all_trophy_sets(app.trophies.by_game)); // PS5SX3 friends step 2: for your friends, when you share them
				app.trophies.fresh = false;
			}

			if (!app.notice.empty())
			{
				// (TB9: why a start failed and what to do, in the menu's language, long enough to be read; the log says what the person saw)
				const std::string text = app.notice_problem ? ui.problem_text(app.notice) : app.notice;
				ps5::log::info("LAUNCHER", "the shelf says: %s", text.c_str());
				ui.show_toast(text, app.notice_problem ? 9.0f : 5.0f);
				app.notice.clear();
				app.notice_problem = false;
			}

			shelf::painter painter(app.atlas);

			// The interface's sounds and the background music (Settings > Sound Settings; TB8, 2026-10-19: the music): the port is open while
			// either is on. The music fades out as soon as a game is being started (the "Starting" screen), before the port closes.
			bool sounds_wanted = false;
			bool keys_on = true;
			bool launching_seen = false;
			const auto update_sounds = [&]()
			{
				keys_on = app.state.setting("sounds", "on") != "off";
				const int music = app.state.setting("music", "on") == "off" || ui.launching() ? 0 : app.state.setting("music_level", "low") == "medium" ? 2 : 1;
				const bool want = keys_on || music > 0;
				app.sounds.set_music(music);

				if (want == sounds_wanted)
				{
					return;
				}

				sounds_wanted = want;

				if (want && !app.sounds.running())
				{
					app.sounds.start();
				}
				else if (!want)
				{
					app.sounds.stop();
				}
			};

			update_sounds();

			auto last = clock::now();
			auto next_flush = last + 1s;
			auto next_sound_check = last + 500ms;
			auto next_disc_check = last + 1s;
			u32 drives_now = app.drives_seen; // (AI-assisted) the connected drives, and since when they have been these
			auto drives_since = last;
			uint64_t frames = 0;
			// After 1.0 (an open issue: the list stutters): the frames that came late, from the second second on, and what the longest one did. Said once, when
			// the session is over. (AI-assisted)
			struct
			{
				uint64_t count = 0;
				double longest = 0.0, at = 0.0, menu = 0.0, pictures = 0.0;
				shelf::text_atlas::work letters; // (of the longest frame, made while it was drawn)
				int ahead = 0;                   // made ahead of time, in all frames (prepare_names)
				double ahead_longest = 0.0;      // ... the most time in one frame
			} late;
			const double late_ms = 1500.0 / (disp.refresh_hz() > 1.0 ? disp.refresh_hz() : 60.0);
			app.atlas.take_work();
			std::vector<shelf::game_entry> pending; // a finished scan waiting for the person to be on a browsing screen
			bool have_pending = false;
			shelf::uninstall_plan delete_plan;       // TB9: the plan the Delete Game page shows (the deletion follows it, not the page's copy)
			shelf::cache_plan cache_plan_shown;      // TB15: the sizes Clear caches' card shows (the clear follows it)
			const auto session_start = last;
			// PS5SX3 friends: the XMB's sign-in says nothing (rpcn_client), no game runs (ps5_friends: a message's card is the XMB's), the
			// settings as they are; the XMB signs in by itself a few seconds in (friends_started).
			rpcn::rpcn_client::s_ps5_quiet_login = true;
			ps5::friends::set_in_game(false);
			ps5::friends::clear_boot_invite(); // (2026-11-22) a friend's invite goes only with the game started from it
			ps5::social::anon_playing_stop(); // (2026-11-22) no game runs: this console is not counted as playing
			ps5::social::set_anon_counted(app.state.setting("anon_count", "on") != "off");
			friend_options friend_opts = read_friend_options(app.state);
			apply_friend_options(friend_opts);
			app.friends.set_stay(!friend_opts.offline);
			bool friends_started = false;
			std::optional<clock::time_point> update_quit_at; // TB10: the installer is on its way: the launcher closes then
			std::optional<clock::time_point> data_quit_at;   // PS5SX3 TB15: PS5SX3's data is elsewhere from the next start: the launcher closes then
			std::optional<session_result> deferred_launch;   // TB13: a game asked for while a package installed: started once the install stopped
			std::optional<shelf::ui_action> account_action;  // Save or Test account, until the friends list's client is gone (save_account)
			const auto installing = [&app]()
			{
				std::lock_guard lock(app.packages.mutex);
				return app.packages.progress.active;
			};
			const auto defer_launch = [&]() -> bool
			{
				if (deferred_launch || !installing())
				{
					return false;
				}

				ps5::log::stage("launcher: a game is asked for while a package installs: the installation is stopped first (the shelf stays up until it has)");
				app.packages.stop = true;
				app.packages_stopped = true; // (no pass started meanwhile installs: "Scan for games" or the next start)
				deferred_launch = result;
				ui.show_toast(localized_line(ui.language(), "Stopping the installation: the game starts as soon as it has stopped"), 6.0f);
				return true;
			};

			// TB15: why the caches cannot be cleared now, or nothing: not while the scan, a package install, a deletion or a move of the game data
			// is on (the shelf is not up while a game runs; a game that would still run is refused too).
			const auto cache_busy = [&]() -> const char*
			{
				if (any_game_running())
				{
					return "The game is running. Close it first.";
				}

				return app.scan.busy() || installing() || app.uninstall.deleting() || app.gd.busy() || app.caches.busy() ?
					"Caches cannot be cleared while games are looked for, a package installs or a game is deleted. Try again in a moment." : nullptr;
			};

			// PS5SX3 TB19.7: the friends list's client is signed in with the account as it was: it goes first, so that the next look signs in with what
			// is saved now and the account test makes a client of its own (rpcn_client is one instance while held).
			// After 1.0: the frames go on until it has: a sign-in or a request on its way (each of the friends' server's takes up to a second, and up to
			// ten follow one another) stood the menu still, 2 to 18 s in 30 of 1.0's menu reports. (AI-assisted)
			const auto save_account = [&]()
			{
				shelf::ui_action action = std::move(*account_action);
				account_action.reset();
				app.friends.stop();
				bool saved = false;
				bool account_saved = false;
				const shelf::lang language = ui.language();
				const std::string message = save_rpcn_account(action, language, saved, account_saved);
				ui.set_rpcn_status(message, saved);
				if (account_saved)
				{
					ui.set_rpcn_account(action.rpcn_host, action.rpcn_npid, true, action.rpcn_token, saved_dns_server(), saved_secondary_dns_server());
				}
				if (account_saved && action.kind == shelf::ui_action::type::rpcn_test)
				{
					ui.set_rpcn_status(shelf::formats(language).rpcn_connecting, false);
					if (!app.rpcn_test.start(action.rpcn_host, action.rpcn_npid, language))
					{
						ui.set_rpcn_status(shelf::formats(language).rpcn_test_running, false);
					}
				}
				else if (account_saved && !friend_opts.offline)
				{
					app.friends.open(language); // PS5SX3 friends: the XMB signed in again, with the account saved now (after a test: once it ended)
				}
				std::fill(action.rpcn_password.begin(), action.rpcn_password.end(), '\0');
				action.rpcn_password.clear();
			};

			while (true)
			{
				if (ps5::platform::exit_requested())
				{
					result.kind = exit_kind::leaving;
					break;
				}

				const auto now = clock::now();
				const float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0005f, 0.05f);
				last = now;

				ps5::platform::run_main_thread_tasks();

				// (AI-assisted) The job ended on an error: the shelf goes on with the games it has, and says that something went wrong.
				if (app.scan.failed())
				{
					ps5::log::error("LAUNCHER", "the look for games, packages and updates ended on an error (the lines before say which): the shelf goes on without it");
					ui.set_scanning(false);

					std::lock_guard lock(app.packages.mutex);
					app.packages.progress = {};
					app.packages.toasts.push_back("Looking for games stopped on an error (logs/boot.log says which): choose Scan for games to try again");
				}

				// What the scanner found replaces the library when nothing on the screen depends on the old list.
				if (!have_pending && app.scan.take(pending))
				{
					have_pending = true;
				}

				if (have_pending && ui.idle())
				{
					mark_versions(pending); // (PS5SX3 TB15.3: an update installed, or a version chosen, changes what the shelf says)

					if (!same_library(pending, app.games))
					{
						app.games = std::move(pending);
						mark_own_configs(app.games);
						mark_game_data(app.games, app.gd.missing(), app.gd.missing_text());
						ui.set_games(&app.games);
						refresh_disc();
					}

					pending.clear();
					have_pending = false;
					ui.set_scanning(false);
					ui.set_firmware_missing(app.no_firmware, app.bad_pup ? shelf::k_problem_bad_firmware_file : "");

					std::lock_guard lock(app.packages.mutex);
					ui.set_unreadable_images(app.packages.unreadable_images);
				}

				// The trophies read after a scan, at the same kind of moment (the interface keeps them by game key).
				if (ui.idle())
				{
					std::lock_guard lock(app.trophies.mutex);

					if (app.trophies.fresh)
					{
						app.trophies.fresh = false;
						ui.set_trophies(app.trophies.by_game);
						app.friends.set_trophies(all_trophy_sets(app.trophies.by_game)); // PS5SX3 friends step 2
					}
				}

				{
					std::lock_guard lock(app.packages.mutex);
					const package_progress& progress = app.packages.progress;
					shelf::install_view view;
					view.active = progress.active;
					view.index = progress.index;
					view.count = progress.count;
					view.title = progress.title;
					view.detail = progress.detail;
					view.progress = static_cast<float>(progress.permille) / 1000.0f;
					view.kicker = progress.kicker;
					view.status = progress.status;
					view.note = progress.note;
					view.slowed = progress.slowed;

					// PS5SX3 TB14: a move of the game data has the panel (no package installs meanwhile).
					if (const game_data::panel_view gd = app.gd.panel(ui.language()); gd.active)
					{
						view = {};
						view.active = true;
						view.index = 1;
						view.count = 1;
						view.kicker = gd.kicker;
						view.title = gd.title;
						view.detail = gd.detail;
						view.status = gd.status;
						view.note = gd.note;
						view.progress = gd.progress;
					}

					ui.set_install(view);

					if (app.packages.stopped_by_person)
					{
						app.packages.stopped_by_person = false;
						app.packages_stopped = true;
					}

					// What a pass says, one line after the other.
					if (!app.packages.toasts.empty() && !ui.toast_showing())
					{
						ui.show_toast(localized_line(ui.language(), app.packages.toasts.front()), 7.0f);
						app.packages.toasts.erase(app.packages.toasts.begin());
					}
				}

				// PS5SX3 TB15: once, when this start put the ps5.yml of test builds 1 to 3 aside (ps5_yml_retire.h), after the start's other word.
				if (!ui.toast_showing() && ps5::yml::take_retired_notice())
				{
					ps5::log::info("LAUNCHER", "the shelf says: %s", ps5::yml::k_retired_toast);
					ui.show_toast(localized_line(ui.language(), ps5::yml::k_retired_toast), 9.0f);
				}

				// TB9: the Delete Game page: its plan when it is worked out, the deletion's progress, and its end. When it all went the game leaves the
				// library at once (and the focus goes to the next one), and the library is looked at again: the package pass does not install the game
				// again (its package markers say it was deleted here), and what a deletion that stopped half way left is found as it is.
				{
					shelf::uninstall_plan plan;

					if (app.uninstall.take_plan(plan))
					{
						delete_plan = plan;
						ui.set_uninstall_plan(plan);
					}

					if (app.uninstall.deleting())
					{
						uint64_t entries = 0, bytes = 0;
						app.uninstall.progress(entries, bytes);
						ui.set_uninstall_progress(entries, bytes);
					}

					uninstaller::outcome done;

					if (app.uninstall.take_outcome(done))
					{
						const shelf::uninstall_result& r = done.result;
						const std::string id = done.plan.title_id.empty() ? done.plan.key : done.plan.title_id;
						const std::string kept = shelf::uninstall_kept(done.plan, done.with_saves);
						const double gb = static_cast<double>(r.bytes) / static_cast<double>(1ull << 30);

						if (r.done)
						{
							ps5::log::info("SHELF", "deleted %s: %llu files, %.2f GB, kept: %s (%llu folders, %llu bytes, %zu path(s), %.1f s; %zu package marker(s) noted)", id.c_str(),
								static_cast<unsigned long long>(r.files), gb, kept.c_str(), static_cast<unsigned long long>(r.folders), static_cast<unsigned long long>(r.bytes),
								r.removed.size(), done.seconds, done.markers);
						}
						else
						{
							ps5::log::warning("SHELF", "deleting %s stopped at %s: %s (errno %d); %llu files, %.2f GB deleted before it, %zu of %zu path(s); kept: %s", id.c_str(),
								r.error_path.c_str(), r.error.c_str(), r.error_number, static_cast<unsigned long long>(r.files), gb, r.removed.size(), done.plan.paths.size(), kept.c_str());
						}

						for (const shelf::uninstall_path& p : r.removed)
						{
							ps5::log::info("SHELF", "  deleted %s", p.path.c_str());
						}

						ui.uninstall_finished(r);

						if (r.done)
						{
							// PS5SX3 game tiles: the game's home screen tile goes with it (the helper takes it off; the log says it).
							for (const shelf::game_entry& g : app.games)
							{
								std::string canonical, why;

								if (g.key == done.plan.key && hometile::canon(g.path, ps5::paths::root(), canonical) && app.tiles.tile_of(canonical) &&
									!app.tiles.queue_remove(canonical, tile_requester(), clock::now(), wall_ms(), why))
								{
									ps5::log::warning("HOMETILE", "the deleted game's home screen tile could not be asked off: %s", why.c_str());
								}
							}

							// (PS5SX3 TB23: and the other games of its disc, a multi-game disc's, which went with it)
							std::string gone_disc;

							for (const shelf::game_entry& g : app.games)
							{
								if (g.key == done.plan.key && g.kind != "Installed")
								{
									gone_disc = shelf::disc_path_of(g);
								}
							}

							app.games.erase(std::remove_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g)
							{
								return g.key == done.plan.key || (!gone_disc.empty() && g.kind != "Installed" && shelf::disc_path_of(g) == gone_disc);
							}), app.games.end());
							ui.set_games(&app.games);
							refresh_disc();
						}

						// (a scan that was waiting has the library from before the deletion; packages the person stopped stay stopped)
						pending.clear();
						have_pending = false;
						start_scan(app, false);
						ui.set_scanning(true);
					}
				}

				// PS5SX3 TB15.3: Game version: the card's versions, and how a change ended (the library is looked at again when it changed).
				{
					shelf::version_facts facts;
					shelf::version_menu menu;

					if (app.versions.take(facts, menu))
					{
						app.version_facts = std::move(facts);
						ui.set_version_menu(menu);
					}

					bool done = false;
					version_switch_result r;
					std::string title;

					{
						std::lock_guard lock(app.version_change.mutex);

						if (app.version_change.done)
						{
							done = true;
							r = app.version_change.result;
							title = app.version_change.title;
							app.version_change.done = false;
						}
					}

					if (done)
					{
						ui.version_finished(r.ok, title, r.version, r.error);

						// (the library again: the version it starts as and the pin, which the shelf shows; the job that changed it has ended)
						start_scan(app, false);
						ui.set_scanning(true);
					}
				}

				// PS5SX3 TB15: Clear caches: the sizes for the card, the clear's progress, and its end.
				{
					shelf::cache_plan plan;

					if (app.caches.take_plan(plan))
					{
						cache_plan_shown = plan;
						ui.set_cache_plan(plan);
					}

					if (app.caches.clearing())
					{
						ui.set_cache_progress(app.caches.progress_bytes());
					}

					shelf::cache_result r;
					shelf::cache_choice choice = shelf::cache_choice::everything;

					if (app.caches.take_result(r, plan, choice))
					{
						ui.cache_finished(r);
					}
				}

				if (account_action && app.friends.ended())
				{
					save_account();
				}

				{
					std::string rpcn_result;
					bool rpcn_success = false;
					if (app.rpcn_test.take(rpcn_result, rpcn_success))
					{
						// Shown on the account page and as a toast; a login also brings rpcn_client's own console notification.
						ui.set_rpcn_status(rpcn_result, rpcn_success);

						// PS5SX3 friends: the XMB signed in again with the account tested.
						if (!friend_opts.offline)
						{
							app.friends.open(ui.language());
						}
					}

					// (2026-11-22) LaunchBox images that came (or will not)
					for (const auto& [key, path] : ps5::covers::take())
					{
						ui.set_cover(key, path);
					}

					// (2026-11-22) the PS5's browser would not open: the QR code is the way
					if (app.browser_result.exchange(0) == 2)
					{
						ui.show_toast(localized_line(ui.language(), "The PS5's browser did not open: scan the QR code with your phone instead."), 5.0f);
					}

					// PS5SX3 TB19.7: the friends list, whenever it changed.
					shelf::rpcn_friends_view friends;
					if (app.friends.take(friends))
					{
						ui.set_rpcn_friends(friends);
					}

					// PS5SX3 friends: the settings handed over when they change (the presence said again, or the connection let go), the XMB's own
					// sign-in three seconds into the session (with an account saved, Appear offline off), and the cards.
					if (const friend_options o = read_friend_options(app.state); !(o == friend_opts))
					{
						const bool presence_changed = o.presence != friend_opts.presence || o.offline != friend_opts.offline;
						friend_opts = o;
						apply_friend_options(o);
						app.friends.set_stay(!o.offline);

						if (presence_changed)
						{
							app.friends.presence_changed(ui.language());
						}
					}

					if (!friends_started && now - session_start >= 3s)
					{
						friends_started = true;

						if (!friend_opts.offline && !g_cfg_rpcn.npid.to_string().empty() && !g_cfg_rpcn.get_password().empty())
						{
							ps5::log::stage("RPCN friends: the XMB signs in by itself");
							app.friends.open(ui.language());
						}
					}

					std::vector<rpcn_friends::notice> notices;
					if (app.friends.take_notices(notices) && friend_opts.notify)
					{
						// (the newest one shows; the card has one line)
						const rpcn_friends::notice& n = notices.back();
						const shelf::lang language = ui.language();
						const auto tr = [language](std::string_view english)
						{
							const std::string_view t = shelf::translate(language, english);
							return std::string(t.empty() ? english : t);
						};
						std::string text;

						switch (n.type)
						{
						case rpcn_friends::notice::kind::online: text = n.name + "  ·  " + tr("Online"); break;
						case rpcn_friends::notice::kind::playing: text = n.name + "  ·  " + tr("Playing") + " " + n.detail; break;
						case rpcn_friends::notice::kind::message: text = n.name + ": " + n.detail; break;
						case rpcn_friends::notice::kind::request: text = n.name + "  ·  " + tr("Wants to be your friend"); break;
						case rpcn_friends::notice::kind::invite:
							text = n.name + "  ·  " + (n.detail.empty() ? tr("Invited you to a game") : tr("Invited you to") + " " + n.detail);
							break;
						}

						ui.show_friend_toast(n.name, text, 5.0f);
					}
				}

				// TB10: the look at latest.json at start (a few seconds after the first frame, unless Settings > System Update > Check at start
				// is off; in the host harness only when a test asks for it), and every look's answer for the interface.
				if (!app.update_check_started && frames > 0 && now - session_start >= 8s)
				{
					app.update_check_started = true;
					const bool wanted = app.state.setting("app_updates", "on") != "off";
#ifdef RPCS3_PS5_HOST
					const bool here = std::getenv("PS5_SELFUPDATE_TEST") != nullptr;
#else
					const bool here = true;
#endif

					if (wanted && here)
					{
						app.updater.start(false);
					}
					else
					{
						ps5::log::info("LAUNCHER", "update check at start: %s", wanted ? "not in the host harness" : "off (Settings > System Update > Check at start)");
					}
				}

				{
					ps5::selfupdate::check_result look;
					bool asked = false;

					if (app.updater.take(look, asked))
					{
						using kind = ps5::selfupdate::check_result::kind;
						using found = shelf::ui::update_found;
						const found f = look.result == kind::available ? found::available : look.result == kind::current ? found::current :
							look.result == kind::newer ? found::newer : found::error;

						if (look.result != kind::error || !app.update_known)
						{
							app.update_known = look.result == kind::available;
							app.update = look;
						}

						ui.update_checked(f, ps5::selfupdate::display_name(look.latest), look.latest.notes, look.error, asked);
					}
				}

				// TB21: Download patches and settings' answer. The Patches page reads the patch files again (the downloaded database is one).
				if (ps5::rpcs3db::outcome got; app.db.take(got))
				{
					forget_read_patches();
					ui.db_downloaded(db_words(got, ui.language()));
				}

				// (2026-11-22) a USB keyboard types while the friends page's keyboard is open (ps5_usb_keyboard.h)
				{
					// (2026-11-22) play time for your profile, summed every 10 s (the friends thread sends it when it changed)
					static auto next_stats = std::chrono::steady_clock::now();

					if (std::chrono::steady_clock::now() >= next_stats)
					{
						next_stats = std::chrono::steady_clock::now() + std::chrono::seconds(10);
						std::vector<std::pair<std::string, int64_t>> per_game;

						for (const shelf::game_entry& g : app.games)
						{
							if (const shelf::game_state* st = app.state.find(g.key); st && st->play_seconds > 0)
							{
								per_game.emplace_back(g.title, st->play_seconds);
							}
						}

						app.friends.set_stats(ps5::social::summarize_play(per_game));
					}

					const bool typing = ui.typing_wanted();
					ps5::input::usb_keyboard::set_layout(ps5::input::usb_keyboard::layout_of(app.state.setting("friends_keyboard", "auto"),
						shelf::lang_code(ui.language())));
					// (2026-11-22, the owner: "make the keyboard be able to navigate the xmb") read whenever the XMB is in front: typed into a
					// text field, else the arrows, Enter, Esc and Tab as the pad's buttons (shelf::ui::key_presses). A game started lets it go.
					ps5::input::usb_keyboard::want(true);

					if (std::vector<shelf::typed_key> keys = ps5::input::usb_keyboard::take(); !keys.empty())
					{
						if (typing)
						{
							ui.type_keys(std::move(keys));
						}
						else
						{
							ui.key_presses(keys);
						}
					}
				}

				ui.update(dt, read_pads(), static_cast<int64_t>(std::time(nullptr)));

				shelf::ui_action action;
				bool stop = false;

				while (ui.take_action(action) && !stop)
				{
					switch (action.kind)
					{
					case shelf::ui_action::type::launch:
						ps5::input::usb_keyboard::want(false); // (2026-11-22: no keys pile up for the XMB while the game runs)

						if (data_quit_at)
						{
							// PS5SX3 TB15: PS5SX3's data moved: a game started now would write into the old place.
							ui.show_toast(localized_line(ui.language(), "PS5SX3 closes now: start it again to use the new place."), 5.0f);
							break;
						}

						if (app.gd.busy() && !app.gd.moving())
						{
							app.gd.stop(); // TB14: the quiet deletion of an old game data folder waits for the next start (the game's reads first)
						}

						// PS5SX3 TB14.1: a game starts from the game data folder a move switched to: its old folder may go at the next start.
						if (!app.gd.missing() && ps5::hdd0::confirm_switch(ps5::hdd0::files_in(ps5::paths::config_dir()), ps5::hdd0::current().folder))
						{
							ps5::log::info("HDD0", "a game starts from the moved game data folder %s: the old one is deleted at the next start",
								ps5::hdd0::current().folder.c_str());
						}

						// PS5SX3 TB15: and from PS5SX3's data a move switched to: its old folder may go at the next start.
						if (!ps5::paths::root_missing() && ps5::rootloc::confirm_switch(ps5::paths::title_folder(), ps5::paths::root()))
						{
							ps5::log::info("ROOT", "a game starts from PS5SX3's moved data %s: the old folder is deleted at the next start", ps5::paths::root().c_str());
						}

						result.kind = exit_kind::launch;
						result.game = action.game >= 0 ? action.game : ui.selected_game();
						stop = true;
						break;
					case shelf::ui_action::type::rescan:
						app.packages_stopped = false;
						start_scan(app, true, true); // (TB13: the person's: a big package goes in with the title's writes if the helper is not there)
						ui.set_scanning(true);
						break;
					case shelf::ui_action::type::stop_install:
						if (app.gd.moving())
						{
							// TB14: the move of the game data (it goes on from there later).
							ps5::log::stage("launcher: the person stopped the move of the game data");
							app.gd.stop();
							break;
						}

						ps5::log::stage("launcher: the person stopped installing packages");
						app.packages.stop = true;
						break;
					case shelf::ui_action::type::game_data_move:
					case shelf::ui_action::type::game_data_empty:
					case shelf::ui_action::type::game_data_resume:
					case shelf::ui_action::type::game_data_move_all:
					case shelf::ui_action::type::game_data_root_resume:
					case shelf::ui_action::type::game_data_root_console:
					{
						// TB14: Game data location's card: Move, Start empty, or the move that stopped. Not while packages install or a game is
						// deleted; the scan stops first (it reads the game data, and its package pass writes into it). PS5SX3 TB15: Move everything
						// (all of PS5SX3's data), its move that stopped, the console's storage again; not while the helper copies a PS3 disc.
						using type = shelf::ui_action::type;
						const bool move = action.kind != type::game_data_empty;
						const bool all = action.kind == type::game_data_move_all || action.kind == type::game_data_root_resume || action.kind == type::game_data_root_console;
						std::string why;

						if (hometile::started_from_tile())
						{
							why = k_tile_refusal; // (PS5SX3 game tiles: Move everything rewrites PS5SX3's pointer and folder, which this tile's process only links)
						}
						else if (installing() || app.uninstall.deleting() || app.caches.clearing()) // (TB15: or a clear of the caches, which are moved too)
						{
							why = "Wait until the installation or the deletion has ended.";
						}
						else if (all && action.kind != type::game_data_root_console && app.disc.view().busy())
						{
							why = "Wait until the PS3 disc copy has ended.";
						}
						else if (data_quit_at)
						{
							why = "PS5SX3 closes now: start it again to use the new place.";
						}
						else
						{
							app.scan.stop();
							ui.set_scanning(false);
							ps5::log::stage("launcher: game data location: %s %s",
								action.kind == type::game_data_resume ? "resume the move to" : action.kind == type::game_data_move_all ? "move everything to" :
								action.kind == type::game_data_root_resume ? "resume moving everything to" : action.kind == type::game_data_root_console ? "the console's storage for all the data:" :
								move ? "move to" : "start empty at", action.key.c_str());
							const bool ok = action.kind == type::game_data_resume ? app.gd.resume(why) : action.kind == type::game_data_move_all ? app.gd.start_root(action.key, why) :
								action.kind == type::game_data_root_resume ? app.gd.resume_root(why) : action.kind == type::game_data_root_console ? app.gd.use_console_root(why) :
								app.gd.start(action.key, move, why);

							if (!ok)
							{
								ps5::log::warning("LAUNCHER", "game data location: %s", why.c_str());
							}
						}

						if (!why.empty())
						{
							ui.show_toast(localized_line(ui.language(), why), 6.0f);
						}

						break;
					}
					case shelf::ui_action::type::folders_changed:
					{
						// TB8: a folder added or taken off on the Game folders page: kept at once, and the library is looked at again with it. (TB13: the
						// scan that runs is told to stop by start_scan below, which is not waited for here: each job reads its own copy of the settings.)
						app.state.save(state_file());
						app.last_save = clock::now();
						app.cfg.added_folders = app.state.folders();
						std::string added;

						for (const std::string& folder : app.cfg.added_folders)
						{
							added += (added.empty() ? "" : ", ") + folder;
						}

						ps5::log::stage("launcher: the game folders changed; added on the shelf: %s", added.empty() ? "none" : added.c_str());
						apply_disc_copy_folder(app, false); // (TB15: a disc copy folder taken off the list goes back to the games folder)
						ui.set_game_folders(folder_page(app));
						std::vector<std::string> places = game_folders(app.cfg);
						places.resize(std::min<size_t>(places.size(), 4));
						ui.set_places(places);
						app.packages_stopped = false;
						start_scan(app, false);
						ui.set_scanning(true);
						break;
					}
					case shelf::ui_action::type::uninstall_plan:
					{
						// TB9: the Delete Game page opened: what deleting the game takes is worked out on the uninstaller's thread (the page says so
						// meanwhile), from the library as it is.
						const auto it = std::find_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g) { return g.key == action.key; });

						if (it != app.games.end())
						{
							delete_plan = {};
							ps5::log::stage("launcher: Delete Game page for \"%s\" (%s, %s)", it->title.c_str(), it->key.c_str(), it->path.c_str());
							app.uninstall.plan(*it, app.games, uninstall_places_of(app.cfg), game_running(it->title_id));
						}

						break;
					}
					case shelf::ui_action::type::uninstall:
					{
						// TB9: Cross on the page's question: the plan the page showed is deleted. The scan stops first (it reads the folders, and a
						// package or an update it installs could go into a folder that is being deleted); it starts again when the deletion ends.
						if (delete_plan.key != action.key)
						{
							shelf::uninstall_result refused;
							refused.error = shelf::uninstall_reason::failed;
							ps5::log::error("SHELF", "Delete Game: no plan for %s (the page's game): nothing deleted", action.key.c_str());
							ui.uninstall_finished(refused);
							break;
						}

						app.scan.stop();
						ui.set_scanning(false);
						ps5::log::stage("launcher: deleting \"%s\" (%s): %zu path(s), %llu bytes%s", delete_plan.title.c_str(), delete_plan.key.c_str(),
							delete_plan.paths.size(), static_cast<unsigned long long>(delete_plan.bytes(action.with_saves)), action.with_saves ? ", its save data too" : "");
						const std::string title_id = delete_plan.title_id;
						app.uninstall.remove(delete_plan, action.with_saves, uninstall_places_of(app.cfg), [title_id]() { return game_running(title_id); });
						break;
					}
					case shelf::ui_action::type::game_versions:
					case shelf::ui_action::type::game_version_set:
					{
						// PS5SX3 TB15.3: Game version's card: the versions, then the change to the one chosen (on the scan's job, as a package).
						const auto it = std::find_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g) { return g.key == action.key; });
						// After 1.0: or the disc in the drive, as it is played from there (as Clear caches', below)
						shelf::game_entry disc_game;
						const bool is_disc = it == app.games.end() && disc_in_drive_game(app.disc.view(), action.key, disc_game);
						const char* why = any_game_running() ? "The game is running. Close it first." :
							app.scan.busy() || installing() || app.uninstall.deleting() || app.gd.busy() || app.caches.busy() || app.gd.missing() ?
							"The version cannot change while games are looked for, a package installs or a game is deleted. Try again in a moment." : nullptr;

						if (why)
						{
							ps5::log::warning("VER", "Game version of %s refused: %s", action.key.c_str(), why);
							ui.version_refused(why);
						}
						else if (it == app.games.end() && !is_disc)
						{
							ui.version_refused("This game has no title ID, so it has no updates.");
						}
						else if (action.kind == shelf::ui_action::type::game_versions)
						{
							ps5::log::stage("launcher: Game version card for %s", action.key.c_str());
							app.version_facts = {};
							// PS5SX3 TB18.1: with the game's frame-rate patches (its options as they are now, a copy: asked on the menu's thread)
							const shelf::game_state* st = app.state.find(action.key);
							app.versions.ask(is_disc ? disc_game : *it, app.games, [state = st ? std::optional<shelf::game_state>(*st) : std::nullopt](const shelf::game_entry& g)
							{
								return frame_rate_facts_for(g, state ? &*state : nullptr);
							});
						}
						else if (app.version_facts.key != action.key)
						{
							ps5::log::error("VER", "Game version: no facts for %s (the card's): nothing changed", action.key.c_str());
							ui.version_finished(false, is_disc ? disc_game.title : it->title, {}, "A file could not be moved, so the version did not change (logs/boot.log says which).");
						}
						else
						{
							start_version_change(app, app.version_facts, action.version);
						}

						break;
					}
					case shelf::ui_action::type::cache_sizes:
					case shelf::ui_action::type::cache_clear:
					{
						// PS5SX3 TB15: Clear caches' card: the sizes, then the clear of the plan the card showed.
						const bool sizes = action.kind == shelf::ui_action::type::cache_sizes;
						const auto it = std::find_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g) { return g.key == action.key; });
						// PS5SX3 TB15.3: the disc in the drive's options column, before the library has a copy of it: the disc as it is played from the drive
						shelf::game_entry disc_game;
						const bool is_disc = !action.key.empty() && it == app.games.end() && disc_in_drive_game(app.disc.view(), action.key, disc_game);

						if (const char* why = cache_busy())
						{
							ps5::log::warning("CACHE", "clear caches of %s refused: %s", action.key.empty() ? "every game" : action.key.c_str(), why);
							ui.cache_refused(why);
						}
						else if (!action.key.empty() && it == app.games.end() && !is_disc)
						{
							ui.cache_refused("Nothing of this game was found to delete.");
						}
						else if (sizes)
						{
							cache_plan_shown = {};
							ps5::log::stage("launcher: Clear caches card for %s", action.key.empty() ? "every game" : action.key.c_str());
							app.caches.plan(action.key, action.key.empty() ? std::vector<std::string>{} : cache_ids_of(is_disc ? disc_game : *it, app.games), action.key.empty());
						}
						else if (cache_plan_shown.key != action.key || cache_plan_shown.all != action.key.empty())
						{
							ps5::log::error("CACHE", "Clear caches: no sizes for %s (the card's): nothing deleted", action.key.c_str());
							shelf::cache_result refused;
							refused.error = shelf::cache_reason::failed;
							ui.cache_finished(refused);
						}
						else
						{
							ps5::log::stage("launcher: clear caches of %s: %s, %llu bytes", action.key.empty() ? "every game" : action.key.c_str(),
								cache_plan_shown.all ? "everything" : shelf::cache_choice_name(action.cache),
								static_cast<unsigned long long>(cache_plan_shown.bytes(action.cache)));
							app.caches.clear(cache_plan_shown, action.cache);
						}

						break;
					}
					case shelf::ui_action::type::set_display_hz:
						apply_display_setting(app.state, disp);
						break;
					case shelf::ui_action::type::rpcn_save:
					case shelf::ui_action::type::rpcn_test:
						app.friends.end();
						account_action = std::move(action); // (save_account, once the friends list's client is gone; asked again meanwhile: the newest)
						break;
					// PS5SX3 TB19.7: the account page's friends list (rpcn_friends above; its answers come back through take).
					case shelf::ui_action::type::rpcn_friends:
						app.friends.open(ui.language());
						break;
					case shelf::ui_action::type::rpcn_friend_add:
						app.friends.add(action.key, ui.language());
						break;
					case shelf::ui_action::type::rpcn_friend_remove:
						app.friends.remove(action.key, ui.language());
						break;
					case shelf::ui_action::type::rpcn_friends_close:
						app.friends.page_closed(); // (PS5SX3 friends: the XMB may stay signed in)
						break;
					// PS5SX3 friends: the Friends column's page.
					case shelf::ui_action::type::rpcn_chat_send:
						app.friends.send(action.key, action.text, ui.language());
						break;
					case shelf::ui_action::type::rpcn_chat_read:
						app.friends.read(action.key);
						break;
					case shelf::ui_action::type::rpcn_status:
						app.friends.status(ui.language());
						break;
					// PS5SX3 friends step 2: your profile on PS5SX3's server, and a friend's trophies.
					case shelf::ui_action::type::social_about:
						app.friends.social_about(action.text, ui.language());
						break;
					case shelf::ui_action::type::rpcn_invite_accept:
						// (2026-11-22, the owner: "Join and invite") Cross on a friend's invite: the game starting now (its launch follows) gets it.
						if (ps5::friends::set_boot_invite(std::strtoull(action.key.c_str(), nullptr, 10), action.text))
						{
							ps5::log::stage("RPCN friends: a game starts from a friend's invite");
						}

						app.friends.invites_changed();
						break;
					case shelf::ui_action::type::rpcn_invite_drop:
						ps5::friends::drop_invite(std::strtoull(action.key.c_str(), nullptr, 10));
						app.friends.invites_changed();
						break;
					case shelf::ui_action::type::social_builtin:
						app.friends.social_builtin(action.number, ui.language());
						break;
					case shelf::ui_action::type::social_picture:
					{
						// A game's icon (its copy the library keeps), or avatar.png / avatar.jpg on a USB drive or in the PS5SX3 folder.
						std::string path;

						if (action.key.starts_with("game:"))
						{
							const auto it = std::find_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g) { return g.key == action.key.substr(5); });
							path = it != app.games.end() ? it->icon_path : std::string();
						}
						else
						{
							path = ps5::social::find_avatar_file();
						}

						if (path.empty())
						{
							const std::string_view english = action.key.starts_with("game:") ? "This game has no icon." :
								"No avatar.png or avatar.jpg was found on a USB drive or in the PS5SX3 folder.";
							const std::string_view t = shelf::translate(ui.language(), english);
							ui.show_toast(std::string(t.empty() ? english : t), 6.0f);
						}
						else
						{
							app.friends.social_picture(path, ui.language());
						}

						break;
					}
					case shelf::ui_action::type::social_switch:
						app.friends.social_switch(action.key, action.add, ui.language());
						break;
					case shelf::ui_action::type::social_delete:
						app.friends.social_delete(ui.language());
						break;
					case shelf::ui_action::type::social_rejoin:
						app.friends.social_rejoin(ui.language());
						break;
					case shelf::ui_action::type::social_friend:
						app.friends.social_friend(action.key, ui.language());
						break;
					case shelf::ui_action::type::cover_wanted:
						ps5::covers::want(action.key, action.text); // (2026-11-22) downloaded on its own thread; take() below hands it over
						break;
					case shelf::ui_action::type::open_browser:
					{
						// (2026-11-22) on a thread of its own (the call can take a while; the title may be paused while the browser is in front)
						if (!app.browser_busy.exchange(true))
						{
							std::thread([&app, url = action.key]()
							{
								const int rc = sceSystemServiceLaunchWebBrowser(url.c_str(), nullptr);
								ps5::log::stage("browser: sceSystemServiceLaunchWebBrowser(%s) returned 0x%x", url.c_str(), static_cast<unsigned>(rc));
								app.browser_result = rc == 0 ? 1 : 2;
								app.browser_busy = false;
							}).detach();
						}

						break;
					}
					case shelf::ui_action::type::social_shares:
						app.friends.social_shares(action.key);
						break;
					case shelf::ui_action::type::social_share:
						app.friends.social_share(action.key, action.text.empty() ? std::string() : ps5::social::settings_body(shelf::options_of_text(action.text)));
						break;
					case shelf::ui_action::type::home_tile:
					{
						// PS5SX3 game tiles: Triangle > Add to / Remove from Home Screen: a request for the PS5SX3 Helper (it makes or takes off the tile;
						// ShadowMount+ registers it once no app runs, so the toast says "once PS5SX3 is closed"). The row says "Adding..." at once.
						const auto it = std::find_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g) { return g.key == action.key; });

						if (it == app.games.end())
						{
							break;
						}

						std::string why, canonical;
						const std::string& root = ps5::paths::root();
						bool ok = false;

						if (home_tile_helper_ok())
						{
							ok = action.add ? app.tiles.queue_add(*it, root, tile_requester(), clock::now(), wall_ms(), why) :
								hometile::canon(it->path, root, canonical) && app.tiles.queue_remove(canonical, tile_requester(), clock::now(), wall_ms(), why);
						}
						else
						{
							why = "no PS5SX3 Helper of version 23 or newer runs";
						}

						if (!ok)
						{
							ps5::log::warning("HOMETILE", "\"%s\": the home screen tile could not be asked %s: %s", it->title.c_str(), action.add ? "for" : "off", why.c_str());
							ui.show_toast(localized_line(ui.language(), "The PS5SX3 Helper is not running: try again in a moment."), 5.0f);
							break;
						}

						ui.show_toast(localized_line(ui.language(), action.add ? "Adding to the home screen. The tile appears once PS5SX3 is closed." :
							"The tile goes from the home screen once PS5SX3 is closed."), 6.0f);
						refresh_home_tiles();
						break;
					}
					case shelf::ui_action::type::check_update:
						// TB10: Settings > System Update > Check for updates (the answer comes as the look's, above).
						ps5::log::stage("launcher: the person looks for an update");
						app.updater.start(true);
						break;
					case shelf::ui_action::type::download_db:
						// TB21: Settings > System Update > Download patches and settings (the answer comes above, as db_downloaded).
						ps5::log::stage("launcher: the person downloads RPCS3's patches and settings");
						app.db.start();
						break;
					case shelf::ui_action::type::install_update:
					{
						// TB10: Cross on "<build> is available: install now?": the installer goes to the ELF loader for the latest.json that was read,
						// and the launcher closes a moment later (the installer waits for the title to be gone, then starts it again).
						if (hometile::started_from_tile())
						{
							// PS5SX3 game tiles: the installer updates PS5SX3's own folder and starts PPSA99303, not this tile.
							ui.update_start_failed(shelf::ui::update_failure::other, "");
							ui.show_toast(localized_line(ui.language(), k_tile_refusal), 6.0f);
							break;
						}

						// After 1.0: the installer fills /data/homebrew/PPSA99303 only. A PS5SX3 in another folder would get a second one there, and the
						// console would go on starting the old one. (AI-assisted)
						if (ps5::paths::detail::runs_elsewhere(ps5::paths::detail::console_places()))
						{
							ps5::log::warning("UPDATE", "the installer was not started: it fills /data/homebrew/PPSA99303, and PS5SX3 runs from another folder");
							ui.update_start_failed(shelf::ui::update_failure::elsewhere, "");
							break;
						}

						bool overridden = app.update.overridden;
						const std::string url = app.update.url.empty() ? ps5::selfupdate::manifest_url(&overridden) : app.update.url;
						std::string detail;
						const ps5::selfupdate::start_result started = ps5::selfupdate::start_installer(url, overridden, detail);

						if (started == ps5::selfupdate::start_result::started)
						{
							ui.update_started();
							update_quit_at = now + 3s;
							save_state(app, true);
						}
						else
						{
							using failure = shelf::ui::update_failure;
							ui.update_start_failed(started == ps5::selfupdate::start_result::no_loader ? failure::no_loader :
								started == ps5::selfupdate::start_result::no_installer ? failure::no_installer : failure::other, detail);
						}

						break;
					}
					case shelf::ui_action::type::disc_copy_folder:
					{
						// PS5SX3 TB15: the Game folders page's square button: PS3 discs are copied to this folder from now on. A folder of the page that
						// is there, on a drive that can hold a file of 4 GB (the helper's word on its type, else a look at it).
						const std::string folder = slashed(action.key);
						const std::vector<shelf::game_folder> list = folder_list(app.cfg);
						std::string why;

						if (!std::any_of(list.begin(), list.end(), [&](const shelf::game_folder& f) { return f.path == folder && f.found; }))
						{
							why = "This folder is not there now. A USB drive that is not plugged in?";
						}
						else if (const std::string drive = ps5::hdd0::drive_of(folder); !drive.empty())
						{
							std::string helper_why;
							// PS5SX3 TB16.1: the helper's write answer and sizes win (the title's own write at a drive's top may fail where the helper's,
							// which copies the discs, does not)
							ps5::hdd0::helper_fs h = ps5::install::helper_fs_info(drive, helper_why);
							h.root = ps5::paths::root();
							const ps5::hdd0::fs_report r = ps5::hdd0::probe(drive, h, h.type.empty());
							ps5::log::info("DISC", "the disc copy folder %s: drive %s: %s; %s", folder.c_str(), drive.c_str(), r.why.c_str(), ps5::hdd0::sizes_line(r).c_str());

							if (r.v == ps5::hdd0::verdict::fat32)
							{
								why = "FAT32 drives cannot hold files of 4 GB or more: choose a folder on another drive.";
							}
							else if (r.v == ps5::hdd0::verdict::readonly)
							{
								why = "Nothing can be written to this drive.";
							}
							else if (r.v == ps5::hdd0::verdict::unsupported)
							{
								why = "PS5SX3 cannot use this drive's file system: format it as exFAT on a computer to use it.";
							}
						}

						if (why.empty())
						{
							app.state.set_setting("disc_copy_folder", folder == ps5::paths::games_dir() ? std::string() : folder);
							app.state.save(state_file());
							app.last_save = clock::now();
							apply_disc_copy_folder(app, false);
						}
						else
						{
							ps5::log::warning("DISC", "the disc copy folder %s refused: %s", folder.c_str(), why.c_str());
							ui.show_toast(localized_line(ui.language(), why), 6.0f);
						}

						ui.set_game_folders(folder_page(app));
						break;
					}
					case shelf::ui_action::type::disc_choice:
					{
						// PS5SX3 TB15: Triangle on the disc item: play it from the drive, or copy it (config/disc-play.txt, which the helper reads every
						// 2 s: a copy that runs stops, a disc served goes back to the copy). TB18.1: for this time the disc is in (logs/disc-choice.txt),
						// and "again" (copy it again although its copy is finished); an older helper (no mode= in its state) still gets disc-play.txt.
						const shelf::disc_view& disc = app.disc.view();

						if (disc.id.empty())
						{
							break;
						}

						if (disc.mode.empty())
						{
							set_disc_choice(disc.id, action.key == "play");
						}
						else if (!app.disc.choose(disc, action.key))
						{
							ui.show_toast(localized_line(ui.language(), "The disc's choice could not be saved (see the log)."), 5.0f);
						}

						break;
					}
					case shelf::ui_action::type::launch_disc:
					{
						if (app.gd.missing())
						{
							// TB14: a disc game's saves and updates are in the game data folder too.
							ui.show_toast(localized_line(ui.language(), app.gd.missing_text()), 7.0f);
							break;
						}

						// PS5SX3 TB10: Cross on the disc item whose copy is ready and not in the library yet (a scan is on its way): the game is started by its
						// name in the games folder, as the disc request starts it.
						const shelf::disc_view& disc = app.disc.view();
						std::string why = "the disc is not ready";

#ifndef RPCS3_PS5_HOST
						// PS5SX3 TB16.2: a PS3 disc is a game: without the firmware it is not started (TB16: Mirror's Edge and Metal Gear Rising
						// played from the drive crashed at boot, every firmware library run as RPCS3's HLE), and the shelf says how the firmware
						// comes in. (The disc's copy in the library says it in its amber line.)
						shelf::game_entry disc_entry;
						disc_entry.title_id = disc.id;

						if (game_needs_firmware(disc_entry))
						{
							ps5::log::info("LAUNCHER", "the disc item (%s) not started: %s", disc.id.c_str(), k_no_firmware);
							ui.show_toast(ui.problem_text(firmware_problem(app)), 9.0f);
							break;
						}
#endif

						if (disc.st == shelf::disc_view::state::ready && disc_game_of(disc.launch, disc.id, disc.title, app.disc_pick, why, disc.games_dir))
						{
							app.have_disc_pick = true;
							result.kind = exit_kind::launch;
							result.game = k_disc_request;
							stop = true;
						}
						else
						{
							ps5::log::warning("LAUNCHER", "the disc item: %s", why.c_str());
						}

						break;
					}
					case shelf::ui_action::type::restore_defaults:
					{
						// PS5SX3 TB13: Cross on "Restore recommended settings?": the game's own configuration file (or every game's) goes aside as .bak, and
						// the launcher writes the recommended file at the game's next start (shelf_uninstall.h, restore_recommended).
						shelf::restore_result r;

						if (action.key.empty())
						{
							std::vector<std::string> paths;

							for (const shelf::game_entry& g : app.games)
							{
								paths.push_back(g.path);
							}

							ps5::log::stage("launcher: restore the recommended settings of every game");
							r = shelf::restore_recommended_all(custom_config_dir(), paths);
						}
						else if (const auto it = std::find_if(app.games.begin(), app.games.end(), [&](const shelf::game_entry& g) { return g.key == action.key; });
							it != app.games.end())
						{
							ps5::log::stage("launcher: restore the recommended settings of \"%s\" (%s)", it->title.c_str(), it->key.c_str());
							r = shelf::restore_recommended(custom_config_dir(), it->title_id, it->path);
						}
						else if (shelf::game_entry disc_game; disc_in_drive_game(app.disc.view(), action.key, disc_game))
						{
							// PS5SX3 TB15.3: the disc in the drive's options column, before the library has a copy of it: its title ID's configuration
							ps5::log::stage("launcher: restore the recommended settings of the disc in the drive \"%s\" (%s)", disc_game.title.c_str(), disc_game.key.c_str());
							r = shelf::restore_recommended(custom_config_dir(), disc_game.title_id, std::string());
						}

						for (const std::string& moved : r.moved)
						{
							ps5::log::info("LAUNCHER", "  put aside: %s -> %s.bak", moved.c_str(), moved.c_str());
						}

						if (!r.ok())
						{
							ps5::log::error("LAUNCHER", "restore the recommended settings: %s could not be put aside (errno %d)", r.error_path.c_str(), r.error_number);
						}
						else if (r.moved.empty())
						{
							ps5::log::info("LAUNCHER", "restore the recommended settings: no configuration file to put aside");
						}

						mark_own_configs(app.games); // (the amber lines go with the files)

						// (PS5SX3 TB13.1: the same check as the boot's; restore_recommended says the file it left, so this is only a last word)
						for (const shelf::game_entry& g : app.games)
						{
							if (g.own_config && (action.key.empty() || g.key == action.key))
							{
								ps5::log::warning("LAUNCHER", "restore the recommended settings: \"%s\" (%s) still has a configuration file of its own", g.title.c_str(), g.key.c_str());
							}
						}
						ui.restore_finished(r.moved.size(), r.ok());
						break;
					}
					case shelf::ui_action::type::quit:
						result.kind = exit_kind::quit;
						stop = true;
						break;
					default:
						break;
					}
				}

				shelf::ui::sound sound;

				while (ui.take_sound(sound))
				{
					if (keys_on)
					{
						app.sounds.play(static_cast<int>(sound));
					}
				}

				// PS5SX3 TB13: a game asked for while a package installs (or waits for the helper, or an update downloads): the install is stopped
				// first, with the shelf up, and the game starts when it has. (The launch used to close the display and wait for the install to end
				// in the dark: with the title's own writes that took minutes, and looked like a crash.)
				if (stop && result.kind == exit_kind::launch && defer_launch())
				{
					stop = false;
				}

				if (deferred_launch && !installing())
				{
					ps5::log::stage("launcher: the installation stopped: the game starts");
					result = *deferred_launch;
					break;
				}

				if (stop)
				{
					break;
				}

				if (data_quit_at && now >= *data_quit_at)
				{
					// PS5SX3 TB15: the root is chosen once a run: the next start uses the new place.
					ps5::log::stage("launcher: closing: PS5SX3's data is at its new place from the next start");
					result.kind = exit_kind::quit;
					break;
				}

				if (update_quit_at && now >= *update_quit_at)
				{
					// TB10: the installer is waiting for the title to close.
					ps5::log::stage("launcher: closing for the update (the installer starts PS5SX3 again when it is done)");
					result.kind = exit_kind::quit;
					break;
				}

				if (now >= next_disc_check)
				{
					next_disc_check = now + 1s;
					refresh_disc();
					refresh_home_tiles(); // (PS5SX3 game tiles)

					// PS5SX3 TB14: the game data folder: a move, a Start empty or a cleanup that ended, and its drive coming back or going away
					// (looked at every second while nothing runs). A change: the scan stops (it reads RPCS3's VFS configuration), the choice is
					// applied (vfs.yml, read again), and the library is looked at again; the games say why they cannot start while it is missing.
					game_data::ended ended;
					bool back = false;
					const bool ended_now = app.gd.take_ended(ended, ui.language());
					const bool changed = !ended_now && !app.scan.busy() && ui.idle() && app.gd.watch(back);

					if (ended_now || changed)
					{
						if ((ended_now && ended.switched) || changed)
						{
							app.scan.stop();

							if (ended_now || back) // (a drive that went away: ps5::hdd0::current() says so already, vfs.yml is the same)
							{
								apply_game_data(app.cfg.game_data_folder, false);
							}

							ui.set_game_data_now(app.gd.now(), app.gd.missing());
							mark_game_data(app.games, app.gd.missing(), app.gd.missing_text());
							ui.set_games(&app.games);
							app.packages_stopped = false;
							start_scan(app, false);
							ui.set_scanning(true);
							app.gd.measure();
						}

						const std::string text = ended_now ? ended.text :
							localized_line(ui.language(), back ? "The game data drive is connected again." : "The game data drive was disconnected: its games are hidden until it is back.");
						ps5::log::info("LAUNCHER", "the shelf says: %s", text.c_str());
						ui.show_toast(text, 8.0f);

						if (ended_now && ended.restart)
						{
							data_quit_at = now + 8s; // (PS5SX3 TB15)
						}
					}

					// (AI-assisted) A drive was connected or taken off since games were looked for: they are looked for again. The list kept offering the
					// games of a drive that was gone (half of the 74 starts that ended "not found" with 1.0), and those of a drive connected later only
					// came with Scan for games. Only once it has stayed so for 3 s (a drive that comes up, or drops out for a moment).
					if (const u32 drives = connected_drives(); drives != drives_now)
					{
						note_drives(app, drives);
						drives_now = drives;
						drives_since = now;
					}
					else if (drives != app.drives_seen && now - drives_since >= 3s && ui.idle() && !app.scan.busy() && !installing() && !app.uninstall.deleting() &&
						!app.gd.busy() && !app.caches.busy() && !deferred_launch && !update_quit_at && !data_quit_at)
					{
						bool games_gone = false;
						u32 bit = 1;

						for (const std::string& drive : ps5::hdd0::drive_list())
						{
							const bool gone = (app.drives_seen & ~drives & bit) != 0;

							for (const shelf::game_entry& g : app.games)
							{
								games_gone |= gone && ps5::hdd0::drive_of(g.path) == drive;
							}

							bit <<= 1;
						}

						ps5::log::info("LAUNCHER", "other drives are connected than at the last look for games: games are looked for again");

						if (games_gone)
						{
							ui.show_toast(localized_line(ui.language(), "A drive was disconnected: its games are hidden until it is back."), 6.0f);
						}

						start_scan(app, false);
						ui.set_scanning(true);
					}

					// TB10: the PS5SX3 Helper could not be started and a PS3 disc is in the drive.
					std::string notice;

					if (app.disc.take_notice(notice))
					{
						const std::string text = ui.problem_text(notice);
						ps5::log::info("LAUNCHER", "the shelf says: %s", text.c_str());
						ui.show_toast(text, 9.0f);
					}

					if (!deferred_launch && !app.gd.missing() && disc_request_pending()) // (TB14: not while the game data's drive is out)
					{
						result.kind = exit_kind::launch;
						result.game = k_disc_request;

						// (TB13: as a game asked for on the shelf, the install that runs is stopped first, the shelf up)
						if (!defer_launch())
						{
							break;
						}
					}
				}

				if (now >= next_sound_check || ui.launching() != launching_seen)
				{
					launching_seen = ui.launching();
					next_sound_check = now + 500ms;
					update_sounds();
				}

				int pins[2];
				ui.pinned(pins);
				const auto before_art = clock::now();
				art.update(dt, ui.art_order(), ui.art_center(), pins);
				const auto after_art = clock::now();

				painter.begin(static_cast<float>(disp.width()), static_cast<float>(disp.height()));
				shelf::frame frame;
				ui.draw(painter, frame.bg);

				for (const std::string& text : ui.take_untranslated())
				{
					ps5::log::warning("LAUNCHER", "no %s for \"%s\"", shelf::lang_english(ui.language()), text.c_str());
				}

				// TB9: a game the shelf did not start (its amber line and the toast said why): the log says so too, as it says a boot that failed.
				for (const std::string& key : ui.take_refused())
				{
					const auto g = std::find_if(app.games.begin(), app.games.end(), [&key](const shelf::game_entry& e) { return e.key == key; });

					if (g != app.games.end())
					{
						ps5::log::info("LAUNCHER", "\"%s\" (%s) not started: %s", g->title.c_str(), key.c_str(), g->problem.c_str());
					}
				}

				ui.prepare_names(app.atlas);
				const shelf::text_atlas::work ahead = app.atlas.take_work(); // (made while nothing moves: not what a name that comes up waits for)
				late.ahead += ahead.glyphs;
				late.ahead_longest = std::max(late.ahead_longest, ahead.ms);
				frame.ui = &painter;
				frame.atlas = &app.atlas;
				const auto before_draw = clock::now();

				if (!disp.draw(frame))
				{
					ps5::log::error("LAUNCHER", "drawing a frame failed: %s", disp.error().c_str());
					result.kind = exit_kind::failed;
					break;
				}

				frames++;

				if (frames == 1 && !app.splash_hidden)
				{
					// The launch splash is drawn above the title's frames until it is hidden.
					app.splash_hidden = true;
					const int32_t hidden = sceSystemServiceHideSplashScreen();
					ps5::log::stage("launcher: first frame presented; splash screen hidden (0x%08x)", static_cast<unsigned>(hidden));
				}

				if (const shelf::text_atlas::work letters = app.atlas.take_work(); now - session_start >= 1s)
				{
					const auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
					const double took = ms(clock::now() - now);
					late.count += took > late_ms;

					if (took > late.longest)
					{
						late.longest = took;
						late.at = ms(now - session_start) / 1000.0;
						late.menu = ms(before_draw - now);
						late.pictures = ms(after_art - before_art);
						late.letters = letters;
					}
				}

				save_state(app, false);

				if (now >= next_flush)
				{
					next_flush = now + 1s;
					ps5::log::flush();
				}

				// The display's vertical blank paces the loop; if a present ever returns at once, this does.
				if (clock::now() - now < 2ms)
				{
					std::this_thread::sleep_for(2ms);
				}
			}

			ps5::log::info("LAUNCHER", "session over after %llu frame(s)", static_cast<unsigned long long>(frames));
			ps5::log::info("LAUNCHER", "late frames: %llu took more than %.1f ms; the longest %.1f ms, %.1f s after the start: %.1f ms the menu's work (pictures %.1f ms), the rest "
				"drawing (%d new letter(s) %.1f ms) and waiting for the screen; %d letter(s) made ahead of time, at most %.1f ms in a frame", static_cast<unsigned long long>(late.count), late_ms, late.longest, late.at, late.menu,
				late.pictures, late.letters.glyphs, late.letters.ms, late.ahead, late.ahead_longest);

			if (account_action)
			{
				save_account(); // (left right after Save: waited for here, so that what was typed is kept)
			}

			// PS5SX3 TB19.7: the friends list's client is let go before a game (its np_handler makes the RPCN client it uses), without waiting: a
			// sign-in still connecting (RPCS3's connect blocks until the server answers) lets go of it once it returns. The next session signs in
			// again when the list opens.
			app.friends.close();
			// PS5SX3 friends: a game's sign-in says "RPCN connected" again, and a message in a game is a PS5 notification.
			rpcn::rpcn_client::s_ps5_quiet_login = false;
			ps5::friends::set_in_game(true);
			app.sounds.stop();
			save_state(app, true);
			result.language = ui.language();
			return result;
		}
	}

	bool run(const settings& cfg, const hooks& h)
	{
		ps5::log::stage("launcher: starting");

		if (!ps5::input::pad_service::get().start())
		{
			// Without controllers the launcher would show a menu nobody can use, but it can still be looked at.
			ps5::log::warning("LAUNCHER", "the pad service did not start: the launcher cannot be operated");
		}

		program app(cfg);
		app.gd.configure(cfg.game_data_folder); // TB14
		app.state.load(state_file());
		apply_friend_options(read_friend_options(app.state)); // PS5SX3 friends: also for a game started before the XMB shows
		app.cfg.added_folders = app.state.folders();
		apply_disc_copy_folder(app, true); // PS5SX3 TB15: for the PS5SX3 Helper
		retire_disc_choices();             // PS5SX3 TB18.1: no disc's old choice for every time it went in
		apply_disc_insert(app);            // PS5SX3 TB15.2: and what it does with a new disc (TB18.1: every disc put in)
		folder_page(app);                  // (and the folders a disc request may name)
		app.yml_popups = ps5::trophies::get_popups();
		app.fallback_font = find_fallback_font();
		shelf::load_embedded_fonts(app.atlas);
		// Russian and Greek are offered when the menu's own fonts can draw them (a capital Zhe, an alpha with tonos), in every face it uses.
		app.cyrillic = app.atlas.face_has(shelf::face::regular, 0x0416) && app.atlas.face_has(shelf::face::display_bold, 0x0416);
		app.greek = app.atlas.face_has(shelf::face::regular, 0x03AC) && app.atlas.face_has(shelf::face::display_bold, 0x03AC);
		ps5::log::info("LAUNCHER", "menu fonts: Cyrillic %s, Greek %s (Russian and Greek are offered only with them)", app.cyrillic ? "yes" : "no", app.greek ? "yes" : "no");

		if (!app.fallback_font.empty())
		{
			app.atlas.add_fallback(app.fallback_font.data());
		}

		std::unique_ptr<display> disp = make_display();
		bool first = true;
		bool first_session = true;

		while (!ps5::platform::exit_requested())
		{
			apply_display_setting(app.state, *disp);

			std::string error;

			if (!disp->open(error))
			{
				if (first)
				{
					ps5::platform::notify("RPCS3: the launcher could not start (" + error.substr(0, 80) + ")");
					return false;
				}

				ps5::platform::notify("RPCS3: the launcher could not come back after the game (" + error.substr(0, 80) + ")");
				break;
			}

			first = false;

			// PS5SX3 TB10: the PS5SX3 Helper (PS3 discs), started when it does not run (ps5_launcher_disc.h; ps5.yml's "Disc Helper"). PS5SX3 TB13:
			// before the scan, whose package pass writes through it (and waits for it, ps5_pkg_start.h): the pass at the start used to begin
			// before the helper was named at all, so an install an earlier run had not finished went in with the title's own (slow) writes.
			ps5::install::set_title_file_routing(app.cfg.helper_file_writes); // TB12.1
			app.disc.ensure_helper(app.cfg.disc_helper);

			// Every time the shelf comes up the library is looked at again (cheap: what is unchanged is remembered), after the new
			// packages are installed; the game updates are looked for when the title starts.
			const bool started_now = first_session; // (PS5SX3 TB17.5: a disc tile's start, below)
			start_scan(app, first_session);
			first_session = false;

			// PS5SX3 TB17.5: started from a PS3 disc's tile (a copy of PS5SX3 under the tile's title ID; the PS5SX3 Helper's disc_tile.c puts
			// ps5sx3-disc-tile.txt in its folder): the helper writes the start request when it sees this title come up, which may be a moment
			// after this look (the TB17.4 owner's first press: the request came 22 s late and the shelf took it). So, at the start, up to 4 s
			// for it; the helper writes none (and the shelf comes) when the disc is not ready to start or the press was the way back from a game.
			struct stat tile_marker{};

			if (started_now && !app.gd.missing() && !disc_request_pending() && ::stat("/app0/ps5sx3-disc-tile.txt", &tile_marker) == 0)
			{
				const auto t0 = std::chrono::steady_clock::now();

				while (!disc_request_pending() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(4))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(100));
				}

				ps5::log::info("LAUNCHER", "started from a disc tile: %s after %.1f s", disc_request_pending() ? "the start request came" : "no start request (the shelf)",
					std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
			}

			// A disc request (the PS5SX3 Helper's, logs/disc-launch.txt) waiting at the start: the game is started without the shelf showing.
			shelf::game_entry disc_game;
			bool have_disc_game = false;
			session_result session;

			// PS5SX3 game tiles: started from a game's home screen tile (ps5_launcher_hometile.h; its marker was read at the title's start): its game,
			// without the shelf, once (the shelf after it, in this process). A disc request waiting meanwhile is left (the helper's 60 s take it).
			bool tile_game = false;

			if (started_now && hometile::own().present)
			{
				if (app.gd.missing())
				{
					ps5::log::warning("HOMETILE", "started from a home screen tile while the game data's drive is not connected: the shelf");
				}
				else
				{
					tile_game = take_tile_start(app, disc_game);
				}
			}

			if (tile_game)
			{
				have_disc_game = true;
				session.kind = exit_kind::launch;
				session.game = k_disc_request;
				session.language = menu_language(app);
				ps5::log::stage("launcher: home screen tile %s: \"%s\" (%s)", hometile::own().tile.c_str(), disc_game.title.c_str(), disc_game.path.c_str());
			}
			else if (!app.gd.missing() && disc_request_pending() && take_disc_request(disc_game)) // (TB14: not while the game data's drive is out)
			{
				have_disc_game = true;
				session.kind = exit_kind::launch;
				session.game = k_disc_request;
				session.language = shelf::lang_of_console(console_system_language());
				ps5::log::stage("launcher: disc request for \"%s\" (%s)", disc_game.title.c_str(), disc_game.path.c_str());
			}
			else
			{
				session = run_session(*disp, app);
			}

#ifndef RPCS3_PS5_HOST
			// PS5SX3 TB16.2: a disc request is a PS3 disc's game: without the firmware it is not started (below), so the PS3's game screen is not
			// shown for it.
			const bool refused_disc = session.kind == exit_kind::launch && session.game == k_disc_request &&
				(have_disc_game ? game_needs_firmware(disc_game) : !firmware_usable() && !firmware_check_off());
#else
			const bool refused_disc = false;
#endif

			if (session.kind == exit_kind::launch && !game_boot_screen_disabled() && !refused_disc)
			{
				// The PS3's own screen for a game starting, while the display is still the launcher's.
				// (PS5SX3 TB23: with the PS3's game-start sound when the interface's sounds are on)
				play_game_boot_screen(*disp, app.atlas, app.splash_hidden, app.state.setting("sounds", "on") != "off");
			}

			disp->close();

			if (session.kind == exit_kind::launch && session.game == k_disc_request && !have_disc_game)
			{
				if (app.have_disc_pick)
				{
					// TB10: the shelf's disc item (its copy was not in the library yet).
					app.have_disc_pick = false;
					disc_game = app.disc_pick;
					have_disc_game = true;
					ps5::log::stage("launcher: the disc in the drive, from the shelf: \"%s\" (%s)", disc_game.title.c_str(), disc_game.path.c_str());
				}
				else
				{
					have_disc_game = take_disc_request(disc_game);
					ps5::log::stage("launcher: disc request from the shelf: %s", have_disc_game ? disc_game.path.c_str() : "not usable");
				}
			}

			if (session.kind == exit_kind::failed)
			{
				ps5::platform::notify("RPCS3: the launcher's display stopped working (see the log)");
				break;
			}

			if (session.kind != exit_kind::launch)
			{
				break;
			}

			if (!have_disc_game && (session.game < 0 || session.game >= static_cast<int>(app.games.size())))
			{
				continue;
			}

			// The scanner may still be reading (a network drive, a big folder): it is stopped, and picks up again on the shelf.
			app.scan.stop();

			const shelf::game_entry game = have_disc_game ? disc_game : app.games[static_cast<size_t>(session.game)];

#ifndef RPCS3_PS5_HOST
			// PS5SX3 TB18.1: a PS1 Classic is not started without the PS3 firmware's PS1 emulator (its home screen tile, a firmware gone since the
			// scan come here): the shelf comes back and says why.
			if (ps1_emulator_missing(game))
			{
				ps5::log::warning("LAUNCHER", "\"%s\" (%s) not started: %s (%s is not there)", game.title.c_str(), game.title_id.c_str(),
					shelf::k_problem_no_ps1_emulator, shelf::ps1_emulator_path().c_str());
				app.notice = shelf::k_problem_no_ps1_emulator;
				app.notice_problem = true;
				continue;
			}

			// PS5SX3 TB16.2: a PS3 game is not started without the PS3 firmware, whichever way it was asked for (the shelf refuses a game of the
			// library with that problem already; a disc request, the disc item, a firmware gone since the scan come here): the shelf comes back
			// and says why and how the firmware comes in. Test programs and homebrew start (game_needs_firmware).
			if (game_needs_firmware(game))
			{
				ps5::log::warning("LAUNCHER", "\"%s\" (%s) not started: %s (%s; <root>/flags/nofirmwarecheck starts it all the same)", game.title.c_str(),
					game.title_id.c_str(), k_no_firmware, ps5::firmware::libraries_status() == ps5::firmware::libraries_state::incomplete ?
					"the firmware's installation did not finish" : "no PS3 firmware");
				app.notice = firmware_problem(app);
				app.notice_problem = true;
				continue;
			}
#endif

			keep_title_settings({game.title_id}); // (the scan that was just stopped may not have come to it)

			// What is known to help the game (the recommended settings) is decided first, from the files as they are before anything is written, and
			// told to the three that use it: the game's custom configuration, the patch engine (the patches and the settings of the frame-rate
			// patches go together: both on or both off), and the notice that the first start with a recommended firmware library takes longer.
			const game_defaults defaults = decide_game_defaults(game, app.state.find(game.key));
			ps5::log::info("LAUNCHER", "%s", defaults.log_line.c_str());
			prepare_firmware_libraries(game, app.state.game(game.key)); // the firmware libraries chosen for the game or recommended, over the global list
			std::string note;
			shelf::apply_game_options(custom_config_dir(), game_configs_dir(), game_configs_wiki_dir(), game, app.state.find(game.key), note, &defaults.apply);
			ps5::patchdefaults::set_plan(defaults.patches);
			// PS5SX3 TB9 (the owner: the shelf's choices win): a game with a configuration file of its own, which RPCS3 reads instead of the
			// launcher's, gets the options chosen for it over that file at each of its boots (in memory: the file is not changed).
			hand_over_own_config_options(game, app.state.find(game.key), defaults.plan.off == shelf::defaults_off::own_config);
			notify_first_library_start(game, app.state.game(game.key), session.language);

			if (!note.empty())
			{
				ps5::log::warning("LAUNCHER", "%s", note.c_str());
				ps5::platform::notify("RPCS3: " + note);
			}

			apply_trophy_settings(app, session.language);
			apply_hud_setting(app);
			ps5::dialogs::configure(app.state.setting("system_dialogs", "classic") == "ps5", session.language);
			struct reset_system_dialogs
			{
				~reset_system_dialogs() { ps5::dialogs::configure(false, shelf::lang::en); }
			} dialog_guard;
			apply_frame_generation(app, h, disp->refresh_hz(), game);
			apply_dedicated_ppu_core(app, h, game); // PS5SX3 TB19
			apply_multithreaded_rsx(app, game); // PS5SX3 TB19
			apply_game_language(app, game);
			ps5::audio::reset_force_stereo();
			ps5::gameaudio::set_wanted(app.state.setting("game_audio", "stereo"));
			apply_button_mapping(app, h, game); // PS5SX3 TB21; TB23: the USB pads too
			ensure_disc_empty_dir(game); // PS5SX3 TB23

			// PS5SX3 TB23: its updates first when the scan's pass did not get to them in this run (update_game_now). After 1.0: once a run, and those of
			// the disc in the drive, which that pass does not ask for (the scan's job is over here, so nobody else has `packages`)
			if ((!app.updates_done || ps5::discplay::is_image_path(game.path)) && !app.packages.updates_looked.contains(game.title_id) && !app.packages.no_update_server)
			{
				update_game_now(app, game, false);
			}
			app.state.save(state_file());

			// PS5SX3 TB15: a disc played from the drive: its image (the helper's disc read service) before the game, and the game stopped when
			// the disc cannot be read any more (taken out, a part that does not read).
			const bool from_drive = ps5::discplay::is_image_path(game.path);

			if (from_drive)
			{
				std::string why;
				std::string notice;

				if (!ps5::discplay::begin(game.title_id, why, notice))
				{
					ps5::log::warning("LAUNCHER", "\"%s\" is not started from the drive: %s", game.title.c_str(), why.c_str());
					app.notice = localized_line(session.language, notice);
					app.notice_problem = false;
					ps5::gameoptions::clear();
					continue;
				}
			}

			ps5::log::stage("launcher: starting \"%s\" (%s)", game.title.c_str(), game.path.c_str());
			// (2026-11-22, the owner: "count everyone anonymously") this console in PS5SX3's players by game while the game runs (no name, no account)
			ps5::social::anon_playing_start(game.title_id, game.title, app.state.setting("anon_count", "on") != "off");

			// PS5SX3 TB23 (AI-assisted): the game's folder of its disc, for each start (RPCS3 keeps the last one it was given): a multi-game disc
			// image's other game boots from its own folder, PS3_GM01, ... (RPCS3 PR 18571: Emulator::Load takes <image>/<folder>/USRDIR/EBOOT.BIN
			// and mounts that folder as /dev_bdvd/PS3_GAME); every other game from PS3_GAME. (A disc folder's other game is booted by its own
			// folder's path: Emulator::GetBdvdDir names its folder then.)
			Emu.SetGameDir(shelf::is_image_extra_game(game) ? game.game_dir : std::string("PS3_GAME"));

			if (!game.game_dir.empty())
			{
				ps5::log::info("LAUNCHER", "\"%s\" is a game of a multi-game disc: its folder %s of %s", game.title.c_str(), game.game_dir.c_str(), game.path.c_str());
			}

			leave_chord chord;
			// PS5SX3 game tiles: in a tile's process, the run file while the game runs (the PS5 starting the tile's app again right after it is the
			// way back to the shelf, not a new press); touched from the leave predicate, which run_program polls (savestate boots too).
			hometile::run_begin(game.key);
			// PS5SX3 TB23: a disc game's first start: its updates right after its disc's own data (or without any), in the boot (ps5_boot_update.h)
			ps5::bootupdate::set([&app, game](const std::string& id, bool own_data)
			{
				// (not for a disc without own data when this run has found no update server: the look before the start said so already)
				if (id == game.title_id && (own_data || !app.packages.no_update_server))
				{
					update_game_now(app, game, true, own_data);
				}
			});
			struct boot_update_off
			{
				~boot_update_off() { ps5::bootupdate::set({}); }
			} boot_update_guard;
			ps5::drivewait::begin();
			const bool game_notifications = app.state.setting("game_notifications", app.cfg.game_notifications ? "on" : "off") != "off";
			const game_run run = h.run_game(game.path, game_notifications, [&chord, from_drive]()
			{
				hometile::run_touch();
				return chord() || (from_drive && ps5::discplay::should_stop());
			});
			hometile::run_end();
			ps5::gameoptions::clear(); // (the next game's boots get only what is handed over for it)
			const std::string drive_failure = from_drive ? ps5::discplay::failure_text() : ps5::drivewait::failure_text();

			if (from_drive)
			{
				ps5::discplay::end();
			}

			// PS5SX3 TB18.1: a game whose updates wait for its disc's own data: a start that booted without RPCS3's mark of that data coming is
			// counted (after a few the wait ends, ps5_launcher_packages.cpp); a start that put the data in lets them go in at the next look.
			note_disc_data_start(game.title_id, run.booted);

			shelf::game_state& st = app.state.game(game.key);
			st.last_played = static_cast<int64_t>(std::time(nullptr));

			if (run.booted)
			{
				st.play_seconds += static_cast<int64_t>(run.seconds + 0.5);
			}
			else
			{
				// TB9: what the game's files say, when they explain it (the firmware it needs, the licence it lacks): what to do, not only RPCS3's words.
				app.notice = run.problem.empty() ? "The game did not start: " + run.text : run.problem;
				app.notice_problem = !run.problem.empty();
			}

			if (!drive_failure.empty())
			{
				// TB15: why a game played from the drive stopped (the disc out, a part of it that did not read; or its USB drive gone), over RPCS3's own words
				ps5::log::warning("LAUNCHER", "\"%s\": %s", game.title.c_str(), drive_failure.c_str());
				app.notice = localized_line(session.language, drive_failure);
				app.notice_problem = false;
			}

			app.state.touch();
			app.state.save(state_file());
			ps5::log::stage("launcher: \"%s\" %s after %.0f s: %s", game.title.c_str(), run.left ? "was left" : run.booted ? "ended" : "did not start", run.seconds,
				run.text.c_str());

			if (run.stuck)
			{
				// The game's renderer still holds the console's screen: opening the launcher's own display now would fail (and once crashed
				// in the driver's swapchain code). The title leaves, and the console is left with a title it can close.
				ps5::log::error("LAUNCHER", "\"%s\" could not be stopped: the launcher cannot come back, the title leaves", game.title.c_str());
				ps5::platform::notify("RPCS3: the game could not be stopped (see the log): leaving RPCS3");
				break;
			}
		}

		save_state(app, true);
		ps5::log::stage("launcher: done");
		leave(app);
		return true;
	}
}
