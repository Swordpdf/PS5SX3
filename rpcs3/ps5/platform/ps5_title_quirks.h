// RPCS3-PS5 (PS5SX3 TB19): emulator behaviours a few games need that a setting cannot give, by title ID. Header only, no RPCS3 core, so
// tools/ps5/tests/test-title-quirks-ps5.sh checks the lists on the host.
//
//   - spu_first_run_compiled: a new SPU program runs as LLVM code from its first run (the SPU thread waits for the SPU LLVM workers)
//     instead of through RPCS3's interpreter stage first (spu_fast, SPUCommonRecompiler.cpp). Blur: with an empty SPU cache (the first
//     start of the game, or of its update's executable) the game stops for good after 3 frames in about half of the starts (the reports
//     TB3-TB18.8: 61 of 98 such starts with SPU XFloat Accuracy Accurate, on many consoles); with the cache filled by an earlier run, so
//     that the game's first SPU programs run compiled from the start, 1 of 152 (and that one interpreted 425 new programs in its first
//     10 s). With Approximate floats the compiled programs stop it too (6 of 9 warm starts), so the game's first SPU jobs most likely need
//     the float results of the compiled Accurate code, which the interpreter stage does not give (it rounds every instruction's result to
//     the 32-bit register; the compiled code keeps doubles within a block). Upstream RPCS3 #17381 (a restart works around it).
//   - fifo_get_past_semaphore_acquire: while the RSX waits in NV406E semaphore_acquire, FIFO GET is past the acquire command (the RSX has
//     read it) instead of on it, as for labels (nv47_sync.hpp). Ridge Racer Unbounded waits for GET == PUT before it releases the semaphore
//     the RSX waits on: "semaphore_acquire has timed out. semaphore_address=0x60300630" and then no frame (TB18.3, upstream RPCS3 #14238,
//     which upstream's PR #19606 fixed by making GET the read pointer).
//   - memory_free_grace (TB19.7): a block the game gives back with sys_memory_free stays mapped for a moment (k_memory_free_grace_ms)
//     before RPCS3 unmaps it (sys_memory.cpp). Alice: Madness Returns, when Kynapse (its AI middleware) starts its AsyncManager thread:
//     main_thread allocates three 256 KiB blocks, the thread ends after 40-170 us, main_thread frees the three blocks, and 0-11 ms later
//     the SPURS kernels' jobs still write to them (+0x80) and fault; another kernel then stops on its SPU halt (0xffdead00). All 12 crash
//     reports read (TB14.1-TB19.2, US and EU, several consoles) show that sequence; of the reports whose log reaches the Kynapse start, 41
//     crashed and 7 did not, and about 40 crash reports TB3-TB19.6fast end with the halt or the write. On a PS3 the jobs are done before
//     the free; on the PS5 they are still running. No upstream report (the game is playable on a PC).
//   - memory_free_compile_wait (TB22): the grace stopped the write's fault, not the crash. TB19.8-TB21: all 30 Alice crashes end on the
//     SPU halt (0xffdead00 is RPCS3's own address for SPU HALT), 9-12 ms after the AsyncManager thread's end, with or without the grace
//     holding the blocks; and in all 36 runs since TB18 that reached the Kynapse start and crashed, the SPU recompiler was building new
//     functions (the same four, 0x3050 / 0x2248 / 0x85d8 / 0x30bc) within 50 ms of that end, in none of the 9 that went on. The jobs run
//     their slow fallback while their code compiles and the game's main thread tears their work down under them; with the code compiled
//     they are done first, as on a PS3. So a free the grace holds also waits while SPU functions are being compiled (spu_thread::
//     g_spu_work_count), at most k_memory_free_compile_wait_ms, then k_memory_free_compile_margin_ms more, and in all at most
//     k_memory_free_compile_budget_ms a run.
//   - thread_join_compile_wait (after 1.0): neither reached the cause. In 1.0 at least 56 starts of Alice's AI had to compile the jobs'
//     programs: 46 crashed (27 consoles), and in ten the game went on without that job ("CanGo Task failed init"). 11 reports whose SPU cache
//     had them all show neither. The game joins the AsyncManager thread, takes
//     its end as the end of the three jobs, and frees each job's descriptor and then its block: the first descriptor is gone before the
//     first sys_memory_free, where TB22 waits, and the job reads the allocator's list pointers instead (SPU HALT at 0x07f44, or a DMA from
//     address 0 further on). So the wait comes before all of them: the thread that joined the AsyncManager thread goes on once no SPU
//     program has been compiled for k_thread_join_compile_quiet_ms, at the latest after k_thread_join_compile_wait_ms (sys_ppu_thread.cpp).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <string_view>

