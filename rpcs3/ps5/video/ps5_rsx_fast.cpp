// RPCS3-PS5 (m58): the RSX fast paths' switches (ps5_rsx_fast.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/video/ps5_rsx_fast.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>

namespace ps5::rsxfast
{
	std::atomic<u32> g_mask{0};
	counters g_counters; // ps5sx3-tod-rsx: was s_counters here, behind an out-of-line stats()
	std::atomic<u64> g_submits{0}; // ps5sx3-tod-desc: dcache's epoch
	u32 g_es_draws = 0;               // ps5sx3-tod-rsx round 5 "esubmit"
	std::atomic<u32> g_es_every{256}; // ps5.yml "RSX Early Submit Draws"

	namespace
	{

		struct named
		{
			const char* name;
			u32 bit;
		};

		constexpr named c_names[] = {
			{"fifo", fifo},
			{"dynstate", dynstate},
			{"views", views},
			{"layout", layout},
			{"indices", indices},
			{"vcache", vcache},
			{"prefetch", prefetch},
			{"ibind", ibind},
			{"vkeep", vkeep},
			{"vkcheck", vkcheck},
			{"chain", chain},
			{"aprefetch", aprefetch},
			{"vkq", vkq},
			{"decode", decode}, // PS5SX3 TB19
			{"vring", vring},   // ps5sx3-tod-rsx
			{"thash", thash},   // ps5sx3-tod-rsx
			{"fphint", fphint}, // ps5sx3-tod-rsx
			{"tprefetch", tprefetch}, // ps5sx3-tod-rsx round 2
			{"fpack", fpack},         // ps5sx3-tod-rsx round 3
			{"fmulti", fmulti},       // ps5sx3-tod-rsx round 4
			{"esubmit", esubmit},     // ps5sx3-tod-rsx round 5
			{"esidle", esidle},       // ps5sx3-tod-rsx round 5
			{"rtkeep", rtkeep},       // ps5sx3-tod-rsx round 7
			{"aaflat", aaflat},       // 2026-11-20
			{"pitchkeep", pitchkeep}, // 2026-11-20
			{"rtcap", rtcap},         // 2026-11-21
			{"zrkeep", zrkeep},       // 2026-11-21
			{"dcache", dcache},   // ps5sx3-tod-desc
			{"tstream", tstream}, // ps5sx3-tod-desc
			{"verify", verify},
			{"vstats", vstats},
		};
	}

	bool parse(const std::string& text, u32& mask, std::string& error)
	{
		mask = 0;
		std::string word;

		const auto take = [&]() -> bool
		{
			if (word.empty())
			{
				return true;
			}

			for (char& c : word)
			{
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}

			if (word == "all")
			{
				mask |= all;
			}
			else if (word != "none")
			{
				bool known = false;

				for (const named& n : c_names)
				{
					if (word == n.name)
					{
						mask |= n.bit;
						known = true;
					}
				}

				if (!known)
				{
					error = fmt::format("'%s' is not a fast path (fifo, dynstate, views, indices, layout, vcache, prefetch, aprefetch, vkq, decode, ibind, vkeep, vkcheck, chain, vring, thash, fphint, tprefetch, fpack, fmulti, esubmit, esidle, rtkeep, aaflat, pitchkeep, rtcap, zrkeep, dcache, tstream, verify, vstats, all, none)", word);
					return false;
				}
			}

			word.clear();
			return true;
		};

		for (const char c : text)
		{
			if (c == ' ' || c == ',' || c == '\t')
			{
				if (!take())
				{
					return false;
				}
			}
			else
			{
				word += c;
			}
		}

		return take();
	}

	std::string text(u32 mask)
	{
		std::string out;

		for (const named& n : c_names)
		{
			if (mask & n.bit)
			{
				out += (out.empty() ? "" : " ") + std::string(n.name);
			}
		}

		return out.empty() ? std::string("none") : out;
	}

	void set(u32 mask)
	{
		g_mask.store(mask, std::memory_order_relaxed);
	}

