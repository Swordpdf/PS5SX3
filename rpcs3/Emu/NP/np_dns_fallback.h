#pragma once

// PS5SX3 TB23 (AI-assisted; the owner: "some games that run online on custom servers need a secondary dns to be set. can we add that
// functionality to the xmb?"): the secondary DNS server of a PS3's network settings.
//
// RPCS3 has one DNS server (Net: DNS address). The game is told it is both its primary and its secondary DNS (cellNetCtl), and its resolver
// (libnet, which reads the one server from sys_net_infoctl) sends every lookup there. So a revival server's DNS that is down, or that refuses
// the names it does not serve, left the game with no answer, where a PS3 would have asked its secondary. With Net: Secondary DNS address set,
// np_dnshook hands each lookup the game sends to its DNS server to this forwarder. It asks the DNS server, and the secondary when the DNS
// server gives no reply in time (first_wait) or replies SERVFAIL, NOTIMP or REFUSED (BIND's res_send asks its next server then; NXDOMAIN is
// an answer, as it is to a resolver). The reply goes back to the game's socket as the DNS server's (np_dnshook's queue, as its IP swap list's
// answers do). A late reply from the DNS server still counts while the secondary is asked. With no secondary set nothing here runs.
//
// Plain POSIX sockets and std::thread, no RPCS3 types: tools/ps5/tests/dnsfallback tests it on the host against two stand-in servers.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace np::dns_fallback
{
	// A DNS server: its IPv4 address as in in_addr.s_addr (network order) and its port in host order (53; the host test uses its own).
	struct server
	{
		std::uint32_t ip = 0;
		std::uint16_t port = 53;
	};

	enum class reply_kind
	{
		not_ours, // too short, not a reply, or another query's
		answer,   // the answer, NXDOMAIN too
		try_next, // SERVFAIL, NOTIMP or REFUSED: the next server is asked
	};

	inline std::uint16_t message_id(const std::uint8_t* msg, std::size_t len)
	{
		return len >= 2 ? static_cast<std::uint16_t>(msg[0] << 8 | msg[1]) : 0;
	}

	// What a datagram that came back is, for the query whose ID is `id`.
	inline reply_kind classify_reply(const std::uint8_t* msg, std::size_t len, std::uint16_t id)
	{
		if (len < 12 || message_id(msg, len) != id || !(msg[2] & 0x80))
		{
			return reply_kind::not_ours;
		}

		const unsigned rcode = msg[3] & 0x0fu;
		return rcode == 2 || rcode == 4 || rcode == 5 ? reply_kind::try_next : reply_kind::answer;
	}

	// Whose reply the game gets.
	enum class answered_by
	{
		first,          // the DNS server's answer
		second,         // the secondary's answer, after the DNS server failed or gave no reply in time
		first_failure,  // the DNS server's failure reply: the secondary gave nothing better
		second_failure, // the secondary's failure reply
		nobody,         // no reply from either: nothing is given, and the game's resolver times out as with a server that is down
	};

	class forwarder
	{
	public:
		// Called on the forwarder's thread once for every query: the reply for the game's socket `sock` (empty when nobody replied).
		using deliver_fn = std::function<void(std::int32_t sock, std::vector<std::uint8_t> reply, answered_by who, const server& first, const server& second)>;

		explicit forwarder(deliver_fn deliver, std::chrono::milliseconds first_wait = std::chrono::milliseconds(1500),
			std::chrono::milliseconds second_wait = std::chrono::milliseconds(2500))
			: m_deliver(std::move(deliver))
			, m_first_wait(first_wait)
			, m_second_wait(second_wait)
		{
			m_thread = std::thread([this] { run(); }); // last: the members above exist
		}

		// Stops the thread: the queries still on their way get no reply from here (the game's resolver times out).
		~forwarder()
		{
			{
				std::lock_guard lock(m_mutex);
				m_stop = true;
			}

			m_cv.notify_all();

			if (m_thread.joinable())
			{
				m_thread.join();
			}
		}

		forwarder(const forwarder&) = delete;
		forwarder& operator=(const forwarder&) = delete;

		// Queues a query, a DNS message the game sent to `first`: false when it is no DNS message (it is sent as before then).
		bool forward(std::int32_t sock, const std::uint8_t* query, std::size_t len, const server& first, const server& second)
		{
			if (!query || len < 12 || len > 4096)
			{
				return false;
			}

			{
				std::lock_guard lock(m_mutex);

				if (m_stop)
				{
					return false;
				}

				job j;
				j.sock = sock;
				j.query.assign(query, query + len);
				j.first = first;
				j.second = second;
				m_incoming.push_back(std::move(j));
			}

			m_cv.notify_one();
			return true;
		}

	private:
		using clock = std::chrono::steady_clock;

		struct job
		{
			std::int32_t sock = 0;
			std::vector<std::uint8_t> query;
			server first;
			server second;
			int fd = -1;
			int stage = 0; // 0: waiting for the DNS server; 1: for the secondary (and still for a late reply of the DNS server)
			clock::time_point deadline{};
			std::vector<std::uint8_t> failure; // a failure reply kept while the next server is asked
			bool failure_from_second = false;
			bool done = false;
		};

		static bool send_to(int fd, const std::vector<std::uint8_t>& msg, const server& to)
		{
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(to.port);
			addr.sin_addr.s_addr = to.ip;
			return ::sendto(fd, msg.data(), msg.size(), 0, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == static_cast<ssize_t>(msg.size());
		}

		static bool is_from(const sockaddr_in& from, const server& s)
		{
			return from.sin_family == AF_INET && from.sin_addr.s_addr == s.ip && ntohs(from.sin_port) == s.port;
		}

		void finish(job& j, std::vector<std::uint8_t> reply, answered_by who)
		{
			if (j.fd >= 0)
			{
				::close(j.fd);
				j.fd = -1;
			}

			j.done = true;
			m_deliver(j.sock, std::move(reply), who, j.first, j.second);
		}

		// No better reply is coming: the failure reply kept, or nothing.
		void conclude(job& j)
		{
			if (!j.failure.empty())
			{
				const answered_by who = j.failure_from_second ? answered_by::second_failure : answered_by::first_failure;
				finish(j, std::move(j.failure), who);
				return;
			}

			finish(j, {}, answered_by::nobody);
		}

		// The DNS server failed, gave no reply in time, or could not be sent to: the secondary is asked.
		void ask_second(job& j)
		{
			j.stage = 1;
			j.deadline = clock::now() + m_second_wait;

			if (j.fd < 0 || !send_to(j.fd, j.query, j.second))
			{
				conclude(j);
			}
		}

		void start(job& j)
		{
			j.fd = ::socket(AF_INET, SOCK_DGRAM, 0);

			if (j.fd < 0)
			{
				finish(j, {}, answered_by::nobody);
				return;
			}

			::fcntl(j.fd, F_SETFL, ::fcntl(j.fd, F_GETFL, 0) | O_NONBLOCK);
			j.stage = 0;
			j.deadline = clock::now() + m_first_wait;

			if (!send_to(j.fd, j.query, j.first))
			{
				ask_second(j);
			}
		}

		void on_reply(job& j, const std::uint8_t* msg, std::size_t len, const sockaddr_in& from)
		{
			const bool from_first = is_from(from, j.first);
			const bool from_second = !from_first && is_from(from, j.second);

			if (!from_first && !from_second)
			{
				return; // a datagram from elsewhere
			}

			switch (classify_reply(msg, len, message_id(j.query.data(), j.query.size())))
			{
			case reply_kind::not_ours:
				return;
			case reply_kind::answer:
				finish(j, std::vector<std::uint8_t>(msg, msg + len), from_first ? answered_by::first : answered_by::second);
				return;
			case reply_kind::try_next:
				if (from_second)
				{
					finish(j, std::vector<std::uint8_t>(msg, msg + len), answered_by::second_failure);
				}
				else if (j.stage == 0)
				{
					j.failure.assign(msg, msg + len);
					j.failure_from_second = false;
					ask_second(j);
				}
				else if (j.failure.empty())
				{
					j.failure.assign(msg, msg + len); // a late failure of the DNS server, while the secondary is asked
					j.failure_from_second = false;
				}
				return;
			}
		}

		void run()
		{
			std::vector<job> active;
			std::vector<pollfd> fds;
			std::vector<std::uint8_t> buf(4096);

			while (true)
			{
				std::vector<job> fresh;

				{
					std::unique_lock lock(m_mutex);

					if (active.empty())
					{
						m_cv.wait(lock, [this] { return m_stop || !m_incoming.empty(); });
					}

					if (m_stop)
					{
						break;
					}

					while (!m_incoming.empty())
					{
						fresh.push_back(std::move(m_incoming.front()));
						m_incoming.pop_front();
					}
				}

				// (started and delivered outside the lock: the delivery takes np_dnshook's own lock)
				for (job& j : fresh)
				{
					start(j);
					active.push_back(std::move(j));
				}

				std::erase_if(active, [](const job& j) { return j.done; });

				if (active.empty())
				{
					continue;
				}

				// Wait for a reply, at most until the nearest deadline and 20 ms (new queries are looked for in between).
				fds.resize(active.size());
				clock::time_point nearest = active.front().deadline;

				for (std::size_t i = 0; i < active.size(); i++)
				{
					fds[i] = pollfd{active[i].fd, POLLIN, 0};
					nearest = std::min(nearest, active[i].deadline);
				}

				const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(nearest - clock::now()).count();
				::poll(fds.data(), static_cast<nfds_t>(fds.size()), static_cast<int>(std::clamp<long long>(left, 0, 20)));

				for (std::size_t i = 0; i < active.size(); i++)
				{
					job& j = active[i];

					// One datagram a round, the one poll() saw; more of them make the next poll() return at once. Not until EAGAIN: the socket blocks in
					// a title (fcntl(F_SETFL) on a socket answers EACCES there, ps5_socket.h), and once the DNS server had refused a name, the read
					// after its reply waited for the secondary's for good when that was lost: no lookup was answered any more, no deadline counted,
					// and the game's end waited for this thread.
					if (fds[i].revents & (POLLIN | POLLERR))
					{
						sockaddr_in from{};
						socklen_t from_len = sizeof(from);

						// (n < 0: an ICMP error of the last send: the deadline decides)
						if (const ssize_t n = ::recvfrom(j.fd, buf.data(), buf.size(), 0, reinterpret_cast<sockaddr*>(&from), &from_len); n >= 0)
						{
							on_reply(j, buf.data(), static_cast<std::size_t>(n), from);
						}
					}

					if (!j.done && clock::now() >= j.deadline)
					{
						if (j.stage == 0)
						{
							ask_second(j);
						}
						else
						{
							conclude(j);
						}
					}
				}

				std::erase_if(active, [](const job& j) { return j.done; });
			}

			for (job& j : active)
			{
				if (j.fd >= 0)
				{
					::close(j.fd);
				}
			}
		}

		deliver_fn m_deliver;
		std::chrono::milliseconds m_first_wait;
		std::chrono::milliseconds m_second_wait;
		std::mutex m_mutex;
		std::condition_variable m_cv;
		std::deque<job> m_incoming;
		bool m_stop = false;
		std::thread m_thread; // last: started once the members above exist
	};
} // namespace np::dns_fallback
