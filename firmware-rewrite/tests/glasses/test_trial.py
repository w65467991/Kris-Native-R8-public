#!/usr/bin/env python3
"""trial.py against glasses that are 100 lines of Python: whom it refuses, what it can say, breaks, the way back. No emulator; about eight minutes.

The steps themselves need the real image: rehearse.py."""

import asyncio
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import time
from types import SimpleNamespace
import zlib

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import trial  # noqa: E402
from relay import Relay  # noqa: E402
wire = trial.wire
def free_ports(n):
    """Ports nothing listens on now, so a second run on this Mac (the SDK session's verification) does not meet this one."""
    import socket
    held = [socket.socket() for _ in range(n)]
    for sock in held: sock.bind(('127.0.0.1', 0))
    ports = tuple(sock.getsockname()[1] for sock in held)
    for sock in held: sock.close()
    return ports


PORTS = free_ports(2)                                   # relay, glasses
NAME = bytes.fromhex('02524e000001')


class D3Phone:
    up = True

    def __init__(self, mode):
        self.mode, self.command, self.polls = mode, None, 0

    async def ask(self, business, kind, data=None, seconds=8):
        assert business == trial.REPORT and kind == trial.MICROPHONES and seconds <= 8
        if data:
            assert self.command is None               # no resend of the original command
            self.command = data
        self.polls += 1
        if self.mode == 'missing':
            await asyncio.sleep(60)
        if self.mode == 'slow':
            await asyncio.sleep(0.12)
        state, request = self.command['d3'], self.command['request']
        if self.mode == 'late' and self.polls <= 2:
            return dict(trial=dict(state='end', pending=state, request=request ^ 1, error=-5, left_ms=0)), b''
        return dict(trial=dict(state=state, pending=state, request=request, error=0, left_ms=19000)), b''


async def test_d3():
    run = object.__new__(trial.Trial)
    run.pipe = D3Phone('late')
    report = await run.d3_state(time.monotonic() + 3, 'mono', 20)
    assert report['trial']['state'] == 'mono' and run.pipe.polls == 3
    print('ok      D3 ignores the preceding request’s late error', flush=True)

    run.pipe = D3Phone('missing')
    start = time.monotonic()
    try:
        await run.d3_state(start + 0.15, 'mono', 20)
        raise AssertionError('missing D3 answer completed a request')
    except asyncio.TimeoutError:
        assert 0.13 <= time.monotonic() - start < 0.5 and run.pipe.polls == 1
    print('ok      D3 bounds the first request when the answer is missing', flush=True)

    async def board():
        return dict(input=dict(folded=True), screen=dict(state=0))

    async def sample(_):
        await asyncio.sleep(60)

    run.options, run.page = SimpleNamespace(meant={'dsp': True}, alone=True), True
    run.pipe, run.board, run.sample = D3Phone('slow'), board, sample
    start = time.monotonic()
    run.ends = start + trial.TAIL + 0.20
    result = await run.d3()
    assert result['no_answer'] and run.pipe.command['d3'] == 'down' and run.pipe.polls == 1
    assert 0.18 <= time.monotonic() - start < 0.5 and run.left() > trial.TAIL - 0.2
    print('ok      D3 preserves the rollback budget after a slow answer', flush=True)


