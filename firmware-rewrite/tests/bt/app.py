#!/usr/bin/env python3
"""Asks glasses everything that our iPhone app asks them (docs/hw/app-compat.md) and writes every answer down.

  app.py PORT OUT.json                 glasses behind the bench's pipe: firmware 107 or ours, in Renode or "native" (emulator.py)
  app.py PORT OUT.json microphone      the microphone's messages (revisions 102, 106 and 107) instead; not for "native"
  app.py --compare 107.json OURS.json  the differences, without what may differ (times, numbers of streams)

Pictures are compared by the CRC-32 that the glasses compute over the pixels on their panel (test op 1), both lenses."""

import asyncio
import json
from pathlib import Path
import random
import struct
import sys
import time
import zlib

import emulator  # noqa: E402

W, H = 540, 220
CLICK = dict(crown='click')


# ---- pictures ------------------------------------------------------------------------------------------------

def rle(pixels):
    out, i = bytearray(), 0
    while i < len(pixels):
        n = 1
        while i + n < len(pixels) and n < 65535 and pixels[i + n] == pixels[i]: n += 1
        c = pixels[i]
        out += bytes([n << 4 | c]) if n < 16 else bytes([c, n]) if n < 256 else bytes([c, 0, n & 255, n >> 8])
        i += n
    return bytes(out)


def crc16(data):
    crc = 0xffff
    for byte in data:
        crc ^= byte << 8
        for _ in range(8): crc = (crc << 1 ^ (0x1021 if crc & 0x8000 else 0)) & 0xffff
    return crc


def picture(seed):                                      # bars, a few boxes, some noise
    r = random.Random(seed)
    p = bytearray(W * H)
    for _ in range(14):
        x, y, w, h, c = r.randrange(W), r.randrange(H), r.randrange(1, 260), r.randrange(1, 90), r.randrange(16)
        for row in range(y, min(H, y + h)): p[row * W + x:row * W + min(W, x + w)] = bytes([c]) * (min(W, x + w) - x)
    for _ in range(3000): p[r.randrange(W * H)] = r.randrange(16)
    return bytes(p)


def full(p): return b'\x06' + rle(p)


