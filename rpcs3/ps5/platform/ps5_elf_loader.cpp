// RPCS3-PS5 (PS5SX3 TB10): sending a program to the console's ELF loader (see ps5_elf_loader.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_elf_loader.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>

namespace ps5::loader
{
	u16 port()
	{
#ifdef RPCS3_PS5_HOST
		if (const char* p = std::getenv("PS5_ELF_LOADER_PORT"); p && *p)
		{
			const long v = std::strtol(p, nullptr, 10);

			if (v > 0 && v < 65536)
			{
				return static_cast<u16>(v);
			}
		}
#endif
		return 9021;
	}

	const char* result_name(send_result r)
	{
		switch (r)
		{
		case send_result::sent: return "sent";
		case send_result::no_loader: return "no loader";
		case send_result::send_failed: return "send failed";
		}

		return "?";
	}

	send_result send(std::span<const u8> elf, std::string& detail, u32 timeout_ms)
	{
		const u16 to = port();
		const int fd = ::socket(AF_INET, SOCK_STREAM, 0);

		if (fd < 0)
		{
			detail = fmt::format("no socket (errno %d)", errno);
			return send_result::no_loader;
		}

		timeval tv{};
		tv.tv_sec = static_cast<time_t>(timeout_ms / 1000);
		tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
		const int one = 1;
		::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(to);
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

		if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
		{
			detail = fmt::format("no ELF loader on 127.0.0.1:%u (errno %d)", to, errno);
			::close(fd);
			return send_result::no_loader;
		}

		for (usz sent = 0; sent < elf.size();)
		{
#ifdef MSG_NOSIGNAL
			const ssize_t n = ::send(fd, elf.data() + sent, elf.size() - sent, MSG_NOSIGNAL);
#else
			const ssize_t n = ::send(fd, elf.data() + sent, elf.size() - sent, 0);
#endif

			if (n <= 0)
			{
				detail = fmt::format("the loader on 127.0.0.1:%u stopped taking the file after %u of %u bytes (errno %d)", to, sent, elf.size(), errno);
				::close(fd);
				return send_result::send_failed;
			}

			sent += static_cast<usz>(n);
		}

		// The end of the file for the loader. A program that stays (the helper) keeps the connection open: it is waited on for a second at
		// most, reading whatever comes (a close with unread data would reset the connection), then closed; the program runs on.
		::shutdown(fd, SHUT_WR);
		timeval drain{};
		drain.tv_usec = 200 * 1000;
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &drain, sizeof(drain));

		for (int i = 0; i < 5; i++)
		{
			char buffer[256];
			const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
			{
				break;
			}
		}

		::close(fd);
		detail = fmt::format("%u bytes sent to the ELF loader on 127.0.0.1:%u", elf.size(), to);
		return send_result::sent;
	}
}
