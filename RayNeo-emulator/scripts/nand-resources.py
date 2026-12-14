"""Populate the supported StrixOS NAND layout from OTA resources."""
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import struct
import sys

from littlefs import LittleFS


SUPPORTED_APS = {
    '53afdf5298815849eafca6f315a70606d2a605aff2e563f79050f797d615a988',  # 1.0.4.12
    '8ee8e5b79553ed1435ba47a5a87bce3242e73d0aaada249cb2472e8b1ecaeed1',  # 1.0.7.15 stock
    '6ca9a275bea3835d40a6cc46efce2c4426c3f343f66667e8d7899029778d17ff',  # T10715-CROWN2
}


def font_partition(ap, directory, destination):
    names = sorted(set(re.findall(rb'N:/nand_font/([A-Za-z0-9_.-]+\.ttf)', ap)))
    fs = LittleFS(block_size=131072, block_count=160, read_size=8192, prog_size=2048,
                  cache_size=8192, lookahead_size=32, mount=False)
    fs.format(); fs.mount()
    for raw in names:
        name = raw.decode('ascii')
        with fs.open(name, 'wb') as dest: dest.write((directory / name).read_bytes())
    fs.unmount()
    destination.write_bytes(fs.context.buffer)


def build(folder, output, fonts=None):
    # These AP images have the same NAND table and NOR /data partition.
    ap = (folder / 'nuttx_ap.bin').read_bytes()
    if hashlib.sha256(ap).hexdigest() not in SUPPORTED_APS:
        raise ValueError('resource partition layout unknown for this AP build')
    fs = LittleFS(block_size=131072, block_count=80, read_size=8192, prog_size=2048,
                  cache_size=8192, lookahead_size=16, mount=False)
    fs.format(); fs.mount()
    for row in json.loads((folder / 'OtaFileInfo.json').read_text(encoding='utf-8-sig')):
        if row['BurnMode'] != 3: continue
        name, target = row['Name'], PurePosixPath(row['BurnPath'])
        source = (folder / name).resolve()
        if source.parent != folder.resolve() or target.is_absolute() or '..' in target.parts or not target.parts:
            raise ValueError(f'invalid resource path: {name}')
        data = source.read_bytes()
        if len(data) != row['Size'] or hashlib.md5(data).hexdigest() != row['Md5'].lower():
            raise ValueError(f'damaged OTA resource: {name}')
        if str(target.parent) != '.': fs.makedirs(str(target.parent), exist_ok=True)
        with fs.open(str(target), 'wb') as dest: dest.write(data)
    fs.unmount()
    output.write_bytes(fs.context.buffer)
    # The NOR /dev/data partition starts at 0x5d80 512-byte pages and
    # has 48 8-KiB erase blocks. Create a fresh first-boot filesystem.
    nor = LittleFS(block_size=8192, block_count=48, read_size=2048, prog_size=512,
                   cache_size=2048, lookahead_size=8, mount=False)
    nor.format()
    # The stock kernel accepts sensor_cap samples on /dev/uorb/sensor_cap0.
    # Keep the two input fixtures in the virtual data partition, outside OTA resources.
    nor.mount(); nor.mkdir('.simulator')
    for status in (0, 1):
        with nor.open(f'.simulator/wear-{status}', 'wb') as dest:
            dest.write(struct.pack('<Q6I', 1, status, *([512 * status] * 4), 0))
    nor.unmount()
    output.with_name('data.lfs').write_bytes(nor.context.buffer)
    if fonts: font_partition(ap, fonts, output.with_name('fonts.lfs'))


if __name__ == '__main__':
    build(*map(Path, sys.argv[1:]))
