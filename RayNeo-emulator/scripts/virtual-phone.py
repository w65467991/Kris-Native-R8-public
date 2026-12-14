"""Isolated dual-mode Bluetooth link: two RootCanal radios and a Bumble phone host.

The other host is the emulated glasses' firmware, speaking H4 over its BES
mailbox. No host Bluetooth adapter is used. stdin carries no user input.
"""
import argparse
import asyncio
from collections import deque
import ctypes as c
import json
import os
from pathlib import Path
import socket
import struct

from bumble import core, device, hci, keys, pairing, rfcomm
from bumble.crypto import EccKey
from rootcanal.binaries import get_package_binary_resource_path
from bes_ble import ConnectionEvents
from phone_audio import PhoneAudio
from dsp_audio import encode_microphone
from ota_offer import OtaOffer
from rnlink import GuestRegistration


HciCallback = c.CFUNCTYPE(None, c.c_void_p, c.c_int, c.c_void_p, c.c_size_t)
AirCallback = c.CFUNCTYPE(None, c.c_void_p, c.c_void_p, c.c_size_t, c.c_int, c.c_int)
Distance = c.CFUNCTYPE(c.c_uint, c.c_void_p, c.c_void_p)
lib = c.CDLL(get_package_binary_resource_path('librootcanal_ffi.so'))
lib.ffi_controller_new.restype = c.c_void_p
lib.ffi_controller_new.argtypes = [c.c_char_p, HciCallback, AirCallback, c.c_void_p, Distance, c.c_void_p, c.c_void_p, c.c_size_t]
lib.ffi_controller_receive_hci.argtypes = [c.c_void_p, c.c_int, c.c_char_p, c.c_int]
lib.ffi_controller_receive_ll.argtypes = [c.c_void_p, c.c_char_p, c.c_int, c.c_int, c.c_int]
lib.ffi_controller_tick.argtypes = lib.ffi_controller_delete.argtypes = [c.c_void_p]


