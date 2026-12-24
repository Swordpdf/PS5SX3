// RPCS3-PS5: RPCS3's pad handler on the console's controllers (see ps5_pad_handler.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/input/ps5_pad_handler.h"
#include "ps5/input/ps5_pad_flow.h"
#include "Emu/Io/pad_config.h"

#include <charconv>

using ps5::input::pad_service;
namespace pb = ps5::input::sce_pad_button;

namespace
{
	// The colour the desktop handlers give a fresh configuration's light bar; while a player has that one, the light bar
	// is left to the console (its own, the user's colour).
	constexpr u32 default_light_r = 0;
	constexpr u32 default_light_g = 0;
	constexpr u32 default_light_b = 20;

	// The touch pad of a DualSense in the units of its coordinates.
	constexpr f32 touch_pad_width = 1920.0f;
	constexpr f32 touch_pad_height = 1080.0f;

	constexpr u16 pressed(bool down)
	{
		return down ? 255 : 0;
	}
}

ps5_pad_handler::ps5_pad_handler()
	: PadHandlerBase(pad_handler::dualsense)
{
	// Unique names for the config files (the same as the DualSense handler's)
	button_list =
	{
		{ None,     "" },
		{ Triangle, "Triangle" },
		{ Circle,   "Circle" },
		{ Cross,    "Cross" },
		{ Square,   "Square" },
		{ Left,     "Left" },
		{ Right,    "Right" },
		{ Up,       "Up" },
		{ Down,     "Down" },
		{ R1,       "R1" },
		{ R2,       "R2" },
		{ R3,       "R3" },
		{ Options,  "Options" },
		{ Share,    "Share" },
		{ PSButton, "PS Button" },
		{ Mic,      "Mic" },
		{ TouchPad, "Touch Pad" },
		{ Touch_L,  "Touch Left" },
		{ Touch_R,  "Touch Right" },
		{ Touch_U,  "Touch Up" },
		{ Touch_D,  "Touch Down" },
		{ L1,       "L1" },
		{ L2,       "L2" },
		{ L3,       "L3" },
		{ LSXNeg,   "LS X-" },
		{ LSXPos,   "LS X+" },
		{ LSYPos,   "LS Y+" },
		{ LSYNeg,   "LS Y-" },
		{ RSXNeg,   "RS X-" },
		{ RSXPos,   "RS X+" },
		{ RSYPos,   "RS Y+" },
		{ RSYNeg,   "RS Y-" },
		{ EdgeFnL,  "FN L" },
		{ EdgeFnR,  "FN R" },
		{ EdgeLB,   "LB" },
		{ EdgeRB,   "RB" },
	};

	init_configs();

	// Define border values
	thumb_max = 255;
	trigger_min = 0;
	trigger_max = 255;

	// Set capabilities: what the console's pad service gives a title (no player LEDs, no battery level).
	b_has_config = true;
	b_has_rumble = true;
	b_has_motion = true;
	b_has_deadzones = true;
	b_has_led = true;
	b_has_rgb = true;
	b_has_player_led = false;
	b_has_battery = false;
	b_has_battery_led = false;
	b_has_orientation = true;

	m_name_string = "DualSense Pad #";
	m_max_devices = ps5::input::max_pads;

	m_trigger_threshold = trigger_max / 2;
	m_thumb_threshold = thumb_max / 2;
}

int ps5_pad_handler::slot_of_name(std::string_view name)
{
	constexpr std::string_view prefix = "DualSense Pad #";

	if (!name.starts_with(prefix))
	{
		return -1;
	}

	name.remove_prefix(prefix.size());

	int number = 0;
	const auto [end, ec] = std::from_chars(name.data(), name.data() + name.size(), number);

	if (ec != std::errc{} || end != name.data() + name.size() || number < 1 || number > ps5::input::max_pads)
	{
		return -1;
	}

	return number - 1;
}

bool ps5_pad_handler::Init()
{
	if (m_is_init)
	{
		return true;
	}

	// A player's pad that is not there is a pad that is not connected: the devices exist for every slot, the console's
	// users decide which of them have a controller.
	for (int slot = 0; slot < ps5::input::max_pads; slot++)
	{
		m_devices[static_cast<usz>(slot)] = std::make_shared<ps5_pad_device>();
		m_devices[static_cast<usz>(slot)]->slot = slot;
	}

	if (!pad_service::get().start())
	{
		input_log.error("PS5 pad handler: the console's pad service did not start: no controllers");
	}

	m_is_init = true;
	return true;
}

