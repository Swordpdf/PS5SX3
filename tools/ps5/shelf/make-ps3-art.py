#!/usr/bin/env python3
# RPCS3-PS5 launcher (PS5SX3 2026-11-22, AI-assisted; the owner: "game icons, same way we pull covers i guess, with a fallback to what they are
# now if the covers can't download"): makes rpcs3/ps5/shelf/shelf_ps3_art.inc, the PS3 games of the LaunchBox Games Database by name, each
# with one image the shelf may download when it shows the game without having it (Online Status' rows: other players' games).
#
# Where the data comes from: Metadata.zip, LaunchBox's daily bulk export (https://gamesdb.launchbox-app.com/Metadata.zip, about 108 MB; this tool
# reads its Metadata.xml and downloads nothing). <Game> (Name, Platform, DatabaseID) of "Sony Playstation 3", <GameAlternateName>, <GameImage>
# (DatabaseID, FileName, Type, Region). The shelf turns a file into https://images.launchbox-app.com/<file> and fetches it once, when shown.
#
# Which image: the game's clear logo (a transparent PNG: drawn on a tile, like the PS3's own icons), else its box front (drawn by its top); per
# kind the region North America, World, United States, Europe, then any; uuid names before "r2_" ones (often multi-megabyte PNGs).
#
# The keys: a name (the game's, and its alternate names) in lower case, letters and digits only (shelf_ui.cpp's status_key does the same to a
# title), and again with Roman numerals II to X as digits. A key two LaunchBox games share goes to the one whose own name it is, then to the one
# with more images.
#
#   python3 tools/ps5/shelf/make-ps3-art.py --metadata <Metadata.xml> [--out rpcs3/ps5/shelf/shelf_ps3_art.inc]
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only
import argparse
import collections
import os
import re
import unicodedata
import xml.etree.ElementTree as ET

PLATFORM = "Sony Playstation 3"
KINDS = [("L", ["Clear Logo"]), ("F", ["Box - Front", "Box - Front - Reconstructed"])]
REGIONS = ["North America", "World", "United States", None, "Europe"]
ROMAN = {"ii": "2", "iii": "3", "iv": "4", "v": "5", "vi": "6", "vii": "7", "viii": "8", "ix": "9", "x": "10"}


def key_of(name):
    s = unicodedata.normalize("NFKD", name)
    s = "".join(c for c in s if not unicodedata.combining(c))
    return re.sub(r"[^a-z0-9]", "", s.lower())


def keys_of(name):
    out = {key_of(name)}
    words = re.split(r"(\W+)", name)
    if any(w.lower() in ROMAN for w in words):
        out.add(key_of("".join(ROMAN.get(w.lower(), w) for w in words)))
    return {k for k in out if k}


def pick(images):
    """(kind, file) of the best image, or None."""
    for kind, types in KINDS:
        cands = [(t, f, r) for t, f, r in images if t in types and f]
        if not cands:
            continue

        def rank(c):
            t, f, r = c
            region = REGIONS.index(r) if r in REGIONS else len(REGIONS)
            return (types.index(t), region, f.startswith("r2_"), f)

        return kind, sorted(cands, key=rank)[0][1]
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--metadata", required=True)
    root = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
    ap.add_argument("--out", default=os.path.join(root, "rpcs3", "ps5", "shelf", "shelf_ps3_art.inc"))
    a = ap.parse_args()

    games, alts, images = {}, collections.defaultdict(list), collections.defaultdict(list)
    for _, el in ET.iterparse(a.metadata, events=("end",)):
        if el.tag == "Game":
            if el.findtext("Platform") == PLATFORM:
                games[el.findtext("DatabaseID")] = el.findtext("Name") or ""
            el.clear()
        elif el.tag == "GameAlternateName":
            alts[el.findtext("DatabaseID")].append(el.findtext("AlternateName") or "")
            el.clear()
        elif el.tag == "GameImage":
            images[el.findtext("DatabaseID")].append((el.findtext("Type"), el.findtext("FileName"), el.findtext("Region")))
            el.clear()

    best = {}  # key -> (own name?, image count, kind, file, game id)
    for gid, name in games.items():
        chosen = pick(images.get(gid, []))
        if not chosen:
            continue
        kind, file = chosen
        for n, own in [(name, True)] + [(x, False) for x in alts.get(gid, [])]:
            for k in keys_of(n):
                cand = (own, len(images.get(gid, [])), kind, file, gid)
                if k not in best or cand[:2] > best[k][:2]:
                    best[k] = cand

    def esc(s):
        return s.replace("\\", "\\\\").replace('"', '\\"')

    lines = [
        "// Made by tools/ps5/shelf/make-ps3-art.py from the LaunchBox Games Database (Metadata.xml): do not edit. PS3 games by name (key: lower",
        "// case, letters and digits), each with one image at https://images.launchbox-app.com/<file>: kind 'L' a clear logo, 'F' a box front.",
        f"// {len(games)} PS3 games, {len(best)} keys.",
    ]
    for k in sorted(best):
        own, count, kind, file, gid = best[k]
        lines.append(f'{{"{esc(k)}", \'{kind}\', "{esc(file)}"}},')
    open(a.out, "w", encoding="utf-8", newline="\n").write("\n".join(lines) + "\n")
    kinds = collections.Counter(v[2] for v in best.values())
    print(f"{a.out}: {len(best)} keys ({kinds['L']} logos, {kinds['F']} box fronts) for {len(games)} PS3 games")


if __name__ == "__main__":
    main()
