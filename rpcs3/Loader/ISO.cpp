#include "stdafx.h"

#include "ISO.h"
#include "ISO_keys.h"
#include "ISO_hostread.h"
#include "Emu/VFS.h"
#include "Emu/system_utils.hpp"
#include "Emu/System.h"
#include "Crypto/utils.h"

#ifdef RPCS3_PLATFORM_PS5
#include "ps5/filesystem/ps5_drive_wait.h"
#endif

#include <chrono>
#include <codecvt>
#include <algorithm>
#include <cmath>
#include <stack>
#include <span>
#include <cstdlib>
#include <map>
#include <mutex>
#include <atomic>
#include <cstring>
#include <optional>

LOG_CHANNEL(sys_log, "SYS");
LOG_CHANNEL(iso_log, "ISO");

namespace
{
#ifndef _WIN32
	// PS5SX3 TB19.6: an image's bytes from its host file, a refused read a short one (ISO_hostread.h says why), each failure logged with
	// its offset, size and errno (the first 16 of a run, then one in 256). While a game runs, a drive that went away is waited for.
	u64 iso_host_read(iso_hostread::image& image, const std::string& path, u64 offset, void* buffer, u64 size)
	{
		static std::atomic<u32> s_failures = 0;
		bool told = false;
#ifdef RPCS3_PLATFORM_PS5
		std::optional<ps5::drivewait::notice> wait;
#endif

		const auto keep_waiting = [&]
		{
			if (Emu.IsStopped())
			{
				return false; // (the shelf looks into images too, and a game that is stopped does not wait for its drive)
			}

#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 (AI-assisted, 2026-12-31): not in the pad's thread, which loads the game's icon for the menu: no button would do anything any more.
			if (!ps5::drivewait::g_hooks.may_wait())
			{
				return false;
			}

			if (!wait)
			{
				wait.emplace();
			}

			wait->tick(path);
#endif

			if (!std::exchange(told, true))
			{
				iso_log.warning("read: '%s' does not read any more: its drive may have gone away (rest mode?); waiting for it", path);
			}

			return true;
		};

		return image.read(offset, buffer, size, keep_waiting, [&](const iso_hostread::failure& f)
		{
			const u32 n = ++s_failures;

#ifdef RPCS3_PLATFORM_PS5
			if (f.retried && !f.retry_err)
			{
				ps5::drivewait::notice::back();
			}
#endif

			if (n <= 16 || n % 256 == 0 || told)
			{
				iso_log.error("read: '%s': the host read failed at offset 0x%llx (%llu bytes asked, %llu read before it): errno %d (%s); "
					"read again on a new descriptor: %s after %.1f s (failure %u of this run)", path, f.offset, f.size, f.done, f.err, std::strerror(f.err),
					!f.retried ? fmt::format("it does not open (errno %d)", f.retry_err) :
					f.retry_err ? fmt::format("failed too (errno %d)", f.retry_err) : std::string("it worked"), f.waited, n);
			}
		});
	}
#endif

	// An ISO image's host file: its descriptor, or the file itself when it has none (a disc played from the drive, served by the discplay device)
	struct iso_host
	{
		fs::file file;
#ifndef _WIN32
		std::optional<iso_hostread::image> image;
#endif

		iso_host(fs::file&& opened, [[maybe_unused]] const std::string& path)
			: file(std::move(opened))
		{
#ifndef _WIN32
			if (const int fd = file.get_handle(); fd >= 0)
			{
				file.release_handle(); // the descriptor is the image's now
#ifdef RPCS3_PLATFORM_PS5
				image.emplace(fd, path, ps5::drivewait::c_away);
#else
				image.emplace(fd, path);
#endif
			}
#endif
		}
	};

	// One host handle per ISO image, shared by every iso_file read from it. Each file a game opened from an ISO used to open the image
	// again: a game that keeps ~230 files open (Splinter Cell Trilogy HD, BLUS30761) ran the process out of descriptors on the PS5
	// (errno 24 at the 229th file, then "Null object" in iso_file::read_at). iso_file reads only with read_at (pread), which needs
	// no file position, so one descriptor serves them all.
	class iso_shared_handle final : public fs::file_base
	{
		std::shared_ptr<iso_host> m_host;
		std::string m_path;
		u64 m_pos = 0; // only for seek's answer: the reads give their offsets
		u64 m_size = 0; // PS5SX3: the image's size when it was opened (see size())

	public:
		explicit iso_shared_handle(std::shared_ptr<iso_host> host, std::string path, u64 size)
			: m_host(std::move(host))
			, m_path(std::move(path))
			, m_size(size)
		{
		}

		bool trunc(u64) override
		{
			fs::g_tls_error = fs::error::readonly;
			return false;
		}

		u64 read(void* buffer, u64 size) override
		{
			const u64 r = read_at(m_pos, buffer, size);
			m_pos += r;
			return r;
		}

		u64 read_at(u64 offset, void* buffer, u64 size) override
		{
#ifndef _WIN32
			// PS5SX3 TB19.6: a read the host refuses is a short read here (iso_file::read_at logs it and gives the game 0 bytes, which
			// sys_fs_read turns into an error), not unix_file::read_at's fatal "Verification failed" (ensure(r > 0)). TB19.4: three games
			// played from an .iso on a USB stick (Mortal Kombat Komplete x2, GoW Ascension) ended so minutes into play, pread errno 22,
			// with nothing saying which offset: the offset, size and errno are logged, and the read goes on on a descriptor opened again (in
			// case the stick's descriptor went bad, not the data), once its drive is back if that went away (iso_hostread::image). An image that
			// is not a host file (a disc played from the drive, served by the discplay device) has no descriptor: it reads through its own file
			// as before.
			if (m_host->image)
			{
				return iso_host_read(*m_host->image, m_path, offset, buffer, size);
			}
#endif
			return m_host->file.read_at(offset, buffer, size);
		}

		u64 write(const void*, u64) override
		{
			fs::g_tls_error = fs::error::readonly;
			return 0;
		}

		u64 seek(s64 offset, fs::seek_mode whence) override
		{
			const s64 new_pos =
				whence == fs::seek_set ? offset :
				whence == fs::seek_cur ? offset + static_cast<s64>(m_pos) :
				whence == fs::seek_end ? offset + static_cast<s64>(size()) : -1;

			if (new_pos < 0)
			{
				fs::g_tls_error = fs::error::inval;
				return umax;
			}

			m_pos = new_pos;
			return m_pos;
		}

		u64 size() override
		{
			// PS5SX3: the size taken when the image was opened (a read-only image does not change), not the host's fstat() now. A USB
			// drive the console dropped (rest mode, a loose cable) answers reads with EIO, which read_at turns into short reads, but
			// fstat() with EBADF, and unix_file::size() makes that fatal ("Verification failed" in fs::unix_file::size, errno 9): the
			// short read's own check (log_image_cut_short) asked for the size and ended the game there (C-FS-OPEN-EBADF, 18 reports
			// TB19.8-TB24, every one a game image on /mnt/usb*). The game now gets the read error, as for any other failed read.
			return m_size;
		}
	};

	fs::file open_iso_image(const std::string& path, bs_t<fs::open_mode> mode)
	{
		if (mode & fs::write)
		{
			return fs::file(path, mode);
		}

		// PS5SX3: with the image's size, taken once while the host file answers (iso_shared_handle::size)
		struct shared_image
		{
			std::weak_ptr<iso_host> host;
			u64 size = 0;
		};

		static std::mutex s_mutex;
		static std::map<std::string, shared_image> s_open;

		std::lock_guard lock(s_mutex);

		shared_image& entry = s_open[path];
		std::shared_ptr<iso_host> host = entry.host.lock();

		if (!host)
		{
			fs::file f(path, mode);

			if (!f)
			{
				return {};
			}

			entry.size = f.size();
			host = std::make_shared<iso_host>(std::move(f), path);
			entry.host = host;
		}

		return fs::file(std::make_unique<iso_shared_handle>(std::move(host), path, entry.size));
	}
}

struct iso_sector
{
	u64 lba_address = 0;
	u64 offset = 0;
	u64 size = 0;
	u64 address_aligned = 0;
	u64 offset_aligned = 0;
	u64 size_aligned = 0;
};

// How much of a raw device is read per request: one ISO_SECTOR_SIZE at a time costs a command, and often a seek, per sector
constexpr u64 ISO_RAW_READ_SIZE = ISO_SECTOR_SIZE * 512; // 1 MB

static void* get_aligned_buf()
{
	static thread_local struct aligned_buf
	{
		void* buf;

		aligned_buf() noexcept
		{
			// IMPORTANT NOTE: it must be aligned on the sector size of the volume to support a raw device, otherwise any read from
			// file will fail (an optical medium always uses ISO_SECTOR_SIZE, so aligning it on a sector is enough)
#if defined(_WIN32)
			buf = _aligned_malloc(ISO_RAW_READ_SIZE, ISO_SECTOR_SIZE);
#else
			buf = std::aligned_alloc(ISO_SECTOR_SIZE, ISO_RAW_READ_SIZE);
#endif
		}

		~aligned_buf() noexcept
		{
#if defined(_WIN32)
			_aligned_free(buf);
#else
			std::free(buf);
#endif
		}
	} s_aligned_buf {};

	return ensure(s_aligned_buf.buf);
}

// RPCS3-PS5 (PS5SX3 TB9): a read from an image file that came back short because the file ends before the data asked for. Every one of
// these in the testers' reports was an incomplete copy of the disc: God of War: Ascension twice (15.7 and 17.6 GB of its 49.6), whose
// PS3_EXTRA package lies at 38.7 GB ("Reading PKG header: file is too short!", then "Game install failed" at every start), GTA IV and
// Fallout: New Vegas (their EBOOT.BIN). The file system was read right: the data is not in the file (files in several extents and past
// 4 GiB read right too, tools/ps5/tests/test-disc-packages-ps5.sh). The line above it ("Error reading from file") gives only offsets; this
// one says what they mean.
static void log_image_cut_short(const fs::file& image, std::string_view name, u64 from, u64 size)
{
	if (const u64 image_size = image.size(); from + size > image_size)
	{
		iso_log.error("read_at: %s: the disc image ends at byte %llu, before the data asked for (bytes %llu to %llu): the image is incomplete, "
			"copy the disc again", name, image_size, from, from + size - 1);
	}
}

