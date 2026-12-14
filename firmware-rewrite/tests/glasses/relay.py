"""The way from this Mac to the real glasses, as a model: the rig's local port, the network to the phone, the phone.

From lens-native/rig/README.md ("The relay and the gate", "Link speed") and rig/Sources/RigKit/RigServer.swift; measured there on 2026-12-06: about 8 KiB/s
from the Mac to the phone, 100 to 350 ms there and back, phone to Mac fast. What the model does on top: it breaks when told to.

    Relay(port, glasses, rate, delay, busy, faults)     port: for trial.py; glasses: the port of the emulator's phone

busy: so many seconds from the start everybody is turned away as during a flash. faults: (seconds after the first client, what, how long):
"cut" the rig closes the connection; "away" the phone is gone from the rig, its Bluetooth link stays; "drop" the Bluetooth link ends."""

import asyncio
import json
import struct
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'lens-native/bench'))
import smoke_client as wire  # noqa: E402


class Relay:
    def __init__(self, port, glasses, rate=8192, delay=0.15, busy=0, faults=(), note=print):
        self.port, self.glasses, self.rate, self.delay, self.faults, self.note = port, glasses, rate, delay, sorted(faults), note
        self.busy_until = time.monotonic() + busy
        self.client = self.phone = None                 # writers
        self.link, self.away, self.buffer = (0, 23), False, b''
        self.businesses, self.refused, self.dropped, self.events, self.events_wanted = {}, 0, 0, asyncio.Queue(), 0
        self.tasks = []

    async def start(self):
        self.server = await asyncio.start_server(self.accept, '127.0.0.1', self.port)
        self.tasks.append(asyncio.ensure_future(self.hold_phone()))

    def stop(self):
        self.server.close()
        for task in self.tasks: task.cancel()
        for writer in (self.client, self.phone):
            if writer: writer.close()

    # ---- the phone's side: one connection to the emulator's phone, kept

    async def hold_phone(self):
        while True:
            try: reader, self.phone = await asyncio.open_connection('127.0.0.1', self.glasses)
            except OSError:
                await asyncio.sleep(0.5)
                continue
            try:
                while True:
                    kind, size = struct.unpack('>BH', await reader.readexactly(3))
                    data = await reader.readexactly(size)
                    if kind == wire.T_BENCH_EVT and self.events_wanted and b'"log"' not in data:
                        self.events_wanted -= 1
                        self.events.put_nowait(json.loads(data))
                        continue
                    if kind == wire.T_LINK: self.link = struct.unpack('>BH', data)
                    if not self.away: self.to_client(kind, data)
            except (asyncio.IncompleteReadError, ConnectionError):
                self.phone, self.link = None, (0, 23)
                self.to_client(wire.T_LINK, struct.pack('>BH', *self.link))
                await asyncio.sleep(0.5)

    async def bench(self, command, seconds=20):
        """For the acted wearer, past the delays: the emulator's crown, hinge and so on."""
        self.events_wanted += 1
        data = json.dumps(command).encode()
        self.phone.write(struct.pack('>BH', wire.T_BENCH, len(data)) + data)
        return await asyncio.wait_for(self.events.get(), seconds)

    # ---- the Mac's side

    def to_client(self, kind, data):
        writer = self.client
        if not writer: return

        def deliver():
            if writer is self.client and not writer.is_closing(): writer.write(struct.pack('>BH', kind, len(data)) + data)
        asyncio.get_running_loop().call_later(self.delay, deliver)

    def say(self, writer, **event):
        data = json.dumps(event).encode()
        writer.write(struct.pack('>BH', wire.T_BENCH_EVT, len(data)) + data)

    async def accept(self, reader, writer):
        if self.client or time.monotonic() < self.busy_until:
            self.refused += 1
            self.say(writer, error='rig busy: a flash is running; one client at a time')
            await asyncio.sleep(0.2)
            return writer.close()
        self.client = writer
        if self.faults:
            self.tasks += [asyncio.ensure_future(self.fault(*f)) for f in self.faults]
            self.faults = ()
        self.note(relay='client connected')
        if self.link[0] and not self.away: self.to_client(wire.T_LINK, struct.pack('>BH', *self.link))
        queue = asyncio.Queue()
        worker = asyncio.ensure_future(self.to_phone(queue))
        self.buffer = b''
        try:
            while True:
                kind, size = struct.unpack('>BH', await reader.readexactly(3))
                queue.put_nowait((time.monotonic(), kind, await reader.readexactly(size)))
        except (asyncio.IncompleteReadError, ConnectionError): pass
        finally:
            worker.cancel()
            if self.client is writer: self.client = None
            writer.close()
            self.note(relay='client gone')

    async def to_phone(self, queue):
        free = 0
        while True:
            came, kind, data = await queue.get()
            free = max(free, came) + (len(data) + 3) / self.rate                # the narrow place takes one after the other
            await asyncio.sleep(max(0, free + self.delay - time.monotonic()))
            if kind == wire.T_BENCH: self.say(self.client, ok=False, error='not supported through the rig')
            elif self.away or not self.phone: self.dropped += 1
            elif kind != wire.T_WRITE or self.allowed(data): self.phone.write(struct.pack('>BH', kind, len(data)) + data)

    def allowed(self, data):
        """Counts what the program says. The real gate stops an update's start; here any frame for the update receiver is an error of the program."""
        self.buffer += data
        while len(self.buffer) >= 8 and len(self.buffer) >= 6 + struct.unpack_from('>H', self.buffer, 2)[0]:
            business = self.buffer[7]
            self.businesses[business] = self.businesses.get(business, 0) + 1
            self.buffer = self.buffer[6 + struct.unpack_from('>H', self.buffer, 2)[0]:]
        return 9 not in self.businesses

    async def fault(self, after, what, seconds):
        await asyncio.sleep(after)
        self.note(fault=what, seconds=seconds)
        if what == 'cut':
            self.busy_until = time.monotonic() + seconds
            if self.client:
                self.client.close()
                self.client = None
        elif what == 'away':
            self.away = True
            self.to_client(wire.T_LINK, struct.pack('>BH', 0, 23))
            await asyncio.sleep(seconds)
            self.away = False
            self.to_client(wire.T_LINK, struct.pack('>BH', *self.link))
        else: await self.bench({'link': 'drop', 'down': seconds})
