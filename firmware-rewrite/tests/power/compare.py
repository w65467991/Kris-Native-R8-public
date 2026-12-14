"""Our battery, clock and motion code against the code of the stock 1.0.4.12, on the same models:
  pins      supplies, contacts and charger detection: pads, directions and levels as after the stock's start
  battery   percentage, voltage, current and temperature the stock publishes (max17335_batt_report_publish), for many
            register contents, with one and with both chips; our bus accesses: reads only
  scale     the stock's limits and readings of the current against the datasheet's step
  charging  the writes to the gauges at plug in, at every temperature and at plug out, and the registers afterwards
  off       the PMU accesses of our switching off against the end of the stock's, and both cut-offs of the cells
  clock     pmu_rtc_calendar_get and _set, PMU access by access, for the two PMU types we support
  sensor    what stands in both kinds of motion sensor after the stock's start (Bluetooth host) and after ours
  raise     our head-up rule against the stock's thread on the same movements, sample by sample

Passing says that our code does what the stock's code does. It says nothing about the chips: they are models here."""
import datetime
import math
import random
import struct
import subprocess
import sys

from harness import I2c, Ours, SCRATCH, Stock, Stock722, instructions

import armv81m
from bth import Bth, Icm45608, Lsm6dsr

failures = 0


def check(name, good, detail=''):
    global failures
    if not good:
        failures += 1
        print(f'  FAIL {name} {detail}')
    return good


# ------------------------------------------------------------------------------------------------------------- pins


def pin_state(machine):
    """Pad registers, and for every pin touched its direction and, for outputs, its level (the last write counts)."""
    pads = {a: v for a, v in machine.registers.items() if a >> 12 == 0x40086}
    out, level = {}, {}
    for entry in machine.log:
        if entry[0] == 'W' and entry[1] & ~0xfff in machine.panel.BANKS:
            bank, offset = machine.panel.BANKS[entry[1] & ~0xfff], entry[1] & 0xfff
            for pin in (bank * 32 + bit for bit in range(32) if entry[2] >> bit & 1):
                if offset in (4, 0x10):
                    out[pin] = offset == 4
                if offset in (0, 0xc):
                    level[pin] = offset == 0
    return pads, {pin: level.get(pin) if o else 'input' for pin, o in out.items()}


def pins(elf):
    for fill in (0, 0xffffffff, 0xa5c3f019):
        stock, ours = Stock(fill), Ours(fill, elf)
        stock.hook('gpio_pin_register', lambda m: 0)
        stock.call('board_later_pre_init')
        stock.call('gpio_lower_half', stock.call('bes_io_ioexpander_initialize'), 0x23, 3, 0x23)        # as cb_service_init does
        stock.call('switch_to_charge_mode')
        stock.call('bes_configgpio', 0x10054)                                                         # cb_vbus_detect_venus_init
        ours.call('io_i2c2_start')
        before = len(ours.log)
        ours.call('power_start_hardware')
        (theirs, levels), (mine, ours_levels) = pin_state(stock), pin_state(ours)
        bus2_pad_bits = {0x40086010: 0xff000000, 0x40086064: 0xc0000000, 0x4008606c: 0xc0000000}
        check('pads', theirs.keys() == mine.keys() and all((theirs[a] ^ mine[a]) & ~bus2_pad_bits.get(a, 0) == 0 for a in theirs),
              f'{theirs}\n    {mine}')
        check('levels', levels == ours_levels, f'{levels} {ours_levels}')
        late_writes = [entry[1] for entry in ours.log[before:] if entry[0] == 'W']
        check('late power init leaves the supplies alone', all(a >> 12 != 0x40081 and a not in bus2_pad_bits for a in late_writes), late_writes)
        check('only these', ours_levels == {0x1a: True, 0x1b: True, 0x0d: True, 0x23: False, 0x54: 'input'}, ours_levels)
    print('pins:', ', '.join(f'{pin:#x} {"input" if v == "input" else "high" if v else "low"}' for pin, v in levels.items()), '- pads and levels as the stock')


# ---------------------------------------------------------------------------------------------------------- battery


