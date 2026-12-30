// PS5SX3 TB16.4 (AI-assisted): a real toy portal on the console's USB, for the game's sys_usbd (see ps5_usb_portal.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5/input/ps5_usb_portal.h"
#include "ps5/input/ps5_usb_access.h"
#include "ps5/input/ps5_usb_pad.h"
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
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <unistd.h>

namespace ps5::input::portal
{
namespace
{
	namespace acc = ps5::input::usb::access;
	constexpr const char* area = "USBPAD";
	constexpr int read_timeout_ms = 250;
	constexpr unsigned send_timeout_ms = 500;

	// A line once (the scan looks again every 4 s).
	[[gnu::format(printf, 1, 2)]] void plog_once(const char* fmt, ...)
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
			if (said.size() < 2048 && !said.insert(line).second)
				return;
		}
		ps5::log::info(area, "%s", line);
	}

	// Every time (the callers count).
	[[gnu::format(printf, 1, 2)]] void plog(const char* fmt, ...)
	{
		va_list ap;
		va_start(ap, fmt);
		ps5::log::vwrite(ps5::log::level::info, area, fmt, ap);
		va_end(ap);
	}

	// The devices taken (their keys: the node, "B.A" of the bus and address, "usbd VID:PID"), so a later scan does not take one again.
	// A key once for each device that has it: two Buzz! dongles share their IDs, and one unplugged must not free the other's.
	std::mutex s_taken_lock;
	std::multiset<std::string> s_taken;

	size_t taken_count(const std::string& key)
	{
		std::lock_guard lock(s_taken_lock);
		return s_taken.count(key);
	}

	bool taken(const std::string& key)
	{
		return taken_count(key) != 0;
	}

	enum class route_kind : uint8_t
	{
		uhid,
		ugen,
		usbd,
	};

	struct op
	{
		uint64_t ticket = 0;
		bool out_report = false; // an interrupt OUT report (else a control request)
		uint8_t type = 0, req = 0;
		uint16_t value = 0, index = 0, len = 0;
		std::vector<uint8_t> data;
	};

	struct outcome
	{
		bool ok = false;
		std::vector<uint8_t> in;
	};

	bool gone_errno(int e)
	{
		return e == ENXIO || e == ENODEV || e == EBADF;
	}

	class real_device final : public device
	{
	public:
		route_kind how = route_kind::uhid;
		int fd = -1;      // the uhid node, or the ugen control node
		int in_fd = -1;   // ugen: the interrupt IN endpoint's node (-1: USB_FS on the control node)
		int out_fd = -1;  // ugen: the interrupt OUT endpoint's node
		void* usbd = nullptr;
		const acc::usbd_lib* api = nullptr;
		std::vector<std::string> keys;

		~real_device() override
		{
			if (fs_open && fd >= 0)
			{
				usb_fs_close c = {};
				c.ep_index = 0;
				ioctl(fd, USB_FS_CLOSE, &c);
				usb_fs_uninit u = {};
				ioctl(fd, USB_FS_UNINIT, &u);
			}
			if (in_fd >= 0)
				::close(in_fd);
			if (out_fd >= 0)
				::close(out_fd);
			if (fd >= 0)
				::close(fd);
			if (usbd && api && api->close)
				api->close(usbd);
			std::lock_guard lock(s_taken_lock);
			for (const std::string& k : keys)
				if (const auto it = s_taken.find(k); it != s_taken.end())
					s_taken.erase(it);
			plog("%s: closed", name.c_str());
		}

		bool next_report(std::vector<uint8_t>& out) override
		{
			std::lock_guard lock(m_lock);
			return m_reports.pop(out);
		}

		uint64_t submit_control(uint8_t type, uint8_t req, uint16_t value, uint16_t index, const uint8_t* data, uint16_t len) override
		{
			op o;
			o.type = type;
			o.req = req;
			o.value = value;
			o.index = index;
			o.len = len;
			if (!(type & 0x80) && data && len)
				o.data.assign(data, data + len);
			return submit(std::move(o));
		}

		uint64_t submit_out(const uint8_t* data, size_t len) override
		{
			op o;
			o.out_report = true;
			if (data && len)
				o.data.assign(data, data + len);
			o.len = static_cast<uint16_t>(std::min<size_t>(len, 0xFFFF));
			return submit(std::move(o));
		}

		bool result(uint64_t ticket, bool& ok, std::vector<uint8_t>& in) override
		{
			std::lock_guard lock(m_lock);
			const auto it = m_done.find(ticket);
			if (it == m_done.end())
			{
				// A ticket of a device that went away is not sent any more.
				if (m_dead.load() && std::none_of(m_ops.begin(), m_ops.end(), [&](const op& o) { return o.ticket == ticket; }))
				{
					ok = false;
					in.clear();
					return true;
				}
				return false;
			}
			ok = it->second.ok;
			in = std::move(it->second.in);
			m_done.erase(it);
			return true;
		}

		bool gone() const override
		{
			return m_dead.load();
		}

		void close() override
		{
			m_stop = true;
			std::lock_guard lock(m_lock);
			m_cv.notify_all();
		}

		// ---- the reader ----

		void reader()
		{
			unsigned reports = 0, logged = 0;
			std::vector<uint8_t> last;
			if (how == route_kind::ugen && in_fd < 0 && !fs_setup())
			{
				plog("%s: USB_FS could not be set up: its reports are not read", name.c_str());
				mark_dead();
				return;
			}
			while (!m_stop.load())
			{
				uint8_t buf[256];
				const int n = read_report(buf, sizeof(buf));
				if (n < 0)
				{
					plog("%s: read failed (errno %d) after %u reports: the portal is gone", name.c_str(), errno, reports);
					mark_dead();
					return;
				}
				if (n == 0)
					continue;
				reports++;
				const bool changed = last.size() != static_cast<size_t>(n) || std::memcmp(last.data(), buf, static_cast<size_t>(n)) != 0;
				// The first reports, then the first 60 that differ from the one before (a figure placed or lifted, an answer).
				if (reports <= 6 || (changed && logged < 60))
				{
					logged += changed;
					plog("%s: report %u (%d bytes): %s", name.c_str(), reports, n, acc::hex(buf, static_cast<size_t>(n), 32).c_str());
				}
				if (changed)
					last.assign(buf, buf + n);
				size_t dropped = 0;
				{
					std::lock_guard lock(m_lock);
					dropped = m_reports.push(buf, static_cast<size_t>(n));
				}
				if (dropped && m_dropped_logged < 5)
				{
					m_dropped_logged++;
					plog("%s: the game reads slower than the portal sends: %zu old report(s) dropped", name.c_str(), dropped);
				}
			}
		}

		// ---- the sender ----

		void sender()
		{
			unsigned sent = 0;
			for (;;)
			{
				op o;
				{
					std::unique_lock lock(m_lock);
					m_cv.wait(lock, [&] { return m_stop.load() || !m_ops.empty(); });
					if (m_stop.load())
						return;
					o = std::move(m_ops.front());
					m_ops.pop_front();
				}
				outcome r;
				int err = 0;
				const char* how_sent = o.out_report ? send_out(o, err) : send_control(o, r, err);
				r.ok = how_sent != nullptr;
				sent++;
				if (!r.ok || sent <= 12)
				{
					if (o.out_report)
						plog("%s: OUT report %u (%u bytes) %s: %s", name.c_str(), sent, o.len, r.ok ? how_sent : "failed", acc::hex(o.data.data(), o.data.size(), 32).c_str());
					else
						plog("%s: control %u %02x %02x %04x %04x (%u bytes) %s%s%s", name.c_str(), sent, o.type, o.req, o.value, o.index, o.len,
							r.ok ? how_sent : "failed", (o.type & 0x80) ? "" : ": ", (o.type & 0x80) ? "" : acc::hex(o.data.data(), o.data.size(), 32).c_str());
					if (!r.ok && err)
						plog("%s:   errno / result %d", name.c_str(), err);
				}
				if (!r.ok && gone_errno(err))
				{
					plog("%s: the portal is gone (a send said so)", name.c_str());
					mark_dead();
				}
				std::lock_guard lock(m_lock);
				m_done[o.ticket] = std::move(r);
				// Results nobody asks for (sends done at once for the game) are not kept for ever.
				while (m_done.size() > 64)
					m_done.erase(m_done.begin());
			}
		}

	private:
		std::mutex m_lock;
		std::condition_variable m_cv;
		toys::report_queue m_reports{64};
		std::deque<op> m_ops;
		std::map<uint64_t, outcome> m_done;
		uint64_t m_next = 1;
		std::atomic<bool> m_stop{false};
		std::atomic<bool> m_dead{false};
		unsigned m_dropped_logged = 0;

		bool fs_open = false;
		usb_fs_endpoint fs_ep[1] = {};
		std::vector<uint8_t> fs_buf;
		void* fs_ptr = nullptr;
		uint32_t fs_len = 0;

		uint64_t submit(op&& o)
		{
			std::lock_guard lock(m_lock);
			if (m_dead.load() || m_stop.load())
				return 0;
			o.ticket = m_next++;
			const uint64_t t = o.ticket;
			m_ops.push_back(std::move(o));
			m_cv.notify_all();
			return t;
		}

		void mark_dead()
		{
			m_dead = true;
			std::lock_guard lock(m_lock);
			m_cv.notify_all();
		}

		bool fs_setup()
		{
			usb_fs_init in = {};
			in.pEndpoints = fs_ep;
			in.ep_index_max = 1;
			if (ioctl(fd, USB_FS_INIT, &in) != 0)
			{
				plog("%s: USB_FS_INIT: errno %d", name.c_str(), errno);
				return false;
			}
			usb_fs_open op_ = {};
			op_.max_bufsize = std::max<uint32_t>(eps.in_size, 64);
			op_.max_frames = 1;
			op_.ep_index = 0;
			op_.ep_no = eps.ep_in;
			if (ioctl(fd, USB_FS_OPEN, &op_) != 0)
			{
				plog("%s: USB_FS_OPEN endpoint %#x: errno %d", name.c_str(), eps.ep_in, errno);
				usb_fs_uninit u = {};
				ioctl(fd, USB_FS_UNINIT, &u);
				return false;
			}
			fs_open = true;
			fs_buf.assign(op_.max_bufsize, 0);
			return true;
		}

		// One report: > 0 its length, 0 nothing in the timeout, -1 the device is gone.
		int read_report(uint8_t* buf, size_t cap)
		{
			if (how == route_kind::uhid || (how == route_kind::ugen && in_fd >= 0))
			{
				const int rfd = how == route_kind::uhid ? fd : in_fd;
				pollfd p = {rfd, POLLIN, 0};
				const int pr = ::poll(&p, 1, read_timeout_ms);
				if (pr == 0)
					return 0;
				if (pr < 0)
					return errno == EINTR ? 0 : -1;
				if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
					return -1;
				const ssize_t n = ::read(rfd, buf, cap);
				if (n < 0)
					return (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) ? 0 : -1;
				return static_cast<int>(n);
			}
			if (how == route_kind::ugen)
			{
				fs_ptr = fs_buf.data();
				fs_len = static_cast<uint32_t>(fs_buf.size());
				fs_ep[0].ppBuffer = &fs_ptr;
				fs_ep[0].pLength = &fs_len;
				fs_ep[0].nFrames = 1;
				fs_ep[0].aFrames = 0;
				fs_ep[0].flags = USB_FS_FLAG_SINGLE_SHORT_OK | USB_FS_FLAG_MULTI_SHORT_OK;
				fs_ep[0].timeout = read_timeout_ms;
				fs_ep[0].status = 0;
				usb_fs_start st = {};
				st.ep_index = 0;
				if (ioctl(fd, USB_FS_START, &st) != 0)
					return -1;
				for (int tries = 0; tries < 4; tries++)
				{
					pollfd p = {fd, POLLIN | POLLOUT, 0};
					::poll(&p, 1, read_timeout_ms + 50);
					usb_fs_complete c = {};
					if (ioctl(fd, USB_FS_COMPLETE, &c) == 0)
					{
						if (fs_ep[0].status == 0)
						{
							const size_t n = std::min<size_t>(fs_len, cap);
							std::memcpy(buf, fs_buf.data(), n);
							return static_cast<int>(n);
						}
						return fs_ep[0].status == 20 /* USB_ERR_TIMEOUT */ ? 0 : -1;
					}
					if (errno != EBUSY)
						return -1;
				}
				usb_fs_stop sp = {};
				sp.ep_index = 0;
				ioctl(fd, USB_FS_STOP, &sp);
				return 0;
			}
			int done = 0;
			const int rc = api->interrupt_transfer(usbd, eps.ep_in, buf, static_cast<int>(std::min<size_t>(cap, eps.in_size ? eps.in_size : 64)), &done,
				read_timeout_ms);
			if (rc == 0)
				return done;
			if (rc == -7 /* LIBUSB_ERROR_TIMEOUT */)
				return done > 0 ? done : 0;
			errno = rc;
			return -1;
		}

		// A write on a non-blocking node: waits a little while the node is busy.
		static bool write_all(int wfd, const std::vector<uint8_t>& data, int& err)
		{
			for (int tries = 0; tries < 50; tries++)
			{
				const ssize_t n = ::write(wfd, data.data(), data.size());
				if (n >= 0)
					return true;
				err = errno;
				if (err != EAGAIN && err != EWOULDBLOCK && err != EINTR)
					return false;
				usleep(2000);
			}
			return false;
		}

		// The SET_REPORT of an output report sent as an interrupt OUT report (hidapi's write); nullptr when there is no way.
		const char* out_instead(const op& o, int& err)
		{
			if (!toys::output_report(o.type, o.req, o.value))
				return nullptr;
			op w = o;
			w.out_report = true;
			const char* r = send_out(w, err);
			return r ? "sent on the interrupt OUT endpoint instead" : nullptr;
		}

		const char* send_control(const op& o, outcome& r, int& err)
		{
			std::vector<uint8_t> data = o.data;
			if (o.type & 0x80)
				data.assign(o.len, 0);
			if (how == route_kind::uhid)
			{
				switch (toys::uhid_route(o.type, o.req))
				{
					case toys::uhid_op::set_report:
					{
						usb_gen_descriptor gd = {};
						gd.ugd_data = data.data();
						gd.ugd_maxlen = o.len;
						gd.ugd_report_type = static_cast<uint8_t>(o.value >> 8);
						if (ioctl(fd, USB_SET_REPORT, &gd) == 0)
							return "sent (USB_SET_REPORT)";
						err = errno;
						if (gone_errno(err))
							return nullptr;
						if (!data.empty() && write_all(fd, data, err))
							return "sent (write)";
						return nullptr;
					}
					case toys::uhid_op::get_report:
					{
						usb_gen_descriptor gd = {};
						gd.ugd_data = data.data();
						gd.ugd_maxlen = o.len;
						gd.ugd_report_type = static_cast<uint8_t>(o.value >> 8);
						if (ioctl(fd, USB_GET_REPORT, &gd) != 0)
						{
							err = errno;
							return nullptr;
						}
						r.in = std::move(data);
						return "answered (USB_GET_REPORT)";
					}
					case toys::uhid_op::skip:
						return "left to the HID driver";
					default:
						err = 0;
						return nullptr;
				}
			}
			if (how == route_kind::ugen)
			{
				uint16_t actual = 0;
				if (acc::ugen_request(fd, o.type, o.req, o.value, o.index, data.empty() ? nullptr : data.data(), o.len, &actual))
				{
					if (o.type & 0x80)
					{
						data.resize(std::min<size_t>(actual, data.size()));
						r.in = std::move(data);
					}
					return "sent (USB_DO_REQUEST)";
				}
				err = errno;
				if (gone_errno(err))
					return nullptr;
				return out_instead(o, err);
			}
			const int rc = api->control_transfer(usbd, o.type, o.req, o.value, o.index, data.empty() ? nullptr : data.data(), o.len, send_timeout_ms);
			if (rc >= 0)
			{
				if (o.type & 0x80)
				{
					data.resize(std::min<size_t>(static_cast<size_t>(rc), data.size()));
					r.in = std::move(data);
				}
				return "sent (sceUsbdControlTransfer)";
			}
			err = rc;
			if (rc == -4 /* LIBUSB_ERROR_NO_DEVICE */)
			{
				err = ENODEV;
				return nullptr;
			}
			return out_instead(o, err);
		}

		const char* send_out(const op& o, int& err)
		{
			if (how == route_kind::uhid)
				return write_all(fd, o.data, err) ? "sent (write)" : nullptr;
			if (how == route_kind::ugen)
			{
				if (out_fd >= 0)
					return write_all(out_fd, o.data, err) ? "sent (endpoint node)" : nullptr;
				std::vector<uint8_t> data = o.data;
				if (acc::ugen_request(fd, 0x21, toys::hid_set_report, 0x0200, eps.iface, data.empty() ? nullptr : data.data(),
					static_cast<uint16_t>(data.size()), nullptr))
					return "sent as SET_REPORT (no OUT endpoint node)";
				err = errno;
				return nullptr;
			}
			std::vector<uint8_t> data = o.data;
			if (eps.ep_out)
			{
				int done = 0;
				const int rc = api->interrupt_transfer(usbd, eps.ep_out, data.data(), static_cast<int>(data.size()), &done, send_timeout_ms);
				if (rc == 0)
					return "sent (sceUsbdInterruptTransfer)";
				err = rc == -4 ? ENODEV : rc;
				return nullptr;
			}
			const int rc = api->control_transfer(usbd, 0x21, toys::hid_set_report, 0x0200, eps.iface, data.data(), static_cast<uint16_t>(data.size()), send_timeout_ms);
			if (rc >= 0)
				return "sent as SET_REPORT (no OUT endpoint)";
			err = rc == -4 ? ENODEV : rc;
			return nullptr;
		}
	};

	struct thread_arg
	{
		std::shared_ptr<real_device> d;
		bool reader = false;
	};

	void* thread_main(void* p)
	{
		thread_arg* a = static_cast<thread_arg*>(p);
		if (a->reader)
			a->d->reader();
		else
			a->d->sender();
		delete a;
		return nullptr;
	}

	bool start_thread(const std::shared_ptr<real_device>& d, bool reader)
	{
		thread_arg* a = new thread_arg{d, reader};
		pthread_t t;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
		const int rc = pthread_create(&t, &attr, thread_main, a);
		pthread_attr_destroy(&attr);
		if (rc != 0)
		{
			plog("%s: pthread_create: %d", d->name.c_str(), rc);
			delete a;
			return false;
		}
		return true;
	}

	// The portal is taken: its keys, its threads, the line that says so.
	bool take(const std::shared_ptr<real_device>& d, std::vector<std::shared_ptr<device>>& out)
	{
		{
			std::lock_guard lock(s_taken_lock);
			for (const std::string& k : d->keys)
				s_taken.insert(k);
		}
		plog("taken: %s via %s: %04x:%04x \"%s\", a %s; interface %u, IN %#x (%u bytes), OUT %#x (%u bytes)%s", d->name.c_str(), d->route, d->vid,
			d->pid, d->product.c_str(), toys::name(d->k), d->eps.iface, d->eps.ep_in, d->eps.in_size, d->eps.ep_out, d->eps.out_size,
			d->eps.ok ? "" : " (the kind's usual endpoints: its configuration was not read)");
		if (!start_thread(d, true))
		{
			d->close();
			return false;
		}
		if (!start_thread(d, false))
		{
			d->close();
			return false;
		}
		out.push_back(d);
		return true;
	}

	std::vector<std::string> s_seen; // nodes that are not portals (or could not be told); looked at again after a while
	unsigned s_rounds = 0;
	std::mutex s_scan_lock;

	bool seen(const std::string& n)
	{
		return std::find(s_seen.begin(), s_seen.end(), n) != s_seen.end();
	}

	void list_dev(std::vector<std::string>& uhid, std::vector<std::string>& ugen)
	{
		if (DIR* dir = opendir("/dev"))
		{
			while (dirent* e = readdir(dir))
			{
				const std::string n = e->d_name;
				if (n.rfind("uhid", 0) == 0)
					uhid.push_back(n);
				else if (n.rfind("ugen", 0) == 0)
					ugen.push_back(n);
			}
			closedir(dir);
		}
		std::sort(uhid.begin(), uhid.end());
		std::sort(ugen.begin(), ugen.end());
	}

	std::string bus_key(unsigned bus, unsigned addr)
	{
		char k[32];
		std::snprintf(k, sizeof(k), "bus %u.%u", bus, addr);
		return k;
	}

	std::string id_key(uint16_t vid, uint16_t pid)
	{
		char k[32];
		std::snprintf(k, sizeof(k), "id %04x:%04x", vid, pid);
		return k;
	}

	void note_not_portal(const std::string& path, uint16_t vid, uint16_t pid, const std::string& product)
	{
		if (vid == toys::vid_activision && pid == toys::pid_sky_xbox_portal)
			plog_once("%s: %04x:%04x \"%s\": an Xbox 360 Skylanders portal: a PS3 game cannot use it (the PS3 / Wii portal is 1430:0150)",
				path.c_str(), vid, pid, product.c_str());
	}

	// ---- 1. uhid ----

	void scan_uhid(const std::string& node, std::vector<std::shared_ptr<device>>& out)
	{
		const std::string path = "/dev/" + node;
		const int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK);
		if (fd < 0)
		{
			// Busy: the pad reader may be looking at it this moment; the next scan tries again.
			if (errno != EBUSY)
				s_seen.push_back(node);
			plog_once("%s: open: errno %d", path.c_str(), errno);
			return;
		}
		usb_device_info di = {};
		if (ioctl(fd, USB_GET_DEVICEINFO, &di) != 0)
		{
			plog_once("%s: USB_GET_DEVICEINFO: errno %d: cannot tell what it is", path.c_str(), errno);
			s_seen.push_back(node);
			::close(fd);
			return;
		}
		const toys::kind k = toys::kind_of(di.udi_vendorNo, di.udi_productNo);
		if (k == toys::kind::none || taken(bus_key(di.udi_bus, di.udi_addr)))
		{
			note_not_portal(path, di.udi_vendorNo, di.udi_productNo, di.udi_product);
			s_seen.push_back(node);
			::close(fd);
			return;
		}
		auto d = std::make_shared<real_device>();
		d->how = route_kind::uhid;
		d->route = "uhid";
		d->fd = fd;
		d->k = k;
		d->vid = di.udi_vendorNo;
		d->pid = di.udi_productNo;
		d->product = di.udi_product;
		d->name = path;
		d->eps = toys::default_endpoints(k);
		d->keys = {node, bus_key(di.udi_bus, di.udi_addr), id_key(d->vid, d->pid)};
		take(d, out);
	}

	// ---- 2. ugen ----

	void scan_ugen(const std::string& node, std::vector<std::shared_ptr<device>>& out)
	{
		unsigned bus = 0, addr = 0;
		if (std::sscanf(node.c_str(), "ugen%u.%u", &bus, &addr) != 2)
		{
			s_seen.push_back(node);
			return;
		}
		if (taken(bus_key(bus, addr)))
			return;
		const std::string path = "/dev/" + node;
		const int fd = ::open(path.c_str(), O_RDWR);
		if (fd < 0)
		{
			plog_once("%s: open: errno %d", path.c_str(), errno);
			s_seen.push_back(node);
			return;
		}
		// The kernel's own copy of the IDs only: no request on the device's bus for a device that is not known to be a portal (on PS5SX2
		// one went to the USB drive a game loaded from, and its next read never came back).
		uint16_t vid = 0, pid = 0;
		std::string product;
		usb_device_info di = {};
		usb_device_descriptor dd = {};
		if (ioctl(fd, USB_GET_DEVICEINFO, &di) == 0)
		{
			vid = di.udi_vendorNo;
			pid = di.udi_productNo;
			product = di.udi_product;
		}
		else if (ioctl(fd, USB_GET_DEVICE_DESC, &dd) == 0)
		{
			vid = UGETW(dd.idVendor);
			pid = UGETW(dd.idProduct);
		}
		else
		{
			plog_once("%s: USB_GET_DEVICEINFO / USB_GET_DEVICE_DESC: errno %d: cannot tell what it is (libSceUsbd may)", path.c_str(), errno);
			s_seen.push_back(node);
			::close(fd);
			return;
		}
		const toys::kind k = toys::kind_of(vid, pid);
		if (k == toys::kind::none)
		{
			note_not_portal(path, vid, pid, product);
			s_seen.push_back(node);
			::close(fd);
			return;
		}
		// The configuration: the kernel's copy, else the device's own (it is a portal).
		std::vector<uint8_t> cfg(1024);
		size_t cfg_len = 0;
		usb_gen_descriptor gd = {};
		gd.ugd_data = cfg.data();
		gd.ugd_maxlen = static_cast<uint16_t>(cfg.size());
		gd.ugd_config_index = 0xFF; // USB_CURRENT_CONFIG_INDEX
		if (ioctl(fd, USB_GET_FULL_DESC, &gd) == 0)
			cfg_len = std::min<size_t>(gd.ugd_actlen, cfg.size());
		else
		{
			uint16_t actual = 0;
			if (acc::ugen_request(fd, 0x80, 0x06, 0x0200, 0, cfg.data(), static_cast<uint16_t>(cfg.size()), &actual))
				cfg_len = std::min<size_t>(actual, cfg.size());
		}
		auto d = std::make_shared<real_device>();
		d->how = route_kind::ugen;
		d->fd = fd;
		d->k = k;
		d->vid = vid;
		d->pid = pid;
		d->product = product;
		d->name = path;
		d->eps = toys::parse_endpoints(cfg.data(), cfg_len, k);
		// The interface's kernel driver lets go of it.
		int iface = d->eps.iface;
		if (ioctl(fd, USB_IFACE_DRIVER_ACTIVE, &iface) == 0)
		{
			iface = d->eps.iface;
			const int rc = ioctl(fd, USB_IFACE_DRIVER_DETACH, &iface);
			plog("%s: interface %u had a kernel driver: detach %s (errno %d)", path.c_str(), d->eps.iface, rc == 0 ? "done" : "failed", rc == 0 ? 0 : errno);
		}
		iface = d->eps.iface;
		ioctl(fd, USB_CLAIM_INTERFACE, &iface);
		char ep_path[64];
		std::snprintf(ep_path, sizeof(ep_path), "/dev/usb/%u.%u.%u", bus, addr, d->eps.ep_in & 0x0F);
		d->in_fd = ::open(ep_path, O_RDONLY | O_NONBLOCK);
		if (d->in_fd >= 0)
		{
			int one = 1;
			ioctl(d->in_fd, USB_SET_RX_SHORT_XFER, &one);
			d->route = "ugen endpoint nodes";
		}
		else
		{
			plog("%s: open: errno %d: its reports are read through USB_FS", ep_path, errno);
			d->route = "ugen USB_FS";
		}
		if (d->eps.ep_out)
		{
			std::snprintf(ep_path, sizeof(ep_path), "/dev/usb/%u.%u.%u", bus, addr, d->eps.ep_out & 0x0F);
			d->out_fd = ::open(ep_path, O_WRONLY | O_NONBLOCK);
			if (d->out_fd < 0)
				plog("%s: open for writing: errno %d: OUT reports go as SET_REPORT", ep_path, errno);
		}
		d->keys = {node, bus_key(bus, addr), id_key(vid, pid)};
		take(d, out);
	}

	// ---- 3. libSceUsbd ----

	void scan_usbd(std::vector<std::shared_ptr<device>>& out, bool first)
	{
		const acc::usbd_lib* api = acc::usbd();
		if (!api)
		{
			if (first)
				plog_once("libSceUsbd: not usable (see the [USBPAD] lines above): no portal through it");
			return;
		}
		void** list = nullptr;
		const long count = api->get_device_list(&list);
		acc::usbd_listed();
		if (count <= 0 || !list)
		{
			plog_once("libSceUsbd: %ld devices", count);
			return;
		}
		// How many Buzz! dongles of each ID are listed (two of them have the same one).
		std::map<std::string, size_t> buzz_listed;
		for (long i = 0; i < count; i++)
		{
			uint8_t dd[64] = {};
			if (api->get_device_descriptor(list[i], dd) < 0)
				continue;
			const uint16_t vid = static_cast<uint16_t>(dd[8] | (dd[9] << 8)), pid = static_cast<uint16_t>(dd[10] | (dd[11] << 8));
			if (toys::is_buzz_id(vid, pid))
				buzz_listed[id_key(vid, pid)]++;
		}
		for (long i = 0; i < count; i++)
		{
			uint8_t dd[64] = {};
			if (api->get_device_descriptor(list[i], dd) < 0)
				continue;
			const uint16_t vid = static_cast<uint16_t>(dd[8] | (dd[9] << 8)), pid = static_cast<uint16_t>(dd[10] | (dd[11] << 8));
			const toys::kind k = toys::kind_of(vid, pid);
			if (k == toys::kind::none)
			{
				note_not_portal("libSceUsbd", vid, pid, "");
				continue;
			}
			// One already taken through a node (or this one, earlier) has these IDs: libSceUsbd cannot say which device it is.
			if (taken(id_key(vid, pid)))
				continue;
			// Buzz!: a second dongle with the same IDs is taken too. Only while more are listed than are open here, and not the one whose
			// device an open handle holds (its place in the list changes when the other one is unplugged).
			char dev_key[48];
			std::snprintf(dev_key, sizeof(dev_key), "usbd device %p", list[i]);
			const std::string open_key = "usbd " + id_key(vid, pid);
			if (k == toys::kind::buzz && (taken_count(open_key) >= buzz_listed[id_key(vid, pid)] || taken(dev_key)))
				continue;
			void* h = nullptr;
			if (api->open(list[i], &h) < 0 || !h)
			{
				plog_once("libSceUsbd: %04x:%04x: open failed", vid, pid);
				continue;
			}
			unsigned char cfg[512] = {};
			const int cfg_len = api->control_transfer(h, 0x80, 0x06, 0x0200, 0, cfg, sizeof(cfg), send_timeout_ms);
			auto d = std::make_shared<real_device>();
			d->how = route_kind::usbd;
			d->route = "libSceUsbd";
			d->api = api;
			d->usbd = h;
			d->k = k;
			d->vid = vid;
			d->pid = pid;
			char n[48];
			std::snprintf(n, sizeof(n), "usbd %04x:%04x #%ld", vid, pid, i);
			d->name = n;
			d->eps = toys::parse_endpoints(cfg, cfg_len > 0 ? static_cast<size_t>(cfg_len) : 0, k);
			if (api->kernel_driver_active && api->detach_kernel_driver && api->kernel_driver_active(h, d->eps.iface) == 1)
				plog("%s: detach kernel driver: %d", d->name.c_str(), api->detach_kernel_driver(h, d->eps.iface));
			if (api->claim_interface)
			{
				const int rc = api->claim_interface(h, d->eps.iface);
				if (rc < 0)
					plog("%s: claim interface %u: %d (reading anyway)", d->name.c_str(), d->eps.iface, rc);
			}
			if (k == toys::kind::buzz)
				d->keys = {open_key, dev_key};
			else
				d->keys = {id_key(vid, pid), n};
			take(d, out);
		}
		api->free_device_list(list, 1);
	}
} // namespace

