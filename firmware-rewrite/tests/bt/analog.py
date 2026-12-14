#!/usr/bin/env python3
"""Compares bsp/analog.c with what the stock 1.0.4.12 AP does to the analog side at its start, from the state BOOT2 leaves.

  analog.py STOCK SYMBOLS BOOT2... [--quick] [--show] [--jobs N]

Arguments as for registers.py, with every BOOT2 there is. About 35 minutes in one process; --quick leaves out the deliberately wrong versions.
--jobs 8 spreads the independent parts over 8 processes (about a fifth of the time): the same lines in the same order.

BOOT2's own start code runs in a CPU emulator from its first instruction to its last before the operating system, PSRAM included, against a
model of the registers that knows which clock feeds what. What it leaves is where the stock's functions and analog_boot() begin. Checked:
  - the same register changes in the same order, block by block, as the stock function each block comes from; every difference is named below
  - afterwards the analog registers are the stock's where analog.c says so, and BOOT2's everywhere else; all clocks are as before
  - PSRAM's calibration: the model's PSRAM keeps data only inside a window of delays, another one for each chip and supply. Ours and the stock's try
    the same pairs in the same order and end with the same delays, for many windows and DLL counts; the search for the largest window also alone
  - the same with fuse words of other chips (both signs, the ends of the range, between) and other contents of the registers BOOT2 does not write
  - rules that the stock keeps, too: nothing loses the clock it runs from, the trims change only while everything is on the crystal, ...
  - other power chips, clocks and values: nothing is written
  - hardware that refuses, stands still or stops working with the new values: it ends, says so, and puts everything back if it can
  - code only from ITCM, no constant in NOR
  - versions of analog.c with one mistake each: every one is found

What it cannot show: voltages, how wide the window is on a real chip, and time."""

import argparse
import contextlib
import json
import multiprocessing
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

from elftools.elf.elffile import ELFFile
from unicorn import UcError, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE

import registers as r

CMU, AON, NOR, MEMORY, PHY = 0x40000000, 0x40080000, 0x40190000, 0x40320000, 0x40328000
CLOCK, PLL, MEMORY_CLOCK, MEMORY_GATE = CMU + 0x60, CMU + 0xe4, AON + 0x4c, AON + 0x180
SET_OF = {clear: clear - 4 for clear in (CMU + 0x04, CMU + 0x0c, CMU + 0x14, CMU + 0x64, CMU + 0xe8, CMU + 0x17c, AON + 0x08, AON + 0x184)}
TRIMS = {0x2c16: 0x3e00, 0x2c18: 0xf380, 0x2c2b: 0x0fff, 0x2c2a: 0x01ff, 0x2c15: 0xf000, 0x2c28: 0x0fff}
VANA = 0x47, 0x75
PHY_TRIM = 0x5089
DELAYS = 0x5005, 0x5006, 0x5025, 0x5026, 0x5015, 0x5016, 0x5035, 0x5036
RECORD, IMAGE, PSRAM = 0x202e0100, 0x30190000, (0x38000000, 0x3b600000)
LOG = 0x202e2000
SIZE, NOT_TRIED = 248, 0xffffffff               # of struct analog_boot
STAGES = 'looking', 'PSRAM idle', 'NOR slow', 'clocks down', 'trims', 'clocks up', 'supply', 'NOR fast', 'PSRAM start', 'search', 'PSRAM up', 'done'

# Corrections of one chip: word 8 bits 6-9 and sign bit 10 for vana, word 0x19 bits 6-10 and sign bit 11 for VUSB; the others move supplies that
# BOOT2 and the stock set alike. Word 0x15: revision of the chip in bits 0-2, of the PMU in bits 12-14; the stock counts from 1 to 4.
FUSE_SETS = [{}, *({8: value << 6} for value in (15, 16 | 15, 1, 16 | 1, 7, 16 | 9)),
             {word: random.Random(1).randrange(1 << 16) for word in range(64) if word != 0x15},
             {word: 0xffff for word in range(64) if word != 0x15}, {0x15: 4}, {0x15: 0x7007, 8: 5 << 6}, {0x15: 0x1001}, {0x15: 0x2002}]


class Timing:
    """Which pairs of delays one PSRAM works with. Everything as a part of one clock, so it moves with the DLL's count: the middle of the window
    (clock delay, receive delay), half its width in both directions, how far the receive window moves with the clock delay, single pairs near the edge
    that fail although they are inside. `moved`: what the stock's supply adds to the middle. `count`: of the DLL, with the old and the new supply.
    `second`: how much later the receive window is in the other half of each 2 MB, where the second of the two blocks lies that are tried."""

    def __init__(self, count=(0x10, 0x10), middle=(.5, .5), half=(2, 2), slope=0, holes=0, moved=(0, 0), second=0, seed=0, end=False):
        self.count, self.middle, self.half, self.slope, self.holes, self.moved, self.second, self.seed, self.end = count, middle, half, slope, holes, moved, second, seed, end

    def works(self, clock, receive, new, second=None):
        if second is None: return self.works(clock, receive, new, 0) and self.works(clock, receive, new, 1)
        count = min(self.count[new], 31)
        x, y = clock / count - self.middle[0] - new * self.moved[0], receive / count - self.middle[1] - new * self.moved[1] - second * self.second
        edge = max(abs(x) / self.half[0], abs(y - self.slope * x) / self.half[1])
        return edge <= .7 or edge <= 1 and random.Random(f'{self.seed} {clock} {receive} {new}').random() >= self.holes


TIMINGS = [Timing(), *(Timing((a, b), *rest, seed=number) for number, (a, b, *rest) in enumerate((
    (6, 5, (.5, .5), (.5, .4), 0, 0, (0, .1)), (0x10, 0x13, (.4, .5), (.3, .35), 0, 0, (.1, -.1), .2), (0x0c, 0x0a, (.6, .4), (.3, .3), .4, .3),
    (0x17, 0x1c, (.5, .6), (.35, .3), -.5, .4, (-.1, .1), -.08), (0x21, 0x2a, (.5, .5), (.4, .3), .3, .5), (0x1f, 0x18, (.3, .7), (.3, .2), 0, .2, (.1, 0)),
    (8, 7, (.5, .5), (.6, .5), 0, .3), (0x0f, 0x0f, (.4, .4), (.5, .25), .6, .5, (0, 0), .15)), 1)), Timing((0x3f, 0x3f), (.5, .4), (.4, .3), end=True)]


class OtherTiming(Timing):
    """Everything works with BOOT2's supply; with the stock's anything may be."""

    def __init__(self, seed):
        n = random.Random(seed)
        super().__init__((0x10, n.choice((*range(3, 64), *range(8, 32)))), (n.uniform(.2, .8), n.uniform(.2, .8)), (n.uniform(.1, .6), n.uniform(.1, .5)), n.uniform(-.8, .8),
                         n.choice((0, 0, .1, .3, .6)), second=n.choice((0, 0, .1, -.2)), seed=seed)

    def works(self, clock, receive, new, second=None): return not new or super().works(clock, receive, new, second)


REFUSED = {'trim refused': 0x2c2b, 'supply refused': 0x47, 'PHY trim refused': PHY_TRIM, 'delay refused': 0x5035}


