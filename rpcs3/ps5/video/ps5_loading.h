// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_lang.h"

enum class msg_dialog_source;
namespace rsx::overlays { struct compiled_resource; }

namespace ps5::loading
{
	void configure(bool simple, shelf::lang language);

	enum class presentation
	{
		legacy,
		startup,
		saving,
	};

	presentation draw_progress(rsx::overlays::compiled_resource& out, msg_dialog_source source, unsigned bars, bool has_artwork);
}
