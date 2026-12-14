#!/usr/bin/env python3
"""The whole way of an update into our firmware: the app's own installer sends a package to the image of `nuttx_image.py update`.

receive.py IMAGE STATE PACKAGE.zip LENSCTL OUT [--version 1.0.4.12] [--limit SECONDS] [--port 47860]

STATE is the flash of glasses on which stock has run (emulator.py glasses, then boot): block map, resources and backup are there. IMAGE takes the
place of its AP. LENSCTL is a copy of lens-native's `lensctl`; its bench-flash runs the OTAInstaller of
the app. At the end OUT/run/flash-state is the flash as our firmware left it: `emulator.py recover` goes on from there.

Run it with lens-native/bench/.venv/bin/python (Bumble, RootCanal, littlefs), and only while you hold the emulator lock.
"""

import argparse
from contextlib import contextmanager
import importlib.util
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[3]
EMULATOR = ROOT / 'RayNeo-emulator'
BT = Path(__file__).resolve().parents[1] / 'bt'         # the phone of the Bluetooth tests and what its glasses have in NOR
RESERVED = (47800, 47801, 47802, 47850, 47851, 47900)   # the owner's


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# The emulator starts the AP without the second stage, which on the glasses has told the NOR controller that two chips lie side by side (bit 19;
# recovery image 1.0.7.22: 0x100482a4, 0x10047e1c). Without that our code for the validation block refuses to write, as it should.
TWO_CHIPS = 'sysbus WriteDoubleWord 0x40190204 0x80000'


def before_start(script):
    """The second stage's part of the start, in front of the AP's first instruction."""
    text = script.read_text()
    assert text.endswith('\nstart\n'), 'boot-ap.py writes its start script in another way now'
    script.write_text(text[:-len('start\n')] + TWO_CHIPS + '\nstart\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('image', 'state', 'package', 'lensctl', 'out'):
        parser.add_argument(name, type=lambda v: Path(v).resolve())
    parser.add_argument('--version', help='if the name of the package has none')
    parser.add_argument('--limit', type=int, default=1000)
    parser.add_argument('--port', type=int, default=47860)
    args = parser.parse_args()
    if args.port in RESERVED:
        parser.error('that port is not ours')
    with socket.socket() as probe:
        if not probe.connect_ex(('127.0.0.1', args.port)):
            parser.error(f'somebody listens on {args.port}')
    args.out.mkdir(parents=True)
    os.environ.setdefault('RENODE', str(ROOT.parent / '.local/renode/Renode.app/Contents/MacOS/renode'))
    sys.dont_write_bytecode = True
    state = args.out / 'state'
    state.mkdir()
    for name in ('bth-nor.bin', 'nand.dat'):
        (state / name).write_bytes((args.state / name).read_bytes())
    nor, ap = bytearray((args.state / 'nor.bin').read_bytes()), (args.image / 'nuttx_ap.bin').read_bytes()
    nor[0x190000:0xb80000] = bytes.fromhex('1cec57be') + ap[4:] + b'\xff' * (0x9f0000 - len(ap))
    records = args.out / 'records'
    records.mkdir()
    load('bt_emulator', BT / 'emulator.py').flash(records)
    for name, at in (('data.lfs', 0xbb0000), ('device.bin', 0xff2000)):
        data = (records / name).read_bytes()
        nor[at:at + len(data)] = data
    (state / 'nor.bin').write_bytes(nor)

    bootap = load('bootap', EMULATOR / 'scripts/boot-ap.py')
    run = args.out / 'run'
    monitor_read, monitor_write = os.pipe()
    result = []

    @contextmanager
    def phone_link(run, python, *_, **__):
        before_start(run / 'boot.resc')                 # written by now, and Renode not yet started
        with tempfile.TemporaryDirectory(prefix='rn-') as folder, socket.socket(socket.AF_UNIX) as listener:
            path = str(Path(folder) / 'hci')
            listener.bind(path)
            listener.listen(1)
            (run / 'machine').symlink_to('.')           # where the shim looks for the picture
            with (run / 'phone.log').open('w') as log:
                phone = subprocess.Popen([str(python), '-B', str(BT / 'phone.py'), str(listener.fileno()), str(run), '--monitor-fd', str(monitor_write),
                                          '--port', str(args.port)], pass_fds=(listener.fileno(), monitor_write), stdout=log, stderr=log)
                try:
                    yield path
                finally:
                    phone.terminate()
                    try:
                        phone.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        phone.kill()
                        phone.wait()

    def uart():
        path = run / 'uart0.log'
        return path.read_text(errors='replace') if path.exists() else ''

    def app():
        record, limit = run / 'shim.jsonl', time.time() + 120
        while time.time() < limit and not (record.exists() and '"listening"' in record.read_text()):
            time.sleep(0.5)                             # the phone is not there before Renode is
        begin = time.time()
        with (args.out / 'flash.txt').open('w') as log:
            flash = subprocess.Popen([str(args.lensctl), 'bench-flash', '--package', str(args.package), '--port', str(args.port), '--no-reboot',
                                      *(('--version', args.version) if args.version else ())], stdout=log, stderr=log)
            try:
                code = flash.wait(timeout=args.limit)
            except subprocess.TimeoutExpired:
                flash.terminate()
                code = f'stopped after {args.limit} s'
                flash.wait()
        result.append(code)
        print(f'installer: exit {code} after {time.time() - begin:.0f} s', flush=True)
        limit = time.time() + 60                        # it has been told "installing"; the restart follows 5 virtual seconds later
        while code == 0 and time.time() < limit and 'update: restart' not in uart():
            time.sleep(1)
        # Then the image asks the recovery to install and resets. uart0.log is written at once (642dc5a), so the restart line shows at once and
        # the reset some time later (it was the buffered file that used to make the 20 s below long enough): wait for the reset itself.
        limit = time.time() + 180
        while code == 0 and 'update: restart' in uart() and time.time() < limit and 'R8-BOOT: reset' not in uart().rsplit('update: restart', 1)[-1]:
            time.sleep(1)
        time.sleep(20)
        (run / 'flash-state').mkdir()
        lines = ['pause', *bootap.snapshot_commands(), 'sysbus ReadDoubleWord 0x40080038', 'sysbus ReadDoubleWord 0x20100400', 'quit']
        os.write(monitor_write, ('\n'.join(lines) + '\n').encode())

    bootap.phone_link = phone_link
    os.dup2(monitor_read, 0)                            # Renode inherits it as its monitor's input
    threading.Thread(target=app, daemon=True).start()
    sys.argv = ['boot-ap.py', str(args.image), '--output', str(run), '--flash-state', str(state), '--live', '--lab-ble', '--phone-python', sys.executable]
    try:
        bootap.main()
    except ValueError as error:
        print(error)
    print('\n'.join(line for line in uart().splitlines() if 'update' in line.lower() or 'R8-BOOT' in line))
    sys.exit(0 if result == [0] else 1)


if __name__ == '__main__':
    main()
