#include "stdafx.h"
#include "VKGSRender.h"
#include "../Common/BufferUtils.h"
#include "../rsx_methods.h"
#include "vkutils/buffer_object.h"

#include <span>

#ifdef RPCS3_PLATFORM_PS5
#include "ps5/logging/ps5_log.h"
#include "ps5/memory/vm_ps5.h" // largest_free_direct_block
#include "ps5/platform/ps5_frameprof.h"
#include "ps5/memory/ps5_game_copy.h"
#include "ps5/video/ps5_rsx_fast.h"
#include "ps5/video/ps5_rsx_time.h"
#include "Emu/RSX/Common/unordered_map.hpp"

#include <algorithm>

#include <bit>
#include <cstring>
#include <immintrin.h>

namespace
{
	u64 g_ps5_frame = 1; // m70: counted at each flip (ps5_draw_caches_purge)

	// RPCS3-PS5 (m64), ps5.yml "RSX Fast Paths: indices": the index ring's converted index arrays, kept for the rest of the frame. Every draw
	// converts its index array (byte swap, primitive restart, min and max, quads and fans expanded) into the index ring, and inFamous's shadow
	// cascades draw the same meshes again with the same index arrays; a draw whose array is already converted reuses it.
	//
	// The ring is a ring: an entry stays valid only while no later allocation has come round over it. This file makes every allocation from
	// the index ring (ps5_index_alloc), so it counts a virtual position (bytes allocated plus the tail skipped at each wrap; its value modulo the
	// ring's size is the offset): an entry made at virtual position S is intact while the ring's end has not passed S + its size. A ring that
	// grew is a new buffer: everything is forgotten. The guest's bytes are checked against a fingerprint of four 8-byte samples, and the
	// cache is emptied at every flip, like RPCS3's own vertex cache.
	struct ps5_ring
	{
		VkBuffer buffer = VK_NULL_HANDLE;
		u64 virtual_end = 0; // the virtual position just past the last allocation
		u64 last_end = 0;    // its offset in the ring
		u64 size = 0;
		u64 frame_bytes = 0; // m70: allocated in this frame
		u64 frame_max = 0;   // m70: the most allocated in a frame lately (decaying by 1/64 a frame)
	};

	// m70 vkeep: whether a range of a ring written in an earlier frame may be used by a draw of this frame. The ring's allocator considers
	// such a range free as soon as the GPU has run that earlier frame, and hands it out again when its lap comes round to it; a draw recorded
	// now reads it only when the GPU runs this frame, later. So the range must stay clear of the allocations made until then: at least half a
	// ring, and four of the largest frames' worth, still to be allocated before the ring reaches it again. (Without this rule, entries kept
	// across frames were overwritten under the GPU: the artifacts seen with the first vkeep.)
	inline bool ps5_ring_range_safe(const ps5_ring& r, u64 virtual_start)
	{
		const u64 reuse_at = virtual_start + r.size; // where the ring overwrites the range
		const u64 headroom = reuse_at > r.virtual_end ? reuse_at - r.virtual_end : 0;
		return headroom >= r.size / 2 && headroom >= 4 * r.frame_max;
	}

	// RPCS3-PS5 (m71) "RSX Fast Paths: chain": what a cache entry learned about the draws after it. A mesh drawn several times in a frame
	// (once for each shadow cascade, say) is followed by a different draw each time, so an entry keeps a successor for each of its first four
	// uses in a frame (the fourth stands for the later ones too): its places in the table's dense values, which stay put until it is emptied.
	struct ps5_chain_link
	{
		u32 next[4] = {umax, umax, umax, umax};
		u32 frame = 0; // the frame (low bits of g_ps5_frame) its use count is of
		u32 uses = 0;  // its uses in that frame so far
	};

	// The chain through one table: the entry the last draw used (and which of its uses that was), and the one predicted for the next draw.
	struct ps5_chain_state
	{
		u32 last = umax;
		u32 last_use = 0;
		u32 pred = umax;
	};

	struct ps5_index_entry
	{
		const std::byte* data;
		u32 bytes;
		u32 key_bits;        // index type, primitive, restart enabled
		u32 restart_index;
		u32 min_index, max_index, index_count;
		VkDeviceSize offset;
		u64 virtual_start;
		u64 fingerprint;
		u64 frame = 0;         // m70: the frame it was stored in (g_ps5_frame)
		u64 hash = 0;          // m70 vkeep: a hash of all the guest's bytes, taken when it was converted
		u64 trusted_until = 0; // m70 vkeep: used from later frames without checking the hash again until this frame
		bool dynamic = false;  // m70 vkeep: found changed behind an unchanged fingerprint once: never used from an earlier frame again
		ps5_chain_link link;   // m71 chain
	};

	ps5_ring g_ps5_index_ring;

	// m70 vkeep: a hash of all of `bytes` (8 at a time, then the tail).
	u64 ps5_hash_bytes(const std::byte* p, u32 bytes)
	{
		u64 h = 0x9e3779b97f4a7c15ull ^ bytes;
		u32 i = 0;

		for (; i + 8 <= bytes; i += 8)
		{
			u64 w;
			std::memcpy(&w, p + i, 8);
			h = std::rotl((h ^ w) * 0xff51afd7ed558ccdull, 29);
		}

		if (i < bytes)
		{
			u64 w = 0;
			std::memcpy(&w, p + i, bytes - i);
			h = std::rotl((h ^ w) * 0xc4ceb9fe1a85ec53ull, 29);
		}

		return h ^ (h >> 31);
	}

	// m70 vkeep: frames an entry from an earlier frame is used without its full check (spread so that the checks do not come together).
	inline u64 ps5_trust_frames(u64 key)
	{
		return 16 + (key & 15);
	}
	rsx::unordered_map<u64, ps5_index_entry> g_ps5_index_cache;

	// RPCS3-PS5 (m71), ps5.yml "RSX Fast Paths: chain": the draws of a frame come in the same order frame after frame, but their entries lie
	// scattered over tables of many MiB, and each lookup waited for memory: at the inFamous rooftop (m70k, host profile ifH5) the index table's
	// probe took 2.9% of the RSX thread, the vertex table's 1.9%, and the guest bytes the vertex fingerprint reads 2.6%. Each entry now
	// remembers the entry the next draw used (ps5_chain_link, per use of it in a frame), and a draw that finds or stores its entry prefetches
	// the next one's, and the guest bytes its fingerprint will read: a draw ahead, about a microsecond. The next draw tries that entry before
	// the hash lookup. (One successor per entry, m71a, guessed 60% of the lookups at the rooftop: the cascades draw the same meshes in turn.)
	ps5_chain_state g_ps5_ix_chain;

	void ps5_index_cache_clear()
	{
		g_ps5_index_cache.clear();
		g_ps5_ix_chain = {};
	}

	// Whether `place` is one of the last entry's successors (the misses' measure: would looking at them all have found it).
	template <typename Map>
	bool ps5_chain_alt(const Map& map, const ps5_chain_state& st, usz place)
	{
		if (st.last >= map.size())
		{
			return false;
		}

		const ps5_chain_link& link = map.values()[st.last].second.link;
		return link.next[0] == place || link.next[1] == place || link.next[2] == place || link.next[3] == place;
	}