static bool is_iso_file(iso_file& file, u64* size = nullptr)
{
	// The standard identifier ("CD001") follows the type of the first volume descriptor
	if (!file || file.size() < ISO_DESCRIPTORS_OFFSET + 6)
	{
		return false;
	}

	char magic[5];

	if (file.read_at(ISO_DESCRIPTORS_OFFSET + 1, magic, 5) != 5)
	{
		return false;
	}

	const bool ret = magic[0] == 'C' && magic[1] == 'D' && magic[2] == '0' && magic[3] == '0' && magic[4] == '1';

	if (size && ret)
	{
		*size = file.size();
	}

	return ret;
}

bool is_iso_file(const std::string& path, u64* size, bool* is_raw_device)
{
	if (is_raw_device)
	{
		*is_raw_device = false;
	}

	if (path.empty())
	{
		return false;
	}

	std::string new_path = path;

	// "new_path" is updated with the raw device path in case "path" points to a BD drive
	const bool raw_device = fs::get_optical_raw_device(path, &new_path);

	if (!raw_device && !fs::is_file(path))
	{
		return false;
	}

	if (is_raw_device)
	{
		*is_raw_device = raw_device;
	}

	iso_file file(new_path);

	return is_iso_file(file, size);
}

// Reset the iv to a particular LBA
static void reset_iv(std::array<u8, 16>& iv, u32 lba)
{
	memset(iv.data(), 0, 12);

	iv[12] = (lba & 0xFF000000) >> 24;
	iv[13] = (lba & 0x00FF0000) >> 16;
	iv[14] = (lba & 0x0000FF00) >> 8;
	iv[15] = (lba & 0x000000FF) >> 0;
}

// Main function that will decrypt the sector(s)
static bool decrypt_data(aes_context& aes, u64 offset, const std::span<u8> buffer, const std::span<u8> out_buffer, u64 size)
{
	// The following preliminary checks are good to be provided.
	// Commented out to gain a bit of performance, just because we know the caller is providing values in the expected range

	//if (size == 0)
	//{
	//	return false;
	//}

	//if ((size % 16) != 0)
	//{
	//	iso_log.error("decrypt_data: Requested ciphertext blocks' size must be a multiple of 16 (%llu)", size);
	//	return;
	//}

	u32 cur_sector_lba = static_cast<u32>(offset / ISO_SECTOR_SIZE); // First sector's LBA
	const u32 sector_count = static_cast<u32>((offset + size - 1) / ISO_SECTOR_SIZE) - cur_sector_lba + 1;
	const u64 sector_offset = offset % ISO_SECTOR_SIZE;

	std::array<u8, 16> iv;
	u64 cur_offset;

	// If the offset is not at the beginning of a sector, the first 16 bytes in the buffer
	// represents the IV for decrypting the next data in the buffer.
	// Otherwise, the IV is based on sector's LBA
	if (sector_offset != 0)
	{
		std::memcpy(iv.data(), buffer.data(), iv.size());
		cur_offset = iv.size();
	}
	else
	{
		reset_iv(iv, cur_sector_lba);
		cur_offset = 0;
	}

	u64 cur_size = sector_offset + size <= ISO_SECTOR_SIZE ? size : ISO_SECTOR_SIZE - sector_offset;
	cur_size -= cur_offset;

	// Partial (or even full) first sector
	if (aes_crypt_cbc(&aes, AES_DECRYPT, cur_size, iv.data(), &buffer[cur_offset], &out_buffer[cur_offset]) != 0)
	{
		iso_log.error("decrypt_data: Error decrypting data on first sector read");
		return false;
	}

	if (sector_count < 2) // If no more sector(s)
	{
		return true;
	}

	cur_offset += cur_size;

	const u32 inner_sector_count = sector_count > 2 ? sector_count - 2 : 0; // Remove first and last sector

	// Inner sector(s), if any
	for (u32 i = 0; i < inner_sector_count; i++)
	{
		reset_iv(iv, ++cur_sector_lba); // Next sector's IV

		if (aes_crypt_cbc(&aes, AES_DECRYPT, ISO_SECTOR_SIZE, iv.data(), &buffer[cur_offset], &out_buffer[cur_offset]) != 0)
		{
			iso_log.error("decrypt_data: Error decrypting data on inner sector(s) read");
			return false;
		}

		cur_offset += ISO_SECTOR_SIZE;
	}

	reset_iv(iv, ++cur_sector_lba); // Next sector's IV

	// Partial (or even full) last sector
	if (aes_crypt_cbc(&aes, AES_DECRYPT, size - cur_offset, iv.data(), &buffer[cur_offset], &out_buffer[cur_offset]) != 0)
	{
		iso_log.error("decrypt_data: Error decrypting data on last sector read");
		return false;
	}

	return true;
}

iso_type_status iso_file_decryption::get_key(const std::string& key_path, aes_context* aes_ctx)
{
	fs::file key_file(key_path);

	// If no ".dkey" and ".key" file exists
	if (!key_file)
	{
		return iso_type_status::ERROR_OPENING_KEY;
	}

	// PS5SX3 TB19.6: 32 hexadecimal digits with whatever editors add around and between them (a BOM, a newline, spaces, dashes, "0x"), or
	// 16 bytes (ISO_keys.h's parse_key); RPCS3 took exactly 32 digits or 16 bytes, and a key saved with a newline after it was 33 bytes
	std::string key_data(257, '\0');
	key_data.resize(key_file.read(key_data.data(), key_data.size()));

	std::string why;
	const auto parsed = key_data.size() > 256 ? std::nullopt : iso_keys::parse_key(key_data, &why);

	if (!parsed)
	{
		iso_log.error("get_key(%s): not a key: %s", key_path, key_data.size() > 256 ? "longer than a key file" : why.c_str());
		return iso_type_status::ERROR_PROCESSING_KEY;
	}

	const std::array<u8, 16> key = *parsed;

	{
		aes_context aes_dec {};

		// If "aes_ctx" not requested
		if (!aes_ctx)
		{
			aes_ctx = &aes_dec;
		}

		// Create the decryption context. If the context is successfully created, fill in "aes_ctx"
		// (if requested) and return REDUMP_ISO
		if (aes_setkey_dec(aes_ctx, key.data(), 128) == 0)
		{
			return iso_type_status::REDUMP_ISO;
		}
	}

	return iso_type_status::ERROR_PROCESSING_KEY;
}

iso_type_status iso_file_decryption::retrieve_key(iso_archive& archive, std::string& key_path, aes_context& aes_ctx)
{
	//
	// Find the first existing file in the archive present on the list of well known encrypted files to use for testing a matching key
	//

	const std::map<std::string, std::string> dec_magics {
		{"PS3_GAME/LICDIR/LIC.DAT", "PS3LICDA"},
		{"PS3_GAME/USRDIR/EBOOT.BIN", "SCE"}
	};

	iso_fs_node* node = nullptr;
	std::string magic_value;

	for (const auto& magic : dec_magics)
	{
		if (iso_fs_node* _node = archive.retrieve(magic.first))
		{
			magic_value = magic.second;
			node = _node;
			break;
		}
	}

	if (!node)
	{
		return iso_type_status::ERROR_OPENING_KEY;
	}

	//
	// Read the first encrypted sector to use for testing a matching key
	//

	std::array<u8, ISO_SECTOR_SIZE> enc_sec;
	std::array<u8, ISO_SECTOR_SIZE> dec_sec;
	iso_file iso_file(archive.path(), fs::read, *node);

	if (!iso_file || iso_file.read(enc_sec.data(), ISO_SECTOR_SIZE) != ISO_SECTOR_SIZE)
	{
		return iso_type_status::NOT_ISO;
	}

	//
	// Scan all the key files present in the redump keys folder, decrypt the read sector and test for a match with file's magic value
	//

	std::vector<fs::dir_entry> entries;

	for (auto&& dir_entry : fs::dir(rpcs3::utils::get_redump_key_dir()))
	{
		// Prefetch entries, it is unsafe to keep fs::dir for a long time or for many operations
		entries.emplace_back(std::move(dir_entry));
	}

	for (auto path_it = entries.begin(); path_it != entries.end(); path_it++)
	{
		const fs::dir_entry dir_entry = std::move(*path_it);

		if (dir_entry.name == "." || dir_entry.name == ".." || dir_entry.is_directory)
		{
			continue;
		}

		key_path = rpcs3::utils::get_redump_key_dir() + dir_entry.name;

		// If no valid key is present on the file
		if (get_key(key_path, &aes_ctx) != iso_type_status::REDUMP_ISO)
		{
			continue;
		}

		// If the decryption fails
		if (!decrypt_data(aes_ctx, iso_file.file_offset(0), enc_sec, dec_sec, ISO_SECTOR_SIZE))
		{
			continue;
		}

		// If the decrypted data match the magic value
		if (std::memcmp(magic_value.data(), dec_sec.data(), magic_value.size()) == 0)
		{
			return iso_type_status::REDUMP_ISO;
		}
	}

	return iso_type_status::ERROR_OPENING_KEY;
}

