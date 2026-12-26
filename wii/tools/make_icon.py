#!/usr/bin/env python3
"""Draws the Homebrew Channel icon (128x48): the app's DS logo (mac/icon.png), a divider and the
name in Rodin NTLG Bold, on a transparent ground.
Usage: python3 make_icon.py out.png [font.otf]"""

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
if len(sys.argv) > 2:
    os.environ["BANNER_FONT"] = sys.argv[2]
sys.dont_write_bytecode = True
from PIL import Image

from lockup import lockup, trim

art = trim(Image.open(os.path.join(HERE, "..", "..", "mac", "icon.png")))
lockup(128, 48, art, ("DS-WiFi", "Assistant"), pixel=True).save(sys.argv[1])
