"""What the drivers do when the hardware does not answer as it should. The pixel supply needs the panel setup and a
voltage setting at or below 1850 mV, and it goes off first."""
import os
import struct
import sys

from harness import FRAME, PANEL_SPI, PMU_SPI, CrownRegisters, I2c, Ours, Spi, signed

OFF, ON, DARK, FAULT = range(4)
NAMES = {0x2b: 'pixels', 0x2d: '1V8', 0x2c: '1V2', 0x4c: 'reset L', 0x4d: 'reset R'}
failures = checks = 0


def check(condition, text):
    global failures, checks
    checks += 1
    if not condition:
        failures += 1
        print(f'  FAILED: {text}')


def state(machine):
    machine.put(0x2f700000, 0)     # the target ABI can store only the enum byte
    machine.call('display_status', 0x2f700000)
    return machine.word(0x2f700000)


def supplies(machine):
    return [name for pin, name in NAMES.items() if machine.panel.pin(pin)]


def ever_enabled(machine):
    """The converter starts with bit 0 of its register 0c. Its enable pin alone only makes it listen."""
    return any(e[0] == 'N' and e[1] == 'i2c' and e[2].endswith('/70') and e[3].startswith('write 0c') and int(e[3][-2:], 16) & 1 for e in machine.log)


def order_off(machine):
    """Every switch-off in the log: pixels, then 1.8 V, then 1.2 V, then reset."""
    level, good = {}, True
    for entry in machine.log:
        if entry[0] == 'N' and entry[1] == 'pin':
            if entry[2] in ('1V8', '1V2') and entry[3] == 0 and level.get('PIXEL_ENABLE'):
                good = False
            if entry[2] == 'PIXEL_ENABLE' and entry[3] == 1 and not (level.get('1V8') and level.get('1V2') and level.get('RESET_L') and level.get('RESET_R')):
                good = False
            level[entry[2]] = entry[3]
    return good


def job(title, **kwargs):
    print(title)
    return Ours(**kwargs)


def finish(machine, lit):
    check(order_off(machine), 'order of the supplies')
    if not lit:
        check(not ever_enabled(machine), 'the pixel supply was enabled')
        check('pixels' not in supplies(machine), 'the pixel supply pin is high at the end')


def panel_lies(title, eye, register, value):
    """One register of one eye does not take what is written."""
    m = job(title)

    class Stuck(dict):
        def get(self, key, default=0):
            return value if key == register else dict.get(self, key, default)
    m.panel.registers[eye] = Stuck(m.panel.registers[eye])
    check(m.call('display_power', 1) != 0 and state(m) == FAULT, 'must refuse')
    check(supplies(m) == [], f'left on: {supplies(m)}')
    check(m.call('display_present', 0x18100000, 270, 0, 220) != 0, 'a frame while off')
    finish(m, False)


m = job('normal start, frame, stop')
check(m.call('display_power', 1) == 0 and state(m) == ON, 'starts')
check(m.pixel[0x10] == 0x25 and m.pixel[0x0c] & 1, '1850 mV and on')
check(set(supplies(m)) == set(NAMES.values()), 'everything on')
check(m.call('display_power', 0) == 0 and state(m) == OFF and supplies(m) == [], 'everything off')
finish(m, True)

# The LCDC's SYSPLL users are taken as hal_cmu_pll_enable 0x1141cc / 0x114450 takes them: the lock is polled, 0x20 is written whatever
# the poll found, and the display goes on. Before bsp/sysfreq.c the display did the same; a missing lock bit must not darken the lens.
m = job('SYSPLL lock bit missing at the pixel acquire')
m.registers[0x400000e4] = 2
check(m.call('display_power', 1) == 0 and state(m) == ON, 'starts anyway, as the stock does')
check(any(e[:3] == ('W', 0x400000e4, 0x20) for e in m.log), 'the lock bit is written as the stock writes it')
check(m.call('display_power', 0) == 0 and state(m) == OFF, 'stops')
finish(m, True)


panel_lies('no panel (ID reads 00)', 0, 0x34, 0x00)
panel_lies('another panel (ID reads 88)', 0, 0x34, 0x88)
panel_lies('left mirror register does not hold', 0, 0x36, 0x00)
panel_lies('right mirror register does not hold', 1, 0x17, 0x00)
panel_lies('left format register does not hold', 0, 0x0b, 0x03)
panel_lies('right format register does not hold', 1, 0x0b, 0x0c)

m = job('pixel supply does not answer (the unmodified emulator)')
m.devices[2].devices.clear()
check(m.call('display_power', 1) != 0 and state(m) == DARK, 'dark, not a fault')
check(m.call('display_present', 0x18100000, 270, 0, 220) == 0, 'frames are accepted')
finish(m, False)
m.frame_interrupt()
check(m.call('display_power', 0) == 0 and supplies(m) == [], 'everything off')

m = job('pixel supply missing at first, then the panel is gone')
m.devices[2].devices.clear()
check(m.call('display_power', 1) != 0 and state(m) == DARK, 'dark')
m.panel.registers[0][0x34] = 0
check(m.call('display_power', 1) != 0 and state(m) == FAULT and supplies(m) == [], f'a fault with everything off, not {state(m)} {supplies(m)}')
finish(m, False)

for register, actual, wanted, lit in ((0x10, 0x3f, 0x25, False), (0x10, 0x24, 0x25, True), (0x0c, 0, 1, True),
                                      (0x11, 0x15, 0x11, False), (0x11, 0x10, 0x11, False), (0x12, 3, 0x13, False)):
    m = job(f'pixel supply read-back of {register:02x} holds {actual:02x}')

    class Fixed(dict):
        def get(self, key, default=0):
            return actual if key == register else super().get(key, default)
    m.devices[2].devices[0x70] = Fixed(m.pixel)
    check(signed(m.call('display_power', 1)) == (0 if lit else -5) and state(m) == (ON if lit else DARK), 'stock field checks and overvoltage guard')
    mismatches = [line for line in m.messages if ' want ' in line]
    check(mismatches == [f'max77713: R {register:02x} err 0 val {actual:02x} want {wanted:02x}'] * (1 if lit else 2),
          f'read-back diagnostic: {mismatches}')
    finish(m, lit)

m = job('pixel read-backs have changed bits outside the fields the stock checks')


class ChangedBits(dict):
    def get(self, key, default=0):
        value = super().get(key, default)
        return {0x11: 0xb1, 0x12: 0x90}.get(key, value) if value in (0x11, 0x13) else value


m.devices[2].devices[0x70] = ChangedBits(m.pixel)
check(m.call('display_power', 1) == 0 and ever_enabled(m), 'the checked fields are good')
check(m.messages[-2] == 'max77713: 0c=01 10=25 11=b1 12=90', f'raw read-backs: {m.messages}')

m = job('both MAX77713 probes fail: GPIO ID 87, no pixel supply at levels 127, 19 and 19', board=1)
m.factory(0x265, b'10,6')
m.devices[2].devices.clear()
spi_read = m.devices[5].read
m.devices[5].read = lambda address, size: 0 if address == PANEL_SPI + 8 else spi_read(address, size)
check(m.call('input_start_hardware') == 0, 'the SC8315 probe does not stop startup')
m.call('input_probe_boost')
check(sum(line.startswith('i2c2:') for line in m.messages) == 1 and
      m.messages[-1] == 'sc8315: R 02 err -5 val 00 st 06 raw 0250 abrt 00000001', 'SC8315 can report the first bus fault')