async def test_bth():
    run = object.__new__(trial.Trial)
    run.options = SimpleNamespace(meant={'bth': True}, steps=None, alone=False)
    results, prompts = {}, []
    run.results = results
    run.save = lambda label, **result: results.update({label: result})
    refusal = dict(state='refused', reason='codec2-service', error=-38)
    up = dict(state='up', step=8, head=[0, 0], hall=[1, 0], sensor=2, kws=refusal)
    stopped = dict(state='stopped', verified=1, before=1, after=1, crc=['a', 'b'], end_crc=['a', 'b'])

    async def show(page):
        prompts.append(page)
        return True

    async def board():
        status = dict(up)
        if prompts:
            status['head'] = [1, 1]
        if len(prompts) == 2:
            status['hall'] = [1, 1]
        return dict(bth=status, input=dict(folded=len(prompts) == 2), screen=dict(state=0))

    async def sample(seconds):
        assert seconds == 6
        return [dict(await board(), ms=ms, battery=dict(now=dict(ua=[-4000, -4000], average=[-4000, -4000])))
                for ms in range(0, 6000, 1000)]

    run.show, run.board, run.sample = show, board, sample
    run.ends = time.monotonic() + trial.TAIL + 15
    result = await run.bth()
    assert result['ok'] and result['report']['hall'] == [1, 1] and result['current']['ma'] == 8
    assert prompts == ['bth_nod', 'bth_fold']
    assert result['keywords'] == dict(ok=None, report=refusal, skipped='codec2-service')
    print('ok      BTH records the nod, fold, hall response and current while up')

    async def failed():
        return dict(bth=dict(state='failed', step=0, error=-110))

    run.board = failed
    failure = await run.bth()
    assert not failure['ok'] and failure['report']['step'] == 0 and len(prompts) == 2
    print('ok      BTH reports a refused release without prompting the wearer')

    async def missing():
        await asyncio.sleep(60)

    run.board = missing
    run.ends = time.monotonic() + trial.TAIL + 0.15
    result = await run.bth()
    assert result['no_answer'] and run.left() > trial.TAIL - 0.2
    print('ok      BTH bounds a missing report by the rollback budget')

    class StopPhone:
        async def ask(self, business, kind, data):
            assert (business, kind, data) == (trial.REPORT, trial.END, {'bth_stop': 1})
            return {'end': 0, 'bth_stop': 0}, b''

    async def stopped_board():
        return {'bth': stopped}

    async def read_log():
        assert 'bth stop' in results

    run.pipe, run.board, run.read_log = StopPhone(), stopped_board, read_log
    run.ends = time.monotonic() + trial.TAIL
    await run.bth_stop_report()
    assert results['bth stop']['ok']
    stopped['end_crc'] = ['a', 'changed']
    await run.bth_stop_report()
    assert not results['bth stop']['ok']
    print('ok      BTH collects the stop and marks a changed CRC pair')


async def test_bth_keywords():
    run = object.__new__(trial.Trial)
    prompts, counts = [], {8: 1}
    false_hit, hits, refuse_on = False, 3, None
    run.ends = time.monotonic() + trial.TAIL + 60

    async def show(page):
        prompts.append(page)
        return True

    async def board():
        kws = dict(state='armed', counts=list(counts.items()))
        if refuse_on == len(prompts):
            kws = dict(state='refused', reason='stream-ended', error=-32)
        return dict(bth=dict(state='up', kws=kws),
                    battery=dict(now=dict(ua=[-5000, -5000], average=[-5000, -5000])))

    async def sample(seconds):
        assert seconds == {'bth_phrase': 12, 'bth_talk': 30, 'bth_quiet': 6}[prompts[-1]]
        if prompts[-1] == 'bth_phrase':
            counts[8] += hits
        if prompts[-1] == 'bth_talk':
            counts[4] = 1
            counts[8] += false_hit
        if prompts[-1] == 'bth_quiet':
            counts[6] = 1
        return [dict(await board(), ms=ms) for ms in range(0, seconds * 1000, 1000)]

    run.show, run.board, run.sample = show, board, sample
    result = await run.bth_keywords((await board())['bth']['kws'])
    assert result['ok'] and result['phrase'][8] == 3 and result['quiet'][6] == 1 and result['current']['ma'] == 10
    assert prompts == ['bth_phrase', 'bth_talk', 'bth_quiet']

    false_hit = True
    result = await run.bth_keywords((await board())['bth']['kws'])
    assert not result['ok'] and result['talk'][8] == 1
    false_hit, hits = False, 2
    result = await run.bth_keywords((await board())['bth']['kws'])
    assert not result['ok'] and result['phrase'][8] == 2

    prompts.clear()
    refusal = dict(state='refused', reason='codec2-service', error=-38)
    result = await run.bth_keywords(refusal)
    assert result == dict(ok=None, report=refusal, skipped='codec2-service') and not prompts

    initial = (await board())['bth']['kws']
    for refuse_on in (0, 1):
        result = await run.bth_keywords(initial)
        assert result['ok'] is None and result['skipped'] == 'stream-ended'
        assert result['report']['error'] == -32 and prompts == ['bth_phrase'][:refuse_on]
    prompts.clear()
    refuse_on = None
    run.ends = time.monotonic() + trial.TAIL + 1
    result = await run.bth_keywords((await board())['bth']['kws'])
    assert result['ok'] is None and result['skipped'] == 'rollback budget' and not prompts



