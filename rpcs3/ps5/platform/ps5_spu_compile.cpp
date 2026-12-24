// RPCS3-PS5 (m42): boot.txt "spu-compile" (see ps5_spu_compile.h).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_spu_compile.h"

#include "ps5/filesystem/ps5_paths.h"
#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_jitmap.h"
#include "ps5/platform/ps5_spu_prof.h"

#include "Crypto/sha1.h"
#include "Emu/Cell/SPURecompiler.h"
#include "Emu/IdManager.h"
#include "Emu/system_config.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <set>

namespace
{
	// RPCS3's SPU cache entry (SPUCommonRecompiler.cpp, spu_cache::get and spu_cache::add), and its CRC.
	struct cache_entry
	{
		u32 entry = 0;
		std::vector<u32> data; // as in the file: the local storage's bytes, read as host words
	};

	u16 crc16(const uchar* data, usz length)
	{
		u16 crc = umax;

		while (length--)
		{
			u8 x = (crc >> 8) ^ *data++;
			x ^= (x >> 4);
			crc = static_cast<u16>((crc << 8) ^ (x << 12) ^ (x << 5) ^ x);
		}

		return crc;
	}

	std::vector<cache_entry> read_cache(const std::string& path, std::string& error)
	{
		std::vector<cache_entry> out;
		fs::file file(path);

		if (!file)
		{
			error = fmt::format("cannot open %s (%s)", path, fs::g_tls_error);
			return out;
		}

		while (true)
		{
			struct
			{
				be_t<u16> crc;
				be_t<u16> size;
				be_t<u32> addr;
			} head{};

			if (!file.read(head))
			{
				break;
			}

			const u32 size = head.size;
			const u32 addr = head.addr;

			if (addr + u64{size} * 4 > SPU_LS_SIZE)
			{
				break;
			}

			cache_entry e;
			e.entry = addr;

			if (!file.read(e.data, size))
			{
				break;
			}

			if (!size || !e.data[0])
			{
				continue;
			}

			if (head.crc && std::max<u32>(crc16(reinterpret_cast<const uchar*>(e.data.data()), size * 4), 1) != head.crc)
			{
				continue;
			}

			out.push_back(std::move(e));
		}

		return out;
	}

	// The SPU profile's key of a program: the first 48 bits of its SHA-1 (ps5_spu_prof.h).
	u64 program_key(const std::vector<u32>& data)
	{
		sha1_context ctx;
		u8 output[20];
		sha1_starts(&ctx);
		sha1_update(&ctx, reinterpret_cast<const u8*>(data.data()), data.size() * 4);
		sha1_finish(&ctx, output);
		be_t<u64> start;
		std::memcpy(&start, output, sizeof(start));
		return u64{start} >> 16;
	}

	template <typename T>
	void put(std::vector<u8>& out, const T& value)
	{
		const usz at = out.size();
		out.resize(at + sizeof(T));
		std::memcpy(out.data() + at, &value, sizeof(T));
	}
}

