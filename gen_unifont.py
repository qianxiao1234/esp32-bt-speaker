#!/usr/bin/env python3
"""Generate hzk16.bin: a Unicode-indexed 16x16 dot font from GNU Unifont.

Coverage: U+0020..U+FFFF (full BMP: ASCII, Latin, symbols, CJK incl. 《》（）—…,
and the 0x8000-0x9FFF ideographs). Output: 0x10000 * 32 = 2,097,152 bytes,
which exactly fills the 2MB hzk partition at flash address 0x190000.

Layout: glyph for codepoint C at offset C*32, 16 rows x 2 bytes (MSB first).
Narrow glyphs (C < 0x2E80: ASCII/Latin/punctuation) are left-aligned in the
left 8 columns (firmware advances 8px); wide glyphs (CJK) fill 16 columns
(advance 16px). All glyphs share a 16px cell height. ASCII uses a common
baseline so uppercase/lowercase/descenders/punctuation line up correctly.

Requires: pip install pillow, and a GNU Unifont TTF (unifont.ttf / unifont-*.ttf)
somewhere in a standard font dir or next to this script.
"""
import os
import glob
from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "hzk16.bin")
MAXCP = 0x10000

# Locate a Unifont TTF: script dir, system font dirs, or common venv bundles.
candidates = (
    glob.glob(os.path.join(HERE, "unifont*.ttf"))
    + glob.glob("/usr/share/fonts/**/unifont*.ttf", recursive=True)
    + glob.glob(os.path.expanduser("~/.local/share/fonts/unifont*.ttf"))
)
FONT = candidates[0] if candidates else "unifont.ttf"
font = ImageFont.truetype(FONT, 16)

buf = bytearray(MAXCP * 32)
C = 48
x0 = y0 = C // 2 - 8
for cp in range(0x20, MAXCP):
    ch = chr(cp)
    img = Image.new("L", (C, C), 0)
    d = ImageDraw.Draw(img)
    narrow = cp < 0x2E80
    try:
        if narrow:
            d.text((x0, y0 + 12), ch, font=font, fill=255, anchor="ls")
        else:
            d.text((C // 2, C // 2), ch, font=font, fill=255, anchor="mm")
    except RuntimeError:
        continue  # rare codepoints that break raqm layout
    px = img.load()
    off = cp * 32
    for row in range(16):
        b = 0
        for col in range(16):
            if px[x0 + col, y0 + row] >= 128:
                b |= 1 << (15 - col)
        buf[off + row * 2] = (b >> 8) & 0xFF
        buf[off + row * 2 + 1] = b & 0xFF

with open(OUT, "wb") as f:
    f.write(buf)
print("generated", OUT, "size", len(buf), "font", FONT)
