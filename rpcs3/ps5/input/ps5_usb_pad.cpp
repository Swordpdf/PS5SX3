// PS5SX3 TB15.3 (AI-assisted): USB controllers the console does not take as its own (see ps5_usb_pad.h).
//
// PS5SX2's reader (ProsperoUsbPad.cpp), for up to three devices at once. A device is found three ways, the first that works:
//
//   1. /dev/uhidN: the kernel's generic HID driver, if it took the device: read() gives its reports, ioctl its descriptor.
//   2. /dev/ugenB.A and its endpoints: FreeBSD's generic USB access. The interface's kernel driver is detached, then the interrupt
//      IN endpoint is read through its own node (/dev/usb/B.A.E), or through the USB_FS ioctls on the control node when that node is
//      not there or the title may not open it (what FreeBSD's libusb does). Where the kernel does not answer USB_GET_DEVICEINFO (13.60
//      on PS5SX2's tester logs, and every console of TB16.x), the device's descriptors are read on the control node (a deep probe): a
//      gamepad interface there takes the device the same way (TB16.5); with nothing to go by, its endpoint nodes are opened and the
//      first one whose reports look like a pad's is taken.
//      TB16.5: the endpoint nodes answer EACCES to this title on every TB16.x console (they are root's; PS5SX2 reads them because it
//      asks the HEN for its jailbreak, uid 0, before its USB scan), and no guitar was ever taken; USB_FS on the control node is what
//      read TB16.4's Skylanders portal there, so it is what reads them now (ps5_usb_pad_decode.h: decide_probe, ugen_read_after_open).
//   3. libSceUsbd, the system's libusb-like library, loaded at run time; its calls are taken to be libusb 1.0's, as on the PS4. A
//      marker file (logs/usbd-marker.txt) keeps a crash in it from repeating at every start (a deep probe as well). TB16.5: found in the
//      module list, else loaded by the system module loader, else by its paths (none of which this title's sandbox shows).
//
// What is never touched: Sony's PS4/PS5 controllers (the system's), keyboards and mice, and devices without a HID gamepad or XInput
// interface (USB drives, hubs, the console's own radio). Only the chosen interface's driver is detached.
//
// One thread scans (at the start, then every 2 s while a slot is free); each device taken gets a thread of its own that reads it
// (the USB_FS and libSceUsbd reads wait up to 250 ms each, so one thread for several devices would make them wait for each other).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/input/ps5_usb_pad.h"
#include "ps5/input/ps5_usb_access.h"
#include "ps5/input/ps5_usb_proguitar.h"
#include "ps5/input/ps5_toy_portal.h"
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
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
int sceKernelLoadStartModule(const char* path, size_t args, const void* argp, uint32_t flags, void* opt, int* res);
int sceKernelDlsym(int handle, const char* symbol, void** addrp);
int sceKernelGetModuleList(int* handles, size_t count, size_t* actual);
int sceKernelGetModuleInfo(int handle, void* info);
}

namespace ps5::input::usb
{
namespace
{
	constexpr uint8_t current_config = 0xFF; // USB_GET_FULL_DESC: the active configuration
	constexpr uint16_t short_ok = 0x0004;    // USB_SHORT_XFER_OK
	constexpr int read_timeout_ms = 250;
	constexpr const char* area = "USBPAD";

