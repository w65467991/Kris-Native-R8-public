#!/usr/bin/env python3
"""The first minutes of our own firmware: asks it for everything we want to know, the most important first, and writes each answer down at once.

  trial.py PORT OUT [--image FILE] [--real-glasses] [--alone] [--keep] [--steps NAME ...]

PORT: a pipe to glasses on this Mac, "Contract 1" of lens-native/docs/architecture.md: the emulator's phone (rehearse.py starts both), or the
rig's relay to the real ones. There is no default, and the rig's ports are refused without --real-glasses, which is the owner's word.
--image: the nuttx_ap.bin or the package that was flashed. The glasses must then be exactly that image: IDENT KRIS-NUTTX/ and its BUILD (201, 202 ...),
its profile and its commit. Required with --real-glasses.
OUT: a new folder. docs/FIRST-TRIAL.md says what must be true before, what each result means and when to stop.

A trial image writes no flash and ends by itself, so what does not reach this Mac in time is lost. Therefore:
- it waits for the port as long as it must (the rig keeps everybody out until a flash is over), and goes on only with a trial image of ours;
- every frame is in frames.jsonl before anybody looks at it, results.json is new after each step, and the glasses' log and state are fetched
  every few seconds all the time;
- after a break it connects and registers again and repeats the step; a step that does not fit into the time left is skipped;
- at the end it asks the glasses to end the trial (--keep: lets them run until their own end) and waits until the old firmware answers.

On a DSP_TRIAL image, ladder and stop lines go straight to ladder-lines.txt. A break during a DSP step leaves the glasses to end their trial.

It can read, draw on the lens and listen, nothing else: MESSAGES below is everything it can say, and the update receiver (business 0x09) is not
in it. --alone leaves out the steps that need the wearer. Any Python from 3.9 on, and `swift` for the letters."""

import argparse
import asyncio
import secrets
import hashlib
from datetime import datetime
import json
import os
from pathlib import Path
import re
import statistics
import struct
import subprocess
import sys
import time
import zipfile
import zlib

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / 'bt'), str(HERE.parents[3] / 'lens-native/bench')]
import smoke_client as wire  # noqa: E402  frames, registration fields, IDENT
sys.path.insert(0, str(HERE.parents[1]))
import pack_ota  # noqa: E402  the build text of an image
from app import crc16, rle  # noqa: E402  the app's pictures

RIG = (47800, 47801, 47802, 47883, 47900)               # real glasses, or somebody else's
HELLO, SOUND, STATE, LENS, REPORT = 0x10, 0x0d, 0x0f, 0xf0, 0xf3
LINK, MICROPHONES, RECORD, LOG, BOARD, END, SLEEP_TEST = 1, 2, 3, 4, 5, 6, 7  # kinds of report: rayneo_report.h, rayneo_link.h, rayneo_audio.h
MESSAGES = {SOUND: {58}, STATE: {1}, REPORT: {LINK, MICROPHONES, RECORD, LOG, BOARD, END, SLEEP_TEST}}
CONTROLS = {1, 2, 3, 4, 0xa0, 0xa2}                     # LENS: who are you, page open, close, keep, screen CRC, screen on / off
OURS, BEFORE = 'KRIS-NUTTX/', 'GLASSLYCFW-IO/'
CLICK, UP, DOWN, DOUBLE, HOLD = 0, 1, 2, 3, 11
TAIL = 12                                               # seconds kept for the last look at the log and the end
D3_BUDGET = 160
D5_BUDGET = 35
D5_KWS_PERIODS = (12, 30, 6)
D5_KWS_BUDGET = sum(D5_KWS_PERIODS) + 6
# 209: the first ladder holds 15 s after the HiFi4's first sleep request and probes memory one read at a time (+20 s); 'wfi' lets the M55 idle in WFI for
# WFI_SECONDS with the DSP up (the image forbids it otherwise), between the second start and the second stop (docs/TRIAL-208-RESULT.md)
WFI_SECONDS = 15
# 211: 'capture' right after the first ladder, while the DSP is up: the microphones through the DSP, the core function, read before any stop can take the DSP
# down (on 210 the stop failed its readback and quiet found the DSP down). The image records CAPTURE_SECONDS - 1 s, stops, starts again and records 1 s;
# its counts (frames, bytes, gaps, late, licence) come back in the report's mic.dsp, no audio leaves the glasses.
# 213: 'capture0' first, the same capture with "sysfreq": 0 (trial only: the recorder does not ask for the stock's system clock, 212's behaviour), then
# 'capture' as the product records (the recorder asks for level 0x13 before its source Add and releases it after the stop, as the stock): an A/B in one boot.
# 214: the A/B by the HiFi4's lifetime: the first ladder and capture0 with "sysfreq": 0 (no vote at all: 213's level 0x0b, the reference), the stop, then
# ladder2 takes the HiFi4's vote for 0x13 before its start (the raise with no HiFi4 running; released after stop2's part 6, as the stock holds 0x13 whenever
# awake), and 'capture' records under it. A raise under a running HiFi4 is never asked for. If the raise freezes, the first half's lines are out already.
CAPTURE_SECONDS = 5
# 215: 'serve' after capture, under the same hold: for SERVE_SECONDS the HiFi4's frames feed the phone's ordinary open. This program lets go of the
# port after "D3 serve window open", the rig hands the glasses to the app in local mode, and the owner records in its 录音 page and plays it back (the
# owner's choice, 2026-12-12). No sound reaches the Mac. After the window it comes back, reads the report's "serve" counts and asks for one press.
SERVE_SECONDS = 120
DSP_STEPS = {'ladder': 80, 'capture0': CAPTURE_SECONDS + 15, 'stop': 20, 'ladder2': 80, 'capture': CAPTURE_SECONDS + 15,
             'serve': SERVE_SECONDS + 150, 'wfi': WFI_SECONDS + 10, 'stop2': 20}
# step name -> the d3 command and its extra fields; otherwise the name without a trailing 2
DSP_COMMANDS = {'ladder': ('ladder', {'sysfreq': 0}), 'capture0': ('capture', {'sysfreq': 0})}
DSP_LAST = {'banks24': 20}     # last of all: only the stores 207 made beyond the stock for banks 24-31; it may end the link (the 90 s watch brings 110 back)
SCALE = float(os.environ.get('TRIAL_TIME_SCALE', 1))   # test_trial.py only: its made-up glasses sleep 10 times shorter
WOKEN, ARMED = 0x5357, 0x5354                          # the sleep test's note in the record, bsp/sleep.h: 'SW' | 0x8000 if the watchdog woke it | seconds; 'ST'
WATCHDOG_LINE, TIMER_LINE = 10, 59
HOLD_THE_CROWN = '告诉戴眼镜的人：请按住旋钮，数到十二再松开，然后等几分钟。'

PAGES = [dict(name='test', test=True, lines=['方框完整，按一下旋钮', '缺边、花屏、两眼不一样，连按两下']),
         dict(name='quiet', lines=['请安静五秒', '先不要说话']),
         dict(name='wearer', lines=['请大声从一数到十']),
         dict(name='other', lines=['用另一台手机放一段有人说话的视频', '你自己不要出声。放不了就按一下旋钮']),
         dict(name='forward', lines=['把旋钮往前连续转一段', '朝镜片方向，像平时翻页那样']),
         dict(name='back', lines=['现在往回连续转一段', '也像平时那样转']),
         dict(name='dark', lines=['屏幕马上变黑，这是正常的', '黑了以后数到十', '然后先低头，再抬头']),
         dict(name='double', lines=['请连按两下旋钮']),
         dict(name='hold', lines=['请按住旋钮，数一、二，再松开', '不要按更久']),
         dict(name='light', lines=['请用两只手捂住眼镜正面', '数到五再放开']),
         dict(name='fold', lines=['请摘下眼镜，合上镜腿', '数到二十，再打开、戴上']),
         dict(name='wait', lines=['请等一下']),
         dict(name='sleep', lines=['屏幕会黑一分钟左右，这是正常的', '什么都不用按，也不要合上']),
         dict(name='dark2', lines=['屏幕再黑二十秒', '不用动它']),
         dict(name='fold2', lines=['最后一次：请摘下眼镜，合上镜腿', '数到二十，再打开、戴上']),
         dict(name='serve', lines=['跟手机上的 Kris 打字：开始录音', '说十秒话，再打：停止录音', '然后在「记忆」里回放听', '请在两分钟内做完']),
         dict(name='serve2', lines=['跟手机上的 Kris 打字：开始录音', '先自己说十秒，再用另一台手机放十秒视频', '再打：停止录音，然后回放听', '请在两分钟内做完']),
         dict(name='serve_end', lines=['试听结束', '声音清楚，按一下旋钮', '听不清或有杂音，连按两下']),
         dict(name='end', lines=['试完了，谢谢', '眼镜马上重启，会黑两三分钟', '请不要按它，也不要合上'])]


D3_PAGES = [dict(name='d3_wearer', lines=['请连续说话十秒']),
            dict(name='d3_video', lines=['请播放一段有说话声的视频十秒', '你自己不要出声']),
            dict(name='d3_fold', lines=['请摘下眼镜，合上镜腿', '保持合上，直到测试结束'])]

D5_PAGES = [dict(name='bth_nod', lines=['请慢慢低头，再抬头一次']),
            dict(name='bth_fold', lines=['请摘下眼镜，合一下镜腿', '合上约十秒，再打开戴回眼镜']),
            dict(name='bth_phrase', lines=['通道测试：说三次 Hey RayNeo', '每次间隔约三秒', '只测一次，正式词是 Hey Kris']),       # the stock's model knows only its own word; ours comes with D6/D7
            dict(name='bth_talk', lines=['请随便聊其他话题三十秒', '不要重复唤醒词']),
            dict(name='bth_quiet', lines=['请保持安静，直到下一条提示'])]

class Lost(Exception): pass                             # the link broke while we waited
class Wrong(Exception): pass                            # not a trial image of ours
class Again(Exception): pass                            # our image has started a second time


