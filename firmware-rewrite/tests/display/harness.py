"""Runs functions of the owner's stock AP image, and our own drivers, on the same models and records every register access.

Unicorn executes the code. Everything from 0x40000000 is answered here: by a small model where the code needs an answer
(panel, LCDC, SPI, I2C, PMU, power domain), otherwise by the value written last. A register nobody wrote reads as the
chosen `fill`, so a run with several fills shows which bits a write keeps.

Needs: pip install unicorn pyelftools, and llvm-objdump. The stock image and its symbols stay outside the repository.
"""
import bisect
import json
import math
import os
from pathlib import Path
import re
import struct
import sys
from collections import Counter
from fractions import Fraction

from elftools.elf.elffile import ELFFile
from unicorn import UC_ARCH_ARM, UC_HOOK_BLOCK, UC_MODE_MCLASS, UC_MODE_THUMB, Uc, UcError
from unicorn.arm_const import (UC_ARM_REG_CPSR, UC_ARM_REG_D0, UC_ARM_REG_FPSCR, UC_ARM_REG_LR, UC_ARM_REG_PC,
                               UC_ARM_REG_R0, UC_ARM_REG_S0, UC_ARM_REG_SP, UC_CPU_ARM_CORTEX_M7)

HERE = Path(__file__).resolve().parent
sys.path.append(str(HERE.parent))
import armv81m                                          # noqa: E402

LOCAL = Path(os.environ.get('RAYNEO_LOCAL', HERE.parents[3] / '.local'))
STOCK_IMAGE = LOCAL / 'StrixOS-1.0.4.12/nuttx_ap.bin'
STOCK_SYMBOLS = LOCAL / 'stock-symbols.json'
STOCK_7_22 = LOCAL / 'rayneo-ota/downloads/Strix-OS-1.0.7.22-original/nuttx_ap.bin'

REGISTERS = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC]
RETURN, STOP, FACTORY, SCRATCH = 0x2ff00000, 0x2ff00100, 0x2f900000, 0x2f700000
FRAME, PANEL_SPI, PMU_SPI = 0x401c0000, 0x40009000, 0x4000a000
ETIMEDOUT = -110
shifts = []                                             # of every machine: {address: how often} for the shifts of armv81m.py


def instructions(model='armv7e-m'):
    """For the end of a comparison. Says which of the stock's 64-bit shifts ran, and ends the test if one of the instructions in the blocks that ran
    means something else to its Cortex-M55 than to Unicorn's `model` and neither armv81m.py nor this file does it."""
    ran, names = sum(shifts, Counter()), Counter()
    for address, count in ran.items():
        i = bisect.bisect_right(Stock.image.order, (address | 1, '~')) - 1 if Stock.image else -1
        names[f'{Stock.image.order[i][1]} {address:#x}' if i >= 0 else hex(address)] += count
    print('64-bit shifts that ran: ' + (', '.join(f'{name}: {count}' for name, count in sorted(names.items())) or 'none'))
    # Unicorn's M7 also executes the byte acquire/release exclusive pair, which LLVM marks as Armv8.
    supported = ('lda', 'ldah', 'ldab', 'stl', 'stlh', 'stlb', 'ldaexb', 'stlexb')
    left = [x for x in armv81m.left(model=model) if x.split()[2] not in supported]
    if left:
        sys.exit('FAIL, instructions that nobody runs rightly here: ' + '; '.join(left))


def signed(value):
    return value - (1 << 32) if value >> 31 else value


class Image:
    """The stock image: bytes, load segments, symbols."""

    def __init__(self):
        self.data = STOCK_IMAGE.read_bytes()
        table = json.loads(STOCK_SYMBOLS.read_text())
        self.segments = [tuple(s) for s in table['segments']]
        self.names = {}
        for entry in table['entries']:
            if entry['address']:
                self.names.setdefault(entry['name'], []).append(entry['address'])
        self.order = sorted((a & ~1, n) for n, l in self.names.items() for a in l)

    def where(self, address):
        i = bisect.bisect_right(self.order, (address & ~1, '~')) - 1
        return f'{self.order[i][1]}+{(address & ~1) - self.order[i][0]:#x}' if i >= 0 else hex(address)


class Registers(dict):
    """Last written values; `fill` where nothing was written."""

    def __init__(self, fill):
        super().__init__()
        self.fill = fill

    def get(self, key, default=0):
        return dict.get(self, key, self.fill)


class CrownRegisters(dict):
    def __setitem__(self, register, value):
        if register == 0x06:
            value &= ~0x80                 # the software reset bit clears after reset
        super().__setitem__(register, value)


