"""Our pure logic on the Mac against the stock's own functions, with the same inputs: factory strings, luminance tables,
wheel steps, lux, light scenes and the two filters of the automatic brightness, the brightness tables."""
import argparse
import ctypes
import random
import struct
import sys

from harness import Image, SCRATCH, STOP, STOCK_7_22, Stock, Stock722, instructions
from wheel_logic import Wheel, driver, samples

IN, OUT, DATA = SCRATCH, SCRATCH + 0x100, SCRATCH + 0x200
failures = 0


def report(title, count, wrong, more=''):
    global failures
    failures += bool(wrong)
    print(f'{title}: {count} inputs, {len(wrong)} differ{more}')
    for line in wrong[:5]:
        print('  ', *line)


def number(name, *arguments):
    return ctypes.c_int(name(*arguments)).value


class Auto(ctypes.Structure):
    _fields_ = [(n, ctypes.c_bool) for n in ('manual', 'have_scene', 'pending')] + [(n, ctypes.c_uint8) for n in (
        'manual_index', 'index', 'scene', 'next_scene', 'filtered', 'candidate', 'same')] + [('pending_ms', ctypes.c_uint32)]


def geometry(ours, stock):
    def run(convergence, distance, rows):
        g = (ctypes.c_uint8 * 6)()
        ours.display_geometry(g, convergence, distance, rows)
        return tuple(g[0:2]), tuple(g[2:4]), struct.unpack('bb', bytes(g[4:]))
    normal = (8, 8), (0, 0)

    def any_shift():
        return random.randint(-17, 17)
    wrong, strings = [], [b'', b'N,1', b'Y,1', b'Y,0,0,1.5,16,-16,3.0,0,0,6,0', b'Y,0,0,1.5,16,-16,3.0,0,0,6,2,9']
    strings += [f'Y,{any_shift()},{any_shift()},1.5,{any_shift()},{any_shift()},{random.choice((3, 3.123))},{any_shift()},{any_shift()},6,'
                f'{random.randint(0, 4)}'.encode() for _ in range(300)]
    strings += [f'Y,0,0,1.5,{a},{b},3.0,0,0,6.0,1'.encode() for a in range(-17, 18) for b in (-5, a)]
    for text in strings:
        stock.factory(0x325, text)
        wanted = normal
        if stock.call('iv_get_conv_param_from_fac', IN) == 0:
            left, right = struct.unpack('bb', stock.bytes(IN + 8, 2))               # the middle distance
            stock.call('rayneo_display_apply_depth_shift_to_params', OUT, left, right, DATA)
            shifts_columns = stock.bytes(OUT + 8, 4)
            wanted = tuple(shifts_columns[2:]), struct.unpack('bb', shifts_columns[:2])
        if run(text, b'', b'')[1:] != wanted:
            wrong.append((text, wanted, run(text, b'', b'')))
    count = len(strings)
    strings = [b'', b'x', b'4', b'104, 97', b'32,32', b'33,20', b'20,33']
    strings += [b'%d,%d' % (a, b) for a in range(-18, 36) for b in (-8, -4, 0, 3, 4, 8, 40)]
    strings += [b'%d,%d' % (100 + a, 100 + b) for a in range(-18, 19) for b in (-17, -16, -7, 0, 9, 16, 17)]
    for text in strings:
        stock.factory(0x101, text)
        failed = stock.call('iv_get_col_offset_from_fac.isra.0', IN, IN + 1)
        wanted = normal if failed else (tuple(stock.bytes(IN, 2)), struct.unpack('bb', stock.bytes(0x197c0162, 1) + stock.bytes(0x197c0161, 1)))
        if run(b'', text, b'')[1:] != wanted:
            wrong.append((text, wanted, run(b'', text, b'')))
    report('columns and shifts from the factory strings', count + len(strings), wrong)

    wrong, strings = [], [b'', b'4,10', b'16,0', b'3,4', b'4,3', b'18,4', b'-2,4', b'8', b'0,0', b'12,12']
    for text in strings:
        machine = Stock()
        machine.factory(0x265, text)
        machine.call('bes_i2cbus_initialize', 2)
        machine.call('rayneo_lcdc_panel_init', 1, machine.call('iv_lcdinitialize', 1))
        wanted = tuple(2 * eye[0x18] for eye in machine.panel.registers)
        if run(b'', b'', text)[0] != wanted:
            wrong.append((text, wanted, run(b'', b'', text)[0]))
    report('row offsets from the factory string, read off the panel', len(strings), wrong)


