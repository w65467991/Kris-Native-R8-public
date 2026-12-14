#!/usr/bin/env python3
"""The display pins after a bare chip reset: what the second-stage loader (BOOT2 = nuttx_ota.bin) does to them, and then
the macro display_pixel_off of bsp/display.h.

    boot2_pins.py [NUTTX_OTA.BIN ...] [--fill N]... [--verbose]     without images: the local 1.0.7.22 and 1.0.7.15

Unicorn runs the real loader from its entry 0x10040010 to the jump to 0x10190010, where the macro waits. Nobody knows what
the chip reset leaves of a lit panel's pins, so the run is made for all four cases: GPIO latches kept or cleared, pads kept or
"not in use" (function 15). Passes when the loader reaches the AP, writes no GPIO bank, does not use the LCDC or the I2C bus of
the pixel supply, and the macro ends with the pixel supply driven low in every case, without driving it high on the way and
without touching another display pin.

What this cannot say: what the ROM and the first loader do (nobody has them), and which of the four cases is true.
There is no model of the PLLs, the PSRAM or the flash controller: a register that is polled gets a changing answer, so
every wait ends. The search for the delay of the PSRAM (0x107c48 in 1.0.7.22) is answered, it judges real memory. That gives
one way through the loader; --fill, the value of registers nobody wrote, gives others.
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

import harness
from unicorn import UC_HOOK_MEM_UNMAPPED, UcError, arm_const

harness.UC_CPU_ARM_CORTEX_M7 = arm_const.UC_CPU_ARM_CORTEX_M33            # MSPLIM, as the loader uses it

BSP = harness.HERE.parents[1] / 'bsp'
BANKS, PADS = (0x40081000, 0x40089000, 0x4008a000), 0x40086000
PIXEL = 0x2b
PINS = {PIXEL: 'pixel supply', 0x2d: '1.8 V', 0x2c: '1.2 V', 0x4c: 'reset left', 0x4d: 'reset right', 0x30: 'CS left', 0x37: 'CS right'}
LOADER, AP = 0x10040000, 0x10190010
OTHERS = {0x40075000: 'the I2C bus of the pixel supply', 0x401c0000: 'the LCDC'}
RESETS = {0x4008000c, 0x40080010, 0x40080014, 0x400800c4, 0x400800c8, 0x400800cc, 0x4008018c, 0x40080190, 0x40080194}
MEMSET = bytes.fromhex('e0ee101b7346')                                    # vdup.8 q0, r1; mov r3, lr
MEMCPY = bytes.fromhex('02f007c80246')                                    # behind its first push
CALIBRATION = bytes.fromhex('2de9f04f8346adf20c4d')                       # push; mov fp, r0; sub sp, #0x40c
LOCAL = harness.LOCAL / 'rayneo-ota'
IMAGES = [LOCAL / 'downloads/Strix-OS-1.0.7.22-original/nuttx_ota.bin', LOCAL / 'reference-1.0.7.15/nuttx_ota.bin']


class Pins:
    """Three GPIO banks: +0 and +c set and clear the latch, +4 and +10 make an output or an input (hal_gpio_pin_set 0x105b9520,
    _clr, _dir). Pads stay plain registers."""

    def __init__(self, machine, latches, pads):
        self.machine, self.history = machine, []
        self.latch = {b: 0 for b in BANKS}
        self.output = {b: 0 for b in BANKS}
        for pin in PINS:
            if latches:
                self.latch[BANKS[pin >> 5]] |= 1 << (pin & 31)
                self.output[BANKS[pin >> 5]] |= 1 << (pin & 31)
        for word in {self.function(pin)[0] for pin in range(0x58)}:
            machine.registers[word] = 0 if pads else 0xffffffff
        for offset in (0x64, 0x68, 0x80, 0x6c, 0x70, 0x84):               # no pulls
            machine.registers[PADS + offset] = 0

    @staticmethod
    def function(pin):
        return PADS + (4 + (pin >> 3) * 4 if pin < 0x48 else 0x4c if pin < 0x50 else 0x74), 4 * (pin & 7)

    def read(self, address, size):
        bank = address & ~0xfff
        if bank not in BANKS:
            return None
        return {0: self.latch[bank], 4: self.output[bank], 0x50: self.latch[bank] & self.output[bank]}.get(address & 0xfff, 0)

    def write(self, address, value, size):
        bank, offset = address & ~0xfff, address & 0xfff
        if bank in BANKS:
            if offset in (0, 0xc):
                self.latch[bank] = self.latch[bank] | value if offset == 0 else self.latch[bank] & ~value
            if offset in (4, 0x10):
                self.output[bank] = self.output[bank] | value if offset == 4 else self.output[bank] & ~value
        return bank in BANKS

    def state(self, pin):
        word, shift = self.function(pin)
        bank, bit = BANKS[pin >> 5], pin & 31
        up, down = ((0x64, 0x6c), (0x68, 0x70), (0x80, 0x84))[pin >> 5]
        if self.machine.registers.get(word) >> shift & 15 == 0 and self.output[bank] >> bit & 1:
            return 'driven ' + ('HIGH' if self.latch[bank] >> bit & 1 else 'low')
        pull = [self.machine.registers.get(PADS + offset) >> bit & 1 for offset in (up, down)]
        return {(0, 1): 'pulled low', (1, 0): 'pulled high'}.get(tuple(pull), 'NOT driven, no pull')


class Loader(harness.Machine):
    """The loader in NOR slot B, where it is linked, and an AP that is nothing but the macro."""

    def __init__(self, image, macro, fill, latches, pads):
        super().__init__(fill)
        uc = self.uc
        for base, size in ((0x21000000, 0x400000), (0x30000000, 0xfee000), (0x28000000, 0x400000), (0x2c000000, 0x400000),
                           (0x04000000, 0x100000), (0x38000000, 0x4000000), (0x24000000, 0x400000)):
            uc.mem_map(base, size)
        for base in (0x10000000, 0x30000000):
            uc.mem_write(base + 0x40000, image)
            uc.mem_write(base + 0x188000, b'\xff' * 0x8000)               # validation block: idle
            uc.mem_write(base + 0x190000, bytes.fromhex('1cec57be').ljust(16, b'\0') + macro)
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._map)
        self.arrived, self.added, self.repeats, self.random, self.limit = None, [], {}, 1, 4000000
        self.end = AP + len(macro) - 2
        self.registers[0x40080038] = 0                                    # boot mode: no recovery asked for
        self.pins = Pins(self, latches, pads)
        self.devices = [self.pins, self.pmu]                              # without the PMU's ID the loader stops

    def _block(self, uc, address, size, data):
        """memset and memcpy of the loader's C library use vector instructions; they run from RAM: found by their first bytes."""
        address &= ~1
        if address == AP and self.arrived is None:
            self.arrived = len(self.log), {pin: self.pins.state(pin) for pin in PINS}
        if address == self.end:
            uc.emu_stop()
            return
        if address not in self.hooks:
            start = self.bytes(address, 10)
            if start[:6] == MEMSET:
                self.hook(address, lambda m: uc.mem_write(m.r(0), bytes([m.r(1) & 255]) * m.r(2)))
            elif start[2:8] == MEMCPY:
                self.hook(address, lambda m: uc.mem_write(m.r(0), m.bytes(m.r(1), m.r(2))))
            elif start == CALIBRATION:
                self.hook(address, lambda m: 0)
        super()._block(uc, address, size, data)

    def _map(self, uc, access, address, size, value, data):
        self.added.append(f'{address:08x} at {self.r(15):08x}')
        if len(self.added) > 20:
            return False
        uc.mem_map(address & ~0xffff, 0x10000)
        return True

    def write(self, address, size, value):
        super().write(address, size, value)
        if self.arrived:
            self.pins.history.append(self.pins.state(PIXEL))

    def read(self, address, size):
        """As in the harness, but a register read again and again by one instruction changes: every wait ends."""
        value = super().read(address, size)
        key = (address, self.r(15))
        self.repeats[key] = count = self.repeats.get(key, 0) + 1
        if address in (0x40000288, 0x40080050, 0x400000c8) or address & ~0xfff in (*BANKS, PADS, harness.PMU_SPI) or count < 40:
            return value
        if count < 120:
            return (value ^ (0xffffffff if count // 8 & 1 else 0)) & (1 << 8 * size) - 1
        self.random = (self.random * 1664525 + 1013904223) & 0xffffffff   # it waits for one value of a field
        return (self.random >> 3) & (1 << 8 * size) - 1


def assemble():
    with tempfile.TemporaryDirectory() as folder:
        source, binary = Path(folder) / 'entry.S', Path(folder) / 'entry'
        source.write_text('#include "display.h"\n.syntax unified\n.thumb\n.text\n display_pixel_off r0, r1\n b .\n')
        subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m33', '-mthumb', '-nostdlib', '-Ttext=0', f'-I{BSP}', source, '-o', f'{binary}.elf',
                        '-Wl,-e,0'], check=True)
        subprocess.run(['arm-none-eabi-objcopy', '-O', 'binary', f'{binary}.elf', binary], check=True)
        return binary.read_bytes()


