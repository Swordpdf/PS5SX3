// RPCS3-PS5 (PS5SX3 TB9): the checks of the PPU recompiler's object cache (see ps5_jit_cache.h for why).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_jit_cache.h"

#include "ps5/filesystem/ps5_entry.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <zlib.h>

namespace ps5::jit_cache
{
	namespace
	{
		// This run's start: the title's static initialisation, before anything is compiled or written.
		const std::time_t g_run_started = std::time(nullptr);

		__attribute__((format(printf, 1, 2))) std::string format(const char* fmt, ...)
		{
			char buffer[512];
			va_list args;
			va_start(args, fmt);
			const int n = std::vsnprintf(buffer, sizeof(buffer), fmt, args);
			va_end(args);
			return n < 0 ? std::string() : std::string(buffer, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(buffer) - 1));
		}

		// The first bytes of a file, for the log ("1f 8b 08 00").
		std::string hex(const std::uint8_t* data, std::size_t count)
		{
			std::string text;

			for (std::size_t i = 0; i < count; i++)
			{
				text += format(i ? " %02x" : "%02x", data[i]);
			}

			return text;
		}

		// ELF is little-endian here (the class and data encoding are checked first); read byte by byte, so that alignment does not matter.
		std::uint64_t le(const std::uint8_t* p, unsigned bytes)
		{
			std::uint64_t value = 0;

			for (unsigned i = bytes; i--;)
			{
				value = value << 8 | p[i];
			}

			return value;
		}

		// [offset, offset + length) lies inside `size` bytes (and the sum does not wrap around).
		bool inside(std::uint64_t offset, std::uint64_t length, std::uint64_t size)
		{
			return offset <= size && length <= size - offset;
		}

		const char* zlib_code(int code)
		{
			switch (code)
			{
			case Z_NEED_DICT: return "a dictionary is needed";
			case Z_DATA_ERROR: return "data error";
			case Z_MEM_ERROR: return "out of memory";
			case Z_STREAM_ERROR: return "stream error";
			case Z_BUF_ERROR: return "no progress";
			default: return "error";
			}
		}

		// The bytes of `file`: 0, or errno (ENOENT: it is not there).
		int read_whole(const std::string& file, std::vector<std::uint8_t>& out)
		{
			out.clear();

			const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);

			if (fd < 0)
			{
				return errno;
			}

			struct ::stat st{};

			if (::fstat(fd, &st) != 0)
			{
				const int error = errno;
				::close(fd);
				return error;
			}

			if (!S_ISREG(st.st_mode) || st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > max_object_size)
			{
				::close(fd);
				return S_ISDIR(st.st_mode) ? EISDIR : S_ISREG(st.st_mode) ? EFBIG : EINVAL;
			}

			out.resize(static_cast<std::size_t>(st.st_size));
			std::size_t done = 0;

			while (done < out.size())
			{
				const ssize_t r = ::read(fd, out.data() + done, out.size() - done);

				if (r > 0)
				{
					done += static_cast<std::size_t>(r);
				}
				else if (r < 0 && errno == EINTR)
				{
					continue;
				}
				else if (r < 0)
				{
					const int error = errno;
					::close(fd);
					out.clear();
					return error;
				}
				else
				{
					break; // shorter than fstat said: what there is gets checked as it is
				}
			}

