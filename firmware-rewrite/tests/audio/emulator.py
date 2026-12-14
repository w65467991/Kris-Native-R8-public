#!/usr/bin/env python3
"""The whole image in the emulator: the phone opens the microphone stream, hears it and closes it.

  emulator.py IMAGE OUT [--port 47881] [--no-codec | --slow]

IMAGE: nuttx_ap.bin of build_nuttx.py; OUT: a new directory. Run it with lens-native/bench/.venv/bin/python and hold the emulator
lock. Phone, flash and link are those of tests/bt/emulator.py; Microphones.cs is the codec that the emulator does not have, and
tests/display/emulator_ui.py knows the two parts that the display needs.

Every microphone gets tones of its own: the wearer 300 Hz by bone conduction, somebody in front 800 Hz in the first half of every
second, somebody at the left 1900 Hz all the time (louder and 7 samples earlier at the left; "ahead" learns to remove it while the
front one is silent), the microphone nobody uses 3000 Hz.

  sound       each kind of stream: answers, numbers of the messages, rate, all off after the close; then app.swift, the app's own
              decoder: which tone is how loud in which channel
  silence     the codec gives no more samples in the middle of a stream: the driver starts it again, the numbers go on
  pace        the codec gives a sixth of the samples: after a second the driver switches it off and on, and the stream goes on. It gives
              twice as many, also after that: the stream ends with an error of its own. The next one works
  repeat      20 times open, sound, close
  disconnect  the link ends in the middle of a stream, by the phone and by a timeout: all off, nothing is sent to the next
              connection until it asks, then the stream works
  display     pictures through the link beside a running 2-channel stream: each one is on both lenses, no sound is missing
  fold        folding closes the stream, and while folded it is refused

--no-codec leaves Microphones.cs out: a request must end in an error, and the link must go on.
--slow runs the processor at 24 million instructions a second, too few for a stream of two channels in 20 ms packets. Sound is lost then,
but the link must answer and the stream must close; one channel must work. The other runs have 40 million: the chip's 52 MHz with a quarter
of the cycles lost to the memories, which is a guess.

It shows that the parts fit together in the image. Nothing here says anything about the real microphones: Microphones.cs gives samples
because audio.c sets the bits that it looks at. Time in the emulator is not time on the chip."""
import asyncio
import importlib.util
import json
import math
import os
import re
from pathlib import Path
import struct
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


bt = load('bt_emulator', HERE.parent / 'bt/emulator.py')
NO_CODEC = '--no-codec' in sys.argv or 'AUDIO_NO_CODEC' in os.environ       # the environment: for the process that runs Renode
SLOW = '--slow' in sys.argv or 'AUDIO_SLOW' in os.environ
CASES = [('around-60', {'rc': 1, 'ch': 2, 'pickup': 'around', 'rate': 2, 'lag': 500}, 60), ('ahead-40', {'rc': 1, 'ch': 2, 'pickup': 'ahead', 'rate': 1}, 40),
         ('around-20', {'rc': 1, 'ch': 2, 'pickup': 'around', 'rate': 0, 'flags': 1}, 20), ('ahead-mono', {'rc': 1}, 60)]


def sound():
    """One second of the five channels: left, right, right 2, front, bone."""
    def tone(hz, level, i): return 32768 * 10 ** (level / 20) * math.sqrt(2) * math.sin(2 * math.pi * hz * i / 16000)
    front = [tone(800, -24, i) if i < 8000 else 0 for i in range(16000)]            # over the whole second: -30
    rows = [(front[i] + tone(1900, -30, i + 7), front[i] + tone(1900, -36, i), tone(3000, -30, i), front[i] / 2, tone(300, -24, i))
            for i in range(16000)]
    return b''.join(struct.pack('<5h', *(round(v) for v in row)) for row in rows)


plain_flash = bt.flash


def flash(folder):
    lines = plain_flash(folder) + load('emulator_ui', HERE.parent / 'display/emulator_ui.py').PARTS
    if not SLOW: lines.append('cpu PerformanceInMips 40')           # boot-ap.py has set 24
    if NO_CODEC: return lines
    (folder / 'sound.pcm').write_bytes(sound())
    # An image built with --dsp starts the codec once more at boot, when it falls back to the microphones alone after the
    # DSP ladder (no emulator here has a DSP that answers): the cases' codec starts then come one later.
    boot = 1 if re.search(rb'(?<![A-Z_])DSP=1(?![0-9])', (folder / 'nuttx_ap.bin').read_bytes()) else 0
    return lines + [f'include @{HERE}/Microphones.cs', 'machine LoadPlatformDescriptionFromString "codec: Miscellaneous.Microphones @ sysbus 0x50300000"',
                    f'sysbus.codec Load @{folder / "sound.pcm"}'] + ([] if SLOW else [
                        f'sysbus.codec SilentStart {len(CASES) + 1 + boot}',            # and the one after it is right: "silence"
                        *(f'sysbus.codec Pace {len(CASES) + boot + start} {samples}' for start, samples in ((3, 2667), (5, 32000), (6, 32000)))])      # "pace"


