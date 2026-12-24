// RPCS3-PS5 (m52): frame dumps (ps5_framedump.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/video/ps5_framedump.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "Utilities/File.h"

#include <zstd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>

namespace ps5::framedump
{
	namespace
	{
		struct burst
		{
			u32 number = 0;
			std::string label;
			u32 width = 0;
			u32 height = 0;
			bool is_bgra = true;
			std::vector<double> times;   // ms since the burst began
			std::vector<u32> flags;      // m73e: 1 for a generated frame
			std::vector<u8> pixels;      // the frames one after another
		};

		settings s_settings;
		std::string s_title = "game";
		std::atomic<u32> s_left{0};      // frames still wanted in the burst being taken
		std::mutex s_mutex;
		burst s_burst;                    // the burst being taken (under s_mutex)
		std::chrono::steady_clock::time_point s_burst_start;
		u32 s_bursts = 0;
		std::vector<std::string> s_reports;

		void write(burst b)
		{
			const std::string path = ps5::paths::logs_dir() + fmt::format("framedump-%s-%u.bin.zst", s_title, b.number);
			const auto t0 = std::chrono::steady_clock::now();
			std::string result;

			if (fs::file out(path, fs::rewrite); !out)
			{
				result = fmt::format("cannot write %s (%s)", path, fs::g_tls_error);
			}
			else
			{
				ZSTD_CCtx* const cctx = ZSTD_createCCtx();
				ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 1);
				std::vector<u8> buffer(ZSTD_CStreamOutSize());
				u64 written = 0;
				std::string error;

				const auto feed = [&](const void* p, usz n, ZSTD_EndDirective mode)
				{
					ZSTD_inBuffer in{p, n, 0};

					while (error.empty())
					{
						ZSTD_outBuffer o{buffer.data(), buffer.size(), 0};
						const usz left = ZSTD_compressStream2(cctx, &o, &in, mode);

						if (ZSTD_isError(left))
						{
							error = ZSTD_getErrorName(left);
							break;
						}

						if (o.pos && out.write(buffer.data(), o.pos) != o.pos)
						{
							error = "the file could not be written";
							break;
						}

						written += o.pos;

						if (mode == ZSTD_e_end ? left == 0 : in.pos == in.size)
						{
							break;
						}
					}
				};

				const u32 frames = ::size32(b.times);
				const u32 head[6] = {2, b.width, b.height, frames, b.is_bgra ? 1u : 0u, ::size32(b.label)};
				const usz frame_bytes = usz{b.width} * b.height * 4;
				feed("RPS5FRM1", 8, ZSTD_e_continue);
				feed(head, sizeof(head), ZSTD_e_continue);
				feed(b.label.data(), b.label.size(), ZSTD_e_continue);

				for (u32 i = 0; i < frames; i++)
				{
					feed(&b.times[i], sizeof(double), ZSTD_e_continue);
					feed(&b.flags[i], sizeof(u32), ZSTD_e_continue);
					feed(b.pixels.data() + i * frame_bytes, frame_bytes, ZSTD_e_continue);
				}

				feed(nullptr, 0, ZSTD_e_end);
				ZSTD_freeCCtx(cctx);
				out.close();

				result = error.empty() ? fmt::format("%u frames of %ux%u (%.0f ms apart on average) in %llu bytes -> %s", frames, b.width, b.height,
					frames > 1 ? (b.times.back() - b.times.front()) / (frames - 1) : 0.0, static_cast<unsigned long long>(written), path) :
					fmt::format("%s: %s", path, error);
			}

			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			std::lock_guard lock(s_mutex);
			s_reports.push_back(fmt::format("burst %u (%s): %s (%.0f ms to write)", b.number, b.label, result, ms));
		}
	}

	void configure(const settings& s)
	{
		std::lock_guard lock(s_mutex);
		s_settings = s;
		s_settings.width = std::clamp<u32>(s.width ? s.width : 640, 64, 3840) & ~3u;
	}

	const settings& get()
	{
		return s_settings;
	}

	void set_title(const std::string& title)
	{
		std::lock_guard lock(s_mutex);
		s_title = title.empty() ? "game" : title;
	}

	bool arm(const std::string& label)
	{
		std::lock_guard lock(s_mutex);

		if (!s_settings.frames || s_left.load())
		{
			return false;
		}

		s_burst = burst{};
		s_burst.number = ++s_bursts;
		s_burst.label = label;
		s_burst_start = std::chrono::steady_clock::now();
		s_left = s_settings.frames;
		return true;
	}

	bool want()
	{
		return s_left.load(std::memory_order_relaxed) != 0;
	}

	u32 width()
	{
		return s_settings.width;
	}

	void put(const void* pixels, u32 w, u32 h, bool is_bgra, bool generated)
	{
		burst done;

		{
			std::lock_guard lock(s_mutex);

			if (!s_left.load())
			{
				return;
			}

			if (s_burst.times.empty())
			{
				s_burst.width = w;
				s_burst.height = h;
				s_burst.is_bgra = is_bgra;
				s_burst.pixels.reserve(usz{w} * h * 4 * s_settings.frames);
			}

			if (w != s_burst.width || h != s_burst.height)
			{
				// The picture changed its shape in the middle of a burst: the burst ends with what it has.
				s_left = 1;
			}
			else
			{
				s_burst.times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s_burst_start).count());
				s_burst.flags.push_back(generated ? 1u : 0u);
				const usz at = s_burst.pixels.size();
				s_burst.pixels.resize(at + usz{w} * h * 4);
				std::memcpy(s_burst.pixels.data() + at, pixels, usz{w} * h * 4);
			}

			if (s_left.fetch_sub(1) != 1)
			{
				return;
			}

			done = std::move(s_burst);
			s_burst = burst{};
		}

		// Written by a thread of its own: the RSX thread goes back to the game.
		std::thread([b = std::move(done)]() mutable { write(std::move(b)); }).detach();
	}

	std::vector<std::string> take_reports()
	{
		std::lock_guard lock(s_mutex);
		return std::exchange(s_reports, {});
	}
}
