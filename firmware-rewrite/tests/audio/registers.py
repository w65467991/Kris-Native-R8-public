"""Switching the microphones on and off: our audio.c against the stock 1.0.4.12, on the same models.

The stock side is what the stock does on this processor for a recording: the microphone supply and the analog parts at
boot (pmu_codec_mic_bias_set_volt, the two writes of pmu_open behind it, the crystal buffers, analog_open), then smf_device_start_intcodec with the
five microphones of its stream 0x1c, then smf_device_stop_intcodec. The audio DSP and the Bluetooth host processor, which
fetch the samples in the stock, are not part of it.

Compared, for several values that untouched registers read as:
  state     every register of the codec, of the power chip and analog parts, and the pads: after the start, after the stop
  order     our writes are writes of the stock, in its order, with at least its waits between them. Ours begins every start with the
            end of the stock's own close (reset set, clocks off, power domain off, crystal off): the stock's open only releases the
            reset that its close before has set, and our first start may find the codec as another firmware left it. So the
            stock's side of a start is: boot, end of its stop, start. Both states are tried, codec without power and left on
  switches  clocks, resets, power domain: the same writes, and none of the stock's is missing
  dma       the stock's own DMA driver against ours, for the same transfer
  faults    hardware that does not answer: the right error, in bounded time, everything off again, and the next start works
  metal     the power chip as on the owner's glasses: register 0 reads 0x18f0 (image 201, direct read, 2026-12-10). The stock's derived
            "metal version 1" (read_hw_metal_id 0x101912c0, what 108 reported) is this same chip, not a register 0x18f1. The stock's code
            asks for the derived value (pmu_get_metal_id 0x10192778) and branches on it only on the PLL path; its side with the derived
            value 0 gives the same writes: of the functions that ask for it, this chip (type 6) runs none on the way to a recording from the crystal

Passing says that our code writes what the stock writes. It says nothing about the chip: the registers are a table here that
keeps what was written. usage: registers.py OURS.ELF"""
import struct
import sys

from unicorn import UC_HOOK_MEM_READ

from harness import Ours, Pmu, Stock, instructions

FILLS = 0, 0xffffffff, 0xa5c3f019, 0x5a3c0fe6
CODEC, FILTER = 0x50300000, range(0x50304000, 0x50304000 + 4 * 216)
PMU_TYPE, PMU_METAL = 0x2010731a, 0x20107319
METAL = 0                               # bits 0..3 of the power chip's register 0 on the owner's glasses: 0x18f0 (image 201 read it)
DERIVED = 1                             # read_hw_metal_id's value there: bits 0..3, or with 0 there a value from the fuses; 108 reported 1
BOTH, AROUND = 3, 1
DMA = 0x401a0000
DOMAIN = 0x4008506c                     # power of the codec
failures = 0


def check(name, good, detail=''):
    global failures
    if not good:
        failures += 1
        print(f'  FAIL {name} {detail}')
    return good


class Analog(Pmu):
    """Power chip and analog parts with their pages: slave << 12 | page << 10 | register."""

    def __init__(self, machine):
        super().__init__(machine.registers.fill & 0xffff)
        self.machine, self.page = machine, {}
        self.values = {0x7000: 0x1700, 0: 0x18f0 | METAL, 1: 0x0650}
        self.fixed = {0, 1, 0x7000}

    def read(self, address, size):
        return 1 if address == 0x40080108 else super().read(address, size)

    def write(self, address, value, size):
        if address == 0x40080108:
            return True
        if address != 0x4000a008:
            return super().write(address, value, size)
        slave, register, data = self.control.get(4, 0) >> 7 & 15, value >> 18 & 0x3ff, value >> 2 & 0xffff
        self.answer = 0
        if value & 1 << 28:
            self.answer = self.values.get(slave << 12 | self.page.get(slave, 0) << 10 | register, self.fill) << 2
        elif register == 0 and data & 0xffcf == 0xa000:
            self.page[slave] = data >> 4 & 3
        else:
            where = slave << 12 | self.page.get(slave, 0) << 10 | register
            if where not in self.fixed:
                self.values[where] = data
            self.machine.note('analog', where, data)
        return True


