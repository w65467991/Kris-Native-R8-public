"""Verify the standalone AP's boot, stereo scanout and crown in Renode."""

import argparse
from pathlib import Path
import re
import subprocess
import sys
import time


BOOT = Path(__file__).resolve().parents[1] / 'RayNeo-emulator/scripts/boot-ap.py'
WIDTH = 1080
HEIGHT = 220


def send(process, command):
    process.stdin.write((command + '\n').encode('ascii'))
    process.stdin.flush()


def wait_for_state(process, run, label, tiles, timeout):
    header = f'P5\n{WIDTH} {HEIGHT}\n255\n'.encode('ascii')
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and process.poll() is None:
        try:
            frame = (run / 'frame.pgm').read_bytes()
        except OSError:
            time.sleep(0.05)
            continue
        if frame.startswith(header) and len(frame) == len(header) + WIDTH * HEIGHT:
            pixels = frame[len(header):]
            if all(tuple(pixels[100 * WIDTH + eye + x] for x in (100, 244, 388)) == tiles
                   for eye in (0, 540)):
                for offset in range(0, len(pixels), WIDTH):
                    if pixels[offset:offset + 540] != pixels[offset + 540:offset + WIDTH]:
                        raise RuntimeError('left and right scanout differ')
                print(f'{label}: both eyes show {tiles}', flush=True)
                return frame
        time.sleep(0.05)
    raise RuntimeError(f'expected {label} with tiles {tiles}; see {run.parent}')


def verify_menu(process, run, out):
    send(process, 'i2c0.ots Rotate 400')
    forward = wait_for_state(process, run, 'highlight INPUT', (51, 187, 51), 5)
    (out / 'forward.pgm').write_bytes(forward)
    send(process, 'gpio0 Pulse 1 false 120')
    detail = wait_for_state(process, run, 'open INPUT', (34, 34, 34), 5)
    (out / 'pressed.pgm').write_bytes(detail)
    send(process, 'gpio0 SetInput 1 false')
    wait_for_state(process, run, 'return using long press', (51, 187, 51), 5)
    send(process, 'gpio0 SetInput 1 true')
    time.sleep(0.08)  # Leave time for the debounced release before the next press.

    for title, tiles in (('ABOUT', (51, 51, 187)), ('STATUS', (187, 51, 51))):
        send(process, 'i2c0.ots Rotate 400')
        wait_for_state(process, run, f'highlight {title}', tiles, 5)
        send(process, 'gpio0 Pulse 1 false 120')
        wait_for_state(process, run, f'open {title}', (34, 34, 34), 5)
        send(process, 'gpio0 Pulse 1 false 120')
        wait_for_state(process, run, f'close {title}', tiles, 5)
    send(process, 'i2c0.ots Rotate -400')
    wait_for_state(process, run, 'reverse rotation', (51, 51, 187), 5)

    for command in ('echo RAYNEO_CONSOLE_OK', 'uname -s'):
        for byte in (command + '\r').encode('ascii'):
            send(process, f'uart0 WriteChar {byte}')
            time.sleep(0.02)
    send(process, 'pause')
    send(process, 'emulation RunFor "0.5"')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path, help='sim-image directory created by build.py')
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--flash-state', type=Path, help='boot the AP from a previously installed simulator snapshot')
    variant = parser.add_mutually_exclusive_group()
    variant.add_argument('--nuttx', action='store_true', help='verify the first NuttX prototype')
    variant.add_argument('--menu', action='store_true', help='verify the NuttX system menu and serial console')
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    run = out / 'machine'
    command = [sys.executable, '-B', BOOT, args.image.resolve(), '--output', run, '--live']
    if args.flash_state:
        command.extend(['--flash-state', args.flash_state.resolve()])
    with (out / 'launcher.log').open('wb') as log:
        process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)
        try:
            initial = wait_for_state(process, run, 'display ready', (187, 51, 51), 35)
            (out / 'boot.pgm').write_bytes(initial)
            if args.menu:
                verify_menu(process, run, out)
            else:
                send(process, 'i2c0.ots Rotate 400')
                forward = wait_for_state(process, run, 'crown forward', (51, 187, 51), 5)
                (out / 'forward.pgm').write_bytes(forward)
                send(process, 'gpio0 Pulse 1 false 120')
                pressed = wait_for_state(process, run, 'crown press', (51, 255, 51), 5)
                (out / 'pressed.pgm').write_bytes(pressed)
                send(process, 'i2c0.ots Rotate -400')
                wait_for_state(process, run, 'crown backward', (187, 51, 51), 5)
        finally:
            try:
                if process.poll() is None:
                    send(process, 'quit')
                    process.wait(timeout=8)
            except (OSError, subprocess.TimeoutExpired):
                process.kill()
                process.wait()
            finally:
                process.stdin.close()
    if process.returncode != 0:
        raise RuntimeError(f'Renode launcher exited {process.returncode}; see {out / "launcher.log"}')
    # The Renode file backend can buffer short UART messages until exit.
    serial = run / 'uart0.log'
    expected = ['boot', 'OTS ready', 'display ready', 'crown forward', 'crown press', 'crown backward']
    prefix = 'AP-NUTTX: ' if args.nuttx or args.menu else 'AP-LAB: '
    if args.nuttx:
        expected.insert(3, 'input task running')
    if args.menu:
        expected = ['boot', 'OTS ready', 'display ready', 'input task running', 'crown forward', 'opened INPUT',
                    'menu back long', 'crown forward', 'opened ABOUT', 'menu back short', 'crown forward',
                    'opened STATUS', 'menu back short', 'crown backward']
    uart = serial.read_text(encoding='ascii')
    if re.findall(prefix + r'([^\r\n]+)', uart) != expected:
        raise RuntimeError(f'unexpected UART sequence; see {serial}')
    if args.menu:
        if not re.search(r'(?m)^RAYNEO_CONSOLE_OK$', uart) or not re.search(r'(?m)^NuttX$', uart):
            raise RuntimeError(f'NSH did not answer echo and uname -s; see {serial}')
        print('PASS: three system menu pages, long/short back, and NSH echo/uname over UART')
    elif args.nuttx:
        print('NuttX input task and display task exchanged all three events through their queue')
    if not args.menu:
        print('PASS: startup, UART, stereo scanout, forward/backward rotation, and crown press')


if __name__ == '__main__':
    main()
