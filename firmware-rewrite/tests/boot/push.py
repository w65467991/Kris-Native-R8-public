#!/usr/bin/env python3
"""A phone that does not take no for an answer: sends a whole package to glasses on trial, which must not write a page of their NAND.

push.py bench-flash --package PACKAGE.zip --port PORT: in place of LENSCTL for tests/storage/receive.py, which starts it like our app's installer.
It asks for an update in every mode, then sends version, list and every slice of every file in order, as answers to questions nobody asked. Only the
AP of the package, so that all of it arrives before the trial ends. Prints each refusal. Afterwards compare the NAND: `emulate.py ... pushed`.

With PICTURES=DIR, the folder in which the emulator keeps frame.pgm, it sends no package but the phone's time as our app does, in three zones and once just
before midnight, and keeps the home page after each as clock-*.pgm; the names say what must stand there. Look at them."""

import argparse
import asyncio
import importlib.util
from datetime import datetime, timedelta, timezone
import json
import os
from pathlib import Path
import shutil
import sys
import time
import zipfile

UPDATE, SLICE = 9, 51200
spec = importlib.util.spec_from_file_location('bt_emulator', Path(__file__).resolve().parents[1] / 'bt/emulator.py')
bt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bt)


async def clocks(client, folder):
    """The time is set while the home page is lit: 15 s after the last click it is dark, and the next click only lights it."""
    async def lit():
        await asyncio.sleep(22)
        await client.pipe.bench({'crown': 'click'})
        await asyncio.sleep(1.5)

    def keep(name):
        shutil.copyfile(folder / 'frame.pgm', folder / f'clock-{name}.pgm')
        print(f'picture clock-{name}', flush=True)

    async def send(hours, *when):
        utc = int(datetime(*when, tzinfo=timezone(timedelta(hours=hours))).timestamp())
        data = json.dumps({'utc': str(utc), 'offset': int(hours * 3600), 'timezone': 'Test'}, separators=(',', ':'))
        await client.pipe.rnlink(0x0f, client.s.envelope(5, {'cmd': 'sync_time', 'payload': {'mode': 0, 'value': 0, 'data': data}}))
        await asyncio.sleep(2.5)

    await lit()
    keep('0-before')
    await send(8, 2026, 12, 8, 21, 7, 30)
    keep('1-china-1208-2107')
    await lit()
    await send(5.5, 2026, 12, 31, 23, 59, 54)
    keep('2-india-1231-2359')
    await asyncio.sleep(7)
    keep('3-india-0101-0000')
    await lit()
    await send(-3.5, 2027, 2, 28, 22, 41, 0)
    keep('4-newfoundland-0228-2241')


async def push(options):
    with zipfile.ZipFile(options.package) as archive:
        rows = [row for row in json.loads(archive.read('OtaFileInfo.json')) if row['Name'] == 'nuttx_ap.bin']
        data = archive.read('nuttx_ap.bin')
    client = bt.Client(options.port, lambda **k: print(k, flush=True))
    await client.open()
    await client.register()
    if 'PICTURES' in os.environ:
        await clocks(client, Path(os.environ['PICTURES']))
        client.close()
        return True
    envelope = client.s.envelope

    async def ask(kind, message):
        try:
            answer = await client.ask(UPDATE, envelope(kind, message), 20)
        except asyncio.TimeoutError:
            answer = b'nothing'
        print(f'kind {kind} {message}: {answer[answer.find(b"{"):] if b"{" in answer else answer}', flush=True)
        return answer

    await ask(1, {})
    await ask(3, {'OtaSize': len(data)})
    refused = [b'"Result":false' in await ask(4, {'Mode': mode}) for mode in (1, 2, 3)]
    await client.pipe.rnlink(UPDATE, envelope(5, {'OtaVersion': 'Strix OS 1.0.4.12'}))
    text = json.dumps(rows, separators=(',', ':')).encode()
    varint = client.s.varint
    await client.pipe.rnlink(UPDATE, b'\x08\x01\x10\x06\x1a' + varint(len(text)) + text + b'\x22\x00')
    begin, sent = time.monotonic(), 0
    for at in range(0, len(data), SLICE):
        piece = data[at:at + SLICE]
        head = envelope(7, {'Name': 'nuttx_ap.bin', 'Start': at, 'Size': len(piece)})[:-2]
        await client.pipe.rnlink(UPDATE, head + b'\x22' + varint(len(piece)) + piece)
        sent += len(piece)
    last = await ask(1, {})                             # behind all of it in the same ring: everything before has been looked at
    print(f'sent {sent} of {len(data)} bytes in {time.monotonic() - begin:.0f} s, refused {refused}', flush=True)
    client.close()
    return all(refused) and sent == len(data) and b'OsVersion' in last


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=['bench-flash'])
    parser.add_argument('--package', type=Path, required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--no-reboot', action='store_true')
    parser.add_argument('--version')
    sys.exit(0 if asyncio.run(push(parser.parse_args())) else 1)
