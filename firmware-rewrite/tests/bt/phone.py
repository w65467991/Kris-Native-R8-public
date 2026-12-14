#!/usr/bin/env python3
"""The phone for emulator.py: the bench phone of our app's project (lens-native/bench/phone_shim.py, a Bumble host on a
RootCanal radio with a TCP pipe for our link library) and what these tests need in addition:

- it takes only glasses that our app would take: service B81D or company 0x5716 in what they advertise;
- it writes the whole attribute table with all values down once (gatt.json);
- --att-timeout withholds the first Exchange MTU request from the glasses host for one connection.
  The phone disconnects after its 30 s ATT timeout and must find the glasses again;
- BENCH {"link":"vanish","silent":S}: nothing passes between the two radios for S seconds, so that both controllers report a
  supervision timeout (reason 8), as they do when the phone is carried away;
- BENCH {"encrypt":true}: the phone starts encryption with the key that emulator.py put into both sides' stores."""

import argparse
import asyncio
from collections import deque
import json
import os
from pathlib import Path
import socket
import sys
import time

ROOT = Path(__file__).resolve().parents[3]
BENCH = ROOT.parent / 'lens-native/bench'
sys.path.insert(0, str(ROOT / 'RayNeo-emulator/scripts'))
sys.path.insert(0, str(BENCH))
from bes_ble import ConnectionEvents  # noqa: E402
import phone_shim as shim  # noqa: E402
from phone_shim import core, device, hci, keys  # noqa: E402

KEY = bytes(range(0x30, 0x40))                  # LTK of the prepared bond, in HCI's byte order
GLASSES = '02:52:4E:00:00:01'
GOODBYE = 0x15                                  # marks the one packet that gets through a silence
options = None
key_store = keys.JsonKeyStore


class Radio(shim.Radio):
    silent = False

    def __init__(self, *args, **kwargs):
        self.connection_events = ConnectionEvents() if kwargs.get('name') == 'glasses' else None
        self.link_reports = deque(maxlen=2)
        self.mute_mtu = False
        self.mtu_withheld = 0
        super().__init__(*args, **kwargs)

    def on_packet(self, packet):
        if self.connection_events:
            packet = self.connection_events.command(packet)
        super().on_packet(packet)

    def _hci(self, cookie, kind, data, size):
        if self.connection_events and kind == 4:
            packet = self.connection_events.event(b'\x04' + shim.c.string_at(data, size))
            if packet[1:2] == b'\x3e' and len(packet) >= 4 and packet[3] in (0x01, 0x0a, 0x29, 0x12):
                self.link_reports.append(packet)
            data, size = packet[1:], len(packet) - 1
        elif self.connection_events and kind == 2:
            data = self.connection_events.acl(b'\x02' + shim.c.string_at(data, size))[1:]
        if self.mute_mtu and kind == 2 and size >= 9:
            acl = shim.c.string_at(data, size)
            if acl[1] & 0x30 != 0x10 and acl[6:9] == b'\x04\x00\x02':
                self.mtu_withheld += 1
                return
        super()._hci(cookie, kind, data, size)

    def _air(self, cookie, data, size, phy, power):
        if Radio.silent:
            packet = shim.c.string_at(data, size)
            if self.name != 'phone' or size != 14 or packet[-1] != GOODBYE: return
            packet = packet[:-1] + bytes([hci.HCI_CONNECTION_TIMEOUT_ERROR])
            self.loop.call_soon(self.peer.receive_air, packet, phy)
            return
        super()._air(cookie, data, size, phy, power)


