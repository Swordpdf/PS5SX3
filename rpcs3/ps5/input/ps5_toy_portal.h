// PS5SX3 TB16.4 (AI-assisted): the toy portals' plain pieces (no RPCS3, no console), shared by the real portal's reader
// (ps5_usb_portal.h), the sys_usbd device that passes it through (ps5_usbd_portal.h), the emulated Skylanders portal's figure files
// (ps5_skylanders.h), and tested on a PC by tools/ps5/tests/test-toy-portal-ps5.sh.
//
//   The portals    Skylanders' Portal of Power (Activision 1430:0150, the PS3 / Wii one), Disney Infinity's base (0E6F:0129) and
//                  LEGO Dimensions' toy pad (0E6F:0241): each a HID device with one interrupt IN endpoint (its answers and, for the
//                  Skylanders portal, a status report every few milliseconds) and one interrupt OUT endpoint. A Skylanders game sends its
//                  commands ('A' activate, 'R' reset, 'Q' query a block, 'W' write a block, 'C' colour, 'S' status, 'J', 'L', 'M') as HID
//                  SET_REPORT control requests, the other two as interrupt OUT reports. The Xbox 360 Skylanders portal (1430:1F17) wraps
//                  them differently and is not usable by a PS3 game.
//   Buzz! buzzers  one USB device for four buzzers: the wired set (Sony 054C:0002) or the wireless ones' dongle (054C:1000), and Logitech's
//                  046D:C220. A 5-byte interrupt IN report when a button changes, no OUT endpoint: the lights are a HID SET_REPORT. Two of
//                  them (eight players) have the same IDs.
//   The games      by their PARAM.SFO title (every region's): "Skylanders ...", "Disney Infinity ...", "LEGO Dimensions", "Buzz! ...".
//   Figure files   RPCS3's: a figure's 1 KiB dump (64 blocks of 16 bytes), .sky / .bin / .dmp / .dump; its character id at 0x10 and its
//                  variant at 0x1C (little endian).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::input::toys
{
	enum class kind : uint8_t
	{
		none,
		skylanders,
		infinity,
		dimensions,
		buzz,
	};

	constexpr uint16_t vid_activision = 0x1430, pid_sky_portal = 0x0150, pid_sky_xbox_portal = 0x1F17;
	constexpr uint16_t vid_pdp = 0x0E6F, pid_infinity_base = 0x0129, pid_dimensions_pad = 0x0241;
	constexpr uint16_t vid_sony = 0x054C, vid_logitech = 0x046D;
	constexpr uint16_t pid_buzz_wired = 0x0002, pid_buzz_wireless = 0x1000, pid_buzz_logitech = 0xC220;

	// The buzzers' own IDs only. The games' driver asks for ranges (054C:0001-0042, 054C:1000-1040: sys_usbd.cpp's list), but Sony's USB
	// drives, card readers and cameras have IDs in the first one, and a device taken here loses its kernel driver.
	inline bool is_buzz_id(uint16_t vid, uint16_t pid)
	{
		return (vid == vid_sony && (pid == pid_buzz_wired || pid == pid_buzz_wireless)) || (vid == vid_logitech && pid == pid_buzz_logitech);
	}

	inline kind kind_of(uint16_t vid, uint16_t pid)
	{
		if (vid == vid_activision && pid == pid_sky_portal)
			return kind::skylanders;
		if (vid == vid_pdp && pid == pid_infinity_base)
			return kind::infinity;
		if (vid == vid_pdp && pid == pid_dimensions_pad)
			return kind::dimensions;
		if (is_buzz_id(vid, pid))
			return kind::buzz;
		return kind::none;
	}

	// A toy portal of any console (the Xbox 360 Skylanders portal too): the pad reader leaves these alone.
	inline bool any_portal(uint16_t vid, uint16_t pid)
	{
		return kind_of(vid, pid) != kind::none || (vid == vid_activision && pid == pid_sky_xbox_portal);
	}

	inline const char* name(kind k)
	{
		switch (k)
		{
			case kind::skylanders: return "Skylanders Portal of Power";
			case kind::infinity: return "Disney Infinity Base";
			case kind::dimensions: return "LEGO Dimensions Toy Pad";
			case kind::buzz: return "Buzz! Buzzer Controller";
			default: return "none";
		}
	}

	// The game's IDs for the kind (what RPCS3's emulated one is).
	inline void ids(kind k, uint16_t& vid, uint16_t& pid)
	{
		vid = pid = 0;
		switch (k)
		{
			case kind::skylanders: vid = vid_activision; pid = pid_sky_portal; break;
			case kind::infinity: vid = vid_pdp; pid = pid_infinity_base; break;
			case kind::dimensions: vid = vid_pdp; pid = pid_dimensions_pad; break;
			case kind::buzz: vid = vid_sony; pid = pid_buzz_wired; break;
			default: break;
		}
	}

	inline std::string lower_ascii(std::string_view s)
	{
		std::string out(s);
		for (char& c : out)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
		return out;
	}

	// The toy game the title is (kind::none: not one).
	inline kind game_kind(std::string_view title)
	{
		const std::string t = lower_ascii(title);
		if (t.find("skylanders") != std::string::npos || t.find("\xE3\x82\xB9\xE3\x82\xAB\xE3\x82\xA4\xE3\x83\xA9\xE3\x83\xB3\xE3\x83\x80\xE3\x83\xBC\xE3\x82\xBA") != std::string::npos) // スカイランダーズ
			return kind::skylanders;
		if (t.find("disney infinity") != std::string::npos || t.find("disney\xE2\x80\xA2infinity") != std::string::npos)
			return kind::infinity;
		if (t.find("lego") != std::string::npos && t.find("dimensions") != std::string::npos)
			return kind::dimensions;
		if (t.find("buzz!") != std::string::npos || t.rfind("buzz", 0) == 0)
			return kind::buzz;
		return kind::none;
	}

	// ---- the endpoints -----------------------------------------------------------------------------------------------------------

	struct endpoints
	{
		bool ok = false;     // read from a configuration descriptor (else the kind's defaults)
		uint8_t iface = 0;
		uint8_t ep_in = 0x81, ep_out = 0;
		uint16_t in_size = 32, out_size = 32;
	};

	// What RPCS3's emulated portals have (Emu/Io/Skylander.cpp, Infinity.cpp, Dimensions.cpp): the real ones' descriptors.
	inline endpoints default_endpoints(kind k)
	{
		endpoints e;
		if (k == kind::buzz)
		{
			e.ep_in = 0x81;
			e.ep_out = 0;
			e.in_size = 8;
			e.out_size = 0;
			return e;
		}
		e.ep_in = 0x81;
		e.ep_out = k == kind::skylanders ? 0x02 : 0x01;
		e.in_size = e.out_size = k == kind::skylanders ? 64 : 32;
		return e;
	}

	// The first HID interface's interrupt endpoints in a configuration descriptor (its interface, IN and OUT addresses and sizes).
	inline endpoints parse_endpoints(const uint8_t* d, size_t n, kind k)
	{
		endpoints e = default_endpoints(k);
		bool in_hid = false, found_iface = false, got_in = false;
		for (size_t i = 0; i + 2 <= n;)
		{
			const uint8_t len = d[i], type = d[i + 1];
			if (len < 2 || i + len > n)
				break;
			if (type == 0x04 && len >= 9) // interface
			{
				if (found_iface && got_in)
					break; // the next interface: the first one's endpoints are all there are
				in_hid = d[i + 5] == 0x03 && d[i + 3] == 0; // HID, alternate setting 0
				if (in_hid && !found_iface)
				{
					found_iface = true;
					e.iface = d[i + 2];
				}
			}
			else if (type == 0x05 && len >= 7 && in_hid) // endpoint
			{
				const uint8_t addr = d[i + 2], attr = d[i + 3];
				const uint16_t size = static_cast<uint16_t>(d[i + 4] | (d[i + 5] << 8));
				if ((attr & 0x03) == 0x03)
				{
					if (addr & 0x80)
					{
						e.ep_in = addr;
						e.in_size = size ? size : e.in_size;
						got_in = true;
					}
					else
					{
						e.ep_out = addr;
						e.out_size = size ? size : e.out_size;
					}
				}
			}
			i += len;
		}
		e.ok = found_iface && got_in;
		if (!e.ok)
			return default_endpoints(k);
		return e;
	}

	// ---- a control request -------------------------------------------------------------------------------------------------------

	enum class control : uint8_t
	{
		local,       // a standard request (descriptors, configuration): answered from the portal's known descriptors
		forward_out, // a class / vendor request with no data back (SET_REPORT, SET_IDLE): sent to the device, done at once
		forward_in,  // a class / vendor request with data back (GET_REPORT): sent, done when the device answered
	};

	inline control control_kind(uint8_t type)
	{
		if ((type & 0x60) == 0)
			return control::local;
		return (type & 0x80) ? control::forward_in : control::forward_out;
	}

	// HID class requests (bRequest).
	constexpr uint8_t hid_get_report = 0x01, hid_set_report = 0x09, hid_set_idle = 0x0A, hid_set_protocol = 0x0B;

	// How the generic HID driver's node (uhid: only report ioctls, read and write) carries a class request.
	enum class uhid_op : uint8_t
	{
		set_report, // USB_SET_REPORT with the report type of wValue's high byte
		get_report, // USB_GET_REPORT
		skip,       // SET_IDLE / SET_PROTOCOL: the driver has done its own; answered as done
		unsupported,
	};

	inline uhid_op uhid_route(uint8_t type, uint8_t req)
	{
		if (type == 0x21 && req == hid_set_report)
			return uhid_op::set_report;
		if (type == 0xA1 && req == hid_get_report)
			return uhid_op::get_report;
		if (type == 0x21 && (req == hid_set_idle || req == hid_set_protocol))
			return uhid_op::skip;
		return uhid_op::unsupported;
	}

	// A SET_REPORT of an output report: the device takes it on its interrupt OUT endpoint as well (hidapi's write does that), the way
	// out when the control request cannot be sent.
	inline bool output_report(uint8_t type, uint8_t req, uint16_t value)
	{
		return type == 0x21 && req == hid_set_report && (value >> 8) == 0x02;
	}

	// The Skylanders portal's command letter of a SET_REPORT ('A', 'R', 'Q', ...), 0 when it is not one.
	inline char sky_command(uint8_t type, uint8_t req, const uint8_t* data, size_t len)
	{
		if (type != 0x21 || req != hid_set_report || !data || !len)
			return 0;
		const char c = static_cast<char>(data[0]);
		return (c >= 'A' && c <= 'Z') ? c : 0;
	}

	// ---- the device's reports ----------------------------------------------------------------------------------------------------

	// The interrupt IN reports read from the device and not yet given to the game, oldest first. Bounded: when the game reads slower
	// than the portal sends (it sends a status report every few ms while active), the oldest status reports go first, then the oldest
	// of any kind. A Skylanders status report is 'S'.
	class report_queue
	{
	public:
		explicit report_queue(size_t cap = 64) : m_cap(cap ? cap : 1) {}

		// Returns how many reports were dropped to make room.
		size_t push(const uint8_t* data, size_t len)
		{
			size_t dropped = 0;
			while (m_q.size() >= m_cap)
			{
				auto it = std::find_if(m_q.begin(), m_q.end(), [](const std::vector<uint8_t>& r) { return !r.empty() && r[0] == 'S'; });
				m_q.erase(it != m_q.end() ? it : m_q.begin());
				dropped++;
			}
			m_q.emplace_back(data, data + len);
			return dropped;
		}

		bool pop(std::vector<uint8_t>& out)
		{
			if (m_q.empty())
				return false;
			out = std::move(m_q.front());
			m_q.pop_front();
			return true;
		}

		size_t size() const { return m_q.size(); }
		void clear() { m_q.clear(); }

	private:
		size_t m_cap;
		std::deque<std::vector<uint8_t>> m_q;
	};

	// ---- figure files ------------------------------------------------------------------------------------------------------------

	constexpr size_t sky_figure_size = 0x40 * 0x10;

	// A name a figure dump may have (not macOS' "._" companions nor hidden files).
	inline bool figure_file_name(std::string_view name)
	{
		if (name.empty() || name[0] == '.')
			return false;
		const size_t dot = name.rfind('.');
		if (dot == std::string_view::npos || dot == 0)
			return false;
		const std::string ext = lower_ascii(name.substr(dot + 1));
		return ext == "sky" || ext == "bin" || ext == "dmp" || ext == "dump";
	}

	// A Skylanders figure's character id and variant.
	inline void sky_figure_ids(const uint8_t* data, size_t len, uint16_t& id, uint16_t& var)
	{
		id = var = 0;
		if (len >= 0x12)
			id = static_cast<uint16_t>(data[0x10] | (data[0x11] << 8));
		if (len >= 0x1E)
			var = static_cast<uint16_t>(data[0x1C] | (data[0x1D] << 8));
	}

	// Names in the order a person reads them: case aside, numbers by their value ("Spyro 2" before "Spyro 10").
	inline bool name_before(std::string_view a, std::string_view b)
	{
		size_t i = 0, j = 0;
		while (i < a.size() && j < b.size())
		{
			const bool da = a[i] >= '0' && a[i] <= '9', db = b[j] >= '0' && b[j] <= '9';
			if (da && db)
			{
				size_t ie = i, je = j;
				while (ie < a.size() && a[ie] == '0') ie++;
				while (je < b.size() && b[je] == '0') je++;
				size_t ia = ie, jb = je;
				while (ia < a.size() && a[ia] >= '0' && a[ia] <= '9') ia++;
				while (jb < b.size() && b[jb] >= '0' && b[jb] <= '9') jb++;
				if (ia - ie != jb - je)
					return ia - ie < jb - je;
				const int c = a.substr(ie, ia - ie).compare(b.substr(je, jb - je));
				if (c != 0)
					return c < 0;
				i = ia;
				j = jb;
				continue;
			}
			char ca = a[i], cb = b[j];
			if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
			if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
			if (ca != cb)
				return static_cast<unsigned char>(ca) < static_cast<unsigned char>(cb);
			i++;
			j++;
		}
		return a.size() - i < b.size() - j;
	}

	// "Spyro.sky" -> "Spyro" (what the menu shows of a file).
	inline std::string figure_label(std::string_view file_name)
	{
		const size_t dot = file_name.rfind('.');
		return std::string(dot == std::string_view::npos || dot == 0 ? file_name : file_name.substr(0, dot));
	}
}
