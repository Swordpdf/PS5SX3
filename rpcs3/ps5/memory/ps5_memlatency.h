// RPCS3-PS5 (m49): boot.txt "mem-latency [MiB]": how long a dependent load takes when every load is on a new page, in direct memory mapped
// at an address that 2 MiB pages could hold and at one they cannot (64 KiB past it). GTA IV's main thread spends much of its time waiting for
// guest memory; if the aligned mapping is much faster, the TLB's reach is part of that wait and guest memory should be mapped that way.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>

namespace ps5::memlatency
{
	// Runs the test (size MiB of direct memory twice, 16 to 2048) on the calling thread; a few seconds. Returns the boot summary's line.
	std::string run(u32 mib);
}
