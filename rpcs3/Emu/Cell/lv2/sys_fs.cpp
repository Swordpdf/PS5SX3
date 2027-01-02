#include "stdafx.h"
#include "sys_sync.h"
#include "sys_fs.h"
#include "sys_memory.h"
#include "util/asm.hpp"

#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/timers.hpp"
#include "Crypto/unedat.h"
#include "Emu/system_config.h"
#include "Emu/VFS.h"
#include "Emu/vfs_config.h"
#include "Emu/IdManager.h"
#include "Emu/system_utils.hpp"
#include "Emu/System.h"
#include "Emu/Cell/lv2/sys_process.h"

#include <atomic>
#include <bit>
#include <charconv>
#include <mutex>
#include <optional>
#include <span>
#include <shared_mutex>
#include <unordered_map>

LOG_CHANNEL(sys_fs);

#ifdef RPCS3_PLATFORM_PS5
#include "ps5/filesystem/ps5_case_fallback.h"
#include "ps5/filesystem/ps5_plain_sdata.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_own_files.h"
#include "ps5/platform/ps5_fdlimit.h"
#include "ps5/filesystem/ps5_pooled_file.h"
#include "ps5/platform/ps5_gowa_debug.h"
#include "ps5/platform/ps5_platform.h"

// PS5SX3: what a read that waits for its drive needs from the emulator (ps5_drive_wait.h)
[[maybe_unused]] static const bool s_drive_wait_hooks = []
{
	ps5::drivewait::g_hooks =
	{
		.stopping = [] { return Emu.IsStopped(); },
		.may_wait = []
		{
			const cpu_thread* const cpu = cpu_thread::get_current();
			return (cpu && cpu->get_class() == thread_class::ppu) || !(Emu.IsRunning() || Emu.IsPaused());
		},
		.tell = [](const char* text) { ps5::platform::notify(text); },
	};
	return true;
}();

// The PS5's setting for collecting a game's small writes to a file (ps5_platform.cpp): the buffer's size in bytes, 0 = off.
extern u64 ps5_write_buffer_bytes();

// m78: ps5.yml "SDATA Plain Opens" (ps5_platform.cpp), default true.
extern bool ps5_plain_sdata();

namespace
{
	// m78: a converted HDD copy of a disc game can keep its own data files as SDATA ("NPD", flag 0x01000000) while the game's code opens
	// them as plain files, the way it opens the disc's. Uncharted 2's "[GO]" packages (EP9000-NPEA00509: the PSN copy's data, every
	// psarc archive, film and texture, with the disc's 1.09 EBOOT) made FIOS refuse every archive ("failed header check"): the fonts did
	// not load and the game crashed a second later. A PS3 would hand out the same wrapper; SDATA takes no licence (its key comes from the
	// file's own header), so for a read-only plain open of a file in the running game's own folder the PS5 build reads the file
	// decrypted. The SDATA opens (cellFsSdataOpen, type sdata) are not affected, and cellFsSdataOpenByFd on such a descriptor decrypts
	// the file itself (0x80000009). A file named .sdat or .edat is never read so (ps5::sdata::named_npdrm).

	// The file decrypted when it is SDATA (true), or left as it was.
	bool ps5_wrap_sdata(fs::file& file)
	{
		u8 header[0x90]{};

		if (file.read_at(0, header, sizeof(header)) != sizeof(header) || std::memcmp(header, "NPD\0", 4) != 0 ||
			!(read_from_ptr<be_t<u32>>(header, 0x80) & SDAT_FLAG))
		{
			return false; // not NPDRM, or EDATA, which needs a licence the game asks for itself
		}

		auto sdata = std::make_unique<EDATADecrypter>(std::move(file));

		if (!sdata->ReadHeader(false))
		{
			file = std::move(sdata->m_edata_file);
			return false;
		}

		file.reset(std::move(sdata));
		return true;
	}

	// Whether a plain open of `vpath` (host path `local_path`) reads it decrypted when it is SDATA: the setting is on and the path is the
	// running game's, its /app_home, or (TB18.7) a file of a disc game kept on the HDD, a "[GO]" copy (ps5/filesystem/ps5_plain_sdata.h).
	bool ps5_plain_sdata_scope(std::string_view vpath, std::string_view local_path)
	{
		return ps5_plain_sdata() && ps5::sdata::plain_scope(vpath, local_path, Emu.GetDir(), [] { return rpcs3::utils::get_hdd0_game_dir(); });
	}

	void ps5_read_plain_sdata(std::string_view vpath, const std::string& local_path, fs::file& file)
	{
		if (!ps5_plain_sdata_scope(vpath, local_path) || !ps5_wrap_sdata(file))
		{
			return;
		}

		static atomic_t<u32> s_count = 0;

		if (const u32 n = ++s_count; n <= 3 || std::has_single_bit(n))
		{
			sys_fs.warning("PS5: '%s' is an SDATA file the game opened as a plain file: read decrypted (%u so far)", vpath, n);
		}
	}

	// PS5SX3 TB17.1: the size sys_fs_stat gives for a file that a plain open reads decrypted (ps5_read_plain_sdata): the decrypted size,
	// the one that open's fstat and reads give, or 0 for a file read as it is. Mortal Kombat Komplete Edition from a "[GO]" copy
	// (NPEB01508 as the disc, the BLES01508 update; TB17, one console, 2 of 2) copies its SDATA COALESCED.INI / .ENG from /dev_bdvd into
	// USRDIR/MK9/, stats the copy (the SDATA size, 0x28c30), opens it (read decrypted: 0x289b5 bytes, the plain disc file's size) and
	// reads the stat's size: after the short read it asked for 0xabd00000 bytes of memory, did not get them and wrote to 0x3. A disc
	// copy's COALESCED.INI is the plain 0x289b5 bytes, which the game stats, opens and reads the same way (another console, TB17).
	// TB18.7: the size the game read came from its stat of /dev_bdvd/PS3_GAME/USRDIR/CONFIG/COALESCED.INI (the [GO] copy's own SDATA file,
	// out of scope while the update folder is booted), not of the copy, which it does not stat after copying: TB18.5 crashed the same way.
	// A disc game kept on the HDD is in scope now (ps5_plain_sdata_scope), so the disc file reads and stats as the plain file a disc has.
	// TB18.2: a .sdat/.edat file keeps the size of the file itself (ps5::sdata::named_npdrm), and a plain open reads it as it is.
	// Answers are kept per host path while the file's size and time stay the same (otherwise a stat costs an open and a header read).
	u64 ps5_plain_sdata_size(std::string_view vpath, const std::string& local_path, const fs::stat_t& info)
	{
		if (info.is_directory || info.size < 0x100 || !ps5_plain_sdata_scope(vpath, local_path))
		{
			return 0;
		}

		struct entry
		{
			u64 raw_size;
			s64 mtime;
			u64 plain_size;
		};

		static std::shared_mutex s_mutex;
		static std::unordered_map<std::string, entry> s_sizes;

		{
			std::lock_guard lock(s_mutex);

			if (const auto found = s_sizes.find(local_path); found != s_sizes.end() && found->second.raw_size == info.size && found->second.mtime == info.mtime)
			{
				return found->second.plain_size;
			}
		}

		u64 plain_size = 0;

		if (fs::file file(local_path); file && ps5_wrap_sdata(file))
		{
			plain_size = file.size();
		}

		std::lock_guard lock(s_mutex);

		if (s_sizes.size() >= 4096)
		{
			s_sizes.clear();
		}

		s_sizes.insert_or_assign(local_path, entry{info.size, info.mtime, plain_size});
		return plain_size;
	}

	// PS5SX3 (AI-assisted, 2026-12-31): whether `vpath` (host path `local_path`) is one of the running game's own files while they are watched
	// (ps5/platform/ps5_own_files.h): its disc's when the disc is a folder, not an image or the drive ("/vfsv0_..."), or the installed game's when
	// there is no disc.
	bool ps5_own_file(std::string_view vpath, std::string_view local_path)
	{
		if (!ps5::ownfiles::g_watch.on() || local_path.starts_with("/vfsv0_"))
		{
			return false;
		}

		return vpath.starts_with("/dev_bdvd/") || (Emu.GetDir().starts_with("/dev_hdd0/game/") && vpath.starts_with(Emu.GetDir()) && vfs::get("/dev_bdvd/").empty());
	}

	// PS5SX3 TB15: after a miss (ENOENT) on a game's read path, the host path of the file whose name differs only in case, or empty
	// (ps5/filesystem/ps5_case_fallback.h). Never for a file being created. Each file is logged once.
	std::string ps5_case_fallback(std::string_view vpath, const std::string& local_path)
	{
		const std::vector<std::string_view> roots = ps5::casefs::game_roots(vpath);

		if (roots.empty() || local_path.empty())
		{
			return {};
		}

		static ps5::casefs::resolver s_resolver({
			.exists = [](const std::string& path)
			{
				fs::stat_t info{};
				return fs::get_stat(path, info);
			},
			.list = [](const std::string& path, std::vector<std::string>& names)
			{
				fs::dir dir(path);

				if (!dir)
				{
					return false;
				}

				for (const auto& entry : dir)
				{
					if (entry.name != "." && entry.name != "..")
					{
						names.push_back(entry.name);
					}
				}

				return true;
			}});

		for (const std::string_view root : roots)
		{
			std::string floor = vfs::get(root);

			if (floor.empty())
			{
				continue;
			}

			if (floor.back() != '/')
			{
				floor += '/';
			}

			if (!local_path.starts_with(floor))
			{
				continue;
			}

			const ps5::casefs::resolved r = s_resolver.resolve(floor, local_path);

			if (r.what == ps5::casefs::outcome::found)
			{
				if (s_resolver.first_time(std::string(vpath)))
				{
					sys_fs.warning("PS5: case fallback: '%s' -> '%s'", vpath, r.path);
					ps5::log::info("VFS", "case fallback: %s → %s", std::string(vpath).c_str(), r.path.c_str());
				}

				return r.path;
			}

			if (r.what == ps5::casefs::outcome::ambiguous && s_resolver.first_time("?" + std::string(vpath)))
			{
				sys_fs.warning("PS5: case fallback: '%s' matches more than one name at '%s': left as not found", vpath, r.path);
				ps5::log::warning("VFS", "case fallback: %s matches more than one name at %s: left as not found", std::string(vpath).c_str(), r.path.c_str());
			}

			if (ps5_own_file(vpath, local_path))
			{
				ps5::ownfiles::g_watch.missed(vpath);
			}

			return {};
		}

		return {};
	}
}

// m78: boot.txt "sdata-check <file>" (ps5_main.cpp): what a plain open of that file reads in a game's folder. A .sdat/.edat file, which that
// open gives as it is, is decrypted here all the same, to check its blocks.
std::string ps5_sdata_check(const std::string& local_path)
{
	fs::file file(local_path);

	if (!file)
	{
		return fmt::format("%s cannot be opened (%s)", local_path, fs::g_tls_error);
	}

	const u64 raw_size = file.size();
	const bool wrapped = ps5_wrap_sdata(file);
	u8 first[16]{};
	const u64 got = file.read_at(0, first, sizeof(first));
	std::string text;

	for (u64 i = 0; i < got; i++)
	{
		text += (first[i] >= 0x20 && first[i] < 0x7f) ? static_cast<char>(first[i]) : '.';
	}

	// Every block, so that a block that does not decrypt (its hash) shows as a short read.
	u64 total = 0;
	std::vector<u8> buf(1 << 20);

	for (u64 n; (n = file.read_at(total, buf.data(), buf.size())) != 0;)
	{
		total += n;
	}

	return fmt::format("%s: %u bytes; %s; reads %u bytes, %u in all, starting \"%s\"", local_path, raw_size,
		!wrapped ? "not SDATA, read as it is" : ps5::sdata::named_npdrm(local_path) ? "SDATA, decrypted for this check (a game's plain open gets it as it is)" :
		"SDATA, read decrypted", file.size(), total, text);
}

// PS5SX3: the file of a module or overlay of a saved state, found and read as lv2_file::open() did when the game loaded it: its name may differ
// in case (TB15), and an SDATA file is read decrypted (m78). lv2_file::open() itself needs the mount table, which a state restores after them.
fs::file ps5_open_saved_module(std::string_view vpath, std::string local_path)
{
	fs::file file(local_path);

	if (!file)
	{
		local_path = ps5_case_fallback(vpath, local_path);

		if (local_path.empty() || !file.open(local_path))
		{
			return {};
		}
	}

	ps5_read_plain_sdata(vpath, local_path, file);
	return file;
}
#endif

lv2_fs_mount_point g_mp_sys_dev_usb{"/dev_usb", "CELL_FS_FAT", "CELL_FS_IOS:USB_MASS_STORAGE", 512, 0x100, 4096, lv2_mp_flag::no_uid_gid};
lv2_fs_mount_point g_mp_sys_dev_dvd{"/dev_ps2disc", "CELL_FS_ISO9660", "CELL_FS_IOS:PATA1_BDVD_DRIVE", 2048, 0x100, 32768, lv2_mp_flag::read_only + lv2_mp_flag::no_uid_gid, &g_mp_sys_dev_usb};
lv2_fs_mount_point g_mp_sys_dev_bdvd{"/dev_bdvd", "CELL_FS_ISO9660", "CELL_FS_IOS:PATA0_BDVD_DRIVE", 2048, 0x4D955, 2048, lv2_mp_flag::read_only + lv2_mp_flag::no_uid_gid, &g_mp_sys_dev_dvd};
lv2_fs_mount_point g_mp_sys_dev_hdd1{"/dev_hdd1", "CELL_FS_FAT", "CELL_FS_UTILITY:HDD1", 512, 0x3FFFF8, 32768, lv2_mp_flag::no_uid_gid + lv2_mp_flag::cache, &g_mp_sys_dev_bdvd};
lv2_fs_mount_point g_mp_sys_dev_hdd0{"/dev_hdd0", "CELL_FS_UFS", "CELL_FS_UTILITY:HDD0", 512, 0x24FAEA98, 4096, {}, &g_mp_sys_dev_hdd1};
lv2_fs_mount_point g_mp_sys_dev_flash3{"/dev_flash3", "CELL_FS_FAT", "CELL_FS_IOS:BUILTIN_FLSH3", 512, 0x400, 8192, lv2_mp_flag::no_uid_gid, &g_mp_sys_dev_hdd0}; // TODO confirm
lv2_fs_mount_point g_mp_sys_dev_flash2{"/dev_flash2", "CELL_FS_FAT", "CELL_FS_IOS:BUILTIN_FLSH2", 512, 0x8000, 8192, lv2_mp_flag::no_uid_gid, &g_mp_sys_dev_flash3}; // TODO confirm
lv2_fs_mount_point g_mp_sys_dev_flash{"/dev_flash", "CELL_FS_FAT", "CELL_FS_IOS:BUILTIN_FLSH1", 512, 0x63E00, 8192, lv2_mp_flag::no_uid_gid, &g_mp_sys_dev_flash2};
lv2_fs_mount_point g_mp_sys_host_root{"/host_root", "CELL_FS_DUMMYFS", "CELL_FS_DUMMY:/", 512, 0x100, 512, lv2_mp_flag::strict_get_block_size + lv2_mp_flag::no_uid_gid, &g_mp_sys_dev_flash};
lv2_fs_mount_point g_mp_sys_app_home{"/app_home", "CELL_FS_DUMMYFS", "CELL_FS_DUMMY:", 512, 0x100, 512, lv2_mp_flag::strict_get_block_size + lv2_mp_flag::no_uid_gid + lv2_mp_flag::reflection, &g_mp_sys_host_root};
lv2_fs_mount_point g_mp_sys_dev_root{"/", "CELL_FS_ADMINFS", "CELL_FS_ADMINFS:", 512, 0x100, 512, lv2_mp_flag::read_only + lv2_mp_flag::strict_get_block_size + lv2_mp_flag::no_uid_gid, &g_mp_sys_app_home};
lv2_fs_mount_point g_mp_sys_no_device{};
lv2_fs_mount_info  g_mi_sys_not_found{}; // wrapper for &g_mp_sys_no_device

namespace
{
	// cellFsChmod (sys_fs_chmod) taking the owner's read permission (CELL_FS_S_IRUSR) from a file on /dev_hdd0: the game's opens that
	// would read the file are then refused (CELL_EACCES) until a later chmod gives the permission back, and the mode stays with the file
	// across runs. Games mark a file they are still writing so. Juiced 2: Hot Import Nights (BLES00143, BLUS30084) creates each file of
	// its HDD cache, chmods it to 0200, copies it from the disc and chmods it to 0600 when the copy is whole, while its loader tries the
	// HDD's file first and reads the disc's when that open fails. RPCS3 kept no mode: a car the game loaded while its background copy was
	// being written was read cut short ("Streaming decompression error.", the game's own PPU trap at 0x1ce4c), and a copy cut short by
	// that crash or a quit stayed on the HDD looking whole, the game stopping the same way whenever it loaded that car again.
	// Only the files marked are kept (the others' mode stays the one sys_fs_stat makes up), in config/cellfs_modes.txt: a line a change,
	// "<mode in octal> <host path>" to mark, "- <host path>" to unmark, read when the first game file is opened, so that a file still
	// marked when the emulator stopped (a crash or a quit during the copy) is refused the next time as well. Only /dev_hdd0 (UFS) keeps a
	// mode: the console's FAT devices (dev_hdd1, dev_usb, dev_flash) have no permission bits to take.
	class lv2_fs_marked_modes
	{
	public:
		static lv2_fs_marked_modes& get()
		{
			// Never destroyed: a PPU thread may still be in one of its calls when the process exits
			static lv2_fs_marked_modes& s_modes = *new lv2_fs_marked_modes;
			return s_modes;
		}

		// Any file marked: all an open pays when none is (one atomic load)
		bool any() const
		{
			return m_count.load() != 0;
		}

