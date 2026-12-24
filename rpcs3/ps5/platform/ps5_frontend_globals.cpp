// RPCS3-PS5: what the core expects from its frontend besides the callbacks.
//
// The desktop frontend defines these in rpcs3.cpp (the input-configuration override), rpcs3qt/main_window.cpp
// (qt_events_aware_op) and rpcs3qt/pad_settings_dialog.cpp (the input configurations list); the PS5 frontend has
// none of those files.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_platform.h"

#include "Emu/Io/pad_config.h"
#include "Utilities/Thread.h"

#include <chrono>
#include <functional>
#include <string>
#include <thread>

// No command line on the PS5: the input configuration is the one pad_config selects.
std::string g_input_config_override;

cfg_input_configurations g_cfg_input_configs;

// Waits until wrapped_op() returns true, checking every repeat_duration_ms. The desktop version keeps the Qt event
// loop turning meanwhile; on the main thread this one runs the main-thread tasks instead, which is what work posted
// with call_from_main_thread waits for.
void qt_events_aware_op(int repeat_duration_ms, std::function<bool()> wrapped_op)
{
	ensure(wrapped_op);

	const bool on_main = thread_ctrl::is_main();

	while (!wrapped_op())
	{
		if (on_main)
		{
			ps5::platform::run_main_thread_tasks();
		}

		if (repeat_duration_ms == 0)
		{
			std::this_thread::yield();
		}
		else if (thread_ctrl::get_current())
		{
			thread_ctrl::wait_for(repeat_duration_ms * 1000);
		}
		else
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(repeat_duration_ms));
		}
	}
}
