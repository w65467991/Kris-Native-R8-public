#!/usr/bin/env python3
"""Checks on a linked image, on its bytes and not on the sources:

test_image.py BUILD_DIRECTORY [unittest options]        the --out directory of build_nuttx.py

What an image must not be able to do, because its switch was off in the build (bsp/boot.h), is looked for in what is there: the functions
are missing, the NAND controller is only told commands that read, and the recovery is asked for nowhere. One NOR write is in every image
that cannot confirm itself: the rollback request of boot_guard(). For that the test shows who can reach it, and runs the image's own
start against the model of the chips. Run it on an image with the switches on as well: there the same searches must find these things,
or they are blind.
"""

import bisect
from collections import defaultdict
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import sys
import unittest

from capstone import Cs, CS_ARCH_ARM, CS_MODE_MCLASS, CS_MODE_THUMB, CS_MODE_V8
from capstone.arm import ARM_OP_IMM, ARM_OP_MEM, ARM_OP_REG, ARM_REG_PC, ARM_REG_R0, ARM_REG_R1
from elftools.elf.elffile import ELFFile

from common import OTAV, PEND, RBK, RETURN, ROOT, Machine, arm, pack_ota

BASE, RAM = pack_ota.BASE, (0x20100500, 0x202e0000)
NOR_CONTROLLERS = [(0x40190000, 0x40198000), (0x50140000, 0x50148000)]
WDT, BOOTMODE, CHIP_RESET, VTOR = 0x40082000, 0x40080038, 0x400800c8, 0xe000ed08
NAND_CONTROLLER = (0x40198000, 0x40199000)
CONFIRM = ('boot_confirm',)
INSTALL = ('boot_enter_installer', 'ota_stage_enter_recovery')      # both ask boot_may()
CHARGE, OFF = ('charge_pass',), ('power_off', 'power_pmu_off', 'charge_cut_off')
I2C0 = (0x40006000, 0x40007000)
NAND_CODE = ('storage_program', 'storage_erase')
NAND_READS = {0xff: 'reset', 0x9f: 'read id', 0x0f: 'get feature', 0x1f: 'set feature', 0x13: 'page to cache', 0x6b: 'read cache', 0xb9: 'sleep',
              0xab: 'wake'}
NAND_WRITES = {0x06: 'write enable', 0x32: 'load', 0x10: 'program', 0xd8: 'erase'}


class Names(dict):
    """Name: address. Two files may have a static of the same name; whoever asks for such a name has to know, so that is an error."""

    def __init__(self, pairs):
        self.twice = set()
        for name, address in pairs:
            if self.setdefault(name, address) != address:
                self.twice.add(name)

    def __getitem__(self, name):
        if name in self.twice:
            raise AssertionError(f'{name}: more than one in this image')
        return super().__getitem__(name)


