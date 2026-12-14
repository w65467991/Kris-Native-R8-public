#!/usr/bin/env python3
"""bsp/sleep.c against the stock's own deep sleep, hal_sleep_proc 0x12eb38 in its mode 1, from the same state. Both run in Unicorn
(tests/display/harness.py, with tests/armv81m.py for the Cortex-M55's own instructions); registers outside the processor are a
table that keeps what was written, with models of the PSRAM controller and an idle NOR controller.

Compared, in order: every write to the clock units (0x40000000, 0x40080000), the power switches (0x40085000), the PSRAM controller,
the PMU's bus where the sleep itself writes it, and the analog registers by chip, register and value. Left out, each with its reason
(docs/hw/power.md section 6):
  NOR controller         the stock's deep power-down of the NOR (0xb9, 0xab); ours leaves it in standby, so that a reset finds it readable
  0x40000194             the stock gates the watchdog's clock; ours keeps it running
  0x40000290, 0x40000074 the stock reloads the 6 MHz counter; ours adds the lost time in software (boot_time_slept)
  PMU 0x84, 0x164        follow flags of the stock's pmu_open, which our image does not run
  chip 5 register 0x51   ours reads the PSRAM's DLL before the first sleep and after each wake-up (hardware review); the stock does not
  the PMU bus's framing  each side's own transfer routine (hal_spi_*, pmu_transfer); the analog accesses themselves are compared
Then the same with deliberately wrong versions of ours, which must be found, and the test of the backstops: only the watchdog's and
the timer's line in the wake masks, the alarm at 30 s.

usage: sleep_compare.py [--quick]: builds bsp/sleep.c with the others for a Cortex-M7 itself, and once per wrong version"""
import bisect
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from elftools.elf.elffile import ELFFile

import harness
from harness import Ours, Stock

HERE = Path(__file__).resolve().parent
BSP = HERE.parents[1] / 'bsp'
FILLS = (0, 0xffffffff, 0xa5c3f019, 0x5a3c0fe6)
WRONG = (                                               # each must be found
    ('a wake mask not copied', 'R(SYS + 0x88) = wake[1];', 'R(SYS + 0x88) = 0;'),
    ('no SLEEPDEEP', 'R(SCR) = 4;', 'R(SCR) = 0;'),
    ('the 22 slow counts after the wake-up left out', 'slow_wait(0x16);', 'slow_wait(0);'),
    ('oscillator left on', 'R(SYS + 0x64) = 0x02000c40;', 'R(SYS + 0x64) = 0x02000c00;'),
    ('RAM of the core not kept', '| 0x0000ffffu;', '| 0x0000fff0u;'),
    ('PSRAM not powered down', 'R(MC + 0x04) = 0x10;', 'R(MC + 0x04) = 0x00;'),
    ('the PMU bus left in its sleep setting', '    R(SPI + 0x80) = R(SPI + 0x80) & ~1u;\n', ''),
    ('codec bit not set', '(uint16_t)(codec | 0x10)', '(uint16_t)(codec | 0x20)'),
    ('clocks put back in the wrong order', '    R(SYS + 0x60) = cmu_60 & 0x20;\n    R(SYS + 0x60) = cmu_60 & 0x1000;', '    R(SYS + 0x60) = cmu_60 & 0x1000;\n    R(SYS + 0x60) = cmu_60 & 0x20;'),
    ('the test wakes on every line', 'wake[2] = wake[3] = 0;', 'wake[2] = wake[3] = 1;'),
    ('the test sleep without the request', 'bool test = DEEP_SLEEP_TEST && test_armed &&', 'bool test = DEEP_SLEEP_TEST &&'),
    ('a watchdog wake-up not taken back', '            bool watchdog = boot_sleep_test_watchdog();', '            bool watchdog = false;'),
    ('switched on without the backstop', '(test & SLEEP_TEST_BY_WATCHDOG));', '(test & 0));'),
    ('deep sleep although it is off', '    if (!test && !sleep_state.on) return false;', '    if (0) return false;'),
    ("the test's alarm left in place", '            board_alarm_again();', ''),
    ("the PSRAM's DLL and word not looked at after the wake-up", '    if (powered_down) after_wake(canary);', '    (void)canary;'),
    ('lost RAM not noted', 'if (lost) switch_off(SLEEP_RAM_LOST, lost);', '(void)lost;'),
    ('an unlocked DLL let through', '            boot_panic(__FILE__, __LINE__, "PSRAM DLL not locked after deep sleep", dll);', '            break;'),
    ('PSRAM woken by an access alone', '        R(MC + 0x04) = 0x20;                    /* hal_psram_mc_set_cmd_nop 0x10a45c */\n', ''),
    ('a PSRAM that did not answer let through', 'if (!mc_until(1, 0)) boot_panic', 'if (0) boot_panic'),
    ('PSRAM word not compared', 'if (PSRAM_PAST_CACHE(&psram_word) != canary) boot_panic', 'if (0) boot_panic'),
    ('PSRAM word written in power-down', '    psram_word = canary;                                /* write-through: in PSRAM before it powers down */\n', ''),
)