namespace ps5::quirks
{
	// Blur: the discs (EU, US, JP) and the two demos (as rpcs3/ps5/title/game_configs/config_BLES00759.yml). PS5SX3 TB23 (AI-assisted):
	// Alice: Madness Returns (BLUS30607, BLES01265, NPUB30545, NPEB00625): its Kynapse halt (SPU 0x7f44 in function 0x7ee8, a check of a
	// descriptor) came while that function ran in the interpreter stage: in 46 of the 56 halts in the reports its LLVM build began 11-128 ms
	// after the halt, never before; in the 11 runs that went on it came from the SPU cache. TB22's wait on a free did not reach it.
	inline constexpr std::string_view k_spu_first_run_compiled[] = {"BLES00759", "BLUS30295", "BLJM60244", "NPEB90250", "NPUB90428",
		"BLUS30607", "BLES01265", "NPUB30545", "NPEB00625"};

	// PS5SX3 (AI-assisted): Warhawk, LittleBigPlanet 2 and LittleBigPlanet 3 (discs, downloads, special editions). The first job that uses many SPU
	// programs the game has not run before takes seconds, because each runs in RPCS3's slow first stage until it is compiled. The RSX gave up the
	// wait for that job's label after 1 s, and the game stood still for good: 1.0, 14 freezes on 8 consoles (Warhawk 8 of its 9, always at the same
	// place). Only these: in other games the same time-out is followed by normal play about as often as by a stop, and a longer wait would only
	// hold those up (32 reports went on, 31 stopped).
	inline constexpr std::string_view k_waits_for_compiler[] = {
		"BCAS20015", "BCES00008", "BCUS98117", "NPEA00017", "NPUA80077", // Warhawk
		"BCAS20113", "BCAS20201", "BCES00850", "BCES01086", "BCES01345", "BCES01346", "BCES01693", "BCES01694", "BCJS30058", "BCUS98245", "BCUS98372",
		"NPEA00324", "NPEA00437", "NPUA80662", // LittleBigPlanet 2
		"BCAS20322", "BCES01663", "BCES02068", "BCUS81138", "BCUS98362", "NPEA00515", "NPHA80277", "NPUA81116"}; // LittleBigPlanet 3

	// Ridge Racer Unbounded: the discs (US, EU), the European download and its demo.
	inline constexpr std::string_view k_fifo_get_past_semaphore_acquire[] = {"BLUS30777", "BLES01341", "NPEB01141", "NPEB90430"};

	template <typename List>
	constexpr bool listed(const List& list, std::string_view title_id)
	{
		for (const std::string_view id : list)
		{
			if (id == title_id)
			{
				return true;
			}
		}

		return false;
	}

	constexpr bool spu_first_run_compiled(std::string_view title_id)
	{
		return listed(k_spu_first_run_compiled, title_id);
	}

	// The RSX's wait for a label is not given up while the game's code is being compiled (nv406e.cpp).
	constexpr bool waits_for_compiler(std::string_view title_id)
	{
		return listed(k_waits_for_compiler, title_id);
	}

	constexpr bool fifo_get_past_semaphore_acquire(std::string_view title_id)
	{
		return listed(k_fifo_get_past_semaphore_acquire, title_id);
	}

	// PS5SX3 (AI-assisted, 2026-12-31): The Chronicles of Riddick: Assault on Dark Athena (US disc, EU discs) never showed a picture: all 48
	// starts in the reports of TB6 to 1.0 (25 reports, 10 consoles) end with "Access violation reading location 0x4" in its thread "PS3 GCM Init
	// thread", 3-9 ms after the main thread started it. That thread calls cellGcmInit and then sets up the game's video memory heap, an object
	// whose first pointer is still 0. The main thread is in the middle of its own start-up then: it had at most 2.7 ms for it, because it waits
	// in sys_ppu_thread_start until the new thread (of higher priority) blocks, or 5 ms. It goes on for up to 26 ms more and then goes quiet, as
	// if it waited for this thread. So the game most likely counts on cellGcmInit taking its time, as on a PS3, and the thread sleeps first.
	// Not proven: that the main thread sets that pointer. If it does not, the crash stays, k_late_thread_us later.
	inline constexpr std::string_view k_late_thread_games[] = {"BLUS30156", "BLES00311", "BLES00554"};
	inline constexpr std::string_view k_late_thread_name = "PS3 GCM Init thread";
	inline constexpr unsigned k_late_thread_us = 250'000;

	// How long a new PPU thread sleeps before its first instruction, in microseconds (0, as in RPCS3: every other game and every other thread).
	constexpr unsigned thread_start_hold_us(std::string_view title_id, std::string_view thread_name)
	{
		return thread_name == k_late_thread_name && listed(k_late_thread_games, title_id) ? k_late_thread_us : 0;
	}

	// Alice: Madness Returns: the discs (US, EU) and the downloads (US, EU).
	inline constexpr std::string_view k_memory_free_grace[] = {"BLUS30607", "BLES01265", "NPUB30545", "NPEB00625"};

	// How long a freed block stays mapped (the faults came 0-11 ms after the free), the largest block held (Alice's are 256 KiB; larger
	// ones are freed at once), and the most held at a time (the oldest go first): 16 MiB of the user memory's 256 MiB address range.
	inline constexpr unsigned k_memory_free_grace_ms = 250;
	inline constexpr unsigned long long k_memory_free_grace_max_block = 1ull << 20;
	inline constexpr unsigned long long k_memory_free_grace_max_bytes = 16ull << 20;