iso_type_status iso_file_decryption::check_type(const std::string& path, std::string* key_path, aes_context* aes_ctx)
{
	if (!is_iso_file(path))
	{
		return iso_type_status::NOT_ISO;
	}

	// PS5SX3 TB19.6: a key named like the image (any case of .dkey / .key, .txt after it too) next to it, then in the redump key folder, is
	// taken as it is (RPCS3's rule: <name>.dkey, <name>.key, the same in the key folder)
	const std::vector<iso_keys::folder> folders = key_folders(path, false);

	for (const iso_keys::candidate& c : iso_keys::order_candidates(iso_keys::image_stem(path), {}, folders))
	{
		if (c.how != iso_keys::rule::same_name)
		{
			break;
		}

		if (key_path)
		{
			*key_path = c.path;
		}

		return get_key(c.path, aes_ctx);
	}

	// A key under another name counts when it decrypts the image: the archive's own look (find_key, remembered per image) says
	if (has_key_candidates(path))
	{
		iso_archive archive(path);

		if (archive.is_valid() && archive.decryption() && archive.decryption()->key_status() == iso_type_status::REDUMP_ISO)
		{
			if (key_path)
			{
				*key_path = archive.decryption()->key_path();
			}

			return get_key(archive.decryption()->key_path(), aes_ctx);
		}
	}

	return iso_type_status::ERROR_OPENING_KEY;
}

// PS5SX3 TB19.6: the folders a key may be in, with their key files (ISO_keys.h's rules): the image's folder, the folder above it (only for a
// key named after the serial; left out when `with_above` is false) and RPCS3's redump key folder. A folder named twice is listed once.
// `serial`: the image's, when it is known.
std::vector<iso_keys::folder> iso_file_decryption::key_folders(const std::string& path, bool with_above, const std::string& serial)
{
	std::vector<iso_keys::folder> out;

	const usz slash = path.find_last_of('/');
	const std::string beside = slash == umax ? std::string("./") : path.substr(0, slash + 1);
	std::string above;

	if (with_above && beside.size() > 1)
	{
		const usz up = beside.find_last_of('/', beside.size() - 2);

		if (up != umax)
		{
			above = beside.substr(0, up + 1);
		}
	}

	std::string key_dir = rpcs3::utils::get_redump_key_dir();

	if (!key_dir.empty() && key_dir.back() != '/')
	{
		key_dir += '/';
	}

	const std::pair<std::string, int> wanted[] = {{beside, 0}, {above, 1}, {key_dir, 2}};

	for (const auto& [dir, kind] : wanted)
	{
		if (dir.empty())
		{
			continue;
		}

		iso_keys::folder* f = nullptr;

		for (iso_keys::folder& known : out)
		{
			if (known.dir == dir)
			{
				f = &known;
			}
		}

		if (!f)
		{
			out.push_back({.dir = dir});
			f = &out.back();

			usz listed = 0;

			for (auto&& entry : fs::dir(dir))
			{
				// At most 4096 names a folder (a games folder of thousands of files is looked at, not every file in it)
				if (++listed > 4096)
				{
					break;
				}

				if (!entry.is_directory && iso_keys::key_file_name(entry.name))
				{
					f->names.push_back(entry.name);
				}
			}

			// The folder has more (a key folder may hold every disc's key): the keys named like the image and after its serial are asked for by
			// name, as RPCS3 does, or the image's own key counted as missing whenever it was not among the first 4096
			if (listed > 4096)
			{
				for (const std::string& stem : {iso_keys::image_stem(path), serial})
				{
					for (const char* ext : {".dkey", ".key", ".dkey.txt", ".key.txt"})
					{
						const std::string name = stem + ext;

						if (!stem.empty() && fs::is_file(dir + name) && std::find(f->names.begin(), f->names.end(), name) == f->names.end())
						{
							f->names.push_back(name);
						}
					}
				}
			}
		}

		f->beside_image = f->beside_image || kind == 0;
		f->above_image = f->above_image || kind == 1;
		f->key_folder = f->key_folder || kind == 2;
	}

	return out;
}

// PS5SX3 TB19.6: whether there is any key file the image's key could be (by name only; whether one decrypts it, only find_key says)
bool iso_file_decryption::has_key_candidates(const std::string& path)
{
	const std::string stem = iso_keys::image_stem(path);
	const std::string serial = iso_keys::serial_of(stem);
	return !iso_keys::order_candidates(stem, serial, key_folders(path, true, serial)).empty();
}

namespace
{
	// PS5SX3 TB19.6: a sector whose decrypted start is known, as it is on the image, to prove a key with: the first sector of
	// PS3_GAME/LICDIR/LIC.DAT ("PS3LICDA") or of PS3_GAME/USRDIR/EBOOT.BIN ("SCE"), the same files retrieve_key uses for a disc drive.
	// A Redump image keeps its directories, PARAM.SFO and the pictures in unencrypted regions and these two files in encrypted ones.
	struct key_proof
	{
		bool ok = false;    // a sector was read
		bool plain = false; // it already reads as it should without a key (a decrypted image)
		u64 offset = 0;
		std::string name;
		std::string magic;
		std::array<u8, ISO_SECTOR_SIZE> sector {};
	};

	// The images looked at in this run: the key found (or none), as long as the image and the key files are the same
	struct key_memo
	{
		std::string signature;
		std::string key_path;
		iso_keys::rule how = iso_keys::rule::other;
		bool found = false;
		bool proven = false;
	};

	std::mutex g_key_memo_mutex;
	std::map<std::string, key_memo> g_key_memo;
}

iso_type_status iso_file_decryption::find_key(iso_archive& archive, const std::string& path, std::string& key_path, aes_context& aes_ctx)
{
	key_proof proof;

	{
		static const std::pair<const char*, const char*> k_known[] = {
			{"PS3_GAME/LICDIR/LIC.DAT", "PS3LICDA"},
			{"PS3_GAME/USRDIR/EBOOT.BIN", "SCE"},
		};

		for (const auto& [file, magic] : k_known)
		{
			if (iso_fs_node* node = archive.retrieve(file))
			{
				iso_file f(archive.path(), fs::read, *node);

				if (f && f.read(proof.sector.data(), ISO_SECTOR_SIZE) == ISO_SECTOR_SIZE)
				{
					proof.ok = true;
					proof.offset = f.file_offset(0);
					proof.name = file;
					proof.magic = magic;
					proof.plain = std::memcmp(proof.sector.data(), proof.magic.data(), proof.magic.size()) == 0;
					break;
				}
			}
		}
	}

	const std::string stem = iso_keys::image_stem(path);

	// The serial: PARAM.SFO (an unencrypted region) first, the file name's "(BLUS30902)" if it has none
	std::string serial;

	if (!proof.plain)
	{
		const psf::registry sfo = archive.open_psf("PS3_GAME/PARAM.SFO");
		serial = iso_keys::serial_of(psf::get_string(sfo, "TITLE_ID"));
	}

	if (serial.empty())
	{
		serial = iso_keys::serial_of(stem);
	}

	const std::vector<iso_keys::folder> folders = key_folders(path, true, serial);
	const std::vector<iso_keys::candidate> candidates = iso_keys::order_candidates(stem, serial, folders);

	if (proof.plain)
	{
		// RPCS3 put a key named like it over a decrypted image too, and then read nothing that made sense: no key for one that reads plainly
		if (!candidates.empty())
		{
			iso_log.notice("find_key: '%s' reads without a key (%s is not encrypted): its %u key file(s) are not used", path, proof.name, candidates.size());
		}

		return iso_type_status::ERROR_OPENING_KEY;
	}

	// What it was looked at with: the image and every candidate key file (name, size, time)
	std::string signature;
	{
		fs::stat_t st {};
		fs::get_stat(path, st);
		signature = fmt::format("%u/%d", st.size, st.mtime);

		for (const iso_keys::candidate& c : candidates)
		{
			fs::stat_t ks {};
			fs::get_stat(c.path, ks);
			signature += fmt::format("|%s/%u/%d", c.path, ks.size, ks.mtime);
		}
	}

	{
		std::lock_guard lock(g_key_memo_mutex);

		if (const auto it = g_key_memo.find(path); it != g_key_memo.end() && it->second.signature == signature)
		{
			if (!it->second.found)
			{
				return iso_type_status::ERROR_OPENING_KEY;
			}

			key_path = it->second.key_path;
			m_key_rule = iso_keys::rule_name(it->second.how);
			return get_key(key_path, &aes_ctx);
		}
	}

	auto remember = [&](const iso_keys::candidate* c, bool proven)
	{
		std::lock_guard lock(g_key_memo_mutex);
		key_memo& m = g_key_memo[path];
		m.signature = signature;
		m.found = c != nullptr;
		m.key_path = c ? c->path : std::string();
		m.how = c ? c->how : iso_keys::rule::other;
		m.proven = proven;
	};

	// The first candidate that decrypts the image's known sector (ISO_keys.h's choose has the order and the fall-backs)
	const iso_keys::choice choice = iso_keys::choose(candidates, proof.ok,
		[](const std::string& file, std::string& data)
		{
			fs::file kf(file);

			if (!kf)
			{
				return false;
			}

			data.resize(257);
			data.resize(kf.read(data.data(), data.size()));
			return true;
		},
		[&](const std::array<u8, 16>& key)
		{
			aes_context ctx {};
			std::array<u8, ISO_SECTOR_SIZE> sector = proof.sector;
			std::array<u8, ISO_SECTOR_SIZE> plain {};

			return aes_setkey_dec(&ctx, key.data(), 128) == 0 && decrypt_data(ctx, proof.offset, sector, plain, ISO_SECTOR_SIZE) &&
				std::memcmp(plain.data(), proof.magic.data(), proof.magic.size()) == 0;
		});

	if (choice.index >= 0)
	{
		const iso_keys::candidate& c = candidates[choice.index];
		const std::string before = choice.tried.empty() ? std::string() : fmt::format(" (tried before it: %s)", choice.tried);

		if (choice.proven)
		{
			iso_log.warning("find_key: '%s': key '%s' (%s) decrypts its %s%s", path, c.path, iso_keys::rule_name(c.how), proof.name, before);
		}
		else if (!proof.ok)
		{
			iso_log.warning("find_key: '%s': key '%s' (%s), not proven: no LIC.DAT or EBOOT.BIN sector to check it on%s", path, c.path, iso_keys::rule_name(c.how), before);
		}
		else
		{
			iso_log.error("find_key: '%s': no key file decrypts its %s; '%s' (named like the image) is used anyway, as before%s", path, proof.name, c.path, before);
		}

		key_path = c.path;
		m_key_rule = iso_keys::rule_name(c.how);
		remember(&c, choice.proven);
		return get_key(key_path, &aes_ctx);
	}

	if (candidates.empty())
	{
		iso_log.warning("find_key: '%s': no key file next to it, above it or in the key folder (%s)", path, rpcs3::utils::get_redump_key_dir());
	}
	else
	{
		iso_log.error("find_key: '%s': none of its %u key file(s) decrypts its %s. Tried: %s", path, candidates.size(), proof.ok ? proof.name : "image", choice.tried);
	}

	if (choice.unreadable >= 0)
	{
		// RPCS3's "key file error" for a key named like the image that is not one (not remembered: it is read again next time)
		key_path = candidates[choice.unreadable].path;
		return iso_type_status::ERROR_PROCESSING_KEY;
	}

	remember(nullptr, false);
	return iso_type_status::ERROR_OPENING_KEY;
}

