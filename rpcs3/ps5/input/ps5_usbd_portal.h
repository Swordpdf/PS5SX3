// PS5SX3 TB16.4 (AI-assisted): a real toy portal (ps5_usb_portal.h) as one of sys_usbd's devices, what usb_device_passthrough is on the
// desktop with libusb.
//
// The game is shown the descriptors of RPCS3's emulated portal of the same kind (Emu/Io/Skylander.cpp, Infinity.cpp, Dimensions.cpp:
// the real ones'), and its standard requests are answered from them; its class requests (the Skylanders portal's commands, sent as HID
// SET_REPORT) and its interrupt OUT reports (Disney Infinity's and LEGO Dimensions' commands) go to the device, and are done for the game
// at once (the device's own thread sends them, in order); its interrupt IN transfers wait for the device's reports and are done with
// the next one. sys_usbd's thread (usb_handler_thread, Emu/Cell/lv2/sys_usbd.cpp) calls poll() every millisecond or so for that.
//
// [SKY] lines in boot.log: the game's first commands and the portal's first answers as the game gets them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/Io/usb_device.h"
#include "ps5/input/ps5_usb_portal.h"

#include <deque>
#include <memory>
#include <mutex>

class usb_device_ps5_portal final : public usb_device_emulated
{
public:
	usb_device_ps5_portal(std::shared_ptr<ps5::input::portal::device> dev, const std::array<u8, 7>& location);
	~usb_device_ps5_portal() override;

	void control_transfer(u8 bmRequestType, u8 bRequest, u16 wValue, u16 wIndex, u16 wLength, u32 buf_size, u8* buf, UsbTransfer* transfer) override;
	void interrupt_transfer(u32 buf_size, u8* buf, u32 endpoint, UsbTransfer* transfer) override;

	// On sys_usbd's thread, with its transfers' lock held: the waiting transfers the device answered are done (all of them, failed,
	// when it went away).
	void poll();

	// Every waiting transfer done as failed (before the device is taken off the bus).
	void fail_all();

	bool gone() const;
	ps5::input::toys::kind kind() const;
	const std::string& name() const;

private:
	struct waiting
	{
		UsbTransfer* t = nullptr;
		u8* buf = nullptr;
		u32 buf_size = 0;
		u64 ticket = 0;
		u64 since = 0;
	};

	std::shared_ptr<ps5::input::portal::device> m_dev;
	std::mutex m_lock;
	std::deque<waiting> m_in;  // interrupt IN, in the game's order
	std::deque<waiting> m_ctl; // class requests with data back
	unsigned m_cmds_logged = 0;
	unsigned m_in_logged = 0;
	u64 m_cmds = 0;
	u64 m_reports = 0;
	bool m_gone_logged = false;

	static void finish(const waiting& w, s32 result, u32 count);
};
