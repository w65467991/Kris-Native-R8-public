#!/usr/bin/env python3
"""Our image behind the stock's second stage with a radio, a phone and a codec at once: the analog set-up, then Bluetooth, then the microphones.

together.py IMAGE WORK [--second-stage 1.0.7.15] [--port 47956] [--entry-201]       Python of lens-native/bench/.venv. IMAGE: a build's folder; WORK: a new one

--entry-201: from the state that image 201 met on the owner's glasses (emulate.py --entry-201). Then the analog set-up must refuse at its DLL test, write
nothing and say so in the log and to the phone ("undone"), and everything after it must work on the second stage's settings as before.

The tests of the areas start the image without the second stage, where the analog set-up finds other values than it knows and does nothing. Here it acts, and
what comes after it has to live with that. Looks at: the eight registers it may write and no other, the clocks before and after, the same from the phone's report
(kind 3), the radio's start, a stream of two channels with the numbers and the pace of its sound, and no flash operation by our image.
The models do not know what a supply or a trim does: this is about the code, not about the radio.

Takes no lock: whoever starts it holds the one for the emulator."""

import argparse
import asyncio
import importlib.util
import json
from pathlib import Path
import struct
import sys
import threading
import time

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / 'storage')]
import emulate  # noqa: E402
import start as glasses  # noqa: E402
import wayback  # noqa: E402