for level in (127, 19, 19):
    m.messages.clear()
    before = len(m.log)
    check(m.call('display_brightness', level) == 0, 'set trial brightness')
    check(signed(m.call('display_power', 1)) == -5 and state(m) == DARK, 'the panel works and the pixel supply fails')
    check(m.messages[:-1] == ['max77713: R 0c err -5 val 00 st 06 raw 0250 abrt 00000001'] * 7, f'all seven NACKs: {m.messages}')
    check(m.messages[-1] == (f'display: no pixel supply, id 87 (gpio), max bus none (fallback), level {level}, columns 8/8, shifts 0/0, '
                             'rows 10/6, limit 31/31, error -5'), f'trial log: {m.messages[-1]}')
    delays = [e[2] for e in m.log[before:] if e[:2] == ('N', 'delay') and e[2] >= 5000]
    check(delays[-7:] == [10000, 5000, 5000, 10000, 10000, 5000, 5000], f'MAX77713 delays: {delays[-7:]}')
    check(m.call('display_power', 0) == 0 and supplies(m) == [], 'everything off')
    finish(m, False)

m = job('a frame never finishes')
check(m.call('display_power', 1) == 0, 'starts')
check(m.call('display_present', 0x18100000, 270, 0, 220) == 0, 'first frame is sent')
m.lcdc.done = False
start = m.us
check(m.call('display_present', 0x18100000, 270, 0, 220) != 0 and state(m) == FAULT, 'the next call notices')
check(m.us - start < 500000, f'within {(m.us - start) / 1000:.0f} ms')
check(supplies(m) == [], 'everything off')
check(m.call('display_check') == 0 and state(m) == ON, 'the check starts it again')
finish(m, True)

m = job('the LCDC does not take commands')
m.lcdc.read = lambda address, size: 0 if address == FRAME + 0x1c4 else None
check(m.call('display_power', 1) != 0 and state(m) == FAULT and supplies(m) == [], 'refuses, everything off')
tries = 0
for _ in range(10):
    before = len(m.log)
    m.call('display_check')
    tries += any(e[0] == 'N' and e[1] == 'pin' and e[2] == '1V8' and e[3] == 1 for e in m.log[before:])
check(tries == 3, f'{tries} more starts by the check, then it gives up')
finish(m, False)

m = job('the panel lost its setup (discharge)')
check(m.call('display_power', 1) == 0, 'starts')
m.panel.registers[1].clear()
m.panel.registers[1][0x34] = 0x87
check(m.call('display_check') == 0 and state(m) == ON and m.panel.registers[1][0x17] == 2, 'set up again')
finish(m, True)

m = job('emergency off from a fault handler')
check(m.call('display_power', 1) == 0, 'starts')
before = len(m.log)
m.call('display_emergency_off')
pins = [e[2] for e in m.log[before:] if e[0] == 'N' and e[1] == 'pin']
check(pins[:3] == ['PIXEL_ENABLE', '1V8', '1V2'] and supplies(m) == [], 'pixels first')
check(all(e[0] != 'R' for e in m.log[before:]), 'needs no answer from the hardware')

m = job('I2C: reads of 1 to 16 bytes, and after a byte that nobody fetched')
m.devices[0].devices[0x48] = {i: (i * 7 + 3) & 255 for i in range(256)}
buffer = 0x2f700100
for count in (1, 2, 5, 7, 8, 9, 16):
    for leftover in (0, 1, 3):
        m.devices[0].received += [0xee] * leftover
        result = m.call('io_i2c_read', 0, 0x48, 0x13, buffer, count, 0)
        wanted = bytes((i * 7 + 3) & 255 for i in range(0x13, 0x13 + count))
        check(result == 0 and m.bytes(buffer, count) == wanted, f'{count} bytes after {leftover} left over: {result} {m.bytes(buffer, count).hex()}')
check(m.devices[0].overruns == 0, 'the FIFO holds 8 bytes')

for first, second in ((0, 0), (0xffff, 0xffff), (0x1890, 0), (0x18a0, 0x0650), (0x18f0, 0x1234)):
    m = job(f'PMU that is not known: {first:04x}/{second:04x}')
    m.pmu.values.update({(0, 0): first, (0, 1): second})
    m.pmu.fill = 0xffff                                                 # its key bit would say pressed for ever
    m.pmu.accesses.clear()
    check(m.call('input_hold_reset', 10) != 0, 'no hold reset')
    m.call('input_power_key_interrupts')
    m.call('input_start_hardware')
    check(not [x for x in m.pmu.accesses if x.startswith('write')], f'written: {[x for x in m.pmu.accesses if x.startswith("write")][:4]}')
    if first >> 4 != 0x18f:
        check(not [x for x in m.pmu.accesses if x.startswith('read 5e')], 'the key is read')

def thread(every_ms=0):
    """The input thread for 8 s with the screen on; the light goes out after 3 s. Sleeps as long as each pass asks for, or
    `every_ms`. Returns the passes in the third second, the levels with the time of each change, and the sleeps asked for."""
    m = Ours()
    m.panel.inputs = [1 << 1, 0, 1 << 14]                               # button and crown at rest, hinge open
    check(m.call('display_power', 1) == 0, 'starts')
    m.call('input_start_hardware')
    m.call('input_power_key_interrupts')
    m.call('brightness_screen', 1)
    start, passes, levels, sleeps = m.us, [], [(0, m.call('display_level'))], []
    while m.us - start < 8e6:
        at = (m.us - start) / 1000
        if at >= 3000:
            m.light.update({0x13: 0, 0x14: 0, 0x15: 0, 0x16: 0, 0x17: 0})
        m.log.clear()
        sleep = signed(m.call('input_pass'))
        passes.append(at)
        sleeps.append(sleep)
        if m.call('display_level') != levels[-1][1]:
            levels.append((at, m.call('display_level')))
        m.us = max(m.us, start + at * 1000 + (every_ms or max(sleep, 1)) * 1000)
    return [t for t in passes if 2000 <= t < 3000], levels, sleeps


class Turning(CrownRegisters):
    """The crown sensor with reports in a row: bit 7 of register 2 = there is one, reading register 4 takes it."""
    reports = ()

    def get(self, register, default=0):
        if not self.reports or register not in (2, 3, 4, 0x12):
            return super().get(register, default)
        x, y = self.reports[0]
        if register == 4:
            self.reports = self.reports[1:]
        return {2: 0x80, 3: x & 0xff, 4: y & 0xff, 0x12: (x >> 4 & 0xf0) | (y >> 8 & 0xf)}[register]


for direction in (1, -1):
    m = job(f'the sum of the crown\'s counts, direction {direction}')
    m.devices[0].devices[0x74] = crown = Turning(m.crown)
    m.panel.inputs = [1 << 1, 0, 1 << 14]
    m.call('input_start_hardware')
    m.call('input_wheel_direction', direction)
    total = 0
    for reports in ((5, -3, 7), (200, 300, 400), (-1, -2047, -900), (2047, 2047), (-0x800,), (-600,) * 40):
        crown.reports, m.panel.inputs[2] = [(r, 0) for r in reports], 0   # motion
        for _ in range(3):
            m.call('input_pass')
        m.panel.inputs[2] = 1 << 14
        m.us += 1e6
        total += sum(reports)
        m.call('input_status', 0x2f700000)
        check(not crown.reports and signed(m.word(0x2f700000 + 24)) == total, f'{reports[:3]}: {signed(m.word(0x2f700000 + 24))}, not {total}')


class ConfiguredCrown(Turning):
    """ID is always readable. Motion needs reset, the stock register sequence, and a two-byte X/Y read."""

    def __init__(self, machine, resolution):
        super().__init__(machine.crown)
        self.machine = machine
        self.writes = []
        self.refused_resolution = False
        self[0x1b] = 0xb1
        self.setup = [(9, 0xa5), (6, 0x91), (9, 0x5a), (0x3c, 0xac), (9, 0xa5), (0x6d, 0x39),
                      (0x19, 4), (0x3e, 0x73), (0x48, 0x2f), (0x1f, 0xfe), (0x73, 8),
                      (0x68, 0x67), (0x7d, 0x60), (0x60, 0), (0x0d, 0x20), (0x0e, resolution)]

    def __setitem__(self, register, value):
        if register == 6 and value & 0x80:
            self.writes = [self.writes[-1]]
        self.writes.append((register, value))
        if register == 0x0e and not self.refused_resolution:
            self.refused_resolution = True
            return
        super().__setitem__(register, value)

    def get(self, register, default=0):
        if register in (2, 3, 4, 0x12) and self.reports:
            if (self.writes != self.setup or dict.get(self, 0x0e) != self.setup[-1][1] or
                self.machine.pmu.values[0, 8] & 0x3f00 != 0x3e00 or not self.machine.panel.pin(0x51)):
                return 0
            cmd = self.machine.devices[0].registers[0x10]
            if register == 3 and cmd != 0x500 or register == 4 and cmd != 0x300:
                return 0
        return super().get(register, default)