		// A game's open (sys_fs_open, cellFsSdataOpen) that would read a marked file: refused with CELL_EACCES. Not an open that only
		// writes (the owner kept that permission), nor O_CREAT|O_EXCL (CELL_EEXIST comes first), nor O_RDWR|O_TRUNC, which the console
		// would refuse as well (O_RDWR needs the read permission): nothing cut short can be read through it, and Juiced 2's copy
		// (O_RDWR|O_CREAT|O_TRUNC, chmod 0200, copy, chmod 0600) then copies a file cut short in an earlier run again, the way it copies
		// any other, instead of meeting an error it never met here. Not checked in lv2_file::open: a descriptor opened before the chmod
		// stays usable, as on the console (loading a savestate opens the copy's destination, O_RDWR, again through it), and the
		// emulator's own opens (modules, overlays, SPU images) are not the game's.
		bool refuses_open(std::string_view vpath, s32 flags)
		{
			const s32 access = flags & CELL_FS_O_ACCMODE;

			if (!any() || access == CELL_FS_O_WRONLY || (access == CELL_FS_O_RDWR && flags & CELL_FS_O_TRUNC) ||
				(flags & (CELL_FS_O_CREAT | CELL_FS_O_EXCL)) == (CELL_FS_O_CREAT | CELL_FS_O_EXCL))
			{
				return false;
			}

			const std::string local_path = vfs::get(vpath);
			return find(local_path) && fs::is_file(local_path);
		}

		// The mode of a file the game took the owner's read permission from (none for the others)
		std::optional<s32> find(const std::string& local_path)
		{
			if (!any())
			{
				return std::nullopt;
			}

			std::shared_lock lock(m_mutex);

			if (const auto found = m_modes.find(local_path); found != m_modes.end())
			{
				return found->second;
			}

			return std::nullopt;
		}

		// A regular file's mode set by the game (on /dev_hdd0)
		void chmod(const std::string& local_path, s32 mode)
		{
			mode &= 07777;

			const bool readable = !!(mode & CELL_FS_S_IRUSR);

			if (readable && !any())
			{
				return;
			}

			// A change and its journal lines under m_change_mutex (taken before m_mutex): the lines are written in the order the
			// changes are made, and find() does not wait for the writing
			std::lock_guard change_lock(m_change_mutex);

			{
				std::lock_guard lock(m_mutex);

				if (readable)
				{
					if (!m_modes.erase(local_path))
					{
						return;
					}
				}
				else if (const auto [found, added] = m_modes.try_emplace(local_path, mode); !added)
				{
					if (found->second == mode)
					{
						return;
					}

					found->second = mode;
				}

				m_count = m_modes.size();
			}

			if (readable)
			{
				sys_fs.notice("cellFsChmod: %s readable again (mode %#o)", local_path, mode);
				write_journal(fmt::format("- %s\n", local_path));
			}
			else
			{
				sys_fs.notice("cellFsChmod: %s not readable (mode %#o): opening it for reading fails (CELL_EACCES) until its mode is set again", local_path, mode);
				write_journal(fmt::format("%o %s\n", mode, local_path));
			}
		}

		// The file deleted: a file made again there gets the mode it is made with
		void unlink(const std::string& local_path)
		{
			if (!any())
			{
				return;
			}

			std::lock_guard change_lock(m_change_mutex);

			{
				std::lock_guard lock(m_mutex);

				if (!m_modes.erase(local_path))
				{
					return;
				}

				m_count = m_modes.size();
			}

			write_journal(fmt::format("- %s\n", local_path));
		}

		// The file moved: its mode goes with it (and the file it replaced loses its own)
		void rename(const std::string& from, const std::string& to)
		{
			if (!any() || from == to)
			{
				return;
			}

			std::lock_guard change_lock(m_change_mutex);

			std::string lines;

			{
				std::lock_guard lock(m_mutex);

				if (const auto found = m_modes.find(from); found != m_modes.end())
				{
					const s32 mode = found->second;
					m_modes.erase(found);
					m_modes.insert_or_assign(to, mode);
					lines = fmt::format("- %s\n%o %s\n", from, mode, to);
				}
				else if (m_modes.erase(to))
				{
					lines = fmt::format("- %s\n", to);
				}
				else
				{
					return;
				}

				m_count = m_modes.size();
			}

			write_journal(lines);
		}

	private:
		lv2_fs_marked_modes()
			: m_path(fs::get_config_dir(true) + "cellfs_modes.txt")
		{
			fs::file file(m_path);

			if (!file)
			{
				return;
			}

			std::string text(file.size(), '\0');
			text.resize(file.read(text.data(), text.size()));
			file.close();

			// Written again with only the files still marked, also when a line is not whole: the last one, written while the emulator
			// stopped, would have the next one written on its end
			bool rewrite = !text.empty() && text.back() != '\n';
			usz lines = 0;

			for (usz pos = 0; pos < text.size();)
			{
				usz end = text.find('\n', pos);

				if (end == umax)
				{
					end = text.size();
				}

				const std::string_view line(text.data() + pos, end - pos);
				pos = end + 1;

				const usz space = line.find(' ');

				if (space == umax || space + 1 >= line.size())
				{
					rewrite = true;
					continue;
				}

				lines++;

				std::string path(line.substr(space + 1));
				s32 mode = 0;

				if (const auto [ptr, ec] = std::from_chars(line.data(), line.data() + space, mode, 8);
					ec != std::errc{} || ptr != line.data() + space || mode & CELL_FS_S_IRUSR)
				{
					m_modes.erase(path); // "- <path>"
				}
				else
				{
					m_modes.insert_or_assign(std::move(path), mode);
				}
			}

			// A file deleted outside the emulator since is not marked any more
			std::erase_if(m_modes, [](const auto& entry) { return !fs::is_file(entry.first); });

			m_count = m_modes.size();

			for (const auto& [path, mode] : m_modes)
			{
				sys_fs.warning("cellFsChmod: %s still has mode %#o from an earlier run (the game took the read permission away and had not given it back, as for a copy cut short): opening it for reading fails (CELL_EACCES) until the game sets its mode again", path, mode);
			}

			if (m_modes.empty())
			{
				fs::remove_file(m_path);
			}
			else if (rewrite || lines != m_modes.size())
			{
				std::string compact;

				for (const auto& [path, mode] : m_modes)
				{
					fmt::append(compact, "%o %s\n", mode, path);
				}

				// Replaced whole or not at all (a temporary file renamed over it): the emulator stopping meanwhile leaves the old one
				fs::pending_file out(m_path);

				if (!out.file || out.file.write(compact.data(), compact.size()) != compact.size() || !out.commit())
				{
					sys_fs.error("cellFsChmod: %s could not be written again (%s)", m_path, fs::g_tls_error);
				}
			}
		}

		// A change's lines at the journal's end (m_change_mutex held)
		void write_journal(const std::string& lines)
		{
			if (m_journal_failed)
			{
				return;
			}

			if (!m_journal && !m_journal.open(m_path, fs::write + fs::append + fs::create))
			{
				m_journal_failed = true;
				sys_fs.error("cellFsChmod: %s could not be opened (%s): the modes set from now on are kept for this run only", m_path, fs::g_tls_error);
				return;
			}

#ifdef RPCS3_PLATFORM_PS5
			const fs::cache_writes full_storage_is_not_fatal; // (PS5SX3: the modes are then kept for this run only)
#endif

			if (m_journal.write(lines.data(), lines.size()) != lines.size())
			{
				m_journal_failed = true;
				sys_fs.error("cellFsChmod: %s could not be written (%s): the modes set from now on are kept for this run only", m_path, fs::g_tls_error);
			}
		}

		const std::string m_path;
		std::shared_mutex m_mutex; // m_modes
		std::unordered_map<std::string, s32> m_modes;
		std::atomic<usz> m_count{0};
		std::mutex m_change_mutex; // a change of m_modes and the writing of its lines (m_journal, m_journal_failed)
		fs::file m_journal;
		bool m_journal_failed = false;
	};
}

#ifdef RPCS3_PLATFORM_PS5
void lv2_fs_forget_mode(const std::string& local_path)
{
	// The process's first call reads the journal, which leaves out the files that are gone (this one too); later ones write "- <path>"
	lv2_fs_marked_modes::get().unlink(local_path);
}
#endif

struct hdd_read_state
{
	shared_mutex mutex;
	u64 busy_until = 0;

	struct cached_block
	{
		std::string path;
		u64 offset = 0;
		u64 age = 0;
	};

	std::array<cached_block, 96> cache;
	std::array<cached_block, 24> lookup_cache;
	u64 age = 0;
	std::string last_path;
	u64 last_end_offset = 0;
	u64 last_end_time = 0;
};

template<>
void fmt_class_string<lv2_file_type>::format(std::string& out, u64 arg)
{
	format_enum(out, arg, [](lv2_file_type type)
	{
		switch (type)
		{
		case lv2_file_type::regular: return "Regular file";
		case lv2_file_type::sdata: return "SDATA";
		case lv2_file_type::edata: return "EDATA";
		}

		return unknown;
	});
}

template<>
void fmt_class_string<lv2_file>::format(std::string& out, u64 arg)
{
	const auto& file = get_object(arg);

	auto get_size = [](u64 size) -> std::string
	{
		if (size == umax)
		{
			return "N/A";
		}

		std::string size_str;
		switch (std::bit_width(size) / 10 * 10)
		{
		case 0: fmt::append(size_str, "%u", size); break;
		case 10:
		{
			if (size <= 9999)
			{
				fmt::append(size_str, "%u", size);
				break;
			}

			fmt::append(size_str, "%gKB", size / 1024.);
			break;
		}
		case 20: fmt::append(size_str, "%gMB", size / (1024. * 1024)); break;

		default:
		case 30: fmt::append(size_str, "%gGB", size / (1024. * 1024 * 1024)); break;
		}

		const usz must_be_larger = size_str.ends_with("B") ? 5 : 3;

		if (usz dot_pos = size_str.find_first_of("."); size_str.size() >= must_be_larger && dot_pos < size_str.size() - must_be_larger)
		{
			const usz dig_pos = dot_pos + 1;

			if (must_be_larger == 5)
			{
				size_str.erase(size_str.begin() + dig_pos + 3, size_str.begin() + (size_str.size() - 2));
			}
			else
			{
				size_str.erase(size_str.begin() + dig_pos + 3, size_str.end());
			}
		}

		return size_str;
	};

	const usz pos = file.file ? file.file.pos() : umax;
	const usz size = file.file ? file.file.size() : umax;
	const usz read = file.reads_total;
	const usz write = file.writes_total;

	fmt::append(out, u8"%s, '%s', Mode: 0x%x, Flags: 0x%x, Pos/Size: %s/%s (0x%x/0x%x), Read/Written: %s/%s (0x%x/0x%x)", file.type, file.name.data(), file.mode, file.flags, get_size(pos), get_size(size), pos, size
		, get_size(read), get_size(write), read, write);
}

template<>
void fmt_class_string<lv2_dir>::format(std::string& out, u64 arg)
{
	const auto& dir = get_object(arg);

	fmt::append(out, u8"Directory, '%s', Entries: %u/%u", dir.name.data(), std::min<u64>(dir.pos, dir.entries.size()), dir.entries.size());
}

bool has_fs_write_rights(std::string_view vpath)
{
	// VSH has access to everything
	const bool has_root_perm = g_ps3_process_info.has_root_perm();

	const auto parent_dir = fs::get_parent_dir_view(vpath);
	const auto [dev_root, trail] = lv2_fs_object::get_path_root_and_trail(parent_dir);

	// This is not exhaustive, PS3 has a unix filesystem with rights for each directory and files
	// This is mostly meant to protect against games doing insane things (ie NPUB30003 => NPUB30008)
	if (dev_root == "dev_hdd0"sv && (trail.empty() || trail == "game"sv))
		return has_root_perm;

	// This is read-only for games
	if (dev_root.starts_with("dev_flash"sv))
		return has_root_perm;

	// Technically should not reach here, but handle it anyways
	if (dev_root == "dev_bdvd"sv || dev_root == "dev_ps2disc"sv || dev_root.empty())
		return false;

	return true;
}

bool verify_mself(const fs::file& mself_file)
{
	FsMselfHeader mself_header;
	if (!mself_file.read<FsMselfHeader>(mself_header))
	{
		sys_fs.error("verify_mself: Didn't read expected bytes for header.");
		return false;
	}

	if (mself_header.m_magic != 0x4D534600u)
	{
		sys_fs.error("verify_mself: Header magic is incorrect.");
		return false;
	}

	if (mself_header.m_format_version != 1u)
	{
		sys_fs.error("verify_mself: Unexpected header format version.");
		return false;
	}

	// sanity check
	if (mself_header.m_entry_size != sizeof(FsMselfEntry))
	{
		sys_fs.error("verify_mself: Unexpected header entry size.");
		return false;
	}

	mself_file.seek(0);

	return true;
}

// TODO: May not be thread-safe (or even, process-safe)
bool has_non_directory_components(std::string_view path, bool ends_with_delim_dot_or_dotdot)
{
	std::string sub_path{path};

	fs::stat_t stat{};

	if (ends_with_delim_dot_or_dotdot)
	{
		// Special case: /dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN/./ is not allowed
		// Because lookup inside a file is not allowed, even if /./ points to itself
		// This check is relevant only for when it is at the end of path
		// Because if it is other path componenets the functions handle it fine
		// We cannot know this from `path` argument because it is resolved by VFS
		std::string_view edited_path{path};

		edited_path = edited_path.substr(0, edited_path.find_last_not_of(fs::delim) + 1);

		const auto elem = edited_path.substr(edited_path.find_last_of(fs::delim) + 1); 

		if (elem == "." || elem == "..")
		{
			edited_path.remove_suffix(elem.size());
			edited_path = edited_path.substr(0, edited_path.find_last_not_of(fs::delim) + 1);
		}

		if (fs::get_stat(std::string{edited_path}, stat))
		{
			if (!stat.is_directory)
			{
				sys_fs.warning("has_non_directory_components() returned an affirmative (edited_path=%s)", edited_path);
			}

			return !stat.is_directory;
		}

		if (fs::g_tls_error == fs::error::notdir)
		{
			return true;
		}

		if (fs::g_tls_error != fs::error::inval && fs::g_tls_error != fs::error::noent)
		{
			fmt::throw_exception("sys_fs: fs::get_stat() failed with error '%s' (edited_path=%s)", fs::g_tls_error, edited_path);
		}
	}

	while (true)
	{
		std::string_view path_sv = fs::get_parent_dir_view(sub_path);
		const usz sv_size = path_sv.size();

		if (sv_size >= sub_path.size())
		{
			sys_fs.warning("has_non_directory_components() did not find a directory! (path=%s, sub_path=%s)", path, sub_path);
			break;
		}

		// Trim child path tail
		path_sv = {};
		sub_path.resize(sv_size);

		if (fs::get_stat(sub_path, stat))
		{
			if (!stat.is_directory)
			{
				sys_fs.warning("has_non_directory_components() returned an affirmative (sub_path=%s)", sub_path);
			}

			return !stat.is_directory;
		}

		if (fs::g_tls_error == fs::error::notdir)
		{
			return true;
		}

		if (fs::g_tls_error != fs::error::inval && fs::g_tls_error != fs::error::noent)
		{
			fmt::throw_exception("sys_fs: fs::get_stat() failed with error '%s' (sub_path=%s)", fs::g_tls_error, sub_path);
		}
	}

	return false;
}

// Takes virtual path only
bool ends_with_delim_dot_or_dotdot(std::string_view vpath)
{
	if (vpath.find_last_not_of('/') != vpath.size() - 1)
	{
		return true;
	}

	return vpath.ends_with("/.") || vpath.ends_with("/..");
}

lv2_fs_mount_info_map::lv2_fs_mount_info_map()
{
	for (auto mp = &g_mp_sys_dev_root; mp; mp = mp->next) // Scan and keep track of pre-mounted devices
	{
		if (mp == &g_mp_sys_dev_usb)
		{
			for (int i = 0; i < 8; i++)
			{
				if (!vfs::get(fmt::format("%s%03d", mp->root, i)).empty())
				{
					add(fmt::format("%s%03d", mp->root, i), mp, fmt::format("%s%03d", mp->device, i), mp->file_system, false);
				}
			}
		}
		else if (mp == &g_mp_sys_dev_root || !vfs::get(mp->root).empty())
		{
			add(std::string(mp->root), mp, mp->device, mp->file_system, mp == &g_mp_sys_dev_flash); // /dev_flash is mounted in read only mode initially
		}
	}
}

lv2_fs_mount_info_map::~lv2_fs_mount_info_map()
{
	for (const auto& [path, info] : map)
		vfs_unmount(path, false); // Do not remove the value from the map we are iterating over.
}

bool lv2_fs_mount_info_map::remove(std::string_view path)
{
	if (const auto iterator = map.find(path); iterator != map.end())
	{
		map.erase(iterator);
		return true;
	}
	return false;
}

const lv2_fs_mount_info& lv2_fs_mount_info_map::lookup(std::string_view path, bool no_cell_fs_path, std::string* mount_path) const
{
	const auto [dev_root, trail] = lv2_fs_object::get_path_root_and_trail(path);

	if (dev_root.empty())
	{
		if (trail.empty())
		{
			return map.find("/")->second;
		}

		return g_mi_sys_not_found;
	}

	if (const auto iterator = map.find("/" + std::string{dev_root}); iterator != map.end())
	{
		constexpr std::string_view cell_fs_path = "CELL_FS_PATH:"sv;

		const lv2_fs_mount_info* ret = nullptr;

		if (no_cell_fs_path && iterator->second.device.starts_with(cell_fs_path))
			ret = &lookup(iterator->second.device.substr(cell_fs_path.size()), no_cell_fs_path, mount_path); // Recursively look up the parent mount info

		if (!ret)
		{
			if (mount_path)
				*mount_path = iterator->first;

			ret = &iterator->second;
		}

		if (ret->mp->flags & lv2_mp_flag::reflection)
		{
			ret = &lookup(Emu.GetDir(), false, nullptr);
		}

		return *ret;
	}

	return g_mi_sys_not_found;
}