	// An entry's lines (the pair in the table's dense values: two or three lines, as it falls), prefetched.
	template <typename Pair>
	inline void ps5_prefetch_entry(const Pair& e)
	{
		const char* p = reinterpret_cast<const char*>(&e);
		_mm_prefetch(p, _MM_HINT_T0);
		_mm_prefetch(p + 64, _MM_HINT_T0);
		_mm_prefetch(p + sizeof(Pair) - 1, _MM_HINT_T0);
	}

	// A draw used (found or stored) the entry at `place` of `map`: the last draw's entry learns it (as the successor of the use it was then),
	// this use of it is counted, and the entry that followed this use of it last time is predicted for the next draw. m71d: two draws ahead.
	// The predicted entry was itself prefetched a draw ago (as the one after the one predicted then), so its fields can be read now without
	// waiting: `samples` prefetches the guest bytes its fingerprint will read, and the entry predicted to follow it gets its lines
	// prefetched for the next draw to read. (m71b read the predicted entry's fields as soon as it was named, and waited for them: the
	// prefetch after them held 0.6% of the RSX thread.)
	template <typename Map, typename Samples>
	void ps5_chain_step(Map& map, ps5_chain_state& st, u32 place, Samples&& samples)
	{
		const auto values = map.begin();
		const u32 size = static_cast<u32>(map.size());

		if (place >= size)
		{
			st = {};
			return;
		}

		if (st.last < size)
		{
			values[st.last].second.link.next[std::min<u32>(st.last_use, 3)] = place;
		}

		ps5_chain_link& link = values[place].second.link;
		const u32 frame = static_cast<u32>(g_ps5_frame);

		if (link.frame != frame)
		{
			link.frame = frame;
			link.uses = 0;
		}

		const u32 use = link.uses++;
		st.last = place;
		st.last_use = use;
		st.pred = link.next[std::min<u32>(use, 3)];

		if (st.pred < size)
		{
			const auto& next = values[st.pred];
			ps5_prefetch_entry(next);
			samples(next.second);

			// The draw after next: the successor of the use the next draw will make of its entry.
			const ps5_chain_link& next_link = next.second.link;
			const u32 next_use = next_link.frame == frame ? next_link.uses : 0;
			const u32 after = next_link.next[std::min<u32>(next_use, 3)];

			if (after < size)
			{
				ps5_prefetch_entry(values[after]);
			}
		}
	}

	// The fingerprint's four 8-byte samples (ps5_index_fingerprint) of a guest range, prefetched.
	inline void ps5_prefetch_samples(const std::byte* data, u32 bytes)
	{
		if (bytes >= 8)
		{
			const char* p = reinterpret_cast<const char*>(data);
			_mm_prefetch(p, _MM_HINT_T0);
			_mm_prefetch(p + (bytes / 3 & ~7u), _MM_HINT_T0);
			_mm_prefetch(p + (bytes / 3 * 2 & ~7u), _MM_HINT_T0);
			_mm_prefetch(p + bytes - 8, _MM_HINT_T0);
		}
	}

	// An indexed draw used (found or stored) the index entry at `place`: the last draw's entry learns it, and the entry this one was followed
	// by last time is prefetched with its guest bytes' samples.
	void ps5_chain_index(u32 place)
	{
		ps5_chain_step(g_ps5_index_cache, g_ps5_ix_chain, place, [](const ps5_index_entry& next)
		{
			ps5_prefetch_samples(next.data, next.bytes);
		});
	}

	// An allocation from a ring, counted in the ring's virtual position (written to `virtual_start`); `renewed` when the ring is a new one
	// (the first allocation, or the ring grew into a new buffer), whose earlier contents are gone.
	template <int Alignment>
	VkDeviceSize ps5_ring_alloc(ps5_ring& r, vk::data_heap& heap, usz size, u64* virtual_start, bool& renewed)
	{
		const VkDeviceSize offset = heap.alloc<Alignment>(size);
		const u64 aligned = utils::align(static_cast<u64>(size), static_cast<u64>(Alignment));
		renewed = heap.heap->value != r.buffer || heap.size() != r.size;

		if (renewed)
		{
			r = {heap.heap->value, 0, 0, heap.size()};
		}

		const u64 start = offset >= r.last_end ? r.virtual_end + (offset - r.last_end) : r.virtual_end + (r.size - r.last_end) + offset;
		r.frame_bytes += start + aligned - r.virtual_end;
		r.virtual_end = start + aligned;
		r.last_end = offset + aligned;

		if (virtual_start)
		{
			*virtual_start = start;
		}

		return offset;
	}

	// An allocation from the index ring.
	template <int Alignment>
	VkDeviceSize ps5_index_alloc(vk::data_heap& heap, usz size, u64* virtual_start = nullptr)
	{
		bool renewed = false;
		const VkDeviceSize offset = ps5_ring_alloc<Alignment>(g_ps5_index_ring, heap, size, virtual_start, renewed);

		if (renewed)
		{
			ps5_index_cache_clear();
		}

		return offset;
	}

	u64 ps5_index_fingerprint(const std::byte* data, u32 bytes)
	{
		if (bytes < 8)
		{
			u64 v = bytes;
			std::memcpy(&v, data, bytes);
			return v;
		}

		const auto at = [&](u32 offset) { u64 v; std::memcpy(&v, data + std::min(offset & ~7u, bytes - 8), 8); return v; };
		return at(0) ^ std::rotl(at(bytes / 3), 17) ^ std::rotl(at(bytes / 3 * 2), 31) ^ std::rotl(at(bytes - 8), 47) ^ bytes;
	}

	u64 ps5_index_key(const std::byte* data, u32 bytes)
	{
		return reinterpret_cast<uptr>(data) ^ (static_cast<u64>(bytes) << 44);
	}

	// RPCS3-PS5 (m67), ps5.yml "RSX Fast Paths: vcache": draws whose vertex arrays form two or more interleaved blocks, kept for the rest of
	// the frame like RPCS3's vertex cache keeps one-block draws. What a draw copies into the attribute ring is, block after block, the
	// block's vertex range: the cache key is a hash of every block's (address of the range, its bytes, the stride), a second hash with
	// another seed checks it, and a fingerprint of four 8-byte samples of the guest's bytes in every block tells a range rewritten since.
	// An entry holds while the attribute ring has not come round over it (its virtual position, as the index ring's above); every allocation
	// from the attribute ring is made here (ps5_attrib_alloc).
	struct ps5_vertex_entry
	{
		u64 check;
		u64 fingerprint;
		u32 offset;
		u32 length;
		u64 virtual_start;
		u64 frame = 0;         // m70: the frame it was stored in (g_ps5_frame)
		u64 trusted_until = 0; // m70 vkeep: used from later frames without comparing the guest's bytes again until this frame
		bool dynamic = false;  // m70 vkeep: found changed behind an unchanged fingerprint once: never used from an earlier frame again
		ps5_chain_link link;   // m71 chain
		u32 sample_start[2] = {}; // m71 chain: the guest ranges of the first two blocks (start address, bytes), whose fingerprint samples a
		u32 sample_bytes[2] = {}; // draw before this one prefetches
	};


	struct ps5_vertex_sig
	{
		u64 key = 0;
		u64 check = 0;
		u64 fingerprint = 0;
		u32 sample_start[2] = {}; // m71 chain: the first two blocks' guest ranges (for the entry's sample_start and sample_bytes)
		u32 sample_bytes[2] = {};
	};

	ps5_ring g_ps5_attrib_ring;
	rsx::unordered_map<u64, ps5_vertex_entry> g_ps5_vertex_cache;

