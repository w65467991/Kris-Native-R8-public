#!/usr/bin/env python3
"""Runs the firmware in Renode and talks to it as our app does.

  emulator.py IMAGE OUT [--port 47880] [--rounds 20] [--lensctl PATH] [--slow-link] [--att-timeout] [--acl-rx] [--trace ELF]

IMAGE: nuttx_ap.bin from build_nuttx.py; OUT: a new directory. Run it with lens-native/bench/.venv/bin/python (Bumble, RootCanal,
littlefs) and hold the emulator lock. The flash of these glasses has a factory record, a product string, a serial and the stock's key
file with one paired phone, all made up here.
IMAGE "native": no Renode and no lock. The firmware's main loop, pages, link and Bluetooth host run as a Mac process (native.c) on the same
controller; the bench's crown and hinge commands reach it.

What it does: finds the glasses by their advertising, writes the attribute table down, registers as a guest, asks for IDENT and for the
link's own report, encrypts with the stock's key, sends 51,200-byte frames, gets as many replies as fit, then drops the link in four
ways again and again: while idle, while the phone sends a large frame, while the glasses send, and by silence (supervision timeout). After
each it must connect, register and answer again. --lensctl runs our app's own link library over the same pipe.
--att-timeout first connects and lets an unanswered Exchange MTU request expire after 30 s. The phone disconnects,
finds the next advertisement and completes MTU exchange and registration on the second link.
--trace ELF logs the register accesses between bt_start's first and last instruction (renode.log).

This is the model's Bluetooth: no radio, no timing, no controller program. docs/hw/bt.md, section 8, lists what it lets pass."""

import argparse
import asyncio
from contextlib import contextmanager
import functools
import hashlib
import importlib.util
import json
import os
import re
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[3]
BOOT = HERE.parents[2] / 'RayNeo-emulator/scripts/boot-ap.py'
BENCH = PROJECT / 'lens-native/bench'
RENODE = PROJECT / '.local/renode/Renode.app/Contents/MacOS/renode'
FORBIDDEN = (47800, 47801, 47802, 47850, 47851, 47900)
KEY, PHONE = bytes(range(0x30, 0x40)), bytes.fromhex('0200004e5202')    # as phone.py; address little endian
CHECKS = {'bench-probe': [], 'snapshot': ['--show', 'card', '--crc-only'], 'inject': ['click', 'double', 'long', 'up', 'down'],
          'heartbeat': ['--seconds', '2', '--for', '9'], 'panel-check': [], 'fields-check': [], 'motion-frames': [],
          'fold-check': [], 'mic-check': ['--page', '--stream']}                  # these two need microphones: not for "native"
NATIVE = ('rayneo_ble', 'rayneo_link', 'rayneo_main', 'kris_lens', 'app_lens', 'app_picture', 'app_motion', 'app_fields', 'app_inflate', 'app_board', 'app_settings')
SERIAL, PRODUCT = 'TESTSERIAL00001', 'RAYNEO-X-2B'


# ---- the glasses ---------------------------------------------------------------------------------------------

def key_file():                                         # /data/bt_config.conf of 1.0.4.12: docs/hw/bt.md, section 7
    data = bytearray(0xe36)
    struct.pack_into('<I', data, 0, len(data))
    at = 0x5a + 0x1bb
    data[at:at + 6] = PHONE
    data[at + 0x150:at + 0x160] = KEY
    return bytes(data)


def flash(folder):
    """Writes what the factory and the stock firmware leave in NOR; returns the monitor commands that load it."""
    from littlefs import LittleFS
    disk = LittleFS(block_size=8192, block_count=48, read_size=2048, prog_size=512, cache_size=2048, lookahead_size=8, mount=False)
    disk.format()
    disk.mount()
    with disk.open('bt_config.conf', 'wb') as file: file.write(key_file())
    disk.unmount()
    device = bytearray(b'\xff' * 0x2000)
    device[0xf:0xf + 0x23] = PRODUCT.encode().ljust(0x23, b'\0')
    device[0x32:0x32 + 16] = SERIAL.encode().ljust(16, b'\0')
    struct.pack_into('<I', device, 0x1ffc, 0x0135011b)
    parts = {'data.lfs': (bytes(disk.context.buffer), 0x30bb0000), 'device.bin': (bytes(device), 0x30ff2000)}
    lines = []
    for name, (data, address) in parts.items():
        (folder / name).write_bytes(data)
        lines.append(f'sysbus LoadBinary @{folder / name} {address:#x}')
    return lines


