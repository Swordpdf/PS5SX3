// RPCS3-PS5 (m81): cheats for PS3 games, in the format of the PS3's own cheat tools (Artemis PS3 and NetCheat PS3, ".ncl" files):
// the file reader and the code interpreter, with no RPCS3 in them (the memory is behind `memory`), so that the host test runs them
// on a fake memory (tools/ps5/tests/cheats/cheats_test.cpp). ps5_cheats_runtime.h runs them on a game's memory, and the home menu's
// Cheats page (ps5/video/ps5_cheats_page.cpp) turns them on and off. docs/PS5_CHEATS.md says it for people.
//
// A file is a list of entries, each ended by a line that starts with "#":
//
//   Infinite Health                 the name, shown in the menu
//   1                               1 (or T): a constant code, written again every pass of the loop that serves the game (about every
//                                   10 ms); anything else (0): written once, when it is turned on
//   CodeFreak                       a line that is not a code is the author or a note (the first one is shown under the name)
//   0 0032F7F8 00000063             the codes, one a line (the types below)
//   #
//
// Artemis' older entries, "{" <flag> <name> <codes...> "}", are read too, and /* comments */ are left out.
//
// The codes ("<type>[<arg>] <address> <value>", hexadecimal, any case; the value's number of digits is the number of bytes written):
//
//   0 AAAAAAAA VV..      write the bytes; 01 / 02 / 03 instead of 0: OR / AND / XOR them with what is there
//   1 AAAAAAAA text      write the text (no 0 after it)
//   2 AAAAAAAA 1.5       write the number as a 32-bit float
//   4 AAAAAAAA VV..      write the bytes several times; the next line is "<value step> <address step> <count>": the value grows by
//   SSSSSSSS IIIIIIII NN   the first number, the address by the second, after each of the count writes
//   6 AAAAAAAA OOOOOOOO  a pointer: the address the next line uses is the 32-bit word at A plus O (6 lines chain)
//   A1 AAAAAAAA NNNNNNNN copy N bytes from A; A2 AAAAAAAA 00000000: write the copied bytes at A
//   B<n> AAAAAAAA EEEEEEEE  find and replace between A and E (at most n times, 0: every match); the next line is
//   B SEARCH REPLACE       "<anything> <bytes to find> <bytes that replace them>". Only when the code is turned on, not again after.
//   D<n> AAAAAAAA VV..   the next n lines run only if the bytes at A are V (otherwise they are skipped)
//   E<n> AAAAAAAA MM..   the next n lines run only if the bits of M are all set at A
//   F<n> AAAAAAAA DDDDDDDD  copy n bytes from A to D
//
// Options (Artemis' tags): "[ZZ]01=Red;02=Blue[/ZZ]" anywhere in an entry's codes gives it a choice; "ZZ" (as many Z as the tag has)
// in a code line becomes the chosen value (the text before "="), the menu shows the text after it. An entry may have several, with
// one Z, two, three ... in their tags.
//
// PS5SX3 TB8: the title ships cheat files of its own (cheats/ next to eboot.bin, from rpcs3/ps5/title/cheats: PS5SX3's tuning of a game
// as Artemis entries, such as GTA IV's density and blur values), read-only, beside the person's <root>/cheats/. The entries that its list
// cheats/on_by_default.tsv names start on; every other entry starts off. The person's own choice for an entry (state.txt) always wins:
// an entry they turned off, or "Turn all off", stays off at every start. A file of the person's with the name of a shipped one is read
// instead of it. The files stay plain Artemis text: what is on by default is in the list, not in them. The functions below decide all
// of that without a file system, so that the host test runs them (tools/ps5/tests/cheats/cheats_test.cpp).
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
	struct option
	{
		usz zeds = 0;                    // the number of Z in its tag and in the codes that use it
		std::vector<std::string> values; // what goes into the codes
		std::vector<std::string> labels; // what the menu shows (the value when the tag gives no "=")
		usz selected = 0;
	};

	struct cheat
	{
		std::string name;
		std::string note;                // the first line that is not a code (an author, usually), empty when none
		bool constant = false;           // written again every pass, not only once
		std::vector<std::string> codes;  // the code lines as the file has them (options not filled in, tags left out)
		std::vector<option> options;
		std::string file;                // the file it came from (its name only)
		bool shipped = false;            // PS5SX3 TB8: the file is one the title ships (cheats/ next to eboot.bin), not the person's
		bool default_on = false;         // ... and the title's list (on_by_default.tsv) turns this entry on unless the person chose
	};

	// Reads a file's text; the entries are appended to `out`, with `file` in each. `warnings` gets a line for each thing left out
	// (an entry with no codes, a line that looks like a code but is not one).
	void parse(const std::string& text, const std::string& file, std::vector<cheat>& out, std::vector<std::string>& warnings);

	// One code, read.
	struct op
	{
		char type = '0';                 // '0', '1', '2', '4', '6', 'A', 'B', 'D', 'E', 'F'
		u32 arg = 0;                     // the digits after the type (0 when none)
		u32 address = 0;
		std::vector<u8> bytes;           // the value (0, 1, 2, 4, D, E), the bytes to find (B)
		std::vector<u8> bytes2;          // the bytes that replace them (B)
		u32 word = 0;                    // the value as a number: the offset (6), the count (A1), the end (B), the destination (F)
		u32 value_step = 0, address_step = 0, count = 0; // 4
	};

	// The codes of an entry with its options filled in -> what runs; false with `error` (which line, and why) when one is not a code.
	bool compile(const cheat& c, std::vector<op>& out, std::string& error);

	// The memory a code runs on: the PS3's addresses, its byte order. false when the address is not there (nothing was read or written).
	struct memory
	{
		virtual ~memory() = default;
		virtual bool read(u32 address, u8* data, u32 size) = 0;
		virtual bool write(u32 address, const u8* data, u32 size) = 0;
	};

	struct run_result
	{
		u64 writes = 0;                  // writes that changed bytes
		u64 missed = 0;                  // reads or writes whose address was not there
		u64 skipped = 0;                 // lines a D or E code skipped
		u64 withheld = 0;                // PS5SX3 TB18.5: writes that would have changed bytes `keep_out` names (not made)
	};

	// Runs the codes once. `first` is the run when the entry is turned on: the find-and-replace codes run only then.
	// PS5SX3 TB18.5: `keep_out` (when given) names the bytes that a write at an address the file itself gives may not change: such a 0,
	// 1, 2, 4, A2 or F write is not made, and counts in `withheld`. For an entry made for another version of the game (made_for): the
	// game's code. A write through a pointer (6) and a find and replace (B) are made all the same: what they change comes from the
	// game's memory (the pointer, the bytes found), not from an address of another version's executable.
	run_result run(const std::vector<op>& ops, memory& mem, bool first, const std::function<bool(u32, u32)>& keep_out = nullptr);

	// "Infinite Health" + its options -> "Infinite Health: Red" (the menu's line).
	std::string title_of(const cheat& c);

	// Whether every code of an entry is a plain write at a fixed address (0, 1, 2, 4): the kind that is also made into the game's executable
	// while it loads (ps5_cheats_runtime.h, boot_writes), since it reads nothing of the game's memory.
	bool plain_writes(const std::vector<op>& ops);

	// ---- the game's files, what the title ships, what is on (PS5SX3 TB8) ----

	// "1942 Joint Strike NPUB30024 01.00" -> "01.00"; "v1.00" -> "01.00"; "... v01.00 av01.08" -> "01.08" (the database's: the disc's
	// version, then the game's as its update made it, which is PARAM.SFO's APP_VER); empty when the name gives none.
	std::string version_in(const std::string& name);

	// Whether a file of a cheats folder is the game's: an ".ncl" or ".txt" file whose name has the title ID in it, in any case. (Every
	// such file of the folder <title ID>/ is the game's too.) TB9: never a macOS AppleDouble file ("._<name>").
	bool is_cheat_file(const std::string& name);
	bool is_game_file(const std::string& name, const std::string& title);

	// Whether the game reads a file the title ships: one whose name gives no version, or the game's own (the title's tuning is made for
	// one executable: its values at another version's addresses would land on something else).
	bool shipped_file_applies(const std::string& name, const std::string& version);

	// PS5SX3 TB18.5: the version a file of the person's was made for, when its name gives one (version_in) and that is not the game's
	// (`version`, PARAM.SFO's APP_VER); empty otherwise, and for a file the title ships (read for its own version only). Such a file is
	// read, its entries say the version in the menu, and their writes at the file's own addresses do not go into the game's code (run's
	// `keep_out`): an update moves the code, so an instruction written where the other version had it lands on some other instruction.
	// God of War: Ascension 01.12 with "God Of War Ascension BCAS25016 BCES01741 01.00.ncl" on (13 instruction words; 01.12 has those
	// functions 0x171A0 bytes further on): main_thread read through an address with 0x650 in its upper half at the main menu, every
	// run on the console that had them on (TB17.4, TB18.4); another console with that file got PPU traps at the file's branch target.
	// A file renamed without the version (or with the game's) is written as before.
	std::string made_for(const std::string& name, const std::string& version, bool shipped);

	// A cheat file of the game: where it is, its name (its entries' key in state.txt), whether the title ships it.
	struct source
	{
		std::string path;
		std::string name;
		bool shipped = false;
	};

	// The files to read, in name order: the person's, and the title's that the person has no file of the same name for (in any case);
	// the names of the title's files left out so go into `replaced`.
	std::vector<source> merge_sources(const std::vector<source>& own, const std::vector<source>& shipped, std::vector<std::string>& replaced);

	// An entry of a file: its file's name and its own.
	struct entry_key
	{
		std::string file;
		std::string name;
	};

	// The title's on_by_default.tsv: "<file name>\t<entry name>" a line, "#" lines and empty ones left out; a line without its tab goes
	// into `warnings`.
	std::vector<entry_key> parse_defaults(const std::string& text, std::vector<std::string>& warnings);

	// The entries of a file the title ships: `shipped` set on each, and `default_on` on those the list names. Returns the names the list
	// gives for this file that it has no entry of (a list that no longer matches its file).
	std::vector<std::string> mark_shipped(std::vector<cheat>& entries, const std::string& file, const std::vector<entry_key>& defaults);

	// state.txt, the person's choices: "<title ID>\t<file>\t<name>\t<0|1>\t<choice>,<choice>,..." a line, the games' lines together.
	struct saved
	{
		std::string file;
		std::string name;
		bool on = false;
		std::vector<usz> choices;
	};

	// The lines of the game `title`.
	std::vector<saved> parse_state(const std::string& text, const std::string& title);

	// The text of state.txt with the game's lines made `lines` (the other games' lines kept as they are).
	std::string write_state(const std::string& text, const std::string& title, const std::vector<saved>& lines);

	// An entry's state: on or off, and whether that is the person's own choice (which state.txt keeps).
	struct status
	{
		bool on = false;
		bool chosen = false;
	};

	// What an entry starts as: the person's choice when state.txt has a line for it (the last one; its options' choices go into the
	// entry), otherwise on when the title ships it on by default, off for the rest.
	status restore(cheat& c, const std::vector<saved>& lines);

	// Whether state.txt keeps a line for an entry as it is: one that is on, or has options; one the title turns on by default only once
	// the person chose (an untouched one follows the title's default, which a later version of the title may change).
	bool keeps_line(const cheat& c, const status& s);

	// Its line.
	saved line_of(const cheat& c, bool on);

	// Whether a restart of the game applies an entry as it is now, with the PPU on LLVM (`llvm`; the PS5's default) or the interpreter.
	//   on:  a plain entry (plain_writes) whose writes land in the game's code (`wrote_code`: they did, or will; a write the interpreter
	//        runs at once), but were not made into the executable while this boot loaded it (`boot_applied`): LLVM compiled the code before
	//        them. A restart writes them before it compiles.
	//   off: a write of it changed the game's code (at this load, or while it ran): a cheat never puts the old bytes back, and LLVM's code
	//        has the change in it. A restart loads the executable as it is.
	bool needs_restart(bool on, bool plain, bool wrote_code, bool boot_applied, bool llvm);
}