def luminance(ours, stock, count):
    ours.display_luminance.restype = ctypes.c_bool
    wrong, valid = [], 0
    for i in range(count):
        def eye(scale):
            a, b = random.uniform(.2, 2) * scale, random.uniform(.8, 1.3)
            k1 = random.uniform(.5, 2) * a
            c1 = a * 52 ** b - k1 * 52 + random.uniform(-3, 3)
            k2 = k1 * random.uniform(.6, 1.1)
            return [a, b, k1, c1, k2, (k1 - k2) * 128 + c1 + random.uniform(-2, 2)]
        left = eye(1)
        right = eye(random.uniform(.7, 1.4)) if i % 3 == 0 else [x if j == 1 else x * random.uniform(.85, 1.15) for j, x in enumerate(left)]
        if i % 40 == 7:
            left[0] = -left[0]
        if i % 40 == 9:
            right[4] = 0
        values = [int(x * 10000 + (.5 if x >= 0 else -.5)) for x in left + right]
        reference = random.choice('LR')
        stock.uc.mem_write(IN, struct.pack('<BBxxi12i', 1, ord(reference), 3000000, *values))
        stock.call('iv_lcdc_set_lum_calibration', IN)
        good = stock.bytes(0x197c01a4, 1) == b'\1'
        table = (ctypes.c_uint8 * 512)()
        text = 'Y,' + ','.join(f'{x / 10000:.4f}' for x in values) + f',{reference},300'
        valid += good
        if ours.display_luminance(text.encode(), table) != good:
            wrong.append((text, 'valid' if good else 'not valid'))
        elif good and bytes(table)[1:256] + bytes(table)[257:] != stock.bytes(0x197c02a6, 255) + stock.bytes(0x197c01a6, 255):
            wrong.append((text, 'another table'))
    report('luminance tables of both eyes', count, wrong, f' ({valid} valid ones)')


def wheel(ours, stock):
    reports = []

    def topic(machine):
        if reports:
            machine.uc.mem_write(machine.r(1), b''.join(struct.pack('<Qii', at, x, 0) for at, x in reports))
        return 16 * len(reports)

    stock.hook('orb_copy_multi', topic)
    stock.hook('lv_indev_get_driver_data', lambda m: IN)
    for name in ('lv_rayneo_input_notify_raw_wheel_data', 'lv_rayneo_display_report_activity'):
        stock.hook(name, lambda m: 0)
    machines = [('1.0.4.12', stock, 'rayneo_wheel_read', 0x1832f598, 0x19c79798, False)]
    if STOCK_7_22.is_file():
        newer = Stock722()
        newer.hook(0x106782dc, topic)                       # orb_copy_multi
        newer.hook(0x105ab5d6, lambda m: IN)                # lv_indev_get_driver_data
        for address in (0x1067c84c, 0x1067c930, 0x1067938c):
            newer.hook(address, lambda m: 0)               # raw listeners and activity
        machines.append(('1.0.7.22', newer, 0x10889818, 0x1829ddc8, 0x19df5be8, True))

    motion = driver(ours)
    for version, machine, reader, first, last_step, multi in machines:
        wrong, steps, total = [], 0, 0
        for direction in (0, 1):
            machine.uc.mem_write(IN, bytes(9) + bytes([direction]))
            machine.uc.mem_write(first, b'\1')
            machine.put(last_step, 0, 0, 0, 0, 0, 0)        # cooldown, direction, sum, last timestamp
            state = Wheel()
            for now, reports in samples(direction, multi):
                machine.uc.mem_write(OUT, bytes(64))
                machine.call(reader, IN, OUT)
                wanted = struct.unpack('<h', machine.bytes(OUT + 0x10, 2))[0]
                steps += wanted != 0
                total += 1
                got = motion(ctypes.byref(state), now, sum(x for _, x in reports), 1 if direction else -1)
                if got != wanted:
                    wrong.append((direction, now, reports, wanted, got))
        report(f'wheel samples against stock {version}', total, wrong, f' ({steps} steps)')


