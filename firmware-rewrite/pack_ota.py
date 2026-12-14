#!/usr/bin/env python3
"""Put our AP into the owner's stock 1.0.4.12 package, for the normal flash path.

pack_ota.py AP.bin OUT.zip [--stock DIR]        our nuttx_ap.bin and the stock's resources (BurnMode 3); the other images are left out
pack_ota.py AP.bin OUT.zip --whole              all of the stock package, only nuttx_ap.bin changed: emulator only
pack_ota.py --check AP.bin                      the checks alone

Why the other images are left out: the recovery 1.0.7.22 installs in the manifest's order, nuttx_audio.bin first. A power cut while it writes that
image leaves the firmware in service (108) with a broken DSP image that it asserts on at every start, and the recovery is not entered again. The
images we would send are byte for byte those of 108 (docs/hw/storage.md).

The stock package holds no nuttx_ota.bin, and a package that does is refused: the recovery is what brings the glasses
back. Refused as well: an image built with test hooks, and one that may write NAND, confirm itself, ask for the recovery, charge or switch
off, unless --allow names each of these (see bsp/boot.h). And one that was not built with build_nuttx.py --release, unless --allow unreleased:
that is for packages that only the emulator gets. And one without ANALOG=3 in its text, unless --allow no-analog; and one whose BUILD= is not 201 to 299, the numbers of
this firmware for the glasses (the phone sees KRIS-NUTTX/201), unless --allow build-number.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct
import sys
import zipfile

STOCK = Path(__file__).resolve().parents[2] / '.local/StrixOS-1.0.4.12'
STOCK_AP = '53afdf5298815849eafca6f315a70606d2a605aff2e563f79050f797d615a988'
BASE = 0x10190000
PARTITION = 0x9f0000
RAM = range(0x20100500, 0x202e0001)
MANIFEST = 'OtaFileInfo.json'
REVISIONS = 105, 107                                # what the lens page says it can (docs/hw/app-compat.md section 5)
MOTION = '0x21', '0x2f'                             # what the lens page announces: as firmware 107, or with slides, focus ring and voice line
SWITCHES = ('NAND-WRITES', 'CONFIRM', 'RECOVERY', 'CHARGE-WRITES', 'POWER-OFF')


class ImageError(ValueError):
    pass


def need(condition, text):
    if not condition:
        raise ImageError(text)


def image_profile(data):
    """The build text the loaders and we look at: {'CHIP': 'best1700', 'PROFILE': 'TRIAL 300S', ...}"""
    offset = struct.unpack_from('<I', data, 12)[0] - 0x20000000 - BASE
    need(0 < offset < len(data), 'the build text is outside the image')
    text = data[offset:offset + 4096].split(b'\0')[0].decode('ascii')
    return dict(line.split('=', 1) for line in text.splitlines() if '=' in line)


def check_image(data):
    """Everything the second stage, the installer and the emulator's loader ask of an AP image. Returns the profile."""
    need(len(data) % 4 == 0 and 0x1000 < len(data) <= PARTITION, f'{len(data):,} bytes do not fit the partition')
    word = lambda offset: struct.unpack_from('<I', data, offset)[0]
    need(word(0) == 0xffffffff, 'word 0 is the installer\'s to write')
    need(word(4) == 0x00050000 and word(8) == 0, 'image header')
    load, jump = struct.unpack_from('<HH', data, 16)
    need(load & 0xff00 == 0x4800 and jump == 0x4700, 'the first two instructions are not ldr r0, [pc]; bx r0')
    literal = 20 + (load & 0xff) * 4                # pc of the first instruction is its address + 4
    need(word(literal) == BASE + 0x15, 'the entry must go on behind its first two instructions')
    need(word(literal + 4) in RAM and word(literal + 4) % 8 == 0, 'stack outside our RAM')
    need(struct.unpack_from('<II', data, len(data) - 8) == (0xbe57341d, 0x30190000), 'end marker')
    profile = image_profile(data)
    need(profile.get('CHIP') == 'best1700', 'no CHIP=best1700')
    text = profile.get('PROFILE', '')
    some = ''.join(r'(\+%s)?' % name for name in SWITCHES)
    need(re.fullmatch(r'(TRIAL|(?=\+)%s)( \d+S)?( TEST-HOOKS)?' % some, text), 'no PROFILE')
    need('CONFIRM' in switches(profile) or re.search(r' \d+S', text), 'an image that cannot confirm itself must end by itself')
    need(profile.get('MOTION') in (None, *MOTION), 'MOTION')           # None: an image without a link, or older than this line
    need(profile.get('LENS') in (None, *map(str, REVISIONS)), 'LENS')
    return profile


def switches(profile):
    """What this image may do for good; nothing for a trial image."""
    return {name for name in SWITCHES if '+' + name in profile['PROFILE']}


