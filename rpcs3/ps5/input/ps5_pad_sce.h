// RPCS3-PS5: the console's user and pad services, as the pad service calls them.
//
// Exported by libSceUserService and libScePad (named by the payload SDK's stub libraries, which the title links
// against with --as-needed); the SDK's headers do not declare them. The signatures and the layout of the pad state
// follow the public PS4-era homebrew documentation, which the PS5 keeps (the same rule as ps5_sce.h). No Sony header is
// used. The pad state's tail is not needed: the buffer the console writes into is made larger than any layout of it
// (sce_pad_data::tail), so a longer state cannot run past it.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>

extern "C"
{
	// The state of one pad, as scePadReadState() fills it. The offsets are checked below; connected is the byte
	// the PCSX2 port's second-player code reads on the console.
	struct sce_pad_touch
	{
		uint16_t x;        // 0 to 1919
		uint16_t y;        // 0 to 1079 (DualSense), 941 (DualShock 4)
		uint8_t id;
		uint8_t reserved[3];
	};

	struct sce_pad_data
	{
		uint32_t buttons;              // 0x00: sce_pad_button bits
		uint8_t left_stick_x;          // 0x04: 0 left, 255 right, about 128 in the middle
		uint8_t left_stick_y;          // 0x05: 0 up, 255 down
		uint8_t right_stick_x;         // 0x06
		uint8_t right_stick_y;         // 0x07
		uint8_t l2;                    // 0x08: analog trigger, 0 to 255
		uint8_t r2;                    // 0x09
		uint8_t analog_padding[2];     // 0x0a
		float orientation[4];          // 0x0c: quaternion x, y, z, w
		float acceleration[3];         // 0x1c: in G (auto-detected in ps5_pad_service.cpp)
		float angular_velocity[3];     // 0x28: rad/s
		uint8_t touch_count;           // 0x34: 0 to 2
		uint8_t touch_reserved[3];     // 0x35
		uint32_t touch_reserved1;      // 0x38
		sce_pad_touch touch[2];        // 0x3c
		uint8_t connected;             // 0x4c
		uint8_t connected_padding[3];  // 0x4d
		uint32_t timestamp_lo;         // 0x50: a 64-bit time stamp, kept as two halves so that no alignment moves the fields
		uint32_t timestamp_hi;         // 0x54
		uint8_t tail[184];             // room for what follows in the console's layout (0x58 on)
	};

	static_assert(offsetof(sce_pad_data, buttons) == 0x00);
	static_assert(offsetof(sce_pad_data, left_stick_x) == 0x04);
	static_assert(offsetof(sce_pad_data, right_stick_y) == 0x07);
	static_assert(offsetof(sce_pad_data, l2) == 0x08);
	static_assert(offsetof(sce_pad_data, r2) == 0x09);
	static_assert(offsetof(sce_pad_data, orientation) == 0x0c);
	static_assert(offsetof(sce_pad_data, acceleration) == 0x1c);
	static_assert(offsetof(sce_pad_data, angular_velocity) == 0x28);
	static_assert(offsetof(sce_pad_data, touch_count) == 0x34);
	static_assert(offsetof(sce_pad_data, touch) == 0x3c);
	static_assert(offsetof(sce_pad_data, connected) == 0x4c);
	static_assert(offsetof(sce_pad_data, timestamp_lo) == 0x50);
	static_assert(sizeof(sce_pad_data) >= 0x100); // longer than the console's state

	struct sce_pad_vibration_param
	{
		uint8_t large_motor;   // the strong (low-frequency) motor
		uint8_t small_motor;   // the weak (high-frequency) motor
	};

	struct sce_pad_light_bar_param
	{
		uint8_t r, g, b;
		uint8_t reserved;
	};

	struct sce_user_service_initialize_params
	{
		int32_t priority;
	};

	// Four login slots; -1 is an empty one.
	struct sce_user_service_login_user_id_list
	{
		int32_t user_id[4];
	};

	int32_t sceUserServiceInitialize(const sce_user_service_initialize_params* params);
	int32_t sceUserServiceGetInitialUser(int32_t* user_id);
	int32_t sceUserServiceGetLoginUserIdList(sce_user_service_login_user_id_list* list);

	int32_t scePadInit(void);
	// Type 0 is the standard pad, index 0; the parameter is unused (null). Returns a handle (>= 0), or an error (< 0).
	int32_t scePadOpen(int32_t user_id, int32_t type, int32_t index, const void* param);
	int32_t scePadClose(int32_t handle);
	// The latest state (0 on success).
	int32_t scePadReadState(int32_t handle, sce_pad_data* data);
	int32_t scePadSetVibration(int32_t handle, const sce_pad_vibration_param* param);
	// PS5SX3 TB19.3: 1 advanced (the DualSense's haptics, where scePadOpen leaves it: scePadSetVibration answers 0 and nothing moves),
	// 2 compatible (the two motors). Imported (NID W2G-yoyMF5U; the SDK's libScePad stub has it) instead of looked up at run time,
	// which never found it on a console (ps5_pad_service.cpp, ps5_pad_vibration.h).
	int32_t scePadSetVibrationMode(int32_t handle, int32_t mode);
	int32_t scePadSetLightBar(int32_t handle, const sce_pad_light_bar_param* param);
	int32_t scePadResetLightBar(int32_t handle);
	int32_t scePadSetMotionSensorState(int32_t handle, bool enable);
}

namespace ps5::input
{
	// sce_pad_data::buttons
	namespace sce_pad_button
	{
		constexpr uint32_t l3 = 0x00000002;
		constexpr uint32_t r3 = 0x00000004;
		constexpr uint32_t options = 0x00000008;
		constexpr uint32_t up = 0x00000010;
		constexpr uint32_t right = 0x00000020;
		constexpr uint32_t down = 0x00000040;
		constexpr uint32_t left = 0x00000080;
		constexpr uint32_t l2 = 0x00000100;
		constexpr uint32_t r2 = 0x00000200;
		constexpr uint32_t l1 = 0x00000400;
		constexpr uint32_t r1 = 0x00000800;
		constexpr uint32_t triangle = 0x00001000;
		constexpr uint32_t circle = 0x00002000;
		constexpr uint32_t cross = 0x00004000;
		constexpr uint32_t square = 0x00008000;
		constexpr uint32_t touch_pad = 0x00100000;
		constexpr uint32_t intercepted = 0x80000000; // the system has the pad (its menu is open)
	}
}