namespace ps5::spucompile
{
	result run(const std::string& args)
	{
		result r;

		// The words: the cache file, then key=value options.
		std::vector<std::string> words;

		for (usz at = 0; at < args.size();)
		{
			const usz first = args.find_first_not_of(" \t", at);

			if (first == umax)
			{
				break;
			}

			const usz last = args.find_first_of(" \t", first);
			words.push_back(args.substr(first, last == umax ? umax : last - first));
			at = last;
		}

		if (words.empty())
		{
			r.text = "spu-compile needs the SPU cache file (spu-<block size>-v1-tane.dat)";
			return r;
		}

		std::string path = words[0];

		if (!path.starts_with("/"))
		{
			path = ps5::paths::emulator_dir() + path;
		}

		std::string out_path = ps5::paths::logs_dir() + "spu-compile.bin";
		std::set<u64> only;
#ifdef RPCS3_PS5_HOST
		std::string cpu = "znver2"; // the console's CPU, whatever the machine running the harness is
#else
		std::string cpu = g_cfg.core.llvm_cpu.to_string();
#endif

		for (usz i = 1; i < words.size(); i++)
		{
			const std::string& w = words[i];

			if (w.starts_with("out="))
			{
				out_path = w.substr(4);

				if (!out_path.starts_with("/"))
				{
					out_path = ps5::paths::logs_dir() + out_path;
				}
			}
			else if (w.starts_with("only="))
			{
				for (usz at = 5; at < w.size();)
				{
					const usz comma = w.find(',', at);
					const std::string key = w.substr(at, comma == umax ? umax : comma - at);

					if (!key.empty())
					{
						only.insert(std::stoull(key, nullptr, 16));
					}

					at = comma == umax ? w.size() : comma + 1;
				}
			}
			else if (w.starts_with("cpu="))
			{
				cpu = w.substr(4);
			}
			else if (w.starts_with("ir="))
			{
				std::string ir_path = w.substr(3);

				if (!ir_path.starts_with("/"))
				{
					ir_path = ps5::paths::logs_dir() + ir_path;
				}

				fs::remove_file(ir_path);
				ps5::spuprof::set_ir_dump(ir_path);
			}
			else
			{
				r.text = fmt::format("spu-compile: unknown option '%s' (out=, only=, cpu=, ir=)", w);
				return r;
			}
		}

#ifndef LLVM_AVAILABLE
		r.text = "spu-compile: this build has no LLVM recompilers";
		return r;
#else
		std::string error;
		const std::vector<cache_entry> programs = read_cache(path, error);

		if (!error.empty())
		{
			r.text = "spu-compile: " + error;
			return r;
		}

		g_cfg.core.spu_decoder.set(spu_decoder_type::llvm);
		g_cfg.core.llvm_cpu.from_string(cpu);

		if (!g_fxo->is_init())
		{
			g_fxo->reset();
		}

		g_fxo->need<spu_runtime>();
		g_fxo->need<spu_cache>();

		const u64 announced_before = ps5::jitmap::count();
		u32 tried = 0, compiled = 0, failed = 0, mismatched = 0;
		const auto start = std::chrono::steady_clock::now();

		ps5::log::info("SPUCOMP", "spu-compile: %zu program(s) in %s; CPU %s, block size %s, float accuracy %s, insert lowering %s, extra passes '%s'%s",
			programs.size(), path.c_str(), cpu.c_str(), g_cfg.core.spu_block_size.to_string().c_str(), g_cfg.core.spu_xfloat_accuracy.to_string().c_str(),
			ps5_spu_insert_select() ? "Select" : "Stack", ps5_spu_extra_passes().c_str(), only.empty() ? "" : fmt::format(", only %zu key(s)", only.size()).c_str());

		named_thread worker("SPU Compile", [&]()
		{
			auto compiler = spu_recompiler_base::make_llvm_recompiler();
			compiler->init();

			std::vector<be_t<u32>> ls(SPU_LS_SIZE / 4);

			for (const cache_entry& e : programs)
			{
				if (!only.empty() && !only.contains(program_key(e.data)))
				{
					continue;
				}

				tried++;

				// As spu_cache::initialize: the program alone on a fake local storage, analysed again from its entry.
				for (u32 i = 0, pos = e.entry; i < e.data.size(); i++, pos += 4)
				{
					ls[pos / 4] = std::bit_cast<be_t<u32>>(e.data[i]);
				}

				spu_program func;
				func.entry_point = e.entry;
				func.lower_bound = e.entry;
				func.data = e.data;

				spu_program func2 = compiler->analyse(ls.data(), e.entry);

				if (func2 != func)
				{
					mismatched++;
				}
				else if (compiler->compile(std::move(func2)))
				{
					compiled++;
				}
				else
				{
					failed++;
				}

				for (u32 i = 0, pos = e.entry; i < e.data.size(); i++, pos += 4)
				{
					ls[pos / 4] = 0;
				}

				if (tried % 250 == 0)
				{
					ps5::log::info("SPUCOMP", "spu-compile: %u program(s) so far", tried);
				}
			}
		});

		worker();

		ps5::spuprof::set_ir_dump({});

		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

		// The functions the recompiler announced while it ran (the SPU programs' and the ubertrampolines), with their code.
		std::vector<u8> out;
		out.reserve(64 << 20);
		out.insert(out.end(), {'R', 'P', 'S', '5', 'S', 'P', 'C', '1'});
		put<u32>(out, 1);
		put<u32>(out, tried);
		put<u32>(out, compiled);
		put<u32>(out, failed + mismatched);
		const usz count_at = out.size();
		put<u32>(out, 0);
		put<u32>(out, 0);
		char extra[256]{};
		std::memcpy(extra, ps5_spu_extra_passes().data(), std::min<usz>(ps5_spu_extra_passes().size(), sizeof(extra) - 1));
		out.insert(out.end(), extra, extra + sizeof(extra));

		u32 functions = 0;
		u64 code_bytes = 0;

		for (const ps5::jitmap::entry& f : ps5::jitmap::snapshot())
		{
			if (f.seq <= announced_before || !(f.name.starts_with("__spu") || f.name.starts_with("__ub")) || f.size > (64u << 20))
			{
				continue;
			}

			put<u64>(out, f.address);
			put<u32>(out, static_cast<u32>(f.size));
			put<u32>(out, static_cast<u32>(f.name.size()));
			out.insert(out.end(), f.name.begin(), f.name.end());
			const u8* code = reinterpret_cast<const u8*>(f.address);
			out.insert(out.end(), code, code + f.size);
			functions++;
			code_bytes += f.size;
		}

		std::memcpy(out.data() + count_at, &functions, sizeof(functions));

		if (!fs::write_file(out_path, fs::rewrite, out))
		{
			r.text = fmt::format("spu-compile: cannot write %s (%s)", out_path, fs::g_tls_error);
			return r;
		}

		r.ok = compiled > 0 && !failed;
		r.text = fmt::format("%u program(s) of %zu tried, %u compiled, %u failed, %u analysed differently; %u function(s), %llu bytes of code, in %.1f s -> %s",
			tried, programs.size(), compiled, failed, mismatched, functions, static_cast<unsigned long long>(code_bytes), seconds, out_path);
		return r;
#endif
	}
}