def crown_edge(machine):
    """The GPIO block already latched the falling edge. The pin is high again before the worker runs."""
    machine.registers[0x400851cc] = 1 << 14
    machine.call(*machine.handlers[18])
    machine.registers[0x400851cc] = 0
    machine.call('input_pass')


m = job('OTS B1 setup, short falling edges, and small signed reports')
crown = m.devices[0].devices[0x74] = ConfiguredCrown(m, 37)
m.panel.inputs = [1 << 1, 0, 1 << 14]
m.factory(0x141, b'\x25\0\0')
crown.reports = [(6, -300)]
check(crown.get(2) == 0 and crown.get(0x1b) == 0xb1, 'ID alone does not enable motion')
crown.reports = []
check(m.call('input_start_hardware') == 0 and crown.writes == crown.setup, 'the entire setup was retried')
check('read=f want=25 pin=1 mux=0 dir=0 rc=0' in m.messages[-1], f'live readback: {m.messages[-1]}')
check(all((address, 1 << 14) in [(e[1], e[2]) for e in m.log if e[0] == 'W']
          for address in (0x4008a038, 0x4008a024, 0x4008a028, 0x400851c8)), 'bank 2, falling edge, debounce off, PSC armed')

m.hook('io_sem_wait', lambda _: -110)
events = []
for sign in (1, -1):
    for _ in range(12):
        for _ in range(6):
            crown.reports = [(sign * 6, -300)]
            crown_edge(m)
            m.us += 2500
        check(not crown.reports, 'status and the X/Y burst drained while the pin was high')
        m.us += 6000
        m.call('input_pass')
    m.us += 18000
    m.call('input_pass')
    while m.call('input_read', 0x2f700000, 0) == 0:
        kind, value = m.bytes(0x2f700000, 2)
        if kind == 1:
            events.append(value)
    m.us += 210000
check(events == [1, 255], f'six 6-count reports per batch, the stock\'s default direction (positive X is next): {events}')
m.us += 1000000
m.call('input_pass')
logs = [s for s in m.messages if s.startswith('crown: irq=')]
check(len(logs) == 1 and 'irq=144 pin=1 st=80 n=144 xy=-6/-300 sum=0' in logs[0] and 'steps=+-' in logs[0], f'motion log: {logs}')

for _ in range(61):
    crown_edge(m)
    m.us += 500000
    m.call('input_pass')
    m.us += 502000
    m.call('input_pass')
check(sum(s.startswith('crown: irq=') for s in m.messages) == 60, 'motion log is capped at 60 lines')

# ---- shared with the other processors and with other threads ------------------------------------------------------------

EIO, EAGAIN, EINVAL, ETIMEDOUT = -5, -11, -22, -110
STATUS, PADS = 0x2f700000, 0x40086000
BUS2 = 0x40075000
LOCK_I2C0, LOCK_FUSE = 1, 5


def stores(machine, start=0):
    return [(e[1], e[2]) for e in machine.log[start:] if e[0] == 'W']


def status(machine):
    """Bus errors, the SC8315's register, locks missed."""
    machine.call('input_status', STATUS)
    return machine.word(STATUS + 12), signed(machine.word(STATUS + 28) << 16 & 0xffffffff) >> 16, machine.word(STATUS + 32)


def watch_locks(machine):
    """Interrupts and mutexes: what is held at the moment, and a list of what went wrong."""
    held = machine.held, machine.bad = [], []

    def save(m):
        held[0].append('interrupts')
        return len(held[0])

    def restore(m):
        if not held[0] or held[0].pop() != 'interrupts':
            held[1].append('interrupts restored out of order')
        return 0

    def lock(m):
        if m.r(0) in held[0] or 'interrupts' in held[0]:
            held[1].append(f'mutex {m.r(0)} taken with {held[0]}')
        held[0].append(m.r(0))
        return 0

    def unlock(m):
        if not held[0] or held[0].pop() != m.r(0):
            held[1].append(f'mutex {m.r(0)} given back out of order')
        return 0
    for name, function in (('io_irq_save', save), ('io_irq_restore', restore), ('io_lock', lock), ('io_unlock', unlock)):
        machine.hook(name, function)


def balanced(machine, what=''):
    check(not machine.held and not machine.bad and not machine.locks.ours, f'{what}: left {machine.held}, {machine.bad}, {machine.locks.ours}')


m = job('the lock of the PMU bus never comes free')
watch_locks(m)
m.locks.take('pmu')
for name, arguments in (('io_pmu_read', (5, STATUS)), ('io_pmu_write', (5, 0x1234)), ('input_hold_reset', (10,))):
    m.put(STATUS, 0xffffffff)
    start, at = len(m.log), m.us
    error = signed(m.call(name, *arguments))
    check(error == (EAGAIN if name != 'input_hold_reset' else -95), f'{name}: {error}')
    check(not stores(m, start), f'{name} wrote {stores(m, start)[:4]}')
    check(4900 < m.us - at < 7000, f'{name}: {m.us - at:.0f} us')
    check(name != 'io_pmu_read' or m.word(STATUS) == 0xffff0000, 'the value is 0 after an error')
    balanced(m, name)
check(m.pmu.accesses == [] and m.locks.stolen == [] and status(m)[2] == 3, f'{m.pmu.accesses}, {m.locks.stolen}, {status(m)}')
m.panel.inputs = [1 << 1, 0, 1 << 14]
check(m.call('input_start_hardware') == 0 and m.pmu.accesses == [] and m.locks.stolen == [], 'the button works without the PMU')
m.call('input_pass')
balanced(m, 'input')
m.locks.others.clear()
m.pmu.values[0, 5] = 0x4321
check(m.call('io_pmu_read', 5, STATUS) == 0 and m.word(STATUS) & 0xffff == 0x4321, 'works again when it is free')
balanced(m, 'free again')

m = job('other chips on the PMU bus: codec (1) and PSRAM PHY (5), for deep sleep')
watch_locks(m)
for chip, select in ((1, 0x882), (5, 0xa82)):
    m.pmu.values[chip, 0x22] = 0x1234
    selects = []
    m.hook('io_irq_restore', lambda machine, before=m.hooks[m.symbols['io_irq_restore'] & ~1]: (
        selects.append(machine.pmu.control.get(4, 0)), before(machine))[1])
    m.put(STATUS, 0xffffffff)
    check(m.call('io_analog_read', chip, 0x22, STATUS) == 0 and m.word(STATUS) & 0xffff == 0x1234, f'chip {chip}: read')
    check(m.call('io_analog_write', chip, 0x22, 0x4321) == 0 and m.pmu.values[chip, 0x22] == 0x4321, f'chip {chip}: write')
    check(set(selects[-2:]) == {select}, f'chip {chip}: chip select {[hex(x) for x in selects[-2:]]}')
check(m.pmu.accesses == [], 'nothing reaches the PMU itself')
for chip, reg in ((0, 0x22), (2, 0x22), (3, 0x22), (4, 0x22), (15, 0x22), (16, 0x22), (1, 0x400), (5, 0xffffffff)):
    m.put(STATUS, 0xffffffff)
    before = len(m.log)
    results = signed(m.call('io_analog_read', chip, reg, STATUS)), signed(m.call('io_analog_write', chip, reg, 0x1111))
    check(results == (EINVAL, EINVAL) and m.word(STATUS) & 0xffff == 0, f'chip {chip}, register {reg:#x}: {results}')
    check(not [e for e in m.log[before:] if e[0] in 'RW'], f'chip {chip}, register {reg:#x}: the bus was touched')
