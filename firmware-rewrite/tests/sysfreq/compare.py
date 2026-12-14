#!/usr/bin/env python3
"""Compare the stock's AP mux and SYSPLL ownership against R8 in Unicorn, and show what the stock's mode-3 PMU step does
with the rail R8 runs on (BOOT2's, as image 213 read it) and with the stock's own row 4."""
import struct
import sys
from pathlib import Path

from unicorn import UC_HOOK_MEM_READ
from unicorn.arm_const import UC_ARM_REG_PRIMASK

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'display'))
from harness import Ours, Stock, instructions

CMU, AON = 0x40000000, 0x40080000
CLOCK, CLEAR, DIV, PLL, PLL_CLEAR = (CMU + offset for offset in (0x60, 0x64, 0x70, 0xe4, 0xe8))
CYCCNT = 0xe0001004
BASE = 0x00c00718
DIVIDERS = 0x1060100c
PMU_ID = {0x00: 0x18f0, 0x01: 0x0650, 0x4a: 0x43, 0x15: 0x43}
BOOT2_RAIL = {**PMU_ID, 0x0d: 0xa299, 0x46: 0x4c84, 0x74: 0x4084, 0x115: 0x5a8e, 0x72: 0x198e}     # image 213 on the glasses
ROW4_RAIL = {**BOOT2_RAIL, 0x46: 0x4c75, 0x74: 0x4075}                                             # part 19 §2: the stock's row 4 here
VOTES_RECORDER, VOTES_FLOOR = 0x01000810, 0x01000800                                              # 111's live word: PSRAM 0x800 standing
PMU_VOTES = 0x20107314
PLL_USERS = 0x201073ae
checks = 0


def same(label, actual, expected):
    global checks
    if actual != expected:
        fmt = lambda rows: [(hex(address), hex(value)) for address, value in rows]
        raise AssertionError(f'{label}\nR8    {fmt(actual)}\nstock {fmt(expected)}')
    checks += 1
    print(f'PASS: {label}, {len(actual)} writes')


class Clocks:
    def __init__(self, machine, ours=False):
        self.machine, self.ours = machine, ours
        self.words = {CLOCK: BASE, DIV: DIVIDERS, PLL: 0x22, AON + 0x4c: 0x00c00000,
                      AON + 0x184: 0x2000, 0x40320404: 0x20000, 0x4032019c: 2, 0x40320200: 1}
        self.writes = []

    def read(self, address, size):
        return self.words.get(address)

    def write(self, address, value, size):
        if address not in (CLOCK, CLEAR, DIV, PLL, PLL_CLEAR):
            return False
        assert size == 4
        if self.ours and address in (CLOCK, CLEAR, DIV):
            assert self.machine.uc.reg_read(UC_ARM_REG_PRIMASK) == 1
            assert 0x100000 <= self.machine.r(15) < 0x101000
        self.writes.append((address, value))
        if address in (CLOCK, PLL):
            self.words[address] |= value
        elif address in (CLEAR, PLL_CLEAR):
            self.words[address - 4] &= ~value
        else:
            self.words[address] = value
        return True


def hardware(machine, ours=False):
    clocks = Clocks(machine, ours)
    machine.devices.insert(0, clocks)
    return clocks


def pmu_read(machine, values):
    machine.uc.mem_write(machine.r(1), struct.pack('<H', values[machine.r(0)]))
    return 0


def pmu_write(machine, values, writes):
    reg, value = machine.r(0), machine.r(1)
    values[reg] = value
    writes.append((reg, value))
    return 0


class Target(Ours):
    def hook(self, address, function):
        if not isinstance(address, str) or address in self.symbols:
            super().hook(address, function)


def ours(elf):
    m = Target(elf=elf)
    clocks = hardware(m, True)
    pmu, writes = BOOT2_RAIL.copy(), []
    m.hook('io_pmu_read', lambda one: pmu_read(one, pmu))
    m.hook('io_pmu_write', lambda one: pmu_write(one, pmu, writes))
    m.hook('io_syspll_read', lambda one: one.uc.mem_write(one.r(0), struct.pack('<4H', 0x9ba6, 0x20c4, 6, 0)) or 0)
    m.uc.hook_add(UC_HOOK_MEM_READ,
                  lambda uc, *_: uc.mem_write(CYCCNT, struct.pack('<I', int(m.us * 48) & 0xffffffff)),
                  begin=CYCCNT, end=CYCCNT + 3)
    return m, clocks, writes


