// PS5SX3 TB15.3 (AI-assisted): USB controllers the console does not take as its own controllers.
//
// The console's pad service only reports the controllers the system supports (DualSense, DualShock 4, the licensed pads). A PS3
// Guitar Hero or Rock Band guitar (its dongle or the wired one), a PS3 drum kit, a PS3 USB pad, a DualShock 3 on a cable or an
// Xbox 360 pad gets power and nothing else, and RPCS3's own way to them (sys_usbd on libusb) has no backend on the console. This
// reads such devices itself, over the console's FreeBSD USB nodes or libSceUsbd, the way PS5SX2 does (ps5_usb_pad.cpp says how),
// and hands their state to RPCS3 as pads (ps5_usb_pad_handler.h: a guitar is cellPad's guitar class with a PS3 guitar's IDs).
//
// Started when a game boots (RPCS3's pad thread, the first time it sets up the pads). The "deep" probes, which open devices that
// could not be identified first, run only for a Guitar Hero / Rock Band game (ps5_usb_pad_decode.h: is_guitar_game) or with a flag:
// on PS5SX2 they took a wired DualSense's input or stalled the USB drive a game loaded from, for games without a guitar.
//
// Flag files (any content), in <root>/flags/ or <root>/ (the PS5SX3 folder, ps5::paths::root()), with or without ".txt":
//   nousbpad     no USB pads at all
//   usbguitar    every device taken is a guitar          usbpad       no device taken is a guitar (a pad)
//   usbguitar-gh guitars are shown as Guitar Hero's      usbguitar-rb guitars are shown as Rock Band's
//   usbpadscan   the deep probes for every game          nousbd / nougen   skip libSceUsbd / the ugen nodes
//   usbportal / nousbportal: the toy portals' (ps5_usb_portal.h); the pad reader leaves every toy portal alone (TB16.4)
//   usbbuzz / nousbbuzz: the Buzz! buzzers' (ps5_usb_portal.h); the pad reader leaves them alone too
//   eyeprobe     the PS3 Eye probe, once a run (ps5_eye_probe.h, TB18.5); the pad reader leaves the camera alone as before
//   noproguitar  a Wii Pro Guitar receiver (1bad:3430) stays a regular guitar, without the MIDI Pro Adapter (TB23)
//
// TB23: a Wii Fender Mustang's receiver (1bad:3430) is read like the others, but it is not a pad: its reports go to the game's emulated
// MIDI Pro Adapter (Rock Band 3's Pro Guitar, ps5_usb_proguitar.h), and info() shows its slot empty.
//
// Everything goes to boot.log as [USBPAD] lines: the device nodes the title can see, each device looked at (VID:PID and product
// string) and what was decided (taken as a guitar / drums / pad, or left alone, and why), and the reports of the first seconds and
// of each change for a while, so a tester's log shows what a device sends even when the mapping is wrong.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/input/ps5_usb_pad_decode.h"

#include <string>
#include <string_view>

namespace ps5::input::usb
{
	// The devices read at the same time (each is one of RPCS3's pads).
	constexpr int max_devices = 3;

	// Starts the scan (once; later calls do nothing). serial and title: the game's, for is_guitar_game().
	void start(std::string_view serial, std::string_view title);

	// Waits up to `ms` for the first look at the USB devices (the ones found then get pads from the start).
	void wait_first_scan(int ms);

	// The game is a Guitar Hero / Rock Band one (after start()).
	bool guitar_game();

	// A flag file (see above).
	bool flag(const char* name);

	// What sits in a slot (0 .. max_devices - 1).
	struct device_info
	{
		bool present = false;     // a device is taken into the slot (it may have no report yet)
		role r = role::pad;
		uint16_t vid = 0, pid = 0; // the device's own (0 when known only by its reports)
		std::string product;
		std::string name;          // its node or route ("/dev/uhid0", "/dev/usb/1.3.1", "usbd 12ba:0100 #2")
		presented shown;           // what the game is shown
		unsigned serial = 0;       // counts the devices taken into the slot (a new device: a new number)
	};
	device_info info(int slot); // TB23: empty for a Wii Pro Guitar receiver's slot (not a pad)

	// The slot's latest state in PS3 terms (to_ps3() applied). False with no device or no report yet (or a Pro Guitar receiver).
	bool read(int slot, common& out);

	// Called (from the scan's thread) when a device was taken after the first scan: the pads are set up again for it.
	void set_device_added_callback(void (*callback)());
}
