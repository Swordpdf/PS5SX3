// PS5SX3 TB15.3 (AI-assisted): RPCS3's pad handler on the USB guitars, drums and pads (see ps5_usb_pad_handler.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/input/ps5_usb_pad_handler.h"
#include "ps5/input/ps5_eye_probe.h"
#include "ps5/input/ps5_pad_flow.h"
#include "ps5/input/ps5_pad_handler.h"
#include "ps5/input/ps5_pad_service.h"
#include "ps5/logging/ps5_log.h"
#include "Emu/Io/pad_config.h"
#include "Emu/Io/pad_types.h"
#include "Emu/RSX/Overlays/overlay_message.h"
#include "Emu/System.h"
#include "Input/pad_thread.h"

#include <charconv>
#include <mutex>

namespace usb = ps5::input::usb;

namespace
{
	constexpr std::string_view device_prefix = "USB Pad #";

	constexpr u16 pressed(bool down)
	{
		return down ? 255 : 0;
	}

	void on_device_added()
	{
		// A device taken after the pads were set up: set them up again, so that it gets a player (pad_thread's loop calls Init()).
		ps5::log::info("USBPAD", "a device was added: the pads are set up again");
		pad::g_reset = true;
	}

	const char* class_name(u32 class_type)
	{
		return class_type == CELL_PAD_PCLASS_TYPE_GUITAR ? "guitar" : class_type == CELL_PAD_PCLASS_TYPE_DRUM ? "drums" : "standard";
	}

	// PS5SX3 TB23: Button Mapping for the USB pads (set_button_map), and the buttons a USB pad has (the handler's names, PS Button left out)
	std::mutex g_button_map_mutex;
	std::vector<std::pair<std::string, std::string>> g_button_map;

	bool usb_button(std::string_view name)
	{
		for (const char* b : {"Triangle", "Circle", "Cross", "Square", "Left", "Right", "Up", "Down", "R1", "R2", "R3", "Start", "Select", "L1", "L2", "L3"})
		{
			if (name == b)
				return true;
		}

		return false;
	}
}

void ps5_usb_pad_handler::set_button_map(std::vector<std::pair<std::string, std::string>> map)
{
	std::lock_guard lock(g_button_map_mutex);
	g_button_map = std::move(map);
}

ps5_usb_pad_handler::ps5_usb_pad_handler()
	: PadHandlerBase(pad_handler::ds3)
{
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
		{ Start,    "Start" },
		{ Select,   "Select" },
		{ PSButton, "PS Button" },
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
	};

	init_configs();

	thumb_max = 255;
	trigger_min = 0;
	trigger_max = 255;

	b_has_config = true;
	b_has_rumble = false;
	b_has_motion = true;
	b_has_deadzones = true;
	b_has_led = false;
	b_has_rgb = false;
	b_has_player_led = false;
	b_has_battery = false;
	b_has_battery_led = false;
	b_has_orientation = false;

	m_name_string = std::string(device_prefix);
	m_max_devices = usb::max_devices;

	m_trigger_threshold = trigger_max / 2;
	m_thumb_threshold = thumb_max / 2;
}

int ps5_usb_pad_handler::slot_of_name(std::string_view name)
{
	if (!name.starts_with(device_prefix))
		return -1;

	name.remove_prefix(device_prefix.size());

	int number = 0;
	const auto [end, ec] = std::from_chars(name.data(), name.data() + name.size(), number);

	if (ec != std::errc{} || end != name.data() + name.size() || number < 1 || number > usb::max_devices)
		return -1;

	return number - 1;
}

bool ps5_usb_pad_handler::Init()
{
	if (m_is_init)
		return true;

	for (int slot = 0; slot < usb::max_devices; slot++)
	{
		m_devices[static_cast<usz>(slot)] = std::make_shared<ps5_usb_pad_device>();
		m_devices[static_cast<usz>(slot)]->slot = slot;
	}

	m_is_init = true;
	return true;
}

