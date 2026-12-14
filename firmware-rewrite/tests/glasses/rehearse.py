#!/usr/bin/env python3
"""The first trial from beginning to end in the emulator: trial.py as it will run, the relay between (relay.py), and an acted wearer.

  rehearse.py IMAGE OUT [--link good|bad] [--alone] [--watchdog-stops | --neither] [--want-analog stock] [--ports 47980 47981]

IMAGE: nuttx_ap.bin of a trial image. OUT: a new folder; OUT/run is what trial.py wrote, OUT/lens what was on the lenses. Run it with
lens-native/bench/.venv/bin/python, in a turn of the emulator's queue: 6 to 12 minutes.
good: 40 ms each way, no break. bad: the rig is busy for the first 40 s of the trial, then 8 KiB/s and 150 ms each way, the rig's connection ends once, the phone is
gone once, the Bluetooth link ends once.

The wearer reads what trial.py prints and does it with the emulator's crown, hinge and light. He cannot raise his head, the emulator has no motion sensor
for us; and "speaks" with the tones of tests/audio, always the same. The battery is that of tests/power. At the reset which ends the trial the emulator is stopped,
and a few lines of Python (test_trial.py) answer as the firmware in service (--old, revision 110 since 2026-12-10 22:37 China time; 109 and 108 before): that the stock's second stage really brings it back is the business of tests/storage/wayback.py.

An image built with --deep-sleep gets the models of tests/power (Battery.cs, SLEEP there): PSRAM with its power-down, wake masks that gate the deep WFI, a watchdog
that counts on in deep sleep, or with --watchdog-stops stands still, so that the timer must wake the sleep test; with --neither nothing wakes it,
and when trial.py says that the owner must hold the crown, the emulator is stopped as if he had (the key-hold reset is not modelled).

A pass says that program, relay and image fit together. It says nothing about the radio, the panel, the sensors or the times of the real glasses."""

import argparse
import asyncio
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
from types import SimpleNamespace
import zlib

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
# boot-ap.py enters the AP directly: give it BOOT2's clock hand-over, as tests/dsp/emulator.py does (the glasses read cmu60 0081e702 in 213).
# With it sysfreq.c finds its floor, and a raise to 0x13 runs the whole switch here; the platform holds BOOT2's rail and SYSPLL words.
BOOT2_CLOCKS = ['sysbus WriteDoubleWord 0x40000060 0x0081e702', 'sysbus WriteDoubleWord 0x40000070 0x00601000',
                'sysbus WriteDoubleWord 0x400000e4 0x22', 'sysbus WriteDoubleWord 0x4008004c 0x00c00000',
                'sysbus WriteDoubleWord 0x40080180 0x2000']
CHIP_RESET = '''sysbus AddWatchpointHook 0x400800c8 DoubleWord Write "if value & 0x4000: cpu.GetMachine()['sysbus.i2c0.left'].Mark('chip reset'); cpu.IsHalted = True"'''
NEITHER = ['''python "d = monitor.Machine['sysbus.deepSleep']; d.Watchdog = monitor.Machine['sysbus.watchdog']; d.WatchdogStops = True; d.IgnoreLine = 59"''']   # tests/power: test-neither
CLICKS = [(1.5, {'crown': 400}), *[(0.7, {'crown': 400})] * 4]
WEARER = dict(test=[(3, {'crown': 'click'})], forward=CLICKS, back=[(s, {'crown': -400}) for s, _ in CLICKS], double=[(2, {'crown': 'double'})], hold=[(2, {'crown': 'long'})],
              light=[(2, 'i2c0.light Counts 8'), (5, 'i2c0.light Counts 8850')], fold=[(4, {'hinge': 'fold'}), (20, {'hinge': 'open'})])


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# ---- the glasses: a process of its own, with the parts of the other tests

class Options(SimpleNamespace):
    def __getattr__(self, name): return None


