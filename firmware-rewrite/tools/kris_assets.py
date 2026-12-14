"""Generate the small fonts and individual 8807 launcher glyphs (never UI frames).

Usage: python kris_assets.py NOTO_SC.otf BebasNeue.ttf directory-with-8807-PNGs
The resulting board assets are checked in. Rebuilding NuttX needs no font tools.
"""

import argparse
import struct
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

OUT = Path(__file__).resolve().parents[1] / "nuttx/kris_assets"


def pack4(levels):
    return bytes(
        sum((v >> 6) << (6 - 2 * j) for j, v in enumerate(levels[i : i + 4]))
        for i in range(0, len(levels), 4)
    )


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("body", type=Path)
    p.add_argument("digits", type=Path)
    p.add_argument("references", type=Path)
    args = p.parse_args()
    OUT.mkdir(exist_ok=True)
    font = ImageFont.truetype(str(args.body), 20)
    digits = ImageFont.truetype(str(args.digits), 84)
    chars = set(range(32, 127)) | {0xFFFD}
    for a in range(0xA1, 0xF8):
        for b in range(0xA1, 0xFF):
            try:
                chars.add(ord(bytes([a, b]).decode("gb2312")))
            except UnicodeDecodeError:
                pass
    for f in (OUT.parent / "kris_ui.c",):
        chars.update(ord(c) for c in f.read_text(encoding="utf8") if 127 < ord(c) < 65536)
    codes = sorted(chars)
    bitmap = bytearray()
    advances = bytearray()
    for code in codes:
        ch = chr(code)
        im = Image.new("L", (20, 24))
        ImageDraw.Draw(im).text((0, 19), ch, font=font, fill=255, anchor="ls")
        advances.append(min(20, max(4, round(font.getlength(ch)))))
        bitmap.extend(pack4(im.tobytes()))
    (OUT / "text.bin").write_bytes(
        struct.pack("<H", len(codes)) + struct.pack("<" + "H" * len(codes), *codes) + advances + bitmap
    )
    masks = bytearray()
    for ch in "0123456789:-":
        im = Image.new("L", (66, 90))
        ImageDraw.Draw(im).text((1, 74), ch, font=digits, fill=255, anchor="ls")
        bounds = im.getbbox()
        glyph = im.crop((bounds[0], 10, bounds[2], 76)).resize(
            (15 if ch == ":" else 32, 80), Image.Resampling.LANCZOS
        )
        tile = Image.new("L", (36, 80))
        tile.paste(glyph, (0, 0))
        masks.extend(pack4(tile.tobytes()))
    (OUT / "digits.bin").write_bytes(masks)
    masks.clear()
    for filename, count in [("cur-apps.png", 4), ("lens-apps-2.png", 4), ("lens-apps-3.png", 3)]:
        frame = (
            Image.open(args.references / filename)
            .convert("RGB")
            .resize((540, 220), Image.Resampling.LANCZOS)
            .getchannel("G")
        )
        for i in range(count):
            x = 90 + 120 * i
            glyph = frame.crop((x - 24, 56, x + 24, 104))
            lo, hi = glyph.getextrema()
            lut = [max(0, min(255, round(255 * (v - lo) / (hi - lo)))) for v in range(256)]
            masks.extend(pack4(glyph.point(lut).tobytes()))
    (OUT / "icons.bin").write_bytes(masks)
    print(f"{len(codes)} glyphs; 11 individual launcher icons; {len(bitmap)} bytes of text bitmap")


if __name__ == "__main__":
    main()