	std::string stats_text()
	{
		const counters c = g_counters;
		using ull = unsigned long long;
		std::string text = fmt::format("fifo words read inline %llu, dynamic state calls skipped %llu, image view hits %llu, index arrays used again %llu (kept %llu, "
			"converted again %llu)", static_cast<ull>(c.fifo_inline), static_cast<ull>(c.dynstate_skipped), static_cast<ull>(c.views_hit),
			static_cast<ull>(c.indices_hit), static_cast<ull>(c.indices_stored), static_cast<ull>(c.indices_stale));

		if (c.layout_kept || c.layout_mismatch)
		{
			text += fmt::format(", vertex layouts kept %llu (differed %llu)", static_cast<ull>(c.layout_kept), static_cast<ull>(c.layout_mismatch));
		}

		// ps5sx3-tod-rsx
		if (c.thash_checks)
		{
			text += fmt::format(", small textures checked by the 4-lane hash %llu", static_cast<ull>(c.thash_checks));
		}

		if (c.fpack_words)
		{
			text += fmt::format(", fpack words %llu (of the fifo words read inline)", static_cast<ull>(c.fpack_words));
		}

		if (c.fm_packets || c.fm_stop_state || c.fm_stop_irq || c.fm_stop_tasks)
		{
			text += fmt::format(", fmulti packets run on %llu (returned for the thread's state %llu, an interrupt or request %llu, the loop's tasks %llu)",
				static_cast<ull>(c.fm_packets), static_cast<ull>(c.fm_stop_state), static_cast<ull>(c.fm_stop_irq), static_cast<ull>(c.fm_stop_tasks));
		}

		if (c.es_submits || c.es_busy || c.es_offload_busy)
		{
			text += fmt::format(", command buffers submitted early %llu (every %u draws; skipped for another thread's flush %llu, left for later "
				"while the offloader was busy %llu)", static_cast<ull>(c.es_submits), g_es_every.load(std::memory_order_relaxed),
				static_cast<ull>(c.es_busy), static_cast<ull>(c.es_offload_busy));
		}

		if (c.rk_kept)
		{
			text += fmt::format(", sections kept at their own render target's commit %llu", static_cast<ull>(c.rk_kept));
		}

		if (c.af_layouts)
		{
			text += fmt::format(", 4x AA targets drawn as their sample grid %llu (draws on them with alpha-to-coverage %llu, with a partial sample mask %llu)",
				static_cast<ull>(c.af_layouts), static_cast<ull>(c.af_a2c), static_cast<ull>(c.af_mask));
		}

		if (c.pk_copies || c.pk_skipped)
		{
			text += fmt::format(", pitch changes carried over %llu (%llu copy draws/regions), left as before %llu, surfaces kept through them %llu",
				static_cast<ull>(c.pk_copies), static_cast<ull>(c.pk_regions), static_cast<ull>(c.pk_skipped), static_cast<ull>(c.pk_kept));
		}

		if (c.zr_kept)
		{
			text += fmt::format(", depth reads kept in the render pass (zrkeep) %llu", static_cast<ull>(c.zr_kept));
		}

		if (c.rc_rounds || c.rc_targets)
		{
			text += fmt::format(", frame ends with the render targets over their budget %llu (rtcap), render targets dropped %llu (%llu MiB)",
				static_cast<ull>(c.rc_rounds), static_cast<ull>(c.rc_targets), static_cast<ull>(c.rc_bytes >> 20));
		}

		if (c.fp_lookups)
		{
			text += fmt::format(", fragment program lookups %llu (hinted %llu); hints dropped for a dirty microcode %llu, for other properties %llu",
				static_cast<ull>(c.fp_lookups), static_cast<ull>(c.fp_hinted), static_cast<ull>(c.fp_ucode_dirty), static_cast<ull>(c.fp_state_dirty));
		}

		// ps5sx3-tod-desc
		if (c.dc_lookups)
		{
			text += fmt::format(", descriptor sets looked up %llu (reused %llu, remembered %llu)", static_cast<ull>(c.dc_lookups),
				static_cast<ull>(c.dc_hits), static_cast<ull>(c.dc_stored));

			// Why they missed, vertex / fragment sets, against the set the table wrote last.
			const auto& v = c.dc_miss[0];
			const auto& f = c.dc_miss[1];
			text += fmt::format("; misses (vertex/fragment sets): same slots after a submit %llu/%llu, a texture changed %llu/%llu, only buffer "
				"offsets changed %llu/%llu, buffer offsets among other changes %llu/%llu, another buffer %llu/%llu, another texel view %llu/%llu; "
				"uniform buffer range %llu", static_cast<ull>(v.after_submit), static_cast<ull>(f.after_submit), static_cast<ull>(v.image),
				static_cast<ull>(f.image), static_cast<ull>(v.window_only), static_cast<ull>(f.window_only), static_cast<ull>(v.window),
				static_cast<ull>(f.window), static_cast<ull>(v.buffer), static_cast<ull>(f.buffer), static_cast<ull>(v.view), static_cast<ull>(f.view),
				static_cast<ull>(c.ubo_range));
		}

		if (c.ts_blocks)
		{
			text += fmt::format(", transform constant blocks streamed %llu", static_cast<ull>(c.ts_blocks));
		}

		return text;
	}

