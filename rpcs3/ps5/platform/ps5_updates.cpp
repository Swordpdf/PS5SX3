// RPCS3-PS5: game updates from Sony's update server (see ps5_updates.h).
//
// A PS3 asks https://a0.ww.np.dl.playstation.net/tpl/np/<title ID>/<title ID>-ver.xml for a game's updates: a list of packages,
// each with its version, size, SHA-1 and an http:// address on b0.ww.np.dl.playstation.net. The list's server presents a
// certificate signed by Sony's own root (SCEI DNAS Root 05, SHA-1 signatures), which is checked here with RPCS3's wolfSSL;
// the packages come over plain HTTP (b0's HTTPS answers with another company's certificate) and are checked against the SHA-1
// the list gave, and against the SHA-1 each package carries in its last 32 bytes, as PS3GameUpdateDownloader
// (github.com/shinrax2/PS3GameUpdateDownloader, which fetched LittleBigPlanet's updates on 2026-10-02) does.
//
// The client is small on purpose: non-blocking sockets (Sony's own way, ps5_socket.h; blocking with 2-second waits where that is
// refused), the console's resolver behind getaddrinfo (ps5_netdb.cpp), HTTP/1.1 with Content-Length or chunked bodies and up to
// three redirects. After 1.0: every wait, the lookup and the connection included, ends within 100 ms of a stop (ps5_net_wait.h).
//
// A jailbroken console's DNS often holds Sony's servers back (it answers 0.0.0.0) so that the console cannot update its own system
// software: the owner's did on 2026-10-04 ("Sony's update server could not be reached, even though it worked for lbp": LBP's updates
// had come down on their PC). For a name answered that way, or not answered in 5 s, the client asks a public DNS server itself (1.1.1.1,
// then 8.8.8.8, over UDP) and uses the address for its own connections only (for ten minutes, so that a DNS server that says nothing is
// waited for once and not for each game); the console's own lookups, its system updates among them, stay as they are.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_updates.h"
#include "ps5/filesystem/ps5_install_writer.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/libc/ps5_socket.h"
#include "ps5/platform/ps5_net_wait.h"

#include "Crypto/sha1.h"
#include "Utilities/File.h"

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wold-style-cast"
#endif
#include <wolfssl/ssl.h>
#include "ps5/session_logger/lg_tls_clock.h" // PS5SX3 TB11: a certificate that starts after the console's clock
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef __clang__
#pragma clang diagnostic pop
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

// Mozilla's CA list compiled into the title (session_logger/lg_cacert.c): the self-update check's server is checked against it.
extern "C" const char lg_cacert_pem[];
extern "C" const char lg_cacert_pem_end[];

namespace
{
	using clock = std::chrono::steady_clock;
	using namespace std::chrono_literals;

