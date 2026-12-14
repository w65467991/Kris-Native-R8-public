#!/usr/bin/env python3
"""Compares, access by access, how the stock 1.0.4.12 AP and bsp/bt.c start the Bluetooth radio core.

  registers.py STOCK SYMBOLS BOOT2 [--show] [--seed N]... [--pmu TYPE]... [--jobs N]

--jobs N runs the starts in N processes: the same lines in the same order.

STOCK is the folder of the unpacked 1.0.4.12 package (or its nuttx_ap.bin), SYMBOLS the stock-symbols.json made from it,
BOOT2 a nuttx_ota.bin (1.0.7.x; the boot loader that starts the AP). Needs arm-none-eabi-gcc and the Python packages unicorn and
pyelftools. A few seconds for each seed, no Renode.

The stock's own code (hal_chipid_init, pmu_boot_init, pmu_open, btdrv_start_bt) and ours (bt_start, compiled for the
target) run in a CPU emulator against one model of the registers: every register keeps what is written, and before that it
reads as zero (seed 0) or as a random number that is the same for both sides, so that a missing or superfluous bit in a
read-modify-write shows. Both begin with the analog registers as the boot loader leaves them. The differences that are allowed
are named in EXPLAINED; any other access is an error, and so is a radio register that ends up with another value, a write to flash
and any access to a flash controller or to the registers of the BTH core (0x5xxxxxxx), whose flash chip the rollback needs.

All of it for each type of power chip: the older ones take shorter frames, and the model counts every frame of the wrong length.
BOOT2 stops in an assertion with types 0 and 3, as the stock does. With type 7, and with type 4 when the registers are random, it prints
something, and this model cannot follow its printing code. Type 7 is therefore tried with what it leaves for type 6, type 4 with zeros only.

What this cannot show: whether the silicon wants more than the stock's accesses, and its timing. docs/hw/bt.md, section 8."""

import argparse
import contextlib
import difflib
import io
import json
import multiprocessing
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import zlib

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_HOOK_CODE, UC_HOOK_MEM_WRITE, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn.arm_const import (UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_SP, UC_CPU_ARM_CORTEX_M33)

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path[:0] = [str(ROOT / 'bsp'), str(ROOT / 'tests')]
import armv81m  # noqa: E402
import bt_radio  # noqa: E402

BT_OTHER_PMU = -9
STOP, IRQ_RETURN = 0x0f000000, 0x0f000010
BUS, FUSES, FLAGS, FLAGS_CLEAR, TAKEN = 0x4000a000, 0x4008e000, 0x40000140, 0x40000144, 0x6e030054
COUNTERS = (0x40000288, 0x40080050)
HARDWARE_LOCKS = [*range(0x400000c0, 0x400000e0, 4), *range(0x40080100, 0x40080140, 4)]
STATUS = (0x40085000, 0x40080000)       # power state, chip revision: polled, so they read 0
CHIPS = {0x7000: 0x1700, 0x0002: 0x0000, 0x5051: 0x0050}        # as in the emulator; registers 0 and 1 = the PMU's type
PMUS = {6: (0x18f0, 0x0650), 7: (0x18f0, 0x1050), 0: (0x1830, 0), 1: (0x1850, 0), 2: (0x1860, 0), 3: (0x1880, 0), 4: (0x1890, 0), 5: (0x18a0, 0)}    # read_hw_metal_id 0x101912c0


