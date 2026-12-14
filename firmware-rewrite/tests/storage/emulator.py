#!/usr/bin/env python3
"""Runs of stock 1.0.4.12 and of the image from nuttx_image.py on the same NAND, and the comparison of their register accesses.

emulator.py boot FIRMWARE OUT [--state DIR] [--pack PACKAGE] [--ms N] [--trace] [--phone PYTHON --offer PACKAGE] [--fonts DIR]
emulator.py trace OUT          what renode.log of a run with --trace says about the NAND controller, one chip operation per line
emulator.py shapes OUT OUT     the different forms of every chip operation in two traces
emulator.py diff NAND NAND     pages that differ between two snapshots, per partition
emulator.py glasses PACKAGE OUT   a state as after that update, with a complete backup in nand_ota; boot stock on it once, then it has a block map too
emulator.py damage STATE OUT all | PART
                               a new state folder whose NAND is blank, or has noise in the first two blocks of one partition
emulator.py recover NAND PACKAGE OUT [--ms N]
                               the recovery 1.0.7.22 (runner in RayNeo-emulator/recovery-run) finds NAND and installs what is
                               staged there over a NOR without AP, audio, APC1 and BTH images

RAYNEO_EMULATOR names another copy of RayNeo-emulator (scripts/ and platform/). One emulator at a time on this Mac.
"""

import argparse
from collections import Counter, OrderedDict
import json
import os
from pathlib import Path
import random
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
EMULATOR = Path(os.environ.get('RAYNEO_EMULATOR', ROOT / 'RayNeo-emulator'))
PARTS = (('table', 0), ('nand_font', 0x40), ('nand_resource_a', 0x2840), ('nand_ota', 0x3c40), ('nand_resource_b', 0x6040),
         ('nand_data', 0x7440), ('spares', 0xfb00))
AP, AP_SIZE, AP_MAGIC = 0x190000, 0x9f0000, bytes.fromhex('1cec57be')      # the installer writes the first word last
# The clock unit and the pads are shared with everything else; only these addresses and bits are the flash's.
SHARED = {'cmu': {0x00: 1 << 29, 0x10: 1 << 21, 0x34: 1 << 29, 0x38: 1 << 29, 0x44: 1 << 21, 0x48: 1 << 21,
                  0x60: ~0, 0x64: ~0},
          'aonCmu': {0x154: 0x800000, 0x38: ~0}, 'iomux': {0x08: ~0, 0x64: ~0, 0x6c: ~0}}


def pack(folder, out):
    """'PACK', files, offset and size of the list, then {name[48], offset, size} and the files: read by nuttx_storage_test.c."""
    rows = json.loads((folder / 'OtaFileInfo.json').read_text(encoding='utf-8-sig'))
    files = [(row['Name'], (folder / row['Name']).read_bytes()) for row in rows]
    listing = (folder / 'OtaFileInfo.json').read_bytes()
    offset = 16 + 56 * len(files)
    head, body = b'', b''
    for name, data in files:
        head += struct.pack('<48sII', name.encode(), offset + len(body), len(data))
        body += data + bytes(-len(data) % 4)
    out.write_bytes(struct.pack('<4sIII', b'PACK', len(files), offset + len(body), len(listing)) + head + body + listing + b'\0')


def boot(args):
    if args.out.exists():
        sys.exit(f'{args.out} exists')
    args.out.parent.mkdir(parents=True, exist_ok=True)
    script = args.out.parent / (args.out.name + '.resc')
    lines = []
    if args.trace:
        lines += [f'sysbus LogPeripheralAccess sysbus.{name} true' for name in ('nandControl', 'cmu', 'aonCmu', 'iomux')]
    if args.pack:
        packed = args.out.parent / (args.out.name + '.pack')
        pack(args.pack, packed)
        lines.append(f'sysbus LoadBinary @{packed} 0x18800000')
    script.write_text('\n'.join(lines) + '\n')
    command = [sys.executable if not args.phone else args.phone, '-B', EMULATOR / 'scripts/boot-ap.py', args.firmware, '--output', args.out,
               '--milliseconds', args.ms, '--snapshot', '--monitor-script', script]
    if args.state:                      # the emulator takes the whole NOR from the state: put the wanted AP into a copy of it
        state = args.out.parent / (args.out.name + '.state')
        state.mkdir()
        for name in ('bth-nor.bin', 'nand.dat'):
            (state / name).write_bytes((args.state / name).read_bytes())
        nor, ap = bytearray((args.state / 'nor.bin').read_bytes()), (args.firmware / 'nuttx_ap.bin').read_bytes()
        nor[AP:AP + AP_SIZE] = AP_MAGIC + ap[4:] + b'\xff' * (AP_SIZE - len(ap))
        (state / 'nor.bin').write_bytes(nor)
        command += ['--flash-state', state]
    elif (args.firmware / 'nuttx_bth.bin').exists():
        command.append('--resources')
    if args.phone:
        command += ['--phone-python', args.phone]
    if args.offer:
        command += ['--ota-offer', args.offer]
    if args.fonts:
        command += ['--fonts', args.fonts]
    environment = dict(os.environ)
    environment.setdefault('RENODE', str(ROOT.parent / '.local/renode/Renode.app/Contents/MacOS/renode'))
    return subprocess.run([str(a) for a in command], env=environment).returncode


