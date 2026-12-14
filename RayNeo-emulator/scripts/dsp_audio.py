"""Encode host microphone samples in the format requested by the stock recorder."""
import asyncio
from fractions import Fraction
import os
from pathlib import Path
import re


async def encode_microphone(run, record):
    active = run / 'dsp-recorder'
    fixture = os.environ.get('RAYNEO_MIC_PCM')
    source = Path(fixture) if fixture else run / 'dsp-mic.raw'
    session = None
    while True:
        await asyncio.sleep(.02)
        try: name = active.read_text()
        except FileNotFoundError:
            session = None
            continue
        if not re.fullmatch(r'dsp-[0-9a-f]{32}\.opus-frames', name): continue
        if session != name:
            import av
            encoder = av.CodecContext.create('libopus', 'w')
            encoder.sample_rate = 16000; encoder.layout = 'stereo'; encoder.format = 's16'
            encoder.bit_rate = 96000; encoder.time_base = Fraction(1, 16000)
            encoder.options = {'vbr': 'off', 'application': 'voip'}
            encoder.open()
            cursor = 0 if fixture or not source.exists() else source.stat().st_size
            session = name
            record('microphone_encoder_ready')
        if not source.exists(): continue
        with source.open('rb') as pcm:
            pcm.seek(cursor); mono = pcm.read(640)
        if len(mono) != 640: continue
        cursor += len(mono)
        pcm_frame = av.AudioFrame(format='s16', layout='stereo', samples=320)
        pcm_frame.sample_rate = 16000
        pcm_frame.planes[0].update(b''.join(mono[i:i+2] * 2 for i in range(0, 640, 2)))
        for packet in encoder.encode(pcm_frame):
            data = bytes(packet)
            if len(data) != 240: raise ValueError('unexpected recorder Opus packet size')
            with (run / name).open('ab') as output: output.write(data)
