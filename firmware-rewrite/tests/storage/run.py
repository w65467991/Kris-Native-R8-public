#!/usr/bin/env python3
"""Build and run the host tests of the storage drivers (macOS, Xcode clang).

run.py [quick | fast]           all tests, for the read-only build and for the build with writes: one process at a time, each with a time
                                limit. quick: every 7th power cut; fast: none, a few seconds
run.py list nand.dat            files of an emulator snapshot, read with our driver
run.py stage nand.dat package out.dat
"""

import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import urllib.request

HERE = Path(__file__).resolve().parent
BSP = HERE.parent.parent / 'bsp'
BUILD = Path(os.environ.get('STORAGE_TEST_BUILD', HERE.parent.parent / 'build/storage-tests'))
STOCK_AP = HERE.parents[3] / '.local/StrixOS-1.0.4.12/nuttx_ap.bin'
LITTLEFS = {
    'new': ('v2.11.3', '15521be8aaed133c453e7337714e029a9f62480ab41f59c4ba5d18297a076207'),
    'old': ('v2.6.1', '2879955f0560ce6dd1873149322eacc2249c035e62bfeb2c153bc92d1db52a01'),
}
SANITIZE = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']
FLAGS = ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Wno-missing-field-initializers', '-Wno-unused-function', '-Werror',
         '-DSTORAGE_HOST']
LIMIT = {False: 300, True: 5400}        # seconds for the whole program; every test and every cut in it has its own limit


def run(*args):
    subprocess.run([str(a) for a in args], check=True)


def littlefs(which):
    tag, digest = LITTLEFS[which]
    folder = BUILD / f'littlefs-{tag[1:]}'
    if not folder.exists():
        archive = BUILD / f'littlefs-{tag}.tar.gz'
        if not archive.exists():
            url = f'https://github.com/littlefs-project/littlefs/archive/refs/tags/{tag}.tar.gz'
            urllib.request.urlretrieve(url, archive)
        found = hashlib.sha256(archive.read_bytes()).hexdigest()
        if found != digest:
            raise SystemExit(f'{archive}: SHA-256 {found}, expected {digest}')
        run('tar', '-xzf', archive, '-C', BUILD)
    return folder


def build(kind):
    """ro: an image that stays and cannot write. trial: one that cannot stay; it writes only when stuck. rw, rw_fast: it stays and writes; rw_alone: but cannot start the installer."""
    writes, stays = kind.startswith('rw'), kind != 'trial'
    libraries = []
    for which in LITTLEFS:
        source = littlefs(which)
        library = BUILD / f'liblfs_{which}.dylib'
        # A library of its own per version: both define the same symbols.
        run('clang', '-std=gnu11', '-O2', '-g', '-w', '-DLFS_NAME_MAX=256', '-DLFS_NO_DEBUG', '-DLFS_NO_WARN', '-DLFS_NO_ERROR',
            '-fvisibility=hidden', f'-DBOX_NAME=lfs_box_{which}', f'-DLFS_TAG={LITTLEFS[which][0]}', f'-I{source}', f'-I{HERE}', '-dynamiclib',
            '-install_name', library, '-o', library, HERE / 'lfs_box.c', source / 'lfs.c', source / 'lfs_util.c')
        libraries.append(library)
    program = BUILD / f'test_storage_{kind}'
    run('clang', *FLAGS, *SANITIZE, f'-DSTORAGE_WRITES={int(writes)}', f'-DBOOT_ALLOW_CONFIRM={int(stays)}',
        f'-DBOOT_ALLOW_RECOVERY={int(writes and kind != "rw_alone")}', f'-DSTORAGE_FAST_CLOCK={int(kind == "rw_fast")}', f'-I{HERE}', f'-I{BSP}', '-o', program,
        HERE / 'test_storage.c', HERE / 'storage_host.c', HERE / 'stock_model.c', HERE / 'nand_sim.c',
        HERE / 'ota_stage_host.c', HERE / 'ota_receive_host.c', *libraries)
    return program


def check_table():
    """The checksum table of the block map is the one in the stock image. Says so if that image is not here."""
    values = re.findall(r'0x([0-9a-f]{8})[,\n]', (BSP / 'storage_crc.h').read_text().split('storage_crc_table', 1)[1])
    if len(values) != 256:
        raise SystemExit(f'storage_crc.h: {len(values)} values')
    if not STOCK_AP.exists():
        print(f'checksum table NOT compared: {STOCK_AP} is not here')
    elif struct.pack('<256I', *(int(v, 16) for v in values)) in STOCK_AP.read_bytes():
        print('checksum table: the same as in stock 1.0.4.12')
    else:
        raise SystemExit('storage_crc.h differs from the table in stock 1.0.4.12')


def main():
    BUILD.mkdir(parents=True, exist_ok=True)
    check_table()
    if len(sys.argv) > 2:
        return subprocess.run([build('rw'), *sys.argv[1:]]).returncode
    for kind in ('ro', 'trial', 'rw_alone', 'rw_fast', 'rw'):
        program = build(kind)
        arguments = ['fast'] if kind != 'rw' else sys.argv[1:]      # the power cuts once, on the clock the firmware uses
        limit = LIMIT[kind == 'rw']
        try:
            result = subprocess.run([program, *arguments], timeout=limit).returncode
        except subprocess.TimeoutExpired:
            print(f'HUNG or too slow: {program.name} stopped after {limit} s')
            return 1
        if result:
            return result
    return 0


if __name__ == '__main__':
    sys.exit(main())