ACCESS = re.compile(r'(nandControl|cmu|aonCmu|iomux): \[cpu: (0x[0-9A-Fa-f]+)\] (Read|Write)\w* '
                    r'(?:from|to) (0x[0-9A-Fa-f]+)[^,]*, (?:returned|value) (0x[0-9A-Fa-f]+)')


def accesses(run):
    """(unit, pc, 'R' or 'W', offset, value) of the flash's registers; repeated reads of one register are one."""
    last, seen = None, 0
    with (run / 'renode.log').open(errors='replace') as log:
        for line in log:
            match = ACCESS.search(line)
            if not match:
                continue
            unit, pc, what, offset, value = match.groups()
            offset, value = int(offset, 16), int(value, 16)
            seen += unit == 'nandControl'
            if unit in SHARED:
                bits = SHARED[unit].get(offset)
                if bits is None or (what == 'Write' and not value & bits):
                    continue
            entry = (unit, what[0], offset, value)
            if what == 'Read' and entry == last:
                continue
            last = entry
            yield unit, int(pc, 16), what[0], offset, value
    if not seen:
        sys.exit(f'{run}/renode.log: no access to the NAND controller. Was it a run with --trace?')


def operations(run):
    """Split at every command that is sent: [(opcode, [accesses that led to it and follow it])]."""
    current, waiting = ('start', []), []
    for unit, pc, what, offset, value in accesses(run):
        item = (what, f'{unit}+{offset:03x}' if unit != 'nandControl' else f'{offset:03x}', value, pc)
        if unit == 'nandControl' and what == 'W' and offset == 0:
            yield current
            opcode = value & 0xff
            current = (f'{opcode:02x}', waiting + [item])
            waiting = []
        elif unit == 'nandControl' and what == 'W' and offset in (4, 8) and current[0] not in ('02', '32', '84', '34'):
            waiting.append(item)
        else:
            current[1].append(item)
    yield current


def text(items, values=True):
    out = []
    for what, where, value, _ in items:
        if out and out[-1][0] == (what, where) and where in ('008', '010'):
            out[-1][1] += 1
            continue
        out.append([(what, where), 1, value])
    return ' '.join(f'{what}{where}' + (f'={value:x}' if values and count == 1 else '') + (f'*{count}' if count > 1 else '')
                    for (what, where), count, value in out)


def shape(opcode, items):
    """A form without the page address, so that the same step on another page is the same form."""
    out = []
    for what, where, value, pc in items:
        if where == '000' and what == 'W' and opcode in ('13', '10', 'd8', '02', '32', '84', '34', '6b', '0b', '03'):
            value &= 0xff
        out.append((what, where, value, pc))
    return text(out)


def trace(args):
    for number, (opcode, items) in enumerate(operations(args.run)):
        pcs = sorted({f'{pc:x}' for *_, pc in items})
        print(number, opcode, text(items), '@', ' '.join(pcs[:4]))


def shapes(args):
    tables = []
    for run in (args.run, args.other):
        table = OrderedDict()
        for opcode, items in operations(run):
            table.setdefault(opcode, Counter())[shape(opcode, items)] += 1
        tables.append(table)
    for opcode in sorted({*tables[0], *tables[1]}):
        for name, table in zip((args.run.name, args.other.name), tables):
            for form, count in table.get(opcode, Counter()).most_common(6):
                print(f'{opcode:5} {name:12} {count:6} x {form[:1500]}')
        print()


def load(path):
    raw = Path(path).read_bytes()
    step = 4 + 2176
    return {struct.unpack_from('<I', raw, 4 + i * step)[0]: raw[8 + i * step:4 + (i + 1) * step]
            for i in range(struct.unpack_from('<I', raw)[0])}


def diff(args):
    blank = b'\xff' * 2176
    a, b = load(args.run), load(args.other)
    found = Counter()
    for page in {*a, *b}:
        if a.get(page, blank) != b.get(page, blank):
            found[[name for name, start in PARTS if page >= start][-1]] += 1
    print({name: found.get(name, 0) for name, _ in PARTS})


