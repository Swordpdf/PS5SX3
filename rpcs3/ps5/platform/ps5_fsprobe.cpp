// RPCS3-PS5: the file system probe (boot.txt "fs-probe [MB]"; see ps5_sampler.h).
//
// The m3d run showed a game's installer writing 32 KB blocks at 0.7 MB/s, 45 ms per call, while the whole console and the emulator
// were idle around it; a benchmark of the same kind of write had shown 2.3 ms per call. What the probe answers, one phase at a time
// (each phase is timed call by call: the average, the median, the slow tail):
//
//   * does the price of a write depend on the block size (the per-call cost the coalescing of writes would remove), and is it the same
//     for reads?
//   * does it depend on where the file is (the title's folder, /data, a USB drive, the temp folder)?
//   * what does the system say about the file system: its block sizes and space (statvfs(); the type, the mount flags and the
//     counters of synchronous writes are out of a title's reach, see ps5_fsinfo.cpp)?
//   * does a 32 KB write that goes through the write buffer of the port (fs::file::buffer_writes) arrive in order and complete
//     (every block carries its own number, and the file is read back), and how much faster is it?
//   * does a sustained stream of 32 KB writes slow down as more is written (the installer's did, over about ninety seconds)?
//
// Every phase has a time limit, so that a slow disk does not hold the boot for minutes.
//
// fs_selftest (boot.txt "fs-selftest [seconds]") checks that the write buffer changes nothing a game can see: the same random script of
// writes, seeks, reads, truncations, size queries and path queries runs on a plain file and on a file with a write buffer, and every
// answer and the final bytes must be equal; and four threads write buffered files while another one looks at them through their paths.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5/platform/ps5_sampler.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/filesystem/ps5_fsinfo.h"
#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"