	// TB16.1: each line once. The scan looks again every 2 s while a slot is free, and TB16 wrote the same "left alone" line for the
	// console's own Bluetooth radio every 2 s of a Rock Band 3 run.
	[[gnu::format(printf, 1, 2)]] void ulog(const char* fmt, ...)
	{
		char line[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(line, sizeof(line), fmt, ap);
		va_end(ap);

		static std::mutex m;
		static std::set<std::string> said;
		{
			std::lock_guard lock(m);

			if (said.size() < 4096 && !said.insert(line).second)
			{
				return;
			}
		}

		ps5::log::info(area, "%s", line);
	}

	std::string hex(const uint8_t* p, size_t n, size_t max = 64)
	{
		std::string s;
		char b[4];
		for (size_t i = 0; i < n && i < max; i++)
		{
			std::snprintf(b, sizeof(b), "%02x", p[i]);
			if (i && (i % 8) == 0)
				s += ' ';
			s += b;
		}
		if (n > max)
			s += " ...";
		return s;
	}

	const char* ioctl_result(int rc, char (&b)[32])
	{
		if (rc == 0)
			return "ok";
		std::snprintf(b, sizeof(b), "errno %d", errno);
		return b;
	}

	// ---- the game, the flags, the slots ----------------------------------------------------------------------------------------

	std::atomic<bool> s_started{false};
	std::atomic<bool> s_guitar_game{false};
	std::atomic<bool> s_rock_band_game{false};
	std::atomic<bool> s_pro_guitar_game{false}; // TB23: Rock Band 3 (proguitar::is_pro_guitar_game): the Wii Pro Guitar receivers go to the bridge
	std::atomic<void (*)()> s_added_callback{nullptr};

	std::mutex s_scan_lock;
	std::condition_variable s_scan_cv;
	bool s_first_scan_done = false; // under s_scan_lock
	std::atomic<bool> s_wait_gave_up{false}; // wait_first_scan() returned before the first scan was done

	struct slot_state
	{
		device_info info;
		bool have_state = false;
		common state;
		std::string key; // the scan's name of the node in use (uhid0, ugen1.2, /dev/usb/1.2.1, usbd 12ba:0100 #1)
		bool pro_guitar = false; // TB23: a Wii Pro Guitar receiver, the game's MIDI Pro Adapter (ps5_usb_proguitar.h): not a pad
	};
	std::mutex s_slots_lock;
	slot_state s_slots[max_devices]; // under s_slots_lock
	static_assert(max_devices <= proguitar::max_receivers, "a Pro Guitar channel for each slot");
	std::atomic<unsigned> s_game_reads[max_devices]; // PS5SX3 TB19: states read() handed the pad thread, for the reader's tally

	bool s_flags_read = false;
	std::mutex s_flags_lock;

	bool deep_scan_allowed()
	{
		return s_guitar_game.load() || flag("usbguitar") || flag("usbpad") || flag("usbpadscan");
	}

	int free_slot()
	{
		std::lock_guard lock(s_slots_lock);
		for (int i = 0; i < max_devices; i++)
			if (!s_slots[i].info.present)
				return i;
		return -1;
	}

	bool key_in_use(const std::string& key)
	{
		std::lock_guard lock(s_slots_lock);
		for (const slot_state& s : s_slots)
			if (s.info.present && s.key == key)
				return true;
		return false;
	}

	// ---- the device being read ---------------------------------------------------------------------------------------------

	enum class route : uint8_t
	{
		none,
		uhid,
		ugen_node,
		ugen_fs,
		usbd,
	};

	const char* route_name(route r)
	{
		switch (r)
		{
			case route::uhid: return "uhid";
			case route::ugen_node: return "ugen endpoint node";
			case route::ugen_fs: return "ugen USB_FS";
			case route::usbd: return "libSceUsbd";
			default: return "none";
		}
	}

	// libSceUsbd, libusb 1.0's calls under Sony's names. Loaded by the scan's thread (TB16.4: or the toy portals' scan, whichever
	// comes first: ps5_usb_access.h); its reads then come from the readers.
	access::usbd_lib s_usbd;
	std::mutex s_usbd_lock; // TB16.4: two scans may load it

	struct device
	{
		route how = route::none;
		std::string name;
		std::string key;
		int ctl = -1, ep = -1;
		void* usbd = nullptr;
		uint16_t vid = 0, pid = 0;
		std::string product;
		target tgt;
		format fmt = format::none;
		hid_layout layout;
		role r = role::pad;
		bool fs_open = false;
		usb_fs_endpoint fs_ep[1] = {};
		std::vector<uint8_t> fs_buf;
		void* fs_ptr = nullptr;
		uint32_t fs_len = 0;
	};

	void close_device(device& d)
	{
		if (d.fs_open && d.ctl >= 0)
		{
			usb_fs_close c = {};
			c.ep_index = 0;
			ioctl(d.ctl, USB_FS_CLOSE, &c);
			usb_fs_uninit u = {};
			ioctl(d.ctl, USB_FS_UNINIT, &u);
		}
		if (d.ep >= 0)
			::close(d.ep);
		if (d.ctl >= 0)
			::close(d.ctl);
		if (d.usbd && s_usbd.close)
			s_usbd.close(d.usbd);
		d = device();
	}

	// The role of a device: the flags first (usbguitar / usbpad), then its IDs and name.
	role role_of(uint16_t vid, uint16_t pid, const std::string& product, bool by_shape_only)
	{
		if (flag("usbguitar"))
			return role::guitar;
		if (flag("usbpad"))
			return role::pad;
		if (looks_like_drums(vid, pid, product) && !by_shape_only)
			return role::drums;
		if (by_shape_only)
			return s_guitar_game.load() ? role::guitar : role::pad; // a device known by its reports alone: the game decides
		return looks_like_guitar(vid, pid, product) ? role::guitar : role::pad;
	}

	const char* role_reason(bool by_shape_only)
	{
		if (flag("usbguitar"))
			return " (flag usbguitar)";
		if (flag("usbpad"))
			return " (flag usbpad)";
		if (by_shape_only)
			return s_guitar_game.load() ? " (known by its reports only, in a Guitar Hero / Rock Band game)" : " (known by its reports only)";
		return "";
	}

	bool unidentified(const device& d)
	{
		return d.vid == 0 && d.pid == 0 && d.product.empty();
	}

	// TB23: a Wii Pro Guitar receiver (both IDs, from the device itself) is the game's MIDI Pro Adapter, not a pad (ps5_usb_proguitar.h),
	// unless the flag noproguitar keeps it a regular guitar.
	bool pro_guitar_wanted(const device& d)
	{
		return proguitar::is_receiver(d.vid, d.pid) && s_pro_guitar_game.load() && !flag("noproguitar");
	}

	presented present_device(const device& d)
	{
		return present(d.r, d.vid, d.pid, d.product, s_rock_band_game.load(), flag("usbguitar-gh"), flag("usbguitar-rb"));
	}

	// Which decoding a device gets, and its role, from what is known of it. False: not ours (the reason is logged).
	bool classify(device& d, const uint8_t* report_desc, size_t report_desc_len)
	{
		if (system_owned(d.vid, d.pid))
		{
			ulog("%s: %04x:%04x \"%s\": one of Sony's PS4/PS5 controllers, the system's: left alone", d.name.c_str(), d.vid, d.pid, d.product.c_str());
			return false;
		}
		if (d.tgt.xinput)
			d.fmt = format::xinput;
		else if (d.vid == vid_sony && d.pid == pid_ds3)
			d.fmt = format::ds3;
		else
		{
			if (report_desc_len > 0)
				d.layout = parse_hid(report_desc, report_desc_len);
			if (d.layout.keyboard && !d.layout.gamepad)
			{
				ulog("%s: %04x:%04x \"%s\": a keyboard or mouse: left alone", d.name.c_str(), d.vid, d.pid, d.product.c_str());
				return false;
			}
			if (d.layout.ok && d.layout.gamepad)
				d.fmt = format::hid;
			else if (d.vid == vid_sony_cea || looks_like_guitar(d.vid, d.pid, d.product))
				d.fmt = format::ps3_fixed; // no usable descriptor, but the PS3 instruments' layout is known
			else
			{
				ulog("%s: %04x:%04x \"%s\": no gamepad in its report descriptor (%zu bytes): left alone", d.name.c_str(), d.vid, d.pid,
					d.product.c_str(), report_desc_len);
				return false;
			}
		}
		// A device whose IDs the route could not tell (uhid without USB_GET_DEVICEINFO) is decided like one known by its reports.
		d.r = role_of(d.vid, d.pid, d.product, unidentified(d));
		return true;
	}

	void log_taken(const device& d, size_t desc_len, const char* why)
	{
		const presented p = present_device(d);
		ulog("taken: %s via %s: %04x:%04x \"%s\", interface %u, endpoint %#x (%u bytes), %s, as a %s%s; the game sees %04x:%04x, %s class (%s)",
			d.name.c_str(), route_name(d.how), d.vid, d.pid, d.product.c_str(), d.tgt.iface, d.tgt.ep_in, d.tgt.max_packet, format_name(d.fmt),
			role_name(d.r), why, p.vid, p.pid, p.class_type == class_guitar ? "guitar" : p.class_type == class_drum ? "drum" : "standard", p.why);
		if (d.fmt == format::hid)
		{
			int buttons = 0, axes = 0, hats = 0, motion = 0;
			for (const hid_field& f : d.layout.fields)
			{
				buttons += f.page == 9;
				axes += f.page == 1 && f.usage >= 0x30 && f.usage <= 0x35;
				hats += f.page == 1 && f.usage == 0x39;
				motion += f.page == 0xFF00 && f.usage >= 0x2C && f.usage <= 0x2F;
			}
			ulog("  report descriptor %zu bytes: %d buttons, %d axes, %d hat(s), %d motion values, %s", desc_len, buttons, axes, hats, motion,
				d.layout.has_ids ? "report IDs" : "no report IDs");
		}
	}

	// ---- 1. uhid --------------------------------------------------------------------------------------------------------------

	bool try_uhid(const std::string& node, device& d)
	{
		const std::string path = "/dev/" + node;
		const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK);
		if (fd < 0)
		{
			ulog("%s: open: errno %d", path.c_str(), errno);
			return false;
		}
		d = device();
		d.name = path;
		d.key = node;
		usb_device_info di = {};
		if (ioctl(fd, USB_GET_DEVICEINFO, &di) == 0)
		{
			d.vid = di.udi_vendorNo;
			d.pid = di.udi_productNo;
			d.product = di.udi_product;
		}
		if (toys::any_portal(d.vid, d.pid))
		{
			// TB16.4: a toy portal is sys_usbd's (ps5_usb_portal.h).
			ulog("%s: %04x:%04x \"%s\": a toy portal: left to sys_usbd", path.c_str(), d.vid, d.pid, d.product.c_str());
			::close(fd);
			d = device();
			return false;
		}
		std::vector<uint8_t> desc(4096);
		usb_gen_descriptor gd = {};
		gd.ugd_data = desc.data();
		gd.ugd_maxlen = static_cast<uint16_t>(desc.size());
		const int rc = ioctl(fd, USB_GET_REPORT_DESC, &gd);
		const size_t len = rc == 0 ? std::min<size_t>(gd.ugd_actlen, desc.size()) : 0;
		ulog("%s: %04x:%04x \"%s\", report descriptor %s (%zu bytes)", path.c_str(), d.vid, d.pid, d.product.c_str(), rc == 0 ? "read" : "not read", len);
		d.tgt.iface = 0;
		d.tgt.max_packet = 64;
		if (!classify(d, desc.data(), len))
		{
			::close(fd);
			d = device();
			return false;
		}
		d.how = route::uhid;
		d.ep = fd;
		log_taken(d, len, role_reason(unidentified(d)));
		return true;
	}

	// ---- 2. ugen ----------------------------------------------------------------------------------------------------------------

	bool ugen_request(int fd, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len, uint16_t* actual)
	{
		usb_ctl_request r = {};
		r.ucr_data = data;
		r.ucr_flags = short_ok;
		r.ucr_request.bmRequestType = type;
		r.ucr_request.bRequest = req;
		r.ucr_request.wValue[0] = value & 0xFF;
		r.ucr_request.wValue[1] = value >> 8;
		r.ucr_request.wIndex[0] = index & 0xFF;
		r.ucr_request.wIndex[1] = index >> 8;
		r.ucr_request.wLength[0] = len & 0xFF;
		r.ucr_request.wLength[1] = len >> 8;
		if (ioctl(fd, USB_DO_REQUEST, &r) != 0)
			return false;
		if (actual)
			*actual = r.ucr_actlen;
		return true;
	}

	// A DualShock 3 sends nothing until it is told to (feature report 0xf4).
	void ds3_enable(device& d)
	{
		uint8_t on[4] = {0x42, 0x0C, 0x00, 0x00};
		bool ok = false;
		if (d.ctl >= 0)
			ok = ugen_request(d.ctl, 0x21, 0x09, 0x03F4, d.tgt.iface, on, sizeof(on), nullptr);
		else if (d.usbd && s_usbd.control_transfer)
			ok = s_usbd.control_transfer(d.usbd, 0x21, 0x09, 0x03F4, d.tgt.iface, on, sizeof(on), 500) >= 0;
		ulog("DualShock 3: reports turned on: %s", ok ? "yes" : "no");
	}

