#!/usr/bin/env python3
"""armv81m.py against Renode's Cortex-M55 and against numbers worked out by hand. One program runs every instruction with many operands, on Unicorn's Cortex-M33
and M7 with armv81m, and in Renode; results and flags have to be the same.

python3 test_armv81m.py                 the numbers by hand, and the run in Unicorn alone (arm-none-eabi-gcc; from pip: unicorn, pyelftools)
python3 test_armv81m.py --renode WORK   the comparison too; WORK is a new folder. RENODE: the program, if it is not in .local."""

import functools
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn import arm_const as arm

import armv81m

RENODE = Path(os.environ.get('RENODE', str(Path(__file__).resolve().parents[3] / '.local/renode/Renode.app/Contents/MacOS/renode')))
OPERANDS, RESULTS, WORDS = 0x20010000, 0x20100000, 14   # r0 to r11, flags, lr

SHIFTS = [text for count in (1, 7, 14, 16, 31, 32) for text in (
    *(f'{name} r0, r1, #{count}' for name in ('lsll', 'lsrl', 'asrl', 'uqshll', 'sqshll', 'urshrl', 'srshrl')),
    *(f'{name} r5, #{count}' for name in ('uqshl', 'sqshl', 'urshr', 'srshr')))] + [
    text for register in ('r2', 'r9') for text in (
        f'lsll r0, r1, {register}', f'asrl r0, r1, {register}', f'uqrshll r0, r1, #64, {register}', f'sqrshrl r0, r1, #64, {register}',
        f'sbfx {register}, {register}, #0, #6; uqrshll r0, r1, #48, {register}', f'sbfx {register}, {register}, #0, #6; sqrshrl r0, r1, #48, {register}', f'uqrshl r5, {register}', f'sqrshr r5, {register}')] + [
    'lsll r10, r11, #3', 'lsrl r6, r3, #9', 'asrl r8, r9, r10', 'uqrshl r10, r8', 'lsrl r4, r11, #32']
