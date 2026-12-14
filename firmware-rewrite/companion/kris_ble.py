"""Connect to one explicitly named independent Kris board. Does not scan or flash."""

import argparse
import asyncio
import hashlib
import hmac
import os
import secrets
import struct
from binascii import crc_hqx
from pathlib import Path

from kris_transport import run_registered

IDENT = "ea8b60c5-2bd3-49ab-9c31-9d38b1c5c5f9"
WRITE = "ea8b70d5-2bd3-49ab-9c31-9c38b2c3c4f9"
NOTIFY = "7db3e235-3608-41f3-a03c-955fcbd2ea4b"
SALT = bytes.fromhex("0712c8ad27744195de5fa1ea6d025fb8")


def tlv(tag, value):
    return struct.pack(">BH", tag, len(value)) + value


def unpack(data):
    out = {}
    while data:
        if len(data) < 3:
            raise ValueError("short registration field")
        tag, n = struct.unpack_from(">BH", data)
        if len(data) < 3 + n or tag in out:
            raise ValueError("invalid registration field")
        out[tag] = data[3 : 3 + n]
        data = data[3 + n :]
    return out


class Link:
    def __init__(self, client):
        self.client = client
        self.sequence = 0
        self.buffer = bytearray()
        self.fragments = asyncio.Queue(1024)

    async def write(self, packet):
        for pos in range(0, len(packet), 20):
            await self.client.write_gatt_char(WRITE, packet[pos : pos + 20], response=True)

    async def exchange(self, command, payload, expected):
        self.sequence = (self.sequence + 1) & 65535
        body = struct.pack(">HBB", self.sequence, 0, 16) + tlv(command, payload)
        await self.write(
            b"\xaa\x55" + struct.pack(">H", len(body)) + body + struct.pack(">H", crc_hqx(body, 0))
        )
        while len(self.buffer) < 4:
            self.buffer.extend(await self.fragments.get())
        magic, n = struct.unpack_from(">2sH", self.buffer)
        if magic != b"\xaa\x55" or not 4 <= n <= 2048:
            raise ValueError("unexpected guest response")
        while len(self.buffer) < 6 + n:
            self.buffer.extend(await self.fragments.get())
        body = bytes(self.buffer[4 : 4 + n])
        checksum = struct.unpack_from(">H", self.buffer, 4 + n)[0]
        del self.buffer[: 6 + n]
        if body[2:4] != bytes((0, 16)) or crc_hqx(body, 0) != checksum:
            raise ValueError("invalid guest response")
        return unpack(unpack(body[4:])[expected])

    async def register(self, phone):
        info = bytes(await self.client.read_gatt_char(IDENT))
        if len(info) < 13 or info[7:13] not in (bytes(6), phone):
            raise ValueError("incompatible pairing state")
        hello = await self.exchange(
            17, tlv(16, b"\1") + tlv(17, phone) + tlv(18, b"Kris Companion") + tlv(19, b"\2"), 17
        )
        if hello.get(17) != info[:6] or 25 in hello or hello.get(26):
            raise ValueError("guest pairing unavailable")
        proof = lambda nonce: hashlib.sha256(nonce + phone + info[:6] + SALT).digest()
        nonce = secrets.token_bytes(4)
        peer = await self.exchange(24, tlv(16, nonce) + tlv(17, proof(nonce)), 25)
        if len(peer.get(16, b"")) != 4 or not hmac.compare_digest(peer.get(17, b""), proof(peer[16])):
            raise ValueError("peer identity mismatch")


async def run(args):
    from bleak import BleakClient

    args.folder.mkdir(parents=True, exist_ok=True)
    key = args.folder / "phone-id.bin"
    if not key.exists():
        with key.open("xb") as f:
            f.write(secrets.token_bytes(6))
    phone = key.read_bytes()
    if len(phone) != 6:
        raise ValueError("invalid local phone ID")
    gone = asyncio.Event()
    async with BleakClient(args.address, disconnected_callback=lambda _: gone.set()) as client:
        link = Link(client)

        def notify(_, data):
            try:
                link.fragments.put_nowait(bytes(data))
            except asyncio.QueueFull:
                gone.set()  # discard a truncated stream by closing the link

        await client.start_notify(NOTIFY, notify)
        await asyncio.wait_for(link.register(phone), 15)
        service = asyncio.create_task(
            run_registered(link, lambda event, **fields: print(event, flush=True), args.folder)
        )
        stopped = asyncio.create_task(gone.wait())
        try:
            done, _ = await asyncio.wait([service, stopped], return_when=asyncio.FIRST_COMPLETED)
            if service in done:
                await service
        finally:
            stopped.cancel()
            service.cancel()
            await asyncio.gather(stopped, service, return_exceptions=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address")
    parser.add_argument("--folder", required=True, type=Path)
    os.umask(0o077)
    asyncio.run(run(parser.parse_args()))