void ps5_usb_pad_handler::init_config(cfg_pad* cfg)
{
	if (!cfg) return;

	// Every button where a PS3 has it: the device's state is already in PS3 terms (ps5_usb_pad_decode.h).
	cfg->ls_left.def  = ::at32(button_list, LSXNeg);
	cfg->ls_down.def  = ::at32(button_list, LSYNeg);
	cfg->ls_right.def = ::at32(button_list, LSXPos);
	cfg->ls_up.def    = ::at32(button_list, LSYPos);
	cfg->rs_left.def  = ::at32(button_list, RSXNeg);
	cfg->rs_down.def  = ::at32(button_list, RSYNeg);
	cfg->rs_right.def = ::at32(button_list, RSXPos);
	cfg->rs_up.def    = ::at32(button_list, RSYPos);
	cfg->start.def    = ::at32(button_list, Start);
	cfg->select.def   = ::at32(button_list, Select);
	cfg->ps.def       = ::at32(button_list, PSButton);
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

	// The sticks as the device sends them: the DualSense's deadzone, no anti-deadzone (assign_players() turns the deadzone off for
	// the instruments).
	cfg->lstick_anti_deadzone.def = 0;
	cfg->rstick_anti_deadzone.def = 0;
	cfg->lstickdeadzone.def    = ps5::input::stick_deadzone;
	cfg->rstickdeadzone.def    = ps5::input::stick_deadzone;
	cfg->ltriggerthreshold.def = 0;
	cfg->rtriggerthreshold.def = 0;

	cfg->colorR.def = 0;
	cfg->colorG.def = 0;
	cfg->colorB.def = 0;
	cfg->led_battery_indicator.def            = false;
	cfg->led_battery_indicator_brightness.def = 10;
	cfg->led_low_battery_blink.def            = false;
	cfg->player_led_enabled.def               = false;

	// The class and IDs are set per device by assign_players(): a standard pad shown as a DualShock 3 until then.
	cfg->device_class_type.def = CELL_PAD_PCLASS_TYPE_STANDARD;
	cfg->vendor_id.def = usb::vid_sony;
	cfg->product_id.def = usb::pid_ds3;

	cfg->from_default();
}

std::vector<pad_list_entry> ps5_usb_pad_handler::list_devices()
{
	std::vector<pad_list_entry> pads_list;

	if (!Init())
		return pads_list;

	for (int slot = 0; slot < usb::max_devices; slot++)
		pads_list.emplace_back(m_name_string + std::to_string(slot + 1), false);

	return pads_list;
}

std::shared_ptr<PadDevice> ps5_usb_pad_handler::get_device(const std::string& device)
{
	if (!Init())
		return nullptr;

	if (const int slot = slot_of_name(device); slot >= 0)
		return m_devices[static_cast<usz>(slot)];

	return nullptr;
}

bool ps5_usb_pad_handler::get_is_left_trigger(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	return keyCode == L2;
}

bool ps5_usb_pad_handler::get_is_right_trigger(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	return keyCode == R2;
}

bool ps5_usb_pad_handler::get_is_left_stick(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	return keyCode == LSXNeg || keyCode == LSXPos || keyCode == LSYNeg || keyCode == LSYPos;
}

bool ps5_usb_pad_handler::get_is_right_stick(const std::shared_ptr<PadDevice>& /*device*/, u32 keyCode)
{
	return keyCode == RSXNeg || keyCode == RSXPos || keyCode == RSYNeg || keyCode == RSYPos;
}

PadHandlerBase::connection ps5_usb_pad_handler::update_connection(const std::shared_ptr<PadDevice>& device)
{
	ps5_usb_pad_device* dev = static_cast<ps5_usb_pad_device*>(device.get());

	if (!dev)
		return connection::disconnected;

	dev->have = usb::read(dev->slot, dev->state);

	if (!dev->have)
		return connection::disconnected;

	// The first report of a device: said on screen once.
	if (const usb::device_info info = usb::info(dev->slot); info.present && info.serial != dev->announced)
	{
		dev->announced = info.serial;
		const char* what = info.r == usb::role::guitar ? "USB guitar" : info.r == usb::role::drums ? "USB drums" : "USB controller";
		rsx::overlays::queue_message(fmt::format("%s connected (player %d)%s%s", what, dev->player_id + 1, info.product.empty() ? "" : ": ",
			info.product));
	}

	return connection::connected;
}

