// PS5SX3 TB23 (AI-assisted): Rock Band 3's Pro Guitar from a Wii Fender Mustang, through the USB pad reader (ps5_usb_pad.h).
//
// The Wii Mustang's USB receiver (1bad:3430) sends 27-byte reports on its interrupt IN endpoint 0x81, about 125 a second, in the same
// layout as the PS3 MIDI Pro Adapter in its 17-fret (Mustang) mode: buttons, D-pad, the six strings' frets (5 bits each), the six
// string velocities, the 5-fret colours the guitar works out itself, tilt and the rest. The USB pad reader reads them; before TB23 it
// gave the game a regular guitar from them (cellPad), with the frets and strings lost. A tester's working proof of concept (a binary
// patch of TB19.7, 2026-11-03) handed the complete reports to RPCS3's emulated 17-fret MIDI Pro Adapter instead
// (Emu/Io/RB3MidiGuitar.cpp, the game sees 12ba:2438) in place of its MIDI port, and Rock Band 3 took the guitar as its Pro Guitar.
// This is that path in source:
//
//   - the USB pad reader owns the receiver (one reader, as for every device it takes). A receiver matched by both IDs goes into a slot
//     as usual, but its slot is not a pad: info() shows it empty, so the pad handler gives it no player (no second, regular guitar), and
//     its reports go here, to the channel of its slot (bridge::push) instead of the decoder. Other guitars, drums and pads are not
//     touched. The flag noproguitar keeps the receiver a regular guitar as before (and no adapter).
//   - sys_usbd (Emu/Cell/lv2/sys_usbd.cpp, usb_handler_thread::ps5_pro_guitar_sync) puts one emulated 17-fret MIDI Pro Adapter on the
//     game's USB bus for each channel with a receiver, for any game (one that registers the adapter's IDs gets it: Rock Band 3), and
//     takes it off when the receiver goes away (unplugged).
//   - the adapter's interrupt IN (0x81) gets exactly 27 bytes each time (bridge::pop): the next queued report, else the latest one
//     again (held frets stay held), else the idle report: before the first report, and when no valid report came for 250 ms (all
//     controls let go; the next report goes through even with the old bytes). Its interrupt OUT (0x02) is taken there: nothing goes
//     to the receiver (player LEDs, like the emulated adapter's control requests, stay RPCS3's).
//
// The queue: complete 27-byte snapshots, never part of one (another length is counted and left out), all bytes as the receiver sent
// them (counters and string velocities included); 256 of them, the oldest dropped when full; only a report with the same bytes as the
// one just before it is left out (its time still counts as a valid report). What the game did not read for 250 ms is older than that
// and dropped at its next read (the latest report stays): after a loading screen it gets the guitar as it is, not old strums.
//
// Locks: one per channel, held to copy 27 bytes (the reader's thread ~125 times a second, the game's reads about every millisecond).
// Everything here is fixed-size (no allocation) apart from stats_text(), which the callers use only for their rate-limited logs.
//
// Header-only and free of the console's APIs: the host test (tools/ps5/tests/test-pro-guitar-ps5.sh) runs it on a PC with the
// receiver's own reports.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

namespace ps5::input::proguitar
{
	constexpr uint16_t vid_receiver = 0x1BAD; // Harmonix (the Wii instruments)
	constexpr uint16_t pid_mustang = 0x3430;  // the Wii Fender Mustang Pro Guitar's receiver
	constexpr size_t report_size = 27;        // the receiver's and the MIDI Pro Adapter's input report
	constexpr size_t queue_reports = 256;
	constexpr uint64_t stale_us = 250'000;    // no valid report for this long: the idle report, controls let go
	constexpr int max_receivers = 3;          // the USB pad reader's slots (ps5_usb_pad.h: max_devices)
	constexpr uint8_t ep_in = 0x81, ep_out = 0x02;

	using report = std::array<uint8_t, report_size>;

	// The emulated adapter's idle report (RPCS3's usb_device_rb3_midi_guitar::interrupt_transfer: D-pad centred, no fret or string, the
	// three accelerometer bytes at 0x40): all 27 bytes.
	inline constexpr report neutral_report = {
		0x00, 0x00, 0x08, 0x80, 0x80, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
		0x40, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00};

	// The games that get the bridge: Rock Band 3 (BLUS30463 the US disc, BLES00986 the EU disc; by its name for any other print), the
	// one game that reads a MIDI Pro Adapter. Every other game keeps the receiver as a regular guitar, as before TB23 (Rock Band 2,
	// Lego Rock Band and Guitar Hero never register 12ba:2438, so the adapter would leave them without the guitar).
	inline bool is_pro_guitar_game(std::string_view serial, std::string_view title)
	{
		if (serial == "BLUS30463" || serial == "BLES00986")
		{
			return true;
		}

		std::string t(title);

		for (char& c : t)
		{
			c = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
		}

		return t.find("rock band 3") != std::string::npos || t.find("rockband 3") != std::string::npos || t.find("rock band\xe2\x84\xa2 3") != std::string::npos;
	}

