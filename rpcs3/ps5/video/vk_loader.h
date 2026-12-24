// RPCS3-PS5: Vulkan without a loader.
//
// The console has no Vulkan loader (no dlopen(), no libvulkan): RADV-PS5 is an archive linked into the title, and
// exports the ICD's entry point vk_icdGetInstanceProcAddr. RPCS3 and its memory allocator call Vulkan by name, the
// way a program linked against libvulkan does, so every command they name is defined here:
//
//   vk_loader.cpp        the five commands that run before an instance exists (vkCreateInstance, the three
//                        vkEnumerateInstance*, and vkGetInstanceProcAddr), and ps5_vk_bind()
//   vk_entry_points.cpp  GENERATED (tools/ps5/gen-vk-trampolines.py): one jump stub per other command, through a slot
//
// vkCreateInstance() fills the slots from the driver as soon as the instance exists; a command the driver does not
// have leaves its slot on a stub that names the command in the log and stops the title.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <vulkan/vulkan_core.h>

namespace ps5::vk_loader
{
	// The generated tables: the name of each command with a slot, in slot order.
	extern const char* const entry_names[];
	extern const unsigned entry_count;

	// Fills every slot from the instance's driver; the slots of the commands it does not provide keep pointing at
	// their "missing" stubs. Called by vkCreateInstance().
	void bind(VkInstance instance);

	// How many of the slots the last bind() found a command for (for the log and the tests).
	unsigned bound_count();

	// The position of a command in the tables, or -1 when RPCS3 does not call it by name (and so has no slot).
	int find(const char* name);

	// Where slot `index` jumps to now: the driver's command (or a wrapper that something put there), or null when the driver does not offer it
	// (the slot is on its "missing" stub).
	void* current(unsigned index);

	// Makes slot `index` jump to `function`. The caller keeps what current() gave, to call through. bind() overwrites the slots, so whoever
	// wraps commands does it again after every bind (ps5::gpuprof::install).
	void set(unsigned index, void* function);
}

extern "C"
{
	// RADV-PS5's entry point (the ICD interface); not declared by the Vulkan headers.
	PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char* name);

	// vk_entry_points.cpp (generated): the slots and the stubs for the commands the driver lacks.
	extern void* ps5_vk_slots[];
	extern const char ps5_vk_missing_stubs[];

	// What a "missing" stub jumps to, with the command's slot number: logs it and stops the title.
	[[noreturn]] void ps5_vk_missing(unsigned index);
}
