// RPCS3-PS5 launcher (PS5SX3 TB10): the PS5SX3 Helper and the PS3 disc in the drive (see ps5_launcher_disc.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_disc.h"

#include "ps5/filesystem/ps5_disc_play.h"
#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_elf_loader.h"
#include "ps5/platform/ps5_testbuild.h"

#include "Utilities/File.h"

#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>

namespace ps5::launcher
{
	namespace
	{
		using namespace std::chrono_literals;

		// How the last start of the helper went (from the thread that sends it).
		enum class start_outcome : int
		{
			none,
			sent,
			no_loader,
			send_failed,
			missing,  // no PS5SX3Helper.elf in the title folder
			unusable  // the file has no launch block
		};

		struct starter_state
		{
			std::atomic<bool> busy{false};
			std::atomic<int> outcome{static_cast<int>(start_outcome::none)};
		};

		// Never freed: a sending thread may outlive the launcher's objects.
		starter_state& starter()
		{
			static starter_state* const s = new starter_state();
			return *s;
		}

		struct send_job
		{
			std::vector<u8> elf;
			std::string why;
		};

		void* send_thread(void* arg)
		{
			std::unique_ptr<send_job> job(static_cast<send_job*>(arg));
			std::string detail;
			const ps5::loader::send_result r = ps5::loader::send(job->elf, detail);

			if (r == ps5::loader::send_result::sent)
			{
				ps5::log::info("HELPER", "the PS5SX3 Helper went to the ELF loader (%s): %s", job->why.c_str(), detail.c_str());
				starter().outcome = static_cast<int>(start_outcome::sent);
			}
			else
			{
				ps5::log::warning("HELPER", "the PS5SX3 Helper could not be started (%s): %s", ps5::loader::result_name(r), detail.c_str());
				starter().outcome = static_cast<int>(r == ps5::loader::send_result::no_loader ? start_outcome::no_loader : start_outcome::send_failed);
			}

			starter().busy = false;
			return nullptr;
		}

		std::string read_text(const std::string& path, usz max)
		{
			std::string text;
			std::FILE* f = std::fopen(path.c_str(), "rb");

			if (!f)
			{
				return text;
			}

			text.resize(max);
			text.resize(std::fread(text.data(), 1, max, f));
			std::fclose(f);
			return text;
		}

		std::string state_file()
		{
			return ps5::paths::logs_dir() + "disc-state.txt";
		}

		// The helper's start request for the game of the disc it serves (what ps5_launcher.cpp's disc_request_pending looks at), written a
		// moment before. One left behind (not taken while the game data's drive was out) holds nothing back after two minutes.
		std::string start_request_file()
		{
			return ps5::paths::logs_dir() + "disc-launch.txt";
		}

		bool start_request_waiting()
		{
			struct stat st{};

			if (::stat(start_request_file().c_str(), &st) != 0 || st.st_size <= 0)
			{
				return false;
			}

			const int64_t age = static_cast<int64_t>(std::time(nullptr)) - static_cast<int64_t>(st.st_mtime);
			return age >= -5 && age <= 120;
		}
	}

	helper_status read_helper_status()
	{
		helper_status s;
		const std::string path = ps5::paths::logs_dir() + "ps5sx3-helper.pid";
		struct stat st{};

		if (::stat(path.c_str(), &st) != 0)
		{
			return s;
		}

		s.file = true;
		s.beat_age = static_cast<int64_t>(std::time(nullptr)) - static_cast<int64_t>(st.st_mtime);
		const std::string text = read_text(path, 512);
		size_t at = 0;

		while (at < text.size())
		{
			const size_t end = std::min(text.find('\n', at), text.size());
			const std::string line = text.substr(at, end - at);
			at = end + 1;

			if (line.starts_with("pid="))
			{
				s.pid = std::atoi(line.c_str() + 4);
			}
			else if (line.starts_with("version="))
			{
				s.version = std::atoi(line.c_str() + 8);
			}
		}

		// (a little ahead is the clocks' rounding)
		s.alive = s.pid > 0 && s.beat_age >= -5 && s.beat_age <= 15;
		return s;
	}