u64 lv2_fs_mount_info_map::get_all(CellFsMountInfo* info, u64 len) const
{
	if (!info)
		return map.size();

	u64 count = 0;

	for (const auto& [path, mount_info] : map)
	{
		if (count >= len)
			break;

		strcpy_trunc(info[count].mount_path, path);
		strcpy_trunc(info[count].filesystem, mount_info.file_system);
		strcpy_trunc(info[count].dev_name, mount_info.device);
		if (mount_info.read_only || mount_info.mp->flags & lv2_mp_flag::read_only)
			info[count].unk[4] |= 0x10000000;

		count++;
	}

	return count;
}

bool lv2_fs_mount_info_map::is_device_mounted(std::string_view device_name) const
{
	return std::any_of(map.begin(), map.end(), [&](const decltype(map)::value_type& info) { return info.second.device == device_name; });
}

bool lv2_fs_mount_info_map::vfs_unmount(std::string_view vpath, bool remove_from_map)
{
	const std::string local_path = vfs::get(vpath);

	if (local_path.empty())
		return false;

	if (fs::is_file(local_path))
	{
		if (fs::remove_file(local_path))
		{
			sys_fs.notice("Removed simplefs file \"%s\"", local_path);
		}
		else
		{
			sys_fs.error("Failed to remove simplefs file \"%s\"", local_path);
		}
	}

	const bool result = vfs::unmount(vpath);

	if (result && remove_from_map)
		g_fxo->get<lv2_fs_mount_info_map>().remove(vpath);

	return result;
}

std::pair<std::string_view, std::string> lv2_fs_object::get_path_root_and_trail(std::string_view filename)
{
	if (filename.empty())
	{
		// Should CELL_ENOENT later - root cannot have a trail
		return {""sv, "ENOENT"};
	}

	std::string_view root;
	std::string trail;

	usz level = 0;
	usz pos = 0;

	while (pos != umax)
	{
		const usz ndl_pos = filename.find_first_not_of("/", pos);

		if (ndl_pos == pos)
		{
			// Should CELL_ENOENT later - root cannot have a trail
			return {""sv, "ENOENT"};
		}

		if (ndl_pos == umax)
		{
			break;
		}

		const usz dl_pos = ndl_pos == umax ? usz{umax} : filename.find_first_of("/", ndl_pos);
		std::string_view component = filename.substr(ndl_pos, dl_pos - ndl_pos);

		if (component == "."sv)
		{
			// No change
			// level += 0;
			pos = dl_pos;
			continue;
		}

		if (component == ".."sv)
		{
			if (level > 1)
			{
				ensure(!trail.empty());
				trail.resize(trail.find_last_of("/") + 1);
				trail.resize(trail.find_last_not_of("/") + 1);
			}
			else if (level == 1)
			{
				// Reset root
				root = {};
			}
			else//if (level == 0)
			{
				// Should CELL_ENOENT later - root cannot have a trail
				return {""sv, "ENOENT"};
			}

			ensure(level)--;
			pos = dl_pos;
			continue;
		}

		if (level == 0)
		{
			root = component;
		}
		else if (trail.empty())
		{
			trail = std::string{component};
		}
		else
		{
			trail += "/";
			trail.append(component);
		}

		level++;
		pos = dl_pos;
	}

	return { root, std::move(trail) };
}

lv2_fs_mount_point* lv2_fs_object::get_mp(std::string_view filename, std::string* vfs_path)
{
	constexpr std::string_view cell_fs_path = "CELL_FS_PATH:"sv;
	const bool is_cell_fs_path = filename.starts_with(cell_fs_path);

	if (is_cell_fs_path)
		filename.remove_prefix(cell_fs_path.size());

	const bool is_path = filename.starts_with("/"sv);
	std::string mp_name = is_path ? "/" + std::string{get_path_root_and_trail(filename).first} : std::string(filename);

	const auto check_mp = [&]()
	{
		for (auto mp = &g_mp_sys_dev_root; mp; mp = mp->next)
		{
			const bool device_alias_check = !is_path && (
				(mp == &g_mp_sys_dev_hdd0 && mp_name == "CELL_FS_IOS:PATA0_HDD_DRIVE"sv) ||
				(mp == &g_mp_sys_dev_hdd1 && mp_name == "CELL_FS_IOS:PATA1_HDD_DRIVE"sv) ||
				(mp == &g_mp_sys_dev_flash && mp_name == "CELL_FS_IOS:BUILTIN_FLASH"sv) ||
				(mp == &g_mp_sys_dev_flash && mp_name == "CELL_FS_IOS:BUILTIN_FLSH1"sv) ||
				(mp == &g_mp_sys_dev_flash2 && mp_name == "CELL_FS_IOS:BUILTIN_FLSH2"sv) ||
				(mp == &g_mp_sys_dev_flash3 && mp_name == "CELL_FS_IOS:BUILTIN_FLSH3"sv)); // TODO confirm

			if (mp == &g_mp_sys_dev_usb)
			{
				if (mp_name.starts_with(is_path ? mp->root : mp->device))
				{
					if (!is_path)
						mp_name = fmt::format("%s%s", mp->root, mp_name.substr(mp->device.size()));
					return mp;
				}
			}
			else if ((is_path ? mp->root : mp->device) == mp_name || device_alias_check)
			{
				if (!is_path)
					mp_name = mp->root;
				return mp;
			}
		}
		return &g_mp_sys_no_device; // Default fallback
	};

	const auto result = check_mp();

	if (vfs_path)
	{
		if (is_cell_fs_path)
			*vfs_path = vfs::get(filename);
		else if (result == &g_mp_sys_dev_hdd0)
			*vfs_path = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0, rpcs3::utils::get_emu_dir());
		else if (result == &g_mp_sys_dev_hdd1)
			*vfs_path = g_cfg_vfs.get(g_cfg_vfs.dev_hdd1, rpcs3::utils::get_emu_dir());
		else if (result == &g_mp_sys_dev_usb)
			*vfs_path = g_cfg_vfs.get_device(g_cfg_vfs.dev_usb, mp_name, rpcs3::utils::get_emu_dir()).path;
		else if (result == &g_mp_sys_dev_bdvd)
			*vfs_path = g_cfg_vfs.get(g_cfg_vfs.dev_bdvd, rpcs3::utils::get_emu_dir());
		else if (result == &g_mp_sys_dev_dvd)
			*vfs_path = g_cfg_vfs.get(g_cfg_vfs.dev_bdvd, rpcs3::utils::get_emu_dir()); // For compatibility
		else if (result == &g_mp_sys_app_home)
			*vfs_path = g_cfg_vfs.get(g_cfg_vfs.app_home, rpcs3::utils::get_emu_dir());
		else if (result == &g_mp_sys_host_root && g_cfg.vfs.host_root)
			*vfs_path = "/";
		else if (result == &g_mp_sys_dev_flash)
			*vfs_path = g_cfg_vfs.get_dev_flash();
		else if (result == &g_mp_sys_dev_flash2)
			*vfs_path = g_cfg_vfs.get_dev_flash2();
		else if (result == &g_mp_sys_dev_flash3)
			*vfs_path = g_cfg_vfs.get_dev_flash3();
		else
			*vfs_path = {};
	}

	return result;
}

lv2_fs_object::lv2_fs_object(std::string_view filename)
	: name(get_name(filename))
	, mp(g_fxo->get<lv2_fs_mount_info_map>().lookup(name.data()))
{
}

lv2_fs_object::lv2_fs_object(utils::serial& ar, bool)
	: name(ar.pop<decltype(name)>())
	, mp(g_fxo->get<lv2_fs_mount_info_map>().lookup(name.data()))
{
}

u64 lv2_file::schedule_read(u64 size, u64 start, u64 offset) const
{
	if (!size || start == umax)
	{
		return 0;
	}

	// Measured on a stock PS3 HDD
	constexpr u64 transfer_rate = 63'000 * 1024;
	constexpr u64 block_size = 0x10000;
	constexpr u64 read_ahead_size = 0x100000;
	u64 duration = 70 + size * 1'000'000 / transfer_rate;
	auto& hdd = g_fxo->get<hdd_read_state>();
	std::lock_guard lock(hdd.mutex);
	bool cached = true;

	if (type == lv2_file_type::regular)
	{
		const bool hdd0 = mp == &g_mp_sys_dev_hdd0;
		std::span<hdd_read_state::cached_block> cache(hdd.cache.data() + (hdd0 ? 0 : 32), hdd0 ? 32 : 64);
		std::span<hdd_read_state::cached_block> lookup_cache(hdd.lookup_cache);
		const u64 first = offset & ~(block_size - 1);
		const u64 last = (offset + size - 1) & ~(block_size - 1);
		const u64 count = (last - first) / block_size + 1;
		u64 first_missing = umax;

		const auto find_block = [&](std::span<hdd_read_state::cached_block> entries, u64 block)
		{
			return std::find_if(entries.begin(), entries.end(), [&](const auto& entry)
			{
				return entry.age && entry.offset == block && entry.path == real_path;
			});
		};

		const auto cache_block = [&](std::span<hdd_read_state::cached_block> entries, u64 block)
		{
			auto it = find_block(entries, block);
			if (it == entries.end())
			{
				it = std::min_element(entries.begin(), entries.end(), [](const auto& a, const auto& b)
				{
					return a.age < b.age;
				});
				it->path = real_path;
				it->offset = block;
			}
			it->age = ++hdd.age;
		};

		for (u64 i = 0; i < count; i++)
		{
			const u64 block = first + i * block_size;
			if (find_block(cache, block) == cache.end())
			{
				if (first_missing == umax)
				{
					first_missing = std::max(block, offset);
				}

				// UFS needs indirect blocks to locate data beyond the first 12 blocks
				if (hdd0 && block >= 12 * 0x4000)
				{
					std::array<u64, 3> missing{};
					u64 missing_count = 0;
					u64 index = (block / 0x4000 - 12) / 2048;
					for (u64 level = 1; level <= missing.size(); level++)
					{
						const u64 key = (1ull << 63) | (index << 2) | level;
						if (find_block(lookup_cache, key) != lookup_cache.end())
						{
							cache_block(lookup_cache, key);
							break;
						}
						missing[missing_count++] = key;
						if (!index)
						{
							break;
						}
						index = (index - 1) / 2048;
					}
					while (missing_count)
					{
						cache_block(lookup_cache, missing[--missing_count]);
						duration += 11'111;
					}
				}
				if (hdd0)
				{
					cache_block(lookup_cache, block);
				}
			}
			cache_block(cache, block);
		}

		cached = first_missing == umax;

		if (!cached)
		{
			u64 seek = hdd0 ? 13'000 : 10'000;
			if (hdd.last_path == real_path && first_missing >= hdd.last_end_offset && first_missing - hdd.last_end_offset < read_ahead_size)
			{
				const u64 skipped = (first_missing - hdd.last_end_offset) * 1'000'000 / transfer_rate;
				const u64 idle = start > hdd.last_end_time ? start - hdd.last_end_time : 0;
				seek = skipped > idle ? skipped - idle : 0;
			}
			duration += seek;
		}
	}

	const u64 end = std::max(hdd.busy_until, start) + duration;
	hdd.busy_until = end;
	if (!cached)
	{
		hdd.last_path = real_path;
		hdd.last_end_offset = offset + size;
		hdd.last_end_time = end;
	}
	return end;
}

void lv2_file::wait_read(ppu_thread& ppu, u64 end)
{
	if (!end)
	{
		return;
	}

	if (const u64 now = get_guest_system_time(); end > now)
	{
		lv2_obj::wait_timeout(end - now, &ppu);
	}
}

u64 lv2_file::op_read(const fs::file& file, vm::ptr<void> buf, u64 size, u64 opt_pos)
{
	if (u64 region = buf.addr() >> 28, region_end = (buf.addr() + size) >> 28;
		size < u32{umax} && region == region_end && (region == 0 || region == 0xD) && vm::check_addr(buf.addr(), vm::page_writable, static_cast<u32>(size)))
	{
		// Optimize reads from safe memory
		const auto buf_ptr = vm::get_super_ptr(buf.addr());
		return (opt_pos == umax ? file.read(buf_ptr, size) : file.read_at(opt_pos, buf_ptr, size));
	}

	// Copy data from intermediate buffer (avoid passing vm pointer to a native API)
	std::vector<uchar> local_buf(std::min<u64>(size, 65536));

	u64 result = 0;

	while (result < size)
	{
		const u64 block = std::min<u64>(size - result, local_buf.size());
		const u64 nread = (opt_pos == umax ? file.read(local_buf.data(), block) : file.read_at(opt_pos + result, local_buf.data(), block));

		std::memcpy(static_cast<uchar*>(buf.get_ptr()) + result, local_buf.data(), nread);
		result += nread;

		if (nread < block)
		{
			break;
		}
	}

	return result;
}

u64 lv2_file::op_write(const fs::file& file, vm::cptr<void> buf, u64 size)
{
	if (u64 region = buf.addr() >> 28, region_end = (buf.addr() + size) >> 28;
		size < u32{umax} && region == region_end && (region == 0 || region == 0xD) && vm::check_addr(buf.addr(), vm::page_readable, static_cast<u32>(size)))
	{
		// Optimize writes from safe memory
		const auto buf_ptr = vm::get_super_ptr(buf.addr());
		return file.write(buf_ptr, size);
	}

	// Copy data to intermediate buffer (avoid passing vm pointer to a native API)
	std::vector<uchar> local_buf(std::min<u64>(size, 65536));

	u64 result = 0;

	while (result < size)
	{
		const u64 block = std::min<u64>(size - result, local_buf.size());
		std::memcpy(local_buf.data(), static_cast<const uchar*>(buf.get_ptr()) + result, block);
		const u64 nwrite = file.write(+local_buf.data(), block);
		result += nwrite;

		if (nwrite < block)
		{
			break;
		}
	}

	return result;
}

lv2_file::lv2_file(utils::serial& ar)
	: lv2_fs_object(ar, false)
	, mode(ar)
	, flags(ar)
	, type(ar)
{
	[[maybe_unused]] const s32 version = GET_SERIALIZATION_VERSION(lv2_fs);

	ar(lock);

	be_t<u64> arg = 0;
	u64 size = 0;

	switch (type)
	{
	case lv2_file_type::regular: break;
	case lv2_file_type::sdata: arg = 0x18000000010, size = 8; break; // TODO: Fix
	case lv2_file_type::edata: arg = 0x2, size = 8; break;
	}

	const std::string retrieve_real = ar.pop<std::string>();

	if (type == lv2_file_type::edata && version >= 2)
	{
		ar(g_fxo->get<loaded_npdrm_keys>().one_time_key);
	}

	open_result_t res = lv2_file::open(retrieve_real, flags & CELL_FS_O_ACCMODE, mode, size ? &arg : nullptr, size);
	file = std::move(res.file);
	real_path = std::move(res.real_path);

	g_fxo->get<loaded_npdrm_keys>().npdrm_fds.raw() += type != lv2_file_type::regular;
	g_fxo->get<loaded_npdrm_keys>().one_time_key = {};

	if (ar.pop<bool>()) // see lv2_file::save in_mem
	{
		const fs::stat_t stat = ar.pop<fs::stat_t>();

		std::vector<u8> buf(stat.size);
		ar(std::span<u8>(buf.data(), buf.size()));

		file = fs::make_stream<std::vector<u8>>(std::move(buf), stat);
	}

	if (!file)
	{
		sys_fs.error("Failed to load \'%s\' file for savestates (res=%s, vpath=\'%s\', real-path=\'%s\', type=%s, flags=0x%x)", name.data(), res.error, retrieve_real, real_path, type, flags);
		ar.pos += sizeof(u64);
		ensure(!!g_cfg.savestate.state_inspection_mode);
		return;
	}
	else
	{
		sys_fs.success("Loaded file descriptor \'%s\' file for savestates (vpath=\'%s\', type=%s, flags=0x%x, id=%d)", name.data(), retrieve_real, type, flags, idm::last_id());
	}

	file.seek(ar.pop<s64>());
}