class Dma0:
    """Moves the destination of a running channel by 160,000 bytes a second, times `paces`: of the first, the second ... start, the last
    one for all that follow."""

    def __init__(self, machine):
        self.machine, self.began, self.dead, self.paces, self.starts = machine, {}, False, [1], 0

    def running(self, channel):
        return self.machine.registers.get(DMA + 0x110 + 0x20 * channel) & 1 and channel in self.began

    def read(self, address, size):
        if address == DMA + 0x1c:
            return 0
        channel = (address - DMA - 0x104) // 0x20
        if 0 <= channel < 8 and address == DMA + 0x104 + 0x20 * channel and self.running(channel) and not self.dead:
            base = self.machine.registers.get(address)
            pace = self.paces[min(self.starts, len(self.paces)) - 1]
            return base + int((self.machine.us - self.began[channel]) * 0.16 * pace) // 2 * 2 % 25600
        if 0 <= channel < 8 and address == DMA + 0x110 + 0x20 * channel:
            return self.machine.registers.get(address) & ~0x20000
        return None

    def write(self, address, value, size):
        channel = (address - DMA - 0x110) // 0x20
        if 0 <= channel < 8 and address == DMA + 0x110 + 0x20 * channel and value & 1 and not self.machine.registers.get(address) & 1:
            self.began[channel] = self.machine.us
            self.starts += 1
        return False


def prepare(machine):
    # The bus fault marks, which are cleared by writing ones, for audio.c's answers(). machine.silent: blocks without power.
    machine.silent, machine.refused = [], False
    plain = machine.read

    def read(address, size):
        machine.refused = any(address in block for block in machine.silent)
        return plain(address, size)
    machine.read = read

    def fault_status(uc, access, address, size, value, data):
        machine.put(0xe000ed28, 0x8200 if machine.refused else 0)
    machine.uc.hook_add(UC_HOOK_MEM_READ, fault_status, begin=0xe000ed28, end=0xe000ed2b)
    machine.analog = Analog(machine)
    machine.dma = Dma0(machine)
    machine.devices = [machine.analog if d is machine.pmu else d for d in machine.devices] + [machine.dma]
    for domain in (0x40085044, DOMAIN):                 # power domains start switched off
        machine.registers[domain] = 0xcafe03ff
    machine.registers[DMA + 0x30] = 0                   # no channel taken
    for register in (0x80, 0x780, 0x7a4):               # converters off, as after the power domain came on
        machine.registers[CODEC + register] = 0
    return machine


def writes(log):
    """('analog' or 'bus', address, value) in order."""
    out = []
    for entry in log:
        if entry[0] == 'W' and entry[1] & ~0xfff != 0x4000a000 and entry[1] not in (0x400000c8, 0x40080108, 0x40080100):
            out.append(('bus', entry[1], entry[2]))
        elif entry[0] == 'N' and entry[1] == 'analog':
            out.append(('analog', entry[2], entry[3]))
        elif entry[0] == 'N' and entry[1] == 'delay':
            out.append(('wait', round(entry[2]), 0))
    return out


