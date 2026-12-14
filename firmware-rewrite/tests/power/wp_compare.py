#!/usr/bin/env python3
"""The gauge's write protection in bsp/charge.c (protect()) against StrixOS 1.0.7.22's own max17335_set_wp 0x10675670, which 1.0.7.15
has as well (docs/hw/stock-1.0.7.22-diff.md, item 3). Both run in Unicorn (tests/display/harness.py with tests/armv81m.py); the
bus is answered in Python by one chip model at the level of register reads and writes: the stock's max17335_read_reg 0x10678034 and
max17335_write_reg_twice 0x10678124, our io_i2c_read and io_i2c_send (two sends of one value are one "written twice").

Compared for every case: the reads and writes in order, the values written, and the result. Allowed difference, by design: the two
off bits of CommStat (0x0300) are written as 0 by ours, kept by the stock. Then ours alone: a gauge that never reads back right is
written to no more. Then deliberately wrong versions of charge.c, each must be found.

usage: wp_compare.py"""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

import harness
from harness import Ours, Stock722

HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'
SET_WP, READ_REG, WRITE_TWICE, MUTEX_HELD, SYSLOG = 0x10675670, 0x10678034, 0x10678124, 0x1086c198, 0x104ff6d4
GAUGE = 0x2f800000                                      # the stock's struct of one gauge: +0x1c address, +0x58 "no protection"
failures, quiet = 0, False


def check(name, good, detail=''):
    global failures
    if not good:
        failures += 1
        if not quiet:
            print(f'  FAIL {name} {detail}')
    return good


class Chip:
    """CommStat (0x61) of one MAX17335, as the datasheet has it: a value written twice in a row is taken. Scripted faults."""

    def __init__(self, word, ignore=0, stuck=False, read_fails=0, write_fails=0):
        self.word, self.ignore, self.stuck, self.read_fails, self.write_fails = word, ignore, stuck, read_fails, write_fails
        self.ops = []

    def read(self, register):
        if self.read_fails:
            self.read_fails -= 1
            self.ops.append(('read fails', register))
            return None
        self.ops.append(('read', register))
        return self.word

    def write_twice(self, register, value):
        if self.write_fails:
            self.write_fails -= 1
            self.ops.append(('write fails', register, value))
            return False
        self.ops.append(('write twice', register, value))
        if self.ignore:
            self.ignore -= 1
        elif not self.stuck:
            self.word = value
        return True


def stock_run(chip, closed):
    m = Stock722(0)                                     # loaded by the image's own copy table (tests/display/harness.py)
    m.uc.mem_write(GAUGE, bytes(0x60))
    m.uc.mem_write(GAUGE + 0x1c, bytes([0x36]))
    m.hook(MUTEX_HELD, lambda m: 1)
    m.hook(SYSLOG, lambda m: 0)

    def read(m):                                        # max17335_read_reg(gauge, register, *value)
        value = chip.read(m.r(1))
        if value is None:
            return -5 & 0xffffffff
        m.uc.mem_write(m.r(2), struct.pack('<H', value))
        return 0

    m.hook(READ_REG, read)
    m.hook(WRITE_TWICE, lambda m: 0 if chip.write_twice(m.r(1), m.r(2) & 0xffff) else -5 & 0xffffffff)
    result = m.call(SET_WP, GAUGE, int(closed))
    return result - (1 << 32) if result >= 1 << 31 else result


def ours_run(elf, chip, closed):
    m = Ours(0, elf)
    pending = []

    def read(m):                                        # io_i2c_read(bus, address, register, data, count, flags)
        value = chip.read(m.r(2))
        if value is None:
            return -5 & 0xffffffff
        m.uc.mem_write(m.r(3), struct.pack('<H', value))
        return 0

    def send(m):                                        # io_i2c_send(bus, address, register, data, count)
        register, value = m.r(2), struct.unpack('<H', m.bytes(m.r(3), 2))[0]
        if pending and pending[-1] == (register, value):
            pending.clear()
            return 0 if chip.write_twice(register, value) else -5 & 0xffffffff
        if chip.write_fails:                            # a failing first send: the same as a failing double write
            chip.write_fails -= 1
            chip.ops.append(('write fails', register, value))
            return -5 & 0xffffffff
        pending[:] = [(register, value)]
        return 0

    m.hook('io_i2c_read', read)
    m.hook('io_i2c_send', send)
    m.hook('io_sleep_ms', lambda m: 0)
    m.hook('io_log', lambda m: 0)
    result = m.call('protect_for_test', 0, int(closed))
    return (result - (1 << 32) if result >= 1 << 31 else result), m