m.locks.take('pmu')
m.put(STATUS, 0xffffffff)
before = len(m.log)
results = signed(m.call('io_analog_read', 5, 0x8b, STATUS)), signed(m.call('io_analog_write', 1, 0x22, 0x10))
check(results == (EAGAIN, EAGAIN) and m.word(STATUS) & 0xffff == 0, f'lock never free: {results}')
check(not stores(m, before) and not m.locks.stolen, f'lock never free: wrote {stores(m, before)[:4]}')
balanced(m, 'analog')

m = job('the PMU bus is busy for a moment')
watch_locks(m)
m.pmu.values[0, 5] = 0x4321
m.locks.take('pmu', 1000)
check(m.call('io_pmu_read', 5, STATUS) == 0 and m.word(STATUS) & 0xffff == 0x4321 and status(m)[2] == 0, 'waits for it')
m.locks.take('pmu', 1000)
m.hook('io_irq_restore', lambda machine: (m.held.pop(), setattr(m, 'us', m.us + 20000), 0)[2])          # another thread runs for 20 ms
check(m.call('io_pmu_read', 5, STATUS) == 0 and status(m)[2] == 0, 'the time that another thread had does not count')
balanced(m)

print('the lock of the pads never comes free')
results = []
for stuck in (False, True):
    m = Ours(0xa5c3f019)
    watch_locks(m)
    if stuck:
        m.locks.take('pads')
    for pin, function, pull in ((0x2b, 0, 0), (0x4d, 3, 1), (0x1e, 4, 1), (0x05, 0, 2), (0x55, 1, 0)):
        m.call('io_pad', pin, function, pull)
    check(m.locks.stolen == [] and status(m)[2] == 5 * stuck, f'stuck {stuck}: given back {m.locks.stolen}, {status(m)}')
    balanced(m, f'pads, stuck {stuck}')
    lit = m.call('display_power', 1)
    results.append(([w for w in stores(m) if w[0] != 0x40080100], lit, state(m), supplies(m)))
    check(order_off(m) and m.locks.stolen == [], 'order of the supplies')
    check(stuck or 'pads' in {m.locks.ALL.get(a) for a, v in stores(m)}, 'the lock is used')
    check(m.call('display_power', 0) == 0 and supplies(m) == [] and order_off(m), 'goes off')
    balanced(m, f'display, stuck {stuck}')
check(results[0] == results[1], 'the same writes in the same order with and without the lock')
check(results[1][1:] == (0, ON, ['pixels', '1V8', '1V2', 'reset L', 'reset R']), f'the screen comes on: {results[1][1:]}')


class Dead:
    """A controller that takes words and never gets rid of them."""
    def __init__(self, base):
        self.base, self.dead = base, True

    def read(self, address, size):
        return {0x70: 1, 0x34: 0}.get(address - self.base) if self.dead else None

    def write(self, address, value, size):
        return False


def setups(machine, base, start):
    return sum(address == base + 0x1c for address, value in stores(machine, start))


m = job('image 201 order with both devices present and the supply pins low')
m.panel.bus2_power_off()
m.call('input_start_hardware')
m.call('input_probe_boost')
check(status(m)[:2] == (1, EIO), 'SC8315 NACKs before the late power setup')
check(signed(m.call('display_power', 1)) == EIO and not ever_enabled(m), 'MAX77713 NACKs before the late power setup')

m = job('the bus still NACKs during the 2 ms settle')
m.panel.bus2_power_off()
for pin in (0x1a, 0x1b, 0x0d):
    m.call('io_pad', pin, 0, 1)
    m.call('io_output', pin, 1)
check(signed(m.call('io_i2c_read', 2, 0x75, 2, STATUS, 1, 1)) == EIO, 'all three high for less than 2 ms')
m.delay(m.panel.bus2_high_since + 2000 - m.us)
check(m.call('io_i2c_read', 2, 0x75, 2, STATUS, 1, 1) == 0, 'answers as soon as 2 ms have elapsed')

m = job('boot order: VSENSOR, board supplies, bus 2, MAX77713, SC8315')
m.panel.bus2_power_off()
check(m.call('input_start_hardware') == 0 and m.pmu.values[0, 8] & 0x3e00 == 0x3e00, 'VSENSOR enabled')
check(status(m)[1] < 0 and not any(e[0] in ('R', 'W') and e[1] >> 12 == BUS2 >> 12 for e in m.log), 'no early bus 2 access')
before = len(m.log)
m.call('io_i2c2_start')
gpio_high = [e[2] for e in m.log[before:] if e[:2] == ('W', 0x40081004)]
check(gpio_high == [1 << pin for pin in (0x1a, 0x1b, 0x0d)] and
      m.registers.get(PADS + 0x64) & m.panel.BUS2_SUPPLIES == m.panel.BUS2_SUPPLIES and m.panel.bus2_ready(),
      'GPIOs become pulled-up outputs high in stock order and settle')
events = [e[:2] for e in m.log[before:] if e[:2] == ('N', 'delay') or e[0] in ('W', 'R') and e[1] in
          (0x40000000, 0x40000010, 0x40000008, 0x40000048, 0x40000040, BUS2 + 0x30)]
check(events == [('N', 'delay'), ('W', 0x40000010), ('R', 0x40000000), ('W', 0x40000008), ('R', 0x40000000),
                 ('W', 0x40000048), ('R', 0x40000000), ('W', 0x40000040), ('R', 0x40000000), ('W', BUS2 + 0x30)],
      f'2 ms wait then one CMU readback after each write: {events}')
check(m.call('display_power', 1) == 0 and ever_enabled(m), 'the first display start succeeds')
m.call('input_probe_boost')
traffic = [e[2:] for e in m.log if e[:2] == ('N', 'i2c') and e[2].startswith('75000/')]
check(traffic[0] == ('75000/70', 'read 0c=00') and traffic[-1] == ('75000/75', 'read 02=09') and status(m)[:2] == (0, 9),
      f'MAX77713 first, then the read-only SC8315 probe: {traffic}')
check(setups(m, BUS2, before) == 1, 'both devices use the same controller setup')


class PixelTransfers(I2c):
    def __init__(self, machine):
        super().__init__(machine, 0x40075000, {0x70: machine.pixel, 0x75: machine.boost})
        self.commands = []
        self.busy_until = 0
        self.early_target = False
        self.fail_voltage = True

    def read(self, address, size):
        if address == self.base + 0x70 and self.machine.us < self.busy_until:
            return 7
        return super().read(address, size)

    def write(self, address, value, size):
        if address == self.base + 4 and self.machine.us < self.busy_until:
            self.early_target = True
        if address == self.base + 0x10:
            self.commands.append((self.target, value))
            if self.target == 0x70 and self.bytes == [0x10] and value == 0x225 and self.fail_voltage:
                self.fail_voltage = False
                self.bytes = []
                self.failed = self.stopped = True
                return True
        return super().write(address, value, size)


m = job('bus 2 waits to retarget, splits reads, and retries a failed voltage write')
bus = PixelTransfers(m)
m.devices[2] = bus
check(m.call('io_i2c_read', 2, 0x75, 2, STATUS, 1, 1) == 0, 'early probe configures the bus')
check(m.registers.get(PADS + 0x10) >> 24 == 0x44 and m.registers.get(PADS + 0x64) >> 30 == 3 and
      m.registers.get(PADS + 0x6c) >> 30 == 0, 'bus 2 mux and pull-ups')
check([bus.registers[o] for o in (0, 0x1c, 0x20, 0x7c, 0xa0)] == [0x65, 0x14, 0x1f, 0xf, 1] and
      not (m.registers.get(0x40000074) & 0x02000038), '400 kHz timings and source')
