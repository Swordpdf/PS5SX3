// RPCS3-PS5: host name lookups for the title (2026-10-02, m38: RPCN).
//
// getaddrinfo reaches the payload SDK's libc resolver through a module a title's process does not load, and the SDK's platform
// layer (linked until 2026-12-04) answered every lookup with a refusal, so RPCN could never find np.rpcs3.net. These two go
// through libSceNet's resolver instead, the module a title uses for it (PS5SX2's frontend uses libSceNet too), the way the
// payload SDK's own netdb.c does: a memory pool, a resolver, one lookup. IPv4 only, one address per name; numeric addresses
// and a null name (the wildcard or the loopback address) need no lookup. tools/ps5/link-title.sh binds getaddrinfo and
// freeaddrinfo to them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/logging/ps5_log.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

extern "C"
{
	int sceNetInit(void);
	int sceNetPoolCreate(const char* name, int size, int flags);
	int sceNetPoolDestroy(int pool);
	int sceNetResolverCreate(const char* name, int pool, int flags);
	int sceNetResolverDestroy(int resolver);
	int sceNetResolverStartNtoa(int resolver, const char* hostname, in_addr_t* address, int timeout, int retry, int flags);
	int* sceNetErrnoLoc(void);
}

namespace
{
	std::once_flag s_net_init;

	// One addrinfo with its sockaddr_in in the same block, so freeaddrinfo frees each entry with one free().
	struct entry
	{
		addrinfo info;
		sockaddr_in address;
	};

	int add_entry(addrinfo** head, addrinfo** tail, in_addr_t ip, std::uint16_t port_be, int socktype, int protocol, int flags, const char* name)
	{
		entry* e = static_cast<entry*>(std::calloc(1, sizeof(entry)));

		if (!e)
		{
			return EAI_MEMORY;
		}

		e->address.sin_len = sizeof(sockaddr_in);
		e->address.sin_family = AF_INET;
		e->address.sin_port = port_be;
		e->address.sin_addr.s_addr = ip;
		e->info.ai_family = AF_INET;
		e->info.ai_socktype = socktype;
		e->info.ai_protocol = protocol;
		e->info.ai_addrlen = sizeof(sockaddr_in);
		e->info.ai_addr = reinterpret_cast<sockaddr*>(&e->address);
		e->info.ai_flags = flags;

		if (name && (flags & AI_CANONNAME) && !*head)
		{
			e->info.ai_canonname = ::strdup(name);
		}

		if (*tail)
		{
			(*tail)->ai_next = &e->info;
		}
		else
		{
			*head = &e->info;
		}

		*tail = &e->info;
		return 0;
	}

	// libSceNet's lookup: 0 and the address, or the resolver's error.
	int resolve(const char* name, in_addr_t* ip)
	{
		std::call_once(s_net_init, []()
		{
			const int r = sceNetInit();
			ps5::log::info("NET", "libSceNet: sceNetInit() = 0x%x", static_cast<unsigned>(r));
		});

		int pool = -1;
		int resolver = -1;
		int error = 0;

		if ((pool = sceNetPoolCreate("rpcs3-dns", 16 * 1024, 0)) < 0)
		{
			error = pool;
		}
		else if ((resolver = sceNetResolverCreate("rpcs3-dns", pool, 0)) < 0)
		{
			error = resolver;
		}
		else if (const int r = sceNetResolverStartNtoa(resolver, name, ip, 0, 0, 0); r < 0)
		{
			error = r;
		}

		if (error)
		{
			const int* net_errno = sceNetErrnoLoc();
			ps5::log::info("NET", "resolving \"%s\" failed: 0x%x (net errno %d)", name, static_cast<unsigned>(error), net_errno ? *net_errno : -1);
		}

		if (resolver >= 0)
		{
			sceNetResolverDestroy(resolver);
		}

		if (pool >= 0)
		{
			sceNetPoolDestroy(pool);
		}

		return error;
	}
}

extern "C"
{
	int rpcs3_ps5_getaddrinfo(const char* node, const char* service, const addrinfo* hints, addrinfo** result)
	{
		if (!result || (!node && !service))
		{
			return EAI_NONAME;
		}

		*result = nullptr;

		const int family = hints ? hints->ai_family : AF_UNSPEC;
		const int flags = hints ? hints->ai_flags : 0;

		if (family != AF_UNSPEC && family != AF_INET)
		{
			// No IPv6 lookups through this resolver (RPCS3's IPv6 support is experimental and off by default).
			return EAI_FAMILY;
		}

		std::uint16_t port_be = 0;

		if (service && *service)
		{
			char* end = nullptr;
			const unsigned long port = std::strtoul(service, &end, 10);

			if (!end || *end || port > 65535)
			{
				return EAI_SERVICE; // named services ("http") are not known here
			}

			port_be = htons(static_cast<std::uint16_t>(port));
		}

		in_addr_t ip = 0;

		if (!node)
		{
			ip = (flags & AI_PASSIVE) ? htonl(INADDR_ANY) : htonl(INADDR_LOOPBACK);
		}
		else if (in_addr numeric{}; inet_pton(AF_INET, node, &numeric) == 1)
		{
			ip = numeric.s_addr;
		}
		else if (flags & AI_NUMERICHOST)
		{
			return EAI_NONAME;
		}
		else if (resolve(node, &ip) != 0)
		{
			return EAI_NONAME;
		}
		else
		{
			char text[INET_ADDRSTRLEN]{};
			inet_ntop(AF_INET, &ip, text, sizeof(text));
			ps5::log::info("NET", "resolved \"%s\": %s", node, text);
		}

		// As a resolver without hints answers: one entry for each kind of socket the caller may make, unless it said which.
		const int socktype = hints ? hints->ai_socktype : 0;
		const int protocol = hints ? hints->ai_protocol : 0;
		addrinfo* tail = nullptr;

		if (socktype != 0)
		{
			if (const int r = add_entry(result, &tail, ip, port_be, socktype, protocol, flags, node))
			{
				return r;
			}
		}
		else
		{
			if (const int r = add_entry(result, &tail, ip, port_be, SOCK_STREAM, IPPROTO_TCP, flags, node))
			{
				return r;
			}

			if (const int r = add_entry(result, &tail, ip, port_be, SOCK_DGRAM, IPPROTO_UDP, flags, node))
			{
				std::free((*result)->ai_canonname);
				std::free(*result);
				*result = nullptr;
				return r;
			}
		}

		return 0;
	}

	void rpcs3_ps5_freeaddrinfo(addrinfo* info)
	{
		while (info)
		{
			addrinfo* next = info->ai_next;
			std::free(info->ai_canonname);
			std::free(info); // the entry block starts with the addrinfo
			info = next;
		}
	}
}