bool iso_file_decryption::init(const std::string& path, iso_archive* archive)
{
	// Reset attributes first
	m_enc_type = iso_encryption_type::NONE;
	m_region_info.clear();

	//
	// Store the ISO region information (needed by both the "Redump" type (only on "decrypt()" method) and "3k3y" type)
	//

	iso_file iso_file(path);

	if (!is_iso_file(iso_file))
	{
		iso_log.error("init: Failed to recognize ISO file: '%s'", path);
		return false;
	}

	// Reset the file position after it was changed by is_iso_file()
	iso_file.seek(0, fs::seek_set);

	std::array<u8, ISO_SECTOR_SIZE * 2> sec0_sec1;

	if (iso_file.size() < sec0_sec1.size())
	{
		iso_log.error("init: Found only %llu sector(s) (minimum required is 2): '%s'", iso_file.size(), path);
		return false;
	}

	if (iso_file.read(sec0_sec1.data(), sec0_sec1.size()) != sec0_sec1.size())
	{
		iso_log.error("init: Failed to read file: '%s'", path);
		return false;
	}

	// NOTE:
	//
	// Following checks and assigned values are based on PS3 ISO specification.
	// E.g. all even regions (0, 2, 4 etc.) are always unencrypted while the odd ones are encrypted

	const u32 region_count = read_from_ptr<be_t<u32>>(sec0_sec1);

	// Ensure the region count is a proper value
	if (region_count < 1 || region_count > 127) // It's non-PS3ISO
	{
#ifdef RPCS3_PLATFORM_PS5
		// An image made of a PS3 game's folder with an ordinary tool has no region table (its first sectors are empty), and nothing in it is
		// encrypted: it reads as it is. (1.0: images with the serials of 36 PS3 games in their names on 62 consoles, taken for no game; on eleven
		// of these consoles the same game ran later from a folder.) Any other is another console's: what is at its top says whose. (AI-assisted)
		if (archive && archive->retrieve("PS3_GAME/PARAM.SFO"))
		{
			iso_log.warning("init: no region table (region_count=%lu), and a PS3 game in it: read as it is: '%s'", region_count, path);
			return true;
		}

		if (archive)
		{
			std::string top;

			for (u32 i = 0; const auto& child : archive->root().children)
			{
				if (child && child->metadata.name != "." && child->metadata.name != ".." && i++ < 6)
				{
					top += (top.empty() ? "" : ", ") + child->metadata.name;
				}
			}

			iso_log.error("init: no PS3 disc's image (region_count=%lu; at its top: %s): '%s'", region_count, top, path);
			return false;
		}
#endif
		iso_log.error("init: Failed to read region information (region_count=%lu): '%s'", region_count, path);
		return false;
	}

	m_region_info.resize(region_count * 2 - 1);

	for (usz i = 0; i < m_region_info.size(); i++)
	{
		// Store the region information in address format
		const usz modulo_2 = i % 2;
		m_region_info[i].encrypted = (modulo_2 == 1);
		m_region_info[i].region_first_addr = (i == 0 ? 0ULL : m_region_info[i - 1].region_last_addr + 1ULL);
		m_region_info[i].region_last_addr = (static_cast<u64>(read_from_ptr<be_t<u32>>(sec0_sec1, 12 + (i * 4))) - modulo_2) * ISO_SECTOR_SIZE + ISO_SECTOR_SIZE - 1ULL;
	}

	//
	// Check for Redump type
	//

	iso_type_status status;
	std::string key_path;

	// If raw device and requested by the caller ("archive" provided), scan the redump keys folder and retrieve
	// (if present) the first key that allows decrypting a sector of the ISO file
	if (fs::is_optical_raw_device(path) && archive)
	{
		status = retrieve_key(*archive, key_path, m_aes_dec);
	}
	else if (archive)
	{
		// PS5SX3 TB19.6: the key under any name, the first that decrypts the image (find_key; ISO_keys.h has the rules). If so, the
		// decryption context is set into "m_aes_dec"
		status = find_key(*archive, path, key_path, m_aes_dec);
	}
	else
	{
		// Try to detect the Redump type. If so, the decryption context is set into "m_aes_dec"
		status = check_type(path, &key_path, &m_aes_dec);
	}

	m_key_status = status;
	m_key_path = status == iso_type_status::REDUMP_ISO ? key_path : std::string();

	switch (status)
	{
	case iso_type_status::NOT_ISO:
		iso_log.warning("init: Failed to recognize ISO file: '%s'", path);
		break;
	case iso_type_status::REDUMP_ISO:
		iso_log.warning("init: Found matching key file: '%s'", key_path);
		m_enc_type = iso_encryption_type::REDUMP; // SET ENCRYPTION TYPE: REDUMP
		break;
	case iso_type_status::ERROR_OPENING_KEY:
		iso_log.warning("init: Failed to open, or missing, key file: '%s'", key_path);
		break;
	case iso_type_status::ERROR_PROCESSING_KEY:
		iso_log.error("init: Failed to process key file: '%s'", key_path);
		break;
	default:
		break;
	}

	//
	// Check for 3k3y type
	//

	// If encryption type is still set to NONE
	if (m_enc_type == iso_encryption_type::NONE)
	{
		// The 3k3y watermarks located at offset 0xF70: (D|E)ncrypted 3K BLD
		static const u8 k3k3y_enc_watermark[16] = {0x45, 0x6E, 0x63, 0x72, 0x79, 0x70, 0x74, 0x65, 0x64, 0x20, 0x33, 0x4B, 0x20, 0x42, 0x4C, 0x44};
		static const u8 k3k3y_dec_watermark[16] = {0x44, 0x6E, 0x63, 0x72, 0x79, 0x70, 0x74, 0x65, 0x64, 0x20, 0x33, 0x4B, 0x20, 0x42, 0x4C, 0x44};

		if (std::memcmp(&k3k3y_enc_watermark[0], &sec0_sec1[0xF70], sizeof(k3k3y_enc_watermark)) == 0)
		{
			// Grab D1 from the 3k3y sector
			u8 key[16];

			std::memcpy(key, &sec0_sec1[0xF80], 0x10);

			// Convert D1 to KEY and generate the "m_aes_dec" context
			u8 key_d1[] = {0x38, 11, 0xcf, 11, 0x53, 0x45, 0x5b, 60, 120, 0x17, 0xab, 0x4f, 0xa3, 0xba, 0x90, 0xed};
			u8 iv_d1[] = {0x69, 0x47, 0x47, 0x72, 0xaf, 0x6f, 0xda, 0xb3, 0x42, 0x74, 0x3a, 0xef, 170, 0x18, 0x62, 0x87};

			aes_context aes_d1;

			if (aes_setkey_enc(&aes_d1, key_d1, 128) == 0)
			{
				if (aes_crypt_cbc(&aes_d1, AES_ENCRYPT, 16, &iv_d1[0], key, key) == 0)
				{
					if (aes_setkey_dec(&m_aes_dec, key, 128) == 0)
					{
						m_enc_type = iso_encryption_type::ENC_3K3Y; // SET ENCRYPTION TYPE: ENC_3K3Y
					}
				}
			}

			if (m_enc_type == iso_encryption_type::NONE) // If encryption type was not set to ENC_3K3Y for any reason
			{
				iso_log.error("init: Failed to set encryption type to ENC_3K3Y: '%s'", path);
			}
		}
		else if (std::memcmp(&k3k3y_dec_watermark[0], &sec0_sec1[0xF70], sizeof(k3k3y_dec_watermark)) == 0)
		{
			m_enc_type = iso_encryption_type::DEC_3K3Y; // SET ENCRYPTION TYPE: DEC_3K3Y
		}
	}

	switch (m_enc_type)
	{
	case iso_encryption_type::REDUMP:
		iso_log.warning("init: Set 'enc type': REDUMP, 'reg count': %u: '%s'", m_region_info.size(), path);
		break;
	case iso_encryption_type::ENC_3K3Y:
		iso_log.warning("init: Set 'enc type': ENC_3K3Y, 'reg count': %u: '%s'", m_region_info.size(), path);
		break;
	case iso_encryption_type::DEC_3K3Y:
		iso_log.warning("init: Set 'enc type': DEC_3K3Y, 'reg count': %u: '%s'", m_region_info.size(), path);
		break;
	case iso_encryption_type::NONE: // If encryption type was not set for any reason
		iso_log.warning("init: Set 'enc type': NONE, 'reg count': %u: '%s'", m_region_info.size(), path);
		break;
	}

	return true;
}