def stock_run(fill, derived=None):
    m = prepare(Stock(fill, pmu=True))
    m.call('hal_analogif_open')
    m.log = []
    m.analog.values[0] = 0x18f0 | METAL
    m.uc.mem_write(PMU_TYPE, b'\6')
    m.uc.mem_write(PMU_METAL, bytes([DERIVED if derived is None else derived]))     # as read_hw_metal_id 0x101912c0 leaves it
    m.hook('smf_ics_sync_ready', lambda m: 1)           # the Bluetooth host processor says it is ready
    for name in ('__dbgPrintfs', 'hal_trace_printf', 'dbgErrProcess'):
        m.hook(name, lambda m: 0)
    m.call('pmu_codec_mic_bias_set_volt', 0x07ffffff, 2200)
    for where in (0x3b, 0x3c):                          # pmu_open 0x10193ac6 .. ac, too large to run here
        value = m.analog.values.get(where, m.analog.fill) & ~0x0c00 | 0x1400
        m.analog.values[where] = value
        m.note('analog', where, value)
    m.call('pmu_usbpll_codec_clock_buf_config', 1)      # in the stock's boot: usbpll_init -> hal_psc_usbpll_enable
    m.call('analog_open')
    boot, m.log = m.log, []
    m.call('_GLOBAL__sub_I__ZN3smf16smf_device_startENS_13MediaDevice_eEPNS_16MediaDeviceCfg_tE')
    configuration = 0x2f700000
    m.uc.mem_write(configuration, struct.pack('<IBBHI', 16000, 16, 5, 0, 0x3d000))
    m.log = []
    m.call(0x1054e594, 0, configuration)
    start, m.log = m.log, []
    state = dict(m.registers), dict(m.analog.values)
    m.call(0x1054e4b4, 0)
    return boot, start, state, m.log, (dict(m.registers), dict(m.analog.values))


def ours_run(fill, elf, left_on):
    m = prepare(Ours(fill, elf))
    if left_on:
        m.registers[DOMAIN] = 0xcafe02f0
    result = m.call('audio_start', BOTH, AROUND)
    check('start', result == 0, f'{result:#x} {m.messages}')
    start, m.log = m.log, []
    state = dict(m.registers), dict(m.analog.values)
    m.call('audio_stop')
    return start, state, m.log, (dict(m.registers), dict(m.analog.values))


def state(registers):
    """What a run left in the codec, behind the analog bus and in the pads, as one table."""
    bus, analog = registers
    out = {f'codec {a - CODEC:x}': v for a, v in bus.items() if a >> 20 == CODEC >> 20 and a not in FILTER}
    out.update({f'pads {a:x}': v for a, v in bus.items() if a >> 12 == 0x40086})
    for a, v in analog.items():
        if a not in (0x46, 0x74) and a not in VOLTAGE:
            out[f'analog {a:x}'] = v
        elif a == 0x74:
            out['analog 74'] = v & 0xff00
    return out


# Registers of the core voltage. The stock sets it again, to the same value, at every start and stop (pmu_rs_adc_freq_config);
# a driver for microphones keeps its hands off it. 0x74 bits 0..7 belong to it, the bits above to the microphone supply.
VOLTAGE = 0x0d, 0x46, 0x72, 0x115
# What only ours writes: the set-up of the internal bus by input.c (first use in this program), the block of the Bluetooth
# host processor, which the stock has switched on at boot, and the request line lent to the codec.
OURS = {0x40000010, 0x40000008, 0x40000048, 0x40000040, 0x400000a8, 0x40085044, 0x40080004, 0x40000270}
BLOCK = {(0x400800a0, 0x11000), (0x400800cc, 0x100)}


def is_switch(write):
    kind, address, value = write
    return (kind == 'bus' and address >> 20 not in (CODEC >> 20, DMA >> 20) and address >> 12 != 0x40086 and address not in OURS
            and not 0x50041000 <= address <= 0x50053000 and (address, value) not in BLOCK)


def is_setting(write):
    return write[0] == 'analog' or write[0] == 'bus' and write[1] >> 20 == CODEC >> 20 and write[1] not in FILTER


def settings(log, without=()):
    """Writes to codec, analog parts and switches as (register, value, time since the one before). Of several writes to the
    same register in a row the last one counts: the stock sets the fields of a register one by one, ours at once."""
    out, waited = [], 0
    for write in writes(log):
        if write[0] == 'wait':
            waited += write[1]
        elif (is_setting(write) or is_switch(write)) and write[1] not in without:
            if out and out[-1][0] == write[:2] and not waited:
                out[-1] = (write[:2], write[2], out[-1][2])
            else:
                out.append((write[:2], write[2], waited))
            waited = 0
    return out


