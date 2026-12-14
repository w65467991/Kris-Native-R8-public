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


# boot-ap.py enters the AP directly, so the clock words BOOT2 hands over are given here. Without them the clock module
# finds no floor and refuses every hold, and no HiFi4 start happens. tests/bth/emulator.py uses the same list.
CLOCK_HANDOFF = (
    'sysbus WriteDoubleWord 0x40000060 0x0081e702',
    'sysbus WriteDoubleWord 0x40000070 0x00601000',
    'sysbus WriteDoubleWord 0x400000e4 0x22',
    'sysbus WriteDoubleWord 0x4008004c 0x00c00000',
    'sysbus WriteDoubleWord 0x40080180 0x2000',  # set alias, read back at +0x184
)


# The platform's analog model starts with BOOT2's hand-over as image 213 read it on the glasses (BesInternalSpi.Reset).
# For --clock-refused one rail word is replaced before boot by the stock AP's buck word, which the profile must not
# accept. One frame of the model's analog SPI: the chip in bits 10:7 of the control word at +4 (chip 0, the PMU),
# register << 18 | value << 2 at +8.
def rail_handoff(refused):
    if refused:
        yield 'sysbus.ispi WriteDoubleWord 4 0'
        yield f'sysbus.ispi WriteDoubleWord 8 {0x46 << 18 | 0x4c75 << 2:#x}'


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
    parser.add_argument('--clock-refused', action='store_true',
                        help='hand over one rail word that is not BOOT2\'s: the clock hold must be refused and the HiFi4 left untouched')
    args = parser.parse_args()
    if args.clock_refused and args.trial_idle:
        parser.error('--trial-idle makes no clock request')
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
        *CLOCK_HANDOFF,
        *rail_handoff(args.clock_refused),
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
    uart = (run / 'uart0.log').read_text(errors='replace')
    clock_refused = re.search(r'^D2 sysfreq hold result=-5 level=\d+ cmu60=[0-9a-f]{8}$', uart, re.M)
    if not args.trial_idle and bool(clock_refused) != args.clock_refused:
        raise SystemExit(f'the clock hold was {"refused" if clock_refused else "not refused"}: a refusal passes only with '
                         f'--clock-refused, and every other run must raise the clock. See {run / "uart0.log"}')
    verify_banks(log, diagnostic or bool(clock_refused))
    if args.trial_idle:
        init = re.search(r'^D2 sysfreq init .+$', uart, re.M)
        clock = re.search(r'^D2 sysfreq clock khz=([0-9]+) fast=([0-9]+) level=([0-9]+)$', uart, re.M)
        if ('AP-NUTTX: microphones 0' not in uart or 'DSP guard store' in log or not init or not clock or
                'floor=11 psram=1' not in init[0] or int(clock[1]) == 0 or int(clock[2]) == 0 or clock[3] != '11' or
                re.search(r'^(D[13] |D2 (?!sysfreq )|rung=|stop=|no-wfi |hold |watch |probe |R8-BOOT: fault)', uart, re.M)):
            raise SystemExit(f'diagnostic image did not wait for a request. See {run / "uart0.log"}')
        print(init[0])
        print(clock[0])
        print('PASS: Renode diagnostic boot reached microphone service with zero DSP guard stores, bank stores or CPU releases')
    elif clock_refused:
        verify_clock_refusal(uart, log, args.trial_ladder)
    elif args.trial_ladder:
        verify_clock_hold(uart, 1)
        verify_trial_ladder(run)
    else:
        verify_clock_hold(uart, 2)          # the boot ladder and the hook's cold start
        verify(run, source / 'nuttx_ap.bin')