	bool ugen_fs_open(device& d)
	{
		usb_fs_init in = {};
		in.pEndpoints = d.fs_ep;
		in.ep_index_max = 1;
		if (ioctl(d.ctl, USB_FS_INIT, &in) != 0)
		{
			ulog("%s: USB_FS_INIT: errno %d", d.name.c_str(), errno);
			return false;
		}
		usb_fs_open op = {};
		op.max_bufsize = std::max<uint32_t>(d.tgt.max_packet, 64);
		op.max_frames = 1;
		op.ep_index = 0;
		op.ep_no = d.tgt.ep_in;
		if (ioctl(d.ctl, USB_FS_OPEN, &op) != 0)
		{
			ulog("%s: USB_FS_OPEN endpoint %#x: errno %d", d.name.c_str(), d.tgt.ep_in, errno);
			usb_fs_uninit u = {};
			ioctl(d.ctl, USB_FS_UNINIT, &u);
			return false;
		}
		d.fs_open = true;
		d.fs_buf.assign(op.max_bufsize, 0);
		ulog("%s: USB_FS on the control node, endpoint %#x: set up (%u-byte transfers)", d.name.c_str(), d.tgt.ep_in, op.max_bufsize);
		return true;
	}

	// TB16.5: a ugen device taken (d.ctl its control node, d.tgt its gamepad interface): the interface's kernel driver lets go of it, then
	// its interrupt IN endpoint is read through the endpoint's own node when the title may open it, else through USB_FS on the control
	// node (ugen_read_after_open; TB16.x: EACCES on that node on every console, while USB_FS read TB16.4's Skylanders portal).
	void open_ugen_reader(device& d, unsigned bus, unsigned addr)
	{
		int iface = d.tgt.iface;
		if (ioctl(d.ctl, USB_IFACE_DRIVER_ACTIVE, &iface) == 0)
		{
			iface = d.tgt.iface;
			const int rc = ioctl(d.ctl, USB_IFACE_DRIVER_DETACH, &iface);
			ulog("%s: interface %u had a kernel driver: detach %s (errno %d)", d.name.c_str(), d.tgt.iface, rc == 0 ? "done" : "failed",
				rc == 0 ? 0 : errno);
		}
		iface = d.tgt.iface;
		ioctl(d.ctl, USB_CLAIM_INTERFACE, &iface);
		char ep_path[64];
		std::snprintf(ep_path, sizeof(ep_path), "/dev/usb/%u.%u.%u", bus, addr, d.tgt.ep_in & 0x0F);
		const int ep = ::open(ep_path, O_RDONLY | O_NONBLOCK);
		const int open_errno = ep >= 0 ? 0 : (errno ? errno : EIO);
		if (ugen_read_after_open(open_errno) == ugen_read::endpoint_node)
		{
			int one = 1;
			char e[32];
			const int r = ioctl(ep, USB_SET_RX_SHORT_XFER, &one);
			ulog("%s: open for reading: ok (short transfers: %s): its reports are read there", ep_path, ioctl_result(r, e));
			d.ep = ep;
			d.how = route::ugen_node;
		}
		else
		{
			// USB_FS is set up by the reader's thread (reader_thread): the kernel keeps the address of the device's endpoint table, and
			// the device moves to that thread's memory once taken.
			ulog("%s: open for reading: errno %d%s: its reports are read through USB_FS on %s", ep_path, open_errno,
				open_errno == EACCES ? " (EACCES: the endpoint nodes are root's)" : "", d.name.c_str());
			d.how = route::ugen_fs;
		}
	}

	// PS5SX2 vk-285-142: on 13.60 every ugen control node answered USB_GET_DEVICEINFO with ENOTTY (the console's kernel does not take
	// FreeBSD's ugen ioctls there), but the endpoint nodes may still read. A candidate is an endpoint node that opened for reading;
	// the first one whose reports look like a PS3 pad, a DualShock 3 or an XInput pad is taken (no IDs to go by then).
	struct candidate
	{
		std::string path;
		int fd = -1;
		unsigned reads = 0, logged = 0;
	};
	std::vector<candidate> s_cands;        // the scan thread's
	std::vector<std::string> s_usb_nodes; // /dev/usb's names ("1.3.2"), from the last scan; the scan thread's

	// The product string (string descriptor `index`, US English) through the control node; "" when there is none.
	std::string ugen_string(int fd, uint8_t index)
	{
		if (!index)
			return {};
		uint8_t buf[255] = {};
		uint16_t n = 0;
		if (!ugen_request(fd, 0x80, 0x06, static_cast<uint16_t>(0x0300 | index), 0x0409, buf, sizeof(buf), &n))
			return {};
		std::string s;
		for (size_t i = 2; i + 1 < n && i + 1 < sizeof(buf); i += 2)
			s += buf[i] >= 0x20 && buf[i] < 0x7F && buf[i + 1] == 0 ? static_cast<char>(buf[i]) : '?';
		return s;
	}

	// TB16.5: a ugen device the deep probe identified by its descriptors (decide_probe: take_by_descriptors), taken into `d` with its
	// control node `fd` kept as d.ctl. TB16.x found the guitars' dongles this way and then only tried their endpoint nodes (EACCES): now
	// the device is read the way try_ugen() reads one the kernel describes, its endpoint node or else USB_FS (open_ugen_reader). False:
	// left alone (the reason is logged), and `fd` stays the caller's.
	bool take_by_descriptors(const std::string& node, int fd, unsigned bus, unsigned addr, const uint8_t (&devd)[18], const target& t, device& d)
	{
		d = device();
		d.name = "/dev/" + node;
		d.key = node;
		d.vid = static_cast<uint16_t>(devd[8] | (devd[9] << 8));
		d.pid = static_cast<uint16_t>(devd[10] | (devd[11] << 8));
		d.product = ugen_string(fd, devd[15]);
		d.tgt = t;
		std::vector<uint8_t> desc(4096);
		uint16_t desc_len = 0;
		if (!t.xinput)
		{
			const uint16_t want = t.report_desc_len ? t.report_desc_len : 1024;
			if (!ugen_request(fd, 0x81, 0x06, 0x2200, t.iface, desc.data(), std::min<uint16_t>(want, 4096), &desc_len))
				ulog("%s: report descriptor: errno %d", d.name.c_str(), errno);
		}
		if (!classify(d, desc.data(), desc_len))
		{
			d = device();
			return false;
		}
		d.ctl = fd;
		open_ugen_reader(d, bus, addr);
		if (d.fmt == format::ds3)
			ds3_enable(d);
		log_taken(d, desc_len, role_reason(false));
		return true;
	}

