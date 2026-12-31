// RPCS3-PS5 (m79): the session log (see ps5_sessionlog.h).
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_sessionlog.h"
#include "ps5/platform/ps5_sessionlog_rows.h"

#include "Emu/System.h"
#include "Emu/system_progress.hpp"
#include "Emu/Cell/timers.hpp"
#include "ps5/filesystem/ps5_fswrites.h"
#include "ps5/filesystem/ps5_memory_cache.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/launcher/ps5_launcher_framegen.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/memory/ps5_direct_ledger.h"
#include "ps5/memory/vm_ps5.h"
#include "ps5/platform/ps5_async_append.h"
#include "ps5/platform/ps5_sce.h"
#include "ps5/threading/ps5_thread.h"
#include "ps5/video/ps5_rsx_memory.h"
#include "ps5/video/ps5_rsx_time.h"
#include "Utilities/File.h"
#include "util/sysinfo.hpp"
#include "util/tsc.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

namespace ps5::sessionlog
{
	std::atomic<bool> g_on{false};
	std::atomic<bool> g_vram_wanted{false};
	std::atomic<u8> g_last_second{0};

	namespace
	{
		constexpr u32 c_ring = 1u << 14;          // flips the loop has not read yet (a second of them at most, in practice)
		constexpr u32 c_buckets = 4000;           // frame times by 0.25 ms, up to a second; longer ones in the last bucket
		constexpr double c_bucket_ms = 0.25;
		constexpr u32 c_stutter_lines = 100;      // stutters listed one by one in the .log; then only counted
		constexpr u32 c_freeze_seconds = 3;       // seconds without a frame (the game running) that make a freeze
		constexpr u32 c_write_rows = 5;           // rows kept before a write (a write to /data costs a millisecond or more on the console)
		constexpr const char* c_columns =
			"t_s,state,fps,frames,ft_avg_ms,ft_p50_ms,ft_max_ms,drops,stutters,cpu_cores,cpu_ppu,cpu_spu,cpu_rsx,cpu_compile,cpu_audio,cpu_other,"
			"cpu_unlisted,busiest_cores,busiest_thread,direct_mib,guest_mib,heap_mib,flex_free_mib,direct_largest_free_mib,vram_mib,vram_load_pct,row_us,"
			"pipelines,desc_staging_mib,desc_subpools,radv_mib,vk_mib,tex_mib,rtt_mib," // TB6: the renderer's memory (ps5/video/ps5_rsx_memory.h)
			"written_kib,written_total_mib,syscache_mib,syscache_spill_mib," // TB8: storage writes and the system cache (see ps5_sessionlog.h)
			"rsx_busy," // TB19: the RSX thread's share of the second not idle (ps5_sessionlog_rows.h rsx_busy_meter); empty when unknown
			"rsx_game,rsx_limit,rsx_gpu,rsx_display,rsx_drawing,rsx_shaders,rsx_textures,rsx_vertices,rsx_offload,rsx_delay,gpu_others,rsx_framegen"; // k_split_columns
		constexpr const char* c_index_columns =
			"start_utc,title_id,title,seconds,end,detail,frames,avg_fps,low1_fps,low01_fps,ft_p50_ms,ft_p99_ms,ft_max_ms,drops,stutters,freeze_s,"
			"cpu_avg_cores,cpu_peak_cores,direct_peak_mib,vram_peak_mib,flex_min_mib,file,written_mib"; // TB8: written_mib

		settings s_settings;

		// The flips: the RSX thread writes, the loop reads (under the session's lock).
		std::array<u64, c_ring> s_ring{};
		std::atomic<u64> s_head{0};

		std::atomic<u64> s_vram_used{0};
		std::atomic<u64> s_vram_total{0};
		std::atomic<u32> s_vram_load{0}; // percent * 10

		// The open session's .log, for event() and note_fatal() without the lock; -1 when none.
		std::atomic<int> s_events_fd{-1};
		std::atomic<u64> s_begin_tsc{0};
		std::atomic<double> s_tsc_per_ms{0.0};

		// The session's state: the loop's begin/tick/end, and note_fatal()'s attempt. A flag rather than a mutex: note_fatal() may run on
		// the loop's own thread, inside a tick.
		std::atomic<bool> s_busy{false};

		struct busy_guard
		{
			bool held = false;

			explicit busy_guard(bool wait)
			{
				while (s_busy.exchange(true, std::memory_order_acquire))
				{
					if (!wait)
					{
						return;
					}

					std::this_thread::yield();
				}

				held = true;
			}

			~busy_guard()
			{
				if (held)
				{
					s_busy.store(false, std::memory_order_release);
				}
			}
		};

		enum class run_state
		{
			running,
			paused,
			compiling,
			loading, // booted, nothing running yet (or stopping)
		};

		const char* state_name(run_state s)
		{
			switch (s)
			{
			case run_state::running: return "running";
			case run_state::paused: return "paused";
			case run_state::compiling: return "compiling";
			case run_state::loading: return "loading";
			}

			return "?";
		}

		struct minute_acc
		{
			double start_s = 0;
			u32 seconds = 0;
			u64 frames = 0;
			double min_fps = 1e9;
			double max_fps = 0;
			u64 drops = 0;
			u64 stutters = 0;
			double cpu = 0;
			double max_ft = 0;
			u64 written = 0; // TB8: bytes written to storage
			split_sum split; // where the RSX thread's time went (ps5_sessionlog_rows.h)
		};

		struct session
		{
			std::string stem;     // <date>-<time>_<title ID>
			std::string start_utc;
			std::string title_id;
			std::string title;
			int csv_fd = -1;
			int log_fd = -1;
			bool scripted = false; // selftest(): the clock is the caller's

			u64 tsc0 = 0;
			std::chrono::steady_clock::time_point wall0;
			double tsc_per_ms = 0;
			u64 next_tsc = 0;    // the next row's time (ticks)
			double last_ms = 0;  // the last row's time (ms since the start)
			u64 tail = 0;
			u64 last_flip = 0;
			double last_cpu_s = -1;
			u32 samples = 0;

			thread_table threads; // TB11: the live threads and the 8 busiest that ended (ps5_sessionlog_rows.h)
			std::vector<ps5::thread::handle_entry> handles; // list_handles' room, made once
			std::vector<double> second_ft;
			double prev_median = 0;

			// The whole session.
			u64 frames = 0;
			double active_s = 0; // seconds not paused
			double playing_s = 0; // seconds not paused from the first frame on (the average frame rate's)
			u64 drops = 0;
			u64 stutters = 0;
			std::array<u32, c_buckets> hist{};
			double hist_over_ms = 0; // the frames past the last bucket, their time together
			double max_ft = 0;
			double max_ft_at = 0;
			bool first_frame = false;
			double first_frame_s = 0;
			u32 freeze_run = 0;
			u32 freeze_total = 0;
			u32 freeze_longest = 0;
			u32 freezes = 0;
			double min_fps = 1e9; // over seconds running, after the first frame
			double cpu_sum = 0;
			double cpu_peak = 0;
			u32 cpu_samples = 0;
			u64 direct_peak = 0;
			u64 guest_peak = 0;
			u64 heap_peak = 0;
			u64 vram_peak = 0;
			u64 flex_min = ~0ull;
			// TB6 (ps5/video/ps5_rsx_memory.h): the renderer's most, and the title heap and the pipelines made a minute after the first frame
			// (the base) and at the last row, for the heap's growth per new pipeline in the summary.
			s64 pipelines_peak = 0;
			s64 staging_peak = 0;
			u64 radv_peak = 0;
			u64 vk_peak = 0;
			bool base_taken = false;
			u64 base_heap = 0;
			u64 base_made = 0;
			u64 last_heap = 0;
			u64 last_made = 0;
			// TB8: the storage writes of the whole title (ps5/filesystem/ps5_fswrites.h) at the session's start and at the last row, and the
			// system cache's most (ps5/filesystem/ps5_memory_cache.h).
			u64 written0 = 0;
			u64 written_last = 0;
			u64 syscache_peak = 0;
			u64 syscache_spill_peak = 0;
			double row_us_sum = 0;
			double row_us_max = 0;
			std::array<double, 3> part_us{}; // the rows' cost by part: the threads' clocks, the memory's calls, the file writes
			std::array<double, 3> part_max{}; // TB11: and each part's most in one row
			// TB11: the memory's values the row keeps between the reads that are not made every row (ps5_sessionlog_rows.h)
			query_cadence kernel_queries;
			rsx_busy_meter rsx_busy; // TB19: the rsx_busy column (ps5_sessionlog_rows.h)
			time_split_meter split;  // the columns after it (k_split_columns)
			split_by_rate by_rate;   // and the summary's usual and slow seconds
			u64 guest_last = 0;
			size_t flex_free_last = 0;
			size_t largest_last = 0;
			std::string pending;             // rows not written yet (a write every c_write_rows rows)
			minute_acc minute;
			u32 minutes = 0;
		};

