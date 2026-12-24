#!/usr/bin/env python3
# RPCS3-PS5: draws a plain fallback for the title's home-screen icon (512x512 PNG).
#
# The icon0.png in rpcs3/ps5/title/sce_sys is now the red "light ribbons" art (PS5SX2's art in red tones, made
# with a separate generator that is not in this tree); this script draws the plain text icon the port had before.
# Both use no RPCS3 or Sony artwork, so neither can be taken for either project's official branding. Needs
# Pillow and the DejaVu Sans Bold font.
#
#   python3 tools/ps5/make-icon.py rpcs3/ps5/title/sce_sys/icon0.png
#
# Copyright (C) 2026 swordpdf
# SPDX-License-Identifier: GPL-2.0-only

import sys
from PIL import Image, ImageDraw, ImageFont

FONT = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
SIZE = 512


def main(path):
    img = Image.new("RGB", (SIZE, SIZE))
    draw = ImageDraw.Draw(img)

    # A vertical gradient from deep blue to near black.
    for y in range(SIZE):
        t = y / (SIZE - 1)
        draw.line([(0, y), (SIZE, y)], fill=(int(24 - 14 * t), int(36 - 22 * t), int(82 - 52 * t)))

    def centred(text, size, y, fill):
        font = ImageFont.truetype(FONT, size)
        box = draw.textbbox((0, 0), text, font=font)
        draw.text(((SIZE - (box[2] - box[0])) / 2 - box[0], y), text, font=font, fill=fill)

    centred("RPCS3", 124, 150, (236, 240, 255))
    draw.rounded_rectangle([96, 306, SIZE - 96, 312], radius=3, fill=(120, 150, 255))
    centred("PS5 port", 58, 334, (170, 190, 255))
    centred("unofficial", 34, 418, (120, 132, 170))

    img.save(path, "PNG", optimize=True)


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "icon0.png")
