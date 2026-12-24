// RPCS3-PS5: a map of the code the recompilers made (m33). See ps5_jitmap.h.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_jitmap.h"

#include <algorithm>
#include <mutex>

namespace
{
	constexpr usz c_max_entries = usz{1} << 20; // GTA IV announces some tens of thousands (its PPU modules' functions and its SPU programs)
	constexpr usz c_max_name = 120;             // a longer name is cut

	struct raw_entry
	{
		u64 address;
		u64 size;
		u64 seq;
		u32 name_at;  // in g_names
		u32 name_len;
	};

	std::mutex g_mutex;
	std::vector<raw_entry> g_entries;
	std::vector<char> g_names;
	u64 g_seq = 0;
	u64 g_dropped = 0;
}

namespace ps5::jitmap
{
	void note(u64 address, u64 size, std::string_view name)
	{
		if (!address || !size)
		{
			return;
		}

		const usz len = std::min(name.size(), c_max_name);
		std::lock_guard lock(g_mutex);

		if (g_entries.size() >= c_max_entries || g_names.size() + len > 0xffff'ffffull)
		{
			g_dropped++;
			return;
		}

		if (g_entries.empty())
		{
			g_entries.reserve(1 << 16);
			g_names.reserve(1 << 22);
		}

		const u32 at = static_cast<u32>(g_names.size());
		g_names.insert(g_names.end(), name.data(), name.data() + len);
		g_entries.push_back({address, size, ++g_seq, at, static_cast<u32>(len)});
	}

	std::vector<entry> snapshot()
	{
		std::vector<entry> out;

		{
			std::lock_guard lock(g_mutex);
			out.reserve(g_entries.size());

			for (const raw_entry& e : g_entries)
			{
				out.push_back({e.address, e.size, e.seq, std::string(g_names.data() + e.name_at, e.name_len)});
			}
		}

		std::sort(out.begin(), out.end(), [](const entry& a, const entry& b)
		{
			return a.address != b.address ? a.address < b.address : a.seq > b.seq;
		});

		return out;
	}

	u64 count()
	{
		std::lock_guard lock(g_mutex);
		return g_entries.size();
	}

	u64 dropped()
	{
		std::lock_guard lock(g_mutex);
		return g_dropped;
	}
}