		std::unique_ptr<session> s_session;

		[[gnu::format(printf, 1, 2)]] std::string text(const char* fmt, ...);

		std::string text(const char* fmt, ...)
		{
			char buf[1024];
			va_list args;
			va_start(args, fmt);
			const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
			va_end(args);
			return std::string(buf, n < 0 ? 0 : std::min<usz>(n, sizeof(buf) - 1));
		}

		// PS5SX3 TB14.4: the session's files are written by a thread of their own (ps5_async_append.h): the frontend's loop never waits for
		// the storage (Call of Duty: Black Ops, TB14.2: ~0.9 s a row once the console held the title's writes back). Never destroyed: the
		// hang watch and a fatal error may write while the program ends.
		ps5::async_append::queue& writer()
		{
			static ps5::async_append::queue* const s_writer = new ps5::async_append::queue(512 * 1024, {.thread_started = [](const char* name)
			{
				ps5::thread::note_started(name);
			}});

			return *s_writer;
		}

		void write_all(int fd, const char* data, usz size)
		{
			writer().write(fd, data, size);
		}

		// A session file's descriptor, closed after what was queued for it.
		void close_file(int fd)
		{
			writer().close(fd);
		}

		// How long the end of a session waits for its files to be written (they are read again at the next start, and by the self-test).
		constexpr auto c_drain_wait = std::chrono::milliseconds(5000);

		void write_all(int fd, const std::string& s)
		{
			write_all(fd, s.data(), s.size());
		}

		int open_append(const std::string& path)
		{
			return ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0666);
		}

		std::string dir()
		{
			return ps5::paths::logs_dir() + "sessions/";
		}

		std::string utc_text(const char* format)
		{
			const std::time_t now = std::time(nullptr);
			std::tm tm{};
			char buf[64] = "unknown";

			if (::gmtime_r(&now, &tm))
			{
				std::strftime(buf, sizeof(buf), format, &tm);
			}

			return buf;
		}

		// A name or a title as a CSV field: no commas, quotes or line breaks.
		std::string field(std::string_view s, usz max = 80)
		{
			std::string out;

			for (const char c : s.substr(0, max))
			{
				out += (c == ',' || c == '"' || c == '\n' || c == '\r' || c == ';') ? ' ' : c;
			}

			return out;
		}

		double seconds_now()
		{
			const double rate = s_tsc_per_ms.load(std::memory_order_relaxed);
			const u64 t0 = s_begin_tsc.load(std::memory_order_relaxed);
			return rate > 0 && t0 ? static_cast<double>(utils::get_tsc() - t0) / rate / 1000.0 : 0.0;
		}

		// A line of the .log: "+   12.3 s  text". No allocation: the hang watch writes while a hung thread may hold the allocator's lock.
		void event_line(int fd, double at_s, std::string_view line)
		{
			char out[1100];
			const int n = std::snprintf(out, sizeof(out), "+%8.1f s  %.*s\n", at_s, static_cast<int>(std::min<usz>(line.size(), 1024)), line.data());
			write_all(fd, out, n < 0 ? 0 : std::min<usz>(n, sizeof(out) - 1));
		}

		double process_cpu_seconds()
		{
			rusage usage{};

			if (getrusage(RUSAGE_SELF, &usage) != 0)
			{
				return -1.0;
			}

			return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
		}

		double bucket_ms(u32 b)
		{
			return (b + 0.5) * c_bucket_ms;
		}

		struct frame_summary
		{
			u64 n = 0;
			double p50 = 0, p90 = 0, p99 = 0, p999 = 0;
			double low1 = 0, low01 = 0; // fps over the slowest 1% and 0.1% of frames
		};

		frame_summary summarize_frames(const session& s)
		{
			frame_summary r;

			for (const u32 c : s.hist)
			{
				r.n += c;
			}

			if (!r.n)
			{
				return r;
			}

			const auto percentile = [&](double p)
			{
				const u64 want = std::max<u64>(1, static_cast<u64>(p * static_cast<double>(r.n)));
				u64 seen = 0;

				for (u32 b = 0; b < c_buckets; b++)
				{
					seen += s.hist[b];

					if (seen >= want)
					{
						return b == c_buckets - 1 ? s.max_ft : bucket_ms(b);
					}
				}

				return s.max_ft;
			};

			r.p50 = percentile(0.5);
			r.p90 = percentile(0.9);
			r.p99 = percentile(0.99);
			r.p999 = percentile(0.999);

			// The slowest frames, from the top: their average rate.
			const auto low = [&](double share)
			{
				u64 want = std::max<u64>(1, static_cast<u64>(share * static_cast<double>(r.n)));
				const u64 total = want;
				double ms = 0;

				for (u32 b = c_buckets; b-- > 0 && want;)
				{
					const u64 take = std::min<u64>(want, s.hist[b]);

					if (!take)
					{
						continue;
					}

					// The last bucket holds every frame of a second or more: their average.
					ms += b == c_buckets - 1 ? s.hist_over_ms * static_cast<double>(take) / static_cast<double>(s.hist[b]) : bucket_ms(b) * static_cast<double>(take);
					want -= take;
				}

				return ms > 0 ? 1000.0 * static_cast<double>(total) / ms : 0.0;
			};

			r.low1 = low(0.01);
			r.low01 = low(0.001);
			return r;
		}

		void prune_locked()
		{
			const std::string d = dir();
			std::vector<std::string> stems;

			for (const fs::dir_entry& e : fs::dir(d))
			{
				if (!e.is_directory && e.name.ends_with(".csv") && e.name != "index.csv")
				{
					stems.push_back(e.name.substr(0, e.name.size() - 4));
				}
			}

			if (stems.size() <= s_settings.keep)
			{
				return;
			}

			std::sort(stems.begin(), stems.end()); // the names begin with the date
			const usz drop = stems.size() - s_settings.keep;

			for (usz i = 0; i < drop; i++)
			{
				fs::remove_file(d + stems[i] + ".csv");
				fs::remove_file(d + stems[i] + ".log");
			}

			ps5::log::info("SESSION", "removed the %zu oldest session(s) (Session Log Keep: %u)", drop, s_settings.keep);
		}

		void index_row(const std::string& row)
		{
			const std::string path = dir() + "index.csv";
			const bool fresh = !fs::is_file(path);
			const int fd = open_append(path);

			if (fd < 0)
			{
				return;
			}

			if (fresh)
			{
				write_all(fd, std::string(c_index_columns) + "\n");
			}

			write_all(fd, row + "\n");
			close_file(fd);
		}

