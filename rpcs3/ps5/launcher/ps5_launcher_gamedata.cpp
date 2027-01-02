// RPCS3-PS5 (PS5SX3 TB14): the game data folder's place, the program's part (see ps5_launcher_gamedata.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_launcher_gamedata.h"
#include "ps5_launcher_cache.h"

#include "ps5/filesystem/ps5_fsinfo.h"
#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/filesystem/ps5_rootloc.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/shelf/shelf_lang.h"

#include "Emu/system_utils.hpp"
#include "Emu/vfs_config.h"
#include "Utilities/Thread.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <chrono>
#include <map>
#include <mutex>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace ps5::launcher
{
	const char* const k_game_data_missing = "The game data drive is not connected: connect it, or choose Console storage in Settings > Library Settings > Game data location.";
	const char* const k_data_missing = "The drive with your PS5SX3 data is not connected: connect it and start PS5SX3 again, or choose Console storage in Settings > Library Settings > Game data location.";

	namespace
	{
		using clock = std::chrono::steady_clock;

		std::string strip(std::string s)
		{
			while (s.size() > 1 && s.back() == '/')
			{
				s.pop_back();
			}

			return s;
		}

		bool is_dir(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
		}

		// A drive's folder with a drive in it (ps5_hdd0.h mounted(): TB15.3, the file system ids a title gets are all 0, so the id alone said
		// "no drive" for every drive and Game data location listed none).
		bool mounted(const std::string& drive)
		{
			return ps5::hdd0::mounted(drive);
		}

		std::string tr(shelf::lang l, std::string_view english)
		{
			const std::string_view text = shelf::translate(l, english);
			return text.empty() ? std::string(english) : std::string(text);
		}

		// The type as the shelf shows it ("exFAT", "FAT32", "UFS").
		std::string fs_display(const std::string& type, ps5::hdd0::verdict v)
		{
			std::string t = type;
			std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

			if (t.find("exfat") != std::string::npos || (t.empty() && v == ps5::hdd0::verdict::exfat))
			{
				return "exFAT";
			}

			if (t.find("msdos") != std::string::npos || (t.empty() && v == ps5::hdd0::verdict::fat32))
			{
				return "FAT32";
			}

			if (t == "ufs")
			{
				return "UFS";
			}

			return type;
		}

		shelf::game_data_place::fs kind_of(ps5::hdd0::verdict v)
		{
			switch (v)
			{
			case ps5::hdd0::verdict::exfat: return shelf::game_data_place::fs::exfat;
			case ps5::hdd0::verdict::fat32: return shelf::game_data_place::fs::fat32;
			case ps5::hdd0::verdict::readonly: return shelf::game_data_place::fs::readonly;
			case ps5::hdd0::verdict::unknown: return shelf::game_data_place::fs::unknown;
			case ps5::hdd0::verdict::unsupported: return shelf::game_data_place::fs::unrecognised;
			default: return shelf::game_data_place::fs::ok;
			}
		}

		// A place's name in the language (as the shelf's ui::game_data_place_name).
		std::string place_name(shelf::lang l, const shelf::game_data_place& pl)
		{
			const char last = pl.drive.empty() ? '0' : pl.drive.back();
			const int number = last >= '0' && last <= '9' ? last - '0' + 1 : 1;

			if (pl.what == shelf::storage_place::kind::usb)
			{
				return tr(l, "USB drive") + " " + std::to_string(number);
			}

			if (pl.what == shelf::storage_place::kind::ext)
			{
				return tr(l, "Extended storage") + (number > 1 ? " " + std::to_string(number) : std::string());
			}

			return tr(l, "Console storage");
		}

		// PS5SX3 TB16.1: the title's root, which a title's statvfs() of a drive answers for (TB16: every drive "16 GB free of 64 GB", the
		// root's numbers): a drive's statvfs() that gives the same numbers is not the drive's.
		std::string sizes_root()
		{
			return strip(ps5::paths::root());
		}

		// TB16.1: the helper's free bytes where a move's copy goes (a drive's; TB19.8: the console's storage's too; -1 no helper, or no answer).
		long long helper_free(const std::string& to)
		{
			const std::string drive = ps5::hdd0::drive_of(to);

			if (drive.empty())
			{
				return ps5::install::console_free_bytes();
			}

			std::string why;
			const ps5::hdd0::helper_fs h = ps5::install::helper_fs_info(drive, why);
			return h.answered ? h.free_bytes : -1;
		}

		ps5::hdd0::config_files files()
		{
			ps5::hdd0::config_files cfg = ps5::hdd0::files_in(ps5::paths::config_dir());
			cfg.free_space = helper_free;
			cfg.root_for_sizes = sizes_root();
			return cfg;
		}

		// TB15: the place of PS5SX3's data (its root): the one in use, or the one the pointer names while its drive is not connected.
		std::string root_place()
		{
			return ps5::paths::root_missing() ? ps5::paths::root_wanted() : strip(ps5::paths::root());
		}

		// TB15: a place's PS5SX3 data folder: the console's next to eboot.bin, a drive's <drive>/PS5SX3/rpcs3.
		std::string root_folder_of(const shelf::game_data_place& pl)
		{
			return pl.drive.empty() ? ps5::rootloc::console_root(ps5::paths::title_folder()) : ps5::rootloc::root_on(pl.drive);
		}

		// The game data folder RPCS3 uses now (vfs.yml's, as RPCS3's configuration has it), no '/' at its end.
		std::string folder_in_use()
		{
			return strip(rpcs3::utils::get_hdd0_dir());
		}

		// The copy's writer: the PS5SX3 Helper's when it answers (ps5_install_writer.h make_writer: four lanes; the title's own calls for what it
		// does not write), the source read by the title.
		class helper_copier final : public ps5::hdd0::copier
		{
		public:
			bool copy(const std::vector<std::string>& folders, const std::vector<ps5::hdd0::copy_file>& files, const std::function<void(uint64_t)>& on_bytes,
				const std::atomic<bool>& stop, std::string& error) override
			{
				u64 total = 0;

				for (const ps5::hdd0::copy_file& f : files)
				{
					total += f.size;
				}

				std::mutex told;
				ps5::install::options opt;
				opt.lanes = 4;
				opt.expected_bytes = total;
				opt.label = "game data move";
				// TB16.1: the move's last pass (the files in use, ps5_hdd0.cpp) counts nothing: an empty on_bytes, which ended the title in TB16
				// with std::bad_function_call (a report of 2026-10-24) right before the switch.
				if (on_bytes)
				{
					opt.on_written = [&](u64 bytes)
					{
						std::lock_guard lock(told);
						on_bytes(bytes);
					};
				}

				auto w = ps5::install::make_writer(std::move(opt));
				m_name = std::string(w->name());

				for (const std::string& folder : folders)
				{
					if (!w->make_dir(folder))
					{
						error = w->error();
						return false;
					}
				}

				const auto give_up = [&](std::string why)
				{
					w->abort();
					w->finish();
					error = std::move(why);
					return false;
				};

				for (const ps5::hdd0::copy_file& f : files)
				{
					if (stop.load())
					{
						return give_up("stopped");
					}

					const int fd = ::open(f.from.c_str(), O_RDONLY);

					if (fd < 0)
					{
						return give_up(f.from + ": " + std::strerror(errno));
					}

					const u32 id = w->create(f.to, f.size, true);

					if (!id)
					{
						::close(fd);
						return give_up(w->error().empty() ? f.to + ": cannot be created" : w->error());
					}

					for (u64 at = 0; at < f.size;)
					{
						ps5::install::piece p = w->take();
						const usz want = static_cast<usz>(std::min<u64>(w->piece_size(), f.size - at));
						const ssize_t n = ::pread(fd, p.data, want, static_cast<off_t>(at));

						if (n <= 0 || stop.load())
						{
							w->release(std::move(p));
							::close(fd);
							return give_up(stop.load() ? std::string("stopped") : f.from + ": " + (n < 0 ? std::strerror(errno) : "shorter than it was"));
						}

						p.size = static_cast<usz>(n);
						w->write(id, at, std::move(p));
						at += static_cast<u64>(n);
					}

					::close(fd);
					w->close(id);

					if (w->failed())
					{
						return give_up(w->error());
					}
				}

				if (!w->finish())
				{
					error = w->error().empty() ? std::string("the writes did not all end") : w->error();
					return false;
				}

				m_summary = w->summary();
				return true;
			}

			std::string name() const override
			{
				return m_name;
			}

			std::string m_name = "the title";
			std::string m_summary;
		};
	}

	shelf::game_data_place game_data_place_of(const std::string& folder)
	{
		shelf::game_data_place p;
		p.folder = folder;
		p.drive = ps5::hdd0::drive_of(folder);

		if (p.drive.starts_with("/mnt/usb"))
		{
			p.what = shelf::storage_place::kind::usb;
		}
		else if (p.drive.starts_with("/mnt/ext"))
		{
			p.what = shelf::storage_place::kind::ext;
		}

		return p;
	}

	std::vector<std::string> helper_roots_for(const std::vector<std::string>& folders)
	{
		std::vector<std::string> roots;

		for (const std::string& f : folders)
		{
			if (!ps5::hdd0::valid_folder(f))
			{
				continue; // (the console's own: under the title's root, which the helper writes anyway)
			}

			const std::string parent = f.substr(0, f.rfind('/'));
			const std::string root = ps5::hdd0::valid_folder(parent) ? parent : f;

			if (std::find(roots.begin(), roots.end(), root) == roots.end())
			{
				roots.push_back(root);
			}
		}

		return roots;
	}

	ps5::hdd0::decision apply_game_data(const std::string& yml_value, bool at_start)
	{
		const ps5::hdd0::config_files cfg = files();
		std::string error;
		const std::string yml = ps5::hdd0::parse_yml_value(yml_value, {}, error);

		// PS5SX3 TB15: where all of PS5SX3's data is (ps5_paths.h: the pointer), for a console check.
		if (at_start)
		{
			const ps5::paths::detail::pointer p = ps5::paths::detail::read_pointer(ps5::paths::pointer_file());
			ps5::log::info("ROOT", "PS5SX3's data: %s (%s); the pointer %s%s%s; %s", ps5::paths::root().c_str(), ps5::paths::root_source(),
				ps5::paths::pointer_file().empty() ? "is not used (no title folder)" : ps5::paths::pointer_file().c_str(),
				p.there ? fmt::format(" says where=%s fs=%s", p.where, p.fstype).c_str() : (ps5::paths::pointer_file().empty() ? "" : " is not there"),
				"", ps5::fsinfo::describe(ps5::paths::root()).c_str());

			if (ps5::paths::root_missing())
			{
				ps5::log::warning("ROOT", "the drive of PS5SX3's data is not connected (%s): the console's folder is used for this run, no game starts, and the "
					"PS5SX3 Helper copies no disc", ps5::paths::root_wanted().c_str());
			}

			if (const ps5::hdd0::pending rp = ps5::rootloc::read_pending(ps5::paths::title_folder()); !ps5::paths::title_folder().empty() && rp.any)
			{
				ps5::log::info("ROOT", "a move of PS5SX3's data is pending (%s, from %s to %s)", rp.step.c_str(), rp.from.c_str(), rp.to.c_str());
			}
		}

		if (!error.empty() && at_start)
		{
			ps5::log::error("HDD0", "ps5.yml: PS5/Game Data Folder: %s; the shelf's choice is used", error.c_str());
		}

		ps5::hdd0::choice chosen = ps5::hdd0::read_choice(cfg.choice);
		const ps5::hdd0::decision d = ps5::hdd0::decide(chosen, yml, ps5::paths::root());

		if (!d.followed_from.empty() && d.source == "the shelf")
		{
			// The drive came back on another USB port: the choice follows it.
			chosen.where = d.folder;
			ps5::hdd0::write_choice(cfg.choice, chosen);
		}

		ps5::hdd0::set_current(d);
		std::string old;

		if (!d.vfs_value.empty() && !ps5::hdd0::write_vfs(cfg.vfs, d.vfs_value, &old, error))
		{
			ps5::log::error("HDD0", "vfs.yml's /dev_hdd0/ could not be set to %s: %s", d.vfs_value.c_str(), error.c_str());
		}

		if (!at_start)
		{
			g_cfg_vfs.load(); // (Emulator::Init reads it at every boot; the launcher's own looks at dev_hdd0 read this)
		}

		const bool external = d.st == ps5::hdd0::state::ready || d.st == ps5::hdd0::state::missing;
		const std::string fs = external ? (chosen.fstype.empty() || chosen.where != d.folder ? std::string("not known yet (the helper says when the shelf looks)") : chosen.fstype) :
			std::string("the console's");
		ps5::log::info("HDD0", "game data folder (dev_hdd0): %s, %s (%s); file system %s; %s", d.folder.c_str(), ps5::hdd0::state_name(d.st), d.why.c_str(), fs.c_str(),
			ps5::fsinfo::describe(d.folder).c_str());

		if (!d.vfs_value.empty())
		{
			ps5::log::info("HDD0", "vfs.yml's /dev_hdd0/: %s%s", d.vfs_value.c_str(), old.empty() || old == d.vfs_value ? "" : fmt::format(" (it was %s)", old).c_str());
		}

		if (d.st == ps5::hdd0::state::missing)
		{
			ps5::log::warning("HDD0", "the game data folder's drive is not connected: its games are not listed and no game starts until it is back "
				"(or the console's storage is chosen in Settings > Library Settings > Game data location)");
		}

		// The helper writes there too (version 6; it is told at its next connection).
		ps5::install::set_helper_roots(d.st == ps5::hdd0::state::ready ? helper_roots_for({d.folder}) : std::vector<std::string>{});

		if (const ps5::hdd0::pending p = ps5::hdd0::read_pending(cfg); p.any && at_start)
		{
			ps5::log::info("HDD0", "a move of the game data folder is pending (%s, from %s to %s): the shelf %s", p.step.c_str(), p.from.c_str(), p.to.c_str(),
				p.step == "cleanup" ? "deletes the old folder" : "offers to go on with it");
		}

		return d;
	}

	struct game_data::state
	{
		enum class end_kind { moved, emptied, stopped, failed, no_space, cleaned, moved_all, console_root };

		mutable std::mutex mutex;
		std::atomic<bool> stop{false};
		bool moving = false;   // a move (the install panel)
		bool cleaning = false; // a cleanup alone (quiet)
		bool root = false;     // TB15: the move is the root's (Move everything)
		ps5::hdd0::move_progress progress;
		uint64_t cleaned_files = 0;
		std::string from, to;
		clock::time_point copy_started{};
		uint64_t copy_started_bytes = 0;

		bool have_end = false;
		end_kind end = end_kind::failed;
		bool switched = false;
		bool cleanup_left = false; // a move switched, but its old folder is deleted the next time
		std::string end_place;

		// The sizes (measure()).
		uint64_t current_bytes = 0;
		uint64_t root_bytes = 0; // TB15: all of PS5SX3's data
		std::map<std::string, uint64_t> data_bytes; // a drive's game data folder -> its bytes (absent: none)
		std::atomic<bool> measuring{false};

		std::unique_ptr<named_thread<std::function<void()>>> thread;
		std::unique_ptr<named_thread<std::function<void()>>> measurer;
	};

	game_data::game_data()
		: m(std::make_unique<state>())
	{
	}

	game_data::~game_data()
	{
		m->stop = true;
		m->thread.reset();
		m->measurer.reset();
	}

	void game_data::measure()
	{
		if (m->measuring.exchange(true))
		{
			return;
		}

		m->measurer.reset();
		const std::string current = folder_in_use();
		m->measurer = std::make_unique<named_thread<std::function<void()>>>("Game data sizes", [this, current]()
		{
			const auto t0 = clock::now();

			// PS5SX3 (AI-assisted, 2026-12-31): once this took more than 20 s it waits while a game runs and goes on on the shelf, and the launcher's
			// end ends it. Most consoles need a few seconds, but with 135,000 to 255,000 files it was 18 to 30 minutes, with a whole core and the
			// drive's time beside the game. (Not `m->stop`: that is a move's, and stays set after one was stopped.)
			clock::duration waited{};
			bool ended = false;
			const auto go_on = [t0, &waited, &ended]()
			{
				if (any_game_running() && clock::now() - t0 - waited > std::chrono::seconds(20))
				{
					const auto since = clock::now();

					while (any_game_running() && thread_ctrl::state() != thread_state::aborting)
					{
						thread_ctrl::wait_for(500'000);
					}

					waited += clock::now() - since;
				}

				ended = thread_ctrl::state() == thread_state::aborting;
				return !ended;
			};

			// TB15: all of PS5SX3's data (what Move everything copies; the game data in it when it is the console's)
			// (AI-assisted, 2026-12-31: in one walk; the game data was looked at four times, everything else twice)
			const std::string console = ps5::hdd0::console_folder(ps5::paths::root());
			const ps5::hdd0::folder_sum all = ps5::paths::root_missing() ? ps5::hdd0::folder_sum{} : ps5::hdd0::sum_folder(strip(ps5::paths::root()), console, go_on);
			const auto sum_of = [&](const std::string& folder)
			{
				if (folder != console || !all.part_there)
				{
					return ps5::hdd0::sum_folder(folder, {}, go_on);
				}

				ps5::hdd0::folder_sum t; // (the walk above went through it)
				t.bytes = all.part_bytes;
				t.files = all.part_files;
				return t;
			};
			const ps5::hdd0::folder_sum here = sum_of(current);
			std::map<std::string, uint64_t> sizes;

			// (the console's own, when the game data is elsewhere: what Start empty left there comes back with it)
			if (console != current)
			{
				if (const ps5::hdd0::folder_sum t = sum_of(console); t.files)
				{
					sizes[console] = t.bytes;
				}
			}

			for (const std::string& drive : ps5::hdd0::drive_list())
			{
				const std::string folder = ps5::hdd0::folder_on(drive);

				if (folder != current && mounted(drive) && is_dir(folder))
				{
					const ps5::hdd0::folder_sum t = sum_of(folder);

					if (t.files)
					{
						sizes[folder] = t.bytes;
					}
				}
			}

			const std::string waiting = waited.count() ? fmt::format(" (and %.0f s of waiting while a game ran)", std::chrono::duration<double>(waited).count()) : std::string();
			const double seconds = std::chrono::duration<double>(clock::now() - t0 - waited).count();

			if (ended)
			{
				ps5::log::info("HDD0", "the game data's size: not known after %.2f s%s, PS5SX3 ends", seconds, waiting.c_str());
				m->measuring = false;
				return;
			}

			const auto not_read = [](const ps5::hdd0::folder_sum& t)
			{
				return t.unreadable ? fmt::format("; %u could not be read, the first: %s", t.unreadable, t.problem) : std::string();
			};

			ps5::log::info("HDD0", "the game data in use: %s in %llu file(s) (%s%s); %zu drive(s) hold game data of their own; looked at in %.2f s%s",
				ps5::hdd0::size_text(here.bytes).c_str(), static_cast<unsigned long long>(here.files), current.c_str(), not_read(here).c_str(), sizes.size(),
				seconds, waiting.c_str());
			ps5::log::info("ROOT", "PS5SX3's data: %s in %llu file(s) (%s)%s%s", ps5::hdd0::size_text(all.bytes).c_str(), static_cast<unsigned long long>(all.files),
				ps5::paths::root().c_str(), ps5::paths::root_missing() ? fmt::format("; its drive is not connected: %s", ps5::paths::root_wanted()).c_str() : "",
				not_read(all).c_str());
			std::lock_guard lock(m->mutex);
			m->current_bytes = here.bytes;
			m->root_bytes = all.bytes;
			m->data_bytes = std::move(sizes);
			m->measuring = false;
		});
	}

	shelf::game_data_place game_data::now() const
	{
		shelf::game_data_place p = game_data_place_of(ps5::hdd0::current().folder);
		p.current = true;
		p.there = ps5::hdd0::current().st != ps5::hdd0::state::missing;
		return p;
	}

	bool game_data::missing() const
	{
		return ps5::hdd0::current().st == ps5::hdd0::state::missing || ps5::paths::root_missing();
	}

	const char* game_data::missing_text() const
	{
		return ps5::paths::root_missing() ? k_data_missing : k_game_data_missing;
	}

	shelf::game_data_view game_data::view()
	{
		const ps5::hdd0::decision d = ps5::hdd0::current();
		const std::string in_use = d.st == ps5::hdd0::state::missing ? d.folder : folder_in_use();
		shelf::game_data_view v;
		v.missing = d.st == ps5::hdd0::state::missing;
		v.from_yml = d.source == "ps5.yml";
		std::map<std::string, uint64_t> data_bytes;
		{
			std::lock_guard lock(m->mutex);
			v.current_bytes = m->current_bytes;
			v.root_bytes = m->root_bytes;
			data_bytes = m->data_bytes;
		}

		// TB15: PS5SX3's data (the root): where it is, whether it can move, a move of it that stopped.
		const std::string root_at = root_place();
		const std::string title = ps5::paths::title_folder();
		v.root_missing = ps5::paths::root_missing();
		v.root_why_not = ps5::rootloc::why_not(title, ps5::paths::root(), v.root_missing, files().journal);
		v.hdd0_in_root = in_use == ps5::hdd0::console_folder(ps5::paths::root());

		if (const ps5::hdd0::pending p = ps5::rootloc::read_pending(title); !title.empty() && p.any && p.step == "copy" && !busy())
		{
			v.pending_root_to = p.to;
		}

		// The console's storage.
		shelf::game_data_place console = game_data_place_of(ps5::hdd0::console_folder(ps5::paths::root()));
		console.current = console.folder == in_use;
		// (TB19.8: the helper's figure: the title's statvfs() says 16 GB free on every console)
		const long long console_free = ps5::install::console_free_bytes();
		console.free_bytes = static_cast<uint64_t>(std::max<long long>(0, console_free >= 0 ? console_free : ps5::fsinfo::free_bytes(ps5::paths::root())));

		if (const auto it = data_bytes.find(console.folder); it != data_bytes.end() && !console.current)
		{
			console.has_data = true;
			console.data_bytes = it->second;
		}

		v.places.push_back(console);

		// The drives that are connected (and the one in use when it is not; TB15: and the one of PS5SX3's data).
		for (const std::string& drive : ps5::hdd0::drive_list())
		{
			const bool here = ps5::hdd0::drive_of(in_use) == drive;
			const bool there = mounted(drive);
			const bool root_drive = ps5::hdd0::drive_of(root_at) == drive;

			if (!there && !here && root_drive)
			{
				shelf::game_data_place pl = game_data_place_of(ps5::hdd0::folder_on(drive));
				pl.there = false;
				v.places.push_back(pl);
				continue;
			}

			if (!there && !here)
			{
				// TB15.3: a folder with nothing mounted on it (an empty mount point), said once a card for a console check
				if (const ps5::hdd0::mount_look l = ps5::hdd0::look_at(drive); l.there)
				{
					const ps5::hdd0::mount_look up = ps5::hdd0::look_at(drive.substr(0, drive.rfind('/')));
					ps5::log::info("HDD0", "drive %s: an empty folder, no drive (device %llx/%llx, %llu/%llu blocks of %llu/%llu, id %llx/%llx)", drive.c_str(),
						static_cast<unsigned long long>(l.dev), static_cast<unsigned long long>(up.dev), static_cast<unsigned long long>(l.blocks),
						static_cast<unsigned long long>(up.blocks), static_cast<unsigned long long>(l.frsize), static_cast<unsigned long long>(up.frsize),
						static_cast<unsigned long long>(l.fsid), static_cast<unsigned long long>(up.fsid));
				}

				continue;
			}

			shelf::game_data_place pl = game_data_place_of(here ? in_use : ps5::hdd0::folder_on(drive));
			pl.current = here;
			pl.there = there;

			if (there)
			{
				std::string why;
				ps5::hdd0::helper_fs h = ps5::install::helper_fs_info(drive, why);
				h.root = sizes_root();
				const std::string& type = h.type;
				// (no 4 GiB file here: the card is opened often; a drive the helper cannot name is tried with one when it is chosen, start())
				// TB16.1: the sizes and the write answer are the helper's (a title's statvfs() of a drive gives its root's numbers)
				const ps5::hdd0::fs_report r = ps5::hdd0::probe(drive, h, false);
				pl.kind = kind_of(r.v);
				pl.fs_name = fs_display(type, r.v);
				pl.free_known = r.free_bytes >= 0;
				pl.free_bytes = static_cast<uint64_t>(std::max<long long>(0, r.free_bytes));
				ps5::log::info("HDD0", "drive %s: %s; %s; the helper: %s (probe %.2f s)", drive.c_str(), r.why.c_str(), ps5::hdd0::sizes_line(r).c_str(),
					type.empty() ? ("no type (" + why + ")").c_str() : fmt::format("%s, version %u", type, h.version).c_str(), r.probe_seconds);
			}

			if (const auto it = data_bytes.find(pl.folder); it != data_bytes.end() && !pl.current)
			{
				pl.has_data = true;
				pl.data_bytes = it->second;
			}

			v.places.push_back(pl);
		}

		if (const ps5::hdd0::pending p = ps5::hdd0::read_pending(files()); p.any && p.step == "copy" && !busy())
		{
			v.pending_to = p.to;
		}

		// TB15: each place's PS5SX3 data folder, and whether the data is there (or another one is).
		for (shelf::game_data_place& pl : v.places)
		{
			pl.root_folder = title.empty() ? std::string() : root_folder_of(pl);
			pl.root_here = !pl.root_folder.empty() && pl.root_folder == root_at;
			pl.has_root = !pl.root_here && !pl.root_folder.empty() && pl.there && is_dir(pl.root_folder);
		}

		return v;
	}

	bool game_data::busy() const
	{
		std::lock_guard lock(m->mutex);
		return m->moving || m->cleaning;
	}

	bool game_data::start_root(const std::string& to_in, std::string& why)
	{
		const std::string to = strip(to_in);
		const std::string title = ps5::paths::title_folder();
		const std::string root = strip(ps5::paths::root());

		if (busy())
		{
			why = "A move of the game data is already running.";
			return false;
		}

		if (const std::string no = ps5::rootloc::why_not(title, root, ps5::paths::root_missing(), files().journal); !no.empty())
		{
			why = no;
			return false;
		}

		const bool to_console = to == ps5::rootloc::console_root(title);

		if (!to_console && !ps5::paths::detail::valid_data_root(to))
		{
			why = "That place cannot hold your PS5SX3 data.";
			return false;
		}

		if (to == root)
		{
			why = "Your PS5SX3 data is already here.";
			return false;
		}

		const std::string drive = ps5::hdd0::drive_of(to);
		std::string type;

		if (!drive.empty())
		{
			if (!mounted(drive))
			{
				why = "This drive is not connected.";
				return false;
			}

			std::string helper_why;
			ps5::hdd0::helper_fs h = ps5::install::helper_fs_info(drive, helper_why);
			h.root = sizes_root();
			type = h.type;
			const ps5::hdd0::fs_report r = ps5::hdd0::probe(drive, h, type.empty());
			ps5::log::info("HDD0", "drive %s, chosen: %s; %s", drive.c_str(), r.why.c_str(), ps5::hdd0::sizes_line(r).c_str());

			if (r.v == ps5::hdd0::verdict::fat32)
			{
				ps5::log::warning("ROOT", "%s refused: %s", drive.c_str(), r.why.c_str());
				why = "FAT32 drives cannot hold files of 4 GB or more: format the drive as exFAT to use it.";
				return false;
			}

			if (r.v == ps5::hdd0::verdict::readonly)
			{
				why = "Nothing can be written to this drive.";
				return false;
			}

			if (r.v == ps5::hdd0::verdict::unsupported)
			{
				ps5::log::warning("HDD0", "%s refused: %s", drive.c_str(), r.why.c_str());
				why = "PS5SX3 cannot use this drive's file system: format it as exFAT on a computer to use it.";
				return false;
			}

			if (type.empty())
			{
				type = fs_display({}, r.v);
			}
		}

		ps5::hdd0::move_job job;
		job.from = root;
		job.to = to;
		job.to_console = to_console;
		job.fstype = type;
		run_root(job);
		return true;
	}

	bool game_data::resume_root(std::string& why)
	{
		const std::string title = ps5::paths::title_folder();
		const ps5::hdd0::pending p = ps5::rootloc::read_pending(title);

		if (title.empty() || !p.any || p.step != "copy")
		{
			why = "There is no move to go on with.";
			return false;
		}

		if (strip(p.from) != strip(ps5::paths::root()) || ps5::paths::root_missing())
		{
			why = "Your PS5SX3 data is no longer where that move started: choose the place again.";
			return false;
		}

		if (const std::string drive = ps5::hdd0::drive_of(p.to); !drive.empty() && !mounted(drive))
		{
			why = "This drive is not connected.";
			return false;
		}

		if (busy())
		{
			why = "A move of the game data is already running.";
			return false;
		}

		ps5::hdd0::move_job job;
		job.from = p.from;
		job.to = p.to;
		job.to_console = p.to_console;
		job.id = p.id;
		job.fstype = ps5::paths::detail::read_pointer(ps5::paths::pointer_file()).fstype;
		run_root(job);
		return true;
	}

	bool game_data::use_console_root(std::string& why)
	{
		const std::string title = ps5::paths::title_folder();
		std::string error;

		if (busy())
		{
			why = "A move of the game data is already running.";
			return false;
		}

		if (title.empty() || !ps5::rootloc::use_console(title, error))
		{
			ps5::log::error("ROOT", "the console's storage could not be chosen: %s", title.empty() ? "the title's folder is not known" : error.c_str());
			why = "The new place could not be prepared: see the log.";
			return false;
		}

		ps5::log::stage("ROOT: the console's storage is PS5SX3's data folder from the next start (%s; the drive %s is not connected)",
			ps5::rootloc::console_root(title).c_str(), ps5::paths::root_wanted().c_str());
		std::lock_guard lock(m->mutex);
		m->have_end = true;
		m->end = state::end_kind::console_root;
		m->switched = false;
		m->end_place = ps5::rootloc::console_root(title);
		return true;
	}

	void game_data::run_root(const ps5::hdd0::move_job& job)
	{
		m->stop = true;
		m->thread.reset();
		m->stop = false;
		{
			std::lock_guard lock(m->mutex);
			m->moving = true;
			m->root = true;
			m->progress = {};
			m->from = job.from;
			m->to = job.to;
			m->cleaned_files = 0;
			m->have_end = false;
			m->copy_started = clock::now();
			m->copy_started_bytes = 0;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Data move", [this, job]()
		{
			const std::string title = ps5::paths::title_folder();
			const ps5::hdd0::tree_size size = ps5::hdd0::measure(job.from);
			ps5::log::stage("ROOT: moving PS5SX3's data from %s to %s (%s in %llu file(s); file system %s)", job.from.c_str(), job.to.c_str(),
				ps5::hdd0::size_text(size.bytes).c_str(), static_cast<unsigned long long>(size.files), job.to_console ? "the console's" : job.fstype.empty() ? "not known" : job.fstype.c_str());

			// The helper writes the copy (version 11 takes the title's own rpcs3.moving; a drive's under its PS5SX3 folder).
			std::vector<std::string> roots = helper_roots_for({job.to});

			if (job.to_console)
			{
				roots.push_back(job.to + ".moving");
			}

			ps5::install::set_helper_roots(roots);
			helper_copier copier;
			bool copying_seen = false;
			const ps5::hdd0::move_result r = ps5::rootloc::move(job, title, copier,
				[&](const ps5::hdd0::move_progress& p)
				{
					std::lock_guard lock(m->mutex);

					if (p.phase == ps5::hdd0::move_phase::copy && !copying_seen)
					{
						copying_seen = true;
						m->copy_started = clock::now();
						m->copy_started_bytes = p.bytes_done;
					}

					m->progress = p;
				},
				m->stop, {}, helper_free, sizes_root());

			const double rate = r.seconds > 0.0 ? static_cast<double>(r.bytes) / 1048576.0 / r.seconds : 0.0;
			ps5::log::info("ROOT", "the move of PS5SX3's data ended: %s%s%s; %s copied in %.0f s (%.1f MiB/s) by %s; %llu file(s), %llu from an earlier try, %llu "
				"copied last (in use), %llu link(s) left out%s%s%s",
				r.end == ps5::hdd0::move_end::done ? "done" : r.end == ps5::hdd0::move_end::stopped ? "stopped" : r.end == ps5::hdd0::move_end::no_space ? "no room" : "failed",
				r.error.empty() ? "" : ": ", r.error.c_str(), ps5::hdd0::size_text(r.bytes).c_str(), r.seconds, rate, r.copier.c_str(), static_cast<unsigned long long>(r.files),
				static_cast<unsigned long long>(r.resumed), static_cast<unsigned long long>(r.live), static_cast<unsigned long long>(r.skipped),
				copier.m_summary.empty() ? "" : "; ", copier.m_summary.c_str(), r.set_aside.empty() ? "" : fmt::format("; the folder that was there is kept as %s", r.set_aside).c_str());

			if (r.end == ps5::hdd0::move_end::done)
			{
				ps5::log::info("ROOT", "PS5SX3's data is at %s from the next start (%s); the old folder %s is kept until a game has started from the new place",
					job.to.c_str(), ps5::paths::pointer_file().c_str(), job.from.c_str());
			}

			std::lock_guard lock(m->mutex);
			m->moving = false;
			m->root = false;
			m->have_end = true;
			m->switched = false; // (this run goes on in the old root until it closes)
			m->cleanup_left = r.end == ps5::hdd0::move_end::done;
			m->end_place = job.to;
			m->end = r.end == ps5::hdd0::move_end::done ? state::end_kind::moved_all : r.end == ps5::hdd0::move_end::stopped ? state::end_kind::stopped :
				r.end == ps5::hdd0::move_end::no_space ? state::end_kind::no_space : state::end_kind::failed;
		});
	}

	bool game_data::moving() const
	{
		std::lock_guard lock(m->mutex);
		return m->moving;
	}

	void game_data::stop()
	{
		m->stop = true;
	}

	bool game_data::start(const std::string& to_in, bool move, std::string& why)
	{
		const std::string to = strip(to_in);
		const ps5::hdd0::decision d = ps5::hdd0::current();
		const std::string console = ps5::hdd0::console_folder(ps5::paths::root());
		const bool to_console = to == console;

		if (busy())
		{
			why = "A move of the game data is already running.";
			return false;
		}

		if (d.source == "ps5.yml")
		{
			why = "Set in ps5.yml (Game Data Folder): change it there.";
			return false;
		}

		if (ps5::paths::root_missing())
		{
			why = "The drive with your PS5SX3 data is not connected: there is nothing to move. Connect it, or use the console's storage.";
			return false;
		}

		if (!to_console && !ps5::hdd0::valid_folder(to))
		{
			why = "That place cannot hold the game data.";
			return false;
		}

		const std::string from = d.st == ps5::hdd0::state::missing ? d.folder : folder_in_use();

		if (to == from)
		{
			why = "Your game data is already here.";
			return false;
		}

		const std::string drive = ps5::hdd0::drive_of(to);
		std::string type;

		if (!drive.empty())
		{
			if (!mounted(drive))
			{
				why = "This drive is not connected.";
				return false;
			}

			std::string helper_why;
			ps5::hdd0::helper_fs h = ps5::install::helper_fs_info(drive, helper_why);
			h.root = sizes_root();
			type = h.type;
			const ps5::hdd0::fs_report r = ps5::hdd0::probe(drive, h, type.empty());
			ps5::log::info("HDD0", "drive %s, chosen: %s; %s", drive.c_str(), r.why.c_str(), ps5::hdd0::sizes_line(r).c_str());

			if (r.v == ps5::hdd0::verdict::fat32)
			{
				ps5::log::warning("HDD0", "%s refused: %s", drive.c_str(), r.why.c_str());
				why = "FAT32 drives cannot hold files of 4 GB or more: format the drive as exFAT to use it.";
				return false;
			}

			if (r.v == ps5::hdd0::verdict::readonly)
			{
				why = "Nothing can be written to this drive.";
				return false;
			}

			if (r.v == ps5::hdd0::verdict::unsupported)
			{
				ps5::log::warning("HDD0", "%s refused: %s", drive.c_str(), r.why.c_str());
				why = "PS5SX3 cannot use this drive's file system: format it as exFAT on a computer to use it.";
				return false;
			}

			if (type.empty())
			{
				type = fs_display({}, r.v);
			}
		}

		ps5::hdd0::move_job job;
		job.from = from;
		job.to = to;
		job.to_console = to_console;
		job.fstype = type;
		const ps5::hdd0::config_files cfg = files();

		if (!move)
		{
			std::string error;

			// (a move has the helper make the drive's PS5SX3 folder as well, before its first file: make_writer)
			if (std::string helper_why; !to_console && !ps5::install::helper_makes_folders(helper_roots_for({to}), helper_why))
			{
				ps5::log::warning("HDD0", "the PS5SX3 Helper did not make the folder of %s (%s): the title makes it, if the drive lets it", to.c_str(), helper_why.c_str());
			}

			if (!ps5::hdd0::start_empty(job, cfg, error))
			{
				ps5::log::error("HDD0", "Start empty at %s: %s", to.c_str(), error.c_str());
				why = "The new place could not be prepared: see the log.";
				return false;
			}

			ps5::log::stage("HDD0: the game data folder is now %s (Start empty; the one at %s stays as it is)", to.c_str(), from.c_str());
			std::lock_guard lock(m->mutex);
			m->have_end = true;
			m->end = state::end_kind::emptied;
			m->switched = true;
			m->end_place = to;
			return true;
		}

		if (d.st == ps5::hdd0::state::missing)
		{
			why = "The game data's drive is not connected: there is nothing to move. Choose Start empty, or connect the drive.";
			return false;
		}

		run(job);
		return true;
	}

	bool game_data::resume(std::string& why)
	{
		const ps5::hdd0::pending p = ps5::hdd0::read_pending(files());

		if (!p.any || p.step != "copy")
		{
			why = "There is no move to go on with.";
			return false;
		}

		if (busy())
		{
			why = "A move of the game data is already running.";
			return false;
		}

		if (strip(p.from) != folder_in_use() || missing())
		{
			why = "The game data is no longer where that move started: choose the place again.";
			return false;
		}

		if (const std::string drive = ps5::hdd0::drive_of(p.to); !drive.empty() && !mounted(drive))
		{
			why = "This drive is not connected.";
			return false;
		}

		ps5::hdd0::move_job job;
		job.from = p.from;
		job.to = p.to;
		job.to_console = p.to_console;
		job.id = p.id;
		job.fstype = ps5::hdd0::read_choice(files().choice).fstype;
		run(job);
		return true;
	}

	void game_data::run(const ps5::hdd0::move_job& job)
	{
		m->stop = true;
		m->thread.reset();
		m->stop = false;
		{
			std::lock_guard lock(m->mutex);
			m->moving = true;
			m->progress = {};
			m->from = job.from;
			m->to = job.to;
			m->cleaned_files = 0;
			m->have_end = false;
			m->copy_started = clock::now();
			m->copy_started_bytes = 0;
		}

		m->thread = std::make_unique<named_thread<std::function<void()>>>("Game data move", [this, job]()
		{
			const ps5::hdd0::config_files cfg = files();
			const ps5::hdd0::tree_size size = ps5::hdd0::measure(job.from);
			ps5::log::stage("HDD0: moving the game data folder from %s to %s (%s in %llu file(s); file system %s)", job.from.c_str(), job.to.c_str(),
				ps5::hdd0::size_text(size.bytes).c_str(), static_cast<unsigned long long>(size.files), job.to_console ? "the console's" : job.fstype.empty() ? "not known" : job.fstype.c_str());

			// The helper writes the copy (its "<folder>.moving" is under the drive's PS5SX3 folder) and the game data until the switch.
			ps5::install::set_helper_roots(helper_roots_for({job.from, job.to}));
			helper_copier copier;
			bool copying_seen = false;
			const ps5::hdd0::move_result r = ps5::hdd0::move(job, cfg, copier,
				[&](const ps5::hdd0::move_progress& p)
				{
					std::lock_guard lock(m->mutex);

					if (p.phase == ps5::hdd0::move_phase::copy && !copying_seen)
					{
						copying_seen = true;
						m->copy_started = clock::now();
						m->copy_started_bytes = p.bytes_done;
					}

					m->progress = p;
				},
				m->stop);

			const double rate = r.seconds > 0.0 ? static_cast<double>(r.bytes) / 1048576.0 / r.seconds : 0.0;
			const int helper = ps5::install::helper_roots_state();
			ps5::log::info("HDD0", "the move ended: %s%s%s; %s copied in %.0f s (%.1f MiB/s) by %s (the helper %s the drive); %llu file(s), %llu from an earlier try, "
				"%llu link(s) left out%s%s%s",
				r.end == ps5::hdd0::move_end::done ? "done" : r.end == ps5::hdd0::move_end::stopped ? "stopped" : r.end == ps5::hdd0::move_end::no_space ? "no room" : "failed",
				r.error.empty() ? "" : ": ", r.error.c_str(), ps5::hdd0::size_text(r.bytes).c_str(), r.seconds, rate, r.copier.c_str(),
				helper > 0 ? "writes to" : helper < 0 ? "does not write to" : "was not asked about", static_cast<unsigned long long>(r.files),
				static_cast<unsigned long long>(r.resumed), static_cast<unsigned long long>(r.skipped), copier.m_summary.empty() ? "" : "; ", copier.m_summary.c_str(),
				r.set_aside.empty() ? "" : fmt::format("; the folder that was there is kept as %s", r.set_aside).c_str());

			bool cleanup_left = false;

			if (r.end == ps5::hdd0::move_end::done)
			{
				// PS5SX3 TB14.1: the old folder is kept until a game has started from the new place (ps5::hdd0::confirm_switch); the start after
				// that deletes it, once the folder in use is seen to hold what it held (ps5::hdd0::cleanup). TB14 deleted it right here.
				cleanup_left = true;
				ps5::log::info("HDD0", "the old game data folder %s is kept until a game has started from %s", job.from.c_str(), job.to.c_str());
			}

			std::lock_guard lock(m->mutex);
			m->moving = false;
			m->have_end = true;
			m->switched = r.end == ps5::hdd0::move_end::done;
			m->cleanup_left = cleanup_left;
			m->end_place = job.to;
			m->end = r.end == ps5::hdd0::move_end::done ? state::end_kind::moved : r.end == ps5::hdd0::move_end::stopped ? state::end_kind::stopped :
				r.end == ps5::hdd0::move_end::no_space ? state::end_kind::no_space : state::end_kind::failed;
		});
	}

	game_data::panel_view game_data::panel(shelf::lang l) const
	{
		panel_view v;
		std::lock_guard lock(m->mutex);

		if (!m->moving)
		{
			return v;
		}

		const ps5::hdd0::move_progress& p = m->progress;
		v.active = true;
		v.kicker = tr(l, m->root ? "MOVING PS5SX3 DATA" : "MOVING GAME DATA");
		v.detail = place_name(l, game_data_place_of(m->from)) + "  \xE2\x86\x92  " + place_name(l, game_data_place_of(m->to));
		v.note = tr(l, m->root ? "Your PS5SX3 data stays where it is until the copy is checked. Circle stops the move: it goes on from where it stopped the next time." :
			"Your game data stays where it is until the copy is checked. Circle stops the move: it goes on from where it stopped the next time.");

		switch (p.phase)
		{
		case ps5::hdd0::move_phase::scan:
			v.title = tr(l, m->root ? "Moving your PS5SX3 data" : "Moving your game data");
			v.status = tr(l, "Looking at the game data…");
			break;
		case ps5::hdd0::move_phase::copy:
		{
			v.title = tr(l, m->root ? "Moving your PS5SX3 data" : "Moving your game data");
			v.progress = p.bytes_total ? static_cast<float>(static_cast<double>(p.bytes_done) / static_cast<double>(p.bytes_total)) : 0.0f;
			const double t = std::chrono::duration<double>(clock::now() - m->copy_started).count();
			const double rate = t >= 2.0 ? static_cast<double>(p.bytes_done - m->copy_started_bytes) / 1048576.0 / t : 0.0;
			v.status = fmt::format("%s / %s%s", ps5::hdd0::size_text(p.bytes_done), ps5::hdd0::size_text(p.bytes_total), rate > 0.0 ? fmt::format("  ·  %.1f MB/s", rate) : std::string());
			break;
		}
		case ps5::hdd0::move_phase::verify:
			v.title = tr(l, "Checking the copy");
			v.progress = p.files_total ? static_cast<float>(static_cast<double>(p.files_done) / static_cast<double>(p.files_total)) : 1.0f;
			v.status = fmt::format("%llu / %llu", static_cast<unsigned long long>(p.files_done), static_cast<unsigned long long>(p.files_total));
			break;
		case ps5::hdd0::move_phase::switch_over:
		case ps5::hdd0::move_phase::cleanup:
			v.title = tr(l, "Deleting the old copy");
			v.progress = p.files_total ? std::min(1.0f, static_cast<float>(static_cast<double>(m->cleaned_files) / static_cast<double>(p.files_total))) : 1.0f;
			v.status = fmt::format("%llu / %llu", static_cast<unsigned long long>(m->cleaned_files), static_cast<unsigned long long>(p.files_total));
			v.note = tr(l, "Your game data is in its new place. The old copy is being deleted; Circle leaves the rest for the next start.");
			break;
		}

		return v;
	}

	bool game_data::take_ended(ended& out, shelf::lang l)
	{
		std::lock_guard lock(m->mutex);

		if (!m->have_end)
		{
			return false;
		}

		m->have_end = false;
		const std::string colon = shelf::formats(l).colon;
		const std::string place = place_name(l, game_data_place_of(m->end_place));
		out = {};
		out.switched = m->switched;

		switch (m->end)
		{
		case state::end_kind::moved:
			out.text = tr(l, "Your game data was moved") + colon + place;

			if (m->cleanup_left)
			{
				out.text += ". " + tr(l, "The old copy is kept until a game has started from the new place.");
			}

			break;
		case state::end_kind::emptied:
			out.text = tr(l, "The game data location is now") + colon + place;
			break;
		case state::end_kind::stopped:
			out.text = tr(l, "The move was stopped: it goes on from where it stopped when you choose it again.");
			break;
		case state::end_kind::no_space:
			out.failed = true;
			out.text = tr(l, "There is not enough free space there for your game data.");
			break;
		case state::end_kind::failed:
			out.failed = true;
			out.text = tr(l, "The move did not finish: your game data stays where it was. See the log.");
			break;
		case state::end_kind::cleaned:
			out.text = tr(l, "The old copy of the game data was deleted.");
			break;
		case state::end_kind::moved_all:
			out.restart = true;
			out.text = tr(l, "Your PS5SX3 data was moved") + colon + place + ". " + tr(l, "PS5SX3 closes now: start it again to use the new place.");
			break;
		case state::end_kind::console_root:
			out.restart = true;
			out.text = tr(l, "PS5SX3 uses the console's storage from its next start. It closes now: start it again.");
			break;
		}

		return true;
	}

	bool game_data::watch(bool& back)
	{
		if (busy())
		{
			return false;
		}

		ps5::hdd0::decision d = ps5::hdd0::current();

		if (d.st == ps5::hdd0::state::ready && !is_dir(d.folder))
		{
			d.st = ps5::hdd0::state::missing;
			d.why = d.folder + " went away (its drive was disconnected)";
			ps5::hdd0::set_current(d);
			ps5::log::warning("HDD0", "%s: its games are hidden and no game starts until it is back", d.why.c_str());
			back = false;
			return true;
		}

		if (d.st == ps5::hdd0::state::missing)
		{
			std::string error;
			const ps5::hdd0::decision now = ps5::hdd0::decide(ps5::hdd0::read_choice(files().choice), ps5::hdd0::parse_yml_value(m_yml, {}, error), ps5::paths::root());

			if (now.st == ps5::hdd0::state::ready)
			{
				ps5::log::info("HDD0", "the game data folder is back: %s", now.folder.c_str());
				back = true;
				return true;
			}
		}

		return false;
	}

	bool game_data::start_pending()
	{
		const ps5::hdd0::config_files cfg = files();
		const ps5::hdd0::pending p = ps5::hdd0::read_pending(cfg);

		// PS5SX3 TB15: a move of PS5SX3's data (the root) too: its record is in the title's folder.
		const std::string title = ps5::paths::title_folder();
		const ps5::hdd0::pending rp = title.empty() ? ps5::hdd0::pending{} : ps5::rootloc::read_pending(title);

		if (rp.any)
		{
			ps5::log::info("ROOT", "a move of PS5SX3's data is pending (%s, from %s to %s)%s", rp.step.c_str(), rp.from.c_str(), rp.to.c_str(),
				rp.step == "switched" ? ": the old folder is kept until a game has started from the new place" : "");
		}

		const bool root_cleanup = rp.any && rp.step == "cleanup" && !ps5::paths::root_missing();

		if (!p.any && !rp.any)
		{
			return false;
		}

		if ((p.any && p.step == "copy") || (rp.any && rp.step == "copy"))
		{
			return true;
		}

		if (p.any && p.step != "cleanup")
		{
			// (TB14.1: "switched": no game has started from the new place yet: the old folder is kept)
			ps5::log::info("HDD0", "the old game data folder %s is kept until a game has started from %s", p.from.c_str(), p.to.c_str());
		}

		if ((!p.any || p.step != "cleanup") && !root_cleanup)
		{
			return false;
		}

		if (busy())
		{
			return false;
		}

		// The old folder of a move that switched: deleted quietly (the game data is in its new place already).
		m->stop = true;
		m->thread.reset();
		m->stop = false;
		{
			std::lock_guard lock(m->mutex);
			m->cleaning = true;
		}

		const std::string current = ps5::hdd0::current().folder;
		const bool hdd0_cleanup = p.any && p.step == "cleanup";
		const std::string root = strip(ps5::paths::root());
		m->thread = std::make_unique<named_thread<std::function<void()>>>("Game data cleanup", [this, cfg, current, p, rp, hdd0_cleanup, root_cleanup, title, root]()
		{
			std::string error;
			auto t0 = clock::now();
			uint64_t files = 0;
			bool done = true;

			if (hdd0_cleanup)
			{
				done = ps5::hdd0::cleanup(cfg, current, [&](uint64_t n) { files = n; }, m->stop, error);
				ps5::log::info("HDD0", "the old game data folder %s: %s (%llu file(s), %.0f s)", p.from.c_str(), done ? "deleted" : ("not all deleted (" + error + ")").c_str(),
					static_cast<unsigned long long>(files), std::chrono::duration<double>(clock::now() - t0).count());
			}

			// TB15: the old root of a move of PS5SX3's data, once a game started from the new one.
			if (root_cleanup && !m->stop.load())
			{
				error.clear();
				files = 0;
				t0 = clock::now();
				const bool root_done = ps5::rootloc::cleanup(title, root, [&](uint64_t n) { files = n; }, m->stop, error);
				ps5::log::info("ROOT", "the old folder of PS5SX3's data %s: %s (%llu file(s), %.0f s)", rp.from.c_str(), root_done ? "deleted" : ("not all deleted (" + error + ")").c_str(),
					static_cast<unsigned long long>(files), std::chrono::duration<double>(clock::now() - t0).count());
				done = done && root_done;
			}

			std::lock_guard lock(m->mutex);
			m->cleaning = false;

			if (done)
			{
				m->have_end = true;
				m->end = state::end_kind::cleaned;
				m->switched = false;
			}
		});

		return false;
	}
}
