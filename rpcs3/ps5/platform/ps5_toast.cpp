// RPCS3-PS5: notifications the way the console shows its own (see ps5_toast.h).
//
// The notification's JSON follows the shape the console's notification overlay expects for a local notification: the PS5 payload
// SDK's notify sample (rawData with viewTemplateType, channelType, useCaseId and viewData; createdDateTime; localNotificationId),
// with what PS5SX2 found on the console on 2026-10-05: only a notification sent as logged shows; the "Trophies" and
// "ServiceFeedback" channels show during a game; rawData.soundEffect "psfx_trophy_toast" plays the trophy ding and
// "psfx_platinum_trophy_toast" the platinum trophy's; the picture can be a PNG named by its path under /data; and the first
// notifications of a game, sent in its first seconds, showed without their pictures. ShadowMountPlus's TOASTS.md documents the
// fields (an empty localNotificationId is refused; times are UTC ISO 8601 ending in Z).
//
// 2026-10-07 (AI-assisted): the relay, sent from a PC to the console's loader, wrote a trophy's picture under /data/rpcs3-ps5/
// and posted the notification ("[notification] Post7 ... logged= 1" in the klog); the loader closed the connection 3.2 s later.
//
// 2026-11-05 (AI-assisted): on the owner's PS5 Pro (firmware 11.40, OnionHEN set-up) the system's interface has no /data: it
// failed to open every picture ("[SceShellUI][Pss] scePssNativeFileOpen - Failed to open file(/data/rpcs3-ps5/toasts/...) error
// code(-2147352574)", ENOENT). The relay now names the picture /user/data/... (the same folder) when that path shows the file,
// as PS5SX2 2.40 does (toast_relay/ps5_toast_relay.c, ui_path); the JSON built here still names the /data/... path it writes.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_toast.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/logging/ps5_log.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <thread>

#ifdef RPCS3_PS5_TOAST_RELAY
// The relay program (toast_relay/ps5_toast_relay.c), built with the payload SDK by rpcs3/ps5/CMakeLists.txt.
__asm__(".section .rodata.rpcs3_ps5_toast_relay,\"a\",@progbits\n"
	".balign 16\n"
	".global rpcs3_ps5_toast_relay\nrpcs3_ps5_toast_relay:\n"
	".incbin \"" RPCS3_PS5_TOAST_RELAY "\"\n"
	".global rpcs3_ps5_toast_relay_end\nrpcs3_ps5_toast_relay_end:\n"
	".byte 0\n"
	".previous\n");
extern "C" const u8 rpcs3_ps5_toast_relay[];
extern "C" const u8 rpcs3_ps5_toast_relay_end[];
#endif

namespace
{
	using clock_type = std::chrono::steady_clock;

	// The relay's g_toast (toast_relay/ps5_toast_relay.c): its marker in the file, its size, and the header the title writes there.
	[[maybe_unused]] constexpr char k_marker[] = "PS5SX3-TOAST-RELAY-1";
	[[maybe_unused]] constexpr usz k_room = 768 * 1024;
	[[maybe_unused]] constexpr u32 k_magic = 0x54535054; // "TPST"

	struct relay_header
	{
		u32 magic;
		u32 header_size;
		u32 json_size;
		u32 icon_size;
		char icon_path[464];
	};
	static_assert(sizeof(relay_header) == 480);

	// The ELF loader's port (elfldr's, etaHEN's: the one every PS5 payload is sent to).
	[[maybe_unused]] constexpr u16 k_loader_port = 9021;

	// A rich notification waits for the one before it to have been shown for a while: the console shows each for about five
	// seconds, and the relay itself takes three.
	constexpr auto k_gap = std::chrono::milliseconds(6000);
	constexpr usz k_max_queued = 32;

	struct shared_state
	{
		std::mutex mutex;
		std::condition_variable wake;
		std::condition_variable idle;
		std::deque<ps5::toast::rich_toast> queue;
		bool started = false;
		bool sending = false;
		clock_type::time_point hold_until{};
	};

	// Never freed: the worker waits on it for as long as the title runs.
	shared_state& state()
	{
		static shared_state* const s = new shared_state();
		return *s;
	}