class Machine:
    """CPU, memory and registers. `trace` holds (kind, address, value) of everything that leaves the CPU."""

    def __init__(self, seed, analog=None, pmu=6, fuses=None, metal=None):
        metal = (analog or {}).get(0, 0) & 15 if metal is None else metal     # register 0 bits 0-3: the power chip's metal revision, kept from the machine before
        self.fuses = fuses or {}        # 16-bit words by number
        self.uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        self.uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M33)
        self.seed, self.trace, self.regs, self.stubs = seed, [], {}, {}
        self.starting = False           # before the radio start only the analog registers are random: boot code waits for clocks
        self.analog = dict(analog or {})
        self.analog.update(CHIPS)
        self.analog[0], self.analog[1] = PMUS[pmu][0] | metal, PMUS[pmu][1]
        self.short = pmu < 6            # chips 0 and 3 take 25-bit frames then (hal_analogif_reg_write 0x106d30), the others always 29
        self.wrong_frames = []          # written with the other length: would reach another register, or none
        self.select, self.reply, self.ready, self.page = 0, 0, False, {}
        self.ticks, self.steps, self.limit = 1000, 0, 5_000_000
        self.enabled, self.pending, self.events, self.saved = 0, 0, [], None
        self.sent_handler, self.received_handler = [0] * 4, [0] * 4
        self.last, self.repeated = None, 0
        for start, size in ((0, 0x200000), (STOP, 0x1000), (0x10000000, 0x1000000), (0x18000000, 0x1000000),
                            (0x20000000, 0x3c00000), (0x23c00000, 0x400000), (0x30000000, 0x1000000),
                            (0x38000000, 0x1000000), (0x68000000, 0x500000)):
            self.uc.mem_map(start, size)
        for start, size in ((0x40000000, 0x800000), (0x50000000, 0x1000000), (0x6d000000, 0x100000), (0x6e000000, 0x200000),
                            (0x6f000000, 0x100000), (0xe0000000, 0x100000)):
            self.uc.mmio_map(start, size, lambda uc, at, n, base: self.read(base + at, n), start,
                             lambda uc, at, n, value, base: self.write(base + at, n, value), start)
        self.uc.mem_write(STOP, b'\xfe\xe7' * 16)
        self.newer = armv81m.install(self.uc)       # what a Cortex-M55 has and the model has not; it stops at what it does not know
        self.uc.hook_add(UC_HOOK_CODE, self.code)
        for start, end in ((0x68000000, 0x684fffff), (0x23c00000, 0x23c1ffff)):
            self.uc.hook_add(UC_HOOK_MEM_WRITE, lambda uc, kind, at, n, value, user:
                             self.bytes_written(at, (value & ((1 << 8 * n) - 1)).to_bytes(n, 'little')), begin=start, end=end)
        for start, end in ((0x10000000, 0x10ffffff), (0x30000000, 0x30ffffff)):         # flash windows; the BTH chip's are not mapped at all
            self.uc.hook_add(UC_HOOK_MEM_WRITE, lambda uc, kind, at, n, value, user: self.trace.append(('write to flash', at, value)),
                             begin=start, end=end)
        self.set(13, 0x203f0000)

    # registers of the CPU
    def get(self, n): return self.uc.reg_read({13: UC_ARM_REG_SP, 14: UC_ARM_REG_LR, 15: UC_ARM_REG_PC}.get(n, UC_ARM_REG_R0 + n))
    def set(self, n, value): self.uc.reg_write({13: UC_ARM_REG_SP, 14: UC_ARM_REG_LR, 15: UC_ARM_REG_PC}.get(n, UC_ARM_REG_R0 + n), value & 0xffffffff)
    def memory(self, at, n): return bytes(self.uc.mem_read(at, n))
    def word(self, at): return struct.unpack('<I', self.memory(at, 4))[0]
    def bytes_written(self, at, data): self.trace += [('memory', at + i, byte) for i, byte in enumerate(data)]

    def initial(self, at, bits):
        return zlib.crc32(struct.pack('<II', self.seed, at)) & ((1 << bits) - 1) if self.seed and (bits == 16 or self.starting) else 0

    def fuse(self, word): return self.fuses.get(word, self.initial(word | 0xf0000, 32))

    # ---- registers outside
    def read(self, at, n):
        value = self.read_word(at & ~3)
        return value if n == 4 else value >> 8 * (at & 3) & ((1 << 8 * n) - 1)

    def read_word(self, at):
        self.repeated = self.repeated + 1 if at == self.last else 0
        self.last = at
        if at == BUS + 0xc: return 7 if self.ready else 3
        if at == BUS + 8:
            self.ready = False
            return self.reply
        if at in (BUS, BUS + 4): return self.regs.get(at, 0)
        if at in HARDWARE_LOCKS: return 1
        if at in COUNTERS:
            self.ticks += 1
            return self.ticks
        if at == FUSES: return self.fuse(self.regs.get(FUSES + 4, 0) & 0xff)
        if at in (FLAGS, FLAGS_CLEAR): return self.enabled | self.pending
        if self.repeated > 40 and self.repeated & 1: return 0xffffffff          # somebody waits for a bit
        value = self.regs.get(at, 0 if at in STATUS or at >> 16 == 0xe000 or at >> 12 == BUS >> 12 else self.initial(at, 32))
        if at >> 16 != 0xe000: self.trace.append(('read', at, value))
        return value

    def write(self, at, n, value):
        if n != 4:
            shift, mask = 8 * (at & 3), ((1 << 8 * n) - 1) << 8 * (at & 3)
            value, at = self.regs.get(at & ~3, 0) & ~mask | value << shift & mask, at & ~3
        if at == BUS + 4: self.select = value >> 7 & 15
        if at == BUS + 8: return self.bus_frame(value)
        if at in HARDWARE_LOCKS: return
        if at == FLAGS:
            self.enabled |= value & 0xff00
            for channel in range(4):
                if value & 0x10 << channel: self.take(channel)
        elif at == FLAGS_CLEAR:
            self.enabled &= ~(value & 0xff00)
            self.pending &= ~((value & 15) << 28)
        elif at == TAKEN:
            for channel in (0, 1):
                if value & 0x40000 << channel: self.pending &= ~(1 << 24 + channel)
        self.regs[at] = value
        if at >> 16 != 0xe000 and at >> 12 != BUS >> 12: self.trace.append(('write', at, value))

    def bus_frame(self, frame):         # analog registers: 10 (or 8) bits of address, page in register 0, chip select
        self.ready, self.reply = True, 0
        short, length = self.short and self.select in (0, 3), self.regs.get(BUS, 0) >> 16 & 31
        number, value, reads, page = ((frame >> 16 & 0xff, frame & 0xffff, frame & 1 << 24, 8) if short else
                                      (frame >> 18 & 0x3ff, frame >> 2 & 0xffff, frame & 1 << 28, 10))
        if length != (24 if short else 28):                                     # what the type is asked for with is always 29 bits
            if length != 28 or frame != 1 << 28: self.wrong_frames.append((self.select, length + 1, frame))
            return
        if not reads and not number and value & 0xff8f == 0xa000:
            self.page[self.select] = value >> 4 & 3
            return
        at = self.select << 12 | self.page.get(self.select, 0) << page | number
        if reads:
            value = self.analog.get(at, self.initial(at, 16))
            if at == 0x4f: value = value & ~0xc0 | 0x40                         # PMU fuses: done
            self.reply = value if short else value << 2
            self.trace.append(('analog read', at, value))
        else:
            if at not in (0, 1): self.analog[at] = value         # the power chip's number stays: the stock reads it after BOOT2 has written 5fee there
            self.trace.append(('analog write', at, value))

    def take(self, channel):            # the radio core reads our list of packets at once
        self.pending |= 1 << 28 + channel
        head = self.word(0x68004004 + 8 * channel)
        at = self.word(head) if head else 0
        for _ in range(16):
            if not at: break
            following, kind, size, data = struct.unpack('<4I', self.memory(at, 16))
            packet = self.memory(data, size)
            self.trace.append((f'packet {channel}', kind & 255, packet.hex()))
            if not channel and packet[0] == 1:
                version = bytes((0, 12, 0x81, 0x34, 12, 0xd9, 2, 1, 0)) if packet[1:3] == b'\x01\x10' else b'\0'
                self.events.append(bytes((4, 14, len(version) + 3, 5)) + packet[1:3] + version)
            at = following

    # ---- interrupts: delivered inside delays and when interrupts are allowed again
    def next_handler(self):
        if not self.pending & 1 << 24 and self.events:
            event, at, data = self.events.pop(0), 0x6800b204, 0x68016014
            self.uc.mem_write(at, struct.pack('<4I', 0, 0, len(event), data))
            self.uc.mem_write(data, event)
            self.uc.mem_write(0x68004000, struct.pack('<I', at))
            self.pending |= 1 << 24
        for channel in range(4):
            for shift, bit, handlers in ((0x100, 24, self.received_handler), (0x1000, 28, self.sent_handler)):
                if self.enabled & shift << channel and self.pending & 1 << bit + channel and handlers[channel]: return handlers[channel]
        return None

    def deliver(self, back=None):
        handler = None if self.saved else self.next_handler()
        if not handler: return False
        self.saved = [self.get(i) for i in range(15)], back if back is not None else self.get(14)
        self.set(14, IRQ_RETURN | 1)
        self.uc.reg_write(UC_ARM_REG_PC, handler | 1)
        return True

    def interrupt_return(self):
        handler = self.next_handler()
        if handler:
            self.set(14, IRQ_RETURN | 1)
            self.uc.reg_write(UC_ARM_REG_PC, handler | 1)
            return
        (registers, back), self.saved = self.saved, None
        for i, value in enumerate(registers): self.set(i, value)
        self.uc.reg_write(UC_ARM_REG_PC, back | 1)

    # ---- code
    def code(self, uc, at, n, user):
        self.steps += 1
        if self.steps > self.limit: raise RuntimeError(f'does not come to an end, pc {at:#x}')
        if at == STOP: return uc.emu_stop()
        if at == IRQ_RETURN: return self.interrupt_return()
        stub = self.stubs.get(at)
        if stub:
            result = stub(self)
            if result != 'run':
                if result is not None: self.set(0, result)
                uc.reg_write(UC_ARM_REG_PC, self.get(14) | 1)

    def call(self, address, *arguments):
        for i, value in enumerate(arguments): self.set(i, value)
        self.set(14, STOP | 1)
        try:
            self.uc.emu_start(address | 1, STOP)
        except UcError as error:
            raise RuntimeError(f'{error} at {self.get(15):#x}, called from {self.get(14):#x}') from error
        return self.get(0)