class Machine:
    """Processor, memory, time and the log: ('R' or 'W', address, value, size, pc) or ('N', text ...)."""

    def __init__(self, fill=0):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        uc.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M7)
        for base, size in ((0, 0x200000), (0x10000000, 0x2000000), (0x18000000, 0x4000000), (0x20000000, 0x400000),
                           (0x23c00000, 0x100000), (0x2f000000, 0x1000000), (0x30fee000, 0x12000), (0xe0000000, 0x100000)):
            uc.mem_map(base, size)
        for base in (0x40000000, 0x50000000):
            uc.mmio_map(base, 0x10000000, lambda u, o, n, d, b=base: self.read(b + o, n), None,
                        lambda u, o, n, v, d, b=base: self.write(b + o, n, v), None)
        self.put(0xe000ed88, 0xf00000)                  # floating point unit on
        uc.mem_write(RETURN, b'\x00\xbf\xfe\xe7' * 80)
        uc.hook_add(UC_HOOK_BLOCK, self._block)
        self.m55 = armv81m.install(uc, self._emulate, blocks=False)      # what the stock's Cortex-M55 has and this one lacks
        shifts.append(self.m55.ran)
        self.registers = Registers(fill)
        self.log, self.hooks, self.devices, self.saved, self.handlers = [], {}, [], [], {}
        self.us, self.heap, self.calls, self.limit, self.stuck = 0, 0x2f000000, 0, 400000, False
        self.hook(RETURN, lambda m: self._returned())
        self.hook(STOP, lambda m: uc.emu_stop())
        self.panel = Panel(self)
        self.lcdc = Lcdc(self)
        self.pmu = Pmu(fill & 0xffff)
        self.locks = Locks(self)
        self.boost = {0: 0, 1: 0, 2: 0x09}                                                  # SC8315
        self.pixel = {0x0c: 0, 0x10: 0x24, 0x11: 0x0a, 0x12: 0x03}                          # MAX77713
        self.crown = CrownRegisters({0: 0x58, 1: 0x5b, 0x1b: 0xa1, 2: 0, 3: 0, 4: 0, 6: 0x11, 0x12: 0, 0x19: 4})
        self.light = {0x3e: 0xe6, 0x10: 0x80, 0x13: 0xe1, 0x14: 0x23, 0x15: 0xd0, 0x16: 0x45}        # W1160
        self.devices = [I2c(self, 0x40006000, {0x74: self.crown, 0x48: self.light}), I2c(self, 0x40007000, {}),
                        I2c(self, 0x40075000, {0x70: self.pixel, 0x75: self.boost}), self.panel, self.lcdc, Spi(self), Domain(),
                        self.locks, self.pmu]

    # registers and memory
    def r(self, i):
        return self.uc.reg_read(REGISTERS[i])

    def set(self, i, value):
        self.uc.reg_write(REGISTERS[i], value & 0xffffffff)

    def word(self, address):
        return struct.unpack('<I', bytes(self.uc.mem_read(address, 4)))[0]

    def put(self, address, *words):
        self.uc.mem_write(address, struct.pack(f'<{len(words)}I', *(w & 0xffffffff for w in words)))

    def bytes(self, address, count):
        return bytes(self.uc.mem_read(address, count))

    def text(self, address):
        return self.bytes(address, 256).split(b'\0')[0].decode('latin1')

    def single(self, i):
        return struct.unpack('<f', struct.pack('<I', self.uc.reg_read(UC_ARM_REG_S0 + i)))[0]

    def set_single(self, i, value):
        self.uc.reg_write(UC_ARM_REG_S0 + i, struct.unpack('<I', struct.pack('<f', value))[0])

    def double(self, i):
        return struct.unpack('<d', struct.pack('<Q', self.uc.reg_read(UC_ARM_REG_D0 + i)))[0]

    def set_double(self, i, value):
        self.uc.reg_write(UC_ARM_REG_D0 + i, struct.unpack('<Q', struct.pack('<d', value))[0])

    # bus
    def read(self, address, size):
        if address == 0x40000288:                       # 6 MHz counter
            self.us += 1
            return int(self.us * 6) & 0xffffffff
        if address == 0x40080050:                       # 16384 Hz counter
            self.us += 20
            return int(self.us * 0.016384) & 0xffffffff
        value = None
        for device in self.devices:
            if value is not None:
                break
            value = device.read(address, size)
        if value is None:
            value = self.registers.get(address & ~3) >> 8 * (address & 3) & (1 << 8 * size) - 1
        self.log.append(('R', address, value, size, self.r(15)))
        if len(self.log) > self.limit:
            self.stuck = True
            self.uc.emu_stop()
        return value

    def write(self, address, size, value):
        self.log.append(('W', address, value, size, self.r(15)))
        if any(device.write(address, value, size) for device in self.devices):
            return
        shift, mask = 8 * (address & 3), (1 << 8 * size) - 1
        self.registers[address & ~3] = self.registers.get(address & ~3) & ~(mask << shift) | (value & mask) << shift

    def note(self, *what):
        self.log.append(('N',) + what)

    def delay(self, us):
        self.note('delay', us)
        self.us += us
        return 0

    # calls and functions that Python answers: a hook returns the value for r0, None to leave it, JUMP to run something
    JUMP = object()

    def hook(self, address, function):
        self.hooks[address & ~1] = function

    def _block(self, uc, address, size, data):
        function = self.hooks.get(address & ~1)
        if not function:
            if self.m55.look(address, size):
                uc.reg_write(UC_ARM_REG_PC, address | 1)
            return
        self.calls += 1
        if self.calls > 400000:
            self.stuck = True
            uc.emu_stop()
        result = function(self)
        if address & ~1 != STOP and result is not self.JUMP:
            if result is not None:
                self.set(0, int(result))
            uc.reg_write(UC_ARM_REG_PC, self.r(14) | 1)

    def run_inside(self, function, arguments, after):
        """From a hook: run `function`, then `after(machine)`, then go on behind the hooked call."""
        self.saved.append(([self.r(i) for i in range(16)], after))
        for i, argument in enumerate(arguments):
            self.set(i, argument)
        self.set(14, RETURN | 1)
        self.uc.reg_write(UC_ARM_REG_PC, function | 1)
        return self.JUMP

    def _returned(self):
        registers, after = self.saved.pop()
        for i in range(15):
            self.set(i, registers[i])
        return after(self)

    def address(self, name):
        raise NotImplementedError

    def call(self, function, *arguments, instructions=0):
        address = self.address(function) if isinstance(function, str) else function
        for i, argument in enumerate(arguments[:4]):
            self.set(i, argument)
        stack = 0x2fe00000 - 64
        self.set(13, stack)
        self.put(stack, *arguments[4:]) if arguments[4:] else None
        self.set(14, STOP | 1)
        self.calls = 0
        try:
            self.uc.emu_start(address | 1, 0xffffffff, 0, instructions)
        except UcError as error:
            raise RuntimeError(f'{error} at {self.r(15):#x}, called from {self.r(14):#x}') from error
        if self.stuck:
            raise RuntimeError(f'endless loop at {self.r(15):#x}, called from {self.r(14):#x}')
        return self.r(0)

    def frame_wait(self, timeout_ms=1000):
        """The frame interrupt comes while somebody waits for it."""
        if not self.lcdc.done:
            self.us += timeout_ms * 1000
            return ETIMEDOUT
        self.lcdc.done = False
        self.note('IRQ>')
        handler, *arguments = self.handlers[43]
        return self.run_inside(handler, arguments, lambda m: (m.note('<IRQ'), 0)[1])

    def frame_interrupt(self):
        """The same while nobody waits. Not from a hook."""
        assert self.lcdc.done
        self.lcdc.done = False
        self.note('IRQ>')
        handler, *arguments = self.handlers[43]
        self.call(handler, *arguments)
        self.note('<IRQ')

    def memory_functions(self, hook):
        def fill(m):
            m.uc.mem_write(m.r(0), bytes([m.r(1) & 255]) * m.r(2))

        def copy(m):
            m.uc.mem_write(m.r(0), m.bytes(m.r(1), m.r(2)))
        hook('memset', fill)
        hook('memcpy', copy)

    # instructions that Unicorn's Cortex-M7 lacks and armv81m.py does not do
    def _emulate(self, uc, pc):
        high, low = struct.unpack('<HH', self.bytes(pc, 4))
        if high & 0xffe0 == 0xe8c0 and low & 0xfff in (0xf8f, 0xf9f, 0xfaf):                # lda, stl and their short forms
            base, value, size = high & 15, low >> 12, {8: 1, 9: 2, 10: 4}[low >> 4 & 15]
            address, length = self.r(base), 4
            if high & 0x10:
                self.set(value, int.from_bytes(self.bytes(address, size), 'little'))
            else:
                self.uc.mem_write(address, (self.r(value) & (1 << 8 * size) - 1).to_bytes(size, 'little'))
        else:
            length = self._double_instruction(pc)
        if length:
            self.uc.reg_write(UC_ARM_REG_PC, pc + length | 1)
        return bool(length)

    def _double_instruction(self, pc):
        first, second = struct.unpack('<HH', self.bytes(pc, 4))
        instruction = armv81m.name(first, second)
        if not instruction.startswith('v'):
            return 0
        name, args = instruction.split(' ', 1)
        operands = [x.strip() for x in args.split(',')]
        base = name.split('.')[0]

        def get(x):
            return self.double(int(x[1:])) if x[0] == 'd' else self.single(int(x[1:])) if x[0] == 's' else float(x.lstrip('#'))

        def integer(x):
            return self.uc.reg_read(UC_ARM_REG_S0 + int(x[1:]))

        def put(value):
            self.set_double(int(operands[0][1:]), value)
        if name == 'vcvt.f32.f64':
            self.set_single(int(operands[0][1:]), get(operands[1]))
        elif name in ('vcvt.s32.f64', 'vcvt.u32.f64'):
            value = get(operands[1])
            low, high = (-(1 << 31), (1 << 31) - 1) if 's32' in name else (0, (1 << 32) - 1)
            value = 0 if math.isnan(value) else high if value > high else low if value < low else int(value)
            self.uc.reg_write(UC_ARM_REG_S0 + int(operands[0][1:]), value & 0xffffffff)
        elif name in ('vcvt.f64.f32', 'vmov.f64'):
            put(get(operands[1]))
        elif name == 'vcvt.f64.s32':
            put(signed(integer(operands[1])))
        elif name == 'vcvt.f64.u32':
            put(integer(operands[1]))
        elif not name.endswith('f64'):
            return 0
        elif base in ('vadd', 'vsub', 'vmul', 'vnmul', 'vdiv'):
            a, b = get(operands[-2]), get(operands[-1])
            put(a + b if base == 'vadd' else a - b if base == 'vsub' else a * b if base == 'vmul' else -a * b if base == 'vnmul'
                else a / b if b else math.copysign(math.inf, a) if a else math.nan)
        elif base in ('vfma', 'vfms', 'vmla', 'vmls', 'vfnms', 'vfnma'):
            d, a, b = (get(x) for x in operands)
            if base in ('vfnms', 'vfnma'):
                d = -d
            if base in ('vfms', 'vmls', 'vfnma'):
                a = -a
            put(float(Fraction(d) + Fraction(a) * Fraction(b)) if all(map(math.isfinite, (d, a, b))) else d + a * b)
        elif base in ('vabs', 'vneg', 'vsqrt'):
            put({'vabs': abs, 'vneg': lambda x: -x, 'vsqrt': math.sqrt}[base](get(operands[1])))
        elif base in ('vrinta', 'vrintz'):
            value = get(operands[1])
            put(math.copysign(math.floor(abs(value) + (0.5 if base == 'vrinta' else 0)), value))
        elif base in ('vcmp', 'vcmpe'):
            a, b = get(operands[0]), get(operands[1])
            flags = 3 if math.isnan(a) or math.isnan(b) else 6 if a == b else 8 if a < b else 2
            self.uc.reg_write(UC_ARM_REG_FPSCR, self.uc.reg_read(UC_ARM_REG_FPSCR) & 0x0fffffff | flags << 28)
        elif base[:4] == 'vsel':
            put(get(operands[1 if armv81m.condition({'eq': 0, 'ge': 10, 'gt': 12, 'vs': 6}[base[4:]], self.uc.reg_read(UC_ARM_REG_CPSR)) else 2]))
        else:
            return 0
        return 4


