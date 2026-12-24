// PS5SX3 TB16.4 (AI-assisted): RPCS3's emulated Skylanders portal with figure files, without Qt (see ps5_skylanders.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/input/ps5_skylanders.h"
#include "ps5/input/ps5_toy_portal.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/Io/Skylander.h"
#include "Utilities/File.h"

#include <algorithm>
#include <dirent.h>
#include <mutex>
#include <sys/stat.h>

namespace ps5::input::skylanders
{
namespace
{
	constexpr const char* area = "SKY";

	std::mutex s_lock;
	portal_kind s_portal = portal_kind::none;
	std::string s_real_name;

	struct slot_entry
	{
		slot info;
		u8 portal_slot = 0;
	};
	slot_entry s_slots[slot_count];

	bool is_dir(const std::string& p)
	{
		struct stat st;
		return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
	}

	std::string trim_slash(std::string p)
	{
		while (p.size() > 1 && p.back() == '/')
			p.pop_back();
		return p;
	}

	// The files of one folder (and of its folders, one level down).
	void list(const std::string& dir, int depth, std::vector<figure_file>& out)
	{
		DIR* d = opendir(dir.c_str());
		if (!d)
			return;
		std::vector<std::string> subdirs;
		while (dirent* e = readdir(d))
		{
			const std::string n = e->d_name;
			if (n.empty() || n[0] == '.')
				continue;
			const std::string p = dir + "/" + n;
			struct stat st;
			if (stat(p.c_str(), &st) != 0)
				continue;
			if (S_ISDIR(st.st_mode))
			{
				if (depth > 0)
					subdirs.push_back(p);
				continue;
			}
			if (!S_ISREG(st.st_mode) || !toys::figure_file_name(n) || static_cast<u64>(st.st_size) < toys::sky_figure_size)
				continue;
			out.push_back({p, toys::figure_label(n), dir});
			if (out.size() >= 2000)
				break;
		}
		closedir(d);
		for (const std::string& s : subdirs)
			list(s, depth - 1, out);
	}
}

void set_portal(portal_kind k, const std::string& real_name)
{
	// The figures' folder is made as the emulated portal first comes, so it is there to be filled over FTP.
	static bool s_folder_made = false;
	if (k == portal_kind::emulated && !s_folder_made)
	{
		s_folder_made = true;
		folders();
	}

	std::lock_guard lock(s_lock);
	if (s_portal != k || s_real_name != real_name)
		ps5::log::info(area, "the game's Skylanders portal: %s%s%s", k == portal_kind::real ? "a real one (" : k == portal_kind::emulated ? "RPCS3's emulated one (figures from files in the in-game menu)" : "none",
			k == portal_kind::real ? real_name.c_str() : "", k == portal_kind::real ? ")" : "");
	s_portal = k;
	s_real_name = real_name;
}

portal_kind portal()
{
	std::lock_guard lock(s_lock);
	return s_portal;
}

std::string real_portal_name()
{
	std::lock_guard lock(s_lock);
	return s_real_name;
}

std::string main_folder()
{
	return trim_slash(ps5::paths::root()) + "/skylanders";
}

std::vector<std::string> folders()
{
	std::vector<std::string> out;
	const std::string main = main_folder();
	if (!is_dir(main))
	{
		if (fs::create_path(main))
			ps5::log::info(area, "%s: made (put figure files here)", main.c_str());
	}
	if (is_dir(main))
		out.push_back(main);
	for (const std::string& drive : ps5::paths::detail::drive_list())
	{
		for (const std::string& p : {trim_slash(drive) + "/skylanders", trim_slash(drive) + "/PS5SX3/skylanders"})
		{
			if (std::find(out.begin(), out.end(), p) == out.end() && is_dir(p))
				out.push_back(p);
		}
	}
	return out;
}

std::vector<figure_file> files()
{
	std::vector<figure_file> out;
	const std::vector<std::string> dirs = folders();
	for (const std::string& d : dirs)
		list(d, 1, out);
	std::stable_sort(out.begin(), out.end(), [](const figure_file& a, const figure_file& b) { return toys::name_before(a.label, b.label); });
	std::string where;
	for (const std::string& d : dirs)
		where += " " + d;
	ps5::log::info(area, "figure files: %zu in%s", out.size(), where.empty() ? " (no folder)" : where.c_str());
	return out;
}

slot get(int ui_slot)
{
	if (ui_slot < 0 || ui_slot >= slot_count)
		return {};
	std::lock_guard lock(s_lock);
	return s_slots[ui_slot].info;
}

int placed()
{
	std::lock_guard lock(s_lock);
	return static_cast<int>(std::count_if(std::begin(s_slots), std::end(s_slots), [](const slot_entry& s) { return s.info.used; }));
}

bool remove(int ui_slot)
{
	if (ui_slot < 0 || ui_slot >= slot_count)
		return false;
	std::lock_guard lock(s_lock);
	slot_entry& s = s_slots[ui_slot];
	if (!s.info.used)
		return false;
	g_skyportal.remove_skylander(s.portal_slot);
	ps5::log::info(area, "slot %d: %s lifted off the portal (its slot %u)", ui_slot + 1, s.info.label.c_str(), s.portal_slot);
	s = slot_entry();
	return true;
}

result place(int ui_slot, const std::string& path)
{
	if (ui_slot < 0 || ui_slot >= slot_count)
		return result::cannot_open;
	if (portal() != portal_kind::emulated)
	{
		ps5::log::info(area, "slot %d: %s not placed: the game has no emulated portal", ui_slot + 1, path.c_str());
		return result::no_portal;
	}
	{
		std::lock_guard lock(s_lock);
		for (int i = 0; i < slot_count; i++)
		{
			if (i != ui_slot && s_slots[i].info.used && s_slots[i].info.path == path)
			{
				ps5::log::info(area, "slot %d: %s not placed: already on the portal in slot %d", ui_slot + 1, path.c_str(), i + 1);
				return result::in_use;
			}
		}
	}
	// The slot's own figure first (placing the same file again opens it again).
	remove(ui_slot);

	// RPCS3's dialog opens it for reading and writing, locked; a file that cannot be locked or written (a read-only drive) still goes on.
	bool read_only = false;
	fs::file f(path, fs::read + fs::write + fs::lock);
	if (!f)
		f.open(path, fs::read + fs::write);
	if (!f)
	{
		f.open(path, fs::read);
		read_only = !!f;
	}
	if (!f)
	{
		ps5::log::info(area, "slot %d: %s: cannot be opened (%s)", ui_slot + 1, path.c_str(), fs::g_tls_error == fs::error::ok ? "?" : fmt::format("%s", fs::g_tls_error).c_str());
		return result::cannot_open;
	}
	std::array<u8, 0x40 * 0x10> data{};
	if (f.read(data.data(), data.size()) != data.size())
	{
		ps5::log::info(area, "slot %d: %s: shorter than a figure (%zu bytes)", ui_slot + 1, path.c_str(), data.size());
		return result::too_small;
	}
	u16 id = 0, var = 0;
	toys::sky_figure_ids(data.data(), data.size(), id, var);

	std::lock_guard lock(s_lock);
	slot_entry& s = s_slots[ui_slot];
	s.portal_slot = g_skyportal.load_skylander(data, std::move(f));
	s.info.used = true;
	s.info.path = path;
	const size_t cut = path.find_last_of('/');
	s.info.label = toys::figure_label(cut == std::string::npos ? path : path.substr(cut + 1));
	s.info.id = id;
	s.info.var = var;
	s.info.read_only = read_only;
	ps5::log::info(area, "slot %d: %s placed on the portal (its slot %u), figure id %u variant %u%s", ui_slot + 1, path.c_str(), s.portal_slot, id, var,
		read_only ? "; read only: the game's changes to it are not kept" : "");
	return read_only ? result::ok_read_only : result::ok;
}
}