def light(ours, stock):
    raw = bytes(5)

    def block(machine):
        machine.uc.mem_write(machine.r(2), b'\x80' if machine.r(1) == 0x10 else raw[:machine.r(3)])
        return 0
    stock.hook('w1160_read_block', block)
    stock.hook('clock_systime_timespec', lambda m: 0)
    ours.light_lux.restype = ctypes.c_float
    wrong = []
    for i in range(3000):
        raw = bytes(random.randrange(256) for _ in range(5))
        if i % 3 == 0:
            raw = bytes([i % 16 << 4 | raw[0] & 15, raw[1], i % 16 << 4 | raw[2] & 15]) + raw[3:]
        if i % 50 == 0:
            raw = bytes([raw[0] & 0xf0, 0]) + raw[2:]
        stock.call('w1161_read_light', DATA, OUT)
        wanted = struct.unpack('<f', stock.bytes(OUT + 8, 4))[0]
        if ours.light_lux(raw) != wanted:
            wrong.append((raw.hex(), wanted, ours.light_lux(raw)))
    report('readings to lux', 3000, wrong)

    ours.brightness_scene.argtypes = [ctypes.c_float]
    values = [0, .5, .999, 1, 2.99, 3, 9.99, 10, 299.9, 300, 599, 600, 999, 1000, 3999, 4000, 4999, 5000, 1e5, -1]
    values += [10 ** random.uniform(-1, 4.5) for _ in range(500)]
    wrong = []
    for lux in values:
        stock.set_single(0, lux)
        wanted = stock.call('w1160_light_scene_from_lux')
        if ours.brightness_scene(lux) != wanted:
            wrong.append((lux, wanted, ours.brightness_scene(lux)))
    report('lux to scenes', len(values), wrong)