bool iso_file_decryption::decrypt(u64 offset, const std::span<u8> buffer, const std::string& name)
{
	// If it's a non-encrypted type, nothing more to do
	if (m_enc_type == iso_encryption_type::NONE)
	{
		return true;
	}

	// If it's a 3k3y ISO and data at offset 0xF70 is being requested, we should null it out
	if (m_enc_type == iso_encryption_type::DEC_3K3Y || m_enc_type == iso_encryption_type::ENC_3K3Y)
	{
		constexpr u64 range_start = 0xF70ULL;
		constexpr u64 range_end = 0x1070ULL;
		constexpr u64 range = range_end - range_start;

		const u64 buffer_size = buffer.size();

		ensure(offset <= (u64{umax} - buffer_size)); // Check for overflow
		const u64 buffer_end = offset + buffer_size;

		if (buffer_end > range_start && offset < range_end)
		{
			// Zero out the 0xF70 - 0x1070 overlap
			const u64 buf_overlap_start = offset < range_start ? range_start - offset : 0;
			const u64 buf_overlap_end = buffer_end < range_end ? buffer_size : range;

			std::memset(&buffer[buf_overlap_start], 0x00, buf_overlap_end - buf_overlap_start);
		}

		// If it's a decrypted ISO then return, otherwise go on to the decryption logic
		if (m_enc_type == iso_encryption_type::DEC_3K3Y)
		{
			return true;
		}
	}

	// If it's an encrypted type, check if the request lies in an encrypted range
	for (const iso_region_info& info : m_region_info)
	{
		if (offset >= info.region_first_addr && offset <= info.region_last_addr)
		{
			// We found the region, decrypt if needed
			if (!info.encrypted)
			{
				return true;
			}

			// Decrypt the region before sending it back
			decrypt_data(m_aes_dec, offset, buffer, buffer, buffer.size());

			return true;
		}
	}

	iso_log.error("decrypt: %s: LBA request wasn't in the 'm_region_info' for an encrypted ISO? - RP: 0x%lx, RC: 0x%lx, LR: (0x%016lx - 0x%016lx)",
		name,
		offset,
		static_cast<u32>(m_region_info.size()),
		static_cast<u32>(!m_region_info.empty() ? m_region_info.back().region_first_addr : 0),
		static_cast<u32>(!m_region_info.empty() ? m_region_info.back().region_last_addr : 0));

	return true;
}

iso_file_encrypted::iso_file_encrypted(const std::string& path, bs_t<fs::open_mode> mode, const iso_fs_node& node, std::shared_ptr<iso_file_decryption> dec)
	: iso_file(path, mode, node), m_dec(dec)
{
}

u64 iso_file_encrypted::read_at(u64 offset, void* buffer, u64 size)
{
	// IMPORTANT NOTES:
	// - For a raw device, we must use a support buffer aligned (probably enough on multiple of 4), otherwise any read from file will fail.
	//   For that reason, we don't use directly "buffer" (not guaranteeing any alignment)
	// - "iso_file_decryption::decrypt()" method requires that offset and size are multiple of 16 bytes (ciphertext block's size)
	//   and that a previous ciphertext block (used as IV) is read in case offset is not a multiple of ISO_SECTOR_SIZE
	//
	//                                                ----------------------------------------------------------------------
	//                           file on ISO archive: |     '                                           '                  |
	//                                                ----------------------------------------------------------------------
	//                                                      '                                           '
	//                                                      ---------------------------------------------
	//                                              buffer: |                                           |
	//                                                      ---------------------------------------------
	//                                                      '     '                                   ' '
	//                        -------------------------------------------------------------------------------------------------------------------------------------
	//           ISO archive: | sec 0     | sec 1     |xxxxx######'###########'###########'###########'##xxxxxxxxx|           | ...       | sec n-1   | sec n     |
	//                        -------------------------------------------------------------------------------------------------------------------------------------
	// 16 Bytes x block read: |   |   |   |   |   |   |   '#######'###########'###########'###########'###|   |   |   |   |   |   |   |   |   |   |   |   |   |   |
	//                                                '           '                                   '           '
	//                                                | first sec |           inner sec(s)            | last sec  |

	u64 max_size = std::min(size, local_extent_remaining(offset));

	if (max_size == 0)
	{
		return 0;
	}

	const u64 total_size = this->size();
	const u64 archive_first_offset = file_offset(offset);
	const u64 archive_last_offset = archive_first_offset + max_size - 1;
	void* aligned_buf = get_aligned_buf(); // thread-safe buffer

	iso_sector first_sec {};
	first_sec.lba_address = (archive_first_offset / ISO_SECTOR_SIZE) * ISO_SECTOR_SIZE;
	first_sec.offset = archive_first_offset % ISO_SECTOR_SIZE;
	first_sec.size = first_sec.offset + max_size <= ISO_SECTOR_SIZE ? max_size : ISO_SECTOR_SIZE - first_sec.offset;

	iso_sector last_sec {};
	last_sec.lba_address = last_sec.address_aligned = (archive_last_offset / ISO_SECTOR_SIZE) * ISO_SECTOR_SIZE;
	// last_sec.offset = last_sec.offset_aligned = 0; // Always 0 so no need to set and use those attributes
	last_sec.size = (archive_last_offset % ISO_SECTOR_SIZE) + 1;

	//
	// First sector
	//

	u64 offset_aligned_first_out = 0;

	if (!m_raw_device)
	{
		const u64 offset_aligned = first_sec.offset & ~0xF;
		offset_aligned_first_out = (first_sec.offset + first_sec.size) & ~0xF;

		first_sec.offset_aligned = offset_aligned != 0 ? offset_aligned - 16 : 0; // Eventually include the previous block (used as IV)
		first_sec.size_aligned = offset_aligned_first_out != (first_sec.offset + first_sec.size) ?
			offset_aligned_first_out + 16 - first_sec.offset_aligned :
			offset_aligned_first_out - first_sec.offset_aligned;
		first_sec.address_aligned = first_sec.lba_address + first_sec.offset_aligned;
	}
	else
	{
		first_sec.offset_aligned = 0;
		first_sec.size_aligned = ISO_SECTOR_SIZE;
		first_sec.address_aligned = first_sec.lba_address;
	}

	u64 total_read = m_file.read_at(first_sec.address_aligned, &reinterpret_cast<u8*>(aligned_buf)[first_sec.offset_aligned], first_sec.size_aligned);

	m_dec->decrypt(first_sec.address_aligned, {&reinterpret_cast<u8*>(aligned_buf)[first_sec.offset_aligned], first_sec.size_aligned}, m_meta.name);
	std::memcpy(buffer, &reinterpret_cast<u8*>(aligned_buf)[first_sec.offset], first_sec.size);

	const u64 sector_count = (last_sec.lba_address - first_sec.lba_address) / ISO_SECTOR_SIZE + 1;

	if (sector_count < 2) // If no more sector(s)
	{
		if (total_read != first_sec.size_aligned)
		{
			iso_log.error("read_at: %s: Error reading from file - O: %llu (%llu), S: %llu/%llu/%llu (%llu), TR: %llu", m_meta.name,
				offset, first_sec.address_aligned, first_sec.size_aligned, max_size, size, total_size, total_read);

			if (!m_raw_device)
			{
				log_image_cut_short(m_file, m_meta.name, archive_first_offset, max_size);
			}

			return 0;
		}

		// If present, read the remaining chunk of data on next extent
		if (size > max_size && (offset + max_size) < total_size)
		{
			iso_log.warning("read_at: %s: Extent limit reached reading from file (%llu/%llu)", m_meta.name, max_size, size);
			max_size += read_at(offset + max_size, &reinterpret_cast<u8*>(buffer)[max_size], size - max_size);
		}

		return max_size;
	}

	//
	// Inner sector(s), if any
	//

	if (sector_count > 2) // If inner sector(s) are present
	{
		if (!m_raw_device)
		{
			const u64 inner_sector_size = (sector_count - 2) * ISO_SECTOR_SIZE;

			total_read += m_file.read_at(first_sec.lba_address + ISO_SECTOR_SIZE, &reinterpret_cast<u8*>(buffer)[first_sec.size], inner_sector_size);

			m_dec->decrypt(first_sec.lba_address + ISO_SECTOR_SIZE, {&reinterpret_cast<u8*>(buffer)[first_sec.size], inner_sector_size}, m_meta.name);
		}
		else
		{
			const u64 inner_sector_size = (sector_count - 2) * ISO_SECTOR_SIZE;

			for (u64 inner_sector_offset = 0; inner_sector_offset < inner_sector_size;)
			{
				const u64 block_size = std::min<u64>(inner_sector_size - inner_sector_offset, ISO_RAW_READ_SIZE);

				total_read += m_file.read_at(first_sec.lba_address + ISO_SECTOR_SIZE + inner_sector_offset, aligned_buf, block_size);

				m_dec->decrypt(first_sec.lba_address + ISO_SECTOR_SIZE + inner_sector_offset, {reinterpret_cast<u8*>(aligned_buf), block_size}, m_meta.name);
				std::memcpy(&reinterpret_cast<u8*>(buffer)[first_sec.size + inner_sector_offset], aligned_buf, block_size);

				inner_sector_offset += block_size;
			}
		}
	}

	//
	// Last sector
	//

	if (!m_raw_device)
	{
		offset_aligned_first_out = last_sec.size & ~0xF;

		last_sec.size_aligned = offset_aligned_first_out != last_sec.size ? offset_aligned_first_out + 16 : offset_aligned_first_out;
	}
	else
	{
		last_sec.size_aligned = ISO_SECTOR_SIZE;
	}

	total_read += m_file.read_at(last_sec.address_aligned, aligned_buf, last_sec.size_aligned);

	m_dec->decrypt(last_sec.address_aligned, {reinterpret_cast<u8*>(aligned_buf), last_sec.size_aligned}, m_meta.name);
	std::memcpy(&reinterpret_cast<u8*>(buffer)[max_size - last_sec.size], aligned_buf, last_sec.size);

	//
	// As last, check for an unlikely reading error (decoding also failed due to use of partially initialized buffer)
	//

	if (total_read != first_sec.size_aligned + last_sec.size_aligned + (sector_count - 2) * ISO_SECTOR_SIZE)
	{
		iso_log.error("read_at: %s: Error reading from file - O: %llu (%llu), S: %llu/%llu/%llu (%llu), TR: %llu/%llu", m_meta.name,
			offset, first_sec.address_aligned, last_sec.size_aligned, max_size, size, total_size,
			total_read, ISO_SECTOR_SIZE + ISO_SECTOR_SIZE + (sector_count - 2) * ISO_SECTOR_SIZE);

		if (!m_raw_device)
		{
			log_image_cut_short(m_file, m_meta.name, archive_first_offset, max_size);
		}

		return 0;
	}

	// If present, read the remaining chunk of data on next extent
	if (size > max_size && (offset + max_size) < total_size)
	{
		iso_log.warning("read_at: %s: Extent limit reached reading from file (%llu/%llu)", m_meta.name, max_size, size);
		max_size += read_at(offset + max_size, &reinterpret_cast<u8*>(buffer)[max_size], size - max_size);
	}

	return max_size;
}

