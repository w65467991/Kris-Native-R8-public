#!/usr/bin/env python3
"""Records everything on I2C bus 0 while the stock and our image run in the emulator, and compares it.

traffic.py OUT STOCK OURS        STOCK: the unpacked package of 1.0.4.12, OURS: a sim-image that stays, with both switches
traffic.py --logs OUT            only compares what is in OUT

Both get the same: start, charger in, 50 degrees, 25 degrees, charger out. Bus 0 holds the two gauges, the crown sensor and a light sensor. The recording is
the whole firmware with all its threads, unlike compare.py, on the gauge model of Battery.cs. Needs the emu-bench lock, and a Python with littlefs for
the stock's files.
"""
from collections import Counter
from pathlib import Path
import re
import statistics
import sys

from emulator import GAUGES, HERE, PARTS, Run, cell, charger, mark, run
import emulator

TAP = '\n'.join(f'''sysbus AddWatchpointHook {0x40006000 + offset:#x} DoubleWord Write "cpu.GetMachine()['sysbus.i2c0.left'].Tap({offset}, value)"''' for offset in (4, 0x10))
LIGHT = f'include @{HERE.parent}/display/LightSensor.cs\nmachine LoadPlatformDescriptionFromString "light: I2C.LightSensor @ i2c0 0x48"'
# The stock talks to the charging case over this UART and opens it when the charger goes: without a model it asserts there (start_recv_dma_with_mask 0x105be458).
CASE = 'machine LoadPlatformDescriptionFromString "caseUart: UART.BesUart @ sysbus 0x40011000"'
NAMES = {0x36: 'left gauge', 0x76: 'right gauge', 0x0b: 'left gauge, upper half', 0x4b: 'right gauge, upper half', 0x74: 'crown', 0x48: 'light sensor', 0x30: 'LED driver'}
GAUGE = (0x36, 0x76, 0x0b, 0x4b)
PHASES = ('charger in', 'warm', 'cool', 'charger out', 'end')


def steps(start):
    return [run(start), charger(True), run(20), mark('warm'), cell(82, 4000, 50), run(25), mark('cool'), cell(82, 4000, 25), run(25), charger(False), run(15)]


class Traffic:
    """transfers: (ms, address, 'read' or 'write', register, value or count)"""

    def __init__(self, path):
        self.transfers, self.marks, pending = [], {}, {}
        self.console = (path.parent / 'uart0.log').read_text(errors='replace')
        for line in path.read_text().splitlines():
            ms, what = line.split(' ', 1)
            match = re.fullmatch(r'i2c (\w\w)((?: [0-9a-f]{2})*)(?: r(\d+))?', what)
            if not match:
                if what in PHASES:
                    self.marks[what] = float(ms)
                continue
            address, sent, count = int(match[1], 16), bytes.fromhex(match[2]), int(match[3] or 0)
            if count:
                register = sent[0] if sent else pending.pop(address, None)      # a read may be one transfer or two
                self.transfers.append((float(ms), address, 'read', register, count))
            elif len(sent) == 1:
                pending[address] = sent[0]
            elif sent:
                value = int.from_bytes(sent[1:], 'little')
                self.transfers.append((float(ms), address, 'write', sent[0], f'{value:0{2 * len(sent) - 2}x}'))

    def some(self, kind, addresses, begin=0.0, end=1e12):
        return [t for t in self.transfers if t[2] == kind and t[1] in addresses and begin <= t[0] < end]

    def writes(self, address, begin=0.0, end=1e12, lock=False):
        return [f'{register:02x}={value}' for _, _, _, register, value in self.some('write', [address], begin, end) if lock or register != 0x61]


def period(times):
    gaps = [b - a for a, b in zip(times, times[1:])]
    return f'{statistics.median(gaps):.0f}' if gaps else '-'