def number(message):
    """Field 5 of a type 59 message; protobuf leaves a zero out."""
    size, at, shift = 0, 5, 0
    while True:
        size, shift, at = size | (message[at] & 127) << shift, shift + 7, at + 1
        if message[at - 1] < 128: break
    at += size
    if at == len(message) or message[at] != 0x28: return 0
    value, shift, at = 0, 0, at + 1
    while True:
        value, shift, at = value | (message[at] & 127) << shift, shift + 7, at + 1
        if message[at - 1] < 128: return value


class Session:
    def __init__(self, client, options, results, note):
        self.client, self.options, self.note, self.rows = client, options, note, results.setdefault('rounds', [])
        self.start = time.monotonic()

    @property
    def sounds(self): return self.client.pipe.queue(0x0d)           # a new connection may make a new one

    def drain(self, business=0x0d):
        queue, out = self.client.pipe.queue(business), []
        while not queue.empty(): out.append(queue.get_nowait())
        return out

    async def request(self, data): await self.client.pipe.rnlink(0x0d, self.client.s.envelope(58, data))

    async def report(self):                             # kind 2: microphones and stream
        answer = await self.client.ask(0xf3, self.client.s.envelope(2, {}))
        return json.loads(answer[answer.index(b'{'):answer.rindex(b'}') + 1])

    async def close(self):
        """Closes the stream; returns how many sound messages came after it was over, and the report."""
        await self.request({'rc': 2})
        await self.report()                             # what was under way is here now
        await asyncio.sleep(0.3)
        self.drain()
        await asyncio.sleep(0.7)
        return len(self.drain()), await self.report()

    async def frames(self, count, timeout=10):
        return [await asyncio.wait_for(self.sounds.get(), timeout) for _ in range(count)]

    def row(self, name, ok, **fields):
        self.rows.append(dict(name=name, ok=bool(ok), **fields))
        self.note(**self.rows[-1])

    async def sound(self):
        for name, request, length in CASES:
            self.drain(), self.drain(0xf0)
            await self.request(request)
            begin = time.monotonic()
            await asyncio.sleep(12)
            frames, seconds = self.drain(), time.monotonic() - begin
            report = await self.report()
            answers = [a.hex() for a in self.drain(0xf0)]
            after, closed = await self.close()
            (self.options.out / f'{name}.messages').write_bytes(b''.join(struct.pack('<H', len(f)) + f for f in frames))
            self.row(name, len(frames) > 60 and after == 0 and report['mic']['alive'] == 31 and report['mic']['on'] and off(closed) and whole(report),
                     frames=len(frames), per_s=round(len(frames) / seconds, 1), after_close=after, answers=answers, report=report)

    async def silence(self):
        self.drain()
        await self.request(CASES[0][1])
        frames = await self.frames(80)                  # 4.8 s, silent from 2 s on until the driver starts them again
        report = await self.report()
        _, closed = await self.close()
        numbers = [number(f) for f in frames]
        self.row('silence', report['stream']['restarts'] == 1 and report['stream']['open'] and numbers == list(range(80)) and off(closed), report=report)

    async def pace(self):
        self.drain()
        await self.request(CASES[0][1])
        frames = await self.frames(60)                  # 3.6 s
        report = await self.report()
        _, closed = await self.close()
        mic, numbers = report['mic'], [number(f) for f in frames]
        self.row('pace, a sixth', whole(report) and mic['on'] and abs(mic['wrong'] - 2667) < 40 and all(abs(hz - 16000) < 160 for hz in mic['hz'])
                 and numbers == list(range(60)) and off(closed), report=report)
        await self.request(CASES[0][1])
        await asyncio.sleep(6)
        sounds = len(self.drain())
        report = await self.report()
        mic = report['mic']
        self.row('pace, the double, twice', sounds and not report['stream']['open'] and not mic['on'] and mic['error'] == 8 and report['stream']['restarts'] == 0
                 and abs(mic['wrong'] - 32000) < 400 and abs(mic['hz'][0] - 32000) < 400, sounds=sounds, report=report)
        await self.request(CASES[0][1])
        frames = await self.frames(30)
        report = await self.report()
        _, closed = await self.close()
        self.row('pace, the next one', report['mic']['wrong'] == 0 and whole(report) and [number(f) for f in frames] == list(range(30)) and off(closed), report=report)

    async def repeat(self):
        good, first = 0, None
        for turn in range(20):
            self.drain()
            await self.request(CASES[turn % len(CASES)][1])
            frames = await self.frames(5)
            during = await self.report()
            _, closed = await self.close()
            wanted = [0] * 5 if CASES[turn % len(CASES)][0].endswith('mono') else list(range(5))
            good += [number(f) for f in frames] == wanted and during['mic']['on'] == 1 and during['mic']['error'] == 0 and off(closed)
            if not good == turn + 1 and first is None: first = dict(turn=turn, numbers=[number(f) for f in frames], during=during, closed=closed)
        self.row('repeat', good == 20, good=good, first_bad=first)

    async def disconnect(self):
        for how in ('idle', 'vanish'):                  # the phone ends it; the phone is out of reach
            self.drain()
            await self.request(CASES[2][1])
            await self.frames(60)
            seconds, _ = await self.client.drop(how)
            await self.client.register()
            self.drain()
            await asyncio.sleep(2)
            stray, after = len(self.drain()), await self.report()
            await self.request(CASES[0][1])
            frames = await self.frames(10)
            _, closed = await self.close()
            self.row(f'disconnect, {how}', stray == 0 and off(after) and [number(f) for f in frames] == list(range(10)) and off(closed),
                     back_after_s=seconds, stray=stray, after=after)

    async def display(self):
        s, pipe = self.client.s, self.client.pipe
        pattern = s.test_pattern()
        pictures = [pattern, [15 - v for v in pattern]]
        await pipe.bench({'crown': 10})                 # since 206 the first report only arms the crown, as the stock's rule does
        await asyncio.sleep(1)
        await pipe.bench({'crown': 400})                # wakes the screen if it is off
        await asyncio.sleep(1)
        self.drain(), self.drain(0xf0)
        await self.request(CASES[2][1])
        await self.frames(20)
        sounds, acks, matches, screen, queue = 20, [], [], [], pipe.queue(0xf0)

        async def wait_for(kind, timeout=10):
            while True:
                answer = s.describe(await asyncio.wait_for(queue.get(), timeout))
                if answer['kind'] == '0xa9': screen.append(answer['raw'][:12])
                if answer['kind'] in kind: return answer
        await pipe.rnlink(0xf0, bytes([s.PKT_CONTROL, pipe.sequence & 255, s.CTRL_PAGE_OPEN]))
        opened = await wait_for(['PAGE'])
        # As the app does it: the screen stays on. By itself it goes off 15 s after the last press, and then the last picture is not shown.
        await pipe.rnlink(0xf0, bytes([s.PKT_CONTROL, pipe.sequence & 255, 0xa2, 1, 0, 0, 0]))
        for turn in range(12):
            pixels = pictures[turn % 2]
            message = bytes([s.MSG_RASTER_FULL]) + s.rle_encode(pixels)
            record = struct.pack('<BHH', 9, len(message), s.crc16_ccitt_false(message)) + message
            pieces, stream = [record[i:i + 240] for i in range(0, len(record), 240)], (pipe.sequence + 1) & 255
            begin = time.monotonic()
            for i, piece in enumerate(pieces):
                flags = s.PKT_LENS | (s.PKT_RESET if i == 0 else 0) | (s.PKT_END if i == len(pieces) - 1 else 0)
                await pipe.rnlink(0xf0, bytes([flags, stream]) + piece)
            acks.append((await wait_for(['ACK', 'NACK']))['kind'])
            spent = time.monotonic() - begin
            await asyncio.sleep(1)
            seen = await asyncio.to_thread(s.compare, self.options.out / 'frame.pgm', pixels)
            matches.append([round(spent, 2), seen['left']['match'], seen['right']['match']])
        during = await self.report()
        await pipe.rnlink(0xf0, bytes([s.PKT_CONTROL, pipe.sequence & 255, s.CTRL_PAGE_CLOSE]))
        await wait_for(['PAGE'])
        frames = self.drain()
        _, closed = await self.close()
        numbers = [number(f) for f in frames]
        self.row('display', opened['state'] == 1 and acks == ['ACK'] * 12 and all(min(m[1:]) >= 0.98 for m in matches) and len(numbers) > 100
                 and numbers == list(range(sounds, sounds + len(numbers))) and whole(during) and off(closed),
                 sounds=len(numbers), acks=acks, seconds_and_match_left_right=matches, screen=screen, report=during)

    async def fold(self):
        pipe = self.client.pipe
        self.drain(), self.drain(0xf0)
        await self.request(CASES[0][1])
        await self.frames(10)
        await pipe.bench({'hinge': 'fold'})
        await asyncio.sleep(2)
        self.drain()
        await asyncio.sleep(1)
        stray, folded = len(self.drain()), await self.report()
        await self.request(CASES[0][1])
        await asyncio.sleep(1)
        refused, events = len(self.drain()), [a.hex() for a in self.drain(0xf0)]
        await pipe.bench({'hinge': 'open'})
        await asyncio.sleep(2)
        await self.request(CASES[0][1])
        await self.frames(10)
        _, closed = await self.close()
        self.row('fold', stray == 0 and off(folded) and refused == 0 and off(closed), events=events)

    async def slow(self):
        self.drain()
        await self.request({'rc': 1, 'ch': 2, 'pickup': 'ahead', 'rate': 0})
        seconds, reports = [], []
        for _ in range(8):
            await asyncio.sleep(1)
            begin = time.monotonic()
            reports.append(await self.report())
            seconds.append(round(time.monotonic() - begin, 2))
        sounds = len(self.drain())
        after, closed = await self.close()
        self.row('too slow, 2 channels', reports[-1]['stream']['late'] > 20 and reports[-1]['stream']['open'] and sounds > 60 and after == 0 and off(closed),
                 sounds=sounds, answers_after_s=seconds, report=reports[-1])
        await self.request({'rc': 1})
        await asyncio.sleep(8)
        sounds, report = len(self.drain()), await self.report()
        after, closed = await self.close()
        self.row('slow, 1 channel', whole(report) and sounds > 60 and after == 0 and off(closed), sounds=sounds, report=report)

    async def no_codec(self):
        for turn in range(3):
            self.drain()
            await self.request(CASES[0][1])
            await asyncio.sleep(1)
            report = await self.report()
            self.row('no codec', not self.drain() and not report['stream']['open'] and report['mic']['error'] != 0 and not report['mic']['on'], report=report)


