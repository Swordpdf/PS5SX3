// PS5SX3 TB16.4 (AI-assisted): a real toy portal as one of sys_usbd's devices (see ps5_usbd_portal.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/input/ps5_usbd_portal.h"
#include "ps5/input/ps5_usb_access.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/Cell/lv2/sys_usbd.h"
#include "Emu/Io/Skylander.h"
#include "Emu/Io/Infinity.h"
#include "Emu/Io/Dimensions.h"
#include "Emu/Io/Buzz.h"

#include <algorithm>
#include <cstring>

namespace
{
	constexpr const char* area = "SKY";
	constexpr u64 never = umax;
	constexpr u64 control_in_timeout_us = 2'000'000;
}

usb_device_ps5_portal::usb_device_ps5_portal(std::shared_ptr<ps5::input::portal::device> dev, const std::array<u8, 7>& location)
	: usb_device_emulated(location)
	, m_dev(std::move(dev))
{
	using ps5::input::toys::kind;

	// The emulated portal's descriptors (the real one's): made by its class, taken from it.
	switch (m_dev->k)
	{
	case kind::infinity: device = usb_device_infinity(location).device; break;
	case kind::dimensions: device = usb_device_dimensions(location).device; break;
	case kind::buzz:
		device = usb_device_buzz(0, 3, location).device;
		device._device.idVendor = m_dev->vid;
		device._device.idProduct = m_dev->pid;
		add_string(!m_dev->product.empty() ? m_dev->product : "Logitech Buzz(tm) Controller V1");
		add_string("Logitech");
		break;
	default: device = usb_device_skylander(location).device; break;
	}

	ps5::log::info(area, "real portal %s (%04x:%04x \"%s\", via %s) passed through to the game as its %s", m_dev->name.c_str(), m_dev->vid, m_dev->pid,
		m_dev->product.c_str(), m_dev->route, ps5::input::toys::name(m_dev->k));
}

usb_device_ps5_portal::~usb_device_ps5_portal()
{
	m_dev->close();
	ps5::log::info(area, "real portal %s: off the bus (%llu commands from the game, %llu reports to it)", m_dev->name.c_str(),
		static_cast<unsigned long long>(m_cmds), static_cast<unsigned long long>(m_reports));
}

bool usb_device_ps5_portal::gone() const
{
	return m_dev->gone();
}

ps5::input::toys::kind usb_device_ps5_portal::kind() const
{
	return m_dev->k;
}

const std::string& usb_device_ps5_portal::name() const
{
	return m_dev->name;
}

void usb_device_ps5_portal::finish(const waiting& w, s32 result, u32 count)
{
	w.t->expected_result = result;
	w.t->expected_count = count;
	w.t->expected_time = 0; // done: sys_usbd's thread completes it now
}

void usb_device_ps5_portal::control_transfer(u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, u32 buf_size, u8* buf, UsbTransfer* transfer)
{
	namespace toys = ps5::input::toys;

	const toys::control what = toys::control_kind(bmRequestType);

	if (what == toys::control::local)
	{
		usb_device_emulated::control_transfer(bmRequestType, bRequest, wValue, wIndex, wLength, buf_size, buf, transfer);
		return;
	}

	// The data stage: wLength bytes (no more than the game's buffer).
	const u16 len = static_cast<u16>(std::min<u32>(buf ? buf_size : 0, wLength ? wLength : buf_size));
	transfer->fake = true;

	if (what == toys::control::forward_out)
	{
		const u64 ticket = m_dev->submit_control(bmRequestType, bRequest, wValue, wIndex, buf, len);
		transfer->expected_count = len;
		transfer->expected_result = ticket ? HC_CC_NOERR : EHCI_CC_HALTED;
		transfer->expected_time = get_timestamp() + 100; // as the emulated portal: control transfers are fast

		std::lock_guard lock(m_lock);
		m_cmds++;

		if (m_cmds_logged < 40)
		{
			m_cmds_logged++;
			const char cmd = toys::sky_command(bmRequestType, bRequest, buf, len);
			ps5::log::info(area, "game -> portal %llu: %02x %02x %04x %04x%s%c%s %s%s", static_cast<unsigned long long>(m_cmds), bmRequestType, bRequest, wValue, wIndex,
				cmd ? " '" : "", cmd ? cmd : ' ', cmd ? "'" : "", ps5::input::usb::access::hex(buf, len, 32).c_str(), ticket ? "" : " (the portal is gone)");
		}

		return;
	}

	// Data back: the transfer waits for the device's answer.
	const u64 ticket = m_dev->submit_control(bmRequestType, bRequest, wValue, wIndex, nullptr, len);
	transfer->expected_count = 0;
	transfer->expected_result = HC_CC_NOERR;
	transfer->expected_time = never;

	std::lock_guard lock(m_lock);
	waiting w{transfer, buf, len, ticket, get_timestamp()};

	if (!ticket)
	{
		finish(w, EHCI_CC_HALTED, 0);
		return;
	}

	ps5::log::info(area, "game -> portal: request %02x %02x %04x %04x for %u bytes", bmRequestType, bRequest, wValue, wIndex, len);
	m_ctl.push_back(w);
}

