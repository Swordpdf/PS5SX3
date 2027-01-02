// RPCS3-PS5: the console's system functions the PS5 layer calls.
//
// These are exported by the console's system modules (libkernel_web, libSceSystemService, ...) and named by the
// payload SDK's stub libraries, which the title links against; the SDK's headers do not declare them. The
// signatures follow the public PS4-era homebrew documentation, which the PS5 keeps. No Sony header is used.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>

#include <pthread.h>

#include "ps5/platform/runtime/heap/ps5_title_heap.h"

extern "C"
{
	// Direct memory: physical allocations mapped at any number of addresses.
	int32_t sceKernelAllocateDirectMemory(int64_t search_start, int64_t search_end, size_t length, size_t alignment,
		int memory_type, int64_t* physical_start);
	int32_t sceKernelReleaseDirectMemory(int64_t start, size_t length);
	int32_t sceKernelMapDirectMemory(void** address, size_t length, int protection, int flags, int64_t direct_start,
		size_t alignment);
	int64_t sceKernelGetDirectMemorySize(void);
	int32_t sceKernelAvailableDirectMemorySize(int64_t search_start, int64_t search_end, size_t alignment,
		int64_t* physical_start, size_t* available);

	// Virtual memory.
	int32_t sceKernelMprotect(const void* address, size_t length, int protection);
	int32_t sceKernelReserveVirtualRange(void** address, size_t length, int flags, size_t alignment);
	int32_t sceKernelMunmap(void* address, size_t length);

	// What the kernel says about an address: the mapping that holds it (its first address, and the first one after it) and that
	// mapping's protection. Non-zero when nothing is mapped there. Both are in libkernel, which a title's process has.
	int32_t sceKernelQueryMemoryProtection(void* address, void** start, void** end, int* protection);

	// The same, with the rest of what the kernel knows about the mapping (libkernel's sceKernelVirtualQuery; the PS4-era layout, 0x48
	// bytes): its extent, protection, memory type, whether it is flexible, direct, a stack, pooled or committed memory, and the name it
	// was mapped under. flags 0 asks for the mapping that holds the address (non-zero when nothing is mapped there), flags 1
	// (SCE_KERNEL_VQ_FIND_NEXT) for the first mapping at or after it.
	struct sce_kernel_virtual_query_info
	{
		void* start;
		void* end;
		int64_t offset;
		int32_t protection;
		int32_t memory_type;
		uint32_t bits; // bit 0 flexible memory, 1 direct memory, 2 stack, 3 pooled memory, 4 committed
		char name[32];
	};
	static_assert(sizeof(sce_kernel_virtual_query_info) == 0x48);

	int32_t sceKernelVirtualQuery(const void* address, int flags, sce_kernel_virtual_query_info* info, size_t info_size);

	// The title heap's counters (rpcs3/ps5/platform/runtime/heap/ps5_title_heap.h: malloc's memory, direct memory inside one reserved range;
	// an allocation it cannot serve goes to libc's heap and is counted). Lock-free: the crash report reads them from a signal handler.
	using ps5_heap_stats_t = ps5_title_heap_counts;

	inline void ps5_heap_stats(ps5_heap_stats_t* stats)
	{
		ps5_title_heap_get_counts(stats);
	}

	// Flexible memory: the process's budget for anonymous mappings, stacks and libc's heap.
	int32_t sceKernelAvailableFlexibleMemorySize(size_t* available);
	int32_t sceKernelConfiguredFlexibleMemorySize(size_t* configured);

	// Time and CPU.
	uint64_t sceKernelReadTsc(void);
	uint64_t sceKernelGetTscFrequency(void);
	int32_t sceKernelGetCurrentCpu(void);
	int32_t sceKernelUsleep(uint32_t microseconds);

	// Sleeping and timers (libkernel): the console's own nanosleep, and its event queues (kqueues underneath) with a high-resolution
	// one-shot timer. The PS4-era API: an event is a FreeBSD struct kevent (32 bytes), a wait's timeout is in microseconds, and a wait
	// that runs out answers SCE_KERNEL_ERROR_ETIMEDOUT (0x8002003c). ps5/platform/ps5_sleep_probe.cpp measures them.
	struct sce_kernel_timespec
	{
		int64_t tv_sec;
		int64_t tv_nsec;
	};

	struct sce_kernel_event
	{
		uintptr_t ident;
		int16_t filter;
		uint16_t flags;
		uint32_t fflags;
		intptr_t data;
		void* udata;
	};
	static_assert(sizeof(sce_kernel_event) == 32);

	typedef struct sce_kernel_equeue_* sce_kernel_equeue;

	int32_t sceKernelNanosleep(const sce_kernel_timespec* request, sce_kernel_timespec* remaining);
	int32_t sceKernelCreateEqueue(sce_kernel_equeue* queue, const char* name);
	int32_t sceKernelDeleteEqueue(sce_kernel_equeue queue);
	int32_t sceKernelAddHRTimerEvent(sce_kernel_equeue queue, int id, sce_kernel_timespec* time, void* udata);
	int32_t sceKernelWaitEqueue(sce_kernel_equeue queue, sce_kernel_event* events, int count, int* out, uint32_t* timeout_us);

	// Diagnostics: one line of text into the console's kernel log (klog).
	int sceKernelDebugOutText(int channel, const char* text);

	// Threads: the console's own affinity and priority calls (a FreeBSD cpuset_t is refused with ERANGE).
	int scePthreadSetaffinity(pthread_t thread, uint64_t mask);
	int scePthreadGetaffinity(pthread_t thread, uint64_t* mask);
	int scePthreadSetprio(pthread_t thread, int priority);
	int scePthreadGetprio(pthread_t thread, int* priority);

	// Audio output (libSceAudioOut): a port takes one grain of samples per call and the call returns when the port has taken the one
	// before, which paces a caller at the hardware's rate. The same calls the PS5SX2 port's frontend makes: type 0 is the main port, the
	// user the system's (255), the length in frames (256 to 2048 in steps of 256), the frequency 48000, and the parameter the format
	// (0 = 16-bit mono, 1 = 16-bit stereo, 2 = 16-bit 8ch, 3 = float mono, 4 = float stereo, 5 = float 8ch, 6 = 16-bit 8ch std,
	// 7 = float 8ch std). Open returns the port's handle or a negative error; Output returns a negative error, or a count of frames on
	// success (the code only tests the sign). Init answers 0x8026000e the second time.
	// (ps5/audio/ps5_audio_backend.cpp, the launcher's sounds.)
	int sceAudioOutInit(void);
	int sceAudioOutOpen(int user_id, int type, int index, unsigned int length, unsigned int frequency, unsigned int param);
	int sceAudioOutOutput(int handle, const void* buffer);
	int sceAudioOutClose(int handle);

	// System software version: size is set by the caller.
	struct sce_kernel_sw_version
	{
		size_t size;
		char text[0x1c];
		uint32_t version;
	};
	int32_t sceKernelGetSystemSwVersion(sce_kernel_sw_version* version);

	// A notification in the corner of the screen: a 0xc30-byte request whose text starts at byte 0x2d (the PS4-era
	// layout, which the PS5 keeps for plain text; type 0 is a plain message).
#pragma pack(push, 1)
	struct sce_notification_request
	{
		int32_t type;
		int32_t req_id;
		int32_t priority;
		int32_t msg_id;
		int32_t target_id;
		int32_t user_id;
		int32_t unk1;
		int32_t unk2;
		int32_t app_id;
		int32_t error_num;
		int32_t unk3;
		uint8_t use_icon_image_uri;
		char message[1024];
		char icon_uri[1024];
		char unk[1024];
		uint8_t pad[3];
	};
#pragma pack(pop)
	static_assert(sizeof(sce_notification_request) == 0xc30);
	static_assert(offsetof(sce_notification_request, message) == 0x2d);

	int32_t sceKernelSendNotificationRequest(int32_t device, sce_notification_request* request, size_t size,
		int32_t blocking);

	// The system service: the splash screen, and leaving the title.
	int32_t sceSystemServiceHideSplashScreen(void);
	int32_t sceSystemServiceLoadExec(const char* path, char* const argv[]);

	// A setting of the console's (the PS5SX2 port's frontend reads the clock format this way): id 3 is the time format, 0 for 12 hours
	// and 1 for 24; id 1 is the system language (1 English (United States), 2 French, 22 French (Canada), ...). Returns 0 on success.
	int32_t sceSystemServiceParamGetInt(int32_t param_id, int32_t* value);

	// The time in the console's time zone. What the call fills in beside the local time is 16 bytes (a struct timezone, or an int for
	// the daylight saving offset, is too small and the call writes over what lies beyond them: the PS5SX2 port's frontend found out
	// with its swapchain pointer), so the caller gives room for two of each.
	struct sce_kernel_timesec
	{
		int64_t time;
		uint32_t east_seconds; // the zone's offset east of UTC (the PS4-era name says "west")
		uint32_t dst_seconds;
	};
	int32_t sceKernelConvertUtcToLocaltime(int64_t utc, int64_t* local, sce_kernel_timesec* timesec, uint64_t* dst_seconds);

	// libc's process start-up (libSceLibcInternal), called by the title's _start.
	void _init_env(void* process_parameters);
}

namespace ps5::sce
{
	// Protection bits for sceKernelMapDirectMemory and sceKernelMprotect.
	constexpr int prot_cpu_read = 0x01;
	constexpr int prot_cpu_write = 0x02;
	constexpr int prot_cpu_exec = 0x04;
	constexpr int prot_gpu_read = 0x10;
	constexpr int prot_gpu_write = 0x20;

	// The fixed-address flag of the mapping calls (FreeBSD's MAP_FIXED value).
	constexpr int map_fixed = 0x10;

	// The direct-memory type for CPU-only memory (the type PS5 titles use for their own allocations).
	constexpr int direct_type_cpu = 12;

	// Pages are 16 KiB; direct memory is allocated in 64 KiB units.
	constexpr size_t page_size = 0x4000;
	constexpr size_t direct_alignment = 0x10000;
}
