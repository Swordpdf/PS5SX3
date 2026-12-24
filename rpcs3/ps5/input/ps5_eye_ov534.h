// PS5SX3 TB18.5 (AI-assisted): the PlayStation Eye (USB 1415:2000) as plain data and plain functions, for the probe that asks whether
// this title can drive one (ps5_eye_probe.h) and later for its driver: the OV534 bridge's and the OV772x sensor's set-up for 640x480
// YUYV at 30 frames a second, the bulk stream's payloads put together into frames, a frame as a PPM picture, the configuration
// descriptor in words, and what the probe's steps add up to. Header-only and free of the console's APIs, so the host test
// (tools/ps5/tests/test-eyeprobe-ps5.sh) runs it on a PC.
//
// The camera is driven the way Linux, NetBSD and PS3EYEDriver all drive it. The bridge's registers are read and written with vendor
// request 0x01 (wIndex = the register, one data byte). The sensor sits on the bridge's SCCB bus (an I2C-like bus), reached through the
// bridge's registers 0xF1-0xF6: the sensor's bus address, its register, the byte to write, the byte read, the operation and its status.
// Register 0xE0 starts (0x00) and stops (0x09) the picture, and bit 7 of registers 0x21 and 0x23 is the red LED. The picture comes on
// bulk endpoint 0x81 in 2048-byte payloads, each with a 12-byte UVC-style header: a frame bit (FID) that flips with each frame, an
// end-of-frame bit (EOF), a time stamp (PTS) that stays the same within a frame, and an error bit.
//
// The register tables and the order of the set-up are those of Linux's gspca ov534 driver (drivers/media/usb/gspca/ov534.c, by Antonio
// Ospite, Jim Paris, Jean-Francois Moine and others; GPL-2.0-or-later, which this GPL-2.0-only title may take): bridge_init_772x,
// sensor_init_772x, bridge_start_vga_yuyv_772x, sensor_start_vga_yuyv_772x and the 640x480 rows of its frame-rate table. NetBSD's
// pseye.c (Jared D. McNeill, BSD-2-Clause) names the same SCCB registers and operations. PS3EYEDriver (src/ps3eye.cpp) does the same
// steps from user space, as this title has to: it reads the SCCB status again at once while it says busy, and it cuts its transfers
// into payloads from each transfer's start, as Linux does.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

namespace ps5::input::eye
{
	// ---- the device ----------------------------------------------------------------------------------------------------------

	constexpr uint16_t vid = 0x1415;
	constexpr uint16_t pid = 0x2000;
	constexpr uint8_t video_interface = 0;
	constexpr uint8_t video_endpoint = 0x81; // bulk IN on the video interface (the configuration says so; this when it cannot be read)

	// ---- the OV534 bridge ----------------------------------------------------------------------------------------------------

	constexpr uint8_t vendor_request = 0x01;
	constexpr uint8_t vendor_out = 0x40; // bmRequestType: host to device, vendor, device
	constexpr uint8_t vendor_in = 0xC0;  // device to host, vendor, device

	constexpr uint8_t reg_stream = 0xE0; // 0x00 streams, 0x09 stops; 0x08 with the bridge's reset
	constexpr uint8_t stream_on = 0x00, stream_off = 0x09, stream_reset = 0x08;
	constexpr uint8_t reg_reset = 0xE7, reset_value = 0x3A;
	constexpr uint8_t reg_led_enable = 0x21, reg_led = 0x23, led_bit = 0x80;
	constexpr uint8_t reg_rate = 0xE5;

	// The sensor's bus through the bridge.
	constexpr uint8_t reg_sccb_address = 0xF1, reg_sccb_register = 0xF2, reg_sccb_out = 0xF3, reg_sccb_in = 0xF4, reg_sccb_operation = 0xF5,
		reg_sccb_status = 0xF6;
	constexpr uint8_t sccb_write_3 = 0x37, sccb_write_2 = 0x33, sccb_read_2 = 0xF9; // a write; the register for a read; the read
	constexpr uint8_t sccb_done = 0x00, sccb_busy = 0x03, sccb_failed = 0x04;
	constexpr uint8_t ov772x_address = 0x42;

	// The bridge registers the probe reads before it writes anything: reading them changes nothing.
	inline constexpr uint8_t probe_registers[] = {0xE0, 0xE7, 0x21, 0x23, 0xE5, 0xF1, 0xF6};

	// ---- the OV772x sensor ---------------------------------------------------------------------------------------------------

