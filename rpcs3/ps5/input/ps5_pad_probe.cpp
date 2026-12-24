// RPCS3-PS5: the pad checks boot.txt can ask for (see ps5_pad_probe.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/input/ps5_pad_probe.h"
#include "ps5/input/ps5_pad_service.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef RPCS3_PS5_HOST
#include "Emu/Io/PadHandler.h"
#include "Emu/Io/pad_config.h"
#include "Emu/Io/pad_types.h"
#include "Input/pad_thread.h"
#endif

namespace ps5::input
{
	namespace
	{
		namespace pb = sce_pad_button;

		struct button_name
		{
			uint32_t mask;
			const char* name;
		};

		constexpr button_name button_names[] = {
			{pb::cross, "CROSS"}, {pb::circle, "CIRCLE"}, {pb::square, "SQUARE"}, {pb::triangle, "TRIANGLE"},
			{pb::up, "UP"}, {pb::down, "DOWN"}, {pb::left, "LEFT"}, {pb::right, "RIGHT"},
			{pb::l1, "L1"}, {pb::r1, "R1"}, {pb::l2, "L2 (digital)"}, {pb::r2, "R2 (digital)"},
			{pb::l3, "L3"}, {pb::r3, "R3"}, {pb::options, "OPTIONS"}, {pb::touch_pad, "TOUCHPAD"},
		};

		std::string names_of(uint32_t buttons)
		{
			std::string out;

			for (const button_name& b : button_names)
			{
				if (buttons & b.mask)
				{
					out += out.empty() ? "" : "+";
					out += b.name;
				}
			}

			return out.empty() ? "-" : out;
		}

