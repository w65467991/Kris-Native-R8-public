"""Boot the DSP trial with stock NOR resources and the existing Renode codec model."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BOOT = ROOT.parent / 'RayNeo-emulator/scripts/boot-ap.py'
STOCK = Path(os.environ.get('RAYNEO_LOCAL', ROOT.parent.parent / '.local')) / 'StrixOS-1.0.4.12'
BANKS = (0x40080090, 0x40080094, 0x40080144, 0x40080148, 0x4008516c, 0x40085174)


def bank_watchpoints():
    # Keep unrelated fields set, including APC1 active retention. Its
    # sleep bit starts clear, so either kind of old two-group RMW is visible.
    values = (0x13572468, 0x24681357, 0x800087ff, 0x80008007, 0x60006040, 0x140)
    for address, value in zip(BANKS, values):
        yield f'sysbus WriteDoubleWord {address:#x} {value:#x}'
    for address in BANKS:
        yield (f'sysbus AddWatchpointHook {address:#x} DoubleWord Write '
               f'"cpu.Log(LogLevel.Info, \'DSPBANK {address:08x} %08x\' % value)"')


def verify_banks(log, diagnostic):
    writes = [(int(address, 16), int(value, 16))
              for address, value in re.findall(r'DSPBANK ([0-9a-f]{8}) ([0-9a-f]{8})', log)]
    radio = [(0x40085174, 0x100)]  # bt_ram_keep clears the BTC's bit 6 at boot
    on = [(0x4008516c, 0x20002040), (0x40080148, 0x80008007), (0x40080144, 0x87f88007), (0x40085174, 0x110)]
    off = [(0x40080148, 0x87f88007), (0x4008516c, 0x60006040), (0x40080144, 0x87f88007), (0x40085174, 0x110)]
    if diagnostic:
        if writes != radio or 'DSP CPU release' in log:
            raise SystemExit(f'diagnostic image changed DSP banks or released the DSP: {writes!r}')
        return
    if writes != radio + (on + off) * 2:
        raise SystemExit(f'expected two HiFi4-only bank start/stop traces, saw {writes!r}')
    print('PASS: Renode audited 16 HiFi4 bank stores across two starts and stops, zero APC1 bank stores')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path, help='--out of build_nuttx.py --dsp')
    parser.add_argument('out', type=Path)
    parser.add_argument('--stock', type=Path, default=STOCK)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--trial-idle', action='store_true', help='check a diagnostic image before any requests')
    modes.add_argument('--trial-ladder', action='store_true', help='check DSP_TRIAL_EMULATOR_LADDER with no DSP image')
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True)
    firmware = out / 'firmware'
    firmware.mkdir()
    source = args.image.resolve() / 'sim-image'
    manifest = json.loads((source / 'OtaFileInfo.json').read_text())
    resources = ('smf.json',) if args.trial_ladder else ('nuttx_audio.bin', 'smf.json')
    manifest.extend(row for row in json.loads((args.stock / 'OtaFileInfo.json').read_text())
                    if row['Name'] in resources)
    for row in manifest:
        name = row['Name']
        path = source if name == 'nuttx_ap.bin' else args.stock.resolve()
        shutil.copyfile(path / name, firmware / name)
    (firmware / 'OtaFileInfo.json').write_text(json.dumps(manifest))
    diagnostic = args.trial_idle or args.trial_ladder
    if (b'\nDSP_TRIAL=1\n' in (source / 'nuttx_ap.bin').read_bytes()) != diagnostic:
        parser.error('--trial-idle or --trial-ladder is required for a --dsp-trial image')

    # Use the board's existing audio model. Seed the reset port's idle
    # ACK, which the Renode CMU stores but does not derive.
    pcm = out / 'samples.pcm'
    pcm.write_bytes(struct.pack('<5h', 1024, -768, 512, -256, 128) * 160)
    monitor = out / 'parts.resc'
    monitor.write_text('\n'.join([
        f'include @{HERE.parent / "audio/Microphones.cs"}',
        'machine LoadPlatformDescriptionFromString "codec: Miscellaneous.Microphones @ sysbus 0x50300000"',
        f'sysbus.codec Load @{pcm}',
        'sysbus WriteDoubleWord 0x400001ac 0x80',
        'cpu PerformanceInMips 40',
        *bank_watchpoints(),
        '''sysbus AddWatchpointHook 0x400800cc DoubleWord Write "if value & 0x400: cpu.Log(LogLevel.Info, 'DSP CPU release')"''',
        '''sysbus AddWatchpointHook 0x3b5fffe0 DoubleWord Write "cpu.Log(LogLevel.Info, 'DSP guard store')"''',
    ]) + '\n')
    run = out / 'machine'
    subprocess.run([sys.executable, '-B', BOOT, firmware, '--output', run, '--monitor-script', monitor,
                    '--milliseconds', '14000' if args.trial_ladder else '8000' if args.trial_idle else '26000'],
                   check=True, timeout=75)
    log = (run / 'renode.log').read_text(errors='replace')
    verify_banks(log, diagnostic)
    if args.trial_idle:
        uart = (run / 'uart0.log').read_text(errors='replace')
        if ('AP-NUTTX: microphones 0' not in uart or 'DSP guard store' in log or
                re.search(r'^(D[123] |rung=|stop=|no-wfi |hold |watch |probe |R8-BOOT: fault)', uart, re.M)):
            raise SystemExit(f'diagnostic image did not wait for a request. See {run / "uart0.log"}')
        print('PASS: Renode diagnostic boot reached microphone service with zero DSP guard stores, bank stores or CPU releases')
    elif args.trial_ladder:
        verify_trial_ladder(run)
    else:
        verify(run, source / 'nuttx_ap.bin')


def verify_trial_ladder(run):
    uart = (run / 'uart0.log').read_text(errors='replace')
    rungs = re.findall(r'^rung=(\d+) result=(\w+) errno=-?\d+ ms=\d+$', uart, re.M)
    closing = re.search(r'^hold skipped no sleep irq\nladder done result=image errno=-\d+ ms=\d+ rungs=2$', uart, re.M)
    if (rungs != [('01', 'ok'), ('02', 'image')] or not closing or
            uart.count('no-wfi on\n') != 1 or 'hold begin' in uart or 'watch t=' in uart or 'R8-BOOT: fault' in uart):
        raise SystemExit(f'diagnostic ladder did not stop at the missing DSP image. See {run / "uart0.log"}')
    print(closing[0])
    print('PASS: Renode diagnostic ladder stopped at rung 2 and skipped the hold')


def verify(run, image):
    uart = (run / 'uart0.log').read_text(errors='replace')
    rows = {int(step): (result, int(ms)) for step, result, ms in
            re.findall(r'^D1 rung=(\d+) result=(\w+) errno=-?\d+ ms=(\d+)$', uart, re.M)}
    terminal = [step for step, (result, _) in rows.items() if result != 'ok']
    for line in uart.splitlines():
        if line.startswith(('D1 rung=', 'D1 fallback', 'D1 stop', 'D2 rung=')):
            print(line)
    # The emulator's model has no HiFi4 program. Either it never publishes the tunnel (rung 6 times out), or it plays
    # the tunnel up to the ready bit and then says nothing: rung 10 is an observation and reads "none", and the first
    # thing that is required and missing is a good answer to our own Add (D2 rung 11: the model answers it without the
    # success flag, errno -125, or not at all). The stop path and Alone must work after it.
    d2 = {int(step): (result, int(ms)) for step, result, ms in
          re.findall(r'^D2 rung=(\d+) result=(\w+) errno=-?\d+ ms=(\d+)$', uart, re.M)}
    wanted = (10100, 'timeout') if terminal == [6] else (1100, 'none')
    if (terminal not in ([6], [10]) or rows[terminal[0]][0] != wanted[1] or rows.get(11, ('',))[0] != 'ok'
            or 'D1 fallback guards=0 alone=0 samples=160' not in uart
            or rows[terminal[0]][1] - rows[terminal[0] - 1][1] > wanted[0]):
        raise SystemExit(f'D1 did not stop as expected in Renode. See {run / "uart0.log"}')
    if 'R8-BOOT: fault' in uart or 'R8-BOOT: watchdog' in uart:
        raise SystemExit(f'AP did not finish the trial window. See {run / "uart0.log"}')
    if b'\nDSP_UP=' in image.read_bytes():
        asked = terminal == [10]
        if (d2.get(0, ('',))[0] != 'ok' or (11 in d2) != asked
                or asked and (d2[11][0] == 'ok' or d2.get(21, ('',))[0] != 'ok' or d2.get(22, ('',))[0] != 'ok')):
            raise SystemExit(f'D2 staging or early exit was wrong. See {run / "uart0.log"}')
    service = re.search(r'^D3 service path=Alone stage=ladder errno=(-[1-9]\d*) hold=-?\d+$', uart, re.M)
    phone = re.search(r'^D3 phone path=Alone open=1 ch=2 packets=(\d+) error=(-[1-9]\d*)$', uart, re.M)
    timing = re.search(r'^D3 image=copied reuse_ms=(\d+) write_ms=(\d+) check_ms=(\d+)$', uart, re.M)
    if not (service and phone and phone[2] == service[1] and int(phone[1]) >= 2 and timing):
        raise SystemExit(f'D3 fallback/phone proof missing. Build with --test-hooks --define D3_EMULATOR_REQUEST=1. See {run / "uart0.log"}')
    # Review finding 6: the hook makes one cold on-demand start from the audio worker (priority 110) with a full image copy.
    # It must run at DSP_COLD_PRIORITY, sleep between slices, and the watchdog must be fed throughout: a feed needs the
    # UI, input and Bluetooth link threads to have checked in (boot_alive), so a growing count means all three ran.
    copies = re.findall(r'^D3 image=copied reuse_ms=\d+ write_ms=(\d+) check_ms=(\d+)$', uart, re.M)
    cold = re.search(r'^D3 cold-start feeds=(\d+) ms=(\d+) priority=110/95 slice_bytes=(\d+) max_slice_us=(\d+)$', uart, re.M)
    cold_end = re.search(r'^D3 emulator cold start result=-?\d+ stop=0 fault=none$', uart, re.M)
    if not (cold and cold_end and len(copies) >= 2 and int(cold[1]) >= 1 and int(cold[1]) * 1000 >= int(cold[2])):
        raise SystemExit(f'D3 cold start proof missing or the watchdog was not fed. See {run / "uart0.log"}')
    for row in (timing, service, phone, cold, cold_end):
        print(row[0])
    print(f'PASS: Renode stopped the DSP, read 160 Alone samples and sent stereo type-59 packets for a phone-style open; '
          f'a cold start of {cold[2]} ms with a full copy saw {cold[1]} watchdog feeds, longest slice {cold[4]} us')


if __name__ == '__main__':
    main()
