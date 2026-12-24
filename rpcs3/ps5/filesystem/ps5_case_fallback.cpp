// PS5SX3 TB15: a game's file found when its name on the console differs only in case (see ps5_case_fallback.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_case_fallback.h"

namespace ps5::casefs
{
	namespace
	{
		// `vpath` is `root` or below it.
		bool under(std::string_view vpath, std::string_view root)
		{
			return vpath.starts_with(root) && (vpath.size() == root.size() || vpath[root.size()] == '/');
		}

		char lower(char c)
		{
			return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
		}
	}

	std::vector<std::string_view> game_roots(std::string_view vpath)
	{
		using namespace std::literals;

		if (under(vpath, "/dev_bdvd/PS3_GAME"sv))
		{
			return {"/dev_bdvd/PS3_GAME"sv, "/dev_bdvd"sv};
		}

		for (std::string_view root : {"/dev_bdvd"sv, "/app_home"sv, "/dev_hdd0/game"sv})
		{
			if (under(vpath, root))
			{
				return {root};
			}
		}

		return {};
	}

	bool tried(std::string_view vpath, bool creating)
	{
		return !creating && !game_roots(vpath).empty();
	}

	bool iequal(std::string_view a, std::string_view b)
	{
		if (a.size() != b.size())
		{
			return false;
		}

		for (size_t i = 0; i < a.size(); i++)
		{
			if (lower(a[i]) != lower(b[i]))
			{
				return false;
			}
		}

		return true;
	}

	resolver::resolver(ops o, size_t dirs, size_t results, std::chrono::milliseconds keep)
		: m_ops(std::move(o)), m_max_dirs(dirs ? dirs : 1), m_max_results(results ? results : 1), m_keep(keep)
	{
	}

	void resolver::clear()
	{
		std::lock_guard lock(m_mutex);
		m_dirs.clear();
		m_dir_lru.clear();
		m_results.clear();
		m_result_lru.clear();
	}

	bool resolver::first_time(const std::string& key)
	{
		std::lock_guard lock(m_mutex);

		if (m_said.size() >= 4096)
		{
			return false;
		}

		return m_said.insert(key).second;
	}

	const std::vector<std::string>* resolver::listing(const std::string& dir, clock::time_point now)
	{
		if (auto it = m_dirs.find(dir); it != m_dirs.end())
		{
			if (now - it->second.at <= m_keep)
			{
				m_dir_lru.splice(m_dir_lru.begin(), m_dir_lru, it->second.lru);
				return &it->second.names;
			}

			m_dir_lru.erase(it->second.lru);
			m_dirs.erase(it);
		}

		std::vector<std::string> names;
		m_listings++;

		if (!m_ops.list(dir, names))
		{
			return nullptr;
		}

		while (m_dirs.size() >= m_max_dirs && !m_dir_lru.empty())
		{
			m_dirs.erase(m_dir_lru.back());
			m_dir_lru.pop_back();
		}

		m_dir_lru.push_front(dir);
		auto& entry = m_dirs[dir];
		entry.names = std::move(names);
		entry.at = now;
		entry.lru = m_dir_lru.begin();
		return &entry.names;
	}

	resolved resolver::walk(const std::string& floor, const std::string& local, clock::time_point now)
	{
		std::string cur = floor;

		while (cur.size() > 1 && cur.back() == '/')
		{
			cur.pop_back();
		}

		if (cur.empty() || local.size() <= cur.size() + 1 || local.compare(0, cur.size(), cur) != 0 || local[cur.size()] != '/')
		{
			return {};
		}

		const std::string_view rest = std::string_view(local).substr(cur.size() + 1);
		std::vector<std::string_view> parts;

		for (size_t pos = 0; pos <= rest.size();)
		{
			const size_t end = std::min(rest.find('/', pos), rest.size());
			const std::string_view part = rest.substr(pos, end - pos);

			if (part == "..")
			{
				return {}; // (vfs::get has taken them out; a path that still has one is not looked into)
			}

			if (!part.empty() && part != ".")
			{
				parts.push_back(part);
			}

			pos = end + 1;
		}

		bool changed = false;

		for (const std::string_view part : parts)
		{
			std::string next = cur + "/";
			next += part;

			if (m_ops.exists(next))
			{
				cur = std::move(next);
				continue;
			}

			const std::vector<std::string>* names = listing(cur, now);

			if (!names)
			{
				return {};
			}

			const std::string* match = nullptr;
			size_t count = 0;

			for (const std::string& name : *names)
			{
				if (iequal(name, part))
				{
					match = &name;
					count++;
				}
			}

			if (count == 0)
			{
				return {};
			}

			if (count > 1)
			{
				return {outcome::ambiguous, cur + "/" + std::string(part)};
			}

			cur += "/";
			cur += *match;
			changed = true;
		}

		if (!changed)
		{
			return {}; // every part is there as it was asked for (the file came meanwhile): the caller's miss stands
		}

		if (!rest.empty() && rest.back() == '/')
		{
			cur += '/';
		}

		return {outcome::found, std::move(cur)};
	}

	resolved resolver::resolve(const std::string& floor, const std::string& local)
	{
		std::lock_guard lock(m_mutex);
		const auto now = clock::now();
		std::string key = floor;
		key += '\0';
		key += local;

		if (auto it = m_results.find(key); it != m_results.end())
		{
			if (now - it->second.at <= m_keep)
			{
				m_result_lru.splice(m_result_lru.begin(), m_result_lru, it->second.lru);
				return it->second.r;
			}

			m_result_lru.erase(it->second.lru);
			m_results.erase(it);
		}

		resolved r = walk(floor, local, now);

		while (m_results.size() >= m_max_results && !m_result_lru.empty())
		{
			m_results.erase(m_result_lru.back());
			m_result_lru.pop_back();
		}

		m_result_lru.push_front(key);
		auto& entry = m_results[key];
		entry.r = r;
		entry.at = now;
		entry.lru = m_result_lru.begin();
		return r;
	}
}