	// What the ugen nodes of a device answer, logged once. TB16.5: a device whose descriptors name a gamepad interface is taken into `d`
	// (true: `fd` is then d.ctl, the caller keeps it open); a device with nothing to go by gets its endpoint nodes opened for reading as
	// candidates (decide_probe in ps5_usb_pad_decode.h).
	bool probe_ugen(const std::string& node, int fd, device& d)
	{
		unsigned bus = 0, addr = 0;
		if (std::sscanf(node.c_str(), "ugen%u.%u", &bus, &addr) != 2)
			return false;
		char e1[32], e2[32];
		usb_device_descriptor dd = {};
		const int r_dd = ioctl(fd, USB_GET_DEVICE_DESC, &dd);
		const std::string s_dd = ioctl_result(r_dd, e1);
		int cfg_no = -1;
		const int r_cfg = ioctl(fd, USB_GET_CONFIG, &cfg_no);
		const std::string s_cfg = ioctl_result(r_cfg, e2);
		const std::string dd_hex = r_dd == 0 ? " " + hex(reinterpret_cast<const uint8_t*>(&dd), sizeof(dd)) : "";
		// PS5SX2 2.02: for a game that is not after a USB guitar or pad, stop at what the kernel already knows (the two ioctls above
		// answer from its copy of the descriptors): no control transfer on the device's own bus, and no /dev/usb/B.A.0. On PS5SX2 the
		// device probed this way was once the USB drive the games load from, and its next read never returned.
		if (!deep_scan_allowed())
		{
			ulog("/dev/%s: USB_GET_DEVICE_DESC %s%s, USB_GET_CONFIG %s (%d); not a guitar game: left alone (flag usbpadscan probes it)",
				node.c_str(), s_dd.c_str(), dd_hex.c_str(), s_cfg.c_str(), cfg_no);
			return false;
		}
		uint8_t raw[18] = {};
		uint16_t actual = 0;
		const bool r_req = ugen_request(fd, 0x80, 0x06, 0x0100, 0, raw, sizeof(raw), &actual);
		char e3[32];
		ulog("/dev/%s: USB_GET_DEVICE_DESC %s%s, USB_GET_CONFIG %s (%d), GET_DESCRIPTOR(device) %s%s", node.c_str(), s_dd.c_str(), dd_hex.c_str(),
			s_cfg.c_str(), cfg_no, r_req ? "ok" : ioctl_result(-1, e3), r_req ? (" " + hex(raw, actual)).c_str() : "");
		char p0[48];
		std::snprintf(p0, sizeof(p0), "/dev/usb/%u.%u.0", bus, addr);
		const int fd0 = ::open(p0, O_RDWR);
		if (fd0 >= 0)
		{
			usb_device_info di = {};
			const int r = ioctl(fd0, USB_GET_DEVICEINFO, &di);
			char e4[32];
			if (r == 0)
				ulog("%s: USB_GET_DEVICEINFO ok: %04x:%04x \"%s\"", p0, di.udi_vendorNo, di.udi_productNo, di.udi_product);
			else
				ulog("%s: USB_GET_DEVICEINFO %s", p0, ioctl_result(r, e4));
			::close(fd0);
		}
		else
			ulog("%s: open: errno %d", p0, errno);
		// PS5SX2 vk-285-161: when the device descriptor answered (it does on 12.40), go by it instead of guessing. A log had the
		// console's own Bluetooth radio there (class 0xE0): reading its endpoints froze the wireless DualSense.
		uint8_t devd[18] = {};
		bool have_devd = false;
		if (r_dd == 0)
		{
			std::memcpy(devd, &dd, std::min(sizeof(devd), sizeof(dd)));
			have_devd = true;
		}
		else if (r_req && actual >= sizeof(devd))
		{
			std::memcpy(devd, raw, sizeof(devd));
			have_devd = true;
		}
		// The endpoint nodes after this block are only for a device known by nothing else (decide_probe: by_reports).
		if (have_devd)
		{
			const uint8_t cls = devd[4];
			const uint16_t vid = static_cast<uint16_t>(devd[8] | (devd[9] << 8));
			const uint16_t pid = static_cast<uint16_t>(devd[10] | (devd[11] << 8));
			// 0xE0 wireless (Bluetooth / Wi-Fi radio), 0x09 hub, 0x08 storage, 0x01 audio, 0x0E video, Sony's own pads, the toy portals:
			// no request beyond the device descriptor.
			const bool sys = system_owned(vid, pid) || toys::any_portal(vid, pid);
			uint8_t cfg[1024] = {};
			uint16_t cfg_len = 0;
			bool have_cfg = false;
			target t;
			if (!never_a_gamepad_class(cls) && !sys)
			{
				have_cfg = ugen_request(fd, 0x80, 0x06, 0x0200, 0, cfg, sizeof(cfg), &cfg_len) && cfg_len >= 9;
				if (have_cfg)
					t = find_target(cfg, std::min<size_t>(cfg_len, sizeof(cfg)));
			}
			switch (decide_probe(true, cls, sys, have_cfg, t))
			{
				case probe_verdict::left_alone:
					ulog("/dev/%s: %04x:%04x, device class %#x: not a gamepad (a radio, hub, drive, audio/video device, the system's controller "
						"or a toy portal): left alone", node.c_str(), vid, pid, cls);
					return false;
				case probe_verdict::no_gamepad:
					ulog("/dev/%s: %04x:%04x, configuration %u bytes: no gamepad interface: left alone", node.c_str(), vid, pid, cfg_len);
					return false;
				case probe_verdict::take_by_descriptors:
					ulog("/dev/%s: %04x:%04x: gamepad interface %u, endpoint %#x", node.c_str(), vid, pid, t.iface, t.ep_in);
					return take_by_descriptors(node, fd, bus, addr, devd, t, d);
				case probe_verdict::by_reports:
					ulog("/dev/%s: %04x:%04x: configuration not read: its endpoint nodes are tried by their reports", node.c_str(), vid, pid);
					break;
			}
		}
		// The device's endpoint nodes. One with endpoint numbers above 7, or 6 or more of them, is taken for an internal module (the
		// wireless one): never read.
		char prefix[24];
		std::snprintf(prefix, sizeof(prefix), "%u.%u.", bus, addr);
		std::vector<unsigned> eps;
		for (const std::string& n : s_usb_nodes)
		{
			unsigned e = 0;
			if (n.rfind(prefix, 0) == 0 && std::sscanf(n.c_str() + std::strlen(prefix), "%u", &e) == 1 && e > 0)
				eps.push_back(e);
		}
		const bool internal = eps.size() >= 6 || std::any_of(eps.begin(), eps.end(), [](unsigned e) { return e > 7; });
		if (internal)
		{
			ulog("/dev/%s: %zu endpoint nodes, numbers above 7: an internal device: left alone", node.c_str(), eps.size());
			return false;
		}
		for (unsigned e : eps)
		{
			char path[48];
			std::snprintf(path, sizeof(path), "/dev/usb/%u.%u.%u", bus, addr, e);
			if (key_in_use(path) || std::any_of(s_cands.begin(), s_cands.end(), [&](const candidate& c) { return c.path == path; }))
				continue;
			const int ep = ::open(path, O_RDONLY | O_NONBLOCK);
			if (ep < 0)
			{
				ulog("%s: open for reading: errno %d", path, errno);
				continue;
			}
			int one = 1;
			char e5[32];
			const int r1 = ioctl(ep, USB_SET_RX_SHORT_XFER, &one);
			ulog("%s: open for reading: ok (short transfers: %s); a candidate", path, ioctl_result(r1, e5));
			candidate c;
			c.path = path;
			c.fd = ep;
			s_cands.push_back(c);
			if (s_cands.size() >= 8)
				break;
		}
		return false;
	}

	// Waits up to `ms` on the candidates. True: one was taken into `d`.
	bool poll_candidates(device& d, int ms)
	{
		if (s_cands.empty())
		{
			usleep(static_cast<useconds_t>(ms) * 1000);
			return false;
		}
		const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
		while (std::chrono::steady_clock::now() < end)
		{
			std::vector<pollfd> p;
			for (const candidate& c : s_cands)
				p.push_back({c.fd, POLLIN, 0});
			if (::poll(p.data(), static_cast<nfds_t>(p.size()), 100) <= 0)
				continue;
			for (size_t i = 0; i < s_cands.size(); i++)
			{
				if (!(p[i].revents & (POLLIN | POLLERR | POLLHUP)))
					continue;
				candidate& c = s_cands[i];
				uint8_t buf[256];
				const ssize_t n = ::read(c.fd, buf, sizeof(buf));
				if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
					continue;
				if (n <= 0)
				{
					ulog("%s: read %zd (errno %d): no longer a candidate", c.path.c_str(), n, errno);
					::close(c.fd);
					s_cands.erase(s_cands.begin() + static_cast<long>(i));
					return false;
				}
				c.reads++;
				const format f = guess_format(buf, static_cast<size_t>(n));
				if (c.logged < 12)
				{
					c.logged++;
					ulog("%s: report %u (%zd bytes): %s -> %s", c.path.c_str(), c.reads, n, hex(buf, static_cast<size_t>(n)).c_str(),
						f == format::none ? "not a pad's shape" : format_name(f));
				}
				if (f == format::none)
					continue;
				d = device();
				d.name = c.path;
				d.key = c.path;
				d.how = route::ugen_node;
				d.ep = c.fd;
				d.fmt = f;
				d.tgt.max_packet = 64;
				d.r = role_of(0, 0, "", true);
				s_cands.erase(s_cands.begin() + static_cast<long>(i));
				log_taken(d, 0, role_reason(true));
				return true;
			}
		}
		return false;
	}