def pack(ap, stock, out, allow=(), ap_only=True):
    profile = check_image(ap)
    need('TEST-HOOKS' not in profile['PROFILE'], 'this image fails on purpose: emulator only')
    for name in SWITCHES:
        need(name not in switches(profile) or name.lower() in allow, f'PROFILE={profile["PROFILE"]}: needs --allow {name.lower()}')
    need(profile.get('MOTION') != MOTION[1] or 'motion' in allow, 'the lens page announces more than firmware 107: needs --allow motion')
    # 1 set the supply, but did not calibrate PSRAM again at the new one, as the stock does: a state the glasses have never been in.
    # 2 calibrated it, but kept its state over the change of supply; the stock starts it from nothing (review of 5690f5e).
    need(profile.get('ANALOG') == '3' or 'no-analog' in allow, 'this image does not set the analog supply and then start and calibrate PSRAM as the stock does (no ANALOG=3 in its text). '
         'For the emulator: --allow no-analog')
    source = profile.get('SOURCE')
    need(re.fullmatch('[0-9a-f]{40}', source or '') or 'unreleased' in allow, f'SOURCE={source}: not built with build_nuttx.py --release. For the emulator: --allow unreleased')
    number = profile.get('BUILD', '')
    need(re.fullmatch('2[0-9][0-9]', number) and number != '200' or 'build-number' in allow,
         f'BUILD={number or "(none)"}: an image for the glasses has a number from 201 to 299, KRIS-NUTTX/201 and on. For the emulator: --allow build-number')
    manifest = json.loads((stock / MANIFEST).read_text(encoding='utf-8'))
    names = [row['Name'] for row in manifest]
    need(names.count('nuttx_ap.bin') == 1 and 'nuttx_ota.bin' not in names, 'not the stock 1.0.4.12 package')
    files = {}
    for row in manifest:
        files[row['Name']] = data = (stock / row['Name']).read_bytes()
        need(len(data) == row['Size'] and hashlib.md5(data).hexdigest() == row['Md5'], f'{row["Name"]} is not the stock file')
    need(hashlib.sha256(files['nuttx_ap.bin']).hexdigest() == STOCK_AP, 'nuttx_ap.bin is not the stock 1.0.4.12 one')
    files['nuttx_ap.bin'] = ap
    row = manifest[names.index('nuttx_ap.bin')]
    row['Size'], row['Md5'] = len(ap), hashlib.md5(ap).hexdigest()
    if ap_only:     # the recovery 1.0.7.22 writes the images in the manifest's order, audio first; a power cut there leaves 108 with a broken DSP image
        # and the recovery is never entered again (docs/hw/storage.md). The other images are the same bytes as 108's: only the AP and the resources (BurnMode 3)
        manifest = [row for row in manifest if row['Name'] == 'nuttx_ap.bin' or row['BurnMode'] not in (1, 2)]
        names = [row['Name'] for row in manifest]

    with zipfile.ZipFile(out, 'x') as archive:
        for name in [MANIFEST, *names]:
            data = files[name] if name in files else (json.dumps(manifest, ensure_ascii=False, indent=2) + '\n').encode()
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.compress_type, info.external_attr, info.create_system = zipfile.ZIP_DEFLATED, 0, 0
            archive.writestr(info, data, compresslevel=9)
    with zipfile.ZipFile(out) as archive:           # what was written, not what was meant
        need(archive.testzip() is None and archive.namelist() == [MANIFEST, *names], 'the archive is damaged')
        for row in json.loads(archive.read(MANIFEST)):
            data = archive.read(row['Name'])
            need(len(data) == row['Size'] and hashlib.md5(data).hexdigest() == row['Md5'], f'{row["Name"]} in the archive')
            need(row['Name'] == 'nuttx_ap.bin' or data == (stock / row['Name']).read_bytes(), f'{row["Name"]} changed')
    return profile


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('ap', type=Path)
    parser.add_argument('out', type=Path, nargs='?')
    parser.add_argument('--stock', type=Path, default=STOCK, help='folder of the stock package')
    parser.add_argument('--allow', action='append', default=[], choices=[*(name.lower() for name in SWITCHES), 'motion', 'unreleased', 'no-analog', 'build-number'],
                        help='pack an image that may do this; once for each')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--whole', action='store_true', help='all images of the stock package, not only the AP and the resources: emulator only')
    args = parser.parse_args()
    data = args.ap.read_bytes()
    try:
        if args.check or not args.out:
            profile = check_image(data)
        else:
            profile = pack(data, args.stock, args.out, args.allow, not args.whole)
    except ImageError as error:
        sys.exit(f'REFUSED: {error}')
    print(f'{args.ap}: {len(data):,} bytes, PROFILE={profile["PROFILE"]}, LENS={profile.get("LENS")}, MOTION={profile.get("MOTION")}, ANALOG={profile.get("ANALOG")}, BUILD={profile.get("BUILD")}, SOURCE={profile.get("SOURCE")}, SHA-256 {hashlib.sha256(data).hexdigest()}')
    if args.out and not args.check:
        print(f'{args.out}: SHA-256 {hashlib.sha256(args.out.read_bytes()).hexdigest()}')


if __name__ == '__main__':
    main()