class Hardware(r.Machine):
    """registers.py's model with clocks, NOR and PSRAM. `done`: every change of a register outside the CPU, and every wait."""

    def __init__(self, *arguments, fault='', ram=None, **named):
        self.done, self.every, self.broken, self.fault = [], [], [], fault
        self.sleeping, self.received, self.frames, self.unclean, self.used = False, [], 0, False, False
        self.ram, self.psram, self.working, self.stands = ram or Timing(), {}, {}, False
        super().__init__(*arguments, **named)
        self.uc.mem_unmap(0x38000000, 0x1000000)
        self.uc.mmio_map(PSRAM[0], PSRAM[1] - PSRAM[0], self.psram_read, None, self.psram_write, None)

    # ---- what runs from what
    def state(self, at): return self.regs.get(at, 0)

    def alive(self, source):            # 0 crystal, 2 and 4 = doubled, doubled twice
        return {0: True, 2: self.state(CLOCK) & 0x6000 == 0x6000, 4: self.state(CLOCK) & 0x18000 == 0x18000}[source]

    def core(self): return {0x300: 0, 0x700: 2, 0x500: 4}.get(self.state(CLOCK) & 0x02001f20)
    def flash(self): return {0: 0, 4: 2, 2: 4}.get(self.state(CLOCK) & 0x0400001f)
    def memory_on_pll(self): return bool(self.state(MEMORY_CLOCK) & 0x00800000)
    def pll(self): return self.state(PLL) & 0x22 == 0x22
    def memory_open(self): return self.state(MEMORY_GATE) & 0x2000 and self.memory_on_pll() and self.pll() and self.analog.get(0x5051, 0) & 0x40
    def new_supply(self): return self.analog.get(0x47, 0) & 0xff >= 0x9f

    # ---- PSRAM: a word is right if the delays were good when it was written and are when it is read; the two halves of the bus have their own
    def flips(self, written, delays, second):
        key = written, delays, second, self.new_supply(), self.dying
        if key not in self.working:
            self.working[key] = sum(0 if all(self.pair(clock[half] >> 5 & 31, delays[half + 2] >> 5 & 31, second) for clock in (written, delays)) else (0x10001, 0x1000100)[half] for half in (0, 1))
        return self.working[key]

    def pair(self, clock, receive, second):
        new = self.new_supply()
        if self.fault == 'window too narrow' and new: return clock // (min(self.ram.count[1], 31) >> 3 or 1) in (3, 4)       # the stock asks for three strides
        if self.fault == 'no window' and new or self.fault == 'no window any more' and self.dying: return False
        return self.ram.works(clock, receive, new, second)

    def delays(self): return tuple(self.analog.get(at, 0) for at in (0x5005, 0x5025, 0x5006, 0x5026))

    def place(self, at):                # the address line that does not work with the new supply
        return at & ~(1 << int(self.fault.split()[-1])) if 'address line' in self.fault and self.new_supply() else at

    def psram_used(self):
        self.rule(self.memory_open(), 'PSRAM is used without its clock')
        self.rule(not self.unclean, 'PSRAM is used after its clock changed under it, before it was started again')
        self.sleeping, self.used = False, True

    def psram_write(self, uc, at, n, value, user):
        self.psram_used()
        self.psram[self.place(at)] = value, self.delays()
        if 'controller stands' in self.fault and self.new_supply(): self.stands = True

    def psram_read(self, uc, at, n, user):
        self.psram_used()
        value, written = self.psram.get(self.place(at), (0, self.delays()))
        if at == self.lost: value ^= 1
        if 'memory bad' in self.fault and self.new_supply() and at + PSRAM[0] == PSRAM[1] - 12 or 'memory dead' in self.fault and self.dying: value ^= 0x400
        return value ^ self.flips(written, self.delays(), at >> 20 & 1)

    dying = misread = False
    lost = None                         # offset of a word that does not keep one bit

    def rule(self, good, text):
        if not good and text not in self.broken: self.broken.append(text)

    def check(self, at, old, new):
        if at == CLOCK:
            self.rule(self.core() is not None and self.alive(self.core()), 'the processor has no clock')
            self.rule(not self.state(CMU + 0x10) & 2 or self.flash() is not None and self.alive(self.flash()), 'NOR has no clock')
        if at == PLL and old & 2 and not new & 2: self.rule(not self.memory_on_pll(), 'the PLL stops under PSRAM')
        if at == MEMORY_CLOCK: self.rule(not self.state(MEMORY_GATE) & 0x2000, 'the memory clock changes with its gate open')
        if (at == MEMORY_CLOCK or at == PLL and old & 2 and not new & 2) and not self.sleeping and self.used: self.unclean = True     # the stock, too: started anew afterwards
        if at in (NOR + 0x14, NOR + 0x380): self.rule('flash busy' not in self.fault, 'NOR timing changes while the chip is busy')

    # ---- registers
    def read_word(self, at):
        if at == NOR + 0x0c: return min(len(self.received), 31) << 4 | (0 if self.received else 8) | 31 << 9 | ('flash busy' in self.fault)
        if at == NOR + 0x10: return self.received.pop(0) if self.received else 0
        if at == MEMORY + 0x404: return (2 if self.sleeping else 4) << 16 | 0x400 | ('memory busy' in self.fault or self.stands and self.new_supply())
        if at == MEMORY + 0x400: return 1
        if at == PHY + 0x44: return 0 if 'PHY not ready' in self.fault and self.new_supply() else 0x06000000
        if at == r.BUS + 0x0c and self.dead(): return 0x12 if 'hangs' in self.fault else 0      # for ever busy, or no room for a frame
        if at in r.COUNTERS and 'timers stand' in self.fault: return 1000
        at = SET_OF.get(at, at)
        if at == PLL: return self.state(at) | (0 if 'PLL shows nothing' in self.fault else (self.state(at) & 7) << 4)
        if at in SET_OF.values() or at in (CMU + 0x70, MEMORY_CLOCK) or at >> 12 in (NOR >> 12, MEMORY >> 12, PHY >> 12): return self.state(at)
        return super().read_word(at)

    def dead(self): return self.fault.startswith('bus ') and self.frames > int(self.fault.split()[-1])

    def write(self, at, n, value):
        if at >> 12 not in (r.BUS >> 12, r.FUSES >> 12) and at not in r.HARDWARE_LOCKS and at >> 16 != 0xe000: self.every.append((at, value))
        if at == NOR + 0x18: return self.received.clear() if value & 1 else None
        if at == NOR: return self.flash_command(value)
        if at in SET_OF: at, value = SET_OF[at], self.state(SET_OF[at]) & ~value
        elif at in SET_OF.values(): value |= self.state(at)
        old = self.state(at)
        super().write(at, n, value)
        new = self.state(at)
        if at == MEMORY + 4: self.sleeping = value == 0x10
        if at == MEMORY + 4 and value == 0xff: self.unclean = self.used = False          # the chip's reset, after the controller was set up again
        if at == MEMORY + 4 or old != new and at >> 12 not in (r.BUS >> 12, r.FUSES >> 12) and at not in r.HARDWARE_LOCKS and at >> 16 != 0xe000:
            self.done.append((at, new))
            self.check(at, old, new)
        if at == PLL and not new & 2: self.analog[0x5051] = 0
        if at == PHY + 0x58 and new & ~old & 0x80000 and new & 0x10000 and not self.memory_on_pll():       # 24 MHz from the crystal: 8 1/3 times as many steps
            count = self.ram.count[self.new_supply()] * 25 // 3 << (3 - (self.analog.get(0x5052, 0) >> 11 & 3))
            self.analog[0x5051] = 0x111 if 'never locks' in self.fault else 0x17f if count > 63 else 0x40 | count
        if at == PHY + 0x58 and new & ~old & 0x80000 and new & 0x10000 and self.pll() and self.memory_on_pll():
            count = self.ram.count[self.new_supply()] << (3 - (self.analog.get(0x5052, 0) >> 11 & 3))        # the ranges before the last one have finer steps
            self.analog[0x5051] = 0x111 if 'never locks' in self.fault or 'no lock' in self.fault and self.new_supply() else 0x17f if count > 63 or self.ram.end else 0x40 | count

    def flash_command(self, value):     # two chips side by side, the answers interleaved by half bytes
        if not value & 0x100: return
        answer = {0x9f: b'\x85\x60\x17', 0x05: b'\2', 0x35: b'\2'}.get(value & 0xff, b'').ljust(32, b'\0')
        self.received = [half for byte in answer for half in (byte & 0xf0 | byte >> 4, (byte & 15) * 17)][:value >> 13 & 0x1fff]

    def bus_frame(self, frame):
        count, before = len(self.trace), dict(self.analog)
        self.frames += 1
        if self.dead() and frame >> 2 & 0xff8f == 0xa000 and not frame >> 18: return            # worst case: the page is lost, the rest arrives
        super().bus_frame(frame)
        for kind, at, value in self.trace[count:]:
            if self.fault == '75 is read wrong once' and at == 0x75 and not self.misread: self.reply, self.misread = self.reply ^ 0x4000, True
            if kind != 'analog write': continue
            if at == REFUSED.get(self.fault): self.analog[at] = before.get(at, self.initial(at, 16))
            self.done.append((at, value))
            self.every.append((at, value))
            if at >> 12 == 2:
                self.rule(self.core() == 0 and self.flash() == 0 and not self.state(CLOCK) & 0x7e000 and not self.state(PLL) & 7,
                          'the crystal and PLL part changes while something runs from it')
            if at in VANA: self.rule(not self.state(PLL) & 7, 'the analog supply changes under a running PLL')

    def waits(self, names, unit):
        def wait(machine):
            machine.ticks += 100
            machine.done.append((unit, machine.get(0)))
            machine.every.append((unit, machine.get(0)))
            return 0
        for name in names:
            if name in self.names: self.stubs[self.names[name]] = wait

    def values(self): return {at: self.analog.get(at, self.initial(at, 16)) for at in self.analog if at != 0x5051}
    def clocks(self): return {at: value for at, value in self.regs.items() if at >> 12 in (0x40000, 0x40080, NOR >> 12, MEMORY >> 12, PHY >> 12) and
                              value != 0 and at not in r.HARDWARE_LOCKS and at != MEMORY + 4}


class BootLoader(Hardware):
    def __init__(self, image, seed=0, analog=None, pmu=6, fuses=None, ram=None, metal=None):
        super().__init__(seed, analog, pmu, fuses, ram=ram, metal=metal)
        self.limit = 40_000_000
        self.uc.mem_write(0x10040000, image)
        self.uc.mem_write(0x30040000, image)
        self.set(13, 0x202fffe0)

        def copy(machine):
            if machine.get(2): machine.uc.mem_write(machine.get(0), machine.memory(machine.get(1), machine.get(2)))
            return machine.get(0)

        def fill(machine):
            if machine.get(2): machine.uc.mem_write(machine.get(0), bytes([machine.get(1) & 255]) * machine.get(2))
            return machine.get(0)

        end = []
        self.stubs.update({0x100000: copy, 0x100018: fill, 0x10040062: lambda m: (end.append(1), m.uc.emu_stop(), 'run')[2]})    # its memcpy and memset use vectors
        try: self.uc.emu_start(0x10040015, 0xffffffff)
        except UcError as error: raise RuntimeError(f'BOOT2: {error} at {self.get(15):#x}') from error
        if not end: raise RuntimeError('BOOT2 does not get to its operating system')