def boot(image, out, port):
    audio, power = load('audio_emulator', HERE.parent / 'audio/emulator.py'), load('power_emulator', HERE.parent / 'power/emulator.py')
    bt, hands = audio.bt, os.dup(0)                     # what the wearer does reaches us here and goes to Renode's monitor beside the phone's commands
    plain = bt.phone_link

    def phone_link(options, monitor, *rest):
        def copy():
            while data := os.read(hands, 1000): os.write(monitor, data)
        threading.Thread(target=copy, daemon=True).start()
        return plain(options, monitor, *rest)
    bt.phone_link = phone_link
    sleep = []
    if b'\nSLEEP=DEEP' in Path(image).read_bytes():
        if not hasattr(power, 'SLEEP'): print('rehearse: tests/power has no deep-sleep models here; this image will not sleep deeply', flush=True)
        sleep = getattr(power, 'SLEEP', '').splitlines()
        if sleep and os.environ.get('REHEARSE_NEITHER'): sleep += NEITHER
        if sleep and os.environ.get('REHEARSE_WATCHDOG_STOPS'):
            sleep.append("python \"d = monitor.Machine['sysbus.deepSleep']; d.Watchdog = monitor.Machine['sysbus.watchdog']; d.WatchdogStops = True\"")
    bt.flash = lambda folder: [*audio.flash(folder), 'sysbus.codec SilentStart 0', *power.GAUGES.splitlines(), *sleep, *BOOT2_CLOCKS, CHIP_RESET]
    bt.boot(Options(image=image, out=out, port=port))


# ---- the lenses

