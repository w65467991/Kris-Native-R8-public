"""The register accesses of our display and input drivers against those of the stock firmware, job by job.

Both sides run on the models of harness.py. Compared are
  - the events in order: pins, waits, panel commands, frames, I2C and PMU registers,
  - the writes to the LCDC, the clock unit and the power domain in order, without those that change nothing,
  - what stands in every register at the end (also GPIO, pads, SPI, I2C), started from four different register contents.
A difference that is not in the list EXPLAINED of its job is an error.
"""
import argparse
import difflib
import re
import struct
import sys

from harness import FRAME, Ours, SCRATCH, STOCK_7_22, Stock, Stock722, instructions

FILLS = (0, 0xffffffff, 0xa5c3f019, 0x5a3c0fe6)
PIXELS = 0x18100000
FUSES = 0x4008e000
GPIO = (0x40081000, 0x40089000, 0x4008a000)
SEMAPHORES = (0x40080100, 0x400000c8)
STROBES = (FRAME + 0x224, *range(FRAME + 0x280, FRAME + 0x298, 4))      # shown also when the value is the old one: commands

# registers with one address that sets bits and another that clears them
PAIRS = {0x40000000 + a: 0x40000000 + b for a, b in ((0x00, 0x04), (0x08, 0x0c), (0x10, 0x14), (0x34, 0x38), (0x3c, 0x40),
         (0x44, 0x48), (0x100, 0x104), (0x160, 0x164), (0x170, 0x174), (0x178, 0x17c), (0x188, 0x18c), (0xe4, 0xe8))}
for _bank in GPIO:
    PAIRS.update({_bank + a: _bank + b for a, b in ((0, 0xc), (4, 0x10), (0x30, 0x18), (0x34, 0x1c), (0x38, 0x20), (0x3c, 0x24), (0x48, 0x28))})
CLEARS = {b: a for a, b in PAIRS.items()}


def events(log):
    out, wait = [], 0
    for entry in log:
        if entry[0] != 'N':
            continue
        if entry[1] == 'delay':
            wait += entry[2]
            continue
        if wait:
            out.append(f'wait {wait:.0f} us')
            wait = 0
        out.append(' '.join(str(x) for x in entry[1:]))
    return out + ([f'wait {wait:.0f} us'] if wait else [])


def writes(log, before):
    out, now = [], {e[1]: e[2] for e in before if e[0] == 'W'}
    for entry in log:
        if entry[0] == 'N' and entry[1] in ('qspi', 'frame'):
            out.append(' '.join(entry[1:]))
        if entry[0] != 'W' or entry[1] >> 12 not in (0x401c0, 0x40000, 0x40085) or entry[1] in SEMAPHORES:
            continue
        address, value = entry[1:3]
        pulse = address in PAIRS or address in CLEARS
        if pulse or address in STROBES or now.get(address) != value:
            out.append(f'{address:08x}={value:x}')
        now[address] = value
    return out


def final(log, fill):
    state = {0x400000e4: fill | 0x22}  # inherited PSRAM SYSPLL power and lock
    for entry in log:
        if entry[0] != 'W' or entry[1] in SEMAPHORES:
            continue
        address, value = entry[1:3]
        if address in PAIRS:
            state[address] = state.get(address, fill) | value
        elif address in CLEARS:
            state[CLEARS[address]] = state.get(CLEARS[address], fill) & ~value
        else:
            state[address] = value
    return state


def compare_final(a, b, fill):
    """One line per register that differs; GPIO levels by pin."""
    lines = []
    for register in sorted(a.keys() | b.keys()):
        x, y = a.get(register, fill), b.get(register, fill)
        if x != y and register in GPIO:
            lines += [f'level of pin {GPIO.index(register) * 32 + i:#x}: stock {x >> i & 1}, ours {y >> i & 1}' for i in range(32) if (x ^ y) >> i & 1]
        elif x != y:
            lines.append(f'{register:08x}: stock {x:x}, ours {y:x}')
    return lines