	constexpr bool memory_free_grace(std::string_view title_id)
	{
		return listed(k_memory_free_grace, title_id);
	}

	// Whether a freed block of `size` bytes is held: a listed game and a block no larger than k_memory_free_grace_max_block.
	constexpr bool memory_free_grace_holds(std::string_view title_id, unsigned long long size)
	{
		return size != 0 && size <= k_memory_free_grace_max_block && memory_free_grace(title_id);
	}

	// TB22: the longest one free waits for the SPU compiles (the four functions took about 10 ms), the time after they are done (the jobs
	// then run compiled code: microseconds), and the most a run waits in all (a game that frees while it compiles for minutes is not slowed
	// for good).
	inline constexpr unsigned k_memory_free_compile_wait_ms = 100;
	inline constexpr unsigned k_memory_free_compile_margin_ms = 2;
	inline constexpr unsigned k_memory_free_compile_budget_ms = 5000;

	// Whether a free waits: a block the grace holds, freed while `spu_compiles` SPU recompiler workers are busy, with budget left.
	constexpr bool memory_free_compile_wait(std::string_view title_id, unsigned long long size, unsigned spu_compiles, unsigned waited_ms)
	{
		return spu_compiles != 0 && waited_ms < k_memory_free_compile_budget_ms && memory_free_grace_holds(title_id, size);
	}

	// (AI-assisted) The thread whose end Alice takes as the end of its AI's SPU jobs, how long no SPU program may have been compiled before
	// the join returns, and the longest wait. In the 46 crashed starts of 1.0 the jobs asked for 18-61 programs one after the other: the first 0.1 ms
	// before to 0.7 ms after the thread's end, never more than 6.1 ms with none being compiled, the last done after 85-525 ms (two consoles
	// whose compiles all stood still for half a second: 629 and 951 ms). With the programs in the cache it costs the quiet time, once a level.
	inline constexpr std::string_view k_thread_join_compile_wait_thread = "Kynapse AsyncManager Thread";
	inline constexpr unsigned k_thread_join_compile_quiet_ms = 50;
	inline constexpr unsigned k_thread_join_compile_wait_ms = 3000;

	// Whether the thread that joined `thread_name` waits for the SPU compiles: the games of memory_free_grace.
	constexpr bool thread_join_compile_wait(std::string_view title_id, std::string_view thread_name)
	{
		return thread_name == k_thread_join_compile_wait_thread && memory_free_grace(title_id);
	}

	// Whether that wait is over, `waited_ms` after it began and `quiet_ms` after an SPU program was last being compiled.
	constexpr bool thread_join_compile_wait_over(unsigned waited_ms, unsigned quiet_ms)
	{
		return quiet_ms >= k_thread_join_compile_quiet_ms || waited_ms >= k_thread_join_compile_wait_ms;
	}

	// PS5SX3 (AI-assisted): Battlefield 3 without its update (1.00 on the discs, 1.01 in the download) needs a faster vblank than the PS3's
	// 60 Hz. These versions stop for good about 5 s after the game's engine takes over the picture: 43 of 43 reports of 1.0 that got there (22
	// consoles), and none of the 50 sessions with version 1.09 (21 consoles). They flip at HSYNC and time their frames themselves, 3 % shorter
	// than two vblanks. The first frame that is early for that waits for its vblank, and the game never goes on after it: 21 of 21 logs that show
	// where the vblanks are stop at that very one. At 1800 Hz two vblanks are over long before the next frame. Upstream RPCS3 #15116 names 1800 Hz
	// for this game, and only for version 1.00; Need for Speed: The Run, the same engine with the same wait, stopped the same way at 60 Hz and
	// goes in-game with it (game_configs/config_BLES01298.yml). Not tried with Battlefield 3 on a console.
	inline constexpr std::string_view k_battlefield_3[] = {"BLES01275", "BLUS30762", "BLJM60384", "BLAS50380", "NPEB00723", "NPUB30742", "NPJB00202",
		"NPHB00491"};
	inline constexpr unsigned k_battlefield_3_vblank_rate = 1800;

	// The vblank rate this version of the game needs, 0 for RPCS3's own. Only the two versions the reports show: 1.09 runs at 60 Hz.
	constexpr unsigned vblank_rate_needed(std::string_view title_id, std::string_view app_version)
	{
		return (app_version == "01.00" || app_version == "01.01") && listed(k_battlefield_3, title_id) ? k_battlefield_3_vblank_rate : 0;
	}