def verify_clock_hold(uart, starts):
    # Each start: the request line, the module's switch (mux and clock at level 19), the grant, and only then anything
    # of the start. Each stop: the hold given back, and the level at 11 again before the next start. After a capture
    # start that failed the recorder's own vote is given back just after the hold (deviation 16), so the hold's
    # release line may still read level 19 and the lowering follows with the recorder's release.
    lines = uart.splitlines()
    grants = [i for i, line in enumerate(lines) if re.fullmatch(r'D2 sysfreq hold result=0 level=19 cmu60=[0-9a-f]{8}', line)]
    releases = [i for i, line in enumerate(lines)
                if re.fullmatch(r'D2 sysfreq hold release result=0 level=1[19] cmu60=[0-9a-f]{8}', line)]
    floors = [i for i, line in enumerate(lines) if re.fullmatch(r'D2 sysfreq clock khz=\d+ fast=\d+ level=11', line)]
    if len(grants) != starts or len(releases) != starts or any(r < g for g, r in zip(grants, releases)):
        raise SystemExit(f'expected {starts} clock holds, each released after its stop: grants at {grants}, releases at {releases}')
    for index, grant in enumerate(grants):
        before = lines[max(0, grant - 6):grant]
        if ('D2 sysfreq hold request user=62 level=19' not in before
                or not any(re.fullmatch(r'D2 sysfreq mux cmu60=[0-9a-f]{8}->[0-9a-f]{8} cmu70=[0-9a-f]{8}->[0-9a-f]{8} '
                                        r'aon4c=[0-9a-f]{8}->[0-9a-f]{8}', line) for line in before)
                or not any(re.fullmatch(r'D2 sysfreq clock khz=\d+ fast=\d+ level=19', line) for line in before)):
            raise SystemExit(f'a clock hold was granted without its request, mux and clock lines: {before!r}')
        end = grants[index + 1] if index + 1 < len(grants) else len(lines)
        if not any(grant < floor < end for floor in floors):
            raise SystemExit(f'the level did not return to 11 after the stop of start {index + 1}')
    first = min(i for i, line in enumerate(lines)
                if line.startswith(('D3 image=', 'D1 copy', 'D1 rung=01', 'rung=01 begin', 'D1 image ')))
    if first < grants[0] or 'sysfreq refused' in uart or 'sysfreq hold kept' in uart:
        raise SystemExit('the HiFi4 start began before the clock hold, or a hold was refused or kept')
    print(f'PASS: Renode raised the clock to level 19 before each of {starts} HiFi4 starts and lowered it after each stop')


def verify_clock_refusal(uart, log, trial):
    if ('D2 sysfreq hold request user=62 level=19' not in uart or 'DSP guard store' in log or
            re.search(r'^(?:D3 image=|no-wfi |D2 sysfreq hold release |R8-BOOT: (?:fault|watchdog))', uart, re.M)):
        raise SystemExit('clock refusal did not leave the HiFi4 untouched')
    if trial:
        if not re.search(r'^ladder done result=readback errno=-5 ms=\d+ rungs=0$', uart, re.M) or 'rung=01 begin' in uart:
            raise SystemExit('diagnostic ladder ran after its clock request was refused')
    else:
        rows = re.findall(r'^D1 rung=(\d+) result=(\w+) errno=-?\d+ ms=\d+$', uart, re.M)
        phone = re.search(r'^D3 phone path=Alone open=1 ch=2 packets=(\d+) error=-5$', uart, re.M)
        if (rows != [('00', 'readback')] or not phone or int(phone[1]) < 2 or
                'D3 emulator cold start result=-5 stop=0 fault=none' not in uart or
                not re.search(r'^D3 service path=Alone stage=ladder errno=-5 hold=-?\d+$', uart, re.M)):
            raise SystemExit('boot or on-demand start did not fall back after the clock request was refused')
    print('PASS: Renode refused the clock hold before any HiFi4 start stores')


def verify_trial_ladder(run):
    uart = (run / 'uart0.log').read_text(errors='replace')
    rungs = re.findall(r'^rung=(\d+) result=(\w+) errno=-?\d+ ms=\d+$', uart, re.M)
    # Since the platform performs the switch, the lowering prints its mux and clock lines before the release.
    closing = re.search(r'^hold skipped no sleep irq\n(?:D2 sysfreq mux [^\n]*\nD2 sysfreq clock [^\n]*\n)?'
                        r'D2 sysfreq hold release result=-?\d+ level=\d+ cmu60=[0-9a-f]{8}\n'
                        r'words d tcm denied=0 rx=0 ret=0 launch=0 fifo=0 diag=0\n'
                        r'ladder done result=image errno=-\d+ ms=\d+ rungs=2$', uart, re.M)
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