def build(folder, sleep_source, strict=True, test=False):
    (folder / 'sleep.c').write_text(sleep_source)
    elf = folder / ('test.elf' if test else 'ours.elf')
    subprocess.run(['arm-none-eabi-gcc', '-mcpu=cortex-m7', '-mfloat-abi=hard', '-mfpu=fpv5-d16', '-mthumb', '-std=gnu11', '-O2', '-ffreestanding',
                    '-fno-builtin', '-nostdlib', '-Wall', '-Wextra', *(['-Werror'] if strict else []), '-DBSP_TEST', '-DDEEP_SLEEP=1', f'-DDEEP_SLEEP_TEST={int(test)}', f'-I{HERE / "shim"}', f'-I{BSP}',
                    '-T', HERE.parent / 'display/target.ld', HERE / 'target_sleep.c', BSP / 'display.c', BSP / 'input.c', BSP / 'i2c.c',
                    folder / 'sleep.c', '-lgcc', '-o', elf], check=True)
    return elf
NVIC = (0x00000400, 0x0c000000, 0x00008000, 0x0000003c)    # watchdog 10; timer 59, line 58; 79; radio 102..105
failures, quiet = 0, False


def check(name, good, detail=''):
    global failures
    if not good:
        failures += 1
        if not quiet:
            print(f'  FAIL {name} {detail}')
    return good


class Devices:
    """PSRAM controller: state in 0x404 bits 16..19, 4 running, 2 power-down. NOR controller: idle. The analog chips: a table each."""

    def __init__(self, machine):
        self.m, self.state, self.analog, self.cs, self.clock, self.alias, self.busy = machine, 4, [], 0, [], None, False

    def read(self, address, size):
        if self.alias is not None and address == self.alias + 0x20000000:      # PSRAM past the cache: the same word
            return self.m.word(self.alias)
        if address == 0x40320404:
            return self.state << 16 | self.busy
        if address == 0x4019000c:
            return 0
        if address == 0x401a001c:
            return 0                                    # no DMA channel runs
        if address == 0x4000b018:
            return 0                                    # serial output idle
        return None

    def write(self, address, value, size):
        if address == 0x40000060:
            self.clock.append(self.m.us)
        if address == 0x40320004 and value == 0x10:
            self.state = 2
        elif address == 0x40320024 and value == 8:
            self.state = 4
        elif address == 0x4000a004:
            self.cs = value >> 7 & 15
        elif address == 0x4000a008:
            register = value >> 18 & 0x3ff
            self.analog.append((self.cs, register, 'read' if value >> 28 & 1 else 'write', None if value >> 28 & 1 else value >> 2 & 0xffff))
        return False