	std::string helper_elf_path()
	{
#ifdef RPCS3_PS5_HOST
		if (const char* p = std::getenv("PS5_HELPER_ELF"); p && *p)
		{
			return p;
		}
#endif
		return ps5::paths::executable_dir() + "PS5SX3Helper.elf";
	}

	std::string helper_root()
	{
		const std::string& root = ps5::paths::root();
		constexpr std::string_view app = "/app0";

		if (root == app || root.starts_with("/app0/"))
		{
			// The helper does not see the title's /app0: the same folder by its path in /data.
			const ps5::paths::detail::root_places places = ps5::paths::detail::console_places();
			const std::string folder = ps5::paths::detail::find_title_folder(places.app_dir, places.title_dirs);

			if (!folder.empty())
			{
				return folder + root.substr(app.size());
			}
		}

		return root;
	}

	usz find_launch_block(const std::vector<u8>& elf)
	{
		const usz n = sizeof(k_helper_launch_marker) - 1;
		usz found = umax;

		for (usz i = 0; i + k_helper_launch_size <= elf.size(); i++)
		{
			if (elf[i] == static_cast<u8>(k_helper_launch_marker[0]) && std::memcmp(elf.data() + i, k_helper_launch_marker, n) == 0)
			{
				if (found != umax)
				{
					return umax; // twice: not the block
				}

				found = i;
			}
		}

		return found;
	}

	int launch_block_version(const std::vector<u8>& elf)
	{
		const usz at = find_launch_block(elf);

		if (at == umax)
		{
			return 0;
		}

		u32 version = 0;
		std::memcpy(&version, elf.data() + at + 32, sizeof(version));
		return static_cast<int>(version);
	}

	bool fill_launch_block(std::vector<u8>& elf, const std::string& root, const std::string& sender, u32 flags)
	{
		const usz at = find_launch_block(elf);

		if (at == umax || root.size() >= 512)
		{
			return false;
		}

		// helper_launch: marker[32], version, magic, size, flags, root[512], sender[64]
		u8* const block = elf.data() + at;
		const u32 magic = k_helper_launch_magic;
		const u32 size = static_cast<u32>(k_helper_launch_size);
		std::memcpy(block + 36, &magic, sizeof(magic));
		std::memcpy(block + 40, &size, sizeof(size));
		std::memcpy(block + 44, &flags, sizeof(flags)); // (PS5SX3 TB15: helper 11 reads it; an older one leaves it)
		std::memset(block + 48, 0, 512 + 64);
		std::memcpy(block + 48, root.data(), root.size());
		std::memcpy(block + 48 + 512, sender.data(), std::min<usz>(sender.size(), 63));
		return true;
	}

	namespace
	{
		std::mutex g_copy_folders_mutex;
		std::vector<std::string> g_copy_folders; // set_disc_copy_folders()

		std::string slashed(std::string s)
		{
			if (s.empty() || s.back() != '/')
			{
				s += '/';
			}

			return s;
		}
	}

	void set_disc_copy_folders(std::vector<std::string> folders)
	{
		for (std::string& f : folders)
		{
			f = slashed(std::move(f));
		}

		std::lock_guard lock(g_copy_folders_mutex);
		g_copy_folders = std::move(folders);
	}

	std::string disc_folder_of(const std::string& games_dir)
	{
		const std::string f = slashed(games_dir);

		if (games_dir.empty() || f == slashed(helper_root() + "/games") || f == ps5::paths::games_dir() || f.find("/../") != std::string::npos)
		{
			return ps5::paths::games_dir();
		}

		std::lock_guard lock(g_copy_folders_mutex);
		return std::find(g_copy_folders.begin(), g_copy_folders.end(), f) != g_copy_folders.end() ? f : ps5::paths::games_dir();
	}