	// Sony's root certificate, which signs the update server's. A public certificate (PS3GameUpdateDownloader ships it as
	// sony.pem); valid until 2037.
	constexpr const char* k_sony_root = R"(-----BEGIN CERTIFICATE-----
MIID0jCCArqgAwIBAgIBADANBgkqhkiG9w0BAQUFADBUMQswCQYDVQQGEwJKUDEp
MCcGA1UEChMgU29ueSBDb21wdXRlciBFbnRlcnRhaW5tZW50IEluYy4xGjAYBgNV
BAMTEVNDRUkgRE5BUyBSb290IDA1MB4XDTA0MDcxMjA5MDExOVoXDTM3MTIwNjA5
MDExOVowVDELMAkGA1UEBhMCSlAxKTAnBgNVBAoTIFNvbnkgQ29tcHV0ZXIgRW50
ZXJ0YWlubWVudCBJbmMuMRowGAYDVQQDExFTQ0VJIEROQVMgUm9vdCAwNTCCASIw
DQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBANmPeza8PwCqlI7esOGIkoSESnIN
g72ZD3Ut63jy7SdothPIvGBqVZWYkIpqJYJd1I4Nh//IpXQCQL0PnJLrh9BBeowq
Muf5NNq3Us80Ihiu9CvNEAEO18g3OFV1TYdSwQ5zUsk33OUeI7h4aBPDVcZXYeHt
dbPLqe4K8igian5prrAD5S6h28t8aAm+qMWRo+bW25B/841XwDGBP7/IxZv8Yoio
rCo80CVYe6lGoU08eeqQiaHI5zAF281DWZSoVfLjJUEWmEnxqr8aOhszRGePi+Ei
7UQjHDuZX9rLhDI1zAND+BA259tn/iwOqVXe20OccJllHJcG4Ecmd98f5qMCAwEA
AaOBrjCBqzAdBgNVHQ4EFgQUxlahM1tPzoN3YgVEhm0gV7Wv2twwfAYDVR0jBHUw
c4AUxlahM1tPzoN3YgVEhm0gV7Wv2tyhWKRWMFQxCzAJBgNVBAYTAkpQMSkwJwYD
VQQKEyBTb255IENvbXB1dGVyIEVudGVydGFpbm1lbnQgSW5jLjEaMBgGA1UEAxMR
U0NFSSBETkFTIFJvb3QgMDWCAQAwDAYDVR0TBAUwAwEB/zANBgkqhkiG9w0BAQUF
AAOCAQEACZPihjwXA27wJ03tEKcHAeFLi8aBw2ysH4GwuH1dWb3UpuznWOB0iQT1
wQocnEFYCJx5XFEnj4aLWpSHLEq/sSO+my+aPoTEsy20ajF+YLYZm0bZxH50CJYh
rkET4C2aC0XvhGp9k1JQ1o0W6+cFT5LTlXapsq8Btt31t+XDPX7RqGV4WGekt3hM
T7xRc7JWXdAQijIrbYi8mtbM07KEGnPU6IT8C47+0mSurpwLOoWL1tPgo6ePpLNi
c4quUMgh9RXVjeTyXOMmyYdeUm2gt7qErvQONli+6Epmhm0A2khpIMHSpQjTE8gV
rZp42a6+zg1iYy2vFBOmiQ17GRUl0A==
-----END CERTIFICATE-----
)";

	constexpr const char* k_list_url = "https://a0.ww.np.dl.playstation.net/tpl/np/%s/%s-ver.xml";
	constexpr const char* k_user_agent = "RPCS3-PS5";
	constexpr auto k_wait = 30s; // the longest a connection may stay silent

	struct url_parts
	{
		bool tls = false;
		std::string host;
		u16 port = 80;
		std::string path = "/";
	};

	bool parse_url(std::string_view url, url_parts& u)
	{
		std::string_view rest;

		if (url.starts_with("https://"))
		{
			u.tls = true;
			u.port = 443;
			rest = url.substr(8);
		}
		else if (url.starts_with("http://"))
		{
			u.tls = false;
			u.port = 80;
			rest = url.substr(7);
		}
		else
		{
			return false;
		}

		const usz slash = rest.find('/');
		const std::string_view host_port = rest.substr(0, slash);
		u.path = slash == umax ? std::string("/") : std::string(rest.substr(slash));

		if (const usz colon = host_port.rfind(':'); colon != umax)
		{
			u.host = std::string(host_port.substr(0, colon));
			u.port = static_cast<u16>(std::strtoul(std::string(host_port.substr(colon + 1)).c_str(), nullptr, 10));
		}
		else
		{
			u.host = std::string(host_port);
		}

		return !u.host.empty() && u.port != 0;
	}

	// Past a name in a DNS message (labels, or a pointer to them).
	bool skip_name(const u8* p, usz n, usz& at)
	{
		while (at < n)
		{
			const u8 len = p[at];

			if ((len & 0xC0) == 0xC0)
			{
				at += 2;
				return at <= n;
			}

			if (len == 0)
			{
				at += 1;
				return true;
			}

			at += 1u + len;
		}

		return false;
	}

	// A host's IPv4 address asked of a public DNS server over UDP (1.1.1.1, then 8.8.8.8) instead of the console's resolver: 0 when
	// neither answers with one (3 s each), or when told to stop. `used` says which server answered.
	in_addr_t public_lookup(const std::string& host, std::string& used, const std::function<bool()>& cancelled)
	{
		if (host.empty() || host.size() > 253)
		{
			return 0;
		}

		for (const char* server : {"1.1.1.1", "8.8.8.8"})
		{
			const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);

			if (fd < 0)
			{
				return 0;
			}

			timeval tv{};
			tv.tv_sec = 3;
			::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

			// The query: an id, "recursion desired", one question for the host's A record.
			const u16 id = static_cast<u16>(clock::now().time_since_epoch().count() ^ 0x5a17);
			std::vector<u8> q = {static_cast<u8>(id >> 8), static_cast<u8>(id), 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};
			usz label = 0;

			for (usz i = 0; i <= host.size(); i++)
			{
				if (i == host.size() || host[i] == '.')
				{
					const usz len = i - label;

					if (len == 0 || len > 63)
					{
						::close(fd);
						return 0;
					}

					q.push_back(static_cast<u8>(len));
					q.insert(q.end(), host.begin() + static_cast<std::ptrdiff_t>(label), host.begin() + static_cast<std::ptrdiff_t>(i));
					label = i + 1;
				}
			}

			q.insert(q.end(), {0, 0, 1, 0, 1}); // the root, type A, class IN

			sockaddr_in to{};
			to.sin_family = AF_INET;
			to.sin_port = htons(53);
			::inet_pton(AF_INET, server, &to.sin_addr);

			u8 buf[1500];
			ssize_t n = -1;

			if (::sendto(fd, q.data(), q.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == static_cast<ssize_t>(q.size()) &&
				ps5::netwait::ready(fd, POLLIN, cancelled, clock::now() + 3s))
			{
				n = ::recv(fd, buf, sizeof(buf), 0);
			}

			::close(fd);

			if (ps5::netwait::told(cancelled))
			{
				return 0;
			}

			if (n < 12 || buf[0] != static_cast<u8>(id >> 8) || buf[1] != static_cast<u8>(id) || (buf[3] & 0x0F) != 0)
			{
				continue;
			}

			const usz len = static_cast<usz>(n);
			const unsigned questions = (buf[4] << 8) | buf[5];
			const unsigned answers = (buf[6] << 8) | buf[7];
			usz at = 12;
			bool ok = true;

			for (unsigned i = 0; i < questions && ok; i++)
			{
				ok = skip_name(buf, len, at) && (at += 4) <= len;
			}

			for (unsigned i = 0; i < answers && ok; i++)
			{
				if (!skip_name(buf, len, at) || at + 10 > len)
				{
					break;
				}

				const unsigned type = (buf[at] << 8) | buf[at + 1];
				const unsigned klass = (buf[at + 2] << 8) | buf[at + 3];
				const usz rdlen = (static_cast<usz>(buf[at + 8]) << 8) | buf[at + 9];
				at += 10;

				if (at + rdlen > len)
				{
					break;
				}

				if (type == 1 && klass == 1 && rdlen == 4)
				{
					in_addr_t ip;
					std::memcpy(&ip, buf + at, 4);

					if (ip != 0)
					{
						used = server;
						return ip;
					}
				}

				at += rdlen;
			}
		}

		return 0;
	}

	// The console's resolver answers 0.0.0.0 (or a loopback address, or nothing) for a name a DNS blocker holds back: on a
	// jailbroken console that is often Sony's servers, so that the console cannot update its own system software.
	bool looks_blocked(const std::string& host, in_addr_t ip)
	{
		in_addr numeric{};

		if (host == "localhost" || ::inet_pton(AF_INET, host.c_str(), &numeric) == 1)
		{
			return false;
		}

		return ip == 0 || (ntohl(ip) >> 24) == 127;
	}

	// The console's own lookups (ps5_net_wait.h).
	ps5::netwait::lookups s_lookups([](const std::string& host)
	{
		ps5::netwait::lookups::answer a;
		addrinfo hints{};
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		addrinfo* found = nullptr;
		a.code = ::getaddrinfo(host.c_str(), nullptr, &hints, &found);

		if (a.code == 0 && found)
		{
			sockaddr_in address{};
			std::memcpy(&address, found->ai_addr, std::min<usz>(sizeof(address), found->ai_addrlen));
			a.ip = address.sin_addr.s_addr;
			::freeaddrinfo(found);
		}

		return a;
	});

	// What a public DNS server said of a host, for ten minutes, or until no connection comes of it.
	class public_addresses
	{
	public:
		in_addr_t find(const std::string& host)
		{
			std::lock_guard lock(m_mutex);
			const auto it = m_known.find(host);
			return it != m_known.end() && clock::now() - it->second.second < 10min ? it->second.first : 0;
		}

		void keep(const std::string& host, in_addr_t ip)
		{
			std::lock_guard lock(m_mutex);
			m_known[host] = {ip, clock::now()};
		}

		void drop(const std::string& host)
		{
			std::lock_guard lock(m_mutex);
			m_known.erase(host);
		}

	private:
		std::mutex m_mutex;
		std::map<std::string, std::pair<in_addr_t, clock::time_point>> m_known;
	} s_public;

	// Non-blocking, so that a connection that hangs can be given up. Refused (no console of 1.0's reports did): the waits below are the socket's own.
	void set_nonblocking(int fd)
	{
#if defined(RPCS3_PLATFORM_PS5) && !defined(RPCS3_PS5_HOST)
		rpcs3_ps5_set_socket_nonblocking(fd);
#else
		::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif
	}

	// The certificates a connection trusts: Sony's root (the game updates' server), or (PS5SX3 TB10, `mozilla`) Mozilla's list as the
	// session reports trust it, for a server with an ordinary certificate (the self-update check's latest.json).
	std::string trusted_pem(bool mozilla)
	{
		if (mozilla)
		{
			std::string pem(lg_cacert_pem, static_cast<usz>(lg_cacert_pem_end - lg_cacert_pem));

			if (const char* file = std::getenv("PS5_SELFUPDATE_CA_FILE"); file && *file)
			{
				if (const fs::file f(file); f)
				{
					pem += "\n" + f.to_string();
				}
			}

			return pem;
		}

		if (const char* file = std::getenv("PS5_UPDATES_CA_FILE"); file && *file)
		{
			if (const fs::file f(file); f)
			{
				return f.to_string();
			}

			ps5::log::error("UPD", "PS5_UPDATES_CA_FILE names %s, which cannot be read: Sony's certificate is used", file);
		}

		return k_sony_root;
	}

	class connection
	{
	public:
		explicit connection(const std::function<bool()>& cancelled, bool mozilla = false)
			: m_cancelled(cancelled), m_mozilla(mozilla)
		{
		}

		connection(const connection&) = delete;
		connection& operator=(const connection&) = delete;

		~connection()
		{
			close();
		}

		bool open(const url_parts& u, std::string& error)
		{
			int rc = 0;
			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_port = htons(u.port);
			address.sin_addr.s_addr = s_public.find(u.host);
			const bool known = address.sin_addr.s_addr != 0;

			if (!known)
			{
				const std::optional<ps5::netwait::lookups::answer> answer = s_lookups.get(u.host, m_cancelled);
				rc = answer ? answer->code : EAI_AGAIN;
				address.sin_addr.s_addr = answer ? answer->ip : 0;
			}

			if (ps5::netwait::told(m_cancelled))
			{
				error = "stopped";
				return false;
			}

			if (!known && looks_blocked(u.host, address.sin_addr.s_addr))
			{
				// RPCS3's own lookup for this one name: the console's blocker keeps its hold on everything else (its system updates).
				std::string used;
				const in_addr_t ip = public_lookup(u.host, used, m_cancelled);
				char before[INET_ADDRSTRLEN] = {};
				::inet_ntop(AF_INET, &address.sin_addr, before, sizeof(before));

				if (ip == 0)
				{
					error = ps5::netwait::told(m_cancelled) ? "stopped" :
						rc != 0 ? fmt::format("the name %s was not found (%d), and no public DNS server answered: is the console online?", u.host, rc) :
						fmt::format("the name %s was not found: the console's DNS answers %s (a blocker?) and no public DNS server answered", u.host, before);
					return false;
				}

				s_public.keep(u.host, ip);
				address.sin_addr.s_addr = ip;
				char after[INET_ADDRSTRLEN] = {};
				::inet_ntop(AF_INET, &address.sin_addr, after, sizeof(after));
				static std::set<std::string> said;
				static std::mutex said_mutex;
				std::lock_guard lock(said_mutex);

				if (said.insert(u.host).second)
				{
					ps5::log::info("UPD", "the console's DNS answers %s for %s (a blocker holds Sony's servers back?): %s answered %s, used for the game updates only",
						rc != 0 ? "nothing" : before, u.host.c_str(), used.c_str(), after);
				}
			}

			m_fd = ::socket(AF_INET, SOCK_STREAM, 0);

			if (m_fd < 0)
			{
				error = fmt::format("no socket (errno %d)", errno);
				return false;
			}

			set_nonblocking(m_fd);

			// (a socket that stayed blocking: its waits end after 2 s (EAGAIN), so that a stop is noticed while the other side is silent)
			timeval tv{};
			tv.tv_sec = 2;
			::setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			::setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			const int one = 1;
			::setsockopt(m_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

			// TB19.8: a receive buffer of 4 MiB, asked before the connection (its window scale is agreed then). One connection carries at
			// most its receive buffer per round trip: on the owner's console (2026-11-02) every game update came down at a flat 1.6-1.7 MB/s
			// (13 Mbit/s), 2 MB and 608 MB packages alike, on a line that does more. What the system gave is logged once.
			const int rcvbuf = 4 << 20;
			::setsockopt(m_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

			static std::atomic<bool> s_told{false};

			if (!s_told.exchange(true))
			{
				int got = 0;
				socklen_t len = sizeof(got);
				const int rc = ::getsockopt(m_fd, SOL_SOCKET, SO_RCVBUF, &got, &len);
				ps5::log::info("UPD", "downloads: a receive buffer of %d KiB asked, %s", rcvbuf >> 10,
					rc == 0 ? fmt::format("%d KiB given", got >> 10).c_str() : fmt::format("not read back (errno %d)", errno).c_str());
			}

			char ip[INET_ADDRSTRLEN] = {};
			::inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip));

			if (const int e = ps5::netwait::connect_to(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address), m_cancelled,
				clock::now() + ps5::netwait::k_connect); e == ECANCELED)
			{
				error = "stopped";
				return false;
			}
			else if (e != 0)
			{
				s_public.drop(u.host);
				error = fmt::format("no connection to %s (%s) port %u (errno %d)", u.host, ip, u.port, e);
				return false;
			}

			if (!u.tls)
			{
				return true;
			}

			if (wolfSSL_Init() != WOLFSSL_SUCCESS)
			{
				error = "TLS (wolfSSL) did not start";
				return false;
			}

			m_wolfssl = true;
			m_ctx = wolfSSL_CTX_new(wolfSSLv23_client_method());

			if (!m_ctx)
			{
				error = "no TLS context";
				return false;
			}

			const std::string pem = trusted_pem(m_mozilla);

			if (wolfSSL_CTX_load_verify_buffer(m_ctx, reinterpret_cast<const unsigned char*>(pem.data()), static_cast<long>(pem.size()), WOLFSSL_FILETYPE_PEM) !=
				WOLFSSL_SUCCESS)
			{
				error = "the trusted certificate could not be loaded";
				return false;
			}

			wolfSSL_CTX_set_verify(m_ctx, WOLFSSL_VERIFY_PEER, nullptr);
			m_ssl = wolfSSL_new(m_ctx);

			if (!m_ssl)
			{
				error = "no TLS session";
				return false;
			}

			wolfSSL_UseSNI(m_ssl, WOLFSSL_SNI_HOST_NAME, u.host.data(), static_cast<unsigned short>(u.host.size()));
			wolfSSL_check_domain_name(m_ssl, u.host.c_str());

			// PS5SX3 TB11: a certificate that starts after the console's clock is taken, and only that (lg_tls_clock.h: the chain and the host
			// name are still checked, an expired certificate is still refused). A console with an old date failed the update check against the
			// update Worker, whose certificate is weeks old (-150, ASN_BEFORE_DATE_E).
			m_clock_host = u.host;
			m_clock = lg_tls_clock_ctx{m_clock_host.c_str(), 0};
			wolfSSL_set_verify(m_ssl, WOLFSSL_VERIFY_PEER, lg_tls_clock_verify);
			wolfSSL_SetCertCbCtx(m_ssl, &m_clock);
			wolfSSL_set_fd(m_ssl, m_fd);

			const auto start = clock::now();

			while (true)
			{
				const int rc = wolfSSL_connect(m_ssl);

				if (rc == WOLFSSL_SUCCESS)
				{
					break;
				}

				const int e = wolfSSL_get_error(m_ssl, rc);

				if (tls_waits(e, start))
				{
					continue;
				}

				if (ps5::netwait::told(m_cancelled))
				{
					error = "stopped";
					return false;
				}

				char text[WOLFSSL_MAX_ERROR_SZ] = {};
				wolfSSL_ERR_error_string(e, text);
				const char* hint = e == -150 || e == -151 ? ": is the console's date and time right?" :
					e != -188                             ? "" :
					m_mozilla                             ? ": its certificate is not one a known authority signed" :
					                                        ": its certificate is not one Sony's root signed";
				error = fmt::format("the TLS connection to %s failed: %s (%d)%s", u.host, text, e, hint);
				return false;
			}

			if (m_clock.accepted && !s_told_clock.exchange(true))
			{
				ps5::log::warning("UPD", "%s's certificate starts after the console's clock (is the date and time right?): taken, its chain and name being "
					"right", u.host.c_str());
			}

			return true;
		}

		// >0 bytes read, 0 the other side is done, -1 an error or a stop.
		int read(char* buf, int len)
		{
			const auto start = clock::now();

			while (true)
			{
				if (m_ssl)
				{
					const int rc = wolfSSL_read(m_ssl, buf, len);

					if (rc > 0)
					{
						return rc;
					}

					const int e = wolfSSL_get_error(m_ssl, rc);

					if (e == WOLFSSL_ERROR_ZERO_RETURN || e == SOCKET_PEER_CLOSED_E)
					{
						return 0;
					}

					if (tls_waits(e, start))
					{
						continue;
					}

					return -1;
				}

				const ssize_t rc = ::recv(m_fd, buf, static_cast<usz>(len), 0);

				if (rc >= 0)
				{
					return static_cast<int>(rc);
				}

				if ((errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && ps5::netwait::ready(m_fd, POLLIN, m_cancelled, start + k_wait))
				{
					continue;
				}

				return -1;
			}
		}

		bool write_all(const char* data, usz len)
		{
			const auto start = clock::now();

			while (len)
			{
				int rc;

				if (m_ssl)
				{
					rc = wolfSSL_write(m_ssl, data, static_cast<int>(len));

					if (rc <= 0)
					{
						const int e = wolfSSL_get_error(m_ssl, rc);

						if (tls_waits(e, start))
						{
							continue;
						}

						return false;
					}
				}
				else
				{
					const ssize_t sent = ::send(m_fd, data, len, 0);

					if (sent < 0)
					{
						if ((errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && ps5::netwait::ready(m_fd, POLLOUT, m_cancelled, start + k_wait))
						{
							continue;
						}

						return false;
					}

					rc = static_cast<int>(sent);
				}

				data += rc;
				len -= static_cast<usz>(rc);
			}

			return true;
		}

		void close()
		{
			if (m_ssl)
			{
				wolfSSL_free(m_ssl);
				m_ssl = nullptr;
			}

			if (m_ctx)
			{
				wolfSSL_CTX_free(m_ctx);
				m_ctx = nullptr;
			}

			if (m_fd >= 0)
			{
				::close(m_fd);
				m_fd = -1;
			}

			if (m_wolfssl)
			{
				wolfSSL_Cleanup();
				m_wolfssl = false;
			}
		}

	private:
		// wolfSSL answered "not now" (`e`): waited until it can go on. False for another answer, when told to stop, and when the other side was
		// silent for k_wait since `start`.
		bool tls_waits(int e, clock::time_point start)
		{
			return (e == WOLFSSL_ERROR_WANT_READ || e == WOLFSSL_ERROR_WANT_WRITE) &&
				ps5::netwait::ready(m_fd, e == WOLFSSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, m_cancelled, start + k_wait);
		}

		const std::function<bool()>& m_cancelled;
		bool m_mozilla = false;
		int m_fd = -1;
		bool m_wolfssl = false;
		WOLFSSL_CTX* m_ctx = nullptr;
		WOLFSSL* m_ssl = nullptr;
		std::string m_clock_host;     // the host the verify callback checks (PS5SX3 TB11)
		lg_tls_clock_ctx m_clock{};   // its context: m_ssl points at it
		static inline std::atomic<bool> s_told_clock{false}; // the log said so once a run
	};

	std::string lower(std::string s)
	{
		for (char& c : s)
		{
			c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
		}

		return s;
	}

	std::string trim(std::string_view s)
	{
		while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
		{
			s.remove_prefix(1);
		}

		while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
		{
			s.remove_suffix(1);
		}

		return std::string(s);
	}

	// PS5SX3 friends: another method than GET, with headers of its own and a body; an answer of any status is read (its body is the
	// sink's: a JSON error says why). Never redirected.
	struct http_extra
	{
		std::string method = "GET";
		std::string headers; // whole lines, each ending "\r\n"
		std::string body;
		bool any_status = false;
	};

	// One GET: the body goes to `sink` (false from it stops). Follows up to three redirects. `status` is the last answer's code.
	// PS5SX3 TB10: `mozilla` checks the server against Mozilla's CA list instead of Sony's root, and takes https:// addresses only (the
	// first and every redirect's). PS5SX3 friends: `extra`, another request (http_extra). After 1.0: `from`, only what follows that many bytes:
	// `status` is 206 when the sink gets it, 200 when the server sends the whole all the same, 416 when it has no such rest. (AI-assisted)
	bool http_get(const std::string& url, const std::function<bool(const char*, usz)>& sink, const std::function<bool()>& cancelled, int& status,
		std::string& error, bool mozilla = false, const http_extra* extra = nullptr, u64 from = 0)
	{
		std::string current = url;
		status = 0;

		for (int hop = 0; hop < 4; hop++)
		{
			url_parts u;

			if (!parse_url(current, u))
			{
				error = "not an address this client can fetch: " + current;
				return false;
			}

			if (mozilla && !u.tls)
			{
				error = hop ? "the server redirected to a plain http:// address: " + current : "not an https:// address: " + current;
				return false;
			}

			connection c(cancelled, mozilla);

			if (!c.open(u, error))
			{
				return false;
			}

			std::string request = fmt::format("%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nAccept: */*\r\nConnection: close\r\n", extra ? extra->method : "GET",
				u.path, u.host, k_user_agent);

			if (from)
			{
				request += fmt::format("Range: bytes=%llu-\r\n", static_cast<unsigned long long>(from));
			}

			if (extra)
			{
				request += extra->headers;

				if (extra->method != "GET")
				{
					request += fmt::format("Content-Length: %u\r\n", extra->body.size());
				}
			}

			request += "\r\n";

			if (!c.write_all(request.data(), request.size()) || (extra && !extra->body.empty() && !c.write_all(extra->body.data(), extra->body.size())))
			{
				error = "the request could not be sent to " + u.host;
				return false;
			}

			// The status line and the headers.
			std::vector<char> buf(64 * 1024);
			std::string head;
			std::string pending;

			while (true)
			{
				const int n = c.read(buf.data(), static_cast<int>(buf.size()));

				if (n <= 0)
				{
					error = cancelled() ? "stopped" : u.host + " closed the connection without an answer";
					return false;
				}

				head.append(buf.data(), static_cast<usz>(n));

				if (const usz end = head.find("\r\n\r\n"); end != umax)
				{
					pending = head.substr(end + 4);
					head.resize(end);
					break;
				}

				if (head.size() > 64 * 1024)
				{
					error = u.host + "'s answer has a header that never ends";
					return false;
				}
			}

			std::map<std::string, std::string> headers;
			usz at = 0;
			bool first = true;

			while (at <= head.size())
			{
				const usz eol = head.find("\r\n", at);
				const std::string line = head.substr(at, eol == umax ? umax : eol - at);
				at = eol == umax ? head.size() + 1 : eol + 2;

				if (first)
				{
					first = false;
					std::sscanf(line.c_str(), "HTTP/%*s %d", &status);
					continue;
				}

				if (const usz colon = line.find(':'); colon != umax)
				{
					headers[lower(trim(std::string_view(line).substr(0, colon)))] = trim(std::string_view(line).substr(colon + 1));
				}
			}

			if (status >= 300 && status < 400 && headers.count("location") && !extra)
			{
				std::string location = headers["location"];

				if (location.starts_with("/"))
				{
					location = (u.tls ? "https://" : "http://") + u.host + (u.port == (u.tls ? 443 : 80) ? "" : ":" + std::to_string(u.port)) + location;
				}

				ps5::log::info("UPD", "%s answered %d: on to %s", u.host.c_str(), status, location.c_str());
				current = location;
				continue;
			}

			if (unsigned long long begins = 0; from && status == 206 && (std::sscanf(headers["content-range"].c_str(), "bytes %llu-", &begins) != 1 || begins != from))
			{
				status = 416; // (another part than the one asked for)
			}

			if (status != 200 && !(from && status == 206) && !(extra && extra->any_status))
			{
				error = fmt::format("%s answered %d", u.host, status);
				return false;
			}

			const bool chunked = lower(headers["transfer-encoding"]).find("chunked") != umax;
			const s64 length = headers.count("content-length") ? std::strtoll(headers["content-length"].c_str(), nullptr, 10) : -1;

			if (!chunked)
			{
				u64 got = 0;
				const auto feed = [&](const char* data, usz n) -> bool
				{
					if (length >= 0 && got + n > static_cast<u64>(length))
					{
						n = static_cast<usz>(static_cast<u64>(length) - got);
					}

					got += n;
					return n == 0 || sink(data, n);
				};

				if (!pending.empty() && !feed(pending.data(), pending.size()))
				{
					error = "stopped";
					return false;
				}

				while (length < 0 || got < static_cast<u64>(length))
				{
					const int n = c.read(buf.data(), static_cast<int>(buf.size()));

					if (n == 0)
					{
						break;
					}

					if (n < 0)
					{
						error = cancelled() ? "stopped" : fmt::format("the connection to %s broke after %llu bytes", u.host, static_cast<unsigned long long>(got));
						return false;
					}

					if (!feed(buf.data(), static_cast<usz>(n)))
					{
						error = "stopped";
						return false;
					}
				}

				if (length >= 0 && got != static_cast<u64>(length))
				{
					error = fmt::format("%s sent %llu of %lld bytes", u.host, static_cast<unsigned long long>(got), static_cast<long long>(length));
					return false;
				}

				return true;
			}

			// Chunked: "<hex size>\r\n<data>\r\n" ... "0\r\n\r\n".
			const auto more = [&]() -> bool
			{
				const int n = c.read(buf.data(), static_cast<int>(buf.size()));

				if (n <= 0)
				{
					return false;
				}

				pending.append(buf.data(), static_cast<usz>(n));
				return true;
			};

			while (true)
			{
				usz eol;

				while ((eol = pending.find("\r\n")) == umax)
				{
					if (!more())
					{
						error = cancelled() ? "stopped" : u.host + "'s chunked answer ended early";
						return false;
					}
				}

				const u64 size = std::strtoull(pending.substr(0, eol).c_str(), nullptr, 16);
				pending.erase(0, eol + 2);

				if (size == 0)
				{
					return true;
				}

				while (pending.size() < size + 2)
				{
					if (!more())
					{
						error = cancelled() ? "stopped" : u.host + "'s chunked answer ended early";
						return false;
					}
				}

				if (!sink(pending.data(), static_cast<usz>(size)))
				{
					error = "stopped";
					return false;
				}

				pending.erase(0, static_cast<usz>(size) + 2);
			}
		}

		error = "too many redirects";
		return false;
	}

	// The value of name="..." in an XML tag's text, with the usual entities undone.
	std::string attribute(std::string_view tag, std::string_view name)
	{
		const std::string key = " " + std::string(name) + "=\"";
		const usz at = tag.find(key);

		if (at == umax)
		{
			return {};
		}

		const usz start = at + key.size();
		const usz end = tag.find('"', start);
		std::string value(tag.substr(start, end == umax ? umax : end - start));

		for (const auto& [from, to] : {std::pair<const char*, const char*>{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}})
		{
			for (usz p; (p = value.find(from)) != umax;)
			{
				value.replace(p, std::strlen(from), to);
			}
		}

		return value;
	}

	std::string hex_of(const u8* data, usz n)
	{
		static const char digits[] = "0123456789abcdef";
		std::string out;

		for (usz i = 0; i < n; i++)
		{
			out += digits[data[i] >> 4];
			out += digits[data[i] & 15];
		}

		return out;
	}

	// Nine capitals or digits (BLUS30127, NPEB00882): what can go into the list's address.
	bool valid_title_id(const std::string& id)
	{
		return id.size() == 9 && std::all_of(id.begin(), id.end(), [](char c) { return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); });
	}
}

