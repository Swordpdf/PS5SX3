// RPCS3-PS5: the entropy that seeds wolfSSL's random generator (2026-10-02, m38: RPCN's TLS connection), and since m39
// the random bytes a PS3 game asks the system for (sys_ss_random_number_generator: LittleBigPlanet stopped at boot on it).
//
// wolfSSL seeds its generator from /dev/urandom on a FreeBSD system, which a title's sandbox may not offer, and the
// payload SDK platform layer's arc4random was not cryptographic (the title runtime's, since 2026-12-04, draws on RDRAND:
// platform/runtime/libc/ps5rt_misc.cpp; this file stays the one source for seeds).
// The PS5's Zen 2 cores have the hardware generator: RDSEED (the conditioned entropy source, the right one for seeds),
// RDRAND when RDSEED keeps reporting underflow. CPUID is asked first: an instruction the CPU lacks would end the title.
// A value that repeats, or is all zeros or all ones (a generator some Zen 2 firmware broke), is not taken.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "ps5_entropy.h"
#include "ps5/logging/ps5_log.h"

#include <cpuid.h>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace
{
	bool s_rdseed = false;
	bool s_rdrand = false;
	std::once_flag s_probe;

	void probe()
	{
		unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;

		if (__get_cpuid(1, &eax, &ebx, &ecx, &edx))
		{
			s_rdrand = (ecx >> 30) & 1;
		}

		if (__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx))
		{
			s_rdseed = (ebx >> 18) & 1;
		}

		ps5::log::info("NET", "TLS entropy: RDSEED %s, RDRAND %s", s_rdseed ? "yes" : "no", s_rdrand ? "yes" : "no");
	}

	bool rdseed64(uint64_t* value)
	{
		unsigned char ok = 0;
		__asm__ volatile("rdseed %0; setc %1" : "=r"(*value), "=qm"(ok) : : "cc");
		return ok;
	}

	bool rdrand64(uint64_t* value)
	{
		unsigned char ok = 0;
		__asm__ volatile("rdrand %0; setc %1" : "=r"(*value), "=qm"(ok) : : "cc");
		return ok;
	}
}

namespace
{
	// size bytes into output, 8 at a time; the seed prefers RDSEED, the PS3's random bytes RDRAND (much faster, and RDSEED
	// underflows under load). A value that is 0, all ones, or the one before is rejected (a broken generator answers that way).
	int fill(unsigned char* output, unsigned long long size, bool seed_first, const char* what)
	{
		std::call_once(s_probe, probe);

		if (!s_rdseed && !s_rdrand)
		{
			ps5::log::error("NET", "%s: the CPU reports neither RDSEED nor RDRAND", what);
			return -1;
		}

		uint64_t last = 0;
		int rejected = 0;

		for (unsigned long long done = 0; done < size;)
		{
			uint64_t value = 0;
			bool ok = false;

			for (int pass = 0; pass < 2 && !ok; pass++)
			{
				const bool use_seed = (pass == 0) == seed_first;

				for (int i = 0; i < 256 && !ok && (use_seed ? s_rdseed : s_rdrand); i++)
				{
					ok = use_seed ? rdseed64(&value) : rdrand64(&value);
				}
			}

			if (!ok || value == 0 || value == ~uint64_t{0} || value == last)
			{
				if (++rejected > 8)
				{
					ps5::log::error("NET", "%s: the CPU's generator failed (%s)", what, ok ? "repeated values" : "no value");
					return -1;
				}

				continue;
			}

			last = value;
			const unsigned long long n = size - done < 8 ? size - done : 8;
			std::memcpy(output + done, &value, static_cast<size_t>(n));
			done += n;
		}

		return 0;
	}
}

extern "C" int rpcs3_ps5_wolfssl_seed(unsigned char* output, unsigned int size)
{
	return fill(output, size, true, "TLS entropy (no seed for wolfSSL)");
}

extern "C" int rpcs3_ps5_random_bytes(unsigned char* output, unsigned long long size)
{
	return fill(output, size, false, "random bytes for the PS3");
}