		// A second of the session, at `now` (on the session's clock), the game `state`.
		void sample_locked(session& s, double now_ms, run_state state)
		{
			const u64 cost0 = utils::get_tsc();
			const double span_s = std::max(0.001, (now_ms - s.last_ms) / 1000.0);
			const double at_s = now_ms / 1000.0;
			s.last_ms = now_ms;
			s.samples++;

			// The frames since the last row.
			s.second_ft.clear();
			const u64 head = s_head.load(std::memory_order_acquire);

			if (head - s.tail > c_ring)
			{
				s.tail = head - c_ring;
			}

			u64 frames = 0;
			double ft_sum = 0, ft_max = 0;

			for (; s.tail < head; s.tail++)
			{
				const u64 t = s_ring[s.tail % c_ring];

				if (t < s.tsc0)
				{
					continue; // a flip from before the session
				}

				frames++;

				if (!s.first_frame)
				{
					s.first_frame = true;
					s.first_frame_s = static_cast<double>(t - s.tsc0) / s.tsc_per_ms / 1000.0;
					event_line(s.log_fd, s.first_frame_s, "first frame");
				}

				if (s.last_flip)
				{
					const double ms = static_cast<double>(t - s.last_flip) / s.tsc_per_ms;
					s.second_ft.push_back(ms);
					ft_sum += ms;
					ft_max = std::max(ft_max, ms);
				}

				s.last_flip = t;
			}

			// Dropped frames against this second's median (or the last one's, when this second has too few frames to say).
			double median = s.prev_median;

			if (s.second_ft.size() >= 3)
			{
				std::vector<double> sorted = s.second_ft;
				std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
				median = sorted[sorted.size() / 2];
				s.prev_median = median;
			}

			u64 drops = 0, stutters = 0;

			for (const double ms : s.second_ft)
			{
				const u32 b = std::min<u32>(c_buckets - 1, static_cast<u32>(ms / c_bucket_ms));
				s.hist[b]++;

				if (b == c_buckets - 1)
				{
					s.hist_over_ms += ms;
				}

				if (median > 0 && ms > std::max(median * 1.5, median + 4.0))
				{
					drops++;
				}

				// A frame of a freeze's length is the freeze (counted as one below), not a stutter as well.
				if (ms >= s_settings.stutter_ms && ms < c_freeze_seconds * 1000.0)
				{
					stutters++;

					if (s.stutters + stutters <= c_stutter_lines)
					{
						event_line(s.log_fd, at_s, text("stutter: a frame of %.1f ms (the second's median %.1f ms)%s", ms, median,
							s.stutters + stutters == c_stutter_lines ? "; the next stutters are only counted" : ""));
					}
				}

				if (ms > s.max_ft)
				{
					s.max_ft = ms;
					s.max_ft_at = at_s;
				}
			}

			const double fps = static_cast<double>(frames) / span_s;
			s.frames += frames;
			s.drops += drops;
			s.stutters += stutters;

			if (state != run_state::paused)
			{
				s.active_s += span_s;

				if (s.first_frame)
				{
					s.playing_s += std::min(span_s, std::max(0.0, at_s - s.first_frame_s));
				}
			}

			// Seconds without a frame while the game runs (after its first frame): a freeze from the third on.
			if (state == run_state::running && s.first_frame && !frames)
			{
				if (++s.freeze_run == c_freeze_seconds)
				{
					s.freezes++;
					event_line(s.log_fd, at_s, text("freeze: no frame for %u s while the game runs (the hang watch logs the threads to logs/hang.log after Hang Watch Seconds)", c_freeze_seconds));
				}
			}
			else
			{
				if (s.freeze_run >= c_freeze_seconds)
				{
					s.freeze_total += s.freeze_run;
					s.freeze_longest = std::max(s.freeze_longest, s.freeze_run);
					event_line(s.log_fd, at_s, text("frames again after %u s without one%s", s.freeze_run, state == run_state::running ? "" : text(" (the game is %s now)", state_name(state)).c_str()));
				}

				s.freeze_run = 0;
			}

			if (state == run_state::running && s.first_frame && frames)
			{
				s.min_fps = std::min(s.min_fps, fps);
			}

			// No frame time across a pause: the first frame after it starts afresh.
			if (state == run_state::paused)
			{
				s.last_flip = 0;
			}

			// The CPU: the process (getrusage), and the program's threads by kind.
			const u64 part0 = utils::get_tsc();
			const double cpu_s = process_cpu_seconds();
			const double cores = s.last_cpu_s >= 0 && cpu_s >= 0 ? std::max(0.0, (cpu_s - s.last_cpu_s) / span_s) : 0.0;
			s.last_cpu_s = cpu_s;
			std::array<double, k_count> by_kind{};
			double workers = 0, pipeline_workers = 0; // of k_compile: is_compile_worker()'s, and those among them named "RSX..."
			double listed = 0, busiest = 0;
			std::string busiest_name;

			if (s_settings.threads && !s.scripted)
			{
				// The list without allocating, then each thread's clock: one kernel call a thread (list_threads() also asks each one's
				// priority and CPU mask: three, and 1.4 ms a second on the console with kstuff loaded).
				const usz listed_n = ps5::thread::list_handles(s.handles.data(), s.handles.size());

				for (usz i = 0; i < listed_n; i++)
				{
					const ps5::thread::handle_entry& t = s.handles[i];
					u64 ns = 0;

					if (!ps5::thread::thread_cpu_ns(t.handle, ns))
					{
						continue;
					}

					const u64 cpu_us = ns / 1000;
					thread_acc& acc = s.threads.at(t.id);
					const bool known = acc.seen != 0;
					std::memcpy(acc.name, t.name, sizeof(acc.name));
					acc.name[sizeof(acc.name) - 1] = 0;
					const u64 delta = known && cpu_us >= acc.last_us ? cpu_us - acc.last_us : 0;
					acc.last_us = cpu_us;
					acc.seen = s.samples;
					acc.total_us += delta;
					const double c = static_cast<double>(delta) / 1e6 / span_s;
					by_kind[kind_of(acc.name)] += c;
					listed += c;

					if (is_compile_worker(acc.name))
					{
						workers += c;
						pipeline_workers += acc.name[0] == 'R' ? c : 0.0;
					}

					if (c > busiest)
					{
						busiest = c;
						busiest_name = acc.name[0] ? acc.name : text("thread %llu", static_cast<unsigned long long>(t.id));
					}
				}

				// The threads that ended: out of the table; the busiest of them stay for the summary (TB11: the others did too, walked every row).
				s.threads.sweep(s.samples);
			}

			const double unlisted = std::max(0.0, cores - listed);

			// PS5SX3 TB19: the second for frame generation's Auto (ps5_launcher_framegen.h, gameplay_second): judged only when it was play. Without
			// the threads' clocks (the first row has no deltas yet) unknown: Auto judges every second, as before.
			// It keeps the two numbers its limits were chosen with, the compile workers among the RSX, SPU and PPU threads (kind_of).
			if (s_settings.threads && !s.scripted && s.samples > 1)
			{
				const double since_first = s.first_frame ? at_s - span_s - s.first_frame_s : -1.0;
				g_last_second.store(static_cast<u8>(ps5::launcher::gameplay_second(state == run_state::running, since_first, by_kind[k_rsx] + pipeline_workers,
					by_kind[k_compile] - workers)), std::memory_order_relaxed);
			}

			if (s.samples > 1)
			{
				s.cpu_sum += cores;
				s.cpu_samples++;
				s.cpu_peak = std::max(s.cpu_peak, cores);
			}

			// The memory: direct (the program's own allocations: guest memory, the title heap, the GPU driver's), flexible, and the GPU's.
			const u64 part1 = utils::get_tsc();
			// TB11 (ps5_sessionlog_rows.h): no wait for the backend's lock (its last values while the game's threads hold it), the ledger's live
			// bytes as a counter, the kernel's two map queries every 10th row.
			if (ps5::mem::stats ms{}; ps5::mem::try_get_stats(ms))
			{
				s.guest_last = ms.committed_bytes + ms.shm_bytes;
			}

			const u64 guest = s.guest_last;
			ps5_heap_stats_t heap{};
			ps5_heap_stats(&heap);
			const u64 direct = ps5::mem::ledger_live_bytes();

			if (s.kernel_queries.due())
			{
				const u64 q0 = utils::get_tsc();
				sceKernelAvailableFlexibleMemorySize(&s.flex_free_last);
				s64 largest_start = 0;
				sceKernelAvailableDirectMemorySize(0, sceKernelGetDirectMemorySize(), 64 * 1024, &largest_start, &s.largest_last);
				const double q_ms = static_cast<double>(utils::get_tsc() - q0) / s_tsc_per_ms.load();

				if (s.kernel_queries.took(q_ms) && !s.scripted)
				{
					ps5::log::warning("SESSION", "the kernel's memory queries took %.1f ms in one row: asked every %u rows from now on", q_ms, s.kernel_queries.slow_every);
				}
			}

			const size_t flex_free = s.flex_free_last;
			const size_t largest = s.largest_last;
			const u64 vram = s_vram_used.load(std::memory_order_relaxed);
			const double vram_load = s_vram_load.load(std::memory_order_relaxed) / 10.0;
			g_vram_wanted.store(true, std::memory_order_relaxed);

			s.direct_peak = std::max(s.direct_peak, direct);
			s.guest_peak = std::max(s.guest_peak, guest);
			s.heap_peak = std::max<u64>(s.heap_peak, heap.mapped_bytes);
			s.vram_peak = std::max(s.vram_peak, vram);
			s.flex_min = std::min<u64>(s.flex_min, flex_free);

			// TB6: the renderer's memory (relaxed atomics and RADV's counter: no call to the renderer from here).
			const ps5::rsxmem::snapshot rsx_mem = ps5::rsxmem::read();
			s.pipelines_peak = std::max(s.pipelines_peak, rsx_mem.pipelines);
			s.staging_peak = std::max(s.staging_peak, rsx_mem.staging_bytes);
			s.radv_peak = std::max(s.radv_peak, rsx_mem.radv_bytes);
			s.vk_peak = std::max(s.vk_peak, rsx_mem.vk_bytes);

			if (!s.base_taken && s.first_frame && at_s >= s.first_frame_s + 60.0)
			{
				s.base_taken = true;
				s.base_heap = heap.mapped_bytes;
				s.base_made = rsx_mem.pipelines_made;
			}

			s.last_heap = heap.mapped_bytes;
			s.last_made = rsx_mem.pipelines_made;

			// TB8: what reached the storage since the last row (every file of the title's, ps5/filesystem/ps5_fswrites.h), and what the system
			// cache holds (ps5/filesystem/ps5_memory_cache.h).
			const u64 written_now = ps5::fswrites::total();
			const u64 written = written_now - s.written_last;
			s.written_last = written_now;
			const ps5::syscache::counters held = ps5::syscache::read();
			s.syscache_peak = std::max(s.syscache_peak, held.memory_bytes);
			s.syscache_spill_peak = std::max(s.syscache_spill_peak, held.spill_bytes);

			// TB19: the RSX thread's busy share (relaxed loads of what it published: ps5/video/ps5_rsx_memory.h).
			const double rsx_busy = s.rsx_busy.row(ps5::rsxmem::g_counters.rsx_idle_us.load(std::memory_order_relaxed),
				ps5::rsxmem::g_counters.rsx_idle_since_us.load(std::memory_order_relaxed), get_system_time());
			const std::string rsx_busy_text = rsx_busy < 0 ? std::string() : text("%.2f", rsx_busy);

			// Where the RSX thread's second went (ps5/video/ps5_rsx_time.h): added up for the minute's line, and by its frame rate for the summary.
			const time_split split = s.split.row(s.rsx_busy.idle_share, ps5::rsxtime::read(utils::get_tsc()));
			s.by_rate.row(at_s, span_s, state == run_state::running, fps, static_cast<double>(frames), static_cast<double>(rsx_mem.pipelines), split);

			if (split.known && state == run_state::running && s.first_frame)
			{
				s.minute.split.add(span_s, static_cast<double>(frames), 0, split);
			}

			// The row (what it cost goes into the next one: the write is part of it).
			const u64 part2 = utils::get_tsc();
			const double row_us = s.samples > 1 ? s.row_us_sum / (s.samples - 1) : 0.0;
			const auto mib = [](u64 b) { return static_cast<double>(b) / 1048576.0; };
			const std::string row = text("%.1f,%s,%.1f,%llu,%.2f,%.2f,%.2f,%llu,%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%s,%.0f,%.0f,%.0f,%.0f,%.0f,%.0f,%.1f,%.0f,"
				"%lld,%.1f,%lld,%.0f,%.0f,%.0f,%.0f,%.0f,%.1f,%.1f,%.1f,%s%s\n",
				at_s, state_name(state), fps, static_cast<unsigned long long>(frames), s.second_ft.empty() ? 0.0 : ft_sum / s.second_ft.size(), median, ft_max,
				static_cast<unsigned long long>(drops), static_cast<unsigned long long>(stutters), cores, by_kind[k_ppu], by_kind[k_spu], by_kind[k_rsx], by_kind[k_compile],
				by_kind[k_audio], by_kind[k_other], unlisted, busiest, field(busiest_name, 40).c_str(), mib(direct), mib(guest), mib(heap.mapped_bytes), mib(flex_free),
				mib(largest), mib(vram), vram_load, row_us, static_cast<long long>(rsx_mem.pipelines), mib(static_cast<u64>(std::max<s64>(rsx_mem.staging_bytes, 0))),
				static_cast<long long>(rsx_mem.subpools), mib(rsx_mem.radv_bytes), mib(rsx_mem.vk_bytes), mib(rsx_mem.tex_bytes), mib(rsx_mem.rtt_bytes),
				static_cast<double>(written) / 1024.0, mib(written_now - s.written0), mib(held.memory_bytes), mib(held.spill_bytes),
				rsx_busy_text.c_str(), split.fields().c_str());
			s.pending += row;

			if (s.samples % c_write_rows == 0)
			{
				write_all(s.csv_fd, s.pending);
				s.pending.clear();
			}

			const u64 part3 = utils::get_tsc();

			// A summary every minute in the .log.
			minute_acc& m = s.minute;
			m.seconds++;
			m.frames += frames;
			m.drops += drops;
			m.stutters += stutters;
			m.cpu += cores;
			m.max_ft = std::max(m.max_ft, ft_max);
			m.written += written;

			if (state == run_state::running && s.first_frame)
			{
				m.min_fps = std::min(m.min_fps, fps);
				m.max_fps = std::max(m.max_fps, fps);
			}

			if (m.seconds >= 60)
			{
				s.minutes++;
				event_line(s.log_fd, at_s, text("minute %u: %.1f fps (lowest second %.0f, highest %.0f), longest frame %.1f ms, %llu dropped, %llu stutter(s); CPU %.2f cores; "
					"direct memory %.0f MiB, GPU memory %.0f MiB, flexible free %.0f MiB; written %.1f MiB%s",
					s.minutes, static_cast<double>(m.frames) / (at_s - m.start_s), m.min_fps > 1e8 ? 0.0 : m.min_fps, m.max_fps, m.max_ft, static_cast<unsigned long long>(m.drops),
					static_cast<unsigned long long>(m.stutters), m.cpu / m.seconds, mib(direct), mib(vram), mib(flex_free), mib(m.written),
					m.split.frames > 0 ? ("; RSX thread: " + m.split.text()).c_str() : ""));
				m = minute_acc{};
				m.start_s = at_s;
			}

			const double took_us = static_cast<double>(utils::get_tsc() - cost0) / s_tsc_per_ms.load() * 1000.0;

			if (!s.scripted)
			{
				s.row_us_sum += took_us;
				s.row_us_max = std::max(s.row_us_max, took_us);
				const double us_per_tick = 1000.0 / s_tsc_per_ms.load();
				s.part_us[0] += static_cast<double>(part1 - part0) * us_per_tick;
				s.part_us[1] += static_cast<double>(part2 - part1) * us_per_tick;
				s.part_us[2] += static_cast<double>(part3 - part2) * us_per_tick;
				s.part_max[0] = std::max(s.part_max[0], static_cast<double>(part1 - part0) * us_per_tick);
				s.part_max[1] = std::max(s.part_max[1], static_cast<double>(part2 - part1) * us_per_tick);
				s.part_max[2] = std::max(s.part_max[2], static_cast<double>(part3 - part2) * us_per_tick);
			}
		}