	// "\"...\"": UTF-8 passes through (an invalid sequence becomes '?', since the console's JSON parser would refuse the whole
	// notification), quotes and backslashes are escaped, control characters written as \uXXXX.
	std::string quote(std::string_view s)
	{
		std::string out = "\"";
		out.reserve(s.size() + 2);

		for (usz i = 0; i < s.size();)
		{
			const u8 c = static_cast<u8>(s[i]);

			if (c < 0x80)
			{
				if (c == '"' || c == '\\')
				{
					out += '\\';
					out += static_cast<char>(c);
				}
				else if (c == '\n')
				{
					out += "\\n";
				}
				else if (c < 0x20 || c == 0x7f)
				{
					char esc[8];
					std::snprintf(esc, sizeof(esc), "\\u%04x", c);
					out += esc;
				}
				else
				{
					out += static_cast<char>(c);
				}

				i++;
				continue;
			}

			// A multi-byte sequence: its length from the lead byte, then that many continuation bytes, the second within the range that
			// keeps it from being an overlong form, a UTF-16 surrogate or above U+10FFFF (RFC 3629's table).
			const usz len = c >= 0xf0 && c <= 0xf4 ? 4 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xc2 && c <= 0xdf ? 2 : 0;
			bool ok = len != 0 && i + len <= s.size();

			if (ok)
			{
				const u8 second = static_cast<u8>(s[i + 1]);
				const u8 low = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
				const u8 high = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
				ok = second >= low && second <= high;
			}

			for (usz k = 1; ok && k < len; k++)
			{
				ok = (static_cast<u8>(s[i + k]) & 0xc0) == 0x80;
			}

			if (ok)
			{
				out.append(s.substr(i, len));
				i += len;
			}
			else
			{
				out += '?';
				i++;
			}
		}

		out += '"';
		return out;
	}

#ifdef RPCS3_PS5_TOAST_RELAY
	// Where g_toast is in the embedded file: the marker, then zeros to the end of the array. umax when the file does not look right.
	usz relay_offset()
	{
		static const usz offset = []() -> usz
		{
			const usz size = static_cast<usz>(rpcs3_ps5_toast_relay_end - rpcs3_ps5_toast_relay);
			const usz marker_size = sizeof(k_marker) - 1;

			for (usz i = 0; i + k_room <= size; i++)
			{
				if (std::memcmp(rpcs3_ps5_toast_relay + i, k_marker, marker_size) != 0)
				{
					continue;
				}

				usz j = i + marker_size;

				while (j < i + k_room && rpcs3_ps5_toast_relay[j] == 0)
				{
					j++;
				}

				if (j == i + k_room)
				{
					return i;
				}
			}

			return umax;
		}();

		return offset;
	}

