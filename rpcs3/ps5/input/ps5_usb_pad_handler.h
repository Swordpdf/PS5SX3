// PS5SX3 TB15.3 (AI-assisted): RPCS3's pad handler on the USB guitars, drums and pads the console does not take as its own
// (ps5_usb_pad.h reads them).
//
// It stands in for the desktop builds' DualShock 3 handler (pad_handler::ds3, which cannot run on the console: no HID access), with
// the devices "USB Pad #1" to "#3", one for each device the reader holds. assign_players() gives each device found a player of its own
// when the pads are set up (pad_thread::Init): the first player from 2 on whose configured DualSense has no user logged in (or that has
// no handler), so player 1 stays the DualSense that started the game. A device plugged in later sets the pads up again (pad::g_reset).
//
// What the game sees (cellPad), and why:
//   a guitar: the guitar device class (CELL_PAD_PCLASS_TYPE_GUITAR) with a PS3 guitar's IDs: 12ba:0100 (RedOctane's Guitar Hero
//     guitar) or 12ba:0200 (Harmonix's Rock Band guitar) -- the device's own IDs when it is one of them, else the game's series
//     (ps5_usb_pad_decode.h: present()). That is what RPCS3's guitar support goes by (Input/product_info.cpp: the class profile,
//     frets, strum, whammy, tilt) and what a PS3 reports for these guitars. The buttons, hat, sticks and motion sensor come through as
//     the PS3's pad driver hands them on (to_ps3()): green Cross, red Circle, yellow Triangle, blue Square, orange L1, strum on the
//     D-pad's up and down, whammy on the right stick's X, star power on Select, tilt on the guitar's own sensor or button.
//   drums: the drum class with 12ba:0120 (Guitar Hero) or 12ba:0210 (Rock Band), the same way.
//   anything else: a standard pad shown as a DualShock 3 (054c:0268).
// Deadzones are off for the instruments (the whammy and the sensors are read as they are).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/Io/PadHandler.h"
#include "ps5/input/ps5_usb_pad.h"

#include <array>

class ps5_usb_pad_device final : public PadDevice
{
public:
	int slot = 0;                    // 0 to 2: "USB Pad #<slot + 1>"
	bool have = false;               // state holds a report
	ps5::input::usb::common state{}; // the latest, in PS3 terms
	unsigned announced = 0;          // the device serial last announced on screen
};

class ps5_usb_pad_handler final : public PadHandlerBase
{
	enum usb_key : u32
	{
		None = 0,

		Triangle,
		Circle,
		Cross,
		Square,
		Left,
		Right,
		Up,
		Down,
		R1,
		R2,
		R3,
		L1,
		L2,
		L3,
		Start,
		Select,
		PSButton,

		LSXNeg,
		LSXPos,
		LSYNeg,
		LSYPos,
		RSXNeg,
		RSXPos,
		RSYNeg,
		RSYPos,
	};

public:
	ps5_usb_pad_handler();

	bool Init() override;
	std::vector<pad_list_entry> list_devices() override;
	void init_config(cfg_pad* cfg) override;

	// The slot a device name ("USB Pad #2") stands for, or -1.
	static int slot_of_name(std::string_view name);

	// Starts the USB reader (the first time) and gives each USB device a player of g_cfg_input (see above). Called by pad_thread::Init
	// under the pad mutex, after the input configuration is loaded.
	static void assign_players();

	// PS5SX3 TB23: the game's Button Mapping for the USB pads (the launcher sets it before a game: shelf_padmap.h usb_pairs): PS3 button ->
	// the USB pad's button that presses it. assign_players applies it after it puts the handler's defaults back.
	static void set_button_map(std::vector<std::pair<std::string, std::string>> map);

private:
	std::shared_ptr<PadDevice> get_device(const std::string& device) override;
	bool get_is_left_trigger(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_right_trigger(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_left_stick(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_right_stick(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	PadHandlerBase::connection update_connection(const std::shared_ptr<PadDevice>& device) override;
	std::unordered_map<u32, u16> get_button_values(const std::shared_ptr<PadDevice>& device) override;
	pad_preview_values get_preview_values(const std::unordered_map<u32, u16>& data, const std::vector<std::string>& buttons) override;
	void get_extended_info(const pad_ensemble& binding) override;

	std::array<std::shared_ptr<ps5_usb_pad_device>, ps5::input::usb::max_devices> m_devices;
};