			::close(fd);
			out.resize(done);
			return 0;
		}

		constexpr std::uint32_t sht_null = 0;
		constexpr std::uint32_t sht_symtab = 2;
		constexpr std::uint32_t sht_strtab = 3;
		constexpr std::uint32_t sht_rela = 4;
		constexpr std::uint32_t sht_nobits = 8;
		constexpr std::uint32_t sht_rel = 9;

		// keep_object()'s objects by their path, and the sum of their sizes.
		std::mutex g_kept_mutex;
		std::map<std::string, std::vector<std::uint8_t>> g_kept;
		std::size_t g_kept_bytes = 0;

		// A kept object, decompressed and checked as a file's is: false when there is none for `path`.
		bool read_kept_object(const std::string& path, std::uint16_t machine, cached_object& result)
		{
			std::lock_guard lock(g_kept_mutex);
			const auto found = g_kept.find(path);
			std::vector<std::uint8_t> bytes;
			std::string why;

			if (found == g_kept.end() || !gunzip_whole(found->second.data(), found->second.size(), bytes, why) || !object_problem(bytes.data(), bytes.size(), machine).empty())
			{
				return false;
			}

			result = {};
			result.bytes = std::move(bytes);
			result.file = path + ".gz (in memory)";
			return true;
		}
	}

	bool gunzip_whole(const void* src, std::size_t size, std::vector<std::uint8_t>& out, std::string& why)
	{
		out.clear();
		why.clear();

		const auto* in = static_cast<const std::uint8_t*>(src);

		if (!size)
		{
			why = "the file is empty";
			return false;
		}

		if (size < 2 || in[0] != 0x1f || in[1] != 0x8b)
		{
			why = format("not a gzip stream: it begins with %s, not 1f 8b", hex(in, std::min<std::size_t>(size, 8)).c_str());
			return false;
		}

		// Ten bytes of header, two of deflate data at least, eight of trailer.
		if (size < 20)
		{
			why = format("%zu bytes, too short for a gzip stream", size);
			return false;
		}

		// The trailer's last four bytes are the length of what was compressed (modulo 4 GiB): the first buffer's size when it is believable,
		// with a little room so that inflate reaches the trailer without another buffer. A damaged trailer must not make the title ask for
		// much memory; the buffer grows as the data comes out.
		const std::uint64_t isize = le(in + size - 4, 4);
		std::size_t capacity = isize && isize <= std::uint64_t{size} * 64 ? static_cast<std::size_t>(isize) + 64 : size * 4;
		capacity = std::clamp<std::size_t>(capacity, 4096, max_object_size);

		z_stream zs{};

		if (inflateInit2_(&zs, 16 + MAX_WBITS, ZLIB_VERSION, static_cast<int>(sizeof(z_stream))) != Z_OK)
		{
			why = "zlib could not start";
			return false;
		}

		out.resize(capacity);

		std::size_t used = 0;     // input bytes inflate took
		std::size_t produced = 0; // output bytes it made
		bool whole = false;

		while (true)
		{
			if (produced == out.size())
			{
				if (out.size() >= max_object_size)
				{
					why = format("it decompresses to more than %zu MiB", max_object_size >> 20);
					break;
				}

				out.resize(std::min(out.size() * 2, max_object_size));
			}

			const auto in_now = static_cast<uInt>(std::min<std::size_t>(size - used, UINT_MAX));
			const auto out_now = static_cast<uInt>(std::min<std::size_t>(out.size() - produced, UINT_MAX));

			zs.next_in = const_cast<Bytef*>(in + used); // zlib only reads it (the cast is for a zlib.h without ZLIB_CONST)
			zs.avail_in = in_now;
			zs.next_out = out.data() + produced;
			zs.avail_out = out_now;

			const int ret = inflate(&zs, Z_NO_FLUSH);

			used += in_now - zs.avail_in;
			produced += out_now - zs.avail_out;

			if (ret == Z_STREAM_END)
			{
				whole = true;
				break;
			}

			if (ret == Z_OK || (ret == Z_BUF_ERROR && zs.avail_out == 0))
			{
				continue; // more to come (the buffer grows above when it is full)
			}

			if (ret == Z_BUF_ERROR && used == size)
			{
				why = format("cut short: the stream stops after %zu bytes (%zu bytes of the object), before its end", size, produced);
				break;
			}

			why = format("damaged %zu bytes into the file of %zu (zlib: %s)", used, size, zs.msg ? zs.msg : zlib_code(ret));
			break;
		}

		inflateEnd(&zs);

		if (whole && used != size)
		{
			why = format("%zu bytes follow the end of its gzip stream", size - used);
			whole = false;
		}

		if (!whole)
		{
			out.clear();
			out.shrink_to_fit();
			return false;
		}

		out.resize(produced);
		return true;
	}

	std::string object_problem(const void* data, std::size_t size, std::uint16_t machine)
	{
		const auto* p = static_cast<const std::uint8_t*>(data);

		if (size < 64)
		{
			return format("%zu bytes, shorter than an ELF header", size);
		}

		if (std::memcmp(p, "\x7f" "ELF", 4) != 0)
		{
			return format("not an ELF object: it begins with %s, not 7f 45 4c 46", hex(p, 8).c_str());
		}

		if (p[4] != 2 || p[5] != 1 || p[6] != 1)
		{
			return format("not a 64-bit little-endian ELF object of version 1 (class %u, data %u, version %u)", static_cast<unsigned>(p[4]),
				static_cast<unsigned>(p[5]), static_cast<unsigned>(p[6]));
		}

		const std::uint64_t type = le(p + 16, 2);
		const std::uint64_t mach = le(p + 18, 2);
		const std::uint64_t version = le(p + 20, 4);
		const std::uint64_t phoff = le(p + 32, 8);
		const std::uint64_t shoff = le(p + 40, 8);
		const std::uint64_t ehsize = le(p + 52, 2);
		const std::uint64_t phentsize = le(p + 54, 2);
		const std::uint64_t phnum = le(p + 56, 2);
		const std::uint64_t shentsize = le(p + 58, 2);
		const std::uint64_t shnum = le(p + 60, 2);
		const std::uint64_t shstrndx = le(p + 62, 2);

		if (type != 1)
		{
			return format("not a relocatable object (ELF type %llu)", static_cast<unsigned long long>(type));
		}

		if (mach != machine)
		{
			return format("made for ELF machine %llu, not %u", static_cast<unsigned long long>(mach), static_cast<unsigned>(machine));
		}

		if (version != 1 || ehsize != 64)
		{
			return format("ELF version %llu, header size %llu", static_cast<unsigned long long>(version), static_cast<unsigned long long>(ehsize));
		}

		if (phnum && (phentsize != 56 || !inside(phoff, phnum * 56, size)))
		{
			return "the program header table lies outside the file";
		}

		if (!shoff || shentsize != 64 || shoff % 8)
		{
			return format("no usable section header table (at %llu, entries of %llu bytes)", static_cast<unsigned long long>(shoff),
				static_cast<unsigned long long>(shentsize));
		}

		if (!inside(shoff, 64, size))
		{
			return format("the section header table (at %llu) lies past the end of the object (%zu bytes)", static_cast<unsigned long long>(shoff), size);
		}

		const std::uint8_t* sh0 = p + shoff;

		// With 0xff00 sections or more, the count and the name table's index are in section 0 (sh_size, sh_link).
		const std::uint64_t count = shnum ? shnum : le(sh0 + 32, 8);
		const std::uint64_t names = shstrndx == 0xffff ? le(sh0 + 40, 4) : shstrndx;

		if (!count || count > (size - shoff) / 64)
		{
			return format("the section header table (%llu sections at %llu) lies past the end of the object (%zu bytes)", static_cast<unsigned long long>(count),
				static_cast<unsigned long long>(shoff), size);
		}

		if (le(sh0 + 4, 4) != sht_null)
		{
			return "section 0 is not the null section";
		}

		const auto section_type = [&](std::uint64_t index) { return static_cast<std::uint32_t>(le(sh0 + index * 64 + 4, 4)); };

		if (!names || names >= count || section_type(names) != sht_strtab)
		{
			return format("no section name table (section %llu of %llu)", static_cast<unsigned long long>(names), static_cast<unsigned long long>(count));
		}

		const std::uint64_t names_size = le(sh0 + names * 64 + 32, 8);
		std::uint64_t symbol_tables = 0;

		for (std::uint64_t i = 1; i < count; i++)
		{
			const std::uint8_t* sh = sh0 + i * 64;
			const std::uint64_t name = le(sh + 0, 4);
			const std::uint32_t stype = static_cast<std::uint32_t>(le(sh + 4, 4));
			const std::uint64_t offset = le(sh + 24, 8);
			const std::uint64_t length = le(sh + 32, 8);
			const std::uint64_t link = le(sh + 40, 4);
			const std::uint64_t info = le(sh + 44, 4);
			const std::uint64_t entsize = le(sh + 56, 8);
			const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };

			if (stype != sht_null && stype != sht_nobits && !inside(offset, length, size))
			{
				return format("section %llu (%llu bytes at %llu) lies past the end of the object (%zu bytes)", u(i), u(length), u(offset), size);
			}

			if (name >= names_size)
			{
				return format("section %llu: its name lies outside the section name table", u(i));
			}

			switch (stype)
			{
			case sht_symtab:
			{
				if (entsize != 24 || length % 24)
				{
					return format("section %llu: a symbol table of %llu bytes in entries of %llu", u(i), u(length), u(entsize));
				}

				if (!link || link >= count || section_type(link) != sht_strtab)
				{
					return format("section %llu: the symbol table's string table (section %llu) is not one", u(i), u(link));
				}

				symbol_tables++;
				break;
			}
			case sht_strtab:
			{
				if (length && p[offset + length - 1] != 0)
				{
					return format("section %llu: a string table that does not end with a zero byte", u(i));
				}

				break;
			}
			case sht_rela:
			case sht_rel:
			{
				const std::uint64_t entry = stype == sht_rela ? 24 : 16;

				if (entsize != entry || length % entry)
				{
					return format("section %llu: relocations of %llu bytes in entries of %llu", u(i), u(length), u(entsize));
				}

				if (!link || link >= count || section_type(link) != sht_symtab || info >= count)
				{
					return format("section %llu: relocations for section %llu with the symbols of section %llu", u(i), u(info), u(link));
				}

				break;
			}
			default:
				break;
			}
		}

		if (!symbol_tables)
		{
			return "no symbol table";
		}

		return {};
	}

	cached_object read_cached_object(const std::string& path, std::uint16_t machine)
	{
		cached_object result;
		std::vector<std::uint8_t> raw;
		bool compressed = true;

		result.file = path + ".gz";
		int error = read_whole(result.file, raw);

		if (error == ENOENT)
		{
			compressed = false;
			result.file = path;
			error = read_whole(result.file, raw);
		}

		if (error == ENOENT)
		{
			result.file.clear();
			read_kept_object(path, machine, result);
			return result;
		}

		if (error)
		{
			result.problem = format("it cannot be read: %s", std::strerror(error));
		}
		else if (compressed)
		{
			gunzip_whole(raw.data(), raw.size(), result.bytes, result.problem);
		}
		else
		{
			result.bytes = std::move(raw);
		}

		if (result.problem.empty())
		{
			result.problem = object_problem(result.bytes.data(), result.bytes.size(), machine);
		}

		if (!result.problem.empty())
		{
			result.bytes.clear();
			result.bytes.shrink_to_fit();
			result.removed = remove_file(result.file, result.remove_error);
		}

		return result;
	}

	bool keep_object(const std::string& path, std::vector<std::uint8_t> gz)
	{
		std::lock_guard lock(g_kept_mutex);

		if (gz.empty() || gz.size() > max_kept_bytes - g_kept_bytes)
		{
			return false;
		}

		std::vector<std::uint8_t>& kept = g_kept[path];
		g_kept_bytes += gz.size() - kept.size();
		kept = std::move(gz);
		return true;
	}

	void forget_object(const std::string& path)
	{
		std::lock_guard lock(g_kept_mutex);

		if (const auto found = g_kept.find(path); found != g_kept.end())
		{
			g_kept_bytes -= found->second.size();
			g_kept.erase(found);
		}
	}

	void forget_objects()
	{
		std::lock_guard lock(g_kept_mutex);
		g_kept.clear();
		g_kept_bytes = 0;
	}

	std::size_t kept_bytes()
	{
		std::lock_guard lock(g_kept_mutex);
		return g_kept_bytes;
	}

	bool remove_file(const std::string& file, std::string& error)
	{
		if (::unlink(file.c_str()) == 0)
		{
			error.clear();
			return true;
		}

		error = std::strerror(errno);
		return false;
	}

	bool is_temporary_name(const std::string& name)
	{
		// "＄" (U+FF04) in UTF-8, as fs::generate_neighboring_path writes it.
		static constexpr char prefix[] = "\xEF\xBC\x84";
		static constexpr std::size_t prefix_size = sizeof(prefix) - 1;

		return name.size() > prefix_size + 4 && name.compare(0, prefix_size, prefix) == 0 && name.compare(name.size() - 4, 4, ".tmp") == 0 &&
			name.find(".obj", prefix_size) != std::string::npos;
	}

	tidy_result remove_stale_temporaries(const std::string& dir, std::time_t started)
	{
		tidy_result result;
		ps5::entry::name_list candidates;

		if (ps5::entry::read_names(dir, candidates))
		{
			candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [](const auto& c) { return !is_temporary_name(c.first); }), candidates.end());
		}

		const std::string base = dir.empty() || dir.back() == '/' ? dir : dir + '/';

		for (const auto& [name, type] : candidates)
		{
			const std::string file = base + name;
			struct ::stat st{};
			bool by_stat = false;

			// PS5SX3 TB18.1: a regular file that is no link (ps5/filesystem/ps5_entry.h: lstat() where it answers, else stat() with readdir()'s type or
			// realpath() for the link question; a file that may be a link stays). TB9 asked lstat() alone, which fails for every file in the title
			// on the console: no temporary file was ever removed there.
			if (!ps5::entry::stat_of(file, st, &by_stat) || !S_ISREG(st.st_mode) || (by_stat && ps5::entry::is_link(file, type) != ps5::entry::link_answer::no))
			{
				continue;
			}

			if (st.st_mtime >= started)
			{
				result.kept++; // this run's own write, still going
				continue;
			}

			if (::unlink(file.c_str()) == 0)
			{
				result.removed++;
				result.bytes += static_cast<std::uint64_t>(st.st_size);
			}
			else
			{
				result.failed++;
			}
		}

		return result;
	}

	std::time_t run_started()
	{
		return g_run_started;
	}

	tidy_result tidy_once(const std::string& dir)
	{
		static std::mutex mutex;
		static std::set<std::string> done;

		{
			std::lock_guard lock(mutex);

			if (!done.insert(dir).second)
			{
				return {};
			}
		}

		return remove_stale_temporaries(dir, run_started());
	}
}