class Gauges(I2c):
    """Two MAX17335: registers of 16 bits, low byte first. `chips` = {address: {register: value}}."""

    def __init__(self, machine, chips):
        super().__init__(machine, 0x40006000, {})
        self.chips, self.high, self.registers_read, self.written = chips, False, [], []

    def _data(self, value):
        self.received += self.held
        self.held = []
        chip = self.chips.get(self.target)
        if chip is None:
            self.failed = self.stopped = True
            self.bytes = []
            return
        if value & 0x100:
            if self.bytes:
                self.pointer, self.bytes, self.high = self.bytes[0], [], False
                self.registers_read.append((self.target, self.pointer))
            self.held.append(chip.get(self.pointer, 0) >> (8 if self.high else 0) & 255)
            self.high = not self.high
        else:
            self.bytes.append(value & 255)
        if value & 0x200:
            self.received += self.held
            self.held = []
            self.stopped = True
            if len(self.bytes) > 1:
                self.written.append((self.target, bytes(self.bytes)))
                if len(self.bytes) == 3:
                    chip[self.bytes[0]] = self.bytes[1] | self.bytes[2] << 8
            if len(self.bytes) != 1:
                self.bytes = []


def stock_battery():
    """The stock driver with its bus functions answered here. Returns the machine and a function chips -> published values."""
    stock = Stock(0)
    state = {'chips': {}, 'published': None, 'written': [], 'read': []}

    def address(m):                                     # struct i2c_config: frequency, address
        return struct.unpack('<IH', m.bytes(m.r(1), 6))

    def read(m):                                        # i2c_writeread(bus, config, out, 1, in, 2)
        chip = state['chips'].get(address(m)[1])
        if chip is None:
            return -6
        to, register = m.word(m.r(13)), m.bytes(m.r(2), 1)[0]
        state['read'].append((address(m)[1], register))
        m.uc.mem_write(to, struct.pack('<H', chip.get(register, 0)))
        return 0

    def write(m):                                       # i2c_write(bus, config, data, count)
        data = m.bytes(m.r(2), m.r(3))
        if address(m)[1] not in state['chips']:
            return -6
        state['written'].append((address(m)[1], data))
        state['chips'][address(m)[1]][data[0]] = data[1] | data[2] << 8
        return 0

    def transfer(m):                                    # bus->ops->transfer(bus, messages, count), writes only
        for i in range(m.r(2)):
            _, to, _, buffer, count = struct.unpack('<IHHII', m.bytes(m.r(1) + 16 * i, 16))
            state['written'].append((to, m.bytes(buffer, count)))
        return 0

    def publish(m):
        state['published'] = struct.unpack('<iiii', m.bytes(m.r(1) + 0x14, 16))     # percent, celsius, mA, mV
        return 3
    for name, hook in (('i2c_writeread', read), ('i2c_write', write), ('orb_advertise_multi_queue_persist', publish),
                       ('orb_close', lambda m: 0), ('clock_gettime', lambda m: 0), ('work_queue_create', lambda m: 0x2f000000),
                       ('register_reboot_notifier', lambda m: 0), ('max17335_batt_report_sync_charger_led', lambda m: 0),
                       ('max17335_charge_is_source_present', lambda m: 1), ('max17335_charge_init', lambda m: 0),
                       ('max17335_debug_battery_info_init', lambda m: 0), ('max17335_debug_dump_registers', lambda m: 0),
                       ('bes_i2cbus_initialize', lambda m: 0x2f800000), ('preference_read', lambda m: -3),
                       ('work_queue', lambda m: 0), ('bes_gpio_irq_request', lambda m: 0)):
        stock.hook(name, hook)
    stock.put(0x2f800000, 0x2f800100)
    stock.put(0x2f800100, 0x2f800201)
    stock.uc.mem_write(0x2f800200, b'\x70\x47')
    stock.hook(0x2f800200, transfer)
    devices = {0x36: 0x2f810000, 0x76: 0x2f810100}
    for i, device in devices.items():                   # as max17335_register 0x10746398 fills them
        stock.put(device, 0x2f800000, 1, 0x0b36 if i == 0x36 else 0x4b76, 400000, 20, 0x56 if i == 0x36 else 0x57)

    def published(chips):
        state.update(chips=chips, published=None)
        stock.put(0x1977ba58, devices[0x36] if 0x36 in chips else 0, devices[0x76] if 0x76 in chips else 0)
        result = stock.call('max17335_batt_report_publish')
        return state['published'] if result == 0 else None
    return stock, state, devices, published


def our_battery(elf, chips):
    ours = Ours(0, elf)
    ours.devices[0] = gauges = Gauges(ours, chips)
    ours.panel.inputs[2] = 1 << 0x54 - 0x40             # no charger
    ours.call('power_start_hardware')
    result = ours.call('power_update')
    ours.call('power_status', SCRATCH)
    return ours, gauges, result, struct.unpack('<iiii', ours.bytes(SCRATCH + 32, 16))      # percent, mV, mA, celsius


