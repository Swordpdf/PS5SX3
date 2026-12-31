// RPCS3-PS5 (PS5SX3, AI-assisted): when a Resolution Scale picked in the in-game menu is applied, and how often the GPU is waited for while it is
// (Emu/RSX/VK/VKPresent.cpp, VKGSRender::ps5_sync_resolution_scale), here so that a host test (tools/ps5/tests/test-scale-change-ps5.sh)
// checks the rules that ship.
//
// Why: a new scale makes every render target again, at the new size, from the old one's picture (rsx::surface_store::sync_scaling_config).
// Upstream does that at the next flip after each step of the slider, and a held button makes a step every 10 ms; the old targets stay until the
// frame that replaced them is done, one or two frames later. Several sets were alive at once, and the console ran out of memory: 1.0 has 9
// reports from 9 consoles in 6 games that ended within 0.15 s of such a step (one of them with 3839 MB of replaced targets waiting to go and
// 18 MB of memory free), also when the scale went down. So the setting has to rest first, and the replaced targets go while the new ones are made.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstdint>

namespace ps5::scale_change
{
	// A held button repeats after 500 ms, then every 10 ms; players who tap leave up to 660 ms between two steps (the reports' logs).
	constexpr std::uint64_t c_rest_us = 750'000;

	// Replaced targets of this size together are worth a wait for the GPU, after which their memory is free again.
	constexpr std::uint64_t c_batch_bytes = 256ull << 20;

	// Says once a wanted setting has rested. T: the setting's values, comparable with ==.
	template <typename T>
	class rest_timer
	{
		T m_seen{};
		std::uint64_t m_since_us = 0;

	public:
		// Asked at every flip. `applied`: what the renderer uses now.
		bool due(const T& wanted, const T& applied, std::uint64_t now_us)
		{
			if (wanted == applied)
			{
				m_seen = wanted;
				return false;
			}

			if (!(wanted == m_seen))
			{
				m_seen = wanted;
				m_since_us = now_us;
				return false;
			}

			return now_us - m_since_us >= c_rest_us;
		}
	};

	// Counts the replaced targets' bytes since the last wait.
	class batch
	{
		std::uint64_t m_bytes = 0;

	public:
		// True when it is time to wait; the count then starts again.
		bool add(std::uint64_t bytes)
		{
			m_bytes += bytes;

			if (m_bytes < c_batch_bytes)
			{
				return false;
			}

			m_bytes = 0;
			return true;
		}
	};
}