bus.busy_until = m.us + 12000
check(m.call('io_i2c_read', 2, 0x70, 0x0c, STATUS, 1, 1) == 0 and not bus.early_target, 'waits for idle even after 5 ms')
check(bus.commands == [(0x75, 0x602), (0x75, 0x700), (0x70, 0x60c), (0x70, 0x700)], '7-bit targets and STOP on both halves')
before = len(m.log)
check(m.call('display_power', 1) == 0 and ever_enabled(m), 'retries the voltage write')
check(setups(m, bus.base, before) == 0, 'controller kept after the probe and the NACK')
check([line for line in m.messages if line.startswith('max77713:')] ==
      ['max77713: W 10 err -5 val 25 st 06 raw 0250 abrt 00000001', 'max77713: 0c=01 10=25 11=11 12=13'],
      f'failure and success diagnostics: {m.messages}')
check(sum(line.startswith('i2c2:') for line in m.messages) == 1, 'MAX77713 can report the first bus fault')


class InjectedFault(I2c):
    def __init__(self, machine, raw, source):
        super().__init__(machine, BUS2, {0x75: machine.boost})
        self.raw, self.source, self.inject = 0, 0, (raw, source)

    def _data(self, value):
        if self.inject is None:
            return super()._data(value)
        self.raw, self.source = self.inject
        self.inject = None
        self.failed = bool(self.raw & 0x40)
        if self.source & 0x600:
            self.registers[0] &= ~0x20
            self.registers[4] |= 0xc00

    def read(self, address, size):
        offset = address - self.base
        if offset == 0x80:
            return self.source
        value = super().read(address, size)
        if offset == 0x34:
            return value | self.raw
        if offset in (0x40, 0x54) and not (self.source & 0x200 and self.registers[4] & 0xc00):
            self.raw &= ~0x40
            self.source = 0
        if offset == 0x40:
            self.raw &= 0x40
        return value


for raw, source, error in ((0x40, 0x200, EIO), (0x40, 0x400, EIO), (1, 0, -32), (2, 0, -75), (8, 0, -105), (0x42, 1, -75)):
    m = job(f'bus 2 fault RAW {raw:02x}, abort {source:03x}')
    m.devices[2] = bus = InjectedFault(m, raw, source)
    m.call('io_i2c2_start')
    m.registers.update({0x40000014: 1 << 30, 0x4000003c: 1 << 21})
    m.panel.inputs[0] = 1 << 0x1f
    before = len(m.log)
    m.call('input_probe_boost')
    check(status(m)[:2] == (1, error), f'error {error} identifies the RAW cause')
    con, tar = ('45', 'c75') if source & 0x600 else ('65', '75')
    check(m.messages[-2:] == [f'i2c2: st 06 raw {0x10 | raw:04x} abrt {source:08x} con {con} tar {tar} en 1 ens 1 clk 10 rst 01 mux 44 pu 3 pd 0 gpio 011110',
                              f'sc8315: R 02 err {error} val 00 st 06 raw {0x10 | raw:04x} abrt {source:08x}'],
          f'captures state before clearing: {m.messages[-2:]}')
    accesses = [e[:3] for e in m.log[before:] if e[0] in ('R', 'W')]
    snapshot = next(i for i, e in enumerate(accesses) if e[:2] == ('R', BUS2 + 0x80))
    first_clear = next(i for i, e in enumerate(accesses) if e[:2] == ('R', BUS2 + 0x54))
    check(all(e[0] == 'R' and e[1] != BUS2 + 0x10 for e in accesses[snapshot:first_clear]),
          'snapshot reads only side-effect-free registers')
    recovery = [(e[0], e[1] - BUS2) for e in accesses[first_clear:] if e[1] >> 12 == BUS2 >> 12]
    wanted = [('R', 0x54), ('R', 0), ('W', 0), ('R', 4), ('W', 4), ('R', 4), ('W', 4), ('R', 0x54), ('R', 0x40)] if source == 0x200 else [('R', 0x54), ('R', 0x40)]
    check(recovery == wanted, f'clear and repair sequence: {recovery}')
    if source == 0x200:
        check(bus.registers[0] == 0x65 and bus.registers[4] == 0x75 and not bus.failed, 'bit 9 repairs CON and TAR')
    bus.inject = (0x40, 1)
    m.messages.clear()
    m.call('input_probe_boost')
    check(m.messages == ['sc8315: R 02 err -5 val 00 st 06 raw 0050 abrt 00000001'], 'later failures emit only the short line')
    m.call('input_probe_boost')
    check(status(m)[:2] == (2, 9), 'the bus works after clearing the error')

m = job('bus 2 cannot retarget while stuck, then sets up again')
watch_locks(m)
check(m.call('io_i2c_read', 2, 0x75, 2, STATUS, 1, 1) == 0, 'bus is ready at the old address')
dead = Dead(0x40075000)
m.devices.insert(0, dead)
start = m.us
check(signed(m.call('io_i2c_read', 2, 0x70, 0x0c, STATUS, 1, 1)) == ETIMEDOUT and 1000000 <= m.us - start < 1020000,
      'bus 2 times out after one second')
check(m.devices[3].target == 0x75, 'target stays at 0x75')
m.devices.remove(dead)
before = len(m.log)
check(m.call('io_i2c_read', 2, 0x70, 0x0c, STATUS, 1, 1) == 0 and setups(m, dead.base, before) == 1, 'next use sets the controller up again')
balanced(m, 'bus 2 timeout')


SENT = 0x2f700100
for bus, base, device, register in ((0, 0x40006000, 0x48, 0x40), (1, 0x40007000, 0x68, 0x7c)):
    for first, second in (('send', 'send'), ('send', 'read'), ('read', 'send'), ('write', 'send'), ('send', 'write')):
        m = job(f'I2C bus {bus} hangs during "{first}", then "{second}"')
        watch_locks(m)
        chip = m.devices[bus].devices.setdefault(device, {})
        chip.update({register: 0, register + 1: 0})
        m.uc.mem_write(SENT, bytes([0x12, 0x34]))

        def transfer(kind):
            start = len(m.log)
            error = signed({'send': lambda: m.call('io_i2c_send', bus, device, register, SENT, 2), 'write': lambda: m.call('io_i2c_write', bus, device, register, 0x56),
                            'read': lambda: m.call('io_i2c_read', bus, device, register, STATUS, 1, 0)}[kind]())
            balanced(m, kind)
            return error, setups(m, base, start)
        check(transfer('send') == (0, 1) and [chip[register], chip[register + 1]] == [0x12, 0x34], 'the first use sets the controller up')
        check(transfer(second) == (0, 0) and status(m)[0] == 0, 'and the next does not')
        dead = Dead(base)
        m.devices.insert(0, dead)
        check(transfer(first) == (ETIMEDOUT, 0) and status(m)[0] == 1, f'the error is counted: {status(m)}')
        m.devices.remove(dead)
        check(transfer(second) == (0, 1) and transfer(second) == (0, 0), 'set up once more at the next use')
        check(signed(m.call('io_i2c_send', bus, 0x11, register, SENT, 2)) == EIO and status(m)[0] == 2, 'nobody there')
        check(transfer('send') == (0, 0), 'a device that does not answer needs no set-up')
check(signed(m.call('io_i2c_send', 2, 0x70, 0x10, SENT, 1)) == EINVAL and signed(m.call('io_i2c_send', 0, 0x48, 0, SENT, 0)) == EINVAL, 'bus 2 is not for it')
balanced(m, 'refused')


class Fuses:
    def __init__(self, *values):
        self.values, self.log = list(values), []

    def read(self, address, size):
        return self.values.pop(0) if address == 0x4008e000 else None

    def write(self, address, value, size):
        self.log += [value] if address == 0x4008e004 else []
        return address & ~0xfff == 0x4008e000


