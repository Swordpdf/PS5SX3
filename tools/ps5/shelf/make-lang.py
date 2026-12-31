#!/usr/bin/env python3
# RPCS3-PS5 launcher: makes rpcs3/ps5/shelf/shelf_lang_tables.inc from the menu's languages, rpcs3/ps5/shelf/lang/<code>.json:
#
#   en.json   the formats in English (the texts made from numbers or pieces: see shelf_lang.h, struct lang_formats)
#   fr.json   French (the shipped table of PS5SX3 PR #2), es.json, de.json, it.json, ru.json, el.json, uk.json:
#             {"language": "<code>", "strings": {"<English text>": "<translation>", ...}, "formats": {"<key>": ..., ...}}
#
# The English texts of fr.json's "strings" are the menu's texts: every language must have exactly those, and every format key of
# en.json, with the same printf specifiers in the same order (%d, %s, %%) and the plural forms its language needs. Run it after a
# change to a language file (check-only with --check: the .inc must be what the files give).
#
#   python3 tools/ps5/shelf/make-lang.py [--check]
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

import json
import os
import re
import sys

root = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
shelf = os.path.join(root, "rpcs3", "ps5", "shelf")
lang_dir = os.path.join(shelf, "lang")
out_path = os.path.join(shelf, "shelf_lang_tables.inc")

LANGS = ["en", "fr", "es", "de", "it", "ru", "el", "uk"]   # the order of enum class shelf::lang
PLURAL_CATEGORIES = {"ru": ("one", "few", "many"), "uk": ("one", "few", "many")}   # the others: one, other
SPEC = re.compile(r"%(?:%|[-+ #0]*\d*(?:\.\d+)?(?:ll|l|z)?[dsu])")

