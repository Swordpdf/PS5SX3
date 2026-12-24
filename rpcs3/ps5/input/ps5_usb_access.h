// PS5SX3 TB16.4 (AI-assisted): what the USB pad reader (ps5_usb_pad.cpp) shares with the toy portals' reader (ps5_usb_portal.cpp):
// libSceUsbd, loaded and started once for both (its calls are libusb 1.0's under Sony's names; the marker file that keeps a start which
// never came back from repeating is the pad reader's, logs/usbd-marker.txt), and the FreeBSD ugen control request.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>
#include <string>

namespace ps5::input::usb::access
{
	struct usbd_lib
	{
		bool tried = false, ok = false;
		int (*init)() = nullptr;
		long (*get_device_list)(void*** list) = nullptr;
		void (*free_device_list)(void** list, int unref) = nullptr;
		int (*get_device_descriptor)(void* dev, void* desc) = nullptr;
		int (*open)(void* dev, void** handle) = nullptr;
		void (*close)(void* handle) = nullptr;
		int (*kernel_driver_active)(void* handle, int iface) = nullptr;
		int (*detach_kernel_driver)(void* handle, int iface) = nullptr;
		int (*claim_interface)(void* handle, int iface) = nullptr;
		int (*control_transfer)(void* handle, uint8_t type, uint8_t req, uint16_t value, uint16_t index, unsigned char* data,
			uint16_t len, unsigned int timeout) = nullptr;
		int (*interrupt_transfer)(void* handle, unsigned char ep, unsigned char* data, int len, int* done, unsigned int timeout) = nullptr;
	};

	// libSceUsbd, loaded and started (the first call does it, on the caller's thread; later ones wait for it). Null when it cannot be
	// (flag nousbd, the marker, no module, a call missing, sceUsbdInit failed).
	const usbd_lib* usbd();

	// A device list came back from libSceUsbd: the marker says "done".
	void usbd_listed();

	// A control request on a ugen control node (USB_DO_REQUEST); `actual` gets the data stage's length.
	bool ugen_request(int fd, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void* data, uint16_t len, uint16_t* actual);

	// Bytes as hex, 8 to a group ("53 01 00 ..." up to `max` bytes, then " ...").
	std::string hex(const uint8_t* p, size_t n, size_t max = 64);
}