	bool disc_in_drive_game(const shelf::disc_view& disc, const std::string& key, shelf::game_entry& game)
	{
		std::string why;
		shelf::game_entry g;

		if (key.empty() || !disc.present() || !disc_game_of(std::string(ps5::discplay::k_launch_name), disc.id, disc.title, g, why) || g.key != key)
		{
			return false;
		}

		game = std::move(g);
		return true;
	}

	bool disc_game_of(const std::string& name, const std::string& id_text, const std::string& title, shelf::game_entry& game, std::string& why,
		const std::string& folder)
	{
		// PS5SX3 TB15: the disc played from the drive: its image is made when the game starts (ps5::discplay::begin()).
		if (name == ps5::discplay::k_launch_name)
		{
			std::string id;

			for (const char c : id_text)
			{
				if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
				{
					id += c;
				}
			}

			if (id.empty())
			{
				why = "the disc to play from the drive has no title ID";
				return false;
			}

			game = {};
			game.key = id;
			game.title = title.empty() ? id : title;
			game.title_id = id;
			game.path = ps5::discplay::image_path(id);
			game.kind = "Disc image";
			game.region = shelf::region_of(id);
			return true;
		}

		// A folder of the games folder, by its name alone.
		if (name.empty() || name.find('/') != std::string::npos || name.find('\\') != std::string::npos || name.find("..") != std::string::npos)
		{
			why = fmt::format("\"%s\" is not a folder name of the games folder", name);
			return false;
		}

		// TB15: the disc copy folder the helper named, when it is one of the game folders.
		const std::string dir = disc_folder_of(folder);

		if (!folder.empty() && dir == ps5::paths::games_dir() && slashed(folder) != slashed(helper_root() + "/games") && slashed(folder) != dir)
		{
			why = fmt::format("%s is not a folder of the game folders", folder);
			return false;
		}

		const std::string path = dir + name;
		struct stat st{};

		// An encrypted disc may be there as an image (<Title> (<ID>).iso, with its key next to it as .dkey), not as a folder.
		const bool is_iso = name.size() > 4 && (name.compare(name.size() - 4, 4, ".iso") == 0 || name.compare(name.size() - 4, 4, ".ISO") == 0);

		if (is_iso)
		{
			if (::stat(path.c_str(), &st) != 0 || st.st_size <= 0)
			{
				why = fmt::format("the image %s is not there", path);
				return false;
			}
		}
		else if (::stat((path + "/PS3_GAME/PARAM.SFO").c_str(), &st) != 0)
		{
			why = fmt::format("%s holds no PS3_GAME/PARAM.SFO", path);
			return false;
		}

		std::string id;

		for (const char c : id_text)
		{
			if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
			{
				id += c;
			}
		}

		game = {};
		game.key = id.empty() ? name : id;
		game.title = title.empty() ? name : title;
		game.title_id = id;
		game.path = path;
		game.kind = is_iso ? "Disc image" : "Game folder";
		game.region = shelf::region_of(id);
		return true;
	}

	namespace
	{
		std::string disc_choice_file()
		{
			return ps5::paths::config_dir() + "disc-play.txt";
		}

		std::string disc_insert_file()
		{
			return ps5::paths::config_dir() + "disc-insert.txt";
		}

		// PS5SX3 TB18.1
		std::string disc_now_file()
		{
			return ps5::paths::logs_dir() + "disc-choice.txt";
		}

		std::string disc_game_folders_file()
		{
			return ps5::paths::config_dir() + "disc-game-folders.txt";
		}

