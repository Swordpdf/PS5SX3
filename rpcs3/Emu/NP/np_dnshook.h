#pragma once

#include <unordered_map>
#include <queue>
#include <vector>
#include <optional>
#ifdef RPCS3_PLATFORM_PS5
#include <atomic>
#include <memory>
#include <mutex>
#endif

#include "util/types.hpp"
#include "Utilities/mutex.h"

namespace np
{
#ifdef RPCS3_PLATFORM_PS5
	namespace dns_fallback
	{
		class forwarder; // np_dns_fallback.h
	}
#endif

	class dnshook
	{
	public:
		dnshook();
		~dnshook(); // (PS5SX3 TB23: in np_dnshook.cpp, where the secondary DNS fallback's type is whole)

		void add_dns_spy(u32 sock);
		void remove_dns_spy(u32 sock);

		bool is_dns(u32 sock);
		bool is_dns_queue(u32 sock);

		std::vector<u8> get_dns_packet(u32 sock);
		s32 analyze_dns_packet(s32 s, const u8* buf, u32 len);

#ifdef RPCS3_PLATFORM_PS5
		// PS5SX3 TB23: a lookup the game sends to its DNS server `dns_ip` goes to the secondary DNS server's fallback (np_dns_fallback.h):
		// the DNS server is asked, then `secondary_dns_ip` when it gives no answer, and the reply waits in the socket's queue as the IP swap
		// list's do. False when it is no DNS message (the caller sends it as before then).
		bool forward_dns_query(s32 s, const u8* buf, u32 len, u32 dns_ip, u32 secondary_dns_ip);

		// A reply waits in the socket's queue (the IP swap list's, or the fallback's): what select() and the network thread look at, as no
		// native socket has it. has_queued() is the quick look first: a reply waits for some socket.
		bool has_dns_packet(u32 sock);
		bool has_queued() const { return m_queued.load() != 0; }
#endif

	private:
		std::optional<u32> get_redir(const std::string& hostname);

	private:
		shared_mutex mutex;
		std::unordered_map<s32, std::queue<std::vector<u8>>> m_dns_spylist;
		std::vector<std::pair<std::string, u32>> m_redirs;
#ifdef RPCS3_PLATFORM_PS5
		std::atomic<u32> m_queued{0}; // replies in all the sockets' queues
		std::mutex m_fallback_mutex;
		std::unique_ptr<dns_fallback::forwarder> m_fallback; // last: its thread is stopped and joined before the members above go
#endif
	};
} // namespace np