class Stock(Machine):
    def __init__(self, ap, symbols, seed, analog, pmu=6):
        super().__init__(seed, analog, pmu)
        self.names = {}
        for entry in symbols['entries']: self.names.setdefault(entry['name'], entry['address'] & ~1)
        self.uc.mem_write(0x10190000, ap)
        self.uc.mem_write(0x30190000, ap)
        for start, end, offset in symbols['segments']: self.uc.mem_write(start, ap[offset:offset + end - start])
        self.uc.mem_write(0x30ffc000, b'\xff' * 0x4000)         # no factory records: both sides take the defaults

        def wait(machine):
            machine.ticks += 100
            machine.trace.append(('wait', 0, 0))
            return 'run' if machine.deliver() else 0

        def copy(machine):
            to, size = machine.get(0), machine.get(2)
            data = machine.memory(machine.get(1), size) if size else b''
            machine.uc.mem_write(to, data)
            if size > 4096: machine.trace.append(('program', to, zlib.crc32(data)))
            elif 0x68000000 <= to < 0x68500000 or 0x23c00000 <= to < 0x23c20000: machine.bytes_written(to, data)
            return to

        def fill(machine):
            to, data = machine.get(0), bytes([machine.get(1) & 255]) * machine.get(2)
            machine.uc.mem_write(to, data)
            if 0x68000000 <= to < 0x68500000 or 0x23c00000 <= to < 0x23c20000: machine.bytes_written(to, data)
            return to

        def failed(machine): raise RuntimeError(f'assertion in the stock, called from {machine.get(14):#x}')

        for name, stub in {**dict.fromkeys(('osDelay', 'hal_sys_timer_delay', 'hal_sys_timer_delay_us', 'hal_sys_timer_delay_ns'), wait),
                           **dict.fromkeys(('memcpy', 'memmove', '__aeabi_memcpy'), copy), 'memset': fill, '__assert': failed,
                           **dict.fromkeys(('hal_trace_printf', 'hal_trace_dump', 'int_lock', 'int_unlock', 'hal_memsc_unlock', 'hal_memsc_aon_unlock',
                                            'osTimerStart', 'osTimerStop', 'hal_sysfreq_req', 'hal_trace_crash_dump_register'), lambda m: 0),
                           **dict.fromkeys(('hal_memsc_lock', 'hal_memsc_aon_lock', 'osTimerCreate', 'osTimerNew'), lambda m: 1),
                           **dict.fromkeys(('hal_dma_get_chan', 'hal_audma_get_chan', 'hal_gpdma_get_chan'), lambda m: 0xff)}.items():
            for alias in (name, f'__{name}_veneer', f'____{name}_veneer'):
                if alias in self.names: self.stubs[self.names[alias]] = stub
        self.sent_handler = [self.names[f'hal_intersys{i}_tx_irq_handler'] for i in range(4)]
        self.received_handler = [self.names[f'hal_intersys{i}_rx_irq_handler'] for i in range(4)]
        self.stubs[0x105904d4] = lambda m: (m.deliver(0x105904ce), 'run')[1]    # btdrv's loop that waits for an answer

    def start(self):
        marks = []                      # pmu_open gives VUSB its voltage: module 5, 0x10193a52
        for at in (0x10193a52, 0x10193a56): self.stubs[at] = lambda m: (marks.append(len(m.trace)), 'run')[1]
        for name in ('hal_analogif_open', 'hal_chipid_init', 'pmu_boot_init', 'pmu_open'): self.call(self.names[name])
        self.supply = [entry for entry in self.trace[slice(*marks)] if entry[0] == 'analog write']
        self.regs = {at: value for at, value in self.regs.items() if at >> 12 == BUS >> 12}     # the rest as ours finds it
        self.trace, self.starting = [], True
        self.call(self.names['btdrv_start_bt'])


