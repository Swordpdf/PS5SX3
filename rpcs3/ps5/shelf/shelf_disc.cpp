// RPCS3-PS5 launcher (PS5SX3 TB10): the PS3 disc in the drive (see shelf_disc.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "shelf_disc.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace shelf
{
	namespace
	{
		uint64_t to_u64(std::string_view v)
		{
			uint64_t n = 0;

			for (const char c : v)
			{
				if (c < '0' || c > '9' || n > (UINT64_MAX - 9) / 10)
				{
					return n;
				}

				n = n * 10 + static_cast<uint64_t>(c - '0');
			}

			return n;
		}

		int64_t to_i64(std::string_view v)
		{
			const bool minus = !v.empty() && v.front() == '-';
			const uint64_t n = to_u64(minus ? v.substr(1) : v);
			const int64_t m = n > static_cast<uint64_t>(INT64_MAX) ? INT64_MAX : static_cast<int64_t>(n);
			return minus ? -m : m;
		}

		disc_view::state state_of(std::string_view v)
		{
			using s = disc_view::state;

			for (const s k : {s::detected, s::copying, s::decrypting, s::needs_key, s::ready, s::error, s::choose})
			{
				if (v == disc_state_name(k))
				{
					return k;
				}
			}

			return s::none;
		}

		std::string without_slash(std::string path)
		{
			while (path.size() > 1 && path.back() == '/')
			{
				path.pop_back();
			}

			return path;
		}
	}

	const char* disc_state_name(disc_view::state s)
	{
		switch (s)
		{
		case disc_view::state::detected: return "detected";
		case disc_view::state::copying: return "copying";
		case disc_view::state::decrypting: return "decrypting";
		case disc_view::state::needs_key: return "needs_key";
		case disc_view::state::ready: return "ready";
		case disc_view::state::error: return "error";
		case disc_view::state::choose: return "choose";
		case disc_view::state::none: break;
		}

		return "none";
	}

	disc_view parse_disc_state(std::string_view text)
	{
		disc_view v;

		while (!text.empty())
		{
			const size_t end = text.find('\n');
			std::string_view line = text.substr(0, end);
			text = end == std::string_view::npos ? std::string_view() : text.substr(end + 1);

			if (!line.empty() && line.back() == '\r')
			{
				line.remove_suffix(1);
			}

			const size_t eq = line.find('=');

			if (eq == std::string_view::npos || eq == 0)
			{
				continue;
			}

			const std::string_view key = line.substr(0, eq);
			const std::string_view value = line.substr(eq + 1);

			if (key == "state") v.st = state_of(value);
			else if (key == "title") v.title = value;
			else if (key == "id") v.id = value;
			else if (key == "folder") v.folder = value;
			else if (key == "launch") v.launch = value;
			else if (key == "done") v.done = to_u64(value);
			else if (key == "total") v.total = to_u64(value);
			else if (key == "percent") v.percent = static_cast<int>(std::min<uint64_t>(to_u64(value), 100));
			else if (key == "rate_kbs") v.rate_bs = std::min<uint64_t>(to_u64(value), 100000000ull) * 1000;
			else if (key == "eta_s") v.eta_s = to_i64(value);
			else if (key == "slow") v.slow = value;
			else if (key == "key_name") v.key_name = value;
			else if (key == "key_alt") v.key_alt = value;
			else if (key == "games_dir") v.games_dir = value;
			else if (key == "error") v.error = value;
			else if (key == "needed") v.needed = to_u64(value);
			else if (key == "free") v.free_bytes = to_u64(value);
			else if (key == "detail") v.detail = value;
			else if (key == "since") v.since = to_i64(value);
			else if (key == "updated") v.updated = to_i64(value);
			else if (key == "source") v.from_disc = value == "disc"; // PS5SX3 TB15
			else if (key == "ask") v.asking = value == "1";          // PS5SX3 TB15.2
			else if (key == "key_any") v.key_any = value == "1";     // (helper 32)
			else if (key == "key_used") v.key_used = value;          // PS5SX3 TB15.2
			else if (key == "drive") v.drive = value;                // PS5SX3 TB16.5 (helper 16)
			else if (key == "drive_name") v.drive_name = value;
			else if (key == "mode") v.mode = value == "play" || value == "copy" ? std::string(value) : std::string(); // PS5SX3 TB18.1
			else if (key == "copied") v.copied = value == "1";
			else if (key == "choice_at") v.choice_at = to_u64(value);
		}

		// A ready disc names what to start; one that does not is not ready. A name with a path in it is not a name of the games folder.
		if (v.st == disc_view::state::ready && (v.launch.empty() || v.launch.find('/') != std::string::npos || v.launch == "." || v.launch == ".."))
		{
			v.st = disc_view::state::error;
			v.error = std::string(disc_error::copy_failed);
		}

		// PS5SX3 TB15: played from the drive only while ready (and then the launch name is the drive's).
		if (v.st != disc_view::state::ready || v.launch != "@disc")
		{
			v.from_disc = false;
		}

		// PS5SX3 TB15.2: asked once the key is there only while it waits for the key.
		if (v.st != disc_view::state::needs_key)
		{
			v.asking = false;
		}

		if (v.st != disc_view::state::choose)
		{
			v.key_used.clear();
		}

		// PS5SX3 TB18.1: what this time does, while a disc is in (with an older helper, which writes no mode=, the launcher says it)
		if (v.st == disc_view::state::none)
		{
			v.mode.clear();
			v.copied = false;
			v.choice_at = 0;
		}

		v.play_chosen = v.mode == "play";
		return v;
	}

	std::string disc_choice_text(const disc_view& v, std::string_view choice, uint64_t at)
	{
		if (v.id.empty() || v.since <= 0 || (choice != "play" && choice != "copy" && choice != "again") ||
			v.id.find_first_of("\r\n") != std::string::npos)
		{
			return {};
		}

		return "# PS5SX3: the choice for the PS3 disc in the drive, for this time it is in (the shelf's disc item, or its home screen tile)\n"
			"id=" + v.id + "\nsince=" + std::to_string(v.since) + "\nchoice=" + std::string(choice) + "\nat=" + std::to_string(at ? at : 1) + "\n";
	}

	std::string disc_game_folders_text(const std::vector<std::string>& folders)
	{
		std::string text = "# PS5SX3: the game folders the shelf looks in (Settings > Library Settings > Game folders). The PS5SX3 Helper looks in them\n"
			"# for a finished copy of a PS3 disc put in, which is played and not copied again. The title writes it.\n";

		for (const std::string& f : folders)
		{
			const std::string folder = without_slash(f);

			if (folder.empty() || folder == "/" || folder.find_first_of("\r\n") != std::string::npos)
			{
				continue;
			}

			text += "folder=" + folder + "\n";
		}

		return text;
	}

	int match_disc_game(const disc_view& v, const std::vector<game_entry>& games, const std::string& games_dir)
	{
		if (v.st != disc_view::state::ready || v.launch.empty() || games_dir.empty())
		{
			return -1;
		}

		const std::string want = without_slash(games_dir) + "/" + v.launch;

		for (size_t i = 0; i < games.size(); i++)
		{
			if (without_slash(games[i].path) == want)
			{
				return static_cast<int>(i);
			}
		}

		return -1;
	}
}