class Glasses:
    """Registration, IDENT and the reports. `lives`: who answers one after the other, each until asked to end, with `dies` until asked for the battery, with `short` for 3 s.
    `sleeps`: the sleep test's outcome, 'watchdog', 'timer', 'reset' or 'neither', ten times faster than on the glasses (TRIAL_TIME_SCALE)."""

    def __init__(self, lives):
        self.lives, self.writer, self.sleeping, self.sleep_note, self.wake_lines = list(lives), None, False, '00000000', ['00000000'] * 4
        self.deep, self.deeps = False, 0
        self.dsp_requests, self.dsp_status, self.dsp_n, self.dsp_polls = [], dict(state='waiting'), 0, 0
        self.output, self.end_requests, self.begin_saved = None, 0, False

    def __getattr__(self, name): return self.lives[0].get(name)

    async def start(self): self.server = await asyncio.start_server(self.serve, '127.0.0.1', PORTS[1])

    def put(self, kind, data): self.writer.write(struct.pack('>BH', kind, len(data)) + data)

    def reply(self, business, payload):
        packet = wire.frame(1, business, payload)
        for at in range(0, len(packet), 200): self.put(wire.T_NOTIFY, packet[at:at + 200])

    def report(self, kind, value, data=b''):
        text = json.dumps(value).encode()
        self.reply(trial.REPORT, b'\x08\x01\x10' + wire.varint(kind) + b'\x1a' + wire.varint(len(text)) + text + b'\x22' + wire.varint(len(data)) + data)

    async def next_life(self):
        self.put(wire.T_LINK, struct.pack('>BH', 0, 23))
        self.lives.pop(0)
        await asyncio.sleep(1.5)
        self.put(wire.T_LINK, struct.pack('>BH', 1, 515))
        if self.short:
            await asyncio.sleep(3)
            await self.next_life()

    async def serve(self, reader, writer):
        self.writer, buffer = writer, b''
        self.put(wire.T_LINK, struct.pack('>BH', 1, 515))
        try:
            while True:
                kind, size = struct.unpack('>BH', await reader.readexactly(3))
                data = await reader.readexactly(size)
                if kind == wire.T_READ_PAIRING: self.put(wire.T_PAIRING, NAME + (b'\2' + self.owner if self.owner else b'\0' * 7) + b'\0' * 7)
                if kind == wire.T_WRITE: buffer += data
                while len(buffer) >= 8 and len(buffer) >= 6 + struct.unpack_from('>H', buffer, 2)[0]:
                    size = struct.unpack_from('>H', buffer, 2)[0]
                    self.frame(buffer[7], buffer[8:4 + size])
                    buffer = buffer[6 + size:]
        except (asyncio.IncompleteReadError, ConnectionError): pass

    async def sleep(self):
        self.sleeping = True
        if self.sleeps == 'neither': return
        await asyncio.sleep(dict(watchdog=0.8, timer=3, reset=1)[self.sleeps])
        if self.sleeps == 'reset':
            self.sleeping = False
            return await self.next_life()
        self.sleep_note = '53578008' if self.sleeps == 'watchdog' else '5357001e'
        self.wake_lines[0 if self.sleeps == 'watchdog' else 1] = '00000400' if self.sleeps == 'watchdog' else '08000000'
        self.sleeping = False

    async def dsp_run(self, command, sysfreq=None):
        def line(text):
            self.dsp_n += 1
            self.report(trial.MICROPHONES, dict(ladder=dict(n=self.dsp_n, ms=self.dsp_n * 301, line=text)))

        if command == 'serve':                          # 215: the window runs its time whoever is connected; the counts stay in the report
            line('D3 serve begin seconds=120 ch=1 pickup=-')
            self.dsp_status = dict(self.dsp_status, state='serve', part=1)
            self.serve_counts = dict(why='open', opens=0, handed=0)
            line(f'D3 serve window open ms={self.dsp_n * 301}')
            await asyncio.sleep(trial.SERVE_SECONDS * 0.1)
            self.serve_counts = dict(why='time', opens=1, handed=1900, frames=1999, gaps=0, ts_gaps=0, open_ms=301, attach_ms=3000, end_ms=12301)
            if self.two: self.serve_counts.update(kind=1, switches=2, two_ms=20000, two_frames=1000, two_handed=1000, opens=3)
            self.dsp_status = dict(self.dsp_status, state='up', part=0)
            line('serve done result=ok errno=0 ms=1')
            return
        label = ('rung=05' if self.dsp == 'lost' else 'rung=01' if command == 'ladder' else 'banks24=1' if command == 'banks24' else 'wfi=1' if command == 'wfi'
                 else 'D2 rung=11' if command == 'capture' else 'stop=1')
        line(f'{label} begin')
        await asyncio.sleep(0.35)
        if self.dsp_n == 1:
            path = self.output / 'ladder-lines.txt'
            self.begin_saved = path.exists() and f'{label} begin' in path.read_text()
        if self.dsp == 'lost': return await self.next_life()
        if self.dsp == 'gap' and self.dsp_n == 1: self.dsp_n += 1
        line(f'{label} result=ok errno=0 ms=1')
        line('words cmu20=00000000 cmu94=00000000')
        line('beat')
        self.dsp_status['state'] = 'up' if command in ('ladder', 'wfi', 'capture') else 'down'        # wfi and capture run with the DSP up, banks24 with it down
        if command == 'ladder': self.dsp_held = sysfreq != 0     # 214: the HiFi4's vote for 0x13 for its lifetime, unless "sysfreq": 0
        if command == 'capture':                        # 213's pace at 0x0b, real time under the vote
            frames = 83 if getattr(self, 'dsp_held', False) and sysfreq != 0 else 44
            self.dsp_counts = dict(up=1, stage='up', error=0, licence=0, frames=frames, bytes=frames * 240, gaps=0, late=0)
        count = ' rungs=10' if command == 'ladder' else ' parts=6' if command == 'stop' else ''
        line(f'{command} done result=ok errno=0 ms=1{count}')        # as the firmware writes it (bsp/dsp.c dsp_trial_run)
        if self.dsp == 'silent-after-stop' and command == 'stop':
            self.sleeping = True                        # link remains up until its supervision timeout
            await asyncio.sleep(1)
            self.sleeping = False
            await self.next_life()

    def frame(self, business, payload):
        if self.sleeping: return                        # asleep: the radio core keeps the link, nobody answers
        if business == trial.HELLO:
            phone = dict(wire.fields(next(v for _, v in wire.fields(payload))))[17]
            if payload[0] == 17 and self.owner and phone != self.owner: return
            self.reply(business, wire.field({17: 17, 24: 25}[payload[0]], wire.field(17, b'x')))
        elif business == trial.LENS:
            if payload[0] & wire.PKT_CONTROL and payload[2] == 2: self.reply(business, b'\x13\x01\x00')        # the page is open
            elif not payload[0] & wire.PKT_CONTROL and payload[0] & wire.PKT_END: self.reply(business, b'\x01\x00')   # a picture: taken
            if payload[0] & wire.PKT_CONTROL and payload[2] == 1: self.reply(business, b'\x11' + struct.pack('<BHHHHHB', 105, 540, 220, 240, 0, 105, 0x57) + self.name.encode() + b'\0\0\7\x21')
            if self.dsp and payload[0] & wire.PKT_CONTROL and payload[2] == 0xa0:
                pixels = (self.output / 'pages/test.gray').read_bytes()
                self.reply(business, b'\xa3' + b'\0' * 11 + struct.pack('<I', zlib.crc32(pixels)))
        elif business == trial.STATE and self.dies: asyncio.ensure_future(self.next_life())
        elif business == trial.STATE: self.reply(business, wire.envelope(1, dict(generalStatus=dict(battery=81))))
        elif business == trial.REPORT: self.reports(trial.kind(payload), json.loads(trial.envelope(payload)[3]))
        elif business == trial.SOUND and self.sound and trial.kind(payload) == 58 and json.loads(trial.envelope(payload)[3]).get('rc') == 1:
            for n in range(1, 4):                       # three type-59 messages that carry the bytes 'SND!'
                self.reply(business, b'\x08\x01\x10\x3b\x28' + bytes([n]) + b'\x32\x04SND!')

    def reports(self, kind, request):
        if kind == trial.RECORD:
            self.report(kind, dict(profile=self.profile, source=self.source, left=600 if self.dsp else 200, now=dict(boots=self.boots, stuck=self.stuck or 0, sleep_test=self.sleep_note, **(dict(analog=self.analog) if self.analog else {}), block=['4f544156', '50454e44', '00000001'])))
        elif kind == trial.LOG:
            text = (self.log or 'R8-BOOT: TRIAL 300S boot 1\r\nAP-NUTTX: battery 0\r\n' * 60).encode()
            part = text[request['from']:request['from'] + 1024]
            self.report(kind, {'from': request['from'], 'size': len(part), 'more': int(request['from'] + len(part) < len(text))}, part)
        elif kind == trial.LINK:
            asked = self.__dict__['link_asked'] = self.__dict__.get('link_asked', 0) + 1     # soundDropped grows by 2 a question, as a full queue would
            self.report(kind, dict(interval=24, mtu=515, phyTx=1, phyRx=1, soundDropped=2 * asked, soundFramesMax=3, filler='x' * 700))
        elif kind == trial.MICROPHONES and self.dsp:
            command = request.get('d3')
            if command:
                assert command in ('ladder', 'capture', 'serve', 'stop', 'wfi', 'banks24')
                assert request.get('seconds') == {'wfi': trial.WFI_SECONDS, 'capture': trial.CAPTURE_SECONDS, 'serve': trial.SERVE_SECONDS}.get(command)
                assert ('ch' in request) == (command == 'serve') and (request.get('ch', 1), request.get('pickup')) in ((1, None), (2, 'around'))
                assert 'sysfreq' not in request or (command in ('ladder', 'capture') and request['sysfreq'] == 0)
                self.dsp_requests.append(command + (f" sysfreq={request['sysfreq']}" if 'sysfreq' in request else '') + (' ch=2' if request.get('ch') == 2 else ''))
                refused = self.dsp in ('refuse', 'refuse-serve')
                self.dsp_status = dict(state='up' if refused else command, error=-16 if refused else 0, request=request['request'])
                if not refused: asyncio.ensure_future(self.dsp_run(command, request.get('sysfreq')))
            else: self.dsp_polls += 1
            self.report(kind, dict(trial=self.dsp_status, **(dict(mic=dict(dsp=self.dsp_counts)) if getattr(self, 'dsp_counts', None) else {}),
                                   **(dict(serve=self.serve_counts) if getattr(self, 'serve_counts', None) else {})))
        elif kind == trial.BOARD and self.sleeps:
            self.deeps += 3 * self.deep
            self.report(kind, dict(ms=int(time.monotonic() * 1000), screen=dict(state=0), battery=dict(now=dict(ua=[-4000, -4000], average=[-4000, -4000])),
                                   sleep=dict(deep=self.deeps, ms=0, refused=[0] * 8, off=0, back=0, wake=['00000000'] * 4, test_wake=self.wake_lines[:2])))
        elif kind == trial.BOARD and self.board: self.report(kind, self.board)
        elif kind == trial.SLEEP_TEST and self.sleeps and 'deep_sleep' in request:      # on only after a watchdog wake-up, as the image decides it
            self.deep = int(self.sleep_note) and int(self.sleep_note, 16) & 0x8000 != 0
            self.report(kind, dict(deep_sleep=int(self.deep)))
        elif kind == trial.SLEEP_TEST and self.sleeps:
            self.report(kind, dict(sleep_test=1))
            asyncio.ensure_future(self.sleep())
        elif kind == trial.END and self.ends_when_asked:
            self.end_requests += 1
            self.report(kind, dict(end=1))
            asyncio.ensure_future(self.next_life())


