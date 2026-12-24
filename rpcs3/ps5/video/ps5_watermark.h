// RPCS3-PS5: the testing build's watermark (video/ps5_watermark.cpp; the build number is in platform/ps5_testbuild.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

namespace ps5::watermark
{
	// ps5.yml "Test Watermark" (default true). Read before the first game's RSX thread starts.
	void set_enabled(bool enabled);
} // namespace ps5::watermark

// Puts the watermark in, or takes it out, by that setting (Emu/RSX/RSXThread.cpp calls it with the other overlays' resets).
void ps5_reset_watermark_overlay();