	// PS5SX3 TB22 (every game): RSX's FIFO recovery (rsx::thread::recover_fifo) gives up with "Dead FIFO commands queue state" when the
	// 20th recovery comes within a window of the oldest of them (2 s, less with a Driver Wake-Up Delay). TB20: every one of the 24 Dead FIFO
	// crashes is 21 recoveries in the last 2 s (0-4 earlier in the session); in 7 of them the game still flipped frames to the end (Call of
	// Duty 3, SOCOM 4, The Godfather, GT5 Prologue, MotorStorm Apocalypse, NFS The Run), in 17 frames had stopped 2-5 s before. Hopeless now
	// also needs no frame flipped since the oldest of those recoveries: a game that still flips is recovered again (a stuck one still ends).
	constexpr bool fifo_recovery_hopeless(unsigned long long now_us, unsigned long long oldest_us, unsigned driver_wakeup_delay,
		unsigned long long flips_now, unsigned long long flips_at_oldest)
	{
		const unsigned long long shorten = driver_wakeup_delay * 700ull < 1'400'000ull ? driver_wakeup_delay * 700ull : 1'400'000ull;
		return now_us - oldest_us < 2'000'000ull - shorten && flips_now <= flips_at_oldest;
	}

	// PS5SX3 TB22: the head start an SPU gets after the PPU writes its mailbox (SPU_In_MBox) or a signal register (SNR), upstream RPCS3's
	// #19826 / f3ef0e609 / #19851 (rpcs3/Emu/Cell/SPUThread.cpp push_in_mbox, push_snr): the write waits until the SPU it woke runs (an SPU
	// wakes at once on the PS3), then this many microseconds. Every game's Raw SPUs get upstream's default (3 us, Rio's crashes). The
	// games listed get upstream's "SPU MMIO Delay" on (100 us) for every SPU, the SPU threads of a group too (sys_spu_thread_write_spu_mb,
	// sys_spu_thread_write_snr): Blitz: The League II (BLUS30203), fixed upstream by #19851 (#11529, "a desync between PPU and SPU because
	// RPCS3 is too fast": its 141-979 mailbox writes a run); in TB15.2-TB21 it hung on 17 of the 18 consoles that started it, no session
	// past 17 s. Every other game's SPU threads keep RPCS3's timing (0: no wait, no head start).
	// PS5SX3 TB23: and Rio (BLES01139, BLUS30614), whose Raw SPU crashes (a DMA from address 0 after ~3 minutes) TB22's 3 us did not
	// prove away (and whose signal writes never waited before TB23's spu_channel::push fix)
	inline constexpr std::string_view k_spu_mmio_delay_games[] = {"BLUS30203", "BLES01139", "BLUS30614"};
	inline constexpr unsigned k_spu_mmio_delay_us = 100;           // upstream's "SPU MMIO Delay" when it is on
	inline constexpr unsigned k_raw_spu_mmio_head_start_us = 3;    // upstream's head start without it

	constexpr bool spu_mmio_delay(std::string_view title_id)
	{
		return listed(k_spu_mmio_delay_games, title_id);
	}

	constexpr unsigned spu_mmio_head_start_us(std::string_view title_id, bool raw_spu)
	{
		return spu_mmio_delay(title_id) ? k_spu_mmio_delay_us : raw_spu ? k_raw_spu_mmio_head_start_us : 0;
	}

	// PS5SX3 (AI-assisted, 2026-12-31): the movies of Blitz: The League II (BLUS30203, BLES00397) and NBA Ballers: Chosen One (BLUS30135), which share
	// an old CRI player. For every movie it starts an SPU program that turns the pictures into RGB (thread group "SPU CnvFrm"). The program reports
	// once, with one atomic access to the game's memory, and then waits for its first order. Of 83 starts of 1.0 on 26 consoles, all 57 whose SPU
	// programs came from the cache stood still for good within 3 s, at the first movie; all 26 whose programs had to be compiled first played it
	// (16 consoles have both), and the next movie of such a run, where there was one, stood still (7 of 7). The program that stands still has made
	// its report (its block weight says so) and gets no order. In the runs that play it is compiled while it runs and has reported by 0.2-0.3 ms after
	// the group's start; ready-made it needs a few hundredths of a millisecond. Likely, not proven (the game's code is not in a report): that is before
	// the game has prepared the memory for the report, which is lost. So the program begins 0.3 ms later. Its report then comes a little later than in
	// the runs that play and long before the game's first order, which it sends 4 ms after the start at the earliest.
	inline constexpr std::string_view k_movie_converter_games[] = {"BLUS30203", "BLES00397", "BLUS30135"};
	inline constexpr std::string_view k_movie_converter_group = "SPU CnvFrm";
	inline constexpr unsigned k_movie_converter_hold_us = 300;

	// How long an SPU thread of the thread group waits before the first instruction of its program (0: not at all)
	constexpr unsigned spu_start_hold_us(std::string_view title_id, std::string_view group)
	{
		return group == k_movie_converter_group && listed(k_movie_converter_games, title_id) ? k_movie_converter_hold_us : 0;
	}

