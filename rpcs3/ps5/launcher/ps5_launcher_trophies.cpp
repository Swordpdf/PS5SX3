// RPCS3-PS5: the launcher's trophies (see ps5_launcher_trophies.h).
//
// The formats are RPCS3's (Loader/TROPUSR.h, Loader/TRP.cpp, Emu/Cell/Modules/sceNpTrophy.cpp). TROPCONF.SFM is the set's XML: a
// signature comment, then <trophyconf> with <title-name> and one <trophy id hidden ttype pid> (<name>, <detail>) each. TROPUSR.DAT is
// big-endian: a header of 0x30 bytes (magic 0x818F54AD, the number of tables at 8), then a header of 0x20 bytes for each table (its
// type, the size of an entry after its own header of 0x10 bytes, the number of entries, the table's offset in the file). RPCS3
// writes two tables: type 4 (trophy ID, grade) and type 6 (trophy ID, unlocked, two CellRtcTick times of the unlock).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_launcher_trophies.h"

#include "ps5/logging/ps5_log.h"

#ifdef _MSC_VER
#include <pugixml.hpp>
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <pugixml.hpp>
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace ps5::launcher
{
	namespace
	{
		constexpr uint32_t k_tropusr_magic = 0x818F54AD;
		constexpr size_t k_max_file = 4u << 20;  // a TROPCONF.SFM or TROPUSR.DAT this big is not one (a real one is tens of KB)
		constexpr uint32_t k_max_trophies = 1024; // the PS3's biggest sets have a few hundred
		constexpr long k_max_trophy_id = 1 << 20;
		constexpr uint32_t k_max_tables = 16;     // RPCS3 writes 2

		// RPCS3 installs a set into "<set>.＄temp＄<number>" (fullwidth dollar signs, Loader/TRP.cpp) and renames it when it is whole.
		constexpr const char* k_temp_mark = "\xEF\xBC\x84temp\xEF\xBC\x84";

		std::string with_slash(std::string dir)
		{
			if (!dir.empty() && dir.back() != '/')
			{
				dir += '/';
			}

			return dir;
		}

		std::string name_of(const std::string& path)
		{
			std::string p = path;

			while (p.size() > 1 && p.back() == '/')
			{
				p.pop_back();
			}

			const size_t slash = p.find_last_of('/');
			return slash == std::string::npos ? p : p.substr(slash + 1);
		}

		bool exists(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0;
		}

		bool is_file(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
		}

		bool is_dir(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
		}

		// The whole file, when it is a file of at most max_bytes. Otherwise false, and `why` says what is wrong.
		bool read_file(const std::string& path, size_t max_bytes, std::vector<uint8_t>& out, std::string& why)
		{
			out.clear();
			const int fd = ::open(path.c_str(), O_RDONLY);

			if (fd < 0)
			{
				why = std::strerror(errno);
				return false;
			}

			struct stat st{};

			if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
			{
				::close(fd);
				why = "not a file";
				return false;
			}

			if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes)
			{
				::close(fd);
				why = "too big (" + std::to_string(static_cast<long long>(st.st_size)) + " bytes)";
				return false;
			}

			out.resize(static_cast<size_t>(st.st_size));
			size_t done = 0;

			while (done < out.size())
			{
				const ssize_t n = ::read(fd, out.data() + done, out.size() - done);

				if (n < 0 && errno == EINTR)
				{
					continue;
				}

				if (n < 0)
				{
					why = std::strerror(errno);
					::close(fd);
					out.clear();
					return false;
				}

				if (n == 0)
				{
					break;
				}

				done += static_cast<size_t>(n);
			}

			::close(fd);
			out.resize(done);
			return true;
		}

		// A line for the log, once a run: the scan reads the sets again after every game, and a folder that does not read stays so.
		void warn_once(const std::string& line)
		{
			static std::mutex mutex;
			static std::set<std::string> told;

			{
				std::lock_guard lock(mutex);

				if (!told.insert(line).second)
				{
					return;
				}
			}

			ps5::log::warning("TROPHY", "%s", line.c_str());
		}

		uint32_t be32(const uint8_t* p)
		{
			return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | uint32_t{p[3]};
		}

		uint64_t be64(const uint8_t* p)
		{
			return uint64_t{be32(p)} << 32 | be32(p + 4);
		}

		std::string trimmed(const char* text)
		{
			std::string s = text ? text : "";
			const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };

			while (!s.empty() && space(s.back()))
			{
				s.pop_back();
			}

			size_t first = 0;

			while (first < s.size() && space(s[first]))
			{
				first++;
			}

			return s.substr(first);
		}

		std::string upper(std::string s)
		{
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c); });
			return s;
		}

		// TROPCONF's ttype, or TROPUSR's grade (1 platinum to 4 bronze).
		shelf::trophy_grade grade_of_letter(const char* ttype)
		{
			switch (ttype ? ttype[0] : 0)
			{
			case 'P': return shelf::trophy_grade::platinum;
			case 'G': return shelf::trophy_grade::gold;
			case 'S': return shelf::trophy_grade::silver;
			case 'B': return shelf::trophy_grade::bronze;
			default: return shelf::trophy_grade::unknown;
			}
		}

		shelf::trophy_grade grade_of_number(uint32_t grade)
		{
			switch (grade)
			{
			case 1: return shelf::trophy_grade::platinum;
			case 2: return shelf::trophy_grade::gold;
			case 3: return shelf::trophy_grade::silver;
			case 4: return shelf::trophy_grade::bronze;
			default: return shelf::trophy_grade::unknown;
			}
		}

		// What TROPUSR.DAT says, by trophy ID (not by position: a file RPCS3 made from an older TROPCONF.SFM has fewer entries, and nothing
		// says the entries are in order).
		struct earned
		{
			bool unlocked = false;
			int64_t at = 0;
		};

		struct user_file
		{
			std::map<uint32_t, earned> earned_by_id;
			std::map<uint32_t, shelf::trophy_grade> grade_by_id;
		};

		// Reads TROPUSR.DAT's tables where their headers say they are. False when it is not a file RPCS3 wrote (`why` says what is wrong).
		bool parse_user_file(const std::vector<uint8_t>& d, user_file& out, std::string& why)
		{
			constexpr size_t header_size = 0x30;
			constexpr size_t table_header_size = 0x20;
			constexpr size_t entry_header_size = 0x10;
			char text[160];

			if (d.size() < header_size)
			{
				std::snprintf(text, sizeof(text), "%zu bytes, shorter than its header", d.size());
				why = text;
				return false;
			}

			if (be32(d.data()) != k_tropusr_magic)
			{
				std::snprintf(text, sizeof(text), "magic 0x%08x, not 0x%08x", be32(d.data()), k_tropusr_magic);
				why = text;
				return false;
			}

			const uint32_t tables = be32(d.data() + 8);

			if (tables > k_max_tables || header_size + size_t{tables} * table_header_size > d.size())
			{
				std::snprintf(text, sizeof(text), "%u tables in %zu bytes", tables, d.size());
				why = text;
				return false;
			}

			for (uint32_t t = 0; t < tables; t++)
			{
				const uint8_t* h = d.data() + header_size + size_t{t} * table_header_size;
				const uint32_t type = be32(h);
				const uint32_t entry_size = be32(h + 4);
				const uint32_t count = be32(h + 12);
				const uint64_t offset = be64(h + 16);

				if (type != 4 && type != 6)
				{
					continue; // not one RPCS3 writes or reads
				}

				// What is read of an entry: the trophy ID at 0x10, and the grade (type 4) or the state and both times (type 6, up to 0x30).
				const uint64_t stride = uint64_t{entry_size} + entry_header_size;
				const uint64_t needed = type == 6 ? 0x30 : 0x18;

				if (count > k_max_trophies || stride < needed || offset > d.size() || count * stride > d.size() - offset)
				{
					std::snprintf(text, sizeof(text), "table %u (type %u: %u entries of %u bytes at 0x%llx) does not fit in %zu bytes", t, type, count,
						entry_size, static_cast<unsigned long long>(offset), d.size());
					why = text;
					return false;
				}

				for (uint32_t i = 0; i < count; i++)
				{
					const uint8_t* e = d.data() + static_cast<size_t>(offset + i * stride);

					if (be32(e) != type || be32(e + 4) != entry_size)
					{
						std::snprintf(text, sizeof(text), "entry %u of table %u is of type %u and %u bytes, not %u and %u", i, t, be32(e), be32(e + 4), type,
							entry_size);
						why = text;
						return false;
					}

					const uint32_t id = be32(e + 0x10);

					if (type == 4)
					{
						out.grade_by_id[id] = grade_of_number(be32(e + 0x14));
						continue;
					}

					// RPCS3 writes the time of the unlock into both (sceNpTrophyUnlockTrophy); the second is what it reports, the first is
					// taken when the second is not a time. A trophy unlocked at no time that makes sense stays unlocked, at 0 (not known).
					earned& x = out.earned_by_id[id];
					x.unlocked = be32(e + 0x14) != 0;
					x.at = x.unlocked ? trophy_tick_to_unix(be64(e + 0x28)) : 0;

					if (x.unlocked && x.at == 0)
					{
						x.at = trophy_tick_to_unix(be64(e + 0x20));
					}
				}
			}

			return true;
		}
	}

	int64_t trophy_tick_to_unix(uint64_t tick)
	{
		constexpr uint64_t unix_epoch = 62135596800000000ull; // 1970-01-01 00:00 UTC in microseconds since 0001-01-01
		constexpr int64_t year_3000 = 32503680000;           // 3000-01-01 00:00 UTC in unix seconds

		if (tick <= unix_epoch)
		{
			return 0;
		}

		// A time this far ahead is a damaged TROPUSR.DAT (bytes 0xff...), not an unlock. Taken as it is, it would be the set's last unlock,
		// first in the "last earned" order, and shown as a date in the year 584556.
		const int64_t seconds = static_cast<int64_t>((tick - unix_epoch) / 1000000u);
		return seconds < year_3000 ? seconds : 0;
	}

	bool read_trophy_set(const std::string& folder_path, shelf::trophy_set& out, std::string& why)
	{
		out = shelf::trophy_set{};
		why.clear();

		const std::string folder = with_slash(folder_path);
		out.id = name_of(folder);

		std::vector<uint8_t> conf;
		std::string error;

		if (!read_file(folder + "TROPCONF.SFM", k_max_file, conf, error))
		{
			why = "TROPCONF.SFM: " + error;
			return false;
		}

		// The signature comment and the XML declaration before <trophyconf> are not kept (pugixml's default parse skips both).
		pugi::xml_document doc;
		const pugi::xml_parse_result parsed = doc.load_buffer(conf.data(), conf.size());

		if (!parsed)
		{
			why = std::string("TROPCONF.SFM: ") + parsed.description() + " at byte " + std::to_string(static_cast<long long>(parsed.offset));
			return false;
		}

		pugi::xml_node root;

		for (pugi::xml_node n = doc.first_child(); n; n = n.next_sibling())
		{
			if (n.type() == pugi::node_element)
			{
				root = n;
				break;
			}
		}

		if (!root || std::strcmp(root.name(), "trophyconf") != 0)
		{
			why = std::string("TROPCONF.SFM: the first element is <") + (root ? root.name() : "") + ">, not <trophyconf>";
			return false;
		}

		out.title = trimmed(root.child("title-name").text().get());

		if (out.title.empty())
		{
			out.title = trimmed(root.child("npcommid").text().get());
		}

		if (out.title.empty())
		{
			out.title = out.id;
		}

		size_t listed = 0;

		for (pugi::xml_node t = root.child("trophy"); t; t = t.next_sibling("trophy"))
		{
			listed++;
		}

		if (listed > k_max_trophies)
		{
			why = "TROPCONF.SFM: " + std::to_string(listed) + " trophies, more than a set has";
			return false;
		}

		std::set<int> ids;

		for (pugi::xml_node t = root.child("trophy"); t; t = t.next_sibling("trophy"))
		{
			const char* id_text = t.attribute("id").value();
			char* end = nullptr;
			const long id = std::strtol(id_text, &end, 10);

			// An ID that is not a number, or one already seen, cannot be told apart from another trophy: it is left out.
			if (!*id_text || *end || id < 0 || id >= k_max_trophy_id || !ids.insert(static_cast<int>(id)).second)
			{
				continue;
			}

			shelf::trophy_entry e;
			e.id = static_cast<int>(id);
			e.grade = grade_of_letter(t.attribute("ttype").value());
			e.hidden = std::strcmp(t.attribute("hidden").value(), "yes") == 0;
			e.name = trimmed(t.child("name").text().get());
			e.detail = trimmed(t.child("detail").text().get());

			char icon[32];
			std::snprintf(icon, sizeof(icon), "TROP%03d.PNG", e.id);

			if (is_file(folder + icon))
			{
				e.icon_path = folder + icon;
			}

			out.trophies.push_back(std::move(e));
		}

		if (is_file(folder + "ICON0.PNG"))
		{
			out.icon_path = folder + "ICON0.PNG";
		}

		// What is earned. RPCS3 makes TROPUSR.DAT when the game registers the set; without it (or with one that does not read, which RPCS3
		// itself would throw away and make again) nothing is earned yet.
		std::vector<uint8_t> usr;
		user_file user;

		if (!exists(folder + "TROPUSR.DAT"))
		{
			return true;
		}

		if (!read_file(folder + "TROPUSR.DAT", k_max_file, usr, error))
		{
			warn_once(out.id + ": TROPUSR.DAT does not read (" + error + "): every trophy is shown locked");
			return true;
		}

		if (!parse_user_file(usr, user, error))
		{
			warn_once(out.id + ": TROPUSR.DAT is not one RPCS3 wrote (" + error + "): every trophy is shown locked");
			return true;
		}

		for (shelf::trophy_entry& e : out.trophies)
		{
			const uint32_t id = static_cast<uint32_t>(e.id);

			if (const auto it = user.earned_by_id.find(id); it != user.earned_by_id.end())
			{
				e.unlocked = it->second.unlocked;
				e.unlocked_at = it->second.at;
			}

			if (e.grade == shelf::trophy_grade::unknown)
			{
				if (const auto it = user.grade_by_id.find(id); it != user.grade_by_id.end())
				{
					e.grade = it->second;
				}
			}
		}

		return true;
	}

	std::map<std::string, shelf::trophy_set> read_trophy_sets(const std::string& trophy_root, const std::atomic<bool>* cancel)
	{
		std::map<std::string, shelf::trophy_set> sets;
		const std::string root = with_slash(trophy_root);

		// No folder yet: no game has registered a set.
		DIR* dir = ::opendir(root.c_str());

		if (!dir)
		{
			return sets;
		}

		std::vector<std::string> names;

		while (const dirent* entry = ::readdir(dir))
		{
			names.emplace_back(entry->d_name);
		}

		::closedir(dir);
		std::sort(names.begin(), names.end());

		for (const std::string& name : names)
		{
			if (cancel && cancel->load())
			{
				break;
			}

			if (name.empty() || name[0] == '.' || name.find(k_temp_mark) != std::string::npos || !is_dir(root + name))
			{
				continue;
			}

			shelf::trophy_set set;
			std::string why;

			if (!read_trophy_set(root + name, set, why))
			{
				warn_once("trophy set " + name + " left out: " + why);
				continue;
			}

			sets.emplace(name, std::move(set));
		}

		return sets;
	}

	std::map<std::string, std::vector<shelf::trophy_set>> match_trophies(const std::vector<shelf::game_entry>& games,
		const std::map<std::string, shelf::trophy_set>& sets, const std::map<std::string, std::vector<std::string>>& remembered_by_title_id)
	{
		// A disc's TROPDIR and the folder RPCS3 made from it may differ in case (a file system that ignores it): the name is looked up as
		// it is, then in capitals.
		std::map<std::string, const shelf::trophy_set*> by_upper;

		for (const auto& [name, set] : sets)
		{
			by_upper.emplace(upper(name), &set);
		}

		std::map<std::string, std::vector<shelf::trophy_set>> out;

		for (const shelf::game_entry& g : games)
		{
			std::vector<std::string> names = g.trophy_sets;

			if (!g.title_id.empty())
			{
				if (const auto it = remembered_by_title_id.find(g.title_id); it != remembered_by_title_id.end())
				{
					names.insert(names.end(), it->second.begin(), it->second.end());
				}
			}

			std::vector<shelf::trophy_set> found;
			std::set<const shelf::trophy_set*> taken;

			for (const std::string& name : names)
			{
				const shelf::trophy_set* set = nullptr;

				if (const auto it = sets.find(name); it != sets.end())
				{
					set = &it->second;
				}
				else if (const auto up = by_upper.find(upper(name)); up != by_upper.end())
				{
					set = up->second;
				}

				if (set && taken.insert(set).second)
				{
					found.push_back(*set);
				}
			}

			if (!found.empty())
			{
				out[g.key] = std::move(found);
			}
		}

		return out;
	}
}
