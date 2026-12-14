#!/usr/bin/env python3
"""Records a whole boot of the stock and of our image in the emulator and compares what reaches the hardware.

emulator_compare.py STOCK OURS OUT     STOCK and OURS are image folders for boot-ap.py, OUT keeps the two logs.
emulator_compare.py --logs STOCK.log OURS.log     only compares.

Unlike compare.py this is the stock as it boots, with all its other threads, and the emulator's models instead of the
harness. The emulator does not answer when the stock reads the format register by pins; without an answer the stock gives up
before the pixel supply. ANSWER gives it the value that it has just written. Compared from the first access to the start of the
first frame: every write to the pins of the supplies and resets, the bytes to the panel and the values in the LCDC; and the
traffic to the crown, light and pixel supply chips.
"""
import argparse
import difflib
from pathlib import Path
import re
import signal
import subprocess
import sys

from emulator_ui import BOOT, PARTS

# soft_spi_rx_byte of 1.0.4.12, its last instruction. In this boot only the format register 0b is read by pins.
ANSWER = ('cpu AddHook 0x10751040 "from Antmicro.Renode.Peripherals.CPU import RegisterValue; '
          'cpu.SetRegister(0, RegisterValue.Create(4, 32))"')
LOGGED = ('display', 'panelPins', 'gpio0', 'gpio2', 'i2c0', 'i2c2')
LINE = re.compile(r'\] (\w+): \[cpu: 0x\w+\] (Write|Read)\w+ (?:to|from) 0x(\w+)[^,]*, (?:value|returned) 0x(\w+)')
PINS = {0x2b: 'PIXEL_ENABLE', 0x2c: '1V2', 0x2d: '1V8', 0x4c: 'RESET_L', 0x4d: 'RESET_R'}
BANKS = {'gpio0': 0, 'panelPins': 1, 'gpio2': 2}
CHIPS = {('i2c0', 0x74): 'crown', ('i2c0', 0x48): 'light', ('i2c2', 0x70): 'pixel supply'}
EXPLAINED = {
    'pins': [(r'^\+PIXEL_ENABLE 0', 'ours switches the pixel supply off before anything else'),
             (r'^[+-]RESET_L 0', 'the stock sets the left reset low once more, early in its board setup')],
    'panel bytes': [(r'^[+-]18 0b', 'the stock writes the format register in two steps, ours in one'),
                    (r'^[+-]18 3e 7f', 'the stock writes the same current to one eye after the other, ours to both at once'),
                    (r'^\+02 00 2a', 'ours sends the row window also before the first frame')],
    'crown': [(r'^\+read (06=[0-9a-f]{2}|0e=20|0d=20)$', '1.0.7.22 verifies reset, resolution and mode')],
}


def record(image, out, milliseconds, more=()):
    out.mkdir(parents=True)
    script = out / 'parts.resc'
    script.write_text('\n'.join([*PARTS, *more] + [f'sysbus LogPeripheralAccess sysbus.{name} true' for name in LOGGED]) + '\n')
    launcher = subprocess.Popen([sys.executable, '-B', BOOT, image, '--output', out / 'machine', '--milliseconds', str(milliseconds),
                                 '--monitor-script', script], stdin=subprocess.DEVNULL, stdout=(out / 'launcher.log').open('wb'), stderr=subprocess.STDOUT)
    print(f'{image}: launcher PID {launcher.pid}', flush=True)

    def late(*_):
        raise SystemExit('stopped from outside')
    signal.signal(signal.SIGALRM, late)
    signal.signal(signal.SIGTERM, late)
    try:
        launcher.wait(900)
    finally:
        if launcher.poll() is None:         # our own launcher only; it ends the Renode it started
            launcher.terminate()
            launcher.wait(15)
    return out / 'machine/renode.log'