	// PS5SX3 TB23 (AI-assisted; the owner, 2026-11-21: "#19987 behind a switch"): upstream RPCS3 #19987, backported by hand with TB22's
	// R&C work: the vertex shaders take the draw parameters index from the draw's base instance (GL_ARB_shader_draw_parameters) instead
	// of a push constant. TB22 and TB22.1 turned it on for every game; from TB23 only for the games whose speed was measured with it (the
	// goptimize benches of Ratchet & Clank Future: Tools of Destruction, A Crack in Time, Quest for Booty and Into the Nexus, every
	// release), every other game back on TB21's path. VKGSRender sets it once a run (vkutils/device.h get_shader_draw_parameters_support),
	// before any shader is made: a shader and its draw must agree.
	inline constexpr std::string_view k_base_instance_draw_games[] = {
		"BCUS98127", "BCES00052", "NPUA80965", "NPEA00452", "BCJS30014",              // Tools of Destruction
		"BCUS98124", "BCES00511", "BCES00748", "NPEA00453", "NPUA80966",              // A Crack in Time
		"NPUA80145", "BCES00301", "BCAS20052", "NPEA00088", "NPEA00106", "NPJA00033", // Quest for Booty
		"BCES01908", "BCES01949", "BCUS99245", "NPEA00457", "NPUA80908"};             // Into the Nexus

	constexpr bool base_instance_draw(std::string_view title_id)
	{
		return listed(k_base_instance_draw_games, title_id);
	}

	// PS5SX3 (AI-assisted): Portal 2 numbers its frames. Each one ends with USER_COMMAND N and, as the RSX's next step, N written to a label. The
	// game's interrupt thread finishes frames one number at a time: up to N in that command's handler, up to the label's number at a VBLANK. A
	// VBLANK that still finds N-1 once N is finished keeps it busy for 273-324 s, the time it takes to count around all 2^32 numbers, and the
	// picture stands still. On a PS3 the label follows its command at once. Here the RSX thread can meet a flip between the two (the game asks
	// for one in these handlers) and sleeps in it until the frame limit lets the frame go, past the next VBLANK.
	// 1.0: 33 such freezes in 28 reports of 17 of the 36 consoles that played it, in v1.00, v1.02 and v1.04, in menus, videos and levels; 7 ended
	// by themselves, the others were closed before. Upstream RPCS3 takes the flip in the same place, and a freeze described there (#20048, what
	// was left of it after #20139) has this label as the RSX's last command: it may be the same one.
	// So a VBLANK event of this game waits until the label has caught up with the last user command (sys_rsx.cpp, 0xFED).
	inline constexpr std::string_view k_portal_2[] = {"BLES01222", "BLUS30732", "BLJM60352", "NPUB31077"};

	// The label's offset in the label area (index 0xf4), how far behind its command it can be (further apart it holds no command's number yet),
	// and how long after the command a VBLANK event may still wait for it (a flip takes at most two or three frames).
	inline constexpr unsigned k_user_command_label = 0xf40;
	inline constexpr unsigned k_user_command_label_span = 32;
	inline constexpr long long k_user_command_label_wait_us = 1'000'000;

	constexpr bool numbered_user_commands(std::string_view title_id)
	{
		return listed(k_portal_2, title_id);
	}

	// Whether the RSX is between user command `number`, sent `since_us` ago, and its label, which holds `label`.
	constexpr bool user_command_label_due(unsigned number, unsigned label, long long since_us)
	{
		return number - label - 1 < k_user_command_label_span && since_us < k_user_command_label_wait_us;
	}

	// PS5SX3 (AI-assisted): the number the handler of user command `number` gets while the label holds `label`: the label's once that is further (at
	// most 32, the size of the event queue). The handler stops the game with a trap when its number is behind the last frame finished, and a
	// VBLANK served while the command's event still waited has finished frames up to a later label: 2 crashes on 2 consoles in 1.0 (command 0xef2
	// after frame 0xef3, 0x4f4 after 0x4f5). Possible since TB17.1, which hands over each command's own number and no longer makes the RSX wait
	// for the handler (Test Drive Unlimited 2 needs that). The next command then brings a number that is finished already. The handler lets that
	// pass, and a PS3 gives it such numbers too: from a VBLANK served just before the command.
	constexpr unsigned user_command_number(unsigned number, unsigned label)
	{
		return label - number <= k_user_command_label_span ? label : number;
	}

	// PS5SX3 TB19.2: games restarted once by themselves when their frames stop right after the start (Blur's first start: its frames stop
	// for good after 3 when the SPU cache is empty, on every console since TB17.2 (27 of 27 such starts in the reports TB17.2-TB19), while
	// a start with the cache that run leaves behind goes through: TB18-TB19's second starts built 3600-4300 new SPU programs and played).
	// TB19's spu_first_run_compiled did not change it (8 of 8 TB19 first starts stopped; no "no LLVM code after 2 s" line in any).
	// PS5SX3 (AI-assisted, 2026-12-31): and James Bond 007: Blood Stone, the same studio's engine with the same stop: in 1.0's reports 9 of its 10
	// first starts stopped for good at picture 3 and 0 of 25 later ones; no start that went on stood still for a second at its first 10 pictures.
	// rsx::thread::ps5_idle_page_locks (RSXThread.cpp) is to end that stop itself; this is for the case that it does not.
	inline constexpr std::string_view k_restart_on_start_stall[] = {"BLES00759", "BLUS30295", "BLJM60244", "NPEB90250", "NPUB90428", // Blur
		"BLES01017", "BLUS30289"}; // James Bond 007: Blood Stone