	bool try_ugen(const std::string& node, device& d)
	{
		const std::string path = "/dev/" + node;
		const int fd = ::open(path.c_str(), O_RDWR);
		if (fd < 0)
		{
			ulog("%s: open: errno %d", path.c_str(), errno);
			return false;
		}
		usb_device_info di = {};
		if (ioctl(fd, USB_GET_DEVICEINFO, &di) != 0)
		{
			ulog("%s: USB_GET_DEVICEINFO: errno %d", path.c_str(), errno);
			if (probe_ugen(node, fd, d))
				return true; // fd is d.ctl now
			d = device();
			::close(fd);
			return false;
		}
		d = device();
		d.name = path;
		d.key = node;
		d.vid = di.udi_vendorNo;
		d.pid = di.udi_productNo;
		d.product = di.udi_product;
		if (toys::any_portal(d.vid, d.pid))
		{
			ulog("%s: %04x:%04x \"%s\": a toy portal: left to sys_usbd", path.c_str(), d.vid, d.pid, d.product.c_str());
			::close(fd);
			d = device();
			return false;
		}
		if (di.udi_class == 9 || di.udi_class == 8)
		{
			ulog("%s: %04x:%04x \"%s\": a hub or a drive (class %u): left alone", path.c_str(), d.vid, d.pid, d.product.c_str(), di.udi_class);
			::close(fd);
			d = device();
			return false;
		}
		std::vector<uint8_t> cfg(4096);
		usb_gen_descriptor gd = {};
		gd.ugd_data = cfg.data();
		gd.ugd_maxlen = static_cast<uint16_t>(cfg.size());
		gd.ugd_config_index = current_config;
		const bool have_cfg = ioctl(fd, USB_GET_FULL_DESC, &gd) == 0;
		const size_t cfg_len = have_cfg ? std::min<size_t>(gd.ugd_actlen, cfg.size()) : 0;
		d.tgt = find_target(cfg.data(), cfg_len);
		ulog("%s: %04x:%04x \"%s\" (\"%s\"), class %u, bus %u address %u, configuration %s (%zu bytes): %s", path.c_str(), d.vid, d.pid,
			d.product.c_str(), di.udi_vendor, di.udi_class, di.udi_bus, di.udi_addr, have_cfg ? "read" : "not read", cfg_len,
			d.tgt.ok ? "a gamepad interface" : "no gamepad interface: left alone");
		if (!d.tgt.ok)
		{
			if (have_cfg && cfg_len)
				ulog("  configuration: %s", hex(cfg.data(), cfg_len, 96).c_str());
			::close(fd);
			d = device();
			return false;
		}
		std::vector<uint8_t> desc(4096);
		uint16_t desc_len = 0;
		if (!d.tgt.xinput)
		{
			const uint16_t want = d.tgt.report_desc_len ? d.tgt.report_desc_len : 1024;
			if (!ugen_request(fd, 0x81, 0x06, 0x2200, d.tgt.iface, desc.data(), std::min<uint16_t>(want, 4096), &desc_len))
				ulog("%s: report descriptor: errno %d", path.c_str(), errno);
		}
		if (!classify(d, desc.data(), desc_len))
		{
			::close(fd);
			d = device();
			return false;
		}
		d.ctl = fd;
		// The interface's kernel driver (if any) lets go of it (nothing else of the device is touched), then the endpoint's own node
		// (read() on it), else USB_FS on the control node.
		open_ugen_reader(d, di.udi_bus, di.udi_addr);
		if (d.fmt == format::ds3)
			ds3_enable(d);
		log_taken(d, desc_len, role_reason(false));
		return true;
	}

	// ---- 3. libSceUsbd --------------------------------------------------------------------------------------------------------

	template <typename F>
	void sym(int module, const char* name, F& fn)
	{
		void* a = nullptr;
		if (sceKernelDlsym(module, name, &a) == 0 && a)
			fn = reinterpret_cast<F>(a);
		else
			ulog("libSceUsbd: %s not found", name);
	}

	std::string marker_path()
	{
		return ps5::paths::root() + "/logs/usbd-marker.txt";
	}

	void marker_write(const char* what)
	{
		if (FILE* f = std::fopen(marker_path().c_str(), "wb"))
		{
			std::fputs(what, f);
			std::fputc('\n', f);
			std::fclose(f);
		}
	}

	// TB16.5: a module of the process by its name ("libSceUsbd"), through libkernel's module list (nothing new imported). -1: none.
	struct kernel_module_info // SceKernelModuleInfo: its size, the name, 4 segments (16 bytes each), their count, the fingerprint
	{
		uint64_t size;
		char name[256];
		uint8_t rest[0x160 - 8 - 256];
	};
	static_assert(sizeof(kernel_module_info) == 0x160);

	int find_module(std::string_view base)
	{
		int handles[256] = {};
		size_t count = 0;
		if (sceKernelGetModuleList(handles, sizeof(handles) / sizeof(handles[0]), &count) != 0)
		{
			ulog("sceKernelGetModuleList: errno %d", errno);
			return -1;
		}
		for (size_t i = 0; i < count && i < sizeof(handles) / sizeof(handles[0]); i++)
		{
			kernel_module_info mi = {};
			mi.size = sizeof(mi);
			if (sceKernelGetModuleInfo(handles[i], &mi) != 0)
				continue;
			mi.name[sizeof(mi.name) - 1] = 0;
			if (module_name_is(mi.name, base))
				return handles[i];
		}
		return -1;
	}

	bool usbd_load_unlocked()
	{
		if (s_usbd.tried)
			return s_usbd.ok;
		s_usbd.tried = true;
		if (flag("nousbd"))
		{
			ulog("libSceUsbd: skipped (flag nousbd)");
			return false;
		}
		// A start that never came back from libSceUsbd (a call whose shape is not what this code thinks) is not repeated.
		if (FILE* f = std::fopen(marker_path().c_str(), "rb"))
		{
			char line[32] = {};
			const size_t n = std::fread(line, 1, sizeof(line) - 1, f);
			std::fclose(f);
			line[n] = 0;
			if (std::strncmp(line, "started", 7) == 0)
			{
				ulog("libSceUsbd: skipped: the last start never came back from it (delete logs/usbd-marker.txt to try again)");
				return false;
			}
		}
		// TB16.5: the ways in usbd_load_order (ps5_usb_pad_decode.h), each one's result logged.
		int module = -1;
		for (const usbd_load_step step : usbd_load_order)
		{
			if (module >= 0)
				break;
			switch (step)
			{
				case usbd_load_step::already_loaded:
				{
					module = find_module("libSceUsbd");
					ulog("libSceUsbd: in the process's module list: %s", module >= 0 ? "yes" : "no");
					break;
				}
				case usbd_load_step::sysmodule:
				{
					const int sm = find_module("libSceSysmodule");
					void* fn = nullptr;
					if (sm < 0 || sceKernelDlsym(sm, "sceSysmoduleLoadModule", &fn) != 0 || !fn)
					{
						ulog("libSceUsbd: the system module loader: %s", sm < 0 ? "libSceSysmodule is not in the module list" : "no sceSysmoduleLoadModule in it");
						break;
					}
					// A load that never comes back is not repeated at the next start (the marker, as for sceUsbdInit below).
					marker_write("started");
					const int rc = reinterpret_cast<int (*)(uint16_t)>(fn)(sysmodule_usbd);
					marker_write("done");
					module = rc >= 0 ? find_module("libSceUsbd") : -1;
					ulog("libSceUsbd: sceSysmoduleLoadModule(%#x): %#x, %s", sysmodule_usbd, static_cast<unsigned>(rc),
						module >= 0 ? "loaded" : rc >= 0 ? "but no libSceUsbd in the module list after it" : "refused");
					break;
				}
				case usbd_load_step::by_path:
				{
					static const char* const dirs[] = {"/system/common/lib/", "/system/priv/lib/", "/system_ex/common_ex/lib/"};
					for (const char* dir : dirs)
					{
						const std::string path = std::string(dir) + "libSceUsbd.sprx";
						struct stat st;
						if (stat(path.c_str(), &st) != 0)
						{
							ulog("libSceUsbd: %s: not visible to the title (errno %d)", path.c_str(), errno);
							continue;
						}
						int res = 0;
						module = sceKernelLoadStartModule(path.c_str(), 0, nullptr, 0, nullptr, &res);
						ulog("libSceUsbd: %s: load %#x (start result %d)", path.c_str(), static_cast<unsigned>(module), res);
						if (module >= 0)
							break;
					}
					break;
				}
			}
		}
		if (module < 0)
		{
			ulog("libSceUsbd: not loadable (the module list, the system module loader and the paths: see the lines above)");
			return false;
		}
		sym(module, "sceUsbdInit", s_usbd.init);
		sym(module, "sceUsbdGetDeviceList", s_usbd.get_device_list);
		sym(module, "sceUsbdFreeDeviceList", s_usbd.free_device_list);
		sym(module, "sceUsbdGetDeviceDescriptor", s_usbd.get_device_descriptor);
		sym(module, "sceUsbdOpen", s_usbd.open);
		sym(module, "sceUsbdClose", s_usbd.close);
		sym(module, "sceUsbdKernelDriverActive", s_usbd.kernel_driver_active);
		sym(module, "sceUsbdDetachKernelDriver", s_usbd.detach_kernel_driver);
		sym(module, "sceUsbdClaimInterface", s_usbd.claim_interface);
		sym(module, "sceUsbdControlTransfer", s_usbd.control_transfer);
		sym(module, "sceUsbdInterruptTransfer", s_usbd.interrupt_transfer);
		if (!s_usbd.init || !s_usbd.get_device_list || !s_usbd.free_device_list || !s_usbd.get_device_descriptor || !s_usbd.open ||
			!s_usbd.close || !s_usbd.control_transfer || !s_usbd.interrupt_transfer)
			return false;
		marker_write("started");
		const int rc = s_usbd.init();
		ulog("libSceUsbd: sceUsbdInit %#x", static_cast<unsigned>(rc));
		s_usbd.ok = rc >= 0;
		return s_usbd.ok;
	}

