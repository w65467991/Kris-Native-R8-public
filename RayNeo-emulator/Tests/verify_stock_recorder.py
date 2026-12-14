"""Exercise the real 1.0.4.12 recorder, radio, and phone decoder with a 440 Hz input.

python3 -B Tests/verify_stock_recorder.py /path/to/OTA --fonts .local/fonts
Runs the normal live launcher with an isolated test microphone, never the host microphone.
"""
import argparse
from array import array
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import wave


ROOT = Path(__file__).resolve().parents[1]


def wait_for(process, condition, timeout, stage, run):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None: raise RuntimeError(f'launcher exited during {stage}: {run}')
        value = condition()
        if value: return value
        time.sleep(.1)
    raise TimeoutError(f'timed out waiting for {stage}: {run}')


def events(run):
    path = run / 'phone.jsonl'
    if not path.exists(): return []
    records = [json.loads(line) for line in path.read_text().split('\n')[:-1]]
    for item in records:
        if item['event'] in ('phone_error', 'recording_error'): raise RuntimeError(str(item))
    return records


def verify(args):
    parent = ROOT / '.local/runs'
    parent.mkdir(parents=True, exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix='stock-recorder-', dir=parent))
    run = folder / 'machine'
    tone = folder / '440hz.s16le'
    tone.write_bytes(b''.join(struct.pack('<h', round(5500 * math.sin(2 * math.pi * 440 * n / 16000)))
                              for n in range(16000 * 12)))
    def command(value):
        tmp = run / 'test-command.tmp'; tmp.write_text(value); tmp.replace(run / 'phone-command')

    print(f'Stock recorder verification: {run}', flush=True)
    with (folder / 'launcher.log').open('w') as log:
        proc = subprocess.Popen([sys.executable, '-B', ROOT / 'scripts/boot-ap.py', args.ota, '--output', run,
                                 '--fonts', args.fonts, '--phone-python', args.phone_python, '--live'],
                                stdin=subprocess.PIPE, stdout=log, stderr=log, env=dict(os.environ, RAYNEO_MIC_PCM=str(tone)))
        try:
            def dashboard_ready():
                records = events(run)
                return (any(e['event'] == 'rnlink_pair_state' and e['state'] == 2 for e in records) and
                        any(e['event'] == 'glass_preview' and e['scene'].get('scence', e['scene'].get('scene')) == 0 for e in records))
            wait_for(proc, dashboard_ready, 300, 'stock paired dashboard', run)
            command('record')
            def enough_recording():
                events(run)
                return next((p for p in run.glob('recording-*.opus-frames') if p.stat().st_size >= 12000), None)
            received = wait_for(proc, enough_recording, 180, 'one second of audio over RNLink', run)
            command('stop-record')
            def saved_recording():
                return next((run / e['file'] for e in events(run) if e['event'] == 'recording_wav'), None)
            output = wait_for(proc, saved_recording, 120, 'stock recorder completion', run)
            packed = received.read_bytes()
            encoded = next(run.glob('dsp-*.opus-frames')).read_bytes()
            if packed not in encoded: raise ValueError('phone packets differ from the injected microphone stream')
            with wave.open(str(output)) as wav:
                if (wav.getframerate(), wav.getnchannels(), wav.getsampwidth()) != (48000, 2, 2):
                    raise ValueError('unexpected decoded WAV format')
                samples = array('h', wav.readframes(wav.getnframes()))[::2]
            if sys.byteorder != 'little': samples.byteswap()
            signal = samples[4800:]  # discard startup delay
            rms = math.sqrt(sum(x*x for x in signal) / len(signal))
            frequency = 48000 * sum(a < 0 <= b for a, b in zip(signal, signal[1:])) / len(signal)
            if not (435 <= frequency <= 445 and rms > 1000):
                raise ValueError(f'wrong output signal: {frequency:.2f} Hz, RMS {rms:.1f}')
            print(f'PASS: {len(samples)/48000:.2f}s, {frequency:.2f} Hz, RMS {rms:.1f}; {output}')
        finally:
            proc.terminate()
            try: proc.wait(timeout=8)
            except subprocess.TimeoutExpired: proc.kill(); proc.wait()
            proc.stdin.close()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('ota', type=Path)
    parser.add_argument('--fonts', type=Path, default=ROOT / '.local/fonts')
    parser.add_argument('--phone-python', type=Path, default=ROOT / '.local/companion/bin/python')
    verify(parser.parse_args())
