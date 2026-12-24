// PS5SX3 TB18.5 (AI-assisted): the PS3 Eye probe: a one-off test of whether this title can drive a PlayStation Eye (USB 1415:2000) itself.
//
// The PS5 says "device not compatible" for a PS3 Eye, but its kernel still sets the camera up, and the title can open the camera's
// FreeBSD control node (/dev/ugenB.A; TB18.1's EyePet log). A camera driver in the title needs three things it has never done: vendor
// control requests (the camera's chips are set up through them), bulk transfers through USB_FS on the control node (only interrupt reads
// are proven: TB16.4's Skylanders portal), and enough speed (640x480 YUYV at 30 frames a second is 18.4 MB/s). The probe does each once
// and says how it went, before the driver is written:
//
//   1. It finds the Eye among /dev/ugen* by the kernel's copy of each device descriptor, looking again every 2 s for 8 s (a camera
//      plugged in late).
//   2. It sends the camera live standard requests (its device, string and configuration descriptors: a live answer says the camera is
//      still there, the kernel's copy does not), and asks which interfaces a kernel driver holds. The video interface (0) is claimed; a
//      driver on it would be detached, which needs root.
//   3. It reads a few bridge registers (vendor IN), resets the bridge and names the sensor on its bus (vendor OUT), and reads the
//      sensor's ID (0x77 0x21) through the bridge.
//   4. It sets the camera up for 640x480 YUYV at 30 frames a second (Linux's tables: ps5_eye_ov534.h), turns the LED on and starts it.
//   5. It reads bulk endpoint 0x81 through USB_FS for 3 s, with 4 transfers of 64 KB queued at once, and counts the bytes, payloads,
//      frames, odd payloads, errors and timeouts.
//   6. It stops the camera, turns the LED off, releases the interface and closes the node.
//   7. It saves the first whole frame as logs/eye-probe-frame.ppm (RGB) and logs/eye-probe-frame.yuyv, and the stream's first 2 MiB as
//      logs/eye-probe-stream.bin (for the driver's host tests). The files stay on the console: the session report sends none of them.
//
// It runs only with the flag file eyeprobe (<root>/flags/eyeprobe or <root>/eyeprobe, with or without ".txt", as the USB pad flags:
// ps5_usb_pad.h), once per run of the title, in a thread of its own started when a game boots, next to the USB pad scan. It is done
// within about 15 s (a camera that is set up gets its 1.5 s of stream even when that runs over) and makes nothing wait for it; with the
// camera plugged in from the start it takes about 5 s. Its lines go to boot.log as [EYEPROBE] (so the session report has them) and to
// logs/eye-probe.txt; the line "RESULT <tag>: ..." says what the full driver can do (ps5_eye_ov534.h: outcome_text). Only the Eye's
// node is sent anything: the other nodes are opened and their descriptors read from the kernel's copy, as the USB pad scan does for
// every game.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string_view>

namespace ps5::input::eye_probe
{
	// Starts the probe when the flag file eyeprobe is there. Once per run: later calls do nothing, and without the flag nothing happens.
	// serial and title: the game's, for the log.
	void start(std::string_view serial, std::string_view title);
}