	// At most this many frames flipped, then none for k_start_stall_seconds: Blur stops at 3. TB19.7: 12 s, was 20. In the hang logs of
	// TB3-TB19.6 (runs of Blur alone), 135 of 143 stops at 10 frames or fewer (142 of them at 3) never flipped a frame again; the earliest
	// that did came back after 10.6 and 10.9 s (TB18.3's "stood 10 s and went on"), the next after 18.6 s. Every TB19.2-TB19.6 first-start
	// stop ran into the restart (7 of 8 restarted starts played), and one player closed the game 16 s into the stop, before the restart at
	// 20 s. The hang watch counts these seconds once a second and falls behind the clock by its 8 s snapshot (about 1.6 s), so 12 lands
	// about 14 s after the last frame.
	inline constexpr unsigned long long k_start_stall_max_frames = 10;
	inline constexpr unsigned k_start_stall_seconds = 12;

	constexpr bool restart_on_start_stall(std::string_view title_id)
	{
		return listed(k_restart_on_start_stall, title_id);
	}

	// PS5SX3 TB22: at most this many restarts in a run of PS5SX3 (TB19.2-TB21: one). TB21 (2026-11-15): of the 3 restarted first starts
	// of Blur on 2 consoles, 1 played 84 minutes and 2 stopped at 3 frames again (still 3 frames 300 and 600 s later): the start after the
	// restart had compiled more of the SPU programs but not all; the next one has them too. TB19.2-TB19.6: 7 of 8 played after one.
	inline constexpr unsigned k_start_stall_max_restarts = 2;

	// Whether to restart the game now: a listed game, a few frames and then `still_seconds` without one, and fewer than
	// k_start_stall_max_restarts restarts before in this run of PS5SX3 (a stop after them stays, for the hang watch and the player).
	// PS5SX3 TB23 (AI-assisted): a start after a restart that stops before its first frame (TB22.1: 2 of Blur's 3 stops after the restart, 211 and
	// 289 s with no frame flipped: the second restart could never come, the hang watch's hook ran only after a frame) is restarted again after
	// k_start_stall_zero_seconds; the restarted start that played drew its first frame about 43 s in. A first start at 0 frames (it may be
	// compiling) is never restarted.
	inline constexpr unsigned k_start_stall_zero_seconds = 90;

	constexpr bool start_stall_restart(std::string_view title_id, unsigned long long frames, unsigned still_seconds, unsigned restarts_before)
	{
		if (restarts_before >= k_start_stall_max_restarts || !restart_on_start_stall(title_id))
		{
			return false;
		}

		if (frames == 0)
		{
			return restarts_before >= 1 && still_seconds >= k_start_stall_zero_seconds;
		}

		return frames <= k_start_stall_max_frames && still_seconds >= k_start_stall_seconds;
	}

	// After 1.0 (AI-assisted): God of War: Ascension's frames stop for good at its first 3D picture, almost only with an empty SPU cache: a disc's
	// 01.00 in 50 of 166 first starts and in none of 87 later ones. 1.0's reports have 63 such stops on 62 consoles (52 on 01.00, 4 on 01.12),
	// all after 611 to 969 frames (the US and Asian discs at about 660, the European at about 910). One of its SPU threads coming late is the
	// likely cause (SPUCommonRecompiler.cpp spu_llvm_worker). As long as a start still stops there, the game is restarted by itself, as Blur (the
	// hang watch has written the threads down by then, at 8 s): in the reports the next start of the same version got past this place in 15 of 15
	// cases. (Two consoles without the game's patches stopped here every time: hence two restarts at the most.) A start that goes on never stands
	// still there: the 175 that were read have no 4 s without a frame between frames 100 and 1700.
	inline constexpr std::string_view k_restart_on_first_scene_stall[] = {
		"BCES01741", "BCES01742", "BCUS98232", "BCAS25016", "BCJS37008", "NPEA00445", "NPUA80918", "NPHA80258"};
	inline constexpr unsigned long long k_first_scene_min_frames = 400;
	inline constexpr unsigned long long k_first_scene_max_frames = 1100;

	constexpr bool restart_on_first_scene_stall(std::string_view title_id)
	{
		return listed(k_restart_on_first_scene_stall, title_id);
	}

	constexpr bool first_scene_stall_restart(std::string_view title_id, unsigned long long frames, unsigned still_seconds, unsigned restarts_before)
	{
		return restart_on_first_scene_stall(title_id) && frames >= k_first_scene_min_frames && frames <= k_first_scene_max_frames &&
			still_seconds >= k_start_stall_seconds && restarts_before < k_start_stall_max_restarts;
	}

