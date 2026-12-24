#!/usr/bin/env python3
# PS5SX3 (TB26): puts the Discord and X logos of Font Awesome Free's brands font (font SIL OFL 1.1, icons CC BY 4.0:
# fonts/FontAwesome-LICENSE.txt) into the shelf's icon font, at the code points they have there: the owner's handles at the top left of the
# menu, as PS5SX2 shows them. They get the height and the middle of the font's own round buttons, so that they sit on a line of text the
# same way. Run tools/ps5/shelf/embed-fonts.py afterwards.
#
#   python3 tools/ps5/shelf/add-brand-glyphs.py PATH/TO/fa-brands-400.otf
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

import os
import sys

from fontTools.pens.boundsPen import BoundsPen
from fontTools.pens.t2CharStringPen import T2CharStringPen
from fontTools.pens.transformPen import TransformPen
from fontTools.ttLib import TTFont

GLYPHS = {0xF392: "brand_discord", 0xE61B: "brand_x"}
LIKE = 0x21E3  # the Cross button

root = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
path = os.path.join(root, "rpcs3", "ps5", "shelf", "fonts", "PromptFont-subset.otf")


def bounds(font, name):
    glyphs = font.getGlyphSet()
    pen = BoundsPen(glyphs)
    glyphs[name].draw(pen)
    return pen.bounds


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__ or "add-brand-glyphs.py PATH/TO/fa-brands-400.otf")
    font = TTFont(path)
    brands = TTFont(sys.argv[1])
    cff = font["CFF "].cff
    top = cff.topDictIndex[0]
    _, y0, _, y1 = bounds(font, font.getBestCmap()[LIKE])
    order = list(font.getGlyphOrder())
    for code, name in GLYPHS.items():
        if code in font.getBestCmap():
            sys.exit("U+%04X is in the font already" % code)
        source = brands.getBestCmap()[code]
        bx0, by0, bx1, by1 = bounds(brands, source)
        scale = (y1 - y0) / max(by1 - by0, bx1 - bx0)
        width = round((bx1 - bx0) * scale)
        pen = T2CharStringPen(width, None)
        brands.getGlyphSet()[source].draw(
            TransformPen(pen, (scale, 0, 0, scale, -bx0 * scale, (y0 + y1) / 2 - (by0 + by1) / 2 * scale)))
        glyph = pen.getCharString(private=top.Private, globalSubrs=cff.GlobalSubrs)
        top.CharStrings.charStringsIndex.append(glyph)
        top.CharStrings.charStrings[name] = len(top.CharStrings.charStringsIndex) - 1
        order.append(name)
        font["hmtx"][name] = (width, 0)
        if "vmtx" in font:
            font["vmtx"][name] = (font["head"].unitsPerEm, 0)
        for table in font["cmap"].tables:
            if table.isUnicode():
                table.cmap[code] = name
        print("U+%04X %s: %d wide, scale %.3f" % (code, name, width, scale))
    top.charset = order
    font.setGlyphOrder(order)
    font["maxp"].numGlyphs = len(order)
    font.save(path)


main()