		void sleep_ms(unsigned ms)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(ms));
		}
	}

	pad_check_result pad_probe(unsigned seconds)
	{
		pad_check_result result;
		pad_service& service = pad_service::get();

		if (!service.start())
		{
			result.text = "the console's pad service did not start";
			return result;
		}

		log::info("PAD", "probe: %u s: press every button, move both sticks, squeeze both triggers, touch the pad, tilt it", seconds);
		platform::notify(fmt::format("RPCS3 pad test, %u s: press the buttons, move the sticks, tilt the pad", seconds));

		struct slot_watch
		{
			bool connected = false;
			bool seen_any = false;
			uint32_t last_buttons = 0xffffffff;
			uint32_t last_sig = 0xffffffff;
			uint32_t seen_buttons = 0;
			unsigned l2_max = 0, r2_max = 0;
			unsigned lx_min = 255, lx_max = 0, ly_min = 255, ly_max = 0, rx_min = 255, rx_max = 0, ry_min = 255, ry_max = 0;
			bool touched = false;
			unsigned long long next_sensor_ms = 0;
			unsigned long long next_line_ms = 0;
			unsigned long long connected_at_ms = 0;
			unsigned output_step = 0;
		};

		std::array<slot_watch, max_pads> watch;
		const unsigned long long start = log::uptime_ms();
		const unsigned long long end = start + static_cast<unsigned long long>(seconds) * 1000;
		unsigned connected_slots = 0;

		while (log::uptime_ms() < end && !platform::exit_requested())
		{
			const unsigned long long now = log::uptime_ms();

			for (int slot = 0; slot < max_pads; slot++)
			{
				slot_watch& w = watch[static_cast<size_t>(slot)];
				const pad_sample sample = service.read(slot);

				if (!sample.connected)
				{
					w.connected = false;
					continue;
				}

				const sce_pad_data& d = sample.data;

				if (!w.connected)
				{
					w.connected = true;
					w.connected_at_ms = now;
					w.output_step = 0;

					if (!w.seen_any)
					{
						w.seen_any = true;
						connected_slots++;
					}
				}

				w.seen_buttons |= d.buttons;
				w.l2_max = std::max<unsigned>(w.l2_max, d.l2);
				w.r2_max = std::max<unsigned>(w.r2_max, d.r2);
				w.lx_min = std::min<unsigned>(w.lx_min, d.left_stick_x);
				w.lx_max = std::max<unsigned>(w.lx_max, d.left_stick_x);
				w.ly_min = std::min<unsigned>(w.ly_min, d.left_stick_y);
				w.ly_max = std::max<unsigned>(w.ly_max, d.left_stick_y);
				w.rx_min = std::min<unsigned>(w.rx_min, d.right_stick_x);
				w.rx_max = std::max<unsigned>(w.rx_max, d.right_stick_x);
				w.ry_min = std::min<unsigned>(w.ry_min, d.right_stick_y);
				w.ry_max = std::max<unsigned>(w.ry_max, d.right_stick_y);
				w.touched = w.touched || d.touch_count > 0;

				// A line when the state changed (sticks and triggers in coarse steps: their noise is not a change), at
				// most 20 a second.
				const uint32_t sig = (static_cast<uint32_t>(d.left_stick_x >> 4) << 0) | (static_cast<uint32_t>(d.left_stick_y >> 4) << 4) |
					(static_cast<uint32_t>(d.right_stick_x >> 4) << 8) | (static_cast<uint32_t>(d.right_stick_y >> 4) << 12) |
					(static_cast<uint32_t>(d.l2 >> 5) << 16) | (static_cast<uint32_t>(d.r2 >> 5) << 19) |
					(static_cast<uint32_t>(d.touch_count) << 22);

				if ((d.buttons != w.last_buttons || sig != w.last_sig) && now >= w.next_line_ms)
				{
					w.last_buttons = d.buttons;
					w.last_sig = sig;
					w.next_line_ms = now + 50;
					log::info("PAD", "probe slot %d: %s (0x%08x) L(%u,%u) R(%u,%u) L2 %u R2 %u touch %u", slot, names_of(d.buttons).c_str(),
						static_cast<unsigned>(d.buttons), static_cast<unsigned>(d.left_stick_x), static_cast<unsigned>(d.left_stick_y),
						static_cast<unsigned>(d.right_stick_x), static_cast<unsigned>(d.right_stick_y), static_cast<unsigned>(d.l2),
						static_cast<unsigned>(d.r2), static_cast<unsigned>(d.touch_count));
				}

				if (d.touch_count > 0 && now >= w.next_line_ms)
				{
					log::info("PAD", "probe slot %d: touch %u: (%u,%u) id %u%s", slot, static_cast<unsigned>(d.touch_count),
						static_cast<unsigned>(d.touch[0].x), static_cast<unsigned>(d.touch[0].y), static_cast<unsigned>(d.touch[0].id),
						d.touch_count > 1 ? " and a second finger" : "");
					w.next_line_ms = now + 250;
				}

				// The sensors every two seconds: at rest flat, acceleration should read about (0, 1, 0) G with a DualSense on a
				// table (the desktop handlers' frame), and the gyro about 0.
				if (now >= w.next_sensor_ms)
				{
					w.next_sensor_ms = now + 2000;
					log::info("PAD", "probe slot %d: accel(%.3f %.3f %.3f) G, gyro(%.3f %.3f %.3f) rad/s, orientation(%.3f %.3f %.3f %.3f)", slot,
						static_cast<double>(d.acceleration[0]), static_cast<double>(d.acceleration[1]), static_cast<double>(d.acceleration[2]),
						static_cast<double>(d.angular_velocity[0]), static_cast<double>(d.angular_velocity[1]),
						static_cast<double>(d.angular_velocity[2]), static_cast<double>(d.orientation[0]), static_cast<double>(d.orientation[1]),
						static_cast<double>(d.orientation[2]), static_cast<double>(d.orientation[3]));
				}

				// Output once per connection: the strong motor, the weak one, then the light bar's colours.
				const unsigned long long since = now - w.connected_at_ms;

				struct step
				{
					unsigned long long at_ms;
					int kind; // 0 strong, 1 weak, 2 stop, 3 red, 4 green, 5 blue, 6 reset
				};
				static constexpr step steps[] = {{600, 0}, {1100, 2}, {1400, 1}, {1900, 2}, {2200, 3}, {2700, 4}, {3200, 5}, {3700, 6}};

				if (w.output_step < std::size(steps) && since >= steps[w.output_step].at_ms)
				{
					switch (steps[w.output_step].kind)
					{
					case 0: service.vibrate(slot, 220, 0, true); break;
					case 1: service.vibrate(slot, 0, 220, true); break;
					case 2: service.vibrate(slot, 0, 0, true); break;
					case 3: service.light_bar(slot, 255, 0, 0); break;
					case 4: service.light_bar(slot, 0, 255, 0); break;
					case 5: service.light_bar(slot, 0, 0, 255); break;
					default: service.reset_light_bar(slot); break;
					}

					w.output_step++;
				}
			}

			sleep_ms(4);
		}

		// The summary: what was seen, per pad that connected.
		std::string all_text;

		for (int slot = 0; slot < max_pads; slot++)
		{
			const slot_watch& w = watch[static_cast<size_t>(slot)];

			if (!w.seen_any)
			{
				continue;
			}

			std::string missing;

			for (const button_name& b : button_names)
			{
				if (!(w.seen_buttons & b.mask))
				{
					missing += missing.empty() ? "" : " ";
					missing += b.name;
				}
			}

			const std::string line = fmt::format("slot %d: seen %s; not seen: %s; L2 max %u, R2 max %u; left stick x %u..%u y %u..%u, right stick x %u..%u y %u..%u; touch %s",
				slot, names_of(w.seen_buttons), missing.empty() ? "nothing missing" : missing, w.l2_max, w.r2_max, w.lx_min, w.lx_max,
				w.ly_min, w.ly_max, w.rx_min, w.rx_max, w.ry_min, w.ry_max, w.touched ? "yes" : "no");
			log::info("PAD", "probe summary: %s", line.c_str());
			all_text += all_text.empty() ? "" : " | ";
			all_text += line;
		}

		result.ok = connected_slots > 0;
		result.text = result.ok ? fmt::format("%u pad(s) connected. %s", connected_slots, all_text) : std::string("no pad connected (is a user logged in with a controller?)");
		return result;
	}
}

