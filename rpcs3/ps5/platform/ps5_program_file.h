// PS5SX3: a hole in the program the console loaded.
//
// 1.0: 41 crashes on 17 consoles, close to half of all crashes of the XMB, sit in the same 107 KiB of code: what eboot.bin holds right
// after its first 64 MiB (the graphics driver's start, 1 to 6 s after PS5SX3 starts, and its end, when the XMB hands over to a game). The
// file has code there; the console had loaded zeros for pieces of it ("00 00" is add [rax],al: a write to whatever rax holds). It comes and
// goes with the same file, mostly in the first starts after the console was turned on. Every one of these runs started PS5SX3 from somewhere
// else than its folder /data/homebrew/PPSA99303 (an image, a drive), as 4 in 10 healthy runs do; the 9 consoles that went over to the folder
// never had it again. The title cannot load its code again, so the crash report recognises it and the player is told what helped the
// others. (AI-assisted)
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ps5::program_file
{
	inline constexpr std::uint64_t hole_at = 64ull << 20; // where the zeros began, in eboot.bin
	inline constexpr std::size_t hole_bytes = 128u << 10; // as far as they were ever seen, rounded up
	inline constexpr std::size_t piece_bytes = 4096;

	// Where eboot.bin keeps the title's code: its first byte is at `offset`. bytes 0: the file's header does not say.
	struct code_place
	{
		std::uint64_t offset = 0;
		std::uint64_t bytes = 0;

		// The place in the file of the code at `at` bytes from its start, or -1.
		long long in_file(std::uint64_t at) const
		{
			return at < bytes ? static_cast<long long>(offset + at) : -1;
		}

		// Whether the part of the file where the zeros were is code in this build.
		bool has_hole_range() const
		{
			return offset <= hole_at && hole_at + hole_bytes <= offset + bytes;
		}
	};

	// `head` is the file's first 4 KiB: a SELF, that is a header, its entries of 32 bytes, then the ELF header and the program headers. The
	// code is the first program header; the entry with its number and the "data" bit says where the file keeps it.
	inline code_place find_code(const unsigned char* head, std::size_t size)
	{
		const auto read = [&](std::size_t at, std::size_t bytes) -> std::uint64_t
		{
			std::uint64_t value = 0;

			if (at <= size && bytes <= size - at)
			{
				std::memcpy(&value, head + at, bytes);
			}

			return value;
		};

		constexpr std::size_t header = 0x20;
		constexpr std::size_t entry = 0x20;
		const std::uint64_t magic = read(0, 4);

		if (magic != 0x1d3d154f && magic != 0xeef51454)
		{
			return {};
		}

		const std::size_t entries = static_cast<std::size_t>(read(0x18, 2));
		const std::size_t elf = header + entries * entry;
		const std::size_t first = elf + static_cast<std::size_t>(read(elf + 0x20, 2)); // e_phoff

		// \x7fELF; PT_LOAD, executable, at 0
		if (read(elf, 4) != 0x464c457f || read(first, 4) != 1 || !(read(first + 4, 4) & 1) || read(first + 16, 8) != 0)
		{
			return {};
		}

		for (std::size_t i = 0; i < entries; i++)
		{
			const std::size_t at = header + i * entry;

			if (const std::uint64_t flags = read(at, 8); (flags & 0x800) && ((flags >> 20) & 0xfff) == 0)
			{
				return {read(at + 8, 8), read(at + 16, 8)};
			}
		}

		return {};
	}

	inline bool in_hole(long long file_offset)
	{
		return file_offset >= static_cast<long long>(hole_at) && file_offset < static_cast<long long>(hole_at + hole_bytes);
	}

	// How many whole pieces of the block are nothing but zeros (code never is, for that long).
	inline unsigned zero_pieces(const unsigned char* data, std::size_t size)
	{
		unsigned found = 0;

		for (std::size_t at = 0; at + piece_bytes <= size; at += piece_bytes)
		{
			// (every byte as the one before it, and the first one is zero)
			found += data[at] == 0 && std::memcmp(data + at, data + at + 1, piece_bytes - 1) == 0;
		}

		return found;
	}
}