void lv2_file::save(utils::serial& ar)
{
	USING_SERIALIZATION_VERSION(lv2_fs);
	ar(name, mode, flags, type, lock, ensure(vfs::retrieve(real_path), FN(!x.empty())));

	if (type == lv2_file_type::edata)
	{
		auto file_ptr = file.release();
		ar(static_cast<EDATADecrypter*>(file_ptr.get())->get_key());
		file.reset(std::move(file_ptr));
	}

	if (!mp.read_only && !(mp.mp->flags & lv2_mp_flag::read_only) && flags & CELL_FS_O_ACCMODE)
	{
		// Ensure accurate timestamps and content on disk
		file.sync();
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 TB15: a descriptor the game opened write-only cannot be read: its contents for the state come from the file opened again,
	// read-only, by its path (The Walking Dead's '/dev_hdd0/game/BLES01779/ICON0.PNG.temp', flags 0x241, written by the PS5SX3 Helper,
	// whose descriptor has no file id: "Verification failed ... fs::unix_file::read_at (errno=9)" and the savestate, and the game, ended).
	const bool write_only = (flags & CELL_FS_O_ACCMODE) == CELL_FS_O_WRONLY;
	fs::file reopened;
#endif

	// UNIX allows deletion of files while descriptors are still opened
	// descriptors shall keep the data in memory in this case
	const bool in_mem = [&]()
	{
		if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
		{
			return false;
		}

		fs::file test{real_path};

		if (!test)
		{
			if (fs::is_file(real_path + ".66600"))
			{
				// May be a split-files descriptor, don't even bother
				return false;
			}

			return true;
		}

		fs::file_id test_s = test.get_id();
		fs::file_id file_s = file.get_id();

#ifdef RPCS3_PLATFORM_PS5
		if (!test_s.is_coherent_with(file_s))
		{
			reopened = std::move(test); // (opened for reading: what a write-only descriptor's contents are read from)
			return true;
		}

		return false;
#else
		return !test_s.is_coherent_with(file_s);
#endif
	}();

	ar(in_mem);

	if (in_mem)
	{
		fs::stat_t stats = file.get_stat();

		sys_fs.error("Saving \'%s\' LV2 file descriptor in memory! (exists=%s, type=%s, flags=0x%x, size=0x%x)", name.data(), fs::is_file(real_path), type, flags, stats.size);

		const usz patch_stats_pos = ar.seek_end();

		ar(stats);

		u8* const contents = ar.pad_from_end(stats.size);

#ifdef RPCS3_PLATFORM_PS5
		fs::file& source = write_only && reopened ? reopened : file;

		if (write_only && !reopened)
		{
			// The file is gone (or another one has its name): what this descriptor wrote can no longer be read by anyone, the game
			// included (it cannot read a write-only descriptor). Its size is kept, with zeros for the contents.
			sys_fs.warning("PS5: '%s' is write-only and its file is gone: kept in the state as 0x%x zero bytes", name.data(), stats.size);
			std::memset(contents, 0, stats.size);
		}
		else if (write_only)
		{
			sys_fs.warning("PS5: '%s' is write-only: its contents for the state are read from '%s' opened again for reading", name.data(), real_path);
		}

		if (usz read_size = write_only && !reopened ? stats.size : source.read_at(0, contents, stats.size); read_size != stats.size)
#else
		if (usz read_size = file.read_at(0, contents, stats.size); read_size != stats.size)
#endif
		{
			ensure(read_size < stats.size);
			sys_fs.error("Read less than expected! (new-size=0x%x)", read_size);
			ar.trunc(stats.size - read_size);
			stats.size = read_size;
			ar.patch_raw_data(patch_stats_pos, &stats, sizeof(stats));
		}
	}

	ar(file.pos());
}

lv2_dir::lv2_dir(utils::serial& ar)
	: lv2_fs_object(ar, false)
	, entries([&]
	{
		std::vector<fs::dir_entry> entries;

		u64 size = 0;
		ar.deserialize_vle(size);
		entries.resize(size);

		for (auto& entry : entries)
		{
			ar(entry.name, static_cast<fs::stat_t&>(entry));
		}

		return entries;
	}())
	, pos(ar.pop<u64>())
{
	// Every lv2_dir carries . and .., so supply the ones the saved listing lacks
	// Taken in reverse, because each one is pushed to the front and . has to end up ahead of ..
	for (std::string_view name : {".."sv, "."sv})
	{
		if (std::none_of(entries.cbegin(), entries.cend(), FN(x.name == name)))
		{
			fs::dir_entry& entry = *entries.emplace(entries.begin());
			entry.name = name;
			entry.is_directory = true;

			// Each insertion shifts every index, so an enumeration already under way follows along
			if (pos.raw())
			{
				pos.raw()++;
			}
		}
	}
}

void lv2_dir::save(utils::serial& ar)
{
	USING_SERIALIZATION_VERSION(lv2_fs);

	ar(name);

	ar.serialize_vle(entries.size());

	for (auto& entry : entries)
	{
		ar(entry.name, static_cast<const fs::stat_t&>(entry));
	}

	ar(pos);
}

loaded_npdrm_keys::loaded_npdrm_keys(utils::serial& ar)
{
	save(ar);
}

void loaded_npdrm_keys::save(utils::serial& ar)
{
	ar(dec_keys_pos);
	ar(std::span(dec_keys, std::min<usz>(std::size(dec_keys), dec_keys_pos)));
}

struct lv2_file::file_view : fs::file_base
{
	const shared_ptr<lv2_file> m_file;
	const u64 m_off;
	u64 m_pos;

	explicit file_view(const shared_ptr<lv2_file>& _file, u64 offset)
		: m_file(_file)
		, m_off(offset)
		, m_pos(0)
	{
	}

	~file_view() override
	{
	}

	fs::stat_t get_stat() override
	{
		fs::stat_t stat = m_file->file.get_stat();

		// TODO: Check this on realhw
		//stat.size = utils::sub_saturate<u64>(stat.size, m_off);

		stat.is_writable = false;
		return stat;
	}

	bool trunc(u64) override
	{
		return false;
	}

	u64 read(void* buffer, u64 size) override
	{
		const u64 result = file_view::read_at(m_pos, buffer, size);

		m_pos += result;
		return result;
	}

	u64 read_at(u64 offset, void* buffer, u64 size) override
	{
		return m_file->file.read_at(m_off + offset, buffer, size);
	}

	u64 write(const void*, u64) override
	{
		return 0;
	}

	u64 seek(s64 offset, fs::seek_mode whence) override
	{
		const s64 new_pos =
			whence == fs::seek_set ? offset :
			whence == fs::seek_cur ? offset + m_pos :
			whence == fs::seek_end ? offset + size() : -1;

		if (new_pos < 0)
		{
			fs::g_tls_error = fs::error::inval;
			return -1;
		}

		m_pos = new_pos;
		return m_pos;
	}

	u64 size() override
	{
		return utils::sub_saturate<u64>(m_file->file.size(), m_off);
	}

	fs::file_id get_id() override
	{
		fs::file_id id = m_file->file.get_id();

		be_t<u64> off = m_off;
		const auto ptr = reinterpret_cast<u8*>(&off);

		id.data.insert(id.data.end(), ptr, ptr + sizeof(off));
		id.type.insert(0, "lv2_file::file_view: "sv);
		return id;
	}
};

fs::file lv2_file::make_view(const shared_ptr<lv2_file>& _file, u64 offset)
{
	fs::file result;
	result.reset(std::make_unique<lv2_file::file_view>(_file, offset));
	return result;
}

std::pair<CellError, std::string> translate_to_str(vm::cptr<char> ptr, bool is_path = true)
{
	constexpr usz max_length = CELL_FS_MAX_FS_PATH_LENGTH + 1;

	std::string path;

	if (!vm::read_string(ptr.addr(), max_length, path, true))
	{
		// Null character lookup has ended whilst pointing at invalid memory
		return {CELL_EFAULT, std::move(path)};
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 (AI-assisted, 2026-12-31): vm::read_string reads on to the end of the page, so a longer path passed the check for exactly this length. The PS3
	// refuses it: a game that goes down into the same folder again and again ends there, and not at the end of its stack. The log gets both ends of the path.
	if (path.size() >= max_length)
	{
		return {CELL_ENAMETOOLONG, path.substr(0, 160) + " ... " + path.substr(path.size() - 60)};
	}
#else
	if (path.size() == max_length)
	{
		return {CELL_ENAMETOOLONG, {}};
	}
#endif

	if (is_path && !path.starts_with("/"sv))
	{
		return {CELL_ENOENT, std::move(path)};
	}

	return {{}, std::move(path)};
}

error_code sys_fs_test(ppu_thread&, u32 arg1, u32 arg2, vm::ptr<u32> arg3, u32 arg4, vm::ptr<char> buf, u32 buf_size)
{
	sys_fs.trace("sys_fs_test(arg1=0x%x, arg2=0x%x, arg3=*0x%x, arg4=0x%x, buf=*0x%x, buf_size=0x%x)", arg1, arg2, arg3, arg4, buf, buf_size);

	if (arg1 != 6 || arg2 != 0 || arg4 != sizeof(u32))
	{
		sys_fs.todo("sys_fs_test: unknown arguments (arg1=0x%x, arg2=0x%x, arg3=*0x%x, arg4=0x%x)", arg1, arg2, arg3, arg4);
	}

	if (!arg3)
	{
		return CELL_EFAULT;
	}

	const auto file = idm::get_unlocked<lv2_fs_object>(*arg3);

	if (!file)
	{
		return CELL_EBADF;
	}

	for (u32 i = 0; i < buf_size; i++)
	{
		if (!(buf[i] = file->name[i]))
		{
			return CELL_OK;
		}
	}

	buf[buf_size - 1] = 0;
	return CELL_OK;
}

lv2_file::open_raw_result_t lv2_file::open_raw(const std::string& local_path, s32 flags, bool has_write_access, lv2_file_type type, const lv2_fs_mount_info& mp, bool ends_with_dot)
{
	// TODO: other checks for path

	if (fs::is_dir(local_path))
	{
		return {CELL_EISDIR};
	}

	bs_t<fs::open_mode> open_mode{};

	switch (flags & CELL_FS_O_ACCMODE)
	{
	case CELL_FS_O_RDONLY: open_mode += fs::read; break;
	case CELL_FS_O_WRONLY: open_mode += fs::write; break;
	case CELL_FS_O_RDWR: open_mode += fs::read + fs::write; break;
	default: break;
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		if ((flags & CELL_FS_O_ACCMODE) != CELL_FS_O_RDONLY && fs::is_file(local_path))
		{
			return {CELL_EPERM};
		}
	}

	if (flags & CELL_FS_O_CREAT && (!mp.read_only && !(mp.mp->flags & lv2_mp_flag::read_only)))
	{
		open_mode += fs::create;

		if (flags & CELL_FS_O_EXCL)
		{
			open_mode += fs::excl;
		}
	}

	if (flags & CELL_FS_O_TRUNC && (!mp.read_only && !(mp.mp->flags & lv2_mp_flag::read_only)))
	{
		open_mode += fs::trunc;
	}

	if (flags & CELL_FS_O_MSELF)
	{
		open_mode = fs::read;

		// mself can be mself or mself | rdonly
		if (flags & ~(CELL_FS_O_MSELF | CELL_FS_O_RDONLY))
		{
			open_mode = {};
		}
	}

	if (flags & CELL_FS_O_UNK)
	{
		sys_fs.warning("lv2_file::open() called with CELL_FS_O_UNK flag enabled. FLAGS: %#o", flags);
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only || !has_write_access)
	{
		// Deactivate mutating flags on read-only FS
		open_mode = fs::read;
	}

	// Tests have shown that invalid combinations get resolved internally (without exceptions), but that would complicate code with minimal accuracy gains.
	// For example, no games are known to try and call TRUNCATE | APPEND | RW, or APPEND | READ, which currently would cause an exception.
	if (flags & ~(CELL_FS_O_UNK | CELL_FS_O_ACCMODE | CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_APPEND | CELL_FS_O_EXCL | CELL_FS_O_MSELF))
	{
		open_mode = {}; // error
	}

	if ((flags & CELL_FS_O_ACCMODE) == CELL_FS_O_ACCMODE)
	{
		open_mode = {}; // error
	}

	if (!open_mode)
	{
		fmt::throw_exception("lv2_file::open_raw(): Invalid or unimplemented flags: %#o", flags);
	}

	std::lock_guard lock(mp->mutex);

	fs::file file(local_path, open_mode);
#ifdef RPCS3_PLATFORM_PS5
	const int open_errno = file ? 0 : errno; // PS5SX3 TB15.3: EMFILE below
#endif

	if (!file && open_mode == fs::read && fs::g_tls_error == fs::error::noent && mp.mp != &g_mp_sys_dev_hdd1)
	{
		// Try to gather split file (TODO)
		std::vector<fs::file> fragments;

		for (u32 i = 66600; i <= 66699; i++)
		{
			if (fs::file fragment{fmt::format("%s.%u", local_path, i)})
			{
				fragments.emplace_back(std::move(fragment));
			}
			else
			{
				break;
			}
		}

		if (!fragments.empty())
		{
			file = fs::make_gather(std::move(fragments));
		}
	}

	if (!file)
	{
		if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only || !has_write_access)
		{
			// Failed to create file on read-only FS (file doesn't exist)
			if (flags & CELL_FS_O_CREAT)
			{
				return {(mp.read_only || mp.mp->flags & lv2_mp_flag::read_only) ? CELL_EPERM : CELL_EACCES};
			}
		}

		if (open_mode & fs::excl && fs::g_tls_error == fs::error::exist)
		{
			return {CELL_EEXIST};
		}

		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir: return {CELL_ENOTDIR};
		case fs::error::noent: return {CELL_ENOENT};
		case fs::error::isdir: return {CELL_EISDIR};
		default:
		{
			if (has_non_directory_components(local_path, ends_with_dot))
			{
				return {CELL_ENOTDIR};
			}

#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB15.3: out of descriptors (EMFILE, or ENFILE for the whole system): how many the title holds and its limit, once.
			if (const int e = open_errno; e == EMFILE || e == ENFILE)
			{
				static atomic_t<bool> s_said{false};

				if (!s_said.exchange(true))
				{
					const std::string census = ps5::fdlimit::census_text();
					const std::string pool = ps5::fdpool::global().stats_text(); // TB16.3
					ps5::log::error("FD", "out of file descriptors (errno %d) opening %s: %s; the game files' pool: %s", e, local_path.c_str(), census.c_str(), pool.c_str());
					sys_fs.error("PS5: out of file descriptors (errno %d): %s; the game files' pool: %s", e, census, pool);
				}

				errno = e; // for the message below
			}

			if (error == fs::error::nospace)
			{
				// PS5SX3: a new file on a full storage: as in sys_fs_truncate (1.0: Batman: Arkham Origins ended here) (AI-assisted)
				return {CELL_ENOSPC};
			}
#endif

			fmt::throw_exception("unknown error %s (local=%s)", error, local_path);
		}
		}
	}

	if (flags & CELL_FS_O_TRUNC && (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only || !has_write_access))
	{
		return {(mp.read_only || mp.mp->flags & lv2_mp_flag::read_only) ? CELL_EPERM : CELL_EACCES};
	}

#ifdef RPCS3_PLATFORM_PS5
	// The console's file system takes tens of milliseconds for a write of 32 KB (GTA IV's installer, m3d): the small writes a game
	// makes to a plain file are collected and written in pieces of a megabyte. A file that is read, sought, measured or closed, and any
	// path operation that could see it, writes out what waits first (fs::file::buffer_writes, Utilities/File.cpp). PS5SX3 TB8: a file of
	// the system cache in memory (ps5/filesystem/ps5_memory_cache.h) keeps fs::file_base's buffer_writes(), which does nothing.
	if (open_mode & fs::write && type == lv2_file_type::regular && !(flags & (CELL_FS_O_APPEND | CELL_FS_O_MSELF)))
	{
		file.buffer_writes(ps5_write_buffer_bytes());
	}

	// PS5SX3 TB16.3: a host file the game reads only keeps its descriptor while the title's pool lets it (ps5_fd_pool.h): one descriptor a
	// file the game holds open ran the title out of them near 256 (Spyro: Dawn of the Dragon's 229 music streams, open at once).
	if (open_mode == fs::read)
	{
		ps5::fdpool::make_pooled(file, local_path);
	}
#endif

	if (flags & CELL_FS_O_MSELF && !verify_mself(file))
	{
		return {CELL_ENOTMSELF};
	}

	if (type >= lv2_file_type::sdata)
	{
		// check for sdata
		switch (type)
		{
		case lv2_file_type::sdata:
		{
			// check if the file has the NPD header, or else assume its not encrypted
			u32 magic;
			file.read<u32>(magic);
			file.seek(0);
			if (magic == "NPD\0"_u32)
			{
				auto sdata_file = std::make_unique<EDATADecrypter>(std::move(file));
				if (!sdata_file->ReadHeader())
				{
					return {CELL_EFSSPECIFIC};
				}

				file.reset(std::move(sdata_file));
			}

			break;
		}
		// edata
		case lv2_file_type::edata:
		{
			// check if the file has the NPD header, or else assume its not encrypted
			u32 magic;
			file.read<u32>(magic);
			file.seek(0);
			if (magic == "NPD\0"_u32)
			{
				auto& edatkeys = g_fxo->get<loaded_npdrm_keys>();

				const u64 init_pos = edatkeys.dec_keys_pos;
				const auto& dec_keys = edatkeys.dec_keys;
				const u64 max_i = std::min<u64>(std::size(dec_keys), init_pos);

				if (edatkeys.one_time_key)
				{
					auto edata_file = std::make_unique<EDATADecrypter>(std::move(file), edatkeys.one_time_key);
					edatkeys.one_time_key = {};

					if (!edata_file->ReadHeader())
					{
						// Read failure
						return {CELL_EFSSPECIFIC};
					}

					file.reset(std::move(edata_file));
					break;
				}

				for (u64 i = 0;; i++)
				{
					if (i == max_i)
					{
						// Run out of keys to try: the one failure of this loop, and the only one worth a line in the log
						sys_fs.error("None of the %d licence key(s) the game registered decrypts '%s'", max_i, local_path);

						return {CELL_EFSSPECIFIC};
					}

					// Try all registered keys, quietly: the ones that do not fit are what the loop is looking for
					auto edata_file = std::make_unique<EDATADecrypter>(std::move(file), dec_keys[(init_pos - i - 1) % std::size(dec_keys)].load());
					if (!edata_file->ReadHeader(false))
					{
						// Prepare file for the next iteration
						file = std::move(edata_file->m_edata_file);
						continue;
					}

					file.reset(std::move(edata_file));
					break;

				}
			}

			break;
		}
		default: break;
		}
	}

	return {.error = {}, .file = std::move(file)};
}