template<typename T>
inline T retrieve_endian_int(const u8* buf)
{
	T out {};

	if constexpr (std::endian::little == std::endian::native)
	{
		// First half = little-endian copy
		std::memcpy(&out, buf, sizeof(T));
	}
	else
	{
		// Second half = big-endian copy
		std::memcpy(&out, buf + sizeof(T), sizeof(T));
	}

	return out;
}

// Assumed that directory entry is at file head
static std::optional<iso_fs_metadata> iso_read_directory_entry(fs::file& entry, bool& read_error, bool names_in_ucs2 = false)
{
	read_error = true;
	const auto start_pos = entry.pos();
	u8 entry_length = 0;
	if (!entry.read(entry_length))
	{
		return std::nullopt;
	}

	if (entry_length == 0)
	{
		// Zero marks sector padding, not an unreadable directory record.
		read_error = false;
		return std::nullopt;
	}

	// Batch this set of file reads. This reduces overall time spent in iso_read_directory_entry by ~41%
#pragma pack(push, 1)
	struct iso_entry_header
	{
		//u8 entry_length; // Handled separately
		u8 extended_attribute_length;
		u8 start_sector[8];
		u8 file_size[8];
		u8 year;
		u8 month;
		u8 day;
		u8 hour;
		u8 minute;
		u8 second;
		u8 timezone_value;
		u8 flags;
		u8 file_unit_size;
		u8 interleave;
		u8 volume_sequence_number[4];
		u8 file_name_length;
		//u8 file_name[file_name_length]; // Handled separately
	};
#pragma pack(pop)
	static_assert(sizeof(iso_entry_header) == 32);

	iso_entry_header header{};
	if (entry_length < 1 + sizeof(header) || !entry.read(header)
		|| header.file_name_length > entry_length - 1 - sizeof(header))
	{
		return std::nullopt;
	}

	const u32 start_sector = retrieve_endian_int<u32>(header.start_sector);
	const u32 file_size = retrieve_endian_int<u32>(header.file_size);

	// The recorded ECMA-119 date holds the local time of the recorder, paired with its offset from GMT.
	// std::chrono::sys_days is anchored to the UNIX epoch, so the host time zone never enters the result.
	const std::chrono::year_month_day file_date
	{
		std::chrono::year{1900 + header.year},
		std::chrono::month{header.month},
		std::chrono::day{header.day}
	};

	// The offset from GMT is stored as a signed number of 15 minute intervals (ECMA-119 9.1.5),
	// so it has to be subtracted from the recorded local time in order to obtain UTC
	const auto file_time = std::chrono::sys_days{file_date} + std::chrono::hours{header.hour} + std::chrono::minutes{header.minute}
		+ std::chrono::seconds{header.second} - std::chrono::minutes{static_cast<s8>(header.timezone_value) * 15};

	const std::time_t date_time = static_cast<std::time_t>(file_time.time_since_epoch().count());

	// 2nd flag bit indicates whether a given fs node is a directory
	const bool is_directory = header.flags & 0b00000010;
	const bool has_more_extents = header.flags & 0b10000000;

	std::string file_name;

	if (!entry.read(file_name, header.file_name_length))
	{
		iso_log.error("iso_archive: Failed to read file name");
		return std::nullopt;
	}

	if (file_name.size() == 1 && file_name[0] == '\0')
	{
		file_name = ".";
	}
	else if (file_name == "\1")
	{
		file_name = "..";
	}
	else if (names_in_ucs2) // For strings in joliet descriptor
	{
		// Characters are stored in big endian format
		const be_t<u16>* raw = utils::bless<const be_t<u16>>(file_name.data());
		std::u16string utf16;

		utf16.resize(file_name.size() / 2);

		for (usz i = 0; i < utf16.size(); i++)
		{
			utf16[i] = raw[i];
		}

		file_name = utf16_to_utf8(utf16);
	}

	if (file_name.ends_with(";1"))
	{
		file_name.erase(file_name.end() - 2, file_name.end());
	}

	// Strip the trailing dot of ISO9660 names without extension ("NAME."), but keep the parent directory record ("..")
	if (file_name.size() > 1 && file_name != ".." && file_name.ends_with("."))
	{
		file_name.pop_back();
	}

	// Skip the rest of the entry
	entry.seek(entry_length + start_pos);

	read_error = false;
	return iso_fs_metadata
	{
		.name = std::move(file_name),
		.time = date_time,
		.is_directory = is_directory,
		.has_multiple_extents = has_more_extents,
		.extents =
		{
			iso_extent_info
			{
				.start = start_sector,
				.size = file_size
			}
		}
	};
}

static bool iso_form_hierarchy(fs::file& file, iso_fs_node& node, bool use_ucs2_decoding = false, const std::string& parent_path = "")
{
	if (!node.metadata.is_directory)
	{
		return !parent_path.empty();
	}

	const std::string node_path = parent_path + "/" + node.metadata.name;

	if (!parent_path.empty() && !Emu.IsPathInsideDir(node_path, parent_path, false))
	{
		iso_log.error("iso_archive::iso_form_hierarchy: node path outside of parent (parent_path='%s', node_path='%s')", parent_path, node_path);
		return false;
	}

	std::vector<usz> multi_extent_node_indices;

	// Assuming the directory spans a single extent
	const auto& directory_extent = ::at32(node.metadata.extents, 0);
	const u64 start_pos = directory_extent.start * ISO_SECTOR_SIZE;
	const u64 size = file.size();
	if (start_pos > size || directory_extent.size > size - start_pos)
	{
		return false;
	}
	const u64 end_pos = start_pos + directory_extent.size;

	file.seek(start_pos);

	while (file.pos() < end_pos)
	{
		bool read_error = false;
		auto entry = iso_read_directory_entry(file, read_error, use_ucs2_decoding);
		if (read_error || file.pos() > end_pos)
		{
			return false;
		}

		if (!entry)
		{
			const u64 new_sector = (file.pos() / ISO_SECTOR_SIZE) + 1;

			file.seek(new_sector * ISO_SECTOR_SIZE);
			continue;
		}

		bool extent_added = false;

		// Find previous extent and merge into it, otherwise we push this node's index
		for (usz index : multi_extent_node_indices)
		{
			auto& selected_node = ::at32(node.children, index);

			if (selected_node->metadata.name == entry->name)
			{
				// Merge into selected_node
				selected_node->metadata.extents.push_back(::at32(entry->extents, 0));

				extent_added = true;
				break;
			}
		}

		if (extent_added)
		{
			continue;
		}

		if (entry->has_multiple_extents)
		{
			// Haven't pushed entry to node.children yet so node.children::size() == entry_index
			multi_extent_node_indices.push_back(node.children.size());
		}

		node.children.push_back(std::make_unique<iso_fs_node>(iso_fs_node{
			.metadata = std::move(*entry)
		}));
	}

	for (auto& child_node : node.children)
	{
		if (child_node->metadata.name != "." && child_node->metadata.name != "..")
		{
			if (!iso_form_hierarchy(file, *child_node, use_ucs2_decoding, node_path))
			{
				return false;
			}
		}
	}

	return true;
}

u64 iso_fs_metadata::size() const
{
	u64 total_size = 0;

	for (const auto& extent : extents)
	{
		total_size += extent.size;
	}

	return total_size;
}