namespace ps5::updates
{
	double version_number(const std::string& v)
	{
		if (v.empty() || !(v[0] >= '0' && v[0] <= '9'))
		{
			return -1.0;
		}

		char* end = nullptr;
		const double value = std::strtod(v.c_str(), &end);
		return end && end != v.c_str() ? value : -1.0;
	}

	list fetch_list(const std::string& title_id, const std::function<bool()>& cancelled)
	{
		list out;

		if (!valid_title_id(title_id))
		{
			out.error = "not a title ID: " + title_id;
			return out;
		}

		const char* format = std::getenv("PS5_UPDATES_LIST_URL");
		char url[512];
		std::snprintf(url, sizeof(url), format && *format ? format : k_list_url, title_id.c_str(), title_id.c_str());

		std::string body;
		int status = 0;
		std::string error;
		const bool ok = http_get(url, [&](const char* data, usz n)
		{
			if (body.size() + n > (4u << 20))
			{
				return false;
			}

			body.append(data, n);
			return true;
		}, cancelled, status, error);

		if (!ok)
		{
			if (status == 404)
			{
				out.ok = true; // no list: the title has no updates
				return out;
			}

			out.error = error;
			return out;
		}

		out.ok = true;

		for (usz at = 0; (at = body.find("<package ", at)) != umax;)
		{
			const usz end = body.find('>', at);

			if (end == umax)
			{
				break;
			}

			const std::string_view tag(body.data() + at, end - at);
			package p;
			p.version = attribute(tag, "version");
			p.size = std::strtoull(attribute(tag, "size").c_str(), nullptr, 10);
			p.sha1 = lower(attribute(tag, "sha1sum"));
			p.url = attribute(tag, "url");
			p.system_ver = attribute(tag, "ps3_system_ver");

			if (!p.version.empty() && p.size && p.sha1.size() == 40 && !p.url.empty())
			{
				out.packages.push_back(std::move(p));
			}

			at = end;
		}

		if (const usz t = body.find("<TITLE>"); t != umax)
		{
			if (const usz e = body.find("</TITLE>", t); e != umax)
			{
				out.title = body.substr(t + 7, e - t - 7);
			}
		}

		std::stable_sort(out.packages.begin(), out.packages.end(), [](const package& a, const package& b) { return version_number(a.version) < version_number(b.version); });
		return out;
	}