	std::string vertex_text()
	{
		const counters c = g_counters;
		using ull = unsigned long long;
		std::string text = fmt::format("one-block draws %llu (cached %llu), several-block draws %llu (cached %llu, changed %llu), other %llu; %llu MiB copied, "
			"%llu MiB saved", static_cast<ull>(c.vtx_single), static_cast<ull>(c.vtx_single_hit), static_cast<ull>(c.vtx_multi), static_cast<ull>(c.vtx_multi_hit),
			static_cast<ull>(c.vtx_multi_stale), static_cast<ull>(c.vtx_other), static_cast<ull>(c.vtx_bytes >> 20), static_cast<ull>(c.vtx_bytes_saved >> 20));

		if (c.vk_old_hits || c.ik_old_hits)
		{
			text += fmt::format("; vkeep: vertex hits from earlier frames %llu (%llu MiB), checked %llu, stale %llu, dynamic %llu, too old %llu; index arrays from earlier frames %llu, stale %llu",
				static_cast<ull>(c.vk_old_hits), static_cast<ull>(c.vk_old_bytes >> 20), static_cast<ull>(c.vk_checked), static_cast<ull>(c.vk_stale),
				static_cast<ull>(c.vk_dynamic), static_cast<ull>(c.vk_aged), static_cast<ull>(c.ik_old_hits), static_cast<ull>(c.ik_stale));
		}

		if (c.ix_chain_hit || c.ix_chain_miss || c.vx_chain_hit || c.vx_chain_miss)
		{
			text += fmt::format("; chain: index lookups predicted %llu, not %llu (another successor %llu); vertex lookups predicted %llu, not %llu (another successor %llu)",
				static_cast<ull>(c.ix_chain_hit), static_cast<ull>(c.ix_chain_miss), static_cast<ull>(c.ix_chain_alt), static_cast<ull>(c.vx_chain_hit),
				static_cast<ull>(c.vx_chain_miss), static_cast<ull>(c.vx_chain_alt));
		}

		if (c.vring_grows)
		{
			text += fmt::format("; vring: the attribute ring grown %llu time(s), now %llu MiB, its texel view %llu MiB", static_cast<ull>(c.vring_grows),
				static_cast<ull>(c.vring_bytes >> 20), static_cast<ull>(c.vring_view_bytes >> 20));
		}

		if (c.vring_waits)
		{
			text += fmt::format("; the full attribute ring used again after a wait for the GPU %llu time(s), %llu ms in all", static_cast<ull>(c.vring_waits),
				static_cast<ull>(c.vring_wait_us / 1000));
		}

		if (c.vs_copies)
		{
			text += fmt::format("; measured copies %llu (%llu MiB): inside an earlier copy %llu (%llu MiB), as in the frame before %llu (%llu MiB)",
				static_cast<ull>(c.vs_copies), static_cast<ull>(c.vs_bytes >> 20), static_cast<ull>(c.vs_inside), static_cast<ull>(c.vs_inside_bytes >> 20),
				static_cast<ull>(c.vs_prev_frame), static_cast<ull>(c.vs_prev_frame_bytes >> 20));
		}

		return text;
	}

	// ps5sx3-tod-rsx round 6: the readback counters. A few a frame (about nine at A Crack in Time), from any thread: a lock is cheap here.
	thread_local u32 t_rb_cause = 0;
	thread_local u64 t_rb_count = 0, t_rb_wait_ns = 0;
	thread_local u64 t_rb_last_image = 0;
	thread_local u64 t_commit_image = 0;
	thread_local blit_info t_blit{};

