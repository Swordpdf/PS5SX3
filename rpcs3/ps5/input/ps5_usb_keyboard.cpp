// PS5SX3 friends (2026-11-22, AI-assisted): a USB keyboard for the friends page's keyboard (see ps5_usb_keyboard.h).
//
// The reader's thread, started the first time typing is wanted, has two routes:
//
//   1. The system IME library's keyboard calls (they type with the keyboard's own layout): libSceIme as a module of the process, or a
//      module that exports sceImeKeyboardOpen, or loaded from its paths; its calls by name, else by NID; then, while typing is wanted,
//      sceImeKeyboardOpen for the user that started the title and sceImeUpdate every 16 ms. The owner's 11.40 Pro (2026-11-22): the title
//      has no such module and sees none of the paths (0x80020002), so route 2.
//   2. The keyboard read directly, as ps5_usb_pad.cpp reads pads: while typing is wanted, the console's /dev/ugenB.A nodes are looked at
//      with what the kernel already knows of each device (its device descriptor, its configuration descriptor, the drivers of its
//      interfaces: nothing goes over the USB bus for that). A device with a boot keyboard interface (HID 3/1/1, which every USB keyboard
//      has) is taken: every one of its HID interfaces is let go by its kernel driver (the system gets nothing of it while PS5SX3 holds
//      it), each one's report descriptor is read, and the interfaces with keys in their reports are read through USB_FS on the control
//      node (2026-11-22: the owner's Logitech G515 TKL has three; with only its boot interface taken, most keys went missing). The keys
//      held on any of them are what ps5_usb_keyboard_core.h types (the US layout), and only while typing is wanted. The keyboard stays taken until it is unplugged or PS5SX3 closes (the
//      owner's Pro reset the whole keyboard when it was taken again after being given back: 2026-11-22), so the system gets its keys
//      again only after it is plugged in again. Nothing but a keyboard is ever opened for a transfer: on PS5SX2 a probe of other devices
//      once hung the USB drive a game loaded from (ps5_usb_pad.cpp).
//
// Nothing new is imported: libkernel's module calls, the user service's call, and the ioctls ps5_usb_pad.cpp makes already.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/input/ps5_usb_keyboard.h"
#include "ps5/input/ps5_usb_keyboard_core.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/input/ps5_pad_sce.h"
#include "ps5/input/ps5_usb_pad_decode.h"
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
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" {
int sceKernelLoadStartModule(const char* path, size_t args, const void* argp, uint32_t flags, void* opt, int* res);
int sceKernelDlsym(int handle, const char* symbol, void** addrp);
int sceKernelGetModuleList(int* handles, size_t count, size_t* actual);
int sceKernelGetModuleInfo(int handle, void* info);
}

namespace ps5::input::usb_keyboard
{
namespace
{
	using clock = std::chrono::steady_clock;
	constexpr const char* area = "USBKBD";

	std::atomic<bool> s_wanted{false};
	std::atomic<bool> s_started{false};
	std::atomic<bool> s_aborted{false};
	std::atomic<uint8_t> s_layout{0}; // kb_layout
	std::mutex s_mutex;
	std::vector<shelf::typed_key> s_keys; // (s_mutex)
	FILE* s_file = nullptr;               // logs/usb-keyboard.txt (the reader's thread only)

	// What came while the keyboard was open (the reader's thread only: route 1's handler runs inside sceImeUpdate on it).
	struct counts
	{
		unsigned keys = 0, text = 0, backspace = 0, enter = 0, escape = 0, other = 0;
	} s_counts;

	[[gnu::format(printf, 1, 2)]] void klog(const char* fmt, ...)
	{
		char line[1024];
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(line, sizeof(line), fmt, ap);
		va_end(ap);
		ps5::log::info(area, "%s", line);

		if (s_file)
		{
			std::fprintf(s_file, "[USBKBD] %s\n", line);
			std::fflush(s_file);
		}
	}

	bool flag_on(std::string_view name)
	{
		const std::string& root = ps5::paths::root();
		const std::string n(name);

		for (const std::string& p : {root + "/flags/" + n, root + "/flags/" + n + ".txt", root + "/" + n, root + "/" + n + ".txt"})
		{
			struct stat st;

			if (::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode))
			{
				return true;
			}
		}

		return false;
	}

	std::string marker_path()
	{
		return ps5::paths::logs_dir() + "usb-keyboard-marker.txt";
	}

	void mark(const std::string& what)
	{
		if (FILE* f = std::fopen(marker_path().c_str(), "wb"))
		{
			std::fprintf(f, "%s\n", what.c_str());
			std::fclose(f);
		}
	}