	bool download(const package& p, const std::string& path, const std::function<void(u64 done, u64 total)>& progress, const std::function<bool()>& cancelled,
		std::string& error)
	{
		// After 1.0: what an earlier try left of it is kept, and the server is asked for the rest only. Until 1.0 a download that was stopped, or
		// whose connection broke, began again from nothing: people waited 7 minutes for 3.1 GB, pressed Circle, and had none of it. (AI-assisted)
		const std::string part = path + ".part";
		fs::file out(part, fs::read + fs::write + fs::create);

		if (!out)
		{
			error = fmt::format("%s cannot be written: %s", part, fs::g_tls_error);
			return false;
		}

#ifdef RPCS3_PLATFORM_PS5
		const fs::cache_writes storage; // (AI-assisted) a full storage fails this download, not the thread
#endif

		const u64 total = p.size;
		const u64 hashed = total >= 32 ? total - 32 : 0; // the package's own SHA-1 covers all but its last 32 bytes

		// m78: the console holds back a title's sustained writes, and a write of each network chunk as it came (16 to 64 KB) is the
		// worst case: Uncharted 2's 1.05 (94 MB) came down in 178 s and 1.06 (14 MB) in 78 s. A package of up to 128 MB is kept in
		// memory and written in 8 MB pieces once it is all there (or cut); a bigger one goes through a 16 MB write buffer.
		const bool in_memory = total <= (128ull << 20);
		std::vector<u8> held;

		if (in_memory)
		{
			held.reserve(static_cast<usz>(total));
		}
		else
		{
			out.buffer_writes(16ull << 20);
		}
		sha1_context ctx;
		sha1_starts(&ctx);
		u8 footer[32] = {};
		u64 done = 0;
		bool too_long = false;
		bool write_failed = false;
		auto last_report = clock::now() - 1s;
		int status = 0;

		// The next bytes of the package, for its SHA-1 and its footer
		const auto take = [&](const u8* data, usz n)
		{
			if (done < hashed)
			{
				sha1_update(&ctx, data, static_cast<usz>(std::min<u64>(n, hashed - done)));
			}

			for (u64 at = std::max(done, hashed); at < done + n; at++)
			{
				footer[at - hashed] = data[at - done];
			}

			done += n;
		};

		const auto start_over = [&]()
		{
			sha1_starts(&ctx);
			done = 0;
			out.trunc(0);
			out.seek(0);
		};

		if (const u64 there = out.size(); there > total)
		{
			start_over(); // (not of this package)
		}
		else if (there)
		{
			std::vector<u8> buf(1 << 20);

			while (done < there && !cancelled())
			{
				const u64 n = out.read(buf.data(), std::min<u64>(buf.size(), there - done));

				if (n == 0)
				{
					start_over(); // (it does not read)
					break;
				}

				take(buf.data(), static_cast<usz>(n));
			}

			if (done && !cancelled())
			{
				ps5::log::info("UPD", "%s: %llu of its %llu bytes are here from an earlier try: the download goes on behind them", part.c_str(),
					static_cast<unsigned long long>(done), static_cast<unsigned long long>(total));

				if (progress)
				{
					progress(done, total);
				}
			}
		}

		const u64 earlier = done;
		bool first = true;

		const bool ok = done == total || (!cancelled() && http_get(p.url, [&](const char* data, usz n)
		{
			if (std::exchange(first, false) && earlier && status != 206)
			{
				ps5::log::info("UPD", "%s: the server sends it from its beginning again", part.c_str());
				start_over();
			}

			if (cancelled())
			{
				return false;
			}

			if (done + n > total)
			{
				too_long = true;
				return false;
			}

			if (in_memory)
			{
				held.insert(held.end(), reinterpret_cast<const u8*>(data), reinterpret_cast<const u8*>(data) + n);
			}
			else if (out.write(data, n) != n)
			{
				write_failed = true;
				return false;
			}

			take(reinterpret_cast<const u8*>(data), n);

			if (progress && clock::now() - last_report >= 100ms)
			{
				last_report = clock::now();
				progress(done, total);
			}

			return true;
		}, cancelled, status, error, false, nullptr, done));

		if (in_memory && !write_failed && !too_long) // (what came before a stop too)
		{
			for (usz at = 0; at < held.size();)
			{
				const usz n = std::min<usz>(held.size() - at, 8u << 20);

				if (out.write(held.data() + at, n) != n)
				{
					write_failed = true;
					break;
				}

				at += n;
			}
		}

		held = {};
		out.close();

#ifdef RPCS3_PLATFORM_PS5
		if (storage.full())
		{
			write_failed = true; // (also when only the last buffer, written as the file closes, found no room)
			ps5::install::note_no_room(part);
		}
#endif

		const auto fail = [&](const std::string& why)
		{
			error = why;
			fs::remove_file(part);
			return false;
		};

		// Not whole, and nothing wrong with what came: it stays for the next try.
		const auto cut = [&](const std::string& why)
		{
			fs::stat_t left{};

			if (write_failed || !fs::get_stat(part, left) || !left.size)
			{
				return fail(why);
			}

			ps5::log::info("UPD", "%s: %llu of its %llu bytes came down and stay for the next try", part.c_str(), static_cast<unsigned long long>(left.size),
				static_cast<unsigned long long>(total));
			error = why;
			return false;
		};

		// An earlier try's bytes that lead nowhere (the server has no rest behind them, or the whole is wrong): once more, from nothing.
		const auto again = [&](const std::string& why)
		{
			ps5::log::warning("UPD", "%s: %s: it starts over", part.c_str(), why.c_str());
			return fs::remove_file(part) ? download(p, path, progress, cancelled, error) : fail(why);
		};

		if (cancelled())
		{
			return cut("stopped");
		}

		if (write_failed)
		{
			return fail(fmt::format("%s could not be written (the disk is full?)", part));
		}

		if (too_long)
		{
			return fail(fmt::format("the server sent more than the list's %llu bytes", static_cast<unsigned long long>(total)));
		}

		if (!ok)
		{
			return earlier && status == 416 ? again(error) : cut(error);
		}

		if (done != total)
		{
			return cut(fmt::format("%llu of %llu bytes came down", static_cast<unsigned long long>(done), static_cast<unsigned long long>(total)));
		}

		u8 digest[20];
		sha1_finish(&ctx, digest);
		const std::string got = hex_of(digest, sizeof(digest));

		if (got != p.sha1)
		{
			const std::string why = fmt::format("its SHA-1 is %s, the list says %s", got, p.sha1);
			return earlier ? again(why) : fail(why);
		}

		if (std::memcmp(digest, footer, sizeof(digest)) != 0)
		{
			return fail(fmt::format("its SHA-1 %s is not the one in its own footer (%s)", got, hex_of(footer, 20)));
		}

		if (!fs::rename(part, path, true))
		{
			return fail(fmt::format("%s cannot be renamed: %s", part, fs::g_tls_error));
		}

		if (progress)
		{
			progress(total, total);
		}

		return true;
	}