# The order of struct lang_formats (shelf_lang.h): (key, kind) with kind "text", "plural" or "months".
FORMAT_FIELDS = [
    ("language_name", "text"), ("played_now", "text"), ("played_minutes", "plural"), ("played_hours", "plural"), ("played_days", "plural"),
    ("in_total", "text"), ("less_than_a_minute", "text"), ("duration_minutes", "text"), ("duration_hours_minutes", "text"),
    ("games", "plural"), ("earned_on", "text"), ("earned_on_first_day", "text"), ("months_short", "months"), ("percent", "text"),
    ("trophies_earned", "plural"), ("set_of", "text"), ("installing_of", "text"), ("colon", "text"), ("libs_changed", "text"),
    ("rec_lead", "text"), ("rec_off_game", "text"), ("rec_off_all", "text"), ("rec_off_own_config", "text"), ("rec_off_no_title_id", "text"),
    ("rec_fixes", "plural"), ("rec_needs_firmware", "text"), ("rec_first_start_longer", "text"), ("rec_patches_off", "text"),
    ("rec_patches", "plural"), ("rec_fps_off_switch", "text"), ("rec_fps_off_limit", "text"), ("rec_fps", "text"), ("rec_nothing", "text"),
    ("first_start_notice", "text"), ("rpcn_connection_failed", "text"), ("rpcn_login_rejected", "text"), ("rpcn_valid", "text"),
    ("rpcn_invalid_host", "text"), ("rpcn_bad_username", "text"), ("rpcn_bad_token", "text"), ("rpcn_empty_password", "text"),
    ("rpcn_password_failed", "text"), ("rpcn_enter_password", "text"), ("rpcn_saved", "text"), ("rpcn_connecting", "text"),
    ("rpcn_test_running", "text"), ("trophy_platinum", "text"),
    ("trophy_gold", "text"), ("trophy_silver", "text"), ("trophy_bronze", "text"), ("trophy_other", "text"),
    # PS5SX3 TB9: sizes, and the Delete Game page.
    ("decimal_point", "text"), ("size_kb", "text"), ("size_mb", "text"), ("size_gb", "text"), ("uninstall_frees", "text"),
    ("uninstall_more", "plural"), ("uninstall_saves", "plural"), ("uninstall_confirm", "text"), ("uninstall_progress", "text"),
    ("uninstall_done", "text"),
    # PS5SX3 TB9: why a game cannot start, with a part of its own (a file's name, versions): %s only (shelf::translate_problem).
    ("problem_licence", "text"), ("start_firmware", "text"),
    # PS5SX3 TB10: a PSN game whose .rap is there and does not unlock it (%s: the file).
    ("problem_licence_wrong", "text"),
    # a disc image that is not all there (%s: the GB there are, then the disc's)
    ("start_incomplete", "text"),
    # PS5SX3 TB10: Settings > System Update.
    ("update_current", "text"), ("update_available", "text"), ("update_badge", "text"), ("update_failed", "text"),
    ("update_start_failed", "text"), ("update_installing", "text"),
    # PS5SX3 TB14.3: the disc item's speed (MB/s stays MB/s in every language).
    ("disc_rate", "text"), ("disc_eta_minutes", "text"), ("disc_eta_less_minute", "text"),
    # PS5SX3 TB15.3: Game version's toast (%s: the game's title, then its version).
    ("version_set", "text"), ("version_set_own", "text"),
    # PS5SX3 TB19.7: the RPCN account page's DNS server and friends (%s: an address or an RPCN ID).
    ("rpcn_bad_dns", "text"), ("rpcn_dns_saved", "text"), ("rpcn_dns_save_failed", "text"), ("rpcn_dns_overridden", "text"),
    ("rpcn_bad_dns2", "text"), ("rpcn_dns2_saved", "text"), ("rpcn_dns2_removed", "text"),
    ("rpcn_friends_signing_in", "text"), ("rpcn_friends_not_set_up", "text"), ("rpcn_friend_sent", "text"), ("rpcn_friend_accepted", "text"),
    ("rpcn_friend_removed", "text"), ("rpcn_friend_rejected", "text"), ("rpcn_friend_cancelled", "text"), ("rpcn_friend_not_found", "text"),
    ("rpcn_friend_self", "text"), ("rpcn_friend_blocked", "text"), ("rpcn_friend_already", "text"), ("rpcn_friend_refused", "text"),
    ("rpcn_friend_no_answer", "text"),
    # PS5SX3 TB21: System Update > Download patches and settings
    ("db_patches_updated", "text"), ("db_patches_current", "text"), ("db_patches_failed", "text"), ("db_configs_updated", "text"),
    ("db_configs_failed", "text"),
    # (2026-11-22) the friends pages: how long ago, and counts with their plural forms (label_*: no number, the form by the one drawn next to it)
    ("ago_now", "text"),
    ("ago_minutes", "plural"),
    ("ago_hours", "plural"),
    ("ago_days", "plural"),
    ("count_new", "plural"),
    ("count_new_messages", "plural"),
    ("count_players_met", "plural"),
    ("count_trophies", "plural"),
    ("count_platinum", "plural"),
    ("count_playing", "plural"),
    ("label_playing_now", "plural"),
    ("label_online_now", "plural"),
]


def load(code):
    with open(os.path.join(lang_dir, code + ".json"), encoding="utf-8") as f:
        return json.load(f)


def specs(text):
    return SPEC.findall(text)


def cxx(text):
    """A C++ string literal of the text (UTF-8 kept as it is; a hex escape never runs into the next character)."""
    out = []
    for ch in text:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        elif ord(ch) < 0x20:
            out.append('\\x%02x""' % ord(ch))
        else:
            out.append(ch)
    return '"' + "".join(out) + '"'


