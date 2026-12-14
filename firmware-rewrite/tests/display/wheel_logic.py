"""Host comparison with the two stock wheel readers studied in docs/hw/input.md."""

import ctypes
import random
import sys


class Wheel(ctypes.Structure):
    _fields_ = [('sum', ctypes.c_int), ('direction', ctypes.c_int8), ('seen', ctypes.c_bool),
                ('last_us', ctypes.c_uint64), ('step_us', ctypes.c_uint64)]


def driver(library):
    motion = library.wheel_motion
    motion.argtypes = [ctypes.POINTER(Wheel), ctypes.c_uint64, ctypes.c_int, ctypes.c_int]
    return motion


def samples(direction, multi):
    """UI reads as they see the topic. 1.0.4.12 reads one report, 1.0.7.22 reads up to eight batches."""
    rng = random.Random(206)
    now = 100000000
    cases = [(0, []), (1000, [0]), (1000, [0 if direction else 7]), (1000, [900]),
             (250000, [331]), (200999, [44]), (119999, [750]), (1, [750]),
             (120000, [370]), (1000, [5]), (199999, [8]), (201000, [-331]),
             (201000, [-44]), (201000, [600]), (120000, [200]), (1000, [-375]),
             (120000, [-360]), (199000, [-7]), (2000, [-15])]
    for i in range(6000):
        mode = i // 200 % 5
        delay = rng.choice((30000, 119999, 120000, 199999, 200000, 200999, 201000, 250000)
                           if mode == 3 else (5000, 8000, 10000, 20000))
        limits = ((20, 120), (-200, -20), (-60, 60), (-400, 400), (-9, 9))[mode]
        cases.append((delay, [rng.randint(*limits)]))
    if multi:
        for sign in (1, -1):
            # Eight separately sub-noise batches available at a late UI read.
            cases.extend([(250000, [sign * 6] * 8)] + [(25000, [sign * 6] * 8)] * 80)
        for sign in (1, -1):
            # The worker has batched six raw 6-count reports in each 20 ms window.
            cases.extend([(250000, [sign * 36])] + [(21000, [sign * 36])] * 49)
        cases.extend((25000, [rng.randint(-100, 100) for _ in range(rng.randint(0, 8))]) for _ in range(1000))
    for delay, deltas in cases:
        now += delay
        yield now, [(now - (len(deltas) - 1 - i) * 1000, x) for i, x in enumerate(deltas)]


def stock_steps(reads, preference):
    """LLVM trace of 0x1082085a–0x10820a42 and 0x108898aa–0x10889aa8."""
    last = None
    last_step = 0
    distance = 0
    for now, reports in reads:
        x = sum(x for _, x in reports)
        step = 0
        if x and last is None:
            last = now
        elif x:
            if ((now - last) % (1 << 64) // 1000) % (1 << 32) > 200:
                distance = 0
            if abs(x) > 7:
                last = now
                if last_step and 0 <= now - last_step < 120000:
                    distance = 0
                else:
                    distance = x if distance * x < 0 else distance + x
                    if abs(distance) >= 375:
                        step = 1 if (distance > 0) == bool(preference) else -1
                        last_step, distance = now, 0
        yield step


def main(library):
    motion = driver(ctypes.CDLL(library))
    for version, multi in (('1.0.4.12', False), ('1.0.7.22', True)):
        total = steps = 0
        for direction in (0, 1):
            state = Wheel()
            reads = list(samples(direction, multi))
            for (now, reports), expected in zip(reads, stock_steps(reads, direction)):
                got = motion(ctypes.byref(state), now, sum(x for _, x in reports), 1 if direction else -1)
                assert got == expected, (version, direction, now, reports, expected, got)
                total += 1
                steps += bool(got)
        print(f'wheel samples against stock {version} model: {total} inputs, {steps} steps, 0 differ')


if __name__ == '__main__':
    main(sys.argv[1])
