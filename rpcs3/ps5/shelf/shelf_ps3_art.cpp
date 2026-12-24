// RPCS3-PS5 launcher (PS5SX3 2026-11-22, AI-assisted): the LaunchBox images of PS3 games by name (shelf_ps3_art.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_ps3_art.h"

#include <algorithm>
#include <iterator>

namespace shelf
{
	namespace
	{
		// (sorted by key: the tool writes them so)
		const ps3_art k_art[] = {
#include "shelf_ps3_art.inc"
		};
	}

	const ps3_art* ps3_art_of(std::string_view key)
	{
		if (key.empty())
		{
			return nullptr;
		}

		const auto it = std::lower_bound(std::begin(k_art), std::end(k_art), key, [](const ps3_art& a, std::string_view k) { return std::string_view(a.key) < k; });
		return it != std::end(k_art) && std::string_view(it->key) == key ? &*it : nullptr;
	}
}