def prepare(m, fill):
    m.uc.mem_map(0x21200000, 0x100000)
    devices = Devices(m)
    m.devices.insert(0, devices)
    for i, word in enumerate(NVIC):
        m.put(0xe000e100 + 4 * i, word)
    m.registers[0x40190204] = 1 << 19 if fill != 0x5a3c0fe6 else 0      # two NOR chips side by side (LIKELY on this board); once not
    m.registers[0x4000a000] = 0x001c0100                # the PMU's bus as BOOT2 and the stock leave it
    m.registers[0x400000c8] = 1                         # its hardware lock is free
    m.registers[0x40080100] = 1                         # and the one for pads and clocks
    m.pmu.values[5, 0x51] = 0x0052                      # the PSRAM's DLL, locked (ours checks it, bsp/sleep.c after_wake)
    return devices


def stock_run(fill):
    m = Stock(fill, pmu=True)
    devices = prepare(m, fill)
    m.uc.mem_write(0x2010731a, bytes([6]))              # PMU type 6
    m.call('hal_analogif_open')
    m.call('hal_psc_core_init_ram_ret_mask')            # as hal_cmu_module_init_state 0x101960a4 does at the stock's start
    m.uc.mem_write(0x20104592, b'\0')                   # the mode byte: 1, the mode ours takes; the image has 2, which means 4
    m.log.clear()
    devices.analog.clear()
    wfi = 0x12e710
    m.call('hal_sleep_proc', 0)
    check('the stock slept', m.r(15) & ~1 in (wfi, wfi + 2), hex(m.r(15)))
    m.scr, start = m.word(0xe000ed10), m.us
    devices.clock.clear()
    m.log.append(('N', 'WFI'))
    m.uc.emu_start(wfi + 2 | 1, 0xffffffff)
    m.back = back_time(devices, start)
    return m, devices


def back_time(devices, start):
    """From the WFI to the first write of the PLL register 0x40000060 after it, in the machine's microseconds."""
    return min((us for us in devices.clock if us >= start), default=start) - start


def ours_run(elf, fill, wfis, before=None, at_wfi=None):
    m = Ours(fill, elf)
    devices = prepare(m, fill)
    devices.alias = m.symbols.get('psram_word')
    devices.word_written = []                           # the PSRAM controller's state at each write of that word: 4 = running
    if devices.alias is not None:
        from unicorn import UC_HOOK_MEM_WRITE
        m.uc.hook_add(UC_HOOK_MEM_WRITE, lambda uc, access, address, size, value, data: devices.word_written.append(devices.state),
                      begin=devices.alias, end=devices.alias + 3)
    m.hook('boot_time_us', lambda m: (m.set(1, int(m.us) >> 32), int(m.us) & 0xffffffff)[1])
    m.panic = False

    def panic(machine):                                 # our stub never returns: stop the run here
        machine.panic = True
        machine.uc.emu_stop()
    m.hook('boot_panic', panic)
    if before:
        before(m)
    m.log.clear()
    devices.analog.clear()
    m.call('sleep_deep', 1000000)
    at = m.r(15) & ~1
    slept = any(at in (wfi, wfi + 2) for wfi in wfis)
    m.scr, start = m.word(0xe000ed10), m.us
    devices.clock.clear()
    if slept:
        m.log.append(('N', 'WFI'))
        m.after_wfi = len(devices.analog)
        if at_wfi:
            at_wfi(m)
        m.uc.emu_start(at + 2 * (at in wfis) | 1, 0xffffffff)
    m.back = back_time(devices, start)
    return m, devices, slept


SKIPPED = {0x40000194, 0x40000290, 0x40000074,
           0x400000c8, 0x40080100}                  # the hardware locks of the PMU's bus and of pads and clocks: taken and given back
TRANSFER = ('hal_spi_', 'hal_ispi_', 'hal_analogif', 'get_frame_bytes', 'pmu_transfer', 'hardware_lock', 'io_analog', 'io_pmu',
            'pmu_begin', 'pmu_frame', 'pmu_end', 'hal_memsc')