	// PS5SX3 TB19.2: Blur's IDs get the home menu's system commands (DRAWING_BEGIN, SYSTEM_MENU_OPEN, BGMPLAYBACK_PLAY, then the closing
	// three; pad_thread::open_home_menu) without the menu, when their frames stop in play. A tester's Blur (#bugs thread, TB18.4-TB19) froze
	// in career level 2 every time and came back when the home menu (L1+R1+Touch) was opened, which pauses nothing by default ("Pause
	// Emulation During Home Menu" off): only those commands reach the game. The in-play stops in the reports have the first start's shape
	// (main_thread in a sys_timer_usleep(30) loop, the fios threads waiting, the FIFO empty: TB19 20261029-182707 after 13231 frames).
	enum class stall_step
	{
		none,
		menu_nudge, // the home menu's opening commands, its closing ones k_stall_menu_close_after_ms later
		restart,    // start_stall_restart, first_scene_stall_restart
	};

	// At 6 s and 30 s of a stop (the tester's menu was open for seconds: closing 2 s later); for a stop at the start the restart at
	// k_start_stall_seconds (12 s) comes between the two.
	inline constexpr unsigned k_stall_menu_nudge_seconds[] = {6, 30};
	inline constexpr unsigned k_stall_menu_close_after_ms = 2000;

	// What to do at the second `still_seconds` of a stop (the hang watch's stall hook calls it once a second).
	constexpr stall_step stall_step_at(std::string_view title_id, unsigned long long frames, unsigned still_seconds, unsigned restarts_before)
	{
		if (still_seconds == k_start_stall_seconds && first_scene_stall_restart(title_id, frames, still_seconds, restarts_before))
		{
			return stall_step::restart;
		}

		if (!restart_on_start_stall(title_id))
		{
			return stall_step::none;
		}

		// TB23: before the first frame, only the restart of a restarted start (no menu nudge)
		if (frames == 0)
		{
			return still_seconds == k_start_stall_zero_seconds && start_stall_restart(title_id, frames, still_seconds, restarts_before) ?
				stall_step::restart : stall_step::none;
		}

		if (still_seconds == k_start_stall_seconds && start_stall_restart(title_id, frames, still_seconds, restarts_before))
		{
			return stall_step::restart;
		}

		for (const unsigned at : k_stall_menu_nudge_seconds)
		{
			if (still_seconds == at)
			{
				return stall_step::menu_nudge;
			}
		}

		return stall_step::none;
	}

	// PS5SX3 TB23 (AI-assisted): an empty folder a game's disc has and the game needs, which copy tools leave out of a game folder (an empty
	// folder holds no file to copy). Assassin's Creed (the discs) looks for PS3_GAME/USRDIR/ASSASSIN_ISO and ends with exit status 1 and no
	// frame without it (upstream RPCS3 #15146): in TB21-TB22.1, 64 of its 68 starts with no frame, on 11 consoles, had sys_fs_stat
	// CELL_ENOENT on it. The launcher makes it before the boot of a game folder (ps5_launcher.cpp ensure_disc_empty_dir); a disc image has it.
	inline constexpr std::string_view k_assassin_iso_games[] = {"BLUS30089", "BLES00158", "BLES00199", "BLES00288", "BLKS20049", "BLJM60046"};

	// PS5SX3 (AI-assisted, 2026-12-31): Prince of Persia (2008, the disc; the same engine) has PS3_GAME/USRDIR/POP0_ISO. Without it the 1.00 ends
	// itself at once (exit status 1), and the 1.01 takes itself for an installed game, does not find its data in dev_hdd0/game/POP0 and crashes
	// (read of 0x78 at 0x001059d4). 1.0: all 19 starts without the folder ended so, on 5 consoles; all 42 with it went on, on 20.
	inline constexpr std::string_view k_pop0_iso_games[] = {"BLUS30214", "BLES00389", "BLES00390"};

	// The empty folder (from the disc's top: PS3_GAME/...) the game `title_id`'s disc has and needs, or "" for none.
	constexpr std::string_view disc_empty_dir(std::string_view title_id)
	{
		return listed(k_assassin_iso_games, title_id) ? std::string_view("PS3_GAME/USRDIR/ASSASSIN_ISO") :
			listed(k_pop0_iso_games, title_id) ? std::string_view("PS3_GAME/USRDIR/POP0_ISO") : std::string_view();
	}

	// PS5SX3 (AI-assisted): Def Jam Icon (the discs, EU and US) plays its films with the firmware's MPEG-2 decoder (libvdec.sprx:lle, as RPCS3
	// recommends for it). RPCS3 builds a game's own SPU code ahead of time, not the firmware's: at the game's first start about 1,200 programs were
	// built while the first film (EA's logo) ran, its pictures came six times too slowly, after 11 to 15 of them the game's player stopped, and the
	// picture stood still for 11 s. 1.0: in 27 of 27 first starts, in none of 21 later ones (the SPU cache has the programs then).
	inline constexpr std::string_view k_film_decoder_ahead[] = {"BLES00042", "BLUS30024"};

	constexpr bool film_decoder_ahead(std::string_view title_id)
	{
		return listed(k_film_decoder_ahead, title_id);
	}

