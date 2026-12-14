#!/usr/bin/env python3
"""Slides, focus ring and voice line pixel by pixel against the code of our firmware for the stock.

motion.py LENS_NATIVE [SCRIPTS]. The 107 on the glasses is built without that code (CFW_MOTION 0), so the emulator cannot be asked.
Random orders go to two host programs, motion/original.c around lens-native/firmware/patches/motion.c and motion/ours.c."""
import random, re, struct, subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
OUT = ROOT / 'build/bt-tests'


def original(lens_native):
    firmware = Path(lens_native).resolve() / 'firmware'
    flags, missing = ['-D_FORTIFY_SOURCE=0', '-DCFW_MOTION=1'], set()
    while True:                                         # addresses of the stock that the host program never calls
        done = subprocess.run(['clang', '-ferror-limit=0', '-std=c11', '-O1', '-w', *flags, *(f'-D{n}=0' for n in sorted(missing)),
                               *(f'-I{firmware / p}' for p in ('patches', 'patches/generated', 'tools/host')), f'-I{HERE / "motion"}',
                               '-o', OUT / 'motion_original', HERE / 'motion/original.c'], capture_output=True, text=True)
        new = set(re.findall(r"undeclared identifier '(FW[A-Z]_\w+)'", done.stderr)) - missing
        if not done.returncode: return OUT / 'motion_original'
        if not new: sys.exit(done.stderr)
        missing |= new


def ours():
    subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-fsanitize=address,undefined', '-Wall', '-Wextra', '-DLENS_MOTION=0x2f', f'-I{ROOT / "nuttx"}', f'-I{HERE / "native"}',
                    f'-I{HERE / "motion"}', '-o', OUT / 'motion_ours', HERE / 'motion/ours.c',
                    *(ROOT / f'nuttx/app_{n}.c' for n in ('lens', 'picture', 'motion', 'fields', 'inflate'))], check=True)
    return OUT / 'motion_ours'


def orders(seed, scenes=60):
    r, out = random.Random(seed), []
    def control(*parts): out.append('ctl ' + b''.join(p if isinstance(p, bytes) else bytes([p]) for p in parts).hex())
    def shorts(*values): return struct.pack(f'<{len(values)}h', *values)
    def at(end, count): out.extend(f'at {t}' for t in sorted(r.randrange(end + 1) for _ in range(count)) + [end])
    for _ in range(scenes):
        what = r.randrange(4)                           # 3: everything, one over the other
        out.append(f'live {r.randrange(1000)}')
        if what in (0, 3):
            slot, ms = r.randrange(1, 5), r.choice([1, 80, 180, 240, 400, 1000])
            out.append(f'fill {slot} {r.randrange(1000)}')
            control(3, slot, r.randrange(6), shorts(ms), r.randrange(5))
            at(ms, 4)
        if what in (1, 3):
            for _ in range(2):
                ms = r.choice([0, 120, 180, 300])
                control(6, r.choice([1, 2]), r.randrange(16), r.choice([0, 3, 8, 12, 20, 200]), r.randrange(6),
                        shorts(r.randrange(-30, 560), r.randrange(-20, 230), r.randrange(400), r.randrange(150), ms), r.randrange(5))
                at(ms, 3)
            if r.random() < .5: control(6, bytes(14)); at(0, 0)
        if what in (2, 3):
            for _ in range(3):
                control(7, r.randrange(5), r.randrange(16), r.randrange(5))
                at(2500, 2)
            if r.random() < .5: control(7, bytes(3)); at(0, 0)
        out.append(f'tick {r.randrange(1, 3000)}')
    return '\n'.join(out)


def main():
    if len(sys.argv) < 2: sys.exit(__doc__)
    OUT.mkdir(parents=True, exist_ok=True)
    programs, frames, seen, bad = (original(sys.argv[1]), ours()), 0, set(), 0
    for seed in range(int(sys.argv[2]) if len(sys.argv) > 2 else 40):
        text = orders(seed)
        one, two = (subprocess.run([p], input=text, capture_output=True, text=True, check=True).stdout.splitlines() for p in programs)
        pictures = [line for line in one if line.startswith('at ')]
        frames += len(pictures)
        seen |= {line.split()[2] for line in pictures}
        wrong = [(a, b) for a, b in zip(one, two) if a != b]
        if wrong or len(one) != len(two):
            bad += 1
            print(f'script {seed}: {len(wrong)} of {len(one)} lines differ, first: {wrong[:1]}')
    print(f'motion: {frames} pictures, {len(seen)} different ones, {bad} scripts with a difference')
    return bad


if __name__ == '__main__': sys.exit(1 if main() else 0)
