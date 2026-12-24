#include "stdafx.h"
#include "ErrorCodes.h"
#include "PPUThread.h"
#include "SPUThread.h"

#ifdef RPCS3_PLATFORM_PS5
#include "ps5/platform/ps5_stop_rules.h"
#endif

LOG_CHANNEL(sys_log, "SYS");

bool g_log_all_errors = false;

s32 error_code::error_report(s32 result, const logs::message* channel, const char* fmt, const fmt_type_info* sup, const u64* args)
{
	static thread_local std::string g_tls_error_str;
	static thread_local std::unordered_map<std::string, usz> g_tls_error_stats;

	if (!channel)
	{
		channel = &sys_log.error;
	}

	if (!sup && !args)
	{
		if (!fmt)
		{
#ifdef RPCS3_PLATFORM_PS5
			// PS5SX3 TB13: a thread that ends (at the emulator's stop, all of them) printed one error line for every kind of failed call it
			// counted, and an error line also goes to klog and boot.log on the console, about 10 ms each: 2056 lines took an NBA 2K13 PPU
			// thread past the stop watchdog's 10 s ("Stopping the emulator took too long"), 1125 a Call of Duty Classic one. The most frequent
			// ones stay error lines, the others go to RPCS3.log only (ps5/platform/ps5_stop_rules.h).
			if (!g_tls_error_stats.empty())
			{
				const ps5::stop::error_stats_split split = ps5::stop::error_stats_report(g_tls_error_stats);

				for (const auto& [text, count] : split.loud)
				{
					channel->operator()("Stat: %s [x%u]", text, count);
				}

				for (const auto& [text, count] : split.quiet)
				{
					sys_log.notice("Stat: %s [x%u]", text, count);
				}

				if (!split.quiet.empty())
				{
					channel->operator()("Stat: %u more kind(s) of failed call (%u call(s) in all) are in RPCS3.log only", split.quiet.size(), split.quiet_calls);
				}
			}

			g_tls_error_stats.clear();
			return 0;
#endif

			// Report and clean error state
			for (auto&& pair : g_tls_error_stats)
			{
				if (pair.second > 3)
				{
					channel->operator()("Stat: %s [x%u]", pair.first, pair.second);
				}
			}

			g_tls_error_stats.clear();
			return 0;
		}
	}

	ensure(fmt);

	const char* func = "Unknown function";

	if (auto ppu = get_current_cpu_thread<ppu_thread>())
	{
		if (auto current = ppu->current_function)
		{
			func = current;
		}
	}
	else if (auto spu = get_current_cpu_thread<spu_thread>())
	{
		if (auto current = spu->current_func; current && spu->start_time)
		{
			func = current;
		}
	}

	// Format log message (use preallocated buffer)
	g_tls_error_str.clear();

	fmt::append(g_tls_error_str, "'%s' failed with 0x%08x", func, result);

	// Add spacer between error and fmt if necessary
	if (fmt[0] != ' ')
		g_tls_error_str += " : ";

	fmt::raw_append(g_tls_error_str, fmt, sup, args);

	// Update stats and check log threshold

	if (g_log_all_errors) [[unlikely]]
	{
		if (!g_tls_error_stats.empty())
		{
			// Report and clean error state
			error_report(0, nullptr, nullptr, nullptr, nullptr);
		}

		channel->operator()("%s", g_tls_error_str);
	}
	else
	{
		const auto stat = ++g_tls_error_stats[g_tls_error_str];

		if (stat <= 3)
		{
			channel->operator()("%s [%u]", g_tls_error_str, stat);
		}
	}

	return result;
}