	// PS5SX3 (AI-assisted): a picture without a single draw call, behind which the game has already queued the next, takes no turn on the
	// display: no frame limiter, no present, its flip event as ever. Top Spin 4 (the discs and the European download) stops for good at its
	// first video when the RSX is a second or more behind with such pictures as the video starts: the RSX ends in a jump to itself, the video
	// thread polls with the lock the main thread waits for. Version 1.00 queues about 61 empty pictures a second while it installs its game
	// data and 59.5 are shown (the progress bar's own redraws take turns too); frame generation at 60 Hz shows 29.9 of the 60 any start queues.
	// 1.0: 18 of 18 installing starts (18 consoles) and 6 of 7 others with frame generation at 60 Hz (3 consoles) stopped there; the others went on.
	inline constexpr std::string_view k_late_empty_flips[] = {"BLUS30427", "BLES00668", "NPEB00830"};

	// The commands of one such picture (both versions of the game): more than that from the flip to PUT is another one, or what comes after them.
	inline constexpr unsigned k_empty_flip_bytes = 0x5c;

	// `fifo_ahead`: the bytes from the flip command to the FIFO's PUT (a PUT before it, once the game has gone back to the FIFO's start, wraps
	// to a large number).
	constexpr bool late_empty_flip(std::string_view title_id, unsigned draw_calls, unsigned fifo_ahead)
	{
		return draw_calls == 0 && fifo_ahead > k_empty_flip_bytes && listed(k_late_empty_flips, title_id);
	}

	// PS5SX3 (AI-assisted): Ridge Racer 7, every release. The game fills two command buffers in turn. A frame ends with a wait for the
	// game's label 0x800, which the next VBLANK resets, and behind the wait stands the jump into the other buffer: written when the frame there
	// is handed over (PUT), and overwritten soon after, because the game builds the frame after it over the one the RSX has just left (40 us for
	// a simple picture, 3 ms for a full one). A PS3's RSX has read the jump long before. RPCS3's RSX thread reads it when it gets there; if it is late
	// and the new frame is longer than the old one, it finds the middle of that frame instead: "FIFO error" lines and a "Dead FIFO" crash, or it
	// runs on into the unfinished frame and writes the label for a frame it never drew, and picture and game wait for each other for good.
	// 1.0: 16 of 121 sessions (14 reports, 8 consoles; three consoles have 11 of them). Upstream RPCS3 #9380, #15880.
	inline constexpr std::string_view k_frame_end_jump_games[] = {"BCES00009", "BLUS30001", "BLJS10001", "BCAS20001", "BCKS10001", "NPEB00513", "NPUB30457"};
	inline constexpr unsigned k_frame_end_label = 0x800;

	constexpr bool frame_end_jump_game(std::string_view title_id)
	{
		return listed(k_frame_end_jump_games, title_id);
	}

	// Where the RSX goes on at the end of such a frame. It learns the two buffers from the jumps themselves; once enough of them have come in a
	// row, anything else behind the wait is what the game has built over the jump, and PUT says into which buffer the jump went.
	struct frame_end_jumps
	{
		static constexpr unsigned none = ~0u;
		static constexpr unsigned enough = 8;             // jumps in a row
		static constexpr unsigned buffer_bytes = 0x400000; // the game's buffers are 0x3f0000 bytes long

		unsigned buffer[2]{none, none}; // where they begin
		unsigned jumps = 0;             // in a row

		constexpr bool known() const { return jumps == enough; }

		// The buffer `address` lies in: the last one that begins before it.
		constexpr int buffer_of(unsigned address) const
		{
			const unsigned into[2]{buffer[0] == none ? none : address - buffer[0], buffer[1] == none ? none : address - buffer[1]};
			const int nearer = into[1] < into[0];
			return into[nearer] < buffer_bytes ? nearer : -1;
		}

		// `word` is what the RSX has read at `position`, directly behind the wait, while PUT was at `put` (somewhere else: at PUT it reads
		// nothing). Returns where the RSX goes on instead of running it, or `none`: it is the jump, or not known to be anything else.
		constexpr unsigned next(unsigned position, unsigned put, unsigned word)
		{
			// The jumps' two forms (RSX_METHOD_OLD_JUMP_CMD, RSX_METHOD_NEW_JUMP_CMD)
			const unsigned target = (word & 0xe0000003) == 0x20000000 ? word & 0x1ffffffc : (word & 0xe0000003) == 1 ? word & 0xfffffffc : none;

			if (target != none && put - target < buffer_bytes)
			{
				if (target != buffer[0] && target != buffer[1])
				{
					// The first two; or the game has other buffers now
					buffer[0] = buffer[1];
					buffer[1] = target;
					jumps = 0;
				}

				jumps += jumps < enough;
				return none;
			}

			const int from = buffer_of(position), to = buffer_of(put);

			if (!known() || from < 0 || to < 0 || from == to)
			{
				jumps = 0; // not what this knows
				return none;
			}

			return buffer[to];
		}
	};
}
