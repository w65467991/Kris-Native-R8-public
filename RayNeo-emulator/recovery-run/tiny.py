"""Build the tiny AP images (tiny_ap.c)."""

import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOOLS = '/opt/homebrew/bin/arm-none-eabi-'
MODES = {'hang': 1, 'fault': 2, 'run': 3, 'selfreset': 4, 'confirm': 5, 'rollback': 6, 'recovery': 7, 'watchdog': 8}


def build(name, seconds=5, pad=0x4000, version=None):
    """The image as an OTA payload. Padded: the stock images are megabytes, so more than one sector is written."""
    with tempfile.TemporaryDirectory() as folder:
        elf, raw = (str(Path(folder) / n) for n in ('a.elf', 'a.bin'))
        subprocess.run([TOOLS + 'gcc', '-mcpu=cortex-m33', '-mthumb', '-mfloat-abi=soft', '-Os', '-ffreestanding', '-nostdlib', '-fno-builtin',
                        '-Wall', '-Wextra', '-Wno-unused-function', f'-DMODE={MODES[name]}', f'-DSECONDS={seconds}', f'-DVERSION="{version or name}"',
                        '-Wl,-T,' + str(HERE / 'tiny_ap.ld'), '-Wl,--build-id=none', str(HERE / 'tiny_ap.c'), '-o', elf], check=True)
        subprocess.run([TOOLS + 'objcopy', '-O', 'binary', elf, raw], check=True)
        data = bytearray(Path(raw).read_bytes())
    body, tail = data[:-8], data[-8:]
    if tail != struct.pack('<II', 0xbe57341d, 0x30190000):
        raise ValueError('tail is not at the end')
    struct.pack_into('<I', body, 12, 0x30190000 + body.index(b'\nCHIP=best1700'))
    body += bytes((i * 7 + 1) & 0xff for i in range(max(0, pad - 8 - len(body))))
    return bytes(body + tail)


if __name__ == '__main__':
    for mode in MODES:
        image = build(mode)
        print(mode, len(image), image[:20].hex(), image[-8:].hex())