	// Sends the relay with this notification to the ELF loader and waits until the loader closes the connection (the program has
	// ended: the notification is out), at most a few seconds. False (with why) when the loader could not be reached.
	bool send_relay(const std::string& json, const std::string& icon_path, const std::vector<u8>& icon, std::string& why)
	{
		const usz offset = relay_offset();

		if (offset == umax)
		{
			why = "the embedded relay has no room for the notification";
			return false;
		}

		if (sizeof(relay_header) + json.size() + 1 > k_room)
		{
			why = fmt::format("the notification is too large for the relay (%u bytes)", json.size());
			return false;
		}

		// A picture that does not fit is left out (the notification shows without it).
		const bool with_icon = !icon.empty() && !icon_path.empty() && sizeof(relay_header) + json.size() + 1 + icon.size() <= k_room;

		std::vector<u8> elf(rpcs3_ps5_toast_relay, rpcs3_ps5_toast_relay_end);
		relay_header header{};
		header.magic = k_magic;
		header.header_size = sizeof(relay_header);
		header.json_size = static_cast<u32>(json.size());
		header.icon_size = with_icon ? static_cast<u32>(icon.size()) : 0;

		if (with_icon)
		{
			std::snprintf(header.icon_path, sizeof(header.icon_path), "%s", icon_path.c_str());
		}

		u8* const room = elf.data() + offset;
		std::memcpy(room, &header, sizeof(header));
		std::memcpy(room + sizeof(header), json.data(), json.size());
		room[sizeof(header) + json.size()] = 0;

		if (with_icon)
		{
			std::memcpy(room + sizeof(header) + json.size() + 1, icon.data(), icon.size());
		}

		const int fd = ::socket(AF_INET, SOCK_STREAM, 0);

		if (fd < 0)
		{
			why = fmt::format("no socket (errno %d)", errno);
			return false;
		}

		// Every wait ends after 2 s; the loader on the console's own address answers or refuses at once.
		timeval tv{};
		tv.tv_sec = 2;
		::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

		sockaddr_in address{};
		address.sin_family = AF_INET;
		address.sin_port = htons(k_loader_port);
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

		if (::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
		{
			why = fmt::format("no ELF loader on 127.0.0.1:%u (errno %d)", k_loader_port, errno);
			::close(fd);
			return false;
		}

		for (usz sent = 0; sent < elf.size();)
		{
			const ssize_t n = ::send(fd, elf.data() + sent, elf.size() - sent, 0);

			if (n <= 0)
			{
				why = fmt::format("the loader stopped taking the relay after %u of %u bytes (errno %d)", sent, elf.size(), errno);
				::close(fd);
				return false;
			}

			sent += static_cast<usz>(n);
		}

		::shutdown(fd, SHUT_WR);

		// The loader keeps the connection until the program ends (about 3 s after it posted the notification).
		const auto deadline = clock_type::now() + std::chrono::seconds(6);

		while (clock_type::now() < deadline)
		{
			char buffer[256];
			const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);

			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
			{
				break;
			}
		}

		::close(fd);
		return true;
	}
#endif

	void send(ps5::toast::rich_toast& t)
	{
		const auto start = clock_type::now();
		timespec now{};
		::clock_gettime(CLOCK_REALTIME, &now);
		const s64 unix_ms = static_cast<s64>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
		static u32 serial = 0;
		const u32 id = serial++;
		std::string icon_path = t.icon_png.empty() ? std::string() : ps5::toast::icon_path_for(t.icon_png);
		std::string json = ps5::toast::make_json(t, icon_path, unix_ms, id);

		// A picture that does not fit in the relay with the notification is left out, and so is its name in the JSON (the console
		// would show an empty frame for a file that is not there).
		if (!icon_path.empty() && sizeof(relay_header) + json.size() + 1 + t.icon_png.size() > k_room)
		{
			ps5::log::warning("TOAST", "\"%s\": its %zu-byte picture is too large for the relay; the notification goes without it", t.message.c_str(), t.icon_png.size());
			icon_path.clear();
			json = ps5::toast::make_json(t, icon_path, unix_ms, id);
		}

#ifdef RPCS3_PS5_TOAST_RELAY
		std::string why;

		if (send_relay(json, icon_path, t.icon_png, why))
		{
			const std::string picture = icon_path.empty() ? std::string("no picture") : fmt::format("a %u-byte picture as %s", t.icon_png.size(), icon_path);
			ps5::log::info("TOAST", "\"%s\" / \"%s\": posted through the ELF loader in %.1f s (%zu bytes of JSON, %s)", t.message.c_str(),
				t.sub_message.c_str(), std::chrono::duration<double>(clock_type::now() - start).count(), json.size(), picture.c_str());
			return;
		}

		ps5::log::warning("TOAST", "%s: \"%s\" goes out as a plain notification, without its picture or sound", why.c_str(), t.message.c_str());
#else
		// The host harness has no relay: its log shows what the console would have been sent (tools/ps5/host/test-trophies.sh checks it).
		ps5::log::info("TOAST", "no relay in this build: the notification's JSON would be %s", json.c_str());
		static_cast<void>(start);
#endif

		ps5::platform::notify(t.sub_message.empty() ? t.message : t.message + "\n" + t.sub_message);
	}