def envelope(payload):
    """[1 version][2 kind][3 text][4 data][5 number][6 mode] in protobuf's encoding, as a dict."""
    out, at = {}, 0

    def varint():
        nonlocal at
        value = shift = 0
        while True:
            value, shift, at = value | (payload[at] & 127) << shift, shift + 7, at + 1
            if payload[at - 1] < 128: return value
    while at < len(payload):
        tag = varint()
        if tag & 7 == 2:
            size = varint()
            out[tag >> 3], at = payload[at:at + size], at + size
        elif tag & 7 == 0: out[tag >> 3] = varint()
        else: raise ValueError('no envelope')
    return out


def kind(payload):
    try: return envelope(payload).get(2)
    except (IndexError, ValueError): return None


# ---- the pipe ------------------------------------------------------------------------------------------------

class Pipe:
    """One TCP connection after the other to the same port, RNLink frames on it, registered as a guest."""

    def __init__(self, port, out, say, keep_sound=True):
        # The owner's rule: microphone audio stays on the phone; the Mac gets counts and labels. On the real glasses (keep_sound False) a
        # sound frame is written as its size and kind only, never its bytes.
        self.port, self.say, self.start, self.keep_sound = port, say, time.monotonic(), keep_sound
        self.file = (out / 'frames.jsonl').open('a', buffering=1)
        self.reader = self.writer = self.task = self.trouble = None
        self.up, self.epoch, self.mtu, self.number = False, 0, 23, int.from_bytes(os.urandom(2), 'big')
        self.seen, self.news = [], asyncio.Event()      # every frame: (time, business, payload)
        self.notified, self.bad, self.pairing = [], 0, None
        self.on_ladder = None

    def now(self): return round(time.monotonic() - self.start, 3)

    def record(self, business, payload):
        if business == SOUND and not self.keep_sound: self.note(business=f'{business:02x}', size=len(payload), kind=kind(payload))
        else: self.note(business=f'{business:02x}', data=payload.hex())
    def note(self, **fields): self.file.write(json.dumps(dict(t=self.now(), **fields), ensure_ascii=False) + '\n')

    def tell(self):
        self.news.set()
        self.news = asyncio.Event()

    def broke(self, why):
        if self.up: self.note(lost=why)
        self.up, self.epoch, self.buffer = False, self.epoch + 1, bytearray()
        self.tell()

    def close(self):
        if self.writer: self.writer.close()
        if self.task: self.task.cancel()
        self.writer = self.task = None
        self.broke('closed by us')

    async def dial(self):
        self.close()
        self.reader, self.writer = await asyncio.wait_for(asyncio.open_connection('127.0.0.1', self.port), 5)
        self.task = asyncio.ensure_future(self.pump())

    async def pump(self):
        try:
            while True:
                what, size = struct.unpack('>BH', await self.reader.readexactly(3))
                data = await self.reader.readexactly(size)
                if what == wire.T_LINK:
                    up, self.mtu = bool(data[0]), struct.unpack('>H', data[1:3])[0]
                    self.note(link=up, mtu=self.mtu)
                    self.broke('link down')             # also before an "up": a new link knows nothing of the old one
                    self.up = up
                    self.tell()
                elif what == wire.T_PAIRING:
                    self.pairing = data
                    self.tell()
                elif what == wire.T_NOTIFY: self.take(data)
                elif what == wire.T_BENCH_EVT:
                    text = data.decode(errors='replace')
                    self.note(pipe=text)
                    if '"error"' in text and text != self.trouble: self.say('the pipe says: ' + text)
                    self.trouble = text
        except (asyncio.IncompleteReadError, ConnectionError):
            self.writer = None
            self.broke('the port closed the connection')

    def take(self, data):
        self.notified.append((time.monotonic(), len(data)))
        self.buffer += data
        while len(self.buffer) >= 4:
            magic, size = struct.unpack_from('>2sH', self.buffer)
            if magic not in (b'\xaa\x55', b'\x55\xaa') or size < 4:         # something is missing: on to the next beginning
                self.bad += 1
                at = self.buffer.find(b'\xaa\x55', 1)
                del self.buffer[:at if at > 0 else len(self.buffer)]
                continue
            if len(self.buffer) < size + 6: return
            body, crc = bytes(self.buffer[4:4 + size]), struct.unpack_from('>H', self.buffer, 4 + size)[0]
            if wire.crc_hqx(body, 0) != crc:
                self.bad += 1
                del self.buffer[:2]
                continue
            del self.buffer[:size + 6]
            at = 3 + (body[2] >> 1 & 1) + (body[2] >> 5)
            if magic != b'\xaa\x55' or at >= len(body): continue
            business, payload = body[at], body[at + 1:]
            self.record(business, payload)
            if self.on_ladder and business == REPORT and kind(payload) == MICROPHONES:
                try: line = json.loads(envelope(payload).get(3, b'{}')).get('ladder')
                except (ValueError, AttributeError): line = None
                if isinstance(line, dict):
                    self.on_ladder(line)
                    self.tell()
                    continue
            self.seen.append((self.now(), business, payload))
            self.tell()

    def send(self, business, payload):
        if business not in (HELLO, LENS, *MESSAGES): raise AssertionError(f'business {business:#x} is not for this program')
        if not self.up or not self.writer: raise Lost('not connected')
        self.number = self.number + 1 & 0xffff
        packet, step = wire.frame(self.number, business, payload), max(self.mtu - 3, 20)
        for at in range(0, len(packet), step):
            part = packet[at:at + step]
            self.writer.write(struct.pack('>BH', wire.T_WRITE, len(part)) + part)

    async def until(self, ready, seconds):
        """Waits until ready() is neither None nor False and returns it. Lost if the link breaks meanwhile, TimeoutError when it takes too long."""
        epoch, end = self.epoch, time.monotonic() + seconds
        while True:
            value = ready()
            if value is not None and value is not False: return value
            if self.epoch != epoch or not self.up: raise Lost('the link broke')
            try: await asyncio.wait_for(self.news.wait(), max(0.01, end - time.monotonic()))
            except asyncio.TimeoutError:
                if time.monotonic() >= end: raise

    async def find(self, test, seconds, since):
        """The first frame from number `since` on that the test likes."""
        at = since

        def ready():
            nonlocal at
            while at < len(self.seen):
                at += 1
                if test(*self.seen[at - 1][1:]): return self.seen[at - 1][2]
        return await self.until(ready, seconds)

    async def ask(self, business, what, data=None, seconds=8, answer=None):
        if what not in MESSAGES[business]: raise AssertionError(f'{business:#x}: {what} is not for this program')
        since = len(self.seen)
        self.send(business, wire.envelope(what, data or {}))
        if answer is False: return None
        reply = envelope(await self.find(lambda b, p: b == business and kind(p) == what, seconds, since))
        return json.loads(reply.get(3, b'{}')), reply.get(4, b'')

    def control(self, *data):
        if data[0] not in CONTROLS: raise AssertionError(f'control {data[0]:#x} is not for this program')
        self.send(LENS, bytes([wire.PKT_CONTROL, self.number & 255, *data]))

    async def register(self):
        self.pairing = None
        self.writer.write(struct.pack('>BH', wire.T_READ_PAIRING, 0))
        info = await self.until(lambda: self.pairing, 10)
        self.note(pairing=info.hex())
        glasses, bound = info[:6], info[7:13]           # glasses with an owner answer only to his phone's name; the proof is the guests' one
        phone = bound if any(bound) else wire.PHONE_ID

        async def command(tag, fields, answer):
            since = len(self.seen)
            self.send(HELLO, wire.field(tag, b''.join(wire.field(k, v) for k, v in fields)))
            await self.find(lambda b, p: b == HELLO and any(t == answer for t, _ in wire.fields(p)), 15, since)
        await command(17, [(16, b'\x01'), (17, phone), (18, b'R8 trial'), (19, b'\x02'), (22, b'Apple'), (23, b'Mac'),
                           (27, b'\x02' if any(bound) else b'\x01')], 17)
        nonce = os.urandom(4)
        await command(24, [(16, nonce), (17, hashlib.sha256(nonce + phone + glasses + wire.SALT).digest())], 25)


# ---- the trial -----------------------------------------------------------------------------------------------