		// A small file for the helper: written whole, then renamed over the old one (the helper never reads half of it), 0666.
		bool write_whole(const std::string& path, const std::string& text, const char* channel)
		{
			const std::string tmp = path + ".tmp";
			std::FILE* f = std::fopen(tmp.c_str(), "wb");

			if (!f)
			{
				ps5::log::error(channel, "%s cannot be written (errno %d)", tmp.c_str(), errno);
				return false;
			}

			const bool wrote = std::fwrite(text.data(), 1, text.size(), f) == text.size();
			const bool closed = std::fclose(f) == 0;
			::chmod(tmp.c_str(), 0666);

			if (!wrote || !closed || std::rename(tmp.c_str(), path.c_str()) != 0)
			{
				ps5::log::error(channel, "%s cannot be written (errno %d)", path.c_str(), errno);
				std::remove(tmp.c_str());
				return false;
			}

			return true;
		}
	}

	std::string disc_insert_mode()
	{
		const std::string text = read_text(disc_insert_file(), 4096);
		std::string mode = "copy";
		size_t at = 0;

		while (at < text.size())
		{
			const size_t end = std::min(text.find('\n', at), text.size());
			std::string line = text.substr(at, end - at);
			at = end + 1;

			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}

			if (line.starts_with("when="))
			{
				const std::string v = line.substr(5);
				mode = v == "ask" || v == "play" ? v : "copy";
			}
		}