def writes(m, where):
    """The compared writes, as text, in order."""
    out = []
    for entry in m.log:
        if entry[0] == 'N':
            if entry[1] == 'WFI':
                out.append('WFI')
            continue
        kind, address, value, size, pc = entry
        if kind != 'W' or address in SKIPPED:
            continue
        if where(pc).startswith(TRANSFER):
            continue
        if address >> 16 == 0x4019:                     # the stock's NOR deep power-down: ours leaves it in standby (power.md)
            continue
        if address == 0x40320080 or (address == 0x40320004 and value == 0x20):
            continue                                    # PSRAM woken by a NOP as the stock's mode 4 does it (0x10ae7c), checked below
        if address >> 16 in (0x4000, 0x4008, 0x4032):
            out.append(f'{address:08x}={value:08x}')
    return out


def analog(devices):
    return [f'{chip}:{register:03x} {kind}' + ('' if value is None else f' {value:04x}') for chip, register, kind, value in devices.analog
            if (chip, register) not in ((0, 0x84), (0, 0x164), (5, 0x51))]       # 5:051: our check of the PSRAM's DLL


def symbols(elf):
    with open(elf, 'rb') as stream:
        file = ELFFile(stream)
        table = sorted((s['st_value'] & ~1, s.name) for s in file.get_section_by_name('.symtab').iter_symbols()
                       if s['st_info']['type'] == 'STT_FUNC')
    listing = subprocess.run(['arm-none-eabi-objdump', '-d', '--section=.itcm', elf], check=True, capture_output=True, text=True).stdout
    wfi = [int(line.split(':')[0], 16) for line in listing.splitlines() if line.split('\t')[-1].strip() == 'wfi']
    return table, wfi


