// RPCS3-PS5: the pad checks boot.txt can ask for.
//
//   pad-probe [seconds]   on the console: logs what its controllers report while someone presses buttons, moves the sticks
//                         and tilts the pad (default 30 s, 1 to 600), pulses the rumble and the light bar once, and ends with
//                         the list of buttons that were seen. This is how the layout of the console's pad data is checked
//                         against a real DualSense.
//   pad-selftest [g|ms2]  in the host harness only (RPCS3_PS5_HOST): a fake controller (tools/ps5/host/sce_host.cpp) drives
//                         RPCS3's own pad handler through a script, and the pad RPCS3 hands to a game is checked: buttons,
//                         sticks, triggers, motion, rumble, disconnects. "g" and "ms2" say what unit the fake's acceleration
//                         is in (the pad service finds out by itself).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string>
#include <string_view>

namespace ps5::input
{
	struct pad_check_result
	{
		bool ok = false;
		std::string text;
	};

	pad_check_result pad_probe(unsigned seconds);

#ifdef RPCS3_PS5_HOST
	pad_check_result pad_selftest(std::string_view unit);
#endif
}