def supplies(log):
    """Supplies, resets and the pixel supply's registers, with the time since the one before."""
    out, time = [], 0
    for entry in log:
        if entry[0] == 'N' and entry[1] == 'delay':
            time += entry[2]
        if entry[0] == 'N' and (entry[1] == 'pin' and not entry[2].startswith('CS_') or entry[1] == 'i2c' and entry[2] == '75000/70'):
            out.append((' '.join(str(x) for x in entry[1:]), time))
            time = 0
    return out


def check_supplies(stock, ours, verbose):
    """The order is the stock's and no pause is shorter."""
    if ours and ours[0][0] == 'pin PIXEL_ENABLE 0' != stock[0][0]:
        ours = ours[1:]
    bad = [x[0] for x in stock] != [x[0] for x in ours]
    # the last pause before the pixel supply holds the stock's slow reads by pins
    short = [f'{a[0]}: stock {a[1]:.0f} us, ours {b[1]:.0f} us' for a, b in zip(stock, ours) if b[1] < 0.99 * a[1]]
    short = [x for x in short if not x.startswith('pin PIXEL_ENABLE')]
    print(f'  {len(stock)} steps of the supplies: ' + ('ORDER DIFFERS' if bad else 'same order') + (', SHORTER PAUSES: ' + '; '.join(short) if short else ', no pause shorter'))
    if verbose or bad:
        for a, b in zip(stock, ours):
            print(f'          {a[1]:9.0f} {a[0]:32} | {b[1]:9.0f} {b[0]}')
    return bad + len(short)


def check(title, lines, explained, verbose):
    """Prints the differences by their explanation; returns how many have none."""
    used, left = {}, []
    for line in lines:
        for pattern, reason in explained:
            if re.search(pattern, line):
                used.setdefault(reason, []).append(line)
                break
        else:
            left.append(line)
    print(f'  {title}: ' + (f'{len(lines)} differences, {len(left)} without an explanation' if lines else 'identical'))
    for reason, group in used.items():
        print(f'    {len(group):3} x {reason}')
        if verbose:
            print('\n'.join(f'          {line}' for line in group))
    for line in left:
        print(f'    ???   {line}')
    return len(left)


def difference(a, b):
    return [x for x in difflib.unified_diff(a, b, n=0, lineterm='') if not x.startswith(('---', '+++', '@@'))]


# ---- jobs of the display --------------------------------------------------------------------------------------------


def area(machine, y, rows):
    machine.uc.mem_write(SCRATCH, struct.pack('<4H', 0, y, 544, rows))


def stock_start(machine):
    machine.call('bes_i2cbus_initialize', 2)
    board = machine.call('iv_lcdinitialize', 1)
    machine.call('rayneo_lcdc_panel_init', 1, board)


def stock_frame(function):
    def run(machine):
        area(machine, 40, 20)
        machine.call(function, 0x201e1fc0, SCRATCH, 60)
        machine.call('rayneo_lcdc_trywaitforirq_timeout', 0, 1000)
    return run


def our_start(machine):
    assert machine.call('display_power', 1) == 0, machine.messages


def our_frame(machine):
    assert machine.call('display_present', PIXELS, 270, 40, 20) == 0
    machine.frame_interrupt()
    assert machine.call('display_wait', 100) == 0


def our_start_split(machine):                                   # a pair of panels whose pictures sit 1 pixel pair apart
    machine.factory(0x325, b'Y,0,0,1.5,2,-2,3,0,0,6,1')
    our_start(machine)


FIRST_LOW = (r'pin PIXEL_ENABLE 0$', 'ours switches the pixel supply off before anything else')
ADDRESS = (r'401c00c0', 'address of the buffer: ours, not the stock\'s')
CHECKS = (r'pin CS_[LR]|wait 10 us|wait 122 us|panel read (0b|35|18|34|3d)=',
          'chip selects and waits of the additional reads: ours reads the ID at every start, and format, offsets and the current limit from both eyes')
FORMAT = (r'read by pins 0b|wait (9400|5200|9410|200|762) us|qspi 0b 04|qspi 18 0b 04|qspi 19 0b|401c028[048]=|40000100=|40000104=|400000e4=',
          'the stock sets bits 0..2 and bit 3 of register 0b in two steps and reads it back by pins before each; ours reads it once by SPI')
