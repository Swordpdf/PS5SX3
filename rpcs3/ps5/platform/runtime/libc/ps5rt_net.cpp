// PS5SX3 title runtime: the name and interface lookups a title cannot import (only libScePosixForWebKit has them, a module a title's
// process does not have, or no module at all).
//
//   gethostbyname         IPv4 addresses of a name, from getaddrinfo() (the title's resolver: libSceNet's); one result at a time,
//                         as the call's static result always was. h_errno is not set: none of the stub libraries defines it,
//                         so a title has none (callers see NULL and errno)
//   getnameinfo           numbers only: the address as text (inet_ntop) and the port; a name is refused (EAI_NONAME with NI_NAMEREQD,
//                         else the number)
//   if_nametoindex,       a title sees no interfaces by name: 0 / ENXIO
//   if_indextoname
//
// Copyright (c) 2026 the PS5SX3 authors.
//
// SPDX-License-Identifier: MIT

#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace
{
	constexpr int c_max_addresses = 16;

	pthread_mutex_t g_host_mutex = PTHREAD_MUTEX_INITIALIZER;
	hostent g_host;
	char g_host_name[256];
	in_addr g_host_addresses[c_max_addresses];
	char* g_host_list[c_max_addresses + 1];
	char* g_host_aliases[1];
}

extern "C"
{
	hostent* ps5rt_gethostbyname(const char* name)
	{
		if (!name)
		{
			errno = EINVAL;
			return nullptr;
		}

		addrinfo hints{};
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		addrinfo* found = nullptr;

		if (getaddrinfo(name, nullptr, &hints, &found) != 0 || !found)
		{
			errno = ENOENT;
			return nullptr;
		}

		pthread_mutex_lock(&g_host_mutex);
		int count = 0;

		for (const addrinfo* a = found; a && count < c_max_addresses; a = a->ai_next)
		{
			if (a->ai_family == AF_INET && a->ai_addr && a->ai_addrlen >= sizeof(sockaddr_in))
			{
				g_host_addresses[count] = reinterpret_cast<const sockaddr_in*>(a->ai_addr)->sin_addr;
				g_host_list[count] = reinterpret_cast<char*>(&g_host_addresses[count]);
				count++;
			}
		}

		freeaddrinfo(found);
		g_host_list[count] = nullptr;
		g_host_aliases[0] = nullptr;
		std::snprintf(g_host_name, sizeof(g_host_name), "%s", name);
		g_host.h_name = g_host_name;
		g_host.h_aliases = g_host_aliases;
		g_host.h_addrtype = AF_INET;
		g_host.h_length = sizeof(in_addr);
		g_host.h_addr_list = g_host_list;
		pthread_mutex_unlock(&g_host_mutex);

		if (!count)
		{
			errno = ENOENT;
			return nullptr;
		}

		return &g_host;
	}

	int ps5rt_getnameinfo(const sockaddr* address, socklen_t length, char* host, socklen_t host_size, char* service, socklen_t service_size, int flags)
	{
		if (!address)
		{
			return EAI_FAIL;
		}

		const void* bytes = nullptr;
		unsigned port = 0;

		if (address->sa_family == AF_INET && length >= sizeof(sockaddr_in))
		{
			const auto* a = reinterpret_cast<const sockaddr_in*>(address);
			bytes = &a->sin_addr;
			port = ntohs(a->sin_port);
		}
		else if (address->sa_family == AF_INET6 && length >= sizeof(sockaddr_in6))
		{
			const auto* a = reinterpret_cast<const sockaddr_in6*>(address);
			bytes = &a->sin6_addr;
			port = ntohs(a->sin6_port);
		}
		else
		{
			return EAI_FAMILY;
		}

		if (host && host_size)
		{
			if (flags & NI_NAMEREQD)
			{
				return EAI_NONAME;
			}

			if (!inet_ntop(address->sa_family, bytes, host, host_size))
			{
				return EAI_OVERFLOW;
			}
		}

		if (service && service_size)
		{
			const int n = std::snprintf(service, service_size, "%u", port);

			if (n < 0 || static_cast<socklen_t>(n) >= service_size)
			{
				return EAI_OVERFLOW;
			}
		}

		return 0;
	}

	unsigned int ps5rt_if_nametoindex(const char*)
	{
		errno = ENXIO;
		return 0;
	}

	char* ps5rt_if_indextoname(unsigned int, char*)
	{
		errno = ENXIO;
		return nullptr;
	}
}