	bool usbd_load()
	{
		std::lock_guard lock(s_usbd_lock);
		return usbd_load_unlocked();
	}

	// The marker says "done" once a scan through libSceUsbd has come back.
	void usbd_mark_done()
	{
		static std::atomic<bool> done{false};
		if (done.exchange(true))
			return;
		if (FILE* f = std::fopen(marker_path().c_str(), "wb"))
		{
			std::fputs("done\n", f);
			std::fclose(f);
		}
	}

	std::string usbd_string(void* h, uint8_t index)
	{
		if (!index)
			return {};
		unsigned char buf[256] = {};
		const int n = s_usbd.control_transfer(h, 0x80, 0x06, static_cast<uint16_t>(0x0300 | index), 0x0409, buf, sizeof(buf), 500);
		std::string s;
		for (int i = 2; i + 1 < n && i < static_cast<int>(sizeof(buf)) - 1; i += 2)
			s += buf[i] >= 0x20 && buf[i] < 0x7F && buf[i + 1] == 0 ? static_cast<char>(buf[i]) : '?';
		return s;
	}

	bool try_usbd(device& out, std::vector<std::string>& seen)
	{
		if (!usbd_load())
			return false;
		void** list = nullptr;
		const long count = s_usbd.get_device_list(&list);
		usbd_mark_done();
		static long s_last_count = -2;
		if (count != s_last_count)
		{
			ulog("libSceUsbd: %ld devices", count);
			s_last_count = count;
		}
		if (count <= 0 || !list)
			return false;
		bool taken = false;
		for (long i = 0; i < count && !taken; i++)
		{
			uint8_t dd[64] = {}; // libusb_device_descriptor (18 bytes), with room to spare
			if (s_usbd.get_device_descriptor(list[i], dd) < 0)
				continue;
			const uint16_t vid = static_cast<uint16_t>(dd[8] | (dd[9] << 8)), pid = static_cast<uint16_t>(dd[10] | (dd[11] << 8));
			char key[48];
			std::snprintf(key, sizeof(key), "usbd %04x:%04x #%ld", vid, pid, i);
			const bool first_time = std::find(seen.begin(), seen.end(), key) == seen.end();
			if (dd[4] == 9 || system_owned(vid, pid) || toys::any_portal(vid, pid) || key_in_use(key))
			{
				if (first_time)
				{
					ulog("libSceUsbd: %04x:%04x, class %#x: %s", vid, pid, dd[4], key_in_use(key) ? "already read" :
						toys::any_portal(vid, pid) ? "a toy portal: left to sys_usbd" : "a hub or the system's controller: left alone");
					seen.push_back(key);
				}
				continue;
			}
			void* h = nullptr;
			if (s_usbd.open(list[i], &h) < 0 || !h)
			{
				if (first_time)
				{
					ulog("libSceUsbd: %04x:%04x: open failed: left alone", vid, pid);
					seen.push_back(key);
				}
				continue;
			}
			device d;
			d.name = key;
			d.key = key;
			d.usbd = h;
			d.vid = vid;
			d.pid = pid;
			d.product = usbd_string(h, dd[15]);
			unsigned char cfg[1024] = {};
			const int cfg_len = s_usbd.control_transfer(h, 0x80, 0x06, 0x0200, 0, cfg, sizeof(cfg), 500);
			d.tgt = cfg_len > 0 ? find_target(cfg, static_cast<size_t>(cfg_len)) : target();
			if (first_time)
			{
				ulog("libSceUsbd: %04x:%04x \"%s\", configuration %d bytes: %s", vid, pid, d.product.c_str(), cfg_len,
					d.tgt.ok ? "a gamepad interface" : "no gamepad interface: left alone");
				seen.push_back(key);
			}
			if (!d.tgt.ok)
			{
				s_usbd.close(h);
				continue;
			}
			unsigned char desc[4096] = {};
			int desc_len = 0;
			if (!d.tgt.xinput)
			{
				const uint16_t want = d.tgt.report_desc_len ? d.tgt.report_desc_len : 1024;
				desc_len = s_usbd.control_transfer(h, 0x81, 0x06, 0x2200, d.tgt.iface, desc, std::min<uint16_t>(want, 4096), 500);
			}
			if (!classify(d, desc, desc_len > 0 ? static_cast<size_t>(desc_len) : 0))
			{
				s_usbd.close(h);
				continue;
			}
			if (s_usbd.kernel_driver_active && s_usbd.detach_kernel_driver && s_usbd.kernel_driver_active(h, d.tgt.iface) == 1)
				ulog("libSceUsbd: detach kernel driver: %d", s_usbd.detach_kernel_driver(h, d.tgt.iface));
			if (s_usbd.claim_interface)
			{
				const int rc = s_usbd.claim_interface(h, d.tgt.iface);
				if (rc < 0)
					ulog("libSceUsbd: claim interface %u: %d", d.tgt.iface, rc);
			}
			d.how = route::usbd;
			if (d.fmt == format::ds3)
				ds3_enable(d);
			log_taken(d, desc_len > 0 ? static_cast<size_t>(desc_len) : 0, role_reason(false));
			out = d;
			taken = true;
		}
		s_usbd.free_device_list(list, 1);
		return taken;
	}

	// ---- the scan ------------------------------------------------------------------------------------------------------------

	void list_nodes(std::vector<std::string>& uhid, std::vector<std::string>& ugen, bool log_them)
	{
		std::string all;
		if (DIR* dir = opendir("/dev"))
		{
			while (dirent* e = readdir(dir))
			{
				const std::string n = e->d_name;
				if (n.rfind("uhid", 0) == 0)
					uhid.push_back(n);
				else if (n.rfind("ugen", 0) == 0)
					ugen.push_back(n);
				if (log_them && (n.find("usb") != std::string::npos || n.find("ugen") != std::string::npos ||
				                 n.find("hid") != std::string::npos || n.find("kbd") != std::string::npos))
					all += " " + n;
			}
			closedir(dir);
		}
		else if (log_them)
			ulog("/dev: opendir errno %d", errno);
		std::sort(uhid.begin(), uhid.end());
		std::sort(ugen.begin(), ugen.end());
		s_usb_nodes.clear();
		std::string usb;
		if (DIR* dir = opendir("/dev/usb"))
		{
			while (dirent* e = readdir(dir))
				if (e->d_name[0] != '.')
				{
					s_usb_nodes.push_back(e->d_name);
					usb += std::string(" ") + e->d_name;
				}
			closedir(dir);
		}
		if (log_them)
		{
			ulog("/dev's USB nodes:%s", all.empty() ? " none" : all.c_str());
			ulog("/dev/usb:%s", usb.empty() ? " (none or not readable)" : usb.c_str());
		}
	}

	// One device taken into `d`, from the nodes not looked at yet (`seen`) and not in use.
	bool scan(device& d, std::vector<std::string>& seen, bool first)
	{
		std::vector<std::string> uhid, ugen;
		list_nodes(uhid, ugen, first);
		for (const std::string& n : uhid)
		{
			if (std::find(seen.begin(), seen.end(), n) != seen.end() || key_in_use(n))
				continue; // a uhid node that was not a gamepad stays one; a new device gets a new node
			seen.push_back(n);
			if (try_uhid(n, d))
				return true;
		}
		if (!flag("nougen"))
		{
			for (const std::string& n : ugen)
			{
				if (std::find(seen.begin(), seen.end(), n) != seen.end() || key_in_use(n))
					continue;
				seen.push_back(n);
				if (try_ugen(n, d))
					return true;
			}
		}
		// libSceUsbd (also when the ugen nodes gave nothing, as on 13.60), only when the user is after a guitar or pad: it opens and
		// talks to every non-hub USB device, the DualSense and the game's USB drive included.
		if (!deep_scan_allowed())
			return false;
		return try_usbd(d, seen);
	}

