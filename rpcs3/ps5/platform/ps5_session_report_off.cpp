// RPCS3-PS5: the session report uploader compiled out (cmake -DRPCS3_PS5_LOG_UPLOAD=OFF): the same calls, doing nothing.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "stdafx.h"
#include "ps5_session_report.h"

namespace ps5::sessionreport
{
	void set_enabled(bool)
	{
	}

	void begin(const std::string&)
	{
	}

	void start_upload()
	{
	}
} // namespace ps5::sessionreport
