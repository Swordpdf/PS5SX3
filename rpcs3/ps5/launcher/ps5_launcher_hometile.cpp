// RPCS3-PS5 launcher: PS5SX3 game tiles, the title's side (see ps5_launcher_hometile.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_launcher_hometile.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

namespace ps5::launcher::hometile
{
	namespace
	{
		using clock = std::chrono::steady_clock;

		// The host harness and the host test name their own folders (the console never reads the environment for these).
		std::string from_env(const char* name, const char* otherwise)
		{
#if defined(RPCS3_PS5_HOST) || defined(PS5SX3_HOMETILE_TEST)
			if (const char* p = std::getenv(name); p && *p)
			{
				return p;
			}
#else
			(void)name;
#endif
			return otherwise;
		}

		// `path` under `dir` (`whole`: or `dir` itself).
		bool under(std::string_view path, std::string_view dir, bool whole)
		{
			if (dir.empty() || path.size() < dir.size() || path.substr(0, dir.size()) != dir)
			{
				return false;
			}

			return path.size() == dir.size() ? whole : path[dir.size()] == '/';
		}

		// The length of the drive's folder `path` starts with (<mnt>/usb0-7 or ext0-9), or 0 (the helper's hp_drive_len).
		size_t drive_len(std::string_view path, std::string_view mnt)
		{
			if (!under(path, mnt, false) || path.size() < mnt.size() + 5)
			{
				return 0;
			}

			const std::string_view d = path.substr(mnt.size() + 1);
			const bool usb = d.substr(0, 3) == "usb" && d[3] >= '0' && d[3] <= '7';
			const bool ext = d.substr(0, 3) == "ext" && d[3] >= '0' && d[3] <= '9';
			return (usb || ext) && (d.size() == 4 || d[4] == '/') ? mnt.size() + 5 : 0;
		}

		// The rules for a path that is not under the root: /data (not PS5SX3's own titles, not the tiles' folder) or a drive.
		bool absolute_ok(std::string_view p, const fs_places& places)
		{
			if (under(p, places.data, false))
			{
				const std::string own_titles = places.data + "/homebrew/PPSA993";
				return p.substr(0, own_titles.size()) != own_titles && !under(p, places.data + "/ps5sx3-game-tiles", true);
			}

			const size_t d = drive_len(p, places.mnt);
			return d > 0 && p.size() > d && p[d] == '/';
		}

		bool is_file(const std::string& path)
		{
			struct stat st{};
			return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
		}

		bool to_i64(std::string_view s, int64_t& v)
		{
			const bool neg = !s.empty() && s[0] == '-';
			const std::string_view digits = neg ? s.substr(1) : s;

			if (digits.empty() || digits.size() > 18)
			{
				return false;
			}

			int64_t n = 0;

			for (const char c : digits)
			{
				if (c < '0' || c > '9')
				{
					return false;
				}

				n = n * 10 + (c - '0');
			}

			v = neg ? -n : n;
			return true;
		}

		bool to_u64(std::string_view s, uint64_t& v)
		{
			if (s.empty() || s.size() > 19)
			{
				return false;
			}

			uint64_t n = 0;

			for (const char c : s)
			{
				if (c < '0' || c > '9')
				{
					return false;
				}

				n = n * 10 + static_cast<uint64_t>(c - '0');
			}

			v = n;
			return true;
		}

		int to_int(std::string_view s)
		{
			int64_t v = 0;
			return to_i64(s, v) && v >= -2147483647 && v <= 2147483647 ? static_cast<int>(v) : 0;
		}

		// A field's text: a control byte (TAB, CR, LF included) or 0x7f becomes a space; at most `max` bytes, cut where a character starts.
		std::string clean(std::string_view v, size_t max)
		{
			std::string out;
			out.reserve(std::min(v.size(), max));

			for (const char c : v)
			{
				const unsigned char u = static_cast<unsigned char>(c);
				out += u < 0x20 || u == 0x7f ? ' ' : c;
			}

			if (out.size() > max)
			{
				size_t cut = max;

				while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
				{
					cut--;
				}

				out.resize(cut);
			}

			return out;
		}

		// A title ID as the PS3's: four capitals, five digits.
		bool title_id_ok(std::string_view id)
		{
			if (id.size() != 9)
			{
				return false;
			}

			for (size_t i = 0; i < 9; i++)
			{
				const char c = id[i];

				if (i < 4 ? !(c >= 'A' && c <= 'Z') : !(c >= '0' && c <= '9'))
				{
					return false;
				}
			}

			return true;
		}

		bool key_ok(std::string_view key)
		{
			if (key.empty() || key.size() > k_max_key)
			{
				return false;
			}

			return std::none_of(key.begin(), key.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f; });
		}