iso_archive::iso_archive(const std::string& path)
{
	m_path = path;

	// "m_path" is updated with the raw device path in case "path" points to a BD drive
	fs::get_optical_raw_device(path, &m_path);

	// NOTE: the file is opened once here and then handed over to the parsing below. Recognizing the ISO through its
	//       path (i.e. "is_iso_file(m_path)") would open it and read its volume descriptor a second time, which is a
	//       physical read when the path points to an optical drive
	auto file = std::make_unique<iso_file>(m_path);

	if (!is_iso_file(*file))
	{
#ifdef RPCS3_PLATFORM_PS5
		// What it is instead, for the log: its first bytes and those at 32 KiB ("BEA01": an image with a UDF file system alone). Images named
		// after two PS3 games are among them (1.0: twelve consoles). (AI-assisted)
		std::array<u8, 8> first{};
		std::array<u8, 8> volume{};

		if (*file)
		{
			file->read_at(0, first.data(), first.size());
			file->read_at(ISO_DESCRIPTORS_OFFSET, volume.data(), volume.size());
		}

		iso_log.error("iso_archive: Failed to recognize ISO file: '%s' (%llu bytes; it starts with %s, at 32 KiB with %s)", path, *file ? file->size() : 0,
			fmt::buf_to_hexstring(first.data(), first.size()), fmt::buf_to_hexstring(volume.data(), volume.size()));
#else
		iso_log.error("iso_archive: Failed to recognize ISO file: '%s'", path);
#endif
		invalidate();
		return;
	}

	// NOTE: "is_iso_file()" reads through "read_at()", which does not move the position, so the file is still at its
	//       beginning here
	fs::file iso_file(std::move(file));

	u8 descriptor_type = -2;
	bool use_ucs2_decoding = false;

	// Skip the system area: scanning it sector by sector would read 16 sectors (a physical read each, on an optical
	// drive) only to find boot data, which could even be mistaken for a volume descriptor.
	// NOTE: "is_iso_file()" above already verified the standard identifier is right here
	iso_file.seek(ISO_DESCRIPTORS_OFFSET);

	do
	{
		const auto descriptor_start = iso_file.pos();

		if (!iso_file.read(descriptor_type))
		{
			iso_log.error("iso_archive: Failed to read volume descriptor: '%s'", path);
			invalidate();
			return;
		}

		// 1 = primary vol descriptor, 2 = joliet SVD
		if (descriptor_type == 1 || descriptor_type == 2)
		{
			use_ucs2_decoding = descriptor_type == 2;

			// Skip the rest of descriptor's data
			iso_file.seek(155, fs::seek_cur);

			bool read_error = false;
			const auto node = iso_read_directory_entry(iso_file, read_error, use_ucs2_decoding);
			if (read_error)
			{
				iso_log.error("iso_archive: Failed to read root directory record: '%s'", path);
				invalidate();
				return;
			}

			if (node)
			{
				m_root = iso_fs_node
				{
					.metadata = node.value()
				};
			}
		}

		iso_file.seek(descriptor_start + ISO_SECTOR_SIZE);
	}
	while (descriptor_type != 255 && iso_file.pos() < iso_file.size());

	if (descriptor_type != 255)
	{
		iso_log.error("iso_archive: Corrupt ISO file '%s': Volume Descriptor Set Terminator not found", path);
		invalidate();
		return;
	}

	if (!iso_form_hierarchy(iso_file, m_root, use_ucs2_decoding))
	{
		iso_log.error("iso_archive: Corrupt ISO file '%s': Failed to form hierarchy", path);
		invalidate();
		return;
	}

	// Only when the archive object is fully set, we can finally initialize the decryption object needing the archive object
	m_dec = std::make_shared<iso_file_decryption>();

	if (!m_dec->init(m_path, this))
	{
		iso_log.error("iso_archive: Corrupt ISO file '%s': Decryption failed", path);
		invalidate();
		return;
	}
}

iso_fs_node* iso_archive::retrieve(const std::string& path)
{
	if (path.empty() || !is_valid())
	{
		return nullptr;
	}

	const std::string_view path_sv = path;

	usz start = 0;
	usz end = path_sv.find_first_of(fs::delim);

	std::stack<iso_fs_node*> search_stack;

	search_stack.push(&m_root);

	do
	{
		if (search_stack.empty())
		{
			return nullptr;
		}

		const auto* top_entry = search_stack.top();

		if (end == umax)
		{
			end = path.size();
		}

		const std::string_view path_component = path_sv.substr(start, end - start);

		bool found = false;

		if (path_component == ".")
		{
			found = true;
		}
		else if (path_component == "..")
		{
			search_stack.pop();

			found = true;
		}
		else
		{
			for (const auto& entry : top_entry->children)
			{
				if (entry->metadata.name == path_component)
				{
					search_stack.push(entry.get());

					found = true;
					break;
				}
			}
		}

		if (!found)
		{
			return nullptr;
		}

		start = end + 1;
		end = path_sv.find_first_of(fs::delim, start);
	}
	while (start < path.size());

	if (search_stack.empty())
	{
		return nullptr;
	}

	return search_stack.top();
}

void iso_archive::invalidate()
{
	m_root = {};
	m_dec.reset();
}

bool iso_archive::is_valid() const
{
	return !m_root.metadata.name.empty();
}

bool iso_archive::exists(const std::string& path)
{
	return retrieve(path) != nullptr;
}

bool iso_archive::is_file(const std::string& path)
{
	const auto file_node = retrieve(path);

	if (!file_node)
	{
		return false;
	}

	return !file_node->metadata.is_directory;
}

std::unique_ptr<fs::file_base> iso_archive::get_iso_file(const std::string& path, bs_t<fs::open_mode> mode, const iso_fs_node& node)
{
	if (!is_valid())
	{
		return nullptr;
	}

	std::unique_ptr<iso_file> file;

	if (m_dec->get_enc_type() == iso_encryption_type::NONE)
	{
		file = std::make_unique<iso_file>(path, mode, node);
	}
	else
	{
		file = std::make_unique<iso_file_encrypted>(path, mode, node, m_dec);
	}

	// The image could not be opened (out of descriptors: errno 24): an error for the caller (sys_fs_open answers CELL_EMFILE/CELL_EIO)
	// instead of a file whose first read stops the game with "Null object".
	if (!*file)
	{
		return nullptr;
	}

	return file;
}

std::unique_ptr<fs::file_base> iso_archive::open(const std::string& path)
{
	const auto node = retrieve(path);

	if (!node)
	{
		fs::g_tls_error = fs::error::noent;
		return nullptr;
	}

	return get_iso_file(m_path, fs::read, *node);
}

psf::registry iso_archive::open_psf(const std::string& path)
{
	const auto node = retrieve(path);

	if (!node)
	{
		return psf::registry();
	}

	const fs::file psf_file(get_iso_file(m_path, fs::read, *node));

	return psf::load_object(psf_file, path);
}

iso_file::iso_file(const std::string& path, bs_t<fs::open_mode> mode)
{
	m_file = fs::file(path, mode);

	if (!m_file)
	{
		// Should never happen... TODO: throw something?
		iso_log.error("iso_file: Failed to open file: '%s'", path);
		return;
	}

	m_meta.name = path;
	m_meta.extents.push_back({0, m_file.size()});

	m_file.seek(m_meta.extents[0].start * ISO_SECTOR_SIZE);

	m_raw_device = fs::is_optical_raw_device(path);
}

iso_file::iso_file(const std::string& path, bs_t<fs::open_mode> mode, const iso_fs_node& node)
	: m_meta(node.metadata)
{
	m_file = open_iso_image(path, mode);

	if (!m_file)
	{
		// Should never happen... TODO: throw something?
		iso_log.error("iso_file: Failed to open file: '%s'", path);
		return;
	}

	m_file.seek(::at32(m_meta.extents, 0).start * ISO_SECTOR_SIZE);

	m_raw_device = fs::is_optical_raw_device(path);
}

fs::stat_t iso_file::get_stat()
{
	return fs::stat_t
	{
		.is_directory = false,
		.is_symlink = false,
		.is_writable = false,
		.size = size(),
		.atime = m_meta.time,
		.mtime = m_meta.time,
		.ctime = m_meta.time
	};
}

bool iso_file::trunc(u64 /*length*/)
{
	fs::g_tls_error = fs::error::readonly;
	return false;
}

std::pair<u64, iso_extent_info> iso_file::get_extent_pos(u64 pos) const
{
	ensure(!m_meta.extents.empty());

	auto it = m_meta.extents.begin();

	while (pos >= it->size && it != m_meta.extents.end() - 1)
	{
		pos -= it->size;

		it++;
	}

	return {pos, *it};
}

u64 iso_file::local_extent_remaining(u64 pos) const
{
	const auto [local_pos, extent] = get_extent_pos(pos);

	return local_pos < extent.size ? extent.size - local_pos : 0;
}

u64 iso_file::local_extent_size(u64 pos) const
{
	return get_extent_pos(pos).second.size;
}

// Assumed valid and in bounds
u64 iso_file::file_offset(u64 pos) const
{
	const auto [local_pos, extent] = get_extent_pos(pos);

	return (extent.start * ISO_SECTOR_SIZE) + local_pos;
}

u64 iso_file::read(void* buffer, u64 size)
{
	const auto r = read_at(m_pos, buffer, size);

	m_pos += r;
	return r;
}

