// RPCS3-PS5: the console's controllers, opened once and shared.
//
// The console's pad service gives one handle per user and refuses a second open of the same user's pad, so what
// reads the controllers (RPCS3's pad handler while a game runs, the shelf when none does) goes through this one
// object. Slot 0 is the user that started the title; slots 1 to 3 are the other logged-in users, in the console's
// order. A slot's pad is opened when its user exists and stays open until the title leaves.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/input/ps5_pad_sce.h"

#include <array>
#include <mutex>

namespace ps5::input
{
	constexpr int max_pads = 4;

	// One read of a slot: a copy, taken under the service's lock.
	struct pad_sample
	{
		bool user = false;      // a user is logged in for the slot
		bool open = false;      // the slot's pad is open
		bool connected = false; // the pad reports itself connected (and the system has not taken it)
		bool valid = false;     // data holds a state the console gave
		bool system_menu = false; // the console's own menu has the pad (data is then an untouched pad)
		sce_pad_data data{};    // acceleration in G
		unsigned long long read_ms = 0; // log::uptime_ms() of the console read (0: none)
	};

	class pad_service
	{
	public:
		static pad_service& get();

		// Starts the user and pad services, once. False when the console refused (the reason is logged); the calls
		// after that keep returning false quickly.
		bool start();

		// Asks the console for the login users again (at most once a second, unless forced) and opens the pads of
		// slots that got a user. A user that left closes its slot.
		void refresh_users(bool force = false);

		// The slot's latest state.
		pad_sample read(int slot);

		// Output: rumble (0 to 255 each) and the light bar. Sent only when the value changed or force is set.
		void vibrate(int slot, uint8_t large, uint8_t small, bool force = false);
		void light_bar(int slot, uint8_t r, uint8_t g, uint8_t b);
		void reset_light_bar(int slot);

		// PS5SX3 TB12 (ps5_pad_flow.h): the pad handler gave RPCS3's pad of `slot` the state read at `read_ms`; the game read port `port`'s
		// state (cellPadGetData). Port 0 / slot 0 feed the [PAD] line every 10 s.
		void note_applied(int slot, unsigned long long read_ms);
		void note_delivered(int port);

		// For the log and the tests.
		int32_t user_id(int slot) const;
		int32_t handle(int slot) const;
		bool started() const;

	private:
		struct slot_state
		{
			int32_t user_id = -1;
			int32_t handle = -1;
			unsigned long long next_open_ms = 0; // an open that failed waits until then
			unsigned open_failures = 0;
			bool connected = false;              // as last logged
			bool motion_on = false;
			uint8_t large = 0;
			uint8_t small = 0;
			bool vibration_known = false;
			bool logged_first = false;
			// TB15.3: scePadSetVibrationMode's answer as last logged for this slot (-1: never logged), and whether the first motor
			// command the pad took has been logged
			int64_t vibration_mode_logged = -1;
			bool logged_first_vibration = false;
			// The acceleration's unit is decided from the first samples: G, or m/s^2.
			unsigned unit_samples = 0;
			double unit_sum = 0.0;
			bool accel_in_ms2 = false;
			bool unit_decided = false;
		};

		void refresh_users_locked(bool force);
		void open_locked(int slot);
		void close_locked(int slot);
		pad_sample read_console(int slot);

		mutable std::mutex m_mutex;
		bool m_tried = false;
		bool m_started = false;
		unsigned long long m_next_refresh_ms = 0;
		int32_t m_initial_user = -1;
		std::array<slot_state, max_pads> m_slots{};
	};
}
