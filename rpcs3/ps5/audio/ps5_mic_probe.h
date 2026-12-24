// PS5SX3 TB18.5 (AI-assisted): the microphone probe. Can this title hear the console's microphone (the DualSense's own, or a headset on
// it) through libSceAudioIn, found while the title runs?
//
// RPCS3's cellMic takes its sound from OpenAL's capture calls, and the PS5 build has no OpenAL (ps5_openal_stub.cpp): a PS3 game that wants
// a microphone (EyePet and the other PS Eye games, voice chat) finds none. A few OpenAL calls written over sceAudioIn would give cellMic the
// controller's microphone, as PS5SX2 gives it to PS2 microphone games. But the title imports nothing from libSceAudioIn, and a title that
// imports from a module its process does not get never starts, on any console (tools/ps5/check-imports.sh). So everything here is looked
// up while the title runs, and the probe tells, on a tester's console, which way to the library works, or that none does and the capture
// has to live in the PS5SX3 Helper.
//
// Only with the flag file "micprobe" (any content) in <root>/flags/ or <root>/, with or without ".txt", the way ps5_usb_pad.h's flags are
// found; without it nothing here runs. Once per start of the title, in a thread of its own, about 10 s at most: nothing waits for it.
// Every step goes to boot.log as a [MICPROBE] line and to logs/mic-probe.txt (ps5_mic_probe.cpp lists the steps). Only levels are
// logged: no sound is kept.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

namespace ps5::audio
{
	// Starts the probe once if the flag file is there (later calls do nothing). Returns at once.
	void start_mic_probe();
}
