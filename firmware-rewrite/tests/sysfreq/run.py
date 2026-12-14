#!/usr/bin/env python3
"""Run both Mac register-file builds and compare the target build against stock 1.0.4.12."""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'
SHIM = HERE.parent / 'display/shim'


def run(work):
    for name, flags in (('qualified', []), ('unqualified', ['-DSYSFREQ_TEST_UNQUALIFIED'])):
        binary = work / name
        subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        f'-I{HERE}', *flags, HERE / 'test_sysfreq.c', '-o', binary], check=True)
        subprocess.run([binary], check=True)
    target = work / 'target.elf'
    subprocess.run(['arm-none-eabi-gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-mthumb', '-mcpu=cortex-m55', '-mfloat-abi=soft', '-ffreestanding', '-nostdlib',
                    f'-I{SHIM}', f'-I{HERE}', f'-I{BSP}',
                    BSP / 'sysfreq.c', HERE / 'target.c', '-T', HERE / 'target.ld', '-lgcc', '-o', target], check=True)
    subprocess.run([sys.executable, '-B', HERE / 'compare.py', target], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path)
    args = parser.parse_args()
    if args.build:
        args.build.mkdir(parents=True, exist_ok=True)
        run(args.build)
    else:
        with tempfile.TemporaryDirectory() as folder:
            run(Path(folder))