def off(report): return not report['mic']['on'] and not report['stream']['open'] and report['mic']['error'] == 0
def whole(report): return report['mic']['lost'] == 0 and report['stream']['dropped'] == 0 and report['stream']['restarts'] == 0


async def session(options, results, note):
    client = bt.Client(options.port, note)
    await client.open()
    await client.register()
    it = Session(client, options, results, note)
    results['report_before'] = await it.report()
    for part in [it.no_codec] if NO_CODEC else [it.slow] if SLOW else [it.sound, it.silence, it.pace, it.repeat, it.disconnect, it.display, it.fold]:
        try:
            await part()
        except (asyncio.TimeoutError, KeyError, ValueError) as error:
            it.row(part.__name__, False, error=f'{type(error).__name__}: {error}')
    results['ident'] = client.s.describe(await client.ask(0xf0, bytes([0x10, 1, 1])))
    results['link'] = await client.report()
    note(step='end', ident=results['ident'].get('name'), link=results['link'])
    client.close()


def decode(out):
    """The app's own files read and decode what came over the link."""
    files = load('audio_run', HERE / 'run.py').APP_FILES
    (out / 'main.swift').write_bytes((HERE / 'app.swift').read_bytes())
    subprocess.run(['swiftc', '-O', '-suppress-warnings', '-o', out / 'app', out / 'main.swift', HERE / 'app_rest.swift', *files], check=True)
    return subprocess.run([out / 'app', out, 'tones', *(f'{name}:{length}' for name, _, length in CASES)]).returncode


if __name__ == '__main__':
    bt.flash, bt.session = flash, session
    if '--no-codec' in sys.argv:
        sys.argv.remove('--no-codec')
        os.environ['AUDIO_NO_CODEC'] = '1'
    if '--slow' in sys.argv:
        sys.argv.remove('--slow')
        os.environ['AUDIO_SLOW'] = '1'
    if '--port' not in sys.argv: sys.argv += ['--port', '47881']
    sys.path.append(str(HERE.parent / 'bt'))
    sys.modules['emulator'] = bt                                    # bt/app.py imports it by this name, which this file has too
    try:
        bt.main()
    except SystemExit as end:
        if end.code or NO_CODEC or SLOW or '--boot' in sys.argv: raise
    sys.exit(decode(Path(sys.argv[2]).resolve()))