# ---- devices ----------------------------------------------------------------------------------------------------


class Panel:
    """Both IV654DSF, their supplies, resets and chip selects on the GPIO pins, and their register port bit by bit."""
    BANKS = {0x40081000: 0, 0x40089000: 1, 0x4008a000: 2}
    BUS2_SUPPLIES = (1 << 0x1a) | (1 << 0x1b) | (1 << 0x0d)
    PINS = {0x2d: '1V8', 0x2c: '1V2', 0x4c: 'RESET_L', 0x4d: 'RESET_R', 0x30: 'CS_L', 0x37: 'CS_R', 0x58: 'CS_R', 0x2b: 'PIXEL_ENABLE',
            0x51: 'CROWN_RESET'}

    def __init__(self, machine):
        self.machine, self.registers, self.levels = machine, [{0x34: 0x87}, {0x34: 0x87}], [0, 0, 0]
        self.inputs = [0, 0, 0]
        self.outputs = [0, 0, 0]
        self.dual = False
        # Most jobs start after board setup. Startup jobs remove this precondition.
        self.levels[0] = self.outputs[0] = self.BUS2_SUPPLIES
        self.bus2_high_since = -2000
        self.bits, self.shifted, self.answer, self.clock = [], 0, 0, 0

    def bus2_ready(self):
        return self.bus2_high_since is not None and self.machine.us - self.bus2_high_since >= 2000

    def bus2_power_off(self):
        self.levels[0] &= ~self.BUS2_SUPPLIES
        self.outputs[0] &= ~self.BUS2_SUPPLIES
        self.bus2_high_since = None

    def pin(self, pin):
        return self.levels[pin >> 5] >> (pin & 31) & 1

    def selected(self):
        return [eye for eye, pin in enumerate((0x30, 0x58 if self.dual else 0x37)) if not self.pin(pin)]

    def routed(self):
        eyes = self.selected()
        if self.dual:
            route = self.machine.registers.get(FRAME + 0x2a8) & 3
            eyes = [eye for eye in eyes if route == 2 - eye]
        return eyes

    def gpio_clock(self, eyes):
        return 0x59 if self.dual and eyes == [1] else 0x31

    def read(self, address, size):
        bank = self.BANKS.get(address & ~0xfff)
        if bank is not None and address & 0xfff == 0:
            return self.levels[bank]
        if bank is not None and address & 0xfff == 4:
            return self.outputs[bank]
        if bank is None or address & 0xfff != 0x50:
            return None
        value = (self.inputs[bank] & ~self.outputs[bank]) | (self.levels[bank] & self.outputs[bank])
        data = self.gpio_clock(self.selected()) + 2
        if bank == data >> 5 and 16 < self.shifted <= 24:
            shift = data & 31
            value = value & ~(1 << shift) | (self.answer >> 24 - self.shifted & 1) << shift
        return value

    def write(self, address, value, size):
        bank = self.BANKS.get(address & ~0xfff)
        offset = address & 0xfff
        if bank is None or offset not in (0, 4, 0xc, 0x10):
            return False
        if offset in (4, 0x10):
            self.outputs[bank] = self.outputs[bank] | value if offset == 4 else self.outputs[bank] & ~value
        else:
            self.drive(bank, value, offset == 0)
        if bank == 0:
            driven = self.outputs[0] & self.levels[0] & self.BUS2_SUPPLIES
            if driven != self.BUS2_SUPPLIES:
                self.bus2_high_since = None
            elif self.bus2_high_since is None:
                self.bus2_high_since = self.machine.us
        return False

    def drive(self, bank, value, high):
        self.levels[bank] = self.levels[bank] | value if high else self.levels[bank] & ~value
        for bit in range(32):
            pin = bank * 32 + bit
            if value >> bit & 1 and pin not in (0x31, 0x32, 0x59, 0x5a):
                self.machine.note('pin', self.PINS.get(pin, f'{pin:#x}'), int(high))
        if bank == 1 or (bank == 2 and self.dual):
            self._port()

    def _port(self):
        eyes = self.selected()
        clock_pin = self.gpio_clock(eyes)
        clock = self.pin(clock_pin)
        if not eyes:
            self.bits, self.shifted = [], 0
        elif clock and not self.clock:
            self.shifted += 1
            self.bits.append(self.pin(clock_pin + 1))
            if self.shifted == 16 and len(self.bits) == 16:
                value = int(''.join(map(str, self.bits)), 2)
                if value >> 8 == 0x19:
                    self.answer = self.registers[eyes[0]].get(value & 255, 0)
                    self.machine.note('panel', f'read by pins {value & 255:02x}={self.answer:02x} eye {eyes}')
        self.clock = clock


