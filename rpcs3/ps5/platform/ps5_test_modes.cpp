// RPCS3-PS5: test modes (see ps5_test_modes.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_test_modes.h"

#include <chrono>
#include <mutex>

namespace
{
	std::mutex s_mutex;
	std::string s_text;
	std::chrono::steady_clock::time_point s_changed{};
	unsigned s_show_seconds = 4;
}

namespace ps5::modes
{
	void set_text(const std::string& text)
	{
		std::lock_guard lock(s_mutex);
		s_text = text;
		s_changed = std::chrono::steady_clock::now();
	}

	void set_show_seconds(unsigned seconds)
	{
		std::lock_guard lock(s_mutex);
		s_show_seconds = seconds;
	}

	std::string text()
	{
		std::lock_guard lock(s_mutex);
		return s_text;
	}
}

// The overlay's MODE line: the mode for "Test Mode Text Seconds" after it changes (the first one at the game's start), then nothing.
std::string ps5_test_mode_text()
{
	std::lock_guard lock(s_mutex);

	if (s_show_seconds && std::chrono::steady_clock::now() - s_changed >= std::chrono::seconds(s_show_seconds))
	{
		return {};
	}

	return s_text;
}