def battery(elf):
    _, state, devices, published = stock_battery()
    random.seed(17335)

    def chip(percent=None):
        level = random.randrange(0, 0x6401) if percent is None else percent
        return {0x06: level, 0x1a: random.randrange(0x9000, 0xdc00), 0x1b: random.randrange(-25 * 256, 70 * 256) & 0xffff,
                0x1c: random.randrange(-12000, 12000) & 0xffff}
    cases = [{0x36: chip(), 0x76: chip()} for _ in range(200)] + [{0x36: chip()} for _ in range(40)] + [{0x76: chip()} for _ in range(40)]
    cases += [{0x36: chip(a), 0x76: chip(b)} for a in (0, 1, 0x5eff, 0x5f00, 0x6400) for b in (0, 0x5eff, 0x5f00, 0x6400)]
    wrong, accesses = 0, set()
    for chips in cases:
        want = published({a: dict(c) for a, c in chips.items()})
        ours, gauges, result, (percent, mv, ma, celsius) = our_battery(elf, {a: dict(c) for a, c in chips.items()})
        accesses.update(gauges.registers_read)
        good = (percent, celsius, ma, mv) == want and result == 0 and not gauges.written
        wrong += not check('battery', good, f'{chips}: stock {want}, ours {(percent, celsius, ma, mv)}, wrote {gauges.written}')
        if wrong > 3:
            break
    _, gauges, result, values = our_battery(elf, {})
    check('no chip', result == (-19 & 0xffffffff) and values[0] == -1)
    check('nothing written', not state['written'], state['written'])
    print(f'battery: {len(cases)} register contents, {wrong} differences to the published values of the stock')
    print('  registers we read of each chip:', ' '.join(f'{r:02x}' for r in sorted({r for _, r in accesses})))

    # for docs/hw/power.md: what the stock writes when it starts (we write none of it)
    stock, state, devices, _ = stock_battery()
    state['chips'] = {a: {0x61: 0x00f9} for a in (0x36, 0x76, 0x0b, 0x4b)}
    stock.call('max17335_device_init', devices[0x36])
    print('  the stock writes at its start:', ' '.join(f'{a:02x}/{d[0]:02x}={d[2] << 8 | d[1]:04x}' for a, d in state['written']))


# ---------------------------------------------------------------------------------------------- charging, cutting off


CONFIG, VOLTAGE, CURRENT = 0x0b, 0x2a, 0x28


def stock_charger():
    """The charge module of the stock with its work queues answered: what it queues is run by hand."""
    stock, state, devices, _ = stock_battery()
    queued = []
    stock.hook('work_queue_wq', lambda m: (queued.append(m.word(m.r(13))), 0)[1])
    for name in ('work_cancel', 'work_cancel_wq', 'usleep', 'irq_mask_record', 'max17335_charge_update_usb_sysfreq',
                 'max17335_charge_analytics_handle_state', 'max17335_batt_report_publish', 'clock_systime_ticks'):
        stock.hook(name, lambda m: 0)
    stock.put(0x19c79640, 0x2f000000, devices[0x36], devices[0x76])
    stock.uc.mem_write(0x19c79750, b'\1\0\0\0')          # ready, source unknown
    stock.put(0x1977ba58, devices[0x36], devices[0x76])
    return stock, state, devices, queued


