#!/usr/bin/env python3
"""The codec's decimation filter, 96 kHz to 16 kHz: designs it, or (default) checks the table in bsp/audio.c.

Low pass of 216 symmetric taps, Kaiser window, sum 2^19 like the stock's (which is another curve: -2.4 dB at 7 kHz).
Wanted: flat where speech is, at least 66 dB less from 8 kHz on, because all that folds back into the band.

    fir.py            compare with bsp/audio.c
    fir.py --table    print the table
"""
import math
from pathlib import Path
import re
import sys

TAPS, RATE, CUT, BETA, SUM = 216, 96000, 7060, 6.4, 1 << 19


def bessel(x):
    total = term = 1.0
    k = 1
    while term > 1e-12 * total:
        term *= (x / 2 / k) ** 2
        total += term
        k += 1
    return total


def design():
    taps = []
    for i in range(TAPS):
        t = i - (TAPS - 1) / 2
        x = 2 * CUT / RATE * t
        taps.append(math.sin(math.pi * x) / (math.pi * x) * bessel(BETA * math.sqrt(1 - (t / ((TAPS - 1) / 2)) ** 2)))
    scale = SUM / sum(taps)
    return [round(t * scale) for t in taps]


def gain(taps, frequency):
    w = 2 * math.pi * frequency / RATE
    re_, im = sum(t * math.cos(w * i) for i, t in enumerate(taps)), sum(t * math.sin(w * i) for i, t in enumerate(taps))
    return 20 * math.log10(math.hypot(re_, im) / SUM + 1e-9)


def main():
    half = design()[:TAPS // 2]
    if '--table' in sys.argv:
        line = '   '
        for value in half:
            if len(line) + len(f' {value},') > 118:
                print(line)
                line = '   '
            line += f' {value},'
        print(line)
        return
    source = (Path(__file__).resolve().parents[2] / 'bsp/audio.c').read_text()
    table = [int(v) for v in re.search(r'filter_half\[\w+\] = \{(.*?)\}', source, re.S)[1].replace(',', ' ').split()]
    assert table == half, 'the table in bsp/audio.c is not the one designed here'
    taps = table + table[::-1]
    worst = max(gain(taps, f) for f in range(8000, RATE // 2, 100))
    flat = [gain(taps, f) for f in range(0, 6001, 100)]
    print(f'filter: {min(flat):+.2f} .. {max(flat):+.2f} dB up to 6 kHz, {gain(taps, 7000):.1f} dB at 7 kHz, at most {worst:.1f} dB from 8 kHz')
    assert worst < -66 and min(flat) > -0.2 and max(flat) < 0.1


if __name__ == '__main__':
    main()
