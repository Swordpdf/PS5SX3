// RPCS3-PS5 (m81): the cheats of the game that runs (ps5_cheats.h reads and runs them): its files, what is turned on, the writes on every
// pass of the loop that serves the game, and the code changes that go into the game before RPCS3 compiles it.
//
// <root>/cheats/ holds the files: every "*.ncl" (Artemis PS3's name: "1942 Joint Strike NPUB30024 01.00.ncl", or just "NPUB30024.ncl";
// ".txt" too) whose name has the game's title ID in it, and the ones in <root>/cheats/<title ID>/. A file whose name has a version
// ("01.00", "v1.00") for a different version of the game is still read; its entries say which version they were made for, since their
// addresses are likely another version's. PS5SX3 TB18.5: and what they would write into the game's code at those addresses is not
// written, at the boot or later (ps5_cheats.h, made_for: God of War: Ascension 01.12 crashed with a 01.00 file's code writes on); their
// other writes are made as before. <root>/cheats/state.txt keeps what is on and each option's choice, per game.
//
// PS5SX3 TB8: the title's own files, cheats/ next to eboot.bin (shipped_folder(); rpcs3/ps5/title/cheats in the tree), are read the same
// way, read-only, but only for the version their name gives (or every version when it gives none); a file of the person's with the same
// name is read instead (the log says so). Their entries named in cheats/on_by_default.tsv are on unless state.txt has the person's choice
// for them: PS5SX3's own tuning of a game (GTA IV's density and blur values), which the person turns off in the Cheats page, where it
// stays off (ps5_cheats.h: restore, keeps_line). The boot's writes into the code and the passes below go by the same "on".
//
// The session log (ps5_sessionlog.h) gets what is on at each boot, "[CHEATS] on: [...]", and every change the person makes, "[CHEATS]
// turned on: {...}", "turned off", "choice", "all off" (docs/PS5_CHEATS.md, "Logs", has the format), for comparing runs.
//
// A code that writes the game's own code (an executable page; a find and replace of instructions, a NOP over a decrement) only changes
// what the PPU runs if RPCS3 has not compiled that code yet: with the PPU on LLVM (the PS5's default) the compiled code stays as it was.
// So the plain writes (0, 1, 2, 4) of an entry that is on are also made in the game's executable while it loads, as a patch's are,
// before the PPU's analysis and its LLVM compilation (Emu/Cell/PPUModule.cpp calls boot_writes); the menu says "Restart the game to
// apply" for an entry turned on that changed code. With the interpreter the change takes effect at once (the interpreter's cache of
// the changed instructions is redone).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <functional>
#include <string>
#include <vector>

namespace ps5::cheats
{
	// <root>/cheats/
	std::string folder();

	// The title's own: cheats/ next to eboot.bin (/app0/cheats/; the host harness names its own with PS5_SHIPPED_CHEATS).
	std::string shipped_folder();

	// The game that runs now (its title ID and version, PARAM.SFO's APP_VER): its cheats are read from the folder, with what state.txt
	// says of them, unless they are the ones read already for that game (`reload`: read again, as when it boots). Empty: no game.
	// Returns how many there are.
	usz set_game(const std::string& title, const std::string& version, bool reload = false);

	// The frontend, once a game has booted: its cheats as boot_writes read them for this boot, or read now (a boot that wrote no code:
	// a savestate's, a program that is not a game). Empty: no game.
	usz started(const std::string& title, const std::string& version);

	// One line of the menu.
	struct row
	{
		std::string title;        // the name, with the chosen options ("Color: Red")
		std::string note;         // the author or a note, the version it was made for, "Restart the game to apply", what went wrong
		bool on = false;
		bool constant = false;    // written again and again (not only when turned on)
		std::vector<std::string> choices; // each option's chosen label (the menu gives each a line under the entry: left / right)
		std::string file;         // the file it came from (its name only)
		bool shipped = false;     // PS5SX3 TB8: the file is the title's own (shipped_folder())
		bool recommended = false; // ... and the entry is on by default there: PS5SX3's tuning (the note says so)
		bool restart = false;     // a restart of the game applies it as it is (it changes, or changed, the game's code: ps5_cheats.h,
		                          // needs_restart); the menu offers one
	};

	std::vector<row> rows();

	// The same, unless another thread holds the cheats' lock at this moment: then false, and nothing was waited for (PS5SX3 TB8: the
	// in-game menu's RSX thread reads the notes again while the Cheats column shows, and must never wait for the main thread's loop).
	bool try_rows(std::vector<row>& out);

	// The game's title ID, empty when none.
	std::string game();

	// Turns an entry on or off; written to state.txt. An entry turned on runs at the next pass of the loop while the game runs (the
	// home menu pauses the emulator only with "Pause Emulation During Home Menu", off by default), not here: the menu's thread does
	// not stop the game's threads.
	void toggle(usz index);

	// The next (step 1) or the previous (step -1) choice of one of the entry's options; an entry that is on runs again with it.
	void choose(usz index, usz option, int step);

	// All off (the menu's "Turn all off"), the ones on by the title's default too: state.txt keeps them off.
	void all_off();

	// The loop that serves the game calls this on every pass.
	void apply();

	// "3 on of 12 (2 constant), 1250 writes": for the progress log; empty when there are none.
	std::string summary();

	// Emu/Cell/PPUModule.cpp, once the game's executable is loaded and its patches applied: the plain writes of the entries that are on,
	// into the executable's code segments (`is_code`), through `translate` (as a patch's writes); the words written are added to
	// `applied` for the PPU's analysis.
	void boot_writes(std::vector<u32>& applied, const std::function<u8*(u32, u32)>& translate, const std::function<bool(u32, u32)>& is_code);
}