lv2_file::open_result_t lv2_file::open(std::string_view vpath, s32 flags, s32 /*mode*/, const void* arg, u64 size)
{
	if (vpath.empty())
	{
		return {CELL_ENOENT};
	}

	std::string path;
	std::string local_path = vfs::get(vpath, nullptr, &path);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp == &g_mp_sys_dev_root)
	{
		return {CELL_EISDIR, path};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	lv2_file_type type = lv2_file_type::regular;

	if (size == 8)
	{
		// see lv2_file::open_raw
		switch (*static_cast<const be_t<u64, 1>*>(arg))
		{
		case 0x18000000010: type = lv2_file_type::sdata; break;
		case 0x2: type = lv2_file_type::edata; break;
		default:
			break;
		}
	}

	auto [error, file] = open_raw(local_path, flags, has_fs_write_rights(vpath), type, mp, ends_with_delim_dot_or_dotdot(vpath));

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 TB15: a file whose name on the console differs only in case (not when the game creates one: its name stays the game's).
	if (error == CELL_ENOENT && ps5::casefs::tried(vpath, flags & CELL_FS_O_CREAT))
	{
		if (std::string alt = ps5_case_fallback(vpath, local_path); !alt.empty())
		{
			auto [alt_error, alt_file] = open_raw(alt, flags, has_fs_write_rights(vpath), type, mp, ends_with_delim_dot_or_dotdot(vpath));

			if (!alt_error)
			{
				error = alt_error;
				file = std::move(alt_file);
				local_path = std::move(alt);
			}
		}
	}

	if (!error && file && type == lv2_file_type::regular && (flags & CELL_FS_O_ACCMODE) == CELL_FS_O_RDONLY && !(flags & CELL_FS_O_MSELF))
	{
		ps5_read_plain_sdata(vpath, local_path, file);
	}
#endif

	return {.error = error, .ppath = std::move(path), .real_path = std::move(local_path), .file = std::move(file), .type = type};
}

error_code sys_fs_open(ppu_thread& ppu, vm::cptr<char> path, s32 flags, vm::ptr<u32> fd, s32 mode, vm::cptr<void> arg, u64 size)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_open(path=%s, flags=%#o, fd=*0x%x, mode=%#o, arg=*0x%x, size=0x%llx)", path, flags, fd, mode, arg, size);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	// cellFsChmod: a file the game took the owner's read permission from (lv2_fs_marked_modes)
	if (lv2_fs_marked_modes::get().refuses_open(vpath, flags))
	{
		return {sys_fs.warning, CELL_EACCES, path};
	}

	auto [error, ppath, real, file, type] = lv2_file::open(vpath, flags, mode, arg.get_ptr(), size);

	if (error)
	{
		if (error == CELL_EEXIST)
		{
			return not_an_error(CELL_EEXIST);
		}

		return {g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath) == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, error, path};
	}

	if (const u32 id = idm::import<lv2_fs_object, lv2_file>([&ppath = ppath, &file = file, mode, flags, &real = real, &type = type]() -> shared_ptr<lv2_file>
	{
		shared_ptr<lv2_file> result;

		if (type >= lv2_file_type::sdata && !g_fxo->get<loaded_npdrm_keys>().npdrm_fds.try_inc(16))
		{
			return result;
		}

		result = stx::make_shared<lv2_file>(ppath, std::move(file), mode, flags, real, type);
		sys_fs.warning("sys_fs_open(): fd=%u, %s", idm::last_id(), *result);
		return result;
	}))
	{
		ppu.check_state();
		*fd = id;

#ifdef RPCS3_PLATFORM_PS5
		// PS5SX3 TB19.2: God of War: Ascension's trap debug log (flags/gowadebug): every file the game opens, with the time.
		if (ps5::gowa_debug::on()) [[unlikely]]
		{
			ps5::gowa_debug::on_fs_open(ppu, vpath, id, flags);
		}

		if (ps5_own_file(vpath, real))
		{
			ps5::ownfiles::g_watch.opened(vpath);
		}
#endif

		return CELL_OK;
	}

	// Out of file descriptors
	return {CELL_EMFILE, path};
}

#ifdef RPCS3_PLATFORM_PS5
// The PS5 profiler (rpcs3/ps5/platform/ps5_sampler.cpp): where the time of a read or a write goes. ps5_prof_clock() is 0
// while the profiler is off; the stages are 2 = waiting for the mount point's mutex, 3 = the host's read or write,
// 4 = waking up (ppu.check_state()).
extern u64 ps5_prof_clock();
extern void ps5_prof_stage(ppu_thread& ppu, u32 stage);
extern void ps5_prof_fs(u32 op, u64 requested, u64 done, u64 t0, u64 t1, u64 t2, u64 t3);
#endif

error_code sys_fs_read(ppu_thread& ppu, u32 fd, vm::ptr<void> buf, u64 nbytes, vm::ptr<u64> nread)
{
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t0 = ps5_prof_clock();
#endif
	lv2_obj::sleep(ppu);
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t1 = ps5_prof_clock();
	ps5_prof_stage(ppu, 2);
#endif

	sys_fs.trace("sys_fs_read(fd=%d, buf=*0x%x, nbytes=0x%llx, nread=*0x%x)", fd, buf, nbytes, nread);

	if (!nread)
	{
		return CELL_EFAULT;
	}

	if (!buf)
	{
		nread.try_write(0);
		return CELL_EFAULT;
	}

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file || (nbytes && file->flags & CELL_FS_O_WRONLY))
	{
		nread.try_write(0); // nread writing is allowed to fail, error code is unchanged
		return CELL_EBADF;
	}

	if (!nbytes)
	{
		// Whole function is skipped, only EBADF and EBUSY are checked
		if (file->lock == 1)
		{
			nread.try_write(0);
			return CELL_EBUSY;
		}

		ppu.check_state();
		*nread = 0;
		return CELL_OK;
	}

	if (nbytes >= 0x100000 && file->type != lv2_file_type::regular)
	{
		lv2_obj::sleep(ppu);
	}

	std::unique_lock lock(file->mp->mutex);
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t2 = ps5_prof_clock();
	ps5_prof_stage(ppu, 3);
#endif

	if (!file->file)
	{
		return CELL_EBADF;
	}

	if (file->lock == 2)
	{
		nread.try_write(0);
		return CELL_EIO;
	}

	const u64 read_start = (g_cfg.vfs.emulate_hdd_speed && (file->mp == &g_mp_sys_dev_hdd0 || file->mp == &g_mp_sys_dev_hdd1))
		? get_guest_system_time() : umax;
	const u64 read_offset = read_start != umax ? file->file.pos() : 0;
	const u64 read_bytes = file->op_read(buf, nbytes);
	const bool failure = !read_bytes && file->file.pos() < file->file.size();

	file->reads_total += read_bytes;
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t3 = ps5_prof_clock();
	ps5_prof_stage(ppu, 4);
#endif

	const u64 read_end = file->schedule_read(read_bytes, read_start, read_offset);
	lock.unlock();
	lv2_file::wait_read(ppu, read_end);
	ppu.check_state();
#ifdef RPCS3_PLATFORM_PS5
	ps5_prof_fs(0, nbytes, read_bytes, ps5_t0, ps5_t1, ps5_t2, ps5_t3);
#endif

	*nread = read_bytes;

	if (failure)
	{
		// EDATA corruption perhaps
		return CELL_EFSSPECIFIC;
	}

	return CELL_OK;
}

error_code sys_fs_write(ppu_thread& ppu, u32 fd, vm::cptr<void> buf, u64 nbytes, vm::ptr<u64> nwrite)
{
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t0 = ps5_prof_clock();
#endif
	lv2_obj::sleep(ppu);
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t1 = ps5_prof_clock();
	ps5_prof_stage(ppu, 2);
#endif

	sys_fs.trace("sys_fs_write(fd=%d, buf=*0x%x, nbytes=0x%llx, nwrite=*0x%x)", fd, buf, nbytes, nwrite);

	if (!nwrite)
	{
		return CELL_EFAULT;
	}

	if (!buf)
	{
		nwrite.try_write(0);
		return CELL_EFAULT;
	}

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file || (nbytes && !(file->flags & CELL_FS_O_ACCMODE)))
	{
		nwrite.try_write(0); // nwrite writing is allowed to fail, error code is unchanged
		return CELL_EBADF;
	}

	if (!nbytes)
	{
		// Whole function is skipped, only EBADF and EBUSY are checked
		if (file->lock == 1)
		{
			nwrite.try_write(0);
			return CELL_EBUSY;
		}

		ppu.check_state();
		*nwrite = 0;
		return CELL_OK;
	}

	if (file->type != lv2_file_type::regular)
	{
		sys_fs.error("%s type: Writing %u bytes to FD=%d (path=%s)", file->type, nbytes, fd, file->name.data());
	}

	if (file->mp.read_only || file->mp.mp->flags & lv2_mp_flag::read_only)
	{
		nwrite.try_write(0);
		return CELL_EROFS;
	}

	std::unique_lock lock(file->mp->mutex);
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t2 = ps5_prof_clock();
	ps5_prof_stage(ppu, 3);
#endif

	if (!file->file)
	{
		return CELL_EBADF;
	}

	if (file->lock)
	{
		if (file->lock == 2)
		{
			nwrite.try_write(0);
			return CELL_EIO;
		}

		nwrite.try_write(0);
		return CELL_EBUSY;
	}

	if (file->flags & CELL_FS_O_APPEND)
	{
		file->file.seek(0, fs::seek_end);
	}

	const u64 written = file->op_write(buf, nbytes);
	file->writes_total += written;
#ifdef RPCS3_PLATFORM_PS5
	const u64 ps5_t3 = ps5_prof_clock();
	ps5_prof_stage(ppu, 4);
#endif

	lock.unlock();
	ppu.check_state();
#ifdef RPCS3_PLATFORM_PS5
	ps5_prof_fs(1, nbytes, written, ps5_t0, ps5_t1, ps5_t2, ps5_t3);
#endif

	*nwrite = written;
	return CELL_OK;
}

error_code sys_fs_close(ppu_thread& ppu, u32 fd)
{
	lv2_obj::sleep(ppu);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return {CELL_EBADF, fd};
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3 TB19.2: God of War: Ascension's trap debug log (flags/gowadebug): when an opened file is closed again.
	if (ps5::gowa_debug::on()) [[unlikely]]
	{
		ps5::gowa_debug::on_fs_close(fd);
	}
#endif

	std::string FD_state_log;

	if (sys_fs.warning)
	{
		FD_state_log = fmt::format("sys_fs_close(fd=%u)", fd);
	}

	{
		std::lock_guard lock(file->mp->mutex);

		if (!file->file)
		{
			sys_fs.warning("%s", FD_state_log);
			return {CELL_EBADF, fd};
		}

		if (!(file->mp.read_only && file->mp->flags & lv2_mp_flag::cache) && file->flags & CELL_FS_O_ACCMODE)
		{
			// Special: Ensure temporary directory for gamedata writes will remain on disk before final gamedata commitment
			file->file.sync(); // For cellGameContentPermit atomicity
		}

		if (!FD_state_log.empty())
		{
			sys_fs.warning("%s: %s", FD_state_log, *file);
		}

		// Free memory associated with fd if any
		if (file->ct_id && file->ct_used)
		{
			auto& default_container = g_fxo->get<default_sys_fs_container>();
			std::lock_guard lock(default_container.mutex);

			if (auto ct = idm::get_unlocked<lv2_memory_container>(file->ct_id))
			{
				ct->free(file->ct_used);
				if (default_container.id == file->ct_id)
				{
					default_container.used -= file->ct_used;
				}
			}
		}

		// Ensure Host file handle won't be kept open after this syscall
		file->file.close();
	}

	ensure(idm::withdraw<lv2_fs_object, lv2_file>(fd, [&](lv2_file& _file) -> CellError
	{
		if (_file.type >= lv2_file_type::sdata)
		{
			g_fxo->get<loaded_npdrm_keys>().npdrm_fds--;
		}

		return {};
	}));

	if (file->lock == 1)
	{
		return {CELL_EBUSY, fd};
	}

	return CELL_OK;
}

error_code sys_fs_opendir(ppu_thread& ppu, vm::cptr<char> path, vm::ptr<u32> fd)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_opendir(path=%s, fd=*0x%x)", path, fd);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	std::string processed_path;
	std::vector<std::string> ext;
	std::string local_path = vfs::get(vpath, &ext, &processed_path);

	processed_path += "/";

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (local_path.empty() && ext.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	// TODO: other checks for path

	if (fs::is_file(local_path))
	{
		return {CELL_ENOTDIR, path};
	}

	std::unique_lock lock(mp->mutex);

#ifdef RPCS3_PLATFORM_PS5
	fs::dir dir(local_path);

	// PS5SX3 TB15: a folder whose name on the console differs only in case.
	if (!dir && fs::g_tls_error == fs::error::noent && ext.empty())
	{
		if (std::string alt = ps5_case_fallback(vpath, local_path); !alt.empty() && dir.open(alt))
		{
			local_path = std::move(alt);
		}
		else
		{
			fs::g_tls_error = fs::error::noent;
		}
	}
#else
	const fs::dir dir(local_path);
#endif

	if (!dir)
	{
		switch (const auto error = fs::g_tls_error)
		{
		case fs::error::noent:
		{
			// A Win32 search matching nothing fails like a missing path, which is how an empty volume root looks:
			// only a stat tells the two apart, and it reports a directory through a broken reparse point as well
			fs::stat_t info{};

			if (ext.empty() && !(fs::get_stat(local_path, info) && info.is_directory && !info.is_symlink))
			{
				return {mp == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, CELL_ENOENT, path};
			}

			break;
		}
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path };
		}
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	// A split file arrives as the parts ".66600" to ".66699", which lv2_file::open_raw gathers back into one
	// This matches all but the first, the part whose name a game asks for
	const auto is_split_file_tail = [](std::string_view name)
	{
		if (name.size() <= 6 || !name.substr(name.size() - 6).starts_with(".666"sv))
		{
			return false;
		}

		const std::string_view index = name.substr(name.size() - 2);

		return index != "00"sv && index[0] >= '0' && index[0] <= '9' && index[1] >= '0' && index[1] <= '9';
	};

	// Build directory as a vector of entries
	std::vector<fs::dir_entry> data;

	if (dir)
	{
		// Add real directories
		while (dir.read(data.emplace_back()))
		{
			// Preprocess entries
			data.back().name = vfs::unescape(data.back().name);

			if (!data.back().is_directory && data.back().name == "."sv)
			{
				// Files hidden from emulation
				data.resize(data.size() - 1);
				continue;
			}

			if (mp.mp != &g_mp_sys_dev_hdd1 && !data.back().is_directory)
			{
				std::string& name = data.back().name;

				// Drop the suffix off the first part, again if what is left ends in one too
				// A name made of nothing but a suffix keeps it, since there is no name underneath
				while (name.size() > 6 && name.ends_with(".66600"))
				{
					name.resize(name.size() - 6);
				}

				if (is_split_file_tail(name))
				{
					// Only the first part stands for the file
					data.resize(data.size() - 1);
					continue;
				}
			}
		}

		data.resize(data.size() - 1);
	}

	// Add mount points (TODO)
	for (auto&& ex : ext)
	{
		data.emplace_back().name = std::move(ex);
		data.back().is_directory = true;
	}

	// Pull . and .. to the front, where the PS3 has them, and supply them to a Win32 volume root, which lists neither
	usz at = 0;

	for (std::string_view name : {"."sv, ".."sv})
	{
		const auto found = std::find_if(data.begin() + at, data.end(), FN(x.name == name));

		if (found == data.end())
		{
			fs::dir_entry& entry = *data.emplace(data.begin() + at);
			entry.name = name;
			entry.is_directory = true;
		}
		else
		{
			std::rotate(data.begin() + at, found, found + 1);
		}

		at++;
	}

	// Sort files, keeping . and ..
	std::stable_sort(data.begin() + 2, data.end(), FN(x.name < y.name));

	// Remove duplicates
	data.erase(std::unique(data.begin(), data.end(), FN(x.name == y.name)), data.end());

	if (const u32 id = idm::make<lv2_fs_object, lv2_dir>(processed_path, std::move(data)))
	{
		lock.unlock();
		ppu.check_state();

		*fd = id;
		return CELL_OK;
	}

	// Out of file descriptors
	return CELL_EMFILE;
}

error_code sys_fs_readdir(ppu_thread& ppu, u32 fd, vm::ptr<CellFsDirent> dir, vm::ptr<u64> nread)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_readdir(fd=%d, dir=*0x%x, nread=*0x%x)", fd, dir, nread);

	if (!dir || !nread)
	{
		return CELL_EFAULT;
	}

	const auto directory = idm::get_unlocked<lv2_fs_object, lv2_dir>(fd);

	if (!directory)
	{
		return CELL_EBADF;
	}

	ppu.check_state();

	auto* info = directory->dir_read();

	u64 nread_to_write = 0;

	if (info)
	{
		nread_to_write = sizeof(CellFsDirent);
	}
	else
	{
		// It does actually write polling the last entry. Seems consistent across HDD0 and HDD1 (TODO: check more partitions)
		// Every lv2_dir carries . and .., so there is always an entry to poll
		ensure(!directory->entries.empty());

		info = &directory->entries.back();
	}

	CellFsDirent dir_write{};

	dir_write.d_type = info->is_directory ? CELL_FS_TYPE_DIRECTORY : CELL_FS_TYPE_REGULAR;
	dir_write.d_namlen = u8(std::min<usz>(info->name.size(), CELL_FS_MAX_FS_FILE_NAME_LENGTH));
	strcpy_trunc(dir_write.d_name, info->name);

	// TODO: Check more partitions (HDD1 is known to differ in actual filesystem implementation)
	if (directory->mp != &g_mp_sys_dev_hdd1 && nread_to_write == 0)
	{
		// First 3 bytes are being set to 0 here
		dir_write.d_type = 0;
		dir_write.d_namlen = 0;
		dir_write.d_name[0] = '\0';
	}

	*dir = dir_write;

	// Write after dir
	*nread = nread_to_write;
	return CELL_OK;
}

