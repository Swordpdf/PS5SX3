// PS5SX3: the console's exact firmware, for the logs (ps5_console_fw.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_console_fw.h"
#include "ps5/logging/ps5_log.h"

#include <cerrno>

#ifndef RPCS3_PS5_HOST
#include <sys/types.h>
#include <sys/sysctl.h>
#endif

namespace ps5::console_fw
{
	// The newest firmware the start-up code of the payloads this build ships (the Helper, the toast relay) knows: CMakeLists.txt's
	// PS5_PAYLOAD_ELF_FW, which check-loader-elf.py holds them to.
	constexpr std::uint32_t newest_known = 0x14420000;

	std::uint32_t read(int& error)
	{
#ifndef RPCS3_PS5_HOST
		std::uint32_t version = 0;
		size_t size = sizeof(version);
		error = 0;

		if (::sysctlbyname("kern.sdk_version", &version, &size, nullptr, 0) != 0)
		{
			error = errno ? errno : -1;
			return 0;
		}

		return version;
#else
		error = ENOSYS;
		return 0;
#endif
	}

	std::string log_it()
	{
		int error = 0;
		const std::uint32_t version = read(error);
		ps5::log::info("PS5", "%s", line(version, error, newest_known).c_str());
		const std::string name = error ? std::string{} : text(version);
		return name.empty() ? "unknown" : name;
	}
}