class Image:
    """Functions, mapping symbols, and every constant address the code builds."""

    def __init__(self, folder):
        self.raw = (folder / 'sim-image/nuttx_ap.bin').read_bytes()
        self.profile = pack_ota.check_image(self.raw)
        self.on = pack_ota.switches(self.profile)
        with open(folder / 'ap-nuttx.elf', 'rb') as stream:
            elf = ELFFile(stream)
            self.sections = {s.name: (s['sh_addr'], s['sh_size']) for s in elf.iter_sections() if s['sh_flags'] & 2 and s['sh_size']}
            self.segments = [(p['p_vaddr'], p['p_paddr'], p['p_filesz'], p['p_memsz']) for p in elf.iter_segments('PT_LOAD')]
            table = list(elf.get_section_by_name('.symtab').iter_symbols())
        def plain(name):                                        # nor_rewrite.constprop.0
            return re.sub(r'\.(constprop|isra|part|cold)\b.*', '', name)
        self.symbols = Names((plain(s.name), s['st_value']) for s in table if s.name and s['st_shndx'] != 'SHN_UNDEF' and s.name[0] != '$')
        self.sizes = Names((plain(s.name), s['st_size']) for s in table if s.name and s['st_shndx'] != 'SHN_UNDEF' and s.name[0] != '$')
        self.function_bytes = sum({s['st_value']: s['st_size'] for s in table if s['st_info']['type'] == 'STT_FUNC' and s['st_shndx'] != 'SHN_UNDEF'}.values())
        functions = {s['st_value'] & ~1: plain(s.name) for s in table if s['st_info']['type'] == 'STT_FUNC' and s['st_shndx'] != 'SHN_UNDEF'}
        self.starts, self.names = sorted(functions), functions
        marks = sorted({s['st_value']: s.name[:2] for s in table if s.name[:2] in ('$t', '$d') and s['st_shndx'] != 'SHN_UNDEF'}.items())
        low, size = self.sections['.text']
        self.text = (low, low + size)
        self.itcm = (self.symbols['_sitcm'], self.symbols['_eitcm'])
        self.bulk = [range(self.symbols.get('bt_radio_program', 0), self.symbols.get('bt_radio_program_end', 0))]
        for symbol in ('dsp_up_library', 'dsp_wakeup_library'):
            if symbol in self.symbols:
                at = self.symbols[symbol]
                self.bulk.append(range(at, at + self.sizes[symbol]))
        for symbol, name in (('kris_text_font', 'text'), ('kris_digit_font', 'digits'), ('kris_tile_icons', 'icons')):
            content, at = (ROOT / f'nuttx/kris_assets/{name}.bin').read_bytes(), self.symbols[symbol]
            assert self.raw[at - BASE:at - BASE + len(content)] == content, name
            self.bulk.append(range(at, at + len(content)))      # pictures of letters: any word may be in there
        self.areas = [(self.sections['.rayneo_header'][0], self.text[1]), self.itcm]
        self.code = []                                          # where it runs
        for low, high in self.areas:
            for (start, kind), (end, _) in zip(marks, marks[1:] + [(high, '')]):
                if kind == '$t' and low <= start < min(end, high):
                    self.code.append((start, min(end, high)))
        self.objects = sorted((int(at, 16), int(at, 16) + int(size, 16), Path(re.sub(r'.*\(|\)$', '', name)).stem) for at, size, name in re.findall(
            r'^ \.\S+\s+0x([0-9a-f]+)\s+0x([0-9a-f]+) (\S+)$', (folder / 'ap-nuttx.map').read_text(), re.M) if int(size, 16))
        self.touched = defaultdict(set)                         # address of a load or store: entries of the functions
        self.values, self.stores, self.branches, self.plain = defaultdict(set), defaultdict(set), [], defaultdict(list)
        self.holders = defaultdict(set)                         # as `values`, with entries instead of names: two files may use a name
        self.calls, self.stored = defaultdict(list), defaultdict(list)      # entry: [(caller's entry, r0, r1)]; address: [(entry, value)]. None = not certain
        self.scan()

    def entry(self, address):
        return self.starts[bisect.bisect_right(self.starts, address) - 1]

    def object(self, address):
        """Name of the source file this came from, by the linker's map."""
        at = bisect.bisect_right(self.objects, (address, 1 << 32, '')) - 1
        return self.objects[at][2] if at >= 0 and address < self.objects[at][1] else None

    def function(self, address):
        return self.names[self.entry(address)]

    def offset(self, address):
        """In the file; the ITCM code lies in flash until the start copies it."""
        return address - BASE if not self.itcm[0] <= address < self.itcm[1] else self.symbols['_itcm_load'] - BASE + address - self.itcm[0]

    def users(self, name):
        """Functions that branch to this one or hold its address; a word outside code is named by its place."""
        at = self.symbols[name] & ~1
        here = {self.function(source) for source, target in self.branches if target & ~1 == at} | self.values.get(at | 1, set())
        own = {self.offset(a) for a in self.literals.get(at | 1, ())} | {a - BASE for part in self.bulk for a in part[::4]}
        here |= {hex(BASE + o) for o in self.words() if struct.unpack_from('<I', self.raw, o)[0] == at | 1 and o not in own}
        return here - {name}

    def word(self, address):
        offset = self.offset(address)
        return struct.unpack_from('<I', self.raw, offset)[0] if 0 <= offset <= len(self.raw) - 4 else None

    def words(self):
        """Offsets of the words of the image that are not code."""
        code = sorted((self.offset(start), self.offset(start) + end - start) for start, end in self.code)
        starts = [start for start, _ in code]
        for at in range(0, len(self.raw) - 3, 4):
            i = bisect.bisect_right(starts, at) - 1
            if i < 0 or code[i][1] <= at:
                yield at

    def scan(self):
        """`known`: what a register holds if no jump came in between; finds addresses. `sure`: registers where none can have come."""
        machine = Cs(CS_ARCH_ARM, CS_MODE_THUMB | CS_MODE_MCLASS | CS_MODE_V8)
        machine.detail = machine.skipdata = True
        self.literals = defaultdict(set)                        # value: addresses it is loaded from
        code = [list(machine.disasm(self.raw[self.offset(start):self.offset(start) + end - start], start)) for start, end in self.code]
        self.count = sum(map(len, code))
        labels = {i.operands[-1].imm for part in code for i in part if i.id and i.mnemonic[0] in 'bc' and i.operands and
                  i.operands[-1].type == ARM_OP_IMM and i.mnemonic.split('.')[0] not in ('bl', 'bic', 'bics', 'bfc', 'bfi', 'cmp', 'cmn')}
        tables = False                                          # a jump table in this function: its labels are not in `labels`
        for part in code:
            known, sure = {}, set()
            for i in part:
                if i.address in self.names:
                    known, sure, tables = {}, set(), False
                if i.id == 0:
                    known, sure = {}, set()
                    continue
                tables |= i.mnemonic.startswith('tb')
                if i.address in labels or tables:
                    sure.clear()
                self.step(i, known, sure)
                if i.mnemonic.split('.')[0] in ('b', 'bx', 'udf'):
                    sure.clear()

    def step(self, i, known, sure):
        name, ops, result, certain = i.mnemonic.split('.')[0], i.operands, None, False
        where = self.function(i.address)
        memory = next((o for o in ops if o.type == ARM_OP_MEM), None)
        if name in ('wfi', 'wfe', 'cpsid', 'cpsie', 'msr', 'mcr', 'udf', 'bkpt', 'svc') or name.startswith('cps'):
            self.plain[name].append((i.address, where, i.op_str))
        if name in ('b', 'bl') or (name[0] == 'b' and len(ops) == 1 and ops[0].type == ARM_OP_IMM):
            self.branches.append((i.address, ops[0].imm))
            if ops[0].imm & ~1 in self.names:
                self.calls[ops[0].imm & ~1].append((self.entry(i.address), *(known[r] if r in sure else None for r in (ARM_REG_R0, ARM_REG_R1))))
        if memory is not None and memory.mem.index == 0:
            if memory.mem.base == ARM_REG_PC:
                address = (i.address + 4 & ~3) + memory.mem.disp
                if name == 'ldr':
                    result, certain = self.word(address), True
                    self.literals[result].add(address)
            elif memory.mem.base in known:
                address = known[memory.mem.base] + memory.mem.disp & 0xffffffff
                self.values[address].add(where)
                self.holders[address].add(self.entry(i.address))
                self.touched[address].add(self.entry(i.address))
                if name.startswith('st'):
                    self.stores[address].add(where)
                    self.stored[address].append((self.entry(i.address), known[ops[0].reg] if ops[0].reg in sure else None))
        elif name in ('movw', 'mov', 'movs') and len(ops) == 2 and ops[1].type == ARM_OP_IMM:
            result, certain = ops[1].imm & 0xffffffff, True
        elif name in ('mov', 'movs') and len(ops) == 2 and ops[1].type == ARM_OP_REG:
            result, certain = known.get(ops[1].reg), ops[1].reg in sure
        elif name == 'movt' and ops[0].reg in known:
            result, certain = known[ops[0].reg] & 0xffff | ops[1].imm << 16, ops[0].reg in sure
        elif name in ('add', 'adds', 'addw', 'sub', 'subs', 'subw', 'orr') and ops[-1].type == ARM_OP_IMM:
            source = known.get(ops[-2].reg if len(ops) == 3 else ops[0].reg)
            certain = (ops[-2].reg if len(ops) == 3 else ops[0].reg) in sure
            if source is not None:
                result = source - ops[-1].imm if name[0] == 's' else source | ops[-1].imm if name == 'orr' else source + ops[-1].imm
                result &= 0xffffffff
        for register in i.regs_access()[1]:
            known.pop(register, None)
            sure.discard(register)
        if result is not None and ops[0].type == ARM_OP_REG:
            known[ops[0].reg] = result
            self.values[result].add(where)
            self.holders[result].add(self.entry(i.address))
            if certain:
                sure.add(ops[0].reg)
        if name in ('bl', 'blx'):                               # what a call leaves in the scratch registers is not known
            for register in [r for r in known if i.reg_name(r) in ('r0', 'r1', 'r2', 'r3', 'r12', 'lr')]:
                known.pop(register)
                sure.discard(register)