#ifdef RPCS3_PS5_HOST

namespace ps5::input
{
	namespace
	{
		constexpr const char* fake_state_file = "fake-pad.txt";
		constexpr const char* fake_out_file = "fake-pad-out.txt";

		// The fake controller's state: words of the harness's fake-pad.txt (see tools/ps5/host/sce_host.cpp).
		struct fake_state
		{
			bool connected = true;
			unsigned buttons = 0;
			int lx = 128, ly = 128, rx = 128, ry = 128;
			int l2 = 0, r2 = 0;
			int touch = 0;
			float ax = 0, ay = 0, az = 0;
			float gx = 0, gy = 0, gz = 0;
		};

		void write_fake(const fake_state& s)
		{
			if (std::FILE* f = std::fopen(fake_state_file, "w"))
			{
				std::fprintf(f, "connected=%d buttons=0x%x lx=%d ly=%d rx=%d ry=%d l2=%d r2=%d touch=%d ax=%f ay=%f az=%f gx=%f gy=%f gz=%f\n",
					s.connected ? 1 : 0, s.buttons, s.lx, s.ly, s.rx, s.ry, s.l2, s.r2, s.touch, static_cast<double>(s.ax),
					static_cast<double>(s.ay), static_cast<double>(s.az), static_cast<double>(s.gx), static_cast<double>(s.gy),
					static_cast<double>(s.gz));
				std::fclose(f);
			}
		}

		// The last line of the fake's output file that starts with prefix, or "".
		std::string last_output(const char* prefix)
		{
			std::string found;

			if (std::FILE* f = std::fopen(fake_out_file, "r"))
			{
				char line[256];

				while (std::fgets(line, sizeof(line), f))
				{
					if (std::strncmp(line, prefix, std::strlen(prefix)) == 0)
					{
						found = line;
					}
				}

				std::fclose(f);
			}

			return found;
		}
	}