def image(folder, build, source, sleep=None, dsp_trial=False, lens=None):
    """Only what trial.py reads of an image: the address of its build text in word 12, and the text."""
    data = bytearray(0x2000)
    struct.pack_into('<I', data, 12, 0x20000000 + 0x10190000 + 0x1000)
    data[0x1000:0x1100] = (f'CHIP=best1700\nPROFILE=TRIAL 300S\nSOURCE={source}\nBUILD={build}\n' + (f'SLEEP={sleep}\n' if sleep else '')
                          + ('DSP=1\nDSP_TRIAL=1\n' if dsp_trial else '') + (f'LENS={lens}\n' if lens else '')).encode().ljust(0x100, b'\0')
    path = folder / f'image-{build}{sleep or ""}{"-dsp-trial" if dsp_trial else ""}{lens or ""}.bin'
    path.write_bytes(data)
    return str(path)


async def case(folder, name, lives, faults=(), more=(), default_steps=False):
    glasses, out = Glasses(lives), folder / name
    glasses.output = out
    relay = Relay(*PORTS, faults=faults, note=lambda **_: None)
    relay.glasses_fixture = glasses
    await glasses.start()
    await relay.start()
    steps = () if default_steps else ('--steps', 'log', 'battery', 'link')
    program = await asyncio.create_subprocess_exec(sys.executable, '-B', HERE / 'trial.py', str(PORTS[0]), out, '--alone', *steps,
                                                   '--back', '20', '--wait', '60', *more, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT,
                                                   env=dict(os.environ, TRIAL_TIME_SCALE='0.1'))
    try: text = (await asyncio.wait_for(program.communicate(), 120))[0].decode()
    except asyncio.TimeoutError:
        program.kill()
        text = 'not finished after 120 s'
        await program.wait()
    relay.stop()
    glasses.server.close()
    if glasses.writer: glasses.writer.close()
    await asyncio.sleep(0.2)
    results = json.loads((out / 'results.json').read_text()) if (out / 'results.json').exists() else {}
    return program.returncode, results, text, relay