	constexpr uint8_t sensor_reg_com7 = 0x12, sensor_reset = 0x80; // COM7 bit 7 resets every register
	constexpr uint8_t sensor_reg_pid = 0x0A, sensor_reg_ver = 0x0B;
	constexpr uint8_t sensor_pid = 0x77, sensor_ver = 0x21;
	constexpr uint8_t sensor_reg_clock = 0x11, sensor_reg_pll = 0x0D;

	// ---- the set-up (Linux's tables) -----------------------------------------------------------------------------------------

	struct reg_value
	{
		uint8_t reg, value;
	};

	// bridge_init_772x. The last two writes turn the payloads' UVC-style header on.
	inline constexpr reg_value bridge_init[] = {
		{0x88, 0xf8}, {0x89, 0xff}, {0x76, 0x03}, {0x92, 0x01}, {0x93, 0x18}, {0x94, 0x10}, {0x95, 0x10}, {0xe2, 0x00},
		{0xe7, 0x3e}, {0x96, 0x00}, {0x97, 0x20}, {0x97, 0x20}, {0x97, 0x20}, {0x97, 0x0a}, {0x97, 0x3f}, {0x97, 0x4a},
		{0x97, 0x20}, {0x97, 0x15}, {0x97, 0x0b}, {0x8e, 0x40}, {0x1f, 0x81}, {0x34, 0x05}, {0xe3, 0x04}, {0x89, 0x00},
		{0x76, 0x00}, {0xe7, 0x2e}, {0x31, 0xf9}, {0x25, 0x42}, {0x21, 0xf0}, {0x1c, 0x0a}, {0x1d, 0x08}, {0x1d, 0x0e},
	};

	// sensor_init_772x: the reset (the eleven clock writes after it give the sensor time), the window, automatic gain, exposure and white
	// balance, the colour matrix and the gamma curve.
	inline constexpr reg_value sensor_init[] = {
		{0x12, 0x80}, {0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01},
		{0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01}, {0x11, 0x01}, {0x3d, 0x03}, {0x17, 0x26}, {0x18, 0xa0}, {0x19, 0x07},
		{0x1a, 0xf0}, {0x32, 0x00}, {0x29, 0xa0}, {0x2c, 0xf0}, {0x65, 0x20}, {0x11, 0x01}, {0x42, 0x7f}, {0x63, 0xaa},
		{0x64, 0xff}, {0x66, 0x00}, {0x13, 0xf0}, {0x0d, 0x41}, {0x0f, 0xc5}, {0x14, 0x11}, {0x22, 0x7f}, {0x23, 0x03},
		{0x24, 0x40}, {0x25, 0x30}, {0x26, 0xa1}, {0x2a, 0x00}, {0x2b, 0x00}, {0x6b, 0xaa}, {0x13, 0xff}, {0x90, 0x05},
		{0x91, 0x01}, {0x92, 0x03}, {0x93, 0x00}, {0x94, 0x60}, {0x95, 0x3c}, {0x96, 0x24}, {0x97, 0x1e}, {0x98, 0x62},
		{0x99, 0x80}, {0x9a, 0x1e}, {0x9b, 0x08}, {0x9c, 0x20}, {0x9e, 0x81}, {0xa6, 0x07}, {0x7e, 0x0c}, {0x7f, 0x16},
		{0x80, 0x2a}, {0x81, 0x4e}, {0x82, 0x61}, {0x83, 0x6f}, {0x84, 0x7b}, {0x85, 0x86}, {0x86, 0x8e}, {0x87, 0x97},
		{0x88, 0xa4}, {0x89, 0xaf}, {0x8a, 0xc5}, {0x8b, 0xd7}, {0x8c, 0xe8}, {0x8d, 0x20}, {0x2b, 0x00}, {0x22, 0x7f},
		{0x23, 0x03}, {0x11, 0x01}, {0x64, 0xff}, {0x0d, 0x41}, {0x14, 0x41}, {0x0e, 0xcd}, {0xac, 0xbf}, {0x8e, 0x00},
	};

	// bridge_start_vga_yuyv_772x. Register 0x1D, after 0x1C = 0, takes the format (0x40: YUV 4:2:2), the payload size and the frame size
	// in 4-byte units, high byte first; 0xC0 and 0xC1 take the width and the height in units of 8.
	inline constexpr reg_value bridge_start_vga_yuyv[] = {
		{0x88, 0x00}, {0x1c, 0x00}, {0x1d, 0x40}, {0x1d, 0x02}, {0x1d, 0x00}, {0x1d, 0x02}, {0x1d, 0x58}, {0x1d, 0x00},
		{0x8d, 0x1c}, {0x8e, 0x80}, {0xc0, 0x50}, {0xc1, 0x3c}, {0xc2, 0x0c}, {0xc3, 0x69},
	};