def changed(log, known, fill):
    """Registers that get another value than they had, for strobes too."""
    out, known = set(), dict(known)
    for kind, address, value in writes(log):
        if is_setting((kind, address, value)):
            untouched = fill & 0xffff if kind == 'analog' else fill
            if known.get((kind, address), untouched) != value:
                out.add(address)
            known[kind, address] = value
    return out


def order(stock, ours, elsewhere):
    """Our steps that are not among the stock's behind the step before; and waits that are shorter than the stock's.
    `elsewhere`: registers that the stock sets at another moment."""
    stock, ours, at, before, strange, short = settings(stock), settings(ours, elsewhere), 0, (-2, -2), [], []
    for i, step in enumerate(ours):
        found = next((j for j in range(at, len(stock)) if stock[j][:2] == step[:2]), None)
        if found is None:
            strange.append(f'{step[0][1]:x}={step[1]:x}')
            continue
        # Only between steps that follow each other in both: other waits of the stock belong to steps ours leaves out.
        if before == (i - 1, found - 1) and stock[found][2] > step[2] + 1:
            short.append(f'{step[0][1]:x}: {step[2]} us, stock {stock[found][2]}')
        at, before = found + 1, (i, found)
    return strange, short, len(ours), len(stock)


# Who starts or selects a PLL writes one of these: hal_cmu_axi_pll_enable, _audio_select_pll, _sys_select_pll, _sys_set_freq,
# hal_psc_usbpll_enable (the second one, whose analog part is slave 6), the switches of the codec's block, analog_aud_pll_clk_enable.
PLLS = {('bus', a) for a in (0x400000e4, 0x400000e8, 0x4000010c, 0x40000070, 0x40000060, 0x40000064, 0x4008517c, 0x50000060, 0x50000064)} | {('analog', 0x101b)}


def end_of_close(stop, left_on):
    """The stock's stop from its first switch on. A codec without power: ours leaves the steps of the power domain out, they are done."""
    first = next(i for i, entry in enumerate(stop) if any(is_switch(x) for x in writes([entry])))
    return [x for x in stop[first:] if left_on or x[0] != 'W' or x[1] != DOMAIN]


def compare(elf):
    for fill in FILLS:
        stock = stock_run(fill)
        if not fill:
            other = stock_run(fill, 1 - DERIVED)
            same = [writes(a) == writes(b) for a, b in zip(stock[:2] + stock[3:4], other[:2] + other[3:4])]
            check('the stock writes the same with derived metal 0 and 1', all(same), same)
            print(f'metal: register 0 = {0x18f0 | METAL:#x}; the stock\'s boot, start and stop write the same with derived metal {DERIVED} and {1 - DERIVED}' if all(same) else '')
        for left_on in (False, True):
            compare_with(stock, fill, elf, left_on)