async def main(folder):
    await test_d3()
    failed = 0

    def check(good, what, text=''):
        nonlocal failed
        failed += not good
        print('ok     ' if good else 'FAILED ', what, flush=True)
        if not good: print(text)
    ours = dict(name='KRIS-NUTTX/201', profile='TRIAL 300S', boots=1, source='0123456789abcdef' * 2 + '01234567')
    old = dict(name='GLASSLYCFW-IO/107')

    code, results, text, relay = await case(folder, 'old', [old])
    check(code == 2 and set(relay.businesses) == {trial.HELLO, trial.LENS} and relay.businesses[trial.LENS] == 1, 'the firmware in service: one question, then it leaves', text)
    for name, life, why in (('confirm', dict(ours, profile='+CONFIRM'), 'profile'), ('switch', dict(ours, profile='+NAND-WRITES 300S'), 'profile'),
                            ('other', dict(ours, name='SOMETHING/1'), 'not ours'), ('hooks', dict(ours, log='R8-BOOT: TRIAL 300S TEST-HOOKS boot 1\r\n'), 'acts out'),
                            ('stuck', dict(ours, stuck=1), 'NOT on trial')):
        code, results, text, _ = await case(folder, name, [life])
        check(code == 2 and why in results.get('stopped', ''), f'refused: {name}', text)
        if name == 'stuck': check('record' in results and (folder / name / 'glasses-log.txt').stat().st_size > 1000, 'stuck: record and log are saved first')

    code, results, text, relay = await case(folder, 'good', [dict(ours, ends_when_asked=True, analog=dict(state='stock', checks=3, lost=0), board=dict(ms=1, battery=dict(ma=[-20, -21]))), old],
                                            faults=[(1.5, 'cut', 3), (9, 'away', 3)], more=('--image', image(folder, 201, ours['source'])))
    check(code == 0 and results['link']['replies'] == '40 of 40' and results['back']['firmware'] == old['name'], 'two breaks, the end when asked, 107 is back', text)
    check(results['record']['ident']['name'] == 'KRIS-NUTTX/201' and 'KRIS-NUTTX/201 answers' in text and 'KRIS-NUTTX/201 was asked; back: GLASSLYCFW-IO/107' in text,
          'the full name, checked against the image given', text)
    check(results['analog'] == dict(state='stock', checks=3, lost=0, ok=True) and results['link']['radio_as_stock'] and '!!!' not in text and 'early end' not in results,
          'radio as in the stock: no warning', text)
    check(relay.refused > 0 and 9 not in relay.businesses, f'turned away {relay.refused} times meanwhile; nothing for the update receiver')
    log = (folder / 'good/glasses-log.txt').read_text()
    check(log.count('battery') == 60 and 'gone' not in log, 'the log is whole and not twice')

    code, results, text, _ = await case(folder, 'again', [dict(ours, dies=True), dict(ours, boots=2)])
    check(code == 1 and 'started again' in results and not results['back']['ok'], 'our image starts again and stays', text)
    code, results, text, _ = await case(folder, 'twice', [dict(ours, dies=True, source='TREE'), dict(ours, boots=2, short=True), old])
    check(code == 0 and 'started again' in results and 'link' not in results and not results['record']['ok'], 'no release build; starts again, then 107 comes', text)
    code, results, text, _ = await case(folder, 'gone', [dict(ours, dies=True, owner=b'\2owner'), dict(old, owner=b'\2owner')])
    check(code == 0 and results['back']['ok'], 'glasses that belong to a phone; a reset in the middle, then 107', text)

    check(results['early end']['left'] > 150, 'it says that the trial ended before its time')
    code, results, text, _ = await case(folder, 'undone', [dict(ours, ends_when_asked=True, analog=dict(state='undone', result=-5)), old])
    check(code == 0 and results['analog']['ok'] is False and results['link']['ok'] and not results['link']['radio_as_stock'] and
          text.index('!!!') < text.index(' log: ') and '"result": -5' in text, 'radio not as in the stock: said before the first step, the steps go on', text)

    for life, build, source, why in ((ours, 202, ours['source'], 'the image given is KRIS-NUTTX/202'), (ours, 201, 'f' * 40, 'the image given says')):
        code, results, text, relay = await case(folder, f'image-{build}-{source[0]}', [life], more=('--image', image(folder, build, source)))
        check(code == 2 and why in results.get('stopped', '') and set(relay.businesses) <= {trial.HELLO, trial.LENS, trial.REPORT}, f'another image than the one given: {why}', text)
    test = ('--steps', 'log', 'sleeptest', 'deepdark', '--image', image(folder, 201, ours['source'], 'DEEP-TEST'))
    for outcome, good, code_wanted, said in (('watchdog', True, 0, 'the watchdog woke the core'), ('timer', False, 0, 'STOP'), ('reset', True, 0, 'reset the chip'),
                                             ('neither', False, 1, trial.HOLD_THE_CROWN)):
        code, results, text, relay = await case(folder, f'sleep-{outcome}', [dict(ours, sleeps=outcome, ends_when_asked=True), old], more=test)
        row = results.get('sleeptest', {})
        deep = outcome == 'watchdog'                    # only then is deep sleep switched on and dark measured again
        check(code == code_wanted and row.get('ok') is good and said in text and (outcome in ('watchdog', 'timer')) == ('last' in results)
              and (row.get('deep_sleep_on') == 1) == deep and bool(results.get('deepdark', {}).get('ok')) == deep
              and set(relay.businesses) <= {trial.HELLO, trial.LENS, trial.REPORT}, f'sleep test, {outcome}: {row.get("outcome")}, {row.get("line")}', text)

    dsp_image = ('--image', image(folder, 201, ours['source'], dsp_trial=True))
    old110 = dict(name='GLASSLYCFW-IO/110')
    for mode, steps in (('ok', ()), ('gap', ('ladder', 'stop')), ('lost', ()), ('refuse', ('ladder',)), ('refuse-serve', ('serve',)), ('silent-after-stop', ())):
        args = dsp_image + (('--steps', *steps) if steps else ())
        code, results, text, relay = await case(folder, f'dsp-{mode}', [dict(ours, dsp=mode, ends_when_asked=True), old110], more=args, default_steps=True)
        glasses = relay.glasses_fixture
        check(code == 0 and results.get('back', {}).get('firmware') == old110['name'], f'DSP {mode}: back to 110', text)
        if mode == 'ok':
            expected = ['log', *trial.DSP_STEPS, 'battery', 'link', 'picture', 'quiet', *trial.DSP_LAST]
            # the fixture has no microphones: quiet is only checked for its place in the order
            check(list(name for name in results if name in expected) == expected and all(results.get(name, {}).get('ok') for name in expected[1:] if name != 'quiet')
                  and 'd3' not in results and results.get('image', {}).get('dsp_trial')
                  and glasses.dsp_requests == ['ladder sysfreq=0', 'capture sysfreq=0', 'stop', 'ladder', 'capture', 'serve', 'wfi', 'stop', 'banks24'] and glasses.dsp_polls > 0
                  and results.get('serve', {}).get('serve', {}).get('handed') == 1900 and results['serve'].get('window_open')
                  and results['serve'].get('link') == dict(soundDropped=2, soundFramesMax=3)
                  and results['serve'].get('losses') == dict(overrun=0, link=2, gaps=0, ts_gaps=0, phone=None)
                  and results.get('capture0', {}).get('dsp', {}).get('frames') == 44 and results.get('capture', {}).get('dsp', {}).get('frames') == 83,
                  'DSP_TRIAL defaults: ladder and capture with no clock vote, stop, a second ladder under the HiFi4\'s vote, capture (each its own counts), '
                  'serve (away for the window, back for its counts), wfi, '
                  'stop, then battery, link, picture, quiet and banks24 last', text)
            path = folder / 'dsp-ok/ladder-lines.txt'
            lines = path.read_text().splitlines() if path.exists() else []
            check(glasses.begin_saved and len(lines) == len(results.get('ladder stream', {}).get('lines', [])) == 42
                  and 'glasses_ms=301  n=1  rung=01 begin' in lines[0] and 'DSP 1 [301 ms] rung=01 begin' in text,
                  'DSP lines are printed and written with both clocks as they arrive', text)
        elif mode == 'gap':
            check(results.get('ladder', {}).get('ok') and results.get('stop', {}).get('ok')
                  and results['ladder']['gaps'] == [dict(first=2, last=2)], 'DSP line gap includes missing n=2', text)
        elif mode == 'lost':
            row = results.get('ladder', {})
            check(row.get('broken') and row.get('last_line') == 'rung=05 begin' and glasses.begin_saved
                  and glasses.dsp_requests == ['ladder sysfreq=0'] and not glasses.end_requests and 'stop' not in results,
                  'DSP link dies at rung=05 begin: last line saved, no further requests to start/stop or end the trial', text)
        elif mode == 'refuse-serve':
            row = results.get('serve', {})
            check(row.get('ok') is False and row.get('opened') is False and row.get('error') == -16 and row.get('seconds', 99) < 3
                  and glasses.dsp_requests == ['serve'], 'a refused serve ends at its status, without waiting for a line', text)
        elif mode == 'refuse':
            row = results.get('ladder', {})
            check(row.get('ok') is False and row.get('error') == -16 and row.get('trial', {}).get('request') == row.get('request')
                  and glasses.dsp_requests == ['ladder sysfreq=0'], 'DSP refusal comes from the matching trial.error', text)
        else:
            row = results.get('stop', {})
            check(row.get('broken') and row.get('last_line') == 'stop done result=ok errno=0 ms=1 parts=6' and row.get('ok') is False
                  and glasses.dsp_requests == ['ladder sysfreq=0', 'capture sysfreq=0', 'stop'] and not glasses.end_requests and 'ladder2' not in results,
                  'DSP stop says ok but the radio goes silent: no second pair', text)

    # The owner's rule: microphone audio stays on the phone. From the real glasses no sound frame's bytes and no NAME.messages reach the Mac;
    # the emulator keeps both (tests/audio/app.swift reads them).
    code, results, text, relay = await case(folder, 'sound-kept', [dict(ours, sound=True), dict(name='GLASSLYCFW-IO/110')],
                                            more=('--image', image(folder, 201, ours['source']), '--steps', 'quiet'))
    frames = folder / 'sound-kept/frames.jsonl'
    sound = [r for r in map(json.loads, frames.read_text().splitlines()) if r.get('business') == '0d'] if frames.exists() else []
    check(len(sound) >= 3 and all('534e4421' in r.get('data', '') for r in sound) and (folder / 'sound-kept/quiet.messages').exists(),
          'emulator: sound frames with their bytes, and quiet.messages (tests/audio/app.swift reads them)', text)
    (folder / 'sound-not-kept').mkdir()
    pipe = trial.Pipe(PORTS[0], folder / 'sound-not-kept', print, keep_sound=False)     # what --real-glasses makes
    sound_message = b'\x08\x01\x10\x3b\x28\x01\x32\x04SND!'
    pipe.record(trial.SOUND, sound_message)
    pipe.record(trial.REPORT, b'\x08\x01\x10\x05')
    pipe.file.close()
    rows = [json.loads(line) for line in (folder / 'sound-not-kept/frames.jsonl').read_text().splitlines()]
    check(rows[0].get('business') == '0d' and 'data' not in rows[0] and rows[0].get('size') == len(sound_message) and rows[0].get('kind') == 59
          and rows[1].get('data') == '08011005' and not pipe.keep_sound,
          'real glasses: a sound frame is written as its size and kind, no bytes; other frames whole; no NAME.messages (sound() writes them only with keep_sound)',
          json.dumps(rows))

    # 216: an image at lens revision 107 serves two channels "around", as the app opens them there
    code, results, text, relay = await case(folder, 'dsp-two', [dict(ours, dsp='ok', two=True, ends_when_asked=True), old110],
                                            more=('--image', image(folder, 201, ours['source'], dsp_trial=True, lens=107), '--steps', 'ladder2', 'capture', 'serve'))
    check(relay.glasses_fixture.dsp_requests == ['ladder', 'capture', 'serve'] and results.get('serve', {}).get('ok')
          and results['serve'].get('two', {}).get('ok') and results['serve']['two'].get('switches') == 2,
          'lens revision 107: the window starts mono and its two-channel part (switches, frames handed) is judged on its own', text)

    run = await asyncio.create_subprocess_exec(sys.executable, '-B', HERE / 'trial.py', str(free_ports(1)[0]), folder / 'never', '--real-glasses', '--wait', '2', stderr=asyncio.subprocess.PIPE)
    check(b'needs --image' in (await run.communicate())[1] and not (folder / 'never').exists(), '--real-glasses needs the image that was flashed')

    for port in trial.RIG:
        run = await asyncio.create_subprocess_exec(sys.executable, '-B', HERE / 'trial.py', str(port), folder / 'never', stderr=asyncio.subprocess.PIPE)
        check(b'--real-glasses' in (await run.communicate())[1] and not (folder / 'never').exists(), f'port {port} needs the word')
    (folder / 'pipe').mkdir()
    pipe = trial.Pipe(1, folder / 'pipe', print)
    pipe.up, pipe.writer = True, type('Never', (), dict(write=lambda *_: check(False, 'something was written')))()
    said = [lambda: pipe.send(9, b'\x08\x01\x10\x04'), lambda: pipe.control(5), lambda: pipe.control(0xa4)]
    for number, business in enumerate((9, trial.SOUND, trial.STATE, trial.REPORT)):
        said.append(lambda business=business: asyncio.ensure_future(pipe.ask(business, 4 if business == 9 else 99, answer=False)))
    for attempt in said:
        try:
            task = attempt()
            if task: await task
            check(False, 'a message outside the list')
        except (AssertionError, KeyError): pass
    print('FAIL' if failed else 'PASS')
    return failed


if __name__ == '__main__':
    if sys.argv[1:] == ['--d3-only']:
        asyncio.run(test_d3())
        print('PASS: 3 scripted D3 phone cases')
    elif sys.argv[1:] == ['--bth-only']:
        asyncio.run(test_bth())
        print('PASS: 4 scripted BTH phone cases')
    elif sys.argv[1:] == ['--kws-only']:
        asyncio.run(test_bth_keywords())
        print('PASS: 7 scripted BTH keyword phone cases')
    else:
        with tempfile.TemporaryDirectory() as name: sys.exit(asyncio.run(main(Path(name))) > 0)