	// The Wii Mustang's receiver, by both IDs (the only one this was tried with).
	inline bool is_receiver(uint16_t vid, uint16_t pid)
	{
		return vid == vid_receiver && pid == pid_mustang;
	}

	// The six strings' frets in a report, as Rock Band 3 reads them (the inverse of RB3MidiGuitar.cpp's write_state): [0] the high E
	// string .. [5] the low E string, 0 = open.
	inline std::array<uint8_t, 6> frets(const uint8_t* r)
	{
		return {
			static_cast<uint8_t>((r[8] >> 2) & 0x1F),
			static_cast<uint8_t>(((r[8] & 0x03) << 3) | (r[7] >> 5)),
			static_cast<uint8_t>(r[7] & 0x1F),
			static_cast<uint8_t>((r[6] >> 2) & 0x1F),
			static_cast<uint8_t>(((r[6] & 0x03) << 3) | (r[5] >> 5)),
			static_cast<uint8_t>(r[5] & 0x1F),
		};
	}

	struct counters
	{
		uint64_t received = 0;     // 27-byte reports from the receiver
		uint64_t wrong_length = 0; // reports of another length: left out
		uint64_t identical = 0;    // of the 27-byte ones, the same bytes as the one before: not queued (their time counts)
		uint64_t queued = 0;
		uint64_t dropped = 0;      // the oldest queued ones, when the queue was full
		uint64_t flushed = 0;      // queued ones dropped at a read: the game had not read for 250 ms, or the input went stale
		uint64_t delivered = 0;    // the game's reads that got a queued report
		uint64_t repeated = 0;     // ... the latest report again (nothing new)
		uint64_t neutral = 0;      // ... the idle report (no report yet, or none for 250 ms)
		uint64_t stale = 0;        // the times the input went stale (held controls let go)
	};

	enum class served : uint8_t
	{
		queued,
		repeated,
		neutral,
	};

	// One receiver's reports on their way to the game. Not locked: bridge holds a lock around it.
	class report_queue
	{
	public:
		// A report from the receiver (`len`: its actual length). False: not a 27-byte report, left out.
		bool push(const uint8_t* data, size_t len, uint64_t now_us)
		{
			if (!data || len != report_size)
			{
				m_stats.wrong_length++;
				return false;
			}

			m_stats.received++;
			m_last_valid = now_us;

			if (m_have_latest && std::memcmp(m_latest.data(), data, report_size) == 0)
			{
				m_stats.identical++;
				return true;
			}

			std::memcpy(m_latest.data(), data, report_size);
			m_have_latest = true;

			if (m_tail - m_head >= queue_reports)
			{
				m_head++;
				m_stats.dropped++;
			}

			std::memcpy(m_ring[m_tail % queue_reports].data(), data, report_size);
			m_tail++;
			m_stats.queued++;
			return true;
		}

		// The report for one of the game's interrupt IN reads: exactly report_size bytes into `out`.
		served pop(uint8_t* out, uint64_t now_us)
		{
			// The game had not read for a while: what is queued is older than that (the latest report stays, if it is fresh).
			if (m_read_before && now_us > m_last_pop && now_us - m_last_pop > stale_us)
				flush();

			m_read_before = true;
			m_last_pop = now_us;

			// Nothing yet, or nothing valid for 250 ms: the idle report. The next report goes through even with the old bytes.
			if (!m_have_latest || (now_us > m_last_valid && now_us - m_last_valid > stale_us))
			{
				if (m_have_latest)
				{
					m_have_latest = false;
					m_stats.stale++;
				}

				flush();
				std::memcpy(out, neutral_report.data(), report_size);
				m_stats.neutral++;
				return served::neutral;
			}

			if (m_head != m_tail)
			{
				std::memcpy(out, m_ring[m_head % queue_reports].data(), report_size);
				m_head++;
				m_stats.delivered++;
				return served::queued;
			}

			std::memcpy(out, m_latest.data(), report_size);
			m_stats.repeated++;
			return served::repeated;
		}

		size_t pending() const
		{
			return m_tail - m_head;
		}

		const counters& stats() const
		{
			return m_stats;
		}

	private:
		void flush()
		{
			m_stats.flushed += m_tail - m_head;
			m_head = m_tail;
		}

