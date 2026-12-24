// RPCS3-PS5: the GPU profile's Vulkan layer (see ps5_gpuprof.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <vulkan/vulkan_core.h>

namespace ps5::gpuprof
{
	// Puts the wrappers into the slots of vk_loader.cpp, over the driver's commands (called at the end of every vk_loader bind, because that
	// fills the slots again). Does nothing unless ps5::gpuprof::wanted().
	void install(VkInstance instance);
}
