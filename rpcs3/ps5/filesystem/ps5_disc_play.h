// RPCS3-PS5 (PS5SX3 TB15): a PS3 game played from the disc in the drive, without copying it first.
//
// The title does not read the drive itself: the PS5's mount of a PS3 disc (/mnt/disc) shows an encrypted disc's files encrypted and reads
// at ~5 MB/s, and whether the title's sandbox can open the disc's device (/dev/cd0) at all is not known (begin() logs whether the title
// sees it; it opens nothing). The PS5SX3 Helper (rpcs3/ps5/helper: a system process) reads the device at the drive's 15-34 MB/s (the
// 2026-10-22 probe, helpers 9-10's copies). So the helper's disc read service (rpcs3/ps5/helper/disc_play.h, 127.0.0.1:9072, helper version 12) serves the disc's
// sectors, decrypted with the person's disc key, and this file makes them a disc image: a file of a virtual device of Utilities/File.h's
// ("/vfsv0_ps5sx3_disc_play_drive_dev/<ID>.iso") that RPCS3's Loader/ISO.cpp opens as it opens any .iso (Emu.BootGame -> load_iso ->
// /dev_bdvd). The image is the decrypted disc, so RPCS3 reads it as a plain image (it finds no key next to it, and needs none).
//
// The reads: in blocks of 1 MiB (the helper reads the drive so, and keeps up to 256 MiB of the disc and reads ahead when a game reads on),
// with 32 MiB of the latest blocks kept here too, so a game's small reads (a few KiB each) do not each go to the helper. Up to 4
// connections at once (a game reads from several threads). A read that fails for good (the disc taken out, a part of it that does not read,
// the helper gone) is a read error for the game, and the game is stopped (should_stop(), which the launcher's leave check asks) with a
// message (failure_text()); every wait is bounded (30 s for one block).
//
// Logs: [DISCPLAY] lines (when the game starts: the disc; every 60 s and at the end: reads, the cache's hits, the helper's own numbers, the
// time the game waited for the drive, seeks, errors). The session report gathers them (rpcs3/ps5/session_logger/lg_report.c).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <string_view>

namespace ps5::discplay
{
	// What the helper's disc-state.txt and logs/disc-launch.txt name as the game to start when it is played from the drive.
	inline constexpr std::string_view k_launch_name = "@disc";

	// The virtual device's own part of a path (fs::get_virtual_device: "/vfsv0_" + 22 characters + '_' + its name).
	inline constexpr std::string_view k_device_prefix = "/vfsv0_ps5sx3_disc_play_drive_dev";
	inline constexpr std::string_view k_device_key = "disc_play_drive_dev";

	// The helper's ports (rpcs3/ps5/helper/disc_play.h).
	inline constexpr u16 k_port = 9072;
	inline constexpr u16 k_spare_port = 9073;

	// The disc image's path for a game ("/vfsv0_ps5sx3_disc_play_drive_dev/BLUS30001.iso").
	std::string image_path(std::string_view title_id);
	bool is_image_path(std::string_view path);

	enum class failure
	{
		none,
		disc_out,    // the disc was taken out
		unreadable,  // a part of the disc did not read (scratched, dirty)
		other_disc,  // the helper serves another disc now (or none)
		helper_gone, // no answer from the helper
	};

	// Before the game: asks the helper for the disc (`title_id`: the one the shelf showed) and makes the image's device. False (with why,
	// for the log; the English text for the shelf in `notice`) when the helper does not serve that disc.
	bool begin(std::string_view title_id, std::string& why, std::string& notice);

	// After the game (or a boot that failed): the device goes, the connections close, the numbers go to the log.
	void end();

	// A read failed for good: the game is to stop (the launcher's leave check asks this).
	bool should_stop();
	failure last_failure();
	// What the shelf says after such a game (English, a text of the menu).
	std::string failure_text();

	// Tests: the port asked first (0: k_port), the cache's size in blocks (0: 32), and how long one block may take (0: 30 s).
	void set_test_options(u16 port, u32 cache_blocks, u32 timeout_ms);
}