class Phone(shim.Shim):
    described = False
    tested_timeout = False

    def check_connection_events(self):
        reports = list(self.radios[0].link_reports)
        if len(reports) != 2:
            raise RuntimeError(f'expected two LE connection reports, got {reports}')
        complete, terminated = reports
        if (len(complete) != 37 or complete[:5] != b'\x04\x3e\x22\x29\x00' or complete[34:] != b'\xff\xff\xff'
                or len(terminated) != 9 or terminated[:6] != b'\x04\x3e\x06\x12\x00\x11'
                or complete[5:7] != terminated[6:8]):
            raise RuntimeError(f'expected 0x29 then 0x12 for set 11, got {complete.hex()} {terminated.hex()}')

    async def att_timeout(self, peer, connection, lost):
        radio = self.radios[0]
        radio.mute_mtu = True
        start = time.monotonic()
        try:
            await asyncio.wait_for(peer.request_mtu(options.mtu), 35)
        except core.TimeoutError:
            elapsed = time.monotonic() - start
        else:
            raise RuntimeError('the muted MTU request was answered')
        finally:
            radio.mute_mtu = False
        if elapsed < 30 or radio.mtu_withheld != 1:
            raise RuntimeError(f'expected one unanswered MTU request for 30 s, got {radio.mtu_withheld} in {elapsed:.3f} s')
        self.check_connection_events()
        await asyncio.wait_for(connection.disconnect(), 10)
        await asyncio.wait_for(lost, 10)
        self.connection = None
        self.record('att_timeout', seconds=round(elapsed, 3), withheld=radio.mtu_withheld)

    def ours(self, adv):                        # GlassesKit: discovery by service or by manufacturer data
        services = [uuid for kind in (core.AdvertisingData.COMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS,
                                      core.AdvertisingData.INCOMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS)
                    for group in adv.data.get_all(kind) for uuid in group]
        companies = [company for company, _ in adv.data.get_all(core.AdvertisingData.MANUFACTURER_SPECIFIC_DATA)]
        return shim.SERVICE in services or 0x5716 in companies

    async def link_glasses(self, phone, loop):
        found = loop.create_future()

        def observe(adv):
            if found.done(): return
            if not self.ours(adv): self.record('not_for_us', data=bytes(adv.data).hex())
            elif adv.is_connectable: found.set_result(adv)
        phone.on('advertisement', observe)
        await phone.start_scanning()
        self.record('scanning')
        adv = await found
        phone.remove_listener('advertisement', observe)
        await phone.stop_scanning()
        self.record('advertisement', address=str(adv.address), data=bytes(adv.data).hex())
        self.radios[0].link_reports.clear()
        connection = await phone.connect(adv.address, transport=core.PhysicalTransport.LE, own_address_type=hci.OwnAddressType.PUBLIC)
        self.connection = connection
        lost = loop.create_future()
        connection.on('disconnection', lambda reason: lost.done() or lost.set_result(int(reason)))
        connection.on('connection_encryption_change', lambda *a: self.record('encryption', enabled=bool(connection.encryption)))
        connection.on('connection_parameters_update', lambda *a: self.record('parameters', value=str(connection.parameters)))
        self.record('connected', address=str(connection.peer_address))
        peer = device.Peer(connection)
        if options.att_timeout and not self.tested_timeout:
            self.tested_timeout = True
            await self.att_timeout(peer, connection, lost)
            return
        mtu = await asyncio.wait_for(peer.request_mtu(options.mtu), 15)
        self.check_connection_events()
        services = await asyncio.wait_for(peer.discover_services(), 30)
        glasses = next(s for s in services if s.uuid == shim.SERVICE)
        await asyncio.wait_for(glasses.discover_characteristics(), 15)
        self.tx, self.info, notify = (glasses.get_characteristics_by_uuid(uuid)[0] for uuid in (shim.TX_UUID, shim.INFO_UUID, shim.RX_UUID))
        if not self.described:
            self.described = True
            await self.describe(peer, services)
        await asyncio.wait_for(notify.subscribe(self.on_notify), 15)
        self.record('subscribed', mtu=mtu)
        if self.fast_link: await self.tune_link(phone, connection)
        self.set_link(True, mtu)
        reason = await lost
        self.connection = self.tx = self.info = None
        self.set_link(False)
        self.record('disconnected', reason=reason)

    async def describe(self, peer, services):
        table = []

        async def value(attribute):
            try:
                return bytes(await asyncio.wait_for(attribute.read_value(), 10)).hex()
            except Exception as error:
                return f'{type(error).__name__}: {error}'
        for service in services:
            table.append(dict(handle=service.handle, end=service.end_group_handle, service=str(service.uuid)))
            for item in await service.discover_characteristics():
                table.append(dict(handle=item.handle, uuid=str(item.uuid), properties=int(item.properties),
                                  value=await value(item) if int(item.properties) & 2 else None))
                for descriptor in await item.discover_descriptors():
                    table.append(dict(handle=descriptor.handle, descriptor=str(descriptor.type)))
        (self.run / 'gatt.json').write_text(json.dumps(table, indent=1))
        self.record('gatt', entries=len(table))

    async def bench(self, command):
        request = json.loads(command)
        if request.get('link') == 'vanish' and self.connection:
            silent = float(request.get('silent', 5))
            self.away_until = time.monotonic() + silent + float(request.get('down', 1))
            self.record('vanish', silent=silent)
            Radio.silent = True
            await asyncio.sleep(silent)
            alone = self.connection is None             # RootCanal's own supervision timeout on both sides
            try:
                if not alone: await self.connection.disconnect(GOODBYE)
                await asyncio.sleep(0.2)
            finally:
                Radio.silent = False
            self.event({'link': 'vanish', 'ok': True, 'timeout_by_the_controllers': alone})
        elif 'encrypt' in request and self.connection:
            try:
                await asyncio.wait_for(self.connection.encrypt(), 10)
                self.event({'encrypt': True, 'ok': bool(self.connection.encryption)})
            except Exception as error:
                self.event({'encrypt': True, 'ok': False, 'error': f'{type(error).__name__}: {error}'})
        elif 'head' in request:                         # only "native" understands it: the emulator has no motion sensor
            self.monitor('head up')
            self.event({'head': 'up', 'ok': True})
        else:
            await super().bench(command)


def store(name, filename):                      # the phone knows the glasses already
    result = key_store(name, filename=filename)
    if not Path(filename).exists():
        bond = keys.PairingKeys()
        bond.ltk = keys.PairingKeys.Key(value=KEY, authenticated=False)
        bond.address_type = hci.AddressType.PUBLIC_DEVICE

        async def fill():
            for address in (GLASSES, GLASSES + '/P'): await result.update(address, bond)
        result.filling = asyncio.get_running_loop().create_task(fill())
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('fd', type=int)
    parser.add_argument('run', type=Path)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--monitor-fd', type=int)
    parser.add_argument('--mtu', type=int, default=527, help='what an iPhone asks for')
    parser.add_argument('--slow-link', action='store_true')
    parser.add_argument('--att-timeout', action='store_true')
    parser.add_argument('--trace-hci', action='store_true')
    options = parser.parse_args()
    options.pair = options.classic = False
    shim.Radio, shim.Shim, shim.keys.JsonKeyStore = Radio, Phone, store
    os.umask(0o077)
    if options.trace_hci: shim.TRACE = (options.run / 'hci-trace.log').open('w', buffering=1)
    listener = socket.socket(fileno=options.fd)
    listener.setblocking(False)
    asyncio.run(shim.serve(listener, options.run, options))
