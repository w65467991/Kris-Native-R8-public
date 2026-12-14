"""Drive the same F0 records as GlassesKit, via the guest's real virtual GATT."""
import asyncio
from binascii import crc_hqx
from itertools import groupby
import struct

from rnlink import frame


def encode_frame(path):
    header = b'P5\n540 220\n255\n'
    pgm = path.read_bytes()
    if not pgm.startswith(header) or len(pgm) != len(header) + 540 * 220:
        raise ValueError('expected a single-eye 540x220 PGM')
    encoded = bytearray([6])
    for shade, run in groupby(pixel >> 4 for pixel in pgm[len(header):]):
        count = sum(1 for _ in run)
        while count:
            n = min(count, 65535)
            if n <= 15: encoded.append(n << 4 | shade)
            elif n <= 255: encoded.extend((shade, n))
            else: encoded.extend(struct.pack('<BBH', shade, 0, n))
            count -= n
    if len(encoded) > 65535:
        raise ValueError('test frame requires strip splitting')
    return bytes(encoded)


async def present_frame(link, identity, path, record):
    link.write_ack_interval = 1
    await link.register(identity, bytes.fromhex('02524e000002'))

    async def send(payload):
        link.sequence = (link.sequence + 1) & 65535
        await link.write(frame(link.sequence, 0xf0, payload))

    async def reply(kind):
        while True:
            while len(link.buffer) < 4:
                link.buffer.extend(await asyncio.wait_for(link.fragments.get(), 10))
            magic, n = struct.unpack_from('>2sH', link.buffer)
            if magic != b'\xaa\x55' or n < 4: raise ValueError('bad lens frame header')
            while len(link.buffer) < n+6:
                link.buffer.extend(await asyncio.wait_for(link.fragments.get(), 10))
            body = bytes(link.buffer[4:4+n]); checksum = struct.unpack_from('>H', link.buffer, 4+n)[0]
            del link.buffer[:6+n]
            if crc_hqx(body,0) != checksum: raise ValueError('lens frame CRC mismatch')
            if body[3:5] == bytes((0xf0,kind)): return body[4:]

    await send(bytes((16,0,1)))
    ident = await reply(0x11)
    width,height,chunk=struct.unpack_from('<HHH',ident,2)
    if (width,height)!=(540,220) or not 0<chunk<=240: raise ValueError('unexpected IDENT')
    await send(bytes((16,0,2)))
    if await reply(0x13) != bytes((0x13,1,0)): raise ValueError('page not open')

    async def transmit(message, expect_ack=True):
        checksum = crc_hqx(message,65535)
        wire = struct.pack('<BHH',9,len(message),checksum)+message
        stream = (link.sequence+1)&255
        for pos in range(0,len(wire),chunk):
            opt = 1 | (128 if not pos else 0) | (64 if pos+chunk>=len(wire) else 0)
            await send(bytes((opt,stream))+wire[pos:pos+chunk])
        kind = 1 if expect_ack else 3
        if await reply(kind) != struct.pack('<BBHBHH',kind,stream,0,1,len(message),checksum):
            raise ValueError('wrong raster receipt')

    await transmit(encode_frame(path))
    # A valid first submessage would blank the panel, but the second is invalid.
    # The final scanout must still contain the previous frame, not half a bundle.
    await transmit(bytes((8,2,1,0,11,1,0,255)),False)
    record('kris_lens_presented',width=width,height=height,invalid_bundle_rejected=True)
