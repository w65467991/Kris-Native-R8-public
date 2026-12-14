#!/usr/bin/env python3
"""Runs an image of build_nuttx.py (its sim-image folder) in the emulator: pictures on both eyes, crown, button, light, fold.

emulator_ui.py IMAGE OUT. Adds two parts the emulator does not have, the pixel supply (MAX77713) and the light sensor; with
--no-parts it runs the emulator as it is. Every step saves its picture in OUT and is checked: the picture must change, and
the left and the right eye must be equal. Renode is found through RENODE or as boot-ap.py finds it.
"""
import argparse
from pathlib import Path
import re
import signal
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
BOOT = HERE.parents[2] / 'RayNeo-emulator/scripts/boot-ap.py'
PARTS = [f'include @{HERE}/LightSensor.cs',
         'machine LoadPlatformDescriptionFromString "pixelSupply: I2C.BoardI2cRegisters @ i2c2 0x70"',
         'machine LoadPlatformDescriptionFromString "light: I2C.LightSensor @ i2c0 0x48"']
STEPS = [('forward', 'i2c0.ots Rotate 400'), ('forward again', 'i2c0.ots Rotate 400'), ('back', 'i2c0.ots Rotate -400'),
         ('press', 'gpio0 Pulse 1 false 120'), ('press again', 'gpio0 Pulse 1 false 120'), ('hold', 'gpio0 Pulse 1 false 1200')]

failures = 0


def check(good, text):
    global failures
    failures += not good
    print(('ok      ' if good else 'FAILED  ') + text, flush=True)


class Machine:
    def __init__(self, image, out, lines):
        self.out, self.run, self.last = out, out / 'machine', None
        (out / 'parts.resc').write_text('\n'.join(lines) + '\n')
        self.launcher = subprocess.Popen([sys.executable, '-B', BOOT, image, '--output', self.run, '--live', '--monitor-script', out / 'parts.resc'],
                                         stdin=subprocess.PIPE, stdout=(out / 'launcher.log').open('wb'), stderr=subprocess.STDOUT)
        print('launcher PID', self.launcher.pid, flush=True)

    def send(self, command):
        self.launcher.stdin.write((command + '\n').encode())
        self.launcher.stdin.flush()

    def stop(self):                         # our own launcher only; it ends the Renode it started
        try:
            self.send('quit')
            self.launcher.wait(15)
        except (OSError, subprocess.TimeoutExpired):
            if self.launcher.poll() is None:
                self.launcher.terminate()
                self.launcher.wait(15)

    def frame(self):
        try:
            data = (self.run / 'frame.pgm').read_bytes()
        except OSError:
            return None
        head = re.match(rb'P5\n(\d+) (\d+)\n255\n', data)
        if not head or len(data) != head.end() + int(head[1]) * int(head[2]):
            return None                     # being written
        return int(head[1]), int(head[2]), data[head.end():], data

    def picture(self, name, seconds):
        """Waits for a lit picture that differs from the last one and stands still for 0.6 s."""
        start, seen, since, kept = time.monotonic(), None, 0, None
        while time.monotonic() - start < seconds and self.launcher.poll() is None:
            now = self.frame()
            if now and now[2] != self.last and max(now[2]):
                if now[2] != seen:
                    seen, since, kept = now[2], time.monotonic(), now
                elif time.monotonic() - since > .6:
                    break
            time.sleep(.05)
        if not kept:
            return check(False, f'{name}: no new picture')
        width, height, pixels, data = kept
        half = width // 2
        left = b''.join(pixels[y * width:y * width + half] for y in range(height))
        right = b''.join(pixels[y * width + half:(y + 1) * width] for y in range(height))
        (self.out / (name.replace(' ', '-') + '.pgm')).write_bytes(data)
        self.last = pixels
        check(left == right, f'{name}: new picture, {sum(map(bool, left))} lit pixels in each eye')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('image', type=Path)
    parser.add_argument('out', type=Path)
    parser.add_argument('--no-parts', action='store_true', help='without pixel supply and light sensor')
    options = parser.parse_args()
    out = options.out.resolve()
    out.mkdir(parents=True)

    def late(*_):
        raise SystemExit('stopped from outside')
    signal.signal(signal.SIGALRM, late)
    signal.signal(signal.SIGTERM, late)
    machine = Machine(options.image.resolve(), out, [] if options.no_parts else PARTS)
    try:
        machine.picture('start', 90)
        time.sleep(4)
        machine.last = None
        machine.picture('battery', 8)           # the home page again, after the first reading of the gauges: look at it
        # The stock's crown rule (1.0.4.12, 0x1082086c-0x10820886): the first nonzero sample after the start only stores its time and gives
        # no step. On the glasses a turn arrives as dozens of small reports, so only the first few counts of the first turn are lost; here a
        # turn is one report of 400, which would vanish. So one small turn first, 11 counts in two reports, no step; the pause lets the
        # 200 ms gap drop the sum before the steps below.
        machine.send('i2c0.ots Turn 1 10 0')
        time.sleep(1)
        for name, command in STEPS:
            machine.send(command)
            machine.picture(name, 8)
            time.sleep(.5)
        if not options.no_parts:
            for counts in (8, 400000):      # 0.09 lux, 4520 lux
                machine.send(f'i2c0.light Counts {counts}')
                time.sleep(5)
        for folded in ('true', 'false'):
            machine.send(f'gpio0 SetInput 0 {folded}')
            time.sleep(1.5)
        machine.send('i2c0.ots Rotate 400')     # folding switched the screen off; opening does not switch it on, the crown does
        time.sleep(2)
    finally:
        machine.stop()
    log = (machine.run / 'uart0.log').read_text(errors='replace')
    print(log[-3000:])
    check(bool(re.search(r'display: (no pixel supply|on), id 87' if options.no_parts else r'display: on, id 87', log)), 'display state in the log')
    turns = ''.join(re.findall(r'^crown: irq=.*? steps=([+FB-]+) err=', log, re.M))
    check(turns == '++-+', f'wheel steps {turns}')
    screen = re.findall(r'AP-NUTTX: screen (o\w+ -?\d+)', log)
    check(screen == ['off 0', 'on 0'], f'screen {screen}')
    events = re.findall(r'input: event ([4-6] value \d+)', log)
    check(events == ['6 value 0', '4 value 1', '4 value 1', '5 value 1', '6 value 1', '6 value 0'], f'open, two clicks, a hold, folded, open: {events}')
    steps = re.findall(r'AP-NUTTX: brightness (\d+)', log)
    wanted = ['14'] if options.no_parts else ['7', '1', '16']          # 14 = the default; 100, 0.09 and 4520 lux
    check(steps[-len(wanted):] == wanted, f'brightness steps {steps}')
    start, again, back = ((out / f'{name}.pgm').read_bytes() for name in ('forward', 'forward-again', 'back'))
    check(start == back != again, 'one step back shows the picture from before')
    print('FAIL' if failures else 'PASS')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