void ps5_pad_handler::init_config(cfg_pad* cfg)
{
	if (!cfg) return;

	// Set default button mapping
	cfg->ls_left.def  = ::at32(button_list, LSXNeg);
	cfg->ls_down.def  = ::at32(button_list, LSYNeg);
	cfg->ls_right.def = ::at32(button_list, LSXPos);
	cfg->ls_up.def    = ::at32(button_list, LSYPos);
	cfg->rs_left.def  = ::at32(button_list, RSXNeg);
	cfg->rs_down.def  = ::at32(button_list, RSYNeg);
	cfg->rs_right.def = ::at32(button_list, RSXPos);
	cfg->rs_up.def    = ::at32(button_list, RSYPos);
	cfg->start.def    = ::at32(button_list, Options);
	cfg->select.def   = ::at32(button_list, TouchPad);
	cfg->ps.def       = cfg_pad::make_button_string(button_list, {{L1, R1, TouchPad}});
	cfg->square.def   = ::at32(button_list, Square);
	cfg->cross.def    = ::at32(button_list, Cross);
	cfg->circle.def   = ::at32(button_list, Circle);
	cfg->triangle.def = ::at32(button_list, Triangle);
	cfg->left.def     = ::at32(button_list, Left);
	cfg->down.def     = ::at32(button_list, Down);
	cfg->right.def    = ::at32(button_list, Right);
	cfg->up.def       = ::at32(button_list, Up);
	cfg->r1.def       = ::at32(button_list, R1);
	cfg->r2.def       = ::at32(button_list, R2);
	cfg->r3.def       = ::at32(button_list, R3);
	cfg->l1.def       = ::at32(button_list, L1);
	cfg->l2.def       = ::at32(button_list, L2);
	cfg->l3.def       = ::at32(button_list, L3);

	cfg->pressure_intensity_button.def = ::at32(button_list, None);
	cfg->analog_limiter_button.def = ::at32(button_list, None);
	cfg->orientation_reset_button.def = ::at32(button_list, None);

	// Set default misc variables
	// The DualSense handler's (ps5_pad_flow.h; tools/ps5/tests/test-pad-flow-ps5.sh checks they stay the same)
	cfg->lstick_anti_deadzone.def = static_cast<u32>(ps5::input::stick_anti_deadzone_share * thumb_max); // 13%
	cfg->rstick_anti_deadzone.def = static_cast<u32>(ps5::input::stick_anti_deadzone_share * thumb_max); // 13%
	cfg->lstickdeadzone.def    = ps5::input::stick_deadzone; // between 0 and 255
	cfg->rstickdeadzone.def    = ps5::input::stick_deadzone; // between 0 and 255
	cfg->ltriggerthreshold.def = 0;  // between 0 and 255
	cfg->rtriggerthreshold.def = 0;  // between 0 and 255

	// Set default color value
	cfg->colorR.def = default_light_r;
	cfg->colorG.def = default_light_g;
	cfg->colorB.def = default_light_b;

	// Set default LED options
	cfg->led_battery_indicator.def            = false;
	cfg->led_battery_indicator_brightness.def = 10;
	cfg->led_low_battery_blink.def            = false;
	cfg->player_led_enabled.def               = false;

	// apply defaults
	cfg->from_default();
}

std::vector<pad_list_entry> ps5_pad_handler::list_devices()
{
	std::vector<pad_list_entry> pads_list;

	if (!Init())
		return pads_list;

	for (int slot = 0; slot < ps5::input::max_pads; slot++) // Controllers 1-n in GUI
	{
		pads_list.emplace_back(m_name_string + std::to_string(slot + 1), false);
	}

	return pads_list;
}

std::shared_ptr<PadDevice> ps5_pad_handler::get_device(const std::string& device)
{
	if (!Init())
		return nullptr;

	if (const int slot = slot_of_name(device); slot >= 0)
	{
		return m_devices[static_cast<usz>(slot)];
	}

	return nullptr;
}

void ps5_pad_handler::SetPadData(const std::string& padId, u8 /*player_id*/, u8 large_motor, u8 small_motor, s32 r, s32 g, s32 b, bool /*player_led*/, bool /*battery_led*/, u32 /*battery_led_brightness*/)
{
	const int slot = slot_of_name(padId);

	if (slot < 0 || !Init())
		return;

	pad_service& service = pad_service::get();
	service.vibrate(slot, large_motor, small_motor, true);

	if (r >= 0 && g >= 0 && b >= 0 && r <= 255 && g <= 255 && b <= 255)
	{
		service.light_bar(slot, static_cast<u8>(r), static_cast<u8>(g), static_cast<u8>(b));
	}
}

u32 ps5_pad_handler::get_battery_level(const std::string& padId)
{
	// The console gives a title no battery level: a connected pad counts as full.
	const int slot = slot_of_name(padId);
	return slot >= 0 && Init() && pad_service::get().read(slot).connected ? 100 : 0;
}