class Radio:
    def __init__(self, address, *, strict=True, bes=False):
        self.peer = self.sink = None
        self.connection_events = ConnectionEvents() if bes else None
        self.ecc = None
        self.flow = 0
        self.host_buffers = {2: 0, 3: 0}
        self.outstanding = {}
        self.waiting = {2: deque(), 3: deque()}
        self.loop = asyncio.get_running_loop()
        self.hci_cb = HciCallback(self._hci)
        self.air_cb = AirCallback(self._air)
        self.distance_cb = Distance(lambda a, b: 100)
        # rootcanal.configuration.Controller field 4 (strict): return an HCI
        # Unknown Command for unimplemented opcodes rather than aborting the VM.
        config = b'' if strict else b'\x20\x00'
        self.instance = lib.ffi_controller_new(bytes(hci.Address(address)), self.hci_cb,
                                                self.air_cb, None, self.distance_cb, None, config, len(config))

    def _hci(self, cookie, kind, data, size):
        if self.sink:
            packet = bytes([kind]) + c.string_at(data, size)
            if kind == 4 and self.connection_events:
                packet = self.connection_events.event(packet)
            elif kind == 2 and self.connection_events:
                packet = self.connection_events.acl(packet)
            if kind in self.waiting and self.flow & (kind - 1):
                self.waiting[kind].append(packet)
                self.drain_host_queue(kind)
            else:
                self.loop.call_soon(self.sink.on_packet, packet)

    def drain_host_queue(self, kind):
        in_use = sum(count for (packet_kind, _), count in self.outstanding.items() if packet_kind == kind)
        while self.waiting[kind] and (not self.flow & (kind - 1) or in_use < self.host_buffers[kind]):
            packet = self.waiting[kind].popleft()
            if self.flow & (kind - 1):
                handle = int.from_bytes(packet[1:3], 'little') & 0xfff
                key = kind, handle
                self.outstanding[key] = self.outstanding.get(key, 0) + 1
                in_use += 1
            self.loop.call_soon(self.sink.on_packet, packet)

    def _air(self, cookie, data, size, phy, power):
        # Schedule rather than reentering a controller from its native callback.
        self.loop.call_soon(self.peer.receive_air, c.string_at(data, size), phy)

    def receive_air(self, packet, phy):
        if self.instance:
            lib.ffi_controller_receive_ll(self.instance, packet, len(packet), phy, -40)

    def set_packet_sink(self, sink):
        self.sink = sink

    def on_packet(self, packet):
        if self.connection_events:
            packet = self.connection_events.command(packet)
        if packet[0] == 1 and len(packet) >= 4:
            opcode = int.from_bytes(packet[1:3], 'little')
            if opcode == hci.HCI_RESET_COMMAND:
                self.ecc = None
                self.flow = 0
                self.outstanding.clear()
                for queue in self.waiting.values(): queue.clear()
            if opcode == hci.HCI_HOST_BUFFER_SIZE_COMMAND and len(packet) == 11:
                acl_count, sco_count = struct.unpack_from('<HH', packet, 7)
                if self.connection_events:
                    # BTC 0x604033e8 and 0x60479304: nonzero counts and ACL length > 1020.
                    status = 0
                    if not acl_count or not sco_count:
                        status = 0x12
                    elif int.from_bytes(packet[4:6], 'little') <= 1020:
                        status = 0x11
                    if not status:
                        self.host_buffers[2], self.host_buffers[3] = acl_count, sco_count
                    self.loop.call_soon(self.sink.on_packet, b'\x04\x0e\x04\x01' + packet[1:3] + bytes([status]))
                    return
                self.host_buffers[2], self.host_buffers[3] = acl_count, sco_count
            if opcode == hci.HCI_SET_CONTROLLER_TO_HOST_FLOW_CONTROL_COMMAND:
                valid = len(packet) == 5 and packet[4] <= 3
                if valid:
                    self.flow = packet[4]
                    for kind in self.waiting: self.drain_host_queue(kind)
                self.loop.call_soon(self.sink.on_packet, b'\x04\x0e\x04\x01' + packet[1:3] + bytes([0 if valid else 0x12]))
                return
            if opcode == hci.HCI_HOST_NUMBER_OF_COMPLETED_PACKETS_COMMAND and len(packet) >= 5 and len(packet) == 5 + 4 * packet[4]:
                for handle, count in struct.iter_unpack('<HH', packet[5:]):
                    for kind in self.waiting:
                        key = kind, handle
                        if key not in self.outstanding: continue
                        self.outstanding[key] = max(0, self.outstanding[key] - count)
                        if not self.outstanding[key]: del self.outstanding[key]
                        self.drain_host_queue(kind)
                        break
                return  # Successful Host Number Of Completed Packets has no HCI event.
            if opcode in (hci.HCI_LE_READ_LOCAL_P_256_PUBLIC_KEY_COMMAND, hci.HCI_LE_GENERATE_DHKEY_COMMAND,
                          hci.HCI_LE_GENERATE_DHKEY_V2_COMMAND):
                self.ecc_command(opcode, packet[4:])
                return
        lib.ffi_controller_receive_hci(self.instance, packet[0], packet[1:], len(packet) - 1)

    def ecc_command(self, opcode, params):
        # RootCanal 1.13 implements Read Local P-256 but not Generate DHKey.
        # Both commands must use the same controller key pair. SMP itself runs
        # on the two hosts and independently checks the resulting shared secret.
        status = 0
        result = None
        if opcode == hci.HCI_LE_READ_LOCAL_P_256_PUBLIC_KEY_COMMAND and not params:
            self.ecc = EccKey.generate()
            result = b'\x08\x00' + self.ecc.x[::-1] + self.ecc.y[::-1]
        elif opcode != hci.HCI_LE_READ_LOCAL_P_256_PUBLIC_KEY_COMMAND and len(params) == (65 if opcode == hci.HCI_LE_GENERATE_DHKEY_V2_COMMAND else 64):
            if self.ecc is None:
                status = 0x0c  # command disallowed until a local key exists
            elif len(params) == 65 and params[64] != 0:
                status = 0x11  # debug keys not supported
            else:
                try:
                    secret = self.ecc.dh(params[:32][::-1], params[32:64][::-1])
                    result = b'\x09\x00' + secret[::-1]
                except ValueError:
                    status = 0x12  # invalid peer point
        else:
            status = 0x12
        self.loop.call_soon(self.sink.on_packet, b'\x04\x0f\x04' + bytes([status, 1]) + struct.pack('<H', opcode))
        if result is not None:
            self.loop.call_soon(self.sink.on_packet, b'\x04\x3e' + bytes([len(result)]) + result)

    def close(self):
        lib.ffi_controller_delete(self.instance)
        self.instance = None


class Mailbox:
    def __init__(self, writer, trace=None):
        self.writer = writer
        self.trace = trace

    def on_packet(self, packet):
        if not self.writer.is_closing():
            if self.trace:
                self.trace('controller_to_ap', packet)
            self.writer.write(struct.pack('<H', len(packet)) + packet)


