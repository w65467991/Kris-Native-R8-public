#!/usr/bin/env python3
"""python3 emulator.py IMAGE OUT [names]: runs a linked image (its sim-image folder) in Renode with changing battery, charger and key.

Needs the emu-bench lock and RENODE (the program) in the environment. IMAGE decides what can run: a trial image, or one that stays and has both switches
(build_nuttx.py --confirm --charge-writes --power-off). Battery.cs replaces the two gauges and the PMU of the emulator, and the pixel supply is plain registers, as in tests/display/emulator_ui.py; it follows the datasheet and
our reading of the stock, so a pass says that the linked program does what it should on these models. It says nothing about the silicon. All times are
virtual: the steps are a script of Renode, the speed of the Mac does not matter. Each scenario is one Renode process and one new folder in OUT.
"""
from pathlib import Path
import re
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
BOOT = HERE.parents[2] / 'RayNeo-emulator/scripts/boot-ap.py'
CHIP_RESET = 0x400800c8                 # 0x4000 = reset (bsp/boot.c); the plain emulator has no reset, so the run stops there
GAUGES = f'''include @{HERE}/Battery.cs
i2c0 Unregister sysbus.i2c0.leftGauge
i2c0 Unregister sysbus.i2c0.rightGauge
machine LoadPlatformDescriptionFromString "left: I2C.Max17335 @ i2c0 0x36"
machine LoadPlatformDescriptionFromString "right: I2C.Max17335 @ i2c0 0x76 {{ right: true }}"
i2c0.left Mark "start"'''
PARTS = GAUGES + f'''
sysbus Unregister sysbus.ispi
machine LoadPlatformDescriptionFromString "pmu: Miscellaneous.PmuWithKey @ sysbus 0x4000A000 {{ IRQ -> nvic@23 }}"
machine LoadPlatformDescriptionFromString "pixelSupply: I2C.BoardI2cRegisters @ i2c2 0x70"
sysbus AddWatchpointHook {CHIP_RESET:#x} DoubleWord Write "if value & 0x4000: cpu.GetMachine()['sysbus.i2c0.left'].Mark('chip reset'); cpu.IsHalted = True"'''

# Images built with --deep-sleep: the PSRAM controller with its power-down state, deep sleep that only the wake masks end and that stops
# the 6 MHz counter, and the watchdog (Battery.cs). EXTRA is set by main() for such an image.
SLEEP = '''sysbus Unregister sysbus.psramControl
machine LoadPlatformDescriptionFromString "psramControl: Miscellaneous.PsramWithSleep @ sysbus 0x40320000 { storage: psram }"
machine LoadPlatformDescriptionFromString "deepSleep: Miscellaneous.DeepSleep @ sysbus 0x4fff0000 { clocks: cmu }"
python "monitor.Machine['sysbus.deepSleep'].Attach(monitor.Machine['sysbus.cpu'])"
machine LoadPlatformDescriptionFromString "watchdog: Miscellaneous.SleepWatchdog @ sysbus 0x40082000 { IRQ -> nvic@10 }"'''
EXTRA = ''
DEEP_ON = False                                         # an image built with --sleep-test: switched on at its start (switch_on)
# The record's panic (bsp/boot.h: line at +200, caller +204, file +208, text +240 of struct boot_record at 0x202e0000), into the diary.
PANIC = ("""python "b = monitor.Machine.SystemBus; r = 0x202e0000; s = lambda a, n: ''.join(chr(x) for x in b.ReadBytes(a, n) if 31 < x < 127); """
         """monitor.Machine['sysbus.i2c0.left'].Mark('record: reason %d, panic %s:%d %s, caller %08x' % (b.ReadDoubleWord(r + 20), s(r + 208, 32), """
         """b.ReadDoubleWord(r + 200), s(r + 240, 48), b.ReadDoubleWord(r + 204)))\"""")
failures = 0


def check(good, text):
    global failures
    failures += not good
    print(('ok      ' if good else 'FAILED  ') + text, flush=True)


