"""An OTA sender for the local virtual phone. No physical Bluetooth access."""

import asyncio
import hashlib
import json
from pathlib import Path


class OtaOffer:
    def __init__(self, registration, folder, record, installed='Strix OS 1.0.7.15'):
        self.registration = registration
        self.record = record
        self.messages = asyncio.Queue()
        self.installed = installed
        folder = Path(folder)
        self.rows = json.loads((folder / 'OtaFileInfo.json').read_text(encoding='utf-8'))
        self.files = {}
        for row in self.rows:
            name = row['Name']
            if name != Path(name).name or name in self.files:
                raise ValueError('invalid OTA payload filename')
            data = (folder / name).read_bytes()
            if len(data) != row['Size'] or hashlib.md5(data).hexdigest() != row['Md5']:
                raise ValueError(f'OTA candidate mismatch: {name}')
            self.files[name] = data

    def feed(self, kind, meta):
        self.messages.put_nowait((kind, meta))

    async def query(self, kind, meta):
        await self.registration.ota_message(kind, meta)
        incoming, data = await asyncio.wait_for(self.messages.get(), 12)
        self.record('ota_preflight', kind=incoming, data=data)
        if incoming != kind:
            raise ValueError(f'unexpected OTA preflight reply {incoming} for {kind}')
        return data

    async def run(self):
        # Verify that this is the emulated iO and not an unrelated client.
        version = (await self.query(1, {})).get('OsVersion')
        if version != self.installed:
            raise ValueError(f'unsupported virtual OTA base: {version}')
        if (await self.query(2, {})).get('BatteryLevel', 0) < 50:
            raise ValueError('virtual OTA battery below threshold')
        if not (await self.query(3, {'OtaSize': sum(map(len, self.files.values()))})).get('Result'):
            raise ValueError('virtual OTA storage check failed')
        for _ in range(15):
            if (await self.query(11, {})).get('Result'):
                break
            await asyncio.sleep(1)
        else:
            raise ValueError('virtual glasses did not become idle')

        await self.registration.ota_message(4, {'Mode': 2})
        offered = 0
        while True:
            kind, meta = await asyncio.wait_for(self.messages.get(), 30)
            self.record('ota_request', kind=kind, data=meta)
            if kind == 5:
                await self.registration.ota_message(5, {'OtaVersion': version})
            elif kind == 6:
                await self.registration.ota_message(6, self.rows)
            elif kind == 7:
                data = self.files.get(meta.get('Name'))
                start, size = meta.get('Start'), meta.get('Size')
                if (data is None or type(start) is not int or type(size) is not int
                        or start < 0 or not 0 < size <= 51200 or start + size > len(data)):
                    raise ValueError(f'invalid virtual OTA chunk request: {meta}')
                await self.registration.ota_message(7, meta, data[start:start+size])
                offered += size
            elif kind == 9:
                self.record('ota_install_requested', bytes_offered=offered, data=meta)
                return
            elif kind == 10:
                raise ValueError(f'virtual glasses rejected OTA: {meta}')