def box(p, x, y, w, h):
    body = b''.join(p[row * W + x:row * W + x + w] for row in range(y, y + h))
    return struct.pack('<BBBBBH', 3, x // 4, y // 2, w // 4, h // 2, 7) + rle(body)


def bundle(*parts): return bytes([8, len(parts)]) + b''.join(struct.pack('<H', len(p)) + p for p in parts)


# ---- the conversation ----------------------------------------------------------------------------------------

class App(emulator.Client):
    def __init__(self, port):
        super().__init__(port, lambda **_: None)
        self.rows, self.deflater, self.alive = [], None, None       # alive: when the page's lease (120 s) was renewed last

    def drain(self):
        out = []
        for business, queue in sorted(self.pipe.business.items()):
            while not queue.empty(): out.append([f'{business:02x}', queue.get_nowait().hex()])
        return out

    async def case(self, name, *messages, wait=0.5, bench=None):
        """Sends (business, payload) and collects everything that comes within `wait` seconds."""
        if self.alive and time.monotonic() - self.alive > 30:
            self.alive = time.monotonic()
            await self.pipe.rnlink(*self.control(4))
            await asyncio.sleep(0.3)
        self.drain()
        if bench: await self.pipe.bench(bench, 20)
        for business, payload in messages: await self.pipe.rnlink(business, payload)
        await asyncio.sleep(wait)
        self.rows.append([name, self.drain()])
        print(name, *[f'{b} {p[:90] if b == "f0" else plain(b, p)[:200]}' for b, p in self.rows[-1][1]], sep='\n    ', flush=True)
        return self.rows[-1][1]

    def control(self, *data): return 0xf0, bytes([0x10, 0, *data])

    def record(self, message, flags=3, pack=True, fresh=False, crc=None):
        body = message
        if pack:
            if fresh or not self.deflater:
                self.deflater, flags = zlib.compressobj(6, zlib.DEFLATED, 15), flags | 8
            body, flags = self.deflater.compress(message) + self.deflater.flush(zlib.Z_SYNC_FLUSH), flags | 4
        return struct.pack('<BHH', flags, len(body), crc16(message) if crc is None else crc) + body

    async def show(self, name, *records, wait=1.0):
        """Records as one stream, then the CRC of what the panel shows."""
        data, stream = b''.join(records), (self.pipe.sequence + 1) & 255
        parts = [data[i:i + 240] for i in range(0, len(data), 240)]
        packets = [(0xf0, bytes([1 | (0x80 if i == 0 else 0) | (0x40 if i == len(parts) - 1 else 0), stream]) + p) for i, p in enumerate(parts)]
        await self.case(name, *packets, wait=wait)
        await self.case(name + ': pixels', self.control(0xa0, 1, 3))

    def launcher(self, kind, cmd, value=0, mode=0, data=''):
        return 0x0f, self.s.envelope(kind, dict(cmd=cmd, payload=dict(value=value, mode=mode, data=data)))


def compact(**fields): return json.dumps(fields, separators=(',', ':'))             # as the app's JSON.stringify


def words(*values): return b''.join(struct.pack('<h', v) for v in values)


async def talk(port, out, about=None):
    a = App(port)
    try: await (about or questions)(a)
    finally:
        Path(out).write_text(json.dumps(a.rows, indent=0))
        a.close()
    return a.rows


async def questions(a):
    await a.open()
    await a.register()
    now = int(time.time())
    clock = compact(utc=str(now), offset=28800, timezone='Asia/Shanghai')
    status, settings = a.launcher(1, 'request_general_status'), a.launcher(4, 'request_general_settings')
    await a.case('time', a.launcher(5, 'sync_time', data=clock))

    await a.case('status', status, wait=1)
    await a.case('settings', settings, wait=1)
    for level in (7, 0, 10):
        await a.case(f'brightness {level}', a.launcher(2, 'brightness_change', level))
        await a.case(f'brightness {level}: status', status)
    await a.case('raise off, 25 degrees', a.launcher(5, 'wakeup_config', data=compact(headup_switch=0, headup_degree=25, crown_switch=0)))
    await a.case('raise off: settings', settings)
    await a.case('raise on, 15 degrees', a.launcher(5, 'wakeup_config', data=compact(headup_switch=1, headup_degree=15, crown_switch=0)))
    await a.case('raise on: settings', settings)
    await a.case('crown shortcuts', a.launcher(5, 'crown_config', value=1, data=compact(double=7, longPress=7)))
    await a.case('crown shortcuts: settings', settings)
    await a.case('wake word off', a.launcher(16, 'set_ai_voice_wakeup'))
    await a.case('life log off', a.launcher(20, 'life_log_switch'))
    await a.case('notifications: available', (0x15, a.s.envelope(20, {})))

    await a.case('panel query before the page', a.control(0xa2, 4))
    await a.case('query', a.control(1), wait=1)
    await a.case('page open', a.control(2), wait=1)
    await a.case('page open again', a.control(2))
    a.alive = time.monotonic()
    await a.case('keepalive', a.control(4))
    await a.case('ignore wear', a.control(0xa2, 5, 0x10, 0x0e))
    await a.case('head angle', a.control(7, 15), wait=1.5)
    await a.case('panel query', a.control(0xa2, 4))
    for name, data in (('policy without arguments', (1,)), ('policy 0 s', (1, 1, 0, 0)), ('policy mode 2', (1, 2, 5, 0)), ('op 0', (0,)), ('op 99', (99,)),
                       ('raise 2', (6, 2)), ('head mode 3', (7, 3)), ('head mode 0', (7, 0)), ('raise on', (6, 1))):
        await a.case('panel: ' + name, a.control(0xa2, *data))

    await a.case('keep', a.control(0xa2, 1, 0, 0, 0))
    for key in ('click', 'double', 'long', 'up', 'down'): await a.case(f'crown {key}', bench=dict(crown=key), wait=2.5)
    await a.case('sleep', a.control(0xa2, 3), wait=2)
    await a.case('turn on a dark screen', bench=dict(crown='up'), wait=2)
    await a.case('press on a dark screen', bench=CLICK, wait=3)
    await a.case('press on a lit screen', bench=CLICK, wait=2.5)
    await a.case('sleep again', a.control(0xa2, 3), wait=2)
    await a.case('double press on a dark screen', bench=dict(crown='double'), wait=3)
    await a.case('sleep, third', a.control(0xa2, 3), wait=2)
    await a.case('hold on a dark screen', bench=dict(crown='long'), wait=4)
    await a.case('policy 4 s', a.control(0xa2, 1, 1, 4, 0), wait=7)
    await a.case('wake for 2 s', a.control(0xa2, 2, 2, 0), wait=5)
    await a.case('wake', a.control(0xa2, 2), wait=1.5)
    await a.case('wake while lit', a.control(0xa2, 2), wait=7)
    await a.case('keep again', a.control(0xa2, 1, 0, 0, 0))
    await a.case('wake, second', a.control(0xa2, 2), wait=2)
    await a.case('fold', bench=dict(hinge='fold'), wait=3)
    await a.case('folded: status', status)
    await a.case('folded: wake', a.control(0xa2, 2), wait=1)
    await a.case('folded: microphone', (0x0d, a.s.envelope(58, dict(rc=1))), wait=1)
    await a.case('unfold', bench=dict(hinge='open'), wait=3)
    await a.case('unfolded: wake', a.control(0xa2, 2), wait=2)
    await a.case('heartbeat 1 s', a.control(0xa0, 4, 1), wait=3.4)
    await a.case('heartbeat off', a.control(0xa0, 4, 0), wait=2)
    for key in range(1, 7): await a.case(f'inject {key}', a.control(0xa0, 3, key), wait=1.5)
    await a.case('test op 99', a.control(0xa0, 99))

    one, two, three = picture(1), picture(2), picture(3)
    await a.show('whole picture, packed', a.record(full(one), fresh=True))
    patched = bytearray(one)
    places = [(0, 0, 4, 2), (536, 218, 4, 2), (100, 40, 64, 30), (200, 100, 300, 20)]
    for x, y, w, h in places:
        for row in range(y, y + h): patched[row * W + x:row * W + x + w] = two[row * W + x:row * W + x + w]
    await a.show('boxes in a bundle, same context', a.record(bundle(*[box(two, *p) for p in places])))
    await a.show('whole picture, plain', a.record(full(two), pack=False))
    await a.show('two records in a stream', a.record(full(three), fresh=True), a.record(box(one, 40, 20, 80, 60)))
    await a.show('copy', a.record(struct.pack('<B8H', 9, 10, 10, 200, 50, 14, 20, 200, 50)))
    await a.show('copy, odd places', a.record(struct.pack('<B8H', 9, 11, 10, 201, 50, 14, 5, 201, 50)))
    await a.show('wrong CRC', a.record(full(one), crc=0x1234))
    await a.show('run too long', a.record(box(one, 0, 0, 8, 2) + b'\x1f', fresh=True))
    await a.show('box outside', a.record(struct.pack('<BBBBBH', 3, 134, 0, 2, 1, 0) + b'\x80\x80'))
    await a.show('no lens', a.record(full(one), flags=0, fresh=True))
    await a.show('whole picture again', a.record(full(one), fresh=True))
    await a.show('empty bundle', a.record(bytes([8, 0])))
    await a.show('unknown message', a.record(b'\x63abcdef'))
    await a.case('sleep before a picture', a.control(0xa2, 3), wait=2)
    await a.show('picture in the dark', a.record(full(two), fresh=True))
    await a.case('wake with it', a.control(0xa2, 2), wait=2)
    await a.case('pixels after the wake', a.control(0xa0, 1, 3))

    motion = lambda *data: a.control(0xa4, *data)
    await a.case('slots', motion(5))
    await a.case('fill without a slot', motion(1, 0, 0, 255))
    await a.case('fill from an empty slot', motion(1, 5, 0, 9))
    await a.case('fill 5 from the live picture', motion(1, 5, 0, 0))
    await a.show('picture into slot 5', a.record(full(three)))
    await a.case('end 5', motion(2, 5))
    await a.case('fill 6, blank', motion(1, 6, 0, 255))
    await a.show('box into slot 6', a.record(box(one, 40, 20, 200, 100)))
    await a.case('end 6', motion(2, 6))
    await a.case('slots, two', motion(5))
    await a.case('show an empty slot', motion(3, 9, 1, 250, 0, 2))
    await a.show('back to the live picture', a.record(full(one)))
    for kind, name in enumerate(('none', 'left', 'right', 'up', 'down', 'fade')):
        for easing in (0, 1, 2, 3, 4):
            if kind != 1 and easing != 2: continue
            await a.show(f'{name} {easing}: the picture before', a.record(full(one)), wait=0.5)
            await a.case(f'{name} {easing}: clock at 100', a.control(0xa0, 6, 100, 0))
            await a.case(f'{name} {easing}: show', motion(3, 5, kind, 250, 0, easing), wait=0.8)
            for ms in (0, 37, 125, 249):
                await a.case(f'{name} {easing}: clock at {ms}', a.control(0xa0, 6, ms & 255, ms >> 8), wait=0.4)
                await a.case(f'{name} {easing}: {ms} ms', a.control(0xa0, 1, 3))
            await a.case(f'{name} {easing}: go on', a.control(0xa0, 6, 255, 255), wait=0.8)
            await a.case(f'{name} {easing}: end', a.control(0xa0, 1, 3))
    await a.case('clock at 0', a.control(0xa0, 6, 0, 0))
    for style, level, radius, stroke in ((2, 15, 12, 2), (1, 15, 12, 1), (2, 9, 0, 3), (1, 7, 200, 0)):
        await a.case(f'focus {style} {radius}', motion(6, style, level, radius, stroke, *words(30, 40, 200, 50), 0, 0, 2), wait=0.6)
        await a.case(f'focus {style} {radius}: pixels', a.control(0xa0, 1, 3))
    for ms in (0, 60, 120, 180):
        if not ms: await a.case('focus moves', motion(6, 2, 15, 12, 2, *words(300, 120, 180, 60), 180, 0, 2), wait=0.6)
        await a.case(f'focus moves: clock at {ms}', a.control(0xa0, 6, ms & 255, ms >> 8))
        await a.case(f'focus moves: {ms} ms', a.control(0xa0, 1, 3))
    await a.case('focus, bad', motion(6, 3, 15, 12, 2, *words(0, 0, 10, 10), 0, 0, 2))
    await a.case('focus off', motion(6, 0, 0, 0, 0, *words(0, 0, 0, 0), 0, 0, 2))
    for mode, level, tasks in ((1, 0, 0), (1, 9, 0), (1, 15, 0), (2, 12, 0), (3, 0, 1), (3, 0, 3), (4, 0, 0)):
        await a.case(f'voice {mode} {level} {tasks}', motion(7, mode, level, tasks))
        for ms in (0, 333, 700):
            await a.case(f'voice {mode} {level} {tasks}: clock at {ms}', a.control(0xa0, 6, ms & 255, ms >> 8))
            await a.case(f'voice {mode} {level} {tasks}: {ms} ms', a.control(0xa0, 1, 3))
    await a.case('voice off', motion(7, 0, 0, 0), a.control(0xa0, 6, 255, 255), wait=1)
    await a.case('voice off: pixels', a.control(0xa0, 1, 3))
    await a.case('params', motion(8, 5, 4, 0, 99, 1, 0))
    await a.case('drop 6', motion(4, 6))
    await a.case('drop all', motion(4, 255))
    await a.case('motion op 99', motion(99))

    field = lambda *data: a.control(0xa8, *data)
    r = random.Random(5)
    for strip, (chars, h) in enumerate((('0123456789:', 40), ('0123456789%', 18)), 1):
        glyphs = {c: (r.randrange(8, 24), r) for c in chars}
        order = [c for c in '0123456789:%/.- ' if c in glyphs]
        level = b''.join(bytes(r.choice((0, 0, 0, 15, 15, 7)) for _ in range(glyphs[c][0] * h)) for c in order)
        data, i = bytearray(), 0
        while i < len(level):
            n = 1
            while i + n < len(level) and n < 16 and level[i + n] == level[i]: n += 1
            data.append(level[i] << 4 | n - 1)
            i += n
        await a.case(f'strip {strip}', field(1, strip, 1, 2, 3, strip, h, len(chars), *[v for c in chars for v in (ord(c), glyphs[c][0])]))
        await a.case(f'strip {strip}: data', *[field(2, strip, at & 255, at >> 8, *data[at:at + 200]) for at in range(0, len(data), 200)], wait=2)
        await a.case(f'strip {strip}: data again', field(2, strip, 0, 0, 0x10))
        await a.case(f'strip {strip}: end', field(3, strip))
    await a.case('zone', field(6, *words(480)))
    await a.case('zone, bad', field(6, *words(900)))
    await a.case('field 0, clock', field(4, 0, 1, 1, 1, 0, *words(20, 24, 200), 0))
    await a.case('field 1, battery', field(4, 1, 3, 2, 8, 0, *words(300, 150, 60), 0))
    await a.case('field 1, bad kind', field(4, 1, 9, 2, 8, 0, *words(300, 150, 60), 0))
    await a.case('fields with the next picture', field(5, 3, 1))
    await a.show('fields: picture', a.record(full(bytes(W * H)), fresh=True))
    await a.case('fields: query', field(7))
    await a.case('fields: date and 12 h', field(4, 2, 4, 1, 4, 3, *words(20, 100, 200), 0), field(4, 3, 2, 1, 2, 0, *words(300, 24, 200), 0), field(5, 15, 0), wait=1)
    await a.case('fields: pixels', a.control(0xa0, 1, 3))
    await a.case('fields: bad mask', field(5, 16, 0))
    await a.case('fields off', field(5, 0, 0), wait=1)
    await a.case('drop the strips', field(8, 255))

    await a.case('clean up', *[(0xf0, b'\xc1\x55' + a.record(b'\x0b', fresh=True))], wait=1)
    await a.case('clean: pixels', a.control(0xa0, 1, 3))
    a.alive = None
    await a.case('page close', a.control(3), wait=1.5)
    await a.case('page close again', a.control(3))
    await a.case('closed: wake', a.control(0xa2, 2))
    await a.case('closed: slot', a.control(0xa4, 1, 5, 0, 255))
    await a.case('closed: picture', (0xf0, b'\xc1\x56' + a.record(b'\x0b', fresh=True)), wait=1)
    await a.case('microphone', (0x0d, a.s.envelope(58, dict(rc=1))), wait=2)
    await a.case('microphone off', (0x0d, a.s.envelope(58, dict(rc=2))), wait=1.5)


async def microphone(a):
    """Type 58 with every key, right and wrong, and what comes back: the events 0xB3, the sound as one line."""
    async def ask(name, wait=2.0, **request): await a.case(f'{len(a.rows)} {name} {compact(**request)}', (0x0d, a.s.envelope(58, request)), wait=wait)
    async def close(): await ask('close', rc=2, wait=1.5)
    await a.open()
    await a.register()
    await a.case('query', a.control(1))
    await a.case('open', a.control(2))
    await a.pipe.rnlink(*a.control(0xa0, 13, 0xfe))     # 107 only: the emulator cannot run the stock's voice detector, it would stop the firmware
    await asyncio.sleep(0.5)
    for request in (dict(rc=1), dict(rc=1, flags=1), dict(rc=1, ch=2), dict(rc=1, ch=2, pickup='around', flags=1), dict(rc=1, ch=1)):
        await ask('open', **request)
        await close()
    for rate in (0, 1, 2):                              # the app's own request is the last one
        await ask('open', rc=1, ch=2, pickup='ahead', rate=rate, lag=500, fast=0, wait=3)
        if rate == 2:
            await ask('while it runs', rc=1, ch=2, pickup='around', rate=2, lag=500, fast=0)
            await ask('while it runs', rc=1, ch=2, pickup='ahead')
            await ask('while it runs', rc=1)
            await ask('while it runs', rc=1, ch=2, rate=9)
            await a.case('query while it runs', a.control(1))
        await close()
    await ask('open', rc=1, ch=2, rate=1, lag=2000, fast=1, wait=3)
    await close()
    for wrong in (dict(ch=2, rate=3), dict(ch=2, rate=-1), dict(ch=2, rate='1'), dict(ch=2, lag=50), dict(ch=2, lag=2001), dict(ch=2, fast=5), dict(rate=1), dict(lag=500),
                  dict(ch=1, fast=1)):
        await ask('wrong', rc=1, **wrong, wait=1.2)
    await ask('unknown key', rc=1, colour=7)
    await close()
    await close()
    await ask('open', rc=1, ch=2, pickup='ahead', rate=2, lag=500, fast=0)
    await a.case('fold while it runs', bench=dict(hinge='fold'), wait=3)
    await ask('folded', rc=1)
    await ask('folded', rc=1, ch=2, pickup='ahead', rate=2, lag=500, fast=0)
    await a.case('unfold', bench=dict(hinge='open'), wait=3)
    await ask('open again', rc=1, ch=2, pickup='ahead', rate=2, lag=500, fast=0)
    await close()
    await a.case('query at the end', a.control(1))


async def together(a, seconds=10):
    """The app's own request for two channels while pictures go out as fast as they are acknowledged. Only ours: kind 2 is our own report."""
    await a.open()
    await a.register()
    await a.case('open', a.control(2))
    p, q, acks, at = picture(5), picture(6), 0, time.monotonic()
    await a.pipe.rnlink(0x0d, a.s.envelope(58, dict(rc=1, ch=2, pickup='ahead', rate=2, lag=500, fast=0)))
    sounds, answers = [], a.pipe.queue(0xf0)
    while time.monotonic() - at < seconds:
        data, stream = a.record(bundle(box(q if acks & 1 else p, 40, 20, 240, 120)), fresh=not acks), (a.pipe.sequence + 1) & 255
        parts = [data[i:i + 240] for i in range(0, len(data), 240)]
        for i, part in enumerate(parts): await a.pipe.rnlink(0xf0, bytes([1 | (0x80 if i == 0 else 0) | (0x40 if i == len(parts) - 1 else 0), stream]) + part)
        left = 2
        while left:                                     # an ACK for each lens
            left -= (await asyncio.wait_for(answers.get(), 10))[0] == 1
        acks += 1
    took = time.monotonic() - at
    await a.pipe.rnlink(0xf3, a.s.envelope(2, {}))
    report = json.loads((lambda m: m[m.index(b'{'):m.rindex(b'}') + 1])(await asyncio.wait_for(a.pipe.queue(0xf3).get(), 10)))
    await a.pipe.rnlink(0x0d, a.s.envelope(58, dict(rc=2)))
    await asyncio.sleep(1)
    while not a.pipe.queue(0x0d).empty(): sounds.append(a.pipe.queue(0x0d).get_nowait())
    result = dict(seconds=round(took, 1), pictures=acks, bytes=len(data), packets=len(sounds), sound=sound(sounds), report=report)
    print(json.dumps(result, ensure_ascii=False), flush=True)
    a.rows.append(['together', result])


# ---- comparing -----------------------------------------------------------------------------------------------

def plain(business, text):
    """One answer without its time, and an ACK without the number of its stream."""
    p = bytearray.fromhex(text)
    blank = {0x07: (3, 4), 0xa7: (1, 6), 0xa9: (8, 4), 0x01: (1, 1), 0x03: (1, 1)}.get(p[0] if p else 0) if business == 'f0' else None
    if blank: p[blank[0]:blank[0] + blank[1]] = bytes(blank[1])
    if business == 'f0' and p[0] == 0xa3: p = bytes([0xa3, p[2], p[3]]) + p[12:16]              # lens, status, CRC
    if business == 'f0' and p[0] == 0xa9:
        p = p[:13]                                      # QUERY: counters
        p[12] &= 0xfc                                   # worn: 107 repeats an old value, ours says "unknown"
    if business == 'f0' and p[0] == 0x15 and len(p) == 167:                                     # DIAG: of the microphone stream what is no counter
        return f'diag: kind {p[81] & 3}, keys {p[82]:#x}, mode asked {p[84]}, refused {p[85]:#x}, rate {p[149]}, bound {p[150]}, two channels {p[151] >> 2 & 1}, fast {p[151] & 65:#x}'
    if business == '0d': return 'sound' if p[:4] == b'\x08\x01\x10\x3b' else p.hex()
    if business != 'f0' and b'{' in p: return f'type {p[3]} ' + reads(json.loads(p[p.index(b'{'):p.rindex(b'}') + 1]))
    return p.hex()


def sound(packets):
    """All type 59 messages of a case as one line: what a packet holds, the fields 5 and 6, whether numbers are missing."""
    kinds, numbers = set(), []
    for p in packets:
        fields, at = {}, 0
        def number():
            nonlocal at
            value = shift = 0
            while True:
                byte, at = p[at], at + 1
                value, shift = value | (byte & 127) << shift, shift + 7
                if byte < 128: return value
        while at < len(p):
            tag = number()
            if tag & 7 == 2:
                size = number()
                fields[tag >> 3], at = p[at:at + size], at + size
            else: fields[tag >> 3] = number()
        opus = fields[4]
        config, code = opus[0] >> 3, opus[0] & 3
        one = (10, 20, 40, 60)[config & 3] if config < 12 else (10, 20)[config & 1] if config < 16 else (2.5, 5, 10, 20)[config & 3]
        frames = opus[1] & 63 if code == 3 else 1 if code == 0 else 2
        mode = fields.get(6)
        kinds.add(f"{one * frames:g} ms, {'two channels' if opus[0] & 4 else 'one channel'}, {'full' if len(opus) in (239, 240) else len(opus)} size, "
                  + ('no mode' if mode is None else f'mode {mode & 0xfc:#x}'))
        if 5 in fields or 6 in fields: numbers.append(fields.get(5, 0))
    gaps = sum(b - a - 1 for a, b in zip(numbers, numbers[1:]))
    return f"sound: {' | '.join(sorted(kinds))}" + (f'; numbers from {"0" if numbers[0] == 0 else "later"}, {gaps} missing' if numbers else '')


def lines(rows):
    packets = [bytes.fromhex(p) for b, p in rows if b == '0d' and p.startswith('0801103b')]
    out = [f'{b} {plain(b, p)}' for b, p in rows if not (b == '0d' and p.startswith('0801103b'))]
    out = [line for i, line in enumerate(out) if 'diag:' not in line or line not in out[:i]]            # 107 answers a question with two of them
    return out + ([f'0d {sound(packets)}'] if packets else [])


def reads(o):
    """What shared/device.js takes out of the launcher's JSON; the stock says much more."""
    for name, keys in (('generalStatus', ('automaticBrightness', 'brightness', 'hallStatus')), ('generalSettings', ('crownConfig', 'wakeupConfig'))):
        if name in o: return f'{name} ' + json.dumps({k: o[name].get(k) for k in keys})
    inner = o.get('payload', {}).get('data')
    try: inner = json.loads(inner)
    except (TypeError, ValueError): pass
    if isinstance(inner, dict): inner = {k: v for k, v in inner.items() if k in ('headup_switch', 'headup_degree', 'crown_switch', 'double', 'longPress', 'ai_voice_wakeup', 'inBox')} or ''
    return f"{o.get('cmd')} {o.get('payload', {}).get('value')} {o.get('payload', {}).get('mode')} {json.dumps(inner)}"


def compare(first, second):
    one, two = (dict(json.loads(Path(p).read_text())) for p in (first, second))
    names = list(one)
    if len({any(p.startswith('ab') for rows in side.values() for _, p in rows) for side in (one, two)}) == 2:       # one of them plays no motion: 107 as it is on the glasses
        del names[names.index('slots'):names.index('motion op 99') + 1]
        print(f'{len(one) - len(names)} cases about slides, focus and voice line are left out: only one of the two knows them')
    same = 0
    for name in names:
        a, b = (lines(side.get(name, [])) for side in (one, two))
        if a == b: same += 1
        else: print(name, *[f'  first  {line[:200]}' for line in a] or ['  first  -'], *[f'  second {line[:200]}' for line in b] or ['  second -'], sep='\n')
    print(f'{same} of {len(names)} cases are equal')
    return same == len(names)


if __name__ == '__main__':
    if sys.argv[1] == '--compare': sys.exit(not compare(*sys.argv[2:4]))
    asyncio.run(talk(int(sys.argv[1]), sys.argv[2], microphone if sys.argv[3:] == ['microphone'] else None))