	namespace
	{
		struct rb_entry
		{
			readback_info key{};
			u64 count = 0, wait_ns = 0, copy_ns = 0, max_wait_ns = 0;
		};

		std::mutex s_rb_mutex;
		std::array<rb_entry, 96> s_rb{};
		u32 s_rb_used = 0;
		u64 s_rb_total = 0, s_rb_rsx = 0, s_rb_wait_ns = 0, s_rb_copy_ns = 0, s_rb_bytes = 0, s_rb_unlisted = 0;

		const char* rb_context_name(u32 context)
		{
			switch (context)
			{
			case 1: return "shader read";
			case 2: return "blit source";
			case 4: return "blit destination";
			case 8: return "framebuffer";
			case 16: return "dma";
			default: return "other";
			}
		}

		const char* rb_cause_name(u32 cause)
		{
			switch (cause)
			{
			case 4: return "write";
			case 5: return "read";
			case 6: return "deferred write";
			case 7: return "deferred read";
			default: return "no flush set";
			}
		}
	}

	void note_readback(const readback_info& rb)
	{
		t_rb_count++;
		t_rb_wait_ns += rb.wait_ns;
		t_rb_last_image = rb.image;
		std::lock_guard lock(s_rb_mutex);
		s_rb_total++;
		s_rb_rsx += rb.rsx_thread ? 1 : 0;
		s_rb_wait_ns += rb.wait_ns;
		s_rb_copy_ns += rb.copy_ns;
		s_rb_bytes += rb.length;

		for (u32 i = 0; i < s_rb_used; i++)
		{
			rb_entry& e = s_rb[i];

			if (e.key.address == rb.address && e.key.length == rb.length && e.key.context == rb.context && e.key.cause == rb.cause &&
				e.key.caller == rb.caller && e.key.rsx_thread == rb.rsx_thread && e.key.format == rb.format)
			{
				e.count++;
				e.wait_ns += rb.wait_ns;
				e.copy_ns += rb.copy_ns;
				e.max_wait_ns = std::max(e.max_wait_ns, rb.wait_ns);
				return;
			}
		}

		if (s_rb_used < s_rb.size())
		{
			rb_entry& e = s_rb[s_rb_used++];
			e.key = rb;
			e.count = 1;
			e.wait_ns = rb.wait_ns;
			e.copy_ns = rb.copy_ns;
			e.max_wait_ns = rb.wait_ns;
			return;
		}

		s_rb_unlisted++;
	}

	std::string readback_text()
	{
		std::lock_guard lock(s_rb_mutex);
		using ull = unsigned long long;

		if (!s_rb_total)
		{
			return {};
		}

		std::string text = fmt::format("%llu (on the RSX thread %llu), waiting for the GPU %.1f ms in all (%.1f us each), copying %.1f ms, %llu MiB; "
			"%u places (not listed: %llu readbacks)", static_cast<ull>(s_rb_total), static_cast<ull>(s_rb_rsx), s_rb_wait_ns / 1e6,
			s_rb_wait_ns / 1e3 / s_rb_total, s_rb_copy_ns / 1e6, static_cast<ull>(s_rb_bytes >> 20), s_rb_used, static_cast<ull>(s_rb_unlisted));

		std::array<u32, 96> order{};
		for (u32 i = 0; i < s_rb_used; i++)
		{
			order[i] = i;
		}

		std::sort(order.begin(), order.begin() + s_rb_used, [](u32 a, u32 b) { return s_rb[a].wait_ns > s_rb[b].wait_ns; });

		for (u32 n = 0; n < std::min<u32>(s_rb_used, 24); n++)
		{
			const rb_entry& e = s_rb[order[n]];
			text += fmt::format("\n#%u 0x%08x +%u (%ux%u, pitch %u, format 0x%x, %s, %s, %s, from 0x%llx): %llu, waiting %.1f ms (most %.2f ms), copying %.1f ms", n + 1,
				e.key.address, e.key.length, e.key.width, e.key.height, e.key.pitch, e.key.format, rb_context_name(e.key.context),
				rb_cause_name(e.key.cause), e.key.rsx_thread ? "RSX thread" : "another thread", static_cast<ull>(e.key.caller),
				static_cast<ull>(e.count), e.wait_ns / 1e6, e.max_wait_ns / 1e6, e.copy_ns / 1e6);
		}

		return text;
	}

