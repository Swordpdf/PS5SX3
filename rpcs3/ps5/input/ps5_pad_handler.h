// RPCS3-PS5: RPCS3's pad handler on the console's controllers.
//
// The console does not let a title read its controllers over USB or Bluetooth, so the DualSense handler of the desktop
// builds (Input/dualsense_pad_handler.cpp, on HID) cannot run here; this one takes its place under the same name
// (pad_handler::dualsense, devices "DualSense Pad #1" to "#4"), so that an input configuration made on a PC for a
// DualSense works on the console unchanged. The four slots are the console's logged-in users (ps5_pad_service.h).
//
// What the console does not hand to a title: the PS button, Create (Share) and the microphone button. The defaults
// therefore put Select on the touch pad's click, Start on Options, and PS (RPCS3's home menu) on L1 + R1 + touch pad.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "Emu/Io/PadHandler.h"
#include "ps5/input/ps5_pad_service.h"

#include <array>

class ps5_pad_device final : public PadDevice
{
public:
	int slot = 0;                    // 0 to 3: "DualSense Pad #<slot + 1>"
	ps5::input::pad_sample sample{}; // the latest read
	bool light_bar_sent = false;
	u8 light_r = 0;
	u8 light_g = 0;
	u8 light_b = 0;
};

class ps5_pad_handler final : public PadHandlerBase
{
	// The keys of the config files' button names. The numbers are private to the handler; the names are the
	// DualSense handler's, so that configurations move between the two.
	enum ps5_key : u32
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
		R3,
		L1,
		L3,
		Share,    // never delivered on the console
		Options,
		PSButton, // never delivered on the console
		Mic,      // never delivered on the console
		TouchPad,

		Touch_L,
		Touch_R,
		Touch_U,
		Touch_D,

		L2,
		R2,

		LSXNeg,
		LSXPos,
		LSYNeg,
		LSYPos,
		RSXNeg,
		RSXPos,
		RSYNeg,
		RSYPos,

		EdgeFnL,
		EdgeFnR,
		EdgeLB,
		EdgeRB,
	};

public:
	ps5_pad_handler();

	bool Init() override;
	void SetPadData(const std::string& padId, u8 player_id, u8 large_motor, u8 small_motor, s32 r, s32 g, s32 b, bool player_led, bool battery_led, u32 battery_led_brightness) override;
	u32 get_battery_level(const std::string& padId) override;
	std::vector<pad_list_entry> list_devices() override;
	void init_config(cfg_pad* cfg) override;

	// The slot a device name ("DualSense Pad #2") stands for, or -1.
	static int slot_of_name(std::string_view name);

private:
	std::shared_ptr<PadDevice> get_device(const std::string& device) override;
	bool get_is_left_trigger(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_right_trigger(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_left_stick(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_right_stick(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	bool get_is_touch_pad_motion(const std::shared_ptr<PadDevice>& device, u32 keyCode) override;
	PadHandlerBase::connection update_connection(const std::shared_ptr<PadDevice>& device) override;
	std::unordered_map<u32, u16> get_button_values(const std::shared_ptr<PadDevice>& device) override;
	pad_preview_values get_preview_values(const std::unordered_map<u32, u16>& data, const std::vector<std::string>& buttons) override;
	void get_extended_info(const pad_ensemble& binding) override;
	void apply_pad_data(const pad_ensemble& binding) override;

	std::array<std::shared_ptr<ps5_pad_device>, ps5::input::max_pads> m_devices;
};