	// ps5sx3-tod-rsx "RSX Fast Paths: vring": the frame (g_ps5_frame) whose first draw last asked whether the attribute ring should grow.
	u64 g_ps5_vring_frame = 0;

	// PS5SX3 (AI-assisted): the frame from which that check asks the kernel for memory again, 300 frames after it had too little.
	u64 g_ps5_vring_ask = 0;

	// m71 chain, for the vertex table.
	ps5_chain_state g_ps5_vx_chain;

	void ps5_vertex_cache_clear()
	{
		g_ps5_vertex_cache.clear();
		g_ps5_vx_chain = {};
	}

	void ps5_chain_vertex(u32 place)
	{
		ps5_chain_step(g_ps5_vertex_cache, g_ps5_vx_chain, place, [](const ps5_vertex_entry& next)
		{
			for (u32 i = 0; i < 2; i++)
			{
				if (next.sample_bytes[i])
				{
					ps5_prefetch_samples(vm::_ptr<const std::byte>(next.sample_start[i]), next.sample_bytes[i]);
				}
			}
		});
	}

	// "RSX Fast Paths: vstats" (a measurement): this frame's copies by key (with their fingerprints), the frame before's, and this frame's
	// one-block copies by array (start address and stride) with the vertex ranges copied.
	rsx::unordered_map<u64, u64> g_ps5_vs_this, g_ps5_vs_prev;
	rsx::unordered_map<u64, std::vector<std::pair<u32, u32>>> g_ps5_vs_ranges;

	template <int Alignment>
	VkDeviceSize ps5_attrib_alloc(vk::data_heap& heap, usz size, u64* virtual_start = nullptr)
	{
		bool renewed = false;
		const VkDeviceSize offset = ps5_ring_alloc<Alignment>(g_ps5_attrib_ring, heap, size, virtual_start, renewed);

		if (renewed)
		{
			ps5_vertex_cache_clear();
		}

		return offset;
	}

	inline u64 ps5_mix(u64 h, u64 v)
	{
		// splitmix64's finaliser over the running hash and the next value
		u64 x = h ^ (v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2));
		x ^= x >> 30;
		x *= 0xbf58476d1ce4e5b9ull;
		x ^= x >> 27;
		x *= 0x94d049bb133111ebull;
		x ^= x >> 31;
		return x;
	}

	ps5_vertex_sig ps5_vertex_signature(const rsx::vertex_input_layout& layout, u32 vertex_base, u32 vertex_count)
	{
		ps5_vertex_sig sig{0x243f6a8885a308d3ull, 0x13198a2e03707344ull, 0xa4093822299f31d0ull};
		u32 n = 0;

		for (rsx::interleaved_range_info* block : layout.interleaved_blocks)
		{
			// The range write_vertex_data_to_memory copies (calculate_required_range keeps its answer in the block for that call).
			const auto range = block->calculate_required_range(vertex_base, vertex_count);
			const u32 start = block->real_offset_address + range.first * block->attribute_stride;
			const u32 bytes = range.second * block->attribute_stride;
			const u64 where = (static_cast<u64>(start) << 32) | bytes;

			if (n < 2)
			{
				sig.sample_start[n] = start;
				sig.sample_bytes[n] = bytes;
				n++;
			}

			sig.key = ps5_mix(ps5_mix(sig.key, where), block->attribute_stride);
			sig.check = ps5_mix(ps5_mix(sig.check, where ^ 0x452821e638d01377ull), block->attribute_stride);

			if (bytes && !vm::check_addr(start, vm::page_readable, bytes)) [[unlikely]]
			{
				// PS5SX3: it ends outside the game's memory (ps5_game_copy.h): no samples; a value of its own, so that it is always copied. (AI-assisted)
				static u64 s_unreadable = 0;
				sig.fingerprint = ps5_mix(sig.fingerprint, ++s_unreadable);
				continue;
			}

			sig.fingerprint = ps5_mix(sig.fingerprint, bytes ? ps5_index_fingerprint(vm::_ptr<const std::byte>(start), bytes) : 0);
		}

		return sig;
	}

	// PS5SX3: the bytes that a draw's vertex arrays take (calculate_interleaved_memory_requirements in 64 bits: a random index array's sum can
	// come round to a small number, and each array is copied in full). (AI-assisted)
	u64 ps5_vertex_bytes(const rsx::vertex_input_layout& layout, u32 vertex_base, u32 vertex_count)
	{
		u64 bytes = 0;

		if (rsx::method_registers.current_draw_clause.command != rsx::draw_command::inlined_array)
		{
			for (rsx::interleaved_range_info* block : layout.interleaved_blocks)
			{
				bytes += u64{block->calculate_required_range(vertex_base, vertex_count).second} * block->attribute_stride;
			}
		}

		return bytes;
	}

	// vstats: what a copy that no cache saved could have been spared. `key` and `fingerprint` name the copy (for a one-block draw: its range's
	// address and bytes); `array` (one-block draws only, else 0) is the block's start address and stride, and [first, end) its vertex range.
	void ps5_vstats_copy(u64 key, u64 fingerprint, u32 bytes, u64 array, u32 first, u32 end)
	{
		auto& c = ps5::rsxfast::stats();
		c.vs_copies++;
		c.vs_bytes += bytes;

		if (const auto found = g_ps5_vs_prev.find(key); found != g_ps5_vs_prev.end() && found->second == fingerprint)
		{
			c.vs_prev_frame++;
			c.vs_prev_frame_bytes += bytes;
		}

		g_ps5_vs_this[key] = fingerprint;

		if (array)
		{
			// The last 256 ranges copied from this array (a bound on the cost: one array can feed thousands of draws a frame).
			auto& ranges = g_ps5_vs_ranges[array];
			const usz from = ranges.size() > 256 ? ranges.size() - 256 : 0;

			for (usz i = ranges.size(); i-- > from;)
			{
				if (ranges[i].first <= first && end <= ranges[i].second)
				{
					c.vs_inside++;
					c.vs_inside_bytes += bytes;
					break;
				}
			}

			ranges.emplace_back(first, end);
		}
	}
}

// The frame ended (VKPresent.cpp, beside the vertex cache's purge): m64's index arrays and m67's several-block vertex draws are kept for one
// frame; vstats' record of this frame's copies becomes the frame before's.
void ps5_draw_caches_purge()
{
	g_ps5_frame++;

	for (ps5_ring* r : {&g_ps5_index_ring, &g_ps5_attrib_ring})
	{
		r->frame_max = std::max(r->frame_bytes, r->frame_max - r->frame_max / 64);
		r->frame_bytes = 0;
	}

	// m70 "RSX Fast Paths: vkeep": kept across frames (their entries check the rings' positions and the guest's bytes), emptied past 2^18.
	if (!ps5::rsxfast::on(ps5::rsxfast::vkeep) || g_ps5_index_cache.size() > (1u << 18))
	{
		ps5_index_cache_clear();
	}

	if (!ps5::rsxfast::on(ps5::rsxfast::vkeep) || g_ps5_vertex_cache.size() > (1u << 18))
	{
		ps5_vertex_cache_clear();
	}

	if (!g_ps5_vs_this.empty() || !g_ps5_vs_prev.empty())
	{
		g_ps5_vs_prev.swap(g_ps5_vs_this);
		g_ps5_vs_this.clear();
		g_ps5_vs_ranges.clear();
	}
}