class Trace:
    def __init__(self, path):
        self.pins, self.panel, self.lcdc, self.chips = [], [], {}, {name: [] for name in CHIPS.values()}
        self.frames = 0
        target, written = {}, {}
        with open(path, errors='replace') as log:
            for line in log:
                match = LINE.search(line)
                if not match:
                    continue
                device, write, offset, value = match[1], match[2] == 'Write', int(match[3], 16), int(match[4], 16)
                if device in BANKS and write and offset in (0, 0xc):
                    for bit in range(32):
                        name = PINS.get(BANKS[device] * 32 + bit)
                        level = int(offset == 0)
                        if value >> bit & 1 and name and not self.frames:         # every write, also one that changes nothing
                            self.pins.append(f'{name} {level}')
                elif device == 'display' and write and offset < 0x1000 and not self.frames:
                    self.lcdc[offset] = value
                    if offset == 0x280:
                        count = (value + 0xd) >> 7
                        words = b''.join(self.lcdc.get(0x288 + 4 * i, 0).to_bytes(4, 'big') for i in range(2))
                        self.panel.append(f'{self.lcdc.get(0x284, 0):02x} {words[:count].hex(" ")}')
                    if offset == 0x224 and value & 1:
                        self.frames += 1
                elif device.startswith('i2c'):
                    if write and offset == 4:
                        target[device] = value & 0x7f
                    elif offset == 0x10:
                        self._i2c(device, target.get(device, 0), write, value, written.setdefault(device, {'sent': [], 'open': []}))

    def _i2c(self, device, address, write, value, state):
        chip = self.chips.get(CHIPS.get((device, address)))
        if write and value & 0x100:
            if state['sent']:
                state['register'], state['sent'] = state['sent'][0], []
            state['open'].append(state.get('register', 0))
            state['register'] = state.get('register', 0) + 1
        elif write:
            if value & 0x400:
                state['sent'] = []
            state['sent'].append(value & 0xff)
            if len(state['sent']) == 2 and chip is not None:
                chip.append(f'write {state["sent"][0]:02x}={state["sent"][1]:02x}')
        elif state['open']:
            register = state['open'].pop(0)
            if chip is not None:
                chip.append(f'read {register:02x}={value & 0xff:02x}')


def differences(title, stock, ours):
    found = [line for line in difflib.unified_diff(stock, ours, lineterm='', n=0) if line[0] in '+-' and line[:3] not in ('+++', '---')]
    reasons, open_ = {}, []
    for line in found:
        reason = next((text for pattern, text in EXPLAINED.get(title, []) if re.search(pattern, line)), None)
        if reason:
            reasons[reason] = reasons.get(reason, 0) + 1
        else:
            open_.append(line)
    print(f'{title}: {len(stock)} and {len(ours)} entries, {len(found)} differences, {len(open_)} without an explanation')
    for reason, count in reasons.items():
        print(f'    {count} x {reason}')
    for line in open_[:40]:
        print(f'  ???   {line}')
    return len(open_)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('stock', type=Path)
    parser.add_argument('ours', type=Path)
    parser.add_argument('out', type=Path, nargs='?')
    parser.add_argument('--logs', action='store_true')
    parser.add_argument('--milliseconds', type=int, default=9000)
    options = parser.parse_args()
    paths = [options.stock, options.ours]
    if not options.logs:
        if not options.out:
            parser.error('OUT is missing')
        paths = [record(p.resolve(), options.out.resolve() / name, options.milliseconds, [ANSWER] if name == 'stock' else []) for p, name in zip(paths, ('stock', 'ours'))]
    stock, ours = (Trace(p) for p in paths)
    if not stock.frames or not ours.frames:
        print(f'FAIL: no frame was started (stock {stock.frames}, ours {ours.frames})')
        return 1
    wrong = differences('pins', stock.pins, ours.pins)
    wrong += differences('panel bytes', stock.panel, ours.panel)
    keep = {o for o in set(stock.lcdc) | set(ours.lcdc) if o != 0xc0 and not 0x280 <= o < 0x298}      # address of the buffer; commands: in the panel bytes
    wrong += differences('LCDC at the first frame', *([f'{o:03x}={t.lcdc.get(o, 0):08x}' for o in sorted(keep)] for t in (stock, ours)))
    for chip in ('crown', 'light'):
        a, b = stock.chips[chip], ours.chips[chip]
        if not a or not b:
            print(f'{chip}: no traffic (stock {len(a)}, ours {len(b)} entries)')
            wrong += 1
        else:
            wrong += differences(chip, a[:len(b)], b[:len(a)]) if chip == 'light' else differences(chip, a, b)
    if stock.chips['pixel supply']:
        wrong += differences('pixel supply', stock.chips['pixel supply'], ours.chips['pixel supply'])
    else:
        print('pixel supply: NOT compared, the stock did not get that far')
        wrong += 1
    print('FAIL' if wrong else 'PASS')
    return bool(wrong)


if __name__ == '__main__':
    sys.exit(main())
