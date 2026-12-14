#!/usr/bin/env python3
"""Take the Bluetooth radio core's program out of the owner's stock package.

On 1.0.4.12 the program is data inside the stock AP image. Flashing our AP overwrites it, so our image
has to carry it (docs/hw/bt.md, section 1). It is the vendor's: it is read at build time, checked, written
to the git-ignored build directory and never committed.

  bsp/bt_radio.py PACKAGE [--out FILE]      PACKAGE: the 1.0.4.12 OTA zip, the folder it was unpacked to,
                                            or its nuttx_ap.bin

bsp/bt.c is written for exactly this program: it pokes addresses inside it. Another version is refused.
"""
import argparse
import hashlib
from pathlib import Path
import struct
import sys
import zipfile

ROOT = Path(__file__).resolve().parent.parent
DEFAULT = ROOT / 'build/radio/bt_radio.bin'

AP_NAME = 'nuttx_ap.bin'
AP_SIZE = 9466560
AP_SHA256 = '53afdf5298815849eafca6f315a70606d2a605aff2e563f79050f797d615a988'
OFFSET, SIZE = 0x86dc00, 0x98ad4
SHA256 = '0060cc360b04577e8f5ce8f5d54fabde6103a6fef5a1a052260097920165a0c6'
LOAD, ENTRY, STACK = 0x68400000, 0x60486fbd, 0x6800c258     # as bsp/bt.c


class RadioError(Exception):
    pass


def read_ap(package):
    """The bytes of nuttx_ap.bin; nothing is unpacked to disk and the size is bounded."""
    package = Path(package)
    if package.is_dir():
        package = package / AP_NAME
    if not package.is_file():
        raise RadioError(f'no such package: {package}')
    if zipfile.is_zipfile(package):
        with zipfile.ZipFile(package) as archive:
            found = [i for i in archive.infolist() if i.filename.rsplit('/', 1)[-1] == AP_NAME]
            if len(found) != 1:
                raise RadioError(f'{package}: {len(found)} files named {AP_NAME}, expected 1')
            if found[0].file_size != AP_SIZE:
                raise RadioError(f'{package}: {AP_NAME} has {found[0].file_size} bytes, 1.0.4.12 has {AP_SIZE}')
            with archive.open(found[0]) as stream:
                return stream.read(AP_SIZE + 1)
    if package.stat().st_size > 4 * AP_SIZE:
        raise RadioError(f'{package}: too large for {AP_NAME}')
    return package.read_bytes()


def extract(package):
    """The checked program."""
    ap = read_ap(package)
    program = ap[OFFSET:OFFSET + SIZE]
    digest = hashlib.sha256(program).hexdigest()
    if digest != SHA256:
        # A patched AP (our CFW) still carries the untouched program, so the AP's own hash decides nothing.
        state = 'is' if hashlib.sha256(ap).hexdigest() == AP_SHA256 else 'is not'
        raise RadioError(f'no 1.0.4.12 radio program at {OFFSET:#x} (sha256 {digest}); '
                         f'the file {state} the stock 1.0.4.12 {AP_NAME}')
    trailer = struct.unpack('<4I', program[-16:])
    if trailer != (LOAD, LOAD + SIZE, ENTRY, STACK) or struct.unpack('<2I', program[:8]) != (STACK, ENTRY):
        raise RadioError('load address, entry or stack differ from the ones in bsp/bt.c')
    return program


def write(package, out=DEFAULT):
    program = extract(package)
    out = Path(out)
    out.parent.mkdir(parents=True, exist_ok=True)
    if not out.is_file() or out.read_bytes() != program:
        temporary = out.with_name(out.name + '.part')
        temporary.write_bytes(program)
        temporary.replace(out)
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('package', type=Path, help='stock 1.0.4.12 package (zip, folder or nuttx_ap.bin)')
    parser.add_argument('--out', type=Path, default=DEFAULT)
    args = parser.parse_args()
    try:
        out = write(args.package, args.out)
    except (RadioError, zipfile.BadZipFile, OSError) as error:
        sys.exit(f'bt_radio: {error}')
    print(f'{out}: {SIZE} bytes, sha256 {SHA256}')


if __name__ == '__main__':
    main()