		std::vector<std::string> summary_lines(session& s, const char* reason, const std::string& detail, double secs)
		{
			const frame_summary f = summarize_frames(s);
			const auto mib = [](u64 b) { return static_cast<double>(b) / 1048576.0; };
			std::vector<std::string> out;
			out.push_back(text("end: %s%s%s after %.1f s", reason, detail.empty() ? "" : ": ", detail.c_str(), secs));
			out.push_back(s.first_frame ? text("summary: %llu frames, %.1f fps on average (%.1f s from the first frame on, not paused), first frame at %.1f s; 1%% low %.1f fps, 0.1%% low %.1f fps; lowest second %.0f fps",
				static_cast<unsigned long long>(s.frames), s.playing_s > 0 ? static_cast<double>(s.frames) / s.playing_s : 0.0, s.playing_s, s.first_frame_s, f.low1, f.low01,
				s.min_fps > 1e8 ? 0.0 : s.min_fps) : text("summary: no frame was flipped in %.1f s", secs));
			out.push_back(text("summary: frame times: median %.2f ms, 90%% under %.2f, 99%% under %.2f, 99.9%% under %.2f, longest %.1f ms (at %.1f s)", f.p50, f.p90, f.p99, f.p999,
				s.max_ft, s.max_ft_at));
			out.push_back(text("summary: %llu dropped frame(s), %llu stutter(s) of %u ms or more, %u freeze(s) of %u s or more (%u s in all, the longest %u s)",
				static_cast<unsigned long long>(s.drops), static_cast<unsigned long long>(s.stutters), s_settings.stutter_ms, s.freezes, c_freeze_seconds,
				s.freeze_total + (s.freeze_run >= c_freeze_seconds ? s.freeze_run : 0), std::max(s.freeze_longest, s.freeze_run >= c_freeze_seconds ? s.freeze_run : 0u)));

			for (const std::string& line : s.by_rate.lines())
			{
				out.push_back("summary: " + line);
			}

			out.push_back(text("summary: CPU %.2f cores on average, %.2f at the most (the console gives a title 13 CPUs)", s.cpu_samples ? s.cpu_sum / s.cpu_samples : 0.0, s.cpu_peak));

			if (!s.threads.empty() && s.last_ms > 0)
			{
				std::vector<const thread_acc*> top = s.threads.all();

				std::sort(top.begin(), top.end(), [](const thread_acc* a, const thread_acc* b) { return a->total_us > b->total_us; });
				std::string busiest;

				for (usz i = 0; i < std::min<usz>(8, top.size()); i++)
				{
					busiest += text("%s\"%s\" %.2f", i ? ", " : "", top[i]->name, static_cast<double>(top[i]->total_us) / 1e6 / (s.last_ms / 1000.0));
				}

				out.push_back("summary: the busiest threads (cores on average): " + busiest);
			}

			out.push_back(text("summary: memory at the most: direct %.0f MiB (guest %.0f, title heap %.0f), GPU %.0f MiB; flexible free at the least %.0f MiB",
				mib(s.direct_peak), mib(s.guest_peak), mib(s.heap_peak), mib(s.vram_peak), s.flex_min == ~0ull ? 0.0 : mib(s.flex_min)));

			// TB8 (ps5/filesystem/ps5_fswrites.h, ps5_memory_cache.h).
			const u64 written_total = ps5::fswrites::total();
			out.push_back(text("summary: %.1f MiB written to storage (%.1f MiB since the title started); the system cache at the most %.1f MiB in memory and %.1f MiB "
				"in its spill file", mib(written_total - s.written0), mib(written_total), mib(s.syscache_peak), mib(s.syscache_spill_peak)));

			// TB6 (ps5/video/ps5_rsx_memory.h): the renderer's memory, and what the title heap grew for each pipeline made from a minute after the first
			// frame on (TB5: about 1800 KiB a pipeline, nearly all of it two descriptor sets' staging arrays; with the fix what is left of a pipeline's
			// cost: RADV's pipeline and shaders, RPCS3's program, 35 KiB of staging).
			{
				std::string growth;

				if (s.base_taken && s.last_made >= s.base_made + 20)
				{
					const u64 made = s.last_made - s.base_made;
					const double grown = static_cast<double>(s.last_heap) - static_cast<double>(s.base_heap);
					growth = text("; from a minute after the first frame on the title heap grew %.0f MiB while %llu pipelines were made (%.0f KiB a pipeline)", grown / 1048576.0,
						static_cast<unsigned long long>(made), grown / 1024.0 / static_cast<double>(made));
				}

				out.push_back(text("summary: the renderer at the most: %lld pipelines, descriptor staging %.1f MiB, RADV buffers %.0f MiB, RPCS3's Vulkan memory %.0f MiB%s",
					static_cast<long long>(s.pipelines_peak), mib(static_cast<u64>(std::max<s64>(s.staging_peak, 0))), mib(s.radv_peak), mib(s.vk_peak), growth.c_str()));
			}
			const double n = std::max<double>(1, s.samples);
			out.push_back(text("summary: the session log cost %.0f us a second on average (%.0f at the most): the threads' clocks %.0f (most %.0f), the memory's calls %.0f "
				"(most %.0f), the file %.0f (most %.0f) (on the frontend's loop, not the game's threads)", s.samples > 1 ? s.row_us_sum / (s.samples - 1) : 0.0, s.row_us_max,
				s.part_us[0] / n, s.part_max[0], s.part_us[1] / n, s.part_max[1], s.part_us[2] / n, s.part_max[2]));

			// TB14.4: the writer thread's side (the file's cost above is only the queue's now).
			const ps5::async_append::queue::counts w = writer().read();
			out.push_back(text("summary: the session log's writer thread: the longest write %.0f ms; %llu write(s) dropped (%.1f KiB) while it was behind the storage, "
				"%llu refused", static_cast<double>(w.longest_us) / 1000.0, static_cast<unsigned long long>(w.dropped_writes), static_cast<double>(w.dropped_bytes) / 1024.0,
				static_cast<unsigned long long>(w.failed_writes)));

			index_row(text("%s,%s,%s,%.1f,%s,%s,%llu,%.1f,%.1f,%.1f,%.2f,%.2f,%.1f,%llu,%llu,%u,%.2f,%.2f,%.0f,%.0f,%.0f,%s,%.1f", s.start_utc.c_str(), field(s.title_id, 16).c_str(),
				field(s.title, 60).c_str(), secs, field(reason, 40).c_str(), field(detail, 120).c_str(), static_cast<unsigned long long>(s.frames),
				s.playing_s > 0 ? static_cast<double>(s.frames) / s.playing_s : 0.0, f.low1, f.low01, f.p50, f.p99, s.max_ft, static_cast<unsigned long long>(s.drops),
				static_cast<unsigned long long>(s.stutters), s.freeze_total + (s.freeze_run >= c_freeze_seconds ? s.freeze_run : 0), s.cpu_samples ? s.cpu_sum / s.cpu_samples : 0.0,
				s.cpu_peak, mib(s.direct_peak), mib(s.vram_peak), s.flex_min == ~0ull ? 0.0 : mib(s.flex_min), (s.stem + ".csv").c_str(), mib(written_total - s.written0)));
			return out;
		}