PORT = '''
#include <string.h>
#include "bt.h"
#define CALL(...) __attribute__((noinline)) __VA_ARGS__
CALL(void bt_port_delay_us(uint32_t us)) { __asm volatile("nop; nop" :: "r"(us)); }
CALL(uint32_t bt_port_lock(void)) { __asm volatile("nop; nop; nop"); return 0; }
CALL(void bt_port_unlock(uint32_t state)) { __asm volatile("nop; nop; nop; nop" :: "r"(state)); }
CALL(void bt_port_interrupt(int irq, void (*handler)(void))) { __asm volatile("nop" :: "r"(irq), "r"(handler)); }
CALL(void bt_port_map(uintptr_t at, size_t size, bool device)) { __asm volatile("nop" :: "r"(at), "r"(size), "r"(device)); }
CALL(bool bt_port_fuse(unsigned word, uint16_t *value)) { __asm volatile("nop; nop" :: "r"(word), "r"(value)); return false; }
CALL(void bt_port_copy(uintptr_t to, const void *from, size_t size)) { __asm volatile("nop" :: "r"(to), "r"(from), "r"(size)); }
void *memcpy(void *to, const void *from, size_t n) { char *a = to; const char *b = from; while (n--) *a++ = *b++; return to; }
void *memset(void *to, int value, size_t n) { char *a = to; while (n--) *a++ = (char)value; return to; }
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int memcmp(const void *a, const void *b, size_t n)
{ const unsigned char *x = a, *y = b; for (; n--; x++, y++) if (*x != *y) return *x - *y; return 0; }
CALL(static void packet(void *context, const uint8_t *p, size_t n)) { __asm volatile("nop" :: "r"(context), "r"(p), "r"(n)); }
CALL(static void event(void *context, unsigned events)) { __asm volatile("nop" :: "r"(context), "r"(events)); }
const struct bt_client test_client = {packet, event, 0};
volatile const uint16_t *const test_trims = bt_status.trims;
volatile const uint16_t *const test_vusb = bt_status.vusb;
_Static_assert(offsetof(struct bt_status, vusb_stock) == offsetof(struct bt_status, vusb) + 4 && offsetof(struct bt_status, vusb_agrees) == offsetof(struct bt_status, vusb) + 5 &&
               offsetof(struct bt_status, vusb_fuse) == offsetof(struct bt_status, vusb) + 6, "as read below");
'''