	// sensor_start_vga_yuyv_772x: COM7 0 (YUV, VGA), the window (0x18 the width in 4s, 0x1A the height in 2s, the same in 0x29 and 0x2C),
	// and 0x67 0 (YUV out of the sensor's DSP).
	inline constexpr reg_value sensor_start_vga_yuyv[] = {
		{0x12, 0x00}, {0x17, 0x26}, {0x18, 0xa0}, {0x19, 0x07}, {0x1a, 0xf0}, {0x29, 0xa0}, {0x2c, 0xf0}, {0x65, 0x20}, {0x67, 0x00},
	};

	// The 640x480 frame rates: the sensor's clock divider (0x11) and PLL (0x0D), the bridge's 0xE5.
	struct frame_rate
	{
		uint8_t fps, sensor_11, sensor_0d, bridge_e5;
	};

	inline constexpr frame_rate vga_rates[] = {
		{60, 0x01, 0xc1, 0x04}, {50, 0x01, 0x41, 0x02}, {40, 0x02, 0xc1, 0x04}, {30, 0x04, 0x81, 0x02}, {15, 0x03, 0x41, 0x04},
	};

	// The fastest rate at or below `fps`; the slowest when every rate is above it.
	constexpr frame_rate vga_rate(unsigned fps)
	{
		for (const frame_rate& r : vga_rates)
		{
			if (fps >= unsigned{r.fps})
				return r;
		}
		return vga_rates[std::size(vga_rates) - 1];
	}

	// ---- the picture -----------------------------------------------------------------------------------------------------------

	constexpr unsigned width = 640, height = 480;
	constexpr size_t frame_bytes = size_t{width} * height * 2; // YUYV: Y0 U Y1 V for each two pixels
	constexpr size_t payload_bytes = 2048;
	constexpr size_t header_bytes = 12;

	// The start tables say the same sizes.
	constexpr uint8_t byte_of(size_t v, int shift)
	{
		return static_cast<uint8_t>((v >> shift) & 0xFF);
	}
	static_assert(bridge_start_vga_yuyv[2].value == 0x40);
	static_assert(bridge_start_vga_yuyv[3].value == byte_of(payload_bytes / 4, 8) && bridge_start_vga_yuyv[4].value == byte_of(payload_bytes / 4, 0));
	static_assert(bridge_start_vga_yuyv[5].value == byte_of(frame_bytes / 4, 16) && bridge_start_vga_yuyv[6].value == byte_of(frame_bytes / 4, 8) &&
		bridge_start_vga_yuyv[7].value == byte_of(frame_bytes / 4, 0));
	static_assert(bridge_start_vga_yuyv[10].value * 8u == width && bridge_start_vga_yuyv[11].value * 8u == height);
	static_assert(sensor_start_vga_yuyv[2].value * 4u == width && sensor_start_vga_yuyv[4].value * 2u == height);

	// ---- the payloads ----------------------------------------------------------------------------------------------------------

	constexpr uint8_t hdr_fid = 0x01, hdr_eof = 0x02, hdr_pts = 0x04, hdr_scr = 0x08, hdr_err = 0x40, hdr_eoh = 0x80;

	struct payload_header
	{
		bool ok = false; // at least 12 bytes, and the first says 12
		uint8_t flags = 0;
		uint32_t pts = 0;
	};

	inline payload_header parse_header(const uint8_t* p, size_t n)
	{
		payload_header h;
		if (!p || n < header_bytes || p[0] != header_bytes)
			return h;
		h.ok = true;
		h.flags = p[1];
		h.pts = static_cast<uint32_t>(p[2]) | static_cast<uint32_t>(p[3]) << 8 | static_cast<uint32_t>(p[4]) << 16 | static_cast<uint32_t>(p[5]) << 24;
		return h;
	}

	struct size_count
	{
		size_t size = 0;
		uint64_t count = 0;
	};

	struct stream_counts
	{
		uint64_t transfers = 0, bytes = 0, empty_transfers = 0;
		uint64_t payloads = 0, bad_headers = 0, error_payloads = 0, no_pts = 0, short_payloads = 0; // short: below 2048 bytes without EOF
		uint64_t fid_toggles = 0, eofs = 0, frames_started = 0, frames_complete = 0, frames_wrong_size = 0, frames_cut = 0;
		std::vector<size_count> sizes_at_eof; // the first few sizes frames had at their end bit, and how often
	};

