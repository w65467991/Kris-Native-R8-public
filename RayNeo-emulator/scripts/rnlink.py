"""RayNeo iO companion registration on the stock B81D GATT service."""
import asyncio
from binascii import crc_hqx
import hashlib
import hmac
import json
import os
import re
import struct
from datetime import datetime
import time
import uuid
import wave

from bumble.core import UUID


def field(tag, value):
    return struct.pack('>BH', tag, len(value)) + value


def fields(data):
    offset = 0
    while offset < len(data):
        if offset + 3 > len(data): raise ValueError('truncated RNLink field')
        tag, size = struct.unpack_from('>BH', data, offset)
        offset += 3
        if offset + size > len(data): raise ValueError('truncated RNLink value')
        yield tag, data[offset:offset + size]
        offset += size


def frame(sequence, business, payload, ack=False):
    body = struct.pack('>HBB', sequence, 0, business) + payload
    magic = b'\x55\xaa' if ack else b'\xaa\x55'
    return magic + struct.pack('>H', len(body)) + body + struct.pack('>H', crc_hqx(body, 0))


def varint(value):
    result = bytearray()
    while value >= 128:
        result.append(128 | (value & 127))
        value >>= 7
    result.append(value)
    return bytes(result)


def envelope(kind, data, binary=b''):
    text = json.dumps(data, ensure_ascii=False, separators=(',', ':')).encode()
    return (b'\x08\x01\x10' + varint(kind) + b'\x1a' + varint(len(text)) + text
            + b'\x22' + varint(len(binary)) + binary)


def message_data(payload):
    fields = {}
    cursor = 0
    while cursor < len(payload):
        tag = payload[cursor]; cursor += 1
        value = 0
        for shift in (0, 7, 14, 21, 28):
            if cursor >= len(payload): return None
            byte = payload[cursor]; cursor += 1
            value |= (byte & 127) << shift
            if byte < 128: break
        else: return None
        if tag & 7 == 0: continue
        if tag & 7 != 2 or cursor + value > len(payload): return None
        fields[tag >> 3] = payload[cursor:cursor + value]; cursor += value
    if 3 not in fields: return None
    try: meta = json.loads(fields[3])
    except (UnicodeDecodeError, ValueError): return None
    return (meta, fields.get(4, b'')) if isinstance(meta, dict) else None