CASES = [                                               # CommStat before, closing?, chip faults
    (0x00f9, False, {}), (0x0000, True, {}), (0x00f9, True, {}), (0x0000, False, {}),
    (0x04ff, False, {}), (0x0406, True, {}), (0xfc06, False, {}),
    (0x02f9, False, {}), (0x0300, True, {}),            # the off bits: ours writes them as 0
    (0x00f9, False, {'ignore': 1}), (0x00f9, False, {'ignore': 2}), (0x0000, True, {'ignore': 2}),
    (0x00f9, False, {'stuck': True}), (0x0000, True, {'stuck': True}),
    (0x00f9, False, {'read_fails': 1}), (0x00f9, False, {'read_fails': 3}),
    (0x00f9, True, {'write_fails': 1}), (0x00f9, False, {'write_fails': 3}),
]


def compare(elf, silent=False):
    global failures, quiet
    failures, quiet = 0, silent
    for word, closed, faults in CASES:
        theirs, mine = Chip(word, **faults), Chip(word, **faults)
        a = stock_run(theirs, closed)
        b, machine = ours_run(elf, mine, closed)
        name = f'{word:04x} {"close" if closed else "open"} {faults or ""}'
        expected = [op if op[0] != 'write twice' else (op[0], op[1], op[2] & ~0x300) for op in theirs.ops]
        good = check(f'{name}: the same reads and writes', mine.ops == expected, f'\n    stock {theirs.ops}\n    ours  {mine.ops}') if not silent \
            else check(name, mine.ops == expected)
        check(f'{name}: the same result', (a == 0) == (b == 0) and (a >= 0 or a == b), f'stock {a}, ours {b}')
        if good and not silent:
            print(f'{name:40} {len(mine.ops):2} accesses as 1.0.7.22, result {b}')
    # ours alone: after three wrong read-backs nothing more is written to that gauge
    chip = Chip(0x00f9, stuck=True)
    _, machine = ours_run(elf, chip, False)
    count = len(chip.ops)
    result = machine.call('protect_for_test', 0, 1)
    check('a gauge whose protection never reads back right is not even asked again', len(chip.ops) == count and result != 0,
          chip.ops[count:])
    return failures


WRONG = (
    ('the protection mask', '    PROTECTION = 0x00f9,', '    PROTECTION = 0x00ff,'),
    ('two tries', '    TRIES = 3,', '    TRIES = 2,'),
    ('no read-back', '        if (!error && (back & PROTECTION) == wanted) {', '        if (!error) {'),
    ('written once', '''            if (!error)
                error = gauge_write(cell, REG_LOCK, value);
        }''', '''        }'''),
    ('constants as before', '            uint16_t value = (uint16_t)((now & ~(PROTECTION | OFF_BITS)) | wanted);', '            uint16_t value = wanted;'),
    ('the off bits kept', '(now & ~(PROTECTION | OFF_BITS))', '(now & ~PROTECTION)'),
    ('a broken gauge tried again', '\n    if (locked_out >> cell & 1)\n        return -EIO;\n\n    for (unsigned attempt', '\n    for (unsigned attempt'),
)


def build(folder, source, strict=True):
    (folder / 'charge.c').write_text(source)
    (folder / 'charge.h').write_text((BSP / 'charge.h').read_text())
    elf = folder / 'wp.elf'
    subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m7', '-mfloat-abi=hard', '-mfpu=fpv5-d16', '-mthumb', '-std=gnu11', '-O2', '-ffreestanding',
                    '-fno-builtin', '-nostdlib', '-Wall', '-Wextra', *(['-Werror'] if strict else []), '-DBSP_TEST', '-DPOWER_OFF=1',
                    '-DBOOT_ALLOW_CONFIRM=1', f'-I{folder}', f'-I{BSP}', f'-I{HERE / "shim"}', '-T', HERE.parent / 'display/target.ld',
                    HERE / 'target_wp.c', folder / 'charge.c', '-lgcc', '-o', elf], check=True, capture_output=not strict)
    return elf


def main():
    source = (BSP / 'charge.c').read_text()
    with tempfile.TemporaryDirectory() as directory:
        if compare(build(Path(directory), source)):
            print(f'FAIL: {failures}')
            return 1
        print(f'PASS: the write protection as 1.0.7.22 sets it, {len(CASES)} cases, reads and writes in order; a locked-out gauge stays alone')
        missed = []
        for name, before, after in WRONG:
            if source.count(before) != 1:
                missed.append(f'{name}: the text to change is not there once')
                continue
            try:
                found = compare(build(Path(directory), source.replace(before, after), strict=False), silent=True)
            except (RuntimeError, subprocess.CalledProcessError):
                found = True
            if not found:
                missed.append(name)
        print(f'FAIL: wrong versions not found: {missed}' if missed else f'PASS: all {len(WRONG)} wrong versions found')
        return bool(missed)


if __name__ == '__main__':
    sys.exit(1 if main() else 0)