CURRENT = (r'qspi 18 3e 7f', 'the stock writes the same current to the left and the right eye one after the other, ours to both at once')
WINDOW = (r'qspi 02 00 2a 00 00 00 01 17|wait (2|100|124) us|frame 280 rows|<?IRQ>?|401c02(80|84|88|8c|24)|401c00c0',
          'ours sends the row window before every frame, also the first one, which clears the panel')
CLOCKS = (r'40000(000|004|034|038|008|00c|010|014|040|044|048|074|100|104|160|164|170|174|178|17c|188|18c|0e4)=',
          'the same clock writes; the stock gates the clocks once more or at another moment, see the end state')
PIXEL_VALUE = (r'^level of pin 0x3[12]:', 'the output latch that the stock\'s bit-by-bit read leaves behind the clock and data pad; the pads belong to the LCDC')
ZERO = (r'^-401c(01dc|063c|020c|0190|00e8|01c0)=', 'the stock clears the register (or its interrupt enable) on the way to the same value')
GEOMETRY = (r'401c(0118|0058|00ec|00f0|026c|0724|00e0)=', 'the same values: ours writes them once for both eyes, or wrote them at the start')

JOBS = {
    'power on': (None, stock_start, our_start,
                 [FIRST_LOW, CURRENT, FORMAT, CHECKS, WINDOW, ZERO, CLOCKS, ADDRESS, PIXEL_VALUE,
                  (r'wait 10\d{4} us', 'the same 100 ms pause with the polling time of the model')]),
    'frame of 20 rows': ((stock_start, our_start), stock_frame('rayneo_lcdc_layer_update_partial'), our_frame, [ADDRESS, GEOMETRY, PIXEL_VALUE]),
    'frame of 20 rows per eye': ((stock_start, our_start_split), stock_frame('rayneo_lcdc_layer_dual_update_partial'), our_frame,
                                 [ADDRESS, GEOMETRY, PIXEL_VALUE]),
    'brightness 46': ((stock_start, our_start), lambda m: m.call('rayneo_lcdc_post_brightness_regs', 1, 46, 46, 0),
                      lambda m: m.call('display_brightness', 46), [ADDRESS, PIXEL_VALUE, (r'401c028c', 'data of the row window before the first frame')]),
    'look whether the panel still has its setup': (
        (stock_start, our_start),
        lambda m: (m.call('rayneo_lcdc_exit_lowpower'), m.call('iv_check_panel'), m.call('rayneo_lcdc_enter_lowpower')),
        lambda m: m.call('display_check'), [ADDRESS, PIXEL_VALUE, (r'401c02(80|84|88|8c)', 'data of the row window before the first frame')]),
    'power off': ((stock_start, our_start), lambda m: m.call('iv_panel_screen_off'), lambda m: m.call('display_power', 0),
                  [ADDRESS, PIXEL_VALUE, (r'401c02(80|84|88|8c)', 'data of the row window before the first frame')]),
    'power on again': ((lambda m: (stock_start(m), m.call('iv_panel_screen_off')), lambda m: (our_start(m), m.call('display_power', 0))),
                       lambda m: (m.call('rayneo_lcdc_exit_lowpower'), m.call('iv_panel_screen_on', 0x19c7a4a0), m.call('rayneo_lcdc_enter_lowpower')),
                       our_start, [CURRENT, FORMAT, CHECKS, WINDOW, ZERO, CLOCKS, ADDRESS, PIXEL_VALUE, GEOMETRY]),
}