error_code sys_fs_closedir(ppu_thread& ppu, u32 fd)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_closedir(fd=%d)", fd);

	if (!idm::remove<lv2_fs_object, lv2_dir>(fd))
	{
		return CELL_EBADF;
	}

	return CELL_OK;
}

error_code sys_fs_stat(ppu_thread& ppu, vm::cptr<char> path, vm::ptr<CellFsStat> sb)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_stat(path=%s, sb=*0x%x)", path, sb);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp == &g_mp_sys_dev_root)
	{
		sb->mode = CELL_FS_S_IFDIR | 0711;
		sb->uid = -1;
		sb->gid = -1;
		sb->atime = -1;
		sb->mtime = -1;
		sb->ctime = -1;
		sb->size = 258;
		sb->blksize = 512;
		return CELL_OK;
	}

	if (local_path.empty())
	{
		// This syscall can be used by games and VSH to test the presence of dev_usb000 ~ dev_usb127
		// Thus there is no need to fuss about CELL_ENOTMOUNTED in this case
		return {sys_fs.warning, CELL_ENOTMOUNTED, path};
	}

	std::unique_lock lock(mp->mutex);

	fs::stat_t info{};

#ifdef RPCS3_PLATFORM_PS5
	std::string stat_path = local_path; // the host file stat'd (another case of its name when the game's is not there)
#endif

	if (!fs::get_stat(local_path, info))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path};
		}
		case fs::error::noent:
		{
			// Try to analyse split file (TODO)
			u64 total_size = 0;

			// Use attributes from the first fragment (consistently with sys_fs_open+fstat
			fs::stat_t info_split{};
			if (mp.mp != &g_mp_sys_dev_hdd1 && fs::get_stat(local_path + ".66600", info_split) && !info_split.is_directory)
			{
				// Success
				total_size += info_split.size;
			}

			for (u32 i = 66601; total_size && i <= 66699; i++)
			{
				info = {};

				if (fs::get_stat(fmt::format("%s.%u", local_path, i), info) && !info.is_directory)
				{
					total_size += info.size;
				}
				else
				{
					break;
				}
			}

			if (total_size)
			{
				// Success
				info_split.size = total_size;
				info = info_split;
				break;
			}

#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB15: a file whose name on the console differs only in case.
			if (std::string alt = ps5_case_fallback(vpath, local_path); !alt.empty() && fs::get_stat(alt, info))
			{
				stat_path = std::move(alt);
				break;
			}
#endif

			return {mp == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, CELL_ENOENT, path};
		}
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			fmt::throw_exception("unknown error %s (local=%s)", error, local_path);
		}
		}
	}

	if (ends_with_delim_dot_or_dotdot(vpath) && !info.is_directory)
	{
		// If ending with "/.", it must be a directory
		return { CELL_ENOTDIR, path };
	}

	lock.unlock();

#ifdef RPCS3_PLATFORM_PS5
	// TB17.1: the size a plain open of an SDATA file reads, as sys_fs_fstat gives it (ps5_plain_sdata_size).
	if (const u64 plain_size = ps5_plain_sdata_size(vpath, stat_path, info))
	{
		info.size = plain_size;
	}
#endif

	ppu.check_state();

	s32 mode = info.is_directory ? CELL_FS_S_IFDIR | 0777 : CELL_FS_S_IFREG | 0666;

	if (const auto marked = info.is_directory ? std::optional<s32>{} : lv2_fs_marked_modes::get().find(local_path))
	{
		// The mode the game set (cellFsChmod)
		mode = CELL_FS_S_IFREG | *marked;
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		// Remove write permissions
		mode &= ~0222;
	}

	sb->mode = mode;
	sb->uid = mp->flags & lv2_mp_flag::no_uid_gid ? -1 : 0;
	sb->gid = mp->flags & lv2_mp_flag::no_uid_gid ? -1 : 0;
	sb->atime = info.atime;
	sb->mtime = info.mtime;
	sb->ctime = info.ctime;
	sb->size = info.is_directory ? mp->block_size : info.size;
	sb->blksize = mp->block_size;

	return CELL_OK;
}

error_code sys_fs_fstat(ppu_thread& ppu, u32 fd, vm::ptr<CellFsStat> sb)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_fstat(fd=%d, sb=*0x%x)", fd, sb);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return CELL_EBADF;
	}

	std::unique_lock lock(file->mp->mutex);

	if (!file->file)
	{
		return CELL_EBADF;
	}

	if (file->lock == 2)
	{
		return CELL_EIO;
	}

	const fs::stat_t info = file->file.get_stat();
	lock.unlock();
	ppu.check_state();

	s32 mode = info.is_directory ? CELL_FS_S_IFDIR | 0777 : CELL_FS_S_IFREG | 0666;

	if (const auto marked = info.is_directory ? std::optional<s32>{} : lv2_fs_marked_modes::get().find(file->real_path))
	{
		// The mode the game set (cellFsChmod)
		mode = CELL_FS_S_IFREG | *marked;
	}

	if ((file->mp.read_only || file->mp.mp->flags & lv2_mp_flag::read_only))
	{
		// Remove write permissions
		mode &= ~0222;
	}

	sb->mode = mode;
	sb->uid = file->mp->flags & lv2_mp_flag::no_uid_gid ? -1 : 0;
	sb->gid = file->mp->flags & lv2_mp_flag::no_uid_gid ? -1 : 0;
	sb->atime = info.atime;
	sb->mtime = info.mtime;
	sb->ctime = info.ctime; // ctime may be incorrect
	sb->size = info.size;
	sb->blksize = file->mp->block_size;
	return CELL_OK;
}

error_code sys_fs_link(ppu_thread&, vm::cptr<char> from, vm::cptr<char> to)
{
	sys_fs.todo("sys_fs_link(from=%s, to=%s)", from, to);

	return CELL_OK;
}

error_code sys_fs_mkdir(ppu_thread& ppu, vm::cptr<char> path, s32 mode)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_mkdir(path=%s, mode=%#o)", path, mode);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp == &g_mp_sys_dev_root)
	{
		return {CELL_EEXIST, path};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		return {CELL_EROFS, path};
	}

	std::lock_guard lock(mp->mutex);

	if (!fs::exists(local_path) && !has_fs_write_rights(path.get_ptr()))
	{
		return {CELL_EACCES, path};
	}

	if (!fs::create_dir(local_path))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path};
		}
		case fs::error::noent:
		{
			return {mp == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, CELL_ENOENT, path};
		}
		case fs::error::exist:
		{
			return {sys_fs.warning, CELL_EEXIST, path};
		}
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

#ifdef RPCS3_PLATFORM_PS5
			if (error == fs::error::nospace)
			{
				return {CELL_ENOSPC, path}; // PS5SX3: as in sys_fs_truncate
			}
#endif

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	sys_fs.notice("sys_fs_mkdir(): directory %s created", path);
	return CELL_OK;
}

error_code sys_fs_rename(ppu_thread& ppu, vm::cptr<char> from, vm::cptr<char> to)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_rename(from=%s, to=%s)", from, to);

	const auto [from_error, vfrom] = translate_to_str(from);

	if (from_error)
	{
		return {from_error, vfrom};
	}

	const auto [to_error, vto] = translate_to_str(to);

	if (to_error)
	{
		return {to_error, vto};
	}

	const std::string local_from = vfs::get(vfrom);
	const std::string local_to = vfs::get(vto);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vfrom);
	const auto& mp_to = g_fxo->get<lv2_fs_mount_info_map>().lookup(vto);

	if (mp == &g_mp_sys_dev_root || mp_to == &g_mp_sys_dev_root)
	{
		return CELL_EPERM;
	}

	if (local_from.empty() || local_to.empty())
	{
		return CELL_ENOTMOUNTED;
	}

	if (mp != mp_to)
	{
		return CELL_EXDEV;
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		return CELL_EROFS;
	}

	// Done in vfs::host::rename
	//std::lock_guard lock(mp->mutex);

	if (!vfs::host::rename(local_from, local_to, mp.mp, false))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir: return {CELL_ENOTDIR, from};
		case fs::error::noent: return {CELL_ENOENT, from};
		case fs::error::exist: return {CELL_EEXIST, to};
		default:
		{
			if (has_non_directory_components(local_from, ends_with_delim_dot_or_dotdot(vfrom)))
			{
				return {CELL_ENOTDIR, from};
			}

#ifdef RPCS3_PLATFORM_PS5
			if (error == fs::error::nospace)
			{
				return {CELL_ENOSPC, to}; // PS5SX3: as in sys_fs_truncate
			}
#endif

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	lv2_fs_marked_modes::get().rename(local_from, local_to);

	sys_fs.notice("sys_fs_rename(): %s renamed to %s", from, to);
	return CELL_OK;
}

error_code sys_fs_rmdir(ppu_thread& ppu, vm::cptr<char> path)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_rmdir(path=%s)", path);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp == &g_mp_sys_dev_root)
	{
		return {CELL_EPERM, vpath};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, vpath};
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		return {CELL_EROFS, vpath};
	}

	std::lock_guard lock(mp->mutex);

	if (fs::is_dir(local_path) && !has_fs_write_rights(vpath))
	{
		return {CELL_EACCES, vpath};
	}

	if (!fs::remove_dir(local_path))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir: return {CELL_ENOTDIR, path};
		case fs::error::noent: return {CELL_ENOENT, path};
		case fs::error::notempty: return {CELL_ENOTEMPTY, path};
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, vpath };
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	sys_fs.notice("sys_fs_rmdir(): directory %s removed", vpath);
	return CELL_OK;
}

error_code sys_fs_unlink(ppu_thread& ppu, vm::cptr<char> path)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_unlink(path=%s)", path);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	std::string mount_path = fs::get_parent_dir(vpath); // Use its parent directory as fallback
	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath, true, &mount_path);

	if (mp == &g_mp_sys_dev_root)
	{
		return {CELL_EISDIR, path};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	if (fs::is_dir(local_path))
	{
		return {CELL_EISDIR, path};
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		return {CELL_EROFS, path};
	}

	std::lock_guard lock(mp->mutex);

	if (!vfs::host::unlink(local_path, vfs::get(mount_path)))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path };
		}
		case fs::error::noent:
		{
			return {mp == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, CELL_ENOENT, path};
		}
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	lv2_fs_marked_modes::get().unlink(local_path);

	sys_fs.notice("sys_fs_unlink(): file %s deleted", path);
	return CELL_OK;
}

error_code sys_fs_access(ppu_thread&, vm::cptr<char> path, s32 mode)
{
	sys_fs.todo("sys_fs_access(path=%s, mode=%#o)", path, mode);

	return CELL_OK;
}