u64 iso_file::read_at(u64 offset, void* buffer, u64 size)
{
	u64 max_size = std::min(size, local_extent_remaining(offset));

	if (max_size == 0)
	{
		return 0;
	}

	const u64 total_size = this->size();
	const u64 archive_first_offset = file_offset(offset);

	// If it's not a raw device
	if (!m_raw_device)
	{
		u64 total_read = m_file.read_at(archive_first_offset, buffer, max_size);

		if (total_read != max_size)
		{
			iso_log.error("read_at: %s: Error reading from file - O: %llu (%llu), S: %llu/%llu (%llu), TR: %llu", m_meta.name,
				offset, archive_first_offset, max_size, size, total_size, total_read);
			log_image_cut_short(m_file, m_meta.name, archive_first_offset, max_size);

			return 0;
		}

		// If present, read the remaining chunk of data on next extent
		if (size > max_size && (offset + max_size) < total_size)
		{
			iso_log.warning("read_at: %s: Extent limit reached reading from file (%llu/%llu)", m_meta.name, max_size, size);
			max_size += read_at(offset + max_size, &reinterpret_cast<u8*>(buffer)[max_size], size - max_size);
		}

		return max_size;
	}

	// If it's a raw device

	// IMPORTANT NOTE:
	//
	// For a raw device, we must use a support buffer aligned (probably enough on multiple of 4), otherwise any read from file will fail.
	// For that reason, we don't use directly "buffer" (not guaranteeing any alignment)
	//
	//                                                ----------------------------------------------------------------------
	//                           file on ISO archive: |     '                                           '                  |
	//                                                ----------------------------------------------------------------------
	//                                                      '                                           '
	//                                                      ---------------------------------------------
	//                                              buffer: |                                           |
	//                                                      ---------------------------------------------
	//                                                      '     '                                   ' '
	//                        -------------------------------------------------------------------------------------------------------------------------------------
	//           ISO archive: | sec 0     | sec 1     |xxxxx######'###########'###########'###########'##xxxxxxxxx|           | ...       | sec n-1   | sec n     |
	//                        -------------------------------------------------------------------------------------------------------------------------------------
	//                                                '           '                                   '           '
	//                                                | first sec |           inner sec(s)            | last sec  |

	const u64 archive_last_offset = archive_first_offset + max_size - 1;
	iso_sector first_sec, last_sec;
	void* aligned_buf = get_aligned_buf(); // thread-safe buffer

	first_sec.lba_address = (archive_first_offset / ISO_SECTOR_SIZE) * ISO_SECTOR_SIZE;
	first_sec.offset = archive_first_offset % ISO_SECTOR_SIZE;
	first_sec.size = first_sec.offset + max_size <= ISO_SECTOR_SIZE ? max_size : ISO_SECTOR_SIZE - first_sec.offset;

	last_sec.lba_address = last_sec.address_aligned = (archive_last_offset / ISO_SECTOR_SIZE) * ISO_SECTOR_SIZE;
	// last_sec.offset = last_sec.offset_aligned = 0; // Always 0 so no need to set and use those attributes
	last_sec.size = (archive_last_offset % ISO_SECTOR_SIZE) + 1;

	//
	// First sector
	//

	u64 total_read = m_file.read_at(first_sec.lba_address, aligned_buf, ISO_SECTOR_SIZE);

	std::memcpy(buffer, &reinterpret_cast<u8*>(aligned_buf)[first_sec.offset], first_sec.size);

	const u64 sector_count = (last_sec.lba_address - first_sec.lba_address) / ISO_SECTOR_SIZE + 1;

	if (sector_count < 2) // If no more sector(s)
	{
		if (total_read != ISO_SECTOR_SIZE)
		{
			iso_log.error("read_at: %s: Error reading from file - O: %llu (%llu), S: %llu/%llu/%llu (%llu), TR: %llu", m_meta.name,
				offset, first_sec.lba_address, ISO_SECTOR_SIZE, max_size, size, total_size, total_read);

			return 0;
		}

		// If present, read the remaining chunk of data on next extent
		if (size > max_size && (offset + max_size) < total_size)
		{
			iso_log.warning("read_at: %s: Extent limit reached reading from file (%llu/%llu)", m_meta.name, max_size, size);
			max_size += read_at(offset + max_size, &reinterpret_cast<u8*>(buffer)[max_size], size - max_size);
		}

		return max_size;
	}

	//
	// Inner sector(s), if any
	//

	if (sector_count > 2) // If inner sector(s) are present
	{
		const u64 inner_sector_size = (sector_count - 2) * ISO_SECTOR_SIZE;

		for (u64 sector_offset = 0; sector_offset < inner_sector_size;)
		{
			const u64 block_size = std::min<u64>(inner_sector_size - sector_offset, ISO_RAW_READ_SIZE);

			total_read += m_file.read_at(first_sec.lba_address + ISO_SECTOR_SIZE + sector_offset, aligned_buf, block_size);

			std::memcpy(&reinterpret_cast<u8*>(buffer)[first_sec.size + sector_offset], aligned_buf, block_size);

			sector_offset += block_size;
		}
	}

	//
	// Last sector
	//

	total_read += m_file.read_at(last_sec.address_aligned, aligned_buf, ISO_SECTOR_SIZE);

	std::memcpy(&reinterpret_cast<u8*>(buffer)[max_size - last_sec.size], aligned_buf, last_sec.size);

	//
	// As last, check for an unlikely reading error
	//

	if (total_read != ISO_SECTOR_SIZE + ISO_SECTOR_SIZE + (sector_count - 2) * ISO_SECTOR_SIZE)
	{
		iso_log.error("read_at: %s: Error reading from file - O: %llu (%llu), S: %llu/%llu/%llu (%llu), TR: %llu/%llu", m_meta.name,
			offset, first_sec.lba_address, ISO_SECTOR_SIZE, max_size, size, total_size,
			total_read,	ISO_SECTOR_SIZE + ISO_SECTOR_SIZE + (sector_count - 2) * ISO_SECTOR_SIZE);

		return 0;
	}

	// If present, read the remaining chunk of data on next extent
	if (size > max_size && (offset + max_size) < total_size)
	{
		iso_log.warning("read_at: %s: Extent limit reached reading from file (%llu/%llu)", m_meta.name, max_size, size);
		max_size += read_at(offset + max_size, &reinterpret_cast<u8*>(buffer)[max_size], size - max_size);
	}

	return max_size;
}

u64 iso_file::write(const void* /*buffer*/, u64 /*size*/)
{
	fs::g_tls_error = fs::error::readonly;
	return 0;
}

u64 iso_file::seek(s64 offset, fs::seek_mode whence)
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

	if (m_file.seek(file_offset(new_pos)) == umax)
	{
		return umax;
	}

	m_pos = new_pos;
	return m_pos;
}

u64 iso_file::size()
{
	u64 extent_sizes = 0;

	for (const auto& extent : m_meta.extents)
	{
		extent_sizes += extent.size;
	}

	return extent_sizes;
}

void iso_file::release()
{
	m_file.release();
}

bool iso_dir::read(fs::dir_entry& entry)
{
	if (m_pos < m_node.children.size())
	{
		const auto& selected = m_node.children[m_pos].get()->metadata;

		entry.name = selected.name;
		entry.atime = selected.time;
		entry.mtime = selected.time;
		entry.ctime = selected.time;
		entry.is_directory = selected.is_directory;
		entry.is_symlink = false;
		entry.is_writable = false;
		entry.size = selected.size();

		m_pos++;
		return true;
	}

	return false;
}

void iso_dir::rewind()
{
	m_pos = 0;
}

// Cuts the device prefix off a path the virtual file system handed down, leaving the part that names a node of
// the image
static std::string strip_device_prefix(std::string_view path, std::string_view fs_prefix)
{
	if (path.starts_with(fs_prefix))
	{
		path.remove_prefix(fs_prefix.size());
	}

	path = fmt::trim_sv(path, fs::delim);

	// The prefix on its own is the root of the image, the node retrieve() reaches through "."
	return path.empty() ? "."s : std::string{path};
}

bool iso_device::stat(const std::string& path, fs::stat_t& info)
{
	const std::string relative_path = strip_device_prefix(path, fs_prefix);

	const auto node = m_archive.retrieve(relative_path);

	if (!node)
	{
		fs::g_tls_error = fs::error::noent;
		return false;
	}

	const auto& meta = node->metadata;

	info = fs::stat_t
	{
		.is_directory = meta.is_directory,
		.is_symlink = false,
		.is_writable = false,
		.size = meta.size(),
		.atime = meta.time,
		.mtime = meta.time,
		.ctime = meta.time
	};

	return true;
}

bool iso_device::statfs(const std::string& path, fs::device_stat& info)
{
	const std::string relative_path = strip_device_prefix(path, fs_prefix);

	const auto node = m_archive.retrieve(relative_path);

	if (!node)
	{
		fs::g_tls_error = fs::error::noent;
		return false;
	}

	const u64 size = node->metadata.size();

	info = fs::device_stat
	{
		.block_size = size,
		.total_size = size,
		.total_free = 0,
		.avail_free = 0
	};

	return true;
}

std::unique_ptr<fs::file_base> iso_device::open(const std::string& path, bs_t<fs::open_mode> mode)
{
	const std::string relative_path = strip_device_prefix(path, fs_prefix);

	const auto node = m_archive.retrieve(relative_path);

	if (!node)
	{
		fs::g_tls_error = fs::error::noent;
		return nullptr;
	}

	if (node->metadata.is_directory)
	{
		fs::g_tls_error = fs::error::isdir;
		return nullptr;
	}

	return m_archive.get_iso_file(m_archive.path(), mode, *node);
}

std::unique_ptr<fs::dir_base> iso_device::open_dir(const std::string& path)
{
	const std::string relative_path = strip_device_prefix(path, fs_prefix);

	const auto node = m_archive.retrieve(relative_path);

	if (!node)
	{
		fs::g_tls_error = fs::error::noent;
		return nullptr;
	}

	if (!node->metadata.is_directory)
	{
		// fs::dir::open -> ::readdir should return ENOTDIR when path is pointing to a file instead of a folder.
		fs::g_tls_error = fs::error::notdir;
		return nullptr;
	}

	return std::make_unique<iso_dir>(*node);
}

void load_iso(const std::string& path)
{
	sys_log.notice("Loading ISO '%s'", path);

	// RPCS3-PS5 (PS5SX3 TB19): the device manager only adds a device whose name is free (fs::device_manager::set_device: try_emplace),
	// so an image still loaded made this one a no-op and /dev_bdvd went on reading the earlier image. That happened after a game that
	// exitspawned (a disc game's installer -> its game, Dragon Age: Origins' eclipse.self): exitspawn sets continuous mode, which only
	// RPCS3's Qt window resets, so Kill() then kept the image loaded, and the next game the launcher started (The Darkness) booted as
	// Dragon Age (BLUS30649) from Dragon Age's image. The image asked for replaces any other.
	if (fs::set_virtual_device("iso_overlay_fs_dev", stx::shared_ptr<iso_device>()))
	{
		sys_log.warning("Load ISO: an earlier image was still loaded; it is replaced by '%s'", path);
	}

	fs::set_virtual_device("iso_overlay_fs_dev", stx::make_shared<iso_device>(path));

	vfs::mount("/dev_bdvd/"sv, iso_device::virtual_device_name + "/");
}

void unload_iso()
{
	sys_log.notice("Unloading ISO");

	fs::set_virtual_device("iso_overlay_fs_dev", stx::shared_ptr<iso_device>());
}