def compare(stock, ours):
    print(f'transfers: stock {len(stock.transfers)}, ours {len(ours.transfers)}')
    for address in sorted({t[1] for t in stock.transfers + ours.transfers}):
        print(f'\n0x{address:02x} {NAMES.get(address, "?")}')
        for name, traffic in (('stock', stock), ('ours', ours)):
            reads, writes = traffic.some('read', [address]), traffic.some('write', [address])
            registers = Counter(t[3] for t in reads)
            print(f'  {name:5} reads  {len(reads):5}: ' + (' '.join(f'{r:02x}' for r in sorted(registers, key=lambda r: -1 if r is None else r) if r is not None) or '-'))
            print(f'  {name:5} writes {len(writes):5}: ' + ' '.join(sorted({f'{t[3]:02x}={t[4]}' for t in writes})))
    print('\ncharging, writes without the lock register, repeated ones once')
    for begin, end in zip(PHASES, PHASES[1:]):
        for name, traffic in (('stock', stock), ('ours', ours)):
            if begin not in traffic.marks or end not in traffic.marks:
                emulator.check(False, f'{name}: phase {begin} is missing')
                continue
            for address in (0x36, 0x76):
                found = traffic.writes(address, traffic.marks[begin], traffic.marks[end])
                feeds = [t[0] for t in traffic.some('write', [address], traffic.marks[begin], traffic.marks[end]) if t[3] == 0 and t[4] == 'ffdf']
                once = [w for i, w in enumerate(found) if w not in found[:i]]
                first = {w: next(t[0] for t in traffic.some('write', [address], traffic.marks[begin], traffic.marks[end])
                                 if f'{t[3]:02x}={t[4]}' == w) - traffic.marks[begin] for w in once}
                print(f'  {begin:11} {name:5} {address:02x}: ' + ' '.join(f'{w} after {first[w]:.0f} ms,' for w in once) + f' {len(feeds)} permissions, every {period(feeds)} ms')
    for address in (0x36, 0x76):
        allowed = set(stock.writes(address, lock=True))
        mine = set(ours.writes(address, lock=True))
        emulator.check(bool(mine) and mine <= allowed, f'0x{address:02x}: every value of ours is one the stock wrote in this run; not: {sorted(mine - allowed)}')
        charging = [t[0] for t in ours.some('write', [address]) if t[3] == 0]
        emulator.check(len(charging) > 100, f'0x{address:02x}: ours charged ({len(charging)} permissions)')
    for name, traffic in (('stock', stock), ('ours', ours)):
        gone, end = traffic.marks.get('charger out', 0), traffic.marks.get('end', 0)
        alive = [t for t in traffic.transfers if end - 12000 <= t[0] <= end]           # any chip: the stock reads the gauges only when something happens
        emulator.check('Assertion failed' not in traffic.console and 'R8-BOOT: reset' not in traffic.console and bool(alive),
                       f'{name}: no crash, and {len(alive)} transfers in the last 12 s')
        for address in (0x36, 0x76):
            off = [t[0] - gone for t in traffic.some('write', [address], gone, end) if (t[3], t[4]) == (0x0b, '7007')]
            late = [t[0] - gone for t in traffic.some('write', [address], gone, end) if (t[3], t[4]) == (0, 'ffdf')]
            emulator.check(len(off) == 1 and not [ms for ms in late if ms > off[0]],
                           f'{name} 0x{address:02x}: manual charging off {[round(ms) for ms in off]} ms after the charger went, last permission after {round(max(late, default=0))} ms')
    # 0x00 is Status. The stock reads it when a gauge raises its alert pin (max17335_process_interrupt 0x107451d4), which does not happen in this run.
    extra = {t[3] for t in ours.some('read', GAUGE)} - {t[3] for t in stock.some('read', GAUGE)} - {0}
    emulator.check(not extra, f'registers of the gauges that ours reads and the stock does not, but for Status: {[f"{r:02x}" for r in sorted(extra, key=str)]}')


def main():
    if sys.argv[1] == '--logs':
        out = Path(sys.argv[2]).resolve()
    else:
        out, stock, ours = (Path(x).resolve() for x in sys.argv[1:4])
        Run(stock, out, 'stock', *steps(40), before=f'{LIGHT}\n{CASE}\n{TAP}', parts=GAUGES, options=['--resources'], limit=900)
        Run(ours, out, 'ours', *steps(10), before=f'{LIGHT}\n{TAP}', parts=PARTS, limit=300)
    compare(*(Traffic(out / name / 'run/battery.log') for name in ('stock', 'ours')))
    print('FAIL' if emulator.failures else 'PASS')
    return bool(emulator.failures)


if __name__ == '__main__':
    sys.exit(main())
