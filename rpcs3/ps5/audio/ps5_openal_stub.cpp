// RPCS3-PS5: TEMPORARY STUB (PORTING_STATUS.md). The one OpenAL function the core still names.
//
// There is no OpenAL on the PS5, so cellMic is built without it (WITHOUT_OPENAL, as on Android): no capture
// devices, and every capture call compiled out. What stays is cellMic's formatter for OpenAL error codes, which
// names alcGetString; nothing calls it in this build. This definition answers it honestly. Microphone input is
// to come from the console's own audio input later, not from OpenAL.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#include "alc.h"

extern "C" __attribute__((visibility("hidden"))) ALC_API const ALCchar* ALC_APIENTRY alcGetString(ALCdevice* /*device*/, ALCenum /*param*/) ALC_API_NOEXCEPT
{
	return "OpenAL is not available in the PS5 build";
}
