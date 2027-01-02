// RPCS3-PS5 (m58): fast paths through the RSX thread's per-draw work, each a switch so that it can be tried against RPCS3's own path in the
// same run (a test mode or a step can change them while a game runs). inFamous, the heaviest RSX load measured on the console, issues about
// 18,000 draws a frame; the RSX thread spends about 1.9 us on each (FIFO and all), and that thread is the frame's limit there.
//
// ps5.yml, PS5 section:
//   RSX Fast Paths: "dynstate views"   the names below, separated by spaces or commas; "all" for every one; "" or "none": RPCS3's own paths
//
//   Without the key a game gets what the title ships (title/ps5-defaults.yml): the list of its own Title Steps, else, for every game,
//   fifo dynstate views. (AI-assisted)
//
//   fifo      RSX FIFO Fetch Accuracy's atomic mode reads each command word through an out-of-line function that returns a pair; the words
//             of a window it has already copied are read inline instead (the copy, the reservation checks and the refill are unchanged).
//   dynstate  VKGSRender::update_draw_state sets the blend constants, the stencil masks and references and the line width again before
//             every draw, and RADV re-emits every value set (it does not compare): the values set in the command buffer are remembered and
//             a value already set is not set again. Forgotten whenever RPCS3 itself reloads the dynamic state (a new render pass, a new
//             command buffer).
//   views     vk::viewable_image::get_view looks its views up in a hash map every time; the last view asked for is remembered.
//   layout    (m67) The vertex layout (analyse_inputs_interleaved) is worked out again for every draw; it is kept while nothing it reads
//             changed (VKDraw.cpp: the vertex array registers of the inputs the vertex program reads, the immediate attributes' sizes, the
//             input mask, the frequency dividers, the vertex data base offset, the draw's kind; immediate and inlined draws always work it
//             out). Measured at the inFamous rooftop (2026-10-05): 31% of draws keep it (each mesh's own array offsets differ), the check
//             costs more than the analysis it saves (+0.37 ms a frame against n9's 30.18), and verify found no difference in 14.5 million
//             kept layouts. Left out of "all".
//   verify    (with layout) Work it out anyway and compare it with the kept one, counting (and using RPCS3's result for) every difference.
//   indices   (m64) Every draw converts its index array into the index ring (byte swap, primitive restart, min and max, quads and fans
//             expanded); an array converted earlier in the frame and still intact in the ring is used again (VKVertexBuffers.cpp: same guest
//             address, size, type, primitive and restart settings, a fingerprint of the guest's bytes, emptied at every flip).
//   vcache    (m67) RPCS3's vertex cache only takes draws whose vertex arrays form one interleaved block; a draw with two or more blocks (a
//             position stream and a separate one for the rest, say) copies its vertices into the attribute ring every time, even when the
//             same draw ran earlier in the frame. It is kept too: all its blocks' ranges, a fingerprint of the guest's bytes in each, and its
//             place in the ring while the ring has not come round over it (VKVertexBuffers.cpp; emptied at every flip, as RPCS3's own).
//             Measured at the inFamous rooftop: 2,800 of 14,850 draws a frame have several blocks, 61% of them are found, the vertex copies
//             take 1.86 ms a frame instead of 2.55, and the frame 29.96 ms instead of 30.18 (the fingerprint's guest reads cost the rest).
//   prefetch  (m70) The RSX thread reads what other cores wrote: the game's command buffer (SPU threads on the other CCX of the console's
//             CPU write inFamous's, about 200 ns a cache line across), its index arrays and vertices. The command buffer is prefetched 512
//             bytes ahead of the word being read (FIFO_control::read and read_unsafe, RSX FIFO Fetch Accuracy Fast), and a draw's index
//             array (its start, and the places the index fingerprint reads) when DRAW_INDEX_ARRAY arrives, before the draw's other work.
//   aprefetch (m71; part of prefetch until m71) The start of the index array when SET_INDEX_ARRAY_DMA arrives, and of a vertex array when
//             its offset does. With chain these guesses come later and less sure than chain's; at the inFamous rooftop (host profile ifH5)
//             the prefetch instruction after them held 1.6% of the RSX thread's samples.
//   vkq       (m72) The RSX thread's per-draw Vulkan commands are copied into a ring, and a worker thread ("RSX VK Recorder") records them
//             into the command buffer in order (ps5/video/ps5_vkq.h): RADV's recording (13% of the RSX thread at the inFamous rooftop)
//             moves off the RSX thread. Every other command waits for the ring to be empty first. Needs the wrappers, which are not put in
//             with the GPU profile on.
//   ibind     (m70) Each indexed draw binds the index ring at its own offset (vkCmdBindIndexBuffer), and RADV re-emits the index buffer's
//             address and size at the next draw; the ring is bound once at offset 0 (again only when the ring's buffer or the index type
//             changes, or a command buffer begins) and each draw names its first index instead.
//   vkeep     (m70) RPCS3's vertex cache, and the indices and vcache paths, forget everything at each flip, because the rings they point
//             into are reused; but the rings' virtual positions (ps5_ring_alloc) already tell whether a range is still intact, and at the
//             inFamous rooftop 95% of the vertex copies left repeat the frame before's. With vkeep the index arrays and the vertex ranges
//             (one-block draws too, through the vcache table instead of RPCS3's) are kept across frames while the ring holds them and the
//             fingerprint of the guest's bytes still matches (both tables are emptied past 2^18 entries).
//             An entry from an earlier frame is checked in full the first time it is used again (vertices: the guest's bytes against the
//             ring's copy; index arrays: a hash of all the guest's bytes, taken at the conversion), then trusted for 16 to 31 frames and
//             checked again; one found changed behind an unchanged fingerprint is marked dynamic and copied again in every new frame (the
//             fingerprint alone let a few changing meshes through: about 900 in 45 s at the inFamous rooftop, seen as artifacts).
//   vkcheck   (with vkeep, a measurement) Every hit on a vertex entry from an earlier frame is checked in full, not only the first.
//   chain     (m71, with indices, vcache or vkeep) The tables' lookups wait for memory: their entries lie scattered over many MiB (at the
//             inFamous rooftop the index table's probe took 2.9% of the RSX thread, the vertex table's 1.9%, and the guest bytes the vertex
//             fingerprint samples 2.6%). The draws come in the same order frame after frame: each entry learns which entry the next draw
//             used (for each of its first four uses in a frame: the shadow cascades draw the same meshes in turn, each followed by another),
//             and a draw that finds or stores its entry prefetches the next one's (and the guest bytes its fingerprint will read), a draw
//             ahead; the next draw tries that entry before the hash lookup. Nothing it predicts is used unchecked: a wrong guess costs the
//             hash lookup it would have made anyway.
//   vstats    (m67, a measurement, not a fast path; "all" leaves it out) For every vertex copy that no cache saved: whether a range copied
//             earlier in the frame holds it (a cache that takes ranges inside others would have saved it) and whether the frame before
//             copied the same range with the same bytes at its fingerprint's places (a cache kept across frames would have). It costs two
//             hash lookups a copy, so a test mode with it measures, and the others time. At the inFamous rooftop: 95% of the copies left
//             (3,400 a frame, 10 MiB) repeat the frame before's; 1.6% lie inside an earlier copy.
//   decode    (PS5SX3 TB19, with fifo; "all" leaves it out until a console A/B) run_FIFO's loop over a packet's arguments made three
//             out-of-line calls a word besides the method's own: FIFO_control::read_unsafe (which saves four registers), rsx_state::decode
//             (one exchange, in another file) and stats() for the fifo counter. With decode the loop reads the next word of the copied
//             window inline (FIFO_control::ps5_read_unsafe_cached, RSXFIFO.h), stores the register inline and counts once a packet; any
//             word outside the window goes through read_unsafe as before. The words, the registers, the latch and the FIFO's state are
//             the same (tools/ps5/tests/test-rsx-fifo-decode-ps5.sh compares them word by word and times both loops).
//   vring     (PS5SX3 ps5sx3-tod-rsx, with vkeep; "all" leaves it out) vkeep's vertex entries from earlier frames are used only while the
//             attribute ring has half a ring and four of the largest frames' worth still to allocate before it comes round to them
//             (ps5_ring_range_safe). The ring is 64 MiB, so a game that copies more than 8 MiB of vertices a frame never keeps one: R&C Tools
//             of Destruction copies 17 MiB a frame, and its 28.7 million lookups in 165 s all found their entry "too old" (0 hits). With
//             vring the ring grows once, at a frame's first draw, to 24 of the largest frames (rounded up to 64 MiB, from 256 to 512
//             MiB), and the vertex arrays' texel buffer view covers the whole ring (so that entries anywhere in it need no new view).
//             The frames still in flight forget their record of the old ring's position (VKGSRender's frame contexts), which the ring's
//             allocator would otherwise apply to the new one. PS5SX3 (AI-assisted): only while the console has the memory (vring_may_grow).
//   thash     (PS5SX3 ps5sx3-tod-rsx; "all" leaves it out) Textures smaller than 4 KiB cannot be page-protected, so RPCS3 checks them by
//             hashing their bytes at every texture cache lookup (buffered_section::sync): one multiply chain, about 4 cycles for 8 bytes,
//             2.1% of the RSX thread at the R&C Tools of Destruction bench spot. With thash the hash runs four independent lanes (about 1
//             cycle for 8 bytes). Which hash made a section's stored value is recorded with it, so the switch can change while a game runs.
//   fphint    (PS5SX3 ps5sx3-tod-rsx; "all" leaves it out) RPCS3's program cache hint (the fragment program the last draw used, which spares
//             the hash and the compare of its microcode) is dropped whenever the fragment program's state is dirty, and any texture
//             change for a texture the program reads makes it dirty: at the R&C Tools of Destruction bench spot no lookup was spared. With
//             fphint the hint is dropped only when the microcode is dirty; a state change keeps it while the program's properties
//             (microcode length, control bits, texture state, texture coordinate control, two-sided lighting, render target count: what
//             tells two programs of the same microcode apart in the cache) compare equal, which get_current_fragment_program checks.
//   tprefetch (PS5SX3 ps5sx3-tod-rsx round 2; "all" leaves it out) the draw's textures are bound one after another, and each one's image
//             view, image and RADV image view are cache misses that wait on each other (R&C Tools of Destruction: vk::image_view::image
//             0.85%, the image layout check 0.4%, RADV's image descriptor copy 1.1% of the RSX thread). With tprefetch the binding first
//             asks for all of the draw's views (and samplers), then for their images and RADV views, so that the misses overlap; only
//             for the textures the binding itself will use (enabled, a valid descriptor with a view). Reads nothing it would not.
//   fpack     (PS5SX3 ps5sx3-tod-rsx round 3, with decode; "all" leaves it out) run_FIFO's loop runs ~30 words a draw at R&C Tools of
//             Destruction's bench spot (180,000 a frame) at ~25 cycles each: every word stores and reloads the read position, the register
//             and the count through FIFO_control and the command through the stack. After a word whose register has no method, fpack takes
//             the packet's following such words in one loop with those in locals (FIFO_control::ps5_run_plain_words, RSXFIFO.h): the same
//             register stores and state_signals bits, the latch as decode leaves it; it stops before a word with a method, outside the copied
//             window, at the packet's end, and (with aprefetch) at the index and vertex array registers. Not during a frame capture, with the
//             flattener or with "Frame Profile Targets". The "fpack words" counter says how many words it took.
//   fmulti    (PS5SX3 ps5sx3-tod-rsx round 4, with decode; "all" leaves it out) R&C Tools of Destruction sends ~137,000 methods a frame
//             in mostly one- or two-word packets, and every packet is a call of run_FIFO from the RSX thread's loop (on_task: its checks,
//             the call, the function's frame, the decode/fpack switches read again) and an out-of-line FIFO_control::read for its header.
//             With fmulti run_FIFO goes on with the next packet itself while the loop would do nothing else before it (the thread's state
//             clear, no pause lock, sync point request or interrupt bit, not the 64th packet before which the loop runs its local tasks:
//             m_cycles_counter goes on counting), and reads a method header inside the copied window inline
//             (FIFO_control::ps5_read_header_cached: read()'s own updates); jumps, calls, returns, NOPs, errors and empty FIFOs go through
//             read() and return as before. Counters: packets run on, and why it returned.
//   esubmit   (PS5SX3 ps5sx3-tod-rsx round 5; "all" leaves it out) R&C A Crack in Time reads GPU-written memory back about nine times a
//             frame (the texture cache's flushes): each time the RSX thread submits the command buffer it has recorded since the last one
//             and waits for the GPU to run all of it (vk::wait_for_event in imp_flush: 29% of the RSX thread's samples at 4K), while the
//             GPU had sat idle as the RSX thread recorded it (busy 66% of the frame for 14.2 ms of work). With esubmit the RSX thread's
//             local task point (VKGSRender::do_local_task: between draws, not in a lock wait, no flush request or submit under way) submits
//             the command buffer once it holds "RSX Early Submit Draws" draws (ps5.yml, default 256; 0: never), as a flush request from
//             another thread would (flush_command_queue: the render pass, the open query and the label release closed, the query
//             reopened in the next buffer), so that the GPU works on the frame while the rest is recorded. Counters: early submits, and
//             those skipped because another thread held the flush queue's lock.
//   esidle    (PS5SX3 ps5sx3-tod-rsx round 5, with esubmit; "all" leaves it out) With Multithreaded RSX the offloader makes the submits,
//             and the console's driver blocks in vkQueueSubmit while the GPU is busy (0.2-0.3 ms a submit at A Crack in Time's 4K, 0.02 ms
//             at 720p); a submit waits for the offloader's queue first (dma_manager::sync: 8.7% of the RSX thread's samples, 14.5% with
//             esubmit every 512 draws). With esidle an early submit is made only while the offloader has nothing queued, else at a later
//             task point. Counter: task points that left it for later.
//   rtkeep    (PS5SX3 ps5sx3-tod-rsx round 7; "all" leaves it out) With Write Color/Depth Buffer off, binding a render target commits its
//             memory (texture_cache::commit_framebuffer_memory_region): flushable sections in the range are kept, except one that starts
//             at the target's own address, which is written back from the GPU and dropped. R&C A Crack in Time binds its 512x352 depth
//             target ~3.5 times a frame, and the section at its address is that target's own image (made when the game blitted into it):
//             each bind waited ~0.95 ms for the GPU to write its own contents back (~3.3 ms a frame at 4K). With rtkeep a section that is
//             the committed color or depth target's own image (VKGSRender::prepare_rtts names it in t_commit_image) is kept as the others
//             are: still protected, so the CPU reading that memory later still gets the data (newer, then). Counter: sections kept.
//   dcache    (PS5SX3 ps5sx3-tod-desc; "all" leaves it out) A draw whose textures or buffers differ from the draw before gets a new
//             descriptor set, and every one of the set's slots is written again (descriptor_table_t::commit): RADV builds each buffer
//             descriptor and copies each image descriptor out of its image view, cold memory for the RSX thread (R&C Tools of Destruction:
//             radv_UpdateDescriptorSets 2.7%, ac_build_raw_buffer_descriptor 1.1%, the program's bind_uniform 2.4% of the RSX thread). With
//             dcache each of the game's draw programs (VKDraw.cpp's bind, not overlays or compute passes) remembers the last 4 sets it wrote
//             and their slots; a draw whose slots equal one of them (the same images and buffers by their unique ids, the same views,
//             samplers, layouts, offsets and ranges: RPCS3's own slot comparison) binds that set again and writes nothing. A set is only
//             reused in the command buffer it was written for: every submit (VKGSRender::close_and_submit_command_buffer) forgets them,
//             so a set's pool can never have been reset under it, and a table whose pool is trimmed forgets its sets.
//   aaflat    (PS5SX3 2026-11-20, A Crack in Time's box explosions; "all" leaves it out; changes how 4x AA targets are rasterised) On
//             the PS3 a 4x square AA render target of W x H stores its samples as a 2W x 2H grid: the same bytes as a flat 2W x 2H target at
//             that address. The game draws its explosion dust into a 480x352 4x view of the 960x704 scene's memory; RPCS3 kept an MSAA image
//             for the view and converted at every switch (~20 resolves and unresolves a frame, 240 Mpx of copies at 4K). With aaflat the
//             frame's layout describes such a target as its sample grid with one sample (RSXThread.cpp get_framebuffer_layout), so the
//             surface cache binds the scene's own surface; viewport, scissor, point size and line width cover the grid, the fragment
//             window position is halved. Counters: layouts promoted, draws on them with alpha-to-coverage / a partial sample mask (the
//             ones that could look different with one sample: 0 in A Crack in Time).
//   pitchkeep (PS5SX3 2026-11-20, A Crack in Time's white smoke boxes, upstream RPCS3 #11205; "all" leaves it out) A surface bound
//             again with another pitch (the game's 512x352 pitch-2048 smoke buffer seen as 256x176 pitch 1024 for a blur) loses its data in
//             RPCS3 (VK surface_cache_traits::convert_pitch is a TODO that marks it "start over"; with Read Color Buffers it is reloaded
//             from guest memory: white boxes, black without RCB). With pitchkeep the surface leaving its address keeps its data, the new
//             view gets its bytes in the PS3 layout (one draw, vk::ps5_pitch_remap: each texel fetches the texel of its PS3 byte, each side
//             at its own integer resolution scale), and back at the old pitch the address's own surface is taken back with its data and
//             the view's bytes over it. Counters: carry-overs, those left as before, surfaces kept.
//   zrkeep    (PS5SX3 2026-11-21, R&C Nexus box smash; "all" leaves it out) A draw that samples the bound depth target with depth
//             writes off (soft particles) gets no barrier when the target is already in the read layout (feedback loop / general), even
//             if an opaque draw wrote depth since the last one: render_target::texture_barrier otherwise ends the render pass and puts a
//             full barrier in (~175 a frame in Nexus's box smash at 4K, ~50 us of GPU each; with zrkeep the smash second 47.5 -> 52 fps).
//             The read may see depth a few draws old (a soft-particle fade near fresh geometry): owner-checked in Nexus, per game only.
//             Counter: reads kept.
//   rtcap     (PS5SX3 2026-11-21, R&C Nexus / A Crack in Time "out of video memory"; "all" leaves it out; can drop render targets) The
//             surface cache's budget (40% of the driver's device-local heap, which follows the console's direct-memory pool: 3600 MB on a
//             PS5 Pro; less any shortfall of free direct memory under 1.5 GB) is held
//             at every frame end: over it, the least recently used targets that are not bound are dropped down to it (TB16's
//             ps5_evict_unused, which otherwise runs only under 1 GB of direct memory free). Nexus grew its targets to 6.5 GB at 100% and
//             ran out of video memory first (frame generation off, then a fatal RSX error in A Crack in Time). A dropped target's contents
//             are lost: a later read of its address takes what the PS3's memory holds. Counters: frame ends over the budget, targets and
//             MiB dropped.
//   tstream   (PS5SX3 ps5sx3-tod-desc; "all" leaves it out) A vertex program that indexes its constants gets all 468 of them (7.5 KiB) copied
//             into the transform constant ring whenever one of them changes (VKGSRender::upload_transform_constants), with memcpy: the ring is
//             cached host memory, so every destination line is read from DRAM before it is written, and the 7.5 KiB push the RSX thread's
//             own data out of its caches (R&C Tools of Destruction: that memcpy 2.4% of the RSX thread, about 400 blocks a frame). With
//             tstream the block is written with streaming (non-temporal) stores, as RPCS3 already writes a program's listed constants
//             (utils::stream_vector_from_memory), then a store fence. The same bytes reach the ring.
//
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <string>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace ps5::rsxfast
{
	enum : u32
	{
		fifo = 1u << 0,
		dynstate = 1u << 1,
		views = 1u << 2,
		layout = 1u << 3,
		indices = 1u << 4,
		vcache = 1u << 5,
		prefetch = 1u << 6,
		ibind = 1u << 7,
		verify = 1u << 8,
		vstats = 1u << 9,
		vkeep = 1u << 10,
		vkcheck = 1u << 11,
		chain = 1u << 12,
		aprefetch = 1u << 13,
		vkq = 1u << 14,
		decode = 1u << 15, // PS5SX3 TB19
		vring = 1u << 16,  // PS5SX3 ps5sx3-tod-rsx
		thash = 1u << 17,  // PS5SX3 ps5sx3-tod-rsx
		fphint = 1u << 18, // PS5SX3 ps5sx3-tod-rsx
		tprefetch = 1u << 19, // PS5SX3 ps5sx3-tod-rsx round 2
		fpack = 1u << 20,     // PS5SX3 ps5sx3-tod-rsx round 3 (bits 20-23: FIFO words; 24 and up: the main chat's descriptor words)
		fmulti = 1u << 21,    // PS5SX3 ps5sx3-tod-rsx round 4
		esubmit = 1u << 22,   // PS5SX3 ps5sx3-tod-rsx round 5
		esidle = 1u << 23,    // PS5SX3 ps5sx3-tod-rsx round 5
		rtkeep = 1u << 26,    // PS5SX3 ps5sx3-tod-rsx round 7 (24 and 25 are the main chat's dcache and tstream)
		dcache = 1u << 24,  // PS5SX3 ps5sx3-tod-desc
		tstream = 1u << 25, // PS5SX3 ps5sx3-tod-desc
		rtcap = 1u << 27,     // PS5SX3 2026-11-21 (27 was a play-tree test that did not ship)
		zrkeep = 1u << 28,    // PS5SX3 2026-11-21 (28 was a play-tree test that did not ship)
		aaflat = 1u << 29,    // PS5SX3 2026-11-20
		pitchkeep = 1u << 30, // PS5SX3 2026-11-20
		all = fifo | dynstate | views | indices | vcache, // m67: not layout (measured slower)
	};

	// Read without ordering by the RSX thread; written by the loop that serves the game (at start, and by a test mode or a step).
	extern std::atomic<u32> g_mask;

	inline bool on(u32 bit)
	{
		return (g_mask.load(std::memory_order_relaxed) & bit) != 0;
	}

	// "dynstate views" -> the mask; false (and `error` set) for a name it does not know.
	bool parse(const std::string& text, u32& mask, std::string& error);
	std::string text(u32 mask);

	void set(u32 mask);

	// How many times each path found its work already done (for the log; the RSX thread counts without ordering).
	struct counters
	{
		u64 fifo_inline = 0;
		u64 dynstate_skipped = 0;
		u64 views_hit = 0;
		u64 layout_kept = 0;
		u64 layout_mismatch = 0;
		u64 indices_hit = 0;    // m64: draws that used an array converted earlier in the frame
		u64 indices_stored = 0; // arrays converted and kept
		u64 indices_stale = 0;  // found but changed, lapped by the ring or of another kind: converted again

		// m67: the vertex copies (VKVertexBuffers.cpp), counted whatever is on. A draw's "persistent" vertices are the ranges of its vertex
		// arrays that it copies from guest memory into the attribute ring, unless a cache already holds them.
		u64 vtx_single = 0;      // draws whose arrays form one interleaved block (RPCS3's vertex cache takes them)
		u64 vtx_single_hit = 0;  //   found in RPCS3's cache
		u64 vtx_multi = 0;       // draws with two or more blocks
		u64 vtx_multi_hit = 0;   //   found in the vcache fast path's
		u64 vtx_multi_stale = 0; //   found there, but changed or lapped by the ring
		u64 vtx_other = 0;       // draws with persistent vertices of another kind
		u64 vtx_bytes = 0;       // bytes copied
		u64 vtx_bytes_saved = 0; // bytes a cache saved
		u64 vtx_upload_ticks = 0; // TSC ticks in the copies (only while the frame profiler is on)

		// vstats: of the copies made while it is on
		u64 vs_copies = 0, vs_bytes = 0;
		u64 vs_inside = 0, vs_inside_bytes = 0;         // inside a range copied earlier in the frame (same arrays, same stride)
		u64 vs_prev_frame = 0, vs_prev_frame_bytes = 0; // the same range copied in the frame before, the same bytes at the fingerprint's places

		// m70 vkeep: hits on entries kept from an earlier frame (vertices, index arrays); with vkcheck, those whose guest bytes no longer
		// match the ring's copy (found by comparing them all), which are copied again.
		u64 vk_old_hits = 0, vk_old_bytes = 0, vk_checked = 0, vk_stale = 0, vk_dynamic = 0, vk_aged = 0;
		u64 ik_old_hits = 0, ik_stale = 0;

		// m71 chain: lookups that found their key in the entry the draw before predicted, and those that needed the hash lookup.
		u64 ix_chain_hit = 0, ix_chain_miss = 0, vx_chain_hit = 0, vx_chain_miss = 0;
		u64 ix_chain_alt = 0, vx_chain_alt = 0; // of the misses, those whose entry was another of the last entry's successors

		// ps5sx3-tod-rsx: vring's ring growths (and the ring's size after the last), thash's checks, the fragment program lookups at
		// load_program (and those the hint spared), and the hints dropped: for a dirty microcode (analyse_current_rsx_pipeline), for other
		// properties after a state change (get_current_fragment_program).
		u64 vring_grows = 0, vring_bytes = 0, vring_view_bytes = 0;
		u64 vring_waits = 0, vring_wait_us = 0; // PS5SX3 (AI-assisted): the full ring used again after a wait for the GPU (vring_may_grow)
		u64 thash_checks = 0;
		u64 fp_lookups = 0, fp_hinted = 0, fp_ucode_dirty = 0, fp_state_dirty = 0;
		u64 fpack_words = 0; // round 3: FIFO words taken by "fpack"'s loop (of fifo_inline)
		// round 4: packets "fmulti" ran inside run_FIFO, and why it returned to the thread's loop: the thread's state, a pause lock /
		// sync point request / interrupt bit, the loop's local tasks (every 64th packet). (Special commands return as before.)
		u64 fm_packets = 0, fm_stop_state = 0, fm_stop_irq = 0, fm_stop_tasks = 0;
		// round 5: command buffers "esubmit" submitted early, and the times it found the flush queue's lock held by another thread.
		u64 es_submits = 0, es_busy = 0;
		u64 es_offload_busy = 0; // "esidle": task points that left an early submit for later, the offloader still busy
		u64 rk_kept = 0;         // round 7 "rtkeep": sections kept at their own render target's commit (no write-back)
		u64 af_layouts = 0, af_a2c = 0, af_mask = 0; // "aaflat": layouts promoted; draws on them with alpha-to-coverage / a partial sample mask
		u64 pk_copies = 0, pk_regions = 0, pk_skipped = 0; // "pitchkeep": pitch changes carried over, their copy draws/regions, left as before
		u64 pk_kept = 0;         // ... surfaces that came back to their address after a pitch excursion with their own data
		// 2026-11-21 "rtcap": frame ends with the surface cache over its budget; render targets dropped and their bytes (also those dropped
		// under memory pressure, TB16's ps5_evict_unused, rtcap or not)
		u64 rc_rounds = 0, rc_targets = 0, rc_bytes = 0;
		u64 zr_kept = 0; // 2026-11-21 "zrkeep": read-only depth reads kept in the render pass after a depth write

		// ps5sx3-tod-desc: dcache's lookups (draws that needed another set), those that found a set written earlier in the command buffer,
		// and the sets it remembered; tstream's streamed constant blocks.
		u64 dc_lookups = 0, dc_hits = 0, dc_stored = 0;
		u64 ts_blocks = 0;

		// ps5sx3-tod-desc dcache: why lookups missed, against the set the same table wrote last, for the vertex [0] and fragment [1] sets:
		// the same slots but written before a submit; a texture changed (image, view, sampler or layout); only buffer offsets or ranges
		// changed (the same buffers: what dynamic offsets would spare); a buffer offset changed among other changes; another buffer; another
		// texel buffer view. And the device's maxUniformBufferRange (the rings' descriptor windows are this large).
		struct dc_miss_t
		{
			u64 after_submit = 0, image = 0, window_only = 0, window = 0, buffer = 0, view = 0;
		};

		dc_miss_t dc_miss[2]{};
		u64 ubo_range = 0;
	};

	// ps5sx3-tod-rsx: inline (it was a call into ps5_rsx_fast.cpp for every FIFO word the fifo path read: 1.6% of the RSX thread at the
	// R&C Tools of Destruction bench spot).
	extern counters g_counters;

	inline counters& stats()
	{
		return g_counters;
	}

	// ps5sx3-tod-rsx "vring": the size the attribute ring should grow to, or 0 to leave it. The target is 24 of the largest frames'
	// allocations lately (frame_max), rounded up to 64 MiB (the heap's step), from 256 to 512 MiB: with ps5_ring_range_safe's half a ring of
	// headroom an entry stays usable for about 12 frames after its copy. A ring of 256 MiB or more grows only for a target at least 128 MiB
	// larger, so that a slowly rising frame does not grow it every frame (from 64 MiB: at most twice).
	inline u64 vring_target(u64 frame_max, u64 have)
	{
		constexpr u64 c_min = 256ull << 20, c_max = 512ull << 20, c_step = 64ull << 20;

		if (!frame_max)
		{
			return 0;
		}

		const u64 want = frame_max > c_max ? c_max : std::min(c_max, std::max(c_min, (24 * frame_max + c_step - 1) / c_step * c_step));

		if (want <= have || (have >= c_min && want < have + (128ull << 20)))
		{
			return 0;
		}

		return want;
	}

	// PS5SX3 (AI-assisted): whether the attribute ring of `have` bytes may become one of `want`, `largest_free` being the console's largest free
	// block of memory. False: the full ring is used again as soon as the GPU is done with it (VKGSRender::ps5_attrib_ring_room).
	// A larger ring is a new allocation of its whole size, made while the old one is still in use. Some games need it and have the memory (The
	// House of the Dead: Overkill grows to 832 MiB and runs well). But the Ratchet & Clank games have moments with hundreds of draws of nearly
	// 65536 vertices, up to 1.5 MiB each: the ring grew up to ten times within a frame or two, 64 MiB a time, with every older ring still there,
	// until the console had no block for the next one. 11 reports from 6 consoles in 1.0 end so ("Out of video memory", 576 to 896 MiB asked
	// for). So from 256 MiB on (of 93 games looked at, only those two series went over it) a ring grows only while 1.5 GiB stay free besides,
	// the line below which the renderer calls the console's memory short (vk::vmm_determine_memory_load_severity), and never past upstream's
	// limit of 1 GiB, where "growing" is one more ring of the same size. A smaller ring grows while there is a block for it.
	inline bool vring_may_grow(u64 have, u64 want, u64 largest_free)
	{
		return want <= (1024ull << 20) && largest_free >= want + (have < (256ull << 20) ? 0 : 1536ull << 20);
	}

	// ps5sx3-tod-rsx "thash": a hash of `bytes` bytes for the texture cache's small sections (buffered_section::sync). Four FNV-1a lanes
	// over 8-byte words (word i in lane i % 4), so the multiplies do not wait for each other; the tail (under 32 bytes) in lanes 0 and 1.
	// As with RPCS3's one-lane FNV: each step of a lane is a bijection of its value, so one changed word always changes the result.
	// tools/ps5/tests/test-rsx-thash-ps5.sh checks it and times both.
	inline u64 hash4(const void* data, u32 bytes)
	{
		const char* p = static_cast<const char*>(data);
		constexpr u64 prime = 0x100000001b3ull;
		u64 h0 = 0xcbf29ce484222325ull;
		u64 h1 = h0 ^ 0x9e3779b97f4a7c15ull;
		u64 h2 = h0 ^ 0xc2b2ae3d27d4eb4full;
		u64 h3 = h0 ^ 0x165667b19e3779f9ull;
		u32 i = 0;

		for (; i + 32 <= bytes; i += 32)
		{
			u64 w0, w1, w2, w3;
			std::memcpy(&w0, p + i, 8);
			std::memcpy(&w1, p + i + 8, 8);
			std::memcpy(&w2, p + i + 16, 8);
			std::memcpy(&w3, p + i + 24, 8);
			h0 = (h0 ^ w0) * prime;
			h1 = (h1 ^ w1) * prime;
			h2 = (h2 ^ w2) * prime;
			h3 = (h3 ^ w3) * prime;
#if defined(__x86_64__) && (defined(__clang__) || defined(__GNUC__))
			// Keep the lanes in general registers: clang's SLP vectorizer otherwise packs them into one ymm and emulates the 64-bit
			// multiplies with three vpmuludq each (measured on the host: 1.25x the one-lane hash instead of about 3x).
			__asm__("" : "+r"(h0), "+r"(h1), "+r"(h2), "+r"(h3));
#endif
		}

		for (; i + 8 <= bytes; i += 8)
		{
			u64 w;
			std::memcpy(&w, p + i, 8);
			h0 = (h0 ^ w) * prime;
		}

		if (i < bytes)
		{
			u64 w = 0;
			std::memcpy(&w, p + i, bytes - i);
			h1 = (h1 ^ w) * prime;
		}

		u64 h = h0 ^ bytes;
		h = (h ^ std::rotl(h1, 17)) * 0xff51afd7ed558ccdull;
		h = (h ^ std::rotl(h2, 31)) * 0xc4ceb9fe1a85ec53ull;
		h = (h ^ std::rotl(h3, 47)) * 0xff51afd7ed558ccdull;
		return h ^ (h >> 33);
	}

	// ps5sx3-tod-desc "dcache": the command buffers submitted so far (VKGSRender::close_and_submit_command_buffer counts each, whatever is
	// on). A descriptor set remembered under one count is used only while the count is the same: in the command buffer it was written for.
	extern std::atomic<u64> g_submits;

	inline u64 submits()
	{
		return g_submits.load(std::memory_order_relaxed);
	}

	inline void count_submit()
	{
		g_submits.fetch_add(1, std::memory_order_relaxed);
	}

	// ps5sx3-tod-rsx round 5 "esubmit": the draws recorded into the current command buffer (the RSX thread's VKGSRender::end counts them,
	// close_and_submit_command_buffer starts again at 0; only the RSX thread touches it), and how many make the command buffer go to the
	// GPU early (ps5.yml "RSX Early Submit Draws"; 0: never).
	extern u32 g_es_draws;
	extern std::atomic<u32> g_es_every;

	inline bool early_submit_due()
	{
		const u32 every = g_es_every.load(std::memory_order_relaxed);
		return every && g_es_draws >= every && on(esubmit);
	}

	// ps5sx3-tod-desc "dcache": one value of a slot into a running hash (boost's hash_combine, 64-bit).
	inline u64 mix(u64 h, u64 v)
	{
		return h ^ (v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2));
	}

	// ps5sx3-tod-desc "dcache": N remembered (key, value) pairs, each with the hash of its key and the submit count it was stored under. find
	// returns a pair stored under `epoch` whose hash matches and whose key `equal` accepts; store takes a free or outdated place first, else
	// the oldest (round robin). Key is copy-assigned into its place, so a vector key keeps its capacity once it has one; release frees them.
	template <typename Key, typename Value, unsigned N>
	struct epoch_cache
	{
		struct entry
		{
			u64 hash = 0;
			u64 epoch = ~0ull;
			Value value{};
			Key key{};
		};

		std::array<entry, N> entries{};
		unsigned next = 0;
		unsigned last = N; // the place stored last (N: none)

		// The pair stored last, whatever its epoch (nullptr when none).
		const entry* newest() const
		{
			return last < N ? &entries[last] : nullptr;
		}

		template <typename Equal>
		const Value* find(u64 hash, u64 epoch, Equal&& equal) const
		{
			for (const entry& e : entries)
			{
				if (e.epoch == epoch && e.hash == hash && equal(e.key))
				{
					return &e.value;
				}
			}

			return nullptr;
		}

		void store(u64 hash, u64 epoch, const Key& key, const Value& value)
		{
			unsigned at = N;

			for (unsigned i = 0; i < N; i++)
			{
				if (entries[i].epoch != epoch)
				{
					at = i;
					break;
				}
			}

			if (at == N)
			{
				at = next;
				next = (next + 1) % N;
			}

			entry& e = entries[at];
			e.hash = hash;
			e.epoch = epoch;
			e.value = value;
			e.key = key;
			last = at;
		}

		void forget()
		{
			for (entry& e : entries)
			{
				e.epoch = ~0ull;
			}
		}

		void release()
		{
			for (entry& e : entries)
			{
				e = entry{};
			}

			next = 0;
			last = N;
		}
	};

	// ps5sx3-tod-desc "tstream": copy `bytes` bytes to `dst` (16-byte aligned) with streaming stores, 64 bytes a step, then a store fence;
	// any tail under 16 bytes with memcpy. Without SSE2: memcpy.
	inline void stream_copy(void* dst, const void* src, usz bytes)
	{
#if defined(__SSE2__)
		auto d = static_cast<__m128i*>(dst);
		auto s = static_cast<const __m128i*>(src);
		usz n = bytes / 16;

		for (; n >= 4; n -= 4, d += 4, s += 4)
		{
			const __m128i a = _mm_loadu_si128(s);
			const __m128i b = _mm_loadu_si128(s + 1);
			const __m128i c = _mm_loadu_si128(s + 2);
			const __m128i e = _mm_loadu_si128(s + 3);
			_mm_stream_si128(d, a);
			_mm_stream_si128(d + 1, b);
			_mm_stream_si128(d + 2, c);
			_mm_stream_si128(d + 3, e);
		}

		for (; n; n--, d++, s++)
		{
			_mm_stream_si128(d, _mm_loadu_si128(s));
		}

		if (const usz tail = bytes % 16)
		{
			std::memcpy(d, s, tail);
		}

		_mm_sfence();
#else
		std::memcpy(dst, src, bytes);
#endif
	}

	std::string stats_text();
	std::string vertex_text(); // m67: the vertex copies' counts

	// ps5sx3-tod-rsx round 6 (a measurement, whatever is on): the texture cache's readbacks (vk::cached_texture_section::imp_flush), for the
	// "[RSX] readbacks" line: each one's range, size and format, its context, the cause of its flush set (texture_cache::flush_set leaves it
	// in t_rb_cause: 4 | read 1 | deferred 2; 0: another path), the code that asked for it (imp_flush's return address, to be named with
	// the unstripped ELF), the thread, and the time spent waiting for the GPU and copying.
	struct readback_info
	{
		u32 address = 0, length = 0, width = 0, height = 0, pitch = 0, format = 0, context = 0, cause = 0;
		bool rsx_thread = false;
		u64 caller = 0, wait_ns = 0, copy_ns = 0;
		u64 image = 0; // round 6c: the section's image (vram_texture), not part of the table's key
	};

	extern thread_local u32 t_rb_cause;
	extern thread_local u64 t_rb_count, t_rb_wait_ns; // this thread's readbacks so far and their waits (note_readback adds)
	extern thread_local u64 t_rb_last_image;          // round 6c: the image of this thread's last readback
	extern thread_local u64 t_commit_image;           // round 7 "rtkeep": the bound target being committed (prepare_rtts), else 0
	void note_readback(const readback_info& rb);

	// ps5sx3-tod-rsx round 6b (a measurement, whatever is on): the blits whose write-cause invalidation made readbacks
	// (texture_cache::upload_scaled_image fills t_blit; the two places that invalidate with a write note the blit when the call made
	// any): site 1 = a new blit destination over other sections (create_blit_dst, the "null region" path), site 2 = the write-back
	// before a partial blit into a render target ("require_range_flush"). For the "[RSX] blit write-backs" lines.
	// Round 6c: VKGSRender::prepare_rtts's commit_framebuffer_memory_region calls (Write Color/Depth Buffer off) too: site 11 = an
	// orphaned surface, 12 = a bound color target, 13 = the bound depth target; range_* and surface_* are the target's, src_rt says
	// whether the section read back was the same image as that target.
	struct blit_info
	{
		u32 site = 0;
		u32 dst_address = 0, dst_pitch = 0, dst_w = 0, dst_h = 0, dst_max_w = 0, dst_max_h = 0, dst_bpp = 0, dst_offset_x = 0, dst_offset_y = 0;
		u32 src_address = 0, src_pitch = 0, src_w = 0, src_h = 0, src_bpp = 0;
		u32 area_x1 = 0, area_y1 = 0, area_x2 = 0, area_y2 = 0, dims_w = 0, dims_h = 0;
		u32 range_start = 0, range_length = 0, surface_w = 0, surface_h = 0, surface_pitch = 0;
		u32 scale_x_1000 = 0, scale_y_1000 = 0;
		bool src_rt = false, dst_rt = false, null_region = false, skip_load = false;
	};

	extern thread_local blit_info t_blit;
	void note_blit_writeback(const blit_info& b, u64 readbacks, u64 wait_ns);
	std::string blit_text(); // empty before the first; the totals, then a line ("\n") for each of the 16 blits with the longest waits
	std::string readback_text(); // empty before the first readback; the totals, then a line ("\n") for each of the 24 places waited on longest

}