	void* worker(void*)
	{
		shared_state& s = state();
		clock_type::time_point last_send{};
		bool sent_once = false;

		for (;;)
		{
			ps5::toast::rich_toast t;
			clock_type::time_point hold{};

			{
				std::unique_lock lock(s.mutex);
				s.wake.wait(lock, [&] { return !s.queue.empty(); });
				t = std::move(s.queue.front());
				s.queue.pop_front();
				hold = s.hold_until;
				s.sending = true;
			}

			const auto when = sent_once ? std::max(hold, last_send + k_gap) : hold;

			if (when > clock_type::now())
			{
				std::this_thread::sleep_until(when);
			}

			last_send = clock_type::now();
			sent_once = true;
			send(t);

			{
				std::lock_guard lock(s.mutex);
				s.sending = false;
			}

			s.idle.notify_all();
		}

		return nullptr;
	}
}

namespace ps5::toast
{
	std::string make_json(const rich_toast& t, const std::string& icon_path, s64 unix_ms, u32 serial)
	{
		const time_t seconds = static_cast<time_t>(unix_ms / 1000);
		std::tm tm{};
		::gmtime_r(&seconds, &tm);
		char created[40];
		std::snprintf(created, sizeof(created), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
			tm.tm_min, tm.tm_sec, static_cast<int>(unix_ms % 1000));

		// A number the console has not seen from this title lately (it must not be empty).
		const u64 id = 100000000ull + (static_cast<u64>(seconds) % 800000ull) * 1000ull + serial % 1000u;

		std::string j = "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\",\"channelType\":" +
			quote(t.channel.empty() ? channel_service : t.channel) + ",\"useCaseId\":\"IDC\",";

		if (!t.sound.empty())
		{
			j += "\"soundEffect\":" + quote(t.sound) + ",";
		}

		j += "\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,\"viewData\":{";

		if (!icon_path.empty())
		{
			j += "\"icon\":{\"type\":\"Url\",\"parameters\":{\"url\":" + quote(icon_path) + "}},";
		}

		j += "\"message\":{\"body\":" + quote(t.message) + "}";

		if (!t.sub_message.empty())
		{
			j += ",\"subMessage\":{\"body\":" + quote(t.sub_message) + "}";
		}

		j += "}},\"createdDateTime\":" + quote(created) + ",\"localNotificationId\":" + quote(std::to_string(id)) + "}";
		return j;
	}

	std::string icon_path_for(const std::vector<u8>& png)
	{
		// FNV-1a, 64 bits: the same picture gets the same name, so the relay writes it once.
		u64 h = 0xcbf29ce484222325ull;

		for (const u8 b : png)
		{
			h = (h ^ b) * 0x100000001b3ull;
		}

		return fmt::format("/data/rpcs3-ps5/toasts/%016x.png", h);
	}

	bool has_relay()
	{
#ifdef RPCS3_PS5_TOAST_RELAY
		return relay_offset() != umax;
#else
		return false;
#endif
	}

	void hold(u32 seconds)
	{
		shared_state& s = state();
		std::lock_guard lock(s.mutex);
		s.hold_until = clock_type::now() + std::chrono::seconds(seconds);
	}

	bool flush(u32 timeout_ms)
	{
		shared_state& s = state();
		std::unique_lock lock(s.mutex);
		return s.idle.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return s.queue.empty() && !s.sending; });
	}

	bool post(rich_toast t)
	{
		shared_state& s = state();
		std::lock_guard lock(s.mutex);

		if (!s.started)
		{
			pthread_attr_t attr;
			pthread_attr_init(&attr);
			pthread_attr_setstacksize(&attr, 256 * 1024);
			pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
			pthread_t thread;
			const int r = pthread_create(&thread, &attr, worker, nullptr);
			pthread_attr_destroy(&attr);

			if (r != 0)
			{
				ps5::log::error("TOAST", "no thread for the notifications (error %d): \"%s\" is not shown", r, t.message.c_str());
				return false;
			}

			s.started = true;
		}

		if (s.queue.size() >= k_max_queued)
		{
			ps5::log::warning("TOAST", "%zu notifications wait already: \"%s\" is not shown", s.queue.size(), t.message.c_str());
			return false;
		}

		s.queue.push_back(std::move(t));
		s.wake.notify_one();
		return true;
	}
}