def display_jobs(verbose, only):
    unexplained = 0
    for name, (before, stock, ours, explained) in JOBS.items():
        if only and only not in name:
            continue
        print(name)
        for fill in FILLS:
            machines = Stock(fill), Ours(fill)
            logs = []
            for machine, first, job in zip(machines, before or (None, None), (stock, ours)):
                if first:
                    first(machine)
                start = len(machine.log)
                job(machine)
                logs.append((machine.log[start:], machine.log[:start]))
            if fill == FILLS[0]:
                unexplained += check_supplies(*(supplies(log[0]) for log in logs), verbose)
                unexplained += check('events', difference(*(events(log[0]) for log in logs)), explained, verbose)
                unexplained += check('writes to LCDC, clocks, power domain', difference(*(writes(*log) for log in logs)), explained, verbose)
            a, b = (final(log[1] + log[0], fill) for log in logs)
            lines = compare_final(a, b, fill)
            unexplained += check(f'{len(a.keys() | b.keys())} registers at the end, started from {fill:08x}', lines, explained, verbose)
            if machines[0].panel.registers != machines[1].panel.registers and 'per eye' not in name:
                print('    ???   the panels hold different values', machines[0].panel.registers, machines[1].panel.registers)
                unexplained += 1
            if any(m.locks.ours or m.locks.stolen for m in machines):
                print('    ???   a hardware lock is left or was given back without being held', *(vars(m.locks) for m in machines))
                unexplained += 1
            if machines[0].pixel != machines[1].pixel:
                print('    ???   the pixel supply holds different values', machines[0].pixel, machines[1].pixel)
                unexplained += 1
    return unexplained


# ---- jobs of the input ----------------------------------------------------------------------------------------------


def device(log, name):
    return [x if x.startswith('wait') else x.split(' ', 2)[2] for x in
            (y for y in events([e for e in log if e[0] == 'N' and (e[1] == 'delay' and e[2] >= 1000 or e[1] == 'i2c' and e[2].endswith(name))]))]


def timed(machine, page):
    """From now on every access to this page, with its time."""
    out, read, write = [], machine.read, machine.write

    def reading(address, size):
        value = read(address, size)
        if address & ~0xfff == page:
            out.append((f'read {address:x} = {value:x}', machine.us))
        return value

    def writing(address, size, value):
        write(address, size, value)
        if address & ~0xfff == page:
            out.append((f'write {address:x} = {value:x}', machine.us))
    machine.read, machine.write = reading, writing
    return out


PMU_TYPES = {6: (0x18f0, 0x0650), 7: (0x18f0, 0x1050)}         # registers 0 and 1; the older types speak another word format


def pins(log, pages=(0x40081, 0x40089, 0x4008a, 0x40086)):
    """Writes to the GPIO banks and the pads, and the waits, in order."""
    return [f'{e[1]:08x}={e[2]:x}' for e in log if e[0] == 'W' and e[1] >> 12 in pages and e[1] not in SEMAPHORES] if pages else []


def pins_and_waits(log):
    out = []
    for entry in log:
        if entry[0] == 'N' and entry[1] == 'delay':
            if out and out[-1].startswith('wait'):
                out[-1] = f'wait {float(out[-1].split()[1]) + entry[2]:.0f} us'
            else:
                out.append(f'wait {entry[2]:.0f} us')
        out += pins([entry])
    return out


def pmu_and_pins(machine):
    return [x for x in machine.pmu.accesses], pins_and_waits(machine.log)