	// The frames of the bulk stream, put together as Linux's ov534 (sd_pkt_scan) and PS3EYEDriver do. Each transfer is cut into 2048-byte
	// payloads from its start: a frame's last payload is shorter and its short packet ends the transfer, so the next frame starts a new
	// transfer (at 640x480 YUYV the last payload is 1576 bytes, not a whole number of 512-byte packets; another mode's driver has to check
	// its own). A payload whose time stamp or frame bit differs from the one before starts a frame; one with the end bit ends it, and the
	// frame counts only when it then has exactly the size the camera was set to. A payload with a bad header, the error bit or no time stamp
	// drops the frame it is in, and the rest of that frame is skipped until the next one starts; so is a frame that a new one cuts short
	// before its end bit (PS3EYEDriver keeps no such frame). The first whole frame is kept.
	class frame_assembler
	{
	public:
		explicit frame_assembler(size_t frame_size = frame_bytes, size_t max_notes = 8)
			: m_frame_size(frame_size), m_max_notes(max_notes)
		{
			m_frame.resize(frame_size);
		}

		// One transfer's bytes, as they came.
		void feed(const uint8_t* data, size_t len)
		{
			m_counts.transfers++;
			m_counts.bytes += len;
			if (!data || !len)
			{
				m_counts.empty_transfers++;
				return;
			}
			for (size_t off = 0; off < len; off += payload_bytes)
				payload(data + off, std::min(len - off, payload_bytes), off);
		}

		const stream_counts& counts() const { return m_counts; }
		bool have_first() const { return !m_first.empty(); }
		const std::vector<uint8_t>& first() const { return m_first; }

		// The first odd things seen (`max_notes` of them), for the log: where, and what. The same thing again right after is not noted
		// again (the counts have it).
		const std::vector<std::string>& notes() const { return m_notes; }

	private:
		size_t m_frame_size;
		size_t m_max_notes;
		stream_counts m_counts;
		std::vector<uint8_t> m_frame; // the frame being put together
		size_t m_len = 0;
		bool m_in_frame = false;      // its first payload came, and nothing dropped it since
		int m_last_fid = -1;
		uint32_t m_last_pts = 0;
		size_t m_offset = 0;          // the payload's place in its transfer, for the notes
		std::vector<uint8_t> m_first;
		std::vector<std::string> m_notes;
		std::string m_last_note;

		[[gnu::format(printf, 2, 3)]] void note(const char* fmt, ...)
		{
			if (m_notes.size() >= m_max_notes)
				return;
			char text[192];
			va_list ap;
			va_start(ap, fmt);
			std::vsnprintf(text, sizeof(text), fmt, ap);
			va_end(ap);
			if (m_last_note == text)
				return;
			m_last_note = text;
			char line[256];
			std::snprintf(line, sizeof(line), "transfer %llu, byte %zu: %s", static_cast<unsigned long long>(m_counts.transfers), m_offset, text);
			m_notes.emplace_back(line);
		}

		void count_size(size_t total)
		{
			for (size_count& s : m_counts.sizes_at_eof)
			{
				if (s.size == total)
				{
					s.count++;
					return;
				}
			}
			if (m_counts.sizes_at_eof.size() < 6)
				m_counts.sizes_at_eof.push_back({total, 1});
		}

		void append(const uint8_t* d, size_t n)
		{
			if (m_len + n > m_frame_size)
			{
				m_counts.frames_wrong_size++;
				note("a frame past %zu bytes without its end bit: dropped", m_frame_size);
				m_in_frame = false;
				return;
			}
			std::memcpy(m_frame.data() + m_len, d, n);
			m_len += n;
		}