	std::string marker_text()
	{
		std::string text;

		if (FILE* f = std::fopen(marker_path().c_str(), "rb"))
		{
			char line[256] = {};

			if (std::fgets(line, sizeof(line), f))
			{
				text = line;
			}

			std::fclose(f);
		}

		while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
		{
			text.pop_back();
		}

		return text;
	}

	// The keys for the shelf (route 1's handler and route 2's reads), counted for the log.
	void push(shelf::typed_key key)
	{
		using kind = shelf::typed_key::kind;
		(key.type == kind::text ? s_counts.text : key.type == kind::backspace ? s_counts.backspace : key.type == kind::enter ? s_counts.enter :
			s_counts.escape)++;
		std::lock_guard lock(s_mutex);

		if (s_keys.size() < 256)
		{
			s_keys.push_back(std::move(key));
		}
	}

	void log_closed(const char* what, double seconds)
	{
		const counts& c = s_counts;
		klog("%s after %.0f s: %u key(s): %u character(s), %u Backspace, %u Enter, %u Esc, %u other", what, seconds, c.keys, c.text, c.backspace,
			c.enter, c.escape, c.other);
	}

	// ---- route 1: libSceIme --------------------------------------------------------------------------------------------------------

	// SceKernelModuleInfo as ps5_usb_pad.cpp reads it: its size, the name, then what is not used here.
	struct kernel_module_info
	{
		uint64_t size;
		char name[256];
		uint8_t rest[0x160 - 8 - 256];
	};
	static_assert(sizeof(kernel_module_info) == 0x160);

	struct loaded_module
	{
		int handle = -1;
		std::string name;
	};

	std::vector<loaded_module> list_modules()
	{
		int handles[256] = {};
		size_t count = 0;
		std::vector<loaded_module> out;

		if (sceKernelGetModuleList(handles, sizeof(handles) / sizeof(handles[0]), &count) != 0)
		{
			return out;
		}

		for (size_t i = 0; i < count && i < sizeof(handles) / sizeof(handles[0]); i++)
		{
			kernel_module_info mi{};
			mi.size = sizeof(mi);
			loaded_module m;
			m.handle = handles[i];

			if (sceKernelGetModuleInfo(handles[i], &mi) == 0)
			{
				mi.name[sizeof(mi.name) - 1] = 0;
				m.name = mi.name;
			}

			out.push_back(std::move(m));
		}

		return out;
	}

	int get_library(const std::vector<loaded_module>& list, std::string& how)
	{
		std::string names;

		for (const loaded_module& m : list)
		{
			names += (names.empty() ? "" : ", ") + (m.name.empty() ? std::string("(no name)") : m.name);

			if (ps5::input::usb::module_name_is(m.name, "libSceIme"))
			{
				how = "in the process already (" + m.name + ")";
				return m.handle;
			}
		}

		for (const loaded_module& m : list)
		{
			void* a = nullptr;

			if (sceKernelDlsym(m.handle, open_call.name, &a) == 0 && a)
			{
				how = "exported by " + m.name;
				return m.handle;
			}
		}

		klog("libSceIme: not among the process's %zu modules (%s), and none of them exports %s", list.size(), names.c_str(), open_call.name);

		static const char* const paths[] = {"/system/common/lib/libSceIme.sprx", "/system/priv/lib/libSceIme.sprx", "libSceIme.sprx"};

		for (const char* path : paths)
		{
			struct stat st;
			const bool seen = ::stat(path, &st) == 0;
			mark(std::string("started sceKernelLoadStartModule ") + path);
			int res = 0;
			errno = 0;
			const int m = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, &res);
			mark("done");
			klog("libSceIme: %s: %s; sceKernelLoadStartModule: %#x (errno %d, start result %d)", path, seen ? "visible to the title" : "not visible to the title",
				static_cast<unsigned>(m), errno, res);

			if (m >= 0)
			{
				how = std::string("loaded from ") + path;
				return m;
			}
		}