def jobs_7_22(verbose):
    """What 1.0.7.22 does with the crown sensor and I2C bus 0 that 1.0.4.12 does not: docs/hw/stock-1.0.7.22-diff.md items 3 and 5."""
    if not STOCK_7_22.exists():
        print('crown sensor and bus 0 against 1.0.7.22: NOT RUN, no', STOCK_7_22)
        return 1
    unexplained = 0
    for fill in FILLS:
        stock, ours = Stock722(fill), Ours(fill)
        device = stock.call(0x105087f0)                                 # its IO expander, which board_late_initialize opens first
        stock.log.clear()
        stock.run(0x109257f2, 0x10925840, r4=device)                    # board_late_initialize 0x10925628, the branch with the expander
        ours.call('input_start_hardware')
        first = next(i for i, e in enumerate(ours.log) if e[0] in 'RW' and (e[1] >> 12 == 0x4000a or e[1] == 0x400000c8))
        lists = [pins_and_waits(stock.log), pins_and_waits(ours.log[:first])]
        print(f'crown sensor and bus 0 at the start, 1.0.7.22, registers started from {fill:08x}')
        unexplained += check(f'{len(lists[0])} writes to pins and pads, and waits', difference(*lists), [], verbose)

    for fill, register8 in ((0, None), (0xffff, None), (0x5a5a, None), (0x5a5a, 0x5a5a), (0, 0xffff)):
        stock, ours = Stock722(fill), Ours(fill)
        for machine in (stock, ours):
            machine.pmu.values.update({(0, 0): 0x18f0, (0, 1): 0x0650})
        stock.uc.mem_write(Stock722.PMU_TYPE, bytes([6]))
        stock.call(0x10196130)                                          # hal_analogif_open
        stock.call(0x10192d90)                                          # pmu_open: the tables of registers and bit fields
        ours.call('input_start_hardware')                               # the sensor supply on, as before switching off
        stock.pmu.values = dict(ours.pmu.values)
        stock.registers.update(ours.registers)                          # pins and pads as our start left them
        stock.panel.levels = list(ours.panel.levels)
        if register8 is not None:                                       # bits that our start does not leave
            stock.pmu.values[0, 8] = ours.pmu.values[0, 8] = register8
        for machine in (stock, ours):
            machine.pmu.accesses.clear()
            machine.log.clear()
        stock.call(0x112c3c)
        stock.call(0x106b50, 4, 0)
        stock.call(0x106b50, 5, 0)                                      # pmu_sys_ctrl 0x112c90 at 0x112fa2..0x112fb2
        error = ours.call('input_power_off')
        print(f'before switching off, 1.0.7.22, PMU type 6, registers started from {fill:04x}, register 8 {register8 if register8 is None else hex(register8)}')
        a, b = pmu_and_pins(stock), pmu_and_pins(ours)
        wanted = {x.split('=')[0] for x in a[0]}
        unexplained += check(f'{len(a[0])} PMU accesses', difference(a[0], [x for x in b[0] if x.split('=')[0] in wanted]), [], verbose)
        unexplained += check(f'{len(a[1])} writes to pins and pads, and waits', difference(a[1], b[1]), [], verbose)
        unexplained += error != 0 or stock.pmu.values != ours.pmu.values
    return unexplained


