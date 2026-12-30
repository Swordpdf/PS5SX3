// PS5SX3 TB16.4 (AI-assisted): a real toy portal (Skylanders' Portal of Power, Disney Infinity's base, LEGO Dimensions' toy pad) or a
// set of Buzz! buzzers on the console's USB, for the game's sys_usbd (ps5_usbd_portal.h passes it through; ps5_toy_portal.h has the protocol).
//
// RPCS3 reaches these through libusb, which has no backend on the console. This finds them the way the USB pad reader finds its
// devices (ps5_usb_pad.cpp), by their IDs, the first route that works:
//
//   1. /dev/uhidN       the kernel's HID driver has it: read() gives its reports, USB_SET_REPORT / USB_GET_REPORT carry the game's
//                       class requests, write() its interrupt OUT reports
//   2. /dev/ugenB.A     FreeBSD's generic USB access: its interface's kernel driver let go, the interrupt IN endpoint read through its
//                       node (/dev/usb/B.A.E, or USB_FS on the control node), the OUT endpoint written through its node, the control
//                       requests sent as they are (USB_DO_REQUEST)
//   3. libSceUsbd       the system's libusb (ps5_usb_access.h): control and interrupt transfers as they are
//
// A control request that cannot go (the uhid node takes no other; ugen's control node may answer ENOTTY on 13.60) is sent the way
// hidapi's write sends it when it is an output report: on the interrupt OUT endpoint.
//
// Each portal taken gets two threads: one reads its interrupt IN reports into a queue (the game takes them from there), one sends what
// the game sends, in order (a control request or an OUT report can wait for the device; the game's thread never does).
//
// Only for a toy or Buzz! game (the title: ps5_toy_portal.h game_kind) or with a flag; the flags (any content), in <root>/flags/ or <root>/,
// with or without ".txt":
//   usbportal     look for portals in every game          nousbportal   never look (the emulated portal only), Buzz! games aside
//   usbbuzz       look in every game, for buzzers in one   nousbbuzz     never look in a Buzz! game
//                 whose title does not say Buzz!
//
// Everything goes to boot.log as [USBPAD] lines: the nodes looked at, each portal found (IDs, route, endpoints), the game's first
// commands and the portal's first answers, the sends that failed.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/input/ps5_toy_portal.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::input::portal
{
	// Whether to look for real portals in this game (its title; the flags).
	bool wanted(std::string_view serial, std::string_view title);

	class device
	{
	public:
		virtual ~device() = default;

		toys::kind k = toys::kind::none;
		uint16_t vid = 0, pid = 0;
		std::string product;
		std::string name;  // its node or route: "/dev/uhid1", "/dev/ugen0.3", "usbd 1430:0150 #2"
		const char* route = "";
		toys::endpoints eps;

		// The oldest interrupt IN report not given yet (false: none).
		virtual bool next_report(std::vector<uint8_t>& out) = 0;

		// Sends, in order, on the device's own thread. A ticket (0 when the device is gone) whose result() comes when it is sent.
		virtual uint64_t submit_control(uint8_t type, uint8_t req, uint16_t value, uint16_t index, const uint8_t* data, uint16_t len) = 0;
		virtual uint64_t submit_out(const uint8_t* data, size_t len) = 0;

		// A ticket's outcome: false while it is not sent yet. `ok`: it went; `in`: a request's data back (GET_REPORT).
		virtual bool result(uint64_t ticket, bool& ok, std::vector<uint8_t>& in) = 0;

		// The device went away (a read or a send said so): it is closed.
		virtual bool gone() const = 0;

		// Stops its threads and closes it (also when it is dropped).
		virtual void close() = 0;
	};

	// The portals there are now that are not taken yet (each opened, its threads started). `first`: the game's start (logs the nodes).
	std::vector<std::shared_ptr<device>> find(bool first);
}