		return mode;
	}

	std::string disc_insert_value(const std::string& setting)
	{
		return setting == "copy" ? "copy" : "play";
	}

	bool write_disc_insert(const std::string& when)
	{
		const std::string v = disc_insert_value(when);
		const std::string text = "# PS5SX3: what the PS5SX3 Helper does with every PS3 disc put in (Settings > Library Settings > PS3 discs).\n"
			"# The title writes it: play (from the disc) or copy (to the disc copy folder). The person's choice for one disc holds until it comes out.\n"
			"when=" + v + "\n";

		if (!fs::write_file(disc_insert_file(), fs::rewrite, text))
		{
			ps5::log::error("DISC", "%s could not be written: %s", disc_insert_file().c_str(), fmt::format("%s", fs::g_tls_error).c_str());
			return false;
		}

		ps5::log::info("DISC", "every PS3 disc put in: %s (a finished copy is played, never copied again by itself)", v == "play" ? "played from the disc" :
			"copied to the disc copy folder");
		return true;
	}

	bool disc_choice_play(const std::string& id)
	{
		if (id.empty())
		{
			return false;
		}

		const std::string text = read_text(disc_choice_file(), 64 * 1024);
		bool play = disc_insert_mode() != "copy"; // (TB15.2: no line of its own: the setting for a new disc, as helper 13 reads it)
		size_t at = 0;

		while (at < text.size())
		{
			const size_t end = std::min(text.find('\n', at), text.size());
			std::string line = text.substr(at, end - at);
			at = end + 1;

			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}

			if (line.size() > id.size() && line.starts_with(id) && line[id.size()] == '=')
			{
				play = line.substr(id.size() + 1) == "play"; // (the last line for the disc counts, as the helper reads it)
			}
		}

		return play;
	}

	bool set_disc_choice(const std::string& id, bool play)
	{
		const std::string path = disc_choice_file();
		const std::string old = read_text(path, 64 * 1024);
		std::string text;
		size_t at = 0;

		while (at < old.size())
		{
			const size_t end = std::min(old.find('\n', at), old.size());
			std::string line = old.substr(at, end - at);
			at = end + 1;

			if (!line.empty() && line.back() == '\r')
			{
				line.pop_back();
			}

			if (line.empty() || (line.size() > id.size() && line.starts_with(id) && line[id.size()] == '='))
			{
				continue;
			}

			text += line + "\n";
		}

		text += id + (play ? "=play\n" : "=copy\n");

		if (!write_whole(path, text, "DISCPLAY"))
		{
			return false;
		}

		ps5::log::info("DISCPLAY", "%s: the person chose to %s (an older PS5SX3 Helper: config/disc-play.txt)", id.c_str(), play ? "play it from the drive" : "copy it to the console");
		return true;
	}

	bool write_disc_choice(const shelf::disc_view& disc, const std::string& choice, uint64_t at)
	{
		const std::string text = shelf::disc_choice_text(disc, choice, at);

		if (text.empty())
		{
			ps5::log::warning("DISCPLAY", "no choice written for the disc in the drive (title ID \"%s\", since %lld, choice %s)", disc.id.c_str(),
				static_cast<long long>(disc.since), choice.c_str());
			return false;
		}

		if (!write_whole(disc_now_file(), text, "DISCPLAY"))
		{
			return false;
		}

		ps5::log::info("DISCPLAY", "%s: the person chose to %s, this time it is in (%s)", disc.id.c_str(), choice == "play" ? "play it from the drive" :
			choice == "again" ? "copy it again" : disc.copied ? "play its finished copy" : "copy it", disc_now_file().c_str());
		return true;
	}

	void retire_disc_choices()
	{
		const std::string path = disc_choice_file();

		if (!fs::is_file(path))
		{
			return;
		}

		const std::string old = path + ".old";
		std::remove(old.c_str());

		if (std::rename(path.c_str(), old.c_str()) != 0)
		{
			ps5::log::warning("DISC", "%s could not be put aside (errno %d): a PS5SX3 Helper of this title does not read it", path.c_str(), errno);
			return;
		}

		ps5::log::info("DISC", "%s (the choice kept for every time each disc went in) put aside as %s: every PS3 disc put in starts in the "
			"PS3 discs setting, and a choice for one disc holds until it comes out", path.c_str(), old.c_str());
	}

	void write_disc_game_folders(const std::vector<std::string>& folders)
	{
		// (the root's own folders are left out: the helper looks in <root>/games itself, and the title's root may be under /app0, which the
		// helper sees elsewhere: a disc state naming another folder of the root would not be taken, disc_folder_of)
		const std::string root = slashed(ps5::paths::root());
		const std::string helper = slashed(helper_root());
		std::vector<std::string> out;

		for (const std::string& f : folders)
		{
			const std::string p = slashed(f);

			if (p.starts_with(root) || p.starts_with(helper) || p.starts_with("/app0/") || p == "/")
			{
				continue;
			}

			out.push_back(p);
		}

		const std::string text = shelf::disc_game_folders_text(out);
		static std::string s_written;

		if (text == s_written || read_text(disc_game_folders_file(), 64 * 1024) == text)
		{
			s_written = text;
			return;
		}

		if (write_whole(disc_game_folders_file(), text, "DISC"))
		{
			s_written = text;
			ps5::log::info("DISC", "the game folders a finished copy of a PS3 disc is looked for in (%s): %zu", disc_game_folders_file().c_str(), out.size());
		}
	}

	void disc_watch::ensure_helper(bool enabled)
	{
		m_enabled = enabled;

		// PS5SX3 TB11: the package installs write through the helper's write service while the helper may run (ps5_install_writer.h).
		static int s_install_writes = -1;

		if (s_install_writes != (enabled ? 1 : 0))
		{
			s_install_writes = enabled ? 1 : 0;
			ps5::install::use_helper(enabled ? ps5::paths::root() : std::string(), {.root = helper_root()});
		}

		if (!enabled)
		{
			if (!m_told_off)
			{
				m_told_off = true;
				ps5::log::info("HELPER", "ps5.yml's Disc Helper is false: the PS5SX3 Helper is not started (PS3 discs are not copied)");
			}

			return;
		}

		const auto now = std::chrono::steady_clock::now();

		if ((m_tried && now - m_last_try < 120s) || starter().busy.load())
		{
			return;
		}

		const helper_status hs = read_helper_status();

		// (the title's helper is read once; while one of its version, or a newer one, runs nothing more is done)
		if (hs.alive && m_built > 0 && hs.version >= m_built)
		{
			return;
		}

		const std::string path = helper_elf_path();
		std::vector<u8> elf;

		if (const fs::file f(path); f && f.size() > 0 && f.size() < (16u << 20))
		{
			elf.resize(static_cast<usz>(f.size()));

			if (f.read_at(0, elf.data(), elf.size()) != elf.size())
			{
				elf.clear();
			}
		}

		const int built = elf.empty() ? 0 : launch_block_version(elf);
		m_built = built;

		if (built <= 0)
		{
			if (!m_tried)
			{
				ps5::log::warning("HELPER", "%s %s: the PS5SX3 Helper cannot be started (PS3 discs are not copied)%s", path.c_str(),
					elf.empty() ? "is not there (or cannot be read)" : "has no launch block", hs.alive ? fmt::format("; one runs (pid %d, version %d)", hs.pid, hs.version).c_str() : "");
			}

			m_tried = true;
			m_last_try = now;
			starter().outcome = static_cast<int>(elf.empty() ? start_outcome::missing : start_outcome::unusable);
			return;
		}

		std::string why;

		if (hs.alive)
		{
			if (hs.version == built)
			{
				if (!m_told_running)
				{
					m_told_running = true;
					// (what the title's kill(pid, 0) says of it, for the log only: whether the title may look at another process at all is not known)
					const int probe = ::kill(hs.pid, 0) == 0 ? 0 : errno;
					ps5::log::info("HELPER", "the PS5SX3 Helper runs (pid %d, version %d, heartbeat %lld s ago; kill(pid, 0): %s)", hs.pid, hs.version,
						static_cast<long long>(hs.beat_age), probe == 0 ? "there" : probe == EPERM ? "there, not ours to signal" : probe == ESRCH ? "no such process" : "?");
				}

				return;
			}

			if (hs.version > built)
			{
				// (TB14.2: a newer helper, sent from a PC or by a newer title, is kept: only an older one is replaced)
				if (!m_told_newer)
				{
					m_told_newer = true;
					ps5::log::info("HELPER", "the PS5SX3 Helper that runs (pid %d) is version %d, newer than the title's %d: kept", hs.pid, hs.version, built);
				}

				return;
			}

			// PS5SX3 TB18: nor while the game of the disc it serves waits to be started: its start request (logs/disc-launch.txt), which the
			// launcher takes right after this look. After an update the helper starts the new title into the disc's game; replacing the helper
			// then stopped its disc read service under that start ("no disc is served": the shelf came instead and the disc was started a second
			// time from it) and took away the tile it was making (TB17.4, a disc played from the drive: helper 19 replaced 4 s after its start
			// request, the disc served again by helper 20 only 10 s later). The next look, when the shelf comes back after that game, decides again.
			if (start_request_waiting())
			{
				ps5::log::info("HELPER", "the PS5SX3 Helper that runs is version %d, the title's %d: left running while the game of its disc waits to be "
					"started (its start request, %s); replaced when the shelf comes back", hs.version, built, start_request_file().c_str());
				return;
			}

			m_tried = true;
			m_last_try = now;
			const shelf::disc_view disc = shelf::parse_disc_state(read_text(state_file(), 8192));

			if (disc.busy())
			{
				ps5::log::info("HELPER", "the PS5SX3 Helper that runs is version %d, the title's %d: left running while it is %s a disc", hs.version, built,
					shelf::disc_state_name(disc.st));
				return;
			}

			why = fmt::format("version %d runs, older than the title's %d: replacing it", hs.version, built);
		}
		else
		{
			m_tried = true;
			m_last_try = now;
			why = hs.file ? fmt::format("its heartbeat is %lld s old", static_cast<long long>(hs.beat_age)) : std::string("not running");
		}

		const std::string root = helper_root();

		if (!fill_launch_block(elf, root, PS5SX3_TEST_BUILD_TEXT, ps5::paths::root_missing() ? k_helper_root_missing : 0))
		{
			ps5::log::error("HELPER", "the PS5SX3 Helper's launch block could not take the root %s: not started", root.c_str());
			starter().outcome = static_cast<int>(start_outcome::unusable);
			return;
		}

		auto job = std::make_unique<send_job>();
		job->elf = std::move(elf);
		job->why = fmt::format("%s; version %d, root %s", why, built, root);
		ps5::log::info("HELPER", "starting the PS5SX3 Helper: %s", job->why.c_str());
		starter().busy = true;

		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		pthread_t thread;
		send_job* const raw = job.release();
		const int r = pthread_create(&thread, &attr, send_thread, raw);
		pthread_attr_destroy(&attr);

		if (r != 0)
		{
			delete raw;
			starter().busy = false;
			ps5::log::error("HELPER", "no thread to send the PS5SX3 Helper (error %d)", r);
		}
	}

	bool disc_watch::poll(const std::vector<shelf::game_entry>& games, shelf::disc_view& out)
	{
		shelf::disc_view v;
		const helper_status hs = read_helper_status();

		// The helper's word counts only while it runs: a state it left behind is not a disc in the drive.
		if (hs.alive)
		{
			v = shelf::parse_disc_state(read_text(state_file(), 8192));
		}

		v.game = shelf::match_disc_game(v, games, disc_folder_of(v.games_dir)); // (TB15: a disc copy folder's copy too)
		v.can_play = v.present() && hs.version >= 12;            // (the disc read service: helper 12)

		// PS5SX3 TB15: played from the drive (helper 12). TB18.1: the helper's mode= says it (this time's way); an older helper writes none,
		// and config/disc-play.txt says it as before.
		if (v.mode.empty())
		{
			v.play_chosen = v.present() && disc_choice_play(v.id);
		}

		// PS5SX3 TB18.1: a choice made a moment ago that the helper has not taken yet (it looks every 2 s): the disc as chosen.
		if (m_pending.at)
		{
			const bool same_disc = v.present() && !v.mode.empty() && v.id == m_pending.id && v.since == m_pending.since;

			if (same_disc && v.choice_at != m_pending.at && std::chrono::steady_clock::now() - m_pending.when < 10s)
			{
				v.play_chosen = m_pending.choice == "play";
				v.mode = v.play_chosen ? "play" : "copy";
			}
			else
			{
				m_pending = {};
			}
		}

		// The helper could not be started: a notice when a PS3 disc's files show in the drive (once for each disc).
		const auto outcome = static_cast<start_outcome>(starter().outcome.load());

		if (m_enabled && !hs.alive && outcome != start_outcome::none && outcome != start_outcome::sent)
		{
			struct stat st{};
			const bool disc = ::stat("/mnt/disc/PS3_GAME/PARAM.SFO", &st) == 0;

			if (disc && !m_notice_given)
			{
				m_notice_given = true;
				m_notice = outcome == start_outcome::missing ?
					"A PS3 disc is in the drive, but this PS5SX3 has no PS5SX3 Helper (PS5SX3Helper.elf in its folder) to copy it." :
					outcome == start_outcome::no_loader ? "A PS3 disc is in the drive, but the PS5SX3 Helper could not be started: no ELF loader answered on port 9021." :
					"A PS3 disc is in the drive, but the PS5SX3 Helper could not be started (see the log).";
			}

			if (!disc)
			{
				m_notice_given = false;
			}
		}

		if (v == m_view)
		{
			return false;
		}

		m_view = v;
		out = v;
		return true;
	}

	bool disc_watch::choose(const shelf::disc_view& disc, const std::string& choice)
	{
		// (a number that is new for each choice, the same one made again too: the time in ms, past the last one)
		static uint64_t s_last = 0;
		uint64_t at = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
		at = std::max<uint64_t>(at, s_last + 1);
		s_last = at;

		if (!write_disc_choice(disc, choice, at))
		{
			return false;
		}

		m_pending.id = disc.id;
		m_pending.since = disc.since;
		m_pending.choice = choice;
		m_pending.at = at;
		m_pending.when = std::chrono::steady_clock::now();
		return true;
	}

	bool disc_watch::take_notice(std::string& english)
	{
		if (m_notice.empty())
		{
			return false;
		}

		english = std::move(m_notice);
		m_notice.clear();
		return true;
	}
}