class StockAp(Hardware, r.Stock):
    def __init__(self, ap, symbols, boot, fuses=None):
        super().__init__(ap, symbols, boot.seed, boot.analog, 6, ram=boot.ram)
        self.fuses, self.limit = fuses or {}, 40_000_000
        self.regs, self.sleeping = dict(boot.regs), boot.sleeping
        for name, unit in (('hal_sys_timer_delay', 'ticks'), ('hal_sys_timer_delay_us', 'us')):
            self.waits((name, f'__{name}_veneer', f'____{name}_veneer'), unit)

    def part(self, *calls):
        self.done, self.every = [], []
        for name, *arguments in calls: self.call(self.names[name], *arguments)
        return self.every


def stock_blocks(ap, symbols, boot):
    """What the stock does, in the blocks of analog.c, one machine from beginning to end: every write and wait."""
    stock = StockAp(ap, symbols, boot, boot.fuses)
    stock.call(stock.names['hal_analogif_open'])
    stock.call(stock.names['hal_chipid_init'])
    stock.broken = []
    blocks = {'PSRAM idle': [], 'NOR slow': stock.part(('hal_norflash_set_boot_freq', 7)),
              'clocks down': stock.part(('hal_cmu_mem_set_freq', 26000000), ('hal_cmu_sys_set_freq', 7))}
    keep = dict(stock.regs)             # the module init resets everything there is: of that only what it does to the doublers
    seen = [entry for entry in stock.part(('hal_cmu_sys_module_init',)) if entry[0] in (CLOCK, CLOCK + 4)]
    stock.regs = {**keep, CLOCK: [value for at, value in stock.done if at == CLOCK][-1]}
    blocks['clocks down'] = blocks['clocks down'] + seen
    marks = []                          # hal_psc_usbpll_enable: the reset of the PSRAM interface as the first power domain goes on
    for at in (0x1019526c, 0x101952ae): stock.stubs[at] = lambda m: (marks.append(len(m.every)), 'run')[1]
    chip2 = stock.part(('pmu_rf_ana_init',))
    last = max(i for i, (at, _) in enumerate(chip2) if at == 0x2c0f)                            # then its clock buffer for the USB PLL
    if len(marks) != 2 or not last < marks[0]: raise RuntimeError(f'the PSRAM interface is not reset after the trims: {marks}, {last}')
    blocks['trims'] = chip2[:last] + chip2[marks[0]:marks[1]] + [entry for entry in chip2[last:] if entry[0] == PHY_TRIM]
    rest = {at for at, _ in chip2[last:marks[0]] + chip2[marks[1]:] if not isinstance(at, str)}
    if not all(at in (0x2c0f, PHY_TRIM, 0x700d) or at >> 12 == 6 or at >= CMU for at in rest): raise RuntimeError(f'pmu_rf_ana_init ends with {[hex(at) for at in rest]}')
    for at in (0x1019526c, 0x101952ae): del stock.stubs[at]
    stock.broken = [text for text in stock.broken if not text.startswith('NOR has')]
    stock.part(('hal_cmu_osc_x2_enable',), ('hal_cmu_osc_x4_enable',), ('hal_cmu_sys_set_freq', 11))
    blocks['clocks up'] = stock.done
    level = stock.analog[0x47]
    blocks['supply'] = [entry for entry in stock.part(('pmu_psram_freq_config', 200000000)) if entry[0] == 0x47 and entry[1] != level or
                        entry[0] == 0x75 and entry[1] != boot.analog[0x75]]
    stock.part(('hal_cmu_sys_flash0_set_freq', 15))
    blocks['NOR fast'] = stock.done
    marks = []                          # the rest of hal_psram_init without its supply, which is done; split at the calibration and after it
    stock.stubs[stock.names['__pmu_psram_freq_config_veneer']] = lambda m: 0
    for name in ('psram_xopi_calib', 'hal_psram_mc_priority_config'): stock.stubs[stock.names[name]] = lambda m: (marks.append(len(m.every)), 'run')[1]
    whole = stock.part(('hal_psram_init',))
    blocks['PSRAM start'], blocks['search'], blocks['PSRAM up'] = whole[:marks[0]], whole[marks[0]:marks[1]], whole[marks[1]:]
    return blocks, stock.broken


def stock_values(ap, symbols, boot, fuses):
    """The analog registers after the stock's start, the way it goes itself."""
    stock = StockAp(ap, symbols, boot, fuses)
    for name in ('hal_analogif_open', 'hal_chipid_init', 'pmu_boot_init'): stock.call(stock.names[name])
    chip2 = [at for kind, at, _ in stock.trace if kind == 'analog write' and at >> 12 == 2]
    stock.call(stock.names['hal_psram_init'])                   # 'dqs window is too small' stops it
    return stock.values(), len(chip2)


SCRIPT = '''ENTRY(analog_boot)
SECTIONS { .itcm 0x100000 : { *(.itcm) } .data 0x20100000 : { *(.data .data.*) } .bss : { *(.bss .bss.*) } .flash 0x10190000 : { *(.text .text.* .rodata .rodata.*) } .psram 0x1a100000 (NOLOAD) : { *(.psram) } /DISCARD/ : { *(*) } }'''


LITTLE = {'TRIED': 0x200, 'ROW': 0x20000, 'CHECKED': 0x2000}


def build(folder, source, tried=LITTLE, *flags):
    folder.mkdir()
    (folder / 'analog.c').write_text(source)
    (folder / 'analog.h').write_text((r.ROOT / 'bsp/analog.h').read_text())     # somebody may be writing there
    (folder / 'link.ld').write_text(SCRIPT)
    subprocess.run(['arm-none-eabi-gcc', '-march=armv8.1-m.main', '-mthumb', '-mfloat-abi=soft', '-std=gnu11', '-Os', '-Wall', '-Wextra', '-Werror', '-ffreestanding', '-fno-common', '-I', r.ROOT / 'bsp', *(f'-D{name}={value}' for name, value in tried.items()), *flags, '-nostdlib', '-Wl,--no-warn-rwx-segments', '-T', folder / 'link.ld', folder / 'analog.c', '-o', folder / 'ours.elf'], check=True, cwd=folder)
    return folder / 'ours.elf'


class Ours(Hardware):
    def __init__(self, elf, boot, fault='', stubs=True, pmu=6, ram=None):
        super().__init__(boot.seed, boot.analog, pmu, fault=fault, ram=ram or boot.ram)
        self.limit = 200_000_000
        self.regs, self.sleeping = dict(boot.regs), boot.sleeping
        self.analog[0x5051] = boot.analog[0x5051]
        self.before_values, self.before_clocks = self.values(), self.clocks()
        with open(elf, 'rb') as file:
            image = ELFFile(file)
            if any(part.name == '.flash' and part['sh_size'] for part in image.iter_sections()): self.broken.append('something lies in NOR')
            for part in image.iter_segments():
                if part['p_type'] == 'PT_LOAD' and part['p_filesz']: self.uc.mem_write(part['p_vaddr'], part.data())
            self.names = {s.name: s['st_value'] & ~1 for s in image.get_section_by_name('.symtab').iter_symbols() if s.name}
            self.code_end = 0x100000 + image.get_section_by_name('.itcm')['sh_size']
        self.image = random.Random(7).randbytes(0x1000)
        self.uc.mem_write(IMAGE, self.image)
        self.parts, self.writes = {}, {}
        self.uc.hook_add(UC_HOOK_MEM_READ, self.flash_window, begin=0x10000000, end=0x10ffffff)
        self.uc.hook_add(UC_HOOK_MEM_READ, self.flash_window, begin=0x30000000, end=0x30ffffff)
        self.uc.hook_add(UC_HOOK_MEM_WRITE, self.stage, begin=RECORD + 4, end=RECORD + 7)
        self.timing = self.state(NOR + 0x14), self.state(NOR + 0x380), self.flash()
        if stubs:
            self.waits(('wait_us',), 'us')
            self.waits(('wait_ticks',), 'ticks')
        self.number = 0

    def stage(self, uc, kind, at, n, value, user):
        self.parts.setdefault(self.number, []).extend(self.done)
        self.writes.setdefault(self.number, []).extend(self.every)
        self.done, self.every, self.number = [], [], value
        self.dying = value > 1

    def flash_window(self, uc, kind, at, n, value, user):
        timing, delay, source = self.state(NOR + 0x14), self.state(NOR + 0x380), self.flash()
        fits = (timing, delay, source) == self.timing or source == 0 and timing >> 16 & 0xff == 8
        self.rule(source is not None and self.alive(source) and fits and self.state(CMU + 0x10) & 2 == self.regs.get(CMU + 0x10, 0) & 2, 'NOR is read with a clock or timing that does not fit')
        bad = 'flash bad' in self.fault and self.new_supply() or 'flash dead' in self.fault and self.number & 0xff >= 7
        if at == IMAGE + 0x40: uc.mem_write(at, random.randbytes(4) if bad else self.image[0x40:0x44])

    def code(self, uc, at, n, user):
        if not (0x100000 <= at < self.code_end or at >> 12 == r.STOP >> 12): self.rule(False, f'runs outside of ITCM, at {at:#x}')
        super().code(uc, at, n, user)

    def bus_frame(self, frame):
        count = len(self.done)
        super().bus_frame(frame)
        for at, _ in self.done[count:]:
            if at in TRIMS or at in VANA:
                old = [t for t, bits in TRIMS.items() if self.before_values[t] & bits == self.analog[t] & bits]
                self.rule(not (self.new_supply() and not self.was_new and old), 'the new supply with one of BOOT2\'s trims')

    def go(self):
        self.was_new = self.new_supply()
        self.uc.mem_write(RECORD, b'\xa5' * SIZE)
        result = self.call(self.names['analog_boot'], RECORD)
        self.stage(None, None, 0, 0, self.number, None)
        self.result = result - (result >> 31 << 32)
        self.record = struct.unpack('<iIIIIII', self.memory(RECORD, 28))
        magic, length = struct.unpack('<II', self.memory(LOG, 8))
        self.log = self.memory(LOG + 8, length).decode('ascii') if magic == 0x52384c47 and length < 0x4000 - 8 else ''
        self.entries = [entry for entry in struct.iter_unpack('<4H', self.memory(RECORD + 28, 128)) if entry[0]]
        fields = struct.unpack('<2H8H16H2B4BHI3I3II', self.memory(RECORD + 156, SIZE - 156))
        self.range, self.delay, self.map = fields[:2], list(zip(*[iter(fields[2:10])] * 2)), fields[10:26]
        (self.stride, self.side), self.window, self.dll_slow, self.dll_back, self.wrong, self.wrong_at, self.us = fields[26:28], fields[28:32], fields[32], fields[33], fields[34:37], fields[37:40], fields[40]
        return self

    def other_clocks(self):
        now, before = self.clocks(), self.before_clocks
        return [f'{at:08x} was {before.get(at, 0):08x}, is {now.get(at, 0):08x}' for at in sorted({*now, *before}) if now.get(at, 0) != before.get(at, 0)]

    def other_values(self):
        before = {at: self.before_values.get(at, self.initial(at, 16)) for at in self.values()}
        return [f'{at:04x} was {before[at]:04x}, is {value:04x}' for at, value in self.values().items() if value != before[at]]