class Lcdc:
    """Takes QSPI commands at 0x280, starts a frame at 0x224; both are done at once."""

    def __init__(self, machine):
        self.machine, self.status, self.done = machine, 0, False

    def read(self, address, size):
        return self.status if address == FRAME + 0x1c4 else None

    def write(self, address, value, size):
        offset = address - FRAME
        if offset == 0x1c4:
            self.status &= value
            return True
        registers, panel = self.machine.registers, self.machine.panel
        if offset == 0x280 and value & 1:
            self.status |= 1 << 18
            count = ((value & 0xfff0) + 0x10) >> 7 if value & 2 else 0
            data = b''.join(registers.get(FRAME + 0x288 + 4 * i).to_bytes(4, 'big') for i in range(4))[:count]
            command, eyes = registers.get(FRAME + 0x284), panel.routed()
            if command == 0x18:
                for eye in eyes:
                    panel.registers[eye][data[0]] = data[1]
            if command == 0x19 and eyes:
                panel.shifted, panel.answer = 16, panel.registers[eyes[0]].get(data[0], 0)
            self.machine.note('qspi', f'{command:02x} {data.hex(" ")} eyes {eyes}')
        if offset == 0x224 and value & 1:
            self.status |= 0x00704000
            self.done = True
            size = registers.get(FRAME + 0xec)
            self.machine.note('frame', f'{size >> 16} rows of {(size & 0xfff) * 6} eyes {panel.routed()}')
        return False


