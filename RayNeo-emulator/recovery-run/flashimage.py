"""Start images for the recovery runs: NOR, BTH NOR and NAND of simulated glasses, built from an OTA folder."""

import hashlib
import json
import struct
from pathlib import Path, PurePosixPath

from littlefs import LittleFS
from littlefs.context import UserContext

PAGE, SPARE, BLOCK_PAGES = 2048, 128, 64
# nand_partition rows (recovery 1.0.7.22 file offset 0x2f728, AP 1.0.4.12 file offset 0x323b8c), in pages.
NAND = {'nand_font': (0x40, 0x2800), 'nand_resource_a': (0x2840, 0x1400), 'nand_ota': (0x3c40, 0x2400),
        'nand_resource_b': (0x6040, 0x1400), 'nand_data': (0x7440, 0x86c0)}
NOR_SIZE, BTH_SIZE = 0x1000000, 0x400000
AP, AP_SIZE = 0x190000, 0x9f0000
INSTALLED = {'nuttx_ap.bin': 0x190000, 'nuttx_apc1.bin': 0xc10000, 'nuttx_audio.bin': 0xe10000}
MAGIC = bytes.fromhex('1cec57be')
OTA_INFO, OTA_FLAG = 0x180000, 0x188000
STATES = {0x50454e44: 'PEND', 0x52424b21: 'RBK!', 0x41444f50: 'ADOP', 0xffffffff: 'idle'}


def manifest(folder):
    return json.loads((folder / 'OtaFileInfo.json').read_text(encoding='utf-8-sig'))


def load_nand(path):
    raw = Path(path).read_bytes()
    count, = struct.unpack_from('<I', raw)
    step = 4 + PAGE + SPARE
    return {struct.unpack_from('<I', raw, 4 + i * step)[0]: raw[8 + i * step:4 + (i + 1) * step] for i in range(count)}


def save_nand(path, pages):
    with open(path, 'wb') as out:
        out.write(struct.pack('<I', len(pages)))
        for index in sorted(pages):
            out.write(struct.pack('<I', index) + pages[index])


def volume(pages, name, version=0x00020000):
    first, count = NAND[name]
    buffer = bytearray(b'\xff') * (count * PAGE)
    for index, page in pages.items():
        if first <= index < first + count:
            buffer[(index - first) * PAGE:(index - first + 1) * PAGE] = page[:PAGE]
    return LittleFS(context=UserContext(buffer=buffer), block_size=PAGE * BLOCK_PAGES, block_count=count // BLOCK_PAGES,
                    read_size=PAGE, prog_size=PAGE, cache_size=8192, lookahead_size=64, disk_version=version, name_max=128, mount=False)


def store(pages, name, fs):
    first, count = NAND[name]
    for n in range(count):
        data = bytes(fs.context.buffer[n * PAGE:(n + 1) * PAGE])
        if data == b'\xff' * PAGE:
            pages.pop(first + n, None)
        else:
            pages[first + n] = data + b'\xff' * SPARE


def write_files(pages, name, files, fresh=True):
    """files: path -> bytes."""
    fs = volume(pages, name)
    if fresh:
        fs.format()
    fs.mount()
    for path, data in files.items():
        parent = str(PurePosixPath(path).parent)
        if parent not in ('.', '/'):
            fs.makedirs(parent, exist_ok=True)
        with fs.open(path, 'wb') as out:
            out.write(data)
    fs.unmount()
    store(pages, name, fs)


def read_files(pages, name, limit=1 << 30):
    fs = volume(pages, name, 0x00020001)                  # the recovery's littlefs raises the version to 2.1 when it writes
    try:
        fs.mount()
    except Exception as error:
        return {'!mount': str(error).encode()}
    found = {}
    for base, _, names in fs.walk('/'):
        for item in names:
            path = f'{base.rstrip("/")}/{item}'
            with fs.open(path, 'rb') as stream:
                found[path] = stream.read(limit)
    fs.unmount()
    return found


def rows(folder, names=None, modes=(1, 2)):
    return [r for r in manifest(folder) if (r['Name'] in names if names is not None else r['BurnMode'] in modes)]