def run(seconds): return f'emulation RunFor "{seconds}"'
def cell(percent, mv, celsius, which=('left', 'right')): return '\n'.join(f'i2c0.{name} Cell {percent} {mv} {celsius}' for name in which)
def mark(text): return f'i2c0.left Mark "{text}"'
def charger(there): return mark(f'charger {"in" if there else "out"}') + f'\ngpio2 SetInput 20 {"false" if there else "true"}'
def key_reads(when): return f'''python "monitor.Machine['sysbus.i2c0.left'].Mark('{when}: %d key reads' % monitor.Machine['sysbus.pmu'].KeyReads)"'''


def work(when): return f'''python "monitor.Machine['sysbus.i2c0.left'].Mark('{when}: %d instructions' % monitor.Machine['sysbus.cpu'].ExecutedInstructions)"'''


class Run:
    """One Renode process. `log` = (ms, text) of Battery.cs, `uart` = our console."""

    def __init__(self, image, out, name, *steps, before='', parts=PARTS, options=(), limit=600):
        self.folder = out / name
        self.folder.mkdir(parents=True)
        script = self.folder / 'steps.resc'
        script.write_text('\n'.join([parts, EXTRA, before, *steps, mark('end'), PANIC, 'quit']) + '\n')
        began = time.monotonic()
        with (self.folder / 'launcher.log').open('wb') as log:
            process = subprocess.Popen([sys.executable, '-B', BOOT, image, '--output', self.folder / 'run', '--live', '--monitor-script', script, *options],
                                       stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
            print(f'--- {name}: launcher PID {process.pid}', flush=True)
            try:
                # Renode stays in its console when a line of the script fails: look whether it goes on.
                diary, ends = self.folder / 'run/battery.log', began + limit
                while process.poll() is None and time.monotonic() < (ends if diary.exists() else min(ends, began + 120)):
                    time.sleep(.5)
            finally:
                if process.poll() is None:              # only our own launcher; it ends the Renode it started
                    process.terminate()
                    process.wait(15)
        read = lambda file: (self.folder / 'run' / file).read_text(errors='replace') if (self.folder / 'run' / file).exists() else ''
        self.uart = read('uart0.log')
        self.log = [(float(line.split()[0]), line.split(' ', 1)[1]) for line in read('battery.log').splitlines()]
        print(f'    {self.log[-1][0] / 1000 if self.log else 0:.0f} s virtual, {time.monotonic() - began:.0f} s on this Mac')
        check(any(what == 'end' for _, what in self.log), 'the script ran to its end')        # the deep sleep models may write after it

    def at(self, text, after=0.0):
        return next((ms for ms, what in self.log if what == text and ms >= after), None)

    def all(self, pattern, begin=0.0, end=1e12):
        return [(ms, what) for ms, what in self.log if begin <= ms <= end and re.fullmatch(pattern, what)]

    def states(self): return re.findall(r'power: state (\d)', self.uart)


OK, LOW, END, EMPTY, TEMPERATURE = '12345'


def start_line(run_, rest):
    line = next((line for line in run_.uart.splitlines() if 'power: left' in line), '')
    check(f'power: left ok 4000 mV, right ok 4000 mV, 86 %, 25 C, no charger; {rest}' in line, line.strip() or 'no start line of power.c')


def reads_at_once(r, what, limit=150):
    at = r.at(what)
    first = next((ms for ms, _ in r.all('left read', at)), None) if at else None
    check(first is not None and first - at <= limit, f'{what}: the gauges are read {round(first - at) if first else None} ms later')
    return at


def low(image, out):
    """Key, charger, and the end of a trial with a low battery."""
    r = Run(image, out, 'low', run(8), key_reads('before'), run(5), key_reads('after'), 'pmu Key true', run(.1), 'pmu Key false', run(2),
            'pmu Event 8', run(1), mark('low'), cell(8, 3500, 25), run(12), charger(True), run(45), mark('bounce'), 'gpio2 Pulse 20 true 5', run(2),
            charger(False), run(40))
    start_line(r, 'charging OFF, switching off ends the trial')
    reads = [int(re.search(r'(\d+) key reads', what)[1]) for _, what in r.all(r'\w+: \d+ key reads')]
    check(reads[1] == reads[0], f'nobody asks the PMU for the key while nothing happens: {reads[1] - reads[0]} reads in 5 s')
    check(bool(re.search(r'input: event 4 value 1', r.uart)), 'a key press that only the PMU reports arrives as a click, through line 23')
    check('calls for nothing' not in r.uart, 'a calendar event is acknowledged and the line goes on')
    begin, out_ = reads_at_once(r, 'charger in'), reads_at_once(r, 'charger out')
    check(r.states()[:4] == [OK, END, OK, END], f'states {r.states()}: good, low, good on the charger, low again')
    reset = r.at('chip reset')
    check(reset is not None and 20000 <= reset - out_ <= 31000, f'reset {round((reset - out_) / 1000, 1) if reset else None} s after the charger went, and none in 45 s on it')
    check(re.findall(r'power: end (\d)', r.uart) == ['1'], 'reason in the log: back to the old firmware')
    check(not r.all(r'\w+ .*write .*'), 'nothing was written to a gauge')


def warm(image, out):
    """The temperature limit of a trial."""
    r = Run(image, out, 'warm', run(8), mark('54'), cell(82, 4000, 54, ['left']), run(45), mark('56'), cell(82, 4000, 56, ['left']), run(40))
    at, reset = r.at('56'), r.at('chip reset')
    check(reset is not None and 20000 <= reset - at <= 41000, f'reset {round((reset - at) / 1000, 1) if reset else None} s after one cell had 56 degrees, none in 45 s at 54')
    check(r.states() == [OK, TEMPERATURE], f'states {r.states()}')


def idle(image, out):
    """How much the processor has to do while nothing happens, with and without the screen."""
    r = Run(image, out, 'idle', run(9), work('lit'), run(5), work('lit, 5 s later'), run(10), work('dark'), run(20), work('dark, 20 s later'))
    lit, lit2, dark, dark2 = (int(re.search(r': (\d+)', what)[1]) for _, what in r.all('.* instructions'))
    print(f'        instructions a second: {(lit2 - lit) / 5:,.0f} with the screen on, {(dark2 - dark) / 20:,.0f} with the screen off; the model runs 24,000,000')
    check('AP-NUTTX: display 0' in r.uart and 'screen off 0' in r.uart, 'the screen was on, with its pixel supply, and went off')
    check((dark2 - dark) / 20 < 24e6 * .05, 'with the screen off the processor waits more than 95 % of the time')


# As after three requests for the old firmware that led nowhere: RBK! still in the block, three zeros in the count word. The guard then gives up at once.
STUCK = 'sysbus WriteDoubleWord 0x30188024 0x52424b21\nsysbus WriteDoubleWord 0x30188100 0xfffffff8'


def stuck(image, out):
    """A trial image without a way back, with a low and then an empty battery. frame.pgm in its folder is the page of the click at 8 %."""
    r = Run(image, out, 'stuck', run(16), mark('low'), cell(8, 3500, 25), run(30), mark('click'), 'pmu Key true', run(.1), 'pmu Key false', run(30),
            mark('empty'), cell(1, 2950, 25), run(30), mark('click'), 'pmu Key true', run(.1), 'pmu Key false', run(30), before=STUCK)
    check('no way to the recovery: staying up' in r.uart, 'the guard says that this image is stuck')
    check(r.at('chip reset') is None, 'no reset in 120 s low or empty')
    check(r.states() == [OK, END, EMPTY], f'states {r.states()}')
    check(re.findall(r'power: end (\d)', r.uart) == ['4'], f'ends in the log: {re.findall(r"power: end .*", r.uart)}')
    lit = re.findall(r'screen (o\w+ -?\d+)', r.uart)
    check(lit == ['off 0', 'on 0', 'off 0'], f'screen {lit}: goes off by itself, a click at 8 % shows the page for a while, one with empty cells does not')
    check(not r.all(r'\w+ .*write .*'), 'nothing was written to a gauge')


def refuel(image, out):
    """The one trial image that charges: a stuck one, with a low battery, plugged in. Then one gauge talks nonsense."""
    r = Run(image, out, 'refuel', run(16), mark('low'), cell(8, 3500, 25), run(15), charger(True), run(10), mark('50'), cell(9, 3550, 50), run(5), mark('25'),
            cell(9, 3550, 25), run(5), mark('nonsense'), 'i2c0.left Set 0x1a 0', run(10), mark('good'), cell(9, 3550, 25), run(5), charger(False), run(15),
            before=STUCK)
    check('no way to the recovery: staying up' in r.uart, 'the guard says that this image is stuck')
    start_line(r, 'charging on, switching off MISSING')
    begin, fifty, normal, bad, good, gone = (r.at(x) for x in ('charger in', '50', '25', 'nonsense', 'good', 'charger out'))
    check(not r.all('.* write .*', 0, begin), 'nothing is written without a charger')
    for name in ('left', 'right'):
        feeds = [ms for ms, _ in r.all(f'{name} write 00=ffdf', begin, fifty)]
        gaps = [b - a for a, b in zip([begin, *feeds], [*feeds, fifty])]
        check(feeds and max(gaps) < 1000, f'{name}: {len(feeds)} permissions in 10 s, longest gap {max(gaps):.0f} ms (the chip waits 1400)')
        values = [what.split()[-1] for _, what in r.all(f'{name} write (0b|28|2a)=.*', begin, fifty)]
        check(values == ['0b=f007', '2a=e280', '28=039a'], f'{name}, plugged in: {values}')
        values = [what.split()[-1] for _, what in r.all(f'{name} write (0b|28|2a)=.*', fifty, normal)]
        check(values == ['2a=d700', '28=0600'], f'{name}, 50 degrees: {values}')
        late = r.all(f'{name} write 00=ffdf', bad + 600, good)
        check(not late, f'{name}: {len(late)} permissions after the left gauge said 0 mV')
        check(bool(r.all(f'{name} write 00=ffdf', good, good + 1500)), f'{name}: goes on when the left gauge is good again')
        stop = r.all(f'{name} write 0b=7007', gone)
        check(len(stop) == 1 and 1200 <= stop[0][0] - gone <= 2000, f'{name}: manual charging off {round(stop[0][0] - gone) if stop else None} ms after unplugging')
    allowed = {'00=ffdf', '0b=7007', '0b=f007', '28=039a', '28=0600', '2a=d700', '2a=e280', '61=0000', '61=00f9'}
    written = {what.split()[-1] for _, what in r.all(r'\w+ write .*')}
    check(written <= allowed, f'only values that the stock writes: {sorted(written)}')
    check(not r.all('.*(REFUSED|IGNORED|BAD LENGTH|traffic after).*'), 'no write that the chip would not take')
    check(r.at('chip reset') is None, 'no reset')


def charge(image, out):
    """An image that stays: charging, its temperature steps, unplugging, and switching off with an empty battery."""
    r = Run(image, out, 'charge', run(8), charger(True), run(10), mark('50'), cell(82, 4000, 50), run(5), mark('56'), cell(82, 4000, 56), run(5), mark('25'),
            cell(82, 4000, 25), run(5), charger(False), run(25), mark('empty'), cell(1, 2950, 25, ['right']), run(45))
    start_line(r, 'charging on, switching off on')
    begin, fifty, hot, again, gone, empty = (r.at(x) for x in ('charger in', '50', '56', '25', 'charger out', 'empty'))
    check(not r.all('.* write .*', 0, begin), 'nothing is written without a charger')
    for name in ('left', 'right'):
        feeds = [ms for ms, _ in r.all(f'{name} write 00=ffdf', begin, fifty)]
        gaps = [b - a for a, b in zip([begin, *feeds], [*feeds, fifty])]
        check(feeds and max(gaps) < 1000, f'{name}: {len(feeds)} permissions in 10 s, longest gap {max(gaps):.0f} ms (the chip waits 1400)')
        values = [what.split()[-1] for _, what in r.all(f'{name} write (0b|28|2a)=.*', begin, fifty)]
        check(values == ['0b=f007', '2a=e280', '28=039a'], f'{name}, plugged in: {values}')
        values = [what.split()[-1] for _, what in r.all(f'{name} write (0b|28|2a)=.*', fifty, hot)]
        check(values == ['2a=d700', '28=0600'], f'{name}, 50 degrees: {values}')
        late = r.all(f'{name} write 00=ffdf', hot + 600, again)
        check(not late, f'{name}, 56 degrees: {len(late)} permissions after the next turn')
        check(bool(r.all(f'{name} write 00=ffdf', again, again + 2000)), f'{name}, 25 degrees again: goes on')
        stop = [(ms, what) for ms, what in r.all(f'{name} write 0b=7007', gone)]
        check(len(stop) == 1 and 1200 <= stop[0][0] - gone <= 2000, f'{name}: manual charging off {round(stop[0][0] - gone) if stop else None} ms after unplugging')
        check(not r.all(f'{name} write .*', gone + 2100, empty), f'{name}: quiet without a charger')
        ship = r.all(f'{name} write 0b=7087', empty)
        check(len(ship) == 1 and r.all('pmu off', ship[0][0]), f'{name}: cut off {round((ship[0][0] - empty) / 1000, 1) if ship else None} s after one cell was empty, before the PMU')
    check(not r.all('.*(REFUSED|IGNORED|BAD LENGTH|traffic after).*'), f'no write that the chip would not take: {r.all(".*(REFUSED|IGNORED|BAD LENGTH|traffic after).*")[:3]}')
    check(bool(r.at('pmu off')) and r.at('chip reset') is None, 'the PMU switches off and nothing comes after it')


def fails(image, out):
    """An image that stays and whose PMU does not switch off."""
    r = Run(image, out, 'fails', 'pmu SwitchesOff false', run(8), mark('hot'), cell(82, 4000, 56), run(45))
    off, reset = r.at('pmu off'), r.at('chip reset')
    check(off and r.at('pmu off, 100 times') and reset and 400 <= reset - off <= 700, f'after 100 tries, {round(reset - off) if reset and off else None} ms, the chip is reset')
    check(not r.all('.* write .*'), 'too warm is no reason to cut a cell off')


def sleeping(image, out):
    """--deep-sleep: deep sleeps happen when nothing holds them, the timer and each input wakes. The diary has `woken by` lines with the
    interrupt lines that were pending."""
    r = Run(image, out, 'sleeping', *([switch_on(image)] if DEEP_ON else []), run(30), mark('quiet'), run(10), mark('key'), 'pmu Key true', run(.1), 'pmu Key false', run(20), mark('charger'),
            charger(True), run(5), charger(False), run(20), mark('fold'), 'gpio0 SetInput 0 true', run(5), 'gpio0 SetInput 0 false', run(20),
            mark('button'), 'gpio0 Pulse 1 false 120', run(20), mark('crown'), 'i2c0.ots Rotate 400', run(20))
    quiet, key, power, fold, button, crown = (r.at(x) for x in ('quiet', 'key', 'charger in', 'fold', 'button', 'crown'))
    sleeps = r.all('deep sleep', quiet, key - 1)
    wakes = [what for _, what in r.all('woken by.*', quiet, key - 1)]
    check(len(sleeps) >= 4, f'deep sleeps in 10 quiet seconds: {len(sleeps)}')
    check(bool(wakes) and all(' 59' in what for what in wakes), f'they end with the timer, line 59: {sorted(set(wakes))[:4]}')
    check(not r.all('deep sleep without a wake-up line'), 'never without a line that wakes')
    check(not r.all('watchdog.*'), 'the watchdog is fed between the sleeps')
    for name, at, line in (('key, PMU', key, ' 23'), ('charger', power, None), ('fold', fold, None), ('button', button, None), ('crown', crown, None)):
        first = next((what for ms, what in r.all('woken by.*', at or 0, (at or 0) + 1000)), '')
        check(bool(first) and (line is None or line in first), f'{name}: woken by{first[8:] or " nothing"}')
    check(r.at('chip reset') is None, 'no reset')


def backstop(image, out):
    """An image built with --define SLEEP_LEAVE_OUT=59: the timer is left out of the wake masks, and nothing else comes. The watchdog's
    first expiry must end it, our handler resets."""
    r = Run(image, out, 'backstop', run(60))
    first = r.at('deep sleep without a wake-up line') or r.at('deep sleep')
    expiry, reset = r.at('watchdog first expiry'), r.at('chip reset')
    check(first is not None, 'it went to sleep with the timer left out')
    check(expiry is not None and first is not None and expiry - first <= 8200, f'the watchdog\'s first expiry {round((expiry - first) / 1000, 1) if expiry and first else None} s later')
    check(reset is not None and expiry is not None and reset - expiry < 50, 'our handler resets the chip')
    second = r.at('watchdog second expiry: reset')
    check(second is None or (reset is not None and second > reset), 'before the watchdog\'s second expiry')      # after the halt it runs on in the model


def symbols(image):
    names = subprocess.run(['arm-none-eabi-nm', image.parent / 'ap-nuttx.elf'], check=True, capture_output=True, text=True).stdout
    return {line.split()[-1]: int(line.split()[0], 16) for line in names.splitlines() if len(line.split()) == 3}


def alias(address):
    """Our RAM is mapped for the processor only at 0x20000000; the monitor reaches the same memory at 0x21000000 (best1700-ap.repl)."""
    return address - 0x20000000 + 0x21000000


STATE_ON = 61                                           # offsetof(struct sleep_status, on); the test_wake words at 88 and 92


def switch_on(image):
    """Deep sleep switched on as kind 7 {"deep_sleep":1} does it, for an image built with --sleep-test (off at its start). Here by writing
    the flag, at nx_start, after the start has cleared the RAM: the switch's own conditions are tested in sleep_compare.py."""
    names = symbols(image)
    return f'cpu AddHook {names["nx_start"]:#x} "machine.SystemBus.WriteByte({alias(names["sleep_state"]) + STATE_ON:#x}, 1)"'


def test(image, out, stops=False, neither=False):
    """An image built with --sleep-test: deep sleep off from the start; armed as trial.py arms it (here by writing the flag that report
    kind 7 sets), the next deep sleep has only the watchdog and the 30 s timer as wake-up. In this model the watchdog counts on, so its
    first expiry wakes the core after 8 s; that expiry is taken back and the run goes on, with SW, the seconds and the watchdog's bit in
    the record's note. Then deep sleep is switched on (the flag of kind 7 {"deep_sleep":1}) and the usual deep sleeps follow.
    stops: the watchdog stands still in deep sleep, the timer wakes it after 30 s, and deep sleep stays off.
    neither: the timer's line does not wake it either: nothing ends the sleep (on the glasses: the owner's crown hold)."""
    names = symbols(image)
    model = []
    if stops or neither:
        model.append("python \"d = monitor.Machine['sysbus.deepSleep']; d.Watchdog = monitor.Machine['sysbus.watchdog']; d.WatchdogStops = True\"")
    if neither:
        model.append("python \"monitor.Machine['sysbus.deepSleep'].IgnoreLine = 59\"")
    state = alias(names['sleep_state'])
    test_wake = ("python \"b = monitor.Machine.SystemBus; monitor.Machine['sysbus.i2c0.left'].Mark('test_wake %08x %08x' % "
                 f"(b.ReadDoubleWord({state + 88:#x}), b.ReadDoubleWord({state + 92:#x})))\"")
    name = 'test-neither' if neither else 'test-stopped' if stops else 'test'
    r = Run(image, out, name, *model, run(25), mark('armed'), f'sysbus WriteByte {alias(names["test_armed"]):#x} 1', run(35), test_wake,
            mark('switched on'), f'sysbus WriteByte {state + STATE_ON:#x} 1', run(20))
    at, on = r.at('armed'), r.at('switched on')
    check(not r.all('deep sleep', 0, at), f'off from the start: no deep sleep before the test ({len(r.all("deep sleep", 0, at))})')
    first = next((ms for ms, what in r.all('deep sleep', at)), None)
    check(first is not None, 'the test went to sleep after it was armed')
    woke = next(((ms, what) for ms, what in r.all('woken by.*', first or at)), (None, ''))
    words = next((what.split()[1:] for _, what in r.all('test_wake .*')), ['', ''])
    if neither:
        check(woke[0] is None or woke[0] > on, f'neither line wakes it: still asleep {round((on - first) / 1000, 1) if first else None} s later')
        check(r.at('chip reset') is None, "no reset: on the glasses the owner's crown hold ends it")
        return
    check(int(words[1 if stops else 0] or '0', 16) >> (27 if stops else 10) & 1, f'kind 5 "test_wake" {words}: the line that woke the test sleep')
    if stops:                                           # the watchdog stands still in deep sleep: the 30 s timer must end it
        check(woke[0] is not None and first is not None and 29800 <= woke[0] - first <= 30300 and ' 59' in woke[1],
              f'a watchdog that stands still: the timer woke it {round((woke[0] - first) / 1000, 1) if woke[0] and first else None} s later: {woke[1]}')
        check(r.at('chip reset') is None and not r.all('watchdog.*'), 'no reset, no expiry: the run goes on and tells it')
        check(not r.all('deep sleep', (woke[0] or 0) + 1, on), 'deep sleep stays off afterwards')
        return
    # the watchdog counts from its last feed, which came before the sleep: at most 8 s after the sleep began
    check(woke[0] is not None and first is not None and 0 < woke[0] - first <= 8300 and ' 10' in woke[1],
          f'the watchdog woke it {round((woke[0] - first) / 1000, 1) if woke[0] and first else None} s later: {woke[1]}')
    check(r.at('chip reset') is None and r.at('watchdog second expiry: reset') is None, 'the expiry was taken back: no reset, the run goes on')
    check(not r.all('deep sleep', (woke[0] or 0) + 1, on), 'off again after the test, until it is switched on')
    later = r.all('deep sleep', on)
    check(len(later) > 10, f'switched on: deep sleeps as usual: {len(later)} in 20 s')


SLEEPING = {'sleeping': sleeping}
TRIAL, STAYS = {'low': low, 'warm': warm, 'stuck': stuck, 'refuel': refuel, 'idle': idle}, {'charge': charge, 'fails': fails}


def main():
    global EXTRA
    image, out = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    data = (image / 'nuttx_ap.bin').read_bytes()
    profile = re.search(rb'PROFILE=([^\n\0]*)', data)[1].decode()
    tests = dict(STAYS if 'CONFIRM' in profile else TRIAL)
    if b'\nSLEEP=DEEP' in data:
        EXTRA = SLEEP
        tests.update(SLEEPING)
        tests.update({'backstop': backstop, 'test': test, 'test-stopped': lambda i, o: test(i, o, True)})      # by name: images of their own
        profile += ', deep sleep' + (', SLEEP=DEEP-TEST' if b'\nSLEEP=DEEP-TEST' in data else '')
        if b'\nSLEEP=DEEP-TEST' in data:
            tests.update({'test': test, 'test-stopped': lambda i, o: test(i, o, True), 'test-neither': lambda i, o: test(i, o, neither=True)})
    global DEEP_ON
    names = [a for a in sys.argv[3:] if not a.startswith('--')]
    DEEP_ON = 'SLEEP=DEEP-TEST' in profile                 # sleeping: deep sleep switched on at the start, as trial.py does after the test
    if '--deep-on' in sys.argv and DEEP_ON:
        EXTRA += '\n' + switch_on(image)                  # every scenario with deep sleep on from the start
        profile += ', switched on at the start'
    print(f'{image}: {profile}')
    for name in names or [name for name in tests if name not in ('backstop', 'test', 'test-stopped', 'test-neither')]:
        tests[name](image, out)
    print('FAIL' if failures else 'PASS')
    return bool(failures)


if __name__ == '__main__':
    sys.exit(main())