bool ps5_pad_handler::get_is_left_trigger(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	return keyCode == L2;
}

bool ps5_pad_handler::get_is_right_trigger(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	return keyCode == R2;
}

bool ps5_pad_handler::get_is_left_stick(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	switch (keyCode)
	{
	case LSXNeg:
	case LSXPos:
	case LSYPos:
	case LSYNeg:
		return true;
	default:
		return false;
	}
}

bool ps5_pad_handler::get_is_right_stick(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	switch (keyCode)
	{
	case RSXNeg:
	case RSXPos:
	case RSYPos:
	case RSYNeg:
		return true;
	default:
		return false;
	}
}

bool ps5_pad_handler::get_is_touch_pad_motion(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	switch (keyCode)
	{
	case Touch_L:
	case Touch_R:
	case Touch_U:
	case Touch_D:
		return true;
	default:
		return false;
	}
}

PadHandlerBase::connection ps5_pad_handler::update_connection(const std::shared_ptr<PadDevice>& device)
{
	ps5_pad_device* dev = static_cast<ps5_pad_device*>(device.get());

	if (!dev)
		return connection::disconnected;

	dev->sample = pad_service::get().read(dev->slot);

	if (!dev->sample.open || !dev->sample.valid || !dev->sample.connected)
		return connection::disconnected;

	return connection::connected;
}

void ps5_pad_handler::get_extended_info(const pad_ensemble& binding)
{
	const auto& device = binding.device;
	const auto& pad = binding.pad;

	ps5_pad_device* dev = static_cast<ps5_pad_device*>(device.get());
	if (!dev || !pad)
		return;

	// The console gives a title no battery level and no cable state: a full pad on a cable.
	pad->m_battery_level = 100;
	pad->m_cable_state = 1;

	// The state get_mapping() just gave the pad: its read time, for the [PAD] line's age at the game's read (ps5_pad_flow.h).
	pad_service::get().note_applied(dev->slot, dev->sample.read_ms);

	const sce_pad_data& input = dev->sample.data;

	// gyro (angular velocity in degree/s) and acceleration (in G), signed as the DualSense handler signs its HID data
	const f32 rad_to_deg = 180.0f / std::numbers::pi_v<f32>;
	const f32 gyro_x = input.angular_velocity[0] * rad_to_deg * -1.f;
	const f32 gyro_y = input.angular_velocity[1] * rad_to_deg * -1.f;
	const f32 gyro_z = input.angular_velocity[2] * rad_to_deg * -1.f;

	const f32 accel_x = input.acceleration[0] * -1.f;
	const f32 accel_y = input.acceleration[1] * -1.f;
	const f32 accel_z = input.acceleration[2] * -1.f;

	// now just use formula from ds3
	pad->m_sensors[0].m_value = Clamp0To1023(accel_x * MOTION_ONE_G + 512);
	pad->m_sensors[1].m_value = Clamp0To1023(accel_y * MOTION_ONE_G + 512);
	pad->m_sensors[2].m_value = Clamp0To1023(accel_z * MOTION_ONE_G + 512);

	// gyro_y is yaw, which is all that we need
	// Convert to ds3. The ds3 resolution is 123/90°/sec.
	pad->m_sensors[3].m_value = Clamp0To1023(gyro_y * (123.f / 90.f) + 512);

	// Set raw orientation
	set_raw_orientation(pad->move_data, accel_x, accel_y, accel_z, gyro_x, gyro_y, gyro_z);
}