def board_adc(machine, samples, fuses=(500, 1000, 1500), clock=0):
    registers = {0x03: 0x0040, 0x50: 0x0040, 0x27: 0x0100, 0x1f: 0x0200,
                 0x23: 0x0020, 0x24: 0x0100, 0x4f: 0x0004, 0x1e: 0x0010, 0x52: 0x0040}
    pmu = machine.pmu
    pmu.values.update({(0, reg): value for reg, value in registers.items()})
    clock_initial = clock
    conversions = []
    source = iter(samples)
    trigger = pmu.write

    def transfer(address, word, size):
        nonlocal clock
        if address == 0x40080004:
            clock |= word
            return True
        if address == 0x40080008:
            clock &= ~word
            return True
        if address != PMU_SPI + 8:
            return trigger(address, word, size)
        reg, value = word >> 18 & 0x3ff, word >> 2 & 0xffff
        pending = pmu.values[0, 0x52]
        result = trigger(address, word, size)
        if word & 1 << 28:
            if reg == 0x52:
                machine.us += 100
        elif reg == 0x52:
            pmu.values[0, 0x52] = pending & ~value
        elif reg == 0x4f and value & 0x20:
            conversions.append((machine.panel.pin(0x4f), clock & 0x200, pmu.values[0, 0x27] & 8,
                                pmu.values[0, 0x24] & 8, pmu.values[0, 0x1f] & 0x1000, pmu.values[0, 0x23]))
            raw = next(source)
            if raw is not None:
                pmu.values[0, 0x52] |= 8
                pmu.values[0, 0x59] = raw
        return result

    power_read = pmu.read
    pmu.read = lambda address, size: clock if address == 0x40080004 else power_read(address, size)
    pmu.write = transfer
    machine.devices.insert(0, Fuses(*(value for word in fuses for value in (word, word))))
    machine.call('board_version_init')
    check(conversions == [(1, 0x200, 8, 8, 0x1000, 0x7a)] * 2, f'BOARD_ID conversion setup: {conversions}')
    check(all(pmu.values[0, reg] == value for reg, value in registers.items()) and clock == clock_initial,
          'restored PMU configuration, clock and the other ADC status bit')
    check(not machine.panel.pin(0x4f) and machine.panel.outputs[2] & 1 << 15,
          'BOARD_ID GPIO left an output, low, as adc_service_init and adc_service_read leave it')
    machine.devices.pop(0)
    return machine.messages[-1]


def max_traffic(machine):
    return [e[2:] for e in machine.log if e[:2] == ('N', 'i2c') and e[2].endswith('/70')]


for version, mv in ((-1, 400), (0, 900), (1, 600), (2, 300), (3, 160), (4, 17)):
    m = job(f'BOARD_ID version {version}, stock MAX77713 bus and panel path', board=None)
    watch_locks(m)
    m.panel.dual = version == 0
    bus = 1 if version == -1 else 2
    if bus == 1:
        m.call('input_start_hardware')
        m.call('io_i2c2_start')
        m.devices[2].devices.clear()     # trial 201: even the SC8315 fails, and only GPIO can read panel ID
        m.devices[1].devices.update({0x48: m.light, 0x70: m.pixel})
        check(m.call('io_i2c_read', 1, 0x48, 0x3e, STATUS, 1, 1) == 0 and m.word(STATUS) & 255 == 0xe6,
              'bus 1 answers the shared light-sensor transfer')
        controller = m.devices[1]
        transfer = controller._data

        def locked(value):
            check(LOCK_I2C0 + 1 in m.held, 'MAX77713 uses the bus 1 mutex held by other clients')
            transfer(value)
        controller._data = locked
    raw = mv + 100
    reading = board_adc(m, (raw | 0xa000, raw), clock=0x200 if version == 4 else 0)
    check(signed(m.call('board_version')) == version and
          reading.startswith(f'board: ADC raw {raw}, {mv} mV, version {version} ({"default" if version < 0 else "table"}), samples 2/2, err 0, cal 3 01f4 03e8 05dc 0000 0000'),
          reading)
    if version <= 2:
        spi = next(device for device in m.devices if isinstance(device, Spi))
        spi.read = lambda address, size: 0 if address in (PANEL_SPI + 8, PANEL_SPI + 0xc) else None
    if version == -1:
        m.factory(0x265, b'10,6')
    path = 'dual QSPI/gpio' if version == 0 else 'gpio' if version <= 2 else 'spi'
    levels = (127, 19, 19) if version == -1 else (127,)
    for attempt, level in enumerate(levels):
        before = len(m.log)
        check(m.call('display_brightness', level) == 0 and m.call('display_power', 1) == 0 and state(m) == ON,
              f'lens on: {m.messages[-3:]}')
        check(f'id 87 ({path}), max bus {bus}, level {level}' in m.messages[-1], m.messages[-1])
        check(not any(e[0] in ('R', 'W') and e[1] & ~0xfff == PANEL_SPI for e in m.log[before:]) if version <= 2
              else any(e[0] == 'W' and e[1] == PANEL_SPI + 8 for e in m.log[before:]), 'uses the selected ID port')
        if version == -1 and attempt == 0:
            m.call('input_probe_boost')
            check(sum(line.startswith('i2c2:') for line in m.messages) == 1 and status(m)[1] == EIO,
                  'dead bus 2 only affects the SC8315 after the display is on')
        check(m.call('display_power', 0) == 0 and supplies(m) == [], 'goes off')
    traffic = max_traffic(m)
    check({bus_address for bus_address, _ in traffic} == {'07000/70' if bus == 1 else '75000/70'}
          and traffic[0][1] == 'read 0c=00' and ever_enabled(m), f'qualified MAX77713 on the stock bus: {traffic}')
    for register in ('11', '12'):
        check(any(op.partition(' ')[2][:2] == register for _, op in traffic) == (version > 0),
              f'version {version} register {register}: {traffic}')
    if version == 0:
        frames = [e[2] for e in m.log if e[:2] == ('N', 'frame')]
        check(frames == ['280 rows of 540 eyes [0]', '280 rows of 540 eyes [1]'], f'dual QSPI frames: {frames}')
        check(any(e[:2] == ('W', PADS + 0x7c) and e[2] & 0xffffff == 0x222220 for e in m.log), 'right eye QSPI pinmux')
    balanced(m, f'version {version}')

for samples, fuses, raw, mv, version in (
    ((1250, 1250), (500, 1000, 2000), 1250, 1025, 0),
    ((1712, 2260), (0, 0, 0, 0, 0), 1986, 925, 0),
    ((1512, None), (0, 0, 0, 1600, 2100), 1512, 756, 0),
    ((105, 117), (500, 1000, 1500), 111, 17, 4),
    ((102, 108), (500, 1000, 1500), 105, 5, -1),
    ((None, None), (500, 1000, 1500), -1, -1, -1),
):
    m = job(f'BOARD_ID calibration and partial or missing samples {samples}', board=None)
    reading = board_adc(m, samples, fuses)
    check(signed(m.call('board_version')) == version and f'raw {raw}, {mv} mV, version {version}' in reading, reading)

m = job('BOARD_ID on PMU type 7 uses the 15-bit ADC mask', board=None)
m.pmu.values[0, 1] = 0x1050
reading = board_adc(m, (0x8000 | 13696, 18080), (0, 0, 0, 0, 0))
check(signed(m.call('board_version')) == 0 and 'raw 15888, 925 mV, version 0' in reading, reading)

