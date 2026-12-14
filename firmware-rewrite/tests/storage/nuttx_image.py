#!/usr/bin/env python3
"""Images for the emulator, built by ../../build_nuttx.py from the firmware's own sources plus nuttx_storage_test.c.

nuttx_image.py storage OUT     read-only build whose main thread lists and checks the NAND and nothing else
nuttx_image.py stage OUT       the same with STORAGE_WRITES=1: stages the package that emulator.py puts into PSRAM (--pack)
nuttx_image.py update OUT      the whole firmware as --commit builds it; it starts the update receiver by itself
More arguments go to build_nuttx.py, e.g. --without audio.c for a file of somebody else's that does not compile just now.
"""

from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(ROOT))

import build_nuttx  # noqa: E402


def main():
    if len(sys.argv) < 3 or sys.argv[1] not in ('storage', 'stage', 'update'):
        sys.exit(__doc__)
    kind, out = sys.argv[1:3]
    work = ROOT / ('build/update-nuttx' if kind == 'update' else 'build/storage-nuttx')     # changing the configuration cleans littlefs away
    arguments = ['--out', out, '--workdir', str(work), '--trial-seconds', '3600', '--jobs', '4', *sys.argv[3:]]
    arguments.append('--confirm' if kind == 'storage' else '--commit')      # a trial image asks for the rollback when it is not on trial
    if kind != 'update':
        arguments += ['--no-link', '--source', str(HERE / 'nuttx_storage_test.c'), '--config', 'CONFIG_INIT_ENTRYPOINT="storage_test_main"']
    build_nuttx.build(build_nuttx.parse(arguments))


if __name__ == '__main__':
    main()
