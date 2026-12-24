// RPCS3-PS5 (PS5SX3 TB12): the home menu's savestates that go on with the game, booted by the frontend (see ps5_savestate.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_savestate.h"
#include "ps5/platform/ps5_savestate_memory.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/memory/vm_ps5.h"

#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/savestate_utils.hpp"
#include "Utilities/File.h"
#include "util/serialization_ext.hpp"
#include "util/sysinfo.hpp"

#include <mutex>

namespace ps5::savestate
{
	namespace
	{
		std::mutex g_mutex;
		std::string g_next;
		std::string g_failure;

		void set_next(std::string path)
		{
			std::lock_guard lock(g_mutex);
			g_next = std::move(path);
		}

		// The plan for the console's free direct memory now (ps5::mem::free_direct_bytes, at most 250 ms old), for the writer's own thread
		// count (util/serialization_ext.cpp: utils::get_thread_count() - 1, 12 on the console).
		capture_memory_plan plan_now(bool minimal)
		{
			return plan_capture_memory(ps5::mem::free_direct_bytes(), std::max<u32>(utils::get_thread_count(), 2) - 1, minimal);
		}
	}

	void note_failure(std::string why)
	{
		std::lock_guard lock(g_mutex);
		g_failure = std::move(why);
	}

	bool enough_memory_to_save()
	{
		const capture_memory_plan plan = plan_now(false);

		// No answer from the kernel (0) is not a reason to refuse
		if (plan.can_save || !plan.free_bytes)
		{
			return true;
		}

		ps5::log::error("SAVE", "the state is not saved: %llu MiB of memory is free, and a savestate needs %llu MiB; the game goes on",
			static_cast<unsigned long long>(plan.free_bytes >> 20), static_cast<unsigned long long>(c_min_free >> 20));
		ps5::platform::notify(fmt::format("PS5SX3: Not enough free memory to save the state (%u MiB free). The game goes on", plan.free_bytes >> 20));
		return false;
	}

	void set_state_writer(utils::serial& ar, const fs::file& file, bool minimal)
	{
		auto writer = make_compressed_zstd_serialization_file_handler(file);
		const capture_memory_plan plan = plan_now(minimal);

		if (!plan.free_bytes)
		{
			ps5::log::warning("SAVE", "the console did not say how much memory is free: the state is written without limits");
			ar.m_file_handler = std::move(writer);
			return;
		}

		writer->set_write_limits(plan.threads, plan.pending_bytes, plan.chunk_reserve);
		ar.m_file_handler = std::move(writer);

		ps5::log::info("SAVE", "memory for the capture: %llu MiB free; %u compressing thread(s), at most %llu MiB in flight, about %llu MiB in all%s",
			static_cast<unsigned long long>(plan.free_bytes >> 20), plan.threads, static_cast<unsigned long long>(plan.pending_bytes >> 20),
			static_cast<unsigned long long>(plan_peak_bytes(plan) >> 20), minimal ? " (the second try, after the first ran out of memory)" : "");

		// The first chunk's memory now, as the writer reserves each next one: the serializers that fill it cannot handle a failure (their
		// operator() is noexcept, and RPCS3 is built without exceptions). Without it the chunk grows by doubling, as in RPCS3.
		try
		{
			ar.data.reserve(plan.chunk_reserve);
		}
		catch (const std::bad_alloc&)
		{
			ps5::log::warning("SAVE", "no memory yet for the state's first %llu MiB", static_cast<unsigned long long>(plan.chunk_reserve >> 20));
		}
	}

	bool try_capture(const std::function<void()>& capture, utils::serial& ar, std::string& why)
	{
		try
		{
			capture();

			if (ar.m_file_handler->is_valid())
			{
				return true;
			}

			why = "an allocation failed while the state was compressed";
		}
		catch (const std::bad_alloc&)
		{
			// The try's buffer goes (`= {}` would keep its memory: vector's initializer_list assignment), and its compressing threads end
			// once the chunks they hold are in the file
			why = "an allocation failed while the state was read out";
			ar.data = std::vector<u8>();
			ar.seek_end();
			ar.m_file_handler->finalize(ar);
		}

		return false;
	}

	bool is_savestate_file(const std::string& path)
	{
		return path.ends_with(".SAVESTAT.zst") || path.ends_with(".SAVESTAT");
	}

	void save_and_continue()
	{
		if (Emu.IsStopped() || Emu.IsStarting())
		{
			return;
		}

		// RPCS3 points the boot path at the state's file once the file is in place (Emulator::Kill: "Allow to reboot from GUI"); a save that
		// failed leaves it where it was. Kill() drops this callback when the state could not be taken at all (the game goes on then).
		const std::string before = Emu.GetBoot();

		{
			std::lock_guard lock(g_mutex);
			g_failure.clear();
		}

		Emu.after_kill_callback = [before]()
		{
			const std::string now = Emu.GetBoot();

			if (now != before && is_savestate_file(now) && fs::is_file(now))
			{
				ps5::log::info("SAVE", "the state is saved (%s): the frontend starts the game again from it", now.c_str());
				set_next(now);
				return;
			}

			std::string why;
			{
				std::lock_guard lock(g_mutex);
				why = std::exchange(g_failure, std::string());
			}

			if (why.empty())
			{
				why = "see RPCS3.log";
			}

			// The temporary file went with the stop (fs::pending_file); the game ends, and the shelf comes back.
			ps5::log::error("SAVE", "the state was not saved (%s): the game is not started again", why.c_str());
			ps5::platform::notify("RPCS3: Savestate failed: " + why);
		};

		// Not RPCS3's continuous mode: the game's renderer and disc image go as at the end of any game, and the frontend's boot brings them back.
		Emu.SetContinuousMode(false);
		Emu.Kill(false, true);
	}

	bool reload(u32 index)
	{
		if (index == 0 || index > g_cfg.savestate.max_files.get() || Emu.GetTitleID().empty() || !(Emu.IsRunning() || Emu.IsPaused()))
		{
			return false;
		}

		const std::string path = get_savestate_file(Emu.GetTitleID(), Emu.GetBoot(), index);

		if (path.empty() || !fs::is_file(path))
		{
			ps5::log::error("SAVE", "no savestate %u of %s to load", index, Emu.GetTitleID().c_str());
			return false;
		}

		ps5::log::info("SAVE", "loading the savestate %s: the game stops, and the frontend boots it", path.c_str());
		set_next(path);
		Emu.SetContinuousMode(false);
		Emu.after_kill_callback = nullptr;
		Emu.Kill(false);
		return true;
	}

	std::string take_next_boot()
	{
		std::lock_guard lock(g_mutex);
		return std::exchange(g_next, std::string());
	}
}