for preferred in (1, 2):
    m = job(f'MAX77713 falls back from I2C {preferred}', board=-1 if preferred == 1 else 3)
    alternate = 3 - preferred
    m.devices[2].devices.pop(0x70)
    m.devices[alternate].devices[0x70] = m.pixel
    check(m.call('display_power', 1) == 0 and state(m) == ON and f'max bus {alternate} (fallback)' in m.messages[-1],
          f'fallback: {m.messages}')
    before, after = ('07000/70', '75000/70') if preferred == 1 else ('75000/70', '07000/70')
    traffic = max_traffic(m)
    check([op for bus, op in traffic if bus == before] == ['nobody'] * 6, f'only read probes on the failed bus: {traffic}')
    check([op for bus, op in traffic if bus == after and op.startswith('read 0c')] == ['read 0c=00', 'read 0c=01'],
          f'one alternate probe and one read-back: {traffic}')
    # A chip on bus 1 is on a board the stock reads as -1, and with -1 the stock leaves 0x11 and 0x12 alone (max77713_driver_init_once).
    check(not [op for bus, op in traffic if op.startswith(('read 11', 'read 12', 'write 11', 'write 12'))],
          f'0x11 and 0x12 untouched, as the stock for a board on bus 1 or of version -1: {traffic}')
    # The bus that answered is kept: the next start goes there at once, no probes on the failed bus.
    seen = len(traffic)
    check(m.call('display_power', 0) == 0 and m.call('display_power', 1) == 0 and state(m) == ON, f'second start: {m.messages[-3:]}')
    again = max_traffic(m)[seen:]
    check(again and not [op for bus, op in again if bus == before] and f'max bus {alternate}' in m.messages[-1],
          f'second start straight on bus {alternate}: {again} {m.messages[-1]}')


print('fuses')
for values, wanted in (((0x1234, 0x1234), (0, 0x1234)), ((0x12340000, 0x1234), (0, 0x1234)), ((0x1234, 0x1235), (EIO, 0)), ((0x9234, 0x1234), (EIO, 0))):
    m = Ours()
    watch_locks(m)
    m.devices.insert(0, Fuses(*values))
    m.put(STATUS, 0xffffffff)
    mutexes = []
    for name in ('io_lock', 'io_unlock'):
        m.hook(name, lambda machine, name=name, before=m.hooks[m.symbols[name] & ~1]: (mutexes.append((name, machine.r(0), len(m.devices[0].log))), before(machine))[1])
    result = signed(m.call('io_fuse', 0x32, STATUS)), m.word(STATUS) & 0xffff
    check(result == wanted, f'{values}: {result}')
    check(mutexes == [('io_lock', LOCK_FUSE, 0), ('io_unlock', LOCK_FUSE, 14)], f'{mutexes}')
    check(m.devices[0].log[-1] == 0, 'the controller is off afterwards')
    balanced(m, 'fuse')
m = Ours()
m.put(STATUS, 0xffffffff)
for word in (0x100, 0x10032, 0x80000000):
    check(signed(m.call('io_fuse', word, STATUS)) == EINVAL and m.word(STATUS) & 0xffff == 0 and not stores(m), f'word {word:x}')
for values, level in (((0x25, 0x25), 0x1bc - 5), ((5, 5), 0x1bc + 5), ((0xffff, 0xffff), 0x1bc - 31), ((5, 7), 0x1bc), ((0x8005, 5), 0x1bc)):
    m = Ours()
    m.devices.insert(0, Fuses(*values))
    m.call('input_start_hardware')
    check([m.pmu.values[0, register] & 0x1ff for register in (0x85, 0x86, 0x87)] == [level] * 3, f'sensor supply with fuse {values}')

for there in (True, False):
    m = job(f'the SC8315 {"answers" if there else "does not answer"}')
    watch_locks(m)
    if not there:
        del m.devices[2].devices[0x75]
    m.panel.inputs = [1 << 1, 0, 1 << 14]
    check(status(m)[1] < 0, 'nothing before the start')
    m.call('input_start_hardware')
    m.call('io_i2c2_start')
    check(m.call('display_power', 1) == 0, 'the pixel supply on the same bus works')
    m.call('input_probe_boost')
    check(status(m)[:2] == ((0, 9) if there else (1, EIO)), f'{status(m)}')
    traffic = [e[3] for e in m.log if e[:3] == ('N', 'i2c', '75000/75')]
    check(traffic == (['read 02=09'] if there else ['nobody']) and m.boost == {0: 0, 1: 0, 2: 9}, f'{traffic}')
    finish(m, True)
    balanced(m, 'boost')



def bus0(machine):
    """Levels of pins 4, 5, 0x51; function of pads 4 and 5; their pull-ups."""
    return ([machine.panel.pin(pin) for pin in (4, 5, 0x51)], machine.registers.get(PADS + 4) >> 16 & 0xff,
            machine.registers.get(PADS + 0x64) >> 4 & 3)


m = job('the crown sensor and I2C bus 0 at the start, as 1.0.7.22')
watch_locks(m)
sleeps = []
m.hook('io_sleep_ms', lambda machine: (sleeps.append((machine.r(0), list(machine.held), bus0(machine))), machine.delay(machine.r(0) * 1000))[1])
m.panel.inputs = [1 << 1, 0, 1 << 14]
check(m.call('input_start_hardware') == 0 and status(m)[0] == 0, 'starts')
check(sleeps[:2] == [(150, [LOCK_I2C0], ([0, 0, 0], 0x00, 0)), (150, [LOCK_I2C0], ([0, 0, 1], 0x00, 0))], f'during the reset: {sleeps[:2]}')
check(bus0(m) == ([0, 0, 1], 0x22, 3), f'afterwards: {bus0(m)}')
check(m.call('input_status', STATUS) is not None and m.word(STATUS) & 1, 'the crown sensor is found')
setup = [i for i, e in enumerate(m.log) if e[0] == 'W' and e[1] == 0x4000601c]
reset = max(i for i, e in enumerate(m.log) if e[0] == 'N' and e[1] == 'delay' and e[2] == 150000)
check(len(setup) == 1 and setup[0] > reset, 'bus 0 is set up once, after the reset')
balanced(m, 'start')
m = Ours()
m.panel.inputs = [1 << 1, 0, 1 << 14]
check(m.call('io_i2c_read', 0, 0x48, 0x3e, STATUS, 1, 0) == 0, 'bus 0 in use before the start')
m.log.clear()
m.call('input_start_hardware')
setup = [i for i, e in enumerate(m.log) if e[0] == 'W' and e[1] == 0x4000601c]
check(len(setup) == 1 and setup[0] > max(i for i, e in enumerate(m.log) if e[0] == 'N' and e[1] == 'delay' and e[2] == 150000),
      'and set up again after the reset')

for stuck in (False, True):
    m = job(f'before switching off{", every lock held by somebody else for ever" if stuck else ""}')
    watch_locks(m)
    m.panel.inputs = [1 << 1, 0, 1 << 14]
    m.call('input_start_hardware')
    check(m.pmu.values[0, 8] & 0x3f00 == 0x3e00, 'the sensor supply is on before')
    for name in ('pmu', 'pads') if stuck else ():
        m.locks.take(name)
    m.held.append('interrupts')                                         # as power_off() calls it
    start, before = m.us, len(m.log)
    error = signed(m.call('input_power_off'))
    m.held.remove('interrupts')
    check(error == (EAGAIN if stuck else 0), f'returns {error}')
    check(bus0(m) == ([0, 0, 1], 0x00, 0), f'bus 0 low: {bus0(m)}')
    check(stuck or m.pmu.values[0, 8] & 0x3f00 == 0x2500, f'the sensor supply is off: {m.pmu.values[0, 8]:04x}')
    check(m.us - start < 40000, f'ends after {(m.us - start) / 1000:.0f} ms')
    check(not m.locks.stolen, 'gives back nothing it does not hold')
    balanced(m, 'switching off')

print('the input thread sleeps until something is due')
passes, levels, sleeps = thread()
quick = thread(5)[1]
print(f'  {len(passes)} passes in a second without a change; sleeps {min(sleeps)} to {max(sleeps)} ms; the light goes out at 3000 ms: '
      f'first step at {next(t for t, v in levels if t > 3000):.0f} ms, last at {levels[-1][0]:.0f} ms, level {levels[-1][1]}')
