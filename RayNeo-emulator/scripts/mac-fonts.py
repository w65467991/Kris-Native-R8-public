"""Prepare local substitute fonts for 1.0.4.12 if original glasses fonts are unavailable.

Run in the companion venv, once, with the OTA folder and a new output directory.
Uses the Mac's Arial family for Latin and Arial Unicode for multilingual coverage.
Prefer scripts/open-fonts.py, which builds the same files from the original open
families; this script is the offline fallback.
"""
import argparse
from io import BytesIO
from pathlib import Path
import re
import shutil
import tempfile

from fontTools import subset
from fontTools.ttLib import TTFont


SCRIPTS = {'Hebrew': (0x590, 0x600), 'Devanagari': (0x900, 0x980), 'Bengali': (0x980, 0xa00),
           'Tamil': (0xb80, 0xc00), 'Telugu': (0xc00, 0xc80), 'Thai': (0xe00, 0xe80),
           'Lao': (0xe80, 0xf00), 'Myanmar': (0x1000, 0x10a0), 'Georgian': (0x10a0, 0x1100),
           'Khmer': (0x1780, 0x1800), 'Vazirmatn': (0x600, 0x700)}
LATIN = frozenset(range(32, 256)) | frozenset(range(0x2000, 0x2070))
MAC_FONTS = Path('/System/Library/Fonts/Supplemental')


def font_coverage(ota):
    """Map every font file the AP opens to the code points it should cover."""
    ap = (ota / 'nuttx_ap.bin').read_bytes()
    names = sorted(set(name.decode() for name in re.findall(rb'N:/nand_font/([\w.-]+\.ttf)', ap)))
    if not names: raise ValueError('no font paths in the AP image')
    # Extract runs of actual UTF-8 text instead of treating binary code as a
    # Unicode corpus. Cover common punctuation even when it is formatted at runtime.
    chinese = set(range(0x3000, 0x3040)) | set(range(0xff00, 0xfff0)) | set(map(ord, '年月日周一二三四五六天'))
    for text in re.findall(r'[\u3400-\u9fff]{2,}', ap.decode('utf-8', errors='replace')): chinese.update(map(ord, text))
    plan = {}
    for name in names:
        coverage = set(LATIN)
        if 'SourceHan' in name or 'sh_sans' in name: coverage |= chinese
        if 'SansKR' in name: coverage.update(range(0xac00, 0xd7a4))
        for script, bounds in SCRIPTS.items():
            if script in name: coverage.update(range(*bounds))
        plan[name] = frozenset(coverage)
    return plan


def subset_font(font, coverage):
    # Tiny waveguide glyphs are antialiased. Keep the outlines
    # and drop desktop TrueType hint programs: their interpreter
    # otherwise dominates the first stock dashboard render.
    options = subset.Options()
    options.hinting = False
    sub = subset.Subsetter(options)
    sub.populate(unicodes=coverage); sub.subset(font)


def mac_donor(name, coverage):
    # Use a Latin face for Latin subsets. Arial Unicode's unusually
    # large ascent places the baseline below fixed-height LVGL labels.
    if coverage != LATIN: return 'Arial Unicode.ttf'
    return 'Arial Narrow.ttf' if 'condensed' in name.lower() else 'Arial.ttf'


def mac_substitute(name, coverage):
    with TTFont(MAC_FONTS / mac_donor(name, coverage)) as font:
        subset_font(font, coverage)
        stream = BytesIO(); font.save(stream)
        return stream.getvalue()


def build(ota, destination):
    if destination.exists(): raise FileExistsError(destination)
    plan = font_coverage(ota)
    destination.parent.mkdir(parents=True, exist_ok=True)
    stage = Path(tempfile.mkdtemp(dir=destination.parent))
    cache = {}
    try:
        for name, coverage in plan.items():
            key = mac_donor(name, coverage), coverage
            if key not in cache: cache[key] = mac_substitute(name, coverage)
            (stage / name).write_bytes(cache[key])
        stage.rename(destination)
    finally:
        if stage.exists(): shutil.rmtree(stage)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ota', type=Path); parser.add_argument('destination', type=Path)
    args = parser.parse_args(); build(args.ota, args.destination)