def build(folder, program):
    """bsp/bt.c for the target with stubs for the port; the same sources that go into the image."""
    (folder / 'port.c').write_text(PORT)
    (folder / 'string.h').write_text('#include <stddef.h>\nvoid *memcpy(void *, const void *, size_t);\nvoid *memset(void *, int, size_t);\n'
                                     'size_t strlen(const char *);\nint memcmp(const void *, const void *, size_t);\n')
    (folder / 'bt_radio.bin').write_bytes(program)
    flags = ['-march=armv8.1-m.main', '-mthumb', '-mfloat-abi=soft', '-std=gnu11', '-Os', '-ffreestanding', '-Wall', '-Wextra', '-Werror',
             '-fno-builtin', '-fno-tree-loop-distribute-patterns', f'-I{ROOT}/bsp', f'-I{folder}', f'-Wa,-I{folder}']
    # bt.c's own NuttX port is under #ifdef __NuttX__
    subprocess.run(['arm-none-eabi-gcc', *flags, '-nostdlib', '-Wl,-Ttext=0x10190000,-Tdata=0x20100500,-e,bt_start,--undefined=test_client',
                    folder / 'port.c', ROOT / 'bsp/bt.c', ROOT / 'bsp/bt_radio.S', '-lgcc', '-o', folder / 'ours.elf'], check=True, cwd=folder)
    return folder / 'ours.elf'


class Ours(Machine):
    def __init__(self, elf, seed, analog, pmu=6):
        super().__init__(seed, analog, pmu)
        with open(elf, 'rb') as file:
            image = ELFFile(file)
            for part in image.iter_segments():
                if part['p_type'] == 'PT_LOAD' and part['p_filesz']: self.uc.mem_write(part['p_paddr'], part.data())
            self.names = {s.name: s['st_value'] & ~1 for s in image.get_section_by_name('.symtab').iter_symbols() if s.name}
        self.uc.mem_write(0x30fee000, b'\xff' * 0x12000)
        self.misread = 0                # bits of fuse word 0x19 that come out wrong, or 'fails'
        started = []

        def wait(machine):
            machine.ticks += 100
            machine.trace.append(('wait', 0, 0))
            return 'run' if machine.deliver() else 0

        def interrupt(machine):
            number, handler = machine.get(0), machine.get(1) & ~1
            if number in (102, 103): machine.sent_handler[number - 102] = handler
            if number in (104, 105): machine.received_handler[number - 104] = handler
            started.append(number)
            return 0

        def copy(machine):
            data = machine.memory(machine.get(1), machine.get(2))
            machine.uc.mem_write(machine.get(0), data)
            machine.trace.append(('program', machine.get(0), zlib.crc32(data)))
            return 0

        def fuse(machine):              # io_fuse() in input.c: tests/display/compare.py
            if machine.misread == 'fails' and machine.get(0) == 0x19: return 0
            value = machine.fuse(machine.get(0)) ^ (machine.misread if machine.get(0) == 0x19 else 0)
            machine.uc.mem_write(machine.get(1), struct.pack('<H', (value | value >> 16) & 0xffff))
            return 1

        self.stubs.update({self.names['bt_port_fuse']: fuse, self.names['bt_port_delay_us']: wait, self.names['bt_port_lock']: lambda m: 0,
                           self.names['bt_port_unlock']: lambda m: 'run' if started and m.deliver() else 0,
                           self.names['bt_port_interrupt']: interrupt, self.names['bt_port_map']: lambda m: 0,
                           self.names['bt_port_copy']: copy})

    def start(self, wanted=0):
        self.starting = True
        result = self.call(self.names['bt_start'], self.names['test_client'])
        result -= (result >> 31) << 32
        if result != wanted: raise RuntimeError(f'bt_start returns {result}, not {wanted}')


def boot_loader(image, seed, pmu=6, fuses=None, metal=0):
    """The analog registers after BOOT2's start code (it runs from its first instruction until the PMU is set up)."""
    machine = Machine(seed, pmu=pmu, fuses=fuses, metal=metal)
    machine.uc.mem_write(0x10040000, image)
    machine.uc.mem_write(0x30040000, image)
    machine.set(13, 0x202fffe0)
    for at in (0x10040062, 0x100000, 0x100018): machine.stubs[at] = lambda m: (m.uc.emu_stop(), 'run')[1]    # its memcpy and memset: in the PSRAM start, after the part we want
    machine.uc.emu_start(0x10040015, 0xffffffff)
    written = sum(kind == 'analog write' for kind, _, _ in machine.trace)
    if written < 300 and pmu == 6: raise RuntimeError(f'boot loader: only {written} analog writes')
    return machine.analog


# ---- comparison ------------------------------------------------------------------------------------------

CODEC_CLOCK = (0x2c0f, 8)       # clock buffer for the codec and the USB PLL (pmu_usbpll_codec_clock_buf_config): not the radio's
CORE_SUPPLY = {0x0d, 0x46, 0x72, 0x74, 0x115}
VUSB = 0x8a, 0x8b, 0x73
TRIMS = {0x2c16: 0x3e00, 0x2c18: 0xf380, 0x2c2b: 0x0fff, 0x2c2a: 0x01ff, 0x2c15: 0xf000, 0x2c28: 0x0fff, 0x75: 0x00ff, 0x47: 0xffff}  # the stock AP sets these at its start; ours in analog.c, with type 6
PSRAM_PHY = {0x5089: 0x1f00}    # the same; bt.c does not look at it
VUSB_FUSES = [{0x19: value << 6} for value in (31, 32 | 31, 1, 32 | 1, 17, 32 | 10)]   # corrections of one chip: bits 6-10, sign bit 11
# The owner's glasses (firmware 108 says so): type 6, metal 1, long frames. Metal 1 in bits 0-3 of register 0, or there 0 and fuse word 0x15 bits 12-14;
# the chip's own metal (bits 0-2 of that word) 1 decides VUSB in BOOT2
METALS = [{'metal': 1}, {0x15: 0x1000}, {0x15: 0x0001}, {'metal': 1, 0x15: 0x0001}, {0x15: 0x1001}]
NEW_CHIP = {0x15: 4}            # revision of the chip in bits 0-2: from 4 on BOOT2 has the stock's VUSB already. Bits 12-14, of the PMU: no difference for the radio
def some_fuses(seed):
    numbers = random.Random(seed)
    return {word: numbers.randrange(1 << 16) for word in range(64) if word != 0x15}