def check(image, macro, fill, latches, pads, verbose):
    machine = Loader(image, macro, fill, latches, pads)
    machine.set(13, 0x21200000)
    machine.set(14, harness.STOP | 1)
    problems = []
    try:
        machine.uc.emu_start(LOADER + 0x10 | 1, 0xffffffff, 30_000_000)            # 30 s at most
    except (UcError, RuntimeError) as error:
        problems.append(f'{error} at {machine.r(15):#x}')
    if not machine.arrived:
        return problems + [f'the AP was not reached: {machine.r(15):#x}, called from {machine.r(14):#x}']
    count, before = machine.arrived
    writes = [e for e in machine.log[:count] if e[0] == 'W']
    banks = [f'{e[1]:08x}={e[2]:08x} at {e[4]:08x}' for e in writes if e[1] & ~0xfff in BANKS]
    after = {pin: machine.pins.state(pin) for pin in PINS}
    own = [f'{e[1]:08x}={e[2]:08x}' for e in machine.log[count:] if e[0] == 'W']
    print(f'  latches {"kept   " if latches else "cleared"}, pads {"kept   " if pads else "cleared"}: at the AP\'s first instruction '
          f'{before[PIXEL]}; after {len(own)} writes {after[PIXEL]}')
    if verbose:
        print('    before:', ', '.join(f'{name} {before[pin]}' for pin, name in PINS.items()))
        print('    loader: ', len(writes), 'writes,', sum(e[1] & ~0xfff == PADS for e in writes), 'to pads; resets',
              ' '.join(f'{e[1]:08x}={e[2]:x}' for e in writes if e[1] in RESETS), '; memory added', machine.added)
        print('    macro:  ', ' '.join(own))
    problems += [f'the loader wrote a GPIO bank: {b}' for b in banks]
    problems += [f'the loader used {name}' for page, name in OTHERS.items() if any(e[0] in 'RW' and e[1] & ~0xfff == page for e in machine.log[:count])]
    if after[PIXEL] != 'driven low':
        problems.append(f'the pixel supply is {after[PIXEL]}')
    if before[PIXEL] != 'driven HIGH' and 'driven HIGH' in machine.pins.history:
        problems.append('the macro drives the pixel supply high on the way')
    problems += [f'{PINS[pin]} changes from {before[pin]} to {after[pin]}' for pin in PINS if pin != PIXEL and before[pin] != after[pin]]
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('images', nargs='*', type=Path, default=IMAGES)
    parser.add_argument('--fill', type=lambda x: int(x, 0), action='append', help='default 0 and a5c3f019')
    parser.add_argument('--verbose', action='store_true')
    options = parser.parse_args()
    macro, failed = assemble(), 0
    for path in options.images:
        for fill in options.fill or [0, 0xa5c3f019]:
            print(f'{path.parent.name}, registers nobody wrote read {fill:08x}')
            for latches, pads in ((True, True), (True, False), (False, True), (False, False)):
                for problem in check(path.read_bytes(), macro, fill, latches, pads, options.verbose):
                    print('    FAIL', problem)
                    failed += 1
    harness.instructions('armv8-m.main')
    print(f'FAIL: {failed}' if failed else 'PASS: no loader switches the pixel supply; the macro does, in every case')
    return bool(failed)


if __name__ == '__main__':
    sys.exit(main())
