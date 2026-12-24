// RPCS3-PS5: protected save files from a real PS3 (2026-10-02, m37).
//
// A PS3 stores a game's protected save files (CELL_SAVEDATA_FILETYPE_SECUREFILE) encrypted with the game's secure file ID and lists
// them in the save's PARAM.PFD; RPCS3 keeps them as they are, so a save copied from a console reads as noise. When the game reads such
// a file, the ID it passes and the PFD's hash of the file say whether this is one: then the file is decrypted for the game (in memory;
// the copy on disk stays as it is until the game saves over it).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <map>
#include <string>

namespace fs
{
	class file;
}

// dir: the save's folder (for the log); file_name: the protected file; secure_file_id: the 16 bytes the game passes, as stored;
// files: the save's files as savedata_op() holds them (PARAM.PFD among them). Returns true when the file was decrypted.
bool ps5_savedata_decrypt_secure_file(const std::string& dir, const std::string& file_name, const u8* secure_file_id, std::map<std::string, fs::file>& files);