def fresh_gauges(config=0x7007, celsius=25):
    low = {a: {0x61: 0x00f9, CONFIG: config, 0x1a: 4000 * 64 // 5, 0x1b: celsius * 256 & 0xffff, VOLTAGE: 0xe100, CURRENT: 0x0bb8} for a in (0x36, 0x76)}
    return {**low, 0x0b: {0xd7: 0x0400}, 0x4b: {0xd7: 0x0400}}          # the second address: registers from 0x100 on


def words(written):
    """Written values without those that open and close the lock."""
    return [(a, d[0], d[1] | d[2] << 8) for a, d in written if d[0] != 0x61]


def scale():
    """The stock's own steps of the current: 1.5625 uV (datasheet) over the 20 mOhm it fills in, and the limits it hands over."""
    stock, state, devices, _ = stock_battery()
    device = devices[0x36]
    for ma in sorted({*range(1, 2000, 7), 72, 120}):
        state['chips'] = fresh_gauges(config=0xf007)
        check('limit taken', stock.call('max17335_set_charging_current_limit', device, ma) == 0)
        got = state['chips'][0x36][CURRENT]
        check(f'limit of {ma} mA', got == int(ma * 20 / 1.5625 + .5), f'{got:#x}')
        if ma in (72, 120):
            print(f'scale: for {ma} mA the stock writes 28={got:04x}')
    for raw in [*range(0, 65536, 211), 0x7fff, 0x8000, 0xffff]:
        ua = (raw - (raw >> 15 << 16)) * 1.5625 / 20 * 1000
        for register, function in ((0x1c, 'max17335_battery_get_current_ma'), (CURRENT, 'max17335_battery_get_charging_current_ma')):
            state['chips'] = fresh_gauges()
            state['chips'][0x36][register] = raw
            stock.call(function, device, SCRATCH)
            got = struct.unpack('<i', stock.bytes(SCRATCH, 4))[0]
            check(function, got == int(abs(ua) / 1000 + .5) * (1 if ua >= 0 else -1), f'{raw:#x}: {got} mA')


def charging(elf):
    stock, state, devices, queued = stock_charger()
    state['chips'] = theirs = fresh_gauges()
    ours = Ours(0, elf)
    mine = fresh_gauges()
    ours.devices[0] = gauges = Gauges(ours, mine)
    ours.panel.inputs[2] = 1 << 0x54 - 0x40             # no charger
    check('nothing to do', ours.call('charge_pass') == 0xffffffff and not gauges.written)

    def same(step):
        a, b = ([chips[x][r] for x in (0x36, 0x76) for r in (CONFIG, VOLTAGE, CURRENT, 0x61)] for chips in (theirs, mine))
        check(f'registers after {step}', a == b, f'stock {[hex(x) for x in a]}, ours {[hex(x) for x in b]}')

    def wait(ms):
        ours.us += ms * 1000
        return ours.call('charge_pass')
    allowed = set()

    def taken(step):
        seen = [w[1:] for w in words(state['written'])]
        allowed.update((d[0], d[1] | d[2] << 8) for _, d in state['written'])
        state['written'].clear()
        mine_now = [w[1:] for w in words(gauges.written) if w[1] != 0]
        gauges.written.clear()
        return sorted(seen) == sorted(mine_now) or check(step, False, f'stock {seen}, ours {mine_now}')

    stock.call('charger_set_charge_source_present', 1)
    check('type 1', stock.call('SetChargerType', 1) == 0)
    check('feeding is queued for both, 500 ms', queued == [5000, 5000], queued)
    ours.panel.inputs[2] = 0
    ours.call('charge_pass')
    same('plug in')
    feeds = [w for w in words(gauges.written) if w[1] == 0]
    check('fed at once', feeds == [(0x36, 0, 0xffdf), (0x76, 0, 0xffdf)], feeds)
    taken('plug in')
    for device in devices.values():
        stock.call('max17335_battery_feed_watchdog', device)
    ours_feed = wait(500) and [(a, d.hex()) for a, d in gauges.written]
    check('feed, transfer by transfer', ours_feed == [(a, d.hex()) for a, d in state['written']], f'\n    {state["written"]}\n    {ours_feed}')
    allowed.update((d[0], d[1] | d[2] << 8) for _, d in state['written'])
    state['written'].clear()
    gauges.written.clear()

    steps = 0
    for celsius in [*range(-20, 81), *range(80, -21, -1), 25, 50, 25, 70, 50, 25]:
        for chips in (theirs, mine):
            chips[0x36][0x1b], chips[0x76][0x1b] = celsius * 256 & 0xffff, 25 * 256
        stock.call('max17335_charge_temp_monitor_worker', 0)
        wait(1000)
        same(f'{celsius} degrees')
        steps += 1
        fed = {a for a, r, _ in words(gauges.written) if r == 0}
        check('fed', fed == ({0x36, 0x76} if -15 < celsius < 55 else {0x76}), f'{celsius}: {fed}')
        taken(f'{celsius} degrees')
    stock.call('charger_set_charge_source_present', 0)
    ours.panel.inputs[2] = 1 << 0x54 - 0x40
    wait(500)
    wait(1100)
    check('not yet out', mine[0x36][CONFIG] == 0xf007)
    check('out', wait(110) == 0xffffffff and mine[0x36][CONFIG] == 0x7007)
    same('plug out')
    taken('plug out')
    wait(60000)
    check('quiet', not gauges.written)
    print(f'charging: plug in, {steps} temperatures, plug out: the registers of both chips stand as after the stock\'s functions')
    print('  all that the stock wrote:', ' '.join(f'{r:02x}={v:04x}' for r, v in sorted(allowed)))

    # the whole set, against everything ours can write, with leftovers of another program
    seen = set()
    for config in (0x7007, 0xf007):
        for off in (0, 0x100, 0x200, 0x300):
            for pin in (0, 1 << 0x54 - 0x40):
                ours = Ours(0, elf)
                chips = fresh_gauges(config)
                for a in (0x36, 0x76):
                    chips[a][0x61] |= off
                ours.devices[0] = gauges = Gauges(ours, chips)
                ours.panel.inputs[2] = pin
                for _ in range(4):
                    ours.call('charge_pass')
                    ours.us += 500000
                seen |= {(d[0], d[1] | d[2] << 8) for _, d in gauges.written}
                check('cells connected', pin or not (chips[0x36][0x61] | chips[0x76][0x61]) & 0x300, f'{off:x}')
    check('every value is one of the stock\'s', seen <= allowed, seen - allowed)


def switching_off(elf):
    stock, state, devices, _ = stock_charger()
    stock.hook('usleep', lambda m: 0)
    state['chips'] = fresh_gauges()
    for device in devices.values():
        check('ship mode', stock.call('max17335_enter_ship_mode', device) == 0)
    ours = Ours(0, elf)
    ours.devices[0] = gauges = Gauges(ours, fresh_gauges())
    check('both cells', ours.call('charge_cut_off') == 2)
    check('cells cut off, transfer by transfer', gauges.written == state['written'], f'\n    {state["written"]}\n    {gauges.written}')

    for kind, identity in {6: (0x18f0, 0x0650), 7: (0x18f0, 0x1050)}.items():
        for fill in (0, 0xffffffff, 0xa5c35b99):
            stock, ours = Stock(fill, pmu=True), Ours(fill, elf)
            for machine in (stock, ours):
                machine.pmu.values.update({(0, 0): identity[0], (0, 1): identity[1]})
            stock.uc.mem_write(0x2010731a, bytes([kind]))
            stock.call('hal_analogif_open')
            stock.hook('save_key_log_to_flash', lambda m: 0)
            gone = []

            def reboot(m):                              # the stock never comes back from here: let the call return
                gone.append(len(m.pmu.accesses))
                raise StopIteration
            stock.hook('hal_cmu_sys_reboot', reboot)
            stock.pmu.accesses.clear()
            try:
                stock.call('pmu_sys_ctrl', 1)
            except StopIteration:
                pass
            check('the stock resets the chip when it is still on', gone == [len(stock.pmu.accesses)], gone)
            everything = list(stock.pmu.accesses)
            start = max(i for i, access in enumerate(everything) if access.startswith('read 10c='))
            theirs = everything[start:]
            ours.call('input_start_hardware')           # as on the glasses: input.c knows the PMU when it is asked to switch off
            for access in theirs[:7:2]:                 # the same contents for ours
                register, value = access.removeprefix('read ').split('=')
                ours.pmu.values[0, int(register, 16)] = int(value, 16)
            ours.pmu.values[0, 8] = fill & 0xffff
            ours.pmu.accesses.clear()
            ours.log.clear()
            pads = dict(ours.registers)                 # as our start left them, for 1.0.7.22 below
            ours.call('power_pmu_off')
            got = ours.pmu.accesses[2:]                 # without the two that ask for the type
            # 1.0.7.22 adds two steps between 0x44 and 0x4f (pmu_sys_ctrl 0x112c90 at 0x112fa2..0x112fb2), input_power_off() in input.c:
            # for type 6 the sensor supply's two writes of register 8. They are taken from 1.0.7.22's own run below.
            at = next(i for i, access in enumerate(theirs) if access.startswith('read 4f='))
            added = [a for a in got[at:] if not a.startswith(('read 4f=', 'write 4f='))]
            check(f'switching off, type {kind}: 1.0.4.12\'s accesses around the new steps', got[:at] + got[at + len(added):] == theirs,
                  f'\n    stock {theirs[:12]}\n    ours  {got[:12]}')
            check(f'switching off, type {kind}: the new steps write register 8 only, and only for type 6',
                  all(a.split('=')[0] in ('read 8', 'write 8') for a in added) and (len(added) == 4) == (kind == 6), added)
            if kind == 6:
                newer = newer_switching_off(fill, dict(ours.pmu.values), {**{(0, r): int(v.split('=')[1], 16)
                                            for r, v in ((0x05, theirs[2]), (0x44, theirs[4]))}, (0, 0x4f): last_4f(theirs)}, register8(got), pads)
                mine = pmu_and_pins(ours.log)
                mine = mine[mine.index('read 5'):mine.index('read 4f') + 1]
                check('switching off, type 6: from 0x05 to 0x4f the PMU accesses, pins and pads of 1.0.7.22\'s pmu_sys_ctrl', mine == newer,
                      f'\n    1.0.7.22 {newer}\n    ours     {mine}')
            print(f'off: PMU type {kind}: our {len(got)} accesses are the last of the stock\'s {len(everything)}:', ', '.join(theirs[:8]), '...'
                  + (f' with the {len(added)} of 1.0.7.22\'s new steps before 0x4f' if added else ''))


def register8(accesses):
    """Register 8 as it was before the sensor supply's step."""
    return next(int(a.split('=')[1], 16) for a in accesses if a.startswith('read 8='))


def last_4f(accesses):
    return next(int(a.split('=')[1], 16) for a in accesses if a.startswith('read 4f='))


def pmu_and_pins(log):
    """PMU accesses (words sent to its bus, slave 0) and writes to pads (0x40086000) and GPIO bank 0 (0x40081000), in order."""
    out = []
    for entry in log:
        if entry[0] != 'W':
            continue
        _, address, value, _, _ = entry
        if address == 0x4000a008:
            register = value >> 18 & 0x3ff
            out.append(f'read {register:x}' if value >> 28 & 1 else f'write {register:x}={value >> 2 & 0xffff:04x}')
        elif address >> 8 in (0x400860, 0x400810) or address == 0x40080100:
            out.append(f'{address:08x}={value:08x}')
    return out


def newer_switching_off(fill, start, before, register_8, registers):
    """1.0.7.22's pmu_sys_ctrl(1) from its read of 0x05 to its read of 0x4f (0x112f58..0x112fc0), PMU type 6, after its own start."""
    stock = Stock722(fill)
    stock.pmu.values.update({(0, 0): 0x18f0, (0, 1): 0x0650})
    stock.uc.mem_write(Stock722.PMU_TYPE, bytes([6]))
    stock.call(0x10196130)                              # hal_analogif_open
    stock.call(0x10192d90)                              # pmu_open: its tables of registers and bit fields
    stock.pmu.values.update(start)
    stock.pmu.values.update(before)
    stock.pmu.values[0, 8] = register_8
    stock.registers.update(registers)                   # pins and pads as our start left them
    stock.hook(0x1139bc, lambda m: 0)                   # int_lock, int_unlock
    stock.hook(0x1139e0, lambda m: 0)
    stock.log.clear()
    stock.run(0x112f58, 0x112fc0, r4=Stock722.PMU_TYPE)
    return pmu_and_pins(stock.log)


# ------------------------------------------------------------------------------------------------------------ clock


def clock(elf):
    kinds = {6: (0x18f0, 0x0650), 7: (0x18f0, 0x1050)}
    moments = [(2026, 12, 8, 2, 19, 5, 59), (2028, 2, 29, 2, 0, 0, 0), (2031, 10, 31, 5, 23, 59, 58), (2099, 12, 31, 4, 9, 10, 11)]
    count = 0
    for kind, identity in kinds.items():
        for moment in moments:
            year, month, day, weekday, hour, minute, second = moment
            bcd = lambda x: x // 10 << 4 | x % 10
            registers = {0x180: bcd(year - 2000), 0x17f: weekday << 13 | bcd(month) << 8 | bcd(day), 0x17e: bcd(hour),
                         0x17d: bcd(minute) << 8 | bcd(second)}
            for fill in (0, 0xffff, 0xa5c3):
                stock, ours = Stock(fill, pmu=True), Ours(fill, elf)
                for machine in (stock, ours):
                    machine.pmu.values.update({(0, 0): identity[0], (0, 1): identity[1]})
                    machine.pmu.values.update({(0, r): v for r, v in registers.items()})
                stock.uc.mem_write(0x2010731a, bytes([kind]))
                stock.call('hal_analogif_open')
                for name in ('mutex_flag_lock', 'mutex_flag_unlock', 'rtc_calendar_is_invalid'):
                    stock.hook(name, lambda m: 0)
                stock.pmu.accesses.clear()
                stock.call('pmu_rtc_calendar_get', SCRATCH)
                theirs = struct.unpack('<HBBBBBB', stock.bytes(SCRATCH, 8))
                check('stock reads', theirs == moment, theirs)
                reads = {a for a in stock.pmu.accesses}
                ours.pmu.accesses.clear()
                check('our clock', ours.call('clock_unix', SCRATCH) == 0)
                seconds = struct.unpack('<q', ours.bytes(SCRATCH, 8))[0]
                got = {a for a in ours.pmu.accesses} - {f'read 0={identity[0]:04x}', f'read 1={identity[1]:04x}'}
                want = int(datetime.datetime(*moment[:3], *moment[4:], tzinfo=datetime.timezone.utc).timestamp())
                check('time', seconds == want, f'{moment}: {seconds}, wanted {want}')
                check('registers read', got == reads, f'{got ^ reads}')

                stock.pmu.accesses.clear()
                check('stock sets', stock.call('pmu_rtc_calendar_set', SCRATCH) == 0)
                ours.pmu.accesses.clear()
                ours.put(SCRATCH, 0)
                ours.call('clock_set_unix', seconds & 0xffffffff, seconds >> 32, 1)
                got = ours.pmu.accesses[2:]             # without the two that ask for the type
                check(f'calendar set, type {kind}', got == stock.pmu.accesses, f'\n    stock {stock.pmu.accesses}\n    ours  {got}')
                count += 1
    print(f'clock: get and set against the stock for {count} cases (PMU types 6 and 7)')
    print('  set:', ', '.join(stock.pmu.accesses))
    for identity in ((0x1890, 0), (0x18a0, 0), (0x1830, 0), (0, 0)):
        ours = Ours(0, elf)
        ours.pmu.values.update({(0, 0): identity[0], (0, 1): identity[1]})
        ours.call('clock_set_unix', 1800000000, 0, 1)
        check('other PMU', ours.pmu.accesses == [f'read 0={identity[0]:04x}', 'read 1=0000'], ours.pmu.accesses)


# ----------------------------------------------------------------------------------------------------------- sensor

# registers the stock sets and we do not: the FIFO, its interrupt and the time stamps in it
ONLY_STOCK = {0x16: 'interrupt', 0x17: 'interrupt', 0x18: 'interrupt pin', 0x1d: 'FIFO', 0x1e: 'FIFO', 0x1f: 'FIFO', 0x20: 'FIFO',
              0x21: 'FIFO', 0x22: 'FIFO', 0x23: 'time stamp', 0xa258: 'time stamp'}
ONLY_STOCK_ST = {7: 'FIFO', 8: 'FIFO', 9: 'FIFO', 0xa: 'FIFO', 0x0d: 'interrupt', 0x13: 'interrupt', 0x56: 'interrupt', 0x19: 'time stamp',
                 0x67: 'own page', 0x12: 'interrupt is low'}


def sensor(elf):
    bth = Bth()
    stock = bth.icm_start()
    ours = Ours(0, elf)
    icm = Icm45608()
    ours.devices[1] = I2c(ours, 0x40007000, {0x68: icm})
    libm(ours)
    result = ours.call('motion_start_hardware')
    check('our start', result == 0, hex(result))
    for register in range(0x7c):
        if stock.registers[register] != icm.registers[register] and register not in (0x19,):
            check('sensor', register in ONLY_STOCK, f'register {register:02x}: stock {stock.registers[register]:02x}, ours {icm.registers[register]:02x}')
    for register in sorted(set(stock.inner) | set(icm.inner)):
        if stock.inner.get(register, 0) != icm.inner.get(register, 0):
            check('sensor', register in ONLY_STOCK, f'inner register {register:04x}: {stock.inner.get(register, 0):02x}, {icm.inner.get(register, 0):02x}')
    check('both on, low power', stock.registers[0x10] == icm.registers[0x10] == 0x0a)
    print('sensor: the ICM45608 stands as after the start of the stock, but for', ', '.join(sorted(set(ONLY_STOCK.values()))))
    print('  ours:', ' '.join(f'{r:02x}={icm.registers[r]:02x}' for r in (0x10, 0x1b, 0x1c)),
          'inner', ' '.join(f'{r:04x}={v:02x}' for r, v in sorted(icm.inner.items())))
    print('  all that the stock writes:', ' '.join(f'{r:02x}={d.hex()}' for kind, _, r, d in bth.log if kind == 'write'))

    icm.write(0, struct.pack('<6h', 8192, -4096, 16384, 328, -328, 3280))
    ours.put(SCRATCH, 0, 0, 0, 0, 0, 0)
    check('read', ours.call('motion_read', SCRATCH, SCRATCH + 12) == 0)
    values = struct.unpack('<6f', ours.bytes(SCRATCH, 24))
    check('values', all(abs(a - b) < 1e-5 for a, b in zip(values, (.5, -.25, 1, math.radians(10), -math.radians(10), math.radians(100)))), values)
    ours.call('motion_stop')
    check('off', icm.registers[0x10] == 0)
    ours.devices[1].devices.clear()
    check('sensor gone', ours.call('motion_start_hardware') == (-19 & 0xffffffff))


def st_sensor(elf):
    stock = Bth(Lsm6dsr()).st_start().registers
    ours, st = Ours(0, elf), Lsm6dsr()
    ours.devices[1] = I2c(ours, 0x40007000, {0x6a: st})
    libm(ours)
    check('our start', ours.call('motion_start_hardware') == 0)
    for register in range(0x80):
        if stock[register] != st.registers[register]:
            good = register in ONLY_STOCK_ST and (register != 0x12 or stock[register] ^ st.registers[register] == 0x20)
            check('sensor', good, f'register {register:02x}: stock {stock[register]:02x}, ours {st.registers[register]:02x}')
    check('rates and ranges', stock[0x10] == 0x20 and stock[0x11] == 0x28)
    print('sensor: the LSM6DSR stands as after the start of the stock, but for', ', '.join(sorted(set(ONLY_STOCK_ST.values()))))


def libm(machine):
    machine.hook('sinf', lambda m: m.set_single(0, math.sin(m.single(0))))
    machine.hook('cosf', lambda m: m.set_single(0, math.cos(m.single(0))))


# ------------------------------------------------------------------------------------------------------------ raise


def movement(seed):
    """Samples of a head that moves at random: rests, nods of many heights and speeds, turns, leaning, walking."""
    rng = random.Random(seed)
    pitch, side, out = rng.uniform(-10, 10), rng.uniform(-8, 8), []
    while len(out) < 400:
        kind = rng.random()
        steps = rng.randrange(1, 12)
        goal = rng.uniform(-30, 45) if kind < .7 else pitch
        lean = side if kind < .6 else rng.uniform(-28, 28)
        spin = rng.gauss(0, .4) if kind > .4 else rng.gauss(0, .05)
        for i in range(steps):
            before = pitch
            pitch += (goal - pitch) / (steps - i) + rng.gauss(0, .3)
            side += (lean - side) / (steps - i)
            rate = math.radians(pitch - before) / .2
            out.append((pitch, side, rate + rng.gauss(0, .02), rng.gauss(0, .05), spin + rng.gauss(0, .02), rng.gauss(1, .03)))
        pitch = goal
    return out


def to_sensor(mount, samples):
    r, p, y = map(math.radians, mount)
    cr, sr, cp, sp, cy, sy = math.cos(r), math.sin(r), math.cos(p), math.sin(p), math.cos(y), math.sin(y)
    m = [[cp * cy, sr * sp * cy - cr * sy, cr * sp * cy + sr * sy], [cp * sy, sr * sp * sy + cr * cy, cr * sp * sy - sr * cy],
         [-sp, sr * cp, cr * cp]]
    out = []
    for pitch, side, wx, wy, wz, g in samples:
        a, b = math.radians(pitch), math.radians(side)
        head = (-math.sin(b) * g, math.cos(b) * math.sin(a) * g, math.cos(b) * math.cos(a) * g)
        out.append(tuple(tuple(sum(m[i][k] * v[i] for i in range(3)) for k in range(3)) for v in (head, (wx, wy, wz))))
    return out


def raising(tester, movements=60):
    total, ups, downs, wrong = 0, 0, 0, 0
    for seed in range(movements):
        rng = random.Random(1000 + seed)
        mount = [101, -65, -65] if seed % 3 == 0 else [m + rng.uniform(-14, 14) for m in (101, -65, -65)]
        threshold = (15, 20, 25, 10)[seed % 4]
        samples = to_sensor(mount, movement(seed))
        stock = Bth().headup(mount, threshold, samples)
        lines = [' '.join(f'{x:.9g}' for x in (*mount, threshold))]
        lines += [f'{ms} ' + ' '.join(f'{x:.9g}' for x in (*a, *w)) for (ms, _), (a, w) in zip(stock, samples)]
        answer = subprocess.run([tester, 'replay'], input='\n'.join(lines), capture_output=True, text=True, check=True)
        ours = [int(line.split()[0]) for line in answer.stdout.splitlines()]
        theirs = [kind for _, kind in stock]
        check('all samples used', len(ours) == len(theirs) == len(samples), f'{len(ours)} {len(theirs)} {len(samples)}')
        differing = [i for i, (a, b) in enumerate(zip(ours, theirs)) if a != b]
        wrong += len(differing)
        if differing:
            check(f'raise to wake, movement {seed}', False, f'first at sample {differing[0]}: stock {theirs[differing[0]]}, ours {ours[differing[0]]}')
        total, ups, downs = total + len(samples), ups + theirs.count(1), downs + theirs.count(2)
        check('period', all(b[0] - a[0] == 200 for a, b in zip(stock, stock[1:])))
    check('something happened', ups > movements and downs > movements, f'{ups} {downs}')
    print(f'raise: {total} samples in {movements} movements, the stock sent {ups} head-up and {downs} head-down, {wrong} samples differ')


if __name__ == '__main__':
    elf, tester = sys.argv[1:3]
    pins(elf)
    battery(elf)
    scale()
    charging(elf)
    switching_off(elf)
    clock(elf)
    sensor(elf)
    st_sensor(elf)
    raising(tester)
    instructions()
    left = armv81m.left(set().union(*Bth.met))
    check('the Bluetooth host\'s code ran as on its own processor', not left, left)
    print(f'FAIL: {failures}' if failures else 'PASS: battery, charging, switching off, clock, sensor and raise to wake like the stock code')
    sys.exit(failures != 0)