		void payload(const uint8_t* p, size_t n, size_t offset)
		{
			m_offset = offset;
			m_counts.payloads++;
			const payload_header h = parse_header(p, n);
			if (!h.ok)
			{
				m_counts.bad_headers++;
				note("not a payload header (%zu bytes, the first %#04x)", n, n ? p[0] : 0);
				m_in_frame = false;
				return;
			}
			if (h.flags & hdr_eof)
				m_counts.eofs++;
			if (h.flags & hdr_err)
			{
				m_counts.error_payloads++;
				note("the error bit (flags %#04x): the frame is dropped", h.flags);
				m_in_frame = false;
				return;
			}
			if (!(h.flags & hdr_pts))
			{
				m_counts.no_pts++;
				note("no time stamp (flags %#04x): the frame is dropped", h.flags);
				m_in_frame = false;
				return;
			}
			if (n < payload_bytes && !(h.flags & hdr_eof))
			{
				m_counts.short_payloads++;
				note("a short payload (%zu bytes) without the end bit", n);
			}
			const int fid = h.flags & hdr_fid;
			const uint8_t* d = p + header_bytes;
			const size_t dn = n - header_bytes;
			if (h.pts != m_last_pts || fid != m_last_fid)
			{
				if (m_last_fid >= 0 && fid != m_last_fid)
					m_counts.fid_toggles++;
				if (m_in_frame)
				{
					m_counts.frames_cut++;
					note("a new frame before the end bit of the one before (%zu bytes of it): that one is dropped", m_len);
				}
				m_last_pts = h.pts;
				m_last_fid = fid;
				m_in_frame = true;
				m_len = 0;
				m_counts.frames_started++;
				append(d, dn);
				return;
			}
			if (h.flags & hdr_eof)
			{
				// As Linux: the payload after an end bit starts a frame, whatever its time stamp.
				m_last_pts = 0;
				if (!m_in_frame)
					return;
				m_in_frame = false;
				const size_t total = m_len + dn;
				count_size(total);
				if (total != m_frame_size)
				{
					m_counts.frames_wrong_size++;
					note("a frame of %zu bytes (%zu wanted): dropped", total, m_frame_size);
					return;
				}
				std::memcpy(m_frame.data() + m_len, d, dn);
				m_len = total;
				m_counts.frames_complete++;
				if (m_first.empty())
					m_first.assign(m_frame.begin(), m_frame.begin() + static_cast<std::ptrdiff_t>(m_frame_size));
				return;
			}
			if (m_in_frame)
				append(d, dn);
		}
	};

	// ---- a frame as a picture --------------------------------------------------------------------------------------------------