		void end_locked(const char* reason, const std::string& detail)
		{
			if (!s_session)
			{
				return;
			}

			session& s = *s_session;
			g_on.store(false);
			g_last_second.store(0, std::memory_order_relaxed); // PS5SX3 TB19: unknown again
			s_events_fd.store(-1);
			const double secs = s.scripted ? s.last_ms / 1000.0 : std::chrono::duration<double>(std::chrono::steady_clock::now() - s.wall0).count();

			for (const std::string& line : summary_lines(s, reason, detail, secs))
			{
				event_line(s.log_fd, secs, line);

				if (!s.scripted)
				{
					ps5::log::info("SESSION", "%s", line.c_str());
				}
			}

			write_all(s.csv_fd, s.pending);
			s.pending.clear();
			close_file(s.csv_fd);
			close_file(s.log_fd);

			// TB14.4: written out before the session is over (the next start, and the self-test, read the files again).
			if (!writer().drain(c_drain_wait) && !s.scripted)
			{
				ps5::log::warning("SESSION", "the session's files were not all written within %lld ms (the storage is slow): the rest follows",
					static_cast<long long>(c_drain_wait.count()));
			}
			fs::remove_file(dir() + "open.txt");

			if (!s.scripted)
			{
				ps5::log::info("SESSION", "logs/sessions/%s.csv and .log", s.stem.c_str());
			}

			s_session.reset();
			prune_locked();
		}