@contextmanager
def phone_link(options, monitor, run, python, *_):
    with tempfile.TemporaryDirectory(prefix='rn-') as directory, socket.socket(socket.AF_UNIX) as listener:
        path = str(Path(directory) / 'hci')
        listener.bind(path)
        listener.listen(1)
        (run / 'machine').symlink_to('.')               # the bench phone looks for run/machine/frame.pgm
        command = [python, '-B', HERE / 'phone.py', listener.fileno(), run, '--port', options.port, '--trace-hci',
                   *(['--att-timeout'] if options.att_timeout else []),
                   *(['--monitor-fd', monitor] if monitor else []), *(['--slow-link'] if options.slow_link else [])]
        with (run / 'phone.log').open('w') as log:
            process = subprocess.Popen([str(c) for c in command], pass_fds=[listener.fileno(), *([monitor] if monitor else [])], stdout=log, stderr=log)
            try:
                yield path
            finally:
                process.terminate()
                process.wait(5)


def native(options):
    """The same phone, and our firmware above the drivers as a process of this Mac."""
    options.out.mkdir()
    program, root = options.out / 'glasses', HERE.parents[1]
    flags = ['clang', '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=' + options.sanitize,
             *(['-fno-sanitize-recover=all'] if 'undefined' in options.sanitize else []), f'-I{HERE}/native', f'-I{HERE}/shim', f'-I{root}/nuttx',
             f'-I{root}/bsp', f'-I{root}/src', *(['-DLENS_MOTION=0x2f'] if options.motion else [])]
    # Of power.c only the rule for the screen is wanted; its drivers are native.c's.
    subprocess.run([*flags, '-DBSP_TEST', '-DBSP_HOST', *(f'-D{n}=real_{n}' for n in ('power_status', 'clock_unix', 'clock_set_unix')),
                    '-c', '-o', options.out / 'power.o', root / 'bsp/power.c'], check=True)
    subprocess.run([*flags, '-Wl,-dead_strip', '-o', program, HERE / 'native.c', options.out / 'power.o',
                    *(root / f'nuttx/{n}.c' for n in NATIVE), '-lz'], check=True)
    reader, writer = os.pipe()
    with phone_link(options, writer, options.out, sys.executable) as path, (options.out / 'glasses.log').open('w') as log:
        # The sanitizers' symbolizer can hang on a Mac: addresses only, for llvm-symbolizer or nm.
        quiet = dict(os.environ, TSAN_OPTIONS='symbolize=0:halt_on_error=0', ASAN_OPTIONS='symbolize=0', UBSAN_OPTIONS='symbolize=0')
        glasses = subprocess.Popen([program, path], stdin=reader, stdout=log, stderr=log, env=quiet)

        def stop(*_):
            glasses.terminate()
        signal.signal(signal.SIGTERM, stop)
        return glasses.wait()


def boot(options):
    """The process that runs Renode: boot-ap.py as it is, with our phone and our flash."""
    spec = importlib.util.spec_from_file_location('boot_ap', BOOT)
    boot_ap = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(boot_ap)
    reader, writer = os.pipe()
    boot_ap.phone_link = functools.partial(phone_link, options, writer)
    os.dup2(reader, 0)                                  # the phone's crown commands reach Renode's monitor
    folder = options.out.with_name(options.out.name + '-glasses')
    folder.mkdir()
    image = options.image.read_bytes()
    (folder / 'nuttx_ap.bin').write_bytes(image)
    (folder / 'OtaFileInfo.json').write_text(json.dumps([dict(Name='nuttx_ap.bin', Size=len(image), Md5=hashlib.md5(image).hexdigest(),
                                                              BurnMode=1, BurnAddr='0', BurnPath='')]))
    (folder / 'factory.bin').write_bytes(boot_ap.virtual_factory_record())
    lines = [f'sysbus LoadBinary @{folder / "factory.bin"} {at:#x}' for at in (0x30ffc000, 0x30ffe000)] + flash(folder)
    if options.app or options.microphone or options.lensctl: lines += codec(folder)
    if options.trace:
        units = [f'sysbus.{n}' for n in ('aonCmu', 'cmu', 'bluetooth', 'ispi', 'iomux', 'gpio0', 'pinRouter')]
        start, end = bt_start(options.trace)
        for at, on, word in ((start, 'True', 'BTSTART'), (end, 'False', 'BTEND')):
            body = '; '.join([f"cpu.Log(LogLevel.Info, '{word}')"] + [f"machine.SystemBus.LogPeripheralAccess(machine['{u}'], {on})" for u in units])
            lines.append(f'cpu AddHook {at:#x} "{body}"')
    (folder / 'glasses.resc').write_text('\n'.join(lines) + '\n')
    os.environ.setdefault('RENODE', str(RENODE))
    sys.argv = [str(BOOT), str(folder), '--output', str(options.out), '--live', '--lab-ble', '--phone-python', sys.executable,
                '--monitor-script', str(folder / 'glasses.resc')]
    boot_ap.main()