ALL_FUSES = [some_fuses(1), {word: 0xffff for word in range(64) if word != 0x15}]
EXPLAINED = {
    'stock: raises the core supply around a fuse read, ours does not': lambda side, kind, at, value:
        side == 'stock' and kind.startswith('analog') and at in CORE_SUPPLY or (side, kind, at) == ('stock', 'analog write', 0x2ed),
    'stock: reads the chip numbers again for its log (btdrv_common_init)': lambda side, kind, at, value:
        side == 'stock' and (kind == 'analog read' and at in (0, 1, 2) or (kind, at) == ('read', 0x40080000)),
    'ours: opens the analog bus and checks who answers': lambda side, kind, at, value:
        side == 'ours' and (kind == 'write' and at in (0x40000008, 0x40000010, 0x40000040, 0x40000048) or
                            kind == 'read' and at == 0x40000000 or kind == 'analog read' and at in (0x7000, 0x0000, 0x0001)),
    'ours: gives VUSB its voltage; the stock AP did at its own start (compared on its own)': lambda side, kind, at, value:
        side == 'ours' and kind.startswith('analog') and at in VUSB,
    'ours: looks at what was to be set before (pmu_rf_ana_init; ours: analog.c), changes nothing': lambda side, kind, at, value:
        side == 'ours' and kind == 'analog read' and at in TRIMS,
    'stock: reads fuse words 0x15 (chip revision) and 0x32 here, ours 0x19 and 0x32 through io_fuse(), compared elsewhere; waits': lambda side, kind, at, value:
        side == 'stock' and kind == 'write' and at == FUSES + 4 or kind == 'wait',
    'the stock closes both channels after the start; the host on another core opens channel 0 again. Ours stay open': lambda side, kind, at, value:
        side == 'stock' and kind == 'write' and at == FLAGS_CLEAR,
    'the stock tells the radio core to stay awake before each block of memory, ours once for all of them': lambda side, kind, at, value:
        kind == 'packet 1' or kind == 'memory' and 0x23c0b000 <= at < 0x23c0b300 or kind == 'write' and (at, value) == (FLAGS, 0x20),
}


def sent_work(entry):           # the "sent" interrupt: when it comes relative to the rest is free
    kind, at, value = entry
    return (kind == 'write' and at == FLAGS_CLEAR and value & 15 or kind == 'memory' and 0x23c0b000 <= at < 0x23c0b300 or
            kind == 'read' and at in (FLAGS, FLAGS_CLEAR))


def lines(trace):
    for kind, at, value in trace:
        if kind == 'memory' and 0x23c06838 <= at < 0x23c0b158: continue         # packet bytes: compared as packets
        if not sent_work((kind, at, value)): yield kind, at, value


def compare(stock, ours, show, pmu):
    a, b = ([entry for entry in lines(trace) if not (pmu in (1, 2) and entry[0].startswith('analog') and entry[1] == 0x0c)] for trace in (stock, ours))
    counts, wrong = dict.fromkeys(EXPLAINED, 0), []
    for tag, a0, a1, b0, b1 in difflib.SequenceMatcher(None, a, b, autojunk=False).get_opcodes():
        if tag == 'equal': continue
        for side, part in (('stock', a[a0:a1]), ('ours', b[b0:b1])):
            for entry in part:
                for name, test in EXPLAINED.items():
                    if test(side, *entry):
                        counts[name] += 1
                        break
                else: wrong.append((side, *entry))
    if show:
        for side, kind, at, value in wrong[:60]: print(f'    {side:5} {kind} {at:#010x} {value if isinstance(value, str) else hex(value)}')
    return len(a), len(b), counts, wrong


here = {}                               # what one process has built already


def setting(options):
    if 'elf' not in here:
        here['ap'], here['symbols'] = bt_radio.read_ap(Path(options['stock'])), json.loads(Path(options['symbols']).read_text())
        here['elf'] = build(Path(tempfile.mkdtemp(dir=options['folder'])), bt_radio.extract(Path(options['stock'])))
    return here['ap'], here['symbols'], here['elf']


class Options:
    def __init__(self, values): self.__dict__.update(values)


