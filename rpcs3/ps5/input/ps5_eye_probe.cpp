// PS5SX3 TB18.5 (AI-assisted): the PS3 Eye probe (see ps5_eye_probe.h): the console's side of it, FreeBSD's USB ioctls on the camera's
// ugen control node. What the camera's chips want and how its stream is put together are ps5_eye_ov534.h's.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/input/ps5_eye_probe.h"
#include "ps5/input/ps5_eye_ov534.h"
#include "ps5/input/ps5_usb_access.h"
#include "ps5/input/ps5_usb_pad.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include <sys/types.h>
#include <sys/ioctl.h>
#include <dev/usb/usb.h>
#include <dev/usb/usb_ioctl.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <poll.h>
#include <pthread.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace ps5::input::eye_probe
{
namespace
{
	namespace acc = ps5::input::usb::access;
	using clock = std::chrono::steady_clock;

	constexpr const char* area = "EYEPROBE";

	// The probe's times: it looks for the camera 5 times, 2 s apart; the set-up stops at 15 s, the stream is cut to end by then but lasts
	// 1.5 s at least, and the clean-up always runs; the stream lasts 3 s, or 1.5 s when the camera cannot be started and only USB_FS
	// itself is tried.
	constexpr int look_every_ms = 2000;
	constexpr int looks = 5;
	constexpr int give_up_ms = 15000;
	constexpr int stream_ms = 3000;
	constexpr int fs_only_ms = 1500;

	// The bulk transfers: 4 queued at once, of 64 KB each (16 KB when the kernel will not set up four of 64), each given up after 1 s
	// without its bytes. Each is a whole number of 2048-byte payloads.
	constexpr unsigned transfer_count = 4;
	constexpr uint32_t transfer_sizes[] = {64 * 1024, 16 * 1024};
	constexpr uint16_t transfer_timeout_ms = 1000;

	// The statuses of a USB_FS transfer the probe tells apart (FreeBSD's usb_error_t).
	constexpr int usb_err_cancelled = 5, usb_err_timeout = 20, usb_err_stalled = 22;

	// The caps of logs/eye-probe.txt and logs/eye-probe-stream.bin; each frame file is one frame (ps5_eye_ov534.h: frame_bytes).
	constexpr long text_cap = 256 * 1024;
	constexpr size_t record_cap = size_t{2} << 20;

	std::atomic<bool> s_started{false};
	clock::time_point s_t0;
	FILE* s_text = nullptr;
	long s_text_bytes = 0;

	double since(clock::time_point t)
	{
		return std::chrono::duration<double>(clock::now() - t).count();
	}

	unsigned long long ull(uint64_t v)
	{
		return v;
	}

	// A line to boot.log as [EYEPROBE] (the way the USB pad reader's [USBPAD] lines go there), and to logs/eye-probe.txt with the seconds
	// since the probe started. Only the probe's thread writes.
	[[gnu::format(printf, 1, 2)]] void say(const char* fmt, ...)
	{
		char line[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(line, sizeof(line), fmt, ap);
		va_end(ap);
		ps5::log::info(area, "%s", line);
		if (s_text && s_text_bytes < text_cap)
		{
			const int n = std::fprintf(s_text, "%6.2f %s\n", since(s_t0), line);
			s_text_bytes += n > 0 ? n : 0;
			std::fflush(s_text);
		}
	}

	std::string ok_or_errno(bool ok, int e)
	{
		return ok ? std::string("ok") : "errno " + std::to_string(e);
	}

	// ---- the camera's node and the requests sent to it ---------------------------------------------------------------------------

	struct probe
	{
		std::string node, path; // "ugen1.3", "/dev/ugen1.3"
		int fd = -1;
		uint8_t kernel_desc[18] = {};
		clock::time_point deadline;
		eye::probe_facts facts;
		uint8_t endpoint = eye::video_endpoint;
		bool dead = false; // the camera stopped answering: nothing more is sent to it
		double failed_secs = 0, request_secs = 0;
		unsigned requests = 0, failures = 0;
		int live_errno = 0, vendor_errno = 0, bulk_errno = 0;
		bool claimed = false;
		bool touched = false; // a vendor write went through: the clean-up stops the camera and turns its LED off
		bool set_up_ran = false;
		bool stopped = false;
		unsigned sccb_ops = 0, sccb_failed = 0, sccb_busy = 0;
		uint8_t sccb_odd_status = 0; // the last SCCB status that said neither done nor busy
		double stream_secs = 0;
	};

	bool out_of_time(const probe& p)
	{
		return clock::now() >= p.deadline;
	}

	// One control request to the camera (USB_DO_REQUEST; the kernel waits up to 5 s for an answer). After a failure that took a second or
	// more, failures that took 2 s in all, or one that says the device is gone, the camera is taken for gone and nothing more is sent: a
	// camera that stopped answering costs one wait, not one for each of the hundreds of requests of the set-up.
	bool request(probe& p, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len, uint16_t* actual)
	{
		if (p.dead)
		{
			errno = ENODEV;
			return false;
		}
		const clock::time_point t = clock::now();
		uint16_t got = 0;
		const bool ok = acc::ugen_request(p.fd, type, req, value, index, data, len, &got);
		const int e = ok ? 0 : errno;
		const double took = since(t);
		p.requests++;
		p.request_secs += took;
		if (ok)
		{
			if (actual)
				*actual = got;
			return true;
		}
		p.failures++;
		p.failed_secs += took;
		if (took >= 1.0 || p.failed_secs >= 2.0 || e == ENXIO || e == ENODEV)
		{
			p.dead = true;
			say("the camera stopped answering (errno %d after %.1f s; %.1f s in failed requests): nothing more is sent to it", e, took, p.failed_secs);
		}
		errno = e;
		return false;
	}

	// A bridge register (vendor request 0x01 IN, one byte; an answer without its byte counts as none).
	bool bridge_read(probe& p, uint8_t reg, uint8_t& value)
	{
		uint8_t b = 0;
		uint16_t got = 0;
		if (!request(p, eye::vendor_in, eye::vendor_request, 0, reg, &b, 1, &got))
			return false;
		if (got != 1)
		{
			errno = EIO;
			return false;
		}
		value = b;
		return true;
	}

	bool bridge_write(probe& p, uint8_t reg, uint8_t value)
	{
		uint8_t b = value;
		const bool ok = request(p, eye::vendor_out, eye::vendor_request, 0, reg, &b, 1, nullptr);
		p.touched = p.touched || ok;
		return ok;
	}

	// Waits for the bridge's SCCB operation: true when its status says done. While it says busy it is read again, at once the first time
	// and then 1 ms apart, 10 reads at most (PS3EYEDriver reads again at once; Linux sleeps 10-20 ms before each read).
	bool sccb_wait(probe& p)
	{
		for (int i = 0; i < 10; i++)
		{
			uint8_t s = 0;
			if (!bridge_read(p, eye::reg_sccb_status, s))
				return false;
			if (s == eye::sccb_done)
				return true;
			if (s != eye::sccb_busy)
			{
				p.sccb_odd_status = s;
				if (s == eye::sccb_failed)
					return false;
			}
			p.sccb_busy++;
			if (i)
				usleep(1000);
		}
		return false;
	}

	bool sccb_write(probe& p, uint8_t reg, uint8_t value)
	{
		p.sccb_ops++;
		const bool ok = bridge_write(p, eye::reg_sccb_register, reg) && bridge_write(p, eye::reg_sccb_out, value) &&
			bridge_write(p, eye::reg_sccb_operation, eye::sccb_write_3) && sccb_wait(p);
		p.sccb_failed += !ok;
		return ok;
	}

	// As Linux's sccb_reg_read: the register is named with a 2-phase write, then read; a wait that fails is counted and the read goes on.
	bool sccb_read(probe& p, uint8_t reg, uint8_t& value)
	{
		p.sccb_ops++;
		bool ok = bridge_write(p, eye::reg_sccb_register, reg) && bridge_write(p, eye::reg_sccb_operation, eye::sccb_write_2);
		ok = sccb_wait(p) && ok;
		ok = bridge_write(p, eye::reg_sccb_operation, eye::sccb_read_2) && ok;
		ok = sccb_wait(p) && ok;
		ok = bridge_read(p, eye::reg_sccb_in, value) && ok;
		p.sccb_failed += !ok;
		return ok;
	}

	// Linux's ov534_set_led: bit 7 of 0x21 makes the LED's line an output, bit 7 of 0x23 lights it; off clears both.
	bool set_led(probe& p, bool on)
	{
		uint8_t v = 0;
		bool ok = bridge_read(p, eye::reg_led_enable, v) && bridge_write(p, eye::reg_led_enable, static_cast<uint8_t>(v | eye::led_bit));
		ok = ok && bridge_read(p, eye::reg_led, v) &&
			bridge_write(p, eye::reg_led, static_cast<uint8_t>(on ? (v | eye::led_bit) : (v & ~eye::led_bit)));
		if (ok && !on)
			ok = bridge_read(p, eye::reg_led_enable, v) && bridge_write(p, eye::reg_led_enable, static_cast<uint8_t>(v & ~eye::led_bit));
		return ok;
	}

	// ---- 1. finding the camera ------------------------------------------------------------------------------------------------

	// One look at /dev/ugen*: each node is opened and asked for the kernel's copy of its device descriptor (USB_GET_DEVICE_DESC sends
	// nothing to the device; the USB pad scan does as much for every game). The first node with the Eye's IDs stays open in `p`; `seen`
	// gets each node's IDs, or why they could not be read.
	bool look(probe& p, std::string& seen)
	{
		std::vector<std::string> nodes;
		if (DIR* dir = opendir("/dev"))
		{
			while (dirent* e = readdir(dir))
			{
				if (std::strncmp(e->d_name, "ugen", 4) == 0)
					nodes.emplace_back(e->d_name);
			}
			closedir(dir);
		}
		std::sort(nodes.begin(), nodes.end());
		seen.clear();
		for (const std::string& n : nodes)
		{
			char b[96];
			const std::string path = "/dev/" + n;
			const int fd = ::open(path.c_str(), O_RDWR);
			if (fd < 0)
			{
				std::snprintf(b, sizeof(b), " %s (open: errno %d)", n.c_str(), errno);
				seen += b;
				continue;
			}
			usb_device_descriptor dd = {};
			if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) != 0)
			{
				std::snprintf(b, sizeof(b), " %s (USB_GET_DEVICE_DESC: errno %d)", n.c_str(), errno);
				seen += b;
				::close(fd);
				continue;
			}
			uint8_t raw[18] = {};
			std::memcpy(raw, &dd, std::min(sizeof(raw), sizeof(dd)));
			const eye::device_desc d = eye::parse_device(raw, sizeof(raw));
			std::snprintf(b, sizeof(b), " %s %04x:%04x", n.c_str(), d.vid, d.pid);
			seen += b;
			if (p.fd < 0 && eye::is_eye(d))
			{
				p.fd = fd;
				p.node = n;
				p.path = path;
				std::memcpy(p.kernel_desc, raw, sizeof(raw));
				continue;
			}
			::close(fd);
		}
		return p.fd >= 0;
	}

	// ---- 2. what the camera says about itself ------------------------------------------------------------------------------------

	// The configuration descriptor: asked of the camera (9 bytes for its length, then all of it), else the kernel's copy of it.
	eye::config_desc read_config(probe& p)
	{
		std::vector<uint8_t> raw(1024);
		uint16_t len = 0;
		bool have = false;
		std::string from = "sent to the camera";
		if (request(p, 0x80, 0x06, 0x0200, 0, raw.data(), 9, &len) && len >= 9)
		{
			const uint16_t total = static_cast<uint16_t>(std::clamp<unsigned>(raw[2] | raw[3] << 8, 9, static_cast<unsigned>(raw.size())));
			have = request(p, 0x80, 0x06, 0x0200, 0, raw.data(), total, &len) && len >= 9;
		}
		if (!have)
		{
			const int e = errno;
			usb_gen_descriptor gd = {};
			gd.ugd_data = raw.data();
			gd.ugd_maxlen = static_cast<uint16_t>(raw.size());
			gd.ugd_config_index = 0xFF; // the configuration in use
			if (ioctl(p.fd, USB_GET_FULL_DESC, &gd) == 0 && gd.ugd_actlen >= 9)
			{
				len = std::min<uint16_t>(gd.ugd_actlen, static_cast<uint16_t>(raw.size()));
				have = true;
				from = "the kernel's copy (the camera did not answer: errno " + std::to_string(e) + ")";
			}
			else
			{
				say("configuration descriptor: errno %d from the camera, USB_GET_FULL_DESC errno %d: not read", e, errno);
				return {};
			}
		}
		say("configuration descriptor, %s: %u bytes", from.c_str(), len);
		for (size_t off = 0; off < len; off += 32)
			say("  %s", acc::hex(raw.data() + off, std::min<size_t>(32, len - off), 32).c_str());
		eye::config_desc c = eye::parse_config(raw.data(), len);
		for (const std::string& l : c.lines)
			say("  %s", l.c_str());
		return c;
	}

	// Step 2: what the camera says about itself, asked live (the kernel's copy dates from when the camera was set up: an answer now says it
	// is still there), which of its interfaces a kernel driver holds, and the video interface claimed.
	void describe(probe& p)
	{
		const eye::device_desc k = eye::parse_device(p.kernel_desc, sizeof(p.kernel_desc));
		int cfg_index = -1;
		const int rc_cfg = ioctl(p.fd, USB_GET_CONFIG, &cfg_index);
		const int e_cfg = errno;
		say("%s: %04x:%04x, a PS3 Eye; the kernel's copy of its device descriptor: %s (USB %x.%02x, control endpoint %u bytes, %u "
			"configuration(s)); USB_GET_CONFIG %s (%d)", p.path.c_str(), k.vid, k.pid, acc::hex(p.kernel_desc, sizeof(p.kernel_desc)).c_str(),
			k.usb >> 8, k.usb & 0xFFu, k.max_packet0, k.configs, ok_or_errno(rc_cfg == 0, e_cfg).c_str(), cfg_index);

		uint8_t live[18] = {};
		uint16_t got = 0;
		if (request(p, 0x80, 0x06, 0x0100, 0, live, sizeof(live), &got) && got > 0)
		{
			p.facts.live_answer = true;
			const bool same = size_t{got} == sizeof(live) && std::memcmp(live, p.kernel_desc, sizeof(live)) == 0;
			say("GET_DESCRIPTOR(device), sent to the camera: %u bytes, %s (%s the kernel's copy): the camera answers", got, acc::hex(live, got).c_str(),
				same ? "the same as" : "not the same as");
		}
		else
		{
			p.live_errno = got ? 0 : errno;
			say("GET_DESCRIPTOR(device), sent to the camera: %s: no answer", ok_or_errno(false, p.live_errno).c_str());
		}

		if (p.facts.live_answer)
		{
			uint8_t buf[255] = {};
			uint16_t n = 0;
			uint16_t lang = 0x0409;
			if (request(p, 0x80, 0x06, 0x0300, 0, buf, sizeof(buf), &n) && n >= 4)
				lang = static_cast<uint16_t>(buf[2] | buf[3] << 8);
			std::string names[2];
			const uint8_t index[2] = {k.manufacturer, k.product};
			for (int i = 0; i < 2; i++)
			{
				if (!index[i])
					continue;
				std::memset(buf, 0, sizeof(buf));
				n = 0;
				if (request(p, 0x80, 0x06, static_cast<uint16_t>(0x0300 | index[i]), lang, buf, sizeof(buf), &n))
					names[i] = eye::parse_string(buf, n);
				else
					names[i] = "(errno " + std::to_string(errno) + ")";
			}
			say("its strings (language %#06x): manufacturer \"%s\", product \"%s\"", lang, names[0].c_str(), names[1].c_str());
		}

		const eye::config_desc c = read_config(p);
		uint8_t ep = 0;
		uint16_t max_packet = 0;
		if (c.ok && eye::find_bulk_in(c, eye::video_interface, ep, max_packet))
		{
			p.endpoint = ep;
			say("the picture: interface %u, bulk IN endpoint %#04x of %u bytes%s", eye::video_interface, ep, max_packet,
				max_packet == 512 ? " (high speed)" : max_packet == 64 ? " (full speed: about 1 MB/s at most, too slow for 640x480)" : "");
		}
		else
		{
			say("no bulk IN endpoint on interface %u in the configuration: %#04x is tried", eye::video_interface, p.endpoint);
		}

		// The audio interfaces are asked too (is the PS5 using the Eye's microphones?), but only the video interface is touched.
		const unsigned count = c.ok ? std::min<unsigned>(c.interfaces, 8) : 3;
		std::string drivers;
		bool video_driver = false;
		for (unsigned i = 0; i < count; i++)
		{
			int n = static_cast<int>(i);
			const int rc = ioctl(p.fd, USB_IFACE_DRIVER_ACTIVE, &n);
			const int e = errno;
			drivers += (i ? ", " : "") + std::to_string(i) + ": ";
			if (rc == 0)
				drivers += "a kernel driver";
			else if (e == ENXIO)
				drivers += "none";
			else
				drivers += "errno " + std::to_string(e);
			if (i == eye::video_interface)
				video_driver = rc == 0;
		}
		say("USB_IFACE_DRIVER_ACTIVE, interface %s", drivers.c_str());
		if (video_driver)
		{
			int n = eye::video_interface;
			const int rc = ioctl(p.fd, USB_IFACE_DRIVER_DETACH, &n);
			const int e = errno;
			say("interface %u: USB_IFACE_DRIVER_DETACH %s%s", eye::video_interface, ok_or_errno(rc == 0, e).c_str(),
				rc != 0 && e == EPERM ? " (it needs root)" : "");
		}
		int n = eye::video_interface;
		const int rc_claim = ioctl(p.fd, USB_CLAIM_INTERFACE, &n);
		const int e_claim = errno;
		p.claimed = rc_claim == 0;
		say("interface %u: USB_CLAIM_INTERFACE %s", eye::video_interface, ok_or_errno(p.claimed, e_claim).c_str());
	}

	// ---- 3. vendor requests ------------------------------------------------------------------------------------------------------

	// Step 3: the reads first (they change nothing), then the bridge's reset and the sensor's address on its bus, the sensor's reset and
	// its ID, as Linux's ov534 begins (sd_init).
	void vendor(probe& p)
	{
		std::string regs;
		unsigned read_ok = 0;
		for (const uint8_t reg : eye::probe_registers)
		{
			uint8_t v = 0;
			char b[32];
			if (bridge_read(p, reg, v))
			{
				read_ok++;
				std::snprintf(b, sizeof(b), " %02x=%02x", reg, v);
			}
			else
			{
				const int e = errno;
				if (!p.vendor_errno)
					p.vendor_errno = e;
				std::snprintf(b, sizeof(b), " %02x:errno %d", reg, e);
			}
			regs += b;
		}
		p.facts.vendor_in = read_ok > 0;
		say("bridge registers read with vendor IN requests (0xc0, request 0x01):%s: %s", regs.c_str(), read_ok ? "vendor IN works" : "none came back");
		if (p.dead)
			return;

		const bool w1 = bridge_write(p, eye::reg_reset, eye::reset_value);
		const int e1 = w1 ? 0 : errno;
		const bool w2 = bridge_write(p, eye::reg_stream, eye::stream_reset);
		const int e2 = w2 ? 0 : errno;
		usleep(100 * 1000);
		const bool w3 = bridge_write(p, eye::reg_sccb_address, eye::ov772x_address);
		const int e3 = w3 ? 0 : errno;
		p.facts.vendor_out = w1 || w2 || w3;
		if (!p.facts.vendor_out && !p.vendor_errno)
			p.vendor_errno = e1;
		say("bridge reset (0xe7 = 0x3a, 0xe0 = 0x08) and the sensor's bus address (0xf1 = 0x42) with vendor OUT requests (0x40, request "
			"0x01): %s, %s, %s: %s", ok_or_errno(w1, e1).c_str(), ok_or_errno(w2, e2).c_str(), ok_or_errno(w3, e3).c_str(),
			p.facts.vendor_out ? "vendor OUT works" : "none went through");
		if (!p.facts.vendor_out || p.dead)
			return;

		const bool reset = sccb_write(p, eye::sensor_reg_com7, eye::sensor_reset);
		usleep(20 * 1000);
		uint8_t pid[2] = {}, ver[2] = {};
		bool reads_ok = true;
		for (uint8_t& v : pid)
			reads_ok = sccb_read(p, eye::sensor_reg_pid, v) && reads_ok;
		for (uint8_t& v : ver)
			reads_ok = sccb_read(p, eye::sensor_reg_ver, v) && reads_ok;
		const bool match = pid[1] == eye::sensor_pid && ver[1] == eye::sensor_ver;
		say("sensor through the bridge's SCCB registers: reset (0x12 = 0x80) %s; its ID (0x0a, 0x0b, each read twice as Linux does) %02x %02x "
			"(the first reads %02x %02x), %s: %s", reset ? "ok" : "failed", pid[1], ver[1], pid[0], ver[0],
			reads_ok ? "every read went through" : "a read failed", match ? "an OV772x, as in a PS3 Eye" : "NOT the 77 21 of an OV772x");
		if (p.sccb_odd_status)
			say("SCCB status %#04x seen (0x00 done, 0x03 busy, 0x04 failed)", p.sccb_odd_status);
	}

	// ---- 4. the set-up ---------------------------------------------------------------------------------------------------------

	// Step 4: 640x480 YUYV at 30 frames a second, in Linux's order: the bridge's table, the LED on, the sensor's table and a stop (its
	// sd_init), then the start tables and the frame rate (its sd_start; the picture's controls stay as the tables set them: automatic gain,
	// exposure and white balance on). stream_step() starts the picture once USB_FS is ready to read it.
	void set_up(probe& p)
	{
		p.set_up_ran = true;
		const clock::time_point t = clock::now();
		const unsigned busy_before = p.sccb_busy;
		unsigned bridge_sent = 0, bridge_ok = 0, sensor_sent = 0, sensor_ok = 0;
		const auto bridge = [&](const eye::reg_value* table, size_t n) {
			for (size_t i = 0; i < n && !p.dead && !out_of_time(p); i++)
			{
				bridge_sent++;
				bridge_ok += bridge_write(p, table[i].reg, table[i].value);
			}
		};
		const auto sensor = [&](const eye::reg_value* table, size_t n) {
			for (size_t i = 0; i < n && !p.dead && !out_of_time(p); i++)
			{
				sensor_sent++;
				sensor_ok += sccb_write(p, table[i].reg, table[i].value);
			}
		};
		const eye::frame_rate r = eye::vga_rate(30);
		const eye::reg_value rate_sensor[] = {{eye::sensor_reg_clock, r.sensor_11}, {eye::sensor_reg_pll, r.sensor_0d}};
		const eye::reg_value rate_bridge[] = {{eye::reg_rate, r.bridge_e5}};

		bridge(eye::bridge_init, std::size(eye::bridge_init));
		set_led(p, true);
		sensor(eye::sensor_init, std::size(eye::sensor_init));
		bridge_write(p, eye::reg_stream, eye::stream_off);
		set_led(p, false);
		bridge(eye::bridge_start_vga_yuyv, std::size(eye::bridge_start_vga_yuyv));
		sensor(eye::sensor_start_vga_yuyv, std::size(eye::sensor_start_vga_yuyv));
		sensor(rate_sensor, std::size(rate_sensor));
		bridge(rate_bridge, std::size(rate_bridge));

		const size_t bridge_all = std::size(eye::bridge_init) + std::size(eye::bridge_start_vga_yuyv) + std::size(rate_bridge);
		const size_t sensor_all = std::size(eye::sensor_init) + std::size(eye::sensor_start_vga_yuyv) + std::size(rate_sensor);
		say("set-up for 640x480 YUYV at %u frames a second: bridge writes %u of %zu went through (%u sent), sensor writes %u of %zu (%u sent; "
			"%u busy SCCB status reads), %.2f s%s", r.fps, bridge_ok, bridge_all, bridge_sent, sensor_ok, sensor_all, sensor_sent,
			p.sccb_busy - busy_before, since(t), p.dead ? "; stopped: the camera no longer answers" : out_of_time(p) ? "; stopped: out of time" : "");
		if (p.sccb_odd_status)
			say("SCCB status %#04x seen (0x00 done, 0x03 busy, 0x04 failed)", p.sccb_odd_status);
	}

	// ---- 5. the stream ---------------------------------------------------------------------------------------------------------

	// USB_FS on the control node for the bulk endpoint: each queued transfer has an endpoint index of its own on the same endpoint, so the
	// next one is already queued when one finishes (FreeBSD's libusb queues two that way). The kernel keeps the address of `eps` from
	// USB_FS_INIT to USB_FS_UNINIT and reads `ptrs` and `lens` through it at each start and completion: none of them is resized meanwhile.
	struct bulk_stream
	{
		int fd = -1;
		unsigned count = 0;     // transfers set up (indexes 0 .. count - 1)
		uint32_t size = 0;      // each transfer's length
		uint16_t max_packet = 0;
		bool inited = false;
		std::vector<usb_fs_endpoint> eps;
		std::vector<void*> ptrs;     // one buffer pointer per transfer (ppBuffer)
		std::vector<uint32_t> lens;  // one length per transfer (pLength): asked, then what came
		std::vector<std::vector<uint8_t>> bufs;
		std::vector<uint8_t> open, busy;
	};

	bool any_busy(const bulk_stream& s)
	{
		return std::any_of(s.busy.begin(), s.busy.end(), [](uint8_t b) { return b != 0; });
	}

	// The stream set up for transfers of `size` bytes; false (errno in p.bulk_errno) when the kernel will not take the endpoint.
	bool fs_open(bulk_stream& s, probe& p, uint32_t size)
	{
		s = bulk_stream();
		s.fd = p.fd;
		s.eps.assign(transfer_count, usb_fs_endpoint{});
		s.ptrs.assign(transfer_count, nullptr);
		s.lens.assign(transfer_count, 0);
		s.bufs.assign(transfer_count, {});
		s.open.assign(transfer_count, 0);
		s.busy.assign(transfer_count, 0);
		usb_fs_init in = {};
		in.pEndpoints = s.eps.data();
		in.ep_index_max = static_cast<uint8_t>(transfer_count);
		if (ioctl(s.fd, USB_FS_INIT, &in) != 0)
		{
			p.bulk_errno = errno;
			say("USB_FS_INIT (%u transfers): errno %d", transfer_count, p.bulk_errno);
			return false;
		}
		s.inited = true;
		for (unsigned i = 0; i < transfer_count; i++)
		{
			usb_fs_open op = {};
			op.max_bufsize = size;
			op.max_frames = 1;
			op.ep_index = static_cast<uint8_t>(i);
			op.ep_no = p.endpoint;
			if (ioctl(s.fd, USB_FS_OPEN, &op) != 0)
			{
				p.bulk_errno = errno;
				say("USB_FS_OPEN of endpoint %#04x as transfer %u (%u bytes): errno %d", p.endpoint, i, size, p.bulk_errno);
				break;
			}
			s.open[i] = 1;
			// A whole number of payloads (the kernel may answer with a size of its own).
			const uint32_t usable = op.max_bufsize - op.max_bufsize % eye::payload_bytes;
			if (i == 0)
			{
				say("USB_FS_OPEN of endpoint %#04x: the kernel gives transfers of %u bytes (%u asked, %u used), %u frame(s), %u-byte packets",
					p.endpoint, op.max_bufsize, size, usable, op.max_frames, op.max_packet_length);
			}
			if (!usable)
				break;
			s.bufs[i].assign(usable, 0);
			s.size = i == 0 ? usable : std::min(s.size, usable);
			s.max_packet = op.max_packet_length;
			s.count = i + 1;
		}
		return s.count > 0;
	}

	bool fs_start(bulk_stream& s, unsigned i, bool clear_stall)
	{
		s.ptrs[i] = s.bufs[i].data();
		s.lens[i] = s.size;
		usb_fs_endpoint& e = s.eps[i];
		e = usb_fs_endpoint{};
		e.ppBuffer = &s.ptrs[i];
		e.pLength = &s.lens[i];
		e.nFrames = 1;
		e.flags = USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK | (clear_stall ? USB_FS_FLAG_CLEAR_STALL : 0);
		e.timeout = transfer_timeout_ms;
		usb_fs_start st = {};
		st.ep_index = static_cast<uint8_t>(i);
		if (ioctl(s.fd, USB_FS_START, &st) != 0)
			return false;
		s.busy[i] = 1;
		return true;
	}

	// A finished transfer's index; -1 when none has finished, -2 when the call failed otherwise (errno).
	int fs_complete(bulk_stream& s)
	{
		usb_fs_complete c = {};
		if (ioctl(s.fd, USB_FS_COMPLETE, &c) != 0)
			return errno == EBUSY ? -1 : -2;
		if (c.ep_index < s.busy.size())
			s.busy[c.ep_index] = 0;
		return c.ep_index;
	}

	// The queued transfers stopped (the kernel hands each back, cancelled; up to 500 ms are waited for that) and USB_FS closed. Closing the
	// node would do the same; the kernel keeps no address of `s` after this.
	void fs_close(bulk_stream& s)
	{
		if (s.fd < 0)
			return;
		for (unsigned i = 0; i < s.busy.size(); i++)
		{
			if (!s.busy[i])
				continue;
			usb_fs_stop sp = {};
			sp.ep_index = static_cast<uint8_t>(i);
			ioctl(s.fd, USB_FS_STOP, &sp);
		}
		const clock::time_point until = clock::now() + std::chrono::milliseconds(500);
		while (any_busy(s) && clock::now() < until)
		{
			pollfd pf = {s.fd, POLLIN | POLLOUT, 0};
			::poll(&pf, 1, 50);
			while (fs_complete(s) >= 0)
			{
			}
		}
		for (unsigned i = 0; i < s.open.size(); i++)
		{
			if (!s.open[i])
				continue;
			usb_fs_close c = {};
			c.ep_index = static_cast<uint8_t>(i);
			ioctl(s.fd, USB_FS_CLOSE, &c);
		}
		if (s.inited)
		{
			usb_fs_uninit u = {};
			ioctl(s.fd, USB_FS_UNINIT, &u);
		}
		s = bulk_stream();
	}

	struct stream_result
	{
		double secs = 0, first_data_ms = -1;
		uint64_t back = 0, with_data = 0, short_transfers = 0, timeouts = 0, stalls = 0, cancelled = 0, errors = 0, restarts_refused = 0;
		uint64_t woken = 0, not_woken = 0; // rounds with a finished transfer that poll() woke for, and that it did not (it timed out)
		int first_error = 0;
		bool gone = false;
	};

	// The transfers queued and read back for `ms`: each one back is counted by its status, its bytes go to the frames and to the record,
	// and it is queued again. A stall is cleared with the next start. poll() waits 5 ms at most: whether it wakes up for a finished
	// transfer on the console is one of the things to find out, and 4 transfers of 64 KB last 14 ms at 18 MB/s, so a poll that never
	// wakes still keeps them queued (the counts say which it was).
	void read_stream(probe& p, bulk_stream& s, eye::frame_assembler& frames, eye::stream_record& record, unsigned ms, stream_result& r)
	{
		const clock::time_point t0 = clock::now();
		const clock::time_point end = t0 + std::chrono::milliseconds(ms);
		unsigned queued = 0;
		for (unsigned i = 0; i < s.count; i++)
		{
			if (fs_start(s, i, false))
			{
				queued++;
				continue;
			}
			const int e = errno;
			if (!p.bulk_errno)
				p.bulk_errno = e;
			say("USB_FS_START of transfer %u: errno %d", i, e);
		}
		p.facts.bulk_open = queued > 0;
		if (!queued)
			return;
		bool first = true;
		while (clock::now() < end && !r.gone)
		{
			pollfd pf = {s.fd, POLLIN | POLLOUT, 0};
			const int pr = ::poll(&pf, 1, 5);
			if (pr > 0 && (pf.revents & (POLLERR | POLLHUP | POLLNVAL)))
			{
				say("poll on the node: revents %#x: the stream stops", static_cast<unsigned>(pf.revents));
				r.gone = true;
				break;
			}
			bool any = false;
			for (;;)
			{
				const int i = fs_complete(s);
				if (i == -1)
					break;
				if (i < 0 || static_cast<unsigned>(i) >= s.count)
				{
					say("USB_FS_COMPLETE: %s: the stream stops", i < 0 ? ("errno " + std::to_string(errno)).c_str() : "an index that was never queued");
					r.gone = true;
					break;
				}
				any = true;
				r.back++;
				const int status = s.eps[i].status;
				const uint32_t n = std::min(s.lens[i], s.size);
				const uint8_t* data = s.bufs[i].data();
				if (first)
				{
					first = false;
					say("the first transfer back after %.0f ms: status %d, %u bytes%s%s", since(t0) * 1000, status, n, n ? ": " : "",
						n ? acc::hex(data, std::min<uint32_t>(n, 16), 16).c_str() : "");
				}
				record.add(data, status == 0 ? n : 0, status);
				bool clear_stall = false;
				if (status == 0)
				{
					r.with_data += n > 0;
					r.short_transfers += n < s.size;
					if (n && r.first_data_ms < 0)
						r.first_data_ms = since(t0) * 1000;
					frames.feed(data, n);
				}
				else if (status == usb_err_timeout)
					r.timeouts++;
				else if (status == usb_err_stalled)
				{
					r.stalls++;
					clear_stall = true;
				}
				else if (status == usb_err_cancelled)
					r.cancelled++;
				else
				{
					r.errors++;
					if (!r.first_error)
						r.first_error = status;
				}
				if (r.errors + r.stalls > 64)
				{
					say("%llu errors and stalls: the stream stops", ull(r.errors + r.stalls));
					r.gone = true;
					break;
				}
				if (clock::now() < end && !fs_start(s, static_cast<unsigned>(i), clear_stall))
				{
					if (r.restarts_refused++ == 0)
						say("USB_FS_START of transfer %d again: errno %d", i, errno);
				}
			}
			if (any)
				(pr > 0 ? r.woken : r.not_woken)++;
			else if (pr > 0)
				usleep(1000); // woken with nothing finished: no busy loop
			if (!any_busy(s))
			{
				say("no transfer is queued any more: the stream stops");
				break;
			}
		}
		r.secs = since(t0);
	}

	// Step 5: USB_FS is set up on the bulk endpoint first, then the camera is started (LED on) and the transfers are read for 3 s (less
	// when the 15 s run out), and the camera stopped (LED off). A camera that cannot be started (no vendor writes, or no time was left
	// for its set-up) gets USB_FS tried all the same for 1.5 s: would the title read a picture that something else (the helper) starts?
	void stream_step(probe& p, eye::frame_assembler& frames, eye::stream_record& record)
	{
		// The stream is what the probe is for: once the camera is set up it gets 1.5 s at least, even past the 15 s (a camera plugged in
		// late, with slow requests); 1 s is kept for the clean-up.
		const bool drive = p.facts.vendor_out && p.set_up_ran;
		const double left_ms = std::chrono::duration<double, std::milli>(p.deadline - clock::now()).count() - 1000;
		const unsigned ms = drive ? static_cast<unsigned>(std::clamp<double>(left_ms, fs_only_ms, stream_ms)) : fs_only_ms;
		p.facts.bulk_tried = true;
		bulk_stream s;
		bool ready = false;
		for (size_t k = 0; k < std::size(transfer_sizes) && !ready; k++)
		{
			// 64 KB only with all 4 transfers set up; the last size with as many as the kernel gives.
			const bool last = k + 1 == std::size(transfer_sizes);
			ready = fs_open(s, p, transfer_sizes[k]) && (last || s.count == transfer_count);
			if (!ready)
				fs_close(s);
		}
		if (!ready)
		{
			say("USB_FS: bulk endpoint %#04x could not be set up for reading (errno %d)%s", p.endpoint, p.bulk_errno, drive ? ": the camera is not started" : "");
			return;
		}
		if (drive)
		{
			const bool led = set_led(p, true);
			const bool on = bridge_write(p, eye::reg_stream, eye::stream_on);
			say("camera started (bridge 0xe0 = 0x00): %s, LED on: %s; reading endpoint %#04x for %.1f s, %u transfers of %u bytes queued at once",
				on ? "ok" : "failed", led ? "ok" : "failed", p.endpoint, ms / 1000.0, s.count, s.size);
		}
		else
		{
			say("the camera cannot be started (%s); USB_FS is tried on endpoint %#04x all the same for %.1f s (%u transfers of %u bytes): "
				"timeouts are expected, a refusal is the answer", p.facts.vendor_out ? "no time was left for its set-up" : "no vendor writes",
				p.endpoint, ms / 1000.0, s.count, s.size);
		}
		const uint32_t size = s.size;
		stream_result r;
		read_stream(p, s, frames, record, ms, r);
		fs_close(s);
		if (drive)
		{
			const bool off = bridge_write(p, eye::reg_stream, eye::stream_off);
			const bool led = set_led(p, false);
			p.stopped = off;
			say("camera stopped (bridge 0xe0 = 0x09): %s, LED off: %s", off ? "ok" : "failed", led ? "ok" : "failed");
		}
		p.stream_secs = r.secs;

		const eye::stream_counts& c = frames.counts();
		const double secs = r.secs > 0 ? r.secs : 1;
		char first_data[48] = "";
		if (r.first_data_ms >= 0)
			std::snprintf(first_data, sizeof(first_data), "; the first bytes after %.0f ms", r.first_data_ms);
		char first_error[48] = "";
		if (r.first_error)
			std::snprintf(first_error, sizeof(first_error), " (the first: USB error %d)", r.first_error);
		say("stream: %.2f s; %llu transfers back: %llu with data (%llu shorter than %u bytes: a frame's end, or less came), %llu timeouts, %llu "
			"stalls, %llu cancelled, %llu other errors%s, %llu restarts refused; %.2f MB, %.2f MB/s%s; of the rounds that found a finished "
			"transfer, poll() had woken up for %llu and timed out for %llu", r.secs, ull(r.back), ull(r.with_data), ull(r.short_transfers), size, ull(r.timeouts),
			ull(r.stalls), ull(r.cancelled), ull(r.errors), first_error, ull(r.restarts_refused), c.bytes / 1e6, c.bytes / 1e6 / secs, first_data,
			ull(r.woken), ull(r.not_woken));
		if (!c.bytes)
			return;
		say("payloads: %llu (2048 bytes, a 12-byte header each), %llu with a bad header, %llu with the error bit, %llu without a time stamp, "
			"%llu short without an end bit", ull(c.payloads), ull(c.bad_headers), ull(c.error_payloads), ull(c.no_pts), ull(c.short_payloads));
		std::string sizes;
		for (const eye::size_count& sc : c.sizes_at_eof)
			sizes += " " + std::to_string(sc.size) + " x" + std::to_string(sc.count);
		say("frames: %llu frame-bit toggles, %llu end bits, %llu started, %llu whole of %zu bytes (%.1f a second), %llu of another size, %llu "
			"cut short; sizes at the end bit:%s", ull(c.fid_toggles), ull(c.eofs), ull(c.frames_started), ull(c.frames_complete), eye::frame_bytes,
			c.frames_complete / secs, ull(c.frames_wrong_size), ull(c.frames_cut), sizes.empty() ? " none" : sizes.c_str());
		for (const std::string& n : frames.notes())
			say("  %s", n.c_str());
	}

	// ---- 6. the clean-up, 7. the files ---------------------------------------------------------------------------------------------

	// Step 6: the camera stopped with its LED off (when the stream did not do it), the interface released, the node closed.
	void clean_up(probe& p)
	{
		if (p.touched && !p.stopped && !p.dead)
		{
			const bool off = bridge_write(p, eye::reg_stream, eye::stream_off);
			const bool led = set_led(p, false);
			say("camera stopped (bridge 0xe0 = 0x09): %s, LED off: %s", off ? "ok" : "failed", led ? "ok" : "failed");
		}
		if (p.claimed)
		{
			int n = eye::video_interface;
			const int rc = ioctl(p.fd, USB_RELEASE_INTERFACE, &n);
			const int e = errno;
			say("interface %u: USB_RELEASE_INTERFACE %s", eye::video_interface, ok_or_errno(rc == 0, e).c_str());
		}
		::close(p.fd);
		p.fd = -1;
		say("%s closed; %u control requests were sent to the camera (%.2f ms each on average), %u failed; SCCB: %u operations, %u failed",
			p.path.c_str(), p.requests, p.requests ? p.request_secs * 1000 / p.requests : 0.0, p.failures, p.sccb_ops, p.sccb_failed);
	}

	bool write_file(const std::string& path, const uint8_t* data, size_t len)
	{
		FILE* f = std::fopen(path.c_str(), "wb");
		if (!f)
			return false;
		const bool ok = std::fwrite(data, 1, len, f) == len;
		return std::fclose(f) == 0 && ok;
	}

	// Step 7, after the camera is let go: the first whole frame as a picture and as it came, and the record of the stream.
	void save(const eye::frame_assembler& frames, const eye::stream_record& record)
	{
		const std::string& dir = ps5::paths::logs_dir();
		if (frames.have_first())
		{
			const std::vector<uint8_t>& f = frames.first();
			const std::vector<uint8_t> ppm = eye::yuyv_to_ppm(f.data(), f.size(), eye::width, eye::height);
			const bool ppm_ok = !ppm.empty() && write_file(dir + "eye-probe-frame.ppm", ppm.data(), ppm.size());
			const bool raw_ok = write_file(dir + "eye-probe-frame.yuyv", f.data(), f.size());
			say("the first whole frame: logs/eye-probe-frame.ppm (640x480 RGB, %zu bytes) %s, logs/eye-probe-frame.yuyv (%zu bytes) %s", ppm.size(),
				ppm_ok ? "written" : "NOT written", f.size(), raw_ok ? "written" : "NOT written");
		}
		if (frames.counts().bytes)
		{
			const bool ok = write_file(dir + "eye-probe-stream.bin", record.bytes.data(), record.bytes.size());
			say("logs/eye-probe-stream.bin: the stream's first %llu transfers, %zu bytes%s: %s", ull(record.transfers), record.bytes.size(),
				record.full ? " (the 2 MiB cap)" : "", ok ? "written" : "NOT written");
		}
	}

	// ---- the run ---------------------------------------------------------------------------------------------------------------

	void run(const std::string& game)
	{
		s_t0 = clock::now();
		const std::string& dir = ps5::paths::logs_dir();
		// The last run's files go first: a picture left from it would pass for this run's.
		for (const char* name : {"eye-probe-frame.ppm", "eye-probe-frame.yuyv", "eye-probe-stream.bin"})
			::unlink((dir + name).c_str());
		s_text = std::fopen((dir + "eye-probe.txt").c_str(), "wb");
		say("PS3 Eye probe (flag eyeprobe), game %s: looking for USB %04x:%04x among /dev/ugen*", game.c_str(), eye::vid, eye::pid);

		probe p;
		p.deadline = s_t0 + std::chrono::milliseconds(give_up_ms);
		std::string seen;
		for (int i = 1; !look(p, seen) && i < looks; i++)
		{
			if (i == 1)
			{
				say("no PS3 Eye yet (USB nodes:%s); looking again every %d s, %d more times", seen.empty() ? " none" : seen.c_str(),
					look_every_ms / 1000, looks - 1);
			}
			usleep(look_every_ms * 1000);
		}

		eye::frame_assembler frames;
		eye::stream_record record;
		record.cap = record_cap;
		if (p.fd < 0)
		{
			say("no PS3 Eye after %d looks over %d s; USB nodes at the last look:%s", looks, (looks - 1) * look_every_ms / 1000,
				seen.empty() ? " none" : seen.c_str());
		}
		else
		{
			p.facts.found = true;
			say("USB nodes:%s", seen.c_str());
			describe(p);
			if (!p.dead)
				vendor(p);
			if (p.facts.vendor_out && !p.dead && !out_of_time(p))
				set_up(p);
			if (!p.dead)
				stream_step(p, frames, record);
			clean_up(p);
			save(frames, record);
			p.facts.bulk_bytes = frames.counts().bytes;
			p.facts.frames = frames.counts().frames_complete;
		}

		const eye::outcome o = eye::decide(p.facts);
		char details[160] = "";
		const double secs = p.stream_secs > 0 ? p.stream_secs : 1;
		switch (o)
		{
			case eye::outcome::bulk_works:
			case eye::outcome::bulk_no_frames:
				std::snprintf(details, sizeof(details), " (%.2f MB/s, %.1f whole frames a second of 640x480 YUYV, over %.1f s)",
					p.facts.bulk_bytes / 1e6 / secs, p.facts.frames / secs, p.stream_secs);
				break;
			case eye::outcome::bulk_refused:
				std::snprintf(details, sizeof(details), " (errno %d)", p.bulk_errno);
				break;
			case eye::outcome::standard_only:
				std::snprintf(details, sizeof(details), " (vendor requests: errno %d; USB_FS on the bulk endpoint: %s)", p.vendor_errno,
					p.facts.bulk_open ? "taken" : p.facts.bulk_tried ? "refused" : "not tried");
				break;
			case eye::outcome::nothing_answers:
				std::snprintf(details, sizeof(details), " (errno %d)", p.live_errno ? p.live_errno : p.vendor_errno);
				break;
			default:
				break;
		}
		say("RESULT %s: %s%s", eye::outcome_tag(o), eye::outcome_text(o), details);
		say("the probe took %.1f s", since(s_t0));
		if (s_text)
		{
			std::fclose(s_text);
			s_text = nullptr;
		}
	}

	void* thread_main(void* arg)
	{
		std::string* game = static_cast<std::string*>(arg);
		run(*game);
		delete game;
		return nullptr;
	}
} // namespace

void start(std::string_view serial, std::string_view title)
{
	if (s_started.exchange(true))
		return;
	if (!ps5::input::usb::flag("eyeprobe"))
		return;
	std::string* game = new std::string(std::string(serial) + " \"" + std::string(title) + "\"");
	pthread_t t;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 256 * 1024);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	const int rc = pthread_create(&t, &attr, thread_main, game);
	pthread_attr_destroy(&attr);
	if (rc != 0)
	{
		ps5::log::info(area, "pthread_create: %d: the PS3 Eye probe does not run", rc);
		delete game;
	}
}
} // namespace ps5::input::eye_probe