check(1 <= min(sleeps) and max(sleeps) <= 1000, f'sleeps from {min(sleeps)} to {max(sleeps)} ms')
check(len(passes) <= 6, f'{len(passes)} passes in a second')
check([v for t, v in levels] == [v for t, v in quick], 'the same levels as a thread that runs every 5 ms')
check(levels[-1][0] - quick[-1][0] < 400, f'done {levels[-1][0] - quick[-1][0]:.0f} ms after it')

m = job('every value a caller can give')
check(m.call('display_power', 1) == 0, 'starts')
before = len(m.log)
for level in (0, 1, 128, 255, 256, 1000, 0xffffffff):
    m.call('display_brightness', level)
for row in (0, 30, 60, 61, 0xffffffff):
    m.call('display_set_row', row)
    if m.lcdc.done:
        m.frame_interrupt()
for arguments in ((270, 0, 221), (270, 219, 2), (270, 0xffffffff, 2), (100, 0, 220), (270, 0, 0), (270, 219, 1)):
    result = m.call('display_present', 0x18100000, *arguments)
    check((result == 0) == (arguments == (270, 219, 1)), f'present{arguments}')
written = {e[2][3:5] for e in m.log[before:] if e[0] == 'N' and e[1] == 'qspi' and e[2].startswith('18 ')}
windows = {e[2][12:] for e in m.log[before:] if e[0] == 'N' and e[1] == 'qspi' and e[2].startswith('02 ')}
check(written <= {'3e'}, f'panel registers written: {written}')
check(all(int(w[:5].replace(' ', ''), 16) <= int(w[6:11].replace(' ', ''), 16) < 280 for w in windows), f'row windows: {windows}')

bth_elf = os.environ.get('BSP_BTH_ELF')
if bth_elf:
    for fitted_bus in (0, 1):
        m = job(f'BTH owns bus 1, crown and light fitted on bus {fitted_bus}', elf=bth_elf, board=None)
        if fitted_bus == 1:
            m.devices[1].devices.update(m.devices[0].devices)
            m.devices[0].devices.clear()
        ready = lambda: m.call('board_ready_for_bth') == 1
        check(not ready(), 'radio start has not returned')
        m.hook('bt_start_returned', lambda _: 1)
        check(not ready(), 'BOARD_ID has not been read')
        m.locks.take('pmu', 50000)
        m.call('board_version_init')
        check(m.call('board_version_read') == 0, 'an unreadable BOARD_ID leaves readiness false')
        m.locks.others.clear()
        board_adc(m, (260, 260))
        check(not ready(), 'input probes are still pending after the BOARD_ID read')

        m.registers[PADS + 0x18] = 0x65000000
        start = len(m.log)
        m.call('input_start_hardware')
        status(m)
        seen = m.log[start:]
        devices = {e[2] for e in seen if e[:2] == ('N', 'i2c')}
        check(devices == {'06000/74', '06000/48'}, f'crown and light probed only on bus 0: {devices}')
        check(m.bytes(STATUS, 2) == bytes((not fitted_bus, not fitted_bus)), 'parts on bus 1 are reported missing')
        check(not any(e[0] in ('R', 'W') and e[1] & ~0xfff == 0x40007000 for e in seen), 'no bus 1 controller access')
        check(m.registers[PADS + 0x18] >> 24 == 0x65, 'bus 1 pad mux unchanged')
        check('i2c: bus 1 belongs to BTH' not in m.messages, 'probes did not request the reserved bus')
        check(ready(), 'finished probes count even when neither sensor responds')
        m.hook('bt_start_returned', lambda _: 0)
        check(not ready(), 'all other conditions hold, radio is pending')
        m.hook('bt_start_returned', lambda _: 1)
        m.hook('audio_capture_open', lambda _: 1)
        check(not ready(), 'a capture is open')
        m.hook('audio_capture_open', lambda _: 0)
        check(m.call('motion_started') == 0 and ready(), 'AP motion remains stopped')
        m.hook('motion_started', lambda _: 1)
        check(not ready(), 'an active AP motion driver would prevent readiness')

    m = job('BTH bus 1 rejects all transfers and AP pad mux requests', elf=bth_elf)
    m.put(STATUS + 4, *([0xffffffff] * 3))
    for name, args in (
        ('io_i2c_read', (1, 0x48, 0x3e, STATUS, 1, 0)),
        ('io_i2c_write', (1, 0x48, 0x3e, 0)),
        ('io_i2c_send', (1, 0x48, 0x3e, STATUS, 1)),
        ('io_i2c_send', (1, 0x48, 0x3e, STATUS, 0)),
        ('io_i2c_byte', (1, 0x48, 0x3e, STATUS, 0, STATUS + 4)),
    ):
        check(signed(m.call(name, *args)) == -1, f'{name}: -EPERM')
    for pin in (0x2e, 0x2f):
        m.call('io_pad', pin, 2, 1)
    check(not m.log and m.messages == ['i2c: bus 1 belongs to BTH'], 'no register access and one refusal logged')
    check(m.bytes(STATUS + 4, 12) == bytes(12), 'byte transfer reports an empty fault snapshot')
    for up, event in ((1, (8, 1)), (0, (9, 0))):
        m.call('input_head_event', up)
        check(m.call('input_read', STATUS, 0) == 0 and m.bytes(STATUS, 2) == bytes(event),
              f'head event ({event}) reached the input queue')

    m.locks.take('pads')
    for pin in (4, 5):
        m.call('io_pad', pin, 2, 1)
    m.us += 10000000
    m.call('io_pad', 4, 3, 1)
    misses = [line for line in m.messages if line.startswith('input: pad lock missed after ')]
    check(misses == ['input: pad lock missed after 83 ticks'] * 2 and status(m)[2] == 3, f'pad lock misses: {misses}')
    check(not m.locks.stolen and m.registers[PADS + 4] >> 16 & 0xff == 0x23, 'pad updates still go through after a lock miss')

    def neck(m):
        result = m.call('board_neck_calibration', STATUS)
        return result & 0xff, [round(v, 4) for v in struct.unpack('<6f', m.bytes(STATUS, 24))]

    m = job('BTH neck calibration as the stock sends it (command 0x20)', elf=bth_elf)
    check(neck(m) == (0, [101, -65, -65, 0, 0, 0]), f'no factory data: defaults and zero bias, {neck(m)}')
    m.factory(0x81, b'100.5,-60,-70')
    m.factory(0xc1, b'0.12,-0.3,1')
    check(neck(m) == (1, [100.5, -60, -70, 0.12, -0.3, 1]), f'factory angles and bias, {neck(m)}')
    m.factory(0x81, b'120,-65,-65')
    m.factory(0xc1, b'1,2,3,4')
    check(neck(m) == (0, [101, -65, -65, 1, 2, 3]), f'an angle 19 off: all three defaults, the bias kept, {neck(m)}')
    m.factory(0x81, b'101,-65')
    m.factory(0xc1, b'1,2')
    check(neck(m) == (0, [101, -65, -65, 0, 0, 0]), f'two numbers are not enough, {neck(m)}')

    m = job('BTH stopped: the pad lock is put right', elf=bth_elf)
    m.call('board_bth_stopped')
    check(m.messages[-1:] == ['board: BTH stopped, pad lock free'] and not m.locks.stolen and 'pads' not in m.locks.ours,
          'a free lock is taken and given back at once')
    m.locks.take('pads')
    m.call('board_bth_stopped')
    check(m.messages[-1:] == ['board: BTH stopped holding the pad lock: given back'] and m.locks.stolen == ['pads'],
          'a lock the stopped core left taken is given back')
    before = len(m.messages)
    m.call('io_pad', 4, 3, 1)
    check(not any(line.startswith('input: pad lock missed') for line in m.messages[before:]) and 'pads' not in m.locks.ours,
          'the next pad change takes the lock at once and gives it back')

print(f'{"FAIL" if failures else "PASS"}: {checks} checks, {failures} failed')
sys.exit(bool(failures))