	bool fetch_https(const std::string& url, usz max_bytes, std::string& body, int& status, std::string& error, const std::function<bool()>& cancelled)
	{
		body.clear();
		bool too_big = false;
		const bool ok = http_get(url, [&](const char* data, usz n)
		{
			if (body.size() + n > max_bytes)
			{
				too_big = true;
				return false;
			}

			body.append(data, n);
			return true;
		}, cancelled, status, error, true);

		if (too_big)
		{
			error = fmt::format("the answer is bigger than %u bytes", max_bytes);
			body.clear();
			return false;
		}

		if (!ok)
		{
			body.clear();
		}

		return ok;
	}

	bool request_https(const std::string& method, const std::string& url, const std::string& headers, const std::string& request_body, usz max_bytes,
		std::string& body, int& status, std::string& error, const std::function<bool()>& cancelled)
	{
		body.clear();
		bool too_big = false;
		http_extra extra;
		extra.method = method;
		extra.headers = headers;
		extra.body = request_body;
		extra.any_status = true;
		const bool ok = http_get(url, [&](const char* data, usz n)
		{
			if (body.size() + n > max_bytes)
			{
				too_big = true;
				return false;
			}

			body.append(data, n);
			return true;
		}, cancelled, status, error, true, &extra);

		if (too_big)
		{
			error = fmt::format("the answer is bigger than %u bytes", max_bytes);
			body.clear();
			return false;
		}

		return ok;
	}
}