def found(table, low, high):
    return {hex(a): sorted(w) for a, w in table.items() if low <= a < high}


class Everywhere(unittest.TestCase):
    def test_dsp_trial_refuses_confirm(self):
        result = subprocess.run([sys.executable, '-B', ROOT / 'build_nuttx.py', '--dsp', '--dsp-trial',
                                 '--lens-revision', '107', '--confirm'], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 2)
        self.assertIn('--dsp-trial cannot be used with --confirm', result.stderr)

    def test_dsp_bank_scope(self):
        trial = b'\nDSP_TRIAL=1\n' in image.raw
        for address in (0x40080090, 0x40080094):
            touched = {image.names[entry] for entry in image.touched[address] if image.object(entry) == 'dsp'}
            stores = {image.names[entry] for entry, _ in image.stored[address] if image.object(entry) == 'dsp'}
            self.assertEqual(touched, {'trial_words_b', 'trial_banks24'} if trial else set())
            self.assertEqual(stores, {'trial_banks24'} if trial else set())

    def test_mpu_and_dsp_windows(self):
        table = image.symbols['regions']
        entries = sorted(struct.unpack_from('<IIBB', image.raw, image.offset(table) + offset)
                         for offset in range(0, image.sizes['regions'], 12))
        self.assertLessEqual(len(entries), 16)
        for first, last, _, _ in entries:
            self.assertEqual(first % 32, 0)
            self.assertEqual(last % 32, 31)
            self.assertLess(first, last)
        for (_, last, _, _), (first, _, _, _) in zip(entries, entries[1:]):
            self.assertLess(last, first)
        dsp = image.profile.get('DSP')
        dsp_trial = image.profile.get('DSP_TRIAL')
        common = {'dsp_stop', 'dsp_link_start', 'smf_prepare', 'rptun_initialize', 'audio_codec_dsp_start',
                  'audio_dsp_stage', 'dsp_licence_answer', 'dsp_up_mode', 'smf_pool', 'dsp_wakeup_library', 'dsp_up_library'}
        service = {'dsp_ladder', 'dsp_start', 'audio_dsp_qualify', 'audio_dsp_tick', 'rayneo_audio_probe'}
        # From image 215 the trial's serve step hands the HiFi4's packets to the phone's stream, so the stream's two
        # entries are in the trial image too; the service that starts the DSP by itself stays out of it.
        stream = {'audio_start_opus', 'audio_read_opus'}
        on_request = {'dsp_trial_queue', 'dsp_trial_run', 'dsp_trial_status', 'audio_dsp_capture_trial',
                      'audio_dsp_serve_trial', 'dsp_trial_serving', 'rayneo_audio_trial_forward'}
        self.assertEqual(common & image.symbols.keys(), common if dsp else set())
        self.assertEqual(stream & image.symbols.keys(), stream if dsp else set())
        self.assertEqual(service & image.symbols.keys(), service if dsp and not dsp_trial else set())
        self.assertEqual(on_request & image.symbols.keys(), on_request if dsp_trial else set())
        if dsp_trial:
            self.assertEqual((dsp, dsp_trial), ('1', '1'))
            self.assertNotIn('BTH', image.profile)
            self.assertEqual(image.users('dsp_trial_run'), {'audio_thread'})
        self.assertEqual('audio_dsp_trial' in image.symbols, bool(dsp and not dsp_trial))
        if not dsp:
            self.assertNotIn('DSP_HOLD', image.profile)
            return
        self.assertEqual(dsp, '1')
        self.assertIn(int(image.profile['DSP_HOLD']), range(-1, 2147484))
        self.assertEqual(image.on, set())
        for first, end, attr, access in (
            (0x00880000, 0x00900000, 1, 5), (0x20880000, 0x20900000, 1, 1),
            (0x20a80000, 0x20b00000, 1, 1),
            (0x20afffa0, 0x20afffa8, 1, 1), (0x23c00000, 0x23c00330, 1, 1),
            (0x23c1d000, 0x23c1e000, 1, 1),
            (0x1b600000, 0x1b700000, 0, 1), (0x3b600000, 0x3b700000, 1, 1),
            (0x1bc00000, 0x1c000000, 0, 1), (0x3bc00000, 0x3c000000, 1, 1),
            (0x30e10000, 0x31210000, 1, 5),
        ):
            self.assertEqual([(a, p) for lo, hi, a, p in entries if lo <= first < end <= hi + 1],
                             [(attr, access)], hex(first))
        for vaddr, _, _, memsz in image.segments:
            if 0x18000000 <= vaddr < 0x1c000000:
                self.assertLessEqual(vaddr + memsz, 0x1b5fffe0)
        self.assertLessEqual(image.symbols['own_block'] + 0x10000, 0x1b5fffe0)

    def test_bth_windows(self):
        table = image.symbols['regions']
        entries = [struct.unpack_from('<IIBB', image.raw, image.offset(table) + offset)
                   for offset in range(0, image.sizes['regions'], 12)]
        for region in ((0x28000000, 0x2fffffff, 1, 5), (0x50140000, 0x50147fff, 2, 5)):
            with self.subTest(base=hex(region[0])):
                self.assertIn(region, entries)
        bth = image.profile.get('BTH') == '1'
        self.assertEqual('boot_bth_nor_open' in image.symbols, bth)
        for endpoint in (b'NECK_MONITOR_RPMSG_EPT_NAME', b'"rayneo-rpmsg-ept"', b'"rn-sns-ap2bth-ept"',
                         b'smf_m55c0_m33c0', b'"rn-vadctrl-ap2bth-ept"'):
            self.assertEqual(endpoint + b'\0' in image.raw, bth, endpoint)
        if not bth:
            return
        self.assertEqual(image.profile['DSP'], '1')
        self.assertNotIn('SLEEP', image.profile)
        first, end = 0x23000000, 0x231a0000
        self.assertEqual([(a, p) for lo, hi, a, p in entries if lo <= first < end <= hi + 1], [(1, 1)])
        for vaddr, _, _, memsz in image.segments:
            if memsz:
                self.assertTrue(vaddr + memsz <= first or vaddr >= end, hex(vaddr))
        self.assertLess(image.symbols['own_block'] + 0x10000, first)
        self.assertEqual(found(image.stores, 0x28000000, 0x28400000), {})
        self.assertLessEqual(set().union(*found(image.values, 0x28000000, 0x28400000).values()), {'bth_start', 'checksum'})

    def test_dsp_capture_memory_and_libraries(self):
        # The up library is the one the image names (--dsp-up): 1.0.4.12's, or 1.0.7.22's from D4 on. No other.
        up = {'1.0.4.12': (504388, 'e266726fe055ac6ec6f785a9440e8da7421402f2b4d3d7889039ad9b94e119c2'),
              '1.0.7.22': (513132, '8c375d5681c9e69a27306de614372adfd82ba502c0cb7b535261caa40e52bad9')}
        named = image.profile.get('DSP_UP', '').split()
        version = named[1] if len(named) == 4 else '1.0.4.12'
        self.assertIn(version, up)
        libraries = (
            ('WAKEUP', 'pil_algo_wakeup_dll_nand.dll', '1.0.4.12', 287560,
             'd1594cb8658b228e52c2606d02f1eab696d35a11ed42ddcb725e76a745f5550f'),
            ('UP', 'pil_algo_up_demo_nand.dll', version, *up[version]),
        )
        for label, name, release, size, digest in libraries:
            key = 'DSP_' + label
            if not image.profile.get('DSP'):
                self.assertNotIn(key, image.profile)
                self.assertNotIn(name.encode(), image.raw)
                continue
            symbol = f'dsp_{label.lower()}_library'
            start = image.offset(image.symbols[symbol])
            self.assertEqual(image.sizes[symbol], size)
            self.assertEqual(image.profile[key], f'{name} {release} {size} {digest[:8]}')
            self.assertEqual(hashlib.sha256(image.raw[start:start + size]).hexdigest(), digest)

        if image.profile.get('DSP'):
            ranges = []
            psram, length = image.sections['.psram']
            for name, size in (('smf_pool', 0x5000), ('dsp_up_mode', 1)):
                addr = image.symbols[name]
                self.assertEqual(image.sizes[name], size)
                self.assertEqual(addr % 64, 0)
                self.assertTrue(psram <= addr < addr + size <= psram + length <= 0x1b5fffe0)
                self.assertTrue(any(v <= addr and addr + size <= v + mem and not files
                                    for v, _, files, mem in image.segments))
                self.assertTrue(0x38000000 <= addr + 0x20000000 < addr + 0x20000000 + size <= 0x3b5fffe0)
                ranges.append((addr, addr + size))
            ranges.sort()
            self.assertLessEqual(ranges[0][1], ranges[1][0])

    def test_sections(self):
        for vaddr, paddr, filesz, memsz in image.segments:
            if filesz:
                self.assertTrue(BASE <= paddr and paddr + filesz <= BASE + pack_ota.PARTITION, hex(paddr))
            allowed = [(BASE, BASE + pack_ota.PARTITION), RAM, (0x1a100000, 0x1b600000), (0x100000, 0x200000)]
            self.assertTrue(any(low <= vaddr and vaddr + memsz <= high for low, high in allowed) or not memsz, hex(vaddr))
        self.assertGreater(RAM[1] - image.symbols['_boot_stack_top'], 0x40000)
        self.assertGreater(sum(end - start for start, end in image.code), image.function_bytes * 0.9)      # the searches below saw the code

    def test_first_instructions(self):
        """Run from the second stage's jump: the watchdog after at most 15 instructions, then our vectors, no memory before."""
        machine = Machine()
        machine.load(image.raw)
        machine.watch_memory()
        machine.uc.reg_write(arm.UC_ARM_REG_SP, 0x202fffe0)
        machine.uc.emu_start(BASE + 0x11, 0, count=24)
        self.assertEqual([(a.address, a.value) for a in machine.log if a.kind == 'w'][:7],
                         [(0x40000194, 0xc), (WDT + 0xc00, 0x1acce551), (WDT, int(image.profile['WATCHDOG'][:-2]) * 16384 // 1000 - 1),
                          (WDT + 12, 1), (WDT + 8, 3), (WDT + 0xc00, 1), (VTOR, image.symbols['_vectors'])])
        self.assertEqual(machine.memory_writes, [])

    def test_vectors(self):
        table = image.symbols['_vectors']
        self.assertEqual(table % 1024, 0)
        entries = [image.word(table + 4 * i) for i in range(136)]
        self.assertEqual(entries[0], image.symbols['_boot_stack_top'])
        self.assertEqual(entries[1] & ~1, BASE + 0x10)
        self.assertTrue(all(e & 1 for e in entries[1:]))
        names = [image.names[e & ~1] for e in entries[1:]]
        self.assertEqual({n for i, n in enumerate(names, 1) if i in (2, 3, 4, 5, 6, 7, 12, 26)}, {'boot_exception'})
        self.assertEqual((names[10], names[13]), ('exception_common', 'exception_common'))
        self.assertEqual({n for i, n in enumerate(names, 1) if i >= 15 and i != 26}, {'exception_direct'})

    def test_branches_stay_inside(self):
        ranges = image.areas
        for at, target in image.branches:
            self.assertTrue(any(low <= target < high for low, high in ranges), f'{at:#x} -> {target:#x}')

    def test_nothing_calls_the_rom_or_a_stock_address(self):
        """No code of the stock is in the image, so no pointer to it may be either."""
        for low, high in ((0x04000000, 0x04080000), (0x10000000, BASE), (BASE + len(image.raw), 0x11000000)):
            there = found(image.values, low + 1, high)
            there.pop('0x10624dd3', None)                       # the compiler's factor for a division by 1000
            for mask in ('0x400001d', '0x400001f'):             # FLASH_BITS of analog.c, 0x0400001f, a mask of the clock word, not a pointer: as it is
                if there.get(mask) == ['look']:                 # (203), or with bit 1 cleared by the compiler (201)
                    del there[mask]
            # The same mask, NOR0's source field in CMU+0x60 (P18 §2), read by sysfreq.c's initialize() to record the flash clock it must
            # keep. Allowed by object, as the DSP's mask below: analog.c's look() and sysfreq.c's initialize(), nobody else.
            nor0 = 0x0400001f
            if hex(nor0) in there:
                self.assertLessEqual(set(there.pop(hex(nor0))), {'look', 'initialize'})
                self.assertLessEqual({image.object(entry) for entry in image.holders[nor0]}, {'analog', 'sysfreq'})
            # hal_cmu_dsp_reset_{clear,set} clock and reset bitmask.
            dsp_mask = 0x10000010
            if image.profile.get('DSP') and hex(dsp_mask) in there:
                stores = {image.names[entry] for reg in (0x40000008, 0x4000000c, 0x4000003c, 0x40000040)
                          for entry, value in image.stored[reg] if value == dsp_mask and image.object(entry) == 'dsp'}
                self.assertTrue(stores)
                self.assertLessEqual(set(there.pop(hex(dsp_mask))),
                                     {'dsp_stop', 'dsp_ladder', 'dsp_start', 'power_up', 'dsp_trial_run', 'stop_reset'})
                self.assertEqual({image.object(entry) for entry in image.holders[dsp_mask]}, {'dsp'})
            self.assertEqual(there, {})

    def test_only_the_boot_code_holds_the_watchdog(self):
        writers = set().union(*found(image.stores, WDT, WDT + 0x1000).values())
        # --sleep-test: boot_sleep_test_watchdog() takes back a first expiry that woke the test sleep, so that the run tells it (bsp/sleep.h)
        test = {'boot_sleep_test_watchdog', 'sleep_deep'} if image.profile.get('SLEEP') == 'DEEP-TEST' else set()
        self.assertTrue(writers and writers <= {'rayneo_ap_start', 'count_from', 'feed', 'boot_stage', 'boot_alive', 'boot_quiet'} | test, writers)
        self.assertEqual(found(image.stores, WDT + 8, WDT + 9), {hex(WDT + 8): ['rayneo_ap_start']})    # nobody else can stop it

    def test_only_the_boot_code_resets_and_moves_the_vectors(self):
        resets = {'boot_reset_chip', 'boot_reset_chip_itcm'}
        for where, value in image.stored[CHIP_RESET]:           # bit 14 is the chip, the others are single blocks
            self.assertEqual(value is None or bool(value & 0x4000), image.names[where] in resets, image.names[where])
        self.assertLessEqual(resets, {image.names[where] for where, _ in image.stored[CHIP_RESET]})
        self.assertEqual(found(image.stores, VTOR, VTOR + 1), {hex(VTOR): ['rayneo_ap_start']})

    def test_only_the_drivers_know_hardware_addresses(self):
        """docs/R8-CONTRACT.md: nothing outside bsp/ touches one. The chip part of the NuttX port is ours as well."""
        drivers = {p.stem for p in (ROOT / 'bsp').iterdir() if p.suffix in ('.c', '.S')} | {'best1700_chip'}
        others = {(hex(a), image.names[e], image.object(e)) for a, entries in image.touched.items() if 0x40000000 <= a < 0x60000000
                  for e in entries if image.object(e) not in drivers}
        self.assertEqual(others, set())
        self.assertGreater(len({image.object(e) for a, entries in image.touched.items() if 0x40000000 <= a < 0x60000000 for e in entries}), 4)

    def test_one_module_has_the_first_i2c_bus(self):
        """Crown, light sensor and both battery gauges: every transfer under the lock of input.c."""
        holders = {image.object(image.symbols[f] & ~1) for names in found(image.values, *I2C0).values() for f in names}
        holders |= {image.object(BASE + at) for at in image.words() if I2C0[0] <= struct.unpack_from('<I', image.raw, at)[0] < I2C0[1]
                    and not any(BASE + at in part for part in image.bulk)}
        self.assertTrue(holders and holders <= {'input', 'i2c'}, holders)

    def test_everything_has_one_owner(self):
        """The table in docs/hw/boot.md section 8 against what the linked code asks for with a number we can see."""
        owner = {}
        for kind, number, names in re.findall(r'^\| (pin|line|device) \| (\S+) \| ([a-z0-9_, ]+) \|', (ROOT.parent / 'docs/hw/boot.md').read_text(), re.M):
            for one in number.split(','):
                key = kind, tuple(int(part, 0) for part in one.split(':'))
                self.assertNotIn(key, owner, 'twice in the table')
                owner[key] = set(names.split(', '))
        claims, where = defaultdict(set), lambda name: image.calls[image.symbols[name] & ~1] if name in image.symbols else []
        for name in ('io_pad', 'io_output', 'io_input', 'io_write', 'io_read', 'io_irq_attach'):
            for caller, pin, _ in where(name):
                if pin is not None:
                    claims['pin', (pin,)].add(image.object(caller))
        pads = [('pads', 0, 6, 'audio'), ('supplies', 0, 3, 'power'), ('low', 0, 4, 'display'),
                ('i2c_bus', 12, 2, 'input'), ('i2c_bus', 44, 2, 'input')]
        if image.profile.get('BTH') != '1':
            pads.append(('i2c_bus', 28, 2, 'input'))
        for symbol, start, size, module in pads:
            if symbol in image.symbols:
                at = image.symbols[symbol] + start
                self.assertEqual(image.object(image.symbols[symbol]), module)
                for pin in image.raw[at - BASE:at - BASE + size]:
                    claims['pin', (pin,)].add(module)
        for caller, line, _ in where('io_nvic_attach'):
            if line is not None:
                claims['line', (line,)].add(image.object(caller))
        for name in ('io_i2c_read', 'io_i2c_write', 'io_i2c_send'):
            for caller, bus, device in where(name):
                if None not in (bus, device):
                    claims['device', (bus, device)].add(image.object(caller))
        self.assertGreater(len(claims), 25)
        for key, modules in claims.items():
            self.assertLessEqual(modules, owner.get(key, set()), (key[0], [hex(n) for n in key[1]]))

    def test_bth_ownership(self):
        if image.profile.get('BTH') != '1':
            self.skipTest('no BTH profile')
        self.assertEqual(image.profile.get('DSP'), '1')
        self.assertNotIn('SLEEP', image.profile)
        self.assertTrue({'motion_init', 'motion_start_hardware', 'motion_read', 'motion_pass'}.isdisjoint(image.symbols))
        at = image.symbols['i2c_bus'] - BASE + 16
        self.assertEqual(image.raw[at:at + 16], bytes(16))
        self.assertFalse(found(image.touched, 0x40007000, 0x40008000))

    def test_the_analog_set_up_needs_no_flash(self):
        """bsp/analog.c runs from ITCM and calls, reads and jumps to nothing outside: while it changes the clocks, NOR and PSRAM may not answer."""
        if image.profile['ANALOG'] == '0':
            self.assertNotIn('analog_boot', image.symbols)
            return
        low, high = image.itcm
        callers = {name for user in image.users('analog_boot') for name in (image.users(user) if 'veneer' in user else {user})}
        self.assertEqual(callers, {'boot_main'})
        mine = {a for a in image.names if image.object(a) == 'analog'}
        code = {a for a in mine if any(start <= a < end for start, end in image.code)}
        self.assertTrue(code and all(low <= a < high for a in code), [image.names[a] for a in code if not low <= a < high])
        for source, target in image.branches:
            if image.entry(source) in code:
                self.assertTrue(low <= target < high and image.object(image.entry(target)) == 'analog', (image.function(source), hex(target)))
        for value, holders in image.holders.items():            # flash_sum() reads the image's first 2 KB, to see whether NOR still answers right
            if ~value >> 16 & 0xffff == 0xcafe:                 # a mask that keeps the key out of the power domains' registers (0x40085xxx): ~0xCAFE0008 = 0x3501FFF7
                continue
            if (0x10000000 <= value < 0x18000000 or 0x30000000 <= value < 0x38000000) and not 0x30190000 <= value <= 0x30190800:
                self.assertFalse(holders & code, hex(value))

    def test_nothing_masks_faults_sleeps_or_moves_the_tcm(self):
        # SCR: no deep sleep, but in an image whose text says SLEEP=DEEP (build_nuttx.py --deep-sleep): there the stock's mode 1 in
        # bsp/sleep.c, from ITCM, sets SLEEPDEEP for its one WFI and clears it again (tests/power/sleep_compare.py)
        deep = image.profile.get('SLEEP', '').startswith('DEEP')
        sleeping = {'up_idle', 'asleep'} if deep else {'up_idle'}
        self.assertLessEqual({x[1] for x in image.plain['wfi'] + image.plain['wfe']}, sleeping)
        self.assertIn('up_idle', [x[1] for x in image.plain['wfi']])
        self.assertLessEqual({image.names[e] for e in image.touched[0xe000ed10]}, sleeping | {'boot_main'})
        self.assertEqual({value for e, value in image.stored[0xe000ed10] if image.names[e] == 'up_idle'}, {0})
        self.assertLessEqual({value for e, value in image.stored[0xe000ed10] if image.names[e] == 'asleep'}, {0, 4} if deep else set())
        # faults of their own, switched on by the first instructions and never off again: else a fault in the fault handler locks the core up
        self.assertEqual([(image.names[e], value) for e, value in image.stored[0xe000ed24]], [('rayneo_ap_start', 0x70000)])
        self.assertEqual([(image.names[e], value) for e, value in image.stored[0xe000ed18]], [('rayneo_ap_start', 0)])
        # answers() in bsp/audio.c asks one register of a block that may have no power, and puts FAULTMASK back
        self.assertLessEqual({x[1] for x in image.plain['msr'] if 'faultmask' in x[2]}, {'answers'})
        self.assertLessEqual({x[1] for x in image.plain['cpsid'] if 'f' in x[2]}, {'answers'})
        self.assertEqual(found(image.values, 0xe001e000, 0xe001e100), {})               # ITCMCR, DTCMCR and their neighbours


class Switches(unittest.TestCase):
    """Each in both directions: off = not in the image, on = these searches find it. A trial image also holds what it may do when it is stuck; there
    the checks are that everything goes through boot_may()."""

    @property
    def trial(self):
        return 'CONFIRM' not in image.on

    def present(self, names):
        return set(image.symbols) & set(names)

    def test_the_profile_is_the_one_in_the_code(self):
        self.assertIn(image.profile['PROFILE'].encode() + b'\0', image.raw)                 # what boot_profile() returns
        self.assertEqual('CONFIRM' in image.on, ' ' not in image.profile['PROFILE'].replace(' TEST-HOOKS', ''))

    def test_what_the_lens_page_announces(self):
        """The revision and the last byte of IDENT, where app_lens.c reads them. Without --motion that byte is the one of firmware 107."""
        if 'app_motion_ops' not in image.symbols:                                           # --no-link
            return self.assertFalse({'MOTION', 'LENS'} & set(image.profile))
        for name, says in (('app_motion_ops', int(image.profile['MOTION'], 16)), ('app_revision', int(image.profile['LENS']))):
            place = image.symbols[name]
            self.assertEqual(image.raw[image.offset(place)], says)
            self.assertTrue(image.values.get(place), f'nobody reads {name}: IDENT says something else')
        self.assertTrue(image.profile['LENS'] == '105' or 'audio_stream_request' in image.symbols, '107 without microphones')
        # the name in IDENT has the build number of the text, and no other: 201 and on for the glasses, the other route's firmware has 101 to 108
        self.assertEqual(re.findall(rb'KRIS-NUTTX/([^\0]*)\0', image.raw), [image.profile['BUILD'].encode()])

    def test_confirm(self):
        self.assertEqual(self.present(CONFIRM), set(CONFIRM) if 'CONFIRM' in image.on else set())

    def test_charging_and_switching_off(self):
        self.assertEqual(self.present(CHARGE), set(CHARGE) if 'CHARGE-WRITES' in image.on or self.trial else set())
        if self.trial:                                  # in the image for a stuck one; the only function that writes to a gauge asks
            self.assertIn('charge_allowed', image.users('boot_may'))
            self.assertLessEqual({'gauge_write', 'charge_pass'}, image.users('charge_allowed') | image.users('boot_may'))
        off = self.present(OFF)
        if 'POWER-OFF' not in image.on:
            self.assertEqual(off, set())
        elif 'CONFIRM' in image.on:
            self.assertEqual(off, set(OFF))
        else:                                           # a trial ends with a reset instead (judge() in power.c): dropped, unless somebody else calls it
            self.assertIn(off, (set(), set(OFF)))

    def test_recovery(self):
        self.assertEqual('boot_request_rollback' in image.symbols, 'RECOVERY' in image.on)
        stages, installs = ('NAND-WRITES' in image.on or self.trial), ('RECOVERY' in image.on or self.trial)
        if 'ota_receive_start' in image.symbols and stages and installs:
            self.assertEqual(self.present(INSTALL), set(INSTALL))
        asking = {name for name, real in (('ota_stage_enter_recovery', stages), ('boot_enter_installer', installs)) if real}     # else it only returns
        self.assertLessEqual(self.present(INSTALL) & asking, image.users('boot_may'))

    def test_boot_mode_word(self):
        """boot_mode_set() is the only writer. Who asks it for bit 23, the recovery?"""
        direct = {'ota_stage_enter_recovery'} & set(image.symbols)
        writers = set().union(*found(image.stores, BOOTMODE, BOOTMODE + 4).values())
        self.assertTrue({'boot_mode_set'} <= writers <= {'boot_mode_set'} | direct, writers)
        calls = image.calls[image.symbols['boot_mode_set'] & ~1]
        self.assertEqual({image.names[c] for c, _, _ in calls}, image.users('boot_mode_set'))
        self.assertNotIn(None, [bits for _, bits, _ in calls])
        asks = {image.names[c] for c, bits, _ in calls if bits & 0x800000}
        while 'to_recovery' in asks:                            # if not inlined
            asks = asks - {'to_recovery'} | {u for u in image.users('to_recovery')}
        self.assertEqual(asks, ({'boot_guard'} if self.trial else set()) | ({'boot_request_rollback'} if 'RECOVERY' in image.on else set())
                         | ({'boot_enter_installer'} & set(image.symbols) if 'RECOVERY' in image.on or self.trial else set()))

    def test_nor(self):
        """One function sends NOR commands, only nor_write() calls it, and only what the profile has leads there. analog.c changes the clock of the reads:
        divider and delay, the registers 14 and 380."""
        stores = found(image.stores, *NOR_CONTROLLERS[0])
        self.assertEqual({f for at, names in stores.items() for f in names if int(at, 16) & 0x7fff not in (0x14, 0x380)}, {'nor_rewrite'})
        clock = set().union(*stores.values()) - {'nor_rewrite'}
        self.assertEqual({image.object(image.symbols[f] & ~1) for f in clock}, {'analog'} if image.profile['ANALOG'] != '0' else set())
        mpu = set().union(*found(image.stores, 0xe000ed90, 0xe000ede0).values())
        bth = image.profile.get('BTH') == '1'
        bth_mpu = {'boot_bth_nor_open', 'controller_access'} if bth else set()
        self.assertTrue('boot_nor_open' in mpu and mpu <= {'boot_nor_open', 'memory_init', 'boot_main'} | bth_mpu, mpu)
        if bth:
            self.assertEqual(image.users('boot_bth_nor_open'), {'flash_wake'})
            self.assertLessEqual(set().union(*found(image.stores, 0xe000ed9c, 0xe000ed9d).values()),
                                 {'boot_nor_open', 'boot_bth_nor_open', 'memory_init', 'boot_main'})
        wanted = {'boot_guard'} | {'boot_enter_installer'} & set(image.symbols) if self.trial else {'boot_confirm'}
        wanted |= {'boot_request_rollback'} if 'RECOVERY' in image.on else set()
        inside = image.users('nor_rewrite')
        self.assertEqual(image.users('boot_nor_open'), inside | ({'boot_main'} if image.profile['ANALOG'] != '0' else set()))
        users, helpers = set(inside), {'nor_write', 'flag_set', 'guard_pending'}            # each may be inlined
        while users & helpers:
            users = set().union(*(image.users(name) if name in helpers else {name} for name in users))
        self.assertEqual(users, wanted)
        if 'boot_guard' in image.symbols:
            self.assertEqual(image.users('boot_guard') & {'boot_main', 'rayneo_ap_start'}, image.users('boot_guard'))
        bth_values = found(image.values, *NOR_CONTROLLERS[1])
        if bth:
            self.assertLessEqual(set().union(*bth_values.values()), bth_mpu | {'flash_wake'})
        else:
            self.assertEqual(bth_values, {})
        table = image.symbols['regions']
        own = range(table, table + image.sizes['regions'])      # the MPU table, which forbids them
        writer = [image.offset(a) for value, places in image.literals.items() if NOR_CONTROLLERS[0][0] <= value < NOR_CONTROLLERS[0][1]
                  for a in places if image.function(a) in {'nor_rewrite', 'boot_nor_open', 'nor_ready', 'look'} | helpers | wanted | clock]
        # the remap word is read once at the entry for the record (BOOT_NOTE_NOR_REMAP), never written
        self.assertNotIn('0x401900b0', found(image.stores, *NOR_CONTROLLERS[0]))
        writer += [image.offset(a) for a in image.literals.get(0x401900b0, ()) if image.function(a) in {'boot_main', 'record_begin'}]
        entries = [struct.unpack_from('<IIBB', image.raw, at - BASE) for at in own[::12]]
        if bth:
            writer += [image.offset(a) for value, places in image.literals.items() if 0x50140000 <= value < 0x50148000
                       for a in places if image.function(a) in bth_mpu | {'flash_wake'}]
        for low, high in NOR_CONTROLLERS:
            self.assertIn((low, high - 1, 4), [(a, b, access & 6) for a, b, _, access in entries])
            for at in image.words():                            # constants, not instructions
                if low <= struct.unpack_from('<I', image.raw, at)[0] < high and at not in writer:
                    self.assertTrue(any(BASE + at in part for part in [own, *image.bulk]), f'word at {BASE + at:#x} in {image.function(BASE + at)}')

    def start(self, *words):
        """From the second stage's jump to nx_start or to the reset, with the validation block blank but for these words."""
        machine = Machine()
        machine.load(image.raw)
        machine.symbols = image.symbols
        for block in (0x3a100000, 0x3b5f0000):                  # what analog.c tests of PSRAM. The analog registers do not answer here, so it leaves everything as it is
            machine.uc.mem_map(block, 0x10000)
        for address, value in words:
            machine.word(address, value)
        kernel = image.symbols['nx_start'] & ~1
        machine.uc.mem_write(kernel, struct.pack('<HHI', 0xf8df, 0xf000, RETURN | 1) if not kernel & 2 else struct.pack('<HHHI', 0xbf00, 0xf8df, 0xf000, RETURN | 1))
        machine.uc.reg_write(arm.UC_ARM_REG_SP, 0x202fffe0)
        machine.call(BASE + 0x10, sp=None, count=50000000)
        return machine

    def test_start_on_trial_writes_no_flash(self):
        machine = self.start((0x30188020, OTAV), (0x30188024, PEND), (0x30188038, 1))
        self.assertEqual((machine.end, machine.nor.log, machine.writes(*NOR_CONTROLLERS[0])), (None, [], []))

    def test_start_on_trial_but_not_counted(self):
        """It starts, the record is as it was, and every reset goes to the recovery."""
        machine = self.start((0x30188020, OTAV), (0x30188024, PEND), (0x30188038, 0))
        if 'CONFIRM' in image.on:
            self.assertEqual((machine.end, machine.nor.log), (None, []))
            return
        self.assertEqual((machine.end, machine.nor.log, machine.registers[BOOTMODE]), (None, [('program', 0x188000)], 0x810000))
        self.assertEqual([machine.word(0x30188000 + at) for at in (0x20, 0x24, 0x38, 0x100, 0x104)], [OTAV, PEND, 0, 0xffffffff, 0xfffffffe])

    def test_start_without_a_trial(self):
        """f8 and f9 of docs/RECOVERY-RUNS.md: a blank block."""
        for words in ((), ((0x30188020, OTAV), (0x30188024, 0x41444f50))):
            machine = self.start(*words)
            if 'CONFIRM' in image.on:
                self.assertEqual((machine.end, machine.nor.log), (None, []))
                continue
            self.assertEqual((machine.end, machine.word(0x30188020), machine.word(0x30188024)), ('reset', OTAV, RBK))
            self.assertEqual(machine.nor.log, [('erase', 0x188000)] * bool(words) + [('program', 0x188000)])
            self.assertEqual(machine.registers[BOOTMODE], 0x810000)

    def commands(self):
        """What can be written to the NAND controller's command register: {operation: where}. A function that puts an argument there is
        followed to its callers, for which the first argument is the operation. None = something else: look at the driver again."""
        sent, writes = defaultdict(set), list(image.stored[NAND_CONTROLLER[0]])
        for helper in (at for at, name in image.names.items() if name == 'wr'):         # wr(register, value), if not inlined
            for caller, register, value in image.calls[helper]:
                if image.names[caller] == 'field':                                      # field(register, mask, value)
                    for user, register, _ in image.calls[caller]:
                        if register in (0, None):
                            sent[None].add(image.names[user])
                elif register in (0, None):
                    writes.append((caller, value))
        for where, value in writes:
            if value is not None:
                sent[value & 0xff].add(image.names[where])
                continue
            for caller, operation, _ in image.calls[where]:
                sent[operation].add(image.names[caller])
            if not image.calls[where]:
                sent[None].add(image.names[where])
        return sent

    def test_nand(self):
        sent, writes = self.commands(), 'NAND-WRITES' in image.on or self.trial
        if 'storage_read' not in image.symbols:
            self.assertEqual(sent, {})
            self.skipTest('no NAND driver in this image')
        self.assertNotIn(None, sent, dict(sent))
        self.assertLessEqual({0xff, 0x13}, set(sent))                                       # it does read
        self.assertLessEqual(set(sent), set(NAND_READS) | (set(NAND_WRITES) if writes else set()), dict(sent))
        self.assertLessEqual(set(NAND_WRITES) if writes else set(), set(sent))
        self.assertEqual(self.present(NAND_CODE), set(NAND_CODE) if writes else set())
        if writes:                                      # no program and no erase without a write enable, and that asks. So does who lifts the protection
            self.assertEqual(sent[0x06], {'write_enable'})
            self.assertLessEqual({'write_enable', 'set_writable'}, image.users('boot_may'))
            self.assertLessEqual(sent[0x10] | sent[0xd8], image.users('write_enable'))


if __name__ == '__main__':
    image = Image(Path(sys.argv.pop(1)))
    unittest.main()
