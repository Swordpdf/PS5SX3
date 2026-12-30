#include "stdafx.h"
#include "Emu/VFS.h"
#include "Emu/System.h"
#include "TRP.h"
#include "Crypto/sha1.h"
#include "Utilities/StrUtil.h"

LOG_CHANNEL(trp_log, "Trophy");

static std::string get_entry_name(const TRPEntry& entry)
{
	const std::string_view name{entry.name, sizeof(entry.name)};
	return std::string{name.substr(0, name.find_first_of('\0'))};
}

TRPLoader::TRPLoader(const fs::file& f)
	: m_file(f)
{
}

bool TRPLoader::Install(std::string_view dest, bool /*show*/)
{
	if (!m_file)
	{
		fs::g_tls_error = fs::error::noent;
		return false;
	}

	fs::g_tls_error = {};

	const std::string local_path = vfs::get(dest);

	const std::string temp = fmt::format(u8"%s.＄temp＄%u", local_path, utils::get_unique_tsc());

	if (!fs::create_dir(temp))
	{
		trp_log.error("Failed to create temp dir: '%s' (error=%s)", temp, fs::g_tls_error);
		return false;
	}

	// Save TROPUSR.DAT
	if (!fs::copy_file(local_path + "/TROPUSR.DAT", temp + "/TROPUSR.DAT", false))
	{
		trp_log.error("Failed to copy TROPUSR.DAT from '%s' to '%s' (error=%s)", local_path, temp, fs::g_tls_error);
	}

	std::vector<char> buffer(65536);

	bool success = true;
	for (const TRPEntry& entry : m_entries)
	{
		m_file.seek(entry.offset);

		if (!m_file.read(buffer, entry.size))
		{
			trp_log.error("Failed to read TRPEntry at: offset=0x%x, size=0x%x", entry.offset, entry.size);
			continue; // ???
		}

		// Create the file in the temporary directory
		const std::string entry_name = get_entry_name(entry);
		const std::string filename = temp + '/' + vfs::escape(entry_name, true);

		if (!Emu.IsPathInsideDir(filename, temp, false))
		{
			trp_log.error("Error extracting %s from TRP: target path '%s' would be extracted outside of '%s'", entry_name, filename, temp);
			success = false;
			break;
		}

		success = fs::write_file<true>(filename, fs::create + fs::excl, buffer);
		if (!success)
		{
			trp_log.error("Failed to write file '%s' (error=%s)", filename, fs::g_tls_error);
			break;
		}
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3: the installed folder goes next, and the trophies earned so far with it when TROPUSR.DAT could not be copied above (the copy takes
	// two descriptors, and the console gives a title about 256): the file itself is moved then.
	if (const std::string usr = local_path + "/TROPUSR.DAT"; success && fs::is_file(usr) && !fs::is_file(temp + "/TROPUSR.DAT"))
	{
		success = fs::rename(usr, temp + "/TROPUSR.DAT", false);
		if (!success)
		{
			trp_log.error("Failed to move '%s' to '%s' (error=%s)", usr, temp, fs::g_tls_error);
		}
	}
#endif

	if (success)
	{
		success = fs::remove_all(local_path, true, true);

		if (success)
		{
			// Atomically create trophy data (overwrite existing data)
			success = fs::rename(temp, local_path, false);
			if (!success)
			{
				trp_log.error("Failed to move directory '%s' to '%s' (error=%s)", temp, local_path, fs::g_tls_error);
			}
		}
		else
		{
			trp_log.error("Failed to remove directory '%s' (error=%s)", local_path, fs::g_tls_error);
		}
	}

	if (!success)
	{
		// Remove temporary directory manually on failure (removed automatically on success)
		auto old_error = fs::g_tls_error;
		fs::remove_all(temp);
		fs::g_tls_error = old_error;
	}

	return success;
}

#ifdef RPCS3_PLATFORM_PS5
std::string TRPLoader::InstallKey() const
{
	// The pack's header (its size, file count and SHA-1), and the entries Install would write now: after the Remove/Rename for the
	// system language, so another language gives another key.
	std::string key = fmt::format("PS5SX3 trophy install 1: size %u, files %u, sha1 ", +m_header.trp_file_size, +m_header.trp_files_count);

	for (const unsigned char c : m_header.sha1)
	{
		fmt::append(key, "%02x", c);
	}

	u64 hash = 0xcbf29ce484222325ull; // FNV-1a

	const auto mix = [&hash](u8 byte)
	{
		hash = (hash ^ byte) * 0x100000001b3ull;
	};

	for (const TRPEntry& entry : m_entries)
	{
		for (const char c : get_entry_name(entry))
		{
			mix(static_cast<u8>(c));
		}

		mix(0);

		for (const u64 value : {u64{entry.offset}, u64{entry.size}})
		{
			for (u32 i = 0; i < 8; i++)
			{
				mix(static_cast<u8>(value >> (i * 8)));
			}
		}
	}

	fmt::append(key, ", entries %u %016x", m_entries.size(), hash);
	return key;
}
#endif

bool TRPLoader::LoadHeader(bool show)
{
	if (!m_file)
	{
		return false;
	}

	m_file.seek(0);

	if (!m_file.read(m_header))
	{
		return false;
	}

	if (m_header.trp_magic != 0xDCA24D00)
	{
		return false;
	}

	if (show)
	{
		trp_log.notice("TRP version: 0x%x", m_header.trp_version);
	}

	if (m_header.trp_version >= 2)
	{
		if (m_header.trp_file_size < sizeof(TRPHeader))
		{
			trp_log.error("Trophy file size too small (trp_file_size=%d, expected >= %d)", m_header.trp_file_size, sizeof(TRPHeader));
			return false;
		}

		std::vector<u8> file_contents;

		m_file.seek(0);
		if (!m_file.read(file_contents, m_header.trp_file_size))
		{
			trp_log.notice("Failed verifying checksum");
		}
		else
		{
			ensure(file_contents.size() >= sizeof(TRPHeader));
			ensure(file_contents.size() == m_header.trp_file_size);

			std::memset(&(reinterpret_cast<TRPHeader*>(file_contents.data()))->sha1, 0, 20);

			unsigned char hash[20];
			sha1(file_contents.data(), m_header.trp_file_size, hash);

			if (std::memcmp(hash, m_header.sha1, 20) != 0)
			{
				trp_log.error("Invalid checksum of TROPHY.TRP file");
				return false;
			}
		}

		m_file.seek(sizeof(m_header));
	}

	m_entries.clear();

	if (!m_file.read(m_entries, m_header.trp_files_count))
	{
		return false;
	}

	if (show)
	{
		for (const auto& entry : m_entries)
		{
			trp_log.notice("TRP entry #%u: %s", &entry - m_entries.data(), get_entry_name(entry));
		}
	}

	return true;
}

u64 TRPLoader::GetRequiredSpace() const
{
	const u64 file_size = m_header.trp_file_size;
	const u64 file_element_size = u64{1} * m_header.trp_files_count * m_header.trp_element_size;

	return file_size - sizeof(m_header) - file_element_size;
}

bool TRPLoader::ContainsEntry(std::string_view filename)
{
	if (filename.size() >= sizeof(TRPEntry::name))
	{
		return false;
	}

	for (const TRPEntry& entry : m_entries)
	{
		if (get_entry_name(entry) == filename)
		{
			return true;
		}
	}
	return false;
}

void TRPLoader::RemoveEntry(std::string_view filename)
{
	if (filename.size() >= sizeof(TRPEntry::name))
	{
		return;
	}

	std::vector<TRPEntry>::iterator i = m_entries.begin();
	while (i != m_entries.end())
	{
		if (get_entry_name(*i) == filename)
		{
			i = m_entries.erase(i);
		}
		else
		{
			i++;
		}
	}
}

void TRPLoader::RenameEntry(std::string_view oldname, std::string_view newname)
{
	if (oldname.size() >= sizeof(TRPEntry::name) || newname.size() >= sizeof(TRPEntry::name))
	{
		return;
	}

	for (TRPEntry& entry : m_entries)
	{
		if (get_entry_name(entry) == oldname)
		{
			strcpy_trunc(entry.name, newname);
		}
	}
}