class Trial:
    def __init__(self, options, pages):
        self.options, self.out, self.pages = options, options.out, pages
        self.pipe = Pipe(options.port, options.out, self.say, keep_sound=not options.real_glasses)
        self.results, self.missing = {}, set()          # missing: reports that this image does not have
        self.ends, self.boots, self.log_at, self.page, self.old, self.name = None, None, 0, False, None, None
        self.boards = []                                # every report 5
        self.radio, self.asked_to_end = None, False     # radio: analog.state of the record
        self.hush, self.halt = False, None              # hush: watch() asks nothing; halt ends the steps
        self.deep_on = False                            # deep sleep switched on after the watchdog has woken the test sleep
        self.dsp_trial = (options.meant or {}).get('dsp_trial', False)
        self.ladder_lines, self.ladder_gaps, self.ladder_n = [], [], 0
        if self.dsp_trial: self.pipe.on_ladder = self.ladder_line

    def say(self, text): print(f'{self.pipe.now() if hasattr(self, "pipe") else 0:7.1f}  {text}', flush=True)
    def left(self): return self.ends - time.monotonic() if self.ends else 0

    def save(self, name=None, **fields):
        if name:
            self.results[name] = {**self.results.get(name, {}), **fields}
            self.say(f'{name}: ' + json.dumps(fields, ensure_ascii=False)[:600])
        new = self.out / 'results.new'
        new.write_text(json.dumps(self.results, indent=1, ensure_ascii=False))
        new.replace(self.out / 'results.json')

    # ---- connection

    async def reach(self, seconds):
        """Connects, registers and looks who answers. 'ours', 'old', or None when nobody did within that time."""
        end, pipe, failures = time.monotonic() + seconds, self.pipe, 0
        self.page = False
        while time.monotonic() < end:
            try:
                if not pipe.writer or failures > 1:
                    await pipe.dial()
                    failures = 0
                if not pipe.up:
                    while not pipe.up and pipe.writer and time.monotonic() < end:
                        try: await asyncio.wait_for(pipe.news.wait(), 1)
                        except asyncio.TimeoutError: pass
                    if not pipe.up:
                        await asyncio.sleep(1)
                        continue
                await pipe.register()
                return await self.who()
            except (OSError, Lost, asyncio.TimeoutError) as error:
                failures += 1
                pipe.note(failed=f'{type(error).__name__}: {error}')
                await asyncio.sleep(1)
        return None

    async def who(self):
        for attempt in range(3):
            since = len(self.pipe.seen)
            self.pipe.control(wire.CTRL_QUERY)
            try: ident = wire.parse_ident(await self.pipe.find(lambda b, p: b == LENS and p[:1] == b'\x11', 5, since))
            except asyncio.TimeoutError: continue
            break
        else: raise Wrong('these glasses do not say who they are (stock firmware?)')
        if ident['name'].startswith(BEFORE):
            self.old = ident['name']
            return 'old'
        if not ident['name'].startswith(OURS): raise Wrong(f'this is {ident["name"]}, not ours')
        meant = self.options.meant
        if meant and meant['name'] and ident['name'] != meant['name']: raise Wrong(f'the glasses run {ident["name"]}, the image given is {meant["name"]}')
        self.name = ident['name']
        record, _ = await self.pipe.ask(REPORT, RECORD)
        profile, now = str(record.get('profile')), record.get('now', {})
        if not re.fullmatch(r'TRIAL \d+S', profile): raise Wrong(f'the profile is {profile!r}, not that of a trial image')
        if meant and (profile, record.get('source')) != (meant['profile'], meant['source']):
            raise Wrong(f'{self.name} says {profile}, {record.get("source")}; the image given says {meant["profile"]}, {meant["source"]}')
        self.ends = time.monotonic() + record.get('left', 0)
        fresh = self.boots is None or now.get('boots') != self.boots
        if self.boots is not None and fresh:
            self.boots = now.get('boots')
            self.save('started again', ok=False, record=record)
            await self.read_log()
            if not now.get('stuck'): raise Again            # it asks for the old firmware itself: hw/boot.md, "The guard"
        self.boots = now.get('boots')
        if now.get('stuck'):
            self.save('record', ok=False, ident=ident, **record)
            await self.read_log()
            raise Wrong('our image is NOT on trial and found no way back ("stuck"): docs/FIRST-TRIAL.md, section 3, "stuck"')
        if fresh: self.analog(now)
        if fresh:                                       # a third word other than 1: this second stage counts differently, the trial runs all the same
            self.save('record', ok=now.get('block', [])[:2] == ['4f544156', '50454e44'] and bool(re.fullmatch('[0-9a-f]{40}', record.get('source', ''))),
                      counted=now.get('block', [])[2:] == ['00000001'], ident=ident, **record)
        return 'ours'

    def analog(self, now):
        """Supply, trims and PSRAM as the stock has them? Only then does the radio say something about these glasses. Older images do not tell."""
        analog = now.get('analog') or {}
        self.radio = analog.get('state')
        self.save('analog', **{**analog, 'ok': None if self.radio is None else self.radio == 'stock' and not analog.get('lost')})
        self.say('analog, whole: ' + json.dumps(analog))
        self.warn()

    def warn(self):
        if self.radio == 'stock': return
        what = f'IS NOT SET AS IN THE STOCK (analog.state: {self.radio})' if self.radio else 'MAY NOT BE SET AS IN THE STOCK (this image does not tell)'
        self.say(f'!!! THE RADIO {what}: take no result about rssi, range, rate or drops from this run')

    async def read_log(self):
        """What is new in the glasses' log, into glasses-log.txt."""
        text = b''
        while True:
            head, data = await self.pipe.ask(REPORT, LOG, {'from': self.log_at})
            if data and self.log_at != head['from']:
                with (self.out / 'glasses-log.txt').open('ab') as file: file.write(f'\n[bytes {self.log_at} to {head["from"]} are gone]\n'.encode())
            if data and head['from'] + len(data) > self.log_at:             # two readers may meet: the steps and watch()
                with (self.out / 'glasses-log.txt').open('ab') as file: file.write(data[max(0, self.log_at - head['from']):])
                self.log_at = head['from'] + len(data)
            text += data
            if not head.get('more') or not data: return text.decode(errors='replace')

    async def board(self):
        """Report 5, or None if this image has none. Reports are answered in order, so the next one's answer says that this one is missing."""
        if BOARD in self.missing: return None
        since = len(self.pipe.seen)
        await self.pipe.ask(REPORT, BOARD, answer=False)
        if not self.boards: await self.pipe.ask(REPORT, RECORD)
        else: await self.pipe.find(lambda b, p: b == REPORT and kind(p) == BOARD, 8, since)
        for _, business, payload in self.pipe.seen[since:]:
            if business == REPORT and kind(payload) == BOARD:
                self.boards.append(json.loads(envelope(payload)[3]))
                if 'left' in self.boards[-1]: self.ends = time.monotonic() + self.boards[-1]['left']
                return self.boards[-1]
        self.missing.add(BOARD)
        self.say('this image has no report 5: no currents, light, angle or load')

    async def watch(self):
        """Beside the steps: the state and the log every few seconds, and the page's lease. Nothing here may end the trial."""
        kept = 0
        while True:
            await asyncio.sleep(5)
            try:
                if not self.pipe.up or not self.ends or self.hush: continue
                board = await self.board()
                await self.read_log()
                if self.has_bth() and self.options.keep and board:
                    status = board.get('bth', {})
                    if status.get('verified') and self.results.get('bth stop', {}).get('report') != status:
                        self.save('bth stop', **self.bth_result(status))
                if self.page and time.monotonic() - kept > 40:
                    kept = time.monotonic()
                    self.pipe.control(4)
            except (Lost, asyncio.TimeoutError): pass
            except Exception as error: self.say(f'watch: {type(error).__name__}: {error}')

    # ---- lens

    async def show(self, name):
        """Opens the page if needed and draws a sentence; True when the glasses say that they have it."""
        pipe, pixels = self.pipe, self.pages[name]
        for line in next(p['lines'] for p in PAGES + D3_PAGES + D5_PAGES if p['name'] == name): self.say('>>> ' + line)
        if not self.page:
            since = len(pipe.seen)
            pipe.control(wire.CTRL_PAGE_OPEN)
            if (await pipe.find(lambda b, p: b == LENS and p[:1] == b'\x13', 8, since))[1] != 1: return False
            pipe.control(0xa2, 1, 0, 0, 0)              # the screen stays on until we say otherwise
            self.page = True
        pipe.control(0xa2, 2, 0, 0)                     # it goes dark 15 s after its start, long before the rig lets us in, and a dark lens keeps pictures back
        message = b'\x06' + rle(pixels)                 # 2 to 7 KB; not packed, so there is less that can fail
        record = struct.pack('<BHH', 1 | wire.REC_RESET_CTX, len(message), crc16(message)) + message
        for attempt in range(2):
            since, stream = len(pipe.seen), pipe.number + 1 & 255
            for at in range(0, len(record), 240):
                flags = wire.PKT_LENS | (wire.PKT_RESET if at == 0 else 0) | (wire.PKT_END if at + 240 >= len(record) else 0)
                pipe.send(LENS, bytes([flags, stream]) + record[at:at + 240])
            try: answer = await pipe.find(lambda b, p: b == LENS and p[:1] in (b'\x01', b'\x03'), 8, since)
            except asyncio.TimeoutError: continue
            if answer[0] == 1: return True
        return False

    async def gesture(self, wanted, seconds, since):
        """The wearer's first of these gestures, or None."""
        try: return (await self.pipe.find(lambda b, p: b == LENS and p[:1] == b'\x07' and p[1] in wanted, seconds, since))[1]
        except asyncio.TimeoutError: return None

    def gestures(self, since): return [p[1] for _, b, p in self.pipe.seen[since:] if b == LENS and p[:1] == b'\x07']

    async def sample(self, seconds, stop=lambda: False, quiet=False):
        """Report 5 again and again; the reports of this time. quiet: every 3 s in an image that sleeps deeply, whose sleep each question breaks."""
        out, end, every = [], time.monotonic() + seconds, 3 if quiet and self.sleeps() else 1
        while time.monotonic() < end and not stop():
            board = await self.board()                  # the gauges measure every 0.35 s
            if board: out.append(board)
            try: await self.pipe.until(stop, min(every, max(0.01, end - time.monotonic())))
            except asyncio.TimeoutError: pass
        return out

    def tests_sleep(self): return bool(self.options.meant and self.options.meant.get('sleep') == 'DEEP-TEST')

    async def note(self):
        record, _ = await self.pipe.ask(REPORT, RECORD)
        return int(record.get('now', {}).get('sleep_test', '0'), 16)

    async def sleeptest(self):
        """--sleep-test: the first deep sleep may be woken only by the watchdog or by a timer at 30 s (power.md section 6). Which one did it?"""
        if not self.tests_sleep(): return dict(ok=None, skipped='not an image built with --sleep-test')
        note, begin = await self.note(), time.monotonic()
        if note == 0:
            if not self.options.alone:
                await self.show('sleep')
                await asyncio.sleep(5)                  # time to read it
                begin = time.monotonic()
            try: armed = (await self.pipe.ask(REPORT, SLEEP_TEST, dict(sleep_test=1), 4))[0].get('sleep_test')
            except asyncio.TimeoutError: armed = None   # an image that does not wait for the request: its first deep sleep is the test
            if armed == 0: return dict(ok=False, refused='the image does not test (any more)')
            if self.page: self.pipe.control(0xa2, 3)    # the screen holds deep sleep back
            self.say('the sleep test begins: nothing is sent now; the lens is dark, the link silent')
            self.hush = True
            try: note = await self.wait_awake(begin, self.pipe.epoch)
            except Lost:
                lost = round(time.monotonic() - begin)
                self.say(f'the link ended {lost} s after the test began; who comes back?')
                self.hush = False
                found = await self.reach(self.options.back or 900)
                if found == 'old': return dict(ok=True, link_lost_after_s=lost, outcome='reset', says='the watchdog counts in deep sleep and reset the chip: by its '
                                               'first expiry as NMI (about 8 s) or by its second (16 s). The record that says which is gone with RAM')
                if found is None:
                    self.halt = 'neither'
                    return dict(ok=False, link_lost_after_s=lost, outcome='nothing', says='neither our image nor 107 for ' + str(self.options.back or 900) + ' s')
                note = await self.note()                # ours again: woken, and the link had ended meanwhile
            finally: self.hush = False
        if note == 0: return dict(ok=None, outcome='no test sleep', board=await self.board(), says='it did not sleep deeply: "refused" in the board says why. '
                                  'It stays armed: a later silence of up to 30 s is the test, and the last look reads its note')
        result = await self.judge(note)
        if result['outcome'] == 'watchdog':             # only now, and the image itself refuses it without its own note saying so
            try: on = (await self.pipe.ask(REPORT, SLEEP_TEST, dict(deep_sleep=1), 4))[0].get('deep_sleep')
            except asyncio.TimeoutError: on = None
            self.deep_on, result['deep_sleep_on'] = on == 1, on
            self.say('deep sleep is on from now' if on == 1 else f'deep sleep was not switched on: {on}')
        return result

    async def deepdark(self):
        """Dark as in the step "dark", now with deep sleep: the current to compare."""
        if not self.deep_on: return dict(ok=None, skipped='deep sleep is not on')
        if not self.options.alone:
            await self.show('dark2')
            await asyncio.sleep(4)
        elif not self.page: await self.show('wait')
        since = len(self.pipe.seen)
        self.pipe.control(0xa2, 3)
        boards = await self.sample(20, quiet=True)
        if not self.lit(since): self.pipe.control(0xa2, 2, 0, 0)
        draws = cost([b for b in boards if b.get('screen', {}).get('state') == 0])
        return dict(ok=bool(draws.get('deep_sleep', {}).get('times')), draws=draws, without=self.results.get('dark', {}).get('draws'))

    async def deepfold(self):
        """Folded as in the step "fold", now with deep sleep."""
        if not self.deep_on: return dict(ok=None, skipped='deep sleep is not on')
        out = await self.fold('fold2')
        return {**out, 'ok': out['ok'] and bool(out.get('draws', {}).get('deep_sleep', {}).get('times')), 'without': self.results.get('fold', {}).get('draws')}

    async def judge(self, note):
        """The sleep test's note, once our image answers again."""
        if note >> 16 != WOKEN:
            self.halt = 'neither'
            return dict(ok=False, note=f'{note:08x}', outcome='neither', says='asleep for good: ' + HOLD_THE_CROWN)
        seconds, by_watchdog, board = note & 0x7fff, bool(note & 0x8000), await self.board()
        sleep = (board or {}).get('sleep', {})          # test_wake: the lines pending right after the test sleep; wake: after the last sleep, older images
        wake = [int(w, 16) for w in sleep.get('test_wake', sleep.get('wake', []))]
        line = WATCHDOG_LINE if wake and wake[0] >> WATCHDOG_LINE & 1 else TIMER_LINE if len(wake) > 1 and wake[1] >> TIMER_LINE - 32 & 1 else None
        if not by_watchdog and (line == TIMER_LINE or seconds >= 25):
            self.halt = 'stop'
            return dict(ok=False, note=f'{note:08x}', woken_after_s=seconds, line=line, outcome='timer',
                        says='STOP: the timer woke it, the watchdog stands still in deep sleep. No deep sleep on the glasses before there is a backstop that counts')
        if not by_watchdog: return dict(ok=None, note=f'{note:08x}', woken_after_s=seconds, line=line, outcome='unclear', says='woken, but neither by the watchdog nor at 30 s')
        return dict(ok=True, note=f'{note:08x}', woken_after_s=seconds, line=line, outcome='watchdog', says='the watchdog woke the core: a sleep that never ends is ended')

    async def wait_awake(self, begin, epoch):
        """Silence, then the record again and again: its note, once the processor answers. 'ST' never comes back over the link: asleep is silent."""
        await asyncio.sleep(max(0, begin + 40 * SCALE - time.monotonic()))    # the timer wakes it after 30 s
        while True:
            if self.pipe.epoch != epoch: raise Lost('the link ended')     # also if it is up again: then it is a new one, to somebody else
            try:
                note = await asyncio.wait_for(self.note(), 8 * SCALE)
                if note or time.monotonic() > begin + 100 * SCALE: return note
                self.say('no test sleep yet: silent again')
                await asyncio.sleep(40 * SCALE)
                if self.pipe.epoch != epoch: raise Lost('the link ended')
            except asyncio.TimeoutError:
                if time.monotonic() > begin + 75 * SCALE: return ARMED << 16
                if not self.pipe.up: raise Lost('the link ended')

    def sleeps(self): return bool(self.options.meant and (self.options.meant.get('sleep') or '').startswith('DEEP'))

    # ---- steps, each returns a dict with "ok": True, False, or None for "look at the numbers"

    async def log(self):
        text = await self.read_log()
        if 'TEST-HOOKS' in text: raise Wrong('this image acts out failures, it is for the emulator')
        return dict(ok=None, lines=text.count('\n'), drivers=re.findall(r'^(AP-NUTTX: .* -?\d+|display: .*|input: crown.*|power: left.*|motion: .*|BLE: .*|update: .*)\r?$', text, re.M))

    async def battery(self):
        board = await self.board()
        try: status = (await self.pipe.ask(STATE, 1, dict(cmd='request_general_status', payload=dict(mode=0, value=0, data='')), 4))[0].get('generalStatus', {})
        except asyncio.TimeoutError: status = {}
        mv = (board or {}).get('battery', {}).get('mv', [])
        return dict(ok='battery' in status and all(3300 < v < 4600 for v in mv), status=status, board=board)

    async def link(self):
        pipe, count = self.pipe, 40
        before, _ = await pipe.ask(REPORT, LINK)
        since, first, bad = len(pipe.seen), len(pipe.notified), pipe.bad
        for _ in range(count): await pipe.ask(REPORT, LINK, answer=False)
        replies = lambda: sum(b == REPORT and kind(p) == LINK for _, b, p in pipe.seen[since:])
        try: await pipe.until(lambda: replies() >= count, 15)
        except asyncio.TimeoutError: pass
        got, part = replies(), pipe.notified[first:]
        after, _ = await pipe.ask(REPORT, LINK)
        seconds = max(part[-1][0] - part[0][0], 0.001) if part else 0
        return dict(ok=got == count and pipe.bad == bad, radio_as_stock=self.radio == 'stock', interval_ms=after['interval'] * 1.25, mtu=after['mtu'], phy=[after['phyTx'], after['phyRx']],
                    replies=f'{got} of {count}', notifications_per_s=round(len(part) / seconds) if part else 0,
                    kb_per_s=round(sum(n for _, n in part) / seconds / 1000, 1) if part else 0, damaged_frames=pipe.bad - bad, before=before, after=after)

    async def picture(self):
        pipe = self.pipe
        drawn = await self.show('test')
        since = len(pipe.seen)
        right = False
        for attempt in range(4):
            pipe.control(0xa0, 1, 3)
            try: screen = await pipe.find(lambda b, p: b == LENS and p[:1] == b'\xa3', 4, len(pipe.seen))
            except asyncio.TimeoutError: break
            right = struct.unpack_from('<I', screen, 12)[0] == zlib.crc32(self.pages['test'])
            if not screen[5] & 8: break                 # 8: the picture is still on its way to the panel
            await asyncio.sleep(0.5)
        boards = await self.sample(8) if not self.options.alone else await self.sample(10)
        eye = None if self.options.alone else next((g for g in self.gestures(since) if g in (CLICK, DOUBLE)), None)
        if eye is None and not self.options.alone: eye = await self.gesture((CLICK, DOUBLE), 10, since)
        return dict(ok=drawn and right and (self.options.alone or eye == CLICK), drawn=drawn, right_in_memory=right,
                    wearer={CLICK: 'good', DOUBLE: 'BAD'}.get(eye, 'no answer'), draws=cost(boards), screen=boards[-1].get('screen') if boards else None)

    async def sound(self, name, seconds, enough=lambda: False):
        """Opens a stream as the app does. NAME.messages: [u16 size][message] as it came, for tests/audio/app.swift and sound.swift: in the
        emulator only. From the real glasses no sound is kept on the Mac (the owner's rule); only the counts below."""
        pipe, since, reports = self.pipe, len(self.pipe.seen), []
        await pipe.ask(SOUND, 58, dict(rc=1, ch=2, pickup='around', rate=2, lag=500), answer=False)
        try:
            end = time.monotonic() + seconds
            while time.monotonic() < end and not enough():
                await asyncio.sleep(1)
                reports.append((await pipe.ask(REPORT, MICROPHONES))[0])
        finally:
            if pipe.up: await pipe.ask(SOUND, 58, dict(rc=2), answer=False)
            frames = [p for _, b, p in pipe.seen[since:] if b == SOUND and kind(p) == 59]
            if pipe.keep_sound:
                (self.out / f'{name}.messages').write_bytes(b''.join(struct.pack('<H', len(p)) + p for p in frames))
        numbers = [envelope(p).get(5, 0) for p in frames]
        gaps = sum((b - a) % 16384 - 1 for a, b in zip(numbers, numbers[1:]))
        loud = sorted((r['mic'] for r in reports[1:] or reports), key=lambda m: max(m['rms']))
        loud = loud[len(loud) // 2:]                    # people do not speak all the time
        last = reports[-1]
        stream = last['stream']                         # judged by what the image says it sent (a few may still be on their way): the emulator under load is slower than the clock
        return dict(ok=len(frames) >= stream['packets'] - 3 > 0 and not stream['dropped'] and gaps == 0 and last['mic']['alive'] == 31 and not last['mic']['error'],
                    messages=len(frames), per_s=round(len(frames) / seconds, 1), lost=gaps,
                    rms=[round(statistics.median(m['rms'][i] for m in loud) / 10, 1) for i in range(5)], load=last['mic']['load'] + last['stream']['loadMax'],
                    wearer_seen=sum(r['mic']['wearer'] for r in reports), someone_seen=sum(r['mic']['someone'] for r in reports), last=last)

    async def quiet(self):
        await self.show('quiet')
        return await self.sound('quiet', 6)

    async def wearer(self):
        await self.show('wearer')
        out = await self.sound('wearer', 9)
        if 'rms' in self.results.get('quiet', {}): out['bone_above_quiet_db'] = round(out['rms'][4] - self.results['quiet']['rms'][4], 1)        # audio.md: 20 or more
        return out

    async def other(self):
        since = len(self.pipe.seen)
        await self.show('other')
        out = await self.sound('other', 11, lambda: CLICK in self.gestures(since))
        if CLICK in self.gestures(since): return dict(ok=None, nobody=True)
        return {**out, **self.bone(out['rms'])}

    def bone(self, other):
        """Does microphone 4 hear bones and not the air? audio.md, section 14: the difference between the two speakers decides."""
        if 'rms' not in self.results.get('wearer', {}): return {}
        wearer = self.results['wearer']['rms']
        above = [r[4] - max(r[0], r[1], r[3]) for r in (wearer, other)]
        return dict(bone_above_air_db=dict(wearer=round(above[0], 1), other=round(above[1], 1)), bone_hears_the_wearer=above[0] - above[1] >= 10)

    async def crown(self):
        out, way = {}, {}                               # 107 calls the sensor's positive counts "up", and so do we
        for name in ('forward', 'back'):
            before = await self.board()
            since = len(self.pipe.seen)
            await self.show(name)
            first = await self.gesture((UP, DOWN), 12, since)
            while first is not None and await self.gesture((UP, DOWN), 2, len(self.pipe.seen)) is not None: pass        # until the crown stands still
            after, turns = await self.board(), [g for g in self.gestures(since) if g in (UP, DOWN)]
            counts = after['input']['counts'] - before['input']['counts'] if before and after and 'counts' in after.get('input', {}) else None
            # A continuous turn, as the owner uses the crown: the stock rule (375 counts within one movement, input.md) makes no
            # step of a single gentle click, so the steps are counted, not the clicks (owner, 2026-12-11: the rule stays).
            out[name] = dict(up=turns.count(UP), down=turns.count(DOWN), counts=counts, counts_per_step=counts and turns and round(counts / len(turns)))
            way[name] = len(turns) >= 2 and next((g for g in (UP, DOWN) if turns.count(g) > 0.8 * len(turns)), None)
        return dict(ok=bool(way['forward'] and way['back']) and way['forward'] != way['back'], forward_is={UP: 'up', DOWN: 'down'}.get(way['forward']), **out)

    async def dark(self):
        """Screen off: the current, then raise to wake."""
        pipe, wearer = self.pipe, not self.options.alone
        if wearer:
            await self.show('dark')
            await asyncio.sleep(5)
        elif not self.page: await self.show('wait')
        state = lambda: next((p for _, b, p in reversed(pipe.seen[since:]) if b == LENS and p[:2] == b'\xa9\0'), b'')   # [a9][0][status][lit][cause]
        since = len(pipe.seen)
        pipe.control(0xa2, 3)
        boards = await self.sample(20 if self.sleeps() else 12, quiet=True)          # a question only every 3 s with deep sleep: longer, for enough of them
        raised = any(p[:5] == b'\xa9\0\0\1\2' for _, b, p in pipe.seen[since:] if b == LENS)
        if wearer and not raised and not (boards and boards[-1].get('motion', {}).get('chip') == 0):      # without a sensor there is nothing to wait for
            boards += await self.sample(14, lambda: state()[3:4] == b'\1', quiet=True)
            raised = state()[3:5] == b'\1\2'
        if not self.lit(since): pipe.control(0xa2, 2, 0, 0)
        motion = boards[-1].get('motion') if boards else None
        return dict(ok=raised if wearer else None, went_dark=any(p[:4] == b'\xa9\0\0\0' for _, b, p in pipe.seen[since:] if b == LENS),
                    raised=raised, angles=[b['motion']['angle'] / 10 for b in boards if 'angle' in b.get('motion', {})], motion=motion,
                    draws=cost([b for b in boards if b.get('screen', {}).get('state') == 0]))         # 0 = DISPLAY_OFF

    def lit(self, since):
        states = [p[3] for _, b, p in self.pipe.seen[since:] if b == LENS and p[:2] == b'\xa9\0']
        return not states or states[-1] == 1

    async def presses(self):
        out = {}
        for name, wanted in (('double', DOUBLE), ('hold', HOLD)):
            since = len(self.pipe.seen)
            await self.show(name)
            await self.gesture((wanted,), 8, since)
            out[name] = self.gestures(since)
        return dict(ok=DOUBLE in out['double'] and HOLD in out['hold'], **out)

    async def light(self):
        before, since = await self.board(), len(self.pipe.seen)
        await self.show('light')
        boards = await self.sample(9)
        steps = [json.loads(envelope(p)[3]) for _, b, p in self.pipe.seen[since:] if b == STATE and kind(p) == 3]
        steps = [s['payload']['value'] for s in steps if s.get('cmd') == 'brightness_change']
        lux = [b['input']['lux'] / 10 for b in [before or {}, *boards] if b.get('input', {}).get('lux', -1) >= 0]
        return dict(ok=bool(lux and min(lux[1:] or lux) < lux[0] / 2 or steps), lux=lux, steps=steps)

    async def fold(self, page='fold'):
        pipe = self.pipe
        await self.show(page)
        since = len(pipe.seen)

        def hinge():                                    # the wear byte of the screen's reports: bit 3 = folded
            rows = [p for _, b, p in pipe.seen[since:] if b == LENS and p[:2] == b'\xa9\0' and len(p) > 12]
            return bool(rows[-1][12] & 8) if rows else None
        boards, folded = [], True
        try: await pipe.until(hinge, 15)
        except asyncio.TimeoutError: folded = False
        if folded:
            boards = await self.sample(28, lambda: hinge() is False, quiet=True)
            opened = hinge() is False
            if opened: pipe.control(0xa2, 2, 0, 0)
        return dict(ok=folded and opened, folded=folded, opened=folded and opened, draws=cost([b for b in boards if b.get('input', {}).get('folded', 1)]))

    async def d3_wait(self, deadline, operation, *args):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise asyncio.TimeoutError
        return await asyncio.wait_for(operation(*args), remaining)

    def has_bth(self):
        return (self.options.meant or {}).get('bth') or 'bth' in (self.options.steps or ())

    async def bth(self):
        """Watch one nod and fold with BTH up, followed by a short current sample."""
        deadline = min(time.monotonic() + D5_BUDGET, self.ends - TAIL) if self.ends else time.monotonic() + D5_BUDGET
        result = dict(ok=False, report={'state': 'waiting'})
        try:
            while True:
                board = await self.d3_wait(deadline, self.board)
                status = (board or {}).get('bth', {'state': 'not-built'})
                result['report'] = status
                if status['state'] == 'up':
                    break
                if status['state'] != 'waiting':
                    result['ok'] = None if status['state'] == 'not-built' else False
                    return result
                await self.d3_wait(deadline, asyncio.sleep, 0.5)
            if self.options.alone:
                return dict(**result, skipped='no wearer')

            async def observe(page, seconds, changed):
                if not await self.d3_wait(deadline, self.show, page):
                    return board
                until = min(deadline, time.monotonic() + seconds)
                last = board
                while time.monotonic() + 0.5 < until:
                    await self.d3_wait(until, asyncio.sleep, 0.5)
                    last = await self.d3_wait(until, self.board)
                    if not last or last.get('bth', {}).get('state') != 'up' or changed(last):
                        break
                return last

            head = sum(status['head'])
            nod = await observe('bth_nod', 6, lambda b: sum(b['bth']['head']) > head)
            result['nod'] = bool(nod and sum(nod.get('bth', {}).get('head', [])) > head)
            if not nod or nod.get('bth', {}).get('state') != 'up':
                result['report'] = (nod or {}).get('bth', status)
                return result
            folded = await observe('bth_fold', 6, lambda b: b.get('input', {}).get('folded'))
            result['folded'] = bool(folded and folded.get('input', {}).get('folded'))
            if result['folded'] and deadline - time.monotonic() >= 7:
                rows = await self.d3_wait(deadline, self.sample, 6)
                rows = [row for row in rows if row.get('bth', {}).get('state') == 'up'
                        and row.get('input', {}).get('folded') and row.get('screen', {}).get('state') == 0]
                result['current'] = cost(rows)
                if rows:
                    folded = rows[-1]
            result['report'] = (folded or {}).get('bth', status)
            result['ok'] = result['nod'] and result['folded'] and result['report']['state'] == 'up'
        except asyncio.TimeoutError:
            result['no_answer'] = True
        if 'kws' in result['report']:
            result['keywords'] = await self.bth_keywords(result['report']['kws'])
        return result

    async def bth_keywords(self, initial):
        result = dict(ok=False, report=initial)

        def unavailable(status):
            if status.get('state') == 'refused':
                return dict(result, ok=None, report=status, skipped=status.get('reason') or 'arm refused')
            return dict(result, report=status)

        if initial['state'] != 'armed':
            return unavailable(initial)
        deadline = min(time.monotonic() + D5_KWS_BUDGET, self.ends - TAIL) if self.ends else time.monotonic() + D5_KWS_BUDGET
        if deadline - time.monotonic() < sum(D5_KWS_PERIODS) + 2:
            return dict(result, ok=None, skipped='rollback budget')

        try:
            board = await self.d3_wait(deadline, self.board)
            status = (board or {}).get('bth', {}).get('kws', initial)
            if status.get('state') != 'armed':
                return unavailable(status)
            previous = dict(status['counts'])
            for page, phase, seconds in zip(('bth_phrase', 'bth_talk', 'bth_quiet'),
                                             ('phrase', 'talk', 'quiet'), D5_KWS_PERIODS):
                if not await self.d3_wait(deadline, self.show, page):
                    return result
                rows = await self.d3_wait(deadline, self.sample, seconds)
                board = await self.d3_wait(deadline, self.board)
                status = (board or {}).get('bth', {}).get('kws', {})
                result['report'] = status
                if status.get('state') != 'armed':
                    return unavailable(status)
                counts = dict(status['counts'])
                result[phase] = {value: count - previous.get(value, 0) for value, count in counts.items()}
                previous = counts
                if phase == 'quiet':
                    result['current'] = cost([row for row in rows if row.get('bth', {}).get('kws', {}).get('state') == 'armed'])
        except asyncio.TimeoutError:
            return dict(result, no_answer=True)

        result['ok'] = max(result['phrase'].get(3, 0), result['phrase'].get(8, 0)) >= 3 and all(
            not any(result[phase].get(value, 0) for value in (2, 3, 8, 9, 11, 12, 13, 14)) for phase in ('talk', 'quiet'))
        return result

    @staticmethod
    def bth_result(status):
        return dict(ok=status.get('state') == 'stopped' and bool(status.get('verified'))
                    and bool(status.get('before')) and bool(status.get('after'))
                    and not status.get('stop_error') and status.get('crc') == status.get('end_crc'),
                    report=status)

    async def bth_stop_report(self):
        """Collect the stop before END. With --keep the watch reads the autonomous stop."""
        deadline = min(time.monotonic() + 5, self.ends - 5) if self.ends else time.monotonic() + 5
        try:
            reply, _ = await self.d3_wait(deadline, self.pipe.ask, REPORT, END, {'bth_stop': 1})
            board = await self.d3_wait(deadline, self.board)
            result = self.bth_result((board or {}).get('bth', {'state': 'not-built'}))
            if reply.get('bth_stop') != 0:
                result.update(ok=False, stop_error=reply.get('bth_stop'))
            self.save('bth stop', **result)
            await self.d3_wait(deadline, self.read_log)
        except (asyncio.TimeoutError, Lost):
            if 'bth stop' not in self.results:
                self.save('bth stop', ok=False, no_answer=True)

    async def d3_state(self, deadline, state, seconds=0):
        deadline = min(deadline, time.monotonic() + 19)
        request = secrets.randbelow(0xffffffff) + 1
        data = dict(d3=state, seconds=seconds, request=request)
        while True:
            report, _ = await self.d3_wait(deadline, self.pipe.ask, REPORT, MICROPHONES, data,
                                           min(8, max(0, deadline - time.monotonic())))
            trial = report.get('trial', {})
            if trial.get('request') == request and (trial.get('error') or
                    trial.get('state') == state and (state == 'end' or trial.get('left_ms', 0))):
                return report
            data = None                             # send the command exactly once
            await self.d3_wait(deadline, asyncio.sleep, 0.25)

    def ladder_line(self, line):
        n, ms, message = line.get('n'), line.get('ms'), line.get('line')
        if type(n) is not int or n < 1 or type(ms) is not int or not isinstance(message, str):
            return
        mac = datetime.now().astimezone().isoformat(timespec='milliseconds')
        with (self.out / 'ladder-lines.txt').open('a', encoding='utf-8') as file:
            file.write(f'{mac}  glasses_ms={ms}  n={n}  {message}\n')
        self.say(f'DSP {n} [{ms} ms] {message}')
        self.ladder_lines.append(dict(mac=mac, n=n, ms=ms, line=message))
        if n > self.ladder_n + 1:
            gap = dict(first=self.ladder_n + 1, last=n - 1)
            self.ladder_gaps.append(gap)
            self.say(f'DSP line gap: {gap["first"]} to {gap["last"]}')
        self.ladder_n = max(self.ladder_n, n)
        self.results['ladder stream'] = dict(lines=self.ladder_lines, gaps=self.ladder_gaps)

    async def dsp_step(self, name):
        pipe = self.pipe
        command, extra = DSP_COMMANDS.get(name, (name.rstrip('2'), {}))
        first_line, first_gap = len(self.ladder_lines), len(self.ladder_gaps)
        at, epoch, request = len(pipe.seen), pipe.epoch, secrets.randbelow(0xffffffff) + 1
        deadline = time.monotonic() + {**DSP_STEPS, **DSP_LAST}[name] * SCALE
        prefix = f'{command} done result='
        status, done, broken, last_report, counts = {}, None, False, None, None

        def finished():
            nonlocal at, status, last_report, counts
            while at < len(pipe.seen):
                received, business, payload = pipe.seen[at]
                at += 1
                if business == REPORT and kind(payload) == MICROPHONES:
                    body = json.loads(envelope(payload).get(3, b'{}'))
                    reply = body.get('trial', {})
                    if reply.get('request') == request:
                        status, last_report = reply, received
                        counts = body.get('mic', {}).get('dsp', counts)
                        if status.get('error'): return status
            return next((row['line'] for row in self.ladder_lines[first_line:] if row['line'].startswith(prefix)), None)

        try:
            seconds = {'wfi': WFI_SECONDS, 'capture': CAPTURE_SECONDS}.get(command)
            data = dict(d3=command, request=request, **({'seconds': seconds} if seconds else {}), **extra)
            while time.monotonic() < deadline:
                await pipe.ask(REPORT, MICROPHONES, data, answer=False)
                data = None                            # poll without issuing that command again
                try: outcome = await self.d3_wait(min(deadline, time.monotonic() + SCALE), pipe.until, finished, SCALE)
                except asyncio.TimeoutError: continue
                if isinstance(outcome, str): done = outcome
                break
            if done:
                try: await self.d3_wait(time.monotonic() + 2 * SCALE, pipe.until, lambda: False, 2 * SCALE)
                except asyncio.TimeoutError: pass
                if epoch != pipe.epoch or not pipe.up: raise Lost('the DSP step lost its connection')
                # A relay can still report connected until the phone's supervision timeout expires.
                await self.d3_wait(time.monotonic() + 4 * SCALE, pipe.ask, REPORT, LINK)
                if command == 'capture':                # the counts once the capture has ended: the last poll may predate its end
                    report, _ = await self.d3_wait(time.monotonic() + 4 * SCALE, pipe.ask, REPORT, MICROPHONES)
                    counts = report.get('mic', {}).get('dsp', counts)
            elif not status.get('error') and (last_report is None or pipe.now() - last_report > 4 * SCALE):
                raise Lost('the DSP step timed out with no recent status reply')
            if epoch != pipe.epoch or not pipe.up: raise Lost('the DSP step lost its connection')
        except (Lost, asyncio.TimeoutError):
            self.halt, broken = 'dsp link lost', True
        lines = self.ladder_lines[first_line:]
        last = (lines or self.ladder_lines)[-1] if self.ladder_lines else {}
        # the firmware's line goes on after the reason: 'ladder done result=ok errno=0 ms=24876 rungs=10'
        return dict(ok=bool(done) and (done.rstrip() + ' ').startswith(prefix + 'ok ') and not broken and not status.get('error'), request=request, trial=status,
                    error=status.get('error'), done=done, broken=broken, no_answer=not done and not status.get('error'),
                    first_n=lines[0]['n'] if lines else None, last_n=last.get('n'), last_line=last.get('line'),
                    gaps=self.ladder_gaps[first_gap:], **({'dsp': counts} if counts is not None else {}))

    async def serve(self):
        """The owner listens to the HiFi4's sound on the phone (see SERVE_SECONDS). ok: the window ran its time, the app's stream was attached and
        fed, no sequence or stamp gaps. 'wearer' is the owner's press after the playback; window_open is the Mac's time of the opening line, for
        comparing with the app's recording (lens-rig who.file): DSP sound lies between the report's attach_ms and end_ms."""
        pipe, first_line = self.pipe, len(self.ladder_lines)
        request = secrets.randbelow(0xffffffff) + 1
        # 217: at lens revision 107 the app opens mono for Hey Kris first, then the recorder's two channels "around" by a close and a new
        # open. The window starts mono (0x1d, as 215) and follows the phone: an open of the other kind switches the HiFi4's graph.
        two = ((self.options.meant or {}).get('lens') or 0) >= 107
        data = dict(d3='serve', request=request, seconds=SERVE_SECONDS, ch=1)

        def line(*prefixes): return next((r['line'] for r in self.ladder_lines[first_line:] if r['line'].startswith(prefixes)), None)
        at, status = len(pipe.seen), {}

        def refused():                                  # as for the other steps: a refusal is the matching status with an error, maybe no line
            nonlocal at, status
            while at < len(pipe.seen):
                _, business, payload = pipe.seen[at]
                at += 1
                if business == REPORT and kind(payload) == MICROPHONES:
                    reply = json.loads(envelope(payload).get(3, b'{}')).get('trial', {})
                    if reply.get('request') == request: status = reply
            return status.get('error') or None

        opened, deadline = None, time.monotonic() + 60 * SCALE
        try:
            while time.monotonic() < deadline:
                await pipe.ask(REPORT, MICROPHONES, data, answer=False)
                data = None                             # poll without issuing the command again
                try: await self.d3_wait(min(deadline, time.monotonic() + SCALE), pipe.until,
                                        lambda: line('D3 serve window open', 'D3 serve refused', 'serve done result=') or refused(), SCALE)
                except asyncio.TimeoutError: continue
                if line('D3 serve window open'): opened = (time.monotonic(), datetime.now().astimezone().isoformat(timespec="milliseconds"))
                break
        except (Lost, asyncio.TimeoutError):
            self.halt = 'dsp link lost'
            return dict(ok=False, broken=True, request=request)
        if not opened:
            return dict(ok=False, request=request, opened=False, error=status.get('error'), trial=status,
                        lines=[r['line'] for r in self.ladder_lines[first_line:]][-8:])
        async def link():                               # the sound queue's own counters (soundDropped: frames pushed out when full), since boot
            try: return (await self.d3_wait(time.monotonic() + 4 * SCALE, pipe.ask, REPORT, LINK))[0]
            except (Lost, asyncio.TimeoutError): return {}
        before = await link()
        await self.show('serve2' if two else 'serve')
        pipe.close()                                    # the rig hands the glasses to the app, which reconnects by itself
        await asyncio.sleep(max(0.0, opened[0] + (SERVE_SECONDS + 3) * SCALE - time.monotonic()))
        found = await self.reach(90 * SCALE)
        if found != 'ours':
            self.halt = 'not ours after the serve window'
            return dict(ok=False, request=request, window_open=opened[1], back=found)
        report, status = None, {}
        for _ in range(20):                             # the counts stay in the report until the next serve
            try: body, _ = await self.d3_wait(time.monotonic() + 4 * SCALE, pipe.ask, REPORT, MICROPHONES)
            except (Lost, asyncio.TimeoutError): continue
            status, counts = body.get('trial', {}), body.get('serve') or body.get('mic', {}).get('serve')
            if counts and counts.get('n', 1) >= 1 and counts.get('why') not in (None, 'none', 'open') and status.get('state') != 'serve':
                report = counts
                break
            await asyncio.sleep(SCALE)
        after = await link()
        sound_link = {key: after[key] - before[key] for key in ('soundDropped',) if key in after and key in before}
        if 'soundFramesMax' in after: sound_link['soundFramesMax'] = after['soundFramesMax']
        if sound_link.get('soundDropped'): findings_link = ['link dropped %d' % sound_link['soundDropped']]
        else: findings_link = []
        since = len(pipe.seen)
        await self.show('serve_end')
        eye = None if self.options.alone else await self.gesture((CLICK, DOUBLE), 30, since)
        fed = bool(report) and report.get('why') == 'time' and report.get('opens', 0) >= 1 and report.get('handed', 0) > 0
        # the two-channel part (217): switched to, fed, and against 20 ms packets; the rest against 60 ms
        both = dict(switches=report.get('switches', 0), two_ms=report.get('two_ms', 0), two_frames=report.get('two_frames', 0),
                    two_handed=report.get('two_handed', 0), one_ms=report.get('one_ms'), two_rate=report.get('two_rate')) if report else {}
        if both: both['ok'] = both['switches'] >= 1 and both['two_handed'] > 0
        # Findings, not failures: a 500 ms media wait goes on as the stock's does (deviation 8), and a short count says the window lost frames.
        two_ms, two_frames = (report.get('two_ms', 0), report.get('two_frames', 0)) if report else (0, 0)
        period2 = 20 * ((report.get('two_rate') or 0) + 1) if report else 20     # 217: the app's rate 2 makes 60 ms two-channel packets
        # one_ms (217): the time one-channel parts ran; without it, the window less the two-channel time and 300 ms a switch (no graph runs then)
        one_ms = (report.get('one_ms') if 'one_ms' in report else report.get('window_ms', 0) - two_ms - 300 * report.get('switches', 0)) if report else 0
        findings = [] if not report else [*(['waits %d' % report['waits']] if report.get('waits') else []),
                                          *(['%s %d' % (key, report[key]) for key in ('odd', 'refused', 'overrun') if report.get(key)]),
                                          *(['two-channel frames %d of %d' % (two_frames, two_ms // period2)]
                                            if two_ms and two_frames < 0.95 * two_ms / period2 else []),
                                          *(['mono frames %d of %d' % (report.get('frames', 0) - two_frames, one_ms // 60)]
                                            if one_ms > 1000 and report.get('frames', 0) - two_frames < 0.95 * one_ms / 60 else [])]
        # Losses side by side, each at its own place: overrun = the serve queue between the HiFi4 reader and the stream (before the sequence
        # number, so it leaves no hole the phone can see); link = the link's sound queue (soundDropped); gaps = holes in the sequence the
        # stream gave. The phone's own count of holes comes from rayneo-fe afterwards. two_rate is the last two-channel part's rate only.
        losses = dict(overrun=report.get('overrun', 0), link=sound_link.get('soundDropped'), gaps=report.get('gaps'),
                      ts_gaps=report.get('ts_gaps'), phone=None) if report else {}
        return dict(ok=fed and not report.get('gaps') and not report.get('ts_gaps') and not status.get('error'), request=request, findings=findings + findings_link,
                    window_open=opened[1], serve=report, trial=status, wearer={CLICK: 'clear', DOUBLE: 'NOT CLEAR'}.get(eye, 'no answer'), link=sound_link,
                    losses=losses,
                    **({'two': both} if two else {}),
                    lines=[r['line'] for r in self.ladder_lines[first_line:] if r['line'].startswith('D3 serve')][:12])

    async def d3(self):
        """Compare stereo PCM slots, then run the five draw measurements with the lens page open and dark."""
        if self.options.meant and not self.options.meant.get('dsp'):
            return dict(ok=None, skipped='image has no DSP service')
        deadline = time.monotonic() + D3_BUDGET
        if self.ends:
            deadline = min(deadline, self.ends - TAIL)
        levels, draws = {}, {}
        try:
            return await self.d3_measure(deadline, levels, draws)
        except asyncio.TimeoutError:
            return dict(ok=False, levels=levels, draws=draws, no_answer=True)
        except Lost:
            return dict(ok=False, levels=levels, draws=draws, broken=True)
        finally:
            if self.pipe.up and time.monotonic() < deadline:
                try:
                    await self.d3_state(deadline, 'end')
                except (asyncio.TimeoutError, Lost):
                    pass

    async def d3_measure(self, deadline, levels, draws):
        pipe = self.pipe
        if not self.options.alone:
            for name in ('wearer', 'video'):
                running = await self.d3_state(deadline, 'levels', 20)
                if running.get('trial', {}).get('state') != 'levels':
                    levels[name] = running
                    break
                await self.d3_wait(deadline, self.show, 'd3_' + name)
                begin, samples = time.monotonic(), {}
                while time.monotonic() - begin < 10:
                    await self.d3_wait(deadline, asyncio.sleep, 1)
                    report, _ = await self.d3_wait(deadline, pipe.ask, REPORT, MICROPHONES)
                    dsp = report['mic']['dsp']
                    if (report['mic']['path'] != 'DSP' or report['trial']['state'] != 'levels' or
                            report['trial']['request'] != running['trial']['request']):
                        break
                    if dsp['seconds']: samples[dsp['seconds']] = dsp['square']
                levels[name] = list(samples.values())
                await self.d3_state(deadline, 'end')
            await self.d3_wait(deadline, self.show, 'd3_fold')
        elif not self.page:
            await self.d3_wait(deadline, self.show, 'wait')
        until = time.monotonic() + 15
        while time.monotonic() < until:
            board = await self.d3_wait(deadline, self.board)
            if board and board.get('input', {}).get('folded') and board.get('screen', {}).get('state') == 0:
                break
            await self.d3_wait(deadline, asyncio.sleep, 1)
        else:
            return dict(ok=False, levels=levels, draws=draws, folded_dark=False)
        for state in ('down', 'idle', 'mono', 'stereo', 'alone'):
            opened = await self.d3_state(deadline, state, 20)
            if opened['trial']['error'] or opened['trial']['state'] != state:
                draws[state] = dict(ok=False, report=opened)
                continue

            def matches(report):
                mic, run = report['mic'], report['trial']
                return run['request'] == opened['trial']['request'] and run['state'] == state and not run['error'] and (
                    mic['dsp']['up'] == (state in ('idle', 'mono', 'stereo')) and
                    (mic['path'] == 'DSP') == (state in ('mono', 'stereo')) and
                    bool(mic['on']) == (state in ('mono', 'stereo', 'alone')))

            boards = await self.d3_wait(deadline, self.sample, 16)
            last, _ = await self.d3_wait(deadline, pipe.ask, REPORT, MICROPHONES)
            boards = [b for b in boards if b.get('input', {}).get('folded') and b.get('screen', {}).get('state') == 0]
            measurement = cost(boards) if matches(opened) and matches(last) else {}
            draws[state] = dict(ok='ma' in measurement and 'useless' not in measurement, **measurement, report=last)
        return dict(ok=all(d['ok'] for d in draws.values()) and (self.options.alone or
                    all(isinstance(levels.get(n), list) and len(levels[n]) >= 8 for n in ('wearer', 'video'))),
                    levels=levels, draws=draws)

    async def last(self):
        await self.read_log()
        link, _ = await self.pipe.ask(REPORT, LINK)
        record, _ = await self.pipe.ask(REPORT, RECORD)
        self.analog(record.get('now', {}))              # with what the PSRAM check has found until now
        note = int(record.get('now', {}).get('sleep_test', '0'), 16)
        if note and self.results.get('sleeptest', {}).get('outcome') == 'no test sleep': self.save('sleeptest', later=True, **await self.judge(note))
        word = int(record.get('now', {}).get('sleep', '0') or '0', 16)        # bsp/sleep.h: the deep-sleep note, kept over a reset
        if word: self.save('sleep note', ok=chr(word >> 24) in 'OF', state={'O': 'on', 'F': 'on, then off', 'R': 'RAM lost', 'L': 'PSRAM delay moved'}.get(chr(word >> 24), f'{word >> 24:02x}'),
                           on_after_s=word >> 12 & 0xfff, deep_sleeps=(word & 0xfff) * 16 if chr(word >> 24) in 'OF' else None, detail=f'{word & 0xfff:03x}')
        return dict(ok=None, link=link, board=await self.board())

    # ---- the whole

    STEPS = (('log', 10, False), ('bth', D5_BUDGET, False), *((name, budget, False) for name, budget in DSP_STEPS.items()), ('d3', D3_BUDGET, False),
             ('battery', 5, False), ('link', 12, False), ('picture', 22, False), ('quiet', 10, False), *((name, budget, False) for name, budget in DSP_LAST.items()), ('wearer', 14, True),
             ('crown', 32, True), ('dark', 36, False), ('other', 16, True), ('presses', 20, True), ('light', 14, True), ('fold', 48, True),
             ('sleeptest', 110, False), ('deepdark', 30, False), ('deepfold', 48, True))         # the last three: images built with --sleep-test only

    async def step(self, name, needs):
        for attempt in range(1, 4):
            if self.left() < needs + TAIL: return self.save(name, ok=None, skipped=f'{self.left():.0f} s left, it may take {needs}')
            begin = time.monotonic()
            try:
                result = await (self.serve() if name == 'serve' else self.dsp_step(name) if name in DSP_STEPS or name in DSP_LAST else getattr(self, name)())
                return self.save(name, **{**result, 'seconds': round(time.monotonic() - begin, 1), 'attempt': attempt})
            except Lost:
                self.say(f'{name}: the link broke, {self.left():.0f} s left')
                self.save(name, ok=False, broken=attempt)
                if await self.reach(max(5, self.left())) != 'ours': return
            except asyncio.TimeoutError:
                self.save(name, ok=False, no_answer=attempt)
                if attempt == 2: return
            except (KeyError, IndexError, ValueError, TypeError, struct.error) as error:     # an answer we did not expect must not cost the other steps
                return self.save(name, ok=False, error=f'{type(error).__name__}: {error}')

    async def end(self):
        """Says good-bye and asks for the end, unless the image does not know that or the caller wants it to run on."""
        for attempt in range(2):
            try:
                bth_state = self.results.get('bth', {}).get('report', {}).get('state')
                if self.has_bth() and bth_state != 'not-built' and not self.options.keep and 'bth stop' not in self.results:
                    await self.bth_stop_report()
                self.save('last', **await self.last())
                if not self.options.alone and 'd3' not in self.results: await self.show('end')
                if self.options.keep or END in self.missing: return
                await asyncio.sleep(4)
                since, self.asked_to_end = len(self.pipe.seen), True
                await self.pipe.ask(REPORT, END, dict(end=1), answer=False)
                try: await self.pipe.find(lambda b, p: b == REPORT and kind(p) == END, 4, since)
                except asyncio.TimeoutError:
                    self.missing.add(END)
                    self.say(f'this image does not end when asked: {self.left():.0f} s until its own end')
                return
            except (Lost, asyncio.TimeoutError):
                if self.left() < 5 or await self.reach(self.left()) != 'ours': return

    async def after(self):
        """The way back: who answers after the end?"""
        if self.old is None:
            begin = time.monotonic()
            self.pipe.close()
            self.say('the trial is over; waiting for the old firmware, the lens stays dark for some minutes')
            while self.old is None and time.monotonic() < begin + self.options.back:
                try:
                    if await self.reach(begin + self.options.back - time.monotonic()) != 'ours': continue
                except Again: pass
                await asyncio.sleep(2)                  # the last seconds of the trial, or of a second start
            self.results['back'] = dict(seconds=round(time.monotonic() - begin))
        self.save('back', ok=self.old is not None, firmware=self.old or 'NOT SEEN')

    async def run(self):
        if self.options.meant: self.results['image'] = dict(self.options.meant)       # the file that was flashed, with its SHA-256
        self.say('waiting for glasses on this port')
        found = await self.reach(self.options.wait)
        if found != 'ours': raise Wrong((f'the old firmware {self.old} answers: nothing to do here' if found else 'nobody answered') +
                                        ('. A --sleep-test image may have slept and been reset before we could ask: nothing tells that from a failed start' if self.tests_sleep() else ''))
        self.say(f'{self.name} answers, our trial image, {self.left():.0f} s left')
        watch = asyncio.ensure_future(self.watch())
        chosen = self.options.steps
        # capture0 after the first ladder, capture after the second (DSP_STEPS): the microphones through the running DSP at 0x0b, then under the HiFi4's vote for 0x13;
        # quiet: the phone-style voice open after two DSP starts
        # and stops, which does not use the ladder's DSP (on 207 the first voice open came right after the stop)
        if not chosen and self.dsp_trial: chosen = ('log', *DSP_STEPS, 'battery', 'link', 'picture', 'quiet', *DSP_LAST)
        dsp = (self.options.meant or {}).get('dsp')
        if not chosen and dsp: chosen = ('log', 'bth', 'd3')        # 'bth' runs only where the image has the core (has_bth)
        try:
            for name, needs, wearer in self.STEPS:
                if (name in DSP_STEPS or name in DSP_LAST) and not self.dsp_trial: continue
                if name == 'bth' and not self.has_bth(): continue
                if name == 'd3' and (self.dsp_trial or not (dsp or self.options.steps)): continue
                if self.options.alone and wearer or chosen and name not in chosen: continue
                if name in ('sleeptest', 'deepdark', 'deepfold') and not self.tests_sleep(): continue      # only an image built with --sleep-test offers them
                if self.old or self.halt: break
                await self.step(name, needs)
            if self.halt == 'neither': self.say('!!! NEITHER THE WATCHDOG NOR THE TIMER WOKE IT. ' + HOLD_THE_CROWN)
            elif not self.old and self.halt != 'dsp link lost': await self.end()
            ended = time.monotonic() + max(0, self.left() if self.options.keep or END in self.missing else 3)
            while not self.old and time.monotonic() < ended and self.pipe.up: await asyncio.sleep(0.5)     # watch() goes on meanwhile
        except Again: self.say('our image has started a second time; no more steps')
        finally:
            watch.cancel()
            self.save()
        if self.old and not self.asked_to_end and self.left() > 5:          # PSRAM, battery, heat, a fault or a hang: our record is gone by now
            self.save('early end', ok=False, left=round(self.left()), last_board=self.boards[-1] if self.boards else None)
        await self.after()


def cost(boards):
    """What the glasses draw in one state, both cells together, and how much the processor works. power.md section 7: the mean of single measurements
    without the first 2 s; "average" is the gauges' own slow mean, good for a comparison at the end of 20 s. Nothing without report 5."""
    boards = [b for b in boards if b['ms'] - boards[0]['ms'] >= 2000]
    if len(boards) < 3: return {}
    first, last, batteries = boards[0], boards[-1], [b['battery'] for b in boards if 'battery' in b]
    fresh = [b.get('now', b) for b in batteries]
    rows = [-sum(f['ua']) / 1000 for f in fresh if None not in f.get('ua', [None])]
    out = dict(seconds=round((last['ms'] - first['ms']) / 1000))
    if 'idle' in last:
        span = last['ms'] - first['ms']
        out.update(processor_busy=f'{100 - 100 * (last["idle"] - first["idle"]) / span:.1f} %', wakes_per_s=round(1000 * (last['wakes'] - first['wakes']) / span))
    if rows:
        out.update(ma=round(statistics.mean(rows), 1), ma_lowest=round(min(rows), 1), ma_highest=round(max(rows), 1), readings=len(rows),
                   ma_average=round(-sum(fresh[-1]['average']) / 1000, 1) if None not in fresh[-1].get('average', [None]) else None)
        if any(b.get('source') for b in batteries): out['useless'] = 'the charger was connected'
    if 'sleep' in last and 'sleep' in first:            # an image built with --deep-sleep: power.md section 6
        a, b = first['sleep'], last['sleep']
        out['deep_sleep'] = dict(times=b['deep'] - a['deep'], asleep=f'{100 * (b["ms"] - a["ms"]) / max(1, last["ms"] - first["ms"]):.0f} %', off=b['off'],
                                 refused={n: y - x for n, x, y in zip(REFUSALS, a['refused'], b['refused']) if y > x})
    return out


REFUSALS = ('held', 'radio', 'starting', 'soon', 'busy', 'bus', 'psram', 'off')      # bsp/sleep.h, enum sleep_refusal


def meant(path):
    """What the image or package to be flashed says about itself: the name IDENT must give, profile, commit. BUILD is in images from 201 on."""
    data = path.read_bytes()
    packed = hashlib.sha256(data).hexdigest() if zipfile.is_zipfile(path) else None
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as package: data = package.read(next(n for n in package.namelist() if n.rsplit('/', 1)[-1] == 'nuttx_ap.bin'))
    text = pack_ota.image_profile(data)
    return dict(name=OURS + text['BUILD'] if 'BUILD' in text else None, profile=text.get('PROFILE'), source=text.get('SOURCE'), sleep=text.get('SLEEP'),
                sha256=hashlib.sha256(data).hexdigest(), package_sha256=packed, lens=int(text['LENS']) if text.get('LENS', '').isdigit() else None,
                **{key.lower(): True for key in ('DSP', 'DSP_TRIAL', 'BTH') if text.get(key) == '1'})


def draw(out, dsp=False, bth=False):
    """The sentences, before anything is connected: a missing `swift` must not cost the trial."""
    folder = out / 'pages'
    folder.mkdir()
    pages = PAGES + (D3_PAGES if dsp else []) + (D5_PAGES if bth else [])
    (folder / 'pages.json').write_text(json.dumps(pages, ensure_ascii=False))
    subprocess.run(['swift', HERE / 'pages.swift', folder / 'pages.json', folder], check=True)
    return {p['name']: (folder / f'{p["name"]}.gray').read_bytes() for p in pages}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('port', type=int)
    parser.add_argument('out', type=lambda v: Path(v).resolve())
    parser.add_argument('--real-glasses', action='store_true', help="the port leads to the owner's glasses and he has agreed")
    parser.add_argument('--image', type=Path, help='nuttx_ap.bin or the package that was flashed; required with --real-glasses')
    parser.add_argument('--alone', action='store_true', help='nobody wears the glasses')
    parser.add_argument('--keep', action='store_true', help='do not end the trial early')
    parser.add_argument('--steps', nargs='+', choices=[s[0] for s in Trial.STEPS], help='only these')
    parser.add_argument('--wait', type=float, default=1800, help='seconds to wait for our image')
    parser.add_argument('--back', type=float, default=900, help='seconds to wait for the old firmware after the trial; 0 = do not look')
    options = parser.parse_args()
    if options.port in RIG and not options.real_glasses: sys.exit(f"port {options.port} leads to the owner's glasses: --real-glasses, and only with his word")
    if options.real_glasses and not options.image: sys.exit('--real-glasses needs --image, the package that was flashed: only that image may be asked')
    try: options.meant = meant(options.image) if options.image else None
    except (OSError, KeyError, StopIteration, ValueError, struct.error) as error: sys.exit(f'--image {options.image}: {type(error).__name__}: {error}')
    if options.meant:
        m = options.meant
        print(f'expecting {m["name"] or "KRIS-NUTTX/ (this image has no BUILD)"}, {m["profile"]}, {m["source"]}; image SHA-256 {m["sha256"]}'
              + (f', package SHA-256 {m["package_sha256"]}' if m['package_sha256'] else ''), flush=True)
    options.out.mkdir(parents=True)
    m = options.meant or {}
    pages = draw(options.out, not m.get('dsp_trial') and (m.get('dsp') or 'd3' in (options.steps or ())),
                 m.get('bth') or 'bth' in (options.steps or ()))

    async def go():
        trial = Trial(options, pages)
        try: await trial.run()
        except Wrong as error:
            trial.say(f'STOPPED: {error}')
            trial.results['stopped'] = str(error)
            trial.save()
            return 2
        finally: trial.pipe.close()
        print()
        trial.warn()
        print(f'{trial.name or "our image"} was asked; back: {trial.old or "NOT SEEN"}')
        for name, row in trial.results.items():
            print(f'{name:8} {"ok" if row.get("ok") else "NO" if row.get("ok") is False else "skipped" if "skipped" in row else "read"}')
        return 0 if trial.old or not options.back else 1
    code = asyncio.run(go())
    print(options.out)
    sys.exit(code)


if __name__ == '__main__':
    main()