def compare_with(stock, fill, elf, left_on):
    boot, start, running, stop, stopped = stock
    our_start, our_running, our_stop, our_stopped = ours_run(fill, elf, left_on)
    tail = end_of_close(stop, left_on)
    for name, a, b in (('running', running, our_running), ('stopped', stopped, our_stopped)):
        a, b = state(a), state(b)

        def untouched(key):
            return fill & (0xff00 if key == 'analog 74' else 0xffff if key[0] == 'a' else 0xffffffff)
        wrong = {k for k in a.keys() | b.keys() if a.get(k, untouched(k)) != b.get(k, untouched(k))}
        check(f'state {name}, others read {fill:#x}', not wrong, ', '.join(
            f'{k}: stock {a.get(k, untouched(k)):x} ours {b.get(k, untouched(k)):x}' for k in sorted(wrong)))
        if not fill:
            print(f'state {name}: {len(a.keys() | b.keys())} registers as after the stock\'s')
    known = {('bus', a): v for a, v in running[0].items()}
    known.update({('analog', a): v for a, v in running[1].items()})
    for name, a, whole, b, before in (('start', boot + start, boot + tail + start, our_start, {}), ('stop', stop, stop, our_stop, known)):
        strange, short, mine, theirs = order(whole, b, ELSEWHERE[name])
        left = changed(a, before, fill) - changed(b, before, fill) - set(VOLTAGE) - {0x74}
        check(f'{name} order, others read {fill:#x}', not strange, 'not the stock\'s: ' + ' '.join(strange))
        check(f'{name} complete, others read {fill:#x}', not left, 'never written by ours: ' + ' '.join(f'{x:x}' for x in sorted(left)))
        check(f'{name} waits, others read {fill:#x}', not short, '; '.join(short))
        if not fill:
            print(f'{name}: {mine} steps, all of them among the stock\'s {theirs}, in its order')
        plls = [f'{address:x}' for kind, address, value in writes(b) if (kind, address) in PLLS or kind == 'analog' and address >> 12 == 6]
        check(f'{name} no PLL, others read {fill:#x}', not plls, 'written: ' + ' '.join(plls))
        switches = [[x for x in writes(log) if is_switch(x)] for log in (whole, b)]
        check(f'{name} switches, others read {fill:#x}, codec {"left on" if left_on else "off"}', switches[0] == switches[1])
        if name == 'start' and not fill:
            print(f'start, codec {"left on" if left_on else "off"} before: first ' + ' '.join(
                f'{address:x}={value:x}' for _, address, value in switches[1][:len([x for x in writes(tail) if is_switch(x)])]))


# start: the stock sets the converter up twice, at boot too, and one register passes through another value the first time.
# stop: resting values of the loudspeaker side, which the stock writes last; and the clock of the codec's own clock part, which
# the stock stops after the power is gone.
ELSEWHERE = {'start': {0x3158}, 'stop': {0x100a, 0x1025, 0x1022, 0x1005, 0x50300760}}


def dma(elf):
    """Line 8 of the stock is the second UART's receiver (25). Burst sizes: DmaCtrl.cpp of the Bluetooth host processor."""
    stock, ours = prepare(Stock(0)), prepare(Ours(0, elf))
    ours.call('audio_start', BOTH, AROUND)
    ring, chain = ours.symbols['ring'], ours.symbols['chain']
    log = [(x[1], x[2]) for x in ours.log if x[0] == 'W' and x[1] >> 12 == DMA >> 12]
    configuration, descriptor = 0x2f700000, 0x20200000
    stock.call('hal_dma_open')
    stock.log = []
    channel = stock.call('hal_dma_get_chan', 25, 1)
    for i in range(16):
        stock.uc.mem_write(configuration, struct.pack('<BBHBBBBBBBBIIII', channel, 0x10, 800, 1, 1, 0, 1, 2, 25, 0, 0, 0, ring + 1600 * i, 0, 0))
        stock.call('hal_dma_init_desc', descriptor + 16 * i, configuration, chain + 16 * ((i + 1) % 16), 0)
        mine, theirs = (struct.unpack('<4I', m.bytes(base + 16 * i, 16)) for m, base in ((ours, chain), (stock, descriptor)))
        check(f'descriptor {i}', mine[1:] == theirs[1:] and mine[0] == CODEC + 0x1c, f'{mine} {theirs}')
    stock.call('hal_dma_sg_start', descriptor, configuration)
    theirs = [(x[1], CODEC + 0x1c if x[1] & 0x11f == 0x100 and x[1] & 0xfff >= 0x100 else x[2]) for x in stock.log if x[0] == 'W' and x[1] >> 12 == DMA >> 12]
    final = [dict(x for x in log), dict(theirs)]
    final[1][DMA + 0x30] |= 9                           # hal_dma_open, before the log
    different = {a for a in final[0].keys() | final[1].keys() if final[0].get(a) != final[1].get(a)}
    check('dma registers', not different, ', '.join(f'{a:x}: {final[0].get(a)} {final[1].get(a)}' for a in sorted(different)))
    print(f'dma: 16 descriptors and {len(final[0])} registers of channel {channel} as the stock\'s driver writes them')


