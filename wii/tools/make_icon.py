#!/usr/bin/env python3
"""Draws the Homebrew Channel icon (128x48) in the style of Mini vMac for Wii's: the app's DS logo
(mac/icon.png, doubled) on a lavender tile, the name beside it in Rodin NTLG Pro.
Usage: python3 make_icon.py out.png [font.otf]"""

import os, sys
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
LOGO = os.path.join(HERE, "..", "..", "mac", "icon.png")
FONT = os.path.expanduser("~/Library/Fonts.old/FOT-RodinNTLGPro-DB.otf")
TILE = (205, 205, 238, 255)  # Mini vMac's


def main(out, font_path=FONT):
    im = Image.new("RGBA", (128, 48), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rectangle((2, 2, 45, 45), fill=TILE)
    logo = Image.open(LOGO).convert("RGBA").resize((32, 32), Image.NEAREST)
    im.alpha_composite(logo, (8, 8))
    font = ImageFont.truetype(font_path, 15)
    for text, top in (("DS-WiFi", 11), ("Assistant", 28)):
        x0, y0, x1, y1 = d.textbbox((0, 0), text, font=font)
        d.text((50 - x0, top - y0), text, font=font, fill=(0, 0, 0, 255))
    im.save(out)


if __name__ == "__main__":
    main(*sys.argv[1:])