SELECTS = [f'{name} r3, r0, r1, {c}' for name in ('csel', 'csinc', 'csinv', 'csneg')
           for c in ('eq', 'ne', 'cs', 'cc', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le')] + [
    'cset r9, hi', 'csetm r9, ge', 'cinc r9, r10, lt', 'cinv r2, r3, eq', 'cneg r2, r3, mi', 'csel r4, zr, r5, gt', 'csinc r4, r5, zr, cs', 'csel lr, r1, lr, ne']
BLOCKS = [                                              # in an IT block, taken and not; the first as the stock has it at 0x101a09d0
    'itte hi; movhi r3, r12; lsrlhi r2, r3, #14; mulls r6, r5, r4; add r7, r2', 'it hi; lsrlhi r2, r3, #14; adds r7, r2, r3', 'ittee hi; lslhi r1, r2, #1; lsllhi r4, r5, r1; '
    'movls r4, r0; movls r5, r1; adcs r6, r4', 'iteet eq; asrleq r0, r1, #5; lsllne r0, r1, #6; addne r2, r0, r1; subeq r2, r0, r1; eors r3, r2', 'itttt lt; lsrllt r0, r1, #1; '
    'asrllt r2, r3, #2; lslllt r4, r5, #3; uqrshlllt r6, r7, #64, r8; sbcs r9, r0',
    'adds r2, #1; lsll r0, r1, #8; adds r2, #1; lsrl r0, r1, #3; adcs r2, r0', 'umull r4, r5, r2, r3; lsrl r4, r5, #14; adds r4, r0; asrl r4, r5, #1']
LOOPS = [
    'and r4, r4, #7; add r4, #1; dls lr, r4; 1: adds r0, r1; eors r1, r2; le lr, 1b', 'and r4, r4, #7; wls lr, r4, 2f; 1: adds r0, r1; lsrl r0, r1, #3; le lr, 1b; 2: adds r5, #1',
    'and r4, r4, #7; add r4, #1; 1: adds r0, r1; subs r4, #1; beq 2f; le 1b; 2: adds r5, #1', 'and r4, r4, #3; wls lr, r4, 2f; 1: cmp r0, r1; csinc r0, r1, r0, hi; lsll r2, r3, #1; le lr, 1b; 2:']
CASES = SHIFTS + SELECTS + BLOCKS + LOOPS
STOPS = ['clrm {r0-r3}', 'vctp.8 r0', 'lctp', 'vmov.i32 q0, #0', 'vldrw.u32 q0, [r3]', 'vstrb.8 q0, [r3], #16', 'vadd.i32 q0, q1, q2', 'vdup.32 q0, r0', 'vmov q0[2], q0[0], r0, r1',
         'vpst; vaddt.i32 q0, q1, q2', 'vmlava.s16 r0, q1, q2', 'vaddv.s32 r0, q1', 'vidup.u32 q0, r0, #1', 'dlstp.8 lr, r4', 'wlstp.8 lr, r4, 1f; nop; 1:', '1: letp lr, 1b', 'vshlc q0, r0, #3',
         'bf 1f, 2f; nop; nop; nop; 1: b.w 2f; nop; 2: nop', 'vrmlalvh.s32 r0, r1, q1, q2', 'vmullb.p8 q0, q1, q2', 'vld20.8 {q0, q1}, [r0]']


@functools.lru_cache(None)
def operands():
    """r0 to r11 and the flags. Values at the edges, shift counts from -128 to 127 with something above them."""
    order, sets = random.Random(1), []
    edges = [0, 1, 2, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xfffffffe, 0x7fff, 0x8000, 0xffff, 0x10000, 0xffff8000, 0x40000000, 0xc0000000]
    counts = [0, 1, 2, 14, 16, 31, 32, 33, 47, 48, 49, 63, 64, 65, 127, 128, 129, 191, 192, 193, 207, 208, 209, 223, 224, 225, 240, 254, 255]
    for i in range(400):
        word = lambda: order.choice(edges) if order.random() < 0.5 else order.getrandbits(order.choice([32, 32, 20, 8]))
        values = [word() for _ in range(12)]
        for k in (2, 8, 9, 10):
            if order.random() < 0.8:
                values[k] = order.choice(counts) | (order.getrandbits(24) << 8 if order.random() < 0.5 else 0)
        sets.append(values + [(i & 31) << 27])
    return sets


def program(cases):
    """For each case a function: registers and flags from r12, the case, registers and flags to the next place behind RESULTS."""
    text = ['.syntax unified', '.thumb', '.cpu cortex-m55', '.global _start, finished', '.section .vectors, "a"', '.word 0x20008000, _start', '.text', '.thumb_func', '_start:',
            'ldr r0, =0xe000ed88; mov r1, #0xf00000; str r1, [r0]; dsb; isb',
            'ldr r10, =table', f'ldr r11, ={RESULTS:#x}', 'cases: ldr r9, [r10], #4; cmp r9, #0; beq done', f'ldr r8, ={OPERANDS:#x}; ldr r7, ={OPERANDS + 52 * len(operands()):#x}',
            'sets: push {r7-r11}; blx r9; pop {r7-r11}; adds r8, #52; add r11, #56; cmp r8, r7; bne sets; b cases', 'done: b finished', '.ltorg', '.align 2', '.thumb_func', 'finished: b finished', '.align 2']
    for i, case in enumerate(cases):
        text += ['.align 2', '.thumb_func', f'case{i}: push {{r11, lr}}; ldr r0, [r8, #48]; msr apsr_nzcvq, r0; mov r12, r8; mov lr, #0x55; ldmia r12, {{r0-r11}}; b.n 9f; 9:',
                 *case.split('; '), f'88: mov r12, sp; ldr r12, [r12]; stmia r12, {{r0-r11}}; mrs r0, apsr; strd r0, lr, [r12, #48]; pop {{r11, pc}}']
    return '\n'.join(text + ['.align 2', 'table:', *(f'.word case{i}' for i in range(len(cases))), '.word 0', ''])


def build(folder, cases):
    (folder / 'program.S').write_text(program(cases))
    subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m55', '-mfloat-abi=hard', '-nostdlib', '-Wl,-Ttext=0x100', '-Wl,--section-start=.vectors=0', folder / 'program.S', '-o', folder / 'program.elf'], check=True)
    (folder / 'operands.bin').write_bytes(b''.join(struct.pack('<13I', *values) for values in operands()))
    with (folder / 'program.elf').open('rb') as file:
        elf = ELFFile(file)
        return [(s['p_paddr'], s.data()) for s in elf.iter_segments() if s['p_type'] == 'PT_LOAD'], {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}


def in_unicorn(folder, cases, model, helper=True):
    segments, names = build(folder, cases)
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
    uc.ctl_set_cpu_model(model)
    uc.mem_map(0, 0x40000)
    uc.mem_map(0x20000000, 0x800000)
    uc.mem_map(0xe0000000, 0x100000)
    for address, data in segments:
        uc.mem_write(address, data)
    uc.mem_write(OPERANDS, (folder / 'operands.bin').read_bytes())
    machine = armv81m.install(uc) if helper else None
    uc.reg_write(arm.UC_ARM_REG_SP, 0x20008000)
    uc.emu_start(names['_start'] | 1, names['finished'] & ~1)
    return bytes(uc.mem_read(RESULTS, 4 * WORDS * len(cases) * len(operands()))), machine


def in_renode(work, cases):
    work.mkdir(parents=True)
    build(work, cases)
    (work / 'board.repl').write_text('''cpu: CPU.CortexM @ sysbus
    cpuType: "cortex-m55"
    nvic: nvic
nvic: IRQControllers.NVIC @ sysbus 0xE000E000
    IRQ -> cpu@0
code: Memory.MappedMemory @ sysbus 0x0
    size: 0x40000
ram: Memory.MappedMemory @ sysbus 0x20000000
    size: 0x800000
''')
    size = 4 * WORDS * len(cases) * len(operands())
    (work / 'save.py').write_text(f'''import System
def mc_save():
    System.IO.File.WriteAllBytes('{work}/results.bin', monitor.Machine['sysbus'].ReadBytes({RESULTS:#x}, {size}))
''')
    (work / 'run.resc').write_text('''include @save.py
mach create "m55"
machine LoadPlatformDescription @board.repl
sysbus LoadELF @program.elf
sysbus LoadBinary @operands.bin 0x20010000
cpu PerformanceInMips 100
emulation RunFor "0.2"
cpu PC
save
''')
    with (work / 'renode.log').open('w') as log:
        subprocess.run([str(RENODE), '--disable-gui', '--console', '--plain', '-e', 'include @run.resc; quit'], cwd=work, stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, timeout=170)
    return (work / 'results.bin').read_bytes()


def words(data, case, i):
    return struct.unpack_from(f'<{WORDS}I', data, 4 * WORDS * (case * len(operands()) + i))


def differences(one, two):
    """{case: [(operands, result one, result two), ...]}"""
    sets, found = operands(), {}
    for c, text in enumerate(CASES):
        for i, values in enumerate(sets):
            a, b = words(one, c, i), words(two, c, i)
            if a != b:
                found.setdefault(text, []).append((values, a, b))
    return found


class ByHand(unittest.TestCase):
    """One instruction with numbers worked out from its description."""

    def check(self, text, before, after, saturated=False):
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / 'one.S'
            source.write_text(f'.syntax unified\n.thumb\n{text}\n')
            subprocess.run(['arm-none-eabi-gcc', '-c', '-mcpu=cortex-m55', source, '-o', f'{source}.o'], check=True)
            with open(f'{source}.o', 'rb') as file:
                first, second = struct.unpack_from('<HH', ELFFile(file).get_section_by_name('.text').data())
        self.assertTrue(armv81m.is_shift(first, second))
        results, full = armv81m.shift(first, second, lambda i: before.get(i, 0xdeadbeef))
        self.assertEqual(({register: value & 0xffffffff for register, value in results}, full), (after, saturated), text)

    def test_plain(self):
        self.check('lsll r0, r1, #4', {0: 0x89abcdef, 1: 0x01234567}, {0: 0x9abcdef0, 1: 0x12345678})
        self.check('lsll r0, r1, #32', {0: 0x89abcdef, 1: 0x01234567}, {0: 0, 1: 0x89abcdef})
        self.check('lsrl r2, r3, #16', {2: 0x89abcdef, 3: 0x81234567}, {2: 0x456789ab, 3: 0x8123})
        self.check('asrl r2, r3, #16', {2: 0x89abcdef, 3: 0x81234567}, {2: 0x456789ab, 3: 0xffff8123})
        self.check('asrl r2, r3, #32', {2: 0x89abcdef, 3: 0x81234567}, {2: 0x81234567, 3: 0xffffffff})
        self.check('lsll r0, r1, r9', {0: 0x89abcdef, 1: 0x01234567, 9: 0x1204}, {0: 0x9abcdef0, 1: 0x12345678})
        self.check('lsll r0, r1, r9', {0: 0x89abcdef, 1: 0x81234567, 9: 0xf0}, {0: 0x456789ab, 1: 0x8123})                     # by -16, no sign
        self.check('asrl r0, r1, r9', {0: 0x89abcdef, 1: 0x81234567, 9: 16}, {0: 0x456789ab, 1: 0xffff8123})
        self.check('asrl r0, r1, r9', {0: 0x89abcdef, 1: 0x01234567, 9: 0xfc}, {0: 0x9abcdef0, 1: 0x12345678})

    def test_rounding_and_saturating(self):
        self.check('uqshll r0, r1, #4', {0: 1, 1: 0x0fffffff}, {0: 0x10, 1: 0xfffffff0})
        self.check('uqshll r0, r1, #4', {0: 1, 1: 0x10000000}, {0: 0xffffffff, 1: 0xffffffff}, True)
        self.check('sqshll r0, r1, #4', {0: 0, 1: 0xf7ffffff}, {0: 0, 1: 0x80000000}, True)
        self.check('sqshll r0, r1, #4', {0: 0, 1: 0xf8000000}, {0: 0, 1: 0x80000000})
        self.check('urshrl r0, r1, #4', {0: 8, 1: 0x10}, {0: 1, 1: 1})
        self.check('srshrl r0, r1, #4', {0: 0xfffffff8, 1: 0xffffffff}, {0: 0, 1: 0})                                          # -8 / 16 = -0.5, rounded up
        self.check('srshrl r0, r1, #4', {0: 0xfffffff7, 1: 0xffffffff}, {0: 0xffffffff, 1: 0xffffffff})
        self.check('uqrshll r0, r1, #48, r2', {0: 0, 1: 1, 2: 16}, {0: 0xffffffff, 1: 0xffff}, True)
        self.check('uqrshll r0, r1, #48, r2', {0: 0, 1: 1, 2: 15}, {0: 0, 1: 0x8000})
        self.check('sqrshrl r0, r1, #48, r2', {0: 0, 1: 0xffff8000, 2: 0xff}, {0: 0, 1: 0xffff8000}, True)
        self.check('sqrshrl r0, r1, #64, r2', {0: 24, 1: 0, 2: 4}, {0: 2, 1: 0})
        self.check('uqshl r5, #4', {5: 0x10000000}, {5: 0xffffffff}, True)
        self.check('sqshl r5, #4', {5: 0x08000000}, {5: 0x7fffffff}, True)
        self.check('urshr r5, #32', {5: 0x80000000}, {5: 1})
        self.check('srshr r5, #32', {5: 0x80000000}, {5: 0})
        self.check('uqrshl r5, r2', {5: 3, 2: 0xff}, {5: 2})
        self.check('sqrshr r5, r2', {5: 0x40000000, 2: 0xff}, {5: 0x7fffffff}, True)


class InUnicorn(unittest.TestCase):
    def test_all_run(self):
        with tempfile.TemporaryDirectory() as folder:
            results = [in_unicorn(Path(folder), CASES, model) for model in (arm.UC_CPU_ARM_CORTEX_M33, arm.UC_CPU_ARM_CORTEX_M7)]
        self.assertEqual(results[0][0], results[1][0])
        self.assertTrue(results[0][1].ran)
        self.assertEqual(armv81m.left(results[0][1].met), [])

    def test_without_it(self):
        """The reason for all this: the model says nothing and is wrong. If this fails, Unicorn has learned them."""
        with tempfile.TemporaryDirectory() as folder:
            wrong, right = (in_unicorn(Path(folder), ['lsrl r2, r3, #16'], arm.UC_CPU_ARM_CORTEX_M33, helper)[0] for helper in (False, True))
        self.assertNotEqual(wrong, right)

    def test_stops(self):
        for text in STOPS:
            for model in (arm.UC_CPU_ARM_CORTEX_M33, arm.UC_CPU_ARM_CORTEX_M7):
                with tempfile.TemporaryDirectory() as folder, self.subTest(text), self.assertRaises(armv81m.Unknown) as error:
                    in_unicorn(Path(folder), [text], model)
                self.assertIn(f': {text[3:] if text.startswith("1:") else text}'.split(' ')[1].split('.')[0].rstrip(';'), str(error.exception))


def compare(work):
    theirs = in_renode(work, CASES)
    ours, _ = in_unicorn(work, CASES, arm.UC_CPU_ARM_CORTEX_M33)
    found = differences(ours, theirs)
    print(f'{len(CASES)} cases, {len(operands())} sets of operands each: {len(CASES) - len(found)} cases equal in all registers and flags')
    for text, rows in found.items():
        print(f'  {text}: {len(rows)} sets differ')
        for values, a, b in rows[:3]:
            print('    operands', *(f'{v:x}' for v in values), '\n    armv81m ', *(f'{v:x}' for v in a), '\n    Renode  ', *(f'{v:x}' for v in b))
    return not found


if __name__ == '__main__':
    if sys.argv[1:2] == ['--renode']:
        place = Path(sys.argv[2]).resolve()
        del sys.argv[1:3]
        sys.exit(0 if compare(place) and unittest.main(exit=False).result.wasSuccessful() else 1)
    unittest.main()