	inline uint8_t clamp_byte(int v)
	{
		return static_cast<uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v);
	}

	// Two pixels, Y0 U Y1 V, as RGB (BT.601, video range: Y 16-235, U and V 16-240; the usual integer form of it).
	inline void yuyv_pair_to_rgb(const uint8_t* yuyv, uint8_t* rgb)
	{
		const int d = yuyv[1] - 128;
		const int e = yuyv[3] - 128;
		for (int i = 0; i < 2; i++)
		{
			const int c = yuyv[i * 2] - 16;
			rgb[i * 3 + 0] = clamp_byte((298 * c + 409 * e + 128) >> 8);
			rgb[i * 3 + 1] = clamp_byte((298 * c - 100 * d - 208 * e + 128) >> 8);
			rgb[i * 3 + 2] = clamp_byte((298 * c + 516 * d + 128) >> 8);
		}
	}

	// A YUYV picture as a binary PPM (P6: a short text header, then RGB); empty when the width is odd or the bytes are too few.
	inline std::vector<uint8_t> yuyv_to_ppm(const uint8_t* yuyv, size_t len, unsigned w, unsigned h)
	{
		const size_t pixels = size_t{w} * h;
		if (!yuyv || !w || !h || (w & 1) || len < pixels * 2)
			return {};
		char head[32];
		const int hn = std::snprintf(head, sizeof(head), "P6\n%u %u\n255\n", w, h);
		if (hn <= 0)
			return {};
		std::vector<uint8_t> out(static_cast<size_t>(hn) + pixels * 3);
		std::memcpy(out.data(), head, static_cast<size_t>(hn));
		uint8_t* rgb = out.data() + hn;
		for (size_t i = 0; i < pixels / 2; i++)
			yuyv_pair_to_rgb(yuyv + i * 4, rgb + i * 6);
		return out;
	}

	// ---- descriptors -----------------------------------------------------------------------------------------------------------

	struct device_desc
	{
		bool ok = false;
		uint16_t usb = 0, vid = 0, pid = 0, release = 0;
		uint8_t cls = 0, subclass = 0, protocol = 0, max_packet0 = 0, manufacturer = 0, product = 0, serial = 0, configs = 0;
	};

	inline device_desc parse_device(const uint8_t* p, size_t n)
	{
		device_desc d;
		if (!p || n < 18 || p[0] < 18 || p[1] != 1)
			return d;
		d.ok = true;
		d.usb = static_cast<uint16_t>(p[2] | p[3] << 8);
		d.cls = p[4];
		d.subclass = p[5];
		d.protocol = p[6];
		d.max_packet0 = p[7];
		d.vid = static_cast<uint16_t>(p[8] | p[9] << 8);
		d.pid = static_cast<uint16_t>(p[10] | p[11] << 8);
		d.release = static_cast<uint16_t>(p[12] | p[13] << 8);
		d.manufacturer = p[14];
		d.product = p[15];
		d.serial = p[16];
		d.configs = p[17];
		return d;
	}

	inline bool is_eye(const device_desc& d)
	{
		return d.ok && d.vid == vid && d.pid == pid;
	}

	// A string descriptor (UTF-16LE) as ASCII, '?' for anything else.
	inline std::string parse_string(const uint8_t* p, size_t n)
	{
		std::string s;
		if (!p || n < 2 || p[1] != 3)
			return s;
		const size_t len = std::min<size_t>(p[0], n);
		for (size_t i = 2; i + 1 < len; i += 2)
			s += p[i] >= 0x20 && p[i] < 0x7F && p[i + 1] == 0 ? static_cast<char>(p[i]) : '?';
		return s;
	}

	struct endpoint_desc
	{
		uint8_t iface = 0, alt = 0, address = 0, attributes = 0, interval = 0;
		uint16_t max_packet = 0; // wMaxPacketSize as it stands (bits 11-12: extra transactions a microframe)
	};

	struct config_desc
	{
		bool ok = false;
		uint16_t total = 0;
		uint8_t interfaces = 0, value = 0, attributes = 0, max_power = 0; // max_power in 2 mA units
		std::vector<endpoint_desc> endpoints;
		std::vector<std::string> lines; // the descriptors in words, one line each
	};

	inline const char* class_name(uint8_t cls, uint8_t sub)
	{
		switch (cls)
		{
			case 0x01: return sub == 1 ? "audio control" : sub == 2 ? "audio streaming" : sub == 3 ? "MIDI" : "audio";
			case 0x03: return "HID";
			case 0x08: return "mass storage";
			case 0x09: return "hub";
			case 0x0E: return sub == 1 ? "video control" : sub == 2 ? "video streaming" : "video";
			case 0xE0: return "wireless";
			case 0xFF: return "vendor-specific";
			default: return "other";
		}
	}

	inline const char* transfer_type(uint8_t attributes)
	{
		static const char* const names[] = {"control", "isochronous", "bulk", "interrupt"};
		return names[attributes & 3];
	}

	// The configuration descriptor, each descriptor in it decoded to a line: the configuration, interface associations, interfaces and
	// their endpoints, and for the audio function its microphone's terminal and sample format. Stops at a descriptor that runs past the end.
	inline config_desc parse_config(const uint8_t* p, size_t n)
	{
		config_desc c;
		char line[192];
		if (!p || n < 9 || p[0] < 9 || p[1] != 2)
			return c;
		c.ok = true;
		c.total = static_cast<uint16_t>(p[2] | p[3] << 8);
		c.interfaces = p[4];
		c.value = p[5];
		c.attributes = p[7];
		c.max_power = p[8];
		std::snprintf(line, sizeof(line), "configuration %u: %u interface(s), %s, %u mA; %zu of its %u bytes here", c.value, c.interfaces,
			(c.attributes & 0x40) ? "self-powered" : "bus-powered", c.max_power * 2u, n, c.total);
		c.lines.emplace_back(line);
		uint8_t iface = 0, alt = 0, iface_class = 0, iface_sub = 0;
		size_t off = p[0];
		while (off + 2 <= n)
		{
			const uint8_t len = p[off];
			const uint8_t type = p[off + 1];
			if (len < 2 || off + len > n)
			{
				std::snprintf(line, sizeof(line), "a descriptor at byte %zu (length %u) runs past the end: the rest is not read", off, len);
				c.lines.emplace_back(line);
				break;
			}
			const uint8_t* d = p + off;
			line[0] = 0;
			if (type == 4 && len >= 9)
			{
				iface = d[2];
				alt = d[3];
				iface_class = d[5];
				iface_sub = d[6];
				std::snprintf(line, sizeof(line), "interface %u, alternate %u: %s (%02x/%02x/%02x), %u endpoint(s)", iface, alt,
					class_name(iface_class, iface_sub), d[5], d[6], d[7], d[4]);
			}
			else if (type == 5 && len >= 7)
			{
				endpoint_desc e;
				e.iface = iface;
				e.alt = alt;
				e.address = d[2];
				e.attributes = d[3];
				e.max_packet = static_cast<uint16_t>(d[4] | d[5] << 8);
				e.interval = d[6];
				c.endpoints.push_back(e);
				const unsigned extra = (e.max_packet >> 11) & 3;
				std::snprintf(line, sizeof(line), "  endpoint %#04x: %s %s, %u bytes%s, interval %u", e.address, (e.address & 0x80) ? "IN" : "OUT",
					transfer_type(e.attributes), e.max_packet & 0x7FFu, extra == 1 ? " x2" : extra == 2 ? " x3" : "", e.interval);
			}
			else if (type == 11 && len >= 8)
			{
				std::snprintf(line, sizeof(line), "interface association: interfaces %u-%u, %s", d[2], static_cast<unsigned>(d[2] + (d[3] ? d[3] - 1 : 0)),
					class_name(d[4], d[5]));
			}
			else if (type == 0x24 && len >= 3)
			{
				if (iface_class == 1 && iface_sub == 1 && d[2] == 2 && len >= 12)
				{
					std::snprintf(line, sizeof(line), "  audio input terminal %u: type %#06x, %u channel(s)", d[3], static_cast<unsigned>(d[4] | d[5] << 8), d[7]);
				}
				else if (iface_class == 1 && iface_sub == 2 && d[2] == 2 && len >= 8)
				{
					std::string rates;
					const unsigned count = d[7];
					for (unsigned i = 0; (count ? i < count : i < 2) && 8 + i * 3 + 2 < unsigned{len}; i++)
					{
						const unsigned hz = d[8 + i * 3] | d[9 + i * 3] << 8 | d[10 + i * 3] << 16;
						rates += (i ? (count ? ", " : " to ") : "") + std::to_string(hz);
					}
					std::snprintf(line, sizeof(line), "  audio format type %u: %u channel(s), %u-byte samples of %u bits, %s Hz", d[3], d[4], d[5], d[6],
						rates.empty() ? "?" : rates.c_str());
				}
				else
				{
					std::snprintf(line, sizeof(line), "  %s class descriptor, subtype %u (%u bytes)", class_name(iface_class, iface_sub), d[2], len);
				}
			}
			else if (type == 0x25)
			{
				std::snprintf(line, sizeof(line), "    class endpoint descriptor (%u bytes)", len);
			}
			else
			{
				std::snprintf(line, sizeof(line), "  descriptor type %#04x (%u bytes)", type, len);
			}
			c.lines.emplace_back(line);
			off += len;
		}
		return c;
	}

	// The bulk IN endpoint of interface `iface` (its first alternate setting). False when the configuration has none.
	inline bool find_bulk_in(const config_desc& c, uint8_t iface, uint8_t& address, uint16_t& max_packet)
	{
		for (const endpoint_desc& e : c.endpoints)
		{
			if (e.iface == iface && e.alt == 0 && (e.address & 0x80) && (e.attributes & 3) == 2)
			{
				address = e.address;
				max_packet = static_cast<uint16_t>(e.max_packet & 0x7FF);
				return true;
			}
		}
		return false;
	}

	// ---- the stream as it came (logs/eye-probe-stream.bin) -----------------------------------------------------------------------

	// For the driver's host tests: "EYEBULK1", then each transfer as its length and its USB status (4 bytes each, little-endian) and its
	// bytes. The first transfer that would take the record past `cap` bytes ends it.
	constexpr char record_magic[8] = {'E', 'Y', 'E', 'B', 'U', 'L', 'K', '1'};

	struct stream_record
	{
		size_t cap = 0;
		bool full = false;
		uint64_t transfers = 0;
		std::vector<uint8_t> bytes;

		bool add(const uint8_t* data, uint32_t len, int32_t status)
		{
			if (full)
				return false;
			const size_t head = bytes.empty() ? sizeof(record_magic) : 0;
			if (bytes.size() + head + 8 + len > cap || (len && !data))
			{
				full = true;
				return false;
			}
			if (head)
				bytes.insert(bytes.end(), record_magic, record_magic + sizeof(record_magic));
			const uint32_t s = static_cast<uint32_t>(status);
			for (const uint32_t v : {len, s})
			{
				for (int i = 0; i < 4; i++)
					bytes.push_back(static_cast<uint8_t>(v >> (i * 8)));
			}
			if (len)
				bytes.insert(bytes.end(), data, data + len);
			transfers++;
			return true;
		}
	};

	struct recorded_transfer
	{
		int32_t status = 0;
		std::vector<uint8_t> bytes;
	};

	// A record read back; false when it is not one or is cut short.
	inline bool read_record(const uint8_t* p, size_t n, std::vector<recorded_transfer>& out)
	{
		out.clear();
		if (!p || n < sizeof(record_magic) || std::memcmp(p, record_magic, sizeof(record_magic)) != 0)
			return false;
		size_t off = sizeof(record_magic);
		while (off < n)
		{
			if (n - off < 8)
				return false;
			uint32_t len = 0, status = 0;
			for (int i = 0; i < 4; i++)
			{
				len |= static_cast<uint32_t>(p[off + i]) << (i * 8);
				status |= static_cast<uint32_t>(p[off + 4 + i]) << (i * 8);
			}
			off += 8;
			if (n - off < len)
				return false;
			recorded_transfer t;
			t.status = static_cast<int32_t>(status);
			t.bytes.assign(p + off, p + off + len);
			out.push_back(std::move(t));
			off += len;
		}
		return true;
	}

	// ---- what the probe found ----------------------------------------------------------------------------------------------------

	struct probe_facts
	{
		bool found = false;       // a node with the Eye's IDs (the kernel's copy of its device descriptor)
		bool live_answer = false; // a standard request sent to the camera came back (GET_DESCRIPTOR)
		bool vendor_in = false;   // a vendor IN request came back (a bridge register read)
		bool vendor_out = false;  // a vendor OUT request went through (a bridge register written)
		bool bulk_tried = false;  // the stream was tried (not when time ran out, or the camera stopped answering first)
		bool bulk_open = false;   // USB_FS took the bulk endpoint: USB_FS_INIT, USB_FS_OPEN and the first USB_FS_START went through
		uint64_t bulk_bytes = 0;  // the bytes the bulk transfers brought
		uint64_t frames = 0;      // the whole frames among them
	};

	enum class outcome : uint8_t
	{
		no_camera,       // no PS3 Eye among the nodes
		nothing_answers, // its node opens, but no request sent to it comes back
		standard_only,   // it answers (standard requests, maybe vendor reads), but vendor writes, which the set-up needs, do not go through
		vendor_only,     // vendor requests work; the bulk endpoint was not tried
		bulk_refused,    // vendor requests work; USB_FS does not take the bulk endpoint
		bulk_silent,     // vendor requests work, USB_FS takes the bulk endpoint, and no data comes
		bulk_no_frames,  // bulk data comes, but no whole frame among it
		bulk_works,      // whole frames come through bulk
	};

	constexpr outcome decide(const probe_facts& f)
	{
		if (!f.found)
			return outcome::no_camera;
		if (!f.vendor_out)
			return f.live_answer || f.vendor_in ? outcome::standard_only : outcome::nothing_answers;
		if (!f.bulk_tried)
			return outcome::vendor_only;
		if (!f.bulk_open)
			return outcome::bulk_refused;
		if (!f.bulk_bytes)
			return outcome::bulk_silent;
		if (!f.frames)
			return outcome::bulk_no_frames;
		return outcome::bulk_works;
	}

	// The RESULT line's tag, for a search through the logs.
	constexpr const char* outcome_tag(outcome o)
	{
		switch (o)
		{
			case outcome::no_camera: return "no-camera";
			case outcome::nothing_answers: return "nothing-answers";
			case outcome::standard_only: return "standard-only";
			case outcome::vendor_only: return "vendor-only";
			case outcome::bulk_refused: return "bulk-refused";
			case outcome::bulk_silent: return "bulk-silent";
			case outcome::bulk_no_frames: return "bulk-no-frames";
			case outcome::bulk_works: return "bulk-works";
		}
		return "?";
	}

	// What the outcome means for the full camera driver.
	constexpr const char* outcome_text(outcome o)
	{
		switch (o)
		{
			case outcome::no_camera:
				return "no PS3 Eye was found, nothing was tried: plug it in before the game starts (the nodes seen are listed above)";
			case outcome::nothing_answers:
				return "nothing answers: the Eye's node opens, but no request sent to it comes back; the PS5 may have stopped the port (try "
				       "another port or a powered hub); if it never answers, the title cannot use a PS3 Eye";
			case outcome::standard_only:
				return "only standard requests work: vendor writes do not go through, so the title cannot set the camera up; the set-up "
				       "would have to come from the PS5SX3 Helper (root), and the title could still read the picture if USB_FS takes the bulk "
				       "endpoint (see the brackets)";
			case outcome::vendor_only:
				return "vendor requests work, so the title can set the camera up; the bulk endpoint was not tried (see the lines above)";
			case outcome::bulk_refused:
				return "only vendor requests work: USB_FS does not take the bulk endpoint, so the title can set the camera up but not read "
				       "its picture; the picture would have to come through the PS5SX3 Helper";
			case outcome::bulk_silent:
				return "vendor requests work and USB_FS takes the bulk endpoint, but no data came: the camera did not stream (see the sensor "
				       "and set-up lines); bulk in the title is still possible";
			case outcome::bulk_no_frames:
				return "bulk works in the title (data comes) but no whole frame was put together: the set-up or the frame assembly needs a fix "
				       "(see the payload lines); the driver can live in the title";
			case outcome::bulk_works:
				return "bulk works in the title: the full driver can run in the title";
		}
		return "?";
	}
}
