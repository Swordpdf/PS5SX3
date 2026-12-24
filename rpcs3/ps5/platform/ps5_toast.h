// RPCS3-PS5: notifications the way the console shows its own: a picture, a line in bold and one under it, in a channel of the
// system's (its trophy notifications' channel, for instance) and with a sound of the system's (the trophy ding).
//
// The console's interface draws them from a JSON description handed to libSceNotification's sceNotificationSend(), which a
// homebrew title's process cannot load (sceKernelLoadStartModule answers 0x80020063 on 11.xx and 12.xx; PS5SX2 2026-10-05). So
// the title sends a small program (toast_relay/ps5_toast_relay.c, embedded in the title) to the console's ELF loader on
// 127.0.0.1:9021 with the notification and its picture written into it; the loader runs it as a system process, which writes the
// picture under /data/rpcs3-ps5/toasts/ (the title cannot see /data, and the system's interface cannot see the title's /app0) and
// posts the notification, naming the picture /user/data/rpcs3-ps5/toasts/... when that path shows it (the same folder: the
// system's interface may have /user but no /data, as on the owner's PS5 Pro with the OnionHEN set-up, 2026-11-05). Without a
// loader (nothing listens on 9021) the text goes out as a plain notification (ps5::platform::notify), without its picture or sound.
//
// Callers only queue: a worker thread of its own sends one notification at a time (the relay takes about 3 s, the time the
// program waits before it ends so that the library is not unloaded under the thread that shows the notification), a few seconds
// apart, so a game's thread never waits for the console.
//
// Copyright (C) 2026 swordpdf, Phillow
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "util/types.hpp"

#include <string>
#include <vector>

namespace ps5::toast
{
	// The system's sounds (rawData.soundEffect).
	inline constexpr const char* sound_trophy = "psfx_trophy_toast";            // the trophy ding
	inline constexpr const char* sound_platinum = "psfx_platinum_trophy_toast"; // the platinum trophy's
	inline constexpr const char* sound_none = "none";

	// The system's channels (rawData.channelType): the console's notification settings and Do Not Disturb apply per channel.
	inline constexpr const char* channel_trophies = "Trophies";
	inline constexpr const char* channel_service = "ServiceFeedback";

	struct rich_toast
	{
		std::string message;        // the first line (bold)
		std::string sub_message;    // the line under it, or empty
		std::vector<u8> icon_png;   // the picture (a PNG file's bytes), or empty for none
		std::string sound;          // one of the sounds above, or empty for the system's usual notification sound
		std::string channel = channel_service;
	};

	// Queues it (never blocks; at most a few dozen wait, the rest are dropped with a line in the log). False when it was dropped.
	bool post(rich_toast toast);

	// No rich notification before `seconds` from now.
	void hold(u32 seconds);

	// Waits until every queued notification has gone out, at most timeout_ms; false when some are still waiting (boot.txt's
	// "trophy-toast", before the title leaves).
	bool flush(u32 timeout_ms);

	// Whether this build carries the relay program (the host harness does not: its notifications go to the log).
	bool has_relay();

	// The JSON the relay posts (exposed for the host harness's test): the notification in the shape the console's interface
	// expects (rawData with viewTemplateType "InteractiveToastTemplateB", useCaseId "IDC", viewData's icon, message and
	// subMessage, createdDateTime in UTC ending in Z, a localNotificationId), with the picture at icon_path when it is not empty.
	std::string make_json(const rich_toast& toast, const std::string& icon_path, s64 unix_ms, u32 serial);

	// Where the relay puts a picture: /data/rpcs3-ps5/toasts/<64-bit hash of its bytes>.png, so the same picture is written once.
	// The JSON names it so; the relay hands the system's interface /user/data/... instead when that path shows the file.
	std::string icon_path_for(const std::vector<u8>& png);
}