class Spi:
    """SPI controller on the panel's register port."""

    def __init__(self, machine):
        self.machine, self.received, self.sent, self.eyes = machine, [], [], None

    def read(self, address, size):
        offset = address - PANEL_SPI
        return (self.received.pop(0) if self.received else 0) if offset == 8 else (3 | 4 * bool(self.received)) if offset == 0xc else None

    def write(self, address, value, size):
        if address != PANEL_SPI + 8:
            return False
        panel, eyes = self.machine.panel, self.machine.panel.selected()
        if eyes != self.eyes or not eyes:
            self.sent, self.eyes = [], eyes
        self.sent.append(value & 255)
        answer = 0
        if len(self.sent) == 3:
            command, register, data = self.sent
            if command == 0x19 and eyes:
                answer = panel.registers[eyes[0]].get(register, 0)
                self.machine.note('panel', f'read {register:02x}={answer:02x} eye {eyes}')
            if command == 0x18:
                for eye in eyes:
                    panel.registers[eye][register] = data
            self.sent = []
        self.received.append(answer)
        return True


class I2c:
    """DesignWare controller with devices that are plain byte registers. As in Renode's model, a byte whose read command
    has no STOP arrives only when the next command is written, and switching the controller off does not empty the FIFO."""

    def __init__(self, machine, base, devices):
        self.machine, self.base, self.devices = machine, base, devices
        self.registers, self.received, self.bytes, self.held, self.overruns = {}, [], [], [], 0
        self.target = self.pointer = 0
        self.stopped = self.failed = False

    def read(self, address, size):
        offset = address - self.base
        if not 0 <= offset < 0x1000:
            return None
        if offset in (0x54, 0x40):
            self.failed = False
        if offset in (0x60, 0x40):
            self.stopped = False
        status = 0x10 | 4 * bool(self.received) | 0x200 * self.stopped | 0x40 * self.failed
        return {0x10: lambda: self.received.pop(0) if self.received else 0, 0x34: lambda: status,
                0x2c: lambda: status & self.registers.get(0x30, 0), 0x70: lambda: 6 | 8 * bool(self.received), 0x74: lambda: 0,
                0x78: lambda: len(self.received), 0x60: lambda: 0, 0x54: lambda: 0, 0x40: lambda: 0,
                0x80: lambda: int(self.failed), 0x9c: lambda: self.registers.get(0x6c, 0) & 1}.get(
                    offset, lambda: self.registers.get(offset, self.machine.registers.get(address & ~3)))()

    def write(self, address, value, size):
        offset = address - self.base
        if not 0 <= offset < 0x1000:
            return False
        if self.base == 0x40075000 and offset == 0 and not value & 6:
            value |= self.registers.get(0, 2) & 6    # Renode keeps the speed on a reserved zero write
        self.registers[offset] = value
        if offset == 4:
            self.target = value & 0x7f
        if offset == 0x10:
            self._data(value)
        return True

    def _data(self, value):
        self.received += self.held
        self.held = []
        self.overruns += len(self.received) > 8
        device, name = self.devices.get(self.target), f'{self.base & 0xff000:05x}/{self.target:02x}'
        if device is None or (self.base == 0x40075000 and not self.machine.panel.bus2_ready()):
            self.failed = self.stopped = True
            self.machine.note('i2c', name, 'nobody')
            return
        if value & 0x100:
            if self.bytes:
                self.pointer, self.bytes = self.bytes[0], []
            self.held.append(device.get(self.pointer, self.machine.registers.fill & 255))
            self.machine.note('i2c', name, f'read {self.pointer:02x}={self.held[-1]:02x}')
            self.pointer += 1
        else:
            self.bytes.append(value & 255)
            if len(self.bytes) > 1:
                register = self.bytes[0] + len(self.bytes) - 2
                device[register] = value & 255
                self.machine.note('i2c', name, f'write {register:02x}={value & 255:02x}')
        if value & 0x200:
            self.received += self.held
            self.held = []
            self.stopped = True
            if len(self.bytes) == 1:
                self.pointer = self.bytes[0]
            self.bytes = []