def codec(folder):
    """The emulator has no microphones; the audio tests' made-up ones give tones. 40 M instructions/s as there: at boot-ap.py's 24 two channels are too much."""
    spec = importlib.util.spec_from_file_location('audio_emulator', HERE.parent / 'audio/emulator.py')
    audio = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(audio)
    (folder / 'sound.pcm').write_bytes(audio.sound())
    return ['cpu PerformanceInMips 40', f'include @{audio.HERE}/Microphones.cs',
            'machine LoadPlatformDescriptionFromString "codec: Miscellaneous.Microphones @ sysbus 0x50300000"', f'sysbus.codec Load @{folder / "sound.pcm"}']


def bt_start(elf):                                      # its first instruction, and where its caller goes on
    names = {}
    for line in subprocess.run(['arm-none-eabi-nm', elf], check=True, capture_output=True, text=True).stdout.splitlines():
        address, _, name = line.split(maxsplit=2) if len(line.split()) == 3 else ('0', '', '')
        names[name] = int(address, 16) & ~1
    start = names['bt_start']
    listing = subprocess.run(['arm-none-eabi-objdump', '-d', '--no-show-raw-insn', '--disassemble=rayneo_ble_start', elf], check=True, capture_output=True,
                             text=True).stdout.splitlines()
    calls = [i for i, line in enumerate(listing) if '<bt_start>' in line and 'bl' in line.split()]
    if len(calls) != 1: raise SystemExit(f'{len(calls)} calls of bt_start in rayneo_ble_start')
    return start, int(listing[calls[0] + 1].split(':')[0], 16)


# ---- the app's side ------------------------------------------------------------------------------------------

