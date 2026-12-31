// RPCS3-PS5: trophies on the console (see ps5_trophies.h).
//
// 2026-10-07 (AI-assisted): what the owner asked for: "bring achievements to RPCS3", as PS5SX2 did for RetroAchievements (an unlock
// pops up like a PS5 trophy, with its picture and the trophy sound). PS3 games have their own trophies, which RPCS3 already unlocks
// and keeps; what the PS5 build lacked was the announcement (get_trophy_notification_dialog answered nullptr, so an unlock was
// silent) and a place to see them (the launcher's trophy sheet, ps5/shelf/shelf_ui.cpp). PHU's trophy system, which makes real PS5
// trophies, needs a game's own Sony-signed PS5 trophy set and patches the system per firmware: a PS3 set cannot become one, and PS5
// trophies would reach PSN. So the trophies stay RPCS3's, and only their announcement looks like the console's.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_trophies.h"
#include "ps5/platform/ps5_toast.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/System.h"
#include "Emu/system_utils.hpp"
#include "Emu/IdManager.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/RSX/Overlays/overlay_manager.h"
#include "Emu/RSX/Overlays/overlay_trophy_notification.h"
#include "Utilities/File.h"
#include "Utilities/StrUtil.h"

#include <pugixml.hpp>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>

namespace
{
	std::atomic<ps5::trophies::popups> g_popups{ps5::trophies::popups::system};
	std::atomic<int> g_language{0}; // shelf::lang

	// config/trophy_sets.txt: what is in it (loaded once), under the mutex.
	std::mutex g_sets_mutex;
	bool g_sets_loaded = false;
	std::set<std::string> g_set_lines;

	std::string sets_file()
	{
		return ps5::paths::config_dir() + "trophy_sets.txt";
	}

	// A title ID or a set's name as the file keeps them: letters, digits and '_', nothing else (one line each, words split by a space).
	bool plain_word(std::string_view s)
	{
		if (s.empty() || s.size() > 32)
		{
			return false;
		}

		for (const char c : s)
		{
			if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
			{
				return false;
			}
		}

		return true;
	}

	void load_sets_locked()
	{
		if (g_sets_loaded)
		{
			return;
		}

		g_sets_loaded = true;

		if (fs::file f{sets_file()})
		{
			for (const std::string& line : fmt::split(f.to_string(), {"\n", "\r"}))
			{
				if (!line.empty() && line[0] != '#')
				{
					g_set_lines.insert(line);
				}
			}
		}
	}

	const char* grade_word(u32 grade, shelf::lang language)
	{
		const shelf::lang_formats& f = shelf::formats(language);

		switch (grade)
		{
		case SCE_NP_TROPHY_GRADE_PLATINUM: return f.trophy_platinum;
		case SCE_NP_TROPHY_GRADE_GOLD: return f.trophy_gold;
		case SCE_NP_TROPHY_GRADE_SILVER: return f.trophy_silver;
		case SCE_NP_TROPHY_GRADE_BRONZE: return f.trophy_bronze;
		default: return f.trophy_other;
		}
	}

	// A fixed-size field of SceNpTrophyDetails as text (it may fill its array without a terminating zero).
	template <usz N>
	std::string field(const char (&text)[N])
	{
		return std::string(text, ::strnlen(text, N));
	}

	// The announcement of one trophy (sceNpTrophy.cpp's show_trophy_notification calls it on the game's thread, holding the trophy
	// manager's lock: nothing here waits).
	class ps5_trophy_notification final : public TrophyNotificationBase
	{
	public:
		explicit ps5_trophy_notification(std::string game_title = {})
			: m_game_title(std::move(game_title))
		{
		}