def off(machine, name):
    analog, bus = machine.analog.values, machine.registers
    check(f'{name}: supply off', not analog.get(0x3b, 0) & 0x2000 and not analog.get(0x39, 0) & 0x0800)
    check(f'{name}: crystal off', not analog.get(0x1006, 0) & 0x0140)
    check(f'{name}: codec without power', bus[0x4008506c] & 0x3ff == 0x3ff, f'{bus[0x4008506c]:x}')
    check(f'{name}: pads are inputs', not bus.get(0x40086024) & 0xffffff00, f'{bus.get(0x40086024):x}')
    check(f'{name}: dma free', not bus.get(DMA + 0x30) & 0xff000 & ~machine.taken and not any(bus.get(DMA + 0x110 + 0x20 * i) & 1 for i in range(8)))
    check(f'{name}: request line given back', bus.get(0x40000270) >> 18 & 0x3f == machine.line)


def faults(elf):
    def machine():
        m = prepare(Ours(0, elf))
        m.taken, m.line = 0, 27
        m.registers[0x40000270] = 27 << 18
        return m

    def status(m):
        address = 0x2f700000
        m.call('audio_status', address)
        return m.bytes(address + 1, 1)[0]               # enums are bytes here

    def starts_after(m, name):
        result = m.call('audio_start', BOTH, AROUND)
        check(f'{name}: the next start works', result == 0, f'{result:#x} error {status(m)}')
        m.call('audio_stop')
        off(m, name + ', stopped')

    def failing(name, error, broken, repaired):
        m = machine()
        broken(m)
        before = m.us
        result = m.call('audio_start', BOTH, AROUND)
        took = (m.us - before) / 1000
        check(name, result == 0xfffffffb and status(m) == error, f'{result:#x} error {status(m)}, expected {error}')
        check(f'{name}: in time', took < 1000, f'{took} ms')
        times.append(f'{name} {took:.0f} ms')
        if error > 2:
            off(m, name)
        repaired(m)
        starts_after(m, name)

    class Fixed:
        """Registers that always read the same."""

        def __init__(self, values):
            self.values = values

        def read(self, address, size):
            return self.values.get(address)

        def write(self, address, value, size):
            return address in self.values

    def device(values):
        fixed = Fixed(values)
        return (lambda m: m.devices.insert(0, fixed)), (lambda m: m.devices.remove(fixed))

    class Forgets:
        def read(self, address, size):
            return 0 if address >> 20 == CODEC >> 20 else None

        def write(self, address, value, size):
            return address >> 20 == CODEC >> 20

    def silent(block):
        return (lambda m: m.silent.append(block)), (lambda m: m.silent.clear())

    def taken(m):
        m.taken = 0xff000
        m.registers[DMA + 0x30] = 0xff000

    def given(m):
        m.taken = 0
        m.registers[DMA + 0x30] = 0

    def dead(value):
        return lambda m: setattr(m.dma, 'dead', value)

    def identity(value):
        return lambda m: m.analog.values.__setitem__(0, value)
    times = []
    forgets = Forgets()
    failing('the internal bus never answers', 1, *device({0x4000a00c: 3}))
    failing('the internal bus stays locked', 1, *device({0x400000c8: 0}))
    failing('the radio part of the bus stays locked', 1, *device({0x40080108: 0}))
    failing('another power chip', 2, identity(0x1850), identity(0x18f0 | METAL))
    failing('the block of the codec has no power', 3, *silent(range(0x50000000, 0x60000000)))
    failing('the codec has no power', 4, *silent(range(CODEC, CODEC + 0x100000)))
    failing('the codec forgets', 4, lambda m: m.devices.insert(0, forgets), lambda m: m.devices.remove(forgets))
    failing('no free dma channel', 5, taken, given)
    failing('no sample comes', 6, dead(True), dead(False))

    buffer = 0x2f701000
    for name, paces, fails in (('a sixth of the samples, once', [1 / 6, 1], False), ('a sixth of the samples', [1 / 6], True),
                               ('twice the samples, once', [2, 1], False), ('twice the samples', [2], True)):
        m = machine()
        m.dma.paces = paces
        check(f'{name}: start', m.call('audio_start', BOTH, AROUND) == 0)
        before, result, first = m.us, 0, None
        while result in (0, 0xffffff92) and m.us - before < 2.6e6:
            result = m.call('audio_read', buffer, 20)
            first = first or m.dma.starts == 2 and m.us - before
        check(f'{name}: started again after a second', m.dma.starts == 2 and 1e6 <= first < 1.1e6, f'{m.dma.starts} starts, {first}')
        if fails:
            took = (m.us - before) / 1000
            check(name, result == 0xfffffffb and status(m) == 8 and took < 2300, f'{result:#x} error {status(m)} after {took} ms')
            times.append(f'{name} {took:.0f} ms')
            off(m, name)
            m.dma.paces = [1]
            starts_after(m, name)
        else:
            check(name, result in (0, 0xffffff92) and status(m) == 0, f'{result:#x} error {status(m)}')
            m.call('audio_stop')
            off(m, name + ', stopped')

    m = machine()
    check('start', m.call('audio_start', BOTH, AROUND) == 0)
    check('a second start', m.call('audio_start', BOTH, AROUND) == 0xfffffff0)
    got = [m.call('audio_read', buffer, 20) for _ in range(30)]
    check('reads', got.count(0) >= 25 and set(got) <= {0, 0xffffff92}, got)
    m.dma.read = lambda address, size, position=m.dma.read(DMA + 0x1a4, 4): position if address == DMA + 0x1a4 else Dma0.read(m.dma, address, size)
    before = m.us
    while (result := m.call('audio_read', buffer, 20)) in (0, 0xffffff92):
        pass
    took = (m.us - before) / 1000
    check('samples stop', result == 0xfffffffb and status(m) == 7 and took < 400, f'{result:#x} error {status(m)} after {took} ms')
    times.append(f'samples stop {took:.0f} ms')
    off(m, 'samples stop')
    check('read after it', m.call('audio_read', buffer, 20) == 0xffffffe0)
    m.call('audio_stop')
    print('faults, time until they were noticed and everything was off again (calls that wait count as they ask, instructions as 0): '
          + ', '.join(times))


def pll():
    """Neither the stock's capture nor ours uses the audio PLL. But the stock calculates its word with a 64-bit shift, and by hand it is easy:
    so this shows that the machine here runs the stock's code rightly."""
    for hz, factor in ((24576000, 16), (22579200, 16), (24000000, 1)):
        m = prepare(Stock(0, pmu=True))
        m.call('hal_analogif_open')
        m.call('analog_aud_freq_pll_config', hz, factor)
        word, wanted = m.analog.values.get(0x2c6f, 0) << 16 | m.analog.values.get(0x2c6e, 0), ((hz * factor << 25) + 12000000) // 24000000
        check(f'word of the PLL for {hz} x {factor}', word == wanted, f'{word:#x}, by hand {wanted:#x}')


if __name__ == '__main__':
    compare(sys.argv[1])
    pll()
    dma(sys.argv[1])
    faults(sys.argv[1])
    instructions()
    print('FAILED' if failures else 'registers: all passed')
    sys.exit(bool(failures))