bool wanted(std::string_view serial, std::string_view title)
{
	const toys::kind k = toys::game_kind(title);
	bool on = k != toys::kind::none;
	const char* why = (k == toys::kind::buzz) ? "a Buzz! game" : (on ? "a toy game" : "not a toy/Buzz! game");
	if (k == toys::kind::buzz && usb::flag("nousbbuzz"))
	{
		on = false;
		why = "flag nousbbuzz";
	}
	else if (k != toys::kind::buzz && usb::flag("nousbportal"))
	{
		on = false;
		why = "flag nousbportal";
	}
	else if (!on && (usb::flag("usbbuzz") || usb::flag("usbportal")))
	{
		on = true;
		why = usb::flag("usbbuzz") ? "flag usbbuzz" : "flag usbportal";
	}
	plog_once("toy portals: game %.*s \"%.*s\": %s (%s)%s", static_cast<int>(serial.size()), serial.data(), static_cast<int>(title.size()), title.data(),
		on ? "real portals are looked for, the emulated ones are offered" : "no portal is looked for", why,
		k != toys::kind::none ? (std::string(", its portal: ") + toys::name(k)).c_str() : "");
	return on;
}

std::vector<std::shared_ptr<device>> find(bool first)
{
	std::lock_guard lock(s_scan_lock);
	std::vector<std::shared_ptr<device>> out;
	// Nodes looked at are looked at again after a minute (a portal plugged in where another device was).
	if (++s_rounds % 15 == 0)
		s_seen.clear();
	std::vector<std::string> uhid, ugen;
	list_dev(uhid, ugen);
	if (first)
	{
		std::string all;
		for (const std::string& n : uhid)
			all += " " + n;
		for (const std::string& n : ugen)
			all += " " + n;
		plog("toy portals: looking (USB nodes:%s)", all.empty() ? " none" : all.c_str());
	}
	for (const std::string& n : uhid)
		if (!seen(n) && !taken(n))
			scan_uhid(n, out);
	if (!usb::flag("nougen"))
		for (const std::string& n : ugen)
			if (!seen(n) && !taken(n))
				scan_ugen(n, out);
	scan_usbd(out, first);
	if (first && out.empty())
		plog("toy portals: none found now (one plugged in later is found within a few seconds)");
	return out;
}
} // namespace ps5::input::portal
