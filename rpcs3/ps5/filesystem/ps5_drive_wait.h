// PS5SX3 (AI-assisted, 2026-12-31): the USB drive of a running game went away: how long a read waits for it, what the player is told, and what the log
// keeps. For the files of a game's folder (ps5_pooled_file.h) and for a disc image (Loader/ISO.cpp).
//
// 1.0: 42 reports of 38 consoles, 16 from a folder and 26 from an image. A folder's read was tried again for 30 s, an image's once; neither ever helped,
// the picture stood still, and nobody was told why. 13 of the drives were connected again 42 s to 28 min after the first failed read, 6 of them within 4
// minutes. In the menu, where no game has files open on it, a lost drive was back under its old name after 90 s in the middle case (41 returns), but not
// after rest mode (0 of 4). Whether it comes back while a game runs is not known: where() puts that into the log.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/logging/ps5_log.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <string>

#include <sys/stat.h>

namespace ps5::drivewait
{
	constexpr std::chrono::seconds c_away{300};   // the path does not open: the drive is not there
	constexpr std::chrono::seconds c_no_read{30}; // it opens (again), and still nothing can be read
	constexpr double c_tell_after = 3;            // seconds: a short hiccup is nobody's business

	// The emulator's part (set in Emu/Cell/lv2/sys_fs.cpp); a host test has its own.
	struct hooks
	{
		bool (*stopping)() = [] { return false; };      // the game is being stopped: nobody needs the bytes any more
		bool (*may_wait)() = [] { return true; };       // the calling thread is the game's own, or no game runs yet
		void (*tell)(const char*) = [](const char*) {}; // a notification
	};

	inline constinit hooks g_hooks;
	inline constinit std::atomic<bool> g_lost = false;     // the player was told, and the drive is not back
	inline constinit std::atomic<bool> g_given_up = false; // a wait was for nothing: the next ones are short, until a read works

	// "/mnt/usb0" of a path on it: a drive that can be unplugged. Empty for any other place.
	inline std::string drive_of(const std::string& path)
	{
		const size_t end = path.find('/', 5);
		return end != std::string::npos && (path.starts_with("/mnt/usb") || path.starts_with("/mnt/ext0/")) ? path.substr(0, end) : std::string();
	}

	inline int errno_of(const std::string& path)
	{
		struct ::stat st{};
		return ::stat(path.c_str(), &st) == 0 ? 0 : errno;
	}

	// For the log: what the drive's own folder answers now (errno 0: it is there), and whether the file is there under another drive's name.
	inline std::string where(const std::string& path)
	{
		const std::string own = drive_of(path);

		if (own.empty())
		{
			return "not on a USB drive";
		}

		std::string text = own + " errno " + std::to_string(errno_of(own));

		for (const char* name : {"usb0", "usb1", "usb2", "usb3", "usb4", "usb5", "usb6", "usb7", "ext0", "ext1"})
		{
			const std::string drive = std::string("/mnt/") + name;

			if (drive != own && !errno_of(drive + path.substr(own.size())))
			{
				text += ", a file of this name is on " + drive;
			}
		}

		return text;
	}

	// One read's wait.
	class notice
	{
	public:
		double seconds() const
		{
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - m_start).count();
		}

		// Whether one more try makes sense. `opened`: the path opened at the last one, and still nothing could be read.
		bool goes_on(bool opened)
		{
			const double s = seconds();

			if (opened && !m_opened)
			{
				m_back = s;
			}

			m_opened = opened;
			return opened ? s - m_back < c_no_read.count() : s < (g_given_up ? c_no_read : c_away).count();
		}

		// Before each pause.
		void tick(const std::string& path)
		{
			const double s = seconds();

			if (s < m_next)
			{
				return;
			}

			m_next = s + 30;
			const int err = errno_of(path);
			ps5::log::warning("FS", "%s: nothing read for %.0f s: it answers errno %d now; %s", path.c_str(), s, err, where(path).c_str());

			// (one that is there and does not read is a damaged file or drive: plugging it in again is no advice for that)
			if (err && !drive_of(path).empty() && !g_lost.exchange(true))
			{
				g_hooks.tell("PS5SX3: the USB drive with this game does not answer. Connect it again. If the picture stays still, close the game and start it again.");
			}
		}

		// The read worked.
		static void back()
		{
			g_given_up = false;

			if (g_lost.exchange(false))
			{
				g_hooks.tell("PS5SX3: the USB drive is back, the game goes on.");
			}
		}

	private:
		const std::chrono::steady_clock::time_point m_start = std::chrono::steady_clock::now();
		double m_next = c_tell_after;
		double m_back = 0; // when the path began to open again
		bool m_opened = true;
	};

	// The launcher, before a game.
	inline void begin()
	{
		g_lost = false;
		g_given_up = false;
	}

	// The launcher, after it: what its shelf says (one of the menu's texts), or nothing.
	inline std::string failure_text()
	{
		return g_lost ? "The USB drive with this game did not answer any more. Check its plug and cable, and close the game before rest mode." : "";
	}
}
