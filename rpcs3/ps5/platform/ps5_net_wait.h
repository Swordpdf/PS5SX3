// RPCS3-PS5: waits on the network that end when the caller says stop, or soon by themselves (ps5_updates.cpp's client). (AI-assisted)
//
// The console gives a name 30 s when its DNS server says nothing, and a connection 75 s when the other side says nothing, and neither can be
// told to stop. The menu waits for the threads that fetch (the game updates, the update check, the patches) when a game starts, when "Scan for
// games" begins again and when PS5SX3 closes, so in 1.0 all of those stood still as long: a game started right after the menu came up kept a
// black screen for 36 to 80 s on a console whose DNS or firewall drops Sony's servers, and most people closed PS5SX3 before that.
//
//   - ready(): a socket's next step, in steps of 100 ms.
//   - connect_to(): a connection on a non-blocking socket (ps5_socket.h: Sony's SO_NBIO, which 1.0's consoles take).
//   - lookups: the console's own lookup on a thread of its own, which is left to its 30 s when nobody waits for it any more.
//
// Plain C++ on POSIX sockets: tools/ps5/tests/test-net-wait-ps5.sh runs it on the host.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace ps5::netwait
{
	using clock = std::chrono::steady_clock;
	using stop_fn = std::function<bool()>;

	constexpr std::chrono::milliseconds k_step{100};  // a stop is noticed within this
	constexpr std::chrono::seconds k_lookup{5};       // the console's DNS server says nothing: it is not waited for any longer
	constexpr std::chrono::seconds k_connect{15};     // the other side does not take the connection (as the session reports', lg_https.c)

	inline bool told(const stop_fn& stop)
	{
		return stop && stop();
	}

	inline std::chrono::milliseconds step_until(clock::time_point until)
	{
		return std::clamp(std::chrono::ceil<std::chrono::milliseconds>(until - clock::now()), std::chrono::milliseconds(0), k_step);
	}

	// The socket can go on (or has an error for the caller's next call to say): true. False when told to stop, or at `until`.
	inline bool ready(int fd, short events, const stop_fn& stop, clock::time_point until)
	{
		while (!told(stop) && clock::now() < until)
		{
			pollfd p{fd, events, 0};
			const int n = ::poll(&p, 1, static_cast<int>(step_until(until).count()));

			if (n > 0)
			{
				return true;
			}

			if (n < 0 && errno != EINTR)
			{
				std::this_thread::sleep_for(step_until(until)); // (never a loop without a pause)
				return !told(stop);
			}
		}

		return false;
	}

	// connect(), given up when told to stop (ECANCELED) or at `until` (ETIMEDOUT). 0 when connected, else the errno. On a blocking socket it is
	// connect() itself.
	inline int connect_to(int fd, const sockaddr* to, socklen_t size, const stop_fn& stop, clock::time_point until)
	{
		if (::connect(fd, to, size) == 0)
		{
			return 0;
		}

		if (errno != EINPROGRESS && errno != EWOULDBLOCK && errno != EALREADY && errno != EINTR)
		{
			return errno;
		}

		if (!ready(fd, POLLOUT, stop, until))
		{
			return told(stop) ? ECANCELED : ETIMEDOUT;
		}

		int error = 0;
		socklen_t len = sizeof(error);
		return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) == 0 ? error : 0; // (not to be had: the request that follows says it)
	}

	class lookups
	{
	public:
		struct answer
		{
			int code = EAI_AGAIN; // getaddrinfo's: 0 with an address
			in_addr_t ip = 0;
		};

		using ask_fn = std::function<answer(const std::string& host)>;

		explicit lookups(ask_fn ask)
			: m_ask(std::move(ask))
		{
		}

		// The console's answer for `host`; nothing when told to stop, or when none came within `patience` of the question. A question still open is
		// joined and its time counts from when it was asked: what was waited for already is not waited for again.
		std::optional<answer> get(const std::string& host, const stop_fn& stop, std::chrono::milliseconds patience = k_lookup)
		{
			std::shared_ptr<question> q;
			{
				std::lock_guard lock(m_mutex);
				std::shared_ptr<question>& open = m_open[host];

				if (!open || clock::now() - open->asked > std::chrono::minutes(1)) // (an old one nobody waited for says nothing about now)
				{
					open = std::make_shared<question>(m_ask, host);

					if (!start(open))
					{
						open.reset();
					}
				}

				q = open;
			}

			if (!q)
			{
				return m_ask(host); // (no thread to be had: waited for as long as the console takes)
			}

			std::unique_lock lock(q->mutex);

			while (!q->result)
			{
				if (told(stop) || clock::now() >= q->asked + patience)
				{
					return std::nullopt; // (the question stays open: its answer may still come)
				}

				q->wake.wait_for(lock, step_until(q->asked + patience));
			}

			const answer a = *q->result;
			lock.unlock();

			std::lock_guard lock_open(m_mutex);

			if (const auto it = m_open.find(host); it != m_open.end() && it->second == q)
			{
				m_open.erase(it); // (answered: the next one asks again)
			}

			return a;
		}

	private:
		struct question
		{
			question(ask_fn a, std::string h)
				: ask(std::move(a))
				, host(std::move(h))
			{
			}

			const ask_fn ask;
			const std::string host;
			const clock::time_point asked = clock::now();
			std::mutex mutex;
			std::condition_variable wake;
			std::optional<answer> result; // (mutex)
		};

		static void* asker(void* arg)
		{
			const std::unique_ptr<std::shared_ptr<question>> own(static_cast<std::shared_ptr<question>*>(arg));
			question& q = **own;
			const answer a = q.ask(q.host);

			std::lock_guard lock(q.mutex);
			q.result = a;
			q.wake.notify_all();
			return nullptr;
		}

		// The question on a thread that nobody joins. (pthread_create says when there is none; std::thread would throw, and the title is built without
		// exceptions: ps5_async_append.h)
		static bool start(const std::shared_ptr<question>& q)
		{
			auto own = std::make_unique<std::shared_ptr<question>>(q);
			pthread_t thread;

			if (::pthread_create(&thread, nullptr, &asker, own.get()) != 0)
			{
				return false;
			}

			static_cast<void>(own.release());
			::pthread_detach(thread);
			return true;
		}

		const ask_fn m_ask;
		std::mutex m_mutex;
		std::map<std::string, std::shared_ptr<question>> m_open;
	};
}