		s32 ShowTrophyNotification(const SceNpTrophyDetails& trophy, const std::vector<uchar>& icon) override
		{
			const ps5::trophies::popups mode = g_popups.load();
			const shelf::lang language = static_cast<shelf::lang>(g_language.load());
			const u32 grade = trophy.trophyGrade;
			const std::string name = field(trophy.name);
			const std::string game = m_game_title.empty() ? Emu.GetTitle() : m_game_title;

			ps5::log::info("TROPHY", "earned: %s \"%s\" (trophy %d of %s, %zu-byte picture); announced: %s", grade_word(grade, shelf::lang::en), name.c_str(),
				static_cast<s32>(trophy.trophyId), game.c_str(), icon.size(), ps5::trophies::popups_name(mode));

			bool overlay_shown = false;

			if (mode == ps5::trophies::popups::overlay || mode == ps5::trophies::popups::both)
			{
				// RPCS3's own pop-up, as the desktop frontend shows it when the native interface draws (rpcs3qt/trophy_notification_helper.cpp).
				if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
				{
					auto popup = std::make_shared<rsx::overlays::trophy_notification>();
					manager->add(popup, false)->show(trophy, icon);
					overlay_shown = true;
					m_shown = true;
				}
				else
				{
					ps5::log::info("TROPHY", "no renderer draws RPCS3's pop-up (the Null renderer?): a PS5 notification instead");
				}
			}

			if (mode == ps5::trophies::popups::system || mode == ps5::trophies::popups::both || (mode == ps5::trophies::popups::overlay && !overlay_shown))
			{
				ps5::toast::rich_toast t;
				t.message = name.empty() ? grade_word(grade, language) : name;
				t.sub_message = game.empty() ? std::string(grade_word(grade, language)) : std::string(grade_word(grade, language)) + " · " + game;
				t.icon_png.assign(icon.begin(), icon.end());
				t.sound = grade == SCE_NP_TROPHY_GRADE_PLATINUM ? ps5::toast::sound_platinum : ps5::toast::sound_trophy;
				t.channel = ps5::toast::channel_trophies;
				m_posted = ps5::toast::post(std::move(t));
			}

			return 0;
		}

	private:
		std::string m_game_title; // for test_notification; a game's own unlock uses the running game's title

	public:
		bool m_shown = false;  // RPCS3's pop-up was shown (test_notification asks)
		bool m_posted = false; // a PS5 notification was queued
	};
}

namespace ps5::trophies
{
	bool parse_popups(std::string_view text, popups& out)
	{
		if (text == "system" || text == "on" || text == "ps5" || text == "PS5")
		{
			out = popups::system;
		}
		else if (text == "overlay" || text == "rpcs3" || text == "RPCS3")
		{
			out = popups::overlay;
		}
		else if (text == "both")
		{
			out = popups::both;
		}
		else if (text == "off" || text == "none")
		{
			out = popups::off;
		}
		else
		{
			return false;
		}

		return true;
	}

	const char* popups_name(popups p)
	{
		switch (p)
		{
		case popups::system: return "system";
		case popups::overlay: return "overlay";
		case popups::both: return "both";
		case popups::off: return "off";
		}

		return "?";
	}

	void set_popups(popups p)
	{
		if (g_popups.exchange(p) != p)
		{
			ps5::log::info("TROPHY", "trophy pop-ups: %s", popups_name(p));
		}
	}

	popups get_popups()
	{
		return g_popups.load();
	}

	void set_language(shelf::lang language)
	{
		g_language = static_cast<int>(language);
	}

	std::unique_ptr<TrophyNotificationBase> make_notification()
	{
		if (g_popups.load() == popups::off)
		{
			return nullptr;
		}

		return std::make_unique<ps5_trophy_notification>();
	}

	void on_game_start()
	{
		// The console showed the first notifications of a game, sent in its first seconds, without their pictures (PS5SX2,
		// 2026-10-05); a trophy is rarely earned that early.
		ps5::toast::hold(10);

		// RPCS3's pop-ups take turns through a queue that lives as long as the process; a pop-up of the game before that was
		// destroyed before its turn ended (the game was left right after an unlock) would hold the queue for every later game.
		rsx::overlays::trophy_notification::reset_queue();
	}

	void remember_set(std::string_view title_id, std::string_view set_name)
	{
		if (!plain_word(title_id) || !plain_word(set_name))
		{
			ps5::log::warning("TROPHY", "not remembered: the set \"%.*s\" of \"%.*s\" (unexpected characters)", static_cast<int>(set_name.size()), set_name.data(),
				static_cast<int>(title_id.size()), title_id.data());
			return;
		}

		const std::string line = fmt::format("%s %s", title_id, set_name);
		std::lock_guard lock(g_sets_mutex);
		load_sets_locked();

		if (!g_set_lines.insert(line).second)
		{
			return;
		}

		const std::string path = sets_file();
		const bool exists = fs::is_file(path);

		// A file edited by hand may end without a line break: the new line must not join the last one.
		bool after_partial_line = false;

		if (const fs::file before{path}; before && before.size() > 0)
		{
			char last = '\n';
			before.seek(before.size() - 1);
			after_partial_line = before.read(&last, 1) == 1 && last != '\n';
		}

		const fs::cache_writes full_storage_is_not_fatal; // (PS5SX3: the launcher then finds the set in the game's TROPDIR, as below)

		if (fs::file f{path, fs::write + fs::create + fs::append})
		{
			if (!exists)
			{
				f.write(std::string("# RPCS3-PS5: the trophy sets each game registered (title ID, set), for the launcher.\n"));
			}

			f.write((after_partial_line ? "\n" : "") + line + "\n");
			ps5::log::info("TROPHY", "%s registers the trophy set %s (remembered in %s)", std::string(title_id).c_str(), std::string(set_name).c_str(), path.c_str());
		}
		else
		{
			ps5::log::warning("TROPHY", "%s: cannot write (%s): the launcher will look for %s's trophies in its TROPDIR only", path.c_str(),
				fs::g_tls_error == fs::error::ok ? "?" : fmt::format("%s", fs::g_tls_error).c_str(), std::string(title_id).c_str());
		}
	}