class Locks:
    """Hardware locks between the processors: reading 1 takes one, writing 1 gives it back, whoever has it."""
    ALL = {0x40080100: 'pads', 0x40080108: 'radio', 0x400000c8: 'pmu'}

    def __init__(self, machine):
        self.machine, self.ours, self.others, self.stolen = machine, set(), {}, []

    def take(self, name, us=math.inf):
        """Another processor has it for so long."""
        self.others[name] = self.machine.us + us

    def read(self, address, size):
        name = self.ALL.get(address)
        if name is None:
            return None
        if name in self.ours or self.others.get(name, 0) > self.machine.us:
            return 0
        self.ours.add(name)
        return 1

    def write(self, address, value, size):
        name = self.ALL.get(address)
        if name and value & 1:
            if name not in self.ours:
                self.stolen.append(name)
                self.others.pop(name, None)     # writing 1 gives it back, whoever had it
            self.ours.discard(name)
        return name is not None


class Domain:
    """Power switch of the display: 0x3ff = everything off."""
    value = 0x3ff

    def read(self, address, size):
        return self.value if address == 0x400850bc else None

    def write(self, address, value, size):
        if address == 0x400850bc:
            self.value = value & 0x3ff
        return False


class Pmu:
    """PMU registers behind the internal SPI. Type 6, the one the emulator claims."""

    def __init__(self, fill):
        self.fill, self.control, self.answer, self.accesses = fill, {}, None, []
        self.values = {(7, 0): 0x1700, (0, 0): 0x18f0, (0, 1): 0x0650}

    def read(self, address, size):
        if address == 0x400000c8:
            return 1
        if address & ~0xfff != PMU_SPI:
            return None
        if address & 0xfff == 8:
            value, self.answer = self.answer or 0, None
            return value
        return (3 | 4 * (self.answer is not None)) if address & 0xfff == 0xc else self.control.get(address & 0xfff, 0)

    def write(self, address, value, size):
        if address == 0x400000c8:
            return True
        if address & ~0xfff != PMU_SPI:
            return False
        self.control[address & 0xfff] = value
        if address & 0xfff == 8:
            slave, register = self.control.get(4, 0) >> 7 & 15, value >> 18 & 0x3ff
            if value & 1 << 28:
                data = self.values.get((slave, register), self.fill)
                self.answer = data << 2
            else:
                data = self.values[slave, register] = value >> 2 & 0xffff
                self.answer = 0
            if slave == 0:
                self.accesses.append(f'{"read" if value & 1 << 28 else "write"} {register:x}={data:04x}')
        return True


