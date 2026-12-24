// RPCS3-PS5 (PS5SX3 TB10): sending a program to the console's ELF loader, the way every PS5 payload is started: a TCP connection to
// 127.0.0.1:9021 (elfldr's, etaHEN's port), the ELF streamed into it, the sending side shut and the connection closed. The loader runs it
// as a system process, outside the title (its stdin and stdout are that connection, which is gone by then: such a program writes nothing
// there). Nothing is waited for once the file is sent.
//
// One small function for every program the title starts this way: the PS5SX3 Helper (launcher/ps5_launcher_disc.cpp) and the updater.
// (The toast relay, platform/ps5_toast.cpp, keeps its own: it waits for the loader to close the connection.)
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <span>
#include <string>

namespace ps5::loader
{
	enum class send_result
	{
		sent,        // the loader took the whole file
		no_loader,   // nothing answered on the port (no jailbreak with an ELF loader, or not yet)
		send_failed  // the connection broke while the file went (`detail` says how far it got)
	};

	// 9021; in the host harness $PS5_ELF_LOADER_PORT when it is set (the tests' stand-in for the loader).
	u16 port();

	// Sends `elf` to the loader on 127.0.0.1:port(). `detail` says what happened, for the log. Waits at most `timeout_ms` for each step
	// (the connection, each send): the loader on the console's own address answers or refuses at once.
	send_result send(std::span<const u8> elf, std::string& detail, u32 timeout_ms = 2000);

	const char* result_name(send_result r);
}
