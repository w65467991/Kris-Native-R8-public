#!/usr/bin/env python3
"""Host tests of the Bluetooth link layers and of the phone's page (macOS, Xcode clang): run.py [NAME]..."""

from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
BUILD = ROOT / 'build/bt-tests'
FLAGS = ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-DLENS_MOTION=0x2f',
         f'-I{HERE}/shim', f'-I{HERE}/native', f'-I{HERE}', f'-I{ROOT}/nuttx', f'-I{ROOT}/bsp']
TESTS = {
    'link': ['nuttx/rayneo_link.c'],
    'host': ['nuttx/rayneo_ble.c', 'nuttx/rayneo_link.c'],
    'device': ['bsp/bt.c', 'bsp/bt_bonds.c'],
    'inflate': ['nuttx/app_inflate.c'],
    'app': ['nuttx/app_lens.c', 'nuttx/app_picture.c', 'nuttx/app_motion.c', 'nuttx/app_fields.c', 'nuttx/app_inflate.c'],
}
TESTS['trial'] = [*TESTS['host'], 'nuttx/kris_lens.c']


def no_stock_addresses():
    """The phone's page comes from the module of firmware 107, which calls the stock by address. Nothing of that may be left."""
    files = [*(ROOT / 'nuttx').glob('app_*.[ch]'), *(ROOT / 'nuttx').glob('kris_lens.[ch]')]
    crc = [0] * 16                                      # the table of app_lens.c is the only place with such numbers
    for i in range(16):
        crc[i] = i
        for _ in range(4): crc[i] = crc[i] >> 1 ^ (0xedb88320 if crc[i] & 1 else 0)
    found = [f'{path.name}: {number}' for path in files for number in re.findall(r'\b0x[0-9a-f]{7,8}\b', path.read_text(), re.I) if int(number, 16) not in crc]
    if len(files) < 10 or found: sys.exit('FAIL: ' + '\n'.join(found or ['files missing']))
    print(f'addresses: none in {len(files)} files')


def main():
    no_stock_addresses()
    BUILD.mkdir(parents=True, exist_ok=True)
    for name in sys.argv[1:] or TESTS:
        program = BUILD / f'test_{name}'
        test, extra = ('host', ['-DBSP_DSP=1', '-DBSP_DSP_TRIAL=1', f'-I{ROOT}/src', '-Wl,-dead_strip']) if name == 'trial' else (name, [])
        subprocess.run(['clang', *FLAGS, *extra, '-o', program, HERE / f'test_{test}.c', *(ROOT / s for s in TESTS[name]), '-lz'], check=True)
        subprocess.run([program], check=True)


if __name__ == '__main__':
    main()
