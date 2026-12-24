// RPCS3-PS5: protected save files from a real PS3 (2026-10-02, m37). See ps5_savedata_pfd.h.
//
// PARAM.PFD (version 3 or 4, big endian): "PFDB" magic and version (0x10 bytes), the header's IV and its encrypted signature
// (0x50 bytes), then the hash table (capacity, reserved, used, capacity bucket indices) and the entries, 0x110 bytes each:
// 8 bytes of chaining index, the file name (65 bytes), 7 bytes of padding, the file's key (64 bytes, AES-128-CBC encrypted with the
// syscon manager key, the IV being the first 16 bytes of the hash key; the first 16 bytes are the key), four 20-byte hashes (the
// first is the file's: HMAC-SHA1 of the file as stored, keyed with the hash key: the secure file ID with four constant bytes
// inserted), 40 bytes of padding and the file's size. The file is stored in whole AES blocks: block n is AES-128 encrypted with the
// file's key after an XOR with the key's encryption of n (8 bytes big endian, 8 zeros).
// This is how the PS3's save tools (pfdtool, Apollo Save Tool, Bruteforce Save Data, BuXXe's PARAM_PFD.py) read them.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_savedata_pfd.h"

#include "Utilities/File.h"
#include "Crypto/aes.h"
#include "Crypto/sha1.h"

#include <cstring>
#include <vector>

LOG_CHANNEL(cellSaveData);

namespace
{
	constexpr u64 pfd_magic = 0x50464442; // "PFDB"
	constexpr u64 table_offset = 0x60;
	constexpr u64 entry_size = 0x110;

	u64 be64(const u8* p)
	{
		u64 v = 0;

		for (int i = 0; i < 8; i++)
		{
			v = (v << 8) | p[i];
		}

		return v;
	}

	std::string hex(const u8* p, usz n)
	{
		std::string s;

		for (usz i = 0; i < n; i++)
		{
			s += fmt::format("%02x", p[i]);
		}

		return s;
	}
}

bool ps5_savedata_decrypt_secure_file(const std::string& dir, const std::string& file_name, const u8* secure_file_id, std::map<std::string, fs::file>& files)
{
	const auto pfd_it = files.find("PARAM.PFD");
	const auto file_it = files.find(file_name);

	if (pfd_it == files.end() || file_it == files.end() || !pfd_it->second || !file_it->second)
	{
		return false;
	}

	const std::vector<u8> pfd = pfd_it->second.to_vector<u8>();

	if (pfd.size() < table_offset + 0x18 || be64(pfd.data()) != pfd_magic)
	{
		return false;
	}

	const u64 version = be64(pfd.data() + 8);
	const u64 capacity = be64(pfd.data() + table_offset);
	const u64 reserved = be64(pfd.data() + table_offset + 8);
	const u64 used = be64(pfd.data() + table_offset + 16);
	const u64 entries = table_offset + 0x18 + capacity * 8;

	if ((version != 3 && version != 4) || capacity > 0x1000 || reserved > 0x1000 || used > reserved || entries + reserved * entry_size > pfd.size())
	{
		cellSaveData.warning("[SAVEDATA] %sPARAM.PFD: not a PFD this reads (version %d, capacity %d, reserved %d, used %d, %d bytes)", dir, version, capacity, reserved, used, pfd.size());
		return false;
	}

	const u8* entry = nullptr;

	for (u64 i = 0; i < used; i++)
	{
		const u8* e = pfd.data() + entries + i * entry_size;
		const char* name = reinterpret_cast<const char*>(e + 8);

		if (::strnlen(name, 65) == file_name.size() && std::memcmp(name, file_name.data(), file_name.size()) == 0)
		{
			entry = e;
			break;
		}
	}

	if (!entry)
	{
		return false;
	}

	std::vector<u8> data = file_it->second.to_vector<u8>();
	const u64 real_size = be64(entry + 0x108);

	if (data.empty() || data.size() % 16 || real_size > data.size() || data.size() - real_size >= 16)
	{
		// Not stored as the PS3 stores a protected file (whole AES blocks around the listed size): written since, by RPCS3
		cellSaveData.notice("[SAVEDATA] %s%s: PARAM.PFD lists it with %d bytes, the file has %d: taken as it is", dir, file_name, real_size, data.size());
		return false;
	}

	// The key of the file's hash: the secure file ID with four constant bytes inserted
	u8 hash_key[20];

	for (int i = 0, j = 0; i < 20; i++)
	{
		switch (i)
		{
		case 1: hash_key[i] = 11; break;
		case 2: hash_key[i] = 15; break;
		case 5: hash_key[i] = 14; break;
		case 8: hash_key[i] = 10; break;
		default: hash_key[i] = secure_file_id[j++]; break;
		}
	}

	u8 hash[20];
	sha1_hmac(hash_key, sizeof(hash_key), data.data(), data.size(), hash);

	if (std::memcmp(hash, entry + 0x90, sizeof(hash)) != 0)
	{
		cellSaveData.warning("[SAVEDATA] %s%s: PARAM.PFD lists it, but its hash with the game's secure file ID %s is %s, the PFD's %s: taken as it is",
			dir, file_name, hex(secure_file_id, 16), hex(hash, 20), hex(entry + 0x90, 20));
		return false;
	}

	// The file's key: the first block of the entry's, AES-128-CBC decrypted with the PS3's syscon manager key and the first 16 bytes
	// of the hash key as the IV (m37 decrypted it with the secure file ID instead, which is not how the PS3 does it)
	static constexpr u8 syscon_manager_key[16]{0xD4, 0x13, 0xB8, 0x96, 0x63, 0xE1, 0xFE, 0x9F, 0x75, 0x14, 0x3D, 0x3B, 0xB4, 0x56, 0x52, 0x74};

	u8 key[16];
	aes_context aes;
	aes_setkey_dec(&aes, syscon_manager_key, 128);
	aes_crypt_ecb(&aes, AES_DECRYPT, entry + 0x50, key);

	for (int i = 0; i < 16; i++)
	{
		key[i] ^= hash_key[i];
	}

	aes_context enc, dec;
	aes_setkey_enc(&enc, key, 128);
	aes_setkey_dec(&dec, key, 128);

	for (usz b = 0; b < data.size() / 16; b++)
	{
		u8 counter[16]{};

		for (int i = 0; i < 8; i++)
		{
			counter[i] = static_cast<u8>(u64{b} >> (56 - 8 * i));
		}

		aes_crypt_ecb(&enc, AES_ENCRYPT, counter, counter);

		u8* block = data.data() + b * 16;
		aes_crypt_ecb(&dec, AES_DECRYPT, block, block);

		for (int i = 0; i < 16; i++)
		{
			block[i] ^= counter[i];
		}
	}

	data.resize(real_size);

	usz zeros = 0;

	for (u8 c : data)
	{
		zeros += c == 0;
	}

	cellSaveData.success("[SAVEDATA] %s%s: a real PS3's protected file (secure file ID %s, hash checked): decrypted for the game, %d bytes, %d%% zero bytes, begins %s",
		dir, file_name, hex(secure_file_id, 16), real_size, real_size ? zeros * 100 / real_size : 0, hex(data.data(), std::min<usz>(data.size(), 32)));

	file_it->second = fs::make_stream(std::move(data));
	return true;
}
