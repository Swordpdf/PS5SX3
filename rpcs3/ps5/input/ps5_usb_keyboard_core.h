// PS5SX3 friends (2026-11-22, AI-assisted): what ps5_usb_keyboard.cpp needs that is plain C++ (the host test checks it): the system IME
// library's keyboard calls it looks up while the title runs (names and NIDs), the shapes of what they pass, and which key of a USB
// keyboard types what into the friends page's keyboard.
//
// The shapes are the PS4 SDK's, which the PS5's libSceIme keeps: sceImeKeyboardOpen(user, param) with a handler in the param, then
// sceImeUpdate(handler) as often as the keys are wanted, each key a SceImeKeycode event: the key's USB usage code, the character it types
// with the keyboard's own layout and Shift (UCS-2), and a status word (which of the two is valid, the modifier keys held).
//
// Copyright (C) 2026 swordpdf
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include "ps5/shelf/shelf_rpcn.h"

#include <algorithm>
#include <bitset>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps5::input::usb_keyboard
{
	// A call looked up by name (libkernel's sceKernelDlsym turns a name into the NID a module exports it under), else by the NID itself:
	// the first 8 bytes of SHA-1(name and the usual suffix), in reverse, as base64 with '+' and '-' (the host test computes each again).
	struct symbol
	{
		const char* name;
		const char* nid;
	};

	inline constexpr symbol open_call{"sceImeKeyboardOpen", "eaFXjfJv3xs"};
	inline constexpr symbol close_call{"sceImeKeyboardClose", "PMVehSlfZ94"};
	inline constexpr symbol update_call{"sceImeUpdate", "-4GCfYdNF1s"};
	inline constexpr symbol resource_call{"sceImeKeyboardGetResourceId", "dKadqZFgKKQ"};
	inline constexpr symbol all_calls[] = {open_call, close_call, update_call, resource_call};

	// The events' ids (SceImeEventId) a keyboard sends.
	enum event_id : int32_t
	{
		event_open = 256,         // the keys come from now on
		event_key_down = 257,
		event_key_up = 258,
		event_key_repeat = 259,   // a key held down
		event_connection = 260,   // a keyboard was plugged in
		event_disconnection = 261,
		event_abort = 262,        // the system took the keys back
	};

	// SceImeKeycode's status bits used here.
	enum status_bit : uint32_t
	{
		keycode_valid = 0x1,
		character_valid = 0x2,
		l_ctrl = 0x100,
		l_alt = 0x400,
		l_gui = 0x800,
		r_ctrl = 0x1000,
		r_gui = 0x8000,
	};

	// SceImeKeycode (32 bytes: its character is the SDK's 16-bit wchar_t).
	struct ime_keycode
	{
		uint16_t keycode;   // the USB usage code (0x04 'a' ... 0x28 Enter, 0x29 Esc, 0x2A Backspace)
		char16_t character; // what it types, UCS-2
		uint32_t status;
		int32_t type;       // the keyboard's layout (SceImeKeyboardType)
		int32_t user;
		uint32_t resource;
		uint64_t timestamp;
	};
	static_assert(sizeof(ime_keycode) == 32);

	// SceImeEvent: its id, then a union of 64 bytes at least that starts 8 bytes in (it holds pointers); only the key code is read here.
	struct ime_event
	{
		int32_t id;
		uint32_t pad;
		union
		{
			ime_keycode keycode;
			uint8_t reserved[64];
		};
	};
	static_assert(sizeof(ime_event) == 72);

	using event_handler = void (*)(void* arg, const ime_event* e);

	// SceImeKeyboardParam (32 bytes).
	struct keyboard_param
	{
		uint32_t option;   // 0: the default
		uint8_t reserved1[4];
		void* arg;
		event_handler handler;
		uint8_t reserved2[8];
	};
	static_assert(sizeof(keyboard_param) == 32);

	// A UCS-2 character as UTF-8 ("" for a half of a surrogate pair: one does not come alone from a keyboard).
	inline std::string utf8_of(char16_t c)
	{
		std::string out;

		if (c < 0x80)
		{
			out += static_cast<char>(c);
		}
		else if (c < 0x800)
		{
			out += static_cast<char>(0xC0 | (c >> 6));
			out += static_cast<char>(0x80 | (c & 0x3F));
		}
		else if (c < 0xD800 || c > 0xDFFF)
		{
			out += static_cast<char>(0xE0 | (c >> 12));
			out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
			out += static_cast<char>(0x80 | (c & 0x3F));
		}

		return out;
	}

	// What a key down (or held) types into the friends page's keyboard: a character it makes (with the keyboard's layout and Shift; AltGr
	// too, the right Alt, as European layouts type @ and the like with it), or Backspace, Enter (the main one or the keypad's), Esc. Nothing
	// with Ctrl or the Windows key held (shortcuts, not typing), for a control character, or for another key (arrows, F keys, Tab).
	inline std::optional<shelf::typed_key> key_of(uint16_t keycode, char16_t character, uint32_t status)
	{
		using kind = shelf::typed_key::kind;

		if (status & (l_ctrl | r_ctrl | l_gui | r_gui))
		{
			return std::nullopt;
		}

		switch (keycode)
		{
		case 0x2A: return shelf::typed_key{kind::backspace, {}};
		case 0x28:
		case 0x58: return shelf::typed_key{kind::enter, {}};
		case 0x29: return shelf::typed_key{kind::escape, {}};
		case 0x4F: return shelf::typed_key{kind::right, {}};
		case 0x50: return shelf::typed_key{kind::left, {}};
		case 0x51: return shelf::typed_key{kind::down, {}};
		case 0x52: return shelf::typed_key{kind::up, {}};
		case 0x2B: return shelf::typed_key{kind::tab, {}}; // (2026-11-22)
		default: break;
		}

		// (the left Alt types nothing on these layouts: a menu key elsewhere)
		if ((status & character_valid) && !(status & l_alt) && character >= 0x20 && !(character >= 0x7F && character < 0xA0))
		{
			std::string text = utf8_of(character);

			if (!text.empty())
			{
				return shelf::typed_key{kind::text, std::move(text)};
			}
		}

		return std::nullopt;
	}

	// ---- The keyboard read directly (the owner's 11.40 Pro: the title gets no libSceIme, 2026-11-22) ----------------------------------
	//
	// Over the console's FreeBSD USB nodes, as ps5_usb_pad.cpp reads pads: the keyboard's boot interface (HID class 3, subclass 1,
	// protocol 1, which every USB keyboard has), switched to the boot protocol, sends 8-byte reports: the modifier keys' bits, a reserved
	// byte, then the usage codes of up to six keys held. Those are turned into characters here with the US layout (the keyboard's own
	// layout setting is the system's, out of reach this way).

	// The boot keyboard interface of a configuration descriptor, with its interrupt IN endpoint (ok false: none).
	struct boot_keyboard
	{
		bool ok = false;
		uint8_t iface = 0;
		uint8_t ep_in = 0;
		uint16_t max_packet = 8;
	};

	inline boot_keyboard find_boot_keyboard(const uint8_t* d, size_t n)
	{
		boot_keyboard cur;
		bool in_iface = false;

		for (size_t i = 0; i + 2 <= n;)
		{
			const uint8_t len = d[i];
			const uint8_t type = d[i + 1];

			if (len < 2 || i + len > n)
			{
				break;
			}

			if (type == 4 && len >= 9) // an interface: class 3, subclass 1 (boot), protocol 1 (keyboard), its first setting
			{
				if (cur.ok)
				{
					return cur;
				}

				in_iface = d[i + 3] == 0 && d[i + 5] == 3 && d[i + 6] == 1 && d[i + 7] == 1;
				cur = boot_keyboard{};
				cur.iface = d[i + 2];
			}
			else if (type == 5 && len >= 7 && in_iface && !cur.ok && (d[i + 2] & 0x80) && (d[i + 3] & 3) == 3) // its interrupt IN endpoint
			{
				cur.ep_in = d[i + 2];
				cur.max_packet = static_cast<uint16_t>((d[i + 4] | (d[i + 5] << 8)) & 0x7FF);
				cur.ok = true;
			}

			i += len;
		}

		return cur.ok ? cur : boot_keyboard{};
	}

	// The boot report's modifier bits.
	enum boot_modifier : uint8_t
	{
		mod_l_ctrl = 0x01, mod_l_shift = 0x02, mod_l_alt = 0x04, mod_l_gui = 0x08,
		mod_r_ctrl = 0x10, mod_r_shift = 0x20, mod_r_alt = 0x40, mod_r_gui = 0x80,
	};

	// A key's usage code with the US layout: a character (Shift, and Caps Lock for the letters), Backspace, Enter (the keypad's too), Esc;
	// nothing for the others (arrows, F keys, Tab, Delete: the field has no cursor).
	inline std::optional<shelf::typed_key> us_key(uint8_t usage, bool shift, bool caps)
	{
		using kind = shelf::typed_key::kind;

		if (usage >= 0x04 && usage <= 0x1D)
		{
			const bool upper = shift != caps;
			return shelf::typed_key{kind::text, std::string(1, static_cast<char>((upper ? 'A' : 'a') + (usage - 0x04)))};
		}

		static constexpr char digits[] = "1234567890";
		static constexpr char shifted_digits[] = "!@#$%^&*()";

		if (usage >= 0x1E && usage <= 0x27)
		{
			return shelf::typed_key{kind::text, std::string(1, (shift ? shifted_digits : digits)[usage - 0x1E])};
		}

		// 0x2C space ... 0x38 slash (0x32 is the non-US # key), then the keypad (Num Lock taken as on) and the non-US backslash key
		struct pair
		{
			uint8_t usage;
			char plain;
			char shifted;
		};

		static constexpr pair symbols[] = {{0x2C, ' ', ' '}, {0x2D, '-', '_'}, {0x2E, '=', '+'}, {0x2F, '[', '{'}, {0x30, ']', '}'}, {0x31, '\\', '|'},
			{0x32, '#', '~'}, {0x33, ';', ':'}, {0x34, '\'', '"'}, {0x35, '`', '~'}, {0x36, ',', '<'}, {0x37, '.', '>'}, {0x38, '/', '?'},
			{0x54, '/', '/'}, {0x55, '*', '*'}, {0x56, '-', '-'}, {0x57, '+', '+'}, {0x59, '1', '1'}, {0x5A, '2', '2'}, {0x5B, '3', '3'},
			{0x5C, '4', '4'}, {0x5D, '5', '5'}, {0x5E, '6', '6'}, {0x5F, '7', '7'}, {0x60, '8', '8'}, {0x61, '9', '9'}, {0x62, '0', '0'},
			{0x63, '.', '.'}, {0x64, '\\', '|'}};

		for (const pair& p : symbols)
		{
			if (p.usage == usage)
			{
				return shelf::typed_key{kind::text, std::string(1, shift ? p.shifted : p.plain)};
			}
		}

		switch (usage)
		{
		case 0x2A: return shelf::typed_key{kind::backspace, {}};
		case 0x28:
		case 0x58: return shelf::typed_key{kind::enter, {}};
		case 0x29: return shelf::typed_key{kind::escape, {}};
		case 0x4F: return shelf::typed_key{kind::right, {}};
		case 0x50: return shelf::typed_key{kind::left, {}};
		case 0x51: return shelf::typed_key{kind::down, {}};
		case 0x52: return shelf::typed_key{kind::up, {}};
		case 0x2B: return shelf::typed_key{kind::tab, {}}; // (2026-11-22)
		default: return std::nullopt;
		}
	}

	// ---- Layouts (2026-11-22, the owner: "keyboard polish": other layouts than the US one) ----------------------------------------------
	//
	// The keyboard read directly sends key positions (usage codes), not characters: the layout makes them characters. US, UK, German,
	// French, Spanish and Italian: each one is the US layout with its own keys over it (plain, Shift, AltGr: the right Alt). Dead keys
	// (´ ` ^ ¨) type themselves.

	enum class kb_layout : uint8_t
	{
		us,
		uk,
		de,
		fr,
		es,
		it,
	};

	// The setting's value ("us", "uk", "de", "fr", "es", "it"); "auto" or anything else: from the menu's language (`lang_code`: "fr", "es",
	// "de", "it" have their own layout; the others type with the US one).
	inline kb_layout layout_of(std::string_view value, std::string_view lang_code)
	{
		const std::string_view v = value == "auto" || value.empty() ? lang_code : value;
		return v == "uk" && value == "uk" ? kb_layout::uk : v == "de" ? kb_layout::de : v == "fr" ? kb_layout::fr : v == "es" ? kb_layout::es :
			v == "it" ? kb_layout::it : kb_layout::us;
	}

	inline const char* layout_name(kb_layout l)
	{
		switch (l)
		{
		case kb_layout::uk: return "UK";
		case kb_layout::de: return "German";
		case kb_layout::fr: return "French";
		case kb_layout::es: return "Spanish";
		case kb_layout::it: return "Italian";
		default: return "US";
		}
	}

	struct key_chars
	{
		uint8_t usage;
		const char* plain;
		const char* shift;
		const char* altgr; // nullptr: nothing
		bool letter;       // Caps Lock works on it as Shift
	};

	inline const key_chars* layout_key_chars(kb_layout l, uint8_t usage)
	{
		static constexpr key_chars uk[] = {{0x1F, "2", "\"", nullptr, false}, {0x20, "3", "\xC2\xA3", nullptr, false}, {0x21, "4", "$", "\xE2\x82\xAC", false},
			{0x34, "'", "@", nullptr, false}, {0x32, "#", "~", nullptr, false}, {0x64, "\\", "|", nullptr, false}, {0x35, "`", "\xC2\xAC", "\xC2\xA6", false}};
		static constexpr key_chars de[] = {{0x1C, "z", "Z", nullptr, true}, {0x1D, "y", "Y", nullptr, true}, {0x14, "q", "Q", "@", true},
			{0x08, "e", "E", "\xE2\x82\xAC", true}, {0x10, "m", "M", "\xC2\xB5", true}, {0x1F, "2", "\"", "\xC2\xB2", false},
			{0x20, "3", "\xC2\xA7", "\xC2\xB3", false}, {0x23, "6", "&", nullptr, false}, {0x24, "7", "/", "{", false}, {0x25, "8", "(", "[", false},
			{0x26, "9", ")", "]", false}, {0x27, "0", "=", "}", false}, {0x2D, "\xC3\x9F", "?", "\\", false}, {0x2E, "\xC2\xB4", "`", nullptr, false},
			{0x2F, "\xC3\xBC", "\xC3\x9C", nullptr, true}, {0x30, "+", "*", "~", false}, {0x32, "#", "'", nullptr, false},
			{0x33, "\xC3\xB6", "\xC3\x96", nullptr, true}, {0x34, "\xC3\xA4", "\xC3\x84", nullptr, true}, {0x35, "^", "\xC2\xB0", nullptr, false},
			{0x36, ",", ";", nullptr, false}, {0x37, ".", ":", nullptr, false}, {0x38, "-", "_", nullptr, false}, {0x64, "<", ">", "|", false}};
		static constexpr key_chars fr[] = {{0x14, "a", "A", nullptr, true}, {0x04, "q", "Q", nullptr, true}, {0x1A, "z", "Z", nullptr, true},
			{0x1D, "w", "W", nullptr, true}, {0x33, "m", "M", nullptr, true}, {0x10, ",", "?", nullptr, false}, {0x08, "e", "E", "\xE2\x82\xAC", true},
			{0x1E, "&", "1", nullptr, false}, {0x1F, "\xC3\xA9", "2", "~", false}, {0x20, "\"", "3", "#", false}, {0x21, "'", "4", "{", false},
			{0x22, "(", "5", "[", false}, {0x23, "-", "6", "|", false}, {0x24, "\xC3\xA8", "7", "`", false}, {0x25, "_", "8", "\\", false},
			{0x26, "\xC3\xA7", "9", "^", false}, {0x27, "\xC3\xA0", "0", "@", false}, {0x2D, ")", "\xC2\xB0", "]", false}, {0x2E, "=", "+", "}", false},
			{0x2F, "^", "\xC2\xA8", nullptr, false}, {0x30, "$", "\xC2\xA3", "\xC2\xA4", false}, {0x32, "*", "\xC2\xB5", nullptr, false},
			{0x34, "\xC3\xB9", "%", nullptr, false}, {0x35, "\xC2\xB2", "\xC2\xB2", nullptr, false}, {0x36, ";", ".", nullptr, false},
			{0x37, ":", "/", nullptr, false}, {0x38, "!", "\xC2\xA7", nullptr, false}, {0x64, "<", ">", nullptr, false}};
		static constexpr key_chars es[] = {{0x08, "e", "E", "\xE2\x82\xAC", true}, {0x1E, "1", "!", "|", false}, {0x1F, "2", "\"", "@", false},
			{0x20, "3", "\xC2\xB7", "#", false}, {0x21, "4", "$", "~", false}, {0x23, "6", "&", "\xC2\xAC", false}, {0x24, "7", "/", nullptr, false},
			{0x25, "8", "(", nullptr, false}, {0x26, "9", ")", nullptr, false}, {0x27, "0", "=", nullptr, false}, {0x2D, "'", "?", nullptr, false},
			{0x2E, "\xC2\xA1", "\xC2\xBF", nullptr, false}, {0x2F, "`", "^", "[", false}, {0x30, "+", "*", "]", false},
			{0x32, "\xC3\xA7", "\xC3\x87", "}", true}, {0x33, "\xC3\xB1", "\xC3\x91", nullptr, true}, {0x34, "\xC2\xB4", "\xC2\xA8", "{", false},
			{0x35, "\xC2\xBA", "\xC2\xAA", "\\", false}, {0x36, ",", ";", nullptr, false}, {0x37, ".", ":", nullptr, false},
			{0x38, "-", "_", nullptr, false}, {0x64, "<", ">", nullptr, false}};
		static constexpr key_chars it[] = {{0x08, "e", "E", "\xE2\x82\xAC", true}, {0x1F, "2", "\"", nullptr, false}, {0x20, "3", "\xC2\xA3", nullptr, false},
			{0x23, "6", "&", nullptr, false}, {0x24, "7", "/", nullptr, false}, {0x25, "8", "(", nullptr, false}, {0x26, "9", ")", nullptr, false},
			{0x27, "0", "=", nullptr, false}, {0x2D, "'", "?", nullptr, false}, {0x2E, "\xC3\xAC", "^", nullptr, false},
			{0x2F, "\xC3\xA8", "\xC3\xA9", "[", false}, {0x30, "+", "*", "]", false}, {0x32, "\xC3\xB9", "\xC2\xA7", nullptr, false},
			{0x33, "\xC3\xB2", "\xC3\xA7", "@", false}, {0x34, "\xC3\xA0", "\xC2\xB0", "#", false}, {0x35, "\\", "|", nullptr, false},
			{0x36, ",", ";", nullptr, false}, {0x37, ".", ":", nullptr, false}, {0x38, "-", "_", nullptr, false}, {0x64, "<", ">", nullptr, false}};

		const auto find = [usage](const auto& table) -> const key_chars*
		{
			for (const key_chars& k : table)
			{
				if (k.usage == usage)
				{
					return &k;
				}
			}

			return nullptr;
		};

		switch (l)
		{
		case kb_layout::uk: return find(uk);
		case kb_layout::de: return find(de);
		case kb_layout::fr: return find(fr);
		case kb_layout::es: return find(es);
		case kb_layout::it: return find(it);
		default: return nullptr;
		}
	}

	// A key's usage code with a layout: what us_key makes of it, with the layout's own keys over it (AltGr types only what the layout
	// gives it).
	inline std::optional<shelf::typed_key> layout_key(kb_layout l, uint8_t usage, bool shift, bool caps, bool altgr)
	{
		if (const key_chars* k = layout_key_chars(l, usage))
		{
			const char* s = altgr ? k->altgr : (shift != (caps && k->letter)) ? k->shift : k->plain;
			return s && *s ? std::optional<shelf::typed_key>(shelf::typed_key{shelf::typed_key::kind::text, s}) : std::nullopt;
		}

		if (altgr)
		{
			return std::nullopt;
		}

		return us_key(usage, shift, caps);
	}

	// The keys held (every interface's reports together), Caps Lock, and the key that repeats while held (the last one pressed that typed
	// something).
	struct boot_state
	{
		std::bitset<256> down; // usages held (modifiers are in `mods`)
		uint8_t mods = 0;
		bool caps = false;
		uint8_t repeat = 0;
		kb_layout layout = kb_layout::us; // (the reader sets it from the setting)
		unsigned changes = 0; // (for the log: reports that changed what is held, and keys that went down, typing or not)
		unsigned downs = 0;
	};

	// What is held now (`held`: usages; modifiers 0xE0-0xE7 among them or in `mods`): the keys newly down as what they type. Nothing types
	// with Ctrl, Alt or the Windows key held (the US layout has no AltGr characters).
	inline std::vector<shelf::typed_key> held_keys(boot_state& s, uint8_t mods, const std::bitset<256>& held_in)
	{
		std::vector<shelf::typed_key> out;
		std::bitset<256> held = held_in;

		for (unsigned m = 0; m < 8; m++)
		{
			if (held[0xE0 + m])
			{
				mods |= static_cast<uint8_t>(1u << m);
				held[0xE0 + m] = false;
			}
		}

		held[0] = held[1] = held[2] = held[3] = false; // (none, the "too many keys" code, two error codes)
		const bool shift = mods & (mod_l_shift | mod_r_shift);
		const bool blocked = mods & (mod_l_ctrl | mod_r_ctrl | mod_l_alt | mod_l_gui | mod_r_gui);
		const bool altgr = mods & mod_r_alt; // (AltGr: the layout says what it types)
		s.changes += mods != s.mods || held != s.down;
		const std::bitset<256> newly = held & ~s.down;

		for (unsigned u = 4; u < 256; u++)
		{
			if (!newly[u])
			{
				continue;
			}

			s.downs++;

			if (u == 0x39) // Caps Lock
			{
				s.caps = !s.caps;
				continue;
			}

			if (blocked)
			{
				continue;
			}

			if (std::optional<shelf::typed_key> key = layout_key(s.layout, static_cast<uint8_t>(u), shift, s.caps, altgr))
			{
				out.push_back(std::move(*key));
				s.repeat = static_cast<uint8_t>(u);
			}
		}

		if (!s.repeat || !held[s.repeat] || blocked) // (the repeating key let go: no more repeats)
		{
			s.repeat = 0;
		}

		s.down = held;
		s.mods = mods;
		return out;
	}

	// A boot report (8 bytes: the modifiers, a reserved byte, up to six keys; a report ID first makes 9): what held_keys makes of it. The
	// keyboard's "too many keys" report (usage 1 in every slot) changes nothing.
	inline std::vector<shelf::typed_key> boot_report(boot_state& s, const uint8_t* r, size_t n)
	{
		if (n == 9 && r[0] >= 1 && r[0] <= 15)
		{
			r++;
			n--;
		}

		if (n < 8 || (r[2] == 0x01 && r[3] == 0x01))
		{
			return {};
		}

		std::bitset<256> held;

		for (size_t k = 2; k < 8; k++)
		{
			held[r[k]] = true;
		}

		return held_keys(s, r[0], held);
	}

	// ---- Any keyboard interface, read by its HID report descriptor (2026-11-22: the owner's Logitech G515 TKL has three HID interfaces;
	// with only its boot interface taken, most keys went missing and then none came) -------------------------------------------------

	// A HID interface of a configuration descriptor with an interrupt IN endpoint.
	struct hid_interface
	{
		uint8_t iface = 0;
		uint8_t subclass = 0, protocol = 0; // 1/1: a boot keyboard
		uint8_t ep_in = 0;
		uint16_t max_packet = 8;
		uint16_t report_desc_len = 0;      // from its HID descriptor
	};

	inline std::vector<hid_interface> hid_interfaces(const uint8_t* d, size_t n)
	{
		std::vector<hid_interface> out;
		hid_interface cur;
		bool in_iface = false, have_ep = false;

		const auto close = [&]()
		{
			if (in_iface && have_ep)
			{
				out.push_back(cur);
			}
		};

		for (size_t i = 0; i + 2 <= n;)
		{
			const uint8_t len = d[i];
			const uint8_t type = d[i + 1];

			if (len < 2 || i + len > n)
			{
				break;
			}

			if (type == 4 && len >= 9)
			{
				close();
				cur = hid_interface{};
				cur.iface = d[i + 2];
				cur.subclass = d[i + 6];
				cur.protocol = d[i + 7];
				in_iface = d[i + 3] == 0 && d[i + 5] == 3;
				have_ep = false;
			}
			else if (type == 0x21 && len >= 9 && in_iface && d[i + 6] == 0x22)
			{
				cur.report_desc_len = static_cast<uint16_t>(d[i + 7] | (d[i + 8] << 8));
			}
			else if (type == 5 && len >= 7 && in_iface && !have_ep && (d[i + 2] & 0x80) && (d[i + 3] & 3) == 3)
			{
				cur.ep_in = d[i + 2];
				cur.max_packet = static_cast<uint16_t>((d[i + 4] | (d[i + 5] << 8)) & 0x7FF);
				have_ep = true;
			}

			i += len;
		}

		close();
		return out;
	}

	// The key fields of a report descriptor (the keyboard usage page, 7): a bitmap (one bit a key, as N-key rollover keyboards send) or an
	// array (each slot a key's code, as boot keyboards send).
	struct key_field
	{
		uint8_t report_id = 0;
		uint32_t bit = 0;   // where it starts, after the report ID byte
		uint32_t size = 0;  // bits a slot
		uint32_t count = 0; // slots
		bool array = false;
		uint16_t usage_min = 0; // a bitmap's first key, or an array's code for its logical minimum
		int32_t lmin = 0, lmax = 0;
	};

	struct key_layout
	{
		bool has_ids = false;
		std::vector<key_field> fields;
		bool ok() const { return !fields.empty(); }
	};

	inline key_layout parse_keyboard(const uint8_t* d, size_t n)
	{
		key_layout out;

		struct globals
		{
			uint16_t page = 0;
			int32_t lmin = 0, lmax = 0;
			uint32_t size = 0, count = 0;
			uint8_t id = 0;
		} g;

		std::vector<globals> stack;
		std::vector<uint32_t> usages;
		uint32_t umin = 0;
		bool have_min = false;
		uint32_t offset[256] = {};

		for (size_t i = 0; i < n;)
		{
			const uint8_t prefix = d[i];

			if (prefix == 0xFE) // a long item
			{
				if (i + 2 >= n)
				{
					break;
				}

				i += 3 + d[i + 1];
				continue;
			}

			const int len = (prefix & 3) == 3 ? 4 : (prefix & 3);

			if (i + 1 + len > n)
			{
				break;
			}

			const uint8_t* data = d + i + 1;
			uint32_t u = 0;

			for (int k = 0; k < len; k++)
			{
				u |= static_cast<uint32_t>(data[k]) << (8 * k);
			}

			const int32_t sv = len == 1 ? static_cast<int8_t>(u) : len == 2 ? static_cast<int16_t>(u) : static_cast<int32_t>(u);

			switch (prefix & 0xFC)
			{
			case 0x80: // Input
			{
				uint32_t& off = offset[g.id];

				if (g.size == 0 || g.size > 16 || g.count > 512 || off + g.size * g.count > 8192)
				{
					usages.clear();
					have_min = false;
					break;
				}

				const bool constant = u & 1;
				const bool variable = u & 2;
				const uint32_t first = !usages.empty() ? (usages[0] & 0xFFFF) : have_min ? umin : 0;
				const uint16_t page = !usages.empty() && (usages[0] >> 16) ? static_cast<uint16_t>(usages[0] >> 16) : g.page;

				if (!constant && page == 7)
				{
					key_field f;
					f.report_id = g.id;
					f.bit = off;
					f.size = g.size;
					f.count = g.count;
					f.array = !variable;
					f.usage_min = static_cast<uint16_t>(first);
					f.lmin = g.lmin;
					f.lmax = g.lmax < g.lmin && g.size < 32 ? static_cast<int32_t>((1u << g.size) - 1) : g.lmax;
					out.fields.push_back(f);
				}

				off += g.size * g.count;
				usages.clear();
				have_min = false;
				break;
			}
			case 0x90: // Output
			case 0xB0: // Feature
			case 0xA0: // Collection
				usages.clear();
				have_min = false;
				break;
			case 0x04: g.page = static_cast<uint16_t>(u); break;
			case 0x14: g.lmin = sv; break;
			case 0x24: g.lmax = len ? sv : 0; break;
			case 0x74: g.size = u; break;
			case 0x84:
				g.id = static_cast<uint8_t>(u);
				out.has_ids = true;
				break;
			case 0x94: g.count = u; break;
			case 0xA4: stack.push_back(g); break;
			case 0xB4:
				if (!stack.empty())
				{
					g = stack.back();
					stack.pop_back();
				}

				break;
			case 0x08: usages.push_back(len == 4 ? u : (u & 0xFFFF)); break;
			case 0x18:
				umin = u & 0xFFFF;
				have_min = true;
				break;
			default: break;
			}

			i += 1 + len;
		}

		return out;
	}

	// The keys a report holds down (usages; the modifiers as 0xE0-0xE7). False: not a report of this layout's (another report ID).
	inline bool decode_keys(const key_layout& l, const uint8_t* r, size_t n, std::bitset<256>& held)
	{
		uint8_t id = 0;

		if (l.has_ids)
		{
			if (n == 0)
			{
				return false;
			}

			id = r[0];
			r++;
			n--;
		}

		const auto bits = [&](uint32_t bit, uint32_t size)
		{
			uint32_t v = 0;

			for (uint32_t k = 0; k < size; k++)
			{
				const uint32_t b = bit + k;

				if (b / 8 < n && ((r[b / 8] >> (b % 8)) & 1))
				{
					v |= 1u << k;
				}
			}

			return v;
		};

		bool any = false;

		for (const key_field& f : l.fields)
		{
			if (f.report_id != id || f.bit / 8 >= n)
			{
				continue;
			}

			any = true;

			for (uint32_t k = 0; k < f.count; k++)
			{
				const uint32_t v = bits(f.bit + k * f.size, f.size);

				if (f.array)
				{
					if (v != 0 && static_cast<int32_t>(v) >= f.lmin && static_cast<int32_t>(v) <= f.lmax)
					{
						const uint32_t usage = f.usage_min + (v - static_cast<uint32_t>(f.lmin));

						if (usage < 256)
						{
							held[usage] = true;
						}
					}
				}
				else if (v && f.usage_min + k < 256)
				{
					held[f.usage_min + k] = true;
				}
			}
		}

		return any;
	}

	// For the log: a layout's key fields ("id 1: 8-key bitmap from 0xe0, id 1: 6-slot array from 0").
	inline std::string describe(const key_layout& l)
	{
		std::string out;

		for (const key_field& f : l.fields)
		{
			char b[96];
			std::snprintf(b, sizeof(b), "%sid %u: %u-%s from %#x", out.empty() ? "" : ", ", f.report_id, f.count,
				f.array ? "slot array" : "key bitmap", f.usage_min);
			out += b;
		}

		return out.empty() ? "no keys" : out;
	}

	// The repeating key's character again (as the last report's Shift and Caps Lock make it): 0.45 s after it went down, then every 40 ms.
	inline std::optional<shelf::typed_key> repeat_key(const boot_state& s)
	{
		return s.repeat ? layout_key(s.layout, s.repeat, s.mods & (mod_l_shift | mod_r_shift), s.caps, s.mods & mod_r_alt) : std::nullopt;
	}

	inline constexpr int repeat_delay_ms = 450;
	inline constexpr int repeat_every_ms = 40;

	// How many repeats are due `elapsed_ms` past the time the next one was due (that one included): reads wait up to 100 ms, so the
	// repeats a wait held back come together after it. At most 8 at once.
	inline int repeats_due(int elapsed_ms)
	{
		return elapsed_ms < 0 ? 0 : std::min(8, 1 + elapsed_ms / repeat_every_ms);
	}
}
