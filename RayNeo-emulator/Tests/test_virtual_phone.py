"""Protocol integration: a second, independent HCI host exercises the phone.

This validates the simulated radio and phone, not the stock firmware host.
Run with the companion environment (see scripts/setup-companion.sh).
"""
import asyncio
import json
from pathlib import Path
import runpy
import struct
import sys
import tempfile
import unittest

from bumble import core, device, hci, hfp, pairing, rfcomm


phone_link = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/boot-ap.py'))['phone_link']


class Wire:
    def __init__(self, writer): self.writer = writer
    def set_packet_sink(self, sink): self.sink = sink
    def on_packet(self, packet): self.writer.write(struct.pack('<H', len(packet)) + packet)
    async def receive(self, reader):
        while True:
            size, = struct.unpack('<H', await reader.readexactly(2))
            self.sink.on_packet(await reader.readexactly(size))


class PhoneTests(unittest.IsolatedAsyncioTestCase):
    async def test_pairing_and_discovery(self):
        with tempfile.TemporaryDirectory() as directory:
            run = Path(directory)
            with phone_link(run, sys.executable, run) as path:
                reader, writer = await asyncio.open_unix_connection(path)
                wire = Wire(writer)
                peer = device.Device.with_hci('Test Headset', hci.Address('F2:52:4E:00:00:01'), wire, wire)
                peer.pairing_config_factory = lambda connection: pairing.PairingConfig(mitm=False)
                peer.classic_enabled = True
                receiver = asyncio.create_task(wire.receive(reader))
                try:
                    await asyncio.wait_for(peer.power_on(), 10)
                    await peer.start_advertising()
                    async def services_discovered():
                        while True:
                            log = run / 'phone.jsonl'
                            if log.exists():
                                events = [json.loads(line) for line in log.read_text().splitlines()]
                                if any(e['event'] == 'phone_error' for e in events): self.fail(str(events))
                                if any(e['event'] == 'services' and e['uuids'] for e in events): return events
                            await asyncio.sleep(.05)
                    events = await asyncio.wait_for(services_discovered(), 20)
                    self.assertTrue(any(e['event'] == 'encryption' and e['enabled'] for e in events))
                    bonds = json.loads((run / 'phone-bonds.json').read_text())
                    self.assertTrue(any('ltk' in keys for keys in bonds['phone'].values()))

                    other = hci.Address('02:52:4E:00:00:02', hci.Address.PUBLIC_DEVICE_ADDRESS)
                    classic = await asyncio.wait_for(peer.connect(other, transport=core.PhysicalTransport.BR_EDR), 10)
                    await asyncio.wait_for(classic.authenticate(), 10)
                    await asyncio.wait_for(classic.encrypt(), 10)
                    self.assertTrue(classic.encryption)
                    client = rfcomm.Client(classic)
                    mux = await asyncio.wait_for(client.start(), 5)
                    dlc = await asyncio.wait_for(mux.open_dlc(1), 5)
                    handsfree = hfp.HfProtocol(dlc, hfp.HfConfiguration([], [], [hfp.AudioCodec.CVSD]))
                    await asyncio.wait_for(handsfree.initiate_slc(), 5)
                    ring = asyncio.get_running_loop().create_future()
                    handsfree.once('ring', lambda: ring.set_result(True))
                    at_loop = asyncio.create_task(handsfree.run())
                    self.addAsyncCleanup(self.cancel, at_loop)
                    (run / 'phone-command').write_text('ring')
                    await asyncio.wait_for(ring, 5)
                    sco = asyncio.get_running_loop().create_future()
                    peer.once('sco_connection', sco.set_result)
                    params = hfp.ESCO_PARAMETERS[hfp.DefaultCodecParameters.ESCO_CVSD_S1].asdict()
                    peer.on('sco_request', lambda acl, _: asyncio.create_task(peer.send_async_command(
                        hci.HCI_Enhanced_Accept_Synchronous_Connection_Request_Command(bd_addr=acl.peer_address, **params))))
                    await handsfree.answer_incoming_call()
                    link = await asyncio.wait_for(sco, 10)
                    heard = asyncio.Event()
                    link.sink = lambda packet: heard.set() if b'\x34\x12' in packet.data else None
                    async def gateway_ready():
                        while '"sco_connected"' not in (run / 'phone.jsonl').read_text(): await asyncio.sleep(.01)
                    await asyncio.wait_for(gateway_ready(), 5)
                    # Mac 16-kHz mono -> phone HCI -> over the air -> headset HCI.
                    (run / 'phone-mic.raw').write_bytes(b'\x34\x12' * 4000)
                    await asyncio.wait_for(heard.wait(), 5)
                    # Independent reverse signal from headset HCI to the speaker queue.
                    audio = b'\x21\x43' * 24
                    peer.host.send_hci_packet(hci.HCI_SynchronousDataPacket(link.handle,
                        hci.HCI_SynchronousDataPacket.Status.CORRECTLY_RECEIVED_DATA, len(audio), audio))
                    async def speaker_received():
                        while b'\x21\x43' * 12 not in (run / 'phone-speaker.raw').read_bytes(): await asyncio.sleep(.02)
                    await asyncio.wait_for(speaker_received(), 5)
                except Exception:
                    print((run / 'phone.jsonl').read_text(), file=sys.stderr)
                    print((run / 'phone.log').read_bytes()[-2200:].decode(errors='replace'), file=sys.stderr)
                    raise
                finally:
                    receiver.cancel()
                    await asyncio.gather(receiver, return_exceptions=True)
                    writer.close(); await writer.wait_closed()

    async def cancel(self, task):
        task.cancel()
        await asyncio.gather(task, return_exceptions=True)


if __name__ == '__main__': unittest.main()