	// ---- reading -------------------------------------------------------------------------------------------------------------

	// One report: > 0 its length, 0 nothing in the timeout, -1 the device is gone.
	int read_report(device& d, uint8_t* buf, size_t cap)
	{
		if (d.how == route::uhid || d.how == route::ugen_node)
		{
			pollfd p = {d.ep, POLLIN, 0};
			const int pr = ::poll(&p, 1, read_timeout_ms);
			if (pr == 0)
				return 0;
			if (pr < 0)
				return errno == EINTR ? 0 : -1;
			if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
				return -1;
			const ssize_t n = ::read(d.ep, buf, cap);
			if (n < 0)
				return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
			return static_cast<int>(n);
		}
		if (d.how == route::ugen_fs)
		{
			d.fs_ptr = d.fs_buf.data();
			d.fs_len = static_cast<uint32_t>(d.fs_buf.size());
			d.fs_ep[0].ppBuffer = &d.fs_ptr;
			d.fs_ep[0].pLength = &d.fs_len;
			d.fs_ep[0].nFrames = 1;
			d.fs_ep[0].aFrames = 0;
			d.fs_ep[0].flags = USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK;
			d.fs_ep[0].timeout = read_timeout_ms;
			d.fs_ep[0].status = 0;
			usb_fs_start st = {};
			st.ep_index = 0;
			if (ioctl(d.ctl, USB_FS_START, &st) != 0)
				return -1;
			for (int tries = 0; tries < 4; tries++)
			{
				pollfd p = {d.ctl, POLLIN | POLLOUT, 0};
				::poll(&p, 1, read_timeout_ms + 50);
				usb_fs_complete c = {};
				if (ioctl(d.ctl, USB_FS_COMPLETE, &c) == 0)
				{
					if (d.fs_ep[0].status == 0)
					{
						const size_t n = std::min<size_t>(d.fs_len, cap);
						std::memcpy(buf, d.fs_buf.data(), n);
						return static_cast<int>(n);
					}
					return d.fs_ep[0].status == 20 /* USB_ERR_TIMEOUT */ ? 0 : -1;
				}
				if (errno != EBUSY)
					return -1;
			}
			usb_fs_stop sp = {};
			sp.ep_index = 0;
			ioctl(d.ctl, USB_FS_STOP, &sp);
			return 0;
		}
		if (d.how == route::usbd)
		{
			int done = 0;
			const int rc = s_usbd.interrupt_transfer(d.usbd, d.tgt.ep_in, buf,
				static_cast<int>(std::min<size_t>(cap, d.tgt.max_packet ? d.tgt.max_packet : 64)), &done, read_timeout_ms);
			if (rc == 0)
				return done;
			return rc == -7 /* LIBUSB_ERROR_TIMEOUT */ ? 0 : -1;
		}
		return -1;
	}

	bool decode(const device& d, const uint8_t* r, size_t n, common& c)
	{
		switch (d.fmt)
		{
			case format::hid: return decode_hid(d.layout, r, n, c);
			case format::ps3_fixed: return decode_ps3_fixed(r, n, c);
			case format::ds3: return decode_ds3(r, n, c);
			case format::xinput: return decode_xinput(r, n, c);
			default: return false;
		}
	}

	struct reader_args
	{
		int slot = 0;
		device d;
		unsigned serial = 0;     // TB23: the slot's number for the device (info().serial)
		bool pro_guitar = false; // TB23: its reports go to the Pro Guitar channel of its slot (ps5_usb_proguitar.h), not to a pad
	};

	// A taken device's own thread: reads until the device is gone, then frees its slot.
	void* reader_thread(void* arg)
	{
		reader_args* a = static_cast<reader_args*>(arg);
		const int slot = a->slot;
		device& d = a->d;
		const bool pro_guitar = a->pro_guitar;
		const unsigned serial = a->serial;
		unsigned reports = 0, changes_logged = 0;
		std::vector<uint8_t> last;
		whammy_cal cal;
		const auto since = std::chrono::steady_clock::now();
		// PS5SX3 TB19: the reader's counts every 10 s in the first minute, then every 60 s (read_tally_text in ps5_usb_pad_decode.h).
		read_tally tally;
		auto tally_since = since;
		s_game_reads[slot].store(0);
		const auto tally_check = [&]()
		{
			const auto now = std::chrono::steady_clock::now();
			const double window = std::chrono::duration<double>(now - tally_since).count();
			if (!read_tally_due(std::chrono::duration<double>(now - since).count(), window))
				return;
			tally.game_reads = s_game_reads[slot].exchange(0);
			if (pro_guitar)
				ulog("slot %d: %.0f s: %u reports (%u changed), %u waits with nothing; Pro Guitar (since taken): %s", slot + 1, window, tally.reports,
					tally.changed, tally.empty, proguitar::stats_text(proguitar::get().stats(slot)).c_str());
			else
				ulog("slot %d: %s", slot + 1, read_tally_text(window, tally).c_str());
			tally = {};
			tally_since = now;
		};
		if (d.how == route::ugen_fs && !d.fs_open && !ugen_fs_open(d))
			ulog("slot %d: %s: USB_FS could not be set up: the device is not read", slot + 1, d.name.c_str());
		for (;;)
		{
			if (d.how == route::ugen_fs && !d.fs_open)
				break;
			tally_check();
			uint8_t buf[1024];
			const int n = read_report(d, buf, sizeof(buf));
			if (n < 0)
			{
				ulog("slot %d: %s: read failed (errno %d) after %u reports: the device is gone", slot + 1, d.name.c_str(), errno, reports);
				break;
			}
			if (n == 0)
			{
				tally.empty++;
				continue;
			}
			reports++;
			tally.reports++;
			// The first reports, then each change (the first 120, then every 200th), so a log shows what each press sends.
			const bool changed = last.size() != static_cast<size_t>(n) || std::memcmp(last.data(), buf, static_cast<size_t>(n)) != 0;
			if (changed && !last.empty())
				tally.changed++;
			const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
			if (reports <= 4 || (changed && (changes_logged < 120 || changes_logged % 200 == 0)))
			{
				ulog("slot %d: report %u at %.2f s (%d bytes): %s", slot + 1, reports, secs, n, hex(buf, static_cast<size_t>(n)).c_str());
				if (changed)
					changes_logged++;
			}
			if (changed)
				last.assign(buf, buf + n);
			// TB23: a Wii Pro Guitar receiver's report, complete and as it came (n: its actual length), to the game's MIDI Pro Adapter.
			if (pro_guitar)
			{
				proguitar::get().push(slot, serial, buf, static_cast<size_t>(n), proguitar::now_us()); // (another length: counted, left out)
				continue;
			}
			common c;
			if (!decode(d, buf, static_cast<size_t>(n), c))
			{
				tally.undecoded++;
				continue;
			}
			const common ps3 = to_ps3(c, d.fmt, d.r, cal);
			std::lock_guard lock(s_slots_lock);
			s_slots[slot].state = ps3;
			s_slots[slot].have_state = true;
		}
		close_device(d);
		// TB23: its adapter leaves the game's bus (sys_usbd sees the channel empty).
		if (pro_guitar)
			proguitar::get().release(slot, serial);
		{
			std::lock_guard lock(s_slots_lock);
			s_slots[slot].info.present = false;
			s_slots[slot].have_state = false;
			s_slots[slot].key.clear();
			s_slots[slot].pro_guitar = false;
		}
		delete a;
		return nullptr;
	}

	bool start_thread(void* (*fn)(void*), void* arg)
	{
		pthread_t t;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		const int rc = pthread_create(&t, &attr, fn, arg);
		pthread_attr_destroy(&attr);
		if (rc != 0)
			ulog("pthread_create: %d", rc);
		return rc == 0;
	}