		bool begin_locked(const std::string& title_id, const std::string& title, const std::string& about, bool scripted, u64 tsc0, double tsc_per_ms)
		{
			if (s_session)
			{
				end_locked("replaced", "a new session began before this one ended");
			}

			const std::string d = dir();
			fs::create_path(d);
			auto s = std::make_unique<session>();
			s->scripted = scripted;
			s->start_utc = utc_text("%Y-%m-%d %H:%M:%S");
			s->title_id = title_id.empty() ? "UNKNOWN" : title_id;
			s->title = title;
			s->stem = utc_text("%Y%m%d-%H%M%S") + "_" + field(s->title_id, 16);

			for (char& c : s->stem)
			{
				c = (c == ' ' || c == '/' || c == '\\' || c == ':') ? '_' : c;
			}

			// Two sessions in one second: the second gets a suffix.
			for (int n = 2; fs::is_file(d + s->stem + ".csv") && n < 100; n++)
			{
				s->stem = s->stem.substr(0, s->stem.find('+')) + "+" + std::to_string(n);
			}

			s->csv_fd = open_append(d + s->stem + ".csv");
			s->log_fd = open_append(d + s->stem + ".log");

			if (s->csv_fd < 0 || s->log_fd < 0)
			{
				ps5::log::error("SESSION", "cannot write %s%s.csv/.log (errno %d): no session log for this game", d.c_str(), s->stem.c_str(), errno);

				if (s->csv_fd >= 0)
				{
					::close(s->csv_fd);
				}

				if (s->log_fd >= 0)
				{
					::close(s->log_fd);
				}

				return false;
			}

			write_all(s->csv_fd, std::string(c_columns) + "\n");
			write_all(s->log_fd, text("session %s: %s \"%s\", started %s UTC\n", s->stem.c_str(), s->title_id.c_str(), s->title.c_str(), s->start_utc.c_str()));

			if (!about.empty())
			{
				write_all(s->log_fd, about + "\n");
			}

			write_all(s->log_fd, text("the session log: a row a second in %s.csv; stutters are frames of %u ms or more; %s\n", s->stem.c_str(), s_settings.stutter_ms,
				s_settings.threads ? "threads by kind" : "no threads (Session Log Threads: false)"));
			write_all(s->log_fd, "\"RSX thread\" in the lines below says where a frame's time went on the graphics thread: game = it had nothing to do until the game sent more, "
				"limit = the frame limit, GPU = it waited for the graphics chip, display = it waited for the screen and not for the chip, drawing = the rest: its own work, "
				"or, when cpu_rsx is low, sleep in the driver or at a lock; shaders (new ones), textures and vertices (uploads) are its own work too, counted apart; "
				"offload = it waited for the helper thread of Multithreaded RSX, delay = Driver Wake-Up Delay. After these: the other threads' waits for the graphics "
				"chip (the game's, or the helper thread's), and in how many seconds frame generation showed pictures and how much of GPU and display was a wait for a "
				"free picture with it\n");

			if (const fs::file marker{d + "open.txt", fs::rewrite})
			{
				marker.write(s->stem + "\n");
			}

			s->tsc0 = tsc0;
			s->wall0 = std::chrono::steady_clock::now();
			s->tsc_per_ms = tsc_per_ms;
			s->next_tsc = tsc0 + static_cast<u64>(tsc_per_ms * 1000);
			s->written0 = ps5::fswrites::total();
			s->written_last = s->written0;

			// The threads' CPU time so far: the first row has its own second's.
			s->handles.resize(1024);

			if (!scripted && s_settings.threads)
			{
				const usz listed_n = ps5::thread::list_handles(s->handles.data(), s->handles.size());

				for (usz i = 0; i < listed_n; i++)
				{
					if (u64 ns = 0; ps5::thread::thread_cpu_ns(s->handles[i].handle, ns))
					{
						thread_acc& acc = s->threads.at(s->handles[i].id);
						std::memcpy(acc.name, s->handles[i].name, sizeof(acc.name));
						acc.name[sizeof(acc.name) - 1] = 0;
						acc.last_us = ns / 1000;
						acc.seen = 1;
					}
				}
			}
			s->tail = s_head.load(std::memory_order_acquire);
			s->last_cpu_s = scripted ? -1.0 : process_cpu_seconds();
			s->second_ft.reserve(1024);
			s_tsc_per_ms.store(tsc_per_ms);
			s_begin_tsc.store(tsc0);
			s_events_fd.store(s->log_fd);
			s_vram_used.store(0);
			s_vram_load.store(0);
			g_vram_wanted.store(true);
			// PS5SX3 TB19: with the threads' clocks, "not play" until the second row says (the first 20 s after the first frame are not judged
			// anyway); without them unknown: every second judged
			g_last_second.store(s_settings.threads && !scripted ? 2 : 0, std::memory_order_relaxed);

			if (!scripted)
			{
				ps5::log::info("SESSION", "logs/sessions/%s.csv: a row a second, events in its .log", s->stem.c_str());
			}

			s_session = std::move(s);
			g_on.store(true);
			return true;
		}

		// The TSC's rate over 20 ms of the steady clock, to start with (tick() measures it again over the session; RPCS3's own estimate,
		// utils::get_tsc_freq(), was 1.75 times off on a host).
		double tsc_per_ms()
		{
			const auto w0 = std::chrono::steady_clock::now();
			const u64 t0 = utils::get_tsc();
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			const u64 t1 = utils::get_tsc();
			const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
			return ms > 0 ? static_cast<double>(t1 - t0) / ms : 1.6e6;
		}

		// A CSV file's rows as fields, by the header's names.
		struct csv_rows
		{
			std::vector<std::string> names;
			std::vector<std::vector<std::string>> rows;

			int column(std::string_view name) const
			{
				for (usz i = 0; i < names.size(); i++)
				{
					if (names[i] == name)
					{
						return static_cast<int>(i);
					}
				}

				return -1;
			}

			double number(const std::vector<std::string>& row, int c) const
			{
				return c >= 0 && static_cast<usz>(c) < row.size() ? std::strtod(row[c].c_str(), nullptr) : 0.0;
			}
		};

		std::vector<std::string> split(std::string_view line, char sep)
		{
			std::vector<std::string> out;
			usz start = 0;

			while (true)
			{
				const usz end = line.find(sep, start);
				out.emplace_back(line.substr(start, end == umax ? line.npos : end - start));

				if (end == umax)
				{
					return out;
				}

				start = end + 1;
			}
		}

		csv_rows read_csv(const std::string& path)
		{
			csv_rows r;
			std::string data;

			if (const fs::file f{path})
			{
				data = f.to_string();
			}

			bool first = true;

			for (const std::string& line : split(data, '\n'))
			{
				if (line.empty())
				{
					continue;
				}

				if (first)
				{
					r.names = split(line, ',');
					first = false;
				}
				else
				{
					r.rows.push_back(split(line, ','));
				}
			}

			return r;
		}

		// TB8: index.csv has a column more (written_mib, at the end). An index written before keeps its rows, each with an empty field for every
		// column it did not have, under the header of now: every row has as many fields as the header. One that is not an older index of the
		// same layout goes aside (index-<UTC time>.old) and a new one starts.
		void upgrade_index_locked()
		{
			const std::string path = dir() + "index.csv";
			std::string text_now;

			if (const fs::file f{path})
			{
				text_now = f.to_string();
			}

			const usz eol = text_now.find('\n');
			const std::string head = text_now.substr(0, eol);

			if (text_now.empty() || head == c_index_columns)
			{
				return;
			}

			const usz old_n = split(head, ',').size();
			const usz new_n = split(c_index_columns, ',').size();

			if (head.empty() || old_n >= new_n || !std::string_view(c_index_columns).starts_with(head + ","))
			{
				const std::string aside = dir() + "index-" + utc_text("%Y%m%d-%H%M%S") + ".old";
				const bool moved = fs::rename(path, aside, true);
				ps5::log::warning("SESSION", "index.csv's columns are not this build's: %s", moved ? ("it is now " + aside + "; a new index starts").c_str() : "it could not be moved aside");
				return;
			}

			std::string out = std::string(c_index_columns) + "\n";
			const std::string pad(new_n - old_n, ',');
			usz rows = 0;

			for (const std::string& line : split(eol == umax ? std::string_view{} : std::string_view(text_now).substr(eol + 1), '\n'))
			{
				if (!line.empty())
				{
					out += line + pad + "\n";
					rows++;
				}
			}

			// The new text beside the old, then over it in one rename.
			if (fs::write_file(path + ".new", fs::rewrite, out) && fs::rename(path + ".new", path, true))
			{
				ps5::log::info("SESSION", "index.csv: %zu row(s) written before its column written_mib keep that field empty", rows);
			}
			else
			{
				ps5::log::warning("SESSION", "index.csv could not get its column written_mib: its rows from now on have one field more than its header");
			}
		}