class GuestRegistration:
    def __init__(self, service, mtu, record, run):
        self.send = service.get_characteristics_by_uuid(UUID('EA8B70D5-2BD3-49AB-9C31-9C38B2C3C4F9'))[0]
        self.receive = service.get_characteristics_by_uuid(UUID('7DB3E235-3608-41F3-A03C-955FCBD2EA4B'))[0]
        self.chunk = mtu - 3
        self.record = record
        self.fragments = asyncio.Queue()
        self.buffer = bytearray()
        self.sequence = 0
        self.spp = None
        self.ota = None
        self.write_ack_interval = 0
        self.ota_data_ack_interval = None
        self.record_id = None
        self.stopping_id = None
        self.run = run
        self.audio_offsets = {}
        self.audio_pending = {}
        self.audio_done = set()
        self.audio_saved = set()

    async def write(self, packet, ack_interval=None):
        if ack_interval is None:
            ack_interval = self.write_ack_interval
        for index, start in enumerate(range(0, len(packet), self.chunk), 1):
            end = start + self.chunk
            confirm = ack_interval > 0 and (end >= len(packet) or index % ack_interval == 0)
            await self.send.write_value(packet[start:end], with_response=confirm)

    async def request(self, command, values):
        self.sequence = (self.sequence + 1) & 0xffff
        await self.write(frame(self.sequence, 0x10, field(command, b''.join(field(k, v) for k, v in values))))

    def business(self, business, kind, data):
        self.sequence = (self.sequence + 1) & 0xffff
        self.spp.write(frame(self.sequence, business, envelope(kind, data)))

    async def ota_message(self, kind, data, binary=b''):
        self.sequence = (self.sequence + 1) & 0xffff
        ack_interval = self.ota_data_ack_interval if kind == 7 and binary else None
        await self.write(frame(self.sequence, 9, envelope(kind, data, binary)), ack_interval)

    def synchronize_clock(self):
        now = datetime.now().astimezone()
        clock = {'utc': str(int(now.timestamp())), 'offset': int(now.utcoffset().total_seconds()), 'timezone': now.tzname()}
        self.business(15, 5, {'cmd': 'sync_time', 'payload': {'mode': 0, 'value': 0, 'data': json.dumps(clock)}})

    def notify(self):
        now = str(int(time.time() * 1000))
        self.business(0x15, 2, {'notificationUID': now, 'appId': 'local.rayneo.simulator', 'appName': 'Virtual Phone',
                                'title': 'RayNeo', 'subtitle': '', 'content': 'Message from Mac', 'timestamp': now,
                                'category': 0, 'reply': False, 'type': 1})
        self.record('notification_sent')

    def recording(self, start):
        if start and self.record_id is None:
            self.record_id = uuid.uuid4().hex
            self.business(14, 1, {'uuid': self.record_id, 'sid': str(int(time.time())), 'type': 1, 'mode': 1, 'action': 1})
            self.record('recorder_requested', uuid=self.record_id)
        elif not start and self.record_id:
            self.business(14, 4, {'uuid': self.record_id, 'code': 2, 'action': 1})
            self.record('recorder_stop_requested', uuid=self.record_id)
            self.stopping_id = self.record_id
            self.record_id = None

    def receive_recording(self, meta, data):
        uid, offset = meta.get('uuid') or self.record_id or self.stopping_id, meta.get('offset')
        if not isinstance(uid, str) or not re.fullmatch('[a-fA-F0-9]{32}', uid) or not isinstance(offset, int) or offset < 0: return
        stem = self.run / ('recording-' + uid)
        if uid in self.audio_saved or not data or offset % 240 or len(data) % 240: return
        if uid not in self.audio_offsets:
            self.audio_offsets[uid] = 0
            self.audio_pending[uid] = {}
            self.record('recorder_audio_received', uuid=uid)
        cursor = self.audio_offsets[uid]
        if offset + len(data) <= cursor: return
        if offset < cursor: data = data[cursor-offset:]; offset = cursor
        # RNLink can deliver the same recording on both transports. Drain only
        # contiguous packet ranges; never fill missing microphone data with zeroes.
        pending = self.audio_pending[uid]
        if offset - cursor > 4 * 1024 * 1024: return
        if len(data) > len(pending.get(offset, b'')): pending[offset] = data
        raw = stem.with_suffix('.opus-frames')
        with raw.open('ab') as output:
            for start in sorted(pending):
                if start > cursor: break
                chunk = pending.pop(start)
                suffix = chunk[cursor-start:]
                output.write(suffix); cursor += len(suffix)
        self.audio_offsets[uid] = cursor
        if uid in self.audio_done: self.finish_recording(uid)

    def finish_recording(self, uid):
        import av
        if not isinstance(uid, str) or uid not in self.audio_offsets: return
        self.audio_done.add(uid)
        if self.audio_pending[uid] or not self.audio_offsets[uid]: return
        stem = self.run / ('recording-' + uid)
        decoder = av.CodecContext.create('libopus', 'r'); decoder.layout = 'stereo'; decoder.open()
        resampler = av.AudioResampler(format='s16', layout='stereo', rate=48000)
        temp = stem.with_suffix('.tmp')
        try:
            with stem.with_suffix('.opus-frames').open('rb') as source, wave.open(str(temp), 'wb') as wav:
                wav.setparams((2, 2, 48000, 0, 'NONE', 'not compressed'))
                while packet := source.read(240):
                    for frame in decoder.decode(av.Packet(packet)):
                        for audio in resampler.resample(frame): wav.writeframesraw(bytes(audio.planes[0])[:4 * audio.samples])
            temp.replace(stem.with_suffix('.wav'))
        except (OSError, ValueError) as error:
            temp.unlink(missing_ok=True)
            self.record('recording_error', uuid=uid, message=str(error))
            return
        wav = stem.with_suffix('.wav')
        marker = self.run / 'last-recording.tmp'
        marker.write_text(wav.name); marker.replace(self.run / 'last-recording')
        self.record('recording_wav', file=wav.name, encoded_bytes=self.audio_offsets.pop(uid))
        self.audio_done.discard(uid); self.audio_pending.pop(uid)
        self.audio_saved.add(uid)
        if self.record_id == uid: self.record_id = None
        if self.stopping_id == uid: self.stopping_id = None

    async def reply(self, command, fragments=None, spp=False):
        fragments = self.fragments if fragments is None else fragments
        buffer = bytearray() if spp else self.buffer
        while True:
            while len(buffer) < 4: buffer.extend(await fragments.get())
            magic, length = struct.unpack_from('>2sH', buffer)
            if magic not in (b'\xaa\x55', b'\x55\xaa') or length < 4:
                raise ValueError('invalid RNLink frame')
            while len(buffer) < length + 6: buffer.extend(await fragments.get())
            body = bytes(buffer[4:4 + length]); checksum = struct.unpack_from('>H', buffer, 4 + length)[0]
            del buffer[:length + 6]
            if crc_hqx(body, 0) != checksum: raise ValueError('RNLink CRC mismatch')
            if magic == b'\x55\xaa': continue
            sequence, flags = struct.unpack_from('>HB', body)
            offset = 3 + ((flags >> 1) & 1) + (flags >> 5)
            if offset >= len(body): raise ValueError('truncated RNLink frame')
            business = body[offset]
            if flags & 1:
                ack = frame(sequence, business, b'', ack=True)
                if spp: self.spp.write(ack)
                else: await self.write(ack)
            if business == 9 and self.ota and body[offset+1:offset+4] == b'\x08\x01\x10' and len(body) >= offset + 5:
                decoded = message_data(body[offset+1:])
                self.ota.feed(body[offset+4], decoded[0] if decoded else {})
            elif business == 0x10:
                for tag, value in fields(body[offset + 1:]):
                    if tag == command: return dict(fields(value))
                    if tag == 23 and value: self.record('rnlink_pair_state', state=value[0])
            elif len(body) >= offset + 5 and body[offset+1:offset+4] == b'\x08\x01\x10':
                kind = body[offset+4]
                decoded = message_data(body[offset+1:])
                if decoded is None: continue
                report, data = decoded
                if business == 15 and kind == 24:
                    if report.get('cmd') == 'glass_preview':
                        try: scene = json.loads(report['payload']['data'])
                        except (KeyError, TypeError, ValueError): continue
                        if isinstance(scene, dict):
                            self.record('glass_preview', scene=scene)
                elif business == 15 and kind == 3 and report.get('cmd') == 'wear_change':
                    self.record('wear_setting', setting=report.get('payload'))
                elif business == 0x15 and kind == 3:
                    self.record('notification_state', **{k: v for k, v in report.items()
                                                         if k in ('notificationUID', 'state')})
                elif business == 14 and kind == 3: self.receive_recording(report, data)
                elif business == 14 and kind == 6 and report.get('completed') is True:
                    self.finish_recording(report.get('uuid') or self.stopping_id or self.record_id)
                elif business == 14 and kind in (1, 4) and report.get('action') == 1 and self.spp:
                    if kind == 1 and re.fullmatch('[a-fA-F0-9]{32}', str(report.get('uuid', ''))):
                        self.record_id = report['uuid']
                    self.business(14, kind, {**report, 'code': report.get('code', 1), 'action': 2})

    async def register(self, identity, phone_id):
        bound = identity[7:13]
        if any(bound) and bound != phone_id: raise ValueError('glasses bound to another companion')
        await self.receive.subscribe(self.fragments.put_nowait)
        await self.request(17, [(16, b'\x01'), (17, phone_id), (18, b'RayNeo Virtual Phone'), (19, b'\x02'),
                                (22, b'Virtual'), (23, b'Mac'), (27, bytes([2 if any(bound) else 1]))])
        info = await asyncio.wait_for(self.reply(17), 25)
        if info.get(17) != identity[:6]: raise ValueError('RNLink identity does not match GATT')
        if 25 in info or info.get(26): raise ValueError('account-bound registration requires the official companion')
        # Documented guest mode of an unbound device (OpenRayneo protocol).
        suffix = phone_id + identity[:6] + bytes.fromhex('0712c8ad27744195de5fa1ea6d025fb8')
        challenge = os.urandom(4)
        await self.request(24, [(16, challenge), (17, hashlib.sha256(challenge + suffix).digest())])
        response = await asyncio.wait_for(self.reply(25), 25)
        peer = response.get(16, b'')
        if len(peer) != 4 or not hmac.compare_digest(response.get(17, b''), hashlib.sha256(peer + suffix).digest()):
            raise ValueError('RNLink peer proof mismatch')
        self.record('rnlink_authenticated')