		return -1;
	}

	void* resolve(int module, const std::vector<loaded_module>& list, const symbol& s)
	{
		void* a = nullptr;
		const int by_name = sceKernelDlsym(module, s.name, &a);

		if (by_name == 0 && a)
		{
			return a;
		}

		a = nullptr;
		const int by_nid = sceKernelDlsym(module, s.nid, &a);

		if (by_nid == 0 && a)
		{
			klog("%s: found by NID %s (by name: %#x)", s.name, s.nid, static_cast<unsigned>(by_name));
			return a;
		}

		for (const loaded_module& m : list)
		{
			a = nullptr;

			if (m.handle != module && sceKernelDlsym(m.handle, s.name, &a) == 0 && a)
			{
				klog("%s: not in that module, but %s exports it", s.name, m.name.c_str());
				return a;
			}
		}

		klog("%s (NID %s): not found (by name %#x, by NID %#x)", s.name, s.nid, static_cast<unsigned>(by_name), static_cast<unsigned>(by_nid));
		return nullptr;
	}

	using open_fn = int32_t (*)(int32_t user, const keyboard_param* param);
	using close_fn = int32_t (*)(int32_t user);
	using update_fn = int32_t (*)(event_handler handler);

	struct ime_route
	{
		open_fn open = nullptr;
		close_fn close = nullptr;
		update_fn update = nullptr;
		int32_t user = -1;
		bool ok() const { return open && close && update; }
	};

	ime_route setup_ime()
	{
		ime_route r;
		const std::vector<loaded_module> list = list_modules();
		std::string how;
		const int module = get_library(list, how);

		if (module < 0)
		{
			klog("route 1, the system IME library: not for this title");
			return r;
		}

		klog("libSceIme: %s (handle %#x)", how.c_str(), static_cast<unsigned>(module));
		r.open = reinterpret_cast<open_fn>(resolve(module, list, open_call));
		r.close = reinterpret_cast<close_fn>(resolve(module, list, close_call));
		r.update = reinterpret_cast<update_fn>(resolve(module, list, update_call));

		if (!r.ok())
		{
			klog("route 1, the system IME library: its keyboard calls are not all there");
			return ime_route{};
		}

		const int32_t rc = sceUserServiceGetInitialUser(&r.user);
		klog("route 1, the system IME library: ready for user %d (sceUserServiceGetInitialUser %#x)", static_cast<int>(r.user), static_cast<unsigned>(rc));
		return r;
	}

	void on_event(void*, const ime_event* e)
	{
		if (!e)
		{
			return;
		}

		switch (e->id)
		{
		case event_key_down:
		case event_key_repeat:
			s_counts.keys++;

			if (std::optional<shelf::typed_key> key = key_of(e->keycode.keycode, e->keycode.character, e->keycode.status))
			{
				push(std::move(*key));
			}
			else
			{
				s_counts.other++;
			}

			return;
		case event_open: klog("the keyboard's keys come to the title now"); return;
		case event_connection: klog("a keyboard was plugged in"); return;
		case event_disconnection: klog("a keyboard was unplugged"); return;
		case event_abort:
			klog("the system took the keyboard's keys back");
			s_aborted = true;
			return;
		default: return;
		}
	}

	// ---- route 2: the keyboard read directly ------------------------------------------------------------------------------------------

	constexpr int max_ifaces = 4;

	// One of the keyboard's interfaces with keys in its reports (its report descriptor says where).
	struct raw_iface
	{
		hid_interface h;
		key_layout layout;
		std::bitset<256> held; // what its last report held
		unsigned reports = 0;
		std::vector<uint8_t> buf;
		void* ptr = nullptr;
		uint32_t len = 0;
	};

	struct raw_keyboard
	{
		int fd = -1;      // its ugen control node
		std::string node; // "ugen1.3"
		bool fs_open = false;
		usb_fs_endpoint fs_ep[max_ifaces] = {}; // (the kernel keeps its address while USB_FS is set up: this object does not move)
		raw_iface ifaces[max_ifaces];
		int count = 0;                 // the interfaces read
		std::vector<uint8_t> detached; // every HID interface its kernel driver let go of
		boot_state state;
		clock::time_point taken_at;
		std::string why_not; // the last read's failure (for the log)

		unsigned reports() const
		{
			unsigned n = 0;

			for (int i = 0; i < count; i++)
			{
				n += ifaces[i].reports;
			}

			return n;
		}
	};

	bool request(int fd, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len, uint16_t* actual)
	{
		usb_ctl_request r = {};
		r.ucr_data = data;
		r.ucr_flags = 0x0004; // USB_SHORT_XFER_OK
		r.ucr_request.bmRequestType = type;
		r.ucr_request.bRequest = req;
		r.ucr_request.wValue[0] = value & 0xFF;
		r.ucr_request.wValue[1] = value >> 8;
		r.ucr_request.wIndex[0] = index & 0xFF;
		r.ucr_request.wIndex[1] = index >> 8;
		r.ucr_request.wLength[0] = len & 0xFF;
		r.ucr_request.wLength[1] = len >> 8;

		if (ioctl(fd, USB_DO_REQUEST, &r) != 0)
		{
			return false;
		}

		if (actual)
		{
			*actual = r.ucr_actlen;
		}

		return true;
	}

	// The /dev/ugenB.A nodes, but the root hubs' (A 1).
	std::vector<std::string> ugen_nodes()
	{
		std::vector<std::string> out;

		if (DIR* d = ::opendir("/dev"))
		{
			while (const dirent* e = ::readdir(d))
			{
				unsigned bus = 0, addr = 0;

				if (std::sscanf(e->d_name, "ugen%u.%u", &bus, &addr) == 2 && addr > 1)
				{
					out.emplace_back(e->d_name);
				}
			}

			::closedir(d);
		}

		std::sort(out.begin(), out.end());
		return out;
	}

	// The kernel's name for the driver of interface `i` ("" for none, or when the console's kernel does not answer the call).
	std::string iface_driver(int fd, uint8_t i)
	{
#ifdef USB_GET_IFACE_DRIVER
		char name[64] = {};
		usb_gen_descriptor gd = {};
		gd.ugd_data = name;
		gd.ugd_maxlen = sizeof(name) - 1;
		gd.ugd_iface_index = i;

		if (ioctl(fd, USB_GET_IFACE_DRIVER, &gd) == 0)
		{
			return name;
		}
#endif
		return {};
	}

	std::set<std::string> s_logged;   // the nodes whose look was logged in this run (a scan comes every second while typing waits for one)
	std::set<std::string> s_not_kbd;  // the nodes found to be no keyboard: not opened again in this run (a new device gets a new node)

	constexpr uint16_t transfer_timeout_ms = 2000; // (a read waits this long on its own; the loop does not wait on it)

	// A read queued on interface `i`'s endpoint.
	bool start_read(raw_keyboard& kb, int i)
	{
		raw_iface& f = kb.ifaces[i];
		f.ptr = f.buf.data();
		f.len = static_cast<uint32_t>(f.buf.size());
		usb_fs_endpoint& e = kb.fs_ep[i];
		e.ppBuffer = &f.ptr;
		e.pLength = &f.len;
		e.nFrames = 1;
		e.aFrames = 0;
		e.flags = USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK;
		e.timeout = transfer_timeout_ms;
		e.status = 0;
		usb_fs_start st = {};
		st.ep_index = static_cast<uint8_t>(i);

		if (ioctl(kb.fd, USB_FS_START, &st) != 0)
		{
			kb.why_not = "interface " + std::to_string(f.h.iface) + ": USB_FS_START: errno " + std::to_string(errno);
			return false;
		}

		return true;
	}

	// Looks at each device as the kernel knows it, and takes the first USB keyboard: every one of its HID interfaces (2026-11-22: with only
	// the boot interface taken, the owner's Logitech G515 TKL lost most keys and then sent none: its other interfaces stayed the system's),
	// and the ones whose report descriptors have keys are read, in the report protocol. False: none (or none could be taken).
	bool find_and_take(raw_keyboard& kb)
	{
		for (const std::string& node : ugen_nodes())
		{
			if (s_not_kbd.count(node))
			{
				continue;
			}

			const bool say = s_logged.insert(node).second;
			const std::string path = "/dev/" + node;
			const int fd = ::open(path.c_str(), O_RDWR);

			if (fd < 0)
			{
				if (say)
				{
					klog("%s: open: errno %d", path.c_str(), errno);
				}

				continue;
			}

			usb_device_descriptor dd = {};

			if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) != 0)
			{
				if (say)
				{
					klog("%s: USB_GET_DEVICE_DESC: errno %d: left alone", path.c_str(), errno);
				}

				::close(fd);
				continue;
			}

			const uint8_t* dv = reinterpret_cast<const uint8_t*>(&dd);
			const uint8_t cls = dv[4];
			const uint16_t vid = static_cast<uint16_t>(dv[8] | (dv[9] << 8));
			const uint16_t pid = static_cast<uint16_t>(dv[10] | (dv[11] << 8));

			// hubs, drives, radios, audio and video devices, Sony's own (the system's controllers, the camera): never more than this
			if (cls == 0x09 || cls == 0x08 || cls == 0xE0 || cls == 0x01 || cls == 0x0E || vid == 0x054C)
			{
				if (say)
				{
					klog("%s: %04x:%04x, class %#x: not a keyboard: left alone", path.c_str(), vid, pid, cls);
				}

				s_not_kbd.insert(node);
				::close(fd);
				continue;
			}

			// Its configuration as the kernel keeps it, and its interfaces' drivers: nothing goes to the device for these.
			std::vector<uint8_t> cfg(1024);
			usb_gen_descriptor gd = {};
			gd.ugd_data = cfg.data();
			gd.ugd_maxlen = static_cast<uint16_t>(cfg.size());
			gd.ugd_config_index = 0xFF; // the active configuration
			const int r_full = ioctl(fd, USB_GET_FULL_DESC, &gd);
			const int full_errno = r_full == 0 ? 0 : errno;
			size_t cfg_len = r_full == 0 ? std::min<size_t>(gd.ugd_actlen, cfg.size()) : 0;
			std::string drivers;
			bool kbd_driver = false;

			for (uint8_t i = 0; i < 4; i++)
			{
				if (const std::string name = iface_driver(fd, i); !name.empty())
				{
					drivers += (drivers.empty() ? "" : ", ") + std::to_string(i) + "=" + name;
					kbd_driver = kbd_driver || name.find("kbd") != std::string::npos;
				}
			}

			boot_keyboard k = cfg_len ? find_boot_keyboard(cfg.data(), cfg_len) : boot_keyboard{};
			bool asked = false;

			// No configuration from the kernel, but an interface's driver is a keyboard's: then (a keyboard only) the device is asked for it.
			if (!k.ok && cfg_len == 0 && kbd_driver)
			{
				uint16_t got = 0;
				asked = request(fd, 0x80, 0x06, 0x0200, 0, cfg.data(), static_cast<uint16_t>(cfg.size()), &got);
				cfg_len = asked ? std::min<size_t>(got, cfg.size()) : 0;
				k = cfg_len ? find_boot_keyboard(cfg.data(), cfg_len) : boot_keyboard{};
			}

			if (say || k.ok)
			{
				klog("%s: %04x:%04x, class %#x: configuration %s (%zu bytes), interface drivers: %s: %s", path.c_str(), vid, pid, cls,
					r_full == 0 ? "from the kernel" : asked ? "asked of the device (the kernel's call: errno shown)" : "not known", cfg_len,
					drivers.empty() ? "none known" : drivers.c_str(), k.ok ? "a USB keyboard" : "no keyboard interface: left alone");

				if (r_full != 0 && say)
				{
					klog("%s: USB_GET_FULL_DESC: errno %d", path.c_str(), full_errno);
				}
			}

			if (!k.ok)
			{
				if (cfg_len)
				{
					s_not_kbd.insert(node); // (its interfaces are known, and none is a keyboard's)
				}

				::close(fd);
				continue;
			}

			// Taken: every HID interface's kernel driver lets go of it (the system gets nothing of the keyboard while PS5SX3 holds it), then
			// each one's report descriptor; the ones with keys are read (the report protocol, a report only on a change).
			mark("started taking " + node);
			kb.count = 0;
			kb.detached.clear();
			const std::vector<hid_interface> all = hid_interfaces(cfg.data(), cfg_len);
			std::string described;

			for (const hid_interface& h : all)
			{
				int iface = h.iface;
				std::string driver = "no kernel driver";

				if (ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &iface) == 0)
				{
					iface = h.iface;
					const int rc = ioctl(fd, USB_IFACE_DRIVER_DETACH, &iface);
					driver = rc == 0 ? "its driver let go" : "its driver did not let go (errno " + std::to_string(errno) + ")";
				}

				iface = h.iface;
				ioctl(fd, USB_CLAIM_INTERFACE, &iface);
				kb.detached.push_back(h.iface);
				std::vector<uint8_t> rd(std::clamp<size_t>(h.report_desc_len ? h.report_desc_len : 512, 64, 4096), 0);
				uint16_t got = 0;
				const bool have_rd = request(fd, 0x81, 0x06, 0x2200, h.iface, rd.data(), static_cast<uint16_t>(rd.size()), &got);
				const key_layout l = have_rd ? parse_keyboard(rd.data(), std::min<size_t>(got, rd.size())) : key_layout{};
				const bool read_it = l.ok() && kb.count < max_ifaces;
				char b[256];
				std::snprintf(b, sizeof(b), "%sinterface %u (3/%u/%u, endpoint %#x, %s, report descriptor %s %u bytes): %s%s", described.empty() ? "" : "; ",
					h.iface, h.subclass, h.protocol, h.ep_in, driver.c_str(), have_rd ? "of" : "not read,", have_rd ? got : 0, describe(l).c_str(),
					read_it ? ": read" : "");
				described += b;

				if (read_it)
				{
					if (h.subclass == 1)
					{
						request(fd, 0x21, 0x0B, 1, h.iface, nullptr, 0, nullptr); // SET_PROTOCOL: report (its reports follow its descriptor)
					}

					request(fd, 0x21, 0x0A, 0, h.iface, nullptr, 0, nullptr); // SET_IDLE: a report only on a change
					raw_iface& f = kb.ifaces[kb.count++];
					f = raw_iface{};
					f.h = h;
					f.layout = l;
					f.buf.assign(std::max<uint16_t>(h.max_packet, 8), 0);
				}
			}

			klog("%s: %s", path.c_str(), described.c_str());

			if (kb.count == 0)
			{
				klog("%s: no interface with keys: not read", path.c_str());
				mark("done");
				::close(fd);
				continue;
			}

			usb_fs_init in = {};
			in.pEndpoints = kb.fs_ep;
			in.ep_index_max = static_cast<uint8_t>(kb.count);

			if (ioctl(fd, USB_FS_INIT, &in) != 0)
			{
				klog("%s: USB_FS_INIT: errno %d: the keyboard cannot be read", path.c_str(), errno);
				mark("done");
				::close(fd);
				continue;
			}

			bool opened = true;

			for (int i = 0; i < kb.count && opened; i++)
			{
				usb_fs_open op = {};
				op.max_bufsize = static_cast<uint32_t>(kb.ifaces[i].buf.size());
				op.max_frames = 1;
				op.ep_index = static_cast<uint8_t>(i);
				op.ep_no = kb.ifaces[i].h.ep_in;

				if (ioctl(fd, USB_FS_OPEN, &op) != 0)
				{
					klog("%s: USB_FS_OPEN endpoint %#x: errno %d: the keyboard cannot be read", path.c_str(), kb.ifaces[i].h.ep_in, errno);
					opened = false;
				}
			}

			if (!opened)
			{
				usb_fs_uninit u = {};
				ioctl(fd, USB_FS_UNINIT, &u);
				mark("done");
				::close(fd);
				continue;
			}

			kb.fd = fd;
			kb.node = node;
			kb.fs_open = true;
			kb.state = {};
			kb.why_not.clear();
			kb.taken_at = clock::now();

			for (int i = 0; i < kb.count; i++)
			{
				start_read(kb, i);
			}

			mark("done");
			klog("%s: taken for typing: %d interface(s) read, %zu let go by the system", path.c_str(), kb.count, kb.detached.size());
			return true;
		}

		return false;
	}

	// Waits up to `wait_ms` for reports and hands each one to on_report(i, data, n) (i: the interface read); a read is queued again at once.
	// The number of reports, or -1 when the keyboard is gone.
	template <typename F>
	int pump(raw_keyboard& kb, int wait_ms, F&& on_report)
	{
		pollfd p = {kb.fd, POLLIN | POLLOUT, 0};
		::poll(&p, 1, wait_ms);
		int got = 0;

		while (true)
		{
			usb_fs_complete c = {};

			if (ioctl(kb.fd, USB_FS_COMPLETE, &c) != 0)
			{
				if (errno == EBUSY)
				{
					return got;
				}

				kb.why_not = "USB_FS_COMPLETE: errno " + std::to_string(errno);
				return -1;
			}

			const int i = c.ep_index;

			if (i < 0 || i >= kb.count)
			{
				continue;
			}

			raw_iface& f = kb.ifaces[i];
			const uint16_t status = kb.fs_ep[i].status;

			if (status == 0)
			{
				f.reports++;
				on_report(i, f.buf.data(), std::min<size_t>(f.len, f.buf.size()));
				got++;
			}
			else if (status != 20 /* USB_ERR_TIMEOUT: nothing came, the read goes on */)
			{
				kb.why_not = "interface " + std::to_string(f.h.iface) + ": transfer status " + std::to_string(status);
				return -1;
			}

			if (!start_read(kb, i))
			{
				return -1;
			}
		}
	}

	// Let go (the keyboard was unplugged or stopped answering): USB_FS closed, the interfaces given up. (2026-11-22: it is not enumerated
	// again when typing ends: on the owner's Pro the system reset the whole keyboard when it was taken again after that. It stays PS5SX3's
	// until it is unplugged or PS5SX3 closes.)
	void release(raw_keyboard& kb, const char* why)
	{
		if (kb.fd < 0)
		{
			return;
		}

		if (kb.fs_open)
		{
			for (int i = 0; i < kb.count; i++)
			{
				usb_fs_stop sp = {};
				sp.ep_index = static_cast<uint8_t>(i);
				ioctl(kb.fd, USB_FS_STOP, &sp);
				usb_fs_close c = {};
				c.ep_index = static_cast<uint8_t>(i);
				ioctl(kb.fd, USB_FS_CLOSE, &c);
			}

			usb_fs_uninit u = {};
			ioctl(kb.fd, USB_FS_UNINIT, &u);
		}

		for (const uint8_t i : kb.detached)
		{
			int iface = i;
			ioctl(kb.fd, USB_RELEASE_INTERFACE, &iface);
		}

		std::string per;

		for (int i = 0; i < kb.count; i++)
		{
			per += (per.empty() ? "" : ", ") + std::string("interface ") + std::to_string(kb.ifaces[i].h.iface) + " " +
				std::to_string(kb.ifaces[i].reports);
		}

		klog("/dev/%s: let go (%s%s%s) after %.0f s: report(s) %s; %u of them a change, %u key(s) down", kb.node.c_str(), why,
			kb.why_not.empty() ? "" : ": ", kb.why_not.c_str(), std::chrono::duration<double>(clock::now() - kb.taken_at).count(), per.c_str(),
			kb.state.changes, kb.state.downs);
		::close(kb.fd);
		kb.fd = -1;
		kb.fs_open = false;
		kb.count = 0;
		kb.detached.clear();
		kb.node.clear();
	}

	raw_keyboard s_kb; // route 2's keyboard (the reader's thread only; static: USB_FS keeps the address of its endpoint table)

	void* reader_thread(void*)
	{
		s_file = std::fopen((ps5::paths::logs_dir() + "usb-keyboard.txt").c_str(), "wb");

		if (const std::string m = marker_text(); m.rfind("started", 0) == 0)
		{
			klog("skipped: the last run stopped at \"%s\" (delete logs/usb-keyboard-marker.txt to try again)", m.c_str());
			return nullptr;
		}

		const ime_route ime = setup_ime();

		if (!ime.ok())
		{
			klog("route 2: the keyboard read directly (the console's USB nodes, the US layout), on Messages and while the friends page's keyboard is open");
		}

		bool ime_open = false, first_update = true;
		int ime_failures = 0;
		int32_t last_update_rc = 0;
		auto opened_at = clock::now();
		auto next_scan = clock::now();
		auto repeat_at = clock::now();
		auto typing_since = clock::now();
		bool told_none = false;
		bool was_wanted = false;
		int failed_takes = 0;

		while (true)
		{
			const bool wanted = s_wanted.load();
			const auto now = clock::now();

			if (!wanted)
			{
				std::lock_guard lock(s_mutex);
				s_keys.clear();
			}

			// ---- route 1
			if (ime.ok())
			{
				if (wanted && !ime_open && ime_failures < 3)
				{
					keyboard_param p{};
					p.handler = on_event;
					mark("started sceImeKeyboardOpen");
					const int32_t rc = ime.open(ime.user, &p);
					mark("done");
					klog("sceImeKeyboardOpen(user %d): %#x%s", static_cast<int>(ime.user), static_cast<unsigned>(rc),
						rc < 0 && ++ime_failures >= 3 ? " (third refusal: not asked again in this run)" : "");

					if (rc >= 0)
					{
						ime_open = true;
						s_aborted = false;
						s_counts = {};
						opened_at = now;
					}
				}

				if (ime_open)
				{
					const int32_t rc = ime.update(on_event);

					if (first_update || rc != last_update_rc)
					{
						klog("sceImeUpdate: %#x%s", static_cast<unsigned>(rc), first_update ? " (the first)" : " now");
						first_update = false;
					}

					last_update_rc = rc;
				}

				if (ime_open && (!wanted || s_aborted))
				{
					const int32_t rc = ime.close(ime.user);
					klog("sceImeKeyboardClose: %#x", static_cast<unsigned>(rc));
					log_closed("closed", std::chrono::duration<double>(now - opened_at).count());
					ime_open = false;
				}

				usleep(ime_open ? 16000 : 100000);
				continue;
			}

			// ---- route 2: the keyboard is taken the first time typing is wanted and kept (its keys count only while typing is wanted)
			if (wanted != was_wanted)
			{
				if (wanted)
				{
					s_counts = {};
					typing_since = now;
				}
				else if (s_kb.fd >= 0)
				{
					log_closed("typing ended", std::chrono::duration<double>(now - typing_since).count());
				}

				was_wanted = wanted;
			}

			if (wanted && s_kb.fd < 0 && now >= next_scan && failed_takes < 3)
			{
				if (!find_and_take(s_kb))
				{
					next_scan = now + std::chrono::seconds(1);

					if (!told_none)
					{
						klog("no USB keyboard to take (looked again every second while Messages or the keyboard on the screen is open)");
						told_none = true;
					}
				}
				else
				{
					told_none = false;
				}
			}
			else if (failed_takes >= 3 && now >= next_scan)
			{
				failed_takes = 0; // (half a minute after the third take that read nothing: once more)
			}

			if (s_kb.fd >= 0)
			{
				const uint8_t repeating = s_kb.state.repeat;
				std::vector<shelf::typed_key> keys;
				const int got = pump(s_kb, 30, [&](int i, const uint8_t* r, size_t n)
				{
					raw_iface& f = s_kb.ifaces[i];

					if (f.reports == 1)
					{
						klog("/dev/%s: interface %u: the first report: %zu bytes", s_kb.node.c_str(), f.h.iface, n);
					}

					std::bitset<256> held;

					if (!decode_keys(f.layout, r, n, held))
					{
						return; // (a report of another kind: media keys, the keyboard's own)
					}

					f.held = held;
					s_kb.state.layout = static_cast<kb_layout>(s_layout.load());
					std::bitset<256> all;

					for (int k = 0; k < s_kb.count; k++)
					{
						all |= s_kb.ifaces[k].held;
					}

					for (shelf::typed_key& t : held_keys(s_kb.state, 0, all))
					{
						keys.push_back(std::move(t));
					}
				});

				if (got < 0)
				{
					// A take that read nothing at all: the next one waits longer, and after the third such the keyboard is left for half a
					// minute (2026-11-22: no more going round once a second).
					const bool nothing = s_kb.reports() == 0;

					if (wanted)
					{
						log_closed("typing", std::chrono::duration<double>(clock::now() - typing_since).count());
					}

					release(s_kb, "it was unplugged or stopped answering");
					failed_takes = nothing ? failed_takes + 1 : 0;
					next_scan = clock::now() + std::chrono::seconds(failed_takes >= 3 ? 30 : nothing ? 3 : 1);

					if (failed_takes >= 3)
					{
						klog("three takes in a row read nothing: the keyboard is left alone for half a minute");
					}

					continue;
				}

				if (wanted)
				{
					s_counts.keys += static_cast<unsigned>(keys.size());

					for (shelf::typed_key& k : keys)
					{
						push(std::move(k));
					}
				}

				if (s_kb.state.repeat && s_kb.state.repeat != repeating)
				{
					repeat_at = clock::now() + std::chrono::milliseconds(repeat_delay_ms);
				}
				else if (s_kb.state.repeat && clock::now() >= repeat_at)
				{
					// (the repeats the wait held back, together)
					const int due = repeats_due(static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - repeat_at).count()));

					for (int i = 0; i < due && wanted; i++)
					{
						if (std::optional<shelf::typed_key> k = repeat_key(s_kb.state))
						{
							push(std::move(*k));
						}
					}

					repeat_at += std::chrono::milliseconds(repeat_every_ms * due);
				}

				continue; // (the wait for reports is 30 ms)
			}

			usleep(wanted ? 50000 : 100000);
		}

		return nullptr;
	}
}

void want(bool typing)
{
	s_wanted = typing;

	if (!typing || s_started.exchange(true))
	{
		return;
	}

	if (flag_on("nousbkbd"))
	{
		ps5::log::info(area, "flag nousbkbd: a USB keyboard does not type on the friends page");
		return;
	}

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 256 * 1024);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_t thread;
	const int rc = pthread_create(&thread, &attr, reader_thread, nullptr);
	pthread_attr_destroy(&attr);

	if (rc != 0)
	{
		ps5::log::warning(area, "no thread for the USB keyboard (pthread_create %d)", rc);
	}
}

void set_layout(kb_layout layout)
{
	if (s_layout.exchange(static_cast<uint8_t>(layout)) != static_cast<uint8_t>(layout) && s_started)
	{
		ps5::log::info(area, "the layout: %s", layout_name(layout));
	}
}

std::vector<shelf::typed_key> take()
{
	std::lock_guard lock(s_mutex);
	std::vector<shelf::typed_key> out = std::move(s_keys);
	s_keys.clear();
	return out;
}
} // namespace ps5::input::usb_keyboard
