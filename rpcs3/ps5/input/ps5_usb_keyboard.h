// PS5SX3 friends (2026-11-22, AI-assisted; the owner: "can we also allow usb keyboards for input in that"): a USB keyboard types into the
// friends page's keyboard (a message, About me, Add Friend) through the system IME library's keyboard calls (libSceIme: sceImeKeyboardOpen,
// then sceImeUpdate), looked up while the title runs: the title imports nothing from libSceIme (a title that imports from a module its
// process does not get never starts: tools/ps5/check-imports.sh).
//
// Two routes (ps5_usb_keyboard.cpp): the system IME library's keyboard calls when the title can reach them (the keyboard's own layout),
// else the keyboard read directly over the console's USB nodes, as ps5_usb_pad.cpp reads pads (the US layout; taken the first time
// typing is wanted and kept until it is unplugged or PS5SX3 closes). The owner's 11.40 Pro
// (2026-11-22): the title has no libSceIme and sees none of its paths, so the second route there. Every step goes to boot.log as a [USBKBD]
// line and to logs/usb-keyboard.txt (what was found and taken, and for each time the keyboard was open how many keys came and of what kind:
// never what was typed). A marker, logs/usb-keyboard-marker.txt, keeps a step that took the title down from running again (delete it to
// try again); the flag file "nousbkbd" (in <root>/flags/ or <root>/) turns all of it off.
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/input/ps5_usb_keyboard_core.h"
#include "ps5/shelf/shelf_rpcn.h"

#include <vector>

namespace ps5::input::usb_keyboard
{
	// Typing wanted (the friends page's keyboard is open) or not: the keyboard's keys are opened for the title's user, or closed again by
	// the reader's thread. Cheap: called every frame. The first true starts that thread.
	void want(bool typing);

	// The keys typed since the last call (none while typing is not wanted).
	std::vector<shelf::typed_key> take();

	// (2026-11-22) The layout the keyboard read directly types with (the setting "USB keyboard layout"; the system IME library types
	// with the keyboard's own). Cheap: called every frame.
	void set_layout(kb_layout layout);
}