def brightness(ours, stock):
    """A long random sequence of scenes through the sensor thread, the message handler and the timer of the stock."""
    lux = (.5, 2, 5, 100, 400, 800, 2000, 4500, 9000)
    scenes, scene = [], 4
    for _ in range(8000):
        if random.random() < .25:
            scene = random.choice((0, 1, 2, 3, 4, 5, 6, 7, 8, 4, 5, 0, 1))
        scenes.append(scene)

    # 1. w1160_thread: one reading per round; what it publishes are the filtered changes
    position, published = 0, {}
    device, lower = DATA, DATA + 0x100
    stock.uc.mem_write(device, bytes(0x200))
    stock.put(0x19c7961c, device)
    stock.put(device + 0x34, 1)
    stock.put(device + 0x0c, lower)
    stock.put(device + 0x10, 0x2ff00041)                                # publish()
    stock.put(device + 0x60, 4)
    stock.put(device + 0x64, -1, 0)
    stock.uc.mem_write(device + 0x5c, b'\1')

    def read(machine):
        machine.uc.mem_write(machine.r(1), struct.pack('<Qff', 0, lux[scenes[position]], 0))
        return 0

    def sleep(machine):
        nonlocal position
        position += 1
        machine.calls = 0
        if position == len(scenes):
            machine.set(14, STOP | 1)                                   # the thread never ends by itself
        return 0

    def publish(machine):
        published[position] = scenes[position]
        return 0
    stock.hook('w1160_read_light_locked', read)
    stock.hook('usleep', sleep)
    stock.hook(0x2ff00040, publish)
    for name in ('w1161_mutex_lock', 'w1161_mutex_unlock'):
        stock.hook(name, lambda m: 0)
    stock.call('w1160_thread')

    # 2. light_message_callback and update_brightness_timer_cb against ours
    timer, shown, now = {'runs': False, 'since': 0}, 9, 0

    def show(machine):
        nonlocal shown
        shown = machine.r(0)
        return 0
    stock.hook('lv_timer_pause', lambda m: timer.update(runs=False) or 0)
    stock.hook('lv_timer_reset', lambda m: timer.update(since=now) or 0)
    stock.hook('lv_timer_resume', lambda m: timer.update(runs=True) or 0)
    stock.hook('lv_rayneo_display_auto_set_brightness', show)
    manager = 0x1977ba80
    stock.put(manager + 0x18, 4, 4, DATA)
    stock.uc.mem_write(manager + 0x24, b'\1\0\0')
    state = Auto()
    ours.brightness_auto_light.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_float]
    ours.brightness_auto_init(ctypes.byref(state), 9)
    ours.brightness_auto_light(ctypes.byref(state), 0, lux[4])
    wrong, changes = [], 0
    for i, scene in enumerate(scenes):
        now += 300
        if timer['runs'] and now - timer['since'] >= 1000:
            stock.call('update_brightness_timer_cb', DATA)
            changes += 1
        got = number(ours.brightness_auto_tick, ctypes.byref(state), now)
        if got != shown:
            wrong.append((i, now, shown, got))
        if i in published:
            stock.put(IN, 0x64, 0, 0, published[i])
            stock.call('light_message_callback', IN)
        ours.brightness_auto_light(ctypes.byref(state), now, lux[scene])
    report('automatic brightness, a reading every 300 ms', len(scenes), wrong, f' ({len(published)} scenes published, {changes} changes)')


def tables(ours, stock):
    ramp, levels = stock.bytes(0x182cf99c, 33), stock.bytes(0x182cf9bd, 18)
    wrong = [(i, levels[i], ours.display_index_level(i)) for i in range(1, 18) if ours.display_index_level(i) != levels[i]]
    for i in range(32):
        if ours.display_ramp(ramp[i], 255) != ramp[i + 1] or ours.display_ramp(ramp[i + 1], 1) != ramp[i]:
            wrong.append((i, ramp[i]))
    report('steps of the brightness and of the ramp', 17 + 33, wrong)


def board_table(ours):
    image = Image()
    address, size = 0x182cf7e4, 5 * 20
    segment, _, offset = next(s for s in image.segments if s[0] <= address and address + size <= s[1])
    first = offset + address - segment
    ranges = [(version, center - below, center + above)
              for _, version, center, above, below in struct.iter_unpack('<Ib3xIII', image.data[first:first + size])]
    # LLVM at 0x1074d0a6..bc shows two strict comparisons.
    inputs = sorted({edge + delta for _, lo, hi in ranges for edge in (lo, hi) for delta in (-1, 0, 1)})
    ours.board_version_from_mv.argtypes = [ctypes.c_uint]
    wrong = []
    for mv in inputs:
        expected = next((v for v, lo, hi in ranges if lo < mv < hi), -1)
        actual = ours.board_version_from_mv(mv)
        if actual != expected:
            wrong.append((mv, expected, actual))
    report('BOARD_ID tolerances from the stock table', len(inputs), wrong)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('library', help='our logic as a shared library, built by run.py')
    parser.add_argument('--calibrations', type=int, default=60, help='random luminance calibrations (0.5 s each)')
    options = parser.parse_args()
    random.seed(7)
    ours = ctypes.CDLL(options.library)
    geometry(ours, Stock())
    wheel(ours, Stock())
    light(ours, Stock())
    brightness(ours, Stock())
    tables(ours, Stock())
    board_table(ours)
    luminance(ours, Stock(), options.calibrations)
    instructions()
    print('FAIL' if failures else 'PASS: our logic gives what the stock gives')
    sys.exit(bool(failures))


if __name__ == '__main__':
    main()
