#!/usr/bin/env python3
"""Makes rpcs3/ps5/title/game_configs_wiki/config_<title ID>.yml from RPCS3's config database (https://api.rpcs3.net/config/?api=v1, the
per-game settings the RPCS3 wiki recommends; RPCS3 itself applies them since April 2026).

  python tools/ps5/make-wiki-configs.py <config.json> [--out rpcs3/ps5/title/game_configs_wiki]
  python tools/ps5/make-wiki-configs.py <config.json> --check        changes nothing; fails when the folder is not what this would write

Only the settings that are about getting the game right and mean the same on any GPU are kept (the allow list below). What the PS5 port
runs by itself is left out: the renderer, the decoders, the resolution, the frame limit's rates and V-Sync (frame generation holds those),
the shader mode, Vulkan's own block, audio, controllers and cameras, and the debug console mode. Of the frame limit only "PS3 Native" is
kept (PS5SX3 TB18; ONLY_VALUES below): no rate but the PS3's own flip timing (a flip waits for the vblank the game asks for), which a game
whose logic counts frames needs to run at its speed (Tales of Graces f: 30 on the field, 60 in battles; at Auto, the vblank's 60, a game
made for 30 runs at double speed); RSXThread.cpp keeps it under frame generation's hold. Not for the titles whose recommended frame-rate
patch is on by default (NO_PS3_NATIVE below: the patch ran with RPCS3's default limit). Of the library lists ("Core: Libraries Control",
which libraries a game loads as the PS3 firmware's own code) only libvdec.sprx:lle is kept (86 games; LIBRARIES below): the video decoder
RPCS3 recommends loading from the firmware for them. libaudio.sprx:lle (4 games) is left out until one has run on a console. A game with
nothing left gets no file. The launcher puts these under the settings the title ships for a game and under the options chosen in the launcher; a
configuration file made by hand is never replaced (shelf_scan.cpp, apply_game_options). The libraries are applied by the launcher only with the
PS3 firmware installed (ps5_launcher_packages.cpp), under the global configuration's own list and the person's choices.
"""
import argparse
import json
import os
import re
import sys

ALLOW = {
    "Video": [
        "Write Color Buffers", "Read Color Buffers", "Write Depth Buffer", "Read Depth Buffer", "Strict Rendering Mode",
        "Accurate ZCULL stats", "Relaxed ZCULL Sync", "Disable Vertex Cache", "Handle RSX Memory Tiling", "Allow Host GPU Labels",
        "Emulate Special Depth Comparison", "Disable Blit Engine Upscaling", "Vblank NTSC Fixup", "MSAA", "Frame limit",
    ],
    "Core": [
        "SPU Block Size", "SPU XFloat Accuracy", "Accurate RSX reservation access", "Accurate SPU DMA", "Disable SPU GETLLAR Spin Optimization",
        "Max SPURS Threads", "MFC Commands Shuffling Limit", "SPU loop detection", "RSX FIFO Fetch Accuracy",
    ],
    "VFS": ["Emulate BD-ROM Read Speed", "Emulate HDD Read Speed"],
}

# "Core: Libraries Control" entries that are kept (after the Core keys above).
LIBRARIES = {"libvdec.sprx:lle"}

# Keys of ALLOW kept only with one of these values. "Frame limit: PS3 Native" (Tales of Graces f, Tekken Tag Tournament 2, Valkyria
# Chronicles, Saints Row 2, Sonic Unleashed, ...) is how RPCS3 runs a game whose logic counts frames at its speed. The rates (30, 50, 60,
# Auto, Off, Infinite, Display) stay out: frame generation and the display decide those on the PS5.
ONLY_VALUES = {("Video", "Frame limit"): {"PS3 Native"}}

# PS5SX3 TB18: title IDs that keep no frame limit, PS3 Native included: their recommended frame-rate patch (game_patches/patch_defaults.tsv,
# kind fps), on by default, was made for RPCS3's default limit and ran with it in the testers' builds: Tales of Xillia and Xillia 2's
# "60 FPS" (a fixed 1/60 s step: the game slows down below 60) and Metal Gear Solid 4's "Unlock FPS" (version 02.00). Under PS3 Native a late
# frame waits for the next vblank (a 20 ms frame shown for 33 ms, which under a fixed step is half speed for it), and the pair has not run on
# a console. tools/ps5/tests/patch_defaults_test.py fails when a title with such a patch gets PS3 Native.
NO_PS3_NATIVE = {
    "BLES01815", "BLJS10120", "BLUS31006", "NPEB01310", "NPUB31136",                # Tales of Xillia
    "BLES01962", "BLJS10188", "BLUS31397", "NPEB01858", "NPUB31443",                # Tales of Xillia 2
    "BLES00246", "BLJM67001", "BLUS30109", "NPEB02182", "NPJB00698", "NPUB31633",   # Metal Gear Solid 4 (Unlock FPS: 02.00)
}