void ps5_usb_pad_handler::get_extended_info(const pad_ensemble& binding)
{
	const auto& device = binding.device;
	const auto& pad = binding.pad;

	ps5_usb_pad_device* dev = static_cast<ps5_usb_pad_device*>(device.get());
	if (!dev || !pad)
		return;

	pad->m_battery_level = 100;
	pad->m_cable_state = 1;

	// The motion sensor as the device sends it (a PS3 guitar's tilt is there), else a DualShock 3 at rest.
	const usb::common& s = dev->state;
	pad->m_sensors[0].m_value = s.have_motion ? s.motion[0] : DEFAULT_MOTION_X;
	pad->m_sensors[1].m_value = s.have_motion ? s.motion[1] : DEFAULT_MOTION_Y;
	pad->m_sensors[2].m_value = s.have_motion ? s.motion[2] : DEFAULT_MOTION_Z;
	pad->m_sensors[3].m_value = s.have_motion ? s.motion[3] : DEFAULT_MOTION_G;
}

std::unordered_map<u32, u16> ps5_usb_pad_handler::get_button_values(const std::shared_ptr<PadDevice>& device)
{
	std::unordered_map<u32, u16> keyBuffer;
	ps5_usb_pad_device* dev = static_cast<ps5_usb_pad_device*>(device.get());
	if (!dev)
		return keyBuffer;

	const usb::common& s = dev->state;
	const u16 b = s.buttons;

	// The sticks: 0..255 with 128 the middle, up being the negative Y (as on a PS3 pad).
	keyBuffer[LSXNeg] = Clamp0To255((127.5f - s.lx) * 2.0f);
	keyBuffer[LSXPos] = Clamp0To255((s.lx - 127.5f) * 2.0f);
	keyBuffer[LSYNeg] = Clamp0To255((s.ly - 127.5f) * 2.0f);
	keyBuffer[LSYPos] = Clamp0To255((127.5f - s.ly) * 2.0f);
	keyBuffer[RSXNeg] = Clamp0To255((127.5f - s.rx) * 2.0f);
	keyBuffer[RSXPos] = Clamp0To255((s.rx - 127.5f) * 2.0f);
	keyBuffer[RSYNeg] = Clamp0To255((s.ry - 127.5f) * 2.0f);
	keyBuffer[RSYPos] = Clamp0To255((127.5f - s.ry) * 2.0f);

	keyBuffer[L2] = std::max<u16>(s.l2, pressed(b & usb::b_l2));
	keyBuffer[R2] = std::max<u16>(s.r2, pressed(b & usb::b_r2));

	const u8 hat = s.hat;
	keyBuffer[Up]    = pressed(hat == 0 || hat == 1 || hat == 7);
	keyBuffer[Right] = pressed(hat == 1 || hat == 2 || hat == 3);
	keyBuffer[Down]  = pressed(hat == 3 || hat == 4 || hat == 5);
	keyBuffer[Left]  = pressed(hat == 5 || hat == 6 || hat == 7);

	keyBuffer[Square]   = pressed(b & usb::b_square);
	keyBuffer[Cross]    = pressed(b & usb::b_cross);
	keyBuffer[Circle]   = pressed(b & usb::b_circle);
	keyBuffer[Triangle] = pressed(b & usb::b_triangle);
	keyBuffer[L1]       = pressed(b & usb::b_l1);
	keyBuffer[R1]       = pressed(b & usb::b_r1);
	keyBuffer[L3]       = pressed(b & usb::b_l3);
	keyBuffer[R3]       = pressed(b & usb::b_r3);
	keyBuffer[Start]    = pressed(b & usb::b_start);
	keyBuffer[Select]   = pressed(b & usb::b_select);
	keyBuffer[PSButton] = pressed(b & usb::b_ps);

	return keyBuffer;
}

pad_preview_values ps5_usb_pad_handler::get_preview_values(const std::unordered_map<u32, u16>& data, const std::vector<std::string>& /*buttons*/)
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