// A renderer was made (VKGSRender's constructor, with its new rings): nothing from an earlier game's renderer is valid, even if a new
// ring's buffer handle happens to be the old one's.
void ps5_draw_caches_reset()
{
	ps5_index_cache_clear();
	g_ps5_index_ring = {};
	ps5_vertex_cache_clear();
	g_ps5_attrib_ring = {};
	g_ps5_vring_frame = 0;
	g_ps5_vring_ask = 0;
	g_ps5_vs_this.clear();
	g_ps5_vs_prev.clear();
	g_ps5_vs_ranges.clear();
}

// ps5sx3-tod-rsx "RSX Fast Paths: vring" (ps5/video/ps5_rsx_fast.h): at a frame's first draw (with vkeep on), the attribute ring grown to
// ps5::rsxfast::vring_target of its largest frame lately. The frames in flight forget the old ring's position: their record (heap_snapshot)
// would be applied to the new ring when they end and mark its newest data free. The vertex arrays' view then covers the whole ring.
void VKGSRender::ps5_vring_check()
{
	g_ps5_vring_frame = g_ps5_frame;

	if (!ps5::rsxfast::on(ps5::rsxfast::vkeep) || !g_ps5_attrib_ring.frame_max || g_ps5_attrib_ring.buffer != m_attrib_ring_info.heap->value)
	{
		return;
	}

	const u64 have = m_attrib_ring_info.size();
	const u64 want = ps5::rsxfast::vring_target(g_ps5_attrib_ring.frame_max, have);

	if (!want || g_ps5_frame < g_ps5_vring_ask)
	{
		return;
	}

	if (!ps5::rsxfast::vring_may_grow(have, want, ps5::mem::largest_free_direct_block()))
	{
		g_ps5_vring_ask = g_ps5_frame + 300;
		return;
	}

	if (!m_attrib_ring_info.ps5_grow_to(want))
	{
		return;
	}

	for (auto& ctx : m_frame_context_storage)
	{
		ctx.heap_snapshot.erase(&m_attrib_ring_info);
	}

	m_aux_frame_context.heap_snapshot.erase(&m_attrib_ring_info);

	const auto& limits = m_device->gpu().get_limits();
	m_texbuffer_view_size = static_cast<u32>(std::min<u64>(limits.maxTexelBufferElements, m_attrib_ring_info.size()));

	auto& c = ps5::rsxfast::stats();
	c.vring_grows++;
	c.vring_bytes = m_attrib_ring_info.size();
	c.vring_view_bytes = m_texbuffer_view_size;
	ps5::log::info("RSX", "vring: the attribute ring grown from %llu to %llu MiB (largest frame lately %llu KiB), its texel view %u MiB (device limit %u elements)",
		static_cast<unsigned long long>(have >> 20), static_cast<unsigned long long>(m_attrib_ring_info.size() >> 20),
		static_cast<unsigned long long>(g_ps5_attrib_ring.frame_max >> 10), m_texbuffer_view_size >> 20, limits.maxTexelBufferElements);
}

// PS5SX3 (AI-assisted), VKGSRender.h
void VKGSRender::ps5_attrib_ring_room(usz bytes)
{
	if (m_attrib_ring_info.ps5_has_room(bytes)) [[likely]]
	{
		return;
	}

	const u64 have = m_attrib_ring_info.size();
	const u64 want = utils::align<u64>(have + bytes, 64ull << 20); // vk::data_heap::grow
	const u64 largest = ps5::mem::largest_free_direct_block();

	if (bytes > have / 2 || ps5::rsxfast::vring_may_grow(have, want, largest) || vk::is_uninterruptible())
	{
		return; // the allocation makes it grow
	}

	// The wait that a growth without memory ends in anyway (on_vram_exhausted): everything recorded has run and every frame in flight has ended,
	// so nothing reads the ring any more, and no frame's record of its position is still to be applied.
	const u64 start_us = get_system_time();
	flush_command_queue(true, true);
	m_attrib_ring_info.reset_allocation_stats();

	// What was copied so far can be overwritten from here on: no later draw may use it.
	ps5_vertex_cache_clear();
	m_vertex_cache->purge();

	auto& c = ps5::rsxfast::stats();
	const u64 waited_us = get_system_time() - start_us;
	c.vring_waits++;
	c.vring_wait_us += waited_us;

	if (c.vring_waits <= 20)
	{
		ps5::log::info("RSX", "data heap 'attrib buffer': all %llu MiB in use and the console's largest free block has %llu MiB; waited %.1f ms for the GPU instead of growing to %llu MiB",
			static_cast<unsigned long long>(have >> 20), static_cast<unsigned long long>(largest >> 20), waited_us / 1000., static_cast<unsigned long long>(want >> 20));
	}
}
#endif

namespace vk
{
	std::pair<VkPrimitiveTopology, bool> get_appropriate_topology(rsx::primitive_type mode)
	{
		switch (mode)
		{
		case rsx::primitive_type::lines:
			return { VK_PRIMITIVE_TOPOLOGY_LINE_LIST, false };
		case rsx::primitive_type::line_loop:
			return { VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, true };
		case rsx::primitive_type::line_strip:
			return { VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, false };
		case rsx::primitive_type::points:
			return { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, false };
		case rsx::primitive_type::triangles:
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false };
		case rsx::primitive_type::triangle_strip:
		case rsx::primitive_type::quad_strip:
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, false };
		case rsx::primitive_type::triangle_fan:
#ifndef __APPLE__
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, false };
#endif
		case rsx::primitive_type::quads:
		case rsx::primitive_type::polygon:
			return { VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, true };
		default:
			fmt::throw_exception("Unsupported primitive topology 0x%x", static_cast<u8>(mode));
		}
	}

	bool is_primitive_native(rsx::primitive_type mode)
	{
		return !get_appropriate_topology(mode).second;
	}

	VkIndexType get_index_type(rsx::index_array_type type)
	{
		switch (type)
		{
		case rsx::index_array_type::u32:
			return VK_INDEX_TYPE_UINT32;
		case rsx::index_array_type::u16:
			return VK_INDEX_TYPE_UINT16;
		}
		fmt::throw_exception("Invalid index array type (%u)", static_cast<u8>(type));
	}
}