class Client:
    def __init__(self, port, note):
        sys.path.insert(0, str(BENCH))
        import smoke_client
        self.s, self.port, self.note = smoke_client, port, note
        self.notifications = []                         # (time, bytes)

    async def open(self, timeout=120):
        self.pipe = self.s.Pipe(lambda event, **k: self.note(event=event, **k) if event not in ('link',) else None)
        feed = self.pipe.feed

        def counted(data):
            self.notifications.append((time.monotonic(), len(data)))
            feed(data)
        self.pipe.feed = counted
        await self.pipe.open('127.0.0.1', self.port, 60)
        await asyncio.wait_for(self.pipe.up.wait(), timeout)

    def close(self):
        self.pipe.task.cancel()
        self.pipe.writer.close()

    async def register(self):
        s, pipe = self.s, self.pipe
        info = await pipe.read_pairing()
        hello = [(16, b'\x01'), (17, s.PHONE_ID), (18, b'test'), (19, b'\x02'), (22, b'B'), (23, b'M'), (27, b'\x01')]
        await pipe.rnlink(s.BIZ_HANDSHAKE, s.field(17, b''.join(s.field(k, v) for k, v in hello)))
        answer = await pipe.reply(17, 20)
        suffix, challenge = s.PHONE_ID + info[:6] + s.SALT, os.urandom(4)
        proof = s.field(16, challenge) + s.field(17, hashlib.sha256(challenge + suffix).digest())
        await pipe.rnlink(s.BIZ_HANDSHAKE, s.field(24, proof))
        await pipe.reply(25, 20)
        return info, answer

    async def ask(self, business, payload, timeout=15):
        queue = self.pipe.queue(business)
        while not queue.empty(): queue.get_nowait()
        await self.pipe.rnlink(business, payload)
        return await asyncio.wait_for(queue.get(), timeout)

    async def report(self):
        answer = await self.ask(0xf3, self.s.envelope(1, {}))
        return json.loads(answer[answer.index(b'{'):answer.rindex(b'}') + 1])

    async def large(self, count=8, size=51200):
        begin = time.monotonic()
        for _ in range(count): await self.pipe.rnlink(0x33, os.urandom(size))
        await self.report()
        seconds = time.monotonic() - begin
        return dict(frames=count, size=size, seconds=round(seconds, 2), kb_per_s=round(count * size / seconds / 1000, 1))

    async def many(self, count=60):
        queue = self.pipe.queue(0xf3)
        while not queue.empty(): queue.get_nowait()
        first = len(self.notifications)
        for _ in range(count): await self.pipe.rnlink(0xf3, self.s.envelope(1, {}))
        for _ in range(count): await asyncio.wait_for(queue.get(), 60)
        part = self.notifications[first:]
        seconds, sent = part[-1][0] - part[0][0], sum(n for _, n in part)
        return dict(replies=count, notifications=len(part), bytes=sent, largest=max(n for _, n in part), seconds=round(seconds, 2),
                    notifications_per_s=round(len(part) / seconds), kb_per_s=round(sent / seconds / 1000, 1))

    async def drop(self, how):
        """Cuts the link and waits until the glasses are back. Returns the seconds from the end of the link to the next one."""
        s, pipe = self.s, self.pipe
        if how in ('receiving', 'vanish'):              # half of a large frame
            data = s.frame(pipe.next_seq(), 0x33, os.urandom(51200))
            step = pipe.mtu - 3
            for at in range(0, len(data) // 2, step): pipe.send(s.T_WRITE, data[at:at + step])
        if how == 'sending':
            for _ in range(40): await pipe.rnlink(0xf3, s.envelope(1, {}))
            await asyncio.sleep(0.15)
        command = {'link': 'vanish', 'silent': 6, 'down': 0} if how == 'vanish' else {'link': 'drop', 'down': 0}
        pipe.up.clear()
        answer = await pipe.bench(command, 60)
        begin = time.monotonic()
        if not answer.get('ok'): raise RuntimeError(f'{how}: {answer}')
        await asyncio.wait_for(pipe.up.wait(), 60)
        pipe.buffer.clear()
        for queue in pipe.business.values():
            while not queue.empty(): queue.get_nowait()
        return round(time.monotonic() - begin, 1), answer


async def head(client):
    """Raise to wake as our app uses it: its own angle, then a raised head on the dark lens, and once more with the wearer's switch off."""
    async def do(seconds, *messages, bench=None):
        queue = client.pipe.business[0xf0]
        while not queue.empty(): queue.get_nowait()
        if bench: await client.pipe.bench(bench, 20)
        for message in messages: await client.pipe.rnlink(0xf0, bytes([0x10, 1, *message]))
        await asyncio.sleep(seconds)
        return [queue.get_nowait().hex() for _ in range(queue.qsize())]

    rows = [await do(0.5, (1,), (2,), (7, 25), (0xa2, 6, 1), (0xa2, 3)), await do(1, bench={'head': 'up'}),
            await do(1, (0xa2, 6, 0), (0xa2, 3)), await do(1, bench={'head': 'up'}), await do(0.5, (0xa2, 6, 1), (7, 15), (3,))]
    lit = [[r for r in row if r.startswith('a9000001')] for row in rows]
    return dict(ok=len(lit[1]) == 1 and lit[1][0].startswith('a900000102') and not lit[3], rows=rows)


async def sound_report(options):                        # our own: what the last stream lost, and how much sound it made by the glasses' clock
    client = Client(options.port, lambda **_: None)
    await client.open()
    await client.register()
    answer = await client.ask(0xf3, client.s.envelope(2, {}))
    client.close()
    return json.loads(answer[answer.index(b'{'):answer.rindex(b'}') + 1])


async def session(options, results, note):
    client = Client(options.port, note)
    if options.acl_rx:
        def text(file):
            path = options.out / file
            return path.read_text(errors='replace') if path.exists() else ''

        mailbox = 'HCI RX ACL descriptor 0x6800B204, type 0, next 0, data 0x6D0349EF'
        try:
            await client.open(timeout=50)
        except asyncio.TimeoutError as error:
            log = text('uart0.log')                     # the lines of the log in RAM (boot_write), written at once
            if mailbox in text('renode.log') and re.search(r'BLE \+\d+: LE 29 st 00 ', log) and 'ATT first request' not in log:
                raise RuntimeError('connected (LE 29) and the BES ACL descriptor was published, but no ATT request reached the host '
                                   'and the phone never registered') from error
            raise
        log = text('uart0.log')
        asked = re.search(r'ACL first h=\w+ pb=2 len=7 data=0300040002([0-9a-f]{4})', log)    # Exchange MTU request, any MTU the phone asks for
        wanted = min(int.from_bytes(bytes.fromhex(asked[1]), 'little'), 515) if asked else None   # 515: the host's own (rayneo_ble.c)
        if (mailbox not in text('renode.log') or not asked or 'ATT first request op=02' not in log
                or f'ATT MTU {wanted}' not in log or client.pipe.mtu != wanted):
            raise RuntimeError(f'expected BES ACL delivery and an answered Exchange MTU: asked {asked and asked[1]}, '
                               f'wanted {wanted}, the phone has {client.pipe.mtu}')
        results.update(mtu=client.pipe.mtu, rounds=[])
        note(step='acl_rx', mtu=client.pipe.mtu)
        client.close()
        return
    await client.open()
    info, answer = await client.register()
    results.update(mtu=client.pipe.mtu, pairing_info=info.hex(), hello={k: v.hex() for k, v in answer.items()})
    note(step='registered', mtu=client.pipe.mtu)
    results['ident'] = client.s.describe(await client.ask(0xf0, bytes([0x10, 1, 1])))
    results['report_first'] = await client.report()
    if options.att_timeout:
        events = [json.loads(line) for line in (options.out / 'shim.jsonl').read_text().splitlines()]
        timeouts = [event for event in events if event.get('event') == 'att_timeout']
        report = results['report_first']
        if len(timeouts) != 1 or report['connections'] != 2 or report['lastReason'] != 0x13 or client.pipe.mtu != 515:
            raise RuntimeError(f'ATT timeout/reconnect failed: {timeouts}, {report}, MTU {client.pipe.mtu}')
        results['att_timeout'] = timeouts[0]
        note(step='att_timeout', result=timeouts[0], reconnected=True)
    results['encrypt'] = await client.pipe.bench({'encrypt': True}, 20)
    note(step='encryption', result=results['encrypt'])
    results['to_glasses'] = await client.large()
    results['to_phone'] = await client.many()
    results['report_after_load'] = await client.report()
    note(step='load', to_glasses=results['to_glasses'], to_phone=results['to_phone'])
    if options.image == Path('native'):
        results['head'] = await head(client)
        note(step='head', ok=results['head']['ok'])
        if not results['head']['ok']: raise RuntimeError(results['head'])
    results['rounds'] = []
    for number in range(options.rounds):
        how = ('idle', 'receiving', 'sending', 'vanish')[number % 4]
        seconds, answer = await client.drop(how)
        row = dict(round=number + 1, how=how, seconds=seconds, dropped=answer)
        await client.register()
        ident = client.s.describe(await client.ask(0xf0, bytes([0x10, 1, 1])))
        report = await client.report()
        row.update(ident=ident.get('name'), mtu=client.pipe.mtu, connections=report['connections'], reason=report['lastReason'],
                   overrun=report['overrun'], in_flight=report['inFlight'])
        row['ok'] = (bool(ident.get('name')) and report['connections'] == number + 2 + int(options.att_timeout)
                     and report['lastReason'] == (8 if how == 'vanish' else 0x13))
        results['rounds'].append(row)
        note(**row)
    results['after_rounds'] = dict(to_glasses=await client.large(2), to_phone=await client.many(20))
    results['report_last'] = await client.report()
    client.close()


async def while_it_runs(emulator, work):
    task = asyncio.ensure_future(work)
    while not task.done():
        if emulator.poll() is not None:
            task.cancel()
            raise RuntimeError(f'the emulator ended with {emulator.returncode}')
        await asyncio.wait([task], timeout=0.5)
    return task.result()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('image', type=Path)
    parser.add_argument('out', type=lambda v: Path(v).resolve())
    parser.add_argument('--port', type=int, default=47880)
    parser.add_argument('--rounds', type=int, default=20)
    parser.add_argument('--lensctl', type=Path, help="the app's own library, built with the name KRIS-NUTTX/ (app-compat.md section 5): CHECKS over the same pipe")
    parser.add_argument('--checks', nargs='*', help='only these of them')
    parser.add_argument('--probe', type=Path, help='probe_messages.py of the R7 baseline: every message our app relies on')
    parser.add_argument('--app', type=Path, metavar='107.json', help='app.py: every question of our app, compared with the answers of firmware 107')
    parser.add_argument('--microphone', type=Path, metavar='107-microphone.json', help='the same for type 58 with all its keys')
    parser.add_argument('--motion', action='store_true', help='the lens plays slides itself: an image built with --motion, or "native" built so; adds motion-frames')
    parser.add_argument('--slow-link', action='store_true', help='27-byte packets, as the first bench had')
    parser.add_argument('--att-timeout', action='store_true', help='let the first ATT request expire and verify recovery on the next link')
    parser.add_argument('--acl-rx', action='store_true', help='check the real BES ACL descriptor and the first ATT exchange in Renode')
    parser.add_argument('--trace', type=Path, help='ELF of the image: log the accesses of bt_start')
    parser.add_argument('--sanitize', default='address,undefined', help='for "native"; "thread" finds races')
    parser.add_argument('--limit', type=int, default=960, help='seconds for everything; the emulator lock is held for 20 minutes at most')
    parser.add_argument('--boot', action='store_true', help=argparse.SUPPRESS)
    options = parser.parse_args()
    if options.acl_rx and (options.image == Path('native') or options.att_timeout):
        parser.error('--acl-rx requires a Renode image and a delivered first ATT request')
    import app                                          # it needs the Client of this file
    if options.port in FORBIDDEN: sys.exit('this port belongs to somebody else')
    if options.boot: return sys.exit(native(options) if options.image == Path('native') else boot(options))
    if options.out.exists(): sys.exit(f'{options.out} exists')
    with socket.socket() as test:                       # never talk to somebody else's program
        test.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            test.bind(('127.0.0.1', options.port))
        except OSError:
            sys.exit(f'port {options.port} is in use by another program')
    options.out.parent.mkdir(parents=True, exist_ok=True)
    started, results = time.monotonic(), {}

    def note(**fields): print(round(time.monotonic() - started, 1), json.dumps(fields, ensure_ascii=False), flush=True)
    output = options.out.with_name(options.out.name + '.out')
    with output.open('w') as log:
        emulator = subprocess.Popen([sys.executable, '-B', *sys.argv, '--boot'], stdout=log, stderr=log)
    note(step='emulator', pid=emulator.pid)
    failed = False
    try:
        asyncio.run(while_it_runs(emulator, asyncio.wait_for(session(options, results, note), options.limit)))
        if not all(row['ok'] for row in results['rounds']): failed = True
        if options.app:
            rows = asyncio.run(while_it_runs(emulator, asyncio.wait_for(app.talk(options.port, options.out / 'app.json'), options.limit)))
            results['app'] = len(rows)
            if options.app.exists(): results['as_107'] = app.compare(options.app, options.out / 'app.json')
        if options.microphone:
            asyncio.run(while_it_runs(emulator, asyncio.wait_for(app.talk(options.port, options.out / 'microphone.json', app.microphone), options.limit)))
            if options.microphone.exists(): results['microphone_as_107'] = app.compare(options.microphone, options.out / 'microphone.json')
            asyncio.run(while_it_runs(emulator, asyncio.wait_for(app.talk(options.port, options.out / 'together.json', app.together), 60)))
        commands = {name: [options.lensctl, name, '--port', options.port, *more] for name, more in CHECKS.items()
                    if options.lensctl and (name in options.checks if options.checks else (options.motion or name != 'motion-frames') and
                                                                            (options.image != Path('native') or name not in ('fold-check', 'mic-check')))}
        if options.probe: commands['probe'] = [sys.executable, '-B', options.probe, options.port, options.out / 'messages.json']
        for name, command in commands.items():
            time.sleep(1)
            if name in CHECKS: subprocess.run([options.lensctl, 'inject', 'click', '--bench-only', '--page-closed', '--port', str(options.port)], capture_output=True, timeout=60)    # lit
            with (options.out / f'{name}.txt').open('w') as log:
                results[name] = subprocess.run([str(c) for c in command], stdout=log, stderr=subprocess.STDOUT,
                                               timeout=max(1, min(240, options.limit - (time.monotonic() - started)))).returncode
            if results[name]: failed = True
            note(step=name, code=results[name])
            if name == 'mic-check': note(step='microphones after it', report=asyncio.run(asyncio.wait_for(sound_report(options), 60)))
    except Exception as error:
        failed = True
        note(failed=f'{type(error).__name__}: {error}', emulator=emulator.poll())
    finally:
        if emulator.poll() is None: emulator.terminate()
        emulator.wait(20)
        if options.out.exists(): (options.out / 'results.json').write_text(json.dumps(results, indent=1, ensure_ascii=False))
    print('FAILED' if failed else 'OK', options.out)
    sys.exit(failed)


if __name__ == '__main__':
    main()