		std::array<report, queue_reports> m_ring{};
		uint64_t m_head = 0, m_tail = 0; // read and write counts (m_tail - m_head queued)
		report m_latest{};
		bool m_have_latest = false;
		uint64_t m_last_valid = 0;
		bool m_read_before = false;
		uint64_t m_last_pop = 0;
		counters m_stats;
	};

	// The receivers' channels (one per USB pad reader slot) between the reader and sys_usbd's adapters.
	class bridge
	{
	public:
		// The reader took a receiver into slot `ch`; `owner` names it there (never 0). Its reports go to the game from now on.
		void attach(int ch, unsigned owner)
		{
			if (!valid(ch) || owner == 0)
				return;

			{
				std::lock_guard lock(m_ch[ch].lock);
				m_ch[ch].owner = owner;
				m_ch[ch].q = report_queue();
			}

			m_generation.fetch_add(1);
		}

		// The receiver went away (its reader ended). A new receiver in the slot gets a new owner number.
		void release(int ch, unsigned owner)
		{
			if (!valid(ch))
				return;

			{
				std::lock_guard lock(m_ch[ch].lock);

				if (m_ch[ch].owner != owner)
					return;

				m_ch[ch].owner = 0;
				m_ch[ch].q = report_queue();
			}

			m_generation.fetch_add(1);
		}

		// A report the reader read from the receiver `owner` of slot `ch`. False: not taken (another length, or not that receiver's slot).
		bool push(int ch, unsigned owner, const uint8_t* data, size_t len, uint64_t now_us)
		{
			if (!valid(ch))
				return false;

			std::lock_guard lock(m_ch[ch].lock);

			if (owner == 0 || m_ch[ch].owner != owner)
				return false;

			return m_ch[ch].q.push(data, len, now_us);
		}

		// One of the game's reads on the adapter made for the receiver `owner` of slot `ch`: report_size bytes into `out` (the idle report
		// when that receiver is not there any more: its adapter is about to leave the bus).
		served pop(int ch, unsigned owner, uint8_t* out, uint64_t now_us)
		{
			if (valid(ch))
			{
				std::lock_guard lock(m_ch[ch].lock);

				if (owner != 0 && m_ch[ch].owner == owner)
					return m_ch[ch].q.pop(out, now_us);
			}

			std::memcpy(out, neutral_report.data(), report_size);
			return served::neutral;
		}

		// The receiver in slot `ch` (its owner number), 0: none.
		unsigned owner(int ch) const
		{
			if (!valid(ch))
				return 0;

			std::lock_guard lock(m_ch[ch].lock);
			return m_ch[ch].owner;
		}

		// Changes at each attach() and release(): sys_usbd looks at the channels again when it does.
		unsigned generation() const
		{
			return m_generation.load();
		}

		counters stats(int ch) const
		{
			if (!valid(ch))
				return {};

			std::lock_guard lock(m_ch[ch].lock);
			return m_ch[ch].q.stats();
		}

	private:
		static bool valid(int ch)
		{
			return ch >= 0 && ch < max_receivers;
		}

		struct channel
		{
			mutable std::mutex lock;
			unsigned owner = 0;
			report_queue q;
		};

		std::array<channel, max_receivers> m_ch;
		std::atomic<unsigned> m_generation{0};
	};

	// The one the reader and sys_usbd share.
	inline bridge& get()
	{
		static bridge s_bridge;
		return s_bridge;
	}

	// The clock of push() and pop() (the reader's thread and the game's).
	inline uint64_t now_us()
	{
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	// Whether a counts line is due: every 10 s in the first minute, then every 60 s (as the reader's own tally).
	inline bool log_due(uint64_t us_since_first, uint64_t us_since_last)
	{
		return us_since_last >= (us_since_first <= 60'000'000 ? 10'000'000u : 60'000'000u);
	}

	// The counts for a log line.
	inline std::string stats_text(const counters& c)
	{
		char s[400];
		std::snprintf(s, sizeof(s),
			"%llu reports of 27 bytes (%llu the same as the one before), %llu of another length left out; %llu queued, %llu dropped (queue full), "
			"%llu flushed (old); the game's reads: %llu new, %llu the latest again, %llu idle; stale %llu time(s)",
			static_cast<unsigned long long>(c.received), static_cast<unsigned long long>(c.identical), static_cast<unsigned long long>(c.wrong_length),
			static_cast<unsigned long long>(c.queued), static_cast<unsigned long long>(c.dropped), static_cast<unsigned long long>(c.flushed),
			static_cast<unsigned long long>(c.delivered), static_cast<unsigned long long>(c.repeated), static_cast<unsigned long long>(c.neutral),
			static_cast<unsigned long long>(c.stale));
		return s;
	}
} // namespace ps5::input::proguitar