error_code sys_fs_fcntl(ppu_thread& ppu, u32 fd, u32 op, vm::ptr<void> _arg, u32 _size)
{
	lv2_obj::sleep(ppu);

	sys_fs.trace("sys_fs_fcntl(fd=%d, op=0x%x, arg=*0x%x, size=0x%x)", fd, op, _arg, _size);

	switch (op)
	{
	case 0x80000004: // Unknown
	{
		if (_size > 4)
		{
			return CELL_EINVAL;
		}

		const auto arg = vm::static_ptr_cast<u32>(_arg);
		*arg = 0;
		break;
	}

	case 0x80000006: // cellFsAllocateFileAreaByFdWithInitialData
	{
		break;
	}

	case 0x80000007: // cellFsAllocateFileAreaByFdWithoutZeroFill
	{
		break;
	}

	case 0x80000008: // cellFsChangeFileSizeByFdWithoutAllocation
	{
		break;
	}

	case 0x8000000a: // cellFsReadWithOffset
	case 0x8000000b: // cellFsWriteWithOffset
	{
		const auto arg = vm::static_ptr_cast<lv2_file_op_rw>(_arg);

		if (_size < arg.size())
		{
			return CELL_EINVAL;
		}

		const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

		if (!file)
		{
			return CELL_EBADF;
		}

		if (op == 0x8000000a && file->flags & CELL_FS_O_WRONLY)
		{
			return CELL_EBADF;
		}

		if (op == 0x8000000b && !(file->flags & CELL_FS_O_ACCMODE))
		{
			return CELL_EBADF;
		}

		if (op == 0x8000000b && file->flags & CELL_FS_O_APPEND)
		{
			return CELL_EBADF;
		}

		if (op == 0x8000000b && (file->mp.read_only || file->mp.mp->flags & lv2_mp_flag::read_only))
		{
			return CELL_EROFS;
		}

		if (op == 0x8000000b && file->type != lv2_file_type::regular && arg->size)
		{
			sys_fs.error("%s type: Writing %u bytes to FD=%d (path=%s)", file->type, arg->size, file->name.data());
		}

		if (op == 0x8000000a && file->type != lv2_file_type::regular && arg->size >= 0x100000)
		{
			lv2_obj::sleep(ppu);
		}

		std::unique_lock wlock(file->mp->mutex, std::defer_lock);
		std::shared_lock rlock(file->mp->mutex, std::defer_lock);

		if (op == 0x8000000b)
		{
			// Writer lock
			wlock.lock();
		}
		else
		{
			// Reader lock (not needing exclusivity in this special case because the state should not change)
			rlock.lock();
		}

		if (!file->file)
		{
			return CELL_EBADF;
		}

		if (file->lock == 2)
		{
			return CELL_EIO;
		}

		if (op == 0x8000000b && file->lock)
		{
			return CELL_EBUSY;
		}

		u64 old_pos = umax;
		const u64 op_pos = arg->offset;

		if (op == 0x8000000b)
		{
			old_pos = file->file.pos();
			file->file.seek(op_pos);
		}

		const u64 op_start = (op == 0x8000000a && g_cfg.vfs.emulate_hdd_speed && (file->mp == &g_mp_sys_dev_hdd0 || file->mp == &g_mp_sys_dev_hdd1))
			? get_guest_system_time() : umax;
		const u64 done_size = op == 0x8000000a
			? file->op_read(arg->buf, arg->size, op_pos)
			: file->op_write(arg->buf, arg->size);

		arg->out_size = done_size;

		if (op == 0x8000000b)
		{
			ensure(old_pos == file->file.seek(old_pos));
		}
		else
		{
			const u64 read_end = file->schedule_read(done_size, op_start, op_pos);
			rlock.unlock();
			lv2_file::wait_read(ppu, read_end);
		}

		(op == 0x8000000a ? &file->reads_total : &file->writes_total)->fetch_add(done_size);

		// TODO: EDATA corruption detection

		arg->out_code = CELL_OK;
		return CELL_OK;
	}

	case 0x80000009: // cellFsSdataOpenByFd
	{
		const auto arg = vm::static_ptr_cast<lv2_file_op_09>(_arg);

		if (_size < arg.size())
		{
			return CELL_EINVAL;
		}

		const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

		if (!file)
		{
			return {CELL_EBADF, "fd=%u", fd};
		}

		sys_fs.warning("sys_fs_fcntl(0x80000009): fd=%d, arg->offset=0x%x, size=0x%x (file: %s)", fd, arg->offset, _size, *file);

		std::lock_guard lock(file->mp->mutex);

		if (!file->file)
		{
			return {CELL_EBADF, "fd=%u", fd};
		}

		fs::file source = lv2_file::make_view(file, arg->offset);

#ifdef RPCS3_PLATFORM_PS5
		// m78: a plain descriptor of a game's own SDATA file reads it decrypted already (ps5_read_plain_sdata): decrypt the file itself.
		if (u32 magic = 0; arg->offset == 0 && (source.read_at(0, &magic, 4) != 4 || magic != "NPD\0"_u32))
		{
			if (fs::file raw{file->real_path}; raw && raw.read_at(0, &magic, 4) == 4 && magic == "NPD\0"_u32)
			{
				source = std::move(raw);
			}
		}
#endif

		auto sdata_file = std::make_unique<EDATADecrypter>(std::move(source));

		if (!sdata_file->ReadHeader())
		{
			return {CELL_EFSSPECIFIC, "fd=%u", fd};
		}

		fs::file stream;
		stream.reset(std::move(sdata_file));
		if (const u32 id = idm::import<lv2_fs_object, lv2_file>([&file = *file, &stream = stream]() -> shared_ptr<lv2_file>
		{
			if (!g_fxo->get<loaded_npdrm_keys>().npdrm_fds.try_inc(16))
			{
				return null_ptr;
			}

			return stx::make_shared<lv2_file>(file, std::move(stream), file.mode, CELL_FS_O_RDONLY, file.real_path, lv2_file_type::sdata);
		}))
		{
			arg->out_code = CELL_OK;
			arg->out_fd = id;
			return CELL_OK;
		}

		// Out of file descriptors
		return CELL_EMFILE;
	}

	case 0xc0000002: // cellFsGetFreeSize (TODO)
	{
		const auto arg = vm::static_ptr_cast<lv2_file_c0000002>(_arg);

		const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup("/dev_hdd0");

		arg->out_block_size = mp->block_size;
		arg->out_block_count = (40ull * 1024 * 1024 * 1024 - 1) / mp->block_size; // Read explanation in cellHddGameCheck
		return CELL_OK;
	}

	case 0xc0000003: // cellFsUtilitySetFakeSize
	{
		break;
	}

	case 0xc0000004: // cellFsUtilityGetFakeSize
	{
		break;
	}

	case 0xc0000006: // Unknown
	{
		const auto arg = vm::static_ptr_cast<lv2_file_c0000006>(_arg);

		if (arg->size != 0x20u)
		{
			sys_fs.error("sys_fs_fcntl(0xc0000006): invalid size (0x%x)", arg->size);
			break;
		}

		if (arg->_x4 != 0x10u || arg->_x8 != 0x18u)
		{
			sys_fs.error("sys_fs_fcntl(0xc0000006): invalid args (0x%x, 0x%x)", arg->_x4, arg->_x8);
			break;
		}

		// Load mountpoint (doesn't support multiple // at the start)
		std::string_view vpath{arg->name.get_ptr(), arg->name_size};

		sys_fs.notice("sys_fs_fcntl(0xc0000006): %s", vpath);

		// Check only mountpoint
		vpath = vpath.substr(0, vpath.find_first_of('\0'));
		vpath = vpath.substr(0, vpath.find_first_of("/", 1));

		// Some mountpoints seem to be handled specially
		if (false)
		{
			// TODO: /dev_hdd1, /dev_usb000, /dev_flash
			//arg->out_code = CELL_OK;
			//arg->out_id = 0x1b5;
		}

		arg->out_code = CELL_ENOTSUP;
		arg->out_id = 0;
		return CELL_OK;
	}

	case 0xc0000007: // cellFsArcadeHddSerialNumber
	{
		const auto arg = vm::static_ptr_cast<lv2_file_c0000007>(_arg);

		arg->out_code = CELL_OK;

		if (const auto size = arg->model_size; size > 0)
			strcpy_trunc(std::span(arg->model.get_ptr(), size),
				fmt::format("%-*s", size - 1, g_cfg.sys.hdd_model.to_string())); // Example: "TOSHIBA MK3265GSX H                     "

		if (const auto size = arg->serial_size; size > 0)
			strcpy_trunc(std::span(arg->serial.get_ptr(), size),
				fmt::format("%*s", size - 1, g_cfg.sys.hdd_serial.to_string())); // Example: "           0A1B2C3D4"
		else
			return CELL_EFAULT; // CELL_EFAULT is returned only when arg->serial_size == 0

		return CELL_OK;
	}

	case 0xc0000008: // cellFsSetDefaultContainer, cellFsSetIoBuffer, cellFsSetIoBufferFromDefaultContainer
	{
		// Allocates memory from a container/default container to a specific fd or default IO processing
		const auto arg          = vm::static_ptr_cast<lv2_file_c0000008>(_arg);
		auto& default_container = g_fxo->get<default_sys_fs_container>();

		std::lock_guard def_container_lock(default_container.mutex);

		if (fd == 0xFFFFFFFF)
		{
			// No check on container is done when setting default container
			default_container.id   = arg->size ? ::narrow<u32>(arg->container_id) : 0u;
			default_container.cap  = arg->size;
			default_container.used = 0;

			arg->out_code = CELL_OK;
			return CELL_OK;
		}

		auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);
		if (!file)
		{
			return CELL_EBADF;
		}

		if (auto ct = idm::get_unlocked<lv2_memory_container>(file->ct_id))
		{
			ct->free(file->ct_used);
			if (default_container.id == file->ct_id)
			{
				default_container.used -= file->ct_used;
			}
		}

		file->ct_id   = 0;
		file->ct_used = 0;

		// Aligns on lower bound
		u32 actual_size = arg->size - (arg->size % ((arg->page_type & CELL_FS_IO_BUFFER_PAGE_SIZE_64KB) ? 0x10000 : 0x100000));

		if (!actual_size)
		{
			arg->out_code = CELL_OK;
			return CELL_OK;
		}

		u32 new_container_id = arg->container_id == 0xFFFFFFFF ? default_container.id : ::narrow<u32>(arg->container_id);
		if (default_container.id == new_container_id && (default_container.used + actual_size) > default_container.cap)
		{
			return CELL_ENOMEM;
		}

		const auto ct = idm::get<lv2_memory_container>(new_container_id, [&](lv2_memory_container& ct) -> CellError
			{
				if (!ct.take(actual_size))
				{
					return CELL_ENOMEM;
				}

				return {};
			});

		if (!ct)
		{
			return CELL_ESRCH;
		}

		if (ct.ret)
		{
			return ct.ret;
		}

		if (default_container.id == new_container_id)
		{
			default_container.used += actual_size;
		}

		file->ct_id   = new_container_id;
		file->ct_used = actual_size;

		arg->out_code = CELL_OK;
		return CELL_OK;
	}

	case 0xc0000015: // USB Vid/Pid query
	case 0xc000001c: // USB Vid/Pid/Serial query
	{
		const auto arg = vm::static_ptr_cast<lv2_file_c0000015>(_arg);
		const bool with_serial = op == 0xc000001c;

		if (arg->size != (with_serial ? sizeof(lv2_file_c000001c) : sizeof(lv2_file_c0000015)))
		{
			sys_fs.error("sys_fs_fcntl(0x%08x): invalid size (0x%x)", op, arg->size);
			break;
		}

		if (arg->_x4 != 0x10u || arg->_x8 != 0x18u)
		{
			sys_fs.error("sys_fs_fcntl(0x%08x): invalid args (0x%x, 0x%x)", op, arg->_x4, arg->_x8);
			break;
		}

		std::string_view vpath{arg->path.get_ptr(), arg->path_size};

		if (vpath.size() == 0)
			return CELL_ENOMEM;

		// Trim trailing '\0'
		if (const auto trim_pos = vpath.find('\0'); trim_pos != umax)
			vpath.remove_suffix(vpath.size() - trim_pos);

		arg->out_code = CELL_ENOTMOUNTED; // arg->out_code is set to CELL_ENOTMOUNTED on real hardware when the device doesn't exist or when the device isn't USB

		if (!vfs::get(vpath).empty())
		{
			if (const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath, true); mp == &g_mp_sys_dev_usb)
			{
				const cfg::device_info device = g_cfg_vfs.get_device(g_cfg_vfs.dev_usb, fmt::format("%s%s", mp->root, mp.device.substr(mp->device.size())));
				const auto usb_ids = device.get_usb_ids();
				std::tie(arg->vendorID, arg->productID) = usb_ids;

				if (with_serial)
				{
					const auto arg_c000001c = vm::static_ptr_cast<lv2_file_c000001c>(_arg);
					const std::u16string serial = utf8_to_utf16(device.serial); // Serial needs to be encoded to utf-16 BE
					std::copy_n(serial.begin(), std::min(serial.size(), sizeof(arg_c000001c->serial) / sizeof(u16)), arg_c000001c->serial);
				}

				arg->out_code = CELL_OK;
				sys_fs.trace("sys_fs_fcntl(0x%08x): found device \"%s\" (vid=0x%04x, pid=0x%04x, serial=\"%s\")", op, mp.device, usb_ids.first, usb_ids.second, device.serial);
			}
		}

		return CELL_OK;
	}

	case 0xc0000016: // ps2disc_8160A811
	{
		break;
	}

	case 0xc000001a: // cellFsSetDiscReadRetrySetting, 5731DF45
	{
		[[maybe_unused]] const auto arg = vm::static_ptr_cast<lv2_file_c000001a>(_arg);
		return CELL_OK;
	}

	case 0xc0000021: // 9FDBBA89
	{
		break;
	}

	case 0xe0000000: // Unknown (cellFsGetBlockSize)
	{
		break;
	}

	case 0xe0000001: // Unknown (cellFsStat)
	{
		break;
	}

	case 0xe0000003: // Unknown
	{
		break;
	}

	case 0xe0000004: // Unknown
	{
		break;
	}

	case 0xe0000005: // Unknown (cellFsMkdir)
	{
		break;
	}

	case 0xe0000006: // Unknown
	{
		break;
	}

	case 0xe0000007: // Unknown
	{
		break;
	}

	case 0xe0000008: // Unknown (cellFsAclRead)
	{
		break;
	}

	case 0xe0000009: // Unknown (cellFsAccess)
	{
		break;
	}

	case 0xe000000a: // Unknown (E3D28395)
	{
		break;
	}

	case 0xe000000b: // Unknown (cellFsRename, FF29F478)
	{
		break;
	}

	case 0xe000000c: // Unknown (cellFsTruncate)
	{
		break;
	}

	case 0xe000000d: // Unknown (cellFsUtime)
	{
		break;
	}

	case 0xe000000e: // Unknown (cellFsAclWrite)
	{
		break;
	}

	case 0xe000000f: // Unknown (cellFsChmod)
	{
		break;
	}

	case 0xe0000010: // Unknown (cellFsChown)
	{
		break;
	}

	case 0xe0000011: // Unknown
	{
		break;
	}

	case 0xe0000012: // cellFsGetDirectoryEntries
	{
		const auto arg = vm::static_ptr_cast<lv2_file_op_dir::dir_info>(_arg);

		if (_size < arg.size())
		{
			return CELL_EINVAL;
		}

		const auto directory = idm::get_unlocked<lv2_fs_object, lv2_dir>(fd);

		if (!directory)
		{
			return CELL_EBADF;
		}

		u32 read_count = 0;

		// NOTE: This function is actually capable of reading only one entry at a time
		if (const u32 max = arg->max)
		{
			const auto arg_ptr = +arg->ptr;

			if (auto* info = directory->dir_read())
			{
				auto& entry = arg_ptr[read_count++];

				s32 mode = info->is_directory ? CELL_FS_S_IFDIR | 0777 : CELL_FS_S_IFREG | 0666;

				if (directory->mp.read_only || directory->mp.mp->flags & lv2_mp_flag::read_only)
				{
					// Remove write permissions
					mode &= ~0222;
				}

				entry.attribute.mode = mode;
				entry.attribute.uid = directory->mp->flags & lv2_mp_flag::no_uid_gid ? -1 : 0;
				entry.attribute.gid = directory->mp->flags & lv2_mp_flag::no_uid_gid ? -1 : 0;
				entry.attribute.atime = info->atime;
				entry.attribute.mtime = info->mtime;
				entry.attribute.ctime = info->ctime;
				entry.attribute.size = info->size;
				entry.attribute.blksize = directory->mp->block_size;

				entry.entry_name.d_type = info->is_directory ? CELL_FS_TYPE_DIRECTORY : CELL_FS_TYPE_REGULAR;
				entry.entry_name.d_namlen = u8(std::min<usz>(info->name.size(), CELL_FS_MAX_FS_FILE_NAME_LENGTH));
				strcpy_trunc(entry.entry_name.d_name, info->name);
			}

			// Apparently all this function does to additional buffer elements is to zeroize them
			std::memset(arg_ptr.get_ptr() + read_count, 0, (max - read_count) * arg->ptr.size());
		}

		arg->_size = read_count;
		arg->_code = CELL_OK;
		return CELL_OK;
	}

	case 0xe0000015: // Unknown
	{
		break;
	}

	case 0xe0000016: // cellFsAllocateFileAreaWithInitialData
	{
		break;
	}

	case 0xe0000017: // cellFsAllocateFileAreaWithoutZeroFill
	{
		const auto arg = vm::static_ptr_cast<lv2_file_e0000017>(_arg);

		if (_size < arg->size || arg->_x4 != 0x10u || arg->_x8 != 0x20u)
		{
			return CELL_EINVAL;
		}

		arg->out_code = sys_fs_truncate(ppu, arg->file_path, arg->file_size);
		return CELL_OK;
	}

	case 0xe0000018: // cellFsChangeFileSizeWithoutAllocation
	{
		break;
	}

	case 0xe0000019: // Unknown
	{
		break;
	}

	case 0xe000001b: // Unknown
	{
		break;
	}

	case 0xe000001d: // Unknown
	{
		break;
	}

	case 0xe000001e: // Unknown
	{
		break;
	}

	case 0xe000001f: // Unknown
	{
		break;
	}

	case 0xe0000020: // Unknown
	{
		break;
	}

	case 0xe0000025: // cellFsSdataOpenWithVersion
	{
		const auto arg = vm::static_ptr_cast<lv2_file_e0000025>(_arg);

		if (arg->size != 0x30u)
		{
			sys_fs.error("sys_fs_fcntl(0xe0000025): invalid size (0x%x)", arg->size);
			break;
		}

		if (arg->_x4 != 0x10u || arg->_x8 != 0x28u)
		{
			sys_fs.error("sys_fs_fcntl(0xe0000025): invalid args (0x%x, 0x%x)", arg->_x4, arg->_x8);
			break;
		}

		std::string_view vpath{ arg->name.get_ptr(), arg->name_size };
		vpath = vpath.substr(0, vpath.find_first_of('\0'));

		sys_fs.notice("sys_fs_fcntl(0xe0000025): %s", vpath);

		be_t<u64> sdata_identifier = 0x18000000010;

		// cellFsChmod: see sys_fs_open
		if (lv2_fs_marked_modes::get().refuses_open(vpath, 0))
		{
			return CELL_EACCES;
		}

		lv2_file::open_result_t result = lv2_file::open(vpath, 0, 0, &sdata_identifier, 8);

		if (result.error)
		{
			return result.error;
		}

		if (const u32 id = idm::import<lv2_fs_object, lv2_file>([&]() -> shared_ptr<lv2_file>
		{
			if (!g_fxo->get<loaded_npdrm_keys>().npdrm_fds.try_inc(16))
			{
				return null_ptr;
			}

			return stx::make_shared<lv2_file>(result.ppath, std::move(result.file), 0,  0, std::move(result.real_path), lv2_file_type::sdata);
		}))
		{
			arg->out_code = CELL_OK;
			arg->fd = id;
			return CELL_OK;
		}

		// Out of file descriptors
		return CELL_EMFILE;
	}
	}

	sys_fs.error("sys_fs_fcntl(): Unknown operation 0x%08x (fd=%d, arg=*0x%x, size=0x%x)", op, fd, _arg, _size);
	return CELL_OK;
}

error_code sys_fs_lseek(ppu_thread& ppu, u32 fd, s64 offset, s32 whence, vm::ptr<u64> pos)
{
	lv2_obj::sleep(ppu);

	sys_fs.trace("sys_fs_lseek(fd=%d, offset=0x%llx, whence=0x%x, pos=*0x%x)", fd, offset, whence, pos);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return CELL_EBADF;
	}

	std::unique_lock lock(file->mp->mutex);

	if (!file->file)
	{
		return CELL_EBADF;
	}

	if (whence + 0u >= 3)
	{
		return {CELL_EINVAL, whence};
	}

	const u64 result = file->file.seek(offset, static_cast<fs::seek_mode>(whence));

	if (result == umax)
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::inval: return {CELL_EINVAL, "fd=%u, offset=0x%x, whence=%d", fd, offset, whence};
		default: fmt::throw_exception("unknown error %s", error);
		}
	}

	lock.unlock();
	ppu.check_state();

	*pos = result;
	return CELL_OK;
}

error_code sys_fs_fdatasync(ppu_thread& ppu, u32 fd)
{
	sys_fs.trace("sys_fs_fdadasync(fd=%d)", fd);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file || !(file->flags & CELL_FS_O_ACCMODE))
	{
		return CELL_EBADF;
	}

	lv2_obj::sleep(ppu);

	std::lock_guard lock(file->mp->mutex);

	if (!file->file)
	{
		return CELL_EBADF;
	}

	file->file.sync();
	return CELL_OK;
}

error_code sys_fs_fsync(ppu_thread& ppu, u32 fd)
{
	sys_fs.trace("sys_fs_fsync(fd=%d)", fd);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file || !(file->flags & CELL_FS_O_ACCMODE))
	{
		return CELL_EBADF;
	}

	lv2_obj::sleep(ppu);

	std::lock_guard lock(file->mp->mutex);

	if (!file->file)
	{
		return CELL_EBADF;
	}

	file->file.sync();
	return CELL_OK;
}

error_code sys_fs_fget_block_size(ppu_thread& ppu, u32 fd, vm::ptr<u64> sector_size, vm::ptr<u64> block_size, vm::ptr<u64> arg4, vm::ptr<s32> out_flags)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_fget_block_size(fd=%d, sector_size=*0x%x, block_size=*0x%x, arg4=*0x%x, out_flags=*0x%x)", fd, sector_size, block_size, arg4, out_flags);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return CELL_EBADF;
	}

	static_cast<void>(ppu.test_stopped());

	// TODO
	*sector_size = file->mp->sector_size;
	*block_size = file->mp->block_size;
	*arg4 = file->mp->sector_size;
	*out_flags = file->flags;

	return CELL_OK;
}

error_code sys_fs_get_block_size(ppu_thread& ppu, vm::cptr<char> path, vm::ptr<u64> sector_size, vm::ptr<u64> block_size, vm::ptr<u64> arg4)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_get_block_size(path=%s, sector_size=*0x%x, block_size=*0x%x, arg4=*0x%x)", path, sector_size, block_size, arg4);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	if (vpath.find_first_not_of('/') == umax)
	{
		return {CELL_EISDIR, path};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	// It appears that /dev_hdd0 mount point is special in this function
	if (mp != &g_mp_sys_dev_hdd0 && (mp->flags & lv2_mp_flag::strict_get_block_size ? !fs::is_file(local_path) : !fs::exists(local_path)))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::exist: return {CELL_EISDIR, path};
		case fs::error::noent: return {CELL_ENOENT, path};
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	static_cast<void>(ppu.test_stopped());

	// TODO
	*sector_size = mp->sector_size;
	*block_size = mp->block_size;
	*arg4 = mp->sector_size;

	return CELL_OK;
}

error_code sys_fs_truncate(ppu_thread& ppu, vm::cptr<char> path, u64 size)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_truncate(path=%s, size=0x%llx)", path, size);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp == &g_mp_sys_dev_root)
	{
		return {CELL_EISDIR, path};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		return {CELL_EROFS, path};
	}

	std::lock_guard lock(mp->mutex);

	if (!fs::truncate_file(local_path, size))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path};
		}
		case fs::error::noent:
		{
			return {mp == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, CELL_ENOENT, path};
		}
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			if (error == fs::error::nospace)
			{
				// RPCS3-PS5 (PS5SX3 TB16): a full device is an error the game gets, as from a PS3, not the emulator's end (Rock Band 3 died
				// here on the system cache in memory's 2 GiB; ps5_memory_cache.h).
				return {CELL_ENOSPC, path};
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	return CELL_OK;
}