# ---- the checks: each returns what is wrong ----------------------------------------------------------------

def written(machine): return [entry for part in machine.parts.values() for entry in part]


# The stock writes bits there that are already what it wants (hal_cmu_sys_set_freq 0x104120 writes clear bits of others, too); the same changes.
CHANGES_ONLY = 'clocks up', 'NOR fast'


def same_order(elf, boot, blocks, show=False):
    ours = Ours(elf, boot).go()
    wrong = [f'returns {ours.result}'] if ours.result else []
    expected = dict(blocks)
    timing = [(NOR + 0x14, ours.timing[0])]
    expected['supply'] = blocks['supply'] + [('us', 2000)]                      # ours: time to settle; the stock does other things first
    expected['NOR fast'] = blocks['NOR fast'] + timing + [('us', 2)]            # ours: back to BOOT2's timing; the stock calibrates again
    for number, name in enumerate(STAGES[1:-1], 1):
        have = (ours.parts if name in CHANGES_ONLY else ours.writes).get(number, [])
        if have != expected[name]:
            first = next((i for i, (a, b) in enumerate(zip(have, expected[name])) if a != b), min(len(have), len(expected[name])))
            wrong.append(f'{name}: from write {first} on the stock {say(expected[name][first:first + 12])}; ours {say(have[first:first + 12])} ({len(expected[name])} and {len(have)})')
        elif show: print(f'    {name}: {len(expected[name])} writes and waits alike')
    if ours.record[1] != len(STAGES) - 1: wrong.append(f'ends with stage {ours.record[1]}')
    return wrong + ours.broken


def say(entries): return ' '.join(f'{at}:{value}' if isinstance(at, str) else f'{at:x}={value:x}' for at, value in entries)


def same_values(elf, boot, stock):
    ours = Ours(elf, boot).go()
    wrong = [f'returns {ours.result}'] if ours.result else []
    have, start = ours.values(), ours.before_values
    for at in sorted({*have, *stock}):
        bits, now, then = 0xffff if at == 0x47 else 0xff if at == 0x75 else 0xfff7 if at == 0x2c0f else 0x408 if at == 0x700d else 0xffff if at >> 12 in (2, 5) else 0, have.get(at, ours.initial(at, 16)), start.get(at, ours.initial(at, 16))
        wanted = stock.get(at, ours.initial(at, 16)) & bits | then & ~bits
        if now != wanted: wrong.append(f'{at:04x}: {then:04x}, the stock {stock.get(at, 0):04x}, ours {now:04x}')
    wrong += ours.other_clocks()
    noted = [(at, start.get(at, ours.initial(at, 16)), have[at], have[at]) for at in (*TRIMS, PHY_TRIM, *VANA)]
    if ours.entries != noted: wrong.append(f'the record says {ours.entries}')
    dll = tuple(0x17f if boot.ram.end else 0x40 | count for count in boot.ram.count)
    if ours.record[3:] != (*dll, ours.state(CLOCK), ours.state(CLOCK)): wrong.append(f'the record says {ours.record}')
    wrong += record_of_search(ours)
    if not 0x9f <= have[0x47] & 0xff <= 0xbd: wrong.append(f'vana {have[0x47]:04x} is out of the stock\'s range')
    return wrong + ours.broken


def record_of_search(ours):
    """Map, window, delays, range and tests in the record against what the model knows."""
    count = min(ours.record[4] & 63, 31)
    stride = count >> 3 or 1
    side, new = count // stride + 1, True
    wrong = [] if (ours.stride, ours.side) == (stride, side) else [f'stride {ours.stride}, side {ours.side}']
    rows = tuple(sum(ours.ram.works(row * stride, column * stride, new) << column for column in range(side)) if row < side else 0 for row in range(16))
    if ours.map != rows: wrong.append(f'the map says {[hex(row) for row in ours.map]}, the chip is {[hex(row) for row in rows]}')
    top, bottom, left, right = ours.window
    if not all(rows[row] >> column & 1 for row in range(top, bottom + 1) for column in range(left, right + 1)): wrong.append(f'window {ours.window}')
    clock, receive = (top + bottom) * stride // 2, (left + right) * stride // 2
    if [value & bits for (_, value), bits in zip(ours.delay, (0x7fff, 0x3e0) * 2)] != [clock - 4 * (clock > 4) | clock << 5, receive << 5] * 2: wrong.append(f'delays {ours.delay}')
    if [at for at, _ in ours.delay] != [ours.before_values[at] for at in DELAYS[:4]]: wrong.append(f'delays before {ours.delay}')
    slow = ours.ram.count[1] * 25 // 3
    if ours.dll_slow != (0x17f if slow > 63 else 0x40 | slow):
        wrong.append(f'DLL at 24 MHz {ours.dll_slow:x}')
    if ours.range != (ours.before_values[0x5052] >> 11 & 3, 3) or ours.dll_back or ours.wrong != (0, 0, NOT_TRIED) or ours.wrong_at != (NOT_TRIED,) * 3 or not 0 < ours.us < 10**8:
        wrong.append(f'range {ours.range}, back {ours.dll_back}, wrong {ours.wrong} at {ours.wrong_at}, us {ours.us}')
    return wrong


OTHER_STATES = {
    'trim 2c16': (-4, {}, {0x2c16: 0x200}), 'trim 2c18, its last bit': (-4, {}, {0x2c18: 0x80}), 'BBPLL on another frequency': (-4, {}, {0x2c49: 0x400}), 'SYSPLL on another frequency': (-4, {}, {0x2c6e: 1}), 'trim 2c18': (-4, {}, {0x2c18: 0x8000}), 'trim 2c2b': (-4, {}, {0x2c2b: 1}), 'trim 2c2a': (-4, {}, {0x2c2a: 0x100}),
    'trim 2c15': (-4, {}, {0x2c15: 0x1000}), 'trim 2c28': (-4, {}, {0x2c28: 0x800}), 'all trims new, vana old': (-4, {}, 'trims'), 'vana below BOOT2\'s range': (-4, {}, 0x74),
    'vana above it': (-4, {}, 0x94), 'vana new, trims old': (-4, {}, 0xae), 'vana: two levels': (-4, {}, {0x47: 1}), 'vana: 75 other than 47': (-4, {}, {0x75: 1}),
    'processor from a PLL': (-3, {CLOCK: 0x1800}, {}), 'doublers off': (-3, {CLOCK: 0x1e000}, {}), 'NOR from a PLL': (-3, {CLOCK: 0x1a}, {}),
    'PSRAM from the crystal': (-3, {MEMORY_CLOCK: 0x800000}, {}), 'PSRAM from the other PLL': (-3, {MEMORY_CLOCK: 0x400000}, {}), 'PSRAM gated': (-3, {MEMORY_GATE: 0x2000}, {}),
    'another PLL on': (-3, {PLL: 1}, {}), 'PSRAM does not wake by itself': (-3, {MEMORY + 0x24: 2}, {}), 'PSRAM clock without its gate': (-3, {MEMORY + 0xe8: 4}, {}), 'DLL without lock': (-3, {}, {0x5051: 0x40}),
    'all new but the PHY\'s trim': (-4, {}, 'all'),
}


