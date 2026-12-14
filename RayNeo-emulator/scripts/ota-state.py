"""Inspect or prepare the OTA staging area of an offline BEST1700 emulator snapshot."""

import argparse
import hashlib
import json
import shutil
import struct
from pathlib import Path

from littlefs import LittleFS
from littlefs.context import UserContext


PAGE_DATA = 2048
PAGE_BYTES = 2176
ERASE_PAGES = 64
# 1.0.7.15's default nand_data row (2 KiB page units).
DATA_FIRST_PAGE = 0x7440
DATA_PAGE_COUNT = 0x86c0
AP_FLASH_OFFSET = 0x190000
INSTALLED_MAGIC = b'\x1c\xec\x57\xbe'
MANIFEST = '/ota/OtaFileInfo.json'
RUNTIME = '/ota/OtaRuntimeInfo.json'
OTA_AP = '/ota/nuttx_ap.bin'


def read_snapshot(path):
    with path.open('rb') as stream:
        count, = struct.unpack('<I', stream.read(4))
        if count > 65536 or path.stat().st_size != 4 + count * (4 + PAGE_BYTES):
            raise ValueError('invalid simulated NAND snapshot length')
        pages = {}
        for _ in range(count):
            index, = struct.unpack('<I', stream.read(4))
            if index >= 65536 or index in pages:
                raise ValueError('invalid simulated NAND page')
            pages[index] = stream.read(PAGE_BYTES)
    return pages


def data_volume(pages):
    buffer = bytearray(b'\xff') * (PAGE_DATA * DATA_PAGE_COUNT)
    for index, page in pages.items():
        relative = index - DATA_FIRST_PAGE
        if 0 <= relative < DATA_PAGE_COUNT:
            offset = relative * PAGE_DATA
            buffer[offset:offset + PAGE_DATA] = page[:PAGE_DATA]
    return LittleFS(context=UserContext(buffer=buffer), block_size=PAGE_DATA * ERASE_PAGES,
                    block_count=DATA_PAGE_COUNT // ERASE_PAGES, read_size=8192,
                    prog_size=2048, cache_size=8192, lookahead_size=64, name_max=256, mount=False)


def assert_installed_ap(snapshot, expected):
    image = expected.read_bytes()
    with (snapshot / 'nor.bin').open('rb') as nor:
        nor.seek(AP_FLASH_OFFSET)
        actual = nor.read(len(image))
    if actual[:4] != INSTALLED_MAGIC or actual[4:] != image[4:]:
        raise ValueError(f'simulated NOR does not contain installed AP {expected}')
    print(f'Installed AP verified in simulated NOR: {expected} ({len(image)} bytes)')


def stage_recovery(snapshot, template, expected, out):
    image = expected.read_bytes()
    if expected.name != 'nuttx_ap.bin' or not 128 <= len(image) <= 9600000:
        raise ValueError('expected a compatible simulation AP payload')
    if image[-8:] != bytes.fromhex('1d3457be00001930'):
        raise ValueError('expected the original AP partition footer')
    fixture = data_volume(read_snapshot(template / 'nand.dat'))
    fixture.mount()
    try:
        with fixture.open(MANIFEST, 'rb') as stream:
            row, = json.loads(stream.read())
        with fixture.open(RUNTIME, 'rb') as stream:
            runtime = json.loads(stream.read())
    finally:
        fixture.unmount()
    if (row['Name'] != expected.name or row['BurnMode'] != 1 or runtime['OtaMode'] != 2
            or runtime['OtaInstallResultCodeString'] != 'pending'):
        raise ValueError('use a captured AP-only, pending Mode 2 update as the staging template')
    row.update(Size=len(image), Md5=hashlib.md5(image).hexdigest())
    runtime['OtaTransferDurationMs'] = 0  # This handoff is staged locally, not sent by a phone.

    pages = read_snapshot(snapshot / 'nand.dat')
    volume = data_volume(pages)
    volume.mount()
    try:
        volume.makedirs('/ota', exist_ok=True)
        for path, data in ((OTA_AP, image), (MANIFEST, json.dumps([row]).encode()),
                           (RUNTIME, json.dumps(runtime).encode())):
            with volume.open(path, 'wb') as stream:
                if stream.write(data) != len(data):
                    raise IOError(f'short simulated NAND write: {path}')
    finally:
        volume.unmount()
    blank = b'\xff' * PAGE_BYTES
    for relative in range(DATA_PAGE_COUNT):
        index = DATA_FIRST_PAGE + relative
        start = relative * PAGE_DATA
        page = bytes(volume.context.buffer[start:start+PAGE_DATA]) + pages.get(index, blank)[PAGE_DATA:]
        if page == blank:
            pages.pop(index, None)
        else:
            pages[index] = page
    out.mkdir(parents=True, exist_ok=False)
    for name in ('nor.bin', 'bth-nor.bin'):
        shutil.copyfile(snapshot / name, out / name)
    with (out / 'nand.dat').open('xb') as stream:
        stream.write(struct.pack('<I', len(pages)))
        for index, page in sorted(pages.items()):
            stream.write(struct.pack('<I', index))
            stream.write(page)
    print(f'Staged {expected} in simulated NAND; installed NOR bytes untouched')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshot', type=Path, help='flash-state directory produced by boot-ap.py')
    action = parser.add_mutually_exclusive_group()
    action.add_argument('--expect-ap', type=Path, help='verify installed AP bytes instead of listing OTA staging')
    action.add_argument('--stage-ap', type=Path, help='stage one AP from a local image in a copy of the snapshot')
    action.add_argument('--extract-ap', type=Path, help='read and validate the staged AP from simulated NAND')
    parser.add_argument('--template', type=Path, help='flash state previously captured after real virtual Mode 2 transfer')
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    if args.expect_ap:
        assert_installed_ap(args.snapshot, args.expect_ap)
        return
    if args.stage_ap:
        if not args.template or not args.out:
            parser.error('--stage-ap requires --template and --out')
        stage_recovery(args.snapshot, args.template, args.stage_ap, args.out)
        return
    pages = read_snapshot(args.snapshot / 'nand.dat')
    volume = data_volume(pages)
    volume.mount()
    try:
        if args.extract_ap:
            with volume.open(MANIFEST, 'rb') as stream:
                row, = json.loads(stream.read())
            with volume.open(OTA_AP, 'rb') as stream:
                image = stream.read()
            if (row['Name'] != 'nuttx_ap.bin' or row['BurnMode'] != 1 or len(image) != row['Size']
                    or hashlib.md5(image).hexdigest() != row['Md5']):
                raise ValueError('staged AP does not match the simulated NAND manifest')
            with args.extract_ap.open('xb') as stream:
                stream.write(image)
            print(f'Staged SHA-256: {hashlib.sha256(image).hexdigest()}')
            return
        for base, _, names in volume.walk('/ota'):
            for name in names:
                path = f'{base.rstrip("/")}/{name}'
                with volume.open(path, 'rb') as stream:
                    md5 = hashlib.md5()
                    sha256 = hashlib.sha256()
                    size = 0
                    while chunk := stream.read(65536):
                        md5.update(chunk)
                        sha256.update(chunk)
                        size += len(chunk)
                print(f'{path} {size} {md5.hexdigest()} {sha256.hexdigest()}')
    finally:
        volume.unmount()


if __name__ == '__main__':
    main()