void ps5_usb_pad_handler::assign_players()
{
	static bool s_first = true;
	static std::array<int, usb::max_devices> s_port_of_slot{-1, -1, -1};

	if (s_first)
	{
		s_first = false;
		// PS5SX3 TB18.5: the PS3 Eye probe, with the flag eyeprobe only (ps5_eye_probe.h); a thread of its own that nothing waits for.
		ps5::input::eye_probe::start(Emu.GetTitleID(), Emu.GetTitle());
		usb::set_device_added_callback(on_device_added);
		usb::start(Emu.GetTitleID(), Emu.GetTitle());
		// The devices there at the start get their players now (PS5SX2 waits as long for a guitar at the start).
		usb::wait_first_scan(1000);
	}

	auto& service = ps5::input::pad_service::get();
	service.start();

	std::array<bool, CELL_PAD_MAX_PORT_NUM> used{};

	for (int slot = 0; slot < usb::max_devices; slot++)
	{
		const usb::device_info info = usb::info(slot);

		if (!info.present)
			continue;

		// The player it had before (a re-plug, or the pads set up again), else the first free one from player 2 on: no handler, or a
		// DualSense whose user is not logged in.
		int port = s_port_of_slot[slot];

		if (port < 0 || used[port])
		{
			port = -1;

			for (int i = 1; i < CELL_PAD_MAX_PORT_NUM && port < 0; i++)
			{
				if (used[i])
					continue;

				const cfg_player* p = g_cfg_input.player[i];
				const pad_handler h = p->handler.get();

				if (h == pad_handler::null)
				{
					port = i;
				}
				else if (h == pad_handler::dualsense)
				{
					const int ds = ps5_pad_handler::slot_of_name(p->device.to_string());

					if (ds < 0 || !service.read(ds).user)
						port = i;
				}
				else if (h == pad_handler::ds3 && slot_of_name(p->device.to_string()) == slot)
				{
					port = i;
				}
			}
		}

		if (port < 0)
		{
			ps5::log::warning("USBPAD", "slot %d (%s, %04x:%04x \"%s\"): every player is taken by a logged-in user's controller: not given to the game",
				slot + 1, usb::role_name(info.r), info.vid, info.pid, info.product.c_str());
			continue;
		}

		used[port] = true;
		s_port_of_slot[slot] = port;

		cfg_player* p = g_cfg_input.player[port];
		p->handler.set(pad_handler::ds3);
		p->device.from_string(fmt::format("%s%d", device_prefix, slot + 1));
		p->buddy_device.from_string("");

		std::shared_ptr<PadHandlerBase> handler;
		pad_thread::InitPadConfig(p->config, pad_handler::ds3, handler);

		cfg_pad& c = p->config;
		c.device_class_type.set(info.shown.class_type);
		c.vendor_id.set(info.shown.vid);
		c.product_id.set(info.shown.pid);

		if (info.r != usb::role::pad)
		{
			c.lstickdeadzone.set(0);
			c.rstickdeadzone.set(0);
		}

		// PS5SX3 TB23 (#bugs, 2026-11-15: "after remapping R2 to R1 and R1 to R2 the USB guitar does not follow"): Button Mapping reaches the
		// USB pads too (InitPadConfig above put the handler's defaults back): each changed PS3 button gets the USB pad's button the map names
		{
			std::lock_guard lock(g_button_map_mutex);
			std::string mapped;

			for (const auto& [key, button] : g_button_map)
			{
				if (!usb_button(button))
					continue;

				for (cfg::_base* node : c.get_nodes())
				{
					if (node && node->get_name() == key && node->from_string(button))
					{
						mapped += (mapped.empty() ? "" : ", ") + key + " <- " + button;
						break;
					}
				}
			}

			if (!mapped.empty())
			{
				ps5::log::info("USBPAD", "player %d: Button Mapping: %s", port + 1, mapped.c_str());
			}
		}

		ps5::log::info("USBPAD", "player %d: %s (slot %d, %s, %04x:%04x \"%s\"): shown to the game as %04x:%04x, %s class (%s)", port + 1,
			fmt::format("%s%d", device_prefix, slot + 1).c_str(), slot + 1, usb::role_name(info.r), info.vid, info.pid, info.product.c_str(),
			info.shown.vid, info.shown.pid, class_name(info.shown.class_type), info.shown.why);
	}
}