def one_run(options, pmu, seed, fuses):
    """One power chip with one state against the stock: what it prints, and whether it failed."""
    ap, symbols, elf = setting(options)
    options, failed = Options({**options, 'boot2': Path(options['boot2'])}), False
    metal = fuses.get('metal', 0)
    fuses = {word: value for word, value in fuses.items() if word != 'metal'}
    analog = boot_loader(options.boot2.read_bytes(), seed, 6 if pmu == 7 else pmu, fuses, metal)
    stock, ours = Stock(ap, symbols, seed, analog, pmu), Ours(elf, seed, analog, pmu)
    stock.fuses = ours.fuses = fuses
    if pmu in (0, 3):           # pmu_open: assert(!(pmu_type == PMU_CHIP_TYPE_1803 || pmu_type == PMU_CHIP_TYPE_1808))
        try: stock.start()
        except RuntimeError as error: says = str(error)
        else: says = 'runs'
        ours.start(BT_OTHER_PMU)
        written = [entry for entry in ours.trace if entry[0] == 'analog write']
        print(f'PMU {pmu}, seed {seed}: stock: {says}; ours refuses, {len(written)} analog writes')
        failed |= bool(written or ours.wrong_frames or 'assertion' not in says)
        return failed
    stock.start()
    if pmu == 6:                # analog_boot() was there before: tests/bt/analog.py
        for at, bits in (*TRIMS.items(), *PSRAM_PHY.items()): analog[at] = ours.analog[at] = stock.analog[at] & bits | analog.get(at, ours.initial(at, 16)) & ~bits
    ours.start()
    a, b, counts, wrong = compare(stock.trace, ours.trace, options.show, pmu)
    state = {at: stock.analog.get(at, stock.initial(at, 16)) ^ ours.analog.get(at, ours.initial(at, 16))
             for at in sorted(set(stock.analog) | set(ours.analog))}
    state = {at: bits for at, bits in state.items() if bits & ~(0 if pmu == 6 else {**TRIMS, **PSRAM_PHY}.get(at, 0))}
    radio = [at for at in state if (at >> 12 in (2, 5) or at in (*VUSB, 0x0c)) and (at, state[at]) != CODEC_CLOCK]
    print(f'PMU {pmu}, seed {seed}, {f"fuse word 0x19 = {fuses[0x19]:04x}" if fuses else "empty fuses"}{f", fuse word 0x15 = {fuses[0x15]:04x}" if 0x15 in fuses else ""}{f", metal {metal} in register 0" if metal else ""}: stock {a} accesses, ours {b}, {sum(counts.values())} explained, {len(wrong)} unexplained; '
          f'analog registers of the radio that end up different: {len(radio)}; '
          f'frames of the wrong length: stock {len(stock.wrong_frames)}, ours {len(ours.wrong_frames)}')
    flash = [entry for entry in ours.trace if entry[0] == 'write to flash' or entry[0] in ('read', 'write') and
             (entry[1] >> 16 == 0x4019 or entry[1] >> 28 == 5)]         # flash controllers, and all of the BTH core's side
    if flash: print(f'  ours touches a flash chip, its controller or the BTH core: {flash[:5]}')
    supply = [entry for entry in ours.trace if entry[0] == 'analog write' and entry[1] in (*VUSB, 0x0c)]                  # the last one switches it on
    stock.supply += [entry for entry in stock.trace if entry[0] == 'analog write' and entry[1] == 0x0c]
    if supply != stock.supply: print(f'  VUSB: stock {stock.supply}, ours {supply}')
    changed = [at for at in (*TRIMS, *PSRAM_PHY) if ours.analog.get(at) != analog.get(at)]
    if changed: print('  ours changes trims:', *map(hex, changed))
    told = struct.unpack(f'<{len(TRIMS)}H', ours.memory(ours.word(ours.names['test_trims']), 2 * len(TRIMS)))
    found = tuple(analog.get(at, ours.initial(at, 16)) for at in TRIMS)
    if told != found: print('  bt_status.trims says', *map(hex, told), 'there was', *map(hex, found))
    elif options.show: print('  bt_status.trims:', ' '.join(f'{value:04x}' for value in told))
    level, middle = ours.analog.get(0x8a, 0) & 0x1ff, {4: 0x1be, 5: 0x1be, 6: 0x1b0, 7: 0x1a7}.get(pmu)
    if middle and abs(level - middle) > 31: print(f'  VUSB {level:#x} is out of the range the stock can reach')
    says = struct.unpack('<HH?BH', ours.memory(ours.word(ours.names['test_vusb']), 8))
    if pmu in (1, 2): said = says == (0, 0, False, 0, 0)
    elif pmu == 7: said = says == (analog[0x8a] & 0x1ff, stock.analog[0x8a] & 0x1ff, True, 0, 0)
    else: said = says == (analog[0x8a] & 0x1ff, stock.analog[0x8a] & 0x1ff, True, 1, ours.fuse(0x19) & 0xffff | ours.fuse(0x19) >> 16 & 0xffff)
    if not said: print(f'  bt_status.vusb says {says}')
    left = ours.regs.get(BUS)
    if left != 0x1c0100: print(f'  ours leaves the bus set up as {left:#x}: the other drivers speak 29 bits')
    failed |= bool(wrong or radio or flash or changed or told != found or supply != stock.supply or stock.wrong_frames or ours.wrong_frames or left != 0x1c0100 or not said or middle and abs(level - middle) > 31)
    if options.show:
        for name, count in counts.items(): print(f'  {count:5}  {name}')
        print('  other analog registers with another value than after a start of the stock:', ' '.join(f'{at:04x}^{bits:04x}' for at, bits in state.items()))
    return failed