std::unordered_map<u32, u16> ps5_pad_handler::get_button_values(const std::shared_ptr<PadDevice>& device)
{
	std::unordered_map<u32, u16> keyBuffer;
	ps5_pad_device* dev = static_cast<ps5_pad_device*>(device.get());
	if (!dev)
		return keyBuffer;

	const sce_pad_data& input = dev->sample.data;
	const u32 buttons = input.buttons;

	// Left Stick X Axis
	keyBuffer[LSXNeg] = Clamp0To255((127.5f - input.left_stick_x) * 2.0f);
	keyBuffer[LSXPos] = Clamp0To255((input.left_stick_x - 127.5f) * 2.0f);

	// Left Stick Y Axis (Up is the negative for some reason)
	keyBuffer[LSYNeg] = Clamp0To255((input.left_stick_y - 127.5f) * 2.0f);
	keyBuffer[LSYPos] = Clamp0To255((127.5f - input.left_stick_y) * 2.0f);

	// Right Stick X Axis
	keyBuffer[RSXNeg] = Clamp0To255((127.5f - input.right_stick_x) * 2.0f);
	keyBuffer[RSXPos] = Clamp0To255((input.right_stick_x - 127.5f) * 2.0f);

	// Right Stick Y Axis (Up is the negative for some reason)
	keyBuffer[RSYNeg] = Clamp0To255((input.right_stick_y - 127.5f) * 2.0f);
	keyBuffer[RSYPos] = Clamp0To255((127.5f - input.right_stick_y) * 2.0f);

	keyBuffer[L2] = input.l2;
	keyBuffer[R2] = input.r2;

	keyBuffer[Up]    = pressed(buttons & pb::up);
	keyBuffer[Down]  = pressed(buttons & pb::down);
	keyBuffer[Left]  = pressed(buttons & pb::left);
	keyBuffer[Right] = pressed(buttons & pb::right);

	keyBuffer[Square]   = pressed(buttons & pb::square);
	keyBuffer[Cross]    = pressed(buttons & pb::cross);
	keyBuffer[Circle]   = pressed(buttons & pb::circle);
	keyBuffer[Triangle] = pressed(buttons & pb::triangle);

	keyBuffer[L1] = pressed(buttons & pb::l1);
	keyBuffer[R1] = pressed(buttons & pb::r1);
	keyBuffer[L3] = pressed(buttons & pb::l3);
	keyBuffer[R3] = pressed(buttons & pb::r3);

	keyBuffer[Options]  = pressed(buttons & pb::options);
	keyBuffer[TouchPad] = pressed(buttons & pb::touch_pad);

	// Not delivered to a title on the console: always released.
	keyBuffer[Share]    = 0;
	keyBuffer[PSButton] = 0;
	keyBuffer[Mic]      = 0;

	// Touch Pad
	for (u32 i = 0; i < 2 && i < input.touch_count; i++)
	{
		const f32 x_scaled = ScaledInput(static_cast<f32>(input.touch[i].x), 0.0f, touch_pad_width, 0.0f, 255.0f);
		const f32 y_scaled = ScaledInput(static_cast<f32>(input.touch[i].y), 0.0f, touch_pad_height, 0.0f, 255.0f);

		keyBuffer[Touch_L] = Clamp0To255((127.5f - x_scaled) * 2.0f);
		keyBuffer[Touch_R] = Clamp0To255((x_scaled - 127.5f) * 2.0f);

		keyBuffer[Touch_U] = Clamp0To255((127.5f - y_scaled) * 2.0f);
		keyBuffer[Touch_D] = Clamp0To255((y_scaled - 127.5f) * 2.0f);
	}

	return keyBuffer;
}

pad_preview_values ps5_pad_handler::get_preview_values(const std::unordered_map<u32, u16>& data, const std::vector<std::string>& /*buttons*/)
{
	return {
		::at32(data, L2),
		::at32(data, R2),
		::at32(data, LSXPos) - ::at32(data, LSXNeg),
		::at32(data, LSYPos) - ::at32(data, LSYNeg),
		::at32(data, RSXPos) - ::at32(data, RSXNeg),
		::at32(data, RSYPos) - ::at32(data, RSYNeg)
	};
}

void ps5_pad_handler::apply_pad_data(const pad_ensemble& binding)
{
	const auto& device = binding.device;
	const auto& pad = binding.pad;

	ps5_pad_device* dev = static_cast<ps5_pad_device*>(device.get());
	if (!dev || !dev->config || !pad)
		return;

	cfg_pad* config = dev->config;
	pad_service& service = pad_service::get();

	// Rumble: sent when it changes, and again every so often while it lasts (a rumble the game leaves on stays on).
	const u8 speed_large = config->get_large_motor_speed(pad->m_vibrate_motors);
	const u8 speed_small = config->get_small_motor_speed(pad->m_vibrate_motors);

	const auto now = steady_clock::now();
	const bool changed = dev->large_motor != speed_large || dev->small_motor != speed_small;

	if (changed || ((speed_large || speed_small) && (now - dev->last_output) > min_output_interval))
	{
		service.vibrate(dev->slot, speed_large, speed_small, !changed);
		dev->large_motor = speed_large;
		dev->small_motor = speed_small;
		dev->last_output = now;
	}

	// The light bar: the console's own colour, unless the player's configuration names another.
	const u8 r = static_cast<u8>(config->colorR.get());
	const u8 g = static_cast<u8>(config->colorG.get());
	const u8 b = static_cast<u8>(config->colorB.get());
	const bool custom = r != default_light_r || g != default_light_g || b != default_light_b;

	if (custom && (!dev->light_bar_sent || dev->light_r != r || dev->light_g != g || dev->light_b != b))
	{
		service.light_bar(dev->slot, r, g, b);
		dev->light_bar_sent = true;
		dev->light_r = r;
		dev->light_g = g;
		dev->light_b = b;
	}
	else if (!custom && dev->light_bar_sent)
	{
		service.reset_light_bar(dev->slot);
		dev->light_bar_sent = false;
	}
}