async def serve(listener, run, state, ota_offer=None, lab_ble=False, lens_frame=None, native=False):
    loop = asyncio.get_running_loop()
    sock, _ = await loop.sock_accept(listener)
    listener.close()
    reader, writer = await asyncio.open_connection(sock=sock)
    glasses, phone_radio = Radio('02:52:4E:00:00:01', strict=False, bes=True), Radio('02:52:4E:00:00:02')
    glasses.peer, phone_radio.peer = phone_radio, glasses
    trace_left = 100 if lab_ble and os.environ.get('RAYNEO_TRACE_HCI') else 0

    def trace(direction, packet):
        nonlocal trace_left
        if trace_left:
            trace_left -= 1
            with (run / 'hci-trace.jsonl').open('a') as output:
                output.write(json.dumps(dict(direction=direction, size=len(packet), prefix=packet[:32].hex())) + '\n')

    glasses.set_packet_sink(Mailbox(writer, trace))
    phone = device.Device.with_hci('RayNeo Virtual Phone', hci.Address('F2:52:4E:00:00:02'), phone_radio, phone_radio)
    phone.classic_enabled = True
    phone.class_of_device = 0x5a020c  # smartphone with telephony and audio services
    phone.keystore = keys.JsonKeyStore('phone', filename=str(state / 'phone-bonds.json'))
    phone.pairing_config_factory = lambda connection: pairing.PairingConfig(sc=True, mitm=False, bonding=True)

    def record(event, **fields):
        with (run / 'phone.jsonl').open('a') as output:
            output.write(json.dumps(dict(event=event, **fields)) + '\n')
        if event in ('scanning', 'classic_authenticated', 'rnlink_authenticated', 'spp_connected', 'hfp_ready', 'hfp_disconnected', 'ringing', 'call_active', 'call_audio_unavailable', 'sco_connected', 'sco_disconnected', 'phone_error', 'disconnected'):
            pending = run / 'phone-status.tmp'
            pending.write_text(event)
            pending.replace(run / 'phone-status')

    gateway = PhoneAudio(phone, run, record)

    @phone.on('connection')
    def connected(connection):
        record('connected', address=str(connection.peer_address), transport=connection.transport.name)
        connection.on('pairing', lambda *args: record('paired', address=str(connection.peer_address)))
        connection.on('connection_encryption_change', lambda *args: record('encryption', enabled=bool(connection.encryption)))
        connection.on('disconnection', lambda reason: record('disconnected', reason=int(reason)))

    async def tick():
        while True:
            lib.ffi_controller_tick(glasses.instance)
            lib.ffi_controller_tick(phone_radio.instance)
            await asyncio.sleep(0.005)

    async def discover():
        await phone.power_on()
        await phone.set_discoverable(True)
        await phone.set_connectable(True)
        advertisement = loop.create_future()
        def observe(adv):
            if adv.is_connectable and not advertisement.done():
                record('advertisement', address=str(adv.address))
                advertisement.set_result(adv)
        phone.on('advertisement', observe)
        await phone.start_scanning()
        record('scanning')
        adv = await advertisement
        await phone.stop_scanning()
        classic = None
        vendors = [] if lab_ble else adv.data.get_all(core.AdvertisingData.MANUFACTURER_SPECIFIC_DATA)
        for company, data in vendors:
            if company == 0x5716 and len(data) >= 7 and data[0] == 6:
                address = hci.Address(data[1:7][::-1], hci.Address.PUBLIC_DEVICE_ADDRESS)
                record('classic_discovered', address=str(address))
                classic = await phone.connect(address, transport=core.PhysicalTransport.BR_EDR)
                await classic.authenticate()
                await classic.encrypt()
                record('classic_authenticated', encrypted=bool(classic.encryption))
                break
        connection = await phone.connect(adv.address, transport=core.PhysicalTransport.LE, own_address_type=hci.OwnAddressType.PUBLIC)
        peer = device.Peer(connection)
        services = await peer.discover_services()
        rayneo = next((service for service in services if service.uuid == core.UUID.from_16_bits(0xb81d)), None)
        if not rayneo:
            await connection.pair()
        record('services', uuids=[str(service.uuid) for service in services])
        if not rayneo:
            return
        # The standalone stack is verified with ATT packets that fit in one
        # 27-byte ACL fragment, including the L2CAP header.
        mtu = await peer.request_mtu(int(os.environ.get('RAYNEO_LAB_MTU', '23')) if lab_ble else 512)
        await rayneo.discover_characteristics()
        info = rayneo.get_characteristics_by_uuid(core.UUID('EA8B60C5-2BD3-49AB-9C31-9D38B1C5C5F9'))[0]
        identity = await info.read_value()
        if len(identity) < 13: raise ValueError('short RayNeo pairing info')
        address = hci.Address(identity[:6][::-1], hci.Address.PUBLIC_DEVICE_ADDRESS)
        record('pairing_info', address=str(address), state=identity[6])
        if lab_ble:
            registration = GuestRegistration(rayneo, mtu, record, run)
            if native:
                import sys
                sys.path.insert(0,str(Path(__file__).resolve().parents[2]/'firmware-rewrite/companion'))
                from kris_transport import run_registered
                registration.write_ack_interval=1
                await registration.register(identity,bytes.fromhex('02524e000002'))
                await run_registered(registration,record,run/'kris-records')
                return
            if lens_frame:
                from kris_lens_probe import present_frame
                await present_frame(registration, identity, lens_frame, record)
                return
            if ota_offer:
                registration.write_ack_interval = 1
                # Batch only file data. Control frames and older BLE builds
                # keep a confirmed write for every fragment by default.
                interval = int(os.environ.get('RAYNEO_LAB_OTA_ACK_INTERVAL', '1'))
                if interval < 1:
                    raise ValueError('RAYNEO_LAB_OTA_ACK_INTERVAL must be positive')
                registration.ota_data_ack_interval = interval
                await registration.register(identity, bytes.fromhex('02524e000002'))
                registration.ota = OtaOffer(registration, ota_offer, record, installed='RayNeo Lab AP')
                async with asyncio.TaskGroup() as receivers:
                    receivers.create_task(registration.reply(None))
                    receivers.create_task(registration.ota.run())
                return
            pong = asyncio.get_running_loop().create_future()

            def probe_reply(data):
                if not pong.done():
                    pong.set_result(data)

            await registration.receive.subscribe(probe_reply)
            await registration.send.write_value(b'PING', with_response=True)
            if await asyncio.wait_for(pong, 5) != b'PONG':
                raise ValueError('unexpected standalone BLE probe response')
            record('lab_ble_roundtrip', mtu=mtu, response='PONG')
            return
        if classic is None:
            classic = await phone.connect(address, transport=core.PhysicalTransport.BR_EDR)
            await classic.authenticate()
            await classic.encrypt()
            record('classic_authenticated', encrypted=bool(classic.encryption))
        elif address != classic.peer_address: raise ValueError('classic and GATT identities differ')
        registration = GuestRegistration(rayneo, mtu, record, run)
        await registration.register(identity, bytes.fromhex('02524e000002'))
        channel = await rfcomm.find_rfcomm_channel_with_uuid(classic, '99999999-9999-9999-9999-999999999999')
        if channel:
            mux = await rfcomm.Client(classic).start()
            registration.spp = await mux.open_dlc(channel)
            frames = asyncio.Queue()
            registration.spp.sink = frames.put_nowait
            gateway.notification = registration.notify
            gateway.recording = registration.recording
            record('spp_connected', channel=channel)
            registration.synchronize_clock()
            if ota_offer:
                registration.ota = OtaOffer(registration, ota_offer, record)
            else:
                await gateway.connect_handsfree(classic, mux)
            async with asyncio.TaskGroup() as receivers:
                receivers.create_task(registration.reply(None))
                receivers.create_task(registration.reply(None, frames, spp=True))
                if registration.ota:
                    receivers.create_task(registration.ota.run())

    ticker = asyncio.create_task(tick())
    controls = asyncio.create_task(gateway.commands())
    discovery = asyncio.create_task(discover())
    codec = asyncio.create_task(encode_microphone(run, record))
    def discovery_ended(task):
        if task.cancelled():
            return
        error = task.exception()
        while isinstance(error, BaseExceptionGroup) and len(error.exceptions) == 1:
            error = error.exceptions[0]
        if error:
            record('phone_error', message=f'{type(error).__name__}: {error}')
    discovery.add_done_callback(discovery_ended)
    codec.add_done_callback(discovery_ended)
    try:
        while True:
            length, = struct.unpack('<H', await reader.readexactly(2))
            if not 1 <= length <= 8192: raise ValueError('invalid H4 length')
            packet = await reader.readexactly(length)
            trace('ap_to_controller', packet)
            glasses.on_packet(packet)
            await writer.drain()
    except asyncio.IncompleteReadError:
        pass
    finally:
        discovery.cancel(); ticker.cancel(); controls.cancel(); codec.cancel()
        if gateway.sender: gateway.sender.cancel()
        await asyncio.gather(discovery, ticker, controls, codec, return_exceptions=True)
        glasses.close(); phone_radio.close(); writer.close()
        await writer.wait_closed()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('fd', type=int)
    parser.add_argument('run', type=Path)
    parser.add_argument('state', type=Path)
    parser.add_argument('--ota-offer', type=Path)
    parser.add_argument('--lab-ble', action='store_true')
    parser.add_argument('--lab-lens-frame', type=Path)
    parser.add_argument('--lab-native',action='store_true')
    args = parser.parse_args()
    os.umask(0o077)
    args.state.mkdir(parents=True, exist_ok=True)
    listener = socket.socket(fileno=args.fd)
    listener.setblocking(False)
    asyncio.run(serve(listener, args.run, args.state, args.ota_offer, args.lab_ble, args.lab_lens_frame,args.lab_native))
