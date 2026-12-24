// RPCS3-PS5: the session logger's platform, for the code that runs inside the title (see lg.h; lg_plat_ps5.c is the ELF
// loader program's, lg_plat_host.c the host tests'). The title seeds wolfSSL the way RPCN's TLS does, shows notifications
// through the platform layer and puts the logger's lines in boot.log.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"

extern "C"
{
#include "lg.h"
}

#include "ps5/logging/ps5_log.h"
#include "ps5/platform/ps5_platform.h"
#include "ps5/platform/libc/ps5_entropy.h"

#include <errno.h>
#include <signal.h>

extern "C" int lg_plat_seed(unsigned char* out, unsigned size)
{
	return rpcs3_ps5_wolfssl_seed(out, size);
}

extern "C" void lg_plat_notify(const char* text)
{
	ps5::platform::notify(text);
}

extern "C" int lg_plat_pid_alive(int pid)
{
	if (pid <= 0)
	{
		return 0;
	}

	if (::kill(pid, 0) == 0)
	{
		return 1;
	}

	return errno == ESRCH ? 0 : -1;
}

extern "C" long long lg_plat_boot_time(void)
{
	return 0; // not needed in the title: every run but its own is over (lg_logger.c, run_over)
}

extern "C" const char* lg_plat_test_env(const char*)
{
	return nullptr; // the host tests' settings never apply on the console
}

extern "C" void lg_plat_log_line(const char* line)
{
	ps5::log::info("LOGGER", "%s", line);
}