def picture(source, target):
    """The panel's dump as PNG; lit pixels of the left and of the right eye, and whether they show the same."""
    data = source.read_bytes()
    _, size, _, pixels = data.split(b'\n', 3)
    width, height = map(int, size.split())
    if len(pixels) != width * height: return None       # being written
    rows = [pixels[y * width:(y + 1) * width] for y in range(height)]
    part = lambda kind, body: struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body))
    target.write_bytes(b'\x89PNG\r\n\x1a\n' + part(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, 0, 0, 0, 0))
                       + part(b'IDAT', zlib.compress(b''.join(b'\0' + r for r in rows))) + part(b'IEND', b''))
    eyes = [b''.join(r[:width // 2] for r in rows), b''.join(r[width // 2:] for r in rows)]
    return dict(lit=[sum(map(bool, e)) for e in eyes], same=eyes[0] == eyes[1])


# ---- everybody else

def without_dsp(image, trial):
    """For an image built with --dsp, trial.py runs only log and d3, and d3 needs a DSP that answers, which no emulator here has. So the rehearsal asks
    for the steps of an image without it, which this image has as well (the DSP falls back to the microphones alone): d3 itself is not rehearsed."""
    if not re.search(rb'(?<![A-Z_])DSP=1(?![0-9])', image.read_bytes()): return []
    steps = [name for name, _, _ in trial.Trial.STEPS if name not in (*trial.DSP_STEPS, *trial.DSP_LAST, 'd3', 'sleeptest', 'deepdark', 'deepfold')]
    print(f'image built with --dsp: d3 is not rehearsed (no DSP answers here); steps {" ".join(steps)}', flush=True)
    return ['--steps', *steps]


async def rehearse(options, note):
    import test_trial
    from relay import Relay
    trial, out, (near, far) = test_trial.trial, options.out, options.ports
    names, seen = {p['lines'][0]: p['name'] for p in trial.PAGES}, {}
    with (out / 'machine.out').open('w') as log:
        glasses = subprocess.Popen([sys.executable, '-B', __file__, options.image, out / 'machine', '--boot', str(far)], stdin=subprocess.PIPE, stdout=log, stderr=log)
    note(emulator=glasses.pid)
    bad = options.link == 'bad'
    relay = Relay(near, far, **(dict(faults=[(45, 'cut', 8), (100, 'away', 6), (150, 'drop', 10)]) if bad else dict(rate=1 << 20, delay=0.04)), note=note)
    await relay.start()
    program, tasks, second = None, [], None

    async def wearer(name):
        for pause, what in () if options.alone else WEARER.get(name, ()):
            await asyncio.sleep(pause)
            if isinstance(what, dict): await relay.bench(what)
            else:
                glasses.stdin.write((what + '\n').encode())
                glasses.stdin.flush()

    async def look(name):
        await asyncio.sleep(2.5)
        (out / 'lens').mkdir(exist_ok=True)
        try: seen[name] = picture(out / 'machine/frame.pgm', out / f'lens/{name}.png') or seen.get(name)
        except (OSError, ValueError): pass

    crown = asyncio.Event()                             # trial.py has asked the owner to hold the crown

    async def end_of_trial():
        nonlocal second
        diary = out / 'machine/battery.log'
        while not (diary.exists() and 'chip reset' in diary.read_text()) and not crown.is_set(): await asyncio.sleep(0.5)
        note(glasses=('the crown is held' if crown.is_set() else 'chip reset') + ': the emulator stops, the old firmware is acted from here on')
        glasses.terminate()
        await asyncio.to_thread(glasses.wait, 30)
        await asyncio.sleep(10)
        test_trial.PORTS = near, far
        second = test_trial.Glasses([dict(name=f'GLASSLYCFW-IO/{options.old}')])      # the firmware in service: 110 since 2026-12-10 22:37
        await second.start()
    try:
        while not relay.link[0]:
            if glasses.poll() is not None: raise RuntimeError(f'the emulator ended: {out / "machine.out"}')
            await asyncio.sleep(0.2)
        note(glasses='connected to the phone')
        if bad: relay.busy_until = time.monotonic() + 40
        tasks.append(asyncio.ensure_future(end_of_trial()))
        program = await asyncio.create_subprocess_exec(shutil.which('python3', path='/usr/bin:/usr/local/bin:/opt/homebrew/bin'), '-B', HERE / 'trial.py', str(near), out / 'run', '--back', '120', '--image', options.image,
                                                       *(['--alone'] if options.alone else []),
                                                       *(['--steps', *options.steps] if options.steps else without_dsp(options.image, trial)),
                                                       stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
        while line := (await program.stdout.readline()).decode():
            print('   trial.py ', line, end='', flush=True)
            if trial.HOLD_THE_CROWN in line: crown.set()
            name = names.get(line.split('>>> ')[-1].strip())
            if name: tasks += [asyncio.ensure_future(wearer(name)), asyncio.ensure_future(look(name))]
        code = await program.wait()
    finally:
        for task in tasks: task.cancel()
        if program and program.returncode is None: program.kill()
        if glasses.poll() is None:
            glasses.terminate()
            glasses.wait(30)
        relay.stop()
        if second: second.server.close()
    return code, relay, seen


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('image', type=lambda v: Path(v).resolve())
    parser.add_argument('out', type=lambda v: Path(v).resolve())
    parser.add_argument('--link', choices=('good', 'bad'), default='good')
    parser.add_argument('--want-analog', metavar='STATE', help='the record\'s analog.state must be this, e.g. stock')
    parser.add_argument('--neither', action='store_true', help='deep-sleep images: neither the watchdog nor the timer wakes the test sleep')
    parser.add_argument('--watchdog-stops', action='store_true', help='deep-sleep images: the model of the watchdog stands still in deep sleep')
    parser.add_argument('--alone', action='store_true', help='nobody wears the glasses: the option of trial.py')
    parser.add_argument('--steps', nargs='+', help='the steps trial.py is to run, as on the glasses (e.g. d3 with the others: its worst time here, as no DSP answers)')
    parser.add_argument('--old', type=int, default=110, help='revision of the firmware in service, which answers after the trial (110 since 2026-12-10 22:37)')
    parser.add_argument('--ports', type=int, nargs=2, default=(47980, 47981), metavar=('RELAY', 'PHONE'))
    parser.add_argument('--boot', type=int, help=argparse.SUPPRESS)
    options = parser.parse_args()
    if options.boot: return boot(options.image, options.out, options.boot)
    options.out.mkdir(parents=True)
    if options.watchdog_stops or options.neither: os.environ['REHEARSE_WATCHDOG_STOPS'] = '1'      # for the process that runs Renode
    if options.neither: os.environ['REHEARSE_NEITHER'] = '1'
    data = options.image.read_bytes()
    built = re.search(rb'\nBUILD=(\d+)', data)
    print(f'image {options.image}, SHA-256 {hashlib.sha256(data).hexdigest()}, BUILD {built[1].decode() if built else "none"}', flush=True)
    begin = time.monotonic()

    def note(**fields): print(f'{time.monotonic() - begin:6.1f}', json.dumps(fields, ensure_ascii=False, default=str), flush=True)
    code, relay, seen = asyncio.run(asyncio.wait_for(rehearse(options, note), 1100))
    results, failed = json.loads((options.out / 'run/results.json').read_text()), 0

    def check(good, what):
        nonlocal failed
        failed += not good
        print('ok     ' if good else 'FAILED ', what)
    print()
    check(code == 0 and results['back']['ok'], f'trial.py went through and saw the old firmware at the end: {results["back"].get("firmware")}')
    check(9 not in relay.businesses, f'nothing for the update receiver; frames by business: {dict(sorted(relay.businesses.items()))}')
    if options.link == 'bad': check(relay.refused > 0, f'it was turned away {relay.refused} times')
    name = results.get('record', {}).get('ident', {}).get('name')
    check(name and (not built or name == 'KRIS-NUTTX/' + built[1].decode()), f'IDENT {name}' + (f', the image says BUILD={built[1].decode()}' if built else ''))
    analog = results.get('analog', {})                 # without the second stage it cannot be "stock" here: tests/boot/together.py shows that
    state = analog.get('state')
    if state is not None or options.want_analog:
        check(state in ('stock', 'undone', 'skipped', 'none') and isinstance(analog.get('result'), int), f'analog: state {state}, result {analog.get("result")} (well-formed)')
    if options.want_analog: check(state == options.want_analog, f'analog.state {state}, wanted {options.want_analog}')
    test = results.get('sleeptest', {})
    if test and 'skipped' not in test:                  # an image built with --sleep-test: what the models must give
        wanted = ('timer',) if options.watchdog_stops else ('neither',) if options.neither else ('watchdog', 'reset')
        check(test.get('outcome') in wanted, f'sleep test: {test.get("outcome")} (wanted {" or ".join(wanted)}), {test.get("says", "")}')
    if test.get('outcome') == 'watchdog':                # then deep sleep is switched on, and dark and folded are measured again
        check(test.get('deep_sleep_on') == 1, f'deep sleep switched on after the test: {test.get("deep_sleep_on")}')
        for name in ('deepdark', *(() if options.alone else ('deepfold',))):
            row = results.get(name, {})
            check(row.get('ok'), f'{name}: deep sleep {row.get("draws", {}).get("deep_sleep")}; {row.get("draws", {}).get("ma")} mA with it, '
                                 f'{(row.get("without") or {}).get("ma")} without')
    asked = set(options.steps) if options.steps else None       # with --steps only those ran: the others have no row to check
    for name in ('record', 'battery', 'link', 'picture', 'quiet', *(() if options.alone else ('wearer', 'crown', 'other', 'presses', 'light', 'fold'))):     # all before the sleep test
        if asked is not None and name not in asked and name != 'record': continue
        row = results.get(name, {})
        check(row.get('ok') or options.link == 'bad' and 'skipped' in row, f'{name}: ' + (row.get('skipped') or f'{row.get("seconds", 0)} s, attempt {row.get("attempt", 1)}'))
    if asked is None or 'dark' in asked:
        dark = results.get('dark', {})
        check(dark.get('went_dark') or 'skipped' in dark, 'dark (nobody can raise his head here)')
    for name, lens in seen.items():                     # the picture itself is checked by its CRC in the glasses; OUT/lens is for the eye
        wanted = sum(map(bool, (options.out / f'run/pages/{name}.gray').read_bytes()))
        check(lens and lens['same'] and abs(lens['lit'][0] - wanted) < wanted / 20, f'lens, {name}: {lens and lens["lit"]} lit pixels, {wanted} drawn')
    import sound
    print(sound.decode(options.out / 'run'), end='')
    print('FAIL' if failed else 'PASS', options.out)
    sys.exit(failed > 0)


if __name__ == '__main__':
    main()