def parse(text):
    """The database's configs are two levels of 'Section:' and '  Key: value' lines (and a Vulkan block, which is left out). A key with a list under
    it ("Libraries Control") has the list's entries as its value."""
    out, section, key = {}, None, None
    for line in text.split("\n"):
        if not line.strip():
            continue
        if not line.startswith(" "):
            section, key = line.rstrip(":").strip(), None
            out.setdefault(section, {})
            continue
        indent = len(line) - len(line.lstrip(" "))
        if line.lstrip().startswith("-"):
            if section is not None and key is not None and indent == 4:
                items = out[section].get(key)
                out[section][key] = (items if isinstance(items, list) else []) + [line.lstrip()[1:].strip()]
            continue
        m = re.match(r"\s+([^:]+):\s*(.*)$", line)
        if not m:
            continue
        if indent > 2:
            continue  # a nested block (Vulkan: ...)
        key, value = m.group(1).strip(), m.group(2).strip()
        out[section][key] = value
    return out


def yaml_value(v):
    if v in ("true", "false") or re.fullmatch(r"-?\d+(\.\d+)?", v):
        return v
    if v.startswith('"') and v.endswith('"'):
        return v
    return '"%s"' % v.replace('"', '\\"')

# Far Cry 3 and 4: the copies that get no "MFC Commands Shuffling Limit" (ps5_rpcs3_db.h's no_mfc_shuffling, which says why; keep the two the same).
NO_MFC_SHUFFLING = {"BLES02011", "NPEB01096"}


def make_files(db):
    """({file name: text} for every game that has something left, settings kept, games with a library)."""
    files = {}
    kept = libs = 0
    for title, entry in sorted(db["games"].items()):
        if not re.fullmatch(r"[A-Z]{4}\d{5}", title):
            continue
        cfg = parse(entry.get("config", ""))
        blocks = []
        for section, keys in ALLOW.items():
            items = [(k, cfg.get(section, {})[k]) for k in keys if isinstance(cfg.get(section, {}).get(k), str)]
            items = [(k, v) for k, v in items if (section, k) not in ONLY_VALUES or v in ONLY_VALUES[(section, k)]]
            if section == "Video" and title in NO_PS3_NATIVE:
                items = [(k, v) for k, v in items if k != "Frame limit"]
            if title in NO_MFC_SHUFFLING:
                items = [(k, v) for k, v in items if k != "MFC Commands Shuffling Limit"]
            lines = ["  %s: %s" % (k, yaml_value(v)) for k, v in items]
            kept += len(items)
            if section == "Core":
                listed = cfg.get("Core", {}).get("Libraries Control")
                entries = [e for e in listed if e in LIBRARIES] if isinstance(listed, list) else []
                if entries:
                    lines += ["  Libraries Control:"] + ["    - %s" % e for e in entries]
                    libs += 1
            if lines:
                blocks += ["%s:" % section] + lines
        if not blocks:
            continue
        header = ["# %s: the settings the RPCS3 wiki recommends for this game (RPCS3's config database, api.rpcs3.net/config, version %s)," % (title, db.get("timestamp")),
                  "# limited to the ones that mean the same on any GPU (tools/ps5/make-wiki-configs.py). Shipped settings and the launcher's options win over them."]
        files["config_%s.yml" % title] = "\n".join(header + blocks) + "\n"
    return files, kept, libs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("database")
    ap.add_argument("--out", default="rpcs3/ps5/title/game_configs_wiki")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    db = json.load(open(a.database, encoding="utf-8"))
    files, kept, libs = make_files(db)

    if a.check:
        have = {n for n in os.listdir(a.out) if re.fullmatch(r"config_[A-Z0-9]{9}\.yml", n)} if os.path.isdir(a.out) else set()
        missing = sorted(set(files) - have)
        extra = sorted(have - set(files))
        different = sorted(n for n in set(files) & have if open(os.path.join(a.out, n), encoding="utf-8", newline="").read() != files[n])
        print("%d files expected, %d in the folder: %d missing, %d not expected, %d different" % (len(files), len(have), len(missing), len(extra), len(different)))
        for label, names in (("missing", missing), ("not expected", extra), ("different", different)):
            for n in names[:5]:
                print("   %s: %s" % (label, n))
        return 1 if missing or extra or different else 0

    os.makedirs(a.out, exist_ok=True)
    for name, text in files.items():
        with open(os.path.join(a.out, name), "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    print("%d of %d titles got a file, %d settings kept, %d of them with a firmware library" % (len(files), len(db["games"]), kept, libs))
    return 0


if __name__ == "__main__":
    sys.exit(main())