def leaves_alone(elf, boot, name):
    result, registers, analog = OTHER_STATES[name]
    ours = Ours(elf, boot)
    for at, bits in registers.items(): ours.regs[at] = ours.regs.get(at, 0) ^ bits
    if analog == 'all': ours.analog[0x47], ours.analog[0x75] = 0xaeae, ours.analog[0x75] & 0xff00 | 0xae
    if analog in ('trims', 'all'): analog = {0x2c16: 0x1800, 0x2c18: 0xc200, 0x2c2b: 0xccc, 0x2c2a: 0x124, 0x2c15: 0xc000, 0x2c28: 0xccc}
    if isinstance(analog, int): ours.analog[0x47], ours.analog[0x75] = analog * 0x101, ours.analog[0x75] & 0xff00 | analog
    else:
        for at, bits in analog.items(): ours.analog[at] ^= bits
    if name == 'PSRAM gated' or name.startswith(('PSRAM from', 'DLL')): ours.memory_open = lambda: True        # the model's own opinion does not count here
    ours.go()
    done = written(ours)
    if name in ('doublers off', 'NOR from a PLL'): ours.broken = [text for text in ours.broken if not text.startswith('NOR is read')]
    return ([f'returns {ours.result}, not {result}'] if ours.result != result else []) + ([f'writes {say(done)}'] if done else []) + \
        (['says that it is not intact'] if ours.record[2] != 1 else []) + ([f'stage {ours.record[1]}'] if ours.record[1] else []) + ours.broken


def trial_201(elf, boot):
    """Measured entry words with working memory. Unknown PHY words retain the model's values."""
    ours = Ours(elf, boot)
    ours.regs[CLOCK], ours.analog[0x5051] = 0x0081e702, 0x0020
    # The live glasses passed their memory checks with bit 6 clear. Use working delays here
    # without assigning that silicon behavior to every modelled start or DLL restart.
    ours.memory_open = lambda: bool(ours.state(MEMORY_GATE) & 0x2000 and ours.memory_on_pll() and ours.pll())
    ours.before_clocks = ours.clocks()
    ours.go()
    wrong = ours.broken + ours.other_clocks() + ours.other_values()
    if (ours.result, *ours.record[1:]) != (-3, 0, 1, 0x20, 0x20, 0x0081e702, 0x0081e702):
        wrong.append(f'result and record {ours.result}, {ours.record}')
    if written(ours) or ours.wrong != (0, NOT_TRIED, NOT_TRIED):
        wrong.append(f'writes {say(written(ours))}, PSRAM tests {ours.wrong}')
    delay = [ours.analog[at] for at in DELAYS]
    expected = [
        'analog: entry cmu60=0081e702 cmu64=0081e702',
        f'5051=00000020 5052={ours.analog[0x5052]:08x} phy50={ours.state(PHY + 0x50):08x} phy58={ours.state(PHY + 0x58):08x}',
        '5005/06/25/26=' + '/'.join(f'{value:08x}' for value in delay[:4]),
        '5015/16/35/36=' + '/'.join(f'{value:08x}' for value in delay[4:]),
        'analog: stage=00000000 err=fffffffd dll reg=00005051 read=00000020 mask=00000040 want=00000040',
    ]
    wrong += [f'missing {line!r} in {ours.log!r}' for line in expected if line not in ours.log]
    # The NOR0 and PSRAM controller and PHY words BOOT2 leaves, nine lines after the clock line (to compare with the stock's at 0x13).
    memory = ['analog: entry nor14/380=', 'analog: entry mc34/48/9c/a0/a4/e8/140=', 'analog: entry mc50-6c=', 'analog: entry mc70-8c=',
              'analog: entry mc200/204/20c/400/404=', 'analog: entry mc224-240=', 'analog: entry mc244-260=', 'analog: entry mc264-278=',
              'analog: entry phy04/20/40/44/48/4c=']
    lines = ours.log.splitlines()
    if [line.split('=')[0] + '=' for line in lines[1:10]] != [prefix.split('=')[0] + '=' for prefix in memory]:
        wrong.append(f'expected the nine memory lines after the clock line, got {lines[1:10]!r}')
    nor = f'analog: entry nor14/380={ours.state(0x40190014):08x}/{ours.state(0x40190380):08x} '
    if not lines[1:2] or not lines[1].startswith(nor):
        wrong.append(f'expected {nor!r} first, got {lines[1:2]!r}')
    if len(lines) != 13:
        wrong.append(f'expected thirteen log lines, got {ours.log!r}')
    return wrong


def other_chip(elf, boot, pmu):
    ours = Ours(elf, boot, pmu=pmu).go()
    done = written(ours)
    return ([f'returns {ours.result}'] if ours.result != -2 else []) + ([f'writes {say(done)}'] if done else []) + (['not intact'] if ours.record[2] != 1 else []) + ours.broken


def half_on(boot):
    """BOOT2's state with bits 0-3 and 8 of the memory's power domain state set: hal_psc_mem_enable 0x10195130 then writes, and waits."""
    copy = BootLoader.__new__(BootLoader)
    copy.__dict__.update(boot.__dict__)
    copy.regs = {**boot.regs, 0x400850d0: 0x10f}
    return copy


def same_search(elf, ap, symbols, boot, seed):
    """One chip after another: the stock's whole start of PSRAM and ours end with the same delays, or both refuse."""
    ram, boot.ram = boot.ram, OtherTiming(seed)
    try:
        ours = Ours(elf, boot).go()
        try: stock = stock_values(ap, symbols, boot, boot.fuses)[0]
        except RuntimeError as error:
            if 'assertion' not in str(error): raise
            return 'refused', ([] if (ours.result, ours.record[2]) == (-10, 1) else [f'the stock refuses, ours returns {ours.result}, intact {ours.record[2]}']) + ours.other_clocks() + ours.other_values()
        return 'taken', same_values(elf, boot, stock)
    finally: boot.ram = ram