error_code sys_fs_ftruncate(ppu_thread& ppu, u32 fd, u64 size)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_ftruncate(fd=%d, size=0x%llx)", fd, size);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file || !(file->flags & CELL_FS_O_ACCMODE))
	{
		return CELL_EBADF;
	}

	if (file->mp.read_only || file->mp.mp->flags & lv2_mp_flag::read_only)
	{
		return CELL_EROFS;
	}

	std::lock_guard lock(file->mp->mutex);

	if (!file->file)
	{
		return CELL_EBADF;
	}

	if (file->lock == 2)
	{
		return CELL_EIO;
	}

	if (file->lock)
	{
		return CELL_EBUSY;
	}

	if (!file->file.trunc(size))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::nospace:
		{
			// RPCS3-PS5 (PS5SX3 TB16): as in sys_fs_truncate.
			return CELL_ENOSPC;
		}
		case fs::error::ok:
		default:
		{
			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	return CELL_OK;
}

error_code sys_fs_symbolic_link(ppu_thread&, vm::cptr<char> target, vm::cptr<char> linkpath)
{
	sys_fs.todo("sys_fs_symbolic_link(target=%s, linkpath=%s)", target, linkpath);

	return CELL_OK;
}

error_code sys_fs_chmod(ppu_thread& ppu, vm::cptr<char> path, s32 mode)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_chmod(path=%s, mode=%#o)", path, mode);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	const auto mp = lv2_fs_object::get_mp(vpath);

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	if (mp->flags & lv2_mp_flag::read_only)
	{
		return {CELL_EROFS, path};
	}

	std::unique_lock lock(mp->mutex);

	fs::stat_t info{};
	bool split = false;

	if (!fs::get_stat(local_path, info))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path};
		}
		case fs::error::noent:
		{
			// Try to locate split files

			if (fs::get_stat(local_path + ".66600", info) && !info.is_directory)
			{
				split = true;
				break;
			}

			return {CELL_ENOENT, path};
		}
		default:
		{
			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	lock.unlock();

	// The mode is kept for a regular file on /dev_hdd0 whose owner may not read it (lv2_fs_marked_modes): the others' stays the one made
	// up (the mount points without uid/gid, the console's FAT devices among them, have no permission bits to take)
	if (!info.is_directory && !split && !(mp->flags & lv2_mp_flag::no_uid_gid))
	{
		lv2_fs_marked_modes::get().chmod(local_path, mode);
	}

	return CELL_OK;
}

error_code sys_fs_chown(ppu_thread&, vm::cptr<char> path, s32 uid, s32 gid)
{
	sys_fs.todo("sys_fs_chown(path=%s, uid=%d, gid=%d)", path, uid, gid);

	return CELL_OK;
}

error_code sys_fs_disk_free(ppu_thread& ppu, vm::cptr<char> path, vm::ptr<u64> total_free, vm::ptr<u64> avail_free)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_disk_free(path=%s total_free=*0x%x avail_free=*0x%x)", path, total_free, avail_free);

	if (!path)
		return CELL_EFAULT;

	if (!path[0])
		return CELL_EINVAL;

	const std::string_view vpath = path.get_ptr();

	if (vpath == "/"sv)
	{
		return CELL_ENOTSUP;
	}

	// It seems max length is 31, and multiple / at the start aren't supported
	if (vpath.size() > CELL_FS_MAX_MP_LENGTH)
	{
		return {CELL_ENAMETOOLONG, path};
	}

	if (vpath.find_first_not_of('/') != 1)
	{
		return {CELL_EINVAL, path};
	}

	// Get only device path
	const std::string local_path = vfs::get(vpath.substr(0, vpath.find_first_of('/', 1)));

	if (local_path.empty())
	{
		return {CELL_EINVAL, path};
	}

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp->flags & lv2_mp_flag::strict_get_block_size)
	{
		// TODO:
		return {CELL_ENOTSUP, path};
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		// TODO: check /dev_bdvd
		ppu.check_state();
		*total_free = 0;
		*avail_free = 0;
		return CELL_OK;
	}

	u64 available = 0;

	// avail_free is the only value used by cellFsGetFreeSize
	if (mp == &g_mp_sys_dev_hdd1)
	{
		available = (1u << 31) - mp->sector_size; // 2GB (TODO: Should be the total size)
	}
	else //if (mp == &g_mp_sys_dev_hdd0)
	{
		available = (40ull * 1024 * 1024 * 1024 - mp->sector_size); // Read explanation in cellHddGameCheck
	}

	// HACK: Hopefully nothing uses this value or once at max because its hacked here:
	// The total size can change based on the size of the directory
	const u64 total = available + fs::get_dir_size(local_path, mp->sector_size);

	ppu.check_state();
	*total_free = total;
	*avail_free = available;

	return CELL_OK;
}

error_code sys_fs_utime(ppu_thread& ppu, vm::cptr<char> path, vm::cptr<CellFsUtimbuf> timep)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_utime(path=%s, timep=*0x%x)", path, timep);
	sys_fs.warning("** actime=%u, modtime=%u", timep->actime, timep->modtime);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const std::string local_path = vfs::get(vpath);

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);

	if (mp == &g_mp_sys_dev_root)
	{
		return {CELL_EISDIR, path};
	}

	if (local_path.empty())
	{
		return {CELL_ENOTMOUNTED, path};
	}

	if (mp.read_only || mp.mp->flags & lv2_mp_flag::read_only)
	{
		return {CELL_EROFS, path};
	}

	std::lock_guard lock(mp->mutex);

	if (!fs::utime(local_path, timep->actime, timep->modtime))
	{
		switch (auto error = fs::g_tls_error)
		{
		case fs::error::notdir:
		{
			return { CELL_ENOTDIR, path};
		}
		case fs::error::noent:
		{
			return {mp == &g_mp_sys_dev_hdd1 ? sys_fs.warning : sys_fs.error, CELL_ENOENT, path};
		}
		default:
		{
#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB16.3: game data on a drive the PS5SX3 Helper writes (extended storage, a USB drive) holds files the title may not
			// set the times of: Mortal Kombat Komplete Edition (BLES01508, TB16.2, dev_hdd0 on /mnt/ext0) stopped on EPERM from
			// utime(PS3TOC.TXT__time). A file's times matter to no game here: the call is taken as done.
			if (errno == EPERM || errno == EACCES || error == fs::error::acces)
			{
				sys_fs.warning("sys_fs_utime(): %s: the times could not be set (%s): taken as set", path, error);
				return CELL_OK;
			}
#endif

			if (has_non_directory_components(local_path, ends_with_delim_dot_or_dotdot(vpath)))
			{
				return { CELL_ENOTDIR, path };
			}

			fmt::throw_exception("unknown error %s", error);
		}
		}
	}

	return CELL_OK;
}

error_code sys_fs_acl_read(ppu_thread&, vm::cptr<char> path, vm::ptr<void> ptr)
{
	sys_fs.todo("sys_fs_acl_read(path=%s, ptr=*0x%x)", path, ptr);

	return CELL_OK;
}

error_code sys_fs_acl_write(ppu_thread&, vm::cptr<char> path, vm::ptr<void> ptr)
{
	sys_fs.todo("sys_fs_acl_write(path=%s, ptr=*0x%x)", path, ptr);

	return CELL_OK;
}

error_code sys_fs_lsn_get_cda_size(ppu_thread&, u32 fd, vm::ptr<u64> ptr)
{
	sys_fs.warning("sys_fs_lsn_get_cda_size(fd=%d, ptr=*0x%x)", fd, ptr);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return CELL_EBADF;
	}

	// TODO
	*ptr = 0;
	return CELL_OK;
}

error_code sys_fs_lsn_get_cda(ppu_thread&, u32 fd, vm::ptr<void> arg2, u64 arg3, vm::ptr<u64> arg4)
{
	sys_fs.todo("sys_fs_lsn_get_cda(fd=%d, arg2=*0x%x, arg3=0x%x, arg4=*0x%x)", fd, arg2, arg3, arg4);

	return CELL_OK;
}

error_code sys_fs_lsn_lock(ppu_thread&, u32 fd)
{
	sys_fs.trace("sys_fs_lsn_lock(fd=%d)", fd);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return CELL_EBADF;
	}

	// TODO: seems to do nothing on /dev_hdd0 or /host_root
	if (file->mp == &g_mp_sys_dev_hdd0 || file->mp->flags & lv2_mp_flag::strict_get_block_size)
	{
		return CELL_OK;
	}

	std::lock_guard lock(file->mp->mutex);
	file->lock.compare_and_swap(0, 1);
	return CELL_OK;
}

error_code sys_fs_lsn_unlock(ppu_thread&, u32 fd)
{
	sys_fs.trace("sys_fs_lsn_unlock(fd=%d)", fd);

	const auto file = idm::get_unlocked<lv2_fs_object, lv2_file>(fd);

	if (!file)
	{
		return CELL_EBADF;
	}

	// See sys_fs_lsn_lock
	if (file->mp == &g_mp_sys_dev_hdd0 || file->mp->flags & lv2_mp_flag::strict_get_block_size)
	{
		return CELL_OK;
	}

	// Unlock unconditionally
	std::lock_guard lock(file->mp->mutex);
	file->lock.compare_and_swap(1, 0);
	return CELL_OK;
}

error_code sys_fs_lsn_read(ppu_thread&, u32 fd, vm::cptr<void> ptr, u64 size)
{
	sys_fs.todo("sys_fs_lsn_read(fd=%d, ptr=*0x%x, size=0x%x)", fd, ptr, size);

	return CELL_OK;
}

error_code sys_fs_lsn_write(ppu_thread&, u32 fd, vm::cptr<void> ptr, u64 size)
{
	sys_fs.todo("sys_fs_lsn_write(fd=%d, ptr=*0x%x, size=0x%x)", fd, ptr, size);

	return CELL_OK;
}

error_code sys_fs_mapped_allocate(ppu_thread&, u32 fd, u64 size, vm::pptr<void> out_ptr)
{
	sys_fs.todo("sys_fs_mapped_allocate(fd=%d, arg2=0x%x, out_ptr=**0x%x)", fd, size, out_ptr);

	return CELL_OK;
}

error_code sys_fs_mapped_free(ppu_thread&, u32 fd, vm::ptr<void> ptr)
{
	sys_fs.todo("sys_fs_mapped_free(fd=%d, ptr=0x%#x)", fd, ptr);

	return CELL_OK;
}

error_code sys_fs_truncate2(ppu_thread&, u32 fd, u64 size)
{
	sys_fs.todo("sys_fs_truncate2(fd=%d, size=0x%x)", fd, size);

	return CELL_OK;
}

error_code sys_fs_get_mount_info_size(ppu_thread&, vm::ptr<u64> len)
{
	sys_fs.warning("sys_fs_get_mount_info_size(len=*0x%x)", len);

	if (!len)
	{
		return CELL_EFAULT;
	}

	*len = g_fxo->get<lv2_fs_mount_info_map>().get_all();

	return CELL_OK;
}

error_code sys_fs_get_mount_info(ppu_thread&, vm::ptr<CellFsMountInfo> info, u64 len, vm::ptr<u64> out_len)
{
	sys_fs.warning("sys_fs_get_mount_info(info=*0x%x, len=0x%x, out_len=*0x%x)", info, len, out_len);

	if (!info || !out_len)
	{
		return CELL_EFAULT;
	}

	*out_len = g_fxo->get<lv2_fs_mount_info_map>().get_all(info.get_ptr(), len);

	return CELL_OK;
}

error_code sys_fs_newfs(ppu_thread& ppu, vm::cptr<char> dev_name, vm::cptr<char> file_system, s32 unk1, vm::cptr<char> str1)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_newfs(dev_name=%s, file_system=%s, unk1=0x%x, str1=%s)", dev_name, file_system, unk1, str1);

	const auto [dev_error, device_name] = translate_to_str(dev_name, false);

	if (dev_error)
	{
		return {dev_error, device_name};
	}

	std::string vfs_path;
	const auto mp = lv2_fs_object::get_mp(device_name, &vfs_path);
	std::unique_lock lock(mp->mutex, std::defer_lock);

	if (!g_ps3_process_info.has_root_perm() && mp != &g_mp_sys_dev_usb)
		return {CELL_EPERM, device_name};

	if (mp == &g_mp_sys_no_device)
		return {CELL_ENXIO, device_name};

	if (g_fxo->get<lv2_fs_mount_info_map>().is_device_mounted(device_name) || !lock.try_lock())
		return {CELL_EBUSY, device_name};

	if (vfs_path.empty())
		return {CELL_ENOTSUP, device_name};

	if (mp->flags & lv2_mp_flag::read_only)
		return {CELL_EROFS, device_name};

	if (mp == &g_mp_sys_dev_hdd1)
	{
		const std::string_view appname = g_ps3_process_info.get_cellos_appname();
		vfs_path = fmt::format("%s/caches/%s", vfs_path, appname.substr(0, appname.find_last_of('.')));
	}

	if (!fs::remove_all(vfs_path, false))
	{
		sys_fs.error("sys_fs_newfs(): Failed to clear \"%s\" at \"%s\"", device_name, vfs_path);
		return {CELL_EIO, vfs_path};
	}

	sys_fs.success("sys_fs_newfs(): Successfully cleared \"%s\" at \"%s\"", device_name, vfs_path);
	return CELL_OK;
}

error_code sys_fs_mount(ppu_thread& ppu, vm::cptr<char> dev_name, vm::cptr<char> file_system, vm::cptr<char> path, s32 unk1, s32 prot, s32 unk2, vm::cptr<char> str1, u32 str_len)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_mount(dev_name=%s, file_system=%s, path=%s, unk1=0x%x, prot=%d, unk3=0x%x, str1=%s, str_len=%d)", dev_name, file_system, path, unk1, prot, unk2, str1, str_len);

	const auto [dev_error, device_name] = translate_to_str(dev_name, false);

	if (dev_error)
	{
		return {dev_error, device_name};
	}

	const auto [fs_error, filesystem] = translate_to_str(file_system, false);

	if (fs_error)
	{
		return {fs_error, filesystem};
	}

	const auto [path_error, path_sv] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, path_sv};
	}

	const auto [root_name, trail] = lv2_fs_object::get_path_root_and_trail(path_sv);

	std::string vfs_path;
	const auto mp = lv2_fs_object::get_mp(device_name, &vfs_path);
	std::unique_lock lock(mp->mutex, std::defer_lock);

	if (!g_ps3_process_info.has_root_perm() && mp != &g_mp_sys_dev_usb)
		return {CELL_EPERM, device_name};

	if (mp == &g_mp_sys_no_device)
		return {CELL_ENXIO, device_name};

	if (g_fxo->get<lv2_fs_mount_info_map>().is_device_mounted(device_name) || !lock.try_lock())
		return {CELL_EBUSY, device_name};

	if (vfs_path.empty())
		return {CELL_ENOTSUP, device_name};

	if (root_name.empty() || !vfs::get(path_sv).empty())
		return {CELL_EEXIST, path_sv};

	if (mp == &g_mp_sys_dev_hdd1)
	{
		const std::string_view appname = g_ps3_process_info.get_cellos_appname();
		vfs_path = fmt::format("%s/caches/%s", vfs_path, appname.substr(0, appname.find_last_of('.')));
	}

	if (!vfs_path.ends_with('/'))
		vfs_path += '/';

	if (!fs::is_dir(vfs_path) && !fs::create_dir(vfs_path))
	{
		sys_fs.error("Failed to create directory \"%s\"", vfs_path);
		return {CELL_EIO, vfs_path};
	}

	const bool is_simplefs = filesystem == "CELL_FS_SIMPLEFS"sv;

	if (is_simplefs)
	{
		vfs_path += "simplefs.tmp";
		if (fs::file simplefs_file; simplefs_file.open(vfs_path, fs::create + fs::read + fs::write + fs::trunc + fs::lock))
		{
			const u64 file_size = mp->sector_size; // One sector's size is enough for VSH's simplefs check
			simplefs_file.trunc(file_size);
			sys_fs.notice("Created a simplefs file at \"%s\"", vfs_path);
		}
		else
		{
			sys_fs.error("Failed to create simplefs file \"%s\"", vfs_path);
			return {CELL_EIO, vfs_path};
		}
	}

	if (!vfs::mount("/" + std::string{root_name}, vfs_path, !is_simplefs))
	{
		if (is_simplefs)
		{
			if (fs::remove_file(vfs_path))
			{
				sys_fs.notice("Removed simplefs file \"%s\"", vfs_path);
			}
			else
			{
				sys_fs.error("Failed to remove simplefs file \"%s\"", vfs_path);
			}
		}

		return CELL_EIO;
	}

	g_fxo->get<lv2_fs_mount_info_map>().add("/" + std::string{root_name}, mp, device_name, filesystem, prot);

	return CELL_OK;
}

error_code sys_fs_unmount(ppu_thread& ppu, vm::cptr<char> path, s32 unk1, s32 force)
{
	lv2_obj::sleep(ppu);

	sys_fs.warning("sys_fs_unmount(path=%s, unk1=0x%x, force=%d)", path, unk1, force);

	const auto [path_error, vpath] = translate_to_str(path);

	if (path_error)
	{
		return {path_error, vpath};
	}

	const auto& mp = g_fxo->get<lv2_fs_mount_info_map>().lookup(vpath);
	std::unique_lock lock(mp->mutex, std::defer_lock);

	if (!g_ps3_process_info.has_root_perm() && mp != &g_mp_sys_dev_usb)
		return {CELL_EPERM, vpath};

	if (mp == &g_mp_sys_no_device)
		return {CELL_EINVAL, vpath};

	if (mp == &g_mp_sys_dev_root || (!lock.try_lock() && !force))
		return {CELL_EBUSY, vpath};

	if (!lv2_fs_mount_info_map::vfs_unmount(vpath))
		return {CELL_EIO, vpath};

	return CELL_OK;
}