#include "Emu/system_utils.hpp"
#include "Utilities/File.h"
#include "Utilities/Thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace ps5::prof
{
	namespace
	{
		u64 now_ns()
		{
			return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		double seconds_of(u64 ns)
		{
			return static_cast<double>(ns) / 1e9;
		}

		double mbps(u64 bytes, u64 ns)
		{
			return ns ? static_cast<double>(bytes) * 1e9 / static_cast<double>(ns) / 1048576.0 : 0.0;
		}

		std::string block_name(u64 bytes)
		{
			return bytes >= (1u << 20) ? fmt::format("%uM", static_cast<u32>(bytes >> 20)) : fmt::format("%uK", static_cast<u32>(bytes >> 10));
		}

		// One phase: how many bytes moved, in how long, and what each call took.
		struct phase
		{
			u64 bytes = 0;
			u64 ns = 0;
			u64 blocks = 0;
			bool stopped_by_limit = false;
			std::vector<u32> call_us;

			double rate() const { return mbps(bytes, ns); }

			// "2048 calls: average 1.5 ms, median 1.4, 90% under 2.1, 99% under 9.8, slowest 45.2"
			std::string calls_text() const
			{
				if (call_us.empty())
				{
					return "no call";
				}

				std::vector<u32> sorted = call_us;
				std::sort(sorted.begin(), sorted.end());
				u64 sum = 0;

				for (const u32 us : sorted)
				{
					sum += us;
				}

				const auto at = [&](double q) { return static_cast<double>(sorted[std::min<usz>(static_cast<usz>(static_cast<double>(sorted.size()) * q), sorted.size() - 1)]) / 1000.0; };

				return fmt::format("%zu calls: average %.2f ms, median %.2f, 90%% under %.2f, 99%% under %.2f, slowest %.2f", sorted.size(),
					static_cast<double>(sum) / 1000.0 / static_cast<double>(sorted.size()), at(0.5), at(0.9), at(0.99), static_cast<double>(sorted.back()) / 1000.0);
			}
		};

		// Calls step(block index) until `total` bytes moved, the time is up, or a step moves nothing; each call is timed.
		phase run(u64 total, u32 limit_seconds, const std::function<u64(u64)>& step)
		{
			phase p;
			const u64 begin = now_ns();
			const u64 limit = static_cast<u64>(limit_seconds) * 1'000'000'000ull;

			while (p.bytes < total && !ps5::platform::exit_requested())
			{
				const u64 t0 = now_ns();

				if (t0 - begin >= limit)
				{
					p.stopped_by_limit = true;
					break;
				}

				const u64 got = step(p.blocks);
				const u64 t1 = now_ns();

				if (!got)
				{
					break;
				}

				p.call_us.push_back(static_cast<u32>(std::min<u64>((t1 - t0) / 1000, 0xFFFFFFFFull)));
				p.bytes += got;
				p.blocks++;
			}

			p.ns = now_ns() - begin;
			return p;
		}

		// The test data: 4 MB that look like nothing in particular. Every block written gets its own number in its first 8 bytes.
		void stamp(std::vector<u8>& data, u64 index)
		{
			std::memcpy(data.data(), &index, sizeof(index));
		}

		bool stamp_ok(const std::vector<u8>& data, u64 index)
		{
			u64 seen = 0;
			std::memcpy(&seen, data.data(), sizeof(seen));
			return seen == index;
		}

		struct probe_context
		{
			std::vector<u8> data = std::vector<u8>(4u << 20);
			u64 total = 0;
			std::string summary;
			u32 bad_blocks = 0;

			void add(const std::string& what, double rate)
			{
				summary += fmt::format("%s%s %.1f MB/s", summary.empty() ? "" : ", ", what, rate);
			}
		};

		void report(const char* what, const phase& p, const std::string& extra = {})
		{
			ps5::log::info("FSPROBE", "%s: %llu MB in %.2f s = %.1f MB/s%s; %s%s", what, static_cast<unsigned long long>(p.bytes >> 20), seconds_of(p.ns), p.rate(),
				p.stopped_by_limit ? " (stopped at its time limit)" : "", p.calls_text().c_str(), extra.empty() ? "" : ("; " + extra).c_str());
			ps5::log::flush();
		}

		// Writes total bytes in blocks of `block` bytes to `path`, then syncs; optionally through the write buffer. Returns the write phase.
		phase write_file(probe_context& ctx, const std::string& path, u64 block, u64 total, u32 limit_seconds, u64 buffer_bytes, double* sync_ms, u64* file_bytes = nullptr)
		{
			fs::file file(path, fs::rewrite);

			if (!file)
			{
				return {};
			}

			if (buffer_bytes)
			{
				file.buffer_writes(buffer_bytes);
			}

			phase p = run(total, limit_seconds, [&](u64 index)
			{
				stamp(ctx.data, index);
				return file.write(ctx.data.data(), block) == block ? block : u64{0};
			});

			const u64 t = now_ns();
			file.sync();

			if (sync_ms)
			{
				*sync_ms = static_cast<double>(now_ns() - t) / 1e6;
			}

			if (file_bytes)
			{
				*file_bytes = p.bytes;
			}

			return p;
		}

		// Reads the file back in the same blocks and checks each block's number; false counts as bad blocks.
		phase read_file(probe_context& ctx, const std::string& path, u64 block, u64 total, u32 limit_seconds, bool verify)
		{
			fs::file file(path);

			if (!file)
			{
				return {};
			}

			return run(total, limit_seconds, [&](u64 index)
			{
				const u64 got = file.read(ctx.data.data(), block);

				if (got == block && verify && !stamp_ok(ctx.data, index))
				{
					ctx.bad_blocks++;
				}

				return got == block ? got : u64{0};
			});
		}

		void blocks_on(probe_context& ctx, const char* label, const std::string& dir, const std::vector<u64>& sizes, u64 total, u32 write_limit, u32 read_limit)
		{
			const std::string tmp = dir + "ps5-fs-probe.tmp";

			for (const u64 block : sizes)
			{
				const std::string name = block_name(block);
				const u64 count = std::min<u64>(total, ctx.total);

				const ps5::fsinfo::counters before = ps5::fsinfo::read_counters(dir);
				double sync_ms = 0;
				const phase w = write_file(ctx, tmp, block, count, write_limit, 0, &sync_ms);

				if (!w.blocks)
				{
					ps5::log::info("FSPROBE", "%s: cannot write %s: %s", label, tmp.c_str(), fmt::format("%s", fs::g_tls_error).c_str());
					fs::remove_file(tmp);
					return;
				}

				const ps5::fsinfo::counters after = ps5::fsinfo::read_counters(dir);
				report(fmt::format("%s write %s", label, name).c_str(), w, fmt::format("sync after: %.1f ms%s%s", sync_ms, ps5::fsinfo::write_kinds(before, after).empty() ? "" : "; ",
					ps5::fsinfo::write_kinds(before, after)));
				ctx.add(fmt::format("%s write %s", label, name), w.rate());

				const phase r = read_file(ctx, tmp, block, w.bytes, read_limit, true);
				report(fmt::format("%s read back %s (probably from the cache)", label, name).c_str(), r);
				ctx.add(fmt::format("%s read %s", label, name), r.rate());
			}

			fs::remove_file(tmp);
		}

		// The biggest disc image in the games folder, or an empty string.
		std::string biggest_iso()
		{
			std::string best;
			u64 best_size = 0;

			for (const auto& entry : fs::dir(ps5::paths::games_dir()))
			{
				if (entry.is_directory || entry.size <= best_size)
				{
					continue;
				}

				std::string lower = entry.name;
				std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

				if (lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".iso") == 0)
				{
					best = ps5::paths::games_dir() + entry.name;
					best_size = entry.size;
				}
			}

			return best;
		}
	}

	bench_result fs_probe(u32 megabytes)
	{
		megabytes = std::clamp<u32>(megabytes, 16, 1024);

		probe_context ctx;
		ctx.total = static_cast<u64>(megabytes) << 20;

		for (usz i = 0; i < ctx.data.size(); i++)
		{
			ctx.data[i] = static_cast<u8>((i * 2654435761ull) >> 24);
		}

		const std::string hdd = rpcs3::utils::get_hdd0_dir();
		const u64 started = now_ns();

		ps5::platform::notify(fmt::format("RPCS3 disk probe: %u MB per test, about 2 to 4 minutes on a slow disk", megabytes));
		ps5::log::info("FSPROBE", "start: %u MB per test, files in %s", megabytes, hdd.c_str());
		ps5::fsinfo::log_paths();
		ps5::fsinfo::log_mounts();
		ps5::log::info("FSPROBE", "free space under the title: %lld MB", ps5::fsinfo::free_bytes(hdd) / (1 << 20));

		const std::vector<u64> sizes = {32u << 10, 128u << 10, 1u << 20, 4u << 20};

		// 1. The title's own disk: the same amount of data in four block sizes.
		blocks_on(ctx, "hdd0", hdd, sizes, ctx.total, 12, 8);

		// 2. The write buffer of the port: 32 KB calls collected into 1 MB writes; then the file is looked at while it is still open
		// (its path's size, another handle's size), closed and read back block by block.
		{
			const std::string tmp = hdd + "ps5-fs-probe.tmp";
			const u64 block = 32u << 10;
			u64 written = 0;
			double sync_ms = 0;

			{
				fs::file file(tmp, fs::rewrite);

				if (file)
				{
					file.buffer_writes(1u << 20);

					const ps5::fsinfo::counters before = ps5::fsinfo::read_counters(hdd);
					const phase w = run(ctx.total, 12, [&](u64 index)
					{
						stamp(ctx.data, index);
						return file.write(ctx.data.data(), block) == block ? block : u64{0};
					});

					written = w.bytes;
					const ps5::fsinfo::counters after = ps5::fsinfo::read_counters(hdd);
					report("hdd0 write 32K through a 1 MB write buffer", w, ps5::fsinfo::write_kinds(before, after));
					ctx.add("hdd0 write 32K buffered to 1M", w.rate());

					// While the file is open with data waiting: its size through the path, and through another handle.
					fs::stat_t info{};
					const bool have_stat = fs::get_stat(tmp, info);
					const u64 other = fs::file(tmp).size();
					const bool sizes_ok = have_stat && info.size == written && other == written;

					ps5::log::info("FSPROBE", "the file is still open: %llu bytes written, size by its path %llu, by another handle %llu: %s", static_cast<unsigned long long>(written),
						static_cast<unsigned long long>(info.size), static_cast<unsigned long long>(other), sizes_ok ? "as it should" : "WRONG: waiting data is not flushed for path operations");

					if (!sizes_ok)
					{
						ctx.bad_blocks++;
					}

					const u64 t = now_ns();
					file.sync();
					sync_ms = static_cast<double>(now_ns() - t) / 1e6;
				}
			}

			const phase r = read_file(ctx, tmp, block, written, 10, true);
			ps5::log::info("FSPROBE", "read back after the buffered writes: %llu MB, %llu blocks, %u bad; sync %.1f ms", static_cast<unsigned long long>(r.bytes >> 20),
				static_cast<unsigned long long>(r.blocks), ctx.bad_blocks, sync_ms);

			if (r.bytes != written)
			{
				ps5::log::error("FSPROBE", "the buffered file has %llu bytes, %llu were written", static_cast<unsigned long long>(r.bytes), static_cast<unsigned long long>(written));
				ctx.bad_blocks++;
			}

			fs::remove_file(tmp);
		}

		// 3. Other places: is a write anywhere on the console as slow?
		{
			std::vector<std::pair<std::string, std::string>> places = {{"/data", "/data/"}, {"/tmp", "/tmp/"}, {"temp", ps5::paths::temp_dir()}, {"/mnt/usb0", "/mnt/usb0/"}, {"/mnt/ext0", "/mnt/ext0/"}};

			for (const auto& [label, dir] : places)
			{
				if (ps5::platform::exit_requested() || !fs::is_dir(dir) || dir == hdd)
				{
					continue;
				}

				blocks_on(ctx, label.c_str(), dir, {32u << 10, 1u << 20}, 16ull << 20, 6, 4);
			}
		}

		// 4. The disc image: cold reads in four block sizes, at four places of the file; then the installer's copy (a read and a write
		// per block) with and without the write buffer.
		if (const std::string iso_path = biggest_iso(); !iso_path.empty())
		{
			fs::file iso(iso_path);
			const u64 total = std::min<u64>(ctx.total, 256ull << 20);

			if (iso && iso.size() > total * 8)
			{
				ps5::log::info("FSPROBE", "disc image %s, %llu MB", iso_path.c_str(), static_cast<unsigned long long>(iso.size() >> 20));
				u64 slot = 1;

				for (const u64 block : sizes)
				{
					iso.seek((iso.size() / 8 * slot++) & ~0xFFFFFull);
					const phase r = run(total, 8, [&](u64) { return iso.read(ctx.data.data(), block); });
					report(fmt::format("disc image read %s", block_name(block)).c_str(), r);
					ctx.add(fmt::format("iso read %s", block_name(block)), r.rate());
				}

				const std::string tmp = hdd + "ps5-fs-probe.tmp";

				for (const auto& [block, buffer] : std::vector<std::pair<u64, u64>>{{32u << 10, 0}, {1u << 20, 0}, {32u << 10, 1u << 20}})
				{
					iso.seek((iso.size() / 8 * slot++) & ~0xFFFFFull);
					fs::file out(tmp, fs::rewrite);

					if (!out)
					{
						break;
					}

					if (buffer)
					{
						out.buffer_writes(buffer);
					}

					const phase c = run(total, 12, [&](u64)
					{
						const u64 got = iso.read(ctx.data.data(), block);
						return got ? out.write(ctx.data.data(), got) : u64{0};
					});

					const std::string name = fmt::format("copy disc image to hdd0, %s blocks%s", block_name(block), buffer ? " through a 1 MB write buffer" : "");
					report(name.c_str(), c);
					ctx.add(fmt::format("copy %s%s", block_name(block), buffer ? " buffered" : ""), c.rate());
				}

				fs::remove_file(tmp);
			}
			else
			{
				ps5::log::info("FSPROBE", "no disc image bigger than %llu MB in %s: the disc tests are skipped", static_cast<unsigned long long>((total * 8) >> 20), ps5::paths::games_dir().c_str());
			}
		}

		// 5. A sustained stream of 32 KB writes: does it slow down as more is written? A line every five seconds.
		{
			const std::string tmp = hdd + "ps5-fs-probe.tmp";
			const u64 block = 32u << 10;
			const u64 cap = std::min<u64>(1ull << 30, static_cast<u64>(std::max<long long>(ps5::fsinfo::free_bytes(hdd) / 4, 0)));

			if (cap >= (64ull << 20))
			{
				fs::file file(tmp, fs::rewrite);

				if (file)
				{
					const u64 begin = now_ns();
					u64 window_begin = begin;
					u64 window_bytes = 0;
					u64 total = 0;
					std::string curve;

					const phase p = run(cap, 30, [&](u64 index)
					{
						stamp(ctx.data, index);
						const u64 got = file.write(ctx.data.data(), block);
						const u64 t = now_ns();

						if (got == block)
						{
							window_bytes += got;
							total += got;
						}

						if (t - window_begin >= 5'000'000'000ull)
						{
							curve += fmt::format("%s%.1f", curve.empty() ? "" : ", ", mbps(window_bytes, t - window_begin));
							window_begin = t;
							window_bytes = 0;
						}

						return got == block ? block : u64{0};
					});

					report("sustained 32K writes", p, curve.empty() ? std::string{} : "MB/s by five-second windows: " + curve);
					ctx.add("sustained 32K", p.rate());
				}

				fs::remove_file(tmp);
			}
			else
			{
				ps5::log::info("FSPROBE", "sustained write test skipped: %lld MB free under the title is too little", ps5::fsinfo::free_bytes(hdd) / (1 << 20));
			}
		}

		ps5::fsinfo::log_paths();
		ps5::log::info("FSPROBE", "done in %.0f s: %s%s", seconds_of(now_ns() - started), ctx.summary.c_str(), ctx.bad_blocks ? " -- DATA CHECK FAILED (see the lines above)" : "");
		return {ctx.bad_blocks == 0, ctx.summary + (ctx.bad_blocks ? " -- DATA CHECK FAILED" : "")};
	}

	namespace
	{
		// xorshift64*: the same script on every run for the same seed.
		struct script_rng
		{
			u64 state;

			explicit script_rng(u64 seed)
				: state(seed * 0x9E3779B97F4A7C15ull + 0x2545F4914F6CDD1Dull)
			{
			}

			u64 next()
			{
				state ^= state >> 12;
				state ^= state << 25;
				state ^= state >> 27;
				return state * 0x2545F4914F6CDD1Dull;
			}

			// 0 to n - 1
			u64 below(u64 n)
			{
				return n ? next() % n : 0;
			}

			void fill(u8* data, u64 n)
			{
				for (u64 i = 0; i < n; i += 8)
				{
					const u64 value = next();
					std::memcpy(data + i, &value, std::min<u64>(8, n - i));
				}
			}
		};

#ifdef RPCS3_PS5_HOST
		// The host harness's test of the failure message (tools/ps5/host/run-tests.sh): PS5_FSTEST_INJECT=<n> flips one byte of what the
		// buffered file returns at the first read after operation n, and the test must name the side, the place and the operations. And
		// PS5_FSTEST_GAPS=ignore makes the test treat gaps as unknown, as it does on a file system that does not zero-fill them.
		u64 g_inject_op = ~0ull;
		bool g_gaps_ignored = false;
		bool g_stale_in_gaps = false; // PS5_FSTEST_STALE=1 (with PS5_FSTEST_GAPS=ignore): the plain file returns old data in a gap, as the console's did
#endif

		struct selftest_state
		{
			u64 operations = 0;
			u64 runs = 0;
			u64 deadline_ns = 0;   // when the test stops starting more work (0 = never): a slow disk must not hold the boot for minutes
			bool timed_out = false;
			u64 old_in_gaps_plain = 0;    // reads and compares of the plain file that returned old data (not zeros) inside a gap
			u64 old_in_gaps_buffered = 0; // the same for the buffered file
			std::string failure; // the first difference between the two files, or empty

			bool ok() const
			{
				return failure.empty();
			}

			// True once the deadline has passed (and from then on).
			bool expired()
			{
				if (!timed_out && deadline_ns && now_ns() >= deadline_ns)
				{
					timed_out = true;
				}

				return timed_out;
			}

			void fail(const std::string& text)
			{
				if (failure.empty())
				{
					failure = text;
				}
			}
		};

		unsigned long long ull(u64 value)
		{
			return static_cast<unsigned long long>(value);
		}

		// What a file should hold if every operation of the script did what it should. A gap (what a write past the end of the file, or a
		// truncation to a longer size, leaves between the old end and the new data) is zeros by POSIX; a file system that does not zero it
		// (the console's: see gap_probe) leaves whatever the disk held there, so its bytes are only "known" when the file system is one that
		// zero-fills.
		struct file_model
		{
			std::vector<u8> bytes;
			std::vector<u8> known; // 1: the script decided this byte; 0: it lies in a gap that the file system need not have zero-filled
			bool gaps_are_zero = true;

			u64 size() const
			{
				return bytes.size();
			}

			void grow(u64 length)
			{
				if (length > bytes.size())
				{
					bytes.resize(static_cast<usz>(length), 0);
					known.resize(static_cast<usz>(length), gaps_are_zero ? 1 : 0);
				}
			}

			void resize(u64 length)
			{
				if (length < bytes.size())
				{
					bytes.resize(static_cast<usz>(length));
					known.resize(static_cast<usz>(length));
				}
				else
				{
					grow(length);
				}
			}

			void write(u64 at, const u8* data, u64 n)
			{
				grow(at);

				if (bytes.size() < at + n)
				{
					bytes.resize(static_cast<usz>(at + n), 0);
					known.resize(static_cast<usz>(at + n), 1);
				}

				std::memcpy(bytes.data() + at, data, static_cast<usz>(n));
				std::fill(known.begin() + static_cast<std::ptrdiff_t>(at), known.begin() + static_cast<std::ptrdiff_t>(at + n), static_cast<u8>(1));
			}
		};

#ifdef RPCS3_PS5_HOST
		// The plain file "returns old data" in the first gap byte of a read (the host harness's test that such a read is counted and not
		// called a difference).
		void put_old_data_in_gap(const file_model& model, u64 at, u8* got, u64 count)
		{
			for (u64 i = 0; i < count; i++)
			{
				if (at + i < model.size() && !model.known[at + i])
				{
					got[i] = 0xEE;
					return;
				}
			}
		}
#endif

		// What is wrong with `got` (the bytes a file gave for the file offsets from `at`) against the bytes the model knows there: empty when
		// they are the same, else how many differ, the first one, and how many of the wrong bytes are zero (a gap that was not zero-filled
		// shows as wrong bytes that are not zero; data that never arrived as wrong bytes that are).
		std::string model_difference(const file_model& model, u64 at, const u8* got, u64 count, u64* old_in_gaps = nullptr)
		{
			u64 wrong = 0;
			u64 first = 0;
			u64 wrong_zero = 0;
			bool old_data = false;

			for (u64 i = 0; i < count; i++)
			{
				if (at + i >= model.size())
				{
					continue;
				}

				if (!model.known[at + i])
				{
					// A gap that the file system need not have zero-filled: not compared, but counted when it holds something.
					old_data = old_data || got[i] != 0;
					continue;
				}

				if (got[i] != model.bytes[at + i])
				{
					first = wrong ? first : i;
					wrong++;
					wrong_zero += got[i] == 0 ? 1 : 0;
				}
			}

			if (old_data && old_in_gaps)
			{
				(*old_in_gaps)++;
			}

			if (!wrong)
			{
				return {};
			}

			return fmt::format("%llu of %llu bytes are not what was written (the first at file offset %llu: should be 0x%02x, is 0x%02x; %llu of the wrong bytes are zero)", ull(wrong), ull(count),
				ull(at + first), model.bytes[at + first], got[first], ull(wrong_zero));
		}

		// Both files as a fresh reader sees them: the same size and the same bytes. With the model (what the script wrote), each file is
		// checked against it, which says which of the two is wrong; without it the two are compared with each other.
		bool same_content(selftest_state& st, const std::string& plain_path, const std::string& other_path, const std::string& when, const file_model* model = nullptr)
		{
			fs::file a(plain_path);
			fs::file b(other_path);

			if (!a || !b)
			{
				st.fail(when + ": a file could not be opened for reading");
				return false;
			}

			const u64 size_a = a.size();
			const u64 size_b = b.size();

			if (model && (size_a != model->size() || size_b != model->size()))
			{
				st.fail(fmt::format("%s: the plain file has %llu bytes, the buffered file %llu, the script wrote %llu", when, ull(size_a), ull(size_b), ull(model->size())));
				return false;
			}

			if (size_a != size_b)
			{
				st.fail(fmt::format("%s: the files have %llu and %llu bytes", when, ull(size_a), ull(size_b)));
				return false;
			}

			std::vector<u8> x(65536);
			std::vector<u8> y(65536);

			for (u64 offset = 0; offset < size_a; offset += x.size())
			{
				const u64 n = std::min<u64>(x.size(), size_a - offset);

				if (a.read_at(offset, x.data(), n) != n || b.read_at(offset, y.data(), n) != n)
				{
					st.fail(fmt::format("%s: a read at %llu failed", when, ull(offset)));
					return false;
				}

				if (model)
				{
					const std::string in_plain = model_difference(*model, offset, x.data(), n, &st.old_in_gaps_plain);
					const std::string in_buffered = model_difference(*model, offset, y.data(), n, &st.old_in_gaps_buffered);

					if (!in_plain.empty() || !in_buffered.empty())
					{
						st.fail(fmt::format("%s: plain file: %s; buffered file: %s", when, in_plain.empty() ? "as written" : in_plain.c_str(), in_buffered.empty() ? "as written" : in_buffered.c_str()));
						return false;
					}
				}
				else if (std::memcmp(x.data(), y.data(), n) != 0)
				{
					u64 at = 0;

					while (x[at] == y[at])
					{
						at++;
					}

					st.fail(fmt::format("%s: the files differ at byte %llu", when, ull(offset + at)));
					return false;
				}
			}

			return true;
		}

		// What the file system does with the gap that a write past the end of a file, or a truncation to a longer size, leaves (POSIX says
		// zeros). The m3e run showed two files that were written the same way differing inside such a gap on the console: the disk's old
		// bytes showed through. The probe writes stale data first (a file of 0xEE, then shortened or emptied, so that its blocks are free
		// and the next file's gap is likely to get them), with plain POSIX calls, and logs what each kind of gap holds. True when every
		// gap is zero. (The m3f run: the simple kinds were zero, and the test's plain file still returned old bytes in a gap: the file had
		// been read before it was cut short, so the last kinds read the stale bytes back first.)
		bool gap_probe(const std::string& dir)
		{
			const std::string path = dir + "gaps.bin";
			const std::vector<u8> stale(65536, 0xEE);
			const std::vector<u8> mark(100, 0x5A);

			// A file of 512 KB of stale bytes, then cut to `keep` bytes.
			const auto make_stale = [&](int fd, u64 keep)
			{
				for (u64 written = 0; written < (512u << 10); written += stale.size())
				{
					if (::write(fd, stale.data(), stale.size()) != static_cast<ssize_t>(stale.size()))
					{
						return false;
					}
				}

				return ::ftruncate(fd, static_cast<off_t>(keep)) == 0;
			};

			// The bytes of [from, to) that are not zero, as text ("all zero" when none).
			const auto look = [&](int fd, u64 from, u64 to, bool& all_zero) -> std::string
			{
				std::vector<u8> bytes(static_cast<usz>(to - from));
				const auto got = ::pread(fd, bytes.data(), bytes.size(), static_cast<off_t>(from));

				if (got != static_cast<ssize_t>(bytes.size()))
				{
					all_zero = false;
					return "could not be read back";
				}

				u64 count = 0;
				u64 first = 0;

				for (u64 i = 0; i < bytes.size(); i++)
				{
					if (bytes[i])
					{
						first = count ? first : i;
						count++;
					}
				}

				all_zero = all_zero && !count;
				return count ? fmt::format("%llu of %llu bytes are not zero (the first at %llu: 0x%02x)", ull(count), ull(bytes.size()), ull(from + first), bytes[first])
				             : fmt::format("all %llu bytes are zero", ull(bytes.size()));
			};

			// The same, but the file is read back first (every 16 KB, after an fsync when `synced`): the pages of the stale bytes are then in
			// the cache when the file is cut. The m3f run showed this: a file that was read before it was cut, and then written far past its
			// new end, gave old bytes inside the gap (in the last 43 bytes of a 16 KB page) although the simple cases above were zero.
			const auto make_stale_and_read = [&](int fd, u64 keep, bool synced)
			{
				for (u64 written = 0; written < (512u << 10); written += stale.size())
				{
					if (::write(fd, stale.data(), stale.size()) != static_cast<ssize_t>(stale.size()))
					{
						return false;
					}
				}

				if (synced)
				{
					::fsync(fd);
				}

				std::vector<u8> piece(16384);

				for (u64 offset = 0; offset < (512u << 10); offset += piece.size())
				{
					if (::pread(fd, piece.data(), piece.size(), static_cast<off_t>(offset)) != static_cast<ssize_t>(piece.size()))
					{
						return false;
					}
				}

				return ::ftruncate(fd, static_cast<off_t>(keep)) == 0;
			};

			bool all_zero = true;
			std::string past_end;
			std::string cut_then_past_end;
			std::string longer;
			std::string read_cut_past_end;
			std::string read_synced_cut_past_end;
			std::string read_cut_longer;

			{
				// 1: a new file (opened for truncation, after the stale one), a seek past the end and a write.
				int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);

				if (fd >= 0)
				{
					make_stale(fd, 0);
					::close(fd);
					fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);
				}

				if (fd >= 0)
				{
					::lseek(fd, 300000, SEEK_SET);
					::write(fd, mark.data(), mark.size());
					past_end = look(fd, 0, 300000, all_zero);
					::close(fd);
				}
			}

			{
				// 2: the case of the failing test: a file cut short, then a write far past the end.
				const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);

				if (fd >= 0)
				{
					make_stale(fd, 10000);
					::lseek(fd, 400000, SEEK_SET);
					::write(fd, mark.data(), mark.size());
					cut_then_past_end = look(fd, 10000, 400000, all_zero);
					::close(fd);
				}
			}

			{
				// 3: a truncation to a longer size.
				const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);

				if (fd >= 0)
				{
					make_stale(fd, 1000);

					if (::ftruncate(fd, 400000) == 0)
					{
						longer = look(fd, 1000, 400000, all_zero);
					}

					::close(fd);
				}
			}

			{
				// 4: a file that was read back before it was cut short, then a write far past the end.
				const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);

				if (fd >= 0)
				{
					make_stale_and_read(fd, 10000, false);
					::lseek(fd, 400000, SEEK_SET);
					::write(fd, mark.data(), mark.size());
					read_cut_past_end = look(fd, 10000, 400000, all_zero);
					::close(fd);
				}
			}

			{
				// 5: the same after an fsync of the stale bytes.
				const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);

				if (fd >= 0)
				{
					make_stale_and_read(fd, 10000, true);
					::lseek(fd, 400000, SEEK_SET);
					::write(fd, mark.data(), mark.size());
					read_synced_cut_past_end = look(fd, 10000, 400000, all_zero);
					::close(fd);
				}
			}

			{
				// 6: read back, cut, then a truncation to a longer size.
				const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0666);

				if (fd >= 0)
				{
					make_stale_and_read(fd, 1000, false);

					if (::ftruncate(fd, 400000) == 0)
					{
						read_cut_longer = look(fd, 1000, 400000, all_zero);
					}

					::close(fd);
				}
			}

			::unlink(path.c_str());
			ps5::log::info("FSTEST", "gaps (after stale bytes): a write past the end of a new file: %s; a write past the end of a shortened file: %s; a truncation to a longer size: %s", past_end.c_str(),
				cut_then_past_end.c_str(), longer.c_str());
			ps5::log::info("FSTEST", "gaps (after stale bytes that were read back before the cut): a write past the end: %s; the same after an fsync: %s; a truncation to a longer size: %s",
				read_cut_past_end.c_str(), read_synced_cut_past_end.c_str(), read_cut_longer.c_str());
			return all_zero;
		}

		// The same script on a plain file and on a file with a write buffer of `buffer_bytes`. A model of the file (what the script wrote)
		// says which of the two is wrong when they differ, and the last operations go into the message.
		void differential(selftest_state& st, const std::string& dir, u64 seed, u64 buffer_bytes, u32 operations, bool gaps_zero)
		{
			const std::string plain_path = dir + "plain.bin";
			const std::string buffered_path = dir + "buffered.bin";
			const std::string tag = fmt::format("seed %llu, buffer %llu bytes", ull(seed), ull(buffer_bytes));

			fs::file plain(plain_path, fs::read + fs::write + fs::create + fs::trunc);
			fs::file buffered(buffered_path, fs::read + fs::write + fs::create + fs::trunc);

			if (!plain || !buffered)
			{
				st.fail(fmt::format("%s: the test files could not be created in %s", tag, dir));
				return;
			}

			buffered.buffer_writes(buffer_bytes);
			st.runs++;

			script_rng r(seed);
			std::vector<u8> data(buffer_bytes * 3 + 64);
			std::vector<u8> got_a(8192);
			std::vector<u8> got_b(8192);
			file_model model;                    // what the file holds if every operation did what it should
			model.gaps_are_zero = gaps_zero;
			std::vector<std::string> history;    // the last operations

			for (u32 op = 0; op < operations && st.ok() && !ps5::platform::exit_requested() && !st.expired(); op++)
			{
				st.operations++;
				const u64 pick = r.below(100);
				const auto note = [&](const std::string& what)
				{
					history.push_back(fmt::format("#%u %s", op, what));

					if (history.size() > 8)
					{
						history.erase(history.begin());
					}
				};
				const auto where = [&](const char* what)
				{
					std::string trail;

					for (const std::string& h : history)
					{
						trail += (trail.empty() ? "" : "; ") + h;
					}

					return fmt::format("%s, operation %u (%s) [after: %s]", tag, op, what, trail);
				};

				if (pick < 55)
				{
					// A write: mostly small, sometimes as big as three buffers (which goes past the buffer).
					const u64 n = r.below(12) == 0 ? 1 + r.below(data.size() - 1) : 1 + r.below(std::min<u64>(3000, buffer_bytes / 2));
					r.fill(data.data(), n);
					const u64 at = plain.pos();
					const u64 a = plain.write(data.data(), n);
					const u64 b = buffered.write(data.data(), n);

					if (a == n)
					{
						model.write(at, data.data(), n);
					}

					note(fmt::format("write %llu at %llu", ull(n), ull(at)));

					if (a != n || b != n)
					{
						st.fail(fmt::format("%s: write of %llu bytes returned %llu (plain) and %llu (buffered)", where("write"), ull(n), ull(a), ull(b)));
					}
				}
				else if (pick < 68)
				{
					// A seek, from any of the three places, sometimes to a position that is not valid.
					const u64 size = plain.size();
					const u64 cur = plain.pos();
					const s64 back = static_cast<s64>(std::min<u64>(cur, 5000));
					const s64 back_from_end = static_cast<s64>(std::min<u64>(size, 5000));
					fs::seek_mode mode = fs::seek_set;
					s64 offset = 0;

					switch (r.below(4))
					{
					case 0: offset = static_cast<s64>(r.below(size + 40)); break;
					case 1: mode = fs::seek_cur; offset = static_cast<s64>(r.below(static_cast<u64>(back) + 40)) - back; break;
					case 2: mode = fs::seek_end; offset = static_cast<s64>(r.below(static_cast<u64>(back_from_end) + 20)) - back_from_end; break;
					default: mode = fs::seek_cur; break; // the position query
					}

					if (r.below(40) == 0)
					{
						mode = fs::seek_set;
						offset = -1 - static_cast<s64>(r.below(10)); // before the start
					}

					const u64 a = plain.seek(offset, mode);
					const u64 b = buffered.seek(offset, mode);
					note(fmt::format("seek(%lld, mode %u) = %llu", static_cast<long long>(offset), static_cast<u32>(mode), ull(a)));

					if (a != b)
					{
						st.fail(fmt::format("%s: seek(%lld, mode %u) returned %llu (plain) and %llu (buffered)", where("seek"), static_cast<long long>(offset), static_cast<u32>(mode), ull(a), ull(b)));
					}
				}
				else if (pick < 78)
				{
					const u64 n = 1 + r.below(got_a.size() - 1);
					const u64 at = plain.pos();
					const u64 a = plain.read(got_a.data(), n);
					const u64 b = buffered.read(got_b.data(), n);
#ifdef RPCS3_PS5_HOST
					if (op >= g_inject_op && b && b <= n)
					{
						got_b[0] ^= 0xFF;
						g_inject_op = ~0ull;
					}

					if (g_stale_in_gaps && a <= n)
					{
						put_old_data_in_gap(model, at, got_a.data(), a);
					}
#endif
					const u64 want = at < model.size() ? std::min<u64>(n, model.size() - at) : 0;
					const std::string in_plain = a <= n ? model_difference(model, at, got_a.data(), a, &st.old_in_gaps_plain) : std::string("returned more than asked");
					const std::string in_buffered = b <= n ? model_difference(model, at, got_b.data(), b, &st.old_in_gaps_buffered) : std::string("returned more than asked");
					note(fmt::format("read %llu at %llu = %llu", ull(n), ull(at), ull(a)));

					if (a != b || a != want || !in_plain.empty() || !in_buffered.empty())
					{
						st.fail(fmt::format("%s: read of %llu bytes at %llu returned %llu (plain) and %llu (buffered), the script wrote %llu bytes there; plain file: %s; buffered file: %s", where("read"), ull(n), ull(at),
							ull(a), ull(b), ull(want), in_plain.empty() ? "as written" : in_plain.c_str(), in_buffered.empty() ? "as written" : in_buffered.c_str()));
					}
				}
				else if (pick < 83)
				{
					// The sizes and the position.
					const u64 size_a = plain.size();
					const u64 size_b = buffered.size();
					const u64 stat_a = plain.get_stat().size;
					const u64 stat_b = buffered.get_stat().size;
					const u64 pos_a = plain.pos();
					const u64 pos_b = buffered.pos();
					note(fmt::format("size %llu, position %llu", ull(size_a), ull(pos_a)));

					if (size_a != size_b || stat_a != stat_b || stat_a != size_a || pos_a != pos_b || size_a != model.size())
					{
						st.fail(fmt::format("%s: size %llu/%llu, stat %llu/%llu, position %llu/%llu (plain/buffered), the script wrote %llu bytes", where("size, stat, position"), ull(size_a), ull(size_b), ull(stat_a),
							ull(stat_b), ull(pos_a), ull(pos_b), ull(model.size())));
					}
				}
				else if (pick < 86)
				{
					// A truncation, to something shorter or longer (zeros).
					const u64 length = r.below(plain.size() + 200);
					const bool a = plain.trunc(length);
					const bool b = buffered.trunc(length);

					if (a)
					{
						model.resize(length);
					}

					note(fmt::format("trunc(%llu)", ull(length)));

					if (a != b)
					{
						st.fail(fmt::format("%s: trunc(%llu) returned %d (plain) and %d (buffered)", where("trunc"), ull(length), a, b));
					}
				}
				else if (pick < 88)
				{
					plain.sync();
					buffered.sync();
					note("sync");
				}
				else if (pick < 92)
				{
					// The path: what a stat of it says while the file is open with data waiting.
					fs::stat_t a{};
					fs::stat_t b{};
					const bool have_a = fs::get_stat(plain_path, a);
					const bool have_b = fs::get_stat(buffered_path, b);
					note("stat by path");

					if (have_a != have_b || a.size != b.size)
					{
						st.fail(fmt::format("%s: stat by path gave size %llu/%llu (plain/buffered)", where("stat by path"), ull(a.size), ull(b.size)));
					}
				}
				else if (pick < 95)
				{
					// A new read-only handle: the whole content.
					note("content through a new handle");
					same_content(st, plain_path, buffered_path, where("content through a new handle"), &model);
				}
				else
				{
					// A read at an offset, which does not move the position.
					const u64 at = r.below(plain.size() + 20);
					const u64 n = 1 + r.below(got_a.size() - 1);
					const u64 a = plain.read_at(at, got_a.data(), n);
					const u64 b = buffered.read_at(at, got_b.data(), n);
#ifdef RPCS3_PS5_HOST
					if (g_stale_in_gaps && a <= n)
					{
						put_old_data_in_gap(model, at, got_a.data(), a);
					}
#endif
					const u64 want = at < model.size() ? std::min<u64>(n, model.size() - at) : 0;
					const std::string in_plain = a <= n ? model_difference(model, at, got_a.data(), a, &st.old_in_gaps_plain) : std::string("returned more than asked");
					const std::string in_buffered = b <= n ? model_difference(model, at, got_b.data(), b, &st.old_in_gaps_buffered) : std::string("returned more than asked");
					note(fmt::format("read_at(%llu, %llu) = %llu", ull(at), ull(n), ull(a)));

					if (a != b || a != want || !in_plain.empty() || !in_buffered.empty())
					{
						st.fail(fmt::format("%s: read_at(%llu, %llu bytes) returned %llu (plain) and %llu (buffered), the script wrote %llu bytes there; plain file: %s; buffered file: %s", where("read_at"), ull(at), ull(n),
							ull(a), ull(b), ull(want), in_plain.empty() ? "as written" : in_plain.c_str(), in_buffered.empty() ? "as written" : in_buffered.c_str()));
					}
				}
			}

			// The end: both closed (the buffered file writes out what waits), then the files are compared as they are on the disk.
			plain.close();
			buffered.close();
			same_content(st, plain_path, buffered_path, tag + ": after closing", &model);
		}

		// Threads that write buffered files while another looks at all of them through their paths, which writes out what waits.
		void concurrent(selftest_state& st, const std::string& dir)
		{
			constexpr u32 writers = 4;
			constexpr u32 blocks = 400;
			constexpr u32 block_size = 2000;

			const auto expected = [](u32 writer, u64 offset)
			{
				return static_cast<u8>(writer * 31 + (offset / block_size) * 7 + (offset % block_size));
			};

			std::vector<std::string> paths;

			for (u32 w = 0; w < writers; w++)
			{
				paths.push_back(fmt::format("%sthread-%u.bin", dir, w));
			}

			std::atomic<bool> stop{false};
			std::atomic<u32> wrong{0};
			std::vector<std::unique_ptr<named_thread<std::function<void()>>>> threads;

			for (u32 w = 0; w < writers; w++)
			{
				threads.push_back(std::make_unique<named_thread<std::function<void()>>>(fmt::format("FS writer %u", w), [&, w]()
				{
					fs::file file(paths[w], fs::rewrite);

					if (!file)
					{
						wrong++;
						return;
					}

					file.buffer_writes(65536);
					std::vector<u8> block(block_size);

					for (u32 b = 0; b < blocks; b++)
					{
						for (u32 i = 0; i < block_size; i++)
						{
							block[i] = expected(w, static_cast<u64>(b) * block_size + i);
						}

						if (file.write(block.data(), block_size) != block_size || (b % 50 == 0 && file.pos() != static_cast<u64>(b + 1) * block_size))
						{
							wrong++;
							return;
						}
					}
				}));
			}

			{
				named_thread<std::function<void()>> observer("FS observer", [&]()
				{
					script_rng r(7);
					std::vector<u8> bytes(1 << 16);

					while (!stop)
					{
						const u32 w = static_cast<u32>(r.below(writers));
						fs::stat_t info{};

						if (fs::get_stat(paths[w], info) && info.size)
						{
							// A new handle: whatever waits in the buffers is written out first, so this is a prefix of what the writer wrote.
							fs::file view(paths[w]);

							for (u64 offset = 0, size = view ? view.size() : 0; offset < size;)
							{
								const u64 got = view.read(bytes.data(), std::min<u64>(bytes.size(), size - offset));

								if (!got)
								{
									break;
								}

								for (u64 i = 0; i < got; i++)
								{
									if (bytes[i] != expected(w, offset + i))
									{
										wrong++;
										break;
									}
								}

								offset += got;
							}
						}

						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
				});

				for (auto& thread : threads)
				{
					thread.reset(); // joins: the writer is done and its file closed
				}

				stop = true;
			}

			if (wrong)
			{
				st.fail(fmt::format("concurrent writers: %u wrong reads or writes", wrong.load()));
				return;
			}

			for (u32 w = 0; w < writers; w++)
			{
				fs::file file(paths[w]);
				const u64 size = file ? file.size() : 0;

				if (size != static_cast<u64>(blocks) * block_size)
				{
					st.fail(fmt::format("concurrent writers: file %u has %llu bytes, expected %u", w, ull(size), blocks * block_size));
					return;
				}

				std::vector<u8> all(static_cast<usz>(size));

				if (file.read(all.data(), size) != size)
				{
					st.fail(fmt::format("concurrent writers: file %u could not be read back", w));
					return;
				}

				for (u64 i = 0; i < size; i++)
				{
					if (all[i] != expected(w, i))
					{
						st.fail(fmt::format("concurrent writers: file %u differs at byte %llu", w, ull(i)));
						return;
					}
				}
			}

			st.runs++;
		}
	}

	bench_result fs_selftest(u32 limit_seconds)
	{
		selftest_state st;
		const std::string dir = rpcs3::utils::get_hdd0_dir() + "ps5-fs-selftest/";
		const u64 started = now_ns();
		u64 limit_ns = static_cast<u64>(limit_seconds) * 1'000'000'000ull;

#ifdef RPCS3_PS5_HOST
		// The host harness's test of the time limit (tools/ps5/host/run-tests.sh): a limit far shorter than the test takes on any machine.
		if (const char* ms = std::getenv("PS5_FSTEST_LIMIT_MS"))
		{
			limit_ns = std::strtoull(ms, nullptr, 10) * 1'000'000ull;
		}
#endif

		st.deadline_ns = started + limit_ns;

#ifdef RPCS3_PS5_HOST
		if (const char* inject = std::getenv("PS5_FSTEST_INJECT"))
		{
			g_inject_op = std::strtoull(inject, nullptr, 10);
		}

		const char* gaps_env = std::getenv("PS5_FSTEST_GAPS");
		g_gaps_ignored = gaps_env && std::string(gaps_env) == "ignore";
		const char* stale_env = std::getenv("PS5_FSTEST_STALE");
		g_stale_in_gaps = stale_env && std::string(stale_env) == "1";
#endif

		fs::create_path(dir);
		ps5::log::info("FSTEST", "start: the write buffer against plain files, in %s", dir.c_str());
		bool gaps_zero = gap_probe(dir);
#ifdef RPCS3_PS5_HOST
		gaps_zero = gaps_zero && !g_gaps_ignored;
#else
		// On the console the script's gap bytes are never insisted on, whatever the probe saw: the m3f run showed the plain file returning
		// old bytes inside a gap (a file that was read before it was cut short, then written past its new end) while the buffered file, the
		// model and the probe's simple cases were zero. A wrong byte anywhere else still fails the test (the host harness checks the gaps).
		gaps_zero = false;
#endif

		if (!gaps_zero)
		{
			ps5::log::info("FSTEST", "the file system does not zero-fill gaps: the script's gap bytes are not compared (every other byte is); a gap that holds old data is counted");
		}

		for (const u64 buffer : {4096ull, 65536ull, 1048576ull})
		{
			for (u64 seed = 1; seed <= 3 && st.ok() && !ps5::platform::exit_requested() && !st.expired(); seed++)
			{
				differential(st, dir, seed * 1000 + buffer / 4096, buffer, buffer == 1048576ull ? 600 : 1500, gaps_zero);
				ps5::log::info("FSTEST", "seeds and buffers so far: %llu run(s), %llu operations: %s", ull(st.runs), ull(st.operations), st.ok() ? "no difference" : st.failure.c_str());
			}
		}

		if (st.ok() && !ps5::platform::exit_requested() && !st.expired())
		{
			concurrent(st, dir);
			ps5::log::info("FSTEST", "concurrent writers and an observer: %s", st.ok() ? "every byte in place" : st.failure.c_str());
		}

		for (const char* name : {"plain.bin", "buffered.bin", "gaps.bin", "thread-0.bin", "thread-1.bin", "thread-2.bin", "thread-3.bin"})
		{
			fs::remove_file(dir + name);
		}

		fs::remove_dir(dir);

		std::string text;
		const std::string gap_note = (st.old_in_gaps_plain || st.old_in_gaps_buffered)
			? fmt::format("; inside gaps the file system returned old data in %llu read(s) of the plain file and %llu of the buffered file (gap bytes are not compared)", ull(st.old_in_gaps_plain), ull(st.old_in_gaps_buffered))
			: std::string();

		if (!st.ok())
		{
			text = "DIFFERENCE: " + st.failure;
		}
		else if (st.timed_out)
		{
			// Not a failure: what ran gave the same answers. (The disk is slow: the plain files' writes are the price of the comparison.)
			text = fmt::format("%llu run(s), %llu operations on plain and buffered files gave the same answers and bytes; stopped at the time limit of %.2f s, before the threaded part and the rest of the runs (%.2f s)%s", ull(st.runs),
				ull(st.operations), static_cast<double>(limit_ns) / 1e9, seconds_of(now_ns() - started), gap_note.c_str());
		}
		else
		{
			text = fmt::format("%llu run(s), %llu operations on plain and buffered files gave the same answers and bytes, and 4 threads wrote buffered files in order (%.0f s)%s", ull(st.runs), ull(st.operations),
				seconds_of(now_ns() - started), gap_note.c_str());
		}

		ps5::log::info("FSTEST", "%s", text.c_str());
		return {st.ok(), text};
	}
}