def one_case(options, fuses, misread, level):
    """Type 6 with a fuse word read wrong or another level of BOOT2."""
    ap, symbols, elf = setting(options)
    options, failed = Options({**options, 'boot2': Path(options['boot2'])}), False
    # VUSB comes from BOOT2's level alone: a fuse word that is read wrong, twice in the same way, or not at all changes only what the status says.
    # A level outside both ranges stays as it is and is switched on.
    analog = boot_loader(options.boot2.read_bytes(), 0, 6, fuses)
    if level: analog[0x8a], analog[0x8b] = level
    stock, ours = Stock(ap, symbols, 0, analog, 6), Ours(elf, 0, analog)
    stock.fuses = fuses
    stock.start()
    ours.fuses, ours.misread = fuses, misread
    ours.start()
    written = [entry for entry in ours.trace if entry[0] == 'analog write' and entry[1] in (*VUSB, 0x0c)]
    says = struct.unpack('<HH?BH', ours.memory(ours.word(ours.names['test_vusb']), 8))
    word = 0 if misread == 'fails' else fuses[0x19] ^ misread
    if level: good = [at for _, at, _ in written] == [0x0c] and says == (level[0], level[0], False, 2, word)
    else: good = written == stock.supply + [entry for entry in stock.trace if entry[0] == 'analog write' and entry[1] == 0x0c] and \
        says == (analog[0x8a], stock.analog[0x8a], True, 0 if misread == 'fails' else 2, word)
    failed |= not good
    if not good: print(f'fuse word 0x19 = {fuses[0x19]:04x}, misread {misread}, level {level}: writes {written}, says {says}')
    return failed


def part(job):
    """One part of the run, in whatever process: the same text."""
    options, kind, *arguments = job
    text = io.StringIO()
    with contextlib.redirect_stdout(text):
        failed = (one_run if kind == 'run' else one_case)(options, *arguments)
    return text.getvalue(), failed, set(armv81m.met)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('stock', type=Path)
    parser.add_argument('symbols', type=Path)
    parser.add_argument('boot2', type=Path)
    parser.add_argument('--show', action='store_true', help='print unexplained accesses and how many each explanation covers')
    parser.add_argument('--seed', type=int, action='append', help='default: 0, 1, 2, 3; with other PMUs than type 6 fewer')
    parser.add_argument('--pmu', type=int, action='append', choices=PMUS, help='type of the power chip as the stock counts them; default: all')
    parser.add_argument('--jobs', type=int, default=1,
                        help='processes, at most %d here; others may need the cores. The lines are the same with any number, in the same order' % max(1, (os.cpu_count() or 2) - 2))
    options = parser.parse_args()
    failed, met = False, set()
    with tempfile.TemporaryDirectory() as folder:
        given = {'stock': str(options.stock), 'symbols': str(options.symbols), 'boot2': str(options.boot2), 'show': options.show, 'folder': folder}
        runs = [(pmu, seed, some_fuses(seed) if seed else {}) for pmu in options.pmu or PMUS for seed in options.seed or range({6: 4, 4: 1}.get(pmu, 2))]
        if not options.seed: runs += [(pmu, 0, fuses) for pmu in options.pmu or PMUS if pmu not in (0, 3) for fuses in (VUSB_FUSES + ALL_FUSES if pmu == 6 else VUSB_FUSES[:2] + ALL_FUSES) +
                                           [{**fuses, **NEW_CHIP} for fuses in VUSB_FUSES[4:]]]
        if not options.seed and 6 in (options.pmu or PMUS): runs += [(6, 0, {**fuses, **metal}) for metal in METALS for fuses in VUSB_FUSES[4:]]
        cases = []
        if 6 in (options.pmu or PMUS):
            cases = [(fuses, misread, None) for fuses in (VUSB_FUSES[4], VUSB_FUSES[5], {**VUSB_FUSES[4], **NEW_CHIP}, {**VUSB_FUSES[5], **NEW_CHIP})
                     for misread in ('fails', 0x40, 0x800, fuses[0x19], fuses[0x19] ^ 0xffff)]
            cases += [(VUSB_FUSES[4], 0, level) for level in ((0x150, 0x150), (0x190, 0x190), (0x1d0, 0x1d0), (0x170, 0x171), (0x1b0, 0x170))]
        jobs = [(given, 'run', *run) for run in runs] + [(given, 'case', *case) for case in cases]
        if options.jobs > 1:
            with multiprocessing.get_context('spawn').Pool(options.jobs) as pool: results = pool.map(part, jobs, chunksize=1)
        else: results = [part(job) for job in jobs]
        for (text, wrong, seen), job in zip(results, jobs):
            print(text, end='')
            failed |= wrong
            met |= seen
        if cases: print(f'{len(cases)} starts with a fuse word that is read wrong or not at all, or another level: VUSB as the stock, or left alone, and said so' if not failed else 'FAILED')
    unknown = armv81m.left(met)
    print(f'instructions the model takes for others: {unknown}' if unknown else f'{len(met)} different 32-bit instructions executed, all known')
    sys.exit(1 if failed or unknown else 0)


if __name__ == '__main__':
    main()