def check(code, data, english_strings, english_formats, errors):
    if data.get("language") != code:
        errors.append("%s: \"language\" is %r" % (code, data.get("language")))
    if code != "en":
        strings = data.get("strings", {})
        missing = [k for k in english_strings if k not in strings]
        extra = [k for k in strings if k not in english_strings]
        for k in missing[:5]:
            errors.append("%s: no translation for %r" % (code, k))
        if len(missing) > 5:
            errors.append("%s: ... and %d more without a translation" % (code, len(missing) - 5))
        for k in extra[:5]:
            errors.append("%s: %r is not a text of the menu" % (code, k))
        # (the menu's texts are plain text, never a printf format: a "%" in them is a percent sign, "300 % d'un jeu" included)
        for k, v in strings.items():
            if not isinstance(v, str) or not v.strip():
                errors.append("%s: an empty translation for %r" % (code, k))
    formats = data.get("formats", {})
    for key, kind in FORMAT_FIELDS:
        if key not in formats:
            errors.append("%s: no format %r" % (code, key))
            continue
        value, english = formats[key], english_formats[key]
        if kind == "months":
            if not (isinstance(value, list) and len(value) == 12 and all(isinstance(m, str) and m for m in value)):
                errors.append("%s: %r needs 12 months" % (code, key))
        elif kind == "plural":
            need = PLURAL_CATEGORIES.get(code, ("one", "other"))
            if not isinstance(value, dict) or any(c not in value for c in need):
                errors.append("%s: %r needs the plural forms %s" % (code, key, ", ".join(need)))
                continue
            want = specs(english["other"])
            for c in need:
                if specs(value[c]) != want:
                    errors.append("%s: %r %s has %s, the English %s" % (code, key, c, specs(value[c]), want))
        else:
            if not isinstance(value, str):
                errors.append("%s: %r is not a text" % (code, key))
            elif specs(value) != specs(english):
                errors.append("%s: %r has %s, the English %s" % (code, key, specs(value), specs(english)))


def formats_cxx(code, formats):
    lines = []
    for key, kind in FORMAT_FIELDS:
        value = formats[key]
        if kind == "months":
            lines.append("\t\t.%s = {%s}," % (key, ", ".join(cxx(m) for m in value)))
        elif kind == "plural":
            if code in PLURAL_CATEGORIES:
                one, few, other = value["one"], value["few"], value["many"]
            else:
                one, few, other = value["one"], value["other"], value["other"]
            lines.append("\t\t.%s = {%s, %s, %s}," % (key, cxx(one), cxx(few), cxx(other)))
        else:
            lines.append("\t\t.%s = %s," % (key, cxx(value)))
    return "\n".join(lines)


def main():
    check_only = "--check" in sys.argv[1:]
    data = {code: load(code) for code in LANGS}
    english_formats = data["en"]["formats"]
    english_strings = list(data["fr"]["strings"].keys())
    errors = []
    for code in LANGS:
        check(code, data[code], english_strings, english_formats, errors)
    if errors:
        print("make-lang.py: the language files are not complete:")
        for e in errors:
            print("  " + e)
        return 1

    parts = ["// Generated by tools/ps5/shelf/make-lang.py from rpcs3/ps5/shelf/lang/*.json: do not edit (shelf_lang.h says what it holds).",
             "// SPDX-License-Identifier: GPL-2.0-only", ""]
    for code in LANGS[1:]:
        parts.append("constexpr text_pair k_%s_texts[] = {" % code)
        for k in english_strings:
            parts.append("\t{%s, %s}," % (cxx(k), cxx(data[code]["strings"][k])))
        parts.append("};")
        parts.append("")
    for code in LANGS:
        parts.append("constexpr lang_formats k_%s_formats = {" % code)
        parts.append(formats_cxx(code, data[code]["formats"]))
        parts.append("};")
        parts.append("")
    parts.append("constexpr std::span<const text_pair> k_texts[] = {{}, %s};" % ", ".join("k_%s_texts" % c for c in LANGS[1:]))
    parts.append("constexpr const lang_formats* k_formats[] = {%s};" % ", ".join("&k_%s_formats" % c for c in LANGS))
    text = "\n".join(parts) + "\n"

    if check_only:
        old = open(out_path, encoding="utf-8").read().replace("\r\n", "\n") if os.path.isfile(out_path) else ""
        if old != text:
            print("make-lang.py --check: %s is not what the language files give (run tools/ps5/shelf/make-lang.py)" % out_path)
            return 1
        print("make-lang.py --check: %d languages, %d texts each, %d formats: up to date" % (len(LANGS) - 1, len(english_strings), len(FORMAT_FIELDS)))
        return 0
    with open(out_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("wrote %s: %d languages, %d texts each, %d formats" % (out_path, len(LANGS) - 1, len(english_strings), len(FORMAT_FIELDS)))
    return 0


sys.exit(main())