def same_windows(elf, ap, symbols, boot, count):
    """Our search for the largest window in a map against the stock's, on maps of every kind."""
    stock, ours, n, wrong, kinds = StockAp(ap, symbols, boot), Ours(elf, boot), random.Random(5), [], set()
    ours.go()
    for number in range(count):
        side, density, solid = n.randint(1, 16), n.choice((.3, .6, .8, .9, .97, 1)), [n.randint(0, 15) for _ in range(4)]
        cells = [[n.random() < density or number & 1 and solid[0] <= row <= solid[0] + solid[1] // 2 and solid[2] <= column <= solid[2] + solid[3] // 2 for column in range(side)] for row in range(side)]
        stock.uc.mem_write(0x20200000, b''.join(bytes(row).ljust(32, b'\0') for row in cells).ljust(1024, b'\0') + b'\xa5' * 4)
        stock.call(stock.names['find_the_largest_window_of_2d_array'], 0x20200000, side, 0, 0x20200400)
        left, top, right, bottom = stock.memory(0x20200400, 4)
        ours.uc.mem_write(RECORD + 176, struct.pack('<16H2B4B', *[sum(cell << column for column, cell in enumerate(cells[row])) if row < side else 0 for row in range(16)], 1, side, 0, 0, 0, 0))
        ours.dying, size = False, ours.call(ours.names['window'], side)
        found = tuple(ours.memory(RECORD + 176 + 34, 4))
        kinds.add(min(right - left, bottom - top) + 1)
        if found != (top, bottom, left, right) or size != min(right - left, bottom - top) + 1: wrong.append(f'map {number}, side {side}: the stock {(top, bottom, left, right)}, ours {found}, {size}')
    return wrong + ([] if {1, 2, 3, 4, 5} <= kinds else [f'only squares of {kinds}'])


def later(elf, boot, size=LITTLE['CHECKED']):
    """analog_check() in the running system: finds nothing in good memory, and a bit that was lost since the last call or is lost at once."""
    ours, wrong = Ours(elf, boot).go(), []
    ours.done, before = [], len(ours.trace)
    own = ours.names['own_block'] + 0x20000000
    if not 0x3a100000 <= own < own + size <= PSRAM[1]: return [f'its block is at {own:#x}']

    def call(expected, first=0):
        ours.uc.mem_write(RECORD - 8, bytes(4))
        result = ours.call(ours.names['analog_check'], RECORD - 8), ours.word(RECORD - 8)
        if result != (expected, first): wrong.append(f'returns {result[0]} and {result[1]:#x}, not {expected} and {first:#x}')

    call(0)
    seen = {at: value for at, (value, _) in ours.psram.items()}
    call(0)
    same = sum(seen[at] == ours.psram[at][0] for at in range(own - PSRAM[0], own - PSRAM[0] + size, 4))
    if same > 16: wrong.append(f'{same} words are the same the next time')
    for at, bits in ((own + size // 2 + 4, 0x400), (own, 1)):
        value, delays = ours.psram[at - PSRAM[0]]
        ours.psram[at - PSRAM[0]] = value ^ bits, delays
        call(1, at)
    call(0)
    ours.lost = own + size // 4 - PSRAM[0]
    call(3, own + size // 4)
    ours.lost = None
    outside = [at for at in ours.psram if not own <= at + PSRAM[0] < own + size and at not in seen]
    if ours.done or len(ours.trace) > before or outside: wrong.append(f'touches {say(ours.done)} {ours.trace[before:][:3]} {outside[:3]}')
    return wrong + ours.broken


ACTED = {1: (-10, 1), 2: (-9, 0), 3: (0, 0)}


def acted(elf, boot, what):
    """Failures on request, in builds with the test hooks."""
    ours = Ours(elf, boot)
    ours.uc.mem_write(ours.names['analog_act'], struct.pack('<I', what))
    ours.go()
    wrong = [] if (ours.result, ours.record[2]) == ACTED[what] else [f'returns {ours.result}, intact {ours.record[2]}']
    if what < 3: wrong += ours.other_clocks() + ours.other_values()
    elif ours.call(ours.names['analog_check'], RECORD - 8) != 1: wrong.append('nothing found')
    return wrong + ours.broken


def twice(elf, boot):
    """Started with the stock's values: nothing to do."""
    ours = Ours(elf, boot).go()
    again = Ours(elf, ours).go()
    return ([f'returns {again.result}'] if again.result else []) + ([f'writes {say(written(again))}'] if written(again) else []) + again.broken


IN_SEARCH = 950, 951, 1400                      # frames on the bus while the delays are tried, whatever the count
# fault: result, intact
FAULTS = {'trim refused': (-6, 1), 'supply refused': (-6, 1), 'PHY trim refused': (-6, 1), 'delay refused': (-6, 1), 'no lock': (-8, 1), 'never locks': (-8, 0),
          'memory bad': (-9, 1), 'address line 21': (-9, 1), 'memory dead': (-10, 0), 'window too narrow': (-10, 1), 'no window': (-10, 1), 'no window any more': (-10, 0),
          'controller stands': (-5, 1), 'PHY not ready': (-5, 1), '75 is read wrong once': (-4, 1), 'flash bad': (-7, 1),
          'flash dead': (-7, 0), 'memory busy': (-5, 1), 'flash busy': (-5, 1), 'timers stand': (0, 0), 'PLL shows nothing': (0, 0),
          **{f'bus {what} after frame {n}': (-6, 0) for what in ('dies', 'hangs') for n in (*range(400, 406), 700, *IN_SEARCH)}}


def broken_hardware(elf, boot, fault):
    ours = Ours(elf, boot, fault, stubs=fault != 'timers stand').go()
    result, intact = FAULTS.get(fault, (-9, 1))
    wrong = [f'returns {ours.result}, intact {ours.record[2]}, not {result} and {intact}'] if (ours.result, ours.record[2]) != (result, intact) else []
    if intact: wrong += ours.other_clocks() + ours.other_values()
    stray = [entry for entry in written(ours) if not isinstance(entry[0], str) and entry[0] < CMU and entry[0] not in (*VANA, 0x700d) and entry[0] >> 12 != 5 and (entry[0] >> 8 != 0x2c or entry[0] in (0x2c10, 0x2c11))]
    if stray: wrong.append(f'writes {say(stray)}')
    if ours.record[1] & 0x100:          # there was a way back
        told = ours.dll_back == ours.record[3] and ours.wrong[2] == 0 if intact else fault.startswith('bus') or ours.wrong[2] or 'never' in fault or 'flash' in fault
        if not told or ours.wrong[0]: wrong.append(f'the record says DLL {ours.dll_back:x}, wrong {ours.wrong}')
    allowed = ('PSRAM is used',) if fault in ('never locks', 'no lock') or fault.startswith('bus ') else ()
    if ours.core() is None or not ours.alive(ours.core()) or not ours.alive(ours.flash()): wrong.append('the clocks do not come back')
    if fault == 'flash dead' and (ours.flash() or ours.state(NOR + 0x14) >> 16 & 0xff != 8): wrong.append('NOR is left with a timing it does not stand')
    if result < 0 and f' err={result & 0xffffffff:08x} ' not in ours.log:
        wrong.append(f'missing error {result} in {ours.log!r}')
    if len(ours.log) > 2048:
        wrong.append(f'analog log has {len(ours.log)} bytes')
    return wrong + [text for text in ours.broken if not text.startswith(allowed or '-')]


WAY_BACK = '''    if (back)
    {
        stage(ANALOG_SUPPLY | extra);
        if (!supply(now.vana, true)) result = ANALOG_REFUSED;
    }
    stage(ANALOG_TRIMS | extra);
    if (!trims(back)) result = ANALOG_REFUSED;
    others(back);
'''
MISTAKES = {
    'NOR stays on the doubler': ('    if (!flash_slow() && !back)', '    if (0)'),
    'a trim has another value': ('{TRIM | 0xc2b, 0x0fff, 0x0888}', '{TRIM | 0xc2b, 0x0fff, 0x0880}'),
    'a trim has another mask': ('{TRIM | 0xc18, 0xf380, 0x8200}', '{TRIM | 0xc18, 0xf300, 0x8200}'),
    'the high half of BBPLL\'s number is the low one': ('{0xc49, 0xffff, 0x1400}', '{0xc49, 0xffff, 0x0000}'),
    'the high half of SYSPLL\'s number is the low one': ('{0xc6f, 0xffff, 0x20c4}', '{0xc6f, 0xffff, 0x9ba6}'),
    'another frequency is not seen': ('    if (!same_steps()) return ANALOG_OTHER_VALUES;', ''),
    'two steps are swapped': ('{0xc50, 0x1fff, 0x01f4}, {0xc4e, 0x0003, 0x0001}, TICK,', '{0xc4e, 0x0003, 0x0001}, {0xc50, 0x1fff, 0x01f4}, TICK,'),
    'a pulse has no length': ('{0xc73, 0x0300, 0x0300}, TICK,', '{0xc73, 0x0300, 0x0300},'),
    'a register starts from what it is now': ('{AGAIN | 0xc70, 0x0006, 0x0002}', '{0xc70, 0x0006, 0x0002}'),
    'the supply goes one step too high': ('VANA_STEP = 0xae - 0x84', 'VANA_STEP = 0xaf - 0x84'),
    'the supply ignores the chip': ('supply(now.vana + VANA_STEP, false)', 'supply(0xae, false)'),
    'half of the supply': ('level << 8 | level, 0xffff', 'now.vana << 8 | level, 0xffff'),
    'any supply will do': ('level < VANA_LOW || level > VANA_HIGH', '0'),
    'the supply rises under the PLL': ('    memory_clock(false);\n    change(CMU + 0x70', '    change(CMU + 0x70'),
    'the doublers go first': ('    change(CMU + 0x70, 0x600000, 0x600000);\n    REG(CLOCK) = 0x300;', '    REG(CLOCK_CLEAR) = DOUBLER_BITS;\n    REG(CLOCK) = 0x300;'),
    'the second doubler stays off': ('    REG(CLOCK) = 0x10000;\n    REG(CLOCK) = 0x8000;\n', ''),
    'NOR keeps the slow timing': ('    REG(NOR + 0x14) = now.flash_timing;\n', ''),
    'the PSRAM gate stays open': ('    REG(AON + 0x184) = 0x2000;\n', ''),
    'the DLL is not started again': ('    out->dll[1] = dll_start(RANGE);', '    out->dll[1] = analog_read(DLL_WORD);'),
    'the PSRAM interface is not reset': ('    interface_reset();\n', ''),
    'the interface reset stays on': ("(analog_read(0x700d) & ~0x408u) | 0x8)", "(analog_read(0x700d) & ~0x408u) | 0x408)"),
    'the power domain is not looked at': ('    domain_on();\n', ''),
    'the chip is not reset': ('W(MEMORY + 0x04, 0xff), B,', ''),
    'a mode register has another value': ('MODE(0, 0x1c)', 'MODE(0, 0x18)'),
    'the timing for 200 MHz at 24': ('TIMING(MEMORY, 2, 1, 1, 1, 1, 1, 0x14, 0x60, 0x30, 2, 2, 0xe10, 3, 0x12c0, 0x600000)', 'TIMING(MEMORY, 0xc, 6, 6, 6, 6, 6, 0x14, 0x320, 0x190, 0xc, 0xc, 0x7530, 0xc, 0x9c40, 0x3200000)'),
    'a controller register is left out': ('W(MEMORY + 0x160, 0), ', ''),
    'the PHY is not waited for': ('U(PHY + 0x44, 0x1e000000, 0x06000000), ', ''),
    'the default delays ignore the DLL': ('count = count >= 62 ? 31 : count >> 1;', 'count = 0;'),
    'PSRAM stays at 24 MHz': ('    memory_clock(true);\n    return !now.no_bus;', '    return !now.no_bus;'),
    'the PLL stops although PSRAM was not on it': ('    if (!pll && old & 0x800000)', '    if (!pll)'),
    'PSRAM does not power down by itself afterwards': ('W(MEMORY + 0x24, 0xa), ', ''),
    'the way back takes any DLL': ('    if (!(now.out->dll_back & 0x40)) good = false;', ''),
    'the way back calibrates': ('    if (back) result = delays_back() || result ? result : ANALOG_REFUSED;\n    else if (!result) result = search();', '    if (!result) result = search();'),
    'the DLL has another range': ('enum { RANGE = 3,', 'enum { RANGE = 2,'),
    'the PHY keeps its old trim': ('(phy & ~PHY_TRIM_BITS) | PHY_TRIM_SET, PHY_TRIM_BITS', 'phy, 0'),
    'PSRAM keeps BOOT2\'s delays': ('    else if (!result) result = search();', ''),
    'the search ends one stride early': ('side = count / stride + 1;', 'side = count / stride;'),
    'the search has no limit at 31': ('    if (count > 31) count = 31;  ', '    '),
    'the strides are twice as long': ('count >> 3 : 1;', 'count >> 2 : 1;'),
    'the edge of the window, not its middle': ('clock = (uint32_t)(out->window[0][0] + out->window[0][1]) * stride / 2;', 'clock = (uint32_t)out->window[0][0] * stride;'),
    'the middle of the receive window is cut off': ('receive = (uint32_t)(out->window[1][0] + out->window[1][1]) * stride / 2;', 'receive = (uint32_t)(out->window[1][0] + out->window[1][1]) / 2 * stride;'),
    'a window two strides wide will do': ('if (width < 3 ||', 'if (width < 2 ||'),
    'the window may have holes': ('while (full(row, column, square + 1, square + 1))', 'while (full(row, column, square + 1, 1))'),
    'the window grows in the shorter direction': ('if (rows > columns) columns = square;', 'if (rows < columns) columns = square;'),
    'the last of equal windows': ('(rows > columns ? rows : columns) <= longest', '(rows > columns ? rows : columns) < longest'),
    'the chip select has the clock\'s delay': ('delay(0x5005 + set, 0, clock > 4 ? clock - 4 : clock);', 'delay(0x5005 + set, 0, clock);'),
    'only one half of the data gets delays': ('end = address + 0x40;', 'end = address + 0x20;'),
    'the second set of delays is forgotten': ('    delays(0x10, clock, receive);\n', ''),
    'the delays are not read back': ('        if ((read & bits) != ', '        if (0 && (read & bits) != '),
    'half of the pairs\' test': ('|| there != (value ^ 0x00ffff00)', ''),
    'the search goes on with a controller that stands': ('            if (works < 0) return ANALOG_BUSY;\n', ''),
    'the way back keeps the new delays': ('    if (back) result = delays_back() || result ? result : ANALOG_REFUSED;', '    if (back) {}'),
    'the way back keeps the PHY\'s trim': ('back ? now.phy_trim : ', ''),
    'the way back has the old trims at the new supply': (WAY_BACK, WAY_BACK.split('    stage(ANALOG_TRIMS | extra);')[1].join(('    stage(ANALOG_TRIMS | extra);', WAY_BACK.split('    stage(ANALOG_TRIMS | extra);')[0]))),
    'the rows are not tried': ('if (all && (round == 0 || round == 3)) wrong += blocks', 'if (0) wrong += blocks'),
    'the high half of 75 is taken as it comes': (' || supply_again != now.vana_75', ''),
    'what the last check left is not looked at': ('    if (round) wrong = blocks', '    if (0) wrong = blocks'),
    'every check writes the same': ('        round++;\n', '        round = i + 1;\n'),
    'PSRAM may be unable to wake': ('now.memory_power != 0xa || ', ''),
    'PSRAM is not tried': ('    if (!result && !memory_good(back ? 2 : 1, true)) result', '    if (0) result'),
    'nothing is undone': ('out->intact = go(true) == 0;', 'out->intact = 1;'),
    'the way back leaves the supply up': ('        if (!supply(now.vana, true)) result = ANALOG_REFUSED;\n', ''),
    'the way back has the new trims': ('if (steps[i].number & TRIM && back) set = boot2_trims[trim];', ''),
    'type 7 is taken for type 6': (' || type != 0x0650', ''),
    'a write after a lost page': ('    if (now.no_bus) {}  ', '    if (0) {}  '),
    'a write into a bus that stands': ('may not have arrived */\n        return;\n', '*/\n'),
    'a wait without an end': ('for (uint32_t left = us * 40; left && (end = REG', 'for (uint32_t left = us * 40; (left | 1) && (end = REG'),
    'a table in NOR': ('static struct step steps[] IN_RAM', 'static const struct step steps[]'),
    'a function in NOR': ('ITCM static void clocks_up(void)', 'static __attribute__((noinline)) void clocks_up(void)'),
    'the old trims are not looked at': ('if (is_old != TRIMS || ', 'if ('),
    'other PLLs are not looked at': (' || (clocks[3] & 7) != 2)', ')'),
    'the entry bit is ignored': ('    if (!(out->dll[0] & 0x40))\n', '    if (0)\n'),
}


def checks(elf, boot, blocks, stock, other, other_blocks, ap, symbols, chips):
    """All checks from one or two states, the quick ones first, not yet made: (name, function)."""
    return [('order', lambda: same_order(elf, boot, blocks)),
            ('trial 201 entry, working PSRAM with no observed lock', lambda: trial_201(elf, boot)),
            *((name, lambda name=name: leaves_alone(elf, boot, name)) for name in OTHER_STATES),
            *((f'PMU type {pmu}', lambda pmu=pmu: other_chip(elf, boot, pmu)) for pmu in r.PMUS if pmu != 6),
            ('values', lambda: same_values(elf, *stock)),
            ('order with the memory domain half on', lambda: same_order(elf, half_on(boot), blocks_of(ap, symbols, half_on(boot)))),
            ('values of another chip', lambda: same_values(elf, *other)),
            ('order on it', lambda: same_order(elf, other[0], other_blocks)),
            *((f'PSRAM {number}', lambda chip=chip, values=values: same_values(elf, chip, values)) for number, (chip, values) in enumerate(chips, 1)),
            ('windows', lambda: same_windows(elf, ap, symbols, boot, 60)),
            ('later', lambda: later(elf, boot)),
            *((name, lambda name=name: broken_hardware(elf, chips[1][0] if name == 'delay refused' else boot, name)) for name in FAULTS),  # on that chip they change
            ('a second time', lambda: twice(elf, boot))]


def everything(*state):
    """For the versions with a mistake: the first check that finds something is enough."""
    for name, check in checks(*state): yield name, check()


# ---- the run: independent parts, in one process or in several; the lines are the same and in the same order --------------------------

COMBINATIONS = [(0, fuses) for fuses in FUSE_SETS] + [(seed, FUSE_SETS[seed]) for seed in (1, 2, 3)]
here = {}                               # what one process has built already, for its next part


class Part:
    """What one part says, in order: ('report', name, wrong), ('text', text), ('mistake', name, found), and values for the summary lines."""

    def __init__(self): self.said, self.extra = [], {}
    def report(self, name, wrong): self.said.append(('report', name, wrong))
    def write(self, text): self.said.append(('text', text))
    def flush(self): pass


def setting(options):
    """Stock, BOOT2 images, our analog.c built, each once in a process."""
    if 'ap' not in here:
        here['ap'], here['symbols'] = r.bt_radio.read_ap(Path(options['stock'])), json.loads(Path(options['symbols']).read_text())
        here['source'], here['images'] = (r.ROOT / 'bsp/analog.c').read_text(), [Path(path).read_bytes() for path in options['boot2']]
        here['folder'] = Path(tempfile.mkdtemp(dir=options['folder']))
        here['elf'] = build(here['folder'] / 'ours', here['source'])
    return here['ap'], here['symbols'], here['elf']


def one_state(options):
    """The state the checks from one state start from: BOOT2 1st version, a chip with a correction behind the last one, the kinds of PSRAM."""
    if 'state' not in here:
        ap, symbols, elf = setting(options)
        boot = BootLoader(here['images'][0], 0, fuses={})
        other = BootLoader(here['images'][-1], 1, fuses=FUSE_SETS[1])          # with a correction, and registers that were not all 0 before BOOT2
        psrams = [(chip, stock_values(ap, symbols, chip, {})[0]) for chip in (BootLoader(here['images'][0], ram=ram) for ram in TIMINGS[1:])]
        here['state'] = (elf, boot, blocks_of(ap, symbols, boot), (boot, stock_values(ap, symbols, boot, {})[0]), (other, stock_values(ap, symbols, other, other.fuses)[0]),
                         blocks_of(ap, symbols, other), ap, symbols, psrams)
    return here['state']


def part(job):
    """One part of the run. In whatever process it is, it says the same."""
    options, kind, *arguments = job
    said = Part()
    with contextlib.redirect_stdout(said):
        ap, symbols, elf = setting(options)
        if kind == 'values':                        # one BOOT2, one set of fuses
            number, which = arguments
            seed, fuses = COMBINATIONS[which]
            boot = BootLoader(here['images'][number], seed, fuses=fuses)
            stock, steps = stock_values(ap, symbols, boot, fuses)
            said.report(f'{Path(options["boot2"][number]).parent.name}, seed {seed}, fuse word 8 = {fuses.get(8, 0):04x}', same_values(elf, boot, stock))
            said.extra = {'level': (boot.analog[0x47] & 0xff, stock[0x47] & 0xff), 'clocks': (boot.state(CLOCK), boot.state(NOR + 0x14)), 'steps': steps}
        elif kind == 'stock':                       # its order, empty fuses
            number, steps = arguments
            name, boot = Path(options['boot2'][number]).parent.name, BootLoader(here['images'][number], 0, fuses={})
            blocks, broken = stock_blocks(ap, symbols, boot)
            if steps != sum(not isinstance(at, str) and at >> 12 == 2 for at, _ in blocks['trims']) + 1: said.report('the stock', [f'{steps} writes to chip 2'])
            said.report('the stock keeps the rules of the model', broken)
            said.report(f'{name}: order', same_order(elf, boot, blocks, options['show']))
        elif kind == 'psram':                       # one kind of PSRAM
            number, ram = arguments
            chip = BootLoader(here['images'][number], ram=TIMINGS[ram])
            values = stock_values(ap, symbols, chip, {})[0]
            said.report(f'{Path(options["boot2"][number]).parent.name}, PSRAM {ram}', same_values(elf, chip, values) + same_order(elf, chip, blocks_of(ap, symbols, chip)))
        elif kind == 'metal':                       # the owner's glasses
            number, which = arguments
            metal = r.METALS[which]
            fuses = {word: value for word, value in metal.items() if word != 'metal'}
            chip = BootLoader(here['images'][number], fuses=fuses, metal=metal.get('metal', 0))
            values = stock_values(ap, symbols, chip, fuses)[0]
            said.report(f'{Path(options["boot2"][number]).parent.name}, type 6, {metal}', same_values(elf, chip, values) + same_order(elf, chip, blocks_of(ap, symbols, chip)) +
                        ([] if chip.analog[0] & 15 == metal.get('metal', 0) else ['register 0 has another metal']))
        elif kind == 'after':                       # the PMU may keep its registers over a reset of the chip
            number, = arguments
            boot = BootLoader(here['images'][number], 0, fuses={})
            stock = stock_values(ap, symbols, boot, {})[0]
            again = BootLoader(here['images'][number], analog={**boot.analog, **stock})
            said.report('BOOT2 after the stock', [f'{at:04x} is {again.analog[at]:04x}, not {boot.analog[at]:04x}' for at in (*TRIMS, *VANA) if again.analog[at] != boot.analog[at]])
            said.report('ours after the stock and BOOT2', same_values(elf, again, stock_values(ap, symbols, again, {})[0]))
        elif kind == 'checks':                      # some of the checks from one state
            state = one_state(options)
            listed = checks(*state)
            for index in arguments[0]: said.report(listed[index][0], listed[index][1]())
            said.extra = {'checks': len(listed)}
        elif kind == 'whole':                       # the test of PSRAM as in the image
            boot, chip = one_state(options)[1], one_state(options)[3]
            whole = build(here['folder'] / 'whole', here['source'], {})
            said.report('with the whole test of PSRAM, as in the image', same_values(whole, *chip) + later(whole, boot, 0x10000))
            for line in (11, 12, 13, 14, 18, 22, 25): said.report(f'address line {line}', broken_hardware(whole, boot, f'address line {line}'))
        elif kind == 'windows':
            said.report('windows', same_windows(elf, ap, symbols, one_state(options)[1], 600))
        elif kind == 'search':                      # other PSRAMs, against the stock's whole start of PSRAM
            end, wrong = same_search(elf, ap, symbols, one_state(options)[1], arguments[0])
            said.report(f'PSRAM with other windows, {arguments[0]}', wrong)
            said.extra = {'end': end}
        elif kind == 'acted':
            hooks = build(here['folder'] / 'hooks', here['source'], LITTLE, '-DBOOT_TEST_HOOKS=1')
            for what in ACTED: said.report(f'acted failure {what}', acted(hooks, one_state(options)[1], what))
        elif kind == 'mistake':                     # one version with a mistake: some check must find it
            number, name = arguments
            old, new = MISTAKES[name]
            if here['source'].count(old) != 1: raise RuntimeError(f'{name}: {here["source"].count(old)} places in analog.c')
            found = ''
            try:
                wrong_elf = build(here['folder'] / f'mistake{number}', here['source'].replace(old, new), LITTLE, '-Wno-unused', '-Wno-unused-value')
                for check, wrong in everything(wrong_elf, *one_state(options)[1:]):
                    if wrong:
                        found = f'{check}: {wrong[0][:110]}'
                        break
            except RuntimeError as error: found = str(error)
            said.said.append(('mistake', name, found))
    said.extra['met'] = set(r.armv81m.met)
    return said.said, said.extra


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('stock', type=Path)
    parser.add_argument('symbols', type=Path)
    parser.add_argument('boot2', type=Path, nargs='+')
    parser.add_argument('--quick', action='store_true', help='without the versions with a mistake')
    parser.add_argument('--show', action='store_true')
    parser.add_argument('--jobs', type=int, default=1,
                        help='processes, at most %d here; others may need the cores. The lines are the same with any number, in the same order' % max(1, (os.cpu_count() or 2) - 2))
    arguments = parser.parse_args()
    failed, met = 0, set()

    with tempfile.TemporaryDirectory() as folder:
        options = {'stock': str(arguments.stock), 'symbols': str(arguments.symbols), 'boot2': [str(path) for path in arguments.boot2], 'show': arguments.show, 'folder': folder}
        count = len(checks(*[None] * 8, [(None, None)] * (len(TIMINGS) - 1)))
        chunks = [list(range(count))[i::8] for i in range(8)]
        jobs = [(options, 'checks', chunk) for chunk in chunks]                                               # the slowest first
        jobs += [(options, 'mistake', number, name) for number, name in enumerate(MISTAKES)] if not arguments.quick else []
        for number in range(len(arguments.boot2)):
            jobs += [(options, 'values', number, which) for which in range(len(COMBINATIONS))]
            jobs += [(options, 'psram', number, ram) for ram in range(1, len(TIMINGS))] + [(options, 'metal', number, which) for which in range(len(r.METALS))]
            jobs += [(options, 'after', number)]
        jobs += [(options, 'whole'), (options, 'windows'), (options, 'acted')] + [(options, 'search', seed) for seed in range(40)]
        stock_jobs = [(options, 'stock', number, None) for number in range(len(arguments.boot2))]

        if arguments.jobs > 1:
            pool = multiprocessing.get_context('spawn').Pool(arguments.jobs)
            results = dict(zip(map(repr_job, jobs), pool.map(part, jobs, chunksize=1)))
        else:
            pool, results = None, {repr_job(job): part(job) for job in jobs}
        steps = {number: results[repr_job((options, 'values', number, 0))][1]['steps'] for number in range(len(arguments.boot2))}
        stock_jobs = [(options, 'stock', number, steps[number]) for number in range(len(arguments.boot2))]
        results.update(zip(map(repr_job, stock_jobs), pool.map(part, stock_jobs, chunksize=1) if pool else [part(job) for job in stock_jobs]))
        if pool: pool.close(), pool.join()

        def tell(job):
            nonlocal failed
            said, extra = results[repr_job(job)]
            met.update(extra['met'])
            for kind, *rest in said:
                if kind == 'text': print(rest[0], end='')
                elif kind == 'report':
                    name, wrong = rest
                    failed += bool(wrong)
                    if wrong or arguments.show: print(f'  {name}: {"; ".join(wrong)[:1500] if wrong else "good"}')
                else:
                    name, found = rest
                    failed += not found
                    print(f'  mistake "{name}": {found or "NOT FOUND"}')
            return extra

        for number, path in enumerate(arguments.boot2):
            levels = [tell((options, 'values', number, 0))['level']]
            tell(stock_jobs[number])
            for ram in range(1, len(TIMINGS)): tell((options, 'psram', number, ram))
            for which in range(len(r.METALS)): tell((options, 'metal', number, which))
            tell((options, 'after', number))
            for which in range(1, len(COMBINATIONS)):
                extra = tell((options, 'values', number, which))
                levels.append(extra['level'])
            print(f'{path.parent.name}: clocks {extra["clocks"][0]:08x}, NOR {extra["clocks"][1]:08x}; vana BOOT2 > stock:', ' '.join(f'{a:02x}>{b:02x}' for a, b in sorted(set(levels))))
        said = [[] for _ in range(count)]
        for chunk in chunks:
            for index, entry in zip(chunk, results[repr_job((options, 'checks', chunk))][0]): said[index].append(entry)
            met.update(results[repr_job((options, 'checks', chunk))][1]['met'])
        for entries in said:
            for kind, *rest in entries:
                if kind == 'text': print(rest[0], end='')
                else:
                    failed += bool(rest[1])
                    if rest[1] or arguments.show: print(f'  {rest[0]}: {"; ".join(rest[1])[:1500] if rest[1] else "good"}')
        for job in ((options, 'whole'), (options, 'windows')): tell(job)
        ends = {'taken': 0, 'refused': 0}
        for seed in range(40): ends[tell((options, 'search', seed))['end']] += 1
        print(f'40 other PSRAMs: {ends}')
        if min(ends.values()) < 5:
            failed += 1
            print(f'  other PSRAMs: {ends}')
        tell((options, 'acted'))
        print(f'{count} checks from one state')
        if not arguments.quick:
            for number, name in enumerate(MISTAKES): tell((options, 'mistake', number, name))
    unknown = r.armv81m.left(met)
    print(f'instructions the model takes for others: {unknown}' if unknown else f'{len(met)} different 32-bit instructions executed, all known')
    failed += bool(unknown)
    print('FAILED' if failed else 'good')
    sys.exit(1 if failed else 0)


def repr_job(job): return repr(job[1:])


def blocks_of(ap, symbols, boot): return stock_blocks(ap, symbols, boot)[0]


if __name__ == '__main__':
    main()