# ---- the two programs ---------------------------------------------------------------------------------------------


class Stock(Machine):
    """Functions of StrixOS 1.0.4.12 with its operating system answered in Python."""
    image = None

    def __init__(self, fill=0, pmu=False):
        super().__init__(fill)
        Stock.image = Stock.image or Image()
        self.uc.mem_write(0x10190000, self.image.data)
        for start, end, offset in self.image.segments:
            self.uc.mem_write(start, self.image.data[offset:offset + end - start])
        self.memory_functions(self.hook)
        for name in ('syslog', 'printf', 'hal_trace_printf', 'lv_log', '_lv_log_add', 'free', 'int_lock', 'int_unlock',
                     'nxsem_init', 'nxsem_post', 'nxsem_wait', 'nxsem_wait_uninterruptible', 'nxsem_trywait', 'nxsem_destroy',
                     'nxmutex_lock', 'nxmutex_unlock', 'nxmutex_init', 'nx_mutex_lock', 'osMutexWait', 'osMutexRelease',
                     'osSemaphoreRelease', 'boottiming_record', 'hal_sysfreq_req', 'up_enable_irq', 'up_disable_irq',
                     'up_prioritize_irq', 'pm_wakelock_stay', 'pm_wakelock_relax', 'irq_mask_record', 'vg_lite_init',
                     'hal_dma2d_open', 'hal_dma2d_sleep', 'dma2d_wakeup', 'bes_lcdc_cache_sync', 'rayneo_fb_pandisp_init',
                     'rayneo_fb_setup_mem', 'orb_advertise', 'sensor_register', 'register_driver', 'kthread_create'):
            self.hook(name, lambda m: 0)
        for name in ('nxsem_tickwait', 'nxsem_tickwait_uninterruptible', 'nxsem_clockwait', 'nxsem_clockwait_uninterruptible'):
            self.hook(name, lambda m: m.frame_wait())
        for name, scale in (('hal_sys_timer_delay_us', 1), ('usleep', 1), ('nxsig_usleep', 1), ('osDelay', 1000),
                            ('hal_sys_timer_delay_ns', 0.001), ('hal_sys_timer_delay', 1 / 0.016384)):
            self.hook(name, lambda m, s=scale: m.delay(m.r(0) * s))
        for name in ('malloc', 'zalloc'):
            self.hook(name, self._allocate)
        self.hook('irq_attach', lambda m: (m.handlers.__setitem__(m.r(0), (m.r(1), m.r(0), 0, m.r(2))), 0)[1])
        for name in ('adc_service_get_hardware_version', 'rayneo_disp_get_hw_version'):
            self.hook(name, lambda m: 3)                # a board that reads the panel by the SPI controller
        self.hook('fac_data_get', lambda m: FACTORY)
        self.hook('sscanf', self._scan)
        if not pmu:
            for name in ('pmu_mixo_ots_power_vsensor', 'pmu_mixo_ots_power_vsensor_off'):
                self.hook(name, lambda m: 0)

    def hook(self, address, function):
        for one in self.image.names.get(address, []) if isinstance(address, str) else [address]:
            super().hook(one, function)

    def address(self, name):
        return self.image.names[name][0]

    def _allocate(self, machine):
        address, self.heap = self.heap, self.heap + (self.r(0) + 31 & ~15)
        return address

    def _scan(self, machine):
        match = re.match(r'\s*([+-]?\d+)(?:,\s*([+-]?\d+))?', self.text(self.r(0)))         # "%d,%d" is all the panel code uses
        numbers = [x for x in match.groups() if x is not None] if match else []
        for i, number in enumerate(numbers):
            self.put(self.r(2 + i), int(number))
        return len(numbers)

    def factory(self, offset, text):
        self.uc.mem_write(FACTORY + offset, text + b'\0')


