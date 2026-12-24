// PS5SX3 TB15.3 (AI-assisted): the USB controllers the console does not take as its own, decoded: a PS3 USB guitar (Guitar Hero /
// Rock Band dongles and wired guitars, or a modded guitar set to act as a PS3 controller), PS3 USB drums, a generic PS3 USB pad, a
// DualShock 3 on a cable, and XInput (Xbox 360) pads and guitars. The reader and decoder of PS5SX2 (ProsperoUsbPad.cpp,
// OrbisUsbPadDecode.h), with the PS3 side of it kept as it is: header-only and free of the console's APIs, so the host test
// (tools/ps5/tests/test-usb-pad-ps5.sh) runs it on a PC. ps5_usb_pad.cpp opens the devices and feeds the reports here.
//
// Every report becomes one state in PS3 terms: 13 buttons numbered as PS3 USB pads number them (1 Square, 2 Cross, 3 Circle,
// 4 Triangle, 5 L1, 6 R1, 7 L2, 8 R2, 9 Select, 10 Start, 11 L3, 12 R3, 13 PS), a hat (0 up .. 7 up-left, 8 none), four axes 0..255
// (X, Y, Z, Rz: the left stick and the right stick) and, where the report has them, the motion sensor's four 10-bit values.
//
// That is what a PS3 itself makes of such a device: its pad driver hands the game the HID buttons on the same cellPad buttons, the hat
// on the D-pad, X/Y/Z/Rz on the sticks and the motion bytes on the sensors. A PS3 guitar therefore needs no mapping at all: its frets
// (green Cross, red Circle, yellow Triangle, blue Square, orange L1), strum (the hat's up and down), whammy (Z: the right stick's X,
// resting at 0x7f/0x80), star power (Select) and tilt (the guitar's own: a motion value or a button) reach the game as the guitar sends
// them. Only XInput guitars are translated, to the same PS3 layout (to_ps3()).
//
// (PS5SX2's swap of yellow and blue, vk-285-143, is on the PS2 side: the PS2 Guitar controller's bindings. It is not needed here.)
//
// TB16.5: the reader's choices that need no console (which route takes a device, in which order, how libSceUsbd is found) are here too,
// at the end, so the host test checks them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::input::usb
{
	// ---- HID report descriptors: the input fields, where each sits in its report --------------------------------------------

	struct hid_field
	{
		uint16_t page = 0, usage = 0;
		uint8_t report_id = 0;
		uint32_t bit = 0, size = 0; // offset after the report ID byte, and width, in bits
		int32_t lmin = 0, lmax = 0;
	};

	struct hid_layout
	{
		bool ok = false;
		bool has_ids = false;
		bool gamepad = false;  // a top collection of Generic Desktop Joystick (4) or Game Pad (5)
		bool keyboard = false; // ... Keyboard (6) or Mouse (2): never taken as a pad
		std::vector<hid_field> fields; // input fields with a usage (padding left out)
	};

	inline uint32_t hid_unsigned(const uint8_t* p, int n)
	{
		uint32_t v = 0;
		for (int i = 0; i < n; i++)
			v |= static_cast<uint32_t>(p[i]) << (8 * i);
		return v;
	}

	inline int32_t hid_signed(const uint8_t* p, int n)
	{
		const uint32_t v = hid_unsigned(p, n);
		if (n == 1) return static_cast<int8_t>(v);
		if (n == 2) return static_cast<int16_t>(v);
		return static_cast<int32_t>(v);
	}

	// The input items of a report descriptor (HID 1.11 section 6.2.2). Output and feature items advance nothing: they live in other
	// reports. Push/Pop are followed; long items are skipped.
	inline hid_layout parse_hid(const uint8_t* d, size_t n)
	{
		hid_layout out;
		struct globals
		{
			uint16_t page = 0;
			int32_t lmin = 0, lmax = 0;
			uint32_t size = 0, count = 0;
			uint8_t id = 0;
		} g;
		std::vector<globals> stack;
		std::vector<uint32_t> usages; // local: page << 16 | usage when given with a page, else usage
		uint32_t umin = 0, umax = 0;
		bool have_range = false;
		uint32_t offset[256] = {};
		int depth = 0;
		size_t i = 0;
		while (i < n)
		{
			const uint8_t prefix = d[i];
			if (prefix == 0xFE) // long item
			{
				if (i + 2 >= n)
					break;
				i += 3 + d[i + 1];
				continue;
			}
			int len = prefix & 3;
			if (len == 3)
				len = 4;
			if (i + 1 + len > n)
				break;
			const uint8_t* data = d + i + 1;
			const uint8_t tag = prefix & 0xFC;
			const uint32_t u = hid_unsigned(data, len);
			switch (tag)
			{
				// main
				case 0x80: // Input
				{
					const bool constant = (u & 1) != 0;
					const bool variable = (u & 2) != 0;
					uint32_t& off = offset[g.id];
					// A report is at most 1 KiB here and a field at most 32 bits: a descriptor that says more is broken.
					if (g.size == 0 || g.size > 32 || g.count > 1024 || off + g.size * g.count > 8192)
					{
						usages.clear();
						have_range = false;
						break;
					}
					for (uint32_t k = 0; k < g.count; k++)
					{
						uint32_t usage = 0;
						if (!usages.empty())
							usage = usages[std::min<size_t>(k, usages.size() - 1)];
						else if (have_range)
							usage = std::min(umin + k, umax);
						if (!constant && variable && (usage != 0 || have_range))
						{
							hid_field f;
							f.page = (usage >> 16) ? static_cast<uint16_t>(usage >> 16) : g.page;
							f.usage = static_cast<uint16_t>(usage & 0xFFFF);
							f.report_id = g.id;
							f.bit = off;
							f.size = g.size;
							f.lmin = g.lmin;
							f.lmax = g.lmax;
							out.fields.push_back(f);
						}
						off += g.size;
					}
					usages.clear();
					have_range = false;
					break;
				}
				case 0x90: // Output
				case 0xB0: // Feature
					usages.clear();
					have_range = false;
					break;
				case 0xA0: // Collection
					if (depth == 0 && u == 1 /* application */)
					{
						const uint32_t usage = !usages.empty() ? (usages[0] & 0xFFFF) : 0;
						if (g.page == 1 && (usage == 4 || usage == 5))
							out.gamepad = true;
						if (g.page == 1 && (usage == 2 || usage == 6))
							out.keyboard = true;
					}
					depth++;
					usages.clear();
					have_range = false;
					break;
				case 0xC0: // End Collection
					if (depth > 0)
						depth--;
					break;
				// global
				case 0x04: g.page = static_cast<uint16_t>(u); break;
				case 0x14: g.lmin = hid_signed(data, len); break;
				case 0x24: g.lmax = len ? hid_signed(data, len) : 0; break;
				case 0x74: g.size = u; break;
				case 0x84:
					g.id = static_cast<uint8_t>(u);
					out.has_ids = true;
					break;
				case 0x94: g.count = u; break;
				case 0xA4: stack.push_back(g); break;
				case 0xB4:
					if (!stack.empty())
					{
						g = stack.back();
						stack.pop_back();
					}
					break;
				// local
				case 0x08: usages.push_back(len == 4 ? u : (u & 0xFFFF)); break;
				case 0x18:
					umin = len == 4 ? (u & 0xFFFF) : u;
					have_range = true;
					break;
				case 0x28: umax = len == 4 ? (u & 0xFFFF) : u; break;
				default: break;
			}
			i += 1 + len;
		}
		// A logical maximum that reads negative as a signed byte (0x26 0xFF 0x00 is 255; 0x25 0xFF alone is -1): taken as unsigned when
		// the minimum is not negative, as most parsers do.
		for (hid_field& f : out.fields)
			if (f.lmin >= 0 && f.lmax < f.lmin && f.size > 0 && f.size < 32)
				f.lmax = static_cast<int32_t>((1u << f.size) - 1);
		out.ok = !out.fields.empty();
		return out;
	}

	inline uint32_t extract_bits(const uint8_t* r, size_t n, uint32_t bit, uint32_t size)
	{
		uint32_t v = 0;
		for (uint32_t k = 0; k < size && k < 32; k++)
		{
			const uint32_t b = bit + k;
			if (b / 8 >= n)
				break;
			v |= static_cast<uint32_t>((r[b / 8] >> (b % 8)) & 1u) << k;
		}
		return v;
	}

	// ---- The common state, in PS3 terms --------------------------------------------------------------------------------------

	enum ps3_button : uint16_t
	{
		b_square = 1u << 0,
		b_cross = 1u << 1,
		b_circle = 1u << 2,
		b_triangle = 1u << 3,
		b_l1 = 1u << 4,
		b_r1 = 1u << 5,
		b_l2 = 1u << 6,
		b_r2 = 1u << 7,
		b_select = 1u << 8,
		b_start = 1u << 9,
		b_l3 = 1u << 10,
		b_r3 = 1u << 11,
		b_ps = 1u << 12,
	};

	struct common
	{
		uint16_t buttons = 0;
		uint8_t hat = 8; // 0 up, 1 up-right, 2 right ... 7 up-left, 8 none
		uint8_t lx = 128, ly = 128, rx = 128, ry = 128;
		uint8_t l2 = 0, r2 = 0;     // analog triggers where the device has them (else from the buttons)
		bool tilt = false;          // XInput guitars: the right stick's Y past half
		bool have_motion = false;   // motion[] holds the report's motion sensor (PS3 layouts)
		uint16_t motion[4] = {512, 399, 512, 512}; // X, Y, Z, G: 0..1023, the DualShock 3's values at rest
	};

	enum class format : uint8_t
	{
		none,
		hid,       // a HID gamepad read through its report descriptor, PS3 button numbering
		ps3_fixed, // a PS3 USB pad without a descriptor to read: buttons in bytes 0-1, hat in 2, sticks in 3-6, motion in 19-26
		ds3,       // Sony's DualShock 3 (054c:0268), report 1
		xinput,    // Xbox 360 wired protocol (vendor class 0xff, subclass 0x5d)
	};

	inline const char* format_name(format f)
	{
		switch (f)
		{
			case format::hid: return "HID gamepad (PS3 numbering)";
			case format::ps3_fixed: return "PS3 USB pad (fixed layout)";
			case format::ds3: return "DualShock 3";
			case format::xinput: return "XInput";
			default: return "none";
		}
	}

	inline uint8_t scale8(int32_t v, int32_t lmin, int32_t lmax)
	{
		if (lmax <= lmin)
			return 128;
		const int64_t s = (static_cast<int64_t>(std::clamp(v, lmin, lmax)) - lmin) * 255 / (static_cast<int64_t>(lmax) - lmin);
		return static_cast<uint8_t>(s);
	}

	inline int32_t field_value(const hid_field& f, const uint8_t* r, size_t n)
	{
		const uint32_t raw = extract_bits(r, n, f.bit, f.size);
		if (f.lmin < 0 && f.size > 0 && f.size < 32 && (raw >> (f.size - 1)) & 1u)
			return static_cast<int32_t>(raw | ~((1u << f.size) - 1u));
		return static_cast<int32_t>(raw);
	}

	// A HID report through its layout. Report IDs: the first byte names the report; fields of other reports are skipped. The PS3
	// layout's motion sensor is the vendor page's usages 0x2C to 0x2F (10 bits each).
	inline bool decode_hid(const hid_layout& L, const uint8_t* report, size_t n, common& c)
	{
		if (!L.ok || n == 0)
			return false;
		uint8_t id = 0;
		const uint8_t* body = report;
		size_t len = n;
		if (L.has_ids)
		{
			id = report[0];
			body = report + 1;
			len = n - 1;
		}
		common o;
		bool any = false, have_z = false, have_rz = false, have_rx = false, have_ry = false;
		uint8_t z = 128, rz = 128, rxv = 128, ryv = 128;
		for (const hid_field& f : L.fields)
		{
			if (f.report_id != id)
				continue;
			if (f.bit + f.size > len * 8)
				continue;
			const int32_t v = field_value(f, body, len);
			if (f.page == 9 && f.usage >= 1 && f.usage <= 13)
			{
				if (v != 0)
					o.buttons |= static_cast<uint16_t>(1u << (f.usage - 1));
				any = true;
			}
			else if (f.page == 1)
			{
				switch (f.usage)
				{
					case 0x30: o.lx = scale8(v, f.lmin, f.lmax); any = true; break;
					case 0x31: o.ly = scale8(v, f.lmin, f.lmax); any = true; break;
					case 0x32: z = scale8(v, f.lmin, f.lmax); have_z = true; break;
					case 0x35: rz = scale8(v, f.lmin, f.lmax); have_rz = true; break;
					case 0x33: rxv = scale8(v, f.lmin, f.lmax); have_rx = true; break;
					case 0x34: ryv = scale8(v, f.lmin, f.lmax); have_ry = true; break;
					case 0x39:
					{
						const int32_t h = v - f.lmin;
						const int32_t steps = f.lmax - f.lmin + 1;
						o.hat = (v < f.lmin || v > f.lmax) ? 8 : steps == 8 ? static_cast<uint8_t>(h)
						                                     : steps == 4 ? static_cast<uint8_t>(h * 2) : 8;
						any = true;
						break;
					}
					default: break;
				}
			}
			else if (f.page == 0xFF00 && f.usage >= 0x2C && f.usage <= 0x2F && f.size >= 10)
			{
				o.motion[f.usage - 0x2C] = static_cast<uint16_t>(std::clamp(v, 0, 1023));
				o.have_motion = true;
			}
		}
		// PS3 pads put the right stick on Z and Rz; others on Rx and Ry.
		if (have_z || have_rz)
		{
			o.rx = have_z ? z : 128;
			o.ry = have_rz ? rz : 128;
		}
		else
		{
			o.rx = have_rx ? rxv : 128;
			o.ry = have_ry ? ryv : 128;
		}
		any = any || have_z || have_rz || have_rx || have_ry;
		if (!any)
			return false;
		o.l2 = (o.buttons & b_l2) ? 255 : 0;
		o.r2 = (o.buttons & b_r2) ? 255 : 0;
		c = o;
		return true;
	}

	// The common PS3 third-party layout (27 bytes, no report ID): 13 buttons, 3 padding bits, the hat's 4 bits and 4 more, the four
	// sticks, 12 pressure bytes, then the motion sensor (four 16-bit little-endian values, 10 bits used). What a PS3 Guitar Hero
	// guitar (12ba:0100) sends.
	inline bool decode_ps3_fixed(const uint8_t* r, size_t n, common& c)
	{
		if (n < 7)
			return false;
		common o;
		o.buttons = static_cast<uint16_t>((r[0] | (r[1] << 8)) & 0x1FFF);
		o.hat = (r[2] & 0x0F) <= 7 ? (r[2] & 0x0F) : 8;
		o.lx = r[3];
		o.ly = r[4];
		o.rx = r[5];
		o.ry = r[6];
		o.l2 = (o.buttons & b_l2) ? 255 : 0;
		o.r2 = (o.buttons & b_r2) ? 255 : 0;
		if (n >= 27)
		{
			for (int k = 0; k < 4; k++)
				o.motion[k] = static_cast<uint16_t>((r[19 + 2 * k] | (r[20 + 2 * k] << 8)) & 0x3FF);
			o.have_motion = true;
		}
		c = o;
		return true;
	}

	// DualShock 3 (USB report 1, 49 bytes): byte 2 Select, L3, R3, Start, Up, Right, Down, Left; byte 3 L2, R2, L1, R1, Triangle,
	// Circle, Cross, Square; byte 4 the PS button; sticks in 6-9; the triggers' pressure in 18 and 19; the motion sensor in 41-48
	// (big-endian, 10 bits).
	inline bool decode_ds3(const uint8_t* r, size_t n, common& c)
	{
		if (n < 20 || r[0] != 0x01)
			return false;
		common o;
		const uint8_t a = r[2], b = r[3];
		if (a & 0x01) o.buttons |= b_select;
		if (a & 0x02) o.buttons |= b_l3;
		if (a & 0x04) o.buttons |= b_r3;
		if (a & 0x08) o.buttons |= b_start;
		if (b & 0x01) o.buttons |= b_l2;
		if (b & 0x02) o.buttons |= b_r2;
		if (b & 0x04) o.buttons |= b_l1;
		if (b & 0x08) o.buttons |= b_r1;
		if (b & 0x10) o.buttons |= b_triangle;
		if (b & 0x20) o.buttons |= b_circle;
		if (b & 0x40) o.buttons |= b_cross;
		if (b & 0x80) o.buttons |= b_square;
		if (r[4] & 0x01) o.buttons |= b_ps;
		const bool up = a & 0x10, right = a & 0x20, down = a & 0x40, left = a & 0x80;
		o.hat = up ? (right ? 1 : left ? 7 : 0) : down ? (right ? 3 : left ? 5 : 4) : right ? 2 : left ? 6 : 8;
		o.lx = r[6];
		o.ly = r[7];
		o.rx = r[8];
		o.ry = r[9];
		o.l2 = std::max<uint8_t>(r[18], (o.buttons & b_l2) ? 255 : 0);
		o.r2 = std::max<uint8_t>(r[19], (o.buttons & b_r2) ? 255 : 0);
		if (n >= 49)
		{
			for (int k = 0; k < 4; k++)
				o.motion[k] = static_cast<uint16_t>(((r[41 + 2 * k] << 8) | r[42 + 2 * k]) & 0x3FF);
			o.have_motion = true;
		}
		c = o;
		return true;
	}

	inline uint8_t xstick(int16_t v, bool invert)
	{
		int32_t s = (static_cast<int32_t>(v) + 32768) >> 8; // 0..255
		if (invert)
			s = 255 - s;
		return static_cast<uint8_t>(std::clamp(s, 0, 255));
	}

	// Xbox 360 wired report: type 0, length 0x14, buttons (LE16) in 2-3, the triggers in 4 and 5, the sticks (s16) in 6-13.
	inline bool decode_xinput(const uint8_t* r, size_t n, common& c)
	{
		if (n < 14 || r[0] != 0x00 || r[1] < 0x14)
			return false;
		common o;
		const uint16_t w = static_cast<uint16_t>(r[2] | (r[3] << 8));
		const bool up = w & 0x0001, down = w & 0x0002, left = w & 0x0004, right = w & 0x0008;
		o.hat = up ? (right ? 1 : left ? 7 : 0) : down ? (right ? 3 : left ? 5 : 4) : right ? 2 : left ? 6 : 8;
		if (w & 0x0010) o.buttons |= b_start;
		if (w & 0x0020) o.buttons |= b_select;
		if (w & 0x0040) o.buttons |= b_l3;
		if (w & 0x0080) o.buttons |= b_r3;
		if (w & 0x0100) o.buttons |= b_l1;
		if (w & 0x0200) o.buttons |= b_r1;
		if (w & 0x0400) o.buttons |= b_ps;
		if (w & 0x1000) o.buttons |= b_cross;    // A
		if (w & 0x2000) o.buttons |= b_circle;   // B
		if (w & 0x4000) o.buttons |= b_square;   // X
		if (w & 0x8000) o.buttons |= b_triangle; // Y
		o.l2 = r[4];
		o.r2 = r[5];
		if (o.l2 >= 64) o.buttons |= b_l2;
		if (o.r2 >= 64) o.buttons |= b_r2;
		int16_t lx, ly, rx, ry;
		std::memcpy(&lx, r + 6, 2);
		std::memcpy(&ly, r + 8, 2);
		std::memcpy(&rx, r + 10, 2);
		std::memcpy(&ry, r + 12, 2);
		o.lx = xstick(lx, false);
		o.ly = xstick(ly, true); // XInput's Y is up-positive
		o.rx = xstick(rx, false);
		o.ry = xstick(ry, true);
		o.tilt = ry > 16384;
		c = o;
		return true;
	}

	// ---- Which devices, and as what ------------------------------------------------------------------------------------------

	// Sony's PS4 and PS5 controllers and accessories are the system's: the console's pad service already reads them, and taking their
	// interface away would take the controller from the whole console. The DualShock 3 (0268) is not a PS5 controller.
	inline bool system_owned(uint16_t vid, uint16_t pid)
	{
		if (vid != 0x054C)
			return false;
		return pid != 0x0268;
	}

	inline std::string lower(std::string_view s)
	{
		std::string a(s);
		for (char& ch : a)
			ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		return a;
	}

	inline bool contains_no_case(std::string_view s, std::string_view what)
	{
		return lower(s).find(lower(what)) != std::string::npos;
	}

	// What a device is to the game.
	enum class role : uint8_t
	{
		pad,    // a pad (the standard class, shown as a DualShock 3)
		guitar, // cellPad's guitar class
		drums,  // cellPad's drum class
	};

	inline const char* role_name(role r)
	{
		switch (r)
		{
			case role::guitar: return "guitar";
			case role::drums: return "drums";
			default: return "pad";
		}
	}

	// A guitar by its IDs or name: RedOctane/Activision's PS3 Guitar Hero guitar (12ba:0100), Harmonix's PS3 Rock Band guitars
	// (12ba:0200-020f), the Xbox 360 guitars (1430:4748 Guitar Hero, 1bad:0002 Rock Band), and anything whose product string says
	// "guitar" (a modded guitar usually keeps that).
	inline bool looks_like_guitar(uint16_t vid, uint16_t pid, std::string_view product)
	{
		if (vid == 0x12BA && (pid == 0x0100 || (pid >= 0x0200 && pid <= 0x020F)))
			return true;
		if ((vid == 0x1430 && pid == 0x4748) || (vid == 0x1BAD && pid == 0x0002))
			return true;
		return contains_no_case(product, "guitar");
	}

	// The PS3 drum kits: Guitar Hero's (12ba:0120) and Rock Band's (12ba:0210-021f).
	inline bool looks_like_drums(uint16_t vid, uint16_t pid, std::string_view product)
	{
		if (vid == 0x12BA && (pid == 0x0120 || (pid >= 0x0210 && pid <= 0x021F)))
			return true;
		return contains_no_case(product, "drum");
	}

	// ---- The game: is it one a USB guitar is for? ----------------------------------------------------------------------------

	// Serials known for sure (the title words below catch the rest, in every region's PARAM.SFO title).
	inline bool guitar_game_serial(std::string_view serial)
	{
		static constexpr std::string_view serials[] = {
			"BLES00134", // Guitar Hero III: Legends of Rock (EU; the tester's)
			"BLUS30487", // Guitar Hero: Warriors of Rock (US; rpcs3/Emu/Cell/Modules/cellMic.h)
		};
		return std::find(std::begin(serials), std::end(serials), serial) != std::end(serials);
	}

	// Guitar Hero (III, World Tour, 5, Warriors of Rock, Metallica, Aerosmith, Van Halen, Smash Hits / Greatest Hits), Band Hero and
	// Rock Band (1, 2, 3, The Beatles, Green Day, LEGO): by the title's words, the Japanese ones included, or the serial.
	inline bool is_guitar_game(std::string_view serial, std::string_view title)
	{
		if (guitar_game_serial(serial))
			return true;
		const std::string t = lower(title);
		for (std::string_view w : {"guitar hero", "guitarhero", "rock band", "rockband", "band hero", "ギターヒーロー", "ロックバンド"})
			if (t.find(w) != std::string::npos)
				return true;
		return false;
	}

	inline bool is_rock_band_game(std::string_view title)
	{
		const std::string t = lower(title);
		return t.find("rock band") != std::string::npos || t.find("rockband") != std::string::npos || t.find("ロックバンド") != std::string::npos;
	}

	// ---- What the game is shown --------------------------------------------------------------------------------------------

	constexpr uint16_t vid_sony = 0x054C;        // Sony Corp.
	constexpr uint16_t vid_sony_cea = 0x12BA;    // Sony Computer Entertainment America (the PS3 instruments)
	constexpr uint16_t pid_ds3 = 0x0268;
	constexpr uint16_t pid_gh_guitar = 0x0100;   // RedOctane / Activision Guitar Hero guitar
	constexpr uint16_t pid_gh_drums = 0x0120;
	constexpr uint16_t pid_rb_guitar = 0x0200;   // Harmonix Rock Band guitar
	constexpr uint16_t pid_rb_drums = 0x0210;
	constexpr uint32_t class_standard = 0, class_guitar = 1, class_drum = 2; // CELL_PAD_PCLASS_TYPE_*

	struct presented
	{
		uint32_t class_type = class_standard;
		uint16_t vid = vid_sony, pid = pid_ds3;
		const char* why = "";
	};

	// What cellPad shows: the device's own PS3 IDs when it is one of the PS3 instruments; otherwise the instrument of the game's series
	// (a Rock Band game: Harmonix's, else RedOctane's), unless forced (force_rb / force_gh: the flags usbguitar-rb / usbguitar-gh).
	inline presented present(role r, uint16_t vid, uint16_t pid, std::string_view product, bool rock_band_game, bool force_gh, bool force_rb)
	{
		presented p;
		if (r == role::pad)
		{
			p.why = "a pad: a DualShock 3";
			return p;
		}
		const std::string prod = lower(product);
		bool rb;
		if (force_rb || force_gh)
		{
			rb = force_rb;
			p.why = force_rb ? "flag usbguitar-rb" : "flag usbguitar-gh";
		}
		else if (vid == vid_sony_cea && (pid == pid_gh_guitar || pid == pid_gh_drums))
		{
			rb = false;
			p.why = "its own IDs (Guitar Hero)";
		}
		else if (vid == vid_sony_cea && pid >= 0x0200 && pid <= 0x021F)
		{
			rb = true;
			p.why = "its own IDs (Rock Band)";
		}
		else if ((vid == 0x1BAD && pid == 0x0002) || prod.find("harmonix") != std::string::npos || prod.find("rock band") != std::string::npos)
		{
			rb = true;
			p.why = "a Rock Band instrument (its IDs or name)";
		}
		else if ((vid == 0x1430 && pid == 0x4748) || prod.find("guitar hero") != std::string::npos || prod.find("redoctane") != std::string::npos)
		{
			rb = false;
			p.why = "a Guitar Hero instrument (its IDs or name)";
		}
		else
		{
			rb = rock_band_game;
			p.why = rock_band_game ? "unknown instrument, a Rock Band game" : "unknown instrument, Guitar Hero's by default";
		}
		p.vid = vid_sony_cea;
		if (r == role::guitar)
		{
			p.class_type = class_guitar;
			p.pid = rb ? pid_rb_guitar : pid_gh_guitar;
		}
		else
		{
			p.class_type = class_drum;
			p.pid = rb ? pid_rb_drums : pid_gh_drums;
		}
		return p;
	}

	// ---- Out: the PS3 state RPCS3's pad gets -----------------------------------------------------------------------------------

	// The PS3 Guitar Hero guitar's tilt sensor (the motion sensor's X) at rest and tilted up, for XInput guitars, whose tilt is the
	// right stick's Y.
	constexpr uint16_t tilt_rest = 0x1F7;
	constexpr uint16_t tilt_up = 0x184;

	// The whammy's rest is taken from the first report for XInput guitars (they rest at the bottom: 0), so the bar reads from where
	// it sits.
	struct whammy_cal
	{
		bool have = false;
		uint8_t rest = 0;
	};

	// The device's state as a PS3 would see it. PS3 devices (hid, ps3_fixed, ds3) pass unchanged. XInput guitars are translated to
	// the PS3 guitar: frets A/B/Y/X/LB -> Cross/Circle/Triangle/Square/L1 (already so after decode_xinput), Back (star power) on
	// Select, strum on the hat, whammy (the right stick's X, resting at the bottom) on Z from 0x80 up to 0xFF, tilt on the motion
	// sensor's X.
	inline common to_ps3(const common& c, format f, role r, whammy_cal& cal)
	{
		if (f != format::xinput || r != role::guitar)
			return c;
		common o = c;
		if (!cal.have)
		{
			cal.have = true;
			cal.rest = c.rx;
		}
		const int span = std::max<int>(1, 255 - cal.rest);
		const int d = std::max<int>(0, static_cast<int>(c.rx) - cal.rest);
		o.rx = static_cast<uint8_t>(std::clamp(128 + (d * 127) / span, 128, 255));
		o.ry = 128;
		o.motion[0] = c.tilt ? tilt_up : tilt_rest;
		o.have_motion = true;
		return o;
	}

	// ---- USB descriptors: the interface to read --------------------------------------------------------------------------------

	struct target
	{
		bool ok = false;
		uint8_t iface = 0, alt = 0;
		uint8_t ep_in = 0;   // the interrupt IN endpoint's address (0x81 ...)
		uint16_t max_packet = 64;
		uint8_t iface_class = 0, iface_subclass = 0, iface_protocol = 0;
		uint16_t report_desc_len = 0; // from the HID descriptor (0 for XInput)
		bool xinput = false;
	};

	// The first interface of a configuration descriptor (and the interfaces and endpoints after it) that is a HID gamepad (class 3,
	// not a boot keyboard or mouse) or an XInput controller (0xff/0x5d/0x01), with an interrupt IN endpoint.
	inline target find_target(const uint8_t* d, size_t n)
	{
		target best, cur;
		bool in_iface = false;
		size_t i = 0;
		while (i + 2 <= n)
		{
			const uint8_t len = d[i], type = d[i + 1];
			if (len < 2 || i + len > n)
				break;
			if (type == 4 && len >= 9) // interface
			{
				if (in_iface && cur.ok && !best.ok)
					best = cur;
				cur = target();
				cur.iface = d[i + 2];
				cur.alt = d[i + 3];
				cur.iface_class = d[i + 5];
				cur.iface_subclass = d[i + 6];
				cur.iface_protocol = d[i + 7];
				const bool hid = cur.iface_class == 3 && !(cur.iface_subclass == 1 && (cur.iface_protocol == 1 || cur.iface_protocol == 2));
				cur.xinput = cur.iface_class == 0xFF && cur.iface_subclass == 0x5D && cur.iface_protocol == 0x01;
				in_iface = cur.alt == 0 && (hid || cur.xinput);
			}
			else if (type == 0x21 && len >= 9 && in_iface) // HID descriptor: the first class descriptor's length
			{
				if (d[i + 6] == 0x22)
					cur.report_desc_len = static_cast<uint16_t>(d[i + 7] | (d[i + 8] << 8));
			}
			else if (type == 5 && len >= 7 && in_iface) // endpoint
			{
				const uint8_t addr = d[i + 2], attr = d[i + 3];
				if ((addr & 0x80) && (attr & 3) == 3 && !cur.ok)
				{
					cur.ep_in = addr;
					cur.max_packet = static_cast<uint16_t>((d[i + 4] | (d[i + 5] << 8)) & 0x7FF);
					cur.ok = true;
				}
			}
			i += len;
		}
		if (in_iface && cur.ok && !best.ok)
			best = cur;
		return best;
	}

	// A report whose shape says what sent it (a device known only by its endpoint node): the PS3 layout (27 bytes or more, the hat
	// nibble 0-8 or 15), a DualShock 3 (report 1, 49 bytes) or XInput (type 0, length 0x14).
	inline format guess_format(const uint8_t* r, size_t n)
	{
		if (n >= 20 && r[0] == 0x00 && r[1] == 0x14)
			return format::xinput;
		if (n == 49 && r[0] == 0x01)
			return format::ds3;
		if (n >= 27 && n <= 64 && ((r[2] & 0x0F) <= 8 || (r[2] & 0x0F) == 0x0F))
			return format::ps3_fixed;
		return format::none;
	}

	// ---- TB16.5: the routes to a device, in the order they are tried -------------------------------------------------------------
	//
	// TB16.x (41,147 [USBPAD] lines from the testers' consoles): in Guitar Hero / Rock Band games the deep probe found the guitars'
	// dongles (12ba:0100, 1430:4748) by their descriptors on the ugen control node (/dev/ugenB.A opens; USB_GET_DEVICE_DESC, USB_GET_CONFIG
	// and USB_DO_REQUEST answer; USB_GET_DEVICEINFO does not: ENOTTY), then opened the gamepad endpoint's own node (/dev/usb/B.A.E), got
	// EACCES, and no guitar was ever taken. PS5SX2 asks the HEN for its jailbreak and waits for uid 0 before its USB scan; this title does
	// not, and the endpoint nodes are root's. The control node is not, and the USB_FS ioctls on it read the endpoint: TB16.4's Skylanders
	// portal got the same EACCES on its endpoint node and then read its reports through USB_FS on the same consoles. So a device whose
	// descriptors name a gamepad interface is taken at once, and read through its endpoint node when the title may open it, else through
	// USB_FS on the control node (what FreeBSD's libusb, and so libSceUsbd, does anyway).

	// What the deep probe does with a ugen device the kernel does not describe through USB_GET_DEVICEINFO.
	enum class probe_verdict : uint8_t
	{
		left_alone,          // a radio, hub, drive, audio/video device, one of Sony's controllers or a toy portal
		no_gamepad,          // its configuration has no HID gamepad or XInput interface with an interrupt IN endpoint
		take_by_descriptors, // a gamepad interface: taken (endpoint node, else USB_FS on the control node)
		by_reports,          // nothing to go by: its endpoint nodes are opened, the first whose reports look like a pad's is taken
	};

	// Device classes that are never a gamepad: wireless radio (the console's own Bluetooth), hub, mass storage, audio, video.
	inline bool never_a_gamepad_class(uint8_t device_class)
	{
		return device_class == 0xE0 || device_class == 0x09 || device_class == 0x08 || device_class == 0x01 || device_class == 0x0E;
	}

	// have_device_desc: the device descriptor was read (USB_GET_DEVICE_DESC or GET_DESCRIPTOR); system_or_portal: its IDs are one of
	// Sony's controllers or a toy portal; have_config: the configuration descriptor was read, `t` what find_target() made of it.
	inline probe_verdict decide_probe(bool have_device_desc, uint8_t device_class, bool system_or_portal, bool have_config, const target& t)
	{
		if (!have_device_desc)
			return probe_verdict::by_reports;
		if (never_a_gamepad_class(device_class) || system_or_portal)
			return probe_verdict::left_alone;
		if (!have_config)
			return probe_verdict::by_reports;
		if (!t.ok || (t.ep_in & 0x0F) == 0)
			return probe_verdict::no_gamepad;
		return probe_verdict::take_by_descriptors;
	}

	// How a ugen device's interrupt IN endpoint is read once it is taken: its own node when the title could open it for reading
	// (endpoint_open_errno 0), else the USB_FS ioctls on the control node (EACCES on the testers' consoles, ENOENT when there is no node).
	enum class ugen_read : uint8_t
	{
		endpoint_node,
		usb_fs,
	};

	inline ugen_read ugen_read_after_open(int endpoint_open_errno)
	{
		return endpoint_open_errno == 0 ? ugen_read::endpoint_node : ugen_read::usb_fs;
	}

	// libSceUsbd: TB16.x said "libSceUsbd: not loadable" on every console without one load line before it, so none of its three paths
	// was even visible to the title (PS5SX2 loads it by the same paths, after its jailbreak; this title's sandbox also refuses dlopen()
	// of libScePad.sprx by name: 150 of 150 TB16 reports). The ways it is loaded, in order: a libSceUsbd the process already has (the
	// module list), the system module loader (sceSysmoduleLoadModule with libSceUsbd's ID, itself found through the module list, so the
	// title imports nothing new), then the paths.
	enum class usbd_load_step : uint8_t
	{
		already_loaded,
		sysmodule,
		by_path,
	};
	inline constexpr usbd_load_step usbd_load_order[] = {usbd_load_step::already_loaded, usbd_load_step::sysmodule, usbd_load_step::by_path};

	// ORBIS_SYSMODULE_USBD (OpenOrbis' orbis/_types/sysmodule.h: "0x00B7, // libSceUsbd.sprx").
	constexpr uint16_t sysmodule_usbd = 0x00B7;

	// Whether a module list's name is the module `base` ("libSceUsbd"): "libSceUsbd.sprx", ".prx", no extension, or a path to one,
	// compared without letter case.
	inline bool module_name_is(std::string_view name, std::string_view base)
	{
		const size_t slash = name.find_last_of('/');
		if (slash != std::string_view::npos)
			name.remove_prefix(slash + 1);
		const auto same = [](std::string_view a, std::string_view b)
		{
			if (a.size() != b.size())
				return false;
			for (size_t i = 0; i < a.size(); i++)
				if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
					return false;
			return true;
		};
		const size_t dot = name.find('.');
		if (dot != std::string_view::npos)
		{
			const std::string_view ext = name.substr(dot);
			if (!same(ext, ".sprx") && !same(ext, ".prx"))
				return false;
			name = name.substr(0, dot);
		}
		return !name.empty() && same(name, base);
	}

	// PS5SX3 TB19: what a taken device's reader did, summed for the log. A tester's Rock Band 3 guitar (12ba:0200 dongle) stopped
	// working (a TB19.2 report; the same console's TB19 runs of 20:33 and 20:47 alike, its 06:21 run fine): the log showed
	// the device taken and its first four reports, and nothing after, which fits a dongle that sends its idle report without a guitar
	// paired, a reader whose transfers stopped, and a player who pressed nothing alike. The reader now says, every 10 s in the first
	// minute and every 60 s after, how many reports came, how many differed from the one before, how many waits brought nothing, and
	// how many times RPCS3's pad thread took the state.
	struct read_tally
	{
		unsigned reports = 0;    // reports read
		unsigned changed = 0;    // of them, different from the report before
		unsigned empty = 0;      // waits (250 ms) that brought no report
		unsigned undecoded = 0;  // reports the decoder refused
		unsigned game_reads = 0; // states RPCS3's pad thread took (read(), ps5_usb_pad_handler.cpp)
	};

	// Whether the tally is due: every 10 s until 60 s after the device was taken, then every 60 s.
	inline bool read_tally_due(double secs_since_taken, double secs_since_last)
	{
		return secs_since_last >= (secs_since_taken <= 60.0 ? 10.0 : 60.0);
	}

	// The log line's text after "slot N: ": the counts, then what they mean.
	inline std::string read_tally_text(double window_secs, const read_tally& t)
	{
		char head[200];
		std::snprintf(head, sizeof(head), "%.0f s: %u reports (%u changed, %u not decoded), %u waits with nothing, the pad thread took the state %u times: ",
			window_secs, t.reports, t.changed, t.undecoded, t.empty, t.game_reads);
		std::string s = head;
		if (t.reports == 0)
			s += "the device sent nothing (a Rock Band or Guitar Hero dongle sends all the time: unplugged, a hub, or the reads stopped)";
		else if (t.changed == 0)
			s += "the same report each time: nothing pressed or moved (a dongle without its guitar paired also sends only its idle report)";
		else if (t.undecoded == t.reports)
			s += "no report could be decoded";
		else if (t.game_reads == 0)
			s += "inputs moved, but the pad thread did not take them (no player has this pad)";
		else
			s += "inputs moved and the pad thread took them";
		return s;
	}
} // namespace ps5::input::usb
