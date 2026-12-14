"""Native data channel over the independently implemented guest RNLink session."""

import struct
from binascii import crc_hqx

from kris_native import NativeCompanion


async def run_registered(link, log, folder):
    async def send(business, payload):
        link.sequence = (link.sequence + 1) & 65535
        body = struct.pack(">HBB", link.sequence, 0, business) + payload
        packet = struct.pack(">2sH", b"\xaa\x55", len(body)) + body + struct.pack(">H", crc_hqx(body, 0))
        await link.write(packet)

    app = NativeCompanion(send, log, folder)
    try:
        await app.start()
        while True:
            while len(link.buffer) < 4:
                link.buffer.extend(await link.fragments.get())
            magic, n = struct.unpack_from(">2sH", link.buffer)
            if magic not in (b"\xaa\x55", b"\x55\xaa") or not 4 <= n <= 2048:
                raise ValueError("invalid RNLink header")
            while len(link.buffer) < n + 6:
                link.buffer.extend(await link.fragments.get())
            body = bytes(link.buffer[4 : 4 + n])
            check = struct.unpack_from(">H", link.buffer, 4 + n)[0]
            del link.buffer[: n + 6]
            if crc_hqx(body, 0) != check:
                raise ValueError("RNLink CRC mismatch")
            if magic == b"\xaa\x55" and body[2] == 0:
                await app.incoming(body[3], body[4:])
    finally:
        await app.close()