	// The device goes into a free slot and gets its reader. False (and the device closed) when there is no slot.
	bool take(device& d)
	{
		const int slot = free_slot();
		if (slot < 0)
		{
			ulog("%s: all %d slots are taken: left alone", d.name.c_str(), max_devices);
			close_device(d);
			return false;
		}
		const bool pro_guitar = pro_guitar_wanted(d);
		unsigned serial = 0;
		{
			std::lock_guard lock(s_slots_lock);
			slot_state& s = s_slots[slot];
			s.info.present = true;
			s.info.r = d.r;
			s.info.vid = d.vid;
			s.info.pid = d.pid;
			s.info.product = d.product;
			s.info.name = d.name;
			s.info.shown = present_device(d);
			s.info.serial++;
			s.key = d.key;
			s.have_state = false;
			s.pro_guitar = pro_guitar;
			serial = s.info.serial;
		}
		ulog("slot %d: %s (%s)", slot + 1, d.name.c_str(), role_name(d.r));
		if (pro_guitar)
		{
			// TB23: its channel is open before its reader reads (ps5_usb_proguitar.h); sys_usbd puts the adapter on the bus.
			proguitar::get().attach(slot, serial);
			ulog("slot %d: %04x:%04x \"%s\": a Wii Pro Guitar receiver: its reports go to the game's MIDI Pro Adapter (17-fret, 12ba:2438), "
				"not a pad (flag noproguitar: a regular guitar)", slot + 1, d.vid, d.pid, d.product.c_str());
		}
		reader_args* a = new reader_args;
		a->slot = slot;
		a->d = std::move(d);
		a->serial = serial;
		a->pro_guitar = pro_guitar;
		d = device();
		if (!start_thread(reader_thread, a))
		{
			close_device(a->d);
			if (pro_guitar)
				proguitar::get().release(slot, serial);
			std::lock_guard lock(s_slots_lock);
			s_slots[slot].info.present = false;
			s_slots[slot].key.clear();
			s_slots[slot].pro_guitar = false;
			delete a;
			return false;
		}
		return true;
	}

	void* scan_thread(void*)
	{
		std::vector<std::string> seen;
		// The first look: every device there is, then the first scan is done (the pads are set up after it).
		{
			bool first = true;
			device d;
			while (free_slot() >= 0 && scan(d, seen, first))
			{
				first = false;
				take(d);
			}
			std::lock_guard lock(s_scan_lock);
			s_first_scan_done = true;
			s_scan_cv.notify_all();
		}
		int taken_count = 0, pro_guitars = 0;
		for (int i = 0; i < max_devices; i++)
			taken_count += info(i).present;
		{
			std::lock_guard lock(s_slots_lock);
			for (const slot_state& s : s_slots)
				pro_guitars += s.info.present && s.pro_guitar;
		}
		ulog("first scan: %d device(s) taken as pads, %d Wii Pro Guitar receiver(s) for the MIDI Pro Adapter; looking again every 2 s while a slot is free",
			taken_count, pro_guitars);
		// The pads were set up without waiting for it to end: they are set up again for what it found.
		if (taken_count > 0 && s_wait_gave_up.load())
		{
			if (void (*cb)() = s_added_callback.load())
				cb();
		}
		unsigned rounds = 0;
		for (;;)
		{
			if (free_slot() < 0)
			{
				usleep(2000 * 1000);
				continue;
			}
			device d;
			bool found = poll_candidates(d, 2000); // (else a 2 s wait)
			if (!found)
			{
				// A device plugged in later gets a new node name; nodes already looked at are looked at again only after a while (a
				// device whose driver let go later, a re-plug at the same address).
				if (++rounds % 15 == 0)
					seen.clear();
				found = scan(d, seen, false);
			}
			// TB23: a Pro Guitar receiver needs no player (its adapter comes on sys_usbd's bus): the pads are not set up again for it.
			const bool pad = found && !pro_guitar_wanted(d);
			if (found && take(d) && pad)
			{
				if (void (*cb)() = s_added_callback.load())
					cb();
			}
		}
		return nullptr;
	}

	bool file_there(const std::string& path)
	{
		struct stat st;
		return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
	}
} // namespace

bool flag(const char* name)
{
	// Read once and kept (they are asked in every scan).
	static std::vector<std::string> s_on;
	std::lock_guard lock(s_flags_lock);
	if (!s_flags_read)
	{
		s_flags_read = true;
		const std::string& root = ps5::paths::root();
		// TB16.4: usbportal / nousbportal are the toy portals' (ps5_usb_portal.h). TB18.5: eyeprobe is the PS3 Eye probe's (ps5_eye_probe.h).
		// TB23: noproguitar keeps a Wii Pro Guitar receiver a regular guitar (ps5_usb_proguitar.h). usbbuzz / nousbbuzz are the Buzz! buzzers'
		// (ps5_usb_portal.h).
		for (const char* f : {"nousbpad", "usbguitar", "usbpad", "usbguitar-gh", "usbguitar-rb", "usbpadscan", "nousbd", "nougen", "usbportal", "nousbportal",
		                      "usbbuzz", "nousbbuzz", "eyeprobe", "noproguitar"})
		{
			for (const std::string& p : {root + "/flags/" + f, root + "/flags/" + f + ".txt", root + "/" + f, root + "/" + f + ".txt"})
			{
				if (file_there(p))
				{
					s_on.emplace_back(f);
					ulog("flag %s: on (%s)", f, p.c_str());
					break;
				}
			}
		}
	}
	return std::find(s_on.begin(), s_on.end(), name) != s_on.end();
}

void start(std::string_view serial, std::string_view title)
{
	if (s_started.exchange(true))
		return;
	s_guitar_game = is_guitar_game(serial, title);
	s_rock_band_game = is_rock_band_game(title);
	s_pro_guitar_game = proguitar::is_pro_guitar_game(serial, title);
	ulog("game %.*s \"%.*s\": %s", static_cast<int>(serial.size()), serial.data(), static_cast<int>(title.size()), title.data(),
		s_guitar_game ? (s_rock_band_game ? "a Rock Band game: the deep USB probes are on" : "a Guitar Hero game: the deep USB probes are on")
		              : "not a guitar game: only devices the kernel identifies are read (flag usbpadscan probes the others)");
	if (flag("nousbpad"))
	{
		ulog("off (flag nousbpad)");
		std::lock_guard lock(s_scan_lock);
		s_first_scan_done = true;
		s_scan_cv.notify_all();
		return;
	}
	if (!start_thread(scan_thread, nullptr))
	{
		std::lock_guard lock(s_scan_lock);
		s_first_scan_done = true;
		s_scan_cv.notify_all();
	}
}

void wait_first_scan(int ms)
{
	std::unique_lock lock(s_scan_lock);
	if (!s_scan_cv.wait_for(lock, std::chrono::milliseconds(ms), [] { return s_first_scan_done; }))
	{
		s_wait_gave_up = true;
		ulog("the first scan took longer than %d ms: the devices it finds get their pads when it is done", ms);
	}
}

bool guitar_game()
{
	return s_guitar_game.load();
}

device_info info(int slot)
{
	if (slot < 0 || slot >= max_devices)
		return {};
	std::lock_guard lock(s_slots_lock);
	// TB23: a Wii Pro Guitar receiver is the game's MIDI Pro Adapter, not a pad: its slot shows empty (no player, no regular guitar).
	if (s_slots[slot].pro_guitar)
		return {};
	return s_slots[slot].info;
}

bool read(int slot, common& out)
{
	if (slot < 0 || slot >= max_devices)
		return false;
	std::lock_guard lock(s_slots_lock);
	if (!s_slots[slot].info.present || !s_slots[slot].have_state || s_slots[slot].pro_guitar)
		return false;
	out = s_slots[slot].state;
	s_game_reads[slot].fetch_add(1, std::memory_order_relaxed);
	return true;
}

void set_device_added_callback(void (*callback)())
{
	s_added_callback = callback;
}

// ---- TB16.4: what the toy portals' reader shares (ps5_usb_access.h) ----------------------------------------------------------------

namespace access
{
	const usbd_lib* usbd()
	{
		return usbd_load() ? &s_usbd : nullptr;
	}

	void usbd_listed()
	{
		usbd_mark_done();
	}

	bool ugen_request(int fd, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len, uint16_t* actual)
	{
		return usb::ugen_request(fd, type, req, value, index, data, len, actual);
	}

	std::string hex(const uint8_t* p, size_t n, size_t max)
	{
		return usb::hex(p, n, max);
	}
}
} // namespace ps5::input::usb
