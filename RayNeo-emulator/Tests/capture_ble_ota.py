"""Capture a real Mode 2 upload from the standalone AP in a running emulator."""

import argparse
import json
from pathlib import Path
import runpy
import subprocess
import sys
import time


BOOT = Path(__file__).resolve().parents[1] / 'scripts/boot-ap.py'
snapshot_commands = runpy.run_path(str(BOOT))['snapshot_commands']


def wait_for_install(process, run, timeout):
    log = run / 'phone.jsonl'
    deadline = time.monotonic() + timeout
    offset = 0
    events = []
    while process.poll() is None and time.monotonic() < deadline:
        if log.is_file():
            with log.open('rb') as stream:
                stream.seek(offset)
                for line in stream:
                    if not line.endswith(b'\n'):
                        break  # The phone is still writing this record.
                    offset += len(line)
                    event = json.loads(line)
                    events.append(event)
                    if event['event'] == 'phone_error':
                        raise RuntimeError(event['message'])
                    if event['event'] == 'ota_install_requested':
                        return events
        time.sleep(0.2)
    raise TimeoutError(f'guest did not reach Mode 2 type 9: {run}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='BLE-enabled AP image directory')
    parser.add_argument('target', type=Path, help='candidate AP-only manifest directory')
    parser.add_argument('--flash-state', type=Path, help='boot the source from this simulated flash')
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--timeout', type=int, default=900)
    args = parser.parse_args()
    run = args.out.resolve()
    if run.exists(): parser.error(f'output directory already exists: {run}')
    if args.timeout < 1: parser.error('timeout must be positive')
    run.parent.mkdir(parents=True, exist_ok=True)
    command = [sys.executable, '-B', BOOT, args.source.resolve(), '--live', '--phone-python', sys.executable,
               '--lab-ble', '--ota-offer', args.target.resolve(), '--output', run]
    if args.flash_state:
        command.extend(['--flash-state', args.flash_state.resolve()])
    with run.with_suffix('.log').open('xb') as log:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)
        try:
            events = wait_for_install(process, run, args.timeout)
            (run / 'flash-state').mkdir()
            process.stdin.write('\n'.join(('pause', *snapshot_commands(include_ble=True), 'quit', '')).encode())
            process.stdin.flush()
            if process.wait(timeout=25): raise RuntimeError('Renode failed when saving the BLE stage')
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)
            process.stdin.close()
    if not (run / 'flash-state/ble-ap.bin').is_file():
        raise RuntimeError('guest did not publish a validated OTA stage')
    (run / 'result.json').write_text(json.dumps({'phone_events': events}, indent=2) + '\n', encoding='utf-8')
    print(f'Captured guest Mode 2 stage in {run}')


if __name__ == '__main__':
    main()
