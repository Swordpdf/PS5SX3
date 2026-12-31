// PS5SX3: the console's exact firmware, for the logs. sceKernelGetSystemSwVersion, which the start-up log has always shown, gives a title
// a rounded number: 1.0's reports hold only x.09 and x.59, so 14.09 stands for more than one 14.x and a report could not show that PS5SX3
// ran on, say, 14.42. The kernel's own number (sysctl kern.sdk_version, 0x14420001 on 14.42: two digits a byte, the major version first) is
// exact. The PS5SX3 Helper logs the payload SDK's answer too (helper_ps5.c), so a report has a second source when a title gets none.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace ps5::console_fw
{
	// "14.42" of 0x1442xxxx; "" when the number is no version (a digit above 9, or no major version).
	inline std::string text(std::uint32_t version)
	{
		for (int shift = 16; shift < 32; shift += 4)
		{
			if (((version >> shift) & 0xf) > 9)
			{
				return {};
			}
		}

		if (version >> 24 == 0)
		{
			return {};
		}

		char out[16];
		std::snprintf(out, sizeof(out), "%x.%02x", version >> 24, (version >> 16) & 0xff);
		return out;
	}

	// The start-up log's line. `error` is 0 when the console answered (else its errno), `newest` the newest firmware this build is made for
	// (0x14420000). The session report reads the version after "console firmware " (session_logger/lg_report.c).
	inline std::string line(std::uint32_t version, int error, std::uint32_t newest)
	{
		char raw[64];

		if (error)
		{
			std::snprintf(raw, sizeof(raw), "kern.sdk_version: errno %d", error);
		}
		else
		{
			std::snprintf(raw, sizeof(raw), "kern.sdk_version 0x%08x", version);
		}

		const std::string name = error ? std::string{} : text(version);

		if (name.empty())
		{
			return std::string("console firmware unknown (") + raw + "); the PS5SX3 Helper's log may have it";
		}

		const bool newer = (version >> 16) > (newest >> 16);
		return "console firmware " + name + " (" + raw + "); " + (newer ? "NEWER than " : "this build is made for up to ") + text(newest) +
			(newer ? ", the newest one this build is made for" : "");
	}

	// Asks the console (ps5_console_fw.cpp): its number, or 0 with `error` set.
	std::uint32_t read(int& error);

	// Asks, logs the line, and gives the version's text ("unknown" when the console gave none).
	std::string log_it();
}
