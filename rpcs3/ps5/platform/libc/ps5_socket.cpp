// RPCS3-PS5: non-blocking sockets in a title (2026-10-02, m41); see ps5_socket.h.
//
// The ways, in order (the first that the console takes decides the socket):
//   1. setsockopt(SOL_SOCKET, 0x1200): SCE_NET_SO_NBIO, the PS4's and PS5's socket option for non-blocking I/O, through
//      libkernel (libSceNet's sceNetSetsockopt is a wrapper of the same system call);
//   2. sceNetSetsockopt(SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO) itself, in case libSceNet does more than that;
//   3. ioctl(FIONBIO): EACCES in m40's run;
//   4. fcntl(F_SETFL, O_NONBLOCK): EACCES in m39's run.
// None: 50 ms SO_RCVTIMEO and SO_SNDTIMEO, so a receive or a send that has to wait ends with EAGAIN, which RPCS3's callers
// (wolfSSL in the RPCN client, the sys_net sockets) handle as a non-blocking socket's "not now".
// The log says which way decided the first socket, and again whenever another way decides one.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_socket.h"

#include "ps5/logging/ps5_log.h"

#include <fcntl.h>
#include <sys/filio.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>

extern "C"
{
	int sceNetSetsockopt(int s, int level, int optname, const void* optval, unsigned int optlen);
}

namespace
{
	// libSceNet's names (the PS4's and the PS5's SDK): the socket level, and non-blocking I/O as a socket option.
	constexpr int sce_net_sol_socket = 0xffff;
	constexpr int sce_net_so_nbio = 0x1200;

	enum way : int
	{
		way_so_nbio,
		way_sce_net,
		way_fionbio,
		way_fcntl,
		way_timeouts,
		way_none,
		way_count
	};

	constexpr const char* way_names[way_count] = {
		"setsockopt(SOL_SOCKET, SO_NBIO 0x1200)",
		"sceNetSetsockopt(SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO)",
		"ioctl(FIONBIO)",
		"fcntl(F_SETFL, O_NONBLOCK)",
		"none of them: 50 ms receive and send timeouts instead",
		"none of them, and no timeouts either",
	};

	std::atomic<int> s_last_way{-1};
}

extern "C" int rpcs3_ps5_set_socket_nonblocking(int fd)
{
	const int on = 1;
	int refused[4] = {}; // errno of each way that refused (for libSceNet, its error code)
	int way = way_none;

	if (::setsockopt(fd, SOL_SOCKET, sce_net_so_nbio, &on, sizeof(on)) == 0)
	{
		way = way_so_nbio;
	}
	else
	{
		refused[0] = errno;

		if (const int r = sceNetSetsockopt(fd, sce_net_sol_socket, sce_net_so_nbio, &on, sizeof(on)); r >= 0)
		{
			way = way_sce_net;
		}
		else
		{
			refused[1] = r;
			int value = 1;

			if (::ioctl(fd, FIONBIO, &value) == 0)
			{
				way = way_fionbio;
			}
			else
			{
				refused[2] = errno;
				const int flags = ::fcntl(fd, F_GETFL, 0);

				if (flags != -1 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0)
				{
					way = way_fcntl;
				}
				else
				{
					refused[3] = errno;
					timeval wait{};
					wait.tv_usec = 50'000;

					if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait)) == 0 &&
						::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait)) == 0)
					{
						way = way_timeouts;
					}
				}
			}
		}
	}

	const int error = errno;

	if (s_last_way.exchange(way) != way)
	{
		char text[512];
		int n = std::snprintf(text, sizeof(text), "non-blocking sockets: %s (socket %d)", way_names[way], fd);

		for (int i = 0; i < 4 && i < way && n > 0 && n < static_cast<int>(sizeof(text)); i++)
		{
			if (i == 1)
				n += std::snprintf(text + n, sizeof(text) - n, "%s %s refused: 0x%x", i ? ";" : "; before it,", way_names[i],
					static_cast<unsigned>(refused[i]));
			else
				n += std::snprintf(text + n, sizeof(text) - n, "%s %s refused: errno %d (%s)", i ? ";" : "; before it,", way_names[i],
					refused[i], std::strerror(refused[i]));
		}

		if (way <= way_fcntl)
			ps5::log::info("NET", "%s", text);
		else
			ps5::log::error("NET", "%s", text);
	}

	if (way == way_none)
	{
		errno = refused[3] ? refused[3] : error;
		return -1;
	}

	return way == way_timeouts ? 1 : 0;
}