	namespace
	{
		struct blit_entry
		{
			blit_info key{};
			u64 count = 0, readbacks = 0, wait_ns = 0;
		};

		std::mutex s_bl_mutex;
		std::array<blit_entry, 64> s_bl{};
		u32 s_bl_used = 0;
		u64 s_bl_total = 0, s_bl_unlisted = 0;
	}

	void note_blit_writeback(const blit_info& b, u64 readbacks, u64 wait_ns)
	{
		std::lock_guard lock(s_bl_mutex);
		s_bl_total++;

		for (u32 i = 0; i < s_bl_used; i++)
		{
			blit_entry& e = s_bl[i];

			if (std::memcmp(&e.key, &b, sizeof(blit_info)) == 0)
			{
				e.count++;
				e.readbacks += readbacks;
				e.wait_ns += wait_ns;
				return;
			}
		}

		if (s_bl_used < s_bl.size())
		{
			blit_entry& e = s_bl[s_bl_used++];
			e.key = b;
			e.count = 1;
			e.readbacks = readbacks;
			e.wait_ns = wait_ns;
			return;
		}

		s_bl_unlisted++;
	}

	std::string blit_text()
	{
		std::lock_guard lock(s_bl_mutex);
		using ull = unsigned long long;

		if (!s_bl_total)
		{
			return {};
		}

		std::string text = fmt::format("%llu blits made readbacks, %u kinds (not listed: %llu)", static_cast<ull>(s_bl_total), s_bl_used,
			static_cast<ull>(s_bl_unlisted));

		std::array<u32, 64> order{};
		for (u32 i = 0; i < s_bl_used; i++)
		{
			order[i] = i;
		}

		std::sort(order.begin(), order.begin() + s_bl_used, [](u32 a, u32 b) { return s_bl[a].wait_ns > s_bl[b].wait_ns; });

		for (u32 n = 0; n < std::min<u32>(s_bl_used, 16); n++)
		{
			const blit_entry& e = s_bl[order[n]];
			const blit_info& k = e.key;

			if (k.site >= 11)
			{
				// Round 6c: a render target's commit (VKGSRender::prepare_rtts).
				text += fmt::format("\n#%u commit of %s 0x%08x +%u (surface %ux%u, pitch %u): %llu commits, %llu readbacks, waiting %.1f ms; the section "
					"read back was %s", n + 1, k.site == 11 ? "an orphaned surface" : k.site == 12 ? "a color target" : "the depth target",
					k.range_start, k.range_length, k.surface_w, k.surface_h, k.surface_pitch, static_cast<ull>(e.count), static_cast<ull>(e.readbacks),
					e.wait_ns / 1e6, k.src_rt ? "the same image as the target" : "another image");
				continue;
			}

			text += fmt::format("\n#%u site %u%s: %llu blits, %llu readbacks, waiting %.1f ms; dst 0x%08x pitch %u %ux%u (of %ux%u) at +%u,+%u, %u bpp%s; "
				"src 0x%08x pitch %u %ux%u, %u bpp%s; scale %.3f x %.3f; area %u,%u-%u,%u in %ux%u; range 0x%08x +%u; surface %ux%u pitch %u%s",
				n + 1, k.site, k.null_region ? " (null region)" : "", static_cast<ull>(e.count), static_cast<ull>(e.readbacks), e.wait_ns / 1e6,
				k.dst_address, k.dst_pitch, k.dst_w, k.dst_h, k.dst_max_w, k.dst_max_h, k.dst_offset_x, k.dst_offset_y, k.dst_bpp,
				k.dst_rt ? ", render target" : "", k.src_address, k.src_pitch, k.src_w, k.src_h, k.src_bpp, k.src_rt ? ", render target" : "",
				k.scale_x_1000 / 1000.0, k.scale_y_1000 / 1000.0, k.area_x1, k.area_y1, k.area_x2, k.area_y2, k.dims_w, k.dims_h,
				k.range_start, k.range_length, k.surface_w, k.surface_h, k.surface_pitch, k.skip_load ? ", no data load" : "");
		}

		return text;
	}
}