ANALOG = emulate.RECORD + 0x158          # struct analog_boot (bsp/analog.h) in struct boot_record
DONE = 11                                # its stage
WANTED = ['2c16 0800 1000 1000', '2c18 4000 8200 8200', '2c2b 0444 0888 0888', '2c2a 0000 0124 0124', '2c15 4000 8000 8000', '2c28 0444 0888 0888',
          '5089 0000 0f00 0f00', '0047 8484 aeae aeae', '0075 4084 40ae 40ae']         # as the stock's AP has them, power chip 6 without a correction in its fuses (docs/hw/bt.md section 2)


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Phone(threading.Thread):
    """Connects, asks, listens to the microphones for some seconds. `seen` = what came."""

    def __init__(self, audio, port, log, stop):
        super().__init__(daemon=True)
        self.audio, self.port, self.log, self.stop, self.seen = audio, port, log, stop, {}

    def run(self):
        try:
            asyncio.run(asyncio.wait_for(self.talk(), 150))
        except Exception as error:
            self.seen['error'] = f'{type(error).__name__}: {error}'
        self.stop.write_text('done')

    async def talk(self):
        client = self.audio.bt.Client(self.port, lambda **words: self.log.write(json.dumps(words, default=str) + '\n'))
        await client.open()
        await client.register()

        async def report(kind):
            answer = await client.ask(0xf3, client.s.envelope(kind, {}))
            return json.loads(answer[answer.index(b'{'):answer.rindex(b'}') + 1])
        self.seen.update(link=await report(1), boot=await report(3))
        session = self.audio.Session(client, None, {}, lambda **words: None)
        await session.request(self.audio.CASES[0][1])
        frames = await session.frames(60, 20)
        self.seen.update(sound=await report(2), numbers=[self.audio.number(frame) for frame in frames])
        self.seen['after_close'], self.seen['closed'] = await session.close()
        client.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('image', type=Path)
    parser.add_argument('work', type=Path)
    parser.add_argument('--second-stage', choices=list(glasses.RECOVERY), default='1.0.7.22')
    parser.add_argument('--port', type=int, default=47956)
    parser.add_argument('--entry-201', action='store_true', help='start from the entry state of 201 on the glasses')
    args = parser.parse_args()
    sys.argv = sys.argv[:1]
    audio, parts = load('audio_emulator', HERE.parent / 'audio/emulator.py'), load('emulator_ui', HERE.parent / 'display/emulator_ui.py').PARTS
    bench = emulate.Bench(args.work)
    flash = glasses.base(bench.work / 'glasses', recovery=args.second_stage)
    state = bench.glasses('trial', (args.image / 'sim-image/nuttx_ap.bin').read_bytes(), folder=flash)
    (bench.work / 'sound.pcm').write_bytes(audio.sound())
    codec = [f'include @{HERE.parent}/audio/Microphones.cs', 'machine LoadPlatformDescriptionFromString "codec: Miscellaneous.Microphones @ sysbus 0x50300000"',
             f'sysbus.codec Load @{bench.work}/sound.pcm', 'cpu PerformanceInMips 40']
    stop, loop = bench.work / 'stop', 'elapsed < limit and chip.StopReason =='
    assert wayback.LOOP.count(loop) == 1
    emulate.chain.LOOP = wayback.LOOP.replace(loop, f'not System.IO.File.Exists({str(stop)!r}) and {loop}')
    begin = time.time()
    with (bench.work / 'talk.jsonl').open('w') as log, wayback.phone_link(bench.work / 'phone', args.port) as path:
        phone = Phone(audio, args.port, log, stop)
        phone.start()
        report = bench.run('together', state, milliseconds=120000, extra=[*wayback.OURS, *parts, *codec, *(emulate.ENTRY_201 if args.entry_201 else [])],
                           env={'RAYNEO_HCI_SOCKET': path})
        phone.join(30)
    seen, at = phone.seen, ANALOG
    (bench.work / 'seen.json').write_text(json.dumps(seen, indent=1, default=str))
    result, stage, intact, *words = struct.unpack_from('<iIIIIII', report['sram'], at)
    entries = ['%04x %04x %04x %04x' % struct.unpack_from('<4H', report['sram'], at + 28 + 8 * i) for i in range(16)]
    entries = [entry for entry in entries if entry != '0000 0000 0000 0000']
    told = seen.get('boot', {}).get('now', seen.get('boot', {})).get('analog', {})
    mic, stream = seen.get('sound', {}).get('mic', {}), seen.get('sound', {}).get('stream', {})
    checks = {
        'the phone was through': 'closed' in seen,
        'analog set-up done': (result, stage) == (0, DONE),
        'the eight registers, no other': entries == WANTED,
        'clock word and DLL as before': words[0] == words[1] and words[2] == words[3],
        "the phone's report says the same": (told.get('state'), told.get('result'), told.get('stage'), told.get('set')) == ('stock', 0, DONE, WANTED),
        # Every delay is good enough for the model's PSRAM, so both searches see the whole map: the second stage's own one and ours have to choose the same
        "PSRAM's delays": len({word for pair in told.get('delay', ['0 1']) for word in pair.split()}) == 2 and all(len(set(pair.split())) == 1 for pair in told['delay'])
                          and told['wrong'] == [0, 0, -1] and told['window'] == [0, 8, 0, 8] and set(told['works'].split()) == {'01ff'},
        'sound without a gap': seen.get('numbers') == list(range(60)) and stream.get('dropped') == stream.get('restarts') == mic.get('lost') == 0,
        'its pace': mic.get('wrong') == 0 and all(abs(hz - 16000) < 160 for hz in mic.get('hz', [0])),
        'all off after the close': seen.get('after_close') == 0 and not seen.get('closed', {'mic': {'on': 1}})['mic']['on'],
    }
    if args.entry_201:
        emulate.ENTRY[:] = emulate.ENTRY_201
        for text in ('analog set-up done', 'the eight registers, no other', "the phone's report says the same", "PSRAM's delays"):
            del checks[text]
        checks.update({
            'refused at the DLL test, nothing written': (result, stage, intact, entries, words) == (-3, 0, 1, [], [0x20, 0x20, 0x0081e702, 0x0081e702]),
            "the phone's report says undone": (told.get('state'), told.get('result'), told.get('stage')) == ('undone', -3, 0),
        })
    problems = bench.common(report) + emulate.entry_problems(report) + [text for text, good in checks.items() if not good]
    print(f'second stage {args.second_stage}, {time.time() - begin:.0f} s; result {result}, stage {stage}, intact {intact}, DLL {words[0]} {words[1]}, clock {words[2]:x} {words[3]:x}')
    print(*('  ' + entry for entry in entries), sep='\n')
    print('  PSRAM', {key: told.get(key) for key in ('range', 'delay', 'window', 'wrong', 'us')})
    print('  link', seen.get('link'), '\n  sound', mic, stream, '\n ', seen.get('error', 'no error at the phone'))
    bench.verdict('together', report, problems)
    return bool(problems)


if __name__ == '__main__':
    sys.exit(main())
