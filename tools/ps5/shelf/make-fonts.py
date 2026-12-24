#!/usr/bin/env python3
# RPCS3-PS5 launcher: makes the Inter faces of rpcs3/ps5/shelf/fonts/ from Inter's variable font (SIL OFL 1.1): one static instance for
# each face the interface uses, cut down to the characters it can need (Latin, Cyrillic for Russian, Greek, punctuation, arrows, hearts
# and stars) and to the kerning table. Run tools/ps5/shelf/embed-fonts.py afterwards to bring shelf_fonts.inc up to date. The menu
# offers Russian and Greek only when these faces have a capital Zhe and an alpha with tonos (ps5_launcher.cpp).
#
#   python3 tools/ps5/shelf/make-fonts.py PATH/TO/InterVariable.ttf
#
# (InterVariable.ttf is docs/font-files/InterVariable.ttf of https://github.com/rsms/inter, release v4.)
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

import io
import os
import sys

from fontTools import subset
from fontTools.ttLib import TTFont
from fontTools.varLib import instancer

root = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
folder = os.path.join(root, "rpcs3", "ps5", "shelf", "fonts")

# name, wght, opsz (14 is the text design, 32 the display design)
FACES = [
    ("Inter-Regular", 400, 14),
    ("Inter-Medium", 500, 14),
    ("Inter-SemiBold", 600, 14),
    ("InterDisplay-SemiBold", 600, 32),
    ("InterDisplay-Bold", 700, 32),
]

RANGES = [
    (0x0020, 0x007E), (0x00A0, 0x00AC), (0x00AE, 0x0148), (0x014A, 0x017F), (0x018F, 0x018F), (0x0192, 0x0192),
    (0x01A0, 0x01A1), (0x01AF, 0x01B0), (0x2010, 0x2027), (0x2030, 0x203A), (0x2044, 0x2044), (0x20AC, 0x20AC),
    (0x2122, 0x2122), (0x2190, 0x2193), (0x2212, 0x2212), (0x2264, 0x2265),
    (0x25CB, 0x25CB), (0x25CF, 0x25CF),      # circles
    (0x25B2, 0x25B2), (0x25B6, 0x25B6), (0x25BC, 0x25BC), (0x25C0, 0x25C0),  # triangles
    (0x2605, 0x2606),                         # stars
    (0x2661, 0x2661), (0x2665, 0x2665),       # hearts
    (0x2713, 0x2713), (0x2715, 0x2715),       # check, cross
    (0x0400, 0x045F),                         # Cyrillic: Russian (with Yo) and its neighbours (TB7)
    (0x037E, 0x037E), (0x0384, 0x038A), (0x038C, 0x038C), (0x038E, 0x03A1), (0x03A3, 0x03CE),  # Greek, with tonos (TB7)
    (0x2116, 0x2116),                         # numero sign
]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    src = sys.argv[1]
    unicodes = [c for lo, hi in RANGES for c in range(lo, hi + 1)]
    for name, wght, opsz in FACES:
        font = TTFont(src)
        font = instancer.instantiateVariableFont(font, {"wght": wght, "opsz": opsz})
        opts = subset.Options()
        opts.layout_features = ["kern"]
        opts.hinting = False
        opts.notdef_outline = True
        opts.name_IDs = ["*"]
        opts.drop_tables += ["STAT", "GDEF", "GSUB"]
        sub = subset.Subsetter(opts)
        sub.populate(unicodes=unicodes)
        sub.subset(font)
        missing = [hex(c) for c in unicodes if c not in font.getBestCmap()]
        out = os.path.join(folder, name + ".ttf")
        font.save(out)
        print("%-24s %6d bytes, %d characters%s" % (name, os.path.getsize(out), len(font.getBestCmap()),
                                                    ("  (not in Inter: %s)" % " ".join(missing)) if missing else ""))


main()
