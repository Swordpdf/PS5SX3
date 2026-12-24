// PS5SX3 TB16.4 (AI-assisted): RPCS3's emulated Skylanders portal (Emu/Io/Skylander.h, g_skyportal) with figure files, without Qt.
//
// When no real portal is there (ps5_usb_portal.h), sys_usbd gives a Skylanders game RPCS3's emulated one, as the desktop build does. On
// the desktop its figures are placed with the Skylanders Manager (rpcs3qt/skylander_dialog.cpp); here the in-game menu's Skylanders
// Portal page (video/ps5_skylanders_page.h) does what that dialog does: eight slots, a figure file loaded into one (it goes on the
// portal; a figure already in the slot is lifted first), or lifted off. A figure's file is opened for reading and writing and kept open
// while it is on the portal: the game writes the figure's progress into it, as on a real figure.
//
// Figure files: the 1 KiB dumps RPCS3 takes (.sky, .bin, .dmp, .dump), in
//   <root>/skylanders/                 (the PS5SX3 folder: ps5::paths::root())
//   <drive>/skylanders/, <drive>/PS5SX3/skylanders/   on a USB drive or extended storage (/mnt/usb0 .. usb7, ext0, ext1)
// and one folder level below them (a folder per game or per element is fine).
//
// [SKY] lines in boot.log: which portal the game has, each figure placed (file, id, variant, the portal's slot) or lifted, and what
// went wrong.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ps5::input::skylanders
{
	constexpr int slot_count = 8;

	enum class portal_kind : uint8_t
	{
		none,     // the game has no Skylanders portal (not a toy game, or sys_usbd not started yet)
		emulated, // RPCS3's: figures from files
		real,     // a real one passed through: figures on it
	};

	// sys_usbd says what the game has (at its start; when a real portal comes or goes). `real_name`: its node or route.
	void set_portal(portal_kind k, const std::string& real_name = {});
	portal_kind portal();
	std::string real_portal_name();

	// The folders figure files are looked for in (the ones that are there), and the first one (<root>/skylanders/, made when missing,
	// so a person finds it over FTP).
	std::vector<std::string> folders();
	std::string main_folder();

	struct figure_file
	{
		std::string path;   // the whole path
		std::string label;  // its name without the extension: "Spyro"
		std::string where;  // the folder it is in: "/data/homebrew/PPSA99303/rpcs3/skylanders/Giants"
	};

	// Every figure file there is now, in name order.
	std::vector<figure_file> files();

	struct slot
	{
		bool used = false;
		std::string path, label;
		uint16_t id = 0, var = 0;
		bool read_only = false; // opened for reading only: the game's writes to the figure are not kept
	};

	slot get(int ui_slot);
	int placed();

	enum class result : uint8_t
	{
		ok,
		ok_read_only, // placed, but its file could only be opened for reading
		cannot_open,
		too_small,    // not a 1 KiB dump
		in_use,       // that file is already on the portal (in another slot)
		no_portal,    // the game has no emulated portal
	};

	// The file goes on the portal in that slot (what was there is lifted first).
	result place(int ui_slot, const std::string& path);

	// The slot's figure is lifted off the portal (false: there was none).
	bool remove(int ui_slot);
}