void usb_device_ps5_portal::interrupt_transfer(u32 buf_size, u8* buf, u32 endpoint, UsbTransfer* transfer)
{
	transfer->fake = true;

	if (!(endpoint & 0x80))
	{
		const u64 ticket = m_dev->submit_out(buf, buf_size);
		transfer->expected_count = buf_size;
		transfer->expected_result = ticket ? HC_CC_NOERR : EHCI_CC_HALTED;
		transfer->expected_time = get_timestamp() + 1000;

		std::lock_guard lock(m_lock);
		m_cmds++;

		if (m_cmds_logged < 40)
		{
			m_cmds_logged++;
			ps5::log::info(area, "game -> portal %llu: OUT %#x: %s%s", static_cast<unsigned long long>(m_cmds), endpoint, ps5::input::usb::access::hex(buf, buf_size, 32).c_str(),
				ticket ? "" : " (the portal is gone)");
		}

		return;
	}

	// IN: done with the device's next report (poll()).
	transfer->expected_count = 0;
	transfer->expected_result = HC_CC_NOERR;
	transfer->expected_time = never;

	std::lock_guard lock(m_lock);
	m_in.push_back({transfer, buf, buf_size, 0, get_timestamp()});
}

void usb_device_ps5_portal::poll()
{
	std::lock_guard lock(m_lock);

	if (m_dev->gone())
	{
		if (!m_gone_logged)
		{
			m_gone_logged = true;
			ps5::log::info(area, "real portal %s is gone: %zu waiting transfer(s) failed", m_dev->name.c_str(), m_in.size() + m_ctl.size());
		}

		for (const waiting& w : m_in) finish(w, EHCI_CC_HALTED, 0);
		for (const waiting& w : m_ctl) finish(w, EHCI_CC_HALTED, 0);
		m_in.clear();
		m_ctl.clear();
		return;
	}

	std::vector<u8> report;

	while (!m_in.empty() && m_dev->next_report(report))
	{
		const waiting w = m_in.front();
		m_in.pop_front();
		const u32 n = std::min<u32>(w.buf_size, ::size32(report));
		std::memcpy(w.buf, report.data(), n);
		finish(w, HC_CC_NOERR, n);
		m_reports++;

		if (m_in_logged < 24)
		{
			m_in_logged++;
			ps5::log::info(area, "portal -> game %llu: %s", static_cast<unsigned long long>(m_reports), ps5::input::usb::access::hex(report.data(), report.size(), 32).c_str());
		}
	}

	const u64 now = get_timestamp();

	for (auto it = m_ctl.begin(); it != m_ctl.end();)
	{
		bool ok = false;
		std::vector<u8> in;

		if (m_dev->result(it->ticket, ok, in))
		{
			const u32 n = ok ? std::min<u32>(it->buf_size, ::size32(in)) : 0;

			if (n)
			{
				std::memcpy(it->buf, in.data(), n);
			}

			finish(*it, ok ? HC_CC_NOERR : EHCI_CC_HALTED, n);
			ps5::log::info(area, "portal -> game: request answered: %s", ok ? ps5::input::usb::access::hex(in.data(), n, 32).c_str() : "failed");
			it = m_ctl.erase(it);
		}
		else if (now - it->since > control_in_timeout_us)
		{
			ps5::log::info(area, "portal -> game: request not answered in 2 s: failed");
			finish(*it, EHCI_CC_HALTED, 0);
			it = m_ctl.erase(it);
		}
		else
		{
			++it;
		}
	}
}

void usb_device_ps5_portal::fail_all()
{
	std::lock_guard lock(m_lock);
	for (const waiting& w : m_in) finish(w, EHCI_CC_HALTED, 0);
	for (const waiting& w : m_ctl) finish(w, EHCI_CC_HALTED, 0);
	m_in.clear();
	m_ctl.clear();
}