def stock_rail(rail):
    m = Stock(pmu=True)
    pmu, writes = rail.copy(), []
    m.hook(0x106c1c, lambda one: pmu_read(one, pmu))
    m.hook(0x106d30, lambda one: pmu_write(one, pmu, writes))
    for address, value in {
        0x20107318: b'\x03\x01\x06',  # mode, derived metal, PMU type
        0x20106ed8: b'\x00\x55',      # efficiency and VCORE_L sleep
        0x20106d5a: b'\x00',          # DCDC ds, 0 live (111)
        0x20106d5f: b'\x00',          # DCDC da, 0 live (111)
        0x20106d64: b'\x05\x05\x00',  # VCORE_L trims, 5 live (111: 0x8e - 5 = 0x89, type 6's row 4), module 6 trim
        0x2011b28a: b'\x00',          # software ramp
    }.items():
        m.uc.mem_write(address, value)
    # Run pmu_open's descriptor initialization, stopping before it reads any fuses.
    def before_fuses(machine):
        machine.uc.emu_stop()
        return machine.JUMP

    m.hook(0x101932fe, before_fuses)
    m.call(0x10192db6, instructions=3000)
    assert m.r(15) == 0x101932fe
    assert m.uc.mem_read(0x20106ed9, 3) == bytes((0x55, 0x4c, 0x0a))
    return m, writes, pmu


def check(elf):
    m, clock, pmu = ours(elf)
    stock = Stock()
    stock_clock = hardware(stock)
    assert m.call('sysfreq_request', 29, 0x13) == 0
    assert stock.call(0x104120, 0x13) == 0
    same('mux 0x0b to 0x13', [w for w in clock.writes if w[0] != PLL], stock_clock.writes)
    assert not pmu, f'R8 wrote the PMU on the raise: {pmu}'
    clock.writes.clear()
    stock_clock.writes.clear()
    pmu.clear()
    m.call('sysfreq_release', 29)
    assert stock.call(0x104120, 0x0b) == 0 and m.call('sysfreq_level') == 0x0b
    same('mux 0x13 to 0x0b', clock.writes, stock_clock.writes)
    assert not pmu, f'R8 wrote the PMU on the lowering: {pmu}'

    stock.uc.mem_write(PLL_USERS, struct.pack('<H', 1 << 11))
    stock_clock.writes.clear()
    clock.writes.clear()
    assert m.call('sysfreq_pll_take', 6) == 0 and stock.call(0x1141cc, 1, 6) == 0      # the pixel user; the system user goes through the governor
    same('PLL acquire with PSRAM standing', clock.writes, stock_clock.writes)
    assert clock.writes == [(PLL, 0x20)]
    stock_clock.writes.clear()
    clock.writes.clear()
    m.call('sysfreq_pll_give', 6)
    stock.call(0x104050, 1, 6)
    same('PLL release with PSRAM standing', clock.writes, stock_clock.writes)
    assert not clock.writes

    # The stock on its own row 4: the recorder's vote and its release change no PMU word. Its step still rewrites module 6's two
    # fields (0x0d, 0x72) with the values they hold, every time; R8 writes nothing, so it skips those two no-op writes.
    for votes, label in ((VOTES_RECORDER, 'the recorder vote'), (VOTES_FLOOR, 'the floor vote')):
        stock, pmu_writes, live = stock_rail(ROW4_RAIL)
        stock.put(PMU_VOTES, votes)
        stock.call(0x10f01c, 0)
        same(f'PMU at {label}, stock on row 4: the same values rewritten', pmu_writes, [(0x0d, ROW4_RAIL[0x0d]), (0x72, ROW4_RAIL[0x72])])
        assert live == ROW4_RAIL, live
    # Known deviation 18, from the stock's own step: on BOOT2's rail it lowers the buck to row 4's 0x75; R8 never does.
    stock, pmu_writes, live = stock_rail(BOOT2_RAIL)
    stock.put(PMU_VOTES, VOTES_FLOOR)
    stock.call(0x10f01c, 0)
    shown = ' '.join(f'{r:02x}={v:04x}' for r, v in pmu_writes)
    assert pmu_writes and live[0x46] == 0x4c75 and live[0x74] & 0xff == 0x75, shown
    print(f'deviation 18: on BOOT2\'s rail the stock lowers the buck, {len(pmu_writes)} writes: {shown}')
    instructions()
    print(f'{checks} stock store comparisons passed')


if __name__ == '__main__':
    check(Path(sys.argv[1]))