class Stock722(Machine):
    """StrixOS 1.0.7.22 (`STOCK_7_22`), which has no symbols: code is called by its address, docs/hw/stock-1.0.7.22-diff.md. Loaded
    as its own start-up does it, by the copy table at file offsets 0x408 and 0x574 (source, end of source, target), which is checked."""
    COPIES = ((0x408, 0x10196bf0, 0x101ac190, 0x100000), (0x414, 0x101ac190, 0x101b02ac, 0x20100500),
              (0x574, 0x101b02ac, 0x101ce5ac, 0x1155a0), (0x580, 0x101ce5ac, 0x101d0bb8, 0x201079e0),
              (0x58c, 0x101d0bb8, 0x101d0e18, 0x1338a0), (0x5a0, 0x10a64278, 0x10a645a8, 0x23c00000))
    DATA = (0x18000000, 0x182a1160, 0x40e20)            # PSRAM's initial values, from the image's symbol table
    SYSLOG, MSLEEP, USLEEP, DELAY_US, DELAY_TICKS = 0x104ff6d4, 0x10505c24, 0x1050204c, 0x114bb0, 0x114b9c
    PMU_TYPE = 0x2010735e                               # 0x2010731a in 1.0.4.12

    def __init__(self, fill=0):
        super().__init__(fill)
        data = STOCK_7_22.read_bytes()
        self.uc.mem_write(0x10190000, data)
        for at, source, end, target in self.COPIES:
            assert struct.unpack_from('<3I', data, at) == (source, end, target), 'not the image of 1.0.7.22'
            self.uc.mem_write(target, data[source - 0x10190000:end - 0x10190000])
        start, end, offset = self.DATA
        self.uc.mem_write(start, data[offset:offset + end - start])
        self.memory_functions(lambda name, function: None)
        self.hook(self.SYSLOG, lambda m: 0)
        self.hook(self.MSLEEP, lambda m: m.delay(m.r(0) * 1000))
        for address in (self.USLEEP, self.DELAY_US):
            self.hook(address, lambda m: m.delay(m.r(0)))
        self.hook(self.DELAY_TICKS, lambda m: m.delay(m.r(0) / 0.016384))

    def address(self, name):
        return name

    def run(self, start, stop, **registers):
        """A piece of a function, from `start` up to `stop`."""
        for number, value in registers.items():
            self.set(int(number[1:]), value)
        self.set(13, 0x2fe00000 - 64)
        self.calls = 0
        self.uc.emu_start(start | 1, stop, 0, 1000000)
        if self.r(15) != stop or self.stuck:
            raise RuntimeError(f'stopped at {self.r(15):#x}')


class Ours(Machine):
    """Our drivers as compiled by run.py for a Cortex-M7, with tests/display/target.c answered in Python."""

    def __init__(self, fill=0, elf=None, board=3):
        super().__init__(fill)
        self.symbols, self.messages = {}, []
        with open(elf or os.environ['BSP_ELF'], 'rb') as stream:
            file = ELFFile(stream)
            for segment in file.iter_segments():
                if segment['p_type'] == 'PT_LOAD' and segment['p_filesz']:
                    self.uc.mem_write(segment['p_vaddr'], segment.data())
            for symbol in file.get_section_by_name('.symtab').iter_symbols():
                if symbol['st_info']['type'] in ('STT_FUNC', 'STT_OBJECT'):
                    self.symbols[symbol.name] = symbol['st_value']
        if 'sysfreq_level' in self.symbols:
            # BOOT2's inherited crystal-x2 system clock and the standing PSRAM PLL.
            self.registers.update({0x40000060: 0x700, 0x400000e4: fill | 0x22,
                                   0x4008004c: 0x00c00000, 0x40080184: 0x2000})
        self.memory_functions(self.hook)
        for name in ('io_lock', 'io_unlock', 'io_irq_save', 'io_irq_restore', 'io_sem_post', 'io_sem_drain'):
            self.hook(name, lambda m: 0)
        self.hook('io_sleep_ms', lambda m: m.delay(m.r(0) * 1000))
        self.hook('io_delay_us', lambda m: m.delay(m.r(0)))
        self.hook('io_ms', self._milliseconds)
        self.hook('io_sem_wait', lambda m: m.frame_wait(m.r(1)) if m.r(0) == 0 else 0)
        self.hook('io_nvic_attach', lambda m: (m.handlers.__setitem__(m.r(0) + 16, (m.r(1),)), 0)[1])
        self.hook('io_log', self._message)
        if board is not None and 'board_version' in self.symbols:
            self.hook('board_version', lambda m: board)
        if 'pow' in self.symbols:
            self.hook('pow', lambda m: m.set_double(0, self._power(m.double(0), m.double(1))))
        if 'round' in self.symbols:
            self.hook('round', lambda m: m.set_double(0, math.copysign(math.floor(abs(m.double(0)) + 0.5), m.double(0))))

    def hook(self, address, function):
        super().hook(self.symbols[address] if isinstance(address, str) else address, function)

    def address(self, name):
        return self.symbols[name]

    def _milliseconds(self, machine):
        self.us += 5
        return int(self.us / 1000) & 0xffffffff

    def _message(self, machine):
        fmt = self.text(self.r(0)).strip()
        args = []
        for i, kind in enumerate(re.findall(r'%[0-9]*l?([cdsux])', fmt)):
            word = self.r(i + 1) if i < 3 else self.word(self.r(13) + (i - 3) * 4)
            args.append(self.text(word) if kind == 's' else signed(word) if kind == 'd' else word)
        self.messages.append(fmt % tuple(args))

    @staticmethod
    def _power(x, y):
        try:
            return math.pow(x, y)
        except (ValueError, OverflowError, ZeroDivisionError):
            return math.nan

    def factory(self, offset, text):
        self.put(0x30ff3ffc, 0x0135011b)
        self.uc.mem_write(0x30ff2000 + offset, text + b'\0')