	pad_check_result pad_selftest(std::string_view unit)
	{
		pad_check_result result;
		const bool ms2 = unit == "ms2";
		const float one_g = ms2 ? 9.80665f : 1.0f;

		unsigned checks = 0;
		unsigned failed = 0;

		const auto check = [&](bool ok, const std::string& what)
		{
			checks++;

			if (ok)
			{
				log::info("PADTEST", "ok: %s", what.c_str());
			}
			else
			{
				failed++;
				log::error("PADTEST", "FAILED: %s", what.c_str());
			}
		};

		// The pad RPCS3 gives a game, set up the way pad_thread::Init() does it for players 1 and 2.
		std::remove(fake_out_file);
		write_fake(fake_state{});

		g_cfg_input_configs.load();
		g_cfg_input.load("", "");

		std::shared_ptr<PadHandlerBase> handler;

		for (usz i = 0; i < 2; i++)
		{
			pad_thread::InitPadConfig(g_cfg_input.player[i]->config, g_cfg_input.player[i]->handler, handler);
		}

		g_cfg_input.load("", "");

		check(g_cfg_input.player[0]->handler.get() == pad_handler::dualsense && g_cfg_input.player[0]->device.to_string() == "DualSense Pad #1",
			"the default input configuration on the console is the DualSense handler, device \"DualSense Pad #1\" for player 1");
		check(g_cfg_input.player[3]->device.to_string() == "DualSense Pad #4", "player 4 is \"DualSense Pad #4\"");

		check(handler && handler->m_type == pad_handler::dualsense, "pad_thread::GetHandler(dualsense) is the console's pad handler");
		handler->Init();

		const u32 capabilities = CELL_PAD_CAPABILITY_PS3_CONFORMITY | CELL_PAD_CAPABILITY_PRESS_MODE | CELL_PAD_CAPABILITY_ACTUATOR | CELL_PAD_CAPABILITY_SENSOR_MODE;
		std::array<std::shared_ptr<Pad>, 2> pads;

		for (u32 i = 0; i < 2; i++)
		{
			pads[i] = std::make_shared<Pad>(pad_handler::dualsense, i, CELL_PAD_STATUS_DISCONNECTED, capabilities, CELL_PAD_DEV_TYPE_STANDARD);
			check(handler->bindPadToDevice(pads[i]), fmt::format("player %u binds to the console's pad handler", i + 1));
		}

		const std::shared_ptr<Pad>& pad = pads[0];

		const std::vector<pad_list_entry> devices = handler->list_devices();
		check(devices.size() == 4 && devices[0].name == "DualSense Pad #1" && devices[3].name == "DualSense Pad #4", "four devices are listed, DualSense Pad #1 to #4");

		const auto poll = [&](const fake_state& s, unsigned times = 3)
		{
			write_fake(s);

			for (unsigned i = 0; i < times; i++)
			{
				handler->process();
			}
		};

		const auto find_button = [&](u32 offset, u32 code) -> const Button*
		{
			for (const Button& b : pad->m_buttons)
			{
				if (b.m_offset == offset && b.m_outKeyCode == code)
				{
					return &b;
				}
			}

			return nullptr;
		};

		const auto down = [&](u32 offset, u32 code)
		{
			const Button* b = find_button(offset, code);
			return b && b->m_pressed && b->m_value > 0;
		};

		const auto value_of = [&](u32 offset, u32 code) -> unsigned
		{
			const Button* b = find_button(offset, code);
			return b ? b->m_value : 9999;
		};

		struct pad_button
		{
			const char* name;
			u32 sce_mask;
			u32 offset;
			u32 code;
		};

		const pad_button all_buttons[] = {
			{"Cross", pb::cross, CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CROSS},
			{"Circle", pb::circle, CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CIRCLE},
			{"Square", pb::square, CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_SQUARE},
			{"Triangle", pb::triangle, CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_TRIANGLE},
			{"Up", pb::up, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_UP},
			{"Down", pb::down, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_DOWN},
			{"Left", pb::left, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_LEFT},
			{"Right", pb::right, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_RIGHT},
			{"L1", pb::l1, CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L1},
			{"R1", pb::r1, CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R1},
			{"L3", pb::l3, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_L3},
			{"R3", pb::r3, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_R3},
			{"Start (Options)", pb::options, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_START},
			{"Select (Touch Pad)", pb::touch_pad, CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_SELECT},
		};

		// 1. At rest: connected, nothing pressed, sticks centred, the sensors' resting values (a pad flat on a table:
		//    1 G along its Y axis, as the desktop handlers see a DualSense).
		fake_state rest;
		rest.ay = one_g;
		poll(rest, 20);
		check(pad->is_connected(), "a connected fake pad is a connected pad for the game");
		check(!pads[1]->is_connected(), "player 2 (no second user) is not connected");

		bool nothing = true;

		for (const pad_button& b : all_buttons)
		{
			nothing = nothing && !down(b.offset, b.code);
		}

		check(nothing, "at rest no button is pressed");
		check(pad->m_sticks[0].m_value >= 126 && pad->m_sticks[0].m_value <= 130 && pad->m_sticks[1].m_value >= 126 && pad->m_sticks[1].m_value <= 130 &&
			pad->m_sticks[2].m_value >= 126 && pad->m_sticks[2].m_value <= 130 && pad->m_sticks[3].m_value >= 126 && pad->m_sticks[3].m_value <= 130,
			fmt::format("at rest the sticks are centred (%u %u %u %u)", pad->m_sticks[0].m_value, pad->m_sticks[1].m_value, pad->m_sticks[2].m_value, pad->m_sticks[3].m_value));
		check(pad->m_sensors[1].m_value == DEFAULT_MOTION_Y && pad->m_sensors[0].m_value == 512 && pad->m_sensors[2].m_value == 512,
			fmt::format("a pad flat on a table reads 1 G on the game's Y sensor, in %s (%u %u %u)", ms2 ? "m/s^2" : "G", pad->m_sensors[0].m_value, pad->m_sensors[1].m_value, pad->m_sensors[2].m_value));

		// 2. Each button alone is that button and no other.
		for (const pad_button& pressed_button : all_buttons)
		{
			fake_state s = rest;
			s.buttons = pressed_button.sce_mask;
			poll(s, 2);

			bool exact = down(pressed_button.offset, pressed_button.code);

			for (const pad_button& other : all_buttons)
			{
				if (&other != &pressed_button)
				{
					exact = exact && !down(other.offset, other.code);
				}
			}

			check(exact, fmt::format("%s alone is the game's %s alone", pressed_button.name, pressed_button.name));
		}

		// 3. The PS button chord (L1 + R1 + touch pad) is what the desktop's PS button is: the home menu.
		{
			fake_state s = rest;
			s.buttons = pb::l1 | pb::r1 | pb::touch_pad;
			poll(s, 2);
			const Button* ps = find_button(CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_PS);
			check(ps && ps->m_pressed, "L1 + R1 + touch pad is the PS button");
			s.buttons = pb::l1 | pb::r1;
			poll(s, 2);
			ps = find_button(CELL_PAD_BTN_OFFSET_DIGITAL1, CELL_PAD_CTRL_PS);
			check(ps && !ps->m_pressed, "L1 + R1 alone is not");
		}

		// 4. Triggers are analog.
		{
			fake_state s = rest;
			s.l2 = 255;
			s.r2 = 128;
			poll(s, 2);
			const unsigned l2 = value_of(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L2);
			const unsigned r2 = value_of(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R2);
			check(down(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L2) && l2 == 255, fmt::format("L2 fully pressed is 255 (%u)", l2));
			check(down(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R2) && r2 >= 126 && r2 <= 130, fmt::format("R2 half pressed is about 128 (%u)", r2));
			poll(rest, 2);
			check(!down(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_L2) && !down(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_R2), "triggers released");
		}

		// 5. Sticks (0 = left/up, 255 = right/down, for the console's pad and for the game). One axis at a time: a real stick's gate
		// is round, so RPCS3 keeps a push into a corner inside the circle (its "squircling"), which the last check looks at.
		{
			fake_state s = rest;
			s.lx = 255;
			poll(s, 2);
			check(pad->m_sticks[0].m_value >= 250 && pad->m_sticks[1].m_value >= 126 && pad->m_sticks[1].m_value <= 130,
				fmt::format("left stick pushed right: x %u, y %u", pad->m_sticks[0].m_value, pad->m_sticks[1].m_value));

			s = rest;
			s.ly = 0;
			poll(s, 2);
			check(pad->m_sticks[1].m_value <= 5 && pad->m_sticks[0].m_value >= 126 && pad->m_sticks[0].m_value <= 130,
				fmt::format("left stick pushed up: y %u (0 is up for the game), x %u", pad->m_sticks[1].m_value, pad->m_sticks[0].m_value));

			s = rest;
			s.rx = 0;
			poll(s, 2);
			check(pad->m_sticks[2].m_value <= 5 && pad->m_sticks[3].m_value >= 126 && pad->m_sticks[3].m_value <= 130,
				fmt::format("right stick pushed left: x %u, y %u", pad->m_sticks[2].m_value, pad->m_sticks[3].m_value));

			s = rest;
			s.ry = 255;
			poll(s, 2);
			check(pad->m_sticks[3].m_value >= 250 && pad->m_sticks[2].m_value >= 126 && pad->m_sticks[2].m_value <= 130,
				fmt::format("right stick pushed down: y %u, x %u", pad->m_sticks[3].m_value, pad->m_sticks[2].m_value));

			s = rest;
			s.lx = 130; // 2.5 from the middle: the noise of a stick at rest
			poll(s, 2);
			check(pad->m_sticks[0].m_value >= 126 && pad->m_sticks[0].m_value <= 130, fmt::format("the noise of a stick at rest stays near the middle: x %u", pad->m_sticks[0].m_value));

			s = rest;
			s.lx = 255;
			s.ly = 0;
			poll(s, 2);
			check(pad->m_sticks[0].m_value > 200 && pad->m_sticks[0].m_value < 255 && pad->m_sticks[1].m_value > 0 && pad->m_sticks[1].m_value < 55,
				fmt::format("a push into the corner stays inside the round gate: x %u, y %u", pad->m_sticks[0].m_value, pad->m_sticks[1].m_value));
		}

		// 6. While the console's menu has the pad, the game sees a pad that is there and untouched.
		{
			fake_state s = rest;
			s.buttons = pb::cross | 0x80000000u;
			s.lx = 255;
			poll(s, 2);
			check(pad->is_connected() && !down(CELL_PAD_BTN_OFFSET_DIGITAL2, CELL_PAD_CTRL_CROSS) && pad->m_sticks[0].m_value <= 130,
				"an intercepted pad stays connected and reports no input");
		}

		// 7. Motion: the gyro's yaw and the acceleration reach the game's sensors, signed as the desktop DualSense handler does.
		{
			fake_state s = rest;
			s.gy = 1.0f;        // rad/s
			s.ax = 0.5f * one_g;
			poll(s, 2);
			const f32 deg = 1.0f * 180.0f / std::numbers::pi_v<f32>;
			const u16 want_g = PadHandlerBase::Clamp0To1023(-deg * (123.f / 90.f) + 512);
			const u16 want_x = PadHandlerBase::Clamp0To1023(-0.5f * MOTION_ONE_G + 512);
			check(pad->m_sensors[3].m_value == want_g, fmt::format("1 rad/s of yaw is %u on the game's gyro (%u)", want_g, pad->m_sensors[3].m_value));
			check(pad->m_sensors[0].m_value == want_x, fmt::format("half a G on the X axis is %u (%u)", want_x, pad->m_sensors[0].m_value));
		}

		// 8. Rumble: the game's motors reach the console's; nothing else is sent (the light bar stays the console's).
		{
			pad->m_vibrate_motors[0].value = 200;
			poll(rest, 2);
			unsigned large = 0, small = 0;
			check(std::sscanf(last_output("vibration").c_str(), "vibration %u %u", &large, &small) == 2 && large > 100 && small == 0,
				fmt::format("the strong motor at 200 reaches the console: %u %u", large, small));

			pad->m_vibrate_motors[1].value = 1;
			poll(rest, 2);
			check(std::sscanf(last_output("vibration").c_str(), "vibration %u %u", &large, &small) == 2 && small == 255,
				fmt::format("the weak motor is on or off: %u %u", large, small));

			pad->m_vibrate_motors[0].value = 0;
			pad->m_vibrate_motors[1].value = 0;
			poll(rest, 2);
			check(std::sscanf(last_output("vibration").c_str(), "vibration %u %u", &large, &small) == 2 && large == 0 && small == 0,
				"both motors off reach the console");
			check(last_output("lightbar").empty(), "the light bar is left to the console");

			handler->SetPadData("DualSense Pad #1", 0, 0, 0, 1, 2, 3, false, false, 0);
			check(last_output("lightbar 1 2 3").empty() == false, "a colour asked for reaches the light bar");
		}

		// 9. A controller that goes away is a disconnected pad for the game, and comes back.
		{
			fake_state s = rest;
			s.connected = false;
			poll(s, 2);
			check(!pad->is_connected(), "a controller that reports itself not connected is a disconnected pad");
			poll(rest, 2);
			check(pad->is_connected(), "and connected again when it is back");
		}

		check(!pads[1]->is_connected(), "player 2 stayed disconnected throughout");

		result.ok = failed == 0;
		result.text = fmt::format("%u checks, %u failed (acceleration in %s)", checks, failed, ms2 ? "m/s^2" : "G");
		return result;
	}
}

#endif