		// The lines of a small text, CR taken off; a last line without its LF counts.
		std::vector<std::string_view> lines_of(std::string_view text)
		{
			std::vector<std::string_view> lines;
			size_t at = 0;

			while (at < text.size())
			{
				const size_t end = std::min(text.find('\n', at), text.size());
				std::string_view line = text.substr(at, end - at);

				if (!line.empty() && line.back() == '\r')
				{
					line.remove_suffix(1);
				}

				lines.push_back(line);
				at = end + 1;
			}

			return lines;
		}

		// "key=value" (false for a line without '=').
		bool key_value(std::string_view line, std::string_view& key, std::string_view& value)
		{
			const size_t eq = line.find('=');

			if (eq == std::string_view::npos || eq == 0)
			{
				return false;
			}

			key = line.substr(0, eq);
			value = line.substr(eq + 1);
			return true;
		}

		std::vector<std::string_view> fields_of(std::string_view line)
		{
			std::vector<std::string_view> fields;
			size_t at = 0;

			while (true)
			{
				const size_t tab = line.find('\t', at);
				fields.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));

				if (tab == std::string_view::npos)
				{
					return fields;
				}

				at = tab + 1;
			}
		}

		std::string field(std::string_view f)
		{
			return f == "-" ? std::string() : std::string(f);
		}

		// PS5SX3 TB18.1: what is at `path`, without following a link where lstat() answers. In the title on the console lstat() fails
		// (ENOSYS: TB14, ps5/filesystem/ps5_hdd0.h): every lstat-based check here answered "not there" on the console, the marker's first, so a
		// tile's start was taken for PS5SX3's own (TB18: the shelf, not the game). Not there (ENOENT, ENOTDIR) is not there; any other failure
		// asks stat(). (PS5SX3_HOMETILE_NO_LSTAT makes the host test's lstat() fail the console's way.)
		bool entry_stat(const std::string& path, struct stat& st)
		{
#ifdef PS5SX3_HOMETILE_TEST
			const bool no_lstat = std::getenv("PS5SX3_HOMETILE_NO_LSTAT") != nullptr;
#else
			constexpr bool no_lstat = false;
#endif

			if (!no_lstat && ::lstat(path.c_str(), &st) == 0)
			{
				return true;
			}

			if (!no_lstat && (errno == ENOENT || errno == ENOTDIR))
			{
				return false;
			}

			return ::stat(path.c_str(), &st) == 0;
		}

		// Reads at most `max` bytes of a regular file (opened without waiting: a FIFO put there is not read); false when it is not one, cannot
		// be read, or is longer.
		bool read_small(const std::string& path, size_t max, std::string& out)
		{
			const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);

			if (fd < 0)
			{
				return false;
			}

			struct stat st{};

			if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max)
			{
				::close(fd);
				return false;
			}

			out.assign(static_cast<size_t>(st.st_size) + 1, '\0');
			size_t got = 0;

			while (got < out.size())
			{
				const ssize_t n = ::read(fd, out.data() + got, out.size() - got);

				if (n < 0 && errno == EINTR)
				{
					continue;
				}

				if (n <= 0)
				{
					break;
				}

				got += static_cast<size_t>(n);
			}

			::close(fd);
			out.resize(got);
			return got <= max;
		}

		// Written as `tmp` (made new), then renamed to `file`; false (errno kept in `error`) when it could not be.
		bool write_new(const std::string& tmp, const std::string& file, const std::string& text, int mode, int& error)
		{
			error = 0;
			const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, mode);

			if (fd < 0)
			{
				error = errno;
				return false;
			}

			::fchmod(fd, static_cast<mode_t>(mode)); // (the console's umask would take the others' write)
			size_t done = 0;

			while (done < text.size())
			{
				const ssize_t n = ::write(fd, text.data() + done, text.size() - done);

				if (n < 0 && errno == EINTR)
				{
					continue;
				}

				if (n <= 0)
				{
					error = n < 0 ? errno : EIO;
					break;
				}

				done += static_cast<size_t>(n);
			}

			if (::close(fd) != 0 && !error)
			{
				error = errno ? errno : EIO;
			}

			if (!error && ::rename(tmp.c_str(), file.c_str()) != 0)
			{
				error = errno;
			}

			if (error)
			{
				::unlink(tmp.c_str());
				return false;
			}

			return true;
		}

		std::string file_name_of(std::string_view path)
		{
			const size_t slash = path.rfind('/');
			return std::string(slash == std::string_view::npos ? path : path.substr(slash + 1));
		}

		std::string number(int64_t v)
		{
			char buf[32];
			std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
			return buf;
		}
	}

	bool is_tile_id(std::string_view id)
	{
		if (id.size() != 9 || id.substr(0, 7) != "PPSA993" || id[7] < '0' || id[7] > '9' || id[8] < '0' || id[8] > '9')
		{
			return false;
		}

		const int n = (id[7] - '0') * 10 + (id[8] - '0');
		return n >= k_id_first && n <= k_id_last;
	}

	std::string dir()
	{
		return from_env("PS5SX3_GAMETILE_DIR", "/data/ps5sx3-game-tiles");
	}

	std::string requests_dir()
	{
		return dir() + "/requests";
	}

	std::string state_file()
	{
		return dir() + "/state.txt";
	}

	std::string marker_file()
	{
		return from_env("PS5SX3_GAMETILE_MARKER", "/app0/ps5sx3-game-tile.txt");
	}

	std::string run_file()
	{
		return ps5::paths::logs_dir() + "game-tile-run.txt";
	}

	bool normalise(std::string_view path, std::string& out)
	{
		out.clear();

		if (path.empty() || path[0] != '/' || path.size() > 4 * k_max_path)
		{
			return false;
		}

		std::string s;
		s.reserve(path.size());

		for (const char c : path)
		{
			const unsigned char u = static_cast<unsigned char>(c);

			if (u < 0x20 || u == 0x7f)
			{
				return false;
			}

			if (c == '/' && !s.empty() && s.back() == '/')
			{
				continue;
			}

			s += c;
		}

		while (s.size() > 1 && s.back() == '/')
		{
			s.pop_back();
		}

		if (s.size() > k_max_path)
		{
			return false;
		}

		for (size_t at = 1; at < s.size();)
		{
			const size_t end = std::min(s.find('/', at), s.size());
			const std::string_view part = std::string_view(s).substr(at, end - at);

			if (part == "." || part == "..")
			{
				return false;
			}

			at = end + 1;
		}

		out = std::move(s);
		return true;
	}

	bool canon(std::string_view path, std::string_view root, std::string& out, const fs_places& places)
	{
		out.clear();
		std::string p;

		if (!normalise(path, p))
		{
			return false;
		}

		std::string r;

		if (normalise(root, r) && r != "/" && under(p, r, true))
		{
			std::string c = "@root" + p.substr(r.size());

			if (c.size() > k_max_path)
			{
				return false;
			}

			out = std::move(c);
			return true;
		}

		if (!absolute_ok(p, places))
		{
			return false;
		}

		out = std::move(p);
		return true;
	}

	bool expand(std::string_view canonical, std::string_view root, std::string& out, const fs_places& places)
	{
		out.clear();
		std::string p;

		if (canonical == "@root" || canonical.substr(0, 6) == "@root/")
		{
			std::string r;

			if (!normalise(root, r) || r == "/" || !normalise(r + std::string(canonical.substr(5)), p))
			{
				return false;
			}

			out = std::move(p);
			return true;
		}

		if (!normalise(canonical, p) || !absolute_ok(p, places))
		{
			return false;
		}

		out = std::move(p);
		return true;
	}

	bool root_offers(std::string_view root)
	{
		return !root.empty() && !under(root, "/app0", true);
	}

	bool flag(std::string_view root, std::string_view name)
	{
		const std::string r(root), n(name);

		for (const std::string& p : {r + "/flags/" + n, r + "/flags/" + n + ".txt", r + "/" + n, r + "/" + n + ".txt"})
		{
			struct stat st{};

			if (::stat(p.c_str(), &st) == 0)
			{
				return true;
			}
		}

		return false;
	}

	bool tile_kind(std::string_view kind)
	{
		return kind == "Disc image" || kind == "Game folder" || kind == "Installed";
	}

	bool game_there(const std::string& path, uint64_t* size)
	{
		struct stat st{};

		if (::stat(path.c_str(), &st) != 0)
		{
			return false;
		}

		if (S_ISREG(st.st_mode))
		{
			if (size)
			{
				*size = static_cast<uint64_t>(st.st_size);
			}

			return st.st_size > 0;
		}

		return S_ISDIR(st.st_mode) && (is_file(path + "/PS3_GAME/PARAM.SFO") || is_file(path + "/PARAM.SFO"));
	}

	std::string request_text(const request& r)
	{
		std::string t(k_request_magic);
		t += '\n';
		const auto line = [&](const char* key, const std::string& value, size_t max)
		{
			if (!value.empty())
			{
				t += key;
				t += '=';
				t += clean(value, max);
				t += '\n';
			}
		};

		line("op", r.op, 16);
		line("path", r.path, k_max_path);
		line("tile", r.tile, 16);
		line("kind", r.kind, 32);

		if (r.size > 0)
		{
			line("size", number(static_cast<int64_t>(r.size)), 24);
		}

		line("key", r.key, k_max_key);
		line("title_id", r.title_id, 16);
		line("title", r.title, k_max_title);
		line("icon", r.icon, k_max_path);
		line("pic", r.pic, k_max_path);
		line("from", r.from, 64);
		return t;
	}

	std::string request_name(int64_t wall_ms, int pid, int seq)
	{
		char buf[80];
		std::snprintf(buf, sizeof(buf), "r-%013lld-%d-%03d.txt", static_cast<long long>(std::max<int64_t>(wall_ms, 0) % 10000000000000LL), std::max(pid, 0),
			((seq % 1000) + 1000) % 1000);
		return buf;
	}

	bool request_name_valid(std::string_view name)
	{
		// r-<13 digits>-<1 to 10 digits>-<3 digits>.txt
		const auto digits = [&](size_t at, size_t n) { return at + n <= name.size() && std::all_of(name.begin() + at, name.begin() + at + n, [](char c) { return c >= '0' && c <= '9'; }); };

		if (name.size() < 2 + 13 + 1 + 1 + 1 + 3 + 4 || name.substr(0, 2) != "r-" || !digits(2, 13) || name[15] != '-' || name.substr(name.size() - 4) != ".txt")
		{
			return false;
		}

		const size_t pid_end = name.find('-', 16);

		if (pid_end == std::string_view::npos || pid_end == 16 || pid_end - 16 > 10 || !digits(16, pid_end - 16))
		{
			return false;
		}

		return pid_end + 1 + 3 + 4 == name.size() && digits(pid_end + 1, 3);
	}

	bool write_request(const std::string& dir, const std::string& name, const std::string& text, std::string& why)
	{
		if (!request_name_valid(name) || text.size() > k_max_request)
		{
			why = "not a request (" + name + ", " + number(static_cast<int64_t>(text.size())) + " bytes)";
			return false;
		}

		struct stat st{};

		if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
		{
			why = dir + " is not there (no PS5SX3 Helper with game tiles has run)";
			return false;
		}

		const std::string stem = name.substr(0, name.size() - 4);
		int error = 0;

		// (a name is the press's own: one that is there already is not written over)
		if (entry_stat(dir + "/" + name, st))
		{
			why = dir + "/" + name + " is there already";
			return false;
		}

		if (!write_new(dir + "/." + stem + ".tmp", dir + "/" + name, text, 0666, error))
		{
			why = dir + "/" + name + " could not be written: " + std::strerror(error);
			return false;
		}

		return true;
	}

	bool parse_state(std::string_view text, state& out)
	{
		out = {};
		const std::vector<std::string_view> lines = lines_of(text);

		if (lines.empty())
		{
			return false;
		}

		const std::vector<std::string_view> head = fields_of(lines[0]);

		if (head.size() < 2 || head[0] != k_state_magic || head[1] != "1")
		{
			return false;
		}

		for (size_t i = 2; i < head.size(); i++)
		{
			std::string_view key, value;

			if (!key_value(head[i], key, value))
			{
				continue;
			}

			if (key == "helper") out.helper = to_int(value);
			else if (key == "pid") out.pid = to_int(value);
			else if (key == "enabled") out.enabled = value != "0";
			else if (key == "max") out.max = to_int(value);
			else if (key == "count") out.count = to_int(value);
			else if (key == "free_mb") to_i64(value, out.free_mb);
			else if (key == "time") to_i64(value, out.time);
		}

		for (size_t i = 1; i < lines.size(); i++)
		{
			const std::vector<std::string_view> f = fields_of(lines[i]);

			if (f[0] == "tile" && f.size() >= 7 && is_tile_id(f[1]))
			{
				out.tiles.push_back({std::string(f[1]), field(f[2]), field(f[3]), field(f[4]), field(f[5]), field(f[6])});
			}
			else if (f[0] == "req" && f.size() >= 5)
			{
				req_line r{field(f[1]), field(f[2]), field(f[3]), 0};
				to_i64(f[4], r.time);
				out.reqs.push_back(std::move(r));
			}
		}

		return true;
	}

	read_result read_state(const std::string& file, file_stamp& stamp, state& out)
	{
		struct stat st{};

		if (::stat(file.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
		{
			stamp = {};
			return read_result::gone;
		}

		file_stamp now;
		now.there = true;
		now.dev = static_cast<uint64_t>(st.st_dev);
		now.ino = static_cast<uint64_t>(st.st_ino);
		now.size = static_cast<int64_t>(st.st_size);
		now.mtime = static_cast<int64_t>(st.st_mtime);
		// (the helper writes state.txt new and renames it in: two writes within a second can give back the inode it had and the same size, as
		// "waiting app" -> "waiting smp" does; the nanoseconds tell them apart)
		now.mtime_ns = static_cast<int64_t>(st.st_mtim.tv_nsec);

		if (now == stamp)
		{
			return read_result::same;
		}

		stamp = now;
		std::string text;
		state s;

		if (static_cast<uint64_t>(st.st_size) > k_max_state || !read_small(file, k_max_state, text) || !parse_state(text, s))
		{
			return read_result::bad;
		}

		out = std::move(s);
		return read_result::changed;
	}

	marker parse_marker(std::string_view text)
	{
		marker m;
		m.present = true;

		if (text.size() > k_max_marker)
		{
			m.why = "it is longer than 4096 bytes";
			return m;
		}

		const std::vector<std::string_view> lines = lines_of(text);

		if (lines.empty() || lines[0] != k_marker_magic)
		{
			m.why = "its first line is not \"" + std::string(k_marker_magic) + "\" (another version?)";
			return m;
		}

		for (size_t i = 1; i < lines.size(); i++)
		{
			std::string_view key, value;

			if (!key_value(lines[i], key, value))
			{
				continue;
			}

			if (key == "tile") m.tile = value;
			else if (key == "path") m.path = value;
			else if (key == "kind") m.kind = value;
			else if (key == "size") to_u64(value, m.size);
			else if (key == "key") m.key = value;
			else if (key == "title_id") m.title_id = value;
			else if (key == "title") m.title = clean(value, k_max_title);
			else if (key == "eboot") m.eboot = value;
			else if (key == "made") to_i64(value, m.made);
			else if (key == "helper") m.helper = to_int(value);
		}

		if (!is_tile_id(m.tile))
		{
			m.why = "its tile ID \"" + clean(m.tile, 32) + "\" is not one of PS5SX3's game tiles";
			return m;
		}

		if (m.path.empty() || m.path.size() > k_max_path || (m.path[0] != '/' && m.path.substr(0, 5) != "@root"))
		{
			m.why = "it names no game (path=)";
			return m;
		}

		if (!key_ok(m.key))
		{
			m.key.clear();
		}

		if (!title_id_ok(m.title_id))
		{
			m.title_id.clear();
		}

		m.valid = true;
		return m;
	}

	marker read_marker(const std::string& file)
	{
		struct stat st{};

		if (!entry_stat(file, st))
		{
			return {};
		}

		std::string text;

		if (!read_small(file, k_max_marker, text))
		{
			marker m;
			m.present = true;
			m.why = "it cannot be read (not a regular file, or longer than 4096 bytes)";
			return m;
		}

		return parse_marker(text);
	}

	const marker& own()
	{
		static const marker s_own = read_marker(marker_file());
		return s_own;
	}

	namespace
	{
		// (read at the title's static initialisation: before the jailbreak, from the title's own /app0)
		[[maybe_unused]] const bool g_own_read = (own(), true);
	}

	bool started_from_tile()
	{
		return own().present;
	}

	bool write_run_file(const std::string& file, const std::string& tile, const std::string& key, int pid, int64_t now)
	{
		const std::string text = std::string(k_run_magic) + "\ntile=" + clean(tile, 16) + "\npid=" + number(pid) + "\nkey=" + clean(key, k_max_key) +
			"\nstarted=" + number(now) + "\n";
		const std::string tmp = file + ".tmp";
		::unlink(tmp.c_str());
		int error = 0;
		return write_new(tmp, file, text, 0666, error);
	}

	run_record take_run_file(const std::string& file, int64_t now)
	{
		run_record r;
		struct stat st{};

		if (!entry_stat(file, st))
		{
			return r;
		}

		std::string text;
		const bool read = S_ISREG(st.st_mode) && read_small(file, 4096, text);
		::unlink(file.c_str()); // (used once, whatever it says)

		if (!read)
		{
			return r;
		}

		const std::vector<std::string_view> lines = lines_of(text);

		if (lines.empty() || lines[0] != k_run_magic)
		{
			return r;
		}

		for (size_t i = 1; i < lines.size(); i++)
		{
			std::string_view key, value;

			if (!key_value(lines[i], key, value))
			{
				continue;
			}

			if (key == "tile") r.tile = value;
			else if (key == "key") r.key = value;
			else if (key == "pid") r.pid = to_int(value);
			else if (key == "started") to_i64(value, r.started);
		}

		r.there = true;
		r.age = now - static_cast<int64_t>(st.st_mtime);
		return r;
	}

	bool way_back(const run_record& r, std::string_view tile)
	{
		// (a little ahead is the clocks' rounding)
		return r.there && !tile.empty() && r.tile == tile && r.age >= -5 && r.age <= k_way_back_seconds;
	}

	namespace
	{
		struct run_state
		{
			bool active = false;
			std::string file;
			clock::time_point last{};
		};

		run_state& runs()
		{
			static run_state s;
			return s;
		}
	}

	void run_begin(const std::string& key)
	{
		const marker& m = own();
		run_state& s = runs();
		s.active = false;

		if (!m.present || !m.valid)
		{
			return;
		}

		s.file = run_file();
		s.last = clock::now();
		s.active = write_run_file(s.file, m.tile, key, static_cast<int>(::getpid()), static_cast<int64_t>(std::time(nullptr)));

		if (!s.active)
		{
			ps5::log::warning("HOMETILE", "%s could not be written (a start of the tile right after this game would start it again)", s.file.c_str());
		}
	}

	void run_touch()
	{
		run_state& s = runs();

		if (!s.active)
		{
			return;
		}

		const clock::time_point now = clock::now();

		if (now - s.last < std::chrono::seconds(k_run_touch_seconds))
		{
			return;
		}

		s.last = now;
		::utime(s.file.c_str(), nullptr);
	}

	void run_end()
	{
		run_state& s = runs();

		if (s.active)
		{
			::unlink(s.file.c_str());
			s.active = false;
		}
	}

	start_result decide_start(const marker& m, const start_env& env)
	{
		start_result r;

		if (!m.present)
		{
			r.log = "no marker: not a game tile";
			return r;
		}

		if (!m.valid)
		{
			r.kind = start_kind::not_found;
			r.notice = "This home screen tile cannot be read";
			r.log = "its marker cannot be used: " + m.why + ": the shelf";
			return r;
		}

		if (env.noboot)
		{
			r.focus_key = m.key;
			r.log = "flags/gametile_noboot: the shelf instead of its game";
			return r;
		}

		// The way back: the PS5 started the tile's app again right after one of its games.
		if (!env.run_file.empty())
		{
			const run_record run = take_run_file(env.run_file, env.now);

			if (way_back(run, m.tile))
			{
				r.kind = start_kind::way_back;
				r.focus_key = run.key.empty() ? m.key : run.key;
				r.log = "the way back from a game of this tile (its run file is " + number(run.age) + " s old, pid " + number(run.pid) + "): the shelf";
				return r;
			}

			if (run.there)
			{
				r.log = "an older run file (" + (run.tile.empty() ? std::string("no tile") : run.tile) + ", " + number(run.age) + " s) was dropped; ";
			}
		}

		std::string path;

		if (!expand(m.path, env.root, path, env.places))
		{
			r.kind = start_kind::not_found;
			r.notice = "This home screen tile cannot be read";
			r.focus_key = m.key;
			r.log += "its path " + m.path + " is not one of this root's (" + env.root + "): the shelf";
			return r;
		}

		const bool image = m.kind == "Disc image";
		uint64_t size = 0;
		bool found = game_there(path, &size);
		std::string how;

		// A drive the console may still be mounting: looked at a few times.
		if (!found && drive_len(path, env.places.mnt) > 0)
		{
			for (int i = 1; i < env.mnt_tries && !found; i++)
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(env.mnt_wait_ms));
				found = game_there(path, &size);
			}

			if (found)
			{
				how = " (its drive came after a moment)";
			}
		}

		// The same place on another USB drive number (a drive put in another port), a disc image of the same size.
		if (const size_t d = drive_len(path, env.places.mnt); !found && d > 0)
		{
			const std::string rest = path.substr(d);

			for (int n = 0; n < 8 && !found; n++)
			{
				const std::string other = env.places.mnt + "/usb" + static_cast<char>('0' + n) + rest;
				uint64_t other_size = 0;

				if (other != path && game_there(other, &other_size) && (!image || m.size == 0 || other_size == m.size))
				{
					how = " (found on " + other.substr(0, d) + " instead of " + path.substr(0, d) + ")";
					path = other;
					size = other_size;
					found = true;
				}
			}
		}

		// An installed game: dev_hdd0 may have moved (Game data location). (PS5SX3 TB18.1: a PS1 Classic's tile names its USRDIR/ISO.BIN.EDAT.)
		if (!found && m.kind == "Installed" && !m.title_id.empty() && !env.installed_dir.empty())
		{
			std::string dir = env.installed_dir;

			if (dir.back() != '/')
			{
				dir += '/';
			}

			const std::string other = dir + m.title_id + (path.ends_with(shelf::k_ps1_classic_file) ? shelf::k_ps1_classic_file : "/USRDIR/EBOOT.BIN");

			if (game_there(other))
			{
				how = " (in the game data folder " + dir + ")";
				path = other;
				found = true;
			}
		}

		const std::string name = m.kind == "Installed" ? (!m.title.empty() ? m.title : !m.title_id.empty() ? m.title_id : file_name_of(path)) : file_name_of(path);

		if (!found)
		{
			r.kind = start_kind::not_found;
			r.notice = "The game of this home screen tile was not found; " + name;
			r.focus_key = m.key;
			r.log += path + " is not there: the shelf";
			return r;
		}

		struct stat st{};
		const bool folder = ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
		shelf::game_entry& g = r.game;
		g.key = !m.key.empty() ? m.key : !m.title_id.empty() ? m.title_id : "file:" + name;
		g.title = !m.title.empty() ? m.title : !m.title_id.empty() ? m.title_id : name;
		g.title_id = m.title_id;
		g.path = path;
		g.kind = tile_kind(m.kind) ? m.kind : folder ? "Game folder" : "Disc image";
		g.size_bytes = folder ? 0 : size;
		g.region = shelf::region_of(g.title_id);

		if (env.art_base)
		{
			const std::string base = env.art_base(g.key);

			if (is_file(base + ".icon0.png"))
			{
				g.icon_path = base + ".icon0.png";
			}

			if (is_file(base + ".pic1.png"))
			{
				g.pic_path = base + ".pic1.png";
			}
		}

		r.kind = start_kind::boot;
		r.log += "\"" + g.title + "\" (" + g.path + ")" + how;
		return r;
	}

	// ---- client ----

	std::string client::requests() const
	{
		return m_dir.empty() ? requests_dir() : m_dir;
	}

	void client::refresh(bool helper_ok, clock::time_point now, int64_t wall_now)
	{
		(void)wall_now;
		m_helper_ok = helper_ok;
		const std::string dir = requests();

		// Own requests: taken (the file gone: the helper has applied it and said so in state.txt), or taken back after 15 s.
		for (auto it = m_pending.begin(); it != m_pending.end();)
		{
			const std::string file = dir + "/" + it->name;
			struct stat st{};

			if (!entry_stat(file, st))
			{
				it = m_pending.erase(it);
				continue;
			}

			if (now - it->at >= std::chrono::seconds(k_withdraw_seconds))
			{
				if (::unlink(file.c_str()) == 0)
				{
					ps5::log::warning("HOMETILE", "the PS5SX3 Helper did not take %s (%s %s) in %d s: taken back", it->name.c_str(), it->op.c_str(), it->path.c_str(),
						k_withdraw_seconds);
					m_withdrawn.push_back({it->path, now});
				}

				it = m_pending.erase(it); // (ENOENT: taken just then)
				continue;
			}

			++it;
		}

		std::erase_if(m_withdrawn, [&](const withdrawn& w) { return now - w.at > std::chrono::seconds(k_no_answer_seconds); });

		if (!helper_ok)
		{
			return;
		}

		const std::string file = m_state_file.empty() ? state_file() : m_state_file;
		const read_result rr = read_state(file, m_stamp, m_state);

		if (rr == read_result::changed)
		{
			// (said when the tiles or their states change, not at each of the helper's writes)
			std::string said = "helper " + number(m_state.helper) + (m_state.enabled ? "" : ", nogametile") + ", " + number(static_cast<int64_t>(m_state.tiles.size())) +
				" tile(s) of " + number(m_state.max);

			for (const tile_line& t : m_state.tiles)
			{
				said += "; " + t.id + " " + t.status + (t.detail.empty() ? std::string() : "/" + t.detail) + " " + t.path;
			}

			if (said != m_said)
			{
				m_said = said;
				ps5::log::info("HOMETILE", "the helper says: %s (%lld MB free)", said.c_str(), static_cast<long long>(m_state.free_mb));
			}

			m_have_state = true;
		}
		else if (rr == read_result::gone || rr == read_result::bad)
		{
			if (m_have_state)
			{
				ps5::log::warning("HOMETILE", "the helper's %s is %s", file.c_str(), rr == read_result::gone ? "gone" : "not a state file (or too big)");
			}

			m_state = {};
			m_have_state = false;
		}
	}

	const tile_line* client::tile_of(std::string_view canonical) const
	{
		if (!m_helper_ok || !m_have_state)
		{
			return nullptr;
		}

		for (const tile_line& t : m_state.tiles)
		{
			// PS5SX3 TB18.1: a tile the helper takes off is not the game's tile any more. It is hidden at once; the rest (its folder once its
			// own PS5SX3 closed, ShadowMount+'s uninstall once no app runs, the rows the shell leaves) is the helper's to finish. TB18's shelf
			// said "Removing from Home Screen" until all of that was done (while PS5SX3 is up: never, as the uninstall waits for no app) and
			// offered no Add meanwhile. An Add now makes another tile (another ID) while the old one goes.
			if (t.path == canonical && t.status != "removing")
			{
				return &t;
			}
		}

		return nullptr;
	}

	shelf::home_tile_phase client::phase_of(const std::string& canonical, clock::time_point now, int64_t wall_now) const
	{
		using shelf::home_tile_phase;

		// The shelf's own request that is not taken yet (the last press wins).
		for (auto it = m_pending.rbegin(); it != m_pending.rend(); ++it)
		{
			if (it->path == canonical)
			{
				return it->op == "remove" ? home_tile_phase::asking_remove : home_tile_phase::asking_add;
			}
		}

		if (const tile_line* t = tile_of(canonical))
		{
			return shelf::home_tile_phase_of(t->status, t->detail);
		}

		// PS5SX3 TB18.2: the game's tile is being taken off (no new one asked): it goes only once PS5SX3 is closed, as ShadowMount+ removes
		// nothing while an app runs. TB18.1 said nothing (the row was a plain Add), TB18 said "Removing" until then; the row now offers Add
		// and says when the old tile goes.
		for (const tile_line& t : m_state.tiles)
		{
			if (t.path == canonical && t.status == "removing")
			{
				return home_tile_phase::leaving;
			}
		}

		for (const withdrawn& w : m_withdrawn)
		{
			if (w.path == canonical && now - w.at <= std::chrono::seconds(k_no_answer_seconds))
			{
				return home_tile_phase::no_answer;
			}
		}

		// The last request for the path, when it failed (in the last 10 minutes).
		if (m_have_state)
		{
			const req_line* last = nullptr;

			for (const req_line& r : m_state.reqs)
			{
				if (r.path == canonical && (!last || r.time >= last->time))
				{
					last = &r;
				}
			}

			if (last && wall_now - last->time <= k_req_seconds && last->time - wall_now <= 60)
			{
				return shelf::home_tile_failure_of(last->result);
			}
		}

		return home_tile_phase::none;
	}

	shelf::home_tiles_view client::view(const std::vector<shelf::game_entry>& games, std::string_view root, bool off, clock::time_point now, int64_t wall_now,
		const fs_places& places) const
	{
		shelf::home_tiles_view v;
		v.known = true;
		v.helper = m_helper_ok;
		v.off = off || (m_helper_ok && m_have_state && !m_state.enabled);
		const bool offers = root_offers(root);

		for (const shelf::game_entry& g : games)
		{
			std::string c;
			// (PS5SX3 TB23: nor has a multi-game disc image's other game: the image's path is its first game's, and its tile)
			const bool has_canon = !shelf::is_image_extra_game(g) && canon(g.path, root, c, places);
			shelf::home_tile_game t;
			// (a disc played from the drive has no path of this kind: its image is made when it starts)
			t.eligible = offers && has_canon && tile_kind(g.kind) && key_ok(g.key);

			if (has_canon && m_helper_ok)
			{
				t.phase = phase_of(c, now, wall_now);
			}

			if (t.eligible || t.phase != shelf::home_tile_phase::none)
			{
				v.games[g.key] = t;
			}
		}

		return v;
	}

	bool client::queue(request r, clock::time_point now, int64_t wall_ms, std::string& why)
	{
		const std::string name = request_name(wall_ms, static_cast<int>(::getpid()), m_seq++);
		const std::string text = request_text(r);

		if (!write_request(requests(), name, text, why))
		{
			return false;
		}

		ps5::log::info("HOMETILE", "asked the PS5SX3 Helper: %s %s (%s)", r.op.c_str(), r.path.empty() ? r.tile.c_str() : r.path.c_str(), name.c_str());
		m_pending.push_back({name, r.op, r.path, now});
		return true;
	}

	bool client::queue_add(const shelf::game_entry& game, std::string_view root, const std::string& from, clock::time_point now, int64_t wall_ms, std::string& why,
		const fs_places& places)
	{
		request r;
		r.op = "add";

		if (!root_offers(root) || shelf::is_image_extra_game(game) || !canon(game.path, root, r.path, places) || !tile_kind(game.kind) || !key_ok(game.key))
		{
			why = game.path + " cannot have a home screen tile (its place, its kind or its key" + (shelf::is_image_extra_game(game) ? "; a multi-game disc image's " + game.game_dir +
				", which shares the image's tile)" : ")");
			return false;
		}

		r.kind = game.kind;
		r.size = game.kind == "Disc image" ? game.size_bytes : 0;
		r.key = game.key;
		r.title_id = title_id_ok(game.title_id) ? game.title_id : std::string();
		r.title = game.title;
		r.from = from;

		// The pictures the shelf keeps for the game (the helper checks them: PNG, at most 16 MB).
		if (std::string c; !game.icon_path.empty() && canon(game.icon_path, root, c, places))
		{
			r.icon = c;
		}

		if (std::string c; !game.pic_path.empty() && canon(game.pic_path, root, c, places))
		{
			r.pic = c;
		}

		return queue(std::move(r), now, wall_ms, why);
	}

	bool client::queue_remove(const std::string& canonical, const std::string& from, clock::time_point now, int64_t wall_ms, std::string& why)
	{
		if (canonical.empty())
		{
			why = "no path";
			return false;
		}

		request r;
		r.op = "remove";
		r.path = canonical;
		r.from = from;
		return queue(std::move(r), now, wall_ms, why);
	}
}