def compare(elf, test_elf=None, silent=False):
    global failures, quiet
    failures, quiet = 0, silent
    table, wfis = symbols(elf)
    check('WFI only in the ITCM code', wfis, wfis)        # the compiler may copy the way to it once per branch

    def ours_where(pc):
        i = bisect.bisect_right(table, (pc & ~1, '~')) - 1
        return table[i][1] if i >= 0 else hex(pc)

    for fill in FILLS:
        stock, stock_devices = stock_run(fill)
        mine, my_devices, slept = ours_run(elf, fill, wfis, lambda m: m.put(m.word(m.address('sleep_test_note')), 0x53570000))
        check(f'{fill:#x}: ours slept', slept and not mine.panic)
        check(f'{fill:#x}: SLEEPDEEP at the WFI', stock.scr == 4 and mine.scr == 4, f'stock {stock.scr}, ours {mine.scr}')
        check(f'{fill:#x}: the way back takes as long', abs(stock.back - mine.back) < 200 and (stock.back > 1000 or fill & 0x20),
              f'stock {stock.back:.0f} us, ours {mine.back:.0f} us')         # 22 slow counts unless 0x8c bit 5
        theirs, ours = writes(stock, lambda pc: stock.image.where(pc)), writes(mine, ours_where)
        if not check(f'{fill:#x}: register writes', theirs == ours) and not quiet:
            import difflib
            print('\n'.join(difflib.unified_diff(theirs, ours, 'stock', 'ours', lineterm='', n=2)))
        a, b = analog(stock_devices), analog(my_devices)
        check(f'{fill:#x}: analog accesses', a == b, f'\n    stock {a}\n    ours  {b}')
        if not quiet:
            print(f'{fill:#010x}: {len(ours)} writes and {len(b)} analog accesses as the stock\'s, in its order')

    blocked, _, slept = ours_run(elf, 0, wfis, lambda m: m.put(m.address('sleep_test_sysfreq'), 1))
    check('sysfreq hold vetoes deep sleep before PMU or clock stores', not slept and not writes(blocked, ours_where))
    if not quiet:
        print('SYSPLL or system clock hold vetoed deep sleep')

    # After the wake-up ours reads the PSRAM's DLL (hardware review): not locked means a reset, moved means no more deep sleep;
    # a canary word that changed means RAM was lost: noted, no more deep sleep.
    def note(m, which):
        return m.word(m.word(m.address('sleep_test_note')) + 4 * (which - 1))
    def panicked(m):
        pass                                            # ours_run() hooks boot_panic for every run
    mine, my_devices, slept = ours_run(elf, 0xa5c3f019, wfis, lambda m: (m.put(m.word(m.address('sleep_test_note')), 0x53570000), panicked(m)))
    check('the PSRAM word is written while PSRAM runs, not in power-down', my_devices.word_written == [4], my_devices.word_written)
    check('the DLL is read after the wake-up', any(entry[:3] == (5, 0x51, 'read') for entry in my_devices.analog[getattr(mine, 'after_wfi', len(my_devices.analog)):]))
    check('nothing switched off: the note says on, since 45 s', note(mine, 2) >> 12 == ord('O') << 12 | 45 and not mine.panic, hex(note(mine, 2)))
    mine, _, _ = ours_run(elf, 0xa5c3f019, wfis, lambda m: (m.put(m.word(m.address('sleep_test_note')), 0x53570000), panicked(m)),
                          lambda m: m.pmu.values.__setitem__((5, 0x51), 0x0012))
    check('a DLL that lost its lock: reset', mine.panic)
    mine, _, _ = ours_run(elf, 0xa5c3f019, wfis, lambda m: (m.put(m.word(m.address('sleep_test_note')), 0x53570000), panicked(m)),
                          lambda m: m.pmu.values.__setitem__((5, 0x51), 0x0055))
    check('a DLL whose count moved: noted, off for the run', note(mine, 2) == (ord('L') << 24 | 45 << 12 | 0x12 << 6 | 0x15) and not mine.panic
          and mine.call('sleep_switch', 1) == 0, hex(note(mine, 2)))
    mine, _, _ = ours_run(elf, 0xa5c3f019, wfis, lambda m: (m.put(m.word(m.address('sleep_test_note')), 0x53570000), panicked(m)),
                          lambda m: m.put(0x202e6100, 0))
    check('RAM lost: noted, off for the run', note(mine, 2) == (ord('R') << 24 | 45 << 12 | 2) and mine.call('sleep_switch', 1) == 0, hex(note(mine, 2)))

    # The PSRAM's explicit wake-up after a deep sleep, as hal_psram_wakeup 0x10ae7c in mode 4: 0x80 cleared (it slept more than 3 slow
    # counts), the NOP command, 0x80 back, then the mode-1 tail.
    mine, _, _ = ours_run(elf, 0xa5c3f019, wfis, lambda m: m.put(m.word(m.address('sleep_test_note')), 0x53570000))
    seen, after = [], False
    for entry in mine.log:
        if entry[0] == 'N' and entry[1] == 'WFI':
            after = True
        elif after and entry[0] == 'W' and entry[1] >> 16 == 0x4032:
            seen.append(f'{entry[1]:08x}={entry[2]:08x}')
    check('PSRAM woken as in the stock\'s mode 4', seen[:4] == ['40320080=00000000', '40320004=00000020', '40320080=a5c3f019', '40320024=0000000a'], seen[:5])
    check('kind 5 says how PSRAM woke', mine.word(mine.address('sleep_state') + 68) > 0, mine.word(mine.address('sleep_state') + 68))
    check('the PSRAM word is written while PSRAM runs, not in power-down', my_devices.word_written == [4], my_devices.word_written)
    mine, _, _ = ours_run(elf, 0xa5c3f019, wfis, lambda m: (m.put(m.word(m.address('sleep_test_note')), 0x53570000), panicked(m)),
                          lambda m: setattr(m.devices[0], 'busy', True))
    check('PSRAM that does not finish the wake-up: reset', mine.panic)
    mine, _, _ = ours_run(elf, 0xa5c3f019, wfis, lambda m: (m.put(m.word(m.address('sleep_test_note')), 0x53570000), panicked(m)),
                          lambda m: m.put(m.symbols['psram_word'], 0))
    check('a word of PSRAM lost: reset', mine.panic)

    if not test_elf:
        return failures
    # The backstops' test (--sleep-test): masks with only the watchdog and the timer, the alarm at 30 s.
    table, wfis = symbols(test_elf)
    mine, _, slept = ours_run(test_elf, 0xa5c3f019, wfis)
    note = mine.word(mine.word(mine.address('sleep_test_note')))
    check('test: not before it is armed (kind 7)', note == 0 and mine.word(mine.address('sleep_test_alarm_us')) == 0, hex(note))

    def armed(m, expired):
        m.call('sleep_test_arm')
        m.put(m.address('sleep_test_watchdog_expired'), expired)
    for expired in (0, 1):
        mine, _, slept = ours_run(test_elf, 0xa5c3f019, wfis, lambda m: armed(m, expired))
        masks = [line for line in writes(mine, ours_where) if line[:8] in ('40000084', '40000088', '400001d4', '4000021c')]
        check('test: only lines 10 and 59 wake', masks == ['40000084=00000400', '40000088=08000000', '400001d4=00000000', '4000021c=00000000'], masks)
        note = mine.word(mine.word(mine.address('sleep_test_note')))
        check(f'test: the note says it woke{", by the watchdog" if expired else ""}', slept and note >> 16 == 0x5357 and bool(note & 0x8000) == bool(expired), hex(note))
        check('test: an expiry taken back, so the run goes on', mine.word(mine.address('sleep_test_watchdog_taken')) == expired)
        check('test: the alarm at 30 s', mine.word(mine.address('sleep_test_alarm_us')) == 30000000)
        check('test: and the usual alarm again afterwards', mine.word(mine.address('sleep_test_alarm_again')) == 1)
        check('test: armed once only', mine.call('sleep_test_arm') == 0)
        # deep sleep in a --sleep-test image: off from the start; on only on request, and only after the watchdog woke the test
        check(f'switching on {"granted after the watchdog" if expired else "refused after the timer"}', mine.call('sleep_switch', 1) == expired)
        if expired:
            mine.log.clear()
            mine.call('sleep_deep', 1000000)
            check('then a usual deep sleep', any(mine.r(15) & ~1 in (w, w + 2) for w in wfis), hex(mine.r(15)))
            check('and the note says on', mine.word(mine.word(mine.address('sleep_test_note')) + 4) >> 24 == ord('O'))
            check('off again on request', mine.call('sleep_switch', 0) == 0 and mine.word(mine.word(mine.address('sleep_test_note')) + 4) >> 24 == ord('F'))
    machine = Ours(0xa5c3f019, test_elf)
    prepare(machine, 0xa5c3f019)
    machine.log.clear()
    result = machine.call('sleep_deep', 1000000)
    check('a --sleep-test image, not armed, not switched on: no deep sleep, no register touched', result == 0 and not writes(machine, ours_where),
          writes(machine, ours_where)[:4])
    check('and switching on before the test is refused', machine.call('sleep_switch', 1) == 0)

    return failures


def main():
    source = (BSP / 'sleep.c').read_text()
    with tempfile.TemporaryDirectory() as directory:
        if compare(build(Path(directory), source), build(Path(directory), source, test=True)):
            print(f'FAIL: {failures}')
            return 1
        print('PASS: deep sleep and wake-up as the stock\'s hal_sleep_proc in mode 1, register by register; the test of the backstops')
        if '--quick' in sys.argv:
            return 0
        missed = []
        for name, before, after in WRONG:
            if source.count(before) != 1:
                missed.append(f'{name}: the text to change is not there once')
                continue
            began = time.monotonic()
            try:
                changed = source.replace(before, after)
                found = compare(build(Path(directory), changed, strict=False), build(Path(directory), changed, strict=False, test=True), silent=True)
            except RuntimeError:                        # it did not come to an end: found as well
                found = True
            if not found:
                missed.append(name)
            if '--times' in sys.argv:
                print(f'  {time.monotonic() - began:5.1f} s  {name}', flush=True)
        print(f'FAIL: wrong versions not found: {missed}' if missed else f'PASS: all {len(WRONG)} wrong versions found')
        return bool(missed)


if __name__ == '__main__':
    sys.exit(1 if main() else 0)