		// The previous start's session that has no end: closed from its rows and its .log.
		void recover_locked()
		{
			const std::string d = dir();
			std::string stem;

			if (const fs::file marker{d + "open.txt"})
			{
				stem = marker.to_string();
			}
			else
			{
				return;
			}

			while (!stem.empty() && (stem.back() == '\n' || stem.back() == '\r' || stem.back() == ' '))
			{
				stem.pop_back();
			}

			fs::remove_file(d + "open.txt");

			if (stem.empty() || stem.find('/') != umax || !fs::is_file(d + stem + ".csv"))
			{
				return;
			}

			std::string log;

			if (const fs::file f{d + stem + ".log"})
			{
				log = f.to_string();
			}

			const csv_rows csv = read_csv(d + stem + ".csv");
			const int c_t = csv.column("t_s"), c_frames = csv.column("frames"), c_state = csv.column("state"), c_drops = csv.column("drops"),
			          c_stut = csv.column("stutters"), c_max = csv.column("ft_max_ms"), c_cpu = csv.column("cpu_cores"), c_direct = csv.column("direct_mib"),
			          c_vram = csv.column("vram_mib"), c_flex = csv.column("flex_free_mib"), c_p50 = csv.column("ft_p50_ms"), c_written = csv.column("written_total_mib"),
			          c_fps = csv.column("fps"), c_pipelines = csv.column("pipelines");
			std::array<int, sp_count> c_split{};
			std::transform(k_split_columns.begin(), k_split_columns.end(), c_split.begin(), [&](const char* name) { return csv.column(name); });
			split_by_rate by_rate;
			double secs = 0, frames = 0, active = 0, drops = 0, stutters = 0, max_ft = 0, cpu = 0, cpu_peak = 0, direct = 0, vram = 0, flex = 1e12, last_t = 0, written = 0;
			u32 freeze = 0, run = 0, cpu_n = 0;
			std::string last_state;
			std::vector<double> medians;

			for (const auto& row : csv.rows)
			{
				const double t = csv.number(row, c_t);
				const double n = csv.number(row, c_frames);
				const std::string state = c_state >= 0 && static_cast<usz>(c_state) < row.size() ? row[c_state] : "";
				secs = t;
				frames += n;

				if (state != "paused" && frames > n)
				{
					active += t - last_t; // from the first frame on
				}

				// The RSX thread's time, as sample_locked() adds it up (the columns are empty while unknown, and a session of 1.0 has none).
				const auto filled = [&](int c) { return c >= 0 && static_cast<usz>(c) < row.size() && !row[c].empty(); };
				time_split split{.known = filled(c_split[sp_game]), .framegen = filled(c_split[sp_framegen])};
				std::transform(c_split.begin(), c_split.end(), split.of.begin(), [&](int c) { return csv.number(row, c) / 100.0; });
				by_rate.row(t, t - last_t, state == "running", csv.number(row, c_fps), n, csv.number(row, c_pipelines), split);

				last_t = t;
				drops += csv.number(row, c_drops);
				stutters += csv.number(row, c_stut);
				max_ft = std::max(max_ft, csv.number(row, c_max));
				cpu += csv.number(row, c_cpu);
				cpu_n++;
				cpu_peak = std::max(cpu_peak, csv.number(row, c_cpu));
				direct = std::max(direct, csv.number(row, c_direct));
				vram = std::max(vram, csv.number(row, c_vram));
				flex = std::min(flex, csv.number(row, c_flex));
				written = std::max(written, csv.number(row, c_written));
				last_state = state;

				if (n > 0 && csv.number(row, c_p50) > 0)
				{
					medians.push_back(csv.number(row, c_p50));
				}

				run = state == "running" && n == 0 && frames > 0 ? run + 1 : 0;
				freeze += run == c_freeze_seconds ? c_freeze_seconds : run > c_freeze_seconds ? 1 : 0;
			}

			std::sort(medians.begin(), medians.end());

			// Why it has no end: a fatal error was written, the last rows had no frames (a hang), or nothing says (the PS button, a kill,
			// the power).
			const usz fatal_at = log.rfind("fatal: ");
			std::string reason, detail;

			if (fatal_at != umax)
			{
				reason = "crash";
				detail = log.substr(fatal_at + 7, log.find('\n', fatal_at) - fatal_at - 7);
			}
			else if (run >= c_freeze_seconds)
			{
				reason = "hang";
				detail = text("no frame in the last %u s of rows, then the title was closed or killed", run);
			}
			else
			{
				reason = "no end";
				detail = "no closing line and no fatal error: the title was closed from the PS button, killed, or the power went";
			}

			const std::string start_utc = stem.size() >= 15 ? text("%s-%s-%s %s:%s:%s", stem.substr(0, 4).c_str(), stem.substr(4, 2).c_str(), stem.substr(6, 2).c_str(),
				stem.substr(9, 2).c_str(), stem.substr(11, 2).c_str(), stem.substr(13, 2).c_str()) : stem;
			const usz us = stem.find('_');
			const std::string title_id = us != umax ? stem.substr(us + 1) : "";
			std::string title;

			if (const usz q = log.find('"'); q != umax && q < log.find('\n'))
			{
				title = log.substr(q + 1, log.find('"', q + 1) - q - 1);
			}

			if (const int fd = open_append(d + stem + ".log"); fd >= 0)
			{
				event_line(fd, secs, text("end (found at the next start, from the rows): %s: %s; %d row(s), the last state %s", reason.c_str(), detail.c_str(),
					static_cast<int>(csv.rows.size()), last_state.empty() ? "none" : last_state.c_str()));
				event_line(fd, secs, text("summary (from the rows): %.0f frames, %.1f fps on average, %.0f dropped, %.0f stutter(s), longest frame %.1f ms, %u s frozen; "
					"CPU %.2f cores on average, %.2f at the most; direct memory at the most %.0f MiB, GPU %.0f MiB",
					frames, active > 0 ? frames / active : 0.0, drops, stutters, max_ft, freeze, cpu_n ? cpu / cpu_n : 0.0, cpu_peak, direct, vram));

				for (const std::string& line : by_rate.lines())
				{
					event_line(fd, secs, "summary (from the rows): " + line);
				}

				close_file(fd);
			}

			// (A session from before TB8 has no written_total_mib: its written_mib stays empty.)
			index_row(text("%s,%s,%s,%.1f,%s,%s,%.0f,%.1f,,,%.2f,,%.1f,%.0f,%.0f,%u,%.2f,%.2f,%.0f,%.0f,%.0f,%s,%s", start_utc.c_str(), field(title_id, 16).c_str(),
				field(title, 60).c_str(), secs, reason.c_str(), field(detail, 120).c_str(), frames, active > 0 ? frames / active : 0.0,
				medians.empty() ? 0.0 : medians[medians.size() / 2], max_ft, drops, stutters, freeze, cpu_n ? cpu / cpu_n : 0.0, cpu_peak, direct, vram,
				flex > 1e11 ? 0.0 : flex, (stem + ".csv").c_str(), c_written >= 0 ? text("%.1f", written).c_str() : ""));
			ps5::log::warning("SESSION", "the last session (%s) had no end: %s (%s); closed now from its %zu row(s)", stem.c_str(), reason.c_str(), detail.c_str(), csv.rows.size());
		}
	}

	void configure(const settings& s)
	{
		busy_guard lock(true);
		s_settings = s;
		s_settings.keep = std::max<u32>(1, s_settings.keep);
		s_settings.stutter_ms = std::max<u32>(1, s_settings.stutter_ms);

		// The previous start's session is closed whether or not this start logs sessions (the index first gets this build's columns).
		upgrade_index_locked();
		recover_locked();

		if (s_settings.on)
		{
			ps5::log::info("SESSION", "on: every game's run in logs/sessions/ (a row a second, its events, an index), the last %u kept; stutters from %u ms%s",
				s_settings.keep, s_settings.stutter_ms, s_settings.threads ? ", threads by kind" : "");
		}
		else
		{
			ps5::log::info("SESSION", "off (Session Log: false)");
		}
	}

	const settings& get()
	{
		return s_settings;
	}

	void flip_slow()
	{
		// One writer: the RSX thread.
		const u64 h = s_head.load(std::memory_order_relaxed);
		s_ring[h % c_ring] = utils::get_tsc();
		s_head.store(h + 1, std::memory_order_release);
	}

	void note_vram(u64 used_bytes, u64 total_bytes, float load_percent)
	{
		s_vram_used.store(used_bytes, std::memory_order_relaxed);
		s_vram_total.store(total_bytes, std::memory_order_relaxed);
		s_vram_load.store(static_cast<u32>(std::clamp(load_percent, 0.f, 1000.f) * 10.f), std::memory_order_relaxed);
	}

	void begin(const std::string& title_id, const std::string& title, const std::string& about)
	{
		if (!s_settings.on)
		{
			return;
		}

		busy_guard lock(true);
		begin_locked(title_id, title, about, false, utils::get_tsc(), tsc_per_ms());
	}

	void tick()
	{
		if (!g_on.load(std::memory_order_relaxed))
		{
			return;
		}

		busy_guard lock(true);

		if (!s_session || s_session->scripted)
		{
			return;
		}

		session& s = *s_session;
		const u64 now = utils::get_tsc();

		if (now < s.next_tsc)
		{
			return;
		}

		// The row's time from the steady clock, and the TSC's rate again over the whole session (the frame times use it).
		const double now_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s.wall0).count();

		if (now_ms >= 2000)
		{
			s.tsc_per_ms = static_cast<double>(now - s.tsc0) / now_ms;
			s_tsc_per_ms.store(s.tsc_per_ms);
		}

		const u64 second = static_cast<u64>(s.tsc_per_ms * 1000);
		s.next_tsc += second;

		if (s.next_tsc <= now)
		{
			s.next_tsc = now + second; // the loop was away for more than a second: no rows to catch up with
		}

		const bool compiling = (g_progr_ftotal.load() && g_progr_fdone.load() < g_progr_ftotal.load()) || (g_progr_ptotal.load() && g_progr_pdone.load() < g_progr_ptotal.load());
		const run_state state = Emu.IsPaused() ? run_state::paused : compiling ? run_state::compiling : Emu.IsRunning() ? run_state::running : run_state::loading;
		sample_locked(s, now_ms, state);
	}

	void event(const char* fmt, ...)
	{
		const int fd = s_events_fd.load();

		if (fd < 0)
		{
			return;
		}

		char buf[768];
		va_list args;
		va_start(args, fmt);
		const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		event_line(fd, seconds_now(), std::string_view(buf, n < 0 ? 0 : std::min<usz>(n, sizeof(buf) - 1)));
	}

	void event_text(std::string_view line)
	{
		const int fd = s_events_fd.load();

		if (fd < 0)
		{
			return;
		}

		char head[32];
		const int n = std::snprintf(head, sizeof(head), "+%8.1f s  ", seconds_now());
		std::string out(head, n < 0 ? 0 : std::min<usz>(n, sizeof(head) - 1));
		out += line;

		// One event, one line.
		std::replace(out.begin(), out.end(), '\n', ' ');
		std::replace(out.begin(), out.end(), '\r', ' ');
		out += '\n';
		write_all(fd, out);
	}

	std::string quote(std::string_view s)
	{
		std::string out = "\"";
		out.reserve(s.size() + 2);

		for (const char ch : s)
		{
			const u8 c = static_cast<u8>(ch);

			if (c == '"' || c == '\\')
			{
				out += '\\';
				out += ch;
			}
			else if (c < 0x20 || c == 0x7f)
			{
				char esc[8];
				std::snprintf(esc, sizeof(esc), "\\u%04x", c);
				out += esc;
			}
			else
			{
				out += ch; // (UTF-8 as it is)
			}
		}

		return out + "\"";
	}

	void end(const char* reason, const std::string& detail)
	{
		busy_guard lock(true);
		end_locked(reason, detail);
	}

	void note_fatal(std::string_view text)
	{
		const int fd = s_events_fd.load();

		if (fd < 0)
		{
			return;
		}

		// The first line that says something (the report starts with line breaks at times).
		const usz first = std::min(text.find_first_not_of(" \r\n"), text.size());
		std::string_view line = text.substr(first);
		line = line.substr(0, std::min<usz>(line.find('\n'), 300));
		std::string out = "fatal: ";
		out += line;
		event_line(fd, seconds_now(), out);

		// The loop's lock, without waiting: a fatal error inside a tick (or a stuck loop) leaves the closing to the next start.
		busy_guard lock(false);

		if (lock.held)
		{
			end_locked("crash", std::string(line));
		}
		else
		{
			// TB14.4: the line on the storage before the program goes, as when it was written here (a second at the most).
			writer().drain(std::chrono::milliseconds(1000));
		}
	}

	std::string selftest()
	{
		busy_guard lock(true);
		const bool saved_on = s_settings.on;
		const u32 saved_stutter = s_settings.stutter_ms;
		s_settings.on = true;
		s_settings.stutter_ms = 50;

		// The session's clock: 1000 ticks a millisecond, from a start of its own (flips from before it are ignored, as a real session's are).
		constexpr double rate = 1000.0;
		const u64 t0 = utils::get_tsc();

		if (!begin_locked("TEST00000", "session log test", "about: a scripted session (sessionlog-test)", true, t0, rate))
		{
			s_settings.on = saved_on;
			return "FAILED: the files could not be made";
		}

		const std::string stem = s_session->stem;
		u64 at = t0;
		const auto flip_at = [&](u64 t)
		{
			const u64 h = s_head.load(std::memory_order_relaxed);
			s_ring[h % c_ring] = t;
			s_head.store(h + 1, std::memory_order_release);
		};
		const auto frames_for = [&](double ms_each, double seconds)
		{
			const u64 until = at + static_cast<u64>(seconds * 1000 * rate);

			while (at + static_cast<u64>(ms_each * rate) <= until)
			{
				at += static_cast<u64>(ms_each * rate);
				flip_at(at);
			}

			at = until;
		};
		u64 second = 0;
		const auto row = [&](run_state st) { sample_locked(*s_session, static_cast<double>(++second * 1000), st); };

		// 4 s at 30 fps; a second with a 120 ms stutter; 3 s without a frame; 2 s at 60 fps; a paused second.
		for (int i = 0; i < 4; i++)
		{
			frames_for(1000.0 / 30, 1.0);
			row(run_state::running);
		}

		frames_for(1000.0 / 30, 0.4);
		at += static_cast<u64>(120 * rate);
		flip_at(at);
		frames_for(1000.0 / 30, 0.48);
		row(run_state::running);

		for (int i = 0; i < 3; i++)
		{
			at += static_cast<u64>(1000 * rate);
			row(run_state::running);
		}

		for (int i = 0; i < 2; i++)
		{
			frames_for(1000.0 / 60, 1.0);
			row(run_state::running);
		}

		at += static_cast<u64>(1000 * rate);
		row(run_state::paused);

		const session copy_check = *s_session;
		end_locked("test", "the scripted session's end");
		s_settings.on = saved_on;
		s_settings.stutter_ms = saved_stutter;

		// What the files say.
		const csv_rows csv = read_csv(dir() + stem + ".csv");
		std::string log;

		if (const fs::file f{dir() + stem + ".log"})
		{
			log = f.to_string();
		}

		const csv_rows index = read_csv(dir() + "index.csv");
		std::string problems;
		const auto expect = [&](bool ok, const std::string& what)
		{
			if (!ok)
			{
				problems += (problems.empty() ? "" : "; ") + what;
			}
		};

		expect(csv.rows.size() == 11, text("%zu rows (11 expected)", csv.rows.size()));
		expect(csv.names.size() == split(c_columns, ',').size(), "the header");
		expect(std::all_of(csv.rows.begin(), csv.rows.end(), [&](const auto& r) { return r.size() == csv.names.size(); }), "a row has not as many fields as the header");
		expect(std::all_of(k_split_columns.begin(), k_split_columns.end(), [&](const char* name) { return csv.column(name) >= 0; }), "the RSX thread's columns");
		expect(!csv.rows.empty() && csv.number(csv.rows[1], csv.column("fps")) > 29.0 && csv.number(csv.rows[1], csv.column("fps")) < 31.0, "the second row's 30 fps");
		expect(copy_check.stutters == 1, text("%llu stutter(s) (1 expected)", static_cast<unsigned long long>(copy_check.stutters)));
		expect(copy_check.drops >= 1, "no dropped frame");
		expect(copy_check.freezes == 1, text("%u freeze(s) (1 expected)", copy_check.freezes));
		expect(copy_check.max_ft >= 3000.0, text("the longest frame %.1f ms (the freeze's, over 3000 expected)", copy_check.max_ft));
		expect(log.find("stutter: a frame of 1") != umax, "no stutter line");
		expect(log.find("freeze: no frame for 3 s") != umax, "no freeze line");
		expect(log.find("frames again after ") != umax, "no line for the frames' return");
		expect(log.find("end: test: the scripted session's end after ") != umax, "no end line");
		expect(log.find("summary: ") != umax && log.find("1% low ") != umax, "no summary");
		expect(!index.rows.empty() && index.rows.back().size() == index.names.size() && index.rows.back()[1] == "TEST00000", "the index's row");
		expect(!fs::is_file(dir() + "open.txt"), "open.txt is still there");

		const frame_summary f = summarize_frames(copy_check);

		if (!problems.empty())
		{
			return "FAILED: " + problems;
		}

		return text("passed: %zu rows, %llu frames, %llu dropped, 1 stutter, 1 freeze; 1%% low %.1f fps, median frame %.2f ms; files %s.csv and .log, a row in index.csv",
			csv.rows.size(), static_cast<unsigned long long>(copy_check.frames), static_cast<unsigned long long>(copy_check.drops), f.low1, f.p50, stem.c_str());
	}
}