	std::map<std::string, std::vector<std::string>> remembered_sets()
	{
		std::map<std::string, std::vector<std::string>> out;
		std::lock_guard lock(g_sets_mutex);

		// Read again each time (the file is small), so that a change made over FTP shows without a restart; g_set_lines keeps
		// what was written by this run.
		std::vector<std::string> lines;

		if (fs::file f{sets_file()})
		{
			lines = fmt::split(f.to_string(), {"\n", "\r"});
		}

		for (const std::string& line : lines)
		{
			if (line.empty() || line[0] == '#')
			{
				continue;
			}

			const auto words = fmt::split(line, {" ", "\t"});

			if (words.size() != 2 || !plain_word(words[0]) || !plain_word(words[1]))
			{
				continue;
			}

			auto& sets = out[words[0]];

			if (std::find(sets.begin(), sets.end(), words[1]) == sets.end())
			{
				sets.push_back(words[1]);
			}
		}

		return out;
	}

	bool test_notification(const std::string& set_name, int trophy_id)
	{
		if (!plain_word(set_name) || trophy_id < 0 || trophy_id > 999)
		{
			ps5::log::error("TROPHY", "trophy-toast: \"%s %d\" is not a set and a trophy number (\"trophy-toast NPWR00153_00 1\")", set_name.c_str(), trophy_id);
			return false;
		}

		const std::string folder = rpcs3::utils::get_hdd0_dir() + "home/00000001/trophy/" + set_name + "/";
		const fs::file conf(folder + "TROPCONF.SFM");

		if (!conf)
		{
			ps5::log::error("TROPHY", "trophy-toast: %sTROPCONF.SFM is not there (the set is installed the first time its game starts)", folder.c_str());
			return false;
		}

		const std::string text = conf.to_string();
		pugi::xml_document doc;

		if (!doc.load_buffer(text.data(), text.size()))
		{
			ps5::log::error("TROPHY", "trophy-toast: %sTROPCONF.SFM does not read as XML", folder.c_str());
			return false;
		}

		const pugi::xml_node root = doc.child("trophyconf");
		SceNpTrophyDetails details{};
		bool found = false;

		for (const pugi::xml_node t : root.children("trophy"))
		{
			if (t.attribute("id").as_int(-1) != trophy_id)
			{
				continue;
			}

			details.trophyId = trophy_id;

			switch (t.attribute("ttype").as_string()[0])
			{
			case 'P': details.trophyGrade = SCE_NP_TROPHY_GRADE_PLATINUM; break;
			case 'G': details.trophyGrade = SCE_NP_TROPHY_GRADE_GOLD; break;
			case 'S': details.trophyGrade = SCE_NP_TROPHY_GRADE_SILVER; break;
			case 'B': details.trophyGrade = SCE_NP_TROPHY_GRADE_BRONZE; break;
			default: details.trophyGrade = SCE_NP_TROPHY_GRADE_UNKNOWN; break;
			}

			strcpy_trunc(details.name, std::string_view(t.child_value("name")));
			strcpy_trunc(details.description, std::string_view(t.child_value("detail")));
			details.hidden = t.attribute("hidden").as_string()[0] == 'y';
			found = true;
			break;
		}

		if (!found)
		{
			ps5::log::error("TROPHY", "trophy-toast: %s has no trophy %d", set_name.c_str(), trophy_id);
			return false;
		}

		std::vector<uchar> icon;

		if (const fs::file png{folder + fmt::format("TROP%03d.PNG", trophy_id)})
		{
			icon = png.to_vector<uchar>();
		}

		if (g_popups.load() == popups::off)
		{
			ps5::log::error("TROPHY", "trophy-toast: Trophy Popups is off: nothing is announced");
			return false;
		}

		ps5_trophy_notification notification(root.child_value("title-name"));
		notification.ShowTrophyNotification(details, icon);

		if (!notification.m_posted && !notification.m_shown)
		{
			ps5::log::error("TROPHY", "trophy-toast: the notification of %s %d could not be queued", set_name.c_str(), trophy_id);
			return false;
		}

		return true;
	}
}

void ps5_trophy_set_registered(const std::string& title_id, const std::string& set_name)
{
	ps5::trophies::remember_set(title_id, set_name);
}
