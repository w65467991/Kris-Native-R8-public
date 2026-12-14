#!/usr/bin/env python3
"""Which addresses does the radio core's program use? Above all: can it reach a flash chip?

  radio_addresses.py PACKAGE        (stock 1.0.4.12: folder, zip or nuttx_ap.bin; needs capstone)

Follows the program's control flow from its entry point and through every pointer into itself, and collects each constant that an
instruction loads (literal pool, movw / movt, immediates). It prints the ones that lie in memory or registers outside the radio's own
blocks, and fails if one of them lies in a flash window or a flash controller. docs/hw/bt.md, section 2, says what the rest are.

Limits: an address that is calculated from a small base is found by its base only, so the offsets of the five shared bases were read by
hand; an address that the host sends in a vendor command is not in the program."""

from collections import defaultdict
from pathlib import Path
import struct
import sys

from capstone import Cs, CS_ARCH_ARM, CS_MODE_MCLASS, CS_MODE_THUMB
from capstone.arm import ARM_OP_IMM, ARM_OP_MEM, ARM_REG_PC

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'bsp'))
import bt_radio  # noqa: E402

BASE, ENTRY, CODE_END = 0x60400000, 0x60486fbc, 0x6048e000      # behind CODE_END: strings and tables
FLASH = {'BTH flash, uncached': (0x28000000, 0x28400000), 'BTH flash, XIP': (0x2c000000, 0x2c400000),
         'BTH flash, XIP as the BTH core sees it': (0x0c000000, 0x0c400000), 'BTH flash controller': (0x50140000, 0x50150000),
         'AP flash, uncached': (0x30000000, 0x32000000), 'AP flash, XIP': (0x10000000, 0x11000000),
         'AP flash and NAND controllers': (0x40190000, 0x401a0000), 'NAND buffer': (0x34000000, 0x34100000)}
DATA = {0x2814000a: 'four default settings (FCC5), stored at 0x68008d6c as they are', 0x10000000: 'the length of the 28-bit Bluetooth clock', 0x10000011: 'a bit mask, shifted at once',
        0x10c00040: 'a value for the modem register 0x6d040878', 0x34014798: 'the words behind a function, misread as code'}
CONDITIONS = ('eq', 'ne', 'hs', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le')


def constants(program):
    """{constant: [instructions that load it]} and the number of bytes followed"""
    end = BASE + len(program)
    word = lambda at: struct.unpack_from('<I', program, at - BASE)[0] if BASE <= at <= end - 4 else None
    decoder = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS)
    decoder.detail = True
    todo, known, sizes, found = [ENTRY], {ENTRY}, {}, defaultdict(list)

    def add(at):
        if BASE <= at < end and at not in known:
            known.add(at)
            todo.append(at)

    def follow(at):
        low = {}
        while BASE <= at < end and at not in sizes:
            step = next(decoder.disasm(program[at - BASE:at - BASE + 4], at), None)
            if step is None:                            # Armv8.1-M instructions capstone does not know: they load no constants
                sizes[at] = 4 if program[at + 1 - BASE] >> 3 in (0x1d, 0x1e, 0x1f) else 2
                at += sizes[at]
                continue
            sizes[at], name, ops = step.size, step.mnemonic.split('.')[0], step.operands
            if name == 'ldr' and len(ops) > 1 and ops[1].type == ARM_OP_MEM and ops[1].mem.base == ARM_REG_PC:
                value = word((at + 4 & ~3) + ops[1].mem.disp)
                if value is not None:
                    found[value].append(at)
                    if value & 1: add(value & ~1)
            elif name in ('mov', 'movw') and len(ops) > 1 and ops[1].type == ARM_OP_IMM:
                low[ops[0].reg] = ops[1].imm & 0xffff
                if ops[1].imm & 0xffff0000: found[ops[1].imm & 0xffffffff].append(at)
            elif name == 'movt':
                found[ops[1].imm << 16 | low.get(ops[0].reg, 0)].append(at)
            if name in ('tbb', 'tbh'):
                width, table, first, i = 1 if name == 'tbb' else 2, at + 4, end, 0
                while table + i * width < first and i < 256:
                    entry = int.from_bytes(program[table - BASE + i * width:table - BASE + (i + 1) * width], 'little')
                    target = table + 2 * entry
                    if target > table: first = min(first, target)
                    add(target)
                    i += 1
                return
            if name in ('bl', 'blx', 'b', *('b' + c for c in CONDITIONS)) and ops[0].type == ARM_OP_IMM:
                add(ops[0].imm & ~1)
                if name == 'b': return
            elif name in ('cbz', 'cbnz'): add(ops[1].imm)
            elif name == 'bx' or name == 'pop' and 'pc' in step.op_str or name == 'ldr' and ops[0].reg == ARM_REG_PC: return
            at += step.size

    while todo: follow(todo.pop())
    for at in range(BASE, end - 3, 4):                  # tables of function pointers; some of these words are none, which only adds
        value = word(at)
        if value & 1 and value < CODE_END: add(value & ~1)
    while todo: follow(todo.pop())
    return found, sum(sizes.values())


def main():
    if len(sys.argv) != 2: sys.exit(__doc__)
    program = bt_radio.extract(Path(sys.argv[1]))
    found, followed = constants(program)
    real = {value: [at for at in places if at < CODE_END] for value, places in found.items()}
    real = {value: places for value, places in real.items() if places}
    print(f'{followed} of {len(program)} bytes followed, {len(real)} constants')
    for base in sorted(value for value in real if 0x40000000 <= value < 0x60000000 and not value & 0xfff):
        print(f'  shared registers {base:#010x}: loaded at', ' '.join(f'{at:x}' for at in real[base]))
    failed = False
    for name, (low, high) in FLASH.items():
        hits = [value for value in real if low <= value < high]
        bad = [value for value in hits if value not in DATA]
        failed |= bool(bad)
        print(f'  {name} {low:#010x}:', ', '.join(f'{v:#x} at {real[v][0]:x} ({DATA.get(v, "UNEXPLAINED")})' for v in hits) or 'never')
    sys.exit(failed)


if __name__ == '__main__':
    main()