def glasses(args):
    os.environ['RAYNEO_OTA'] = str(args.run.resolve())
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(ROOT / 'RayNeo-emulator/recovery-run'))
    import start
    start.base(args.other, backup='full')


def damage(args):
    args.other.mkdir()
    for name in ('nor.bin', 'bth-nor.bin'):
        (args.other / name).write_bytes((args.run / name).read_bytes())
    pages = {} if args.part == 'all' else load(args.run / 'nand.dat')
    if args.part != 'all':
        first, noise = dict(PARTS)[args.part], random.Random(1)
        for page in range(first, first + 128):
            pages[page] = noise.randbytes(2048) + b'\xff' * 128
    with (args.other / 'nand.dat').open('wb') as out:
        out.write(struct.pack('<I', len(pages)))
        for page in sorted(pages):
            out.write(struct.pack('<I', page) + pages[page])


def recover(args):
    os.environ['RAYNEO_OTA'] = str(args.package)
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(ROOT / 'RayNeo-emulator/recovery-run'))
    import chain
    import flashimage as fi
    import start
    args.out.mkdir(parents=True)
    state = start.base(args.out / 'state', backup=None)
    (state / 'nand.dat').write_bytes(args.nand.read_bytes())
    nor, bth = bytearray((state / 'nor.bin').read_bytes()), bytearray((state / 'bth-nor.bin').read_bytes())
    whole = bytes(nor), bytes(bth)
    for name, at in fi.INSTALLED.items():               # the whole image: what is there afterwards comes from the NAND
        size = (args.package / name).stat().st_size
        nor[at:at + size] = bytes(size)
    size = (args.package / 'nuttx_bth.bin').stat().st_size
    bth[:size] = bytes(size)
    (state / 'nor.bin').write_bytes(nor)
    (state / 'bth-nor.bin').write_bytes(bth)
    report = chain.boot(chain.state_of(state), args.out / 'boot', bootmode=chain.BOOTMODE_OTA, milliseconds=args.ms)
    print(json.dumps(report))
    after = (args.out / 'boot/out/nor.bin').read_bytes(), (args.out / 'boot/out/bth-nor.bin').read_bytes()
    for row in fi.rows(args.package):
        data = (args.package / row['Name']).read_bytes()
        if row['Name'] in fi.INSTALLED:
            places = [(0, fi.INSTALLED[row['Name']])]
        elif row['Name'] == 'nuttx_bth.bin':
            places = [(1, struct.unpack_from('<I', data, len(data) - 4)[0] - 0x28000000)]
        else:
            places = [(0, int(a, 0) - 0x30000000) if int(a, 0) >= 0x30000000 else (1, int(a, 0) - 0x28000000)
                      for a in row['BurnAddr'].split(',')]
        for chip, at in places:
            found = after[chip][at:at + len(data)]
            print(f"{row['Name']:26} {'NOR' if not chip else 'BTH'}+{at:#08x} installed {found[4:] == data[4:]} head {found[:4].hex()}"
                  f" same as before {found == whole[chip][at:at + len(data)]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(required=True)
    p = commands.add_parser('boot')
    p.add_argument('firmware', type=Path)
    p.add_argument('out', type=lambda v: Path(v).resolve())
    for name in ('--state', '--pack', '--phone', '--offer', '--fonts'):
        p.add_argument(name, type=lambda v: Path(v).absolute())
    p.add_argument('--ms', type=int, default=20000)
    p.add_argument('--trace', action='store_true')
    p.set_defaults(run_it=boot)
    for name, function, two in (('trace', trace, False), ('shapes', shapes, True), ('diff', diff, True)):
        p = commands.add_parser(name)
        p.add_argument('run', type=Path)
        if two:
            p.add_argument('other', type=Path)
        p.set_defaults(run_it=function)
    p = commands.add_parser('glasses')
    p.add_argument('run', type=Path)
    p.add_argument('other', type=Path)
    p.set_defaults(run_it=glasses)
    p = commands.add_parser('damage')
    p.add_argument('run', type=Path)
    p.add_argument('other', type=Path)
    p.add_argument('part', choices=['all', *(name for name, _ in PARTS[:-1])])
    p.set_defaults(run_it=damage)
    p = commands.add_parser('recover')
    for name in ('nand', 'package', 'out'):
        p.add_argument(name, type=lambda v: Path(v).resolve())
    p.add_argument('--ms', type=int, default=60000)
    p.set_defaults(run_it=recover)
    args = parser.parse_args()
    sys.exit(args.run_it(args))


if __name__ == '__main__':
    main()