def package(folder, names=None, modes=(1, 2)):
    """A package as the 1.0.4.12 AP stages it and later copies it to /mnt/nand_ota: the payloads with BurnMode 1 and 2 and a
    manifest with only those rows, printed without spaces (AP 0x1080bb38). It installs the BurnMode 3 files itself."""
    chosen = rows(folder, names, modes)
    files = {r['Name']: (folder / r['Name']).read_bytes() for r in chosen}
    return {**files, 'OtaFileInfo.json': json.dumps(chosen, separators=(',', ':')).encode()}


def ap_package(image):
    row = {'Name': 'nuttx_ap.bin', 'Size': len(image), 'Md5': hashlib.md5(image).hexdigest(), 'BurnMode': 1, 'BurnAddr': '0', 'BurnPath': ''}
    return {'nuttx_ap.bin': image, 'OtaFileInfo.json': json.dumps([row], separators=(',', ':')).encode()}


# 48 bytes the recovery compares with its own table (0x20100ab4, in its file at 0x6534) before it uses a NOR: for the Bluetooth
# core's chip at 0x283fe000 (0x1027ae). No image of the packages writes them there, so they are taken as put there in the factory.
CALIBRATION, CALIBRATION_BTH = slice(0x6534, 0x6564), 0x3fe000


def install_nor(folder, recovery, factory, bth_calibration=True):
    """NOR as the installer would leave it: payloads of the manifest, boot magics set, the recovery in both slots."""
    nor, bth = bytearray(b'\xff') * NOR_SIZE, bytearray(b'\xff') * BTH_SIZE
    for row in manifest(folder):
        data = (folder / row['Name']).read_bytes()
        if row['BurnMode'] == 1 and row['Name'] in INSTALLED:
            at = INSTALLED[row['Name']]
            nor[at:at + len(data)] = data
            if row['Name'] != 'nuttx_audio.bin':          # the installer records a boot magic for ap, bth and apc1 only
                nor[at:at + 4] = MAGIC if data[:4] == b'\xff' * 4 else data[:4]
        elif row['Name'] == 'nuttx_bth.bin':
            at = struct.unpack_from('<I', data, len(data) - 4)[0] - 0x28000000
            bth[at:at + len(data)] = data
            bth[at:at + 4] = MAGIC
        elif row['BurnMode'] == 2:
            for text in row['BurnAddr'].split(','):
                at = int(text, 0)
                target, base = (nor, 0x30000000) if at >= 0x30000000 else (bth, 0x28000000)
                target[at - base:at - base + len(data)] = data
    for slot in (0x40000, 0xe0000):
        nor[slot:slot + len(recovery)] = recovery
    pattern = recovery[CALIBRATION]
    if pattern[:8] != bytes.fromhex('f0f0f0f0a5a5a5a5'):
        raise ValueError('no NOR calibration table in this recovery')
    if bth_calibration:
        bth[CALIBRATION_BTH:CALIBRATION_BTH + len(pattern)] = pattern
    nor[0xffc000:0xffe000] = factory
    nor[0xffe000:0x1000000] = factory
    return nor, bth


def words(nor, at, count):
    return struct.unpack_from(f'<{count}I', nor, at)


def validation(nor):
    magic, state, w28, orig0, orig4, target4, attempts = words(nor, OTA_FLAG + 0x20, 7)
    mark, slot = words(nor, OTA_FLAG + 0x40, 2)
    info0, _ = words(nor, OTA_INFO, 2)[0], 0
    info4 = words(nor, OTA_INFO + 4, 1)[0]
    return {'magic': 'OTAV' if magic == 0x4f544156 else f'{magic:08x}', 'state': STATES.get(state, f'{state:08x}'),
            'attempts': f'{attempts:08x}', '+28': f'{w28:08x}', 'orig': f'{orig0:08x}/{orig4:08x}', 'target': f'{target4:08x}',
            'nand': f'{mark:08x}/{slot:08x}', 'ota_info': f'{info0:08x}/{info4:08x}'}


def ap_digest(nor, length=None):
    """SHA-256 of the AP partition; with a length, of the image with the file's blank magic put back."""
    if length is None:
        return hashlib.sha256(nor[AP:AP + AP_SIZE]).hexdigest()
    return hashlib.sha256(b'\xff' * 4 + nor[AP + 4:AP + length]).hexdigest()