def input_jobs(verbose):
    unexplained = 0
    for kind, fill in ((6, 0), (6, 0xffff), (6, 0x5a5a), (7, 0), (7, 0x5a5a)):
        for title, function, arguments, job in (
                ('3.3 V for the sensors', 'pmu_mixo_ots_power_vsensor', (), lambda m: m.call('input_start_hardware')),
                ('reset after holding the key for 10 s', 'pmu_power_key_hw_reset_enable', (10,), lambda m: m.call('input_hold_reset', 10))):
            stock, ours = Stock(fill, pmu=True), Ours(fill)
            for machine in (stock, ours):
                machine.pmu.values.update({(0, 0): PMU_TYPES[kind][0], (0, 1): PMU_TYPES[kind][1]})
            stock.uc.mem_write(0x2010731a, bytes([kind]))       # the type that the start-up finds in these registers
            stock.call('hal_analogif_open')
            stock.call('pmu_open')                              # fills the stock's tables of registers and bit fields
            stock.uc.mem_write(0x20106ea5, b'\0')               # nobody has asked for the sensor supply yet
            stock.pmu.values = {k: v for k, v in stock.pmu.values.items() if k in ((7, 0), (0, 0), (0, 1))}
            stock.pmu.accesses.clear()
            stock.call(function, *arguments)
            job(ours)
            wanted = {x.split('=')[0].split()[1] for x in stock.pmu.accesses}
            lists = [[x for x in m.pmu.accesses if x.split('=')[0].split()[1] in wanted] for m in (stock, ours)]
            if kind == 7 and not arguments:         # the stock's table has no voltage and no enable bits for this supply
                number = [int(x.split('=')[1], 16) for x in lists[0]]
                kept = not any(new & ~old for old, new, x in zip(number, number[1:], lists[0][1:]) if x.startswith('write'))
                written = [x for x in lists[1] if x.startswith('write')]
                print(f'{title}, PMU type 7, registers started from {fill:04x}\n  the stock sets no bit, so the supply stays as it is: {kept}; ours writes {len(written)} times')
                unexplained += not kept or bool(written)
                continue
            print(f'{title}, PMU type {kind}, registers started from {fill:04x}')
            unexplained += check(f'{len(lists[0])} accesses', difference(*lists), [], verbose)

    stock, ours = Stock(), Ours()
    stock.call('rayneo_mixo_ots_init')
    stock.call('mixo_ots_init', 0)
    ours.call('input_start_hardware')
    lists = [device(m.log, '/74') for m in (stock, ours)]
    print('crown sensor')
    unexplained += check(f'{len(lists[0])} I2C accesses and waits', difference(*lists),
                         [(r'^\+read (06=11|0e=20|0d=20)', '1.0.7.22 verifies reset, resolution and mode'),
                          (r'^\+wait 2000 us', 'pause after the sensor supply, which the stock side of this job leaves out'),
                          (r'^\+wait 30[02]000 us', 'the reset of 1.0.7.22 at the start, compared below')], verbose)

    stock.call('w1160_driver_uorb_init')
    sensor = stock.word(0x19c7961c)
    for title, command, job in (('start', 0xa1c, lambda: (ours.call('brightness_set_manual', 5), ours.call('brightness_screen', 1))),
                                ('reading', 0xa2e, lambda: None), ('stop', 0xa1d, lambda: ours.call('brightness_screen', 0))):
        for machine in (stock, ours):
            machine.log.clear()
        assert stock.call('w1160_control', sensor, 0, command, SCRATCH) == 0
        job()
        ours.us += 400000
        ours.log.clear()
        ours.call('input_pass')
        lists = [device(m.log, '/48') for m in (stock, ours)]
        print(f'light sensor, {title}')
        unexplained += check(f'{len(lists[0])} I2C accesses and waits', difference(*lists), [], verbose)

    unexplained += jobs_7_22(verbose)

    stock, ours = Stock(), Ours()
    assert stock.call('sc8315_driver_init') == 0
    ours.call('input_probe_boost')
    commands = [[f'{e[2]:03x}' for e in m.log if e[0] == 'W' and e[1] == 0x40075010] for m in (stock, ours)]
    traffic = [device(m.log, '/75') for m in (stock, ours)]
    print(f'SC8315: the stock {", ".join(traffic[0])}; ours {", ".join(traffic[1])}')
    unexplained += check('the first reading, words for the bus', difference(commands[0][:2], commands[1]), [], verbose)
    unexplained += check('the same reading and no more', difference(traffic[0][:1], [x for x in traffic[1] if x.startswith(('read', 'write'))]), [], verbose)

    for word, both in ((0x19, 0x00250000), (0x19, 0x25), (0x32, 0x12345678), (0xff, 0xffffffff)):
        lists, values = [], []
        for machine, function in ((Stock(), 'hal_pmu_get_efuse'), (Ours(), 'io_fuse')):
            machine.registers[FUSES] = both
            lists.append(timed(machine, FUSES))
            error = machine.call(function, word, SCRATCH)               # the stock's returns nothing
            values.append((error if function == 'io_fuse' else 0, machine.word(SCRATCH) & 0xffff))
        print(f'fuse {word:02x} = {values[0][1]:04x}')
        unexplained += check(f'{len(lists[0])} accesses, ours twice', difference([x for x, us in lists[0]] * 2, [x for x, us in lists[1]]), [], verbose)
        waits = [[b[1] - a[1] for a, b in zip(one, one[1:])] for one in (lists[0], lists[1][:len(lists[0])], lists[1][len(lists[0]):])]
        longer = [ours - stock for one in waits[1:] for stock, ours in zip(waits[0], one)]
        print(f'  waits: the stock {[round(x) for x in waits[0] if x >= 1]} us, ours {min(longer):.0f} to {max(longer):.0f} us longer; values {values}')
        unexplained += values[0] != values[1] or min(longer) < 0 or max(longer) > 21        # a look at the slow counter costs 20 in the model
    return unexplained


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--verbose', action='store_true', help='print the explained differences too')
    parser.add_argument('--only', help='part of the name of one display job')
    options = parser.parse_args()
    unexplained = display_jobs(options.verbose, options.only)
    if not options.only:
        unexplained += input_jobs(options.verbose)
    instructions()
    print('PASS: every difference has an explanation' if not unexplained else f'FAIL: {unexplained} differences without an explanation')
    sys.exit(bool(unexplained))


if __name__ == '__main__':
    main()