namespace
{
	std::tuple<u32, std::tuple<VkDeviceSize, VkIndexType>> generate_emulating_index_buffer(
		const rsx::draw_clause& clause, u32 vertex_count,
		vk::data_heap& m_index_buffer_ring_info)
	{
		u32 index_count = get_index_count(clause.primitive, vertex_count);
		const u32 index_size = get_emulated_index_size(vertex_count);
		u32 upload_size = index_count * index_size;

#ifdef RPCS3_PLATFORM_PS5
		VkDeviceSize offset_in_index_buffer = ps5_index_alloc<256>(m_index_buffer_ring_info, upload_size); // m64: every index ring allocation is counted
#else
		VkDeviceSize offset_in_index_buffer = m_index_buffer_ring_info.alloc<256>(upload_size);
#endif
		void* buf = m_index_buffer_ring_info.map(offset_in_index_buffer, upload_size);

		g_fxo->get<rsx::dma_manager>().emulate_as_indexed(buf, clause.primitive, vertex_count);

		m_index_buffer_ring_info.unmap();
		return std::make_tuple(
			index_count, std::make_tuple(offset_in_index_buffer, index_size == sizeof(u32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16));
	}

	struct vertex_input_state
	{
		VkPrimitiveTopology native_primitive_type;
		bool index_rebase;
		u32 min_index;
		u32 max_index;
		u32 vertex_draw_count;
		u32 vertex_index_offset;
		std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;
	};

	struct draw_command_visitor
	{
		draw_command_visitor(vk::data_heap& index_buffer_ring_info, rsx::vertex_input_layout& layout)
			: m_index_buffer_ring_info(index_buffer_ring_info)
			, m_vertex_layout(layout)
		{
		}

		vertex_input_state operator()(const rsx::draw_array_command& /*command*/)
		{
			const auto [prims, primitives_emulated] = vk::get_appropriate_topology(rsx::method_registers.current_draw_clause.primitive);
			const u32 vertex_count = rsx::method_registers.current_draw_clause.get_elements_count();
			const u32 min_index = rsx::method_registers.current_draw_clause.min_index();
			const u32 max_index = (min_index + vertex_count) - 1;

			if (primitives_emulated)
			{
				u32 index_count;
				std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;

				std::tie(index_count, index_info) =
					generate_emulating_index_buffer(rsx::method_registers.current_draw_clause,
						vertex_count, m_index_buffer_ring_info);

				return{ prims, false, min_index, max_index, index_count, 0, index_info };
			}

			return{ prims, false, min_index, max_index, vertex_count, 0, {} };
		}

		vertex_input_state operator()(const rsx::draw_indexed_array_command& command)
		{
			const auto primitive = rsx::method_registers.current_draw_clause.primitive;
			const auto [prims, primitives_emulated] = vk::get_appropriate_topology(primitive);
			const bool emulate_restart = rsx::method_registers.restart_index_enabled() && vk::emulate_primitive_restart(primitive);

			rsx::index_array_type index_type = rsx::method_registers.current_draw_clause.is_immediate_draw ?
				rsx::index_array_type::u32 :
				rsx::method_registers.index_type();

			u32 type_size = get_index_type_size(index_type);

			u32 index_count = rsx::method_registers.current_draw_clause.get_elements_count();
			if (primitives_emulated)
				index_count = get_index_count(primitive, index_count);
			u32 upload_size = index_count * type_size;

			if (emulate_restart) upload_size *= 2;

#ifdef RPCS3_PLATFORM_PS5
			// m64 "RSX Fast Paths: indices": this array converted earlier in the frame, still intact in the ring.
			// Only arrays in guest memory (an immediate draw's indices, or array elements pushed beside DRAW_INDEX_ARRAY, live in a buffer
			// of RPCS3's that is reused).
			const uptr ps5_ptr = reinterpret_cast<uptr>(command.raw_index_buffer.data());
			const bool ps5_cache = ps5::rsxfast::on(ps5::rsxfast::indices) && !rsx::method_registers.current_draw_clause.is_immediate_draw &&
				!command.raw_index_buffer.empty() && ps5_ptr >= reinterpret_cast<uptr>(vm::g_base_addr) &&
				ps5_ptr - reinterpret_cast<uptr>(vm::g_base_addr) < 0x1'0000'0000ull;
			const u32 ps5_key_bits = static_cast<u32>(index_type) | (static_cast<u32>(rsx::method_registers.current_draw_clause.primitive) << 8) |
				(rsx::method_registers.restart_index_enabled() ? 1u << 16 : 0u);
			const u32 ps5_bytes = ::size32(command.raw_index_buffer);
			u64 ps5_fingerprint = 0;
			bool ps5_dynamic = false; // m70 vkeep: the array was found changed behind its fingerprint before
			const bool ps5_chain = ps5::rsxfast::on(ps5::rsxfast::chain);

			if (ps5_cache)
			{
				ps5_fingerprint = ps5_index_fingerprint(command.raw_index_buffer.data(), ps5_bytes);
				const u64 ps5_key = ps5_index_key(command.raw_index_buffer.data(), ps5_bytes);
				auto found = g_ps5_index_cache.end();

				// m71 chain: the entry the draw before predicted (and prefetched) is tried before the hash lookup.
				if (ps5_chain && g_ps5_ix_chain.pred < g_ps5_index_cache.size() && g_ps5_index_cache.begin()[g_ps5_ix_chain.pred].first == ps5_key)
				{
					found = g_ps5_index_cache.begin() + g_ps5_ix_chain.pred;
					ps5::rsxfast::stats().ix_chain_hit++;
				}
				else
				{
					found = g_ps5_index_cache.find(ps5_key);

					if (ps5_chain)
					{
						ps5::rsxfast::stats().ix_chain_miss++;
						ps5::rsxfast::stats().ix_chain_alt += found != g_ps5_index_cache.end() && ps5_chain_alt(g_ps5_index_cache, g_ps5_ix_chain, found - g_ps5_index_cache.begin()) ? 1 : 0;
					}
				}

				if (found != g_ps5_index_cache.end())
				{
					ps5_index_entry& e = found->second;
					ps5_dynamic = e.dynamic;

					if (e.data == command.raw_index_buffer.data() && e.bytes == ps5_bytes && e.key_bits == ps5_key_bits &&
						e.restart_index == rsx::method_registers.restart_index() && e.fingerprint == ps5_fingerprint &&
						g_ps5_index_ring.buffer == m_index_buffer_ring_info.heap->value && g_ps5_index_ring.virtual_end <= e.virtual_start + g_ps5_index_ring.size)
					{
						bool usable = true;

						if (e.frame != g_ps5_frame)
						{
							// m70 vkeep: an array converted in an earlier frame: its guest bytes checked in full (a hash) now and then.
							ps5::rsxfast::stats().ik_old_hits++;

							if (e.dynamic || !ps5_ring_range_safe(g_ps5_index_ring, e.virtual_start))
							{
								usable = false;
							}
							else if (g_ps5_frame > e.trusted_until)
							{
								if (ps5_hash_bytes(command.raw_index_buffer.data(), ps5_bytes) == e.hash)
								{
									e.trusted_until = g_ps5_frame + ps5_trust_frames(e.offset);
								}
								else
								{
									usable = false;
									ps5_dynamic = true;
									ps5::rsxfast::stats().ik_stale++;
								}
							}
						}

						if (usable)
						{
							ps5::rsxfast::stats().indices_hit++;

							if (ps5_chain)
							{
								ps5_chain_index(static_cast<u32>(found - g_ps5_index_cache.begin()));
							}

							const std::optional<std::tuple<VkDeviceSize, VkIndexType>> cached = std::make_tuple(e.offset, vk::get_index_type(index_type));
							return {prims, true, e.min_index, e.max_index, e.index_count, rsx::method_registers.vertex_data_base_index(), cached};
						}
					}

					ps5::rsxfast::stats().indices_stale++;
				}
			}

			u64 ps5_virtual_start = 0;
			VkDeviceSize offset_in_index_buffer = ps5_index_alloc<64>(m_index_buffer_ring_info, upload_size, &ps5_virtual_start);
#else
			VkDeviceSize offset_in_index_buffer = m_index_buffer_ring_info.alloc<64>(upload_size);
#endif
			void* buf = m_index_buffer_ring_info.map(offset_in_index_buffer, upload_size);

			std::span<std::byte> dst;
			stx::single_ptr<std::byte[]> tmp;
			if (emulate_restart)
			{
				tmp = stx::make_single<std::byte[], false, 64>(upload_size);
				dst = std::span<std::byte>(tmp.get(), upload_size);
			}
			else
			{
				dst = std::span<std::byte>(static_cast<std::byte*>(buf), upload_size);
			}

			/**
			* Upload index (and expands it if primitive type is not natively supported).
			*/
			u32 min_index, max_index;
			std::tie(min_index, max_index, index_count) = write_index_array_data_to_buffer(
				dst,
				command.raw_index_buffer, index_type,
				rsx::method_registers.current_draw_clause.primitive,
				rsx::method_registers.restart_index_enabled(),
				rsx::method_registers.restart_index(),
				[](auto prim) { return !vk::is_primitive_native(prim); });

			if (min_index > max_index ||
				(min_index == max_index && primitive != rsx::primitive_type::points))
			{
				// empty set, do not draw
				m_index_buffer_ring_info.unmap();
				return{ prims, false, 0, 0, 0, 0, {} };
			}

			if (emulate_restart)
			{
				if (index_type == rsx::index_array_type::u16)
				{
					index_count = rsx::remove_restart_index(static_cast<u16*>(buf), reinterpret_cast<u16*>(tmp.get()), index_count, u16{umax});
				}
				else
				{
					index_count = rsx::remove_restart_index(static_cast<u32*>(buf), reinterpret_cast<u32*>(tmp.get()), index_count, u32{umax});
				}
			}

			m_index_buffer_ring_info.unmap();

#ifdef RPCS3_PLATFORM_PS5
			if (ps5_cache)
			{
				const ps5_index_entry entry{command.raw_index_buffer.data(), ps5_bytes, ps5_key_bits,
					rsx::method_registers.restart_index(), min_index, max_index, index_count, offset_in_index_buffer, ps5_virtual_start, ps5_fingerprint, g_ps5_frame,
					ps5::rsxfast::on(ps5::rsxfast::vkeep) && !ps5_dynamic ? ps5_hash_bytes(command.raw_index_buffer.data(), ps5_bytes) : 0, 0, ps5_dynamic};
				const auto [stored, added] = g_ps5_index_cache.try_emplace(ps5_index_key(command.raw_index_buffer.data(), ps5_bytes), entry);

				if (!added)
				{
					const ps5_chain_link link = stored->second.link; // m71 chain: what followed it is still what follows it
					stored->second = entry;
					stored->second.link = link;
				}

				ps5::rsxfast::stats().indices_stored++;

				if (ps5_chain)
				{
					ps5_chain_index(static_cast<u32>(stored - g_ps5_index_cache.begin()));
				}
			}
#endif

			std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info =
				std::make_tuple(offset_in_index_buffer, vk::get_index_type(index_type));

			const auto index_offset = rsx::method_registers.vertex_data_base_index();
			return {prims, true, min_index, max_index, index_count, index_offset, index_info};
		}

		vertex_input_state operator()(const rsx::draw_inlined_array& /*command*/)
		{
			auto &draw_clause = rsx::method_registers.current_draw_clause;
			const auto [prims, primitives_emulated] = vk::get_appropriate_topology(draw_clause.primitive);

			const auto stream_length = rsx::method_registers.current_draw_clause.inline_vertex_array.size();
			const u32 vertex_count = u32(stream_length * sizeof(u32)) / m_vertex_layout.interleaved_blocks[0]->attribute_stride;

			if (!primitives_emulated)
			{
				return{ prims, false, 0, vertex_count - 1, vertex_count, 0, {} };
			}

			u32 index_count;
			std::optional<std::tuple<VkDeviceSize, VkIndexType>> index_info;
			std::tie(index_count, index_info) = generate_emulating_index_buffer(draw_clause, vertex_count, m_index_buffer_ring_info);
			return{ prims, false, 0, vertex_count - 1, index_count, 0, index_info };
		}

	private:
		vk::data_heap& m_index_buffer_ring_info;
		rsx::vertex_input_layout& m_vertex_layout;
	};
}

vk::vertex_upload_info VKGSRender::upload_vertex_data()
{
#ifdef RPCS3_PLATFORM_PS5
	const ps5::rsxtime::vertex_scope ps5_time;

	// ps5sx3-tod-rsx "RSX Fast Paths: vring": once a frame, at its first draw.
	if (g_ps5_vring_frame != g_ps5_frame && ps5::rsxfast::on(ps5::rsxfast::vring)) [[unlikely]]
	{
		ps5_vring_check();
	}
#endif

	draw_command_visitor visitor(m_index_buffer_ring_info, m_vertex_layout);
	auto result = std::visit(visitor, m_draw_processor.get_draw_command(rsx::method_registers));

	const u32 vertex_count = (result.max_index - result.min_index) + 1;
	u32 vertex_base = result.min_index;
	u32 index_base = 0;

	if (result.index_rebase)
	{
		vertex_base = rsx::get_index_from_base(vertex_base, rsx::method_registers.vertex_data_base_index());
		index_base = result.min_index;
	}

#ifdef RPCS3_PLATFORM_PS5
	// PS5SX3: an index array with random contents can ask for more vertices than the PS3 has memory: BlackSite, 2,748 MiB, copied into a ring of
	// 1,024 MiB until a page fault ended the game. Such a draw is left out, as one without vertices is. (AI-assisted)
	if (const u64 bytes = ps5_vertex_bytes(m_vertex_layout, vertex_base, vertex_count); bytes > 512ull << 20) [[unlikely]]
	{
		static u32 s_count = 0;

		if (const u32 n = s_count++; ps5::mem::worth_a_line(n))
		{
			ps5::log::info("RSX", "a draw of %u vertices (from %u on) would take %llu MiB of vertex data, more than the PS3 has: it is left out (%u such draws so far)",
				vertex_count, vertex_base, static_cast<unsigned long long>(bytes >> 20), n + 1);
		}

		return {};
	}
#endif

	//Do actual vertex upload
	auto required = calculate_memory_requirements(m_vertex_layout, vertex_base, vertex_count);
#ifdef RPCS3_PLATFORM_PS5
	ps5_attrib_ring_room(usz{required.first} + required.second + 512); // both allocations below, each aligned to 256 bytes
#endif
	u32 persistent_range_base = -1, volatile_range_base = -1;
	usz persistent_offset = -1, volatile_offset = -1;

	if (required.first > 0)
	{
		//Check if cacheable
		//Only data in the 'persistent' block may be cached
		//TODO: make vertex cache keep local data beyond frame boundaries and hook notify command
		bool in_cache = false;
		bool to_store = false;
		u32  storage_address = -1;
#ifdef RPCS3_PLATFORM_PS5
		// m67: the copies counted; "RSX Fast Paths: vcache" keeps several-block draws; "vstats" measures what other caches could save.
		auto& ps5_stats = ps5::rsxfast::stats();
		const bool ps5_vstats = ps5::rsxfast::on(ps5::rsxfast::vstats);
		const bool ps5_several = m_vertex_layout.interleaved_blocks.size() > 1 &&
			rsx::method_registers.current_draw_clause.command != rsx::draw_command::inlined_array;
		bool ps5_keep = false;
		bool ps5_dynamic = false; // m70 vkeep: these vertices were found changed behind their fingerprint before
		ps5_vertex_sig ps5_sig{};
#endif

		m_frame_stats.vertex_cache_request_count++;

#ifdef RPCS3_PLATFORM_PS5
		// m70 "RSX Fast Paths: vkeep": one-block draws go to the vcache table (kept across frames) instead of RPCS3's cache.
		const bool ps5_vkeep = ps5::rsxfast::on(ps5::rsxfast::vkeep);
		const bool ps5_vchain = ps5::rsxfast::on(ps5::rsxfast::chain); // m71
		const bool ps5_single = m_vertex_layout.interleaved_blocks.size() == 1 &&
			rsx::method_registers.current_draw_clause.command != rsx::draw_command::inlined_array;

		if (ps5_single && !ps5_vkeep)
#else
		if (m_vertex_layout.interleaved_blocks.size() == 1 &&
			rsx::method_registers.current_draw_clause.command != rsx::draw_command::inlined_array)
#endif
		{
			const auto data_offset = (vertex_base * m_vertex_layout.interleaved_blocks[0]->attribute_stride);
			storage_address = m_vertex_layout.interleaved_blocks[0]->real_offset_address + data_offset;

			if (auto cached = m_vertex_cache->find_vertex_range(storage_address, required.first))
			{
				ensure(cached->local_address == storage_address);

				in_cache = true;
				persistent_range_base = cached->offset_in_heap;
			}
			else
			{
				to_store = true;
			}

#ifdef RPCS3_PLATFORM_PS5
			ps5_stats.vtx_single++;
			ps5_stats.vtx_single_hit += in_cache ? 1 : 0;
#endif
		}
#ifdef RPCS3_PLATFORM_PS5
		else if (ps5_several || ps5_single)
		{
			// Several blocks (the vcache path), or one block with vkeep (vkeep keeps both kinds, across frames).
			(ps5_several ? ps5_stats.vtx_multi : ps5_stats.vtx_single)++;
			ps5_keep = ps5_vkeep || ps5::rsxfast::on(ps5::rsxfast::vcache);

			if (ps5_keep || ps5_vstats)
			{
				ps5_sig = ps5_vertex_signature(m_vertex_layout, vertex_base, vertex_count);
			}

			if (ps5_keep)
			{
				auto found = g_ps5_vertex_cache.end();

				// m71 chain: the entry the draw before predicted (and prefetched) is tried before the hash lookup.
				if (ps5_vchain && g_ps5_vx_chain.pred < g_ps5_vertex_cache.size() && g_ps5_vertex_cache.begin()[g_ps5_vx_chain.pred].first == ps5_sig.key)
				{
					found = g_ps5_vertex_cache.begin() + g_ps5_vx_chain.pred;
					ps5_stats.vx_chain_hit++;
				}
				else
				{
					found = g_ps5_vertex_cache.find(ps5_sig.key);

					if (ps5_vchain)
					{
						ps5_stats.vx_chain_miss++;
						ps5_stats.vx_chain_alt += found != g_ps5_vertex_cache.end() && ps5_chain_alt(g_ps5_vertex_cache, g_ps5_vx_chain, found - g_ps5_vertex_cache.begin()) ? 1 : 0;
					}
				}

				if (found != g_ps5_vertex_cache.end())
				{
					ps5_vertex_entry& e = found->second;
					ps5_dynamic = e.dynamic;

					if (e.check == ps5_sig.check && e.fingerprint == ps5_sig.fingerprint && e.length == required.first &&
						g_ps5_attrib_ring.buffer == m_attrib_ring_info.heap->value && g_ps5_attrib_ring.virtual_end <= e.virtual_start + g_ps5_attrib_ring.size)
					{
						in_cache = true;

						if (e.frame != g_ps5_frame && e.dynamic)
						{
							// Changed behind its fingerprint before: copied again in every new frame.
							in_cache = false;
							ps5_stats.vk_dynamic++;
						}
						else if (e.frame != g_ps5_frame && !ps5_ring_range_safe(g_ps5_attrib_ring, e.virtual_start))
						{
							// Too close to the ring's coming round for a draw the GPU runs later: copied again (into a fresh range).
							in_cache = false;
							ps5_stats.vk_aged++;
						}
						else if (e.frame != g_ps5_frame)
						{
							ps5_stats.vk_old_hits++;
							ps5_stats.vk_old_bytes += e.length;

							// All the guest's bytes against the ring's copy (block after block, as write_vertex_data_to_memory lays them out): every
							// time with vkcheck, else the first time and then once every 16 to 31 frames.
							if (ps5::rsxfast::on(ps5::rsxfast::vkcheck) || g_ps5_frame > e.trusted_until)
							{
								ps5_stats.vk_checked++;
								const char* ring = static_cast<const char*>(m_attrib_ring_info.map(e.offset, e.length));
								u32 pos = 0;

								for (rsx::interleaved_range_info* block : m_vertex_layout.interleaved_blocks)
								{
									const auto range = block->calculate_required_range(vertex_base, vertex_count);
									const u32 bytes = range.second * block->attribute_stride;

									if (pos + bytes > e.length || std::memcmp(ring + pos, vm::_ptr<const char>(block->real_offset_address + range.first * block->attribute_stride), bytes) != 0)
									{
										in_cache = false;
										break;
									}

									pos += bytes;
								}

								m_attrib_ring_info.unmap();

								if (!in_cache)
								{
									ps5_stats.vk_stale++;
									ps5_dynamic = true;
								}
								else
								{
									e.trusted_until = g_ps5_frame + ps5_trust_frames(ps5_sig.key);
								}
							}
						}

						if (in_cache)
						{
							persistent_range_base = e.offset;
							(ps5_several ? ps5_stats.vtx_multi_hit : ps5_stats.vtx_single_hit)++;

							if (ps5_vchain)
							{
								ps5_chain_vertex(static_cast<u32>(found - g_ps5_vertex_cache.begin()));
							}
						}
					}
					else
					{
						ps5_stats.vtx_multi_stale++;
					}
				}
			}
		}
		else
		{
			ps5_stats.vtx_other++;
		}
#endif

		if (!in_cache)
		{
			m_frame_stats.vertex_cache_miss_count++;

#ifdef RPCS3_PLATFORM_PS5
			u64 ps5_virtual_start = 0;
			persistent_offset = static_cast<u32>(ps5_attrib_alloc<256>(m_attrib_ring_info, required.first, &ps5_virtual_start));
#else
			persistent_offset = static_cast<u32>(m_attrib_ring_info.alloc<256>(required.first));
#endif
			persistent_range_base = static_cast<u32>(persistent_offset);

			if (to_store)
			{
				//store ref in vertex cache
				m_vertex_cache->store_range(storage_address, required.first, static_cast<u32>(persistent_offset));
			}

#ifdef RPCS3_PLATFORM_PS5
			ps5_stats.vtx_bytes += required.first;

			if (ps5_keep)
			{
				ps5_vertex_entry entry{ps5_sig.check, ps5_sig.fingerprint, static_cast<u32>(persistent_offset), required.first,
					ps5_virtual_start, g_ps5_frame, 0, ps5_dynamic};

				for (u32 i = 0; i < 2; i++)
				{
					entry.sample_start[i] = ps5_sig.sample_start[i];
					entry.sample_bytes[i] = ps5_sig.sample_bytes[i];
				}

				const auto [stored, added] = g_ps5_vertex_cache.try_emplace(ps5_sig.key, entry);

				if (!added)
				{
					entry.link = stored->second.link; // m71 chain: what followed it is still what follows it
					stored->second = entry;
				}

				if (ps5_vchain)
				{
					ps5_chain_vertex(static_cast<u32>(stored - g_ps5_vertex_cache.begin()));
				}
			}

			if (ps5_vstats && to_store)
			{
				rsx::interleaved_range_info* block = m_vertex_layout.interleaved_blocks[0];
				const u32 stride = block->attribute_stride;
				const auto range = block->calculate_required_range(vertex_base, vertex_count);
				const u32 start = block->real_offset_address + range.first * stride;
				ps5_vstats_copy((static_cast<u64>(start) << 32) | required.first, ps5_index_fingerprint(vm::_ptr<const std::byte>(start), required.first),
					required.first, (static_cast<u64>(block->real_offset_address) << 8) | stride, range.first, range.first + range.second);
			}
			else if (ps5_vstats && ps5_several)
			{
				ps5_vstats_copy(ps5_sig.key, ps5_sig.fingerprint, required.first, 0, 0, 0);
			}
#endif
		}
#ifdef RPCS3_PLATFORM_PS5
		else
		{
			ps5_stats.vtx_bytes_saved += required.first;
		}
#endif
	}

	if (required.second > 0)
	{
#ifdef RPCS3_PLATFORM_PS5
		volatile_offset = static_cast<u32>(ps5_attrib_alloc<256>(m_attrib_ring_info, required.second));
#else
		volatile_offset = static_cast<u32>(m_attrib_ring_info.alloc<256>(required.second));
#endif
		volatile_range_base = static_cast<u32>(volatile_offset);
	}

#ifdef RPCS3_PLATFORM_PS5
	// m67: the frame profiler's "vertex copy": the time the writes below take.
	const u64 ps5_copy_start = ((required.first && persistent_offset != umax) || required.second) ? ps5::frameprof::now() : 0;
#endif

	//Write all the data once if possible
	if (required.first && required.second && volatile_offset > persistent_offset)
	{
		//Do this once for both to save time on map/unmap cycles
		const usz block_end = (volatile_offset + required.second);
		const usz block_size = block_end - persistent_offset;
		const usz volatile_offset_in_block = volatile_offset - persistent_offset;

		void *block_mapping = m_attrib_ring_info.map(persistent_offset, block_size);
		m_draw_processor.write_vertex_data_to_memory(m_vertex_layout, vertex_base, vertex_count, block_mapping, static_cast<char*>(block_mapping) + volatile_offset_in_block);
		m_attrib_ring_info.unmap();
	}
	else
	{
		if (required.first > 0 && persistent_offset != umax)
		{
			void *persistent_mapping = m_attrib_ring_info.map(persistent_offset, required.first);
			m_draw_processor.write_vertex_data_to_memory(m_vertex_layout, vertex_base, vertex_count, persistent_mapping, nullptr);
			m_attrib_ring_info.unmap();
		}

		if (required.second > 0)
		{
			void *volatile_mapping = m_attrib_ring_info.map(volatile_offset, required.second);
			m_draw_processor.write_vertex_data_to_memory(m_vertex_layout, vertex_base, vertex_count, nullptr, volatile_mapping);
			m_attrib_ring_info.unmap();
		}
	}

#ifdef RPCS3_PLATFORM_PS5
	ps5::frameprof::add_timed(ps5::frameprof::event::vertex_copy, ps5_copy_start);

	// v3.9: the bytes the writes above made (the persistent arrays and the volatile data), so that the report gives the copy's rate.
	if (ps5_copy_start)
	{
		ps5::frameprof::add(ps5::frameprof::event::vertex_bytes, (persistent_offset != umax ? required.first : 0) + required.second);
	}
#endif

	if (vk::test_status_interrupt(vk::heap_changed))
	{
		// Check for validity
		if (m_persistent_attribute_storage &&
			m_persistent_attribute_storage->info.buffer != m_attrib_ring_info.heap->value)
		{
			vk::get_resource_manager()->dispose(m_persistent_attribute_storage);
		}

		if (m_volatile_attribute_storage &&
			m_volatile_attribute_storage->info.buffer != m_attrib_ring_info.heap->value)
		{
			vk::get_resource_manager()->dispose(m_volatile_attribute_storage);
		}

		m_vertex_env_buffer_info = { *m_vertex_env_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_vertex_constants_buffer_info = { *m_transform_constants_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_fragment_env_buffer_info = { *m_fragment_env_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_fragment_texture_params_buffer_info = { *m_fragment_texture_params_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_raster_env_buffer_info = { *m_raster_env_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_vertex_layout_stream_info = { *m_vertex_layout_ring_info.heap, 0, VK_WHOLE_SIZE };
		m_fragment_constants_buffer_info = { *m_fragment_constants_ring_info.heap, 0, VK_WHOLE_SIZE };

		vk::clear_status_interrupt(vk::heap_changed);
	}

	if (persistent_range_base != umax)
	{
		if (!m_persistent_attribute_storage || !m_persistent_attribute_storage->in_range(persistent_range_base, required.first, persistent_range_base))
		{
			ensure(m_texbuffer_view_size >= required.first); // "Incompatible driver (MacOS?)"
			vk::get_resource_manager()->dispose(m_persistent_attribute_storage);

#ifdef RPCS3_PLATFORM_PS5
			// ps5sx3-tod-rsx "RSX Fast Paths: vring": one view of the whole ring (when the device allows a view that large), so that vkeep's
			// entries anywhere in it are in range; else 64M blocks from the draw's data on, as RPCS3 does.
			if (ps5::rsxfast::on(ps5::rsxfast::vring) && m_texbuffer_view_size >= m_attrib_ring_info.size())
			{
				m_persistent_attribute_storage = std::make_unique<vk::buffer_view>(*m_device, m_attrib_ring_info.heap->value, VK_FORMAT_R8_UINT, 0, m_attrib_ring_info.size());
			}
			else
#endif
			{
			//View 64M blocks at a time (different drivers will only allow a fixed viewable heap size, 64M should be safe)
			const usz view_size = (persistent_range_base + m_texbuffer_view_size) > m_attrib_ring_info.size() ? m_attrib_ring_info.size() - persistent_range_base : m_texbuffer_view_size;
			m_persistent_attribute_storage = std::make_unique<vk::buffer_view>(*m_device, m_attrib_ring_info.heap->value, VK_FORMAT_R8_UINT, persistent_range_base, view_size);
			persistent_range_base = 0;
			}
		}
	}

	if (volatile_range_base != umax)
	{
		if (!m_volatile_attribute_storage || !m_volatile_attribute_storage->in_range(volatile_range_base, required.second, volatile_range_base))
		{
			ensure(m_texbuffer_view_size >= required.second); // "Incompatible driver (MacOS?)"
			vk::get_resource_manager()->dispose(m_volatile_attribute_storage);

			const usz view_size = (volatile_range_base + m_texbuffer_view_size) > m_attrib_ring_info.size() ? m_attrib_ring_info.size() - volatile_range_base : m_texbuffer_view_size;
			m_volatile_attribute_storage = std::make_unique<vk::buffer_view>(*m_device, m_attrib_ring_info.heap->value, VK_FORMAT_R8_UINT, volatile_range_base, view_size);
			volatile_range_base = 0;
		}
	}

	return{ result.native_primitive_type,                 // Primitive
			result.vertex_draw_count,                     // Vertex count
			vertex_count,                                 // Allocated vertex count
			vertex_base,                                  // First vertex in stream
			index_base,                                   // Index of vertex at data location 0
			result.vertex_index_offset,                   // Index offset
			persistent_range_base, volatile_range_base,   // Binding range
			result.index_info };                          // Index buffer info
}
